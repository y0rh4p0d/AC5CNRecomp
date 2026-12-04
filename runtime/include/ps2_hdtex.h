#ifndef PS2_HDTEX_H
#define PS2_HDTEX_H

#include "ps2_runtime.h"

/* Load HD texture replacements from a mod's textures/ directory.
   Supports both textures.txt (<16-hex-hash> = <relative-file>) and
   auto-discovered <16-hex-hash>.png / .tga files.
   Returns number of texture mappings registered from this directory. */
int ps2_hdtex_load_dir(const char *dir, int priority, const char *mod_id);

/* Fast check: non-zero if any HD texture overrides are registered or
   PS2_HDTEX_DUMP=1 is enabled. */
int ps2_hdtex_active(void);

/* Deterministic 64-bit FNV-1a content hash over (w, h, rgba[w*h*4]). */
u64 ps2_hdtex_hash(const u8 *rgba, u32 w, u32 h);

/* Look up an HD replacement for a decoded PS2 RGBA texture.
   Returns 1 on hit (setting *out_rgba, *out_w, *out_h; pointer remains valid
   for the lifetime of the process), 0 on miss. */
int ps2_hdtex_lookup(const u8 *rgba, u32 w, u32 h,
                     const u8 **out_rgba, u32 *out_w, u32 *out_h);

/* Log summary of registered and matched HD textures. */
void ps2_hdtex_report(void);

#endif
