#include "ps2_runtime.h"
#include "ps2_capture.h"
#include "rn.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Minimal link stubs for standalone unit testing of ps2_core.c + ps2_vu.c */
const ps2_func_entry ps2_func_table[1] = {{0}};
const unsigned ps2_func_count = 0;
const ps2_symbol ps2_symbols[1] = {{0}};
const unsigned ps2_symbol_count = 0;

int ps2_diag_armed = 0;
int g_cap_shallow = 0;
int g_cap_deep = 0;
int rn_vp_mode = 0;
int rn_vp_dirty = 0;
int rn_dump_on = 0;
int rn_census_on = 0;
int rn_census_vu_prog = 0;
int rn_vu_kicking = 0;
int ps2_gif_path = 0;

void ps2_preempt(void) {}
u32 ps2_loop_ctr;
void ps2_loop_service(void) {}
void ps2_gfxq_drain(void) {}
void ps2_intc_raise(int irq) { (void)irq; }
void ps2_gs_write_reg(u32 reg, u64 val) { (void)reg; (void)val; }
void ps2_gif_transfer(const ps2_reg128 *data, u32 qwc) { (void)data; (void)qwc; }
u32  ps2_gif_transfer_eop(const ps2_reg128 *data, u32 max) { (void)data; (void)max; return 0; }
u32  ps2_gif_kick(const u8 *vumem, u32 mem_size, u32 addr_qw) { (void)vumem; (void)mem_size; (void)addr_qw; return 0; }
int  rn_vp_run(ps2_vu *vu, u32 start) { (void)vu; (void)start; return 0; }
void rn_vp_kick(ps2_vu *vu, u32 vi) { (void)vu; (void)vi; }
int  rn_vp_resident_slot(void) { return -1; }
void rn_dump_xgkick(u32 vi, const u8 *mem, u32 sz) { (void)vi; (void)mem; (void)sz; }
void rn_dump_vif(u32 code, u32 tops, u32 cl, u32 wl, u32 tpc, const u8 *mem,
                 const u8 *micro) {
    (void)code; (void)tops; (void)cl; (void)wl; (void)tpc; (void)mem; (void)micro;
}
void ps2_mkdir_p(const char *path) { (void)path; }

u8   ps2_mmio_r8(u32 a) { (void)a; return 0; }
u16  ps2_mmio_r16(u32 a) { (void)a; return 0; }
u32  ps2_mmio_r32(u32 a) { (void)a; return 0; }
u64  ps2_mmio_r64(u32 a) { (void)a; return 0; }
void ps2_mmio_r128(ps2_reg128 *d, u32 a) { (void)a; memset(d, 0, 16); }
void ps2_mmio_w8(u32 a, u8 v) { (void)a; (void)v; }
void ps2_mmio_w16(u32 a, u16 v) { (void)a; (void)v; }
void ps2_mmio_w32(u32 a, u32 v) { (void)a; (void)v; }
void ps2_mmio_w64(u32 a, u64 v) { (void)a; (void)v; }
void ps2_mmio_w128(u32 a, const ps2_reg128 *v) { (void)a; (void)v; }

void ps2_vu1_init(void);
ps2_vu *ps2_vu1_test_vu(void);
void ps2_vu1_test_run(u32 start);
void ps2_vif_write(int which, u32 word);
int  ps2_vif_stalled(int which);
void ps2_vif_clear_stall(int which);

static int failures = 0;

#define CHECK(cond, msg) do { \
    if (!(cond)) { \
        fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, msg); \
        failures++; \
    } \
} while (0)

static u32 f2u(float f) { u32 u; memcpy(&u, &f, 4); return u; }
static float u2f(u32 u) { float f; memcpy(&f, &u, 4); return f; }

static void put_vu_pair(u8 *micro, u32 byte_pc, u32 lo, u32 up) {
    memcpy(micro + byte_pc, &lo, 4);
    memcpy(micro + byte_pc + 4, &up, 4);
}

static void test_fpu_cvt_and_fcr(void) {
    /* CVT.S.W: EE always rounds toward zero (chops bits below 24-bit significand) */
    CHECK(f2u(ps2_cvt_s_w(0)) == 0x00000000u, "cvt_s_w(0)");
    CHECK(f2u(ps2_cvt_s_w(1)) == 0x3F800000u, "cvt_s_w(1)");
    CHECK(f2u(ps2_cvt_s_w(-1)) == 0xBF800000u, "cvt_s_w(-1)");
    CHECK(f2u(ps2_cvt_s_w(0x7FFFFFFF)) == 0x4EFFFFFFu, "cvt_s_w(INT32_MAX) truncates toward zero");
    CHECK(f2u(ps2_cvt_s_w((s32)0x80000000u)) == 0xCF000000u, "cvt_s_w(INT32_MIN)");
    CHECK(f2u(ps2_cvt_s_w(0x01000001)) == 0x4B800000u, "cvt_s_w(2^24+1) chops to 2^24");
    CHECK(f2u(ps2_cvt_s_w(-0x01000003)) == 0xCB800001u, "cvt_s_w(-(2^24+3)) chops toward zero");

    /* MAX.S / MIN.S sign-magnitude (+0.0 > -0.0) */
    float pz = u2f(0x00000000u), nz = u2f(0x80000000u);
    CHECK(f2u(ps2_fmax(pz, nz)) == 0x00000000u, "fmax(+0.0, -0.0) == +0.0");
    CHECK(f2u(ps2_fmax(nz, pz)) == 0x00000000u, "fmax(-0.0, +0.0) == +0.0");
    CHECK(f2u(ps2_fmin(pz, nz)) == 0x80000000u, "fmin(+0.0, -0.0) == -0.0");
    CHECK(f2u(ps2_fmin(nz, pz)) == 0x80000000u, "fmin(-0.0, +0.0) == -0.0");

    /* FCR0 / FCR31 read/write & I/D flags */
    ps2_ctx ctx = {0};
    CHECK(ps2_cfc1(&ctx, 0) == 0x00002E00u, "FCR0 == 0x00002E00");
    CHECK(ps2_cfc1(&ctx, 5) == 0u, "non-existent FCR reads 0");
    CHECK(ps2_cfc1(&ctx, 31) == PS2_FCR31_BASE, "FCR31 base bits set");

    ps2_ctc1(&ctx, 31, 0xFFFFFFFFu);
    CHECK(ctx.fcc == 1u, "ctc1 sets fcc from bit 23");
    CHECK(ps2_cfc1(&ctx, 31) == (PS2_FCR31_RW_MASK | PS2_FCR31_BASE), "FCR31 masks reserved bits");

    ps2_ctc1(&ctx, 31, 0u);
    CHECK(ctx.fcc == 0u, "ctc1 clears fcc");
    CHECK(ps2_cfc1(&ctx, 31) == PS2_FCR31_BASE, "ctc1 clears cause/sticky, preserves base");

    /* 0 / 0 -> I | SI, +FMAX */
    float r = ps2_fdiv_ctx(&ctx, 0.0f, 0.0f);
    CHECK(f2u(r) == PS2_FMAX_U, "0/0 returns +FMAX");
    CHECK((ps2_cfc1(&ctx, 31) & (PS2_FCR31_I | PS2_FCR31_SI | PS2_FCR31_D | PS2_FCR31_SD))
          == (PS2_FCR31_I | PS2_FCR31_SI), "0/0 sets I and SI only");

    /* -1 / 0 -> D | SD (I clears, SI stays sticky), -FMAX */
    r = ps2_fdiv_ctx(&ctx, -1.0f, 0.0f);
    CHECK(f2u(r) == (0x80000000u | PS2_FMAX_U), "-1/0 returns -FMAX");
    CHECK((ps2_cfc1(&ctx, 31) & (PS2_FCR31_I | PS2_FCR31_SI | PS2_FCR31_D | PS2_FCR31_SD))
          == (PS2_FCR31_D | PS2_FCR31_SD | PS2_FCR31_SI), "-1/0 sets D|SD and preserves SI");

    /* Valid div clears I & D, preserves SI & SD */
    r = ps2_fdiv_ctx(&ctx, 6.0f, 2.0f);
    CHECK(r == 3.0f, "6/2 == 3");
    CHECK((ps2_cfc1(&ctx, 31) & (PS2_FCR31_I | PS2_FCR31_D | PS2_FCR31_SI | PS2_FCR31_SD))
          == (PS2_FCR31_SI | PS2_FCR31_SD), "normal div clears cause, keeps sticky");

    /* SQRT(-4) -> I | SI and returns 2.0f */
    ps2_ctc1(&ctx, 31, 0u);
    r = ps2_fsqrt_ctx(&ctx, -4.0f);
    CHECK(r == 2.0f, "fsqrt(-4) == 2");
    CHECK((ps2_cfc1(&ctx, 31) & (PS2_FCR31_I | PS2_FCR31_SI)) == (PS2_FCR31_I | PS2_FCR31_SI),
          "fsqrt(-4) sets I|SI");

    /* RSQRT(1, -4) -> I | SI, returns 0.5f; RSQRT(1, 0) -> D | SD */
    ps2_ctc1(&ctx, 31, 0u);
    r = ps2_frsqrt_ctx(&ctx, 1.0f, -4.0f);
    CHECK(r == 0.5f, "frsqrt(1, -4) == 0.5");
    CHECK((ps2_cfc1(&ctx, 31) & (PS2_FCR31_I | PS2_FCR31_SI)) == (PS2_FCR31_I | PS2_FCR31_SI),
          "frsqrt(1, -4) sets I|SI");

    ps2_ctc1(&ctx, 31, 0u);
    r = ps2_frsqrt_ctx(&ctx, 1.0f, 0.0f);
    CHECK(f2u(r) == PS2_FMAX_U, "frsqrt(1, 0) returns +FMAX");
    CHECK((ps2_cfc1(&ctx, 31) & (PS2_FCR31_D | PS2_FCR31_SD)) == (PS2_FCR31_D | PS2_FCR31_SD),
          "frsqrt(1, 0) sets D|SD");
}

static void test_mmi_and_alignment(void) {
    /* LQ/SQ 16-byte forced alignment */
    ps2_reg128 w = {{0x1122334455667788ull, 0x99AABBCCDDEEFF00ull}};
    ps2_reg128 r = {{0, 0}};
    ps2_w128(0x00001007u, &w);
    ps2_r128(&r, 0x0000100Du);
    CHECK(r.ud[0] == w.ud[0] && r.ud[1] == w.ud[1], "ps2_r128/w128 force 16-byte alignment");

    /* PSLLH/PSRLH/PSRAH shift masking (sa & 15) */
    ps2_ctx ctx = {0};
    ctx.r[2].uh[0] = 0x0001u;
    ctx.r[2].sh[1] = (s16)0x8000;
    ps2_psllh(&ctx, 3, 2, 17); /* 17 & 15 == 1 */
    CHECK(ctx.r[3].uh[0] == 0x0002u, "psllh masks sa to 4 bits");
    ps2_psrlh(&ctx, 3, 2, 17);
    CHECK(ctx.r[3].uh[1] == 0x4000u, "psrlh masks sa to 4 bits");
    ps2_psrah(&ctx, 3, 2, 17);
    CHECK(ctx.r[3].sh[1] == (s16)0xC000, "psrah masks sa to 4 bits");
}

static void test_vu0_and_vu1(void) {
    /* VU0 ITOF0 RTZ */
    ps2_ctx ctx = {0};
    ctx.vu0.vf[0].f[3] = 1.0f;
    ctx.vu0.vf[1].s[0] = 0x7FFFFFFF;
    ps2_vu0_itof(&ctx, 8, 2, 1, 0);
    CHECK(f2u(ctx.vu0.vf[2].f[0]) == 0x4EFFFFFFu, "vu0 itof0 rounds toward zero");

    /* VU1 tests */
    ps2_vu *vu = ps2_vu1_test_vu();
    const u32 UP_NOP  = 0x000002FFu;
    const u32 UP_NOPE = 0x400002FFu;
    const u32 LO_NOP  = 0x8000033Cu;

    /* 1) MINI (funct 0x2F) must NOT update MAC/STATUS flags */
    memset(vu->micro, 0, vu->micro_size);
    vu->mac = 0; vu->status = 0;
    memset(vu->fpipe, 0, sizeof vu->fpipe);
    vu->vf[1].f[0] = -5.0f;
    vu->vf[2].f[0] = 3.0f;
    /* pc 0: SUB.x vf3, vf1, vf2  (dest=8, ft=2, fs=1, fd=3, funct=0x2C) -> -8 (sets Sx) */
    put_vu_pair(vu->micro, 0x00, LO_NOP, (8u << 21) | (2u << 16) | (1u << 11) | (3u << 6) | 0x2Cu);
    /* pc 8..24: 3 NOPs to advance pipeline */
    put_vu_pair(vu->micro, 0x08, LO_NOP, UP_NOP);
    put_vu_pair(vu->micro, 0x10, LO_NOP, UP_NOP);
    put_vu_pair(vu->micro, 0x18, LO_NOP, UP_NOP);
    /* pc 32: MINI.x vf4, vf2, vf2 (dest=8, ft=2, fs=2, fd=4, funct=0x2F) -> +3, must NOT clear Sx */
    put_vu_pair(vu->micro, 0x20, LO_NOP, (8u << 21) | (2u << 16) | (2u << 11) | (4u << 6) | 0x2Fu);
    put_vu_pair(vu->micro, 0x28, LO_NOP, UP_NOPE);
    put_vu_pair(vu->micro, 0x30, LO_NOP, UP_NOP);
    ps2_vu1_test_run(0);
    CHECK(vu->vf[4].f[0] == 3.0f, "VU1 MINI computes min");
    CHECK(vu->mac == 0x80u, "VU1 MINI does not modify MAC flags");

    /* 2) OPMULA (escape 0x2E -> word = (0xE<<21)|(ft<<16)|(fs<<11)|(0x0B<<6)|0x3E) updates MAC flags */
    memset(vu->micro, 0, vu->micro_size);
    vu->mac = 0; vu->status = 0;
    memset(vu->fpipe, 0, sizeof vu->fpipe);
    vu->vf[1].f[0] = 0.0f; vu->vf[1].f[1] = -2.0f; vu->vf[1].f[2] = 0.0f;
    vu->vf[2].f[0] = 0.0f; vu->vf[2].f[1] = 0.0f;  vu->vf[2].f[2] = 3.0f;
    /* acc.x = fs.y * ft.z = -6.0 (Sx), acc.y = 0 (Zy), acc.z = 0 (Zz) -> mac = 0x80 | 0x04 | 0x02 = 0x86 */
    u32 opmula = (0xEu << 21) | (2u << 16) | (1u << 11) | (0x0Bu << 6) | 0x3Eu;
    put_vu_pair(vu->micro, 0x00, LO_NOP, opmula);
    put_vu_pair(vu->micro, 0x08, LO_NOP, UP_NOPE);
    put_vu_pair(vu->micro, 0x10, LO_NOP, UP_NOP);
    ps2_vu1_test_run(0);
    CHECK(vu->acc.f[0] == -6.0f, "VU1 OPMULA writes ACC.x");
    CHECK(vu->mac == 0x86u, "VU1 OPMULA sets MAC flags (Sx|Zy|Zz)");

    /* 3) VU1 RNEXT LFSR matches VU0 RNEXT (polynomial bit 22 ^ bit 4) */
    memset(vu->micro, 0, vu->micro_size);
    vu->r = 0x00123456u;
    ctx.vu0.r = 0x00123456u;
    ps2_vu0_rnext(&ctx, 8, 5);
    /* VU1 lower RNEXT.x vf5: op=0x40, dest=8, ft=5, sub=0x43C */
    u32 rnext_lo = (0x40u << 25) | (8u << 21) | (5u << 16) | 0x43Cu;
    put_vu_pair(vu->micro, 0x00, rnext_lo, UP_NOPE);
    put_vu_pair(vu->micro, 0x08, LO_NOP, UP_NOP);
    ps2_vu1_test_run(0);
    CHECK(vu->r == ctx.vu0.r, "VU1 RNEXT LFSR matches VU0 LFSR");
    CHECK(vu->vf[5].u[0] == ctx.vu0.vf[5].u[0], "VU1 RNEXT float matches VU0 RNEXT");

    /* 4) Same-cycle VF hazard: upper reads vf1 while lower overwrites vf1 */
    memset(vu->micro, 0, vu->micro_size);
    vu->vf[1].f[0] = 10.0f; vu->vf[1].f[1] = 20.0f;
    vu->vf[3].f[0] = 99.0f; vu->vf[3].f[1] = 88.0f;
    vu->vf[2].f[0] = 0.0f;  vu->vf[2].f[1] = 0.0f;
    /* Upper: ADD.x vf2, vf1, vf1 (reads old vf1.x=10 -> vf2.x=20)
     * Lower: MOVE.x vf1, vf3     (writes vf1.x=99) */
    u32 up_add = (8u << 21) | (1u << 16) | (1u << 11) | (2u << 6) | 0x28u;
    u32 lo_mov = (0x40u << 25) | (8u << 21) | (1u << 16) | (3u << 11) | 0x33Cu;
    put_vu_pair(vu->micro, 0x00, lo_mov, up_add);
    /* Same-cycle write conflict on vf6: upper writes .x (10+10=20), lower writes .xy (99, 88)
     * Hardware rule: upper wins .x -> vf6.x=20, lower wins .y -> vf6.y=88 */
    vu->vf[6].f[0] = 0.0f; vu->vf[6].f[1] = 0.0f;
    vu->vf[7].f[0] = 10.0f; vu->vf[7].f[1] = 10.0f;
    u32 up_add6 = (8u << 21) | (7u << 16) | (7u << 11) | (6u << 6) | 0x28u;
    u32 lo_mov6 = (0x40u << 25) | (0xCu << 21) | (6u << 16) | (3u << 11) | 0x33Cu;
    put_vu_pair(vu->micro, 0x08, lo_mov6, up_add6 | 0x40000000u);
    put_vu_pair(vu->micro, 0x10, LO_NOP, UP_NOP);
    ps2_vu1_test_run(0);
    CHECK(vu->vf[2].f[0] == 20.0f, "VU1 upper reads pre-cycle vf1 when lower writes vf1");
    CHECK(vu->vf[1].f[0] == 99.0f, "VU1 lower still commits vf1 write");
    CHECK(vu->vf[6].f[0] == 20.0f && vu->vf[6].f[1] == 88.0f,
          "VU1 upper wins overlapping lane, lower keeps non-overlapping lane");

    /* 5) MAC sign flag set on -0.0 */
    memset(vu->micro, 0, vu->micro_size);
    vu->mac = 0; vu->status = 0;
    memset(vu->fpipe, 0, sizeof vu->fpipe);
    vu->vf[1].u[0] = 0x80000000u; /* -0.0 */
    vu->vf[2].u[0] = 0x80000000u; /* -0.0 */
    put_vu_pair(vu->micro, 0x00, LO_NOP, (8u << 21) | (2u << 16) | (1u << 11) | (3u << 6) | 0x28u);
    put_vu_pair(vu->micro, 0x08, LO_NOP, UP_NOPE);
    put_vu_pair(vu->micro, 0x10, LO_NOP, UP_NOP);
    ps2_vu1_test_run(0);
    CHECK(vu->mac == 0x88u, "VU1 -0.0 sets both Zx and Sx in MAC");

    /* 6) VIF MPG wraps within micro_size and supports odd num=1 without clobbering next 8B */
    memset(vu->micro, 0xAA, vu->micro_size);
    ps2_vif_clear_stall(1);
    /* Start at last 8-byte slot (2047 = 0x7FF -> byte 0x3FF8), upload num=2 instructions:
     * insn 0 -> 0x3FF8, insn 1 -> wraps to 0x0000! */
    u32 mpg_wrap = (0x4Au << 24) | (2u << 16) | 0x07FFu;
    ps2_vif_write(1, mpg_wrap);
    ps2_vif_write(1, 0x11111111u); ps2_vif_write(1, 0x22222222u);
    ps2_vif_write(1, 0x33333333u); ps2_vif_write(1, 0x44444444u);
    CHECK(!ps2_vif_stalled(1), "VIF MPG wrapping across micro_size does not stall");
    u32 w0, w1, w2, w3;
    memcpy(&w0, vu->micro + 0x3FF8u, 4); memcpy(&w1, vu->micro + 0x3FFCu, 4);
    memcpy(&w2, vu->micro + 0x0000u, 4); memcpy(&w3, vu->micro + 0x0004u, 4);
    CHECK(w0 == 0x11111111u && w1 == 0x22222222u && w2 == 0x33333333u && w3 == 0x44444444u,
          "VIF MPG wraps cleanly to offset 0");

    /* Odd instruction count (num=1) at 0x0010 must not clobber 0x0018 */
    u32 mpg_odd = (0x4Au << 24) | (1u << 16) | 0x0002u;
    ps2_vif_write(1, mpg_odd);
    ps2_vif_write(1, 0x55555555u); ps2_vif_write(1, 0x66666666u);
    u32 next_w;
    memcpy(&w0, vu->micro + 0x0010u, 4);
    memcpy(&w1, vu->micro + 0x0014u, 4);
    memcpy(&next_w, vu->micro + 0x0018u, 4);
    CHECK(w0 == 0x55555555u && w1 == 0x66666666u && next_w == 0xAAAAAAAAu,
          "VIF MPG odd num=1 writes 8 bytes without clobbering adjacent slot");
}

int main(void) {
    ps2_mem_init();
    ps2_vu1_init();
    test_fpu_cvt_and_fcr();
    test_mmi_and_alignment();
    test_vu0_and_vu1();
    if (failures) {
        fprintf(stderr, "hw_semantics_test: %d FAILED\n", failures);
        return 1;
    }
    printf("hw_semantics_test: ALL PASS\n");
    return 0;
}
