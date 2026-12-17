/*
 * Block-backed 32+ GiB persistent storage for ramfs on darwin16 (diskfs=1).
 *
 * Layout on darwin16's writable region (16 KiB blocks via hakios_disk_read/write):
 *   blocks    0 .. 2047  : Metadata checkpoint Slot 0 (32 MiB)
 *   blocks 2048 .. 4095  : Metadata checkpoint Slot 1 (32 MiB)
 *   blocks 4096 .. N-1   : Data block pool (~32.75 GiB)
 *
 * File data pages are allocated directly in the data block pool, cached in RAM up to
 * DISKFS_CACHE_MAX (64 MiB), flushed to UFS on eviction/sync, and faulted back on demand.
 * Metadata (inodes, dirents, xattrs, block maps) is checkpointed atomically into alternating
 * A/B slots with CRC32; freed data blocks are only returned to the bitmap after the next
 * checkpoint commits, ensuring crash-safety even on sudden power loss.
 */
#ifndef _RAMFS_DISK_H_
#define _RAMFS_DISK_H_

#include <kern/clock.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>

extern void loader_log_putc(char c);
static void
diskfs_log(const char *fmt, ...)
{
	char buf[256];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);
	for (const char *p = buf; *p; p++) {
		loader_log_putc(*p);
	}
}

extern uint64_t hakios_disk_total_blocks16k(void);
extern int hakios_disk_read(uint64_t block16k, void *buf, uint32_t count16k);
extern int hakios_disk_write(uint64_t block16k, const void *buf, uint32_t count16k);

#define DISKFS_MAGIC            0x0000363153464B48ULL   /* "HKFS16\0\0" */
#define DISKFS_VERSION          1u
#define DISKFS_SLOT_BLOCKS      2048u                   /* 32 MiB per metadata checkpoint slot */
#define DISKFS_DATA_START       4096u                   /* 2 slots * 2048 blocks */
#define DISKFS_CACHE_MAX        4096u                   /* 64 MiB max cached file pages */
#define DISKFS_CACHE_LOW        2560u                   /* 40 MiB target after eviction */
#define DISKFS_MAX_META_BYTES   ((uint32_t)(DISKFS_SLOT_BLOCKS - 1u) * PAGE_SIZE)

struct diskfs_header {
	uint64_t magic;
	uint64_t generation;
	uint64_t next_ino;
	uint32_t version;
	uint32_t payload_bytes;
	uint32_t payload_crc;
	uint32_t node_count;
	uint32_t dirent_count;
	uint32_t reserved;
};

struct diskfs_node_rec {
	uint64_t ino;
	uint32_t type;
	uint32_t mode;
	uint32_t uid;
	uint32_t gid;
	uint32_t bsdflags;
	uint32_t nlink;
	uint64_t size;
	int64_t  atime_s, atime_ns;
	int64_t  mtime_s, mtime_ns;
	int64_t  ctime_s, ctime_ns;
	int64_t  btime_s, btime_ns;
	uint32_t target_len;
	uint32_t xattr_count;
	uint32_t disk_count;
	uint32_t pad;
};

struct diskfs_dirent_rec {
	uint64_t parent_ino;
	uint64_t child_ino;
	uint32_t namelen;
	uint32_t pad;
};

static uint32_t
diskfs_crc32(const void *data, size_t len)
{
	const uint8_t *p = (const uint8_t *)data;
	uint32_t crc = 0xffffffffu;
	for (size_t i = 0; i < len; i++) {
		crc ^= p[i];
		for (int b = 0; b < 8; b++) {
			crc = (crc >> 1) ^ (0xedb88320u & (uint32_t)(-(int32_t)(crc & 1u)));
		}
	}
	return ~crc;
}

static bool
diskfs_skip_top_dir(const char *name)
{
	return strcmp(name, "tmp") == 0 || strcmp(name, "run") == 0 ||
	       strcmp(name, "vm") == 0 || strcmp(name, "log") == 0 ||
	       strcmp(name, "logs") == 0;
}

static inline void
diskfs_bitmap_set(struct ramfs_mount *rm, uint32_t blk)
{
	if (blk < DISKFS_DATA_START || blk >= rm->rm_disk_total) return;
	uint64_t idx = blk - DISKFS_DATA_START;
	rm->rm_bitmap[idx >> 3] |= (uint8_t)(1u << (idx & 7u));
}

static inline void
diskfs_bitmap_clear(struct ramfs_mount *rm, uint32_t blk)
{
	if (blk < DISKFS_DATA_START || blk >= rm->rm_disk_total) return;
	uint64_t idx = blk - DISKFS_DATA_START;
	rm->rm_bitmap[idx >> 3] &= (uint8_t)~(1u << (idx & 7u));
}

static uint32_t
diskfs_alloc_block(struct ramfs_mount *rm)
{
	uint64_t n = rm->rm_data_blocks;
	uint64_t start_byte = (rm->rm_alloc_hint >> 3);
	uint64_t nbytes = (n + 7u) >> 3;

	for (uint64_t pass = 0; pass < nbytes; pass++) {
		uint64_t b = (start_byte + pass) % nbytes;
		if (rm->rm_bitmap[b] != 0xffu) {
			for (uint32_t bit = 0; bit < 8u; bit++) {
				uint64_t idx = (b << 3) + bit;
				if (idx >= n) break;
				if ((rm->rm_bitmap[b] & (1u << bit)) == 0) {
					rm->rm_bitmap[b] |= (uint8_t)(1u << bit);
					rm->rm_alloc_hint = idx + 1u;
					rm->rm_disk_used++;
					rm->rm_meta_dirty = true;
					return (uint32_t)(DISKFS_DATA_START + idx);
				}
			}
		}
	}
	return 0;
}

static void
diskfs_free_block_deferred(struct ramfs_mount *rm, uint32_t blk)
{
	if (blk < DISKFS_DATA_START || blk >= rm->rm_disk_total) return;
	if (rm->rm_disk_used > 0) rm->rm_disk_used--;
	rm->rm_meta_dirty = true;
	if (rm->rm_pending_count < rm->rm_pending_cap) {
		rm->rm_pending_free[rm->rm_pending_count++] = blk;
	} else {
		/* If pending list is full, only clear if no previous checkpoint exists; otherwise wait for next sweep */
		if (rm->rm_gen == 0) diskfs_bitmap_clear(rm, blk);
	}
}

static void
diskfs_commit_pending_frees(struct ramfs_mount *rm)
{
	for (uint32_t i = 0; i < rm->rm_pending_count; i++) {
		diskfs_bitmap_clear(rm, rm->rm_pending_free[i]);
	}
	rm->rm_pending_count = 0;
}

/* Flush all dirty cached pages to UFS and evict clean pages when RAM cache is above DISKFS_CACHE_MAX */
static uint32_t
diskfs_flush_pages(struct ramfs_mount *rm, bool evict)
{
	uint8_t *bounce = (uint8_t *)kalloc_data(PAGE_SIZE, Z_WAITOK);
	if (bounce == NULL) return 0;

	uint32_t flushed = 0;
	for (uint32_t h = 0; h < RAMFS_HASH_SIZE; h++) {
		bool again = true;
		while (again) {
			again = false;
			lck_mtx_lock(&rm->rm_lock);
			for (struct ramfs_node *node = rm->rm_hash[h]; node != NULL && !again; node = node->rn_hnext) {
				if (node->rn_type != VREG || node->rn_pages == NULL || node->rn_disk == NULL) continue;
				for (uint64_t i = 0; i < node->rn_nslots; i++) {
					if (node->rn_pages[i] != NULL && node->rn_dirty != NULL && node->rn_dirty[i] != 0) {
						uint32_t blk = node->rn_disk[i];
						if (blk == 0) {
							blk = diskfs_alloc_block(rm);
							if (blk == 0) continue;
							node->rn_disk[i] = blk;
						}
						memcpy(bounce, node->rn_pages[i], PAGE_SIZE);
						node->rn_dirty[i] = 0;
						lck_mtx_unlock(&rm->rm_lock);
						int err = hakios_disk_write(blk, bounce, 1);
						if (err == 0) flushed++;
						else diskfs_log("diskfs: write block %u failed (%d)\n", blk, err);
						again = true;
						goto next_pass;
					}
				}
			}
			lck_mtx_unlock(&rm->rm_lock);
			next_pass:;
		}
	}

	if (evict) {
		lck_mtx_lock(&rm->rm_lock);
		if (rm->rm_ram_pages > DISKFS_CACHE_MAX) {
			for (uint32_t h = 0; h < RAMFS_HASH_SIZE && rm->rm_ram_pages > DISKFS_CACHE_LOW; h++) {
				for (struct ramfs_node *node = rm->rm_hash[h]; node != NULL && rm->rm_ram_pages > DISKFS_CACHE_LOW; node = node->rn_hnext) {
					if (node->rn_type != VREG || node->rn_pages == NULL || node->rn_disk == NULL) continue;
					for (uint64_t i = 0; i < node->rn_nslots && rm->rm_ram_pages > DISKFS_CACHE_LOW; i++) {
						if (node->rn_pages[i] != NULL && node->rn_disk[i] != 0 &&
						    (node->rn_dirty == NULL || node->rn_dirty[i] == 0)) {
							ramfs_page_free(node->rn_pages[i]);
							node->rn_pages[i] = NULL;
							if (node->rn_nalloc > 0) node->rn_nalloc--;
							if (rm->rm_ram_pages > 0) rm->rm_ram_pages--;
							os_atomic_dec(&ramfs_pages_in_use, relaxed);
						}
					}
				}
			}
		}
		lck_mtx_unlock(&rm->rm_lock);
	}

	kfree_data(bounce, PAGE_SIZE);
	return flushed;
}

struct diskfs_buf {
	uint8_t *data;
	size_t   used;
	size_t   cap;
	bool     overflow;
};

static void
diskfs_buf_put(struct diskfs_buf *b, const void *src, size_t len)
{
	if (b->overflow || len == 0) return;
	if (b->used + len > b->cap) {
		b->overflow = true;
		return;
	}
	memcpy(b->data + b->used, src, len);
	b->used += len;
}

static void
diskfs_collect_tree(struct ramfs_mount *rm, struct ramfs_node *dir, bool at_root,
    struct diskfs_buf *nbuf, struct diskfs_buf *dbuf, uint32_t *ncount, uint32_t *dcount)
{
	/* Serialize dir's children */
	struct ramfs_dirent *de;
	TAILQ_FOREACH(de, &dir->rn_entries, rd_link) {
		struct ramfs_node *ch = de->rd_node;
		if (ch == NULL) continue;
		if (ch->rn_type != VDIR && ch->rn_type != VREG && ch->rn_type != VLNK) continue;

		struct diskfs_dirent_rec drec = {
			.parent_ino = dir->rn_ino,
			.child_ino = ch->rn_ino,
			.namelen = de->rd_namelen,
			.pad = 0,
		};
		diskfs_buf_put(dbuf, &drec, sizeof(drec));
		diskfs_buf_put(dbuf, de->rd_name, de->rd_namelen);
		(*dcount)++;

		if (!ch->rn_ckpt_seen) {
			ch->rn_ckpt_seen = true;
			uint32_t xcnt = 0;
			struct ramfs_xattr *xa;
			TAILQ_FOREACH(xa, &ch->rn_xattrs, rx_link) xcnt++;

			uint32_t dcnt = 0;
			if (ch->rn_type == VREG && ch->rn_disk != NULL) {
				for (uint64_t i = ch->rn_nslots; i > 0; i--) {
					if (ch->rn_disk[i - 1] != 0) {
						dcnt = (uint32_t)i;
						break;
					}
				}
			}

			struct diskfs_node_rec nrec = {
				.ino = ch->rn_ino,
				.type = (uint32_t)ch->rn_type,
				.mode = ch->rn_mode,
				.uid = ch->rn_uid,
				.gid = ch->rn_gid,
				.bsdflags = ch->rn_bsdflags,
				.nlink = ch->rn_nlink,
				.size = ch->rn_size,
				.atime_s = ch->rn_atime.tv_sec, .atime_ns = ch->rn_atime.tv_nsec,
				.mtime_s = ch->rn_mtime.tv_sec, .mtime_ns = ch->rn_mtime.tv_nsec,
				.ctime_s = ch->rn_ctime.tv_sec, .ctime_ns = ch->rn_ctime.tv_nsec,
				.btime_s = ch->rn_btime.tv_sec, .btime_ns = ch->rn_btime.tv_nsec,
				.target_len = (ch->rn_type == VLNK && ch->rn_target != NULL) ? (uint32_t)ch->rn_size : 0,
				.xattr_count = xcnt,
				.disk_count = dcnt,
				.pad = 0,
			};
			diskfs_buf_put(nbuf, &nrec, sizeof(nrec));
			if (nrec.target_len > 0) {
				diskfs_buf_put(nbuf, ch->rn_target, nrec.target_len);
			}
			TAILQ_FOREACH(xa, &ch->rn_xattrs, rx_link) {
				uint32_t xh[2] = { (uint32_t)xa->rx_namelen, (uint32_t)xa->rx_size };
				diskfs_buf_put(nbuf, xh, sizeof(xh));
				diskfs_buf_put(nbuf, xa->rx_name, xa->rx_namelen);
				if (xa->rx_size > 0 && xa->rx_data != NULL) {
					diskfs_buf_put(nbuf, xa->rx_data, xa->rx_size);
				}
			}
			if (dcnt > 0) {
				diskfs_buf_put(nbuf, ch->rn_disk, (size_t)dcnt * sizeof(uint32_t));
			}
			(*ncount)++;

			if (ch->rn_type == VDIR && !(at_root && diskfs_skip_top_dir(de->rd_name))) {
				diskfs_collect_tree(rm, ch, false, nbuf, dbuf, ncount, dcount);
			}
		}
	}
}

static void
diskfs_checkpoint(struct ramfs_mount *rm)
{
	/* Flush all dirty data pages first */
	uint32_t flushed = diskfs_flush_pages(rm, true);

	lck_mtx_lock(&rm->rm_lock);
	bool dirty = rm->rm_meta_dirty || flushed > 0;
	if (flushed > 0 || dirty) {
		diskfs_log("diskfs: tick gen=%llu dirty=%d flushed=%u ram_pages=%llu disk_used=%llu nodes=%llu\n",
		    rm->rm_gen, (int)rm->rm_meta_dirty, flushed, rm->rm_ram_pages, rm->rm_disk_used, rm->rm_nodes);
	}
	if (!dirty) {
		lck_mtx_unlock(&rm->rm_lock);
		return;
	}
	rm->rm_meta_dirty = false;
	lck_mtx_unlock(&rm->rm_lock);

	/* Allocate staging buffers directly from kernel_map (fits inside existing 32 MiB UFS slot) */
	size_t ncap = 24u << 20, dcap = 6u << 20;
	vm_offset_t nva = 0, dva = 0;
	uint8_t *hpage = (uint8_t *)kalloc_data(PAGE_SIZE, Z_WAITOK | Z_ZERO);
	if (kmem_alloc(kernel_map, &nva, ncap, KMA_KOBJECT | KMA_DATA, VM_KERN_MEMORY_FILE) != KERN_SUCCESS ||
	    kmem_alloc(kernel_map, &dva, dcap, KMA_KOBJECT | KMA_DATA, VM_KERN_MEMORY_FILE) != KERN_SUCCESS ||
	    hpage == NULL) {
		diskfs_log("diskfs: checkpoint kmem_alloc failed (nva=%p dva=%p hpage=%p)\n", (void *)nva, (void *)dva, hpage);
		if (nva) kmem_free(kernel_map, nva, ncap);
		if (dva) kmem_free(kernel_map, dva, dcap);
		if (hpage) kfree_data(hpage, PAGE_SIZE);
		return;
	}
	uint8_t *nmem = (uint8_t *)nva, *dmem = (uint8_t *)dva;

	struct diskfs_buf nbuf = { nmem, 0, ncap, false };
	struct diskfs_buf dbuf = { dmem, 0, dcap, false };
	uint32_t ncount = 0, dcount = 0;
	uint64_t next_ino = 0, gen = 0;
	uint32_t target_slot = 0;

	lck_mtx_lock(&rm->rm_lock);
	for (uint32_t h = 0; h < RAMFS_HASH_SIZE; h++) {
		for (struct ramfs_node *n = rm->rm_hash[h]; n != NULL; n = n->rn_hnext) {
			n->rn_ckpt_seen = false;
		}
	}
	rm->rm_root->rn_ckpt_seen = true;
	diskfs_collect_tree(rm, rm->rm_root, true, &nbuf, &dbuf, &ncount, &dcount);
	next_ino = rm->rm_next_ino;
	gen = rm->rm_gen + 1u;
	target_slot = rm->rm_active_slot ^ 1u;
	lck_mtx_unlock(&rm->rm_lock);

	if (nbuf.overflow || dbuf.overflow || nbuf.used + dbuf.used > DISKFS_MAX_META_BYTES) {
		diskfs_log("diskfs: checkpoint metadata overflow (nodes=%zu dirents=%zu)\n", nbuf.used, dbuf.used);
		goto out;
	}

	size_t total_bytes = nbuf.used + dbuf.used;
	size_t padded = (total_bytes + PAGE_SIZE - 1u) & ~(size_t)(PAGE_SIZE - 1u);
	vm_offset_t pva = 0;
	if (kmem_alloc(kernel_map, &pva, padded, KMA_KOBJECT | KMA_DATA | KMA_ZERO, VM_KERN_MEMORY_FILE) != KERN_SUCCESS) goto out;
	uint8_t *payload = (uint8_t *)pva;
	memcpy(payload, nbuf.data, nbuf.used);
	memcpy(payload + nbuf.used, dbuf.data, dbuf.used);
	uint32_t crc = diskfs_crc32(payload, total_bytes);

	uint64_t slot_base = (uint64_t)target_slot * DISKFS_SLOT_BLOCKS;
	uint32_t pblocks = (uint32_t)(padded / PAGE_SIZE);
	int err = 0;
	for (uint32_t off = 0; off < pblocks && err == 0; ) {
		uint32_t chunk = pblocks - off;
		if (chunk > 16u) chunk = 16u; /* 256 KiB chunks */
		err = hakios_disk_write(slot_base + 1u + off, payload + (size_t)off * PAGE_SIZE, chunk);
		off += chunk;
	}
	kmem_free(kernel_map, pva, padded);

	if (err == 0) {
		struct diskfs_header hdr = {
			.magic = DISKFS_MAGIC,
			.generation = gen,
			.next_ino = next_ino,
			.version = DISKFS_VERSION,
			.payload_bytes = (uint32_t)total_bytes,
			.payload_crc = crc,
			.node_count = ncount,
			.dirent_count = dcount,
			.reserved = 0,
		};
		memcpy(hpage, &hdr, sizeof(hdr));
		err = hakios_disk_write(slot_base, hpage, 1);
	}
	if (err == 0) {
		lck_mtx_lock(&rm->rm_lock);
		rm->rm_gen = gen;
		rm->rm_active_slot = target_slot;
		diskfs_commit_pending_frees(rm);
		lck_mtx_unlock(&rm->rm_lock);
		if (gen <= 10 || (gen % 6) == 0) {
			diskfs_log("diskfs: checkpoint gen=%llu slot=%u (%u nodes, %u dirents, %zu KB, %u pages flushed, %llu/%llu MB used)\n",
			    gen, target_slot, ncount, dcount, total_bytes >> 10, flushed,
			    (rm->rm_disk_used * PAGE_SIZE) >> 20, (rm->rm_data_blocks * PAGE_SIZE) >> 20);
		}
	} else {
		diskfs_log("diskfs: checkpoint write failed (%d)\n", err);
	}

out:
	kmem_free(kernel_map, nva, ncap);
	kmem_free(kernel_map, dva, dcap);
	kfree_data(hpage, PAGE_SIZE);
}

static void
diskfs_sync_thread(void *param, __unused wait_result_t result)
{
	struct ramfs_mount *rm = (struct ramfs_mount *)param;
	for (;;) {
		delay_for_interval(5000, NSEC_PER_MSEC);
		diskfs_checkpoint(rm);
	}
}

static struct ramfs_node *
diskfs_find_ino(struct ramfs_mount *rm, uint64_t ino)
{
	for (struct ramfs_node *n = rm->rm_hash[ino & (RAMFS_HASH_SIZE - 1)]; n != NULL; n = n->rn_hnext) {
		if (n->rn_ino == ino) return n;
	}
	return NULL;
}

static bool
diskfs_load_slot(struct ramfs_mount *rm, uint32_t slot, struct diskfs_header *hdr_out)
{
	uint8_t *hpage = (uint8_t *)kalloc_data(PAGE_SIZE, Z_WAITOK);
	if (hpage == NULL) return false;
	int err = hakios_disk_read((uint64_t)slot * DISKFS_SLOT_BLOCKS, hpage, 1);
	struct diskfs_header hdr;
	memcpy(&hdr, hpage, sizeof(hdr));
	kfree_data(hpage, PAGE_SIZE);
	if (err != 0 || hdr.magic != DISKFS_MAGIC || hdr.version != DISKFS_VERSION ||
	    hdr.payload_bytes == 0 || hdr.payload_bytes > DISKFS_MAX_META_BYTES) {
		return false;
	}
	*hdr_out = hdr;
	return true;
}

static void
diskfs_restore(struct ramfs_mount *rm)
{
	struct diskfs_header h0, h1;
	bool ok0 = diskfs_load_slot(rm, 0, &h0);
	bool ok1 = diskfs_load_slot(rm, 1, &h1);
	if (!ok0 && !ok1) {
		diskfs_log("diskfs: no existing checkpoint on darwin16 (fresh 32.75 GiB volume)\n");
		return;
	}
	uint32_t order[2];
	struct diskfs_header hdrs[2] = { h0, h1 };
	bool valid[2] = { ok0, ok1 };
	if (ok0 && ok1) {
		order[0] = (h1.generation > h0.generation) ? 1u : 0u;
		order[1] = order[0] ^ 1u;
	} else {
		order[0] = ok0 ? 0u : 1u;
		order[1] = order[0] ^ 1u;
	}

	for (int attempt = 0; attempt < 2; attempt++) {
		uint32_t slot = order[attempt];
		if (!valid[slot]) continue;
		struct diskfs_header hdr = hdrs[slot];
		size_t padded = (hdr.payload_bytes + PAGE_SIZE - 1u) & ~(size_t)(PAGE_SIZE - 1u);
		vm_offset_t rva = 0;
		if (kmem_alloc(kernel_map, &rva, padded, KMA_KOBJECT | KMA_DATA, VM_KERN_MEMORY_FILE) != KERN_SUCCESS) continue;
		uint8_t *payload = (uint8_t *)rva;
		uint64_t slot_base = (uint64_t)slot * DISKFS_SLOT_BLOCKS;
		uint32_t pblocks = (uint32_t)(padded / PAGE_SIZE);
		int err = 0;
		for (uint32_t off = 0; off < pblocks && err == 0; ) {
			uint32_t chunk = pblocks - off;
			if (chunk > 16u) chunk = 16u;
			err = hakios_disk_read(slot_base + 1u + off, payload + (size_t)off * PAGE_SIZE, chunk);
			off += chunk;
		}
		if (err != 0 || diskfs_crc32(payload, hdr.payload_bytes) != hdr.payload_crc) {
			diskfs_log("diskfs: slot %u CRC mismatch or read error (%d), trying fallback\n", slot, err);
			kmem_free(kernel_map, rva, padded);
			continue;
		}

		/* Reconstruct nodes */
		size_t pos = 0, lim = hdr.payload_bytes;
		for (uint32_t i = 0; i < hdr.node_count && pos + sizeof(struct diskfs_node_rec) <= lim; i++) {
			struct diskfs_node_rec rec;
			memcpy(&rec, payload + pos, sizeof(rec));
			pos += sizeof(rec);

			struct ramfs_node *node = ramfs_node_alloc(rm, (enum vtype)rec.type, NULL);
			node->rn_ino = rec.ino;
			node->rn_mode = rec.mode;
			node->rn_uid = rec.uid;
			node->rn_gid = rec.gid;
			node->rn_bsdflags = rec.bsdflags;
			node->rn_nlink = rec.nlink;
			node->rn_size = rec.size;
			node->rn_atime.tv_sec = rec.atime_s; node->rn_atime.tv_nsec = rec.atime_ns;
			node->rn_mtime.tv_sec = rec.mtime_s; node->rn_mtime.tv_nsec = rec.mtime_ns;
			node->rn_ctime.tv_sec = rec.ctime_s; node->rn_ctime.tv_nsec = rec.ctime_ns;
			node->rn_btime.tv_sec = rec.btime_s; node->rn_btime.tv_nsec = rec.btime_ns;

			if (rec.target_len > 0 && pos + rec.target_len <= lim) {
				node->rn_target = (char *)kalloc_data(rec.target_len + 1u, Z_WAITOK);
				memcpy(node->rn_target, payload + pos, rec.target_len);
				node->rn_target[rec.target_len] = '\0';
				pos += rec.target_len;
			}
			for (uint32_t x = 0; x < rec.xattr_count && pos + 8u <= lim; x++) {
				uint32_t xh[2];
				memcpy(xh, payload + pos, 8u);
				pos += 8u;
				if (pos + xh[0] + xh[1] > lim) break;
				struct ramfs_xattr *xa = kalloc_type(struct ramfs_xattr, Z_WAITOK | Z_ZERO);
				xa->rx_namelen = xh[0];
				xa->rx_name = (char *)kalloc_data(xh[0] + 1u, Z_WAITOK);
				memcpy(xa->rx_name, payload + pos, xh[0]);
				xa->rx_name[xh[0]] = '\0';
				pos += xh[0];
				xa->rx_size = xh[1];
				if (xh[1] > 0) {
					xa->rx_data = (uint8_t *)kalloc_data(xh[1], Z_WAITOK);
					memcpy(xa->rx_data, payload + pos, xh[1]);
					pos += xh[1];
				}
				TAILQ_INSERT_TAIL(&node->rn_xattrs, xa, rx_link);
			}
			if (rec.disk_count > 0 && pos + (size_t)rec.disk_count * sizeof(uint32_t) <= lim) {
				uint64_t want = 4;
				while (want < rec.disk_count) want *= 2;
				node->rn_pages = kalloc_type(void *, want, Z_WAITOK | Z_ZERO);
				node->rn_disk = kalloc_type(uint32_t, want, Z_WAITOK | Z_ZERO);
				node->rn_dirty = kalloc_type(uint8_t, want, Z_WAITOK | Z_ZERO);
				node->rn_nslots = want;
				memcpy(node->rn_disk, payload + pos, (size_t)rec.disk_count * sizeof(uint32_t));
				pos += (size_t)rec.disk_count * sizeof(uint32_t);
				for (uint32_t b = 0; b < rec.disk_count; b++) {
					if (node->rn_disk[b] >= DISKFS_DATA_START && node->rn_disk[b] < rm->rm_disk_total) {
						diskfs_bitmap_set(rm, node->rn_disk[b]);
						rm->rm_disk_used++;
					}
				}
			}
			ramfs_hash_insert(rm, node);
			rm->rm_nodes++;
		}

		/* Reconstruct directory entries */
		for (uint32_t i = 0; i < hdr.dirent_count && pos + sizeof(struct diskfs_dirent_rec) <= lim; i++) {
			struct diskfs_dirent_rec drec;
			memcpy(&drec, payload + pos, sizeof(drec));
			pos += sizeof(drec);
			if (pos + drec.namelen > lim) break;
			struct ramfs_node *parent = diskfs_find_ino(rm, drec.parent_ino);
			struct ramfs_node *child = diskfs_find_ino(rm, drec.child_ino);
			if (parent != NULL && child != NULL) {
				struct ramfs_dirent *de = kalloc_type(struct ramfs_dirent, Z_WAITOK | Z_ZERO);
				de->rd_node = child;
				de->rd_namelen = (uint16_t)drec.namelen;
				de->rd_name = (char *)kalloc_data(drec.namelen + 1u, Z_WAITOK);
				memcpy(de->rd_name, payload + pos, drec.namelen);
				de->rd_name[drec.namelen] = '\0';
				TAILQ_INSERT_TAIL(&parent->rn_entries, de, rd_link);
				parent->rn_nentries++;
				if (child->rn_type == VDIR) {
					child->rn_parent = parent;
					if (parent == rm->rm_root) rm->rm_root->rn_nlink++;
				}
			}
			pos += drec.namelen;
		}

		rm->rm_gen = hdr.generation;
		rm->rm_active_slot = slot;
		rm->rm_next_ino = hdr.next_ino;
		kmem_free(kernel_map, rva, padded);
		diskfs_log("diskfs: restored gen=%llu from slot %u (%u nodes, %u dirents, %llu/%llu MB used)\n",
		    rm->rm_gen, slot, hdr.node_count, hdr.dirent_count,
		    (rm->rm_disk_used * PAGE_SIZE) >> 20, (rm->rm_data_blocks * PAGE_SIZE) >> 20);
		return;
	}
	diskfs_log("diskfs: both slots failed CRC; starting fresh 32.75 GiB volume\n");
}

#endif
