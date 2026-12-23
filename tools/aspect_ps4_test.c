#include "ps2_runtime.h"
#include "ps2_region.h"
#include "ps2_settings.h"
#include <SDL3/SDL.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

u8 *ps2_pt[PS2_PT_ENTRIES];
u8 *ps2_ram;
u8 *ps2_spr;
const u32 ps2_entry_point = AC5_ENTRY_JP;

void ps2_log(const char *fmt, ...) {
    (void)fmt;
}
u8   ps2_mmio_r8(u32 a) { (void)a; abort(); }
u16  ps2_mmio_r16(u32 a) { (void)a; abort(); }
u32  ps2_mmio_r32(u32 a) { (void)a; abort(); }
u64  ps2_mmio_r64(u32 a) { (void)a; abort(); }
void ps2_mmio_r128(ps2_reg128 *d, u32 a) { (void)d; (void)a; abort(); }
void ps2_mmio_w8(u32 a, u8 v) { (void)a; (void)v; abort(); }
void ps2_mmio_w16(u32 a, u16 v) { (void)a; (void)v; abort(); }
void ps2_mmio_w32(u32 a, u32 v) { (void)a; (void)v; abort(); }
void ps2_mmio_w64(u32 a, u64 v) { (void)a; (void)v; abort(); }
void ps2_mmio_w128(u32 a, const ps2_reg128 *v) { (void)a; (void)v; abort(); }

static int fails;
#define CHECK(c, ...) do { if (!(c)) { fprintf(stderr, "FAIL: " __VA_ARGS__); fprintf(stderr, "\n"); fails++; } } while (0)
static int feq(float a, float b) { return fabsf(a - b) < 1e-4f; }

int main(void) {
    static u8 ram[PS2_RAM_SIZE];
    for (unsigned p = 0; p < PS2_RAM_SIZE / PS2_PAGE_SIZE; p++)
        ps2_pt[p] = ram + p * PS2_PAGE_SIZE;
    ps2_ram = ram;

    const float A43  = 4.0f / 3.0f;
    const float A169 = 16.0f / 9.0f;
    const float A219 = 21.0f / 9.0f;

    /* 1. ps2_aspect_compute_src matrix */
    CHECK(feq(ps2_aspect_compute_src(PS2_ASPECT_PS4, 0, 0.0f, A169, 0, 0), A43),
          "PS4 menus/hangar/briefing should be 4:3");
    CHECK(feq(ps2_aspect_compute_src(PS2_ASPECT_PS4, 1, 0.0f, A169, 0, 0), A43),
          "PS4 menus should stay 4:3 even when widescreen flag is 1");
    CHECK(feq(ps2_aspect_compute_src(PS2_ASPECT_PS4, 0, 0.0f, A169, 1, 0), A169),
          "PS4 combat should be 16:9");
    CHECK(feq(ps2_aspect_compute_src(PS2_ASPECT_PS4, 0, 0.0f, A169, 0, 1), A169),
          "PS4 story FMV should be 16:9");
    CHECK(feq(ps2_aspect_compute_src(PS2_ASPECT_PS4, 0, 0.0f, A219, 1, 1), A169),
          "PS4 combat+FMV on 21:9 monitor should pillarbox to 16:9");
    CHECK(feq(ps2_aspect_compute_src(PS2_ASPECT_AUTO, 0, 0.0f, A169, 1, 1), A43),
          "Auto with widescreen=0 should be 4:3");
    CHECK(feq(ps2_aspect_compute_src(PS2_ASPECT_AUTO, 1, 0.0f, A169, 0, 0), A169),
          "Auto with widescreen=1 should be 16:9");
    CHECK(feq(ps2_aspect_compute_src(PS2_ASPECT_4_3, 1, 0.0f, A169, 1, 1), A43),
          "Forced 4:3 should stay 4:3");
    CHECK(feq(ps2_aspect_compute_src(PS2_ASPECT_16_9, 0, 0.0f, A169, 0, 0), A169),
          "Forced 16:9 should stay 16:9");
    CHECK(feq(ps2_aspect_compute_src(PS2_ASPECT_CUSTOM, 0, 2.0f, A169, 0, 0), 2.0f),
          "Custom aspect should return custom value");
    CHECK(feq(ps2_aspect_compute_src(PS2_ASPECT_STRETCH, 0, 0.0f, A219, 0, 0), A219),
          "Stretch should return dst_aspect");

    /* 2. Dynamic 3D widescreen projection patching & 4-field combat hold decay (JP addresses) */
    const u32 ws_addr_jp[2] = { 0x00440BA8u, 0x00440BACu };
    const u32 ws_orig[2]    = { 0x440315C2u, 0x441013D7u };
    const u32 ws_patch[2]   = { 0x43D638F3u, 0x43EB7385u };
    ps2_w32(ws_addr_jp[0], ws_orig[0]);
    ps2_w32(ws_addr_jp[1], ws_orig[1]);

    ps2_settings_defaults(&ps2_cfg);
    ps2_cfg.aspect = PS2_ASPECT_PS4;
    ps2_cfg.widescreen = 1; /* ignored in PS4 mode */

    /* Menu / hangar / briefing: no combat, no story FMV -> 4:3, unpatched */
    ps2_aspect_note_story_fmv(0);
    ps2_settings_apply_game_patches();
    CHECK(!ps2_aspect_is_combat(), "should not be in combat initially");
    CHECK(!ps2_aspect_effective_widescreen(), "menu/hangar should not enable 3D widescreen");
    CHECK(ps2_r32(ws_addr_jp[0]) == ws_orig[0] && ps2_r32(ws_addr_jp[1]) == ws_orig[1],
          "menu/hangar should leave JP projection constants at 4:3 originals");

    /* Story FMV (outside combat): display 16:9, 3D projection remains 4:3 */
    ps2_aspect_note_story_fmv(1);
    ps2_settings_apply_game_patches();
    CHECK(ps2_aspect_is_story_fmv(), "story FMV should be active");
    CHECK(!ps2_aspect_effective_widescreen(), "story FMV alone should not patch 3D projection");
    CHECK(feq(ps2_aspect_compute_src(ps2_cfg.aspect, ps2_cfg.widescreen, 0.0f, A169,
                                     ps2_aspect_is_combat(), ps2_aspect_is_story_fmv()), A169),
          "story FMV display aspect should be 16:9");
    ps2_aspect_note_story_fmv(0);

    /* Enter combat (mission_Render hook fires): 3D projection patches to 16:9 */
    ps2_aspect_note_combat();
    CHECK(ps2_aspect_is_combat(), "combat should be active immediately after note_combat");
    CHECK(ps2_aspect_effective_widescreen(), "combat should enable 3D widescreen");
    ps2_settings_apply_game_patches(); /* hold 4 -> 3 */
    CHECK(ps2_r32(ws_addr_jp[0]) == ws_patch[0] && ps2_r32(ws_addr_jp[1]) == ws_patch[1],
          "combat should patch JP projection constants to 16:9");

    /* Hold survives 2 more fields (3->2->1), then expires on the 4th field (1->0) */
    ps2_settings_apply_game_patches(); /* 3 -> 2 */
    CHECK(ps2_aspect_is_combat(), "hold should stay active at 2");
    ps2_settings_apply_game_patches(); /* 2 -> 1 */
    CHECK(ps2_aspect_is_combat(), "hold should stay active at 1");
    ps2_settings_apply_game_patches(); /* 1 -> 0 */
    CHECK(!ps2_aspect_is_combat(), "hold should expire after 4 fields without mission_Render");
    CHECK(!ps2_aspect_effective_widescreen(), "exiting combat should disable 3D widescreen");
    CHECK(ps2_r32(ws_addr_jp[0]) == ws_orig[0] && ps2_r32(ws_addr_jp[1]) == ws_orig[1],
          "exiting combat should restore 4:3 projection constants");

    /* 3. INI save/load round-trip for PS2_ASPECT_PS4 */
    {
        const char *tmp = "out/test_aspect_ps4.ini";
#ifdef _WIN32
        _putenv("PS2_SETTINGS_FILE=out/test_aspect_ps4.ini");
        _putenv("PS2_ASPECT=");
#else
        setenv("PS2_SETTINGS_FILE", tmp, 1);
        unsetenv("PS2_ASPECT");
#endif
        ps2_settings_defaults(&ps2_cfg);
        ps2_cfg.aspect = PS2_ASPECT_PS4;
        ps2_cfg.hud_layout = PS2_HUD_CENTERED;
        ps2_settings_save();
        ps2_settings_defaults(&ps2_cfg);
        CHECK(ps2_cfg.aspect != PS2_ASPECT_PS4, "defaults should reset aspect before load");
        ps2_settings_load();
        CHECK(ps2_cfg.aspect == PS2_ASPECT_PS4, "PS2_ASPECT_PS4 should survive INI round-trip (got %d)", ps2_cfg.aspect);
        CHECK(ps2_cfg.hud_layout == PS2_HUD_CENTERED, "hud_layout should survive INI round-trip");

        /* 4. PS2_ASPECT=ps4 env override works even when INI says 4:3 */
        ps2_cfg.aspect = PS2_ASPECT_4_3;
        ps2_settings_save();
#ifdef _WIN32
        _putenv("PS2_ASPECT=ps4");
#else
        setenv("PS2_ASPECT", "ps4", 1);
#endif
        ps2_settings_load();
        CHECK(ps2_cfg.aspect == PS2_ASPECT_PS4, "PS2_ASPECT=ps4 env var should override INI aspect (got %d)", ps2_cfg.aspect);
        remove(tmp);
    }

    if (fails) {
        fprintf(stderr, "aspect_ps4_test: %d FAILED\n", fails);
        return 1;
    }
    printf("aspect_ps4_test: ALL PASS\n");
    return 0;
}
