#ifndef PS2_HDFMV_H
#define PS2_HDFMV_H

#include "ps2_runtime.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Register HD MP4 movie replacements from a mod's movies/ directory.
   Matches known Ace Combat 5 JP/CN movie names (op_j.mp4, v00_j.mp4,
   v18_j.mp4, r06..v17.mp4, b01..b27b.mp4) and optional movies.txt.
   Returns number of movie mappings registered from this directory. */
int ps2_hdfmv_load_dir(const char *dir, int priority, const char *mod_id);

/* Non-zero if at least one HD movie replacement is registered. */
int ps2_hdfmv_available(void);

/* Non-zero if the most recent FMV sector read belongs to a story FMV
   (SMV/MOVIE*.PAC) rather than a briefing FMV (SMV/BRIEF.PAC). Works even
   without HD MP4 replacements installed. */
int ps2_hdfmv_last_movie_is_story(void);

/* Monotonic counter incremented on every PS2 IPU CSC frame decode (mbc >= 256).
   Used to distinguish live FMV playback from normal 2D menus/UI. */
u32 ps2_hdfmv_csc_seq(void);

/* Notify CDVD/VFS sector read so we detect movie playback start/loop. */
void ps2_hdfmv_on_cd_read(u32 lsn, u32 sectors);

/* Notify IPU CSC completion (1:1 lockstep with PS2 video frames). */
void ps2_hdfmv_on_csc(u32 mbc);

/* Called once per rendered Vulkan frame with saw_movie_strips (1 if the frame
   contained PS2 movie strips, 0 otherwise) to auto-close idle decoders. */
void ps2_hdfmv_frame_tick(int saw_movie_strips);

/* Acquire current decoded 1080p BGRA frame for Vulkan upload.
   Returns 1 if an HD frame is active and ready (setting *out_bgra, *out_w,
   *out_h, *out_gen; caller MUST call ps2_hdfmv_release_frame() after copying
   out of *out_bgra), or 0 if no HD movie is active. */
int ps2_hdfmv_acquire_frame(const u8 **out_bgra, u32 *out_w, u32 *out_h,
                            u32 *out_gen);
void ps2_hdfmv_release_frame(void);

/* Shutdown background decoder and log summary. */
void ps2_hdfmv_shutdown(void);

#ifdef __cplusplus
}
#endif

#endif
