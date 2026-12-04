#ifndef PS2_REGION_H
#define PS2_REGION_H

#include "ps2_runtime.h"

/*
 * Region / build selection for Ace Combat 5.
 *   US  (SLUS_208.51): entry 0x0031C138
 *   JP  (SLPS_254.18, incl. JP-based Chinese localization): entry 0x0031C460
 */
#define AC5_ENTRY_US  0x0031C138u
#define AC5_ENTRY_JP  0x0031C460u

static inline int ac5_is_jp(void) {
    return ps2_entry_point == AC5_ENTRY_JP;
}

static inline u32 ac5_addr(u32 us, u32 jp) {
    return ac5_is_jp() ? jp : us;
}

static inline const char *ac5_game_id(void) {
    return ac5_is_jp() ? "SLPS-25418" : "SLUS-20851";
}

static inline const char *ac5_symbols_path(void) {
    return ac5_is_jp() ? "config/jp/game_symbols.txt" : "config/game_symbols.txt";
}

#endif
