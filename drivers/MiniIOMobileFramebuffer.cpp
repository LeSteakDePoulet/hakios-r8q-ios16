/*
 * MiniIOMobileFramebuffer: a stand-in for Apple's display driver family, as seen by
 * IOMobileFramebuffer.framework (and through it by CoreAnimation's window server).
 *
 * The display is the framebuffer the boot loader left us (the one the kernel's text console
 * draws on). There is no hardware behind it that we drive: a "swap" copies the pixels of the
 * surfaces of its layers into that memory, and "vsync" is a timer.
 *
 * The protocol (selectors and the layout of the swap request) was worked out from the
 * user-space side of iOS 16.5. Everything not implemented is logged once.
 */

#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOKitKeys.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSBoolean.h>
#include <kern/thread_call.h>
#include <kern/thread.h>
#include <kern/clock.h>
#include <pexpert/pexpert.h>
#include <sys/systm.h>
#include <sys/proc.h>

extern "C" {
#include <console/video_console.h>
extern struct vc_info vinfo;
extern volatile int hakios_console_muted;            /* the boot framebuffer, as the text console knows it */
}

#include <IOKit/IOBufferMemoryDescriptor.h>

#include "MiniIOSurface.h"

extern "C" void hakios_tl(const char * format, ...) __printflike(1, 2);
extern "C" void loader_log_putc(char c);
static void mfb_dpu_log(const char * fmt, ...) {
	char buf[256]; va_list ap; va_start(ap, fmt); vsnprintf(buf, sizeof(buf), fmt, ap); va_end(ap);
	for (const char * p = buf; *p; p++) loader_log_putc(*p);
}

/* IOConnectCallMethod selectors of the framebuffer user client (iOS 16.5) */
enum {
	kFBMethodGetLayerDefaultSurface = 3,
	kFBMethodSwapBegin              = 4,
	kFBMethodSwapEnd                = 5,
	kFBMethodSwapWait               = 6,
	kFBMethodGetID                  = 7,
	kFBMethodGetDisplaySize         = 8,
	kFBMethodRequestPowerChange     = 12,
	kFBMethodSwapSignal             = 20,
	kFBMethodGetDigitalOutState     = 25,
	kFBMethodGetDotPitch            = 28,
	kFBMethodGetDisplayArea         = 29,
	kFBMethodSwapCancel             = 52,
	kFBMethodGetColorRemapMode      = 57,
	kFBMethodNotifications          = 72,
	kFBMethodChangeFrameInfo        = 73,
	kFBMethodSupportedFrameInfo     = 74,
	kFBMethodGetCurrentAbsoluteTime = 77,
	kFBMethodGetBlock               = 79,
	kFBMethodSwapCancelAll          = 81,
	kFBMethodGetProtectionOptions   = 82,
};

/* The swap request (IOMobileFramebufferSwapEnd): 0x46c bytes, of which we read these. */
#define SWAP_SIZE               0x46c
#define SWAP_ID                 0x50
#define SWAP_SURFACE(layer)     (0x54 + 4 * (layer))    /* surface number, 0 = none */
#define SWAP_SOURCE(layer)      (0x64 + 16 * (layer))   /* x, y, width, height in the surface */
#define SWAP_ENABLED(layer)     (0xa4 + 4 * (layer))
#define SWAP_DEST(layer)        (0xc4 + 16 * (layer))   /* x, y, width, height on the display */
#define SWAP_LAYERS_SET         0x104                   /* bit per layer given in this swap */
#define SWAP_LAYERS_CLEARED     0x108
#define SWAP_LAYERS             4

#define kFBNotifyVSync          5
#define kFBNotifyTypes          8
#define kFBRefreshHz            60                      /* unless boot-arg fb_hz says otherwise */

#define FRAME_TIMES             64                      /* milliseconds told apart between two frames */
#define FRAME_PAUSE             90                      /* from so many on, nothing was moving: not a slow frame */
#define SWAP_GPU_MS             500                     /* a frame the GPU has not drawn by then is shown as it is */
#define SWAP_HELD_MS            700                     /* a swap that cannot be taken by then is not shown at all */

#define FOURCC(a, b, c, d) ((uint32_t)(a) << 24 | (uint32_t)(b) << 16 | (uint32_t)(c) << 8 | (uint32_t)(d))

static uint64_t gFBLogged[2];           /* selectors already reported */
static uint8_t  gFBCalls[128];          /* how many calls of each selector were traced */

/*
 * The display user space is told about. The system carries the identity of the iPhone X
 * (see the loader), and iOS knows what screen that phone has: with any other size
 * MobileGestalt reports an unknown screen class and the user interface has no layout for it.
 * So the display is always the iPhone's, and a swap scales the picture to the panel that is
 * really there (in QEMU the loader makes the panel exactly this size and nothing is scaled).
 * Boot-args fbwidth= and fbheight= change the size reported.
 */
#define kFBDefaultWidth         1125
#define kFBDefaultHeight        2436
#define kFBDotsPerInch          458

static TUNABLE(uint32_t, gFBWidth, "fbwidth", kFBDefaultWidth);
static TUNABLE(uint32_t, gFBHeight, "fbheight", kFBDefaultHeight);
/*
 * Boot-arg fbscale=2: the same 375 x 812 points drawn at two pixels a point instead of three.
 * Everything that is drawn is drawn by the processor, and this is 2.25 times fewer pixels to
 * draw; the picture is then enlarged to the panel and is that much less sharp.
 */
#define kFBPointsWide           375
#define kFBPointsHigh           812
#define kFBDefaultScale         3
static TUNABLE(uint32_t, gFBScale, "fbscale", 0);
/* Boot-arg fbtrace=N: log the first N calls of every selector (default 3). */
static TUNABLE(uint32_t, gFBTrace, "fbtrace", 3);

/*
 * A recording of the screen, for a machine one cannot look at while it runs (the phone is
 * reached only through the boot loader, before and after the kernel).
 * Boot-args rec_secs=N [rec_start=S] [rec_mb=M]: from S seconds after the first frame, for N
 * seconds, every frame that is shown is also kept -- one pixel of every REC_STEP in each
 * direction, three bytes a pixel -- in a piece of memory of M megabytes (default 480, which
 * is 520 frames) that is left in place when the kernel returns to the loader. The loader
 * hands it to the host ("xl recording"), where tools/recording.py makes a video of it.
 *
 *   struct rec_header, then per frame: struct rec_frame, width * height pixels (R, G, B)
 *
 * Boot-arg rec_ring=1: when the memory is full the recording does not stop but goes on over its
 * oldest frames, so that what it holds at the end is the last of the run: for something that
 * happens once in a long session, the run is ended right after it (five fingers) and the frames
 * before it are there. The header ("RWREC003") says where the oldest frame is (frames are all
 * the same size, one after the other) and when the recording began, in the kernel's time, for the
 * frames to be matched with what the window server's per-frame lines (glframes=1,
 * userland/src/eagl.c) say. rec_step=N (2 to 8, default 3) keeps one pixel of every N instead of 3:
 * N = 4 holds 1.8 times as many frames, 6 four times. The memory is taken from the system's for the
 * whole run: 640 MB of it under a long session of applications had iOS killing processes for
 * memory, SpringBoard and the window server among them (two respring in one run); 256 did not.
 */
static TUNABLE(uint32_t, gRecSeconds, "rec_secs", 0);
static TUNABLE(uint32_t, gRecStart, "rec_start", 0);
static TUNABLE(uint32_t, gRecMegabytes, "rec_mb", 480);
static TUNABLE(uint32_t, gRecRing, "rec_ring", 0);
static TUNABLE(uint32_t, gRecStep, "rec_step", 3);
static TUNABLE(uint32_t, gDiff, "fb_diff", 0);
/*
 * Boot-arg fb_filter=0: the picture is scaled to the panel nearest neighbour, as it once was. The
 * iPhone's 1125 x 2436 on this panel's 1080 x 2400 is 45 columns and 36 rows fewer: nearest
 * neighbour leaves out every 25th column and every 67th row, and where one of them goes through a
 * letter or a slanting line, that is a step in it or a stroke a pixel thinner -- text and lines a
 * little crooked, here and there and never in the same places twice. By default every pixel of the
 * panel is worked out from the four of the picture around where it falls (bilinear).
 */
static TUNABLE(uint32_t, gFilter, "fb_filter", 1);
static TUNABLE(uint32_t, gRefreshHz, "fb_hz", kFBRefreshHz);
static TUNABLE(uint32_t, gOnTheBeat, "fb_beat", 1);
/*
 * Boot-arg fb_threads=N (1 to 8): so many processors scale a frame onto the panel together (see
 * drawRows()). Three by default: a frame is in the panel's memory 3 ms after its turn instead of 9
 * to 10 (the phone, 15 October; fb_threads=1 is how it was).
 */
static TUNABLE(uint32_t, gThreads, "fb_threads", 5);
#define SWAP_QUEUE              2                       /* frames that may wait for the panel at most (fb_queue) */
static TUNABLE(uint32_t, gQueue, "fb_queue", 1);
static inline unsigned
swapQueue(void)
{
	return gQueue >= 1 && gQueue <= SWAP_QUEUE ? gQueue : 1;
}
/*
 * Boot-arg touch_lat=1: a line for every swap handed over ("tl: s ID at US") and for every frame
 * put on the panel ("tl: v ID ready US shown US done US": the GPU done with it, its beat come, the
 * pixels in the panel's memory), in microseconds of mach_absolute_time, for measuring how long a
 * touch takes to show (tools/latency.py; the touch's own lines: bsd/dev/hakios.input.c).
 */
static TUNABLE(uint32_t, gTouchLat, "touch_lat", 0);

static inline uint64_t
micros(uint64_t absolute)
{
	uint64_t ns;

	absolutetime_to_nanoseconds(absolute, &ns);
	return ns / 1000;
}

static inline uint32_t
refreshHz(void)
{
	return gRefreshHz >= 1 && gRefreshHz <= 240 ? gRefreshHz : kFBRefreshHz;
}
static inline uint32_t
recStep(void)
{
	return gRecStep >= 2 && gRecStep <= 8 ? gRecStep : 3;
}
#define REC_STEP        recStep()

struct rec_header {
	char     magic[8];              /* "RWREC003" */
	uint32_t width, height;
	uint32_t frames;
	uint32_t oldest;                /* the place of the oldest frame (rec_ring; 0 until the memory has once been full) */
	uint64_t began;                 /* when the first frame was recorded, in nanoseconds of the kernel's time */
};
struct rec_frame {
	uint64_t nanoseconds;           /* since the first frame of the recording */
};

extern "C" uint64_t loader_recording[3];        /* { physical address, bytes, kernel address }: osfmk/arm64/loader_return.c */

static uint32_t
swapWord(const uint8_t * swap, unsigned offset)
{
	uint32_t value;

	memcpy(&value, swap + offset, sizeof(value));
	return value;
}

/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * */

struct RowJob;


/* ---- r8q (SM8250 / Samsung S6E3FC3_AMS646YD01) DSI0 CMD DMA Backlight & Sleep/Wake ---- */
extern "C" vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);

#define R8Q_DSI0_PA             0x0ae94000ULL
#define R8Q_BL_PKT_PA           0x9e300000ULL   /* last MB of cont_splash_region (0x9C000000..0x9E400000) */
#define R8Q_DSI_CTRL            0x004u
#define R8Q_DSI_STATUS0         0x008u          /* bit 2: CMD_MODE_MDP_BUSY */
#define R8Q_DSI_CMD_DMA_CTRL    0x03cu          /* bit 26: low power */
#define R8Q_DSI_DMA_CMD_OFFSET  0x048u
#define R8Q_DSI_DMA_CMD_LENGTH  0x04cu
#define R8Q_DSI_TRIG_CTRL       0x084u          /* bits 2:0: DMA trigger, 4 = SW */
#define R8Q_DSI_DMA_SW_TRIGGER  0x090u
#define R8Q_DSI_INT_CTRL        0x110u          /* bit 0: CMD_DMA_DONE (W1C) */

#define R8Q_BL_MIN              0x004u
#define R8Q_BL_MAX              0x3ffu
#define R8Q_BL_MIN_NITS         2u
#define R8Q_BL_MAX_NITS         500u

class IOMobileFramebuffer;

class AppleARMBacklight : public IOService
{
	OSDeclareDefaultStructors(AppleARMBacklight);
public:
	IOMobileFramebuffer * fFB;
	bool fNitsDone;
	void publish(uint32_t level);
	void publishNits(uint32_t level);
	void publishCalibration(void);
	virtual IOReturn setProperties(OSObject * properties) APPLE_KEXT_OVERRIDE;
};

class IOMobileFramebuffer : public IOService
{
	OSDeclareDefaultStructors(IOMobileFramebuffer);

public:
	IOLock *        fLock;
	uint8_t *       fBase;                  /* the boot framebuffer: the panel */
	uint8_t *       fBackBuffer;            /* cached RAM backbuffer for tear-free double buffering */
	IOBufferMemoryDescriptor * fBackBufferDesc;
	IOMemoryDescriptor * fDpuDesc;
	IOMemoryMap *   fDpuMap;
	volatile uint32_t * fDpuBase;
	uint32_t        fDpuIntfOff;
	uint32_t        fDpuMode;               /* 0=none, 1=video INTF_LINE_COUNT, 2=cmd INTF_TEAR */
	uint32_t        fDpuVTotal;
	char            fDpuSummary[512];
	bool            fDpuLogged;
	uint32_t        fDpuCtlOff;
	uint32_t        fDpuPipeOff[4];
	uint32_t        fDpuPipeDelta[4];
	uint32_t        fDpuPipeCount;
	uint32_t        fDpuFlushMask;
	bool            fDpuFlip;
	IOMemoryDescriptor * fFlipDesc0;
	IOMemoryMap *   fFlipMap0;
	IOMemoryDescriptor * fFlipDesc;
	IOMemoryMap *   fFlipMap;
	uint8_t *       fBuf[2];
	uint32_t        fBufPA[2];
	unsigned        fBackIdx;
	void            initSM8250DPU(void);
	void            waitHardwareVSync(void);
	uint32_t        fPanelWidth, fPanelHeight, fRowBytes;
	uint32_t        fWidth, fHeight;        /* the display as user space sees it */
	MiniIOSurface * fDefaultSurface;
	uint32_t        fSwapID;
	uint32_t        fSwapsShown;
	uint32_t        fLayersShown;           /* which layers the last swap had a surface in */
	bool            fGraphics;              /* the text console has been told to stop */
	/*
	 * A frame goes to the panel when the GPU is done with it: a thread of ours waits for that
	 * and copies it there, and whoever made the frame is back at the next one meanwhile. One
	 * frame waits at a time: the swap after it is held, in SwapEnd, until this one is being
	 * copied to the panel. Whoever draws is so at most two frames ahead of the panel, and
	 * needs a third surface to be that: CoreAnimation makes itself a new one for every frame.
	 * By default two frames may wait (boot-arg fb_queue=1: one, as before): CoreAnimation draws on a
	 * clock of its own, and a SwapEnd held past its next tick makes that tick late, the clock going
	 * on from there (rc.jobs.fps: 28% of the frames over 16.7 ms with two, 33% with one).
	 */
	IOLock *        fSwapLock;              /* around the next five */
	uint8_t         fSwap[SWAP_QUEUE][SWAP_SIZE];   /* the swaps on their way to the panel (fb_queue), from fSwapFirst on */
	MiniIOSurface * fSwapSurfaces[SWAP_QUEUE][SWAP_LAYERS]; /* ... their surfaces, held from SwapEnd on: their maker may let go of them */
	unsigned        fSwapFirst, fSwapsWaiting;
	/*
	 * ... and not whenever the GPU happens to be done, but on a beat of the refresh rate
	 * (boot-arg fb_beat=0: at once): frames then follow each other at an even pace whatever
	 * each took to draw, as long as there is one for every beat. The beat is this driver's own.
	 * (CoreAnimation does not go by the refresh notifications of this driver -- it never asks
	 * for them -- but by a clock of its own at the rate it reads here; and where the panel's
	 * scan is nobody can read: the display block's register clock is off.) It starts with a
	 * frame that comes later than a beat and a half after the one before -- the first after a
	 * pause, or every one of a renderer that does not keep up, the software one: such a frame
	 * is shown at once, a beat would only make it later still -- and gives way by an eighth of
	 * what a frame is early or late, so that frames are ready some six milliseconds before
	 * their beat: neither a slow one nor a quick one then lands on the wrong side of it.
	 */
	uint64_t        fBeat;                  /* the beat the last frame was shown on */
	uint64_t        fReady;                 /* when the last frame was ready to be shown */
	uint32_t        fStatOnBeat;            /* frames that waited for a refresh, and for how long together */
	uint64_t        fStatBeatWait;
	uint32_t        fStatSurfaces[8];       /* the first different surfaces the bottom layer was given */
	uint32_t        fStatHeld, fStatLost;   /* swaps that waited for the one before; that gave up waiting */
	uint64_t        fSwapTime;              /* when the last swap was handed over */
	uint32_t        fStatSwapsLate;         /* swaps that came more than a refresh and a quarter after the one before (and no pause) */
	uint64_t        fStatWaiting;           /* how long frames waited for the GPU here */
	/* how the display is doing: frames and time spent drawing them here since fStatSince */
	uint32_t        fStatFrames;
	uint64_t        fStatSince, fStatDrawing;
	/* ... and how evenly: the time from each frame to the next, counted by the millisecond (the last count: longer) */
	uint64_t        fLastFrame;
	uint32_t        fFrameTimes[FRAME_TIMES + 1], fFramePauses, fFrameLongest;
	/* boot-arg fb_diff=1: which pixels of the panel each frame changed (it costs: the panel's memory is slow to read) */
	bool            fDiff;
	uint64_t        fDiffPixels;
	uint32_t        fDiffLeft, fDiffTop, fDiffRight, fDiffBottom;
	/* the screen recording, if one was asked for */
	uint32_t *      fColumn;                /* drawLayer(): source column for every panel column */
	uint16_t *      fColumnWeight;          /* ... with fb_filter: how much of the column after it, of 256 */
	uint32_t *      fBlendRow;              /* ... and a row of the picture blended from two (fBlendRowSize pixels) */
	uint32_t        fBlendRowSize;
	uint8_t *       fRecBase;
	uint64_t        fRecSize, fRecUsed;
	uint64_t        fFirstFrame, fRecFirst; /* when the first frame was shown, and the first recorded */
	bool            fRecDone;
	bool            fRecWrapped;            /* (rec_ring) the memory has been full once: frames go over the oldest */

	/* r8q DSI0 backlight & panel power */
	volatile uint8_t *  fDsi;
	volatile uint32_t * fBlPkt;
	IOLock *            fBlLock;
	IOLock *            fDsiLock;
	uint32_t            fBlWant, fBlHave;
	uint32_t            fBlFails;
	bool                fBlReq;
	bool                fBlBctrlSent;
	bool                fBlSvc;
	bool                fSlpWant, fSlpHave;
	AppleARMBacklight * fBacklight;

	bool dsiSend(const uint8_t * pkt, uint32_t size);
	bool dsiLong(uint8_t type, const uint8_t * payload, uint32_t len);
	bool dsiDcs(const uint8_t * payload, uint32_t len);
	void blInit(void);
	void blSet(uint32_t level);
	void blPower(bool on);
	static void blLoop(void * arg);
	virtual IOReturn setProperties(OSObject * properties) APPLE_KEXT_OVERRIDE;

	virtual bool start(IOService * provider) APPLE_KEXT_OVERRIDE;
	void publishModes(void);
	MiniIOSurface * defaultSurface(void);
	void present(const uint8_t * swap);
	void show(const uint8_t * swap, MiniIOSurface ** surfaces);
	void presenter(void);
	static void presenterMain(void * self, wait_result_t result);
	void reportFrameTimes(void);
	void drawLayer(MiniIOSurface * s, const int32_t * src, const int32_t * dst);
	void drawRows(const struct RowJob * job, int32_t y0, int32_t y1, uint32_t * blendRow);
	static void helperMain(void * self, wait_result_t result);
	/* the scaling shared out (fb_threads): fThreads drawers, the presenter and fThreads - 1 helpers */
	unsigned        fThreads;
	IOLock *        fHelperLock;
	const struct RowJob * fHelperJob;
	uint64_t        fHelperGeneration;
	unsigned        fHelpersBusy, fHelpersStarted;
	uint32_t *      fHelperBlend[7];
	void record(MiniIOSurface * s);
};

OSDefineMetaClassAndStructors(IOMobileFramebuffer, IOService);

static void
setNumber(OSDictionary * dict, const char * key, uint64_t value)
{
	OSNumber * n = OSNumber::withNumber(value, 32);

	if (n != NULL) {
		dict->setObject(key, n);
		n->release();
	}
}

/*
 * The modes of the display, the way CoreAnimation reads them (the properties TimingElements
 * and ColorElements; without a mode it draws nothing). One timing, the panel's size at
 * 60 Hz (boot-arg fb_hz=N: at N), with one colour mode, 8-bit RGB. The identifiers are what "the current mode"
 * (block 0x40) answers with.
 */
#define kFBTimingID     1
#define kFBColorID      1

void
IOMobileFramebuffer::publishModes(void)
{
	OSDictionary * timing = OSDictionary::withCapacity(8);
	OSDictionary * horizontal = OSDictionary::withCapacity(4);
	OSDictionary * vertical = OSDictionary::withCapacity(4);
	OSDictionary * color = OSDictionary::withCapacity(8);
	OSArray * timings = OSArray::withCapacity(1);
	OSArray * colors = OSArray::withCapacity(1);
	const uint32_t rate = refreshHz() << 16;                /* 16.16 fixed point */

	if (timing == NULL || horizontal == NULL || vertical == NULL || color == NULL || timings == NULL || colors == NULL) {
		return;
	}
	setNumber(color, "ID", kFBColorID);
	setNumber(color, "PixelEncoding", 0);                   /* RGB 4:4:4 */
	setNumber(color, "Depth", 8);
	setNumber(color, "Colorimetry", 1);
	setNumber(color, "EOTF", 1);
	setNumber(color, "DynamicRange", 0);
	setNumber(color, "Score", 1);
	color->setObject("IsVirtual", kOSBooleanFalse);
	colors->setObject(color);

	setNumber(horizontal, "Active", fWidth);
	setNumber(horizontal, "Total", fWidth);
	setNumber(horizontal, "SyncRate", rate);
	setNumber(horizontal, "PreciseSyncRate", rate);
	setNumber(vertical, "Active", fHeight);
	setNumber(vertical, "Total", fHeight);
	setNumber(vertical, "SyncRate", rate);
	setNumber(vertical, "PreciseSyncRate", rate);
	setNumber(timing, "ID", kFBTimingID);
	setNumber(timing, "Score", 1);
	timing->setObject("IsVirtual", kOSBooleanFalse);
	timing->setObject("IsOverscanned", kOSBooleanFalse);
	timing->setObject("HorizontalAttributes", horizontal);
	timing->setObject("VerticalAttributes", vertical);
	timing->setObject("ColorModes", colors);
	timings->setObject(timing);

	setProperty("TimingElements", timings);
	setProperty("ColorElements", colors);
	OSSafeReleaseNULL(timings);
	OSSafeReleaseNULL(colors);
	OSSafeReleaseNULL(timing);
	OSSafeReleaseNULL(horizontal);
	OSSafeReleaseNULL(vertical);
	OSSafeReleaseNULL(color);
}

bool
IOMobileFramebuffer::start(IOService * provider)
{
	thread_t thread;

	if (!IOService::start(provider)) {
		return false;
	}
	if (vinfo.v_baseaddr == 0 || vinfo.v_width == 0 || vinfo.v_height == 0 || vinfo.v_depth != 32) {
		IOLog("MiniIOMobileFramebuffer: no usable boot framebuffer (%ux%u, depth %u)\n", vinfo.v_width, vinfo.v_height,
		    vinfo.v_depth);
		return false;
	}
	fLock = IOLockAlloc();
	fSwapLock = IOLockAlloc();
	if (kernel_thread_start(&IOMobileFramebuffer::presenterMain, this, &thread) != KERN_SUCCESS) {
		IOLog("MiniIOMobileFramebuffer: no thread to put frames on the panel with\n");
		return false;
	}
	thread_set_thread_name(thread, "frames to the panel");
	thread_deallocate(thread);
	fThreads = gThreads >= 1 && gThreads <= 8 ? gThreads : 1;
	fHelperLock = IOLockAlloc();
	for (unsigned i = 0; i + 1 < fThreads; i++) {
		if (kernel_thread_start(&IOMobileFramebuffer::helperMain, this, &thread) != KERN_SUCCESS) {
			fThreads = i + 1;
			break;
		}
		thread_set_thread_name(thread, "frames to the panel: a helper");
		thread_deallocate(thread);
	}
	fBase = (uint8_t *) vinfo.v_baseaddr;
	fPanelWidth = vinfo.v_width;
	fPanelHeight = vinfo.v_height;
	fRowBytes = vinfo.v_rowbytes;
	fWidth = gFBWidth ? gFBWidth : fPanelWidth;
	fHeight = gFBHeight ? gFBHeight : fPanelHeight;
	if (gFBScale != 0 && gFBScale != kFBDefaultScale) {
		static const char * const places[][2] = { { "/chosen", "display-scale" }, { "/product", "artwork-scale-factor" } };
		uint32_t scale = gFBScale;

		fWidth = kFBPointsWide * scale;
		fHeight = kFBPointsHigh * scale;
		/* what the loader's device tree says about the scale is where MobileGestalt has it from */
		for (unsigned i = 0; i < sizeof(places) / sizeof(places[0]); i++) {
			IORegistryEntry * node = IORegistryEntry::fromPath(places[i][0], gIODTPlane);

			if (node != NULL) {
				node->setProperty(places[i][1], &scale, sizeof(scale));
				node->release();
			}
		}
	}
	fColumn = IONewZero(uint32_t, fPanelWidth);
	fColumnWeight = IONewZero(uint16_t, fPanelWidth);
	fDiff = gDiff != 0;
	fDiffLeft = fDiffTop = ~0u;
	{
		vm_size_t bbSize = (vm_size_t) fPanelHeight * fRowBytes;
		IOBufferMemoryDescriptor * bb = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, kIODirectionInOut, bbSize, 64);
		if (bb != NULL) {
			fBackBufferDesc = bb;
			fBackBuffer = (uint8_t *) bb->getBytesNoCopy();
			bzero(fBackBuffer, bbSize);
			IOLog("MiniIOMobileFramebuffer: allocated %u KB RAM backbuffer\n", (unsigned)(bbSize >> 10));
		}
	}
	initSM8250DPU();
	IOLog("MiniIOMobileFramebuffer: display %ux%u on a panel of %ux%u (%u bytes per row)\n", fWidth, fHeight,
	    fPanelWidth, fPanelHeight, fRowBytes);

	if (gRecSeconds != 0) {
		/* one piece of physical memory: the loader will send it over USB as it lies */
		IOBufferMemoryDescriptor * memory = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task,
		    kIODirectionInOut | kIOMemoryPhysicallyContiguous, (mach_vm_size_t) gRecMegabytes << 20, ~0ULL);

		if (memory != NULL) {
			struct rec_header * header = (struct rec_header *) memory->getBytesNoCopy();

			fRecBase = (uint8_t *) header;
			fRecSize = (uint64_t) gRecMegabytes << 20;
			fRecUsed = sizeof(*header);
			bzero(header, sizeof(*header));
			memcpy(header->magic, "RWREC003", 8);
			header->width = fWidth / REC_STEP;
			header->height = fHeight / REC_STEP;
			loader_recording[0] = memory->getPhysicalSegment(0, NULL);
			loader_recording[1] = fRecUsed;
			loader_recording[2] = (uint64_t) (uintptr_t) fRecBase;
			IOLog("MiniIOMobileFramebuffer: recording %u s of the screen at %ux%u from second %u, into %u MB at %#llx%s\n",
			    gRecSeconds, header->width, header->height, gRecStart, gRecMegabytes, loader_recording[0],
			    gRecRing ? ", the last of it kept (rec_ring)" : "");
		} else {
			IOLog("MiniIOMobileFramebuffer: no memory for a recording of %u MB\n", gRecMegabytes);
		}
	}

	setProperty(kIOUserClientClassKey, "IOMobileFramebufferUserClient");
	/* for who draws with the GPU (userland/src/eagl.c): a frame need not be waited for before it is handed over */
	setProperty("HakiosWaitsForGPU", kOSBooleanTrue);
	publishModes();
	setName("disp0");
	registerService();
	blInit();
	return true;
}

/* Keep a small copy of the frame that is about to be shown (the surface is the whole screen). */
void
IOMobileFramebuffer::record(MiniIOSurface * s)
{
	struct rec_header * header = (struct rec_header *) fRecBase;
	uint64_t now = mach_absolute_time(), since_first, since_start = 0, frame_size;
	struct rec_frame * frame;
	uint8_t * to;

	if (fFirstFrame == 0) {
		fFirstFrame = now;
	}
	if (fRecBase == NULL || fRecDone || s->info.width < fWidth || s->info.height < fHeight) {
		return;
	}
	absolutetime_to_nanoseconds(now - fFirstFrame, &since_first);
	if (since_first < (uint64_t) gRecStart * NSEC_PER_SEC) {
		return;
	}
	if (fRecFirst == 0) {
		uint64_t began;

		fRecFirst = now;
		absolutetime_to_nanoseconds(now, &began);
		header->began = began;
		IOLog("MiniIOMobileFramebuffer: the recording begins at %llu.%03llu s of the kernel's time (mach_absolute_time)\n",
		    began / NSEC_PER_SEC, began / NSEC_PER_MSEC % 1000);
	}
	absolutetime_to_nanoseconds(now - fRecFirst, &since_start);
	frame_size = sizeof(*frame) + (uint64_t) header->width * header->height * 3;
	if (since_start > (uint64_t) gRecSeconds * NSEC_PER_SEC || (fRecUsed + frame_size > fRecSize && !gRecRing)) {
		fRecDone = true;
		IOLog("MiniIOMobileFramebuffer: recording finished: %u frames, %llu MB\n", header->frames, fRecUsed >> 20);
		return;
	}
	if (fRecUsed + frame_size > fRecSize) {
		/* (rec_ring) round again: over the oldest, which is the next one */
		fRecUsed = sizeof(*header);
		fRecWrapped = true;
	}
	frame = (struct rec_frame *) (fRecBase + fRecUsed);
	frame->nanoseconds = since_start;
	to = (uint8_t *) (frame + 1);
	for (uint32_t y = 0; y < header->height; y++) {
		const uint32_t * from = (const uint32_t *) (s->pixels() + (size_t) (y * REC_STEP + 1) * s->info.bytesPerRow);

		for (uint32_t x = 0; x < header->width; x++) {
			uint32_t pixel = from[x * REC_STEP + 1];        /* B G R A in memory */

			*to++ = (uint8_t) (pixel >> 16);
			*to++ = (uint8_t) (pixel >> 8);
			*to++ = (uint8_t) pixel;
		}
	}
	fRecUsed += frame_size;
	if (!fRecWrapped) {
		header->frames++;
		loader_recording[1] = fRecUsed;
	} else {
		/* the memory full of frames: all of them are handed over, from the one after this */
		header->oldest = (uint32_t) ((fRecUsed - sizeof(*header)) / frame_size);
		if (header->oldest >= header->frames) {
			header->oldest = 0;
		}
		loader_recording[1] = sizeof(*header) + (uint64_t) header->frames * frame_size;
	}
}

MiniIOSurface *
IOMobileFramebuffer::defaultSurface(void)
{
	IOLockLock(fLock);
	if (fDefaultSurface == NULL) {
		fDefaultSurface = MiniIOSurfaceCreateSimple(fWidth, fHeight, FOURCC('B', 'G', 'R', 'A'));
	}
	IOLockUnlock(fLock);
	return fDefaultSurface;
}

/*
 * Two pixels mixed: `w` of 256 of the second. Two of the four channels at a time, in one word.
 */
static inline uint32_t
blend(uint32_t a, uint32_t b, uint32_t w)
{
	uint32_t rb = ((a & 0xff00ff) * (256 - w) + (b & 0xff00ff) * w) >> 8 & 0xff00ff;
	uint32_t ga = ((a >> 8 & 0xff00ff) * (256 - w) + (b >> 8 & 0xff00ff) * w) & 0xff00ff00;

	return rb | ga;
}

/*
 * Where the middle of the `i`th of `out` pixels falls among `in` of them, in 256ths of a pixel,
 * kept within the first and the last.
 */
static inline int64_t
sample_at(int64_t i, int64_t in, int64_t out)
{
	int64_t at = ((2 * i + 1) * in - out) * 128 / out;

	return at < 0 ? 0 : at > (in - 1) * 256 ? (in - 1) * 256 : at;
}

/*
 * The rows of one layer, from `y0` to `y1` (panel rows), as drawLayer() has worked them out:
 * scaling a whole frame takes one processor some 9 ms, so with boot-arg fb_threads=N it is shared
 * out between N of them, each with rows of its own and a row of blending of its own.
 */
struct RowJob {
	const uint8_t * pixels;
	uint32_t        stride;
	int32_t         sx, sy, sw, sh, px0, py0, px1, py1, cx0, cx1;
	bool            filter, unscaled, blit;
};

void
IOMobileFramebuffer::drawRows(const RowJob * job, int32_t y0, int32_t y1, uint32_t * blendRow)
{
	if (job->blit) {
		if (y0 < 0) y0 = 0;
		if ((uint32_t) y1 > fPanelHeight) y1 = (int32_t) fPanelHeight;
		if (y1 > y0) {
			size_t off = (size_t) y0 * fRowBytes;
			size_t len = (size_t) (y1 - y0) * fRowBytes;
			memcpy(fBase + off, fBackBuffer + off, len);
		}
		return;
	}
	const uint8_t * pixels = job->pixels;
	uint32_t stride = job->stride;
	int32_t sx = job->sx, sy = job->sy, sw = job->sw, sh = job->sh;
	int32_t px0 = job->px0, py0 = job->py0, px1 = job->px1, py1 = job->py1, cx0 = job->cx0, cx1 = job->cx1;
	bool filter = job->filter;

	for (int32_t y = y0; y < y1; y++) {
		const uint32_t * from;
		uint32_t * to;

		if (y < 0 || (uint32_t) y >= fPanelHeight) {
			continue;
		}
		to = (uint32_t *) ((fDpuFlip ? fBuf[fBackIdx] : (fBackBuffer ? fBackBuffer : fBase)) + (size_t) y * fRowBytes);
		if (job->unscaled) {
			/* not scaled at all */
			memcpy(to + px0, pixels + (size_t) (sy + y - py0) * stride + (size_t) sx * 4, (size_t) sw * 4);
			continue;
		}
		if (filter) {
			int64_t at = sample_at(y - py0, sh, py1 - py0);
			uint32_t row = (uint32_t) (at >> 8), weight = (uint32_t) (at & 255);
			const uint32_t * upper = (const uint32_t *) (pixels + (size_t) (sy + row) * stride) + sx;

			if (weight == 0 || row + 1 >= (uint32_t) sh) {
				from = upper;
			} else {
				const uint32_t * lower = (const uint32_t *) (pixels + (size_t) (sy + row + 1) * stride) + sx;
				uint32_t first = fColumn[cx0], last = fColumn[cx1 - 1] + 1 < (uint32_t) sw ? fColumn[cx1 - 1] + 1 : fColumn[cx1 - 1];

				uint32_t * __restrict mixed = blendRow;

				for (uint32_t c = first; c <= last; c++) {
					uint32_t a = upper[c], b = lower[c];

					mixed[c] = a == b ? a : blend(a, b, weight);           /* (most of a screen is the same as next to it) */
				}
				from = blendRow;
			}
		} else {
			from = (const uint32_t *) (pixels + (size_t) (sy + (int64_t) (y - py0) * sh / (py1 - py0)) * stride);
		}
		if (fDiff) {
			for (int32_t x = cx0; x < cx1; x++) {
				uint32_t value = filter ? blend(from[fColumn[x]], from[fColumn[x] + (fColumnWeight[x] != 0)], fColumnWeight[x]) :
				    from[fColumn[x]];

				if (to[x] != value) {
					fDiffPixels++;
					fDiffLeft = (uint32_t) x < fDiffLeft ? (uint32_t) x : fDiffLeft;
					fDiffRight = (uint32_t) x > fDiffRight ? (uint32_t) x : fDiffRight;
					fDiffTop = (uint32_t) y < fDiffTop ? (uint32_t) y : fDiffTop;
					fDiffBottom = (uint32_t) y > fDiffBottom ? (uint32_t) y : fDiffBottom;
				}
			}
		}
		if (filter) {
			const uint32_t * __restrict column = fColumn + cx0;
			const uint16_t * __restrict weights = fColumnWeight + cx0;
			uint32_t * __restrict out = to + cx0;

			for (uint32_t i = 0, n = (uint32_t) (cx1 - cx0); i < n; i++) {
				uint32_t c = column[i], w = weights[i], a = from[c];

				out[i] = w == 0 || a == from[c + 1] ? a : blend(a, from[c + 1], w);
			}
		} else {
			for (int32_t x = cx0; x < cx1; x++) {
				to[x] = from[fColumn[x]];
			}
		}
	}
}

/* A helper of the scaling (fb_threads): waits for rows to do, does them, says so. */
void
IOMobileFramebuffer::helperMain(void * self, wait_result_t result __unused)
{
	IOMobileFramebuffer * fb = (IOMobileFramebuffer *) self;
	unsigned index;
	uint64_t done = 0;

	IOLockLock(fb->fHelperLock);
	index = fb->fHelpersStarted++;
	IOLockUnlock(fb->fHelperLock);
	for (;;) {
		const RowJob * job;
		int32_t rows, y0, y1;
		uint32_t * blend;

		IOLockLock(fb->fHelperLock);
		while (fb->fHelperGeneration == done) {
			IOLockSleep(fb->fHelperLock, &fb->fHelperGeneration, THREAD_UNINT);
		}
		done = fb->fHelperGeneration;
		job = fb->fHelperJob;
		IOLockUnlock(fb->fHelperLock);
		/* share index + 1 of fThreads (the presenter takes share 0) */
		rows = job->py1 - job->py0;
		y0 = job->py0 + (int32_t) ((int64_t) rows * (index + 1) / fb->fThreads);
		y1 = job->py0 + (int32_t) ((int64_t) rows * (index + 2) / fb->fThreads);
		blend = fb->fHelperBlend[index];
		fb->drawRows(job, y0, y1, blend);
		IOLockLock(fb->fHelperLock);
		fb->fHelpersBusy--;
		if (fb->fHelpersBusy == 0) {
			IOLockWakeup(fb->fHelperLock, &fb->fHelpersBusy, true);
		}
		IOLockUnlock(fb->fHelperLock);
	}
}

/*
 * Put a rectangle of a 32-bit surface on the screen. `dst` is in display coordinates; the
 * panel may be of another size, and the layer itself may be scaled: both are done in one
 * step, bilinear (or nearest neighbour: fb_filter=0).
 */
void
IOMobileFramebuffer::drawLayer(MiniIOSurface * s, const int32_t * src, const int32_t * dst)
{
	int32_t sx = src[0], sy = src[1], sw = src[2], sh = src[3];
	int32_t dx = dst[0], dy = dst[1], dw = dst[2], dh = dst[3];
	int32_t px0, py0, px1, py1, cx0, cx1;
	bool filter = gFilter != 0;
	RowJob job;

	if (sw <= 0 || sh <= 0) {
		sx = sy = 0;
		sw = (int32_t) s->info.width;
		sh = (int32_t) s->info.height;
	}
	if (dw <= 0 || dh <= 0) {
		dx = dy = 0;
		dw = (int32_t) fWidth;
		dh = (int32_t) fHeight;
	}
	if (sx < 0 || sy < 0 || (uint32_t) (sx + sw) > s->info.width || (uint32_t) (sy + sh) > s->info.height) {
		return;
	}
	/* the rectangle on the panel */
	px0 = (int32_t) ((int64_t) dx * fPanelWidth / fWidth);
	py0 = (int32_t) ((int64_t) dy * fPanelHeight / fHeight);
	px1 = (int32_t) ((int64_t) (dx + dw) * fPanelWidth / fWidth);
	py1 = (int32_t) ((int64_t) (dy + dh) * fPanelHeight / fHeight);
	if (px1 <= px0 || py1 <= py0) {
		return;
	}
	/* (blending, a row of the picture mixed from two: room for it, for every one who draws rows) */
	if (filter && fBlendRowSize < (uint32_t) sw) {
		if (fBlendRow != NULL) {
			IODelete(fBlendRow, uint32_t, fBlendRowSize);
		}
		for (unsigned i = 0; i + 1 < fThreads; i++) {
			if (fHelperBlend[i] != NULL) {
				IODelete(fHelperBlend[i], uint32_t, fBlendRowSize);
			}
		}
		fBlendRowSize = (uint32_t) sw;
		fBlendRow = IONew(uint32_t, fBlendRowSize);
		for (unsigned i = 0; i + 1 < fThreads; i++) {
			fHelperBlend[i] = IONew(uint32_t, fBlendRowSize);
			if (fHelperBlend[i] == NULL && fBlendRow != NULL) {
				IODelete(fBlendRow, uint32_t, fBlendRowSize);
				fBlendRow = NULL;
			}
		}
		if (fBlendRow == NULL) {
			fBlendRowSize = 0;
		}
	}
	filter = filter && fBlendRow != NULL;
	/* which pixel of a source row each pixel of a panel row takes: worked out once, not 2.6 million times */
	cx0 = px0 < 0 ? 0 : px0;
	cx1 = (uint32_t) px1 > fPanelWidth ? (int32_t) fPanelWidth : px1;
	for (int32_t x = cx0; x < cx1; x++) {
		if (filter) {
			int64_t at = sample_at(x - px0, sw, px1 - px0);

			fColumn[x] = (uint32_t) (at >> 8);              /* (in the blended row: from sx on) */
			fColumnWeight[x] = (uint16_t) (fColumn[x] + 1 < (uint32_t) sw ? at & 255 : 0);
		} else {
			fColumn[x] = (uint32_t) (sx + (int64_t) (x - px0) * sw / (px1 - px0));
		}
	}
	job.pixels = s->pixels();
	job.stride = s->info.bytesPerRow;
	job.sx = sx;
	job.sy = sy;
	job.sw = sw;
	job.sh = sh;
	job.px0 = px0;
	job.py0 = py0;
	job.px1 = px1;
	job.py1 = py1;
	job.cx0 = cx0;
	job.cx1 = cx1;
	job.filter = filter;
	job.unscaled = px1 - px0 == sw && py1 - py0 == sh && px0 >= 0 && (uint32_t) px1 <= fPanelWidth;
	job.blit = false;
	if (fThreads <= 1 || fDiff || fHelpersStarted + 1 < fThreads) {
		drawRows(&job, py0, py1, fBlendRow);
		return;
	}
	/* shared out: the helpers take their rows, this thread the first share, then waits for them */
	IOLockLock(fHelperLock);
	fHelperJob = &job;
	fHelpersBusy = fThreads - 1;
	fHelperGeneration++;
	IOLockWakeup(fHelperLock, &fHelperGeneration, false);
	IOLockUnlock(fHelperLock);
	drawRows(&job, py0, py0 + (int32_t) ((int64_t) (py1 - py0) / fThreads), fBlendRow);
	IOLockLock(fHelperLock);
	while (fHelpersBusy != 0) {
		IOLockSleep(fHelperLock, &fHelpersBusy, THREAD_UNINT);
	}
	IOLockUnlock(fHelperLock);
}

/*
 * How evenly the frames of the last seconds came: how many followed the one before within the
 * time of one refresh at 120, 60, 40 and 30 a second, and the times half and 95 in 100 of them
 * stayed under. With the lock held.
 */
void
IOMobileFramebuffer::reportFrameTimes(void)
{
	static const uint32_t limits[] = { 10, 18, 26, 35, FRAME_TIMES + 1 };
	uint32_t within[sizeof(limits) / sizeof(limits[0])] = { 0 }, total = 0, sum = 0, half = 0, most = 0;

	for (uint32_t ms = 0; ms <= FRAME_TIMES; ms++) {
		for (uint32_t i = 0; i < sizeof(limits) / sizeof(limits[0]); i++) {
			if (ms < limits[i]) {
				within[i] += fFrameTimes[ms];
				break;
			}
		}
		total += fFrameTimes[ms];
	}
	for (uint32_t ms = 0; ms <= FRAME_TIMES && total != 0; ms++) {
		sum += fFrameTimes[ms];
		if (half == 0 && 2 * sum >= total) {
			half = ms + 1;
		}
		if (most == 0 && 100 * sum >= 95 * total) {
			most = ms + 1;
		}
	}
	if (total != 0) {
		IOLog("MiniIOMobileFramebuffer: from one frame to the next: %u times under 10 ms, %u under 18, %u under 26, %u under 35, "
		    "%u longer (the longest %u ms); half under %u ms, 95 in 100 under %u ms; %u pauses\n", within[0], within[1],
		    within[2], within[3], within[4], fFrameLongest, half, most, fFramePauses);
	}
	bzero(fFrameTimes, sizeof(fFrameTimes));
	fFramePauses = fFrameLongest = 0;
}


void
IOMobileFramebuffer::initSM8250DPU(void)
{
	size_t pos = 0;
	fDpuSummary[0] = '\0';
	/* SM8250 (kona): MDSS_BASE=0x0AE00000, MDP_BASE=0x0AE01000 */
	fDpuDesc = IOMemoryDescriptor::withPhysicalAddress(0x0AE00000ULL, 0x80000, kIODirectionInOut);
	if (fDpuDesc == NULL) { snprintf(fDpuSummary, sizeof(fDpuSummary), "dpu: desc failed\n"); return; }
	fDpuMap = fDpuDesc->map(kIOMapInhibitCache);
	if (fDpuMap == NULL) { snprintf(fDpuSummary, sizeof(fDpuSummary), "dpu: map failed\n"); return; }
	volatile uint32_t * mdss = (volatile uint32_t *) fDpuMap->getVirtualAddress();
	uint32_t hw_ver = mdss[0];
	fDpuBase = mdss + (0x1000u >> 2);
	pos += (size_t) snprintf(fDpuSummary + pos, sizeof(fDpuSummary) - pos, "dpu: hw=0x%08x", hw_ver);
	if ((hw_ver >> 28) != 6u) { pos += (size_t) snprintf(fDpuSummary + pos, sizeof(fDpuSummary) - pos, " skip\n"); return; }

	/* Discover ALL SSPPs pointing into 0x9C000000..0x9CFFFFFF (e.g. split-LM VIG0 left + VIG1 right) */
	static const uint32_t sspp_offs[8] = { 0x04000, 0x06000, 0x08000, 0x0A000, 0x24000, 0x26000, 0x28000, 0x2A000 };
	static const uint32_t sspp_bits[8] = { 1u<<0,   1u<<1,   1u<<2,   1u<<18,  1u<<11,  1u<<12,  1u<<24,  1u<<25  };
	static const char *   sspp_name[8] = { "VIG0",  "VIG1",  "VIG2",  "VIG3",  "DMA0",  "DMA1",  "DMA2",  "DMA3"  };
	fDpuPipeCount = 0;
	fDpuFlushMask = 0;
	for (unsigned i = 0; i < 8; i++) {
		uint32_t addr = fDpuBase[(sspp_offs[i] + 0x14u) >> 2];
		if (addr >= 0x9C000000u && addr < 0x9CA00000u && fDpuPipeCount < 4) {
			fDpuPipeOff[fDpuPipeCount] = sspp_offs[i];
			fDpuPipeDelta[fDpuPipeCount] = addr - 0x9C000000u;
			fDpuPipeCount++;
			fDpuFlushMask |= sspp_bits[i];
			pos += (size_t) snprintf(fDpuSummary + pos, sizeof(fDpuSummary) - pos, " %s=0x%08x", sspp_name[i], addr);
		}
	}

	uint32_t ctl_found = 0;
	for (unsigned i = 0; i < 6; i++) {
		uint32_t coff = 0x1000u + i * 0x200u;
		uint32_t l0 = fDpuBase[(coff + 0x000u) >> 2];
		uint32_t act = fDpuBase[(coff + 0x0F4u) >> 2];
		if (l0 != 0 || act != 0) {
			ctl_found = coff;
			pos += (size_t) snprintf(fDpuSummary + pos, sizeof(fDpuSummary) - pos, " CTL%u", i);
			break;
		}
	}

	if (fDpuPipeCount > 0 && fDpuFlushMask != 0 && ctl_found != 0) {
		uint64_t t0 = mach_absolute_time(), tlim, dt_ns;
		nanoseconds_to_absolutetime(25 * NSEC_PER_MSEC, &tlim);
		fDpuBase[(ctl_found + 0x018u) >> 2] = fDpuFlushMask;
		bool cleared = false;
		while (mach_absolute_time() - t0 < tlim) {
			if ((fDpuBase[(ctl_found + 0x018u) >> 2] & fDpuFlushMask) == 0) { cleared = true; break; }
			delay_for_interval(100, NSEC_PER_USEC);
		}
		absolutetime_to_nanoseconds(mach_absolute_time() - t0, &dt_ns);
		pos += (size_t) snprintf(fDpuSummary + pos, sizeof(fDpuSummary) - pos, " fl=0x%x/%s(%lluus)",
		    fDpuFlushMask, cleared ? "OK" : "TO", dt_ns / 1000);
		if (cleared) {
			size_t fbBytes = (size_t) fPanelHeight * fRowBytes;
			fFlipDesc0 = IOMemoryDescriptor::withPhysicalAddress(0x9C000000ULL, fbBytes, kIODirectionInOut);
			if (fFlipDesc0 != NULL) fFlipMap0 = fFlipDesc0->map(kIOMapWriteCombineCache);
			fFlipDesc = IOMemoryDescriptor::withPhysicalAddress(0x9CA00000ULL, fbBytes, kIODirectionInOut);
			if (fFlipDesc != NULL) fFlipMap = fFlipDesc->map(kIOMapWriteCombineCache);
			if (fFlipMap0 != NULL && fFlipMap != NULL) {
				fBuf[0] = (uint8_t *) fFlipMap0->getVirtualAddress();
				fBuf[1] = (uint8_t *) fFlipMap->getVirtualAddress();
				fBufPA[0] = 0x9C000000u;
				fBufPA[1] = 0x9CA00000u;
				fBackIdx = 1;
				fDpuCtlOff = ctl_found;
				fDpuFlip = true;
				fDpuMode = 3;
				bzero(fBuf[1], fbBytes);
				pos += (size_t) snprintf(fDpuSummary + pos, sizeof(fDpuSummary) - pos, " FLIP(%u)=ON", fDpuPipeCount);
			}
		}
	}
	pos += (size_t) snprintf(fDpuSummary + pos, sizeof(fDpuSummary) - pos, "\n");
}

void
IOMobileFramebuffer::waitHardwareVSync(void)
{
	if (fDpuBase == NULL || fDpuMode == 0) {
		return;
	}
	uint64_t start = mach_absolute_time(), limit;
	nanoseconds_to_absolutetime(18 * NSEC_PER_MSEC, &limit);
	if (fDpuMode == 1) {
		/* Wait until scanout enters bottom blanking porch (line >= fPanelHeight - 60 or < 32) */
		uint32_t lc = fDpuBase[(fDpuIntfOff + 0x0B0) >> 2];
		if (lc >= fPanelHeight - 60u || lc < 32u) {
			return;
		}
		while (mach_absolute_time() - start < limit) {
			lc = fDpuBase[(fDpuIntfOff + 0x0B0) >> 2];
			if (lc >= fPanelHeight - 60u || lc < 32u) {
				return;
			}
			delay_for_interval(150, NSEC_PER_USEC);
		}
	} else if (fDpuMode == 2) {
		uint32_t lc = fDpuBase[(fDpuIntfOff + 0x294) >> 2] & 0xFFFFu;
		if (lc >= fPanelHeight - 60u || lc < 32u) {
			return;
		}
		while (mach_absolute_time() - start < limit) {
			lc = fDpuBase[(fDpuIntfOff + 0x294) >> 2] & 0xFFFFu;
			if (lc >= fPanelHeight - 60u || lc < 32u) {
				return;
			}
			delay_for_interval(150, NSEC_PER_USEC);
		}
	}
}

/* SwapEnd: the swap is handed to the thread that puts frames on the panel, as soon as that has no other waiting. */
void
IOMobileFramebuffer::present(const uint8_t * swap)
{
	AbsoluteTime deadline;

	uint64_t now = mach_absolute_time(), period, pause;

	/* (a frame that is late on the panel was late here already, or it was not: for telling whose it is) */
	nanoseconds_to_absolutetime(NSEC_PER_SEC / refreshHz() * 5 / 4, &period);
	nanoseconds_to_absolutetime(FRAME_PAUSE * NSEC_PER_MSEC, &pause);
	clock_interval_to_deadline(SWAP_HELD_MS, kMillisecondScale, &deadline);
	if (gTouchLat) {
		hakios_tl("tl: s %u at %llu\n", swapWord(swap, SWAP_ID), micros(now));
	}
	IOLockLock(fSwapLock);
	fStatSwapsLate += fSwapTime != 0 && now - fSwapTime > period && now - fSwapTime < pause;
	fSwapTime = now;
	fStatHeld += fSwapsWaiting >= swapQueue();
	while (fSwapsWaiting >= swapQueue()) {
		if (IOLockSleepDeadline(fSwapLock, &fSwapsWaiting, deadline, THREAD_UNINT) == THREAD_TIMED_OUT &&
		    fSwapsWaiting >= swapQueue()) {
			fStatLost++;                    /* (the GPU has stopped answering: the frame before is waiting for it) */
			IOLockUnlock(fSwapLock);
			return;
		}
	}
	unsigned slot = (fSwapFirst + fSwapsWaiting) % SWAP_QUEUE;

	memcpy(fSwap[slot], swap, SWAP_SIZE);
	for (unsigned layer = 0; layer < SWAP_LAYERS; layer++) {
		uint32_t sid = swapWord(swap, SWAP_SURFACE(layer));

		fSwapSurfaces[slot][layer] = sid != 0 ? MiniIOSurfaceCopy(sid) : NULL;
	}
	fSwapsWaiting++;
	IOLockWakeup(fSwapLock, fSwap, true);
	IOLockUnlock(fSwapLock);
}

void
IOMobileFramebuffer::presenterMain(void * self, wait_result_t result __unused)
{
	((IOMobileFramebuffer *) self)->presenter();
}

void
IOMobileFramebuffer::presenter(void)
{
	static uint8_t swap[SWAP_SIZE];         /* (one thread) */
	MiniIOSurface * surfaces[SWAP_LAYERS];

	for (;;) {
		IOLockLock(fSwapLock);
		while (fSwapsWaiting == 0) {
			IOLockSleep(fSwapLock, fSwap, THREAD_UNINT);
		}
		memcpy(swap, fSwap[fSwapFirst], SWAP_SIZE);
		memcpy(surfaces, fSwapSurfaces[fSwapFirst], sizeof(surfaces));
		IOLockUnlock(fSwapLock);
		show(swap, surfaces);
		for (unsigned layer = 0; layer < SWAP_LAYERS; layer++) {
			if (surfaces[layer] != NULL) {
				MiniIOSurfaceDrop(surfaces[layer]);
			}
		}
		MiniIOSurfaceClearKept();               /* (the next frame is some milliseconds away) */
	}
}

/* A swap's surfaces onto the panel, once the GPU is done with them. */
void
IOMobileFramebuffer::show(const uint8_t * swap, MiniIOSurface ** surfaces)
{
	uint32_t set = swapWord(swap, SWAP_LAYERS_SET);
	uint64_t began = mach_absolute_time(), nanos, ready, shown, drawn;
	uint32_t layers = 0;
	MiniIOSurface * recorded = NULL;
	bool report;

	for (unsigned layer = 0; layer < SWAP_LAYERS; layer++) {
		if (surfaces[layer] != NULL && !MiniIOSurfaceDrawn(surfaces[layer], SWAP_GPU_MS)) {
			IOLog("MiniIOMobileFramebuffer: swap %u: the GPU is not done with surface %u after %u ms; shown as it is\n",
			    swapWord(swap, SWAP_ID), swapWord(swap, SWAP_SURFACE(layer)), SWAP_GPU_MS);
		}
	}
	fStatWaiting += mach_absolute_time() - began;
	began = ready = mach_absolute_time();
	if (gOnTheBeat && fDpuMode == 0) {
		uint64_t period, aim, next;

		nanoseconds_to_absolutetime(NSEC_PER_SEC / refreshHz(), &period);
		aim = period * 3 / 8;
		next = fReady;
		fReady = began;
		if (fBeat == 0 || began - next > period * 3 / 2) {
			fBeat = began;
		} else {
			for (next = fBeat + period; next < began; next += period) {
			}
			if (next - began > aim) {
				next -= (next - began - aim) / 8;
			} else {
				next += (aim - (next - began)) / 8;
			}
			clock_delay_until(next);
			fBeat = next;
			fStatOnBeat++;
			fStatBeatWait += mach_absolute_time() - began;
			began = mach_absolute_time();
		}
	}
	shown = began;
	/* (slot is released after drawLayer() finishes reading surfaces[] so CoreAnimation cannot overwrite them mid-read) */
	IOLockLock(fLock);
	if (fLastFrame != 0) {
		absolutetime_to_nanoseconds(began - fLastFrame, &nanos);
		nanos /= NSEC_PER_MSEC;
		if (nanos >= FRAME_PAUSE) {
			fFramePauses++;
		} else {
			fFrameTimes[nanos < FRAME_TIMES ? nanos : FRAME_TIMES]++;
			fFrameLongest = nanos > fFrameLongest ? (uint32_t) nanos : fFrameLongest;
		}
	}
	fLastFrame = began;
	report = fSwapsShown < 8;
	if (report) {
		IOLog("MiniIOMobileFramebuffer: swap %u (#%u): surfaces %u %u %u %u, layers set 0x%x cleared 0x%x\n",
		    swapWord(swap, SWAP_ID), fSwapsShown, swapWord(swap, SWAP_SURFACE(0)), swapWord(swap, SWAP_SURFACE(1)),
		    swapWord(swap, SWAP_SURFACE(2)), swapWord(swap, SWAP_SURFACE(3)), set, swapWord(swap, SWAP_LAYERS_CLEARED));
	}
	for (unsigned layer = 0; layer < SWAP_LAYERS; layer++) {
		uint32_t sid = swapWord(swap, SWAP_SURFACE(layer));
		int32_t src[4], dst[4];
		MiniIOSurface * s;

		layers |= sid != 0 ? 1u << layer : 0;
		/* the frames' surfaces: is it a few, in turn? */
		for (unsigned i = 0; layer == 0 && sid != 0 && i < 8; i++) {
			if (fStatSurfaces[i] == 0 || fStatSurfaces[i] == sid) {
				fStatSurfaces[i] = sid;
				break;
			}
		}
		if (sid == 0) {
			/* the bottom layer taken away: nothing is shown, the screen is black */
			if (layer == 0 && (set & 1) && fGraphics) {
				for (uint32_t y = 0; y < fPanelHeight; y++) {
					bzero((fDpuFlip ? fBuf[fBackIdx] : (fBackBuffer ? fBackBuffer : fBase)) + (size_t) y * fRowBytes, (size_t) fPanelWidth * 4);
				}
			}
			continue;
		}
		memcpy(src, swap + SWAP_SOURCE(layer), sizeof(src));
		memcpy(dst, swap + SWAP_DEST(layer), sizeof(dst));
		s = surfaces[layer];
		if (report) {
			IOLog("MiniIOMobileFramebuffer: swap %u layer %u: surface %u%s (%ux%u '%c%c%c%c') "
			    "from %d,%d %dx%d to %d,%d %dx%d, layers set 0x%x\n", swapWord(swap, SWAP_ID), layer, sid,
			    s ? "" : " MISSING", s ? s->info.width : 0, s ? s->info.height : 0,
			    s ? (int) (s->info.pixelFormat >> 24 & 0xff) : '?', s ? (int) (s->info.pixelFormat >> 16 & 0xff) : '?',
			    s ? (int) (s->info.pixelFormat >> 8 & 0xff) : '?', s ? (int) (s->info.pixelFormat & 0xff) : '?',
			    src[0], src[1], src[2], src[3], dst[0], dst[1], dst[2], dst[3], set);
		}
		if (s == NULL) {
			continue;
		}
		if (s->info.bytesPerElement == 4 && s->info.planeCount == 0) {
			if (!fGraphics) {
				/* the first picture: the kernel's text console must stop drawing over it */
				fGraphics = true;
				PE_initialize_console(NULL, kPEGraphicsMode);
				hakios_console_muted = 1;
				PE_initialize_console(NULL, kPEReleaseScreen);
				if (fDpuFlip) {
					size_t fbBytes = (size_t) fPanelHeight * fRowBytes;
					bzero(fBuf[0], fbBytes); bzero(fBuf[1], fbBytes);
					__asm__ volatile("dsb sy" ::: "memory");
				}
			}
			drawLayer(s, src, dst);
			if (layer == 0) {
				recorded = s;   /* (recorded once the frame is in the panel's memory: see below) */
			}
		}
	}
	if (!fDpuLogged && fGraphics) {
		fDpuLogged = true;
		mfb_dpu_log("%s", fDpuSummary);
	}
	/* Done reading surfaces[]: safe for CoreAnimation / GPU to reuse them for the next frame */
	IOLockLock(fSwapLock);
	fSwapFirst = (fSwapFirst + 1) % SWAP_QUEUE;
	fSwapsWaiting--;
	IOLockWakeup(fSwapLock, &fSwapsWaiting, true);
	IOLockUnlock(fSwapLock);
	if (fDpuFlip && fGraphics) {
		__asm__ volatile("dsb sy" ::: "memory");
		for (unsigned k = 0; k < fDpuPipeCount; k++) {
			fDpuBase[(fDpuPipeOff[k] + 0x14u) >> 2] = fBufPA[fBackIdx] + fDpuPipeDelta[k];
		}
		fDpuBase[(fDpuCtlOff + 0x018u) >> 2] = fDpuFlushMask;
		uint64_t t0 = mach_absolute_time(), tlim;
		nanoseconds_to_absolutetime(20 * NSEC_PER_MSEC, &tlim);
		while ((fDpuBase[(fDpuCtlOff + 0x018u) >> 2] & fDpuFlushMask) != 0 && mach_absolute_time() - t0 < tlim) {
			delay_for_interval(150, NSEC_PER_USEC);
		}
		fBackIdx ^= 1u;
	} else if (fBackBuffer != NULL && fGraphics) {
		waitHardwareVSync();
		if (fThreads > 1 && fHelpersStarted + 1 >= fThreads) {
			RowJob bjob = {};
			bjob.py0 = 0;
			bjob.py1 = (int32_t) fPanelHeight;
			bjob.blit = true;
			IOLockLock(fHelperLock);
			fHelperJob = &bjob;
			fHelpersBusy = fThreads - 1;
			fHelperGeneration++;
			IOLockWakeup(fHelperLock, &fHelperGeneration, false);
			IOLockUnlock(fHelperLock);
			drawRows(&bjob, 0, (int32_t) ((int64_t) fPanelHeight / fThreads), fBlendRow);
			IOLockLock(fHelperLock);
			while (fHelpersBusy != 0) {
				IOLockSleep(fHelperLock, &fHelpersBusy, THREAD_UNINT);
			}
			IOLockUnlock(fHelperLock);
		} else {
			memcpy(fBase, fBackBuffer, (size_t) fPanelHeight * fRowBytes);
		}
	}
	drawn = mach_absolute_time();
	if (recorded != NULL) {
		record(recorded);
	}
	fSwapsShown++;
	if (gTouchLat) {
		hakios_tl("tl: v %u ready %llu shown %llu done %llu\n", swapWord(swap, SWAP_ID), micros(ready), micros(shown),
		    micros(drawn));
	}
	if (layers != fLayersShown) {
		IOLog("MiniIOMobileFramebuffer: swap #%u: surfaces in layers 0x%x now (0x%x before): %u %u %u %u\n", fSwapsShown, layers,
		    fLayersShown, swapWord(swap, SWAP_SURFACE(0)), swapWord(swap, SWAP_SURFACE(1)), swapWord(swap, SWAP_SURFACE(2)),
		    swapWord(swap, SWAP_SURFACE(3)));
		fLayersShown = layers;
	}

	/* every five seconds in which something was drawn: how many frames, and what each cost here */
	fStatFrames++;
	fStatDrawing += mach_absolute_time() - began;
	if (fStatSince == 0) {
		fStatSince = began;
	}
	absolutetime_to_nanoseconds(mach_absolute_time() - fStatSince, &nanos);
	if (nanos >= 5 * NSEC_PER_SEC) {
		uint64_t drawing, waiting, beat;
		unsigned different;

		absolutetime_to_nanoseconds(fStatDrawing, &drawing);
		absolutetime_to_nanoseconds(fStatWaiting, &waiting);
		absolutetime_to_nanoseconds(fStatBeatWait, &beat);
		IOLog("MiniIOMobileFramebuffer: %u frames in %llu ms (%llu a second), %llu us each in the driver, after %llu us "
		    "waiting for the GPU and, %u of them, %llu us for the next refresh; %u swaps waited for the frame before, "
		    "%u gave up; %u swaps came a refresh late themselves\n", fStatFrames, nanos / NSEC_PER_MSEC,
		    fStatFrames * NSEC_PER_SEC / nanos, drawing / fStatFrames / NSEC_PER_USEC,
		    waiting / fStatFrames / NSEC_PER_USEC, fStatOnBeat, fStatOnBeat ? beat / fStatOnBeat / NSEC_PER_USEC : 0,
		    fStatHeld, fStatLost, fStatSwapsLate);
		fStatSwapsLate = 0;
		for (different = 0; different < 8 && fStatSurfaces[different] != 0; different++) {
		}
		if (different == 8 && fStatFrames > 8) {
			uint32_t made, freed, again;
			uint64_t making, freeing;

			/* (CoreAnimation has made itself a new surface for every frame: see "the frames' surfaces" above) */
			MiniIOSurfaceCost(&made, &making, &freed, &freeing, &again);
			IOLog("MiniIOMobileFramebuffer: the frames came in surfaces %u, %u, %u, %u, %u and on, none twice; in that time "
			    "%u surfaces of all kinds were made, in %llu us each (%u of them of memory kept from one before), and %u "
			    "freed, in %llu us each\n", fStatSurfaces[0], fStatSurfaces[1], fStatSurfaces[2], fStatSurfaces[3],
			    fStatSurfaces[4], made, making, again, freed, freeing);
		}
		bzero(fStatSurfaces, sizeof(fStatSurfaces));
		fStatHeld = fStatLost = fStatOnBeat = 0;
		fStatWaiting = fStatBeatWait = 0;
		reportFrameTimes();
		if (fDiff) {
			IOLog("MiniIOMobileFramebuffer: %llu pixels of the panel changed a frame, all within %u,%u to %u,%u\n",
			    fDiffPixels / fStatFrames, fDiffLeft, fDiffTop, fDiffRight, fDiffBottom);
			fDiffPixels = 0;
			fDiffLeft = fDiffTop = ~0u;
			fDiffRight = fDiffBottom = 0;
		}
		fStatFrames = 0;
		fStatDrawing = 0;
		fStatSince = 0;
	}
	IOLockUnlock(fLock);
}

/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * */


OSDefineMetaClassAndStructors(AppleARMBacklight, IOService);

static inline uint32_t
r8q_dsi_rd(volatile uint8_t * b, uint32_t o)
{
	__asm__ volatile ("dsb sy" ::: "memory");
	uint32_t v = *(volatile uint32_t *)(b + o);
	__asm__ volatile ("dsb sy" ::: "memory");
	return v;
}

static inline void
r8q_dsi_wr(volatile uint8_t * b, uint32_t o, uint32_t v)
{
	__asm__ volatile ("dsb sy" ::: "memory");
	*(volatile uint32_t *)(b + o) = v;
	__asm__ volatile ("dsb sy" ::: "memory");
}

bool
IOMobileFramebuffer::dsiSend(const uint8_t * pkt, uint32_t size)
{
	if (fDsi == NULL || fBlPkt == NULL || size < 4 || size > 32 || (size & 3)) {
		return false;
	}
	if (fDsiLock != NULL) {
		IOLockLock(fDsiLock);
	}
	for (uint32_t i = 0; i < size / 4; i++) {
		uint32_t w;
		memcpy(&w, pkt + 4 * i, 4);
		fBlPkt[i] = w;
	}
	__asm__ volatile ("dsb sy" ::: "memory");
	uint32_t ctrl = r8q_dsi_rd(fDsi, R8Q_DSI_CTRL);
	uint32_t trig = r8q_dsi_rd(fDsi, R8Q_DSI_TRIG_CTRL);
	uint32_t dma  = r8q_dsi_rd(fDsi, R8Q_DSI_CMD_DMA_CTRL);
	if ((trig & 7u) != 4u) {
		r8q_dsi_wr(fDsi, R8Q_DSI_TRIG_CTRL, (trig & ~7u) | 4u);
	}
	r8q_dsi_wr(fDsi, R8Q_DSI_CTRL, ctrl | 4u | 1u);
	r8q_dsi_wr(fDsi, R8Q_DSI_INT_CTRL, r8q_dsi_rd(fDsi, R8Q_DSI_INT_CTRL) | 1u);
	r8q_dsi_wr(fDsi, R8Q_DSI_DMA_CMD_OFFSET, (uint32_t)R8Q_BL_PKT_PA);
	r8q_dsi_wr(fDsi, R8Q_DSI_DMA_CMD_LENGTH, size);
	r8q_dsi_wr(fDsi, R8Q_DSI_CMD_DMA_CTRL, dma & ~(1u << 26));
	for (int i = 0; i < 200 && (r8q_dsi_rd(fDsi, R8Q_DSI_STATUS0) & 4u); i++) {
		IODelay(100);
	}
	r8q_dsi_wr(fDsi, R8Q_DSI_DMA_SW_TRIGGER, 1u);
	bool done = false;
	for (int i = 0; i < 50 && !done; i++) {
		done = (r8q_dsi_rd(fDsi, R8Q_DSI_INT_CTRL) & 1u) != 0;
		if (!done) {
			IODelay(1000);
		}
	}
	r8q_dsi_wr(fDsi, R8Q_DSI_INT_CTRL, r8q_dsi_rd(fDsi, R8Q_DSI_INT_CTRL) | 1u);
	r8q_dsi_wr(fDsi, R8Q_DSI_CMD_DMA_CTRL, dma);
	r8q_dsi_wr(fDsi, R8Q_DSI_CTRL, ctrl);
	if ((trig & 7u) != 4u) {
		r8q_dsi_wr(fDsi, R8Q_DSI_TRIG_CTRL, trig);
	}
	if (fDsiLock != NULL) {
		IOLockUnlock(fDsiLock);
	}
	return done;
}

bool
IOMobileFramebuffer::dsiLong(uint8_t type, const uint8_t * payload, uint32_t len)
{
	if (fDsi == NULL || fBlPkt == NULL || len == 0 || len > 28) {
		return false;
	}
	uint8_t pkt[32];
	memset(pkt, 0xff, sizeof(pkt));
	pkt[0] = (uint8_t)len;
	pkt[1] = 0;
	pkt[2] = type;          /* 0x39 = DCS Long Write, 0x29 = Generic Long Write */
	pkt[3] = 0xc0;          /* last | long */
	memcpy(pkt + 4, payload, len);
	return dsiSend(pkt, (4u + len + 3u) & ~3u);
}

bool
IOMobileFramebuffer::dsiDcs(const uint8_t * payload, uint32_t len)
{
	return dsiLong(0x39, payload, len);
}

void
IOMobileFramebuffer::blSet(uint32_t level)
{
	if (fBlLock == NULL || fBlFails >= 3) {
		return;
	}
	if (level > R8Q_BL_MAX) {
		level = R8Q_BL_MAX;
	}
	if (level > 0 && level < R8Q_BL_MIN) {
		level = R8Q_BL_MIN;
	}
	IOLockLock(fBlLock);
	fBlWant = level;
	fBlReq = true;
	IOLockWakeup(fBlLock, &fBlReq, true);
	IOLockUnlock(fBlLock);
}

void
IOMobileFramebuffer::blPower(bool on)
{
	if (fBlLock == NULL || fBlFails >= 3) {
		return;
	}
	IOLockLock(fBlLock);
	fSlpWant = !on;
	fBlReq = true;
	IOLockWakeup(fBlLock, &fBlReq, true);
	IOLockUnlock(fBlLock);
}

void
IOMobileFramebuffer::blLoop(void * arg)
{
	IOMobileFramebuffer * fb = (IOMobileFramebuffer *)arg;
	uint32_t ok_logs = 0;

	IOLockLock(fb->fBlLock);
	for (;;) {
		while (!fb->fBlReq) {
			IOLockSleep(fb->fBlLock, &fb->fBlReq, THREAD_UNINT);
		}
		fb->fBlReq = false;
		bool slpWant = fb->fSlpWant;
		uint32_t want = fb->fBlWant;
		IOLockUnlock(fb->fBlLock);

		if (slpWant != fb->fSlpHave) {
			if (slpWant) {
				uint8_t off_cmd[1] = { 0x28 };
				uint8_t zero_bl[3] = { 0x51, 0x00, 0x00 };
				bool ok = fb->dsiDcs(off_cmd, 1);
				IOSleep(10);
				(void)fb->dsiDcs(zero_bl, 3);
				fb->fSlpHave = true;
				mfb_dpu_log("r8q-bl: display OFF (DCS 0x28) %s\n", ok ? "OK" : "FAIL");
			} else {
				uint8_t on_cmd[1] = { 0x29 };
				bool ok = fb->dsiDcs(on_cmd, 1);
				fb->fSlpHave = false;
				fb->fBlHave = ~0u; /* force brightness resend */
				mfb_dpu_log("r8q-bl: display ON (DCS 0x29) %s\n", ok ? "OK" : "FAIL");
			}
		}

		if (!fb->fSlpHave && want != fb->fBlHave && fb->fBlFails < 3) {
			if (!fb->fBlBctrlSent) {
				uint8_t bctrl[2] = { 0x53, 0x20 };
				(void)fb->dsiDcs(bctrl, 2);
				fb->fBlBctrlSent = true;
			}
			uint8_t dbv[3] = { 0x51, (uint8_t)((want >> 8) & 0x03u), (uint8_t)(want & 0xffu) };
			bool ok = fb->dsiDcs(dbv, 3);
			if (ok) {
				fb->fBlHave = want;
				fb->fBlFails = 0;
				if (ok_logs++ < 8) {
					mfb_dpu_log("r8q-bl: DCS 0x51 -> %u (0x%03x) OK\n", want, want);
				}
			} else {
				fb->fBlFails++;
				mfb_dpu_log("r8q-bl: DCS 0x51 -> %u FAIL (%u/3)\n", want, fb->fBlFails);
			}
		}

		IOLockLock(fb->fBlLock);
	}
}

void
AppleARMBacklight::publishNits(uint32_t level)
{
	uint32_t nits = level * R8Q_BL_MAX_NITS / R8Q_BL_MAX;
	if (nits < R8Q_BL_MIN_NITS) {
		nits = R8Q_BL_MIN_NITS;
	}
	if (!fNitsDone) {
		static const struct {
			const char * key;
			uint32_t value;
		} fixed[] = {
			{ "MinNits", R8Q_BL_MIN_NITS },
			{ "MaxNits", R8Q_BL_MAX_NITS },
			{ "MaxNitsPanel", R8Q_BL_MAX_NITS },
			{ "HardwareAccessibleMinNits", R8Q_BL_MIN_NITS },
			{ "HardwareAccessibleMaxNits", R8Q_BL_MAX_NITS },
			{ "user-accessible-max-nits", R8Q_BL_MAX_NITS },
			{ "digital-dimming-min-nits", R8Q_BL_MIN_NITS },
			{ "brightness-nits-cap", R8Q_BL_MAX_NITS },
			{ "DisplayPanelLuminanceMin", R8Q_BL_MIN_NITS },
			{ "DisplayPanelLuminanceMid", R8Q_BL_MAX_NITS / 2 },
			{ "DisplayPanelLuminanceMax", R8Q_BL_MAX_NITS },
			{ "DisplayProductLuminanceMin", R8Q_BL_MIN_NITS },
			{ "DisplayProductLuminanceMid", R8Q_BL_MAX_NITS / 2 },
			{ "DisplayProductLuminanceMax", R8Q_BL_MAX_NITS },
		};
		for (unsigned i = 0; i < sizeof(fixed) / sizeof(fixed[0]); i++) {
			setProperty(fixed[i].key, (unsigned long long)fixed[i].value, 32);
		}
		fNitsDone = true;
	}
	setProperty("brightness-nits", (unsigned long long)nits, 32);
}

void
AppleARMBacklight::publishCalibration(void)
{
#define R8Q_Q16(milli) ((unsigned long long)(((uint64_t)(milli) << 16) / 1000))
	static const struct {
		const char * key;
		uint32_t milli;
	} cal[] = {
		{ "current-for-max-backlight", 20000 },
		{ "current-for-mid-backlight", 6200 },
		{ "hardware-max-current-limit", 25000 },
		{ "lMaxProduct", R8Q_BL_MAX_NITS * 1000 },
		{ "lMidProduct", 155000 },
		{ "lMinProduct", R8Q_BL_MIN_NITS * 1000 },
		{ "lMaxPanel", R8Q_BL_MAX_NITS * 1000 },
		{ "lMidPanel", 155000 },
		{ "lMinPanel", R8Q_BL_MIN_NITS * 1000 },
	};
	OSDictionary * d = OSDictionary::withCapacity(sizeof(cal) / sizeof(cal[0]));
	if (d == NULL) {
		return;
	}
	for (unsigned i = 0; i < sizeof(cal) / sizeof(cal[0]); i++) {
		OSNumber * n = OSNumber::withNumber(R8Q_Q16(cal[i].milli), 32);
		if (n == NULL) {
			d->release();
			return;
		}
		d->setObject(cal[i].key, n);
		n->release();
	}
#undef R8Q_Q16
	setProperty("backlight-calibration-parameters", d);
	d->release();
}

void
AppleARMBacklight::publish(uint32_t level)
{
	OSDictionary * p = OSDictionary::withCapacity(2);
	OSDictionary * b = OSDictionary::withCapacity(3);
	if (p != NULL && b != NULL) {
		OSNumber * nMin = OSNumber::withNumber((unsigned long long)0, 32);
		OSNumber * nMax = OSNumber::withNumber((unsigned long long)R8Q_BL_MAX, 32);
		OSNumber * nVal = OSNumber::withNumber((unsigned long long)level, 32);
		if (nMin && nMax && nVal) {
			b->setObject("min", nMin);
			b->setObject("max", nMax);
			b->setObject("value", nVal);
			p->setObject("brightness", b);
			setProperty("IODisplayParameters", p);
		}
		OSSafeReleaseNULL(nMin);
		OSSafeReleaseNULL(nMax);
		OSSafeReleaseNULL(nVal);
	}
	OSSafeReleaseNULL(b);
	OSSafeReleaseNULL(p);
	publishNits(level);
}

IOReturn
AppleARMBacklight::setProperties(OSObject * properties)
{
	OSDictionary * d = OSDynamicCast(OSDictionary, properties);
	if (d == NULL) {
		return kIOReturnBadArgument;
	}
	OSNumber * b = OSDynamicCast(OSNumber, d->getObject("brightness"));
	if (b != NULL) {
		int32_t v = (int32_t)b->unsigned32BitValue();
		uint32_t level = v < 0 ? 0 : (uint32_t)v > R8Q_BL_MAX ? R8Q_BL_MAX : (uint32_t)v;
		if (fFB != NULL) {
			fFB->blSet(level);
		}
		publish(level);
		return kIOReturnSuccess;
	}
	OSNumber * bn = OSDynamicCast(OSNumber, d->getObject("brightness-nits"));
	if (bn != NULL) {
		uint64_t nits_q16 = bn->unsigned64BitValue();
		uint32_t level;
		if (nits_q16 > 0xffffULL) {
			level = (uint32_t)((nits_q16 * R8Q_BL_MAX) / ((uint64_t)R8Q_BL_MAX_NITS << 16));
		} else {
			level = (uint32_t)(nits_q16 * R8Q_BL_MAX / R8Q_BL_MAX_NITS);
		}
		if (level > R8Q_BL_MAX) {
			level = R8Q_BL_MAX;
		}
		if (fFB != NULL) {
			fFB->blSet(level);
		}
		publish(level);
		return kIOReturnSuccess;
	}
	return kIOReturnSuccess;
}

IOReturn
IOMobileFramebuffer::setProperties(OSObject * properties)
{
	OSDictionary * d = OSDynamicCast(OSDictionary, properties);
	if (d == NULL) {
		return kIOReturnBadArgument;
	}
	OSNumber * n = OSDynamicCast(OSNumber, d->getObject("IOMFBBrightnessLevel"));
	if (n != NULL) {
		uint64_t val = n->unsigned64BitValue();
		setProperty("IOMFBBrightnessLevel", val, 32);
		if (!fBlSvc) {
			uint32_t nits = (uint32_t)(val >> 16);
			uint32_t level = nits * R8Q_BL_MAX / R8Q_BL_MAX_NITS;
			if (level > R8Q_BL_MAX) {
				level = R8Q_BL_MAX;
			}
			blSet(level);
		}
	}
	return kIOReturnSuccess;
}

void
IOMobileFramebuffer::blInit(void)
{
	uint32_t bl_en = 1;
	PE_parse_boot_argn("bl", &bl_en, sizeof(bl_en));
	if (!bl_en) {
		return;
	}
	fDsi = (volatile uint8_t *)ml_io_map(R8Q_DSI0_PA, 0x1000);
	fBlPkt = (volatile uint32_t *)ml_io_map(R8Q_BL_PKT_PA, 0x1000);
	fBlLock = IOLockAlloc();
	fDsiLock = IOLockAlloc();
	fBlHave = ~0u;
	fBlWant = R8Q_BL_MAX / 2;
	if (fDsi == NULL || fBlPkt == NULL || fBlLock == NULL || fDsiLock == NULL ||
	    IOCreateThread(&IOMobileFramebuffer::blLoop, this) == NULL) {
		mfb_dpu_log("r8q-bl: init FAILED (dsi=%p pkt=%p)\n", (const void *)fDsi, (const void *)fBlPkt);
		return;
	}
	AppleARMBacklight * bl = OSTypeAlloc(AppleARMBacklight);
	if (bl != NULL && bl->init() && bl->attach(this)) {
		static const uint32_t mkt[101] = {
			0x0020000u, 0x00232c1u, 0x002a4e6u, 0x0034888u, 0x00417c3u, 0x0050eecu, 0x0062b66u, 0x0076b31u,
			0x008ccb2u, 0x00a4e94u, 0x00befb8u, 0x00daf24u, 0x00f8bfdu, 0x0118580u, 0x0139afeu, 0x015cbdcu,
			0x0181788u, 0x01a7d7eu, 0x01cfd47u, 0x01f9670u, 0x0224892u, 0x025134bu, 0x027f63fu, 0x02af118u,
			0x02e0386u, 0x0312d3bu, 0x0346defu, 0x037c55du, 0x03b3344u, 0x03eb765u, 0x0425185u, 0x046016au,
			0x049c6dfu, 0x04da1aeu, 0x05191a5u, 0x0559695u, 0x059b04eu, 0x05ddea4u, 0x062216cu, 0x066787cu,
			0x06ae3abu, 0x06f62d3u, 0x073f5cfu, 0x0789c78u, 0x07d56acu, 0x0822449u, 0x087052du, 0x08bf938u,
			0x091004au, 0x0961a44u, 0x09b4709u, 0x0a0867bu, 0x0a5d87fu, 0x0ab3cf9u, 0x0b0b3cdu, 0x0b63ce1u,
			0x0bbd81du, 0x0c18566u, 0x0c744a4u, 0x0cd15c0u, 0x0d2f8a2u, 0x0d8ed32u, 0x0def35cu, 0x0e50b08u,
			0x0eb340bu, 0x0f16e3du, 0x0f7b977u, 0x0fe1592u, 0x1048269u, 0x10affe1u, 0x1118debu, 0x1182c74u,
			0x11ed56eu, 0x1258ea4u, 0x12c520bu, 0x1332f76u, 0x13a16e9u, 0x141082au, 0x1480323u, 0x14f07bbu,
			0x15615dbu, 0x15d2d6du, 0x1644e5eu, 0x16b7898u, 0x172ac06u, 0x179e895u, 0x1812e30u, 0x1887cc6u,
			0x18fd442u, 0x1973493u, 0x19e9da6u, 0x1a60f6au, 0x1ad89cdu, 0x1b50cbeu, 0x1bc982du, 0x1c42c08u,
			0x1cbc83eu, 0x1d29cadu, 0x1dade97u, 0x1e32fd0u, 0x1f40000u,
		};
		bl->fFB = this;
		fBacklight = bl;
		bl->retain();
		bl->setProperty("backlight-control", kOSBooleanTrue);
		bl->setProperty("new-backlight-architecture", kOSBooleanTrue);
		OSData * mktd = OSData::withBytes(mkt, sizeof(mkt));
		if (mktd != NULL) {
			bl->setProperty("backlight-marketing-table", mktd);
			mktd->release();
		}
		bl->publishCalibration();
		bl->publish(R8Q_BL_MAX / 2);
		bl->registerService();
		fBlSvc = true;
		setProperty("IOMFBBrightnessLevel", 1ULL << 16, 32);
		mfb_dpu_log("r8q-bl: AppleARMBacklight registered (DSI0=0x%llx pkt=0x%llx)\n", R8Q_DSI0_PA, R8Q_BL_PKT_PA);
	}
	OSSafeReleaseNULL(bl);

	/* r8q Samsung S6E3FC3_AMS646YD01 120 Hz VRR switch when fb_hz=120 */
	if (refreshHz() == 120) {
		static const uint8_t k_l1_on[3]  = { 0xF0, 0x5A, 0x5A };
		static const uint8_t k_l2_on[3]  = { 0xFC, 0x5A, 0x5A };
		static const uint8_t k_120hz[3]  = { 0x60, 0x08, 0x00 };
		static const uint8_t k_latch[2]  = { 0xF7, 0x0F };
		static const uint8_t k_l2_off[3] = { 0xFC, 0xA5, 0xA5 };
		static const uint8_t k_l1_off[3] = { 0xF0, 0xA5, 0xA5 };
		bool ok = dsiDcs(k_l1_on, 3) && dsiDcs(k_l2_on, 3) && dsiDcs(k_120hz, 3) &&
		    dsiDcs(k_latch, 2) && dsiDcs(k_l2_off, 3) && dsiDcs(k_l1_off, 3);
		if (ok && fDpuBase != NULL && fDpuIntfOff != 0) {
			uint32_t v = fDpuBase[(fDpuIntfOff + 0x288u) >> 2];
			uint32_t cnt = v & 0x7ffffu;
			if (cnt > 2u) {
				uint32_t ncnt = cnt / 2u;
				fDpuBase[(fDpuIntfOff + 0x288u) >> 2] = (v & ~0x7ffffu) | ncnt;
				mfb_dpu_log("r8q-120hz: S6E3FC3 DCS 0x39 120Hz OK (tear vsync 0x%x -> 0x%x)\n", v,
				    fDpuBase[(fDpuIntfOff + 0x288u) >> 2]);
			} else {
				mfb_dpu_log("r8q-120hz: S6E3FC3 DCS 0x39 120Hz OK (tear vsync=0x%x)\n", v);
			}
		} else {
			mfb_dpu_log("r8q-120hz: S6E3FC3 DCS 0x39 120Hz %s (dpu=%p intf=0x%x)\n",
			    ok ? "OK" : "FAIL", (const void *)fDpuBase, fDpuIntfOff);
		}
	}
}

class IOMobileFramebufferUserClient : public IOUserClient
{
	OSDeclareDefaultStructors(IOMobileFramebufferUserClient);

	task_t                  fTask;
	IOMobileFramebuffer *   fOwner;
	IOLock *                fLock;
	mach_port_t             fPorts[kFBNotifyTypes];
	mach_vm_address_t       fCallbacks[kFBNotifyTypes];
	io_user_reference_t     fRefcons[kFBNotifyTypes];
	thread_call_t           fVSyncCall;
	uint64_t                fVSyncCount;
	uint64_t                fVSyncTime;             /* when the refresh being waited for is due */
	bool                    fVSyncRunning;
	bool                    fClosed;

	static void vsyncFired(thread_call_param_t self, thread_call_param_t unused);
	void vsync(void);
	void armVSync(void);

public:
	virtual bool initWithTask(task_t owningTask, void * securityID, UInt32 type, OSDictionary * properties) APPLE_KEXT_OVERRIDE;
	virtual bool start(IOService * provider) APPLE_KEXT_OVERRIDE;
	virtual IOReturn clientClose(void) APPLE_KEXT_OVERRIDE;
	virtual void free(void) APPLE_KEXT_OVERRIDE;
	virtual IOReturn registerNotificationPort(mach_port_t port, UInt32 type, io_user_reference_t refCon) APPLE_KEXT_OVERRIDE;
	virtual IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments * args,
	    IOExternalMethodDispatch * dispatch, OSObject * target, void * reference) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(IOMobileFramebufferUserClient, IOUserClient);

bool
IOMobileFramebufferUserClient::initWithTask(task_t owningTask, void * securityID, UInt32 type, OSDictionary * properties)
{
	if (!IOUserClient::initWithTask(owningTask, securityID, type, properties)) {
		return false;
	}
	fTask = owningTask;
	return true;
}

bool
IOMobileFramebufferUserClient::start(IOService * provider)
{
	fOwner = OSDynamicCast(IOMobileFramebuffer, provider);
	if (fOwner == NULL || !IOUserClient::start(provider)) {
		return false;
	}
	fLock = IOLockAlloc();
	fVSyncCall = thread_call_allocate(&IOMobileFramebufferUserClient::vsyncFired, this);
	return fLock != NULL && fVSyncCall != NULL;
}

IOReturn
IOMobileFramebufferUserClient::clientClose(void)
{
	if (fLock != NULL) {
		IOLockLock(fLock);
		fClosed = true;
		IOLockUnlock(fLock);
	}
	if (fVSyncCall != NULL) {
		thread_call_cancel_wait(fVSyncCall);
	}
	if (!isInactive()) {
		terminate();
	}
	return kIOReturnSuccess;
}

void
IOMobileFramebufferUserClient::free(void)
{
	if (fVSyncCall != NULL) {
		thread_call_cancel_wait(fVSyncCall);
		thread_call_free(fVSyncCall);
		fVSyncCall = NULL;
	}
	for (unsigned i = 0; i < kFBNotifyTypes; i++) {
		if (fPorts[i] != NULL) {
			releaseNotificationPort(fPorts[i]);
			fPorts[i] = NULL;
		}
	}
	if (fLock != NULL) {
		IOLockFree(fLock);
		fLock = NULL;
	}
	IOUserClient::free();
}

IOReturn
IOMobileFramebufferUserClient::registerNotificationPort(mach_port_t port, UInt32 type, io_user_reference_t refCon)
{
	mach_port_t old;

	IOLog("MiniIOMobileFramebuffer: notification port for type %u\n", (unsigned) type);
	if (type >= kFBNotifyTypes) {
		return kIOReturnBadArgument;
	}
	IOLockLock(fLock);
	old = fPorts[type];
	fPorts[type] = port;
	IOLockUnlock(fLock);
	if (old != NULL) {
		releaseNotificationPort(old);
	}
	return kIOReturnSuccess;
}

void
IOMobileFramebufferUserClient::vsyncFired(thread_call_param_t self, thread_call_param_t unused)
{
	((IOMobileFramebufferUserClient *) self)->vsync();
}

/* With the lock held. */
void
IOMobileFramebufferUserClient::armVSync(void)
{
	uint64_t period, now = mach_absolute_time();

	/* one refresh after the last, not after whenever we got round to this: the rate does not drift */
	nanoseconds_to_absolutetime(NSEC_PER_SEC / refreshHz(), &period);
	fVSyncTime += period;
	if (fVSyncTime <= now || fVSyncTime > now + 2 * period) {
		fVSyncTime = now + period;
	}
	thread_call_enter_delayed(fVSyncCall, fVSyncTime);
}

/*
 * One refresh: tell the client, which gets three 64-bit numbers as six 32-bit halves --
 * the time of this refresh, the same again (the time it was presented), and a counter.
 */
void
IOMobileFramebufferUserClient::vsync(void)
{
	OSAsyncReference64 ref;
	io_user_reference_t args[6];
	uint64_t now;
	bool send = false;

	IOLockLock(fLock);
	now = fVSyncTime;
	if (fClosed || fCallbacks[kFBNotifyVSync] == 0 || fPorts[kFBNotifyVSync] == NULL) {
		fVSyncRunning = false;
	} else {
		fVSyncCount++;
		setAsyncReference64(ref, fPorts[kFBNotifyVSync], fCallbacks[kFBNotifyVSync], fRefcons[kFBNotifyVSync], fTask);
		args[0] = (uint32_t) now;
		args[1] = now >> 32;
		args[2] = (uint32_t) now;
		args[3] = now >> 32;
		args[4] = (uint32_t) fVSyncCount;
		args[5] = fVSyncCount >> 32;
		send = true;
		armVSync();
	}
	IOLockUnlock(fLock);
	if (send) {
		sendAsyncResult64WithOptions(ref, kIOReturnSuccess, args, 6, kIOUserNotifyOptionCanDrop);
	}
}

IOReturn
IOMobileFramebufferUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments * args,
    IOExternalMethodDispatch * dispatch, OSObject * target, void * reference)
{
	const uint64_t * in = args->scalarInput;
	uint64_t * out = args->scalarOutput;
	MiniIOSurface * s;

	if (selector < 128 && gFBCalls[selector] < gFBTrace) {
		char procname[32] = "?";

		gFBCalls[selector]++;
		proc_selfname(procname, sizeof(procname));
		IOLog("MiniIOMobileFramebuffer: %s[%d] selector %u (scalars %u in [0x%llx 0x%llx 0x%llx 0x%llx], %u out; "
		    "structure %u in, %u out)\n", procname, proc_selfpid(), selector, args->scalarInputCount,
		    args->scalarInputCount > 0 ? in[0] : 0, args->scalarInputCount > 1 ? in[1] : 0,
		    args->scalarInputCount > 2 ? in[2] : 0, args->scalarInputCount > 3 ? in[3] : 0, args->scalarOutputCount,
		    args->structureInputSize, args->structureOutputSize);
	}

	switch (selector) {
	case kFBMethodGetDisplaySize:                   /* out: width, height */
		if (args->scalarOutputCount < 2) {
			return kIOReturnBadArgument;
		}
		out[0] = fOwner->fWidth;
		out[1] = fOwner->fHeight;
		args->scalarOutputCount = 2;
		return kIOReturnSuccess;

	case kFBMethodGetID:
		if (args->scalarOutputCount < 1) {
			return kIOReturnBadArgument;
		}
		out[0] = 1;
		args->scalarOutputCount = 1;
		return kIOReturnSuccess;

	case kFBMethodGetDotPitch:                      /* out: pixels per inch */
		if (args->scalarOutputCount < 1) {
			return kIOReturnBadArgument;
		}
		out[0] = kFBDotsPerInch * fOwner->fWidth / kFBDefaultWidth;
		args->scalarOutputCount = 1;
		return kIOReturnSuccess;

	case kFBMethodGetLayerDefaultSurface:           /* in: size wanted (or 0, 0); out: a send right for the surface */
		if (args->scalarOutputCount < 1) {
			return kIOReturnBadArgument;
		}
		s = fOwner->defaultSurface();
		if (s == NULL) {
			return kIOReturnNoMemory;
		}
		out[0] = MiniIOSurfaceMakeSendRight(fTask, s);
		args->scalarOutputCount = 1;
		return out[0] != 0 ? kIOReturnSuccess : kIOReturnNoMemory;

	case kFBMethodSwapBegin:                        /* out: the number of the new swap */
		if (args->scalarOutputCount < 1) {
			return kIOReturnBadArgument;
		}
		out[0] = OSIncrementAtomic(&fOwner->fSwapID) + 1;
		args->scalarOutputCount = 1;
		return kIOReturnSuccess;

	case kFBMethodSwapEnd:
		if (args->structureInput == NULL || args->structureInputSize < SWAP_SIZE) {
			IOLog("MiniIOMobileFramebuffer: swap request of %u bytes, expected %u\n", args->structureInputSize, SWAP_SIZE);
			return kIOReturnBadArgument;
		}
		fOwner->present((const uint8_t *) args->structureInput);
		return kIOReturnSuccess;

	case kFBMethodSwapWait:                         /* a swap is on the screen as soon as it is made */
		if (gTouchLat) {
			hakios_tl("tl: w %llu %#llx %#llx at %llu\n", args->scalarInputCount > 0 ? in[0] : 0,
			    args->scalarInputCount > 1 ? in[1] : 0, args->scalarInputCount > 2 ? in[2] : 0, micros(mach_absolute_time()));
		}
		return kIOReturnSuccess;
	case kFBMethodSwapSignal:
	case kFBMethodSwapCancel:
	case kFBMethodSwapCancelAll:
	case kFBMethodRequestPowerChange:
		if (args->scalarInputCount >= 1) {
			fOwner->blPower(in[0] != 0);
		}
		return kIOReturnSuccess;
	case kFBMethodChangeFrameInfo:
		return kIOReturnSuccess;

	case kFBMethodNotifications:                    /* in: callback (0 = off), its argument, type, 0 */
		if (args->scalarInputCount < 3 || in[2] >= kFBNotifyTypes) {
			return kIOReturnBadArgument;
		}
		IOLockLock(fLock);
		fCallbacks[in[2]] = in[0];
		fRefcons[in[2]] = in[1];
		if (in[2] == kFBNotifyVSync && in[0] != 0 && !fVSyncRunning && !fClosed) {
			fVSyncRunning = true;
			armVSync();
		}
		IOLockUnlock(fLock);
		return kIOReturnSuccess;

	case kFBMethodSupportedFrameInfo:               /* in: type; out: how many, and their tags: none */
		if (args->scalarOutputCount >= 1) {
			out[0] = 0;
			args->scalarOutputCount = 1;
		}
		if (args->structureOutput != NULL) {
			bzero(args->structureOutput, args->structureOutputSize);
		}
		return kIOReturnSuccess;

	case kFBMethodGetBlock:                         /* in: which block; out: its bytes */
		if (args->structureOutput == NULL) {
			return kIOReturnBadArgument;
		}
		bzero(args->structureOutput, args->structureOutputSize);
		if (args->scalarInputCount >= 1 && in[0] == 0x40 && args->structureOutputSize >= 12) {
			/* the current mode: its colour and timing identifiers */
			uint32_t ids[2] = { kFBColorID, kFBTimingID };

			memcpy((uint8_t *) args->structureOutput + 4, ids, sizeof(ids));
		}
		return kIOReturnSuccess;

	case kFBMethodGetCurrentAbsoluteTime:
		if (args->scalarOutputCount < 1) {
			return kIOReturnBadArgument;
		}
		out[0] = mach_absolute_time();
		args->scalarOutputCount = 1;
		return kIOReturnSuccess;

	default:
		break;
	}

	if (selector < 128 && !(gFBLogged[selector / 64] & (1ULL << (selector % 64)))) {
		gFBLogged[selector / 64] |= 1ULL << (selector % 64);
		IOLog("MiniIOMobileFramebuffer: selector %u not implemented (scalars %u in [0x%llx 0x%llx 0x%llx], %u out; "
		    "structure %u in, %u out)\n", selector, args->scalarInputCount, args->scalarInputCount > 0 ? in[0] : 0,
		    args->scalarInputCount > 1 ? in[1] : 0, args->scalarInputCount > 2 ? in[2] : 0, args->scalarOutputCount,
		    args->structureInputSize, args->structureOutputSize);
	}
	/* a request that only sets something is accepted; one that wants an answer gets zeros */
	if (args->scalarOutputCount != 0) {
		bzero(out, args->scalarOutputCount * sizeof(out[0]));
	}
	if (args->structureOutput != NULL && args->structureOutputSize != 0) {
		bzero(args->structureOutput, args->structureOutputSize);
	}
	return kIOReturnSuccess;
}

/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * */

/*
 * IOMobileFramebuffer.framework counts the displays it should wait for by looking for
 * children of /arm-io in the device tree whose device_type is "display-subsystem".
 */
static void
publishDisplayNode(void)
{
	IORegistryEntry * armio = IORegistryEntry::fromPath("/arm-io", gIODTPlane);
	IORegistryEntry * node;
	OSDictionary * props;
	OSData * data;

	if (armio == NULL) {
		IOLog("MiniIOMobileFramebuffer: no /arm-io in the device tree\n");
		return;
	}
	node = OSTypeAlloc(IORegistryEntry);
	props = OSDictionary::withCapacity(4);
	if (node != NULL && props != NULL) {
		data = OSData::withBytes("display-subsystem", sizeof("display-subsystem"));
		props->setObject("device_type", data);
		OSSafeReleaseNULL(data);
		data = OSData::withBytes("redwood,framebuffer", sizeof("redwood,framebuffer"));
		props->setObject("compatible", data);
		OSSafeReleaseNULL(data);
		data = OSData::withBytes("disp0", sizeof("disp0"));
		props->setObject("name", data);
		OSSafeReleaseNULL(data);
		if (node->init(props)) {
			node->setName("disp0");
			node->attachToParent(armio, gIODTPlane);
		}
	}
	OSSafeReleaseNULL(props);
	OSSafeReleaseNULL(node);
	armio->release();
}

/*
 * The graphics accelerator. There is none, but CoreAnimation waits half a minute for a
 * service of this class to appear before it looks for a GPU at all (once per process). An
 * accelerator without the properties that name its Metal and OpenGL ES drivers is passed
 * over by both, which leaves CoreAnimation with its software renderer, as before.
 */
class IOAcceleratorES : public IOService
{
	OSDeclareDefaultStructors(IOAcceleratorES);
};

OSDefineMetaClassAndStructors(IOAcceleratorES, IOService);

static void
publishAccelerator(IOService * provider)
{
	IOAcceleratorES * accelerator = OSTypeAlloc(IOAcceleratorES);

	if (accelerator != NULL && accelerator->init() && accelerator->attach(provider)) {
		accelerator->setName("sgx");
		accelerator->registerService();
	}
	OSSafeReleaseNULL(accelerator);
}

/*
 * A picture from inside the kernel (the GPU driver's first ones): rows of 32-bit pixels, put at
 * the top left corner of the panel as they are and cut to its size.
 */
extern "C" void
MiniIOMobileFramebufferShow(const uint8_t * pixels, uint32_t width, uint32_t height, uint32_t rowBytes)
{
	uint32_t columns = width < vinfo.v_width ? width : (uint32_t) vinfo.v_width;
	uint32_t rows = height < vinfo.v_height ? height : (uint32_t) vinfo.v_height;

	if (vinfo.v_baseaddr == 0 || vinfo.v_depth != 32) {
		return;
	}
	for (uint32_t y = 0; y < rows; y++) {
		memcpy((void *) (vinfo.v_baseaddr + (size_t) y * vinfo.v_rowbytes), pixels + (size_t) y * rowBytes,
		    (size_t) columns * 4);
	}
}

void
MiniIOMobileFramebufferStart(IOService * provider)
{
	IOMobileFramebuffer * fb = OSTypeAlloc(IOMobileFramebuffer);

	if (fb == NULL || !fb->init() || !fb->attach(provider)) {
		OSSafeReleaseNULL(fb);
		return;
	}
	if (fb->start(provider)) {
		publishDisplayNode();
		publishAccelerator(provider);
	} else {
		fb->detach(provider);
	}
	fb->release();
}
