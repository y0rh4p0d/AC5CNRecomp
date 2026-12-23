#ifndef PS2_IOP_BRIDGE_H
#define PS2_IOP_BRIDGE_H

#include "ps2_runtime.h"

#ifdef __cplusplus
extern "C" {
#endif

/* PS2_IOP_EMU modes:
 *   0 = off (pure AC5 native HLE)
 *   1 = hybrid (ps2xIOP for generic/custom IRXs; AC5 native HLE & separate heap for audio/file/cdvd/mc)
 *   2 = full-accuracy ps2xIOP (runs real NUSOUND/NUSNDSTR/NUFILE/LIBSD/SPU2 IRXs on R3000A with native 2MB IOP heap; only MCSERV/PADMAN remain host-owned) */
int  ps2_iop_emu_enabled(void);
void ps2_iop_emu_set_enabled(int mode);

void ps2_iop_emu_init(const char *disc_path);
void ps2_iop_emu_reset(void);
void ps2_iop_emu_shutdown(void);
void ps2_iop_emu_tick_ee_cycles(u64 ee_cycles);

int  ps2_iop_emu_load_module(const char *path, const void *args, u32 arg_size,
                             s32 *out_id, s32 *out_res);
int  ps2_iop_emu_load_module_buf(u32 guest_addr, const void *args, u32 arg_size,
                                 s32 *out_id, s32 *out_res);
int  ps2_iop_emu_stop_module(s32 module_id, s32 *out_res);
s32  ps2_iop_emu_find_module_by_addr(u32 iop_addr);

int  ps2_iop_emu_can_bind_rpc(u32 sid);
int  ps2_iop_emu_call_rpc(ps2_ctx *ctx, u32 cd, u32 sid, u32 fno, u32 mode,
                          u32 send, u32 ssize, u32 recv, u32 rsize,
                          u32 endfn, u32 para, int *out_rc);
void ps2_iop_emu_on_sif_dma(u32 src, u32 dst, u32 size, int after);
void ps2_iop_emu_on_get_other_data(u32 src, u32 dst, u32 size, int after);

u32  ps2_iop_emu_alloc(u32 size, u32 align);
int  ps2_iop_emu_free(u32 addr);
int  ps2_iop_emu_read_mem(u32 iop_addr, void *dst, size_t size);
int  ps2_iop_emu_write_mem(u32 iop_addr, const void *src, size_t size);

u32  ps2_iop_emu_audio_mix(s16 *out, u32 frames);
void ps2_iop_emu_report(void);

#ifdef __cplusplus
}
#endif

#endif
