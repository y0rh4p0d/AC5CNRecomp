#include "ps2_runtime.h"
#include "ps2_hle.h"
#include "ps2_iop_bridge.h"
#include "ps2_vfs.h"
#include "ps2_capture.h"
#include "ps2_statecap.h"
#include "ps2_modapi.h"
#include "ps2_settings.h"
#include "ps2_gfxq.h"
#include "rn.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int failures = 0;

#define CHECK(cond, msg) do { \
    if (!(cond)) { \
        fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, msg); \
        failures++; \
    } \
} while (0)

const ps2_func_entry ps2_func_table[1] = {{0}};
const unsigned ps2_func_count = 0;
const u32 ps2_entry_point = 0x00100000u;
const ps2_symbol ps2_symbols[1] = {{0}};
const unsigned ps2_symbol_count = 0;

/* Minimal link stubs for unrelated subsystems */
int ps2_diag_armed = 0;
int g_cap_shallow = 0;
int g_cap_deep = 0;
volatile int ps2_capture_request = 0;
u64 gs_guest_frames = 0;
int rn_taps_on = 0;
int rn_intents_pending = 0;

int  ps2_gs_present(void) { return 1; }
void ps2_gs_stats(u64 *p, u64 *px, u64 *r) { *p = *px = *r = 0; }
void ps2_gs_census_reset(void) {}
unsigned ps2_vblank_budget(void) { return 0; }
void ps2_finish(const char *why) { (void)why; }
void ps2_capture_report(const char *why) { (void)why; }
void ps2_statecap_register(const char *name, void (*fn)(const char *dir)) { (void)name; (void)fn; }
int  ps2_state_dump_pending(void) { return 0; }
void ps2_state_dump_numbered(const char *why) { (void)why; }
void ps2_state_dump_if_armed(void) {}
void ps2_settings_apply_game_patches(void) {}
void ps2_modapi_field_tick(void) {}
void ps2_pad_latch(void) {}
void ps2_ipu_report(void) {}
void ps2_hdfmv_on_cd_read(u32 lsn, u32 sectors) { (void)lsn; (void)sectors; }
void ps2_speed_sample(u64 a, u64 b) { (void)a; (void)b; }
void ps2_sif_set_reg(u32 reg, u32 val) { (void)reg; (void)val; }
u32  ps2_sif_get_reg(u32 reg) { (void)reg; return 0; }
void ps2_sif_reg_write(u32 addr, u32 val) { (void)addr; (void)val; }
u32  ps2_sif_reg_read(u32 addr) { (void)addr; return 0; }
void ps2_gs_write_reg(u32 reg, u64 val) { (void)reg; (void)val; }
void ps2_gs_hwreg_pair(u64 lo, u64 hi) { (void)lo; (void)hi; }
void ps2_gs_hwreg_stream(const void *data, u32 qwc) { (void)data; (void)qwc; }
void ps2_vif_write(int which, u32 word) { (void)which; (void)word; }
void ps2_vif_fifo(int which, const ps2_reg128 *q) { (void)which; (void)q; }
int  ps2_vif_stalled(int which) { (void)which; return 0; }
void ps2_vif_clear_stall(int which) { (void)which; }
void ps2_vif_fbrst(int which, u32 val) { (void)which; (void)val; }
void ps2_vif_note_tag(int ch, u32 tadr, u32 lo, u32 hi) { (void)ch; (void)tadr; (void)lo; (void)hi; }
u32  ps2_ipu_read32(u32 a) { (void)a; return 0; }
void ps2_ipu_write32(u32 a, u32 v) { (void)a; (void)v; }
void ps2_ipu_dma_in(const void *qw, u32 n) { (void)qw; (void)n; }
void ps2_ipu_dma_out(void *dst, u32 n) { (void)dst; (void)n; }
u32  ps2_ipu_in_space(void) { return 0; }
u32  ps2_ipu_out_avail(void) { return 0; }
u32  ps2_ipu_want(void) { return 0; }
u32  ps2_ipu_out_pos(void) { return 0; }
void ps2_gfxq_vif_qw(int ch, const ps2_reg128 *q, u32 n) { (void)ch; (void)q; (void)n; }
void ps2_gfxq_gif_qw(const ps2_reg128 *q, u32 n) { (void)q; (void)n; }
void ps2_gfxq_vif_word(int ch, u32 w) { (void)ch; (void)w; }
void ps2_gfxq_vif_clear(int ch) { (void)ch; }
void ps2_gfxq_fbrst(int ch, u32 v) { (void)ch; (void)v; }
void ps2_gfxq_mmio(u32 a, u32 v) { (void)a; (void)v; }
void ps2_gfxq_gs_priv(u32 a, u64 v) { (void)a; (void)v; }
void ps2_gfxq_drain(void) {}
void ps2_cap_vif_qw(int ch, const void *q, u32 n) { (void)ch; (void)q; (void)n; }
void ps2_cap_gif_qw(const void *q, u32 n) { (void)q; (void)n; }
void ps2_cap_vif_word(int ch, u32 w) { (void)ch; (void)w; }
void ps2_cap_vif_clear(int ch) { (void)ch; }
void ps2_cap_vif_reset(int ch, u32 v) { (void)ch; (void)v; }
void ps2_cap_mmio(u32 a, u32 v) { (void)a; (void)v; }
void ps2_cap_priv(u32 a, u64 v) { (void)a; (void)v; }
void rn_dma_transfer_slow(int ch, u32 madr, u32 qwc, int after) { (void)ch; (void)madr; (void)qwc; (void)after; }
void rn_dma_attrib_slow(int ch, u32 tadr) { (void)ch; (void)tadr; }
void ps2_vu_control_stop(ps2_ctx *ctx, u32 val) { (void)ctx; (void)val; }
void ps2_vu0_callms(ps2_ctx *ctx, u32 addr) { (void)ctx; (void)addr; }
int  ps2_vfs_ready(void) { return 0; }
const ps2_disc_file *ps2_vfs_find(const char *name) { (void)name; return NULL; }
int  ps2_vfs_read(const ps2_disc_file *f, u64 pos, u32 len, void *dst) { (void)f; (void)pos; (void)len; (void)dst; return -1; }

void ps2_build_dispatch(void);
void ps2_kernel_init(void);
void hle_sceSifBindRpc(ps2_ctx *ctx);
void hle_sceSifCallRpc(ps2_ctx *ctx);
void hle_sceSifLoadModule(ps2_ctx *ctx);
void hle_sceSifLoadStartModuleBuffer(ps2_ctx *ctx);
void hle_sceSifGetOtherData(ps2_ctx *ctx);
void hle_sceSifAllocIopHeap(ps2_ctx *ctx);
void hle_sceSifFreeIopHeap(ps2_ctx *ctx);

static int g_hle_fallback_calls = 0;
static int dummy_hle_rpc(ps2_ctx *ctx, u32 fno, u32 send, int ssize, u32 recv, int rsize) {
    (void)ctx; (void)fno; (void)send; (void)ssize;
    g_hle_fallback_calls++;
    if (recv && rsize >= 4) ps2_w32(recv, 0xCAFE1234u);
    return 0;
}

static void put_u16_le(u8 *p, u16 v) { memcpy(p, &v, 2); }
static void put_u32_le(u8 *p, u32 v) { memcpy(p, &v, 4); }

/* Build a minimal relocatable MIPS R3000A IRX ELF in guest EE RAM:
 *   lui  $t0, 0x0010          (0x3C080010)
 *   lui  $t1, 0x1357          (0x3C091357)
 *   ori  $t1, $t1, 0x2468     (0x35292468)
 *   sw   $t1, 0($t0)          (0xAD090000)  -> writes 0x13572468 to IOP RAM 0x00100000
 *   jr   $ra                  (0x03E00008)
 *   addiu $v0, $zero, 0       (0x24020000)  -> MODULE_RESIDENT_END (0)
 */
static void build_test_irx_in_ee(u32 guest_addr) {
    u8 img[0x100];
    memset(img, 0, sizeof img);

    /* ELF32 header (52 bytes) */
    img[0] = 0x7F; img[1] = 'E'; img[2] = 'L'; img[3] = 'F';
    img[4] = 1; /* ELFCLASS32 */
    img[5] = 1; /* ELFDATA2LSB */
    img[6] = 1; /* EV_CURRENT */
    put_u16_le(img + 16, 0xFF80u); /* ET_SCE_IOPRELEXEC */
    put_u16_le(img + 18, 8u);      /* EM_MIPS */
    put_u32_le(img + 20, 1u);      /* e_version */
    put_u32_le(img + 24, 0u);      /* e_entry (relative offset 0) */
    put_u32_le(img + 28, 52u);     /* e_phoff */
    put_u32_le(img + 32, 0u);      /* e_shoff */
    put_u16_le(img + 40, 52u);     /* e_ehsize */
    put_u16_le(img + 42, 32u);     /* e_phentsize */
    put_u16_le(img + 44, 1u);      /* e_phnum */

    /* Program header PT_LOAD (32 bytes at offset 52..84) */
    put_u32_le(img + 52 + 0,  1u);    /* p_type = PT_LOAD */
    put_u32_le(img + 52 + 4,  0x80u); /* p_offset */
    put_u32_le(img + 52 + 8,  0u);    /* p_vaddr */
    put_u32_le(img + 52 + 12, 0u);    /* p_paddr */
    put_u32_le(img + 52 + 16, 24u);   /* p_filesz (6 insns) */
    put_u32_le(img + 52 + 20, 24u);   /* p_memsz */
    put_u32_le(img + 52 + 24, 5u);    /* PF_R | PF_X */
    put_u32_le(img + 52 + 28, 4u);    /* p_align */

    /* R3000A code at offset 0x80 */
    put_u32_le(img + 0x80 + 0,  0x3C080010u);
    put_u32_le(img + 0x80 + 4,  0x3C091357u);
    put_u32_le(img + 0x80 + 8,  0x35292468u);
    put_u32_le(img + 0x80 + 12, 0xAD090000u);
    put_u32_le(img + 0x80 + 16, 0x03E00008u);
    put_u32_le(img + 0x80 + 20, 0x24020000u);

    ps2_put_mem(guest_addr, img, sizeof img);
}

int main(void) {
    ps2_mem_init();
    ps2_build_dispatch();
    ps2_kernel_init();
    ps2_sif_hle_init();
    ps2_rpc_register(0x4E554649u, dummy_hle_rpc, "nufile-test");

    ps2_ctx ctx = {0};
    u32 cd = 0x00010000u;
    u32 recv = 0x00010200u;

    /* 1) Dual-mode OFF: HLE serves 0x4E554649, ps2xIOP inactive */
    ps2_iop_emu_set_enabled(0);
    CHECK(!ps2_iop_emu_enabled(), "PS2_IOP_EMU disabled by default");
    CHECK(!ps2_iop_emu_can_bind_rpc(0x80001300u), "ps2xIOP inactive when disabled");
    ctx.r[4].ud[0] = cd; ctx.r[5].ud[0] = 0x4E554649u; ctx.r[6].ud[0] = 0;
    hle_sceSifBindRpc(&ctx);
    ctx.r[4].ud[0] = cd; ctx.r[5].ud[0] = 1; ctx.r[6].ud[0] = 0;
    ctx.r[7].ud[0] = 0; ctx.r[8].ud[0] = 0; ctx.r[9].ud[0] = recv;
    ctx.r[10].ud[0] = 4; ctx.r[11].ud[0] = 0; ctx.r[12].ud[0] = 0;
    hle_sceSifCallRpc(&ctx);
    CHECK(g_hle_fallback_calls == 1 && ps2_r32(recv) == 0xCAFE1234u,
          "HLE RPC works when PS2_IOP_EMU=0");

    /* 2) Dual-mode ON: initialize ps2xIOP */
    ps2_iop_emu_set_enabled(1);
    ps2_iop_emu_init(NULL);
    CHECK(ps2_iop_emu_enabled(), "PS2_IOP_EMU enabled");

    /* 3) Load and execute real R3000A IRX from EE RAM buffer */
    u32 irx_buf = 0x00020000u;
    u32 mod_res = 0x00010300u;
    build_test_irx_in_ee(irx_buf);
    ctx.r[4].ud[0] = irx_buf; ctx.r[5].ud[0] = 0; ctx.r[6].ud[0] = 0; ctx.r[7].ud[0] = mod_res;
    hle_sceSifLoadStartModuleBuffer(&ctx);
    s32 mod_id = ctx.r[2].sw[0];
    CHECK(mod_id > 0, "hle_sceSifLoadStartModuleBuffer loaded real R3000A IRX");
    CHECK(ps2_r32(mod_res) == 0u, "IRX entry returned MODULE_RESIDENT_END (0)");

    /* Verify R3000A code wrote 0x13572468 to IOP RAM 0x00100000 via sceSifGetOtherData */
    u32 rd_struct = 0x00010400u;
    u32 ee_dst = 0x00010500u;
    ps2_w32(ee_dst, 0u);
    ctx.r[4].ud[0] = rd_struct; ctx.r[5].ud[0] = 0x00100000u;
    ctx.r[6].ud[0] = ee_dst;    ctx.r[7].ud[0] = 4u;
    hle_sceSifGetOtherData(&ctx);
    CHECK(ps2_r32(ee_dst) == 0x13572468u,
          "R3000A IRX wrote 0x13572468 to IOP RAM and sceSifGetOtherData read it back");

    /* 4) Separate allocator test:
     *    - Mode 1 (hybrid): EE SifAllocIopHeap uses AC5 native iop_heap (0x1C040000+)
     *      separate from ps2xIOP's internal 2MB module heap (no contention).
     *    - Mode 2 (full-accuracy): EE SifAllocIopHeap uses ps2xIOP's raw 2MB IOP
     *      physical allocator (< PS2_IOP_RAM_SIZE) so real R3000A audio IRXs can DMA. */
    ctx.r[4].ud[0] = 256u;
    hle_sceSifAllocIopHeap(&ctx);
    u32 hle_buf = ctx.r[2].uw[0];
    CHECK(hle_buf >= PS2_IOP_RAM_BASE && hle_buf < PS2_IOP_RAM_BASE + PS2_IOP_RAM_SIZE,
          "Mode 1 hybrid SifAllocIopHeap uses AC5 native iop_heap (0x1C040000+)");
    ctx.r[4].ud[0] = hle_buf;
    hle_sceSifFreeIopHeap(&ctx);
    CHECK(ctx.r[2].sw[0] == 0, "Mode 1 SifFreeIopHeap frees from AC5 native iop_heap");

    ps2_iop_emu_set_enabled(2);
    ctx.r[4].ud[0] = 256u;
    hle_sceSifAllocIopHeap(&ctx);
    u32 iop_buf = ctx.r[2].uw[0];
    CHECK(iop_buf != 0u && iop_buf < PS2_IOP_RAM_SIZE,
          "Mode 2 full-accuracy SifAllocIopHeap returns raw 2MB IOP physical address");

    u32 ee_src = 0x00010600u;
    u32 sdd = 0x00010700u;
    ps2_w32(ee_src, 0xDEADBEEFu);
    ps2_w32(sdd + 0, ee_src);
    ps2_w32(sdd + 4, iop_buf);
    ps2_w32(sdd + 8, 4u);
    ps2_w32(sdd + 12, 0u);
    ctx.r[3].sw[0] = 119; /* SifSetDma */
    ctx.r[4].ud[0] = sdd; ctx.r[5].ud[0] = 1u;
    ps2_syscall(&ctx);
    u32 readback = 0;
    CHECK(ps2_iop_emu_read_mem(iop_buf, &readback, 4) && readback == 0xDEADBEEFu,
          "Mode 2 SifSetDma transfers EE RAM into ps2xIOP 2MB RAM");

    ctx.r[4].ud[0] = iop_buf;
    hle_sceSifFreeIopHeap(&ctx);
    CHECK(ctx.r[2].sw[0] == 0, "Mode 2 SifFreeIopHeap succeeds");
    ps2_iop_emu_set_enabled(1);

    /* 5) Host-owned peripheral services (MCSERV, PADMAN/DBCMAN, USBD/FS2/LGDEV)
     *    must yield to AC5 native HLE in BOTH mode 1 and mode 2 so they never
     *    conflict with SDL input / saves or busy-spin on unemulated OHCI USB. */
    u32 path_buf = 0x00010800u;
    const char *dbc_path = "cdrom0:\\DBCMAN.IRX;1";
    ps2_put_mem(path_buf, dbc_path, strlen(dbc_path) + 1);
    ctx.r[4].ud[0] = path_buf; ctx.r[5].ud[0] = 0; ctx.r[6].ud[0] = 0; ctx.r[7].ud[0] = 0;
    hle_sceSifLoadModule(&ctx);
    CHECK(!ps2_iop_emu_can_bind_rpc(0x80001300u),
          "DBCMAN SID 0x80001300 yields to AC5 native dbc_rpc");

    const char *mc_path = "rom0:MCSERV";
    ps2_put_mem(path_buf, mc_path, strlen(mc_path) + 1);
    ctx.r[4].ud[0] = path_buf; ctx.r[5].ud[0] = 0; ctx.r[6].ud[0] = 0; ctx.r[7].ud[0] = 0;
    hle_sceSifLoadModule(&ctx);
    CHECK(!ps2_iop_emu_can_bind_rpc(0x80000400u),
          "MCSERV SID 0x80000400 yields to AC5 native ps2_memcard_rpc");
    CHECK(!ps2_iop_emu_can_bind_rpc(0x046D046Du),
          "LGDEV SID 0x046D046D yields to AC5 native lgdev_rpc");
    CHECK(!ps2_iop_emu_can_bind_rpc(0x000695DDu),
          "Mode 1: NUSNDSTR SID 0x000695DD yields to AC5 native nusound_rpc");
    CHECK(!ps2_iop_emu_can_bind_rpc(0x81000201u),
          "Mode 1: NUSOUND SID 0x81000201 yields to AC5 native nusndstr_rpc");
    CHECK(!ps2_iop_emu_can_bind_rpc(0x4E554649u),
          "Mode 1: NUFILE SID 0x4E554649 yields to AC5 native nufile_rpc");

    ps2_iop_emu_set_enabled(2);
    CHECK(!ps2_iop_emu_can_bind_rpc(0x80001300u),
          "Mode 2: DBCMAN SID 0x80001300 still yields to host pad stack");
    CHECK(!ps2_iop_emu_can_bind_rpc(0x80000400u),
          "Mode 2: MCSERV SID 0x80000400 still yields to host memcard");
    CHECK(!ps2_iop_emu_can_bind_rpc(0x046D046Du),
          "Mode 2: LGDEV SID 0x046D046D still yields to host stub");
    ps2_iop_emu_set_enabled(1);

    /* 6) HLE coexistence: AC5 custom SID still falls back cleanly to HLE */
    ps2_w32(recv, 0u);
    ctx.r[4].ud[0] = cd; ctx.r[5].ud[0] = 0x4E554649u; ctx.r[6].ud[0] = 0;
    hle_sceSifBindRpc(&ctx);
    ctx.r[4].ud[0] = cd; ctx.r[5].ud[0] = 1; ctx.r[6].ud[0] = 0;
    ctx.r[7].ud[0] = 0; ctx.r[8].ud[0] = 0; ctx.r[9].ud[0] = recv;
    ctx.r[10].ud[0] = 4; ctx.r[11].ud[0] = 0; ctx.r[12].ud[0] = 0;
    hle_sceSifCallRpc(&ctx);
    CHECK(g_hle_fallback_calls == 2 && ps2_r32(recv) == 0xCAFE1234u,
          "Unclaimed SID falls back cleanly to AC5 native HLE");

    ps2_iop_emu_tick_ee_cycles(100000ull);
    ps2_iop_emu_report();
    ps2_iop_emu_shutdown();

    if (failures) {
        fprintf(stderr, "iop_bridge_test: %d FAILED\n", failures);
        _exit(1);
    }
    printf("iop_bridge_test: ALL PASS\n");
    _exit(0);
}
