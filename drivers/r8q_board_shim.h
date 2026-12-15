#ifndef _R8Q_BOARD_SHIM_H_
#define _R8Q_BOARD_SHIM_H_
#include <stdint.h>
struct hakios_board {
    const char *name;
    struct { uint64_t tlmm; } pins;
    struct { uint64_t cmd_db, cmd_db_size, rsc; uint32_t tcs_offset; } rpmh;
};
static inline const struct hakios_board *hakios_board(void) {
    static const struct hakios_board b = {
        .name = "r8q",
        .pins = { .tlmm = 0x0f900000ULL },
        .rpmh = { .cmd_db = 0x80860000ULL, .cmd_db_size = 0x20000ULL, .rsc = 0x18220000ULL, .tcs_offset = 0xd00u },
    };
    return &b;
}
#endif
