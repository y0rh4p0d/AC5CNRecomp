#include "ps2_runtime.h"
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

/* Minimal hooks/entries for testing ps2_kernel.c + ps2_hw.c */
static volatile u32 g_seen_intc_gp = 0;
static volatile u32 g_seen_dmac_gp = 0;
static volatile u32 g_seen_intc_arg = 0;
static volatile int g_worker_ran = 0;
static volatile int g_worker_sleep_ret = -999;

static void stub_intc_handler(ps2_ctx *ctx) {
    g_seen_intc_gp = ctx->r[28].uw[0];
    g_seen_intc_arg = ctx->r[5].uw[0];
}

static void stub_dmac_handler(ps2_ctx *ctx) {
    g_seen_dmac_gp = ctx->r[28].uw[0];
}

static void worker_change_prio_and_exit(ps2_ctx *ctx) {
    /* Change own priority from 40 -> 20, then return (should become DORMANT & restore prio 40) */
    ctx->r[3].sw[0] = 41; /* ChangeThreadPriority */
    ctx->r[4].ud[0] = 0;
    ctx->r[5].ud[0] = 20;
    ps2_syscall(ctx);
    g_worker_ran = 1;
}

static void worker_sleep_once(ps2_ctx *ctx) {
    ctx->r[3].sw[0] = 50; /* SleepThread */
    ps2_syscall(ctx);
    g_worker_sleep_ret = ctx->r[2].sw[0];
}

const ps2_func_entry ps2_func_table[] = {
    { 0x00100100u, stub_intc_handler },
    { 0x00100200u, stub_dmac_handler },
    { 0x00100300u, worker_change_prio_and_exit },
    { 0x00100400u, worker_sleep_once },
};
const unsigned ps2_func_count = sizeof(ps2_func_table) / sizeof(ps2_func_table[0]);
const u32 ps2_entry_point = 0x00100000u;
const ps2_symbol ps2_symbols[1] = {{0}};
const unsigned ps2_symbol_count = 0;

/* Minimal link stubs for subsystems not under test */
int ps2_diag_armed = 0;
int g_cap_shallow = 0;
int g_cap_deep = 0;
volatile int ps2_capture_request = 0;
u64 gs_guest_frames = 0;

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

static u64 g_gif_qwc_seen = 0;
void ps2_gfxq_vif_qw(int ch, const ps2_reg128 *q, u32 n) { (void)ch; (void)q; (void)n; }
void ps2_gfxq_gif_qw(const ps2_reg128 *q, u32 n) { (void)q; g_gif_qwc_seen += n; }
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

int rn_taps_on = 0;
int rn_intents_pending = 0;
void rn_dma_transfer_slow(int ch, u32 madr, u32 qwc, int after) { (void)ch; (void)madr; (void)qwc; (void)after; }
void rn_dma_attrib_slow(int ch, u32 tadr) { (void)ch; (void)tadr; }
void ps2_vu_control_stop(ps2_ctx *ctx, u32 val) { (void)ctx; (void)val; }
void ps2_vu0_callms(ps2_ctx *ctx, u32 addr) { (void)ctx; (void)addr; }
int  ps2_iop_emu_enabled(void) { return 0; }
void ps2_iop_emu_tick_ee_cycles(u64 c) { (void)c; }
void ps2_iop_emu_on_sif_dma(u32 s, u32 d, u32 sz, int a) { (void)s; (void)d; (void)sz; (void)a; }
int  ps2_iop_emu_write_mem(u32 a, const void *src, size_t sz) { (void)a; (void)src; (void)sz; return 0; }

void ps2_build_dispatch(void);
void ps2_kernel_init(void);
void ps2_kernel_run_intc(ps2_ctx *ctx, int cause);
void ps2_kernel_run_dmac(ps2_ctx *ctx, int cause);

static s32 call_sys(ps2_ctx *ctx, s32 num, u32 a0, u32 a1, u32 a2, u32 a3) {
    ctx->r[3].sw[0] = num;
    ctx->r[4].ud[0] = a0;
    ctx->r[5].ud[0] = a1;
    ctx->r[6].ud[0] = a2;
    ctx->r[7].ud[0] = a3;
    ps2_syscall(ctx);
    return ctx->r[2].sw[0];
}

static void test_kernel_syscalls(void) {
    ps2_ctx ctx = {0};

    /* Main thread (tid 0) priority, wakeup, cancel, sleep */
    CHECK(call_sys(&ctx, 41, 0, 32, 0, 0) == 64, "ChangeThreadPriority(0, 32) returns old prio 64");
    CHECK(call_sys(&ctx, 51, 0, 0, 0, 0) == 0, "WakeupThread(0) returns 0");
    CHECK(call_sys(&ctx, 51, 0, 0, 0, 0) == 0, "second WakeupThread(0) returns 0");
    CHECK(call_sys(&ctx, 53, 0, 0, 0, 0) == 2, "CancelWakeupThread(0) returns previous wakeup count 2");
    CHECK(call_sys(&ctx, 53, 0, 0, 0, 0) == 0, "CancelWakeupThread(0) after reset returns 0");
    CHECK(call_sys(&ctx, 51, 0, 0, 0, 0) == 0, "WakeupThread(0) primes sleep");
    CHECK(call_sys(&ctx, 50, 0, 0, 0, 0) == 0, "SleepThread() returns self_tid 0");

    /* Invalid thread IDs */
    CHECK(call_sys(&ctx, 51, 999, 0, 0, 0) == -1, "WakeupThread(invalid) returns -1");
    CHECK(call_sys(&ctx, 45, 0, 0, 0, 0) == -1, "ReleaseWaitThread(running) returns -1");
    CHECK(call_sys(&ctx, 57, 0, 0, 0, 0) == -1, "ResumeThread(not suspended) returns -1");

    /* Worker thread: priority restoration on becoming DORMANT + DeleteThread returns tid */
    u32 param = 0x00010000u;
    ps2_w32(param + 4, 0x00100300u);  /* entry */
    ps2_w32(param + 8, 0x00020000u);  /* stack */
    ps2_w32(param + 12, 0x4000u);     /* stack_size */
    ps2_w32(param + 16, 0x00030000u); /* gp */
    ps2_w32(param + 20, 40u);         /* init_prio */
    s32 tid = call_sys(&ctx, 32, param, 0, 0, 0);
    CHECK(tid > 0, "CreateThread returns valid tid");
    CHECK(call_sys(&ctx, 34, (u32)tid, 0, 0, 0) == tid, "StartThread returns tid");

    /* Give worker (prio 40) a turn by lowering main thread prio to 50 */
    call_sys(&ctx, 41, 0, 50, 0, 0);
    for (int i = 0; i < 200 && !g_worker_ran; i++) {
        call_sys(&ctx, 43, 0, 0, 0, 0); /* RotateThreadReadyQueue */
        usleep(1000);
    }
    /* Wait until worker finishes and marks itself DORMANT */
    u32 stat_buf = 0x00010100u;
    for (int i = 0; i < 200; i++) {
        if (call_sys(&ctx, 48, (u32)tid, stat_buf, 0, 0) == 0x10) break;
        usleep(1000);
    }
    CHECK(g_worker_ran == 1, "worker thread ran");
    CHECK(ps2_r32(stat_buf + 0) == 0x10u, "worker is DORMANT after exit");
    CHECK(ps2_r32(stat_buf + 24) == 40u, "DORMANT restores cur_prio to init_prio (40)");
    CHECK(call_sys(&ctx, 37, (u32)tid, 0, 0, 0) == -1, "TerminateThread(already dormant) fails");
    CHECK(call_sys(&ctx, 33, (u32)tid, 0, 0, 0) == tid, "DeleteThread returns tid");

    /* Worker sleep -> WakeupThread -> SleepThread returns worker tid */
    ps2_w32(param + 4, 0x00100400u);
    ps2_w32(param + 20, 30u);
    s32 tid2 = call_sys(&ctx, 32, param, 0, 0, 0);
    CHECK(call_sys(&ctx, 34, (u32)tid2, 0, 0, 0) == tid2, "StartThread(tid2) returns tid2");
    for (int i = 0; i < 200; i++) {
        if (call_sys(&ctx, 48, (u32)tid2, stat_buf, 0, 0) == 0x04) break;
        call_sys(&ctx, 43, 0, 0, 0, 0);
        usleep(1000);
    }
    CHECK(ps2_r32(stat_buf + 0) == 0x04u, "worker2 entered THS_WAIT");
    CHECK(call_sys(&ctx, 51, (u32)tid2, 0, 0, 0) == tid2, "WakeupThread(tid2) returns tid2");
    for (int i = 0; i < 200 && g_worker_sleep_ret == -999; i++) {
        call_sys(&ctx, 43, 0, 0, 0, 0);
        usleep(1000);
    }
    CHECK(g_worker_sleep_ret == tid2, "SleepThread returns worker tid2");
    for (int i = 0; i < 200; i++) {
        if (call_sys(&ctx, 48, (u32)tid2, stat_buf, 0, 0) == 0x10) break;
        usleep(1000);
    }
    CHECK(call_sys(&ctx, 33, (u32)tid2, 0, 0, 0) == tid2, "DeleteThread(tid2) returns tid2");

    /* Semaphore delete return value */
    u32 sparam = 0x00010200u;
    ps2_w32(sparam + 4, 4);
    ps2_w32(sparam + 8, 1);
    s32 sid = call_sys(&ctx, 64, sparam, 0, 0, 0);
    CHECK(sid > 0, "CreateSema succeeds");
    CHECK(call_sys(&ctx, 65, (u32)sid, 0, 0, 0) == sid, "DeleteSema returns sid");
    CHECK(call_sys(&ctx, 65, (u32)sid, 0, 0, 0) == -1, "DeleteSema(deleted) returns -1");

    /* Enable/Disable INTC & DMAC return previous/changed state + handler $gp propagation */
    CHECK(call_sys(&ctx, 20, 5, 0, 0, 0) == 1, "EnableIntc(5) first time returns 1");
    CHECK(call_sys(&ctx, 20, 5, 0, 0, 0) == 0, "EnableIntc(5) already enabled returns 0");
    CHECK(call_sys(&ctx, 21, 5, 0, 0, 0) == 1, "DisableIntc(5) when enabled returns 1");
    CHECK(call_sys(&ctx, 21, 5, 0, 0, 0) == 0, "DisableIntc(5) already disabled returns 0");
    CHECK(call_sys(&ctx, 20, 5, 0, 0, 0) == 1, "EnableIntc(5) re-enable returns 1");

    ctx.r[28].ud[0] = 0x00123450u;
    s32 ih = call_sys(&ctx, 16, 5, 0x00100100u, 0, 0xCAFEBABEu);
    CHECK(ih >= 0, "AddIntcHandler succeeds");
    ps2_ctx ic = {0};
    ps2_kernel_run_intc(&ic, 5);
    CHECK(g_seen_intc_gp == 0x00123450u && g_seen_intc_arg == 0xCAFEBABEu,
          "INTC handler receives saved $gp and arg");

    CHECK(call_sys(&ctx, 22, 2, 0, 0, 0) == 1, "EnableDmac(2) first time returns 1");
    CHECK(call_sys(&ctx, 22, 2, 0, 0, 0) == 0, "EnableDmac(2) already enabled returns 0");
    ctx.r[28].ud[0] = 0x00654320u;
    s32 dh = call_sys(&ctx, 18, 2, 0x00100200u, 0, 0);
    CHECK(dh >= 0, "AddDmacHandler succeeds");
    ps2_ctx dc = {0};
    ps2_kernel_run_dmac(&dc, 2);
    CHECK(g_seen_dmac_gp == 0x00654320u, "DMAC handler receives saved $gp");
}

static void put_dmatag(u32 addr, u32 qwc, u32 id, u32 irq, u32 next_addr) {
    u64 lo = (u64)(qwc & 0xFFFFu) | ((u64)(id & 7u) << 28)
           | ((u64)(irq & 1u) << 31) | ((u64)(next_addr & 0xFFFFFFF0u) << 32);
    ps2_w64(addr, lo);
    ps2_w64(addr + 8u, 0ull);
}

static void test_dmac_chains_and_normal(void) {
    /* D_ENABLER (0x1000F520) read-only vs D_ENABLEW (0x1000F590) */
    ps2_mmio_w32(0x1000F590u, 0x00010000u);
    CHECK(ps2_mmio_r32(0x1000F520u) == 0x00010000u, "D_ENABLEW updates D_ENABLER");
    ps2_mmio_w32(0x1000F520u, 0u);
    CHECK(ps2_mmio_r32(0x1000F520u) == 0x00010000u, "D_ENABLER ignores writes");

    /* Normal mode toSPR (ch9) and fromSPR (ch8) advance MADR */
    u32 src = 0x00040000u, dst = 0x00041000u;
    for (u32 i = 0; i < 32; i++) ps2_w8(src + i, (u8)(0xA0u + i));
    ps2_mmio_w32(0x1000D410u, src); /* D9_MADR */
    ps2_mmio_w32(0x1000D420u, 2u);  /* D9_QWC = 2 (32B) */
    ps2_mmio_w32(0x1000D480u, 0u);  /* D9_SADR = 0 */
    ps2_mmio_w32(0x1000D400u, 0x101u); /* STR=1, DIR=1, MOD=0 */
    CHECK(ps2_mmio_r32(0x1000D410u) == src + 32u, "toSPR normal mode advances MADR");
    CHECK(ps2_mmio_r32(0x1000D420u) == 0u, "toSPR clears QWC");

    ps2_mmio_w32(0x1000D010u, dst); /* D8_MADR */
    ps2_mmio_w32(0x1000D020u, 2u);  /* D8_QWC = 2 */
    ps2_mmio_w32(0x1000D080u, 0u);  /* D8_SADR = 0 */
    ps2_mmio_w32(0x1000D000u, 0x100u); /* STR=1, DIR=0, MOD=0 */
    CHECK(ps2_mmio_r32(0x1000D010u) == dst + 32u, "fromSPR normal mode advances MADR");
    int eq = 1;
    for (u32 i = 0; i < 32; i++) if (ps2_r8(dst + i) != (u8)(0xA0u + i)) eq = 0;
    CHECK(eq, "toSPR -> fromSPR round-trip data matches");

    /* Chain mode on ch2 (GIF): CALL -> CNT -> RET -> REF -> END */
    /* Main chain at 0x00050000:
     *   0x50000: CALL qwc=1, target=0x51000 (return addr = 0x50020)
     *   0x50020: REF  qwc=3, addr=0x52000   (next tag = 0x50030)
     *   0x50030: END  qwc=2                 (total payload = 1 + 4 + 3 + 2 = 10 qw)
     * Sub chain at 0x00051000:
     *   0x51000: CNT  qwc=4
     *   0x51050: RET  qwc=0
     */
    g_gif_qwc_seen = 0;
    put_dmatag(0x00050000u, 1, 5, 0, 0x00051000u);
    put_dmatag(0x00051000u, 4, 1, 0, 0u);
    put_dmatag(0x00051050u, 0, 6, 0, 0u);
    put_dmatag(0x00050020u, 3, 3, 0, 0x00052000u);
    put_dmatag(0x00050030u, 2, 7, 0, 0u);

    ps2_mmio_w32(0x1000A030u, 0x00050000u); /* D2_TADR */
    ps2_mmio_w32(0x1000A020u, 0u);          /* D2_QWC */
    ps2_mmio_w32(0x1000A000u, 0x105u);      /* STR=1, MOD=1 (chain), DIR=1 */

    CHECK(g_gif_qwc_seen == 10u, "GIF DMA CALL/CNT/RET/REF/END transferred all 10 qw");
    CHECK(ps2_mmio_r32(0x1000A040u) == 0x00050020u, "ASR0 preserved in DMAC form after RET");
    CHECK(((ps2_mmio_r32(0x1000A000u) >> 4) & 3u) == 0u, "CHCR.ASP returned to 0 after RET");
    CHECK(((ps2_mmio_r32(0x1000A000u) >> 28) & 7u) == 7u, "CHCR.TAG mirrors final END tag ID");
    CHECK(ps2_mmio_r32(0x1000A010u) == 0x00050060u, "MADR updated past END payload");
}

int main(void) {
    ps2_mem_init();
    ps2_build_dispatch();
    ps2_kernel_init();
    test_kernel_syscalls();
    test_dmac_chains_and_normal();
    if (failures) {
        fprintf(stderr, "kernel_dma_test: %d FAILED\n", failures);
        _exit(1);
    }
    printf("kernel_dma_test: ALL PASS\n");
    _exit(0);
}
