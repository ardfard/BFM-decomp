#include "psyq_hle.h"
#include "gpu_gl.h"
#include "spu.h"
#include "interp.h"
#include <SDL2/SDL.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <dirent.h>
#include <vector>
#include <string>
#include <algorithm>
#include <unordered_map>

/* ============================================================================
 * Virtual CD-ROM Filesystem (mapped directly to extracted/retail/)
 * ============================================================================ */
struct VCdFile {
    std::string name;      /* Uppercase filename e.g. "MAIN.CD" */
    std::string full_path;
    u32 base_lba;
    u32 size;
    u32 sectors;
};

static std::string s_data_dir;
static std::string s_save_dir;
static std::vector<VCdFile> s_cd_files;
static std::unordered_map<std::string, size_t> s_cd_map;

static u8  s_cd_mode = 0;
static u32 s_cd_cur_lba = 0;
static bool s_cd_reading = false;
static u32 s_cd_ready_cb = 0;
static u32 s_cd_sync_cb = 0;
static u8  s_sector_buf[2340];
static u32 s_sector_pos = 0;
static u32 s_cd_result_ram = 0x80000100u; /* Small scratch in unused low RAM for callback result ptr */

/* Callbacks & VSync state */
static u32 s_vsync_cb = 0;
static u32 s_drawsync_cb = 0;
static u32 s_vsync_count = 0;
static u32 s_video_mode = 0; /* 0 = NTSC */
static int s_frame_counter = 0;
static int s_auto_max_frames = 0;
static std::string s_auto_screenshot;

/* Pad state */
static u32 s_pad_buf1 = 0;
static u32 s_pad_buf2 = 0;
static bool s_pad_active = false;
static SDL_GameController *s_gamepad = nullptr;
static u16 s_latched_pressed = 0; /* Active-HIGH pressed bits accumulated across sub-frames */

/* Memory card state */
static u32 s_mcrd_last_cmd = 0;
static u32 s_mcrd_last_res = 0; /* McErrNone = 0 */

/* Original GameModeDispatch function pointer before our interpolation wrapper */
static PsxFn s_orig_game_mode_dispatch = nullptr;
static u32   s_last_main_ot = 0;
static int   s_draw_otag_count_this_frame = 0;
static bool  s_in_main_loop_submit = false;

static inline u8 to_bcd(int v) { return (u8)(((v / 10) << 4) | (v % 10)); }
static inline int from_bcd(u8 b) { return ((b >> 4) * 10) + (b & 0xF); }

static void lba_to_msf(u32 lba, u8 out[4]) {
    u32 abs_f = lba + 150;
    int m = (int)(abs_f / (75 * 60));
    int s = (int)((abs_f / 75) % 60);
    int f = (int)(abs_f % 75);
    out[0] = to_bcd(m);
    out[1] = to_bcd(s);
    out[2] = to_bcd(f);
    out[3] = 0;
}

static u32 msf_to_lba(const u8 msf[4]) {
    int m = from_bcd(msf[0]);
    int s = from_bcd(msf[1]);
    int f = from_bcd(msf[2]);
    int total = (m * 60 + s) * 75 + f - 150;
    return total < 0 ? 0u : (u32)total;
}

static void scan_cd_dir(const std::string &dir) {
    s_cd_files.clear();
    s_cd_map.clear();
    DIR *d = opendir(dir.c_str());
    if (!d) {
        fprintf(stderr, "[CD] Failed to open data dir: %s\n", dir.c_str());
        return;
    }
    std::vector<std::string> names;
    while (struct dirent *ent = readdir(d)) {
        if (ent->d_name[0] == '.') continue;
        std::string full = dir + "/" + ent->d_name;
        struct stat st;
        if (stat(full.c_str(), &st) == 0 && S_ISREG(st.st_mode)) {
            names.push_back(ent->d_name);
        }
    }
    closedir(d);
    std::sort(names.begin(), names.end());

    u32 next_lba = 1000;
    for (const auto &nm : names) {
        std::string full = dir + "/" + nm;
        struct stat st;
        stat(full.c_str(), &st);
        VCdFile f;
        f.name = nm;
        std::transform(f.name.begin(), f.name.end(), f.name.begin(), ::toupper);
        f.full_path = full;
        f.base_lba = next_lba;
        f.size = (u32)st.st_size;
        f.sectors = (f.size + 2047u) / 2048u;
        if (f.sectors == 0) f.sectors = 1;
        next_lba += ((f.sectors + 15u) & ~15u);
        s_cd_map[f.name] = s_cd_files.size();
        s_cd_files.push_back(std::move(f));
    }
    fprintf(stderr, "[CD] Indexed %zu retail files from %s\n", s_cd_files.size(), dir.c_str());
}

static bool read_virtual_sector(u32 lba, u8 out_2340[2340]) {
    memset(out_2340, 0, 2340);
    /* Build 12-byte Mode2/Form1 header (bytes 0..2 = BCD MSF, byte 3 = mode 2, bytes 4..11 = subheader) */
    u8 msf[4];
    lba_to_msf(lba, msf);
    out_2340[0] = msf[0];
    out_2340[1] = msf[1];
    out_2340[2] = msf[2];
    out_2340[3] = 0x02;
    out_2340[6] = 0x08;
    out_2340[10] = 0x08;

    for (const auto &f : s_cd_files) {
        if (lba >= f.base_lba && lba < f.base_lba + f.sectors) {
            u32 offset = (lba - f.base_lba) * 2048u;
            FILE *fp = fopen(f.full_path.c_str(), "rb");
            if (!fp) return false;
            fseek(fp, (long)offset, SEEK_SET);
            size_t got = fread(out_2340 + 12, 1, 2048, fp);
            (void)got;
            fclose(fp);
            return true;
        }
    }
    return false;
}

static void pump_cd_sectors(CpuCtx *ctx, int max_sectors) {
    int n = 0;
    while (s_cd_reading && s_cd_ready_cb != 0 && n < max_sectors && !ctx->quit_requested) {
        u32 lba = s_cd_cur_lba;
        if (!read_virtual_sector(lba, s_sector_buf)) {
            s_cd_reading = false;
            break;
        }
        s_cd_cur_lba++;
        s_sector_pos = (s_cd_mode & 0x20) ? 0u : 12u;

        /* Save caller registers and invoke CdReadyCallback(CdlDataReady=1, result_ptr) */
        u32 saved[32];
        memcpy(saved, ctx->r, sizeof(saved));
        u32 shi = ctx->hi, slo = ctx->lo;
        mem_w8(ctx, s_cd_result_ram, 0x02); /* stat: motor on */
        ctx->r[4] = 1; /* CdlDataReady */
        ctx->r[5] = s_cd_result_ram;
        ctx->r[31] = 0x80000004u;
        cpu_call(ctx, s_cd_ready_cb);
        memcpy(ctx->r, saved, sizeof(saved));
        ctx->hi = shi; ctx->lo = slo;
        n++;
    }
}

/* ============================================================================
 * Input / Pad HLE (SDL2 Keyboard + GameController -> PS1 DualShock buffer)
 * ============================================================================ */
static u16 sample_pad_buttons_active_high(u8 &lx, u8 &ly, u8 &rx, u8 &ry) {
    lx = ly = rx = ry = 0x80;
    u16 mask = 0;

    const Uint8 *k = SDL_GetKeyboardState(nullptr);
    /* Standard action-RPG keyboard mapping:
       Arrows / WASD = D-Pad + Left Stick
       Z / J = Cross (Jump / Confirm)
       X / K = Square (Fusion / Attack)
       C / L = Circle (Lumina / Cancel)
       V / I = Triangle (Assimilate / Menu)
       Enter = Start, Backspace/Tab = Select
       Q = L1, E = R1, 1 = L2, 3 = R2 */
    if (k[SDL_SCANCODE_TAB] || k[SDL_SCANCODE_BACKSPACE]) mask |= (1u << 0);  /* Select */
    if (k[SDL_SCANCODE_RETURN] || k[SDL_SCANCODE_SPACE])  mask |= (1u << 3);  /* Start */
    if (k[SDL_SCANCODE_UP]    || k[SDL_SCANCODE_W])       { mask |= (1u << 4); ly = 0x00; }
    if (k[SDL_SCANCODE_RIGHT] || k[SDL_SCANCODE_D])       { mask |= (1u << 5); lx = 0xFF; }
    if (k[SDL_SCANCODE_DOWN]  || k[SDL_SCANCODE_S])       { mask |= (1u << 6); ly = 0xFF; }
    if (k[SDL_SCANCODE_LEFT]  || k[SDL_SCANCODE_A])       { mask |= (1u << 7); lx = 0x00; }
    if (k[SDL_SCANCODE_1])                                mask |= (1u << 8);  /* L2 */
    if (k[SDL_SCANCODE_3])                                mask |= (1u << 9);  /* R2 */
    if (k[SDL_SCANCODE_Q])                                mask |= (1u << 10); /* L1 */
    if (k[SDL_SCANCODE_E])                                mask |= (1u << 11); /* R1 */
    if (k[SDL_SCANCODE_V] || k[SDL_SCANCODE_I])           mask |= (1u << 12); /* Triangle */
    if (k[SDL_SCANCODE_C] || k[SDL_SCANCODE_L])           mask |= (1u << 13); /* Circle */
    if (k[SDL_SCANCODE_Z] || k[SDL_SCANCODE_J])           mask |= (1u << 14); /* Cross */
    if (k[SDL_SCANCODE_X] || k[SDL_SCANCODE_K])           mask |= (1u << 15); /* Square */

    /* Auto-test presses to advance past logos/title into 3D gameplay in headless smoke test */
    if (s_auto_max_frames > 0) {
        if ((s_frame_counter >= 605 && s_frame_counter <= 610) ||
            (s_frame_counter >= 645 && s_frame_counter <= 650) ||
            (s_frame_counter >= 700 && s_frame_counter <= 705) ||
            (s_frame_counter >= 760 && s_frame_counter <= 765)) {
            mask |= (1u << 3) | (1u << 14); /* Start + Cross */
        }
        if (s_frame_counter >= 820) {
            mask |= (1u << 4); ly = 0x00; /* Walk forward in 3D! */
        }
    }

    if (!s_gamepad) {
        for (int i = 0; i < SDL_NumJoysticks(); i++) {
            if (SDL_IsGameController(i)) {
                s_gamepad = SDL_GameControllerOpen(i);
                if (s_gamepad) break;
            }
        }
    }
    if (s_gamepad) {
        if (SDL_GameControllerGetButton(s_gamepad, SDL_CONTROLLER_BUTTON_BACK))          mask |= (1u << 0);
        if (SDL_GameControllerGetButton(s_gamepad, SDL_CONTROLLER_BUTTON_LEFTSTICK))     mask |= (1u << 1);
        if (SDL_GameControllerGetButton(s_gamepad, SDL_CONTROLLER_BUTTON_RIGHTSTICK))    mask |= (1u << 2);
        if (SDL_GameControllerGetButton(s_gamepad, SDL_CONTROLLER_BUTTON_START))         mask |= (1u << 3);
        if (SDL_GameControllerGetButton(s_gamepad, SDL_CONTROLLER_BUTTON_DPAD_UP))       mask |= (1u << 4);
        if (SDL_GameControllerGetButton(s_gamepad, SDL_CONTROLLER_BUTTON_DPAD_RIGHT))    mask |= (1u << 5);
        if (SDL_GameControllerGetButton(s_gamepad, SDL_CONTROLLER_BUTTON_DPAD_DOWN))     mask |= (1u << 6);
        if (SDL_GameControllerGetButton(s_gamepad, SDL_CONTROLLER_BUTTON_DPAD_LEFT))     mask |= (1u << 7);
        if (SDL_GameControllerGetAxis(s_gamepad, SDL_CONTROLLER_AXIS_TRIGGERLEFT) > 8000)  mask |= (1u << 8);
        if (SDL_GameControllerGetAxis(s_gamepad, SDL_CONTROLLER_AXIS_TRIGGERRIGHT) > 8000) mask |= (1u << 9);
        if (SDL_GameControllerGetButton(s_gamepad, SDL_CONTROLLER_BUTTON_LEFTSHOULDER))  mask |= (1u << 10);
        if (SDL_GameControllerGetButton(s_gamepad, SDL_CONTROLLER_BUTTON_RIGHTSHOULDER)) mask |= (1u << 11);
        if (SDL_GameControllerGetButton(s_gamepad, SDL_CONTROLLER_BUTTON_Y))             mask |= (1u << 12);
        if (SDL_GameControllerGetButton(s_gamepad, SDL_CONTROLLER_BUTTON_B))             mask |= (1u << 13);
        if (SDL_GameControllerGetButton(s_gamepad, SDL_CONTROLLER_BUTTON_A))             mask |= (1u << 14);
        if (SDL_GameControllerGetButton(s_gamepad, SDL_CONTROLLER_BUTTON_X))             mask |= (1u << 15);

        int alx = SDL_GameControllerGetAxis(s_gamepad, SDL_CONTROLLER_AXIS_LEFTX);
        int aly = SDL_GameControllerGetAxis(s_gamepad, SDL_CONTROLLER_AXIS_LEFTY);
        int arx = SDL_GameControllerGetAxis(s_gamepad, SDL_CONTROLLER_AXIS_RIGHTX);
        int ary = SDL_GameControllerGetAxis(s_gamepad, SDL_CONTROLLER_AXIS_RIGHTY);
        if (abs(alx) > 4000) lx = (u8)((alx + 32768) >> 8);
        if (abs(aly) > 4000) ly = (u8)((aly + 32768) >> 8);
        if (abs(arx) > 4000) rx = (u8)((arx + 32768) >> 8);
        if (abs(ary) > 4000) ry = (u8)((ary + 32768) >> 8);
    }
    return mask;
}

void psyq_poll_pad_latch(void) {
    u8 lx, ly, rx, ry;
    u16 cur = sample_pad_buttons_active_high(lx, ly, rx, ry);
    s_latched_pressed |= cur;
}

static void update_pad_buffers(CpuCtx *ctx) {
    if (!s_pad_active || !s_pad_buf1) return;
    u8 lx, ly, rx, ry;
    u16 mask = sample_pad_buttons_active_high(lx, ly, rx, ry) | s_latched_pressed;
    s_latched_pressed = 0;
    u16 active_low = (u16)(~mask);

    mem_w8(ctx, s_pad_buf1 + 0, 0x00); /* OK */
    mem_w8(ctx, s_pad_buf1 + 1, 0x73); /* 's' = DualShock Analog */
    mem_w8(ctx, s_pad_buf1 + 2, (u8)(active_low & 0xFF));
    mem_w8(ctx, s_pad_buf1 + 3, (u8)(active_low >> 8));
    mem_w8(ctx, s_pad_buf1 + 4, rx);
    mem_w8(ctx, s_pad_buf1 + 5, ry);
    mem_w8(ctx, s_pad_buf1 + 6, lx);
    mem_w8(ctx, s_pad_buf1 + 7, ly);

    if (s_pad_buf2) {
        mem_w8(ctx, s_pad_buf2 + 0, 0xFF); /* Port 2 disconnected */
    }
}

void psyq_fire_vsync_callback(CpuCtx *ctx) {
    s_vsync_count++;
    if (s_vsync_cb && !ctx->quit_requested) {
        u32 saved[32];
        memcpy(saved, ctx->r, sizeof(saved));
        u32 shi = ctx->hi, slo = ctx->lo;
        ctx->r[31] = 0x80000004u;
        cpu_call(ctx, s_vsync_cb);
        memcpy(ctx->r, saved, sizeof(saved));
        ctx->hi = shi; ctx->lo = slo;
    }
}

/* ============================================================================
 * PsyQ HLE Function Implementations
 * ============================================================================ */

/* --- LIBETC --- */
static void hle_VSync(CpuCtx *ctx) {
    s32 mode = (s32)ctx->r[4];
    if (mode == -1) {
        ctx->r[2] = s_vsync_count;
        return;
    }
    if (mode == 1) {
        ctx->r[2] = 64; /* HBlank counter (fast frame) */
        return;
    }
    gpu_poll_events(ctx);
    update_pad_buffers(ctx);
    pump_cd_sectors(ctx, 128);

    /* Mark that the upcoming PutDispEnv / PutDrawEnv / DrawOTag pair is a real frame submit */
    s_draw_otag_count_this_frame = 0;
    s_in_main_loop_submit = true;

    /* If not inside main()'s double-OT submit (e.g. resident/loading poll loops), still pump 60Hz callback & pace */
    if (!s_orig_game_mode_dispatch || mem_r8(ctx, 0x800B9A13u) != 0) {
        psyq_fire_vsync_callback(ctx);
    }

    /* Trace gameMode / submode transitions for diagnostics */
    {
        static u16 last_gm = 0xFFFF, last_sub = 0xFFFF;
        u16 gm = mem_r16(ctx, 0x800B99DEu);
        u16 sub = mem_r16(ctx, 0x800B99E4u);
        if (gm != last_gm || sub != last_sub) {
            fprintf(stderr, "[STATE] frame=%d gameMode=%u sub=%u vsyncMode=%u\n",
                    s_frame_counter, gm, sub, mem_r32(ctx, 0x800B9A18u));
            last_gm = gm;
            last_sub = sub;
        }
    }

    s_frame_counter++;
    if (ctx->quit_requested) {
        cpu_request_exit(ctx);
    }
    if (s_auto_max_frames > 0 && s_frame_counter >= s_auto_max_frames) {
        if (!s_auto_screenshot.empty()) {
            gpu_save_screenshot(s_auto_screenshot.c_str());
            fprintf(stderr, "[AUTO] Saved screenshot to %s at frame %d (%.1f FPS)\n",
                    s_auto_screenshot.c_str(), s_frame_counter, interp_get_measured_fps());
        }
        cpu_request_exit(ctx);
    }

    ctx->r[2] = s_vsync_count;
}

static void hle_VSyncCallback(CpuCtx *ctx) {
    u32 old = s_vsync_cb;
    s_vsync_cb = ctx->r[4];
    ctx->r[2] = old;
}

static void hle_ResetCallback(CpuCtx *ctx) { ctx->r[2] = 1; }
static void hle_StopCallback(CpuCtx *ctx)  { s_vsync_cb = 0; ctx->r[2] = 1; }
static void hle_DMACallback(CpuCtx *ctx)   { ctx->r[2] = 0; }
static void hle_SetVideoMode(CpuCtx *ctx)  { u32 old = s_video_mode; s_video_mode = ctx->r[4]; ctx->r[2] = old; }
static void hle_GetVideoMode(CpuCtx *ctx)  { ctx->r[2] = s_video_mode; }

/* --- LIBGPU --- */
static void hle_ResetGraph(CpuCtx *ctx)    { gpu_reset((int)ctx->r[4]); ctx->r[2] = 0; }
static void hle_SetGraphDebug(CpuCtx *ctx) { ctx->r[2] = 0; }
static void hle_SetDispMask(CpuCtx *ctx)   { gpu_set_disp_mask((int)ctx->r[4]); ctx->r[2] = 0; }
static void hle_DrawSyncCallback(CpuCtx *ctx) { u32 o = s_drawsync_cb; s_drawsync_cb = ctx->r[4]; ctx->r[2] = o; }
static void hle_DrawSync(CpuCtx *ctx)      {
    if (s_drawsync_cb && !interp_is_replaying()) {
        u32 saved[32]; memcpy(saved, ctx->r, sizeof(saved));
        ctx->r[31] = 0x80000004u;
        cpu_call(ctx, s_drawsync_cb);
        memcpy(ctx->r, saved, sizeof(saved));
    }
    ctx->r[2] = 0;
}

static void read_rect(CpuCtx *ctx, u32 addr, PsxRect &r) {
    r.x = (s16)mem_r16(ctx, addr + 0);
    r.y = (s16)mem_r16(ctx, addr + 2);
    r.w = (s16)mem_r16(ctx, addr + 4);
    r.h = (s16)mem_r16(ctx, addr + 6);
}

static void hle_ClearImage(CpuCtx *ctx) {
    PsxRect r;
    read_rect(ctx, ctx->r[4], r);
    gpu_clear_image(&r, (u8)ctx->r[5], (u8)ctx->r[6], (u8)ctx->r[7]);
    ctx->r[2] = 1;
}

static void hle_LoadImage(CpuCtx *ctx) {
    PsxRect r;
    read_rect(ctx, ctx->r[4], r);
    u8 *p = psx_ptr(ctx, ctx->r[5]);
    if (p) gpu_load_image(&r, (const u16 *)p);
    ctx->r[2] = 1;
}

static void hle_StoreImage(CpuCtx *ctx) {
    PsxRect r;
    read_rect(ctx, ctx->r[4], r);
    u8 *p = psx_ptr(ctx, ctx->r[5]);
    if (p) gpu_store_image(&r, (u16 *)p);
    ctx->r[2] = 1;
}

static void hle_MoveImage(CpuCtx *ctx) {
    PsxRect r;
    read_rect(ctx, ctx->r[4], r);
    gpu_move_image(&r, (s32)ctx->r[5], (s32)ctx->r[6]);
    ctx->r[2] = 1;
}

static void hle_PutDrawEnv(CpuCtx *ctx) {
    u32 a = ctx->r[4];
    PsxDrawEnv env = {};
    read_rect(ctx, a + 0, env.clip);
    env.ofs[0] = (s16)mem_r16(ctx, a + 8);
    env.ofs[1] = (s16)mem_r16(ctx, a + 10);
    read_rect(ctx, a + 12, env.tw);
    env.tpage = mem_r16(ctx, a + 20);
    env.dtd   = mem_r8(ctx, a + 22);
    env.dfe   = mem_r8(ctx, a + 23);
    env.isbg  = mem_r8(ctx, a + 24);
    env.r0    = mem_r8(ctx, a + 25);
    env.g0    = mem_r8(ctx, a + 26);
    env.b0    = mem_r8(ctx, a + 27);
    gpu_put_draw_env(&env);
    ctx->r[2] = a;
}

static void hle_PutDispEnv(CpuCtx *ctx) {
    u32 a = ctx->r[4];
    PsxDispEnv env = {};
    read_rect(ctx, a + 0, env.disp);
    read_rect(ctx, a + 8, env.screen);
    env.isinter = mem_r8(ctx, a + 16);
    env.isrgb24 = mem_r8(ctx, a + 17);
    gpu_put_disp_env(&env);
    ctx->r[2] = a;
}

static void hle_DrawOTag(CpuCtx *ctx) {
    u32 ot = ctx->r[4];
    if (interp_is_replaying()) {
        gpu_draw_otag(ctx, ot);
        return;
    }

    gpu_draw_otag(ctx, ot);
    s_draw_otag_count_this_frame++;

    /* In main() (boot.c:385-386):
       1st DrawOTag = main OT (+0x3FFC)
       2nd DrawOTag = front OT (+0xC) -> frame complete! Trigger 120+ FPS interpolation! */
    if (s_in_main_loop_submit) {
        if (s_draw_otag_count_this_frame == 1) {
            s_last_main_ot = ot;
        } else if (s_draw_otag_count_this_frame == 2) {
            s_in_main_loop_submit = false;
            interp_on_frame_submit(ctx, s_last_main_ot, ot);
        }
    }
}

static void hle_ClearOTag(CpuCtx *ctx) {
    u32 ot = ctx->r[4];
    s32 n  = (s32)ctx->r[5];
    for (s32 i = 0; i < n - 1; i++) {
        mem_w32(ctx, ot + i * 4, (ot + (i + 1) * 4) & 0x00FFFFFFu);
    }
    if (n > 0) mem_w32(ctx, ot + (n - 1) * 4, 0x00FFFFFFu);
    ctx->r[2] = ot;
}

static void hle_ClearOTagR(CpuCtx *ctx) {
    u32 ot = ctx->r[4];
    s32 n  = (s32)ctx->r[5];
    if (n > 0) mem_w32(ctx, ot, 0x00FFFFFFu);
    for (s32 i = 1; i < n; i++) {
        mem_w32(ctx, ot + i * 4, (ot + (i - 1) * 4) & 0x00FFFFFFu);
    }
    ctx->r[2] = ot;
}

static void hle_DrawPrim(CpuCtx *ctx) {
    gpu_draw_prim(ctx, ctx->r[4]);
}

/* --- LIBCD --- */
static void hle_CdInit(CpuCtx *ctx) {
    s_cd_reading = false;
    s_cd_ready_cb = 0;
    s_cd_sync_cb = 0;
    ctx->r[2] = 1;
}

static void hle_CdSearchFile(CpuCtx *ctx) {
    u32 fp_addr = ctx->r[4];
    const char *raw_name = (const char *)psx_ptr(ctx, ctx->r[5]);
    if (!raw_name || !fp_addr) { ctx->r[2] = 0; return; }

    std::string nm = raw_name;
    /* Strip leading backslashes/slashes and trailing ;1 */
    while (!nm.empty() && (nm[0] == '\\' || nm[0] == '/')) nm.erase(0, 1);
    size_t semi = nm.find(';');
    if (semi != std::string::npos) nm = nm.substr(0, semi);
    std::transform(nm.begin(), nm.end(), nm.begin(), ::toupper);

    auto it = s_cd_map.find(nm);
    if (it == s_cd_map.end()) {
        fprintf(stderr, "[CD] CdSearchFile(\"%s\") -> NOT FOUND\n", raw_name);
        ctx->r[2] = 0;
        return;
    }
    const VCdFile &f = s_cd_files[it->second];
    u8 msf[4];
    lba_to_msf(f.base_lba, msf);
    for (int i = 0; i < 4; i++) mem_w8(ctx, fp_addr + i, msf[i]);
    mem_w32(ctx, fp_addr + 4, f.size);
    for (int i = 0; i < 16; i++) {
        u8 c = (i < (int)f.name.size()) ? (u8)f.name[i] : 0;
        mem_w8(ctx, fp_addr + 8 + i, c);
    }
    fprintf(stderr, "[CD] CdSearchFile(\"%s\") -> lba=%u size=%u\n", raw_name, f.base_lba, f.size);
    ctx->r[2] = fp_addr;
}

static void hle_CdIntToPos(CpuCtx *ctx) {
    u32 lba = ctx->r[4];
    u32 p = ctx->r[5];
    u8 msf[4];
    lba_to_msf(lba, msf);
    for (int i = 0; i < 4; i++) mem_w8(ctx, p + i, msf[i]);
    ctx->r[2] = p;
}

static void hle_CdPosToInt(CpuCtx *ctx) {
    u32 p = ctx->r[4];
    u8 msf[4];
    for (int i = 0; i < 4; i++) msf[i] = mem_r8(ctx, p + i);
    ctx->r[2] = msf_to_lba(msf);
}

static void hle_CdReadyCallback(CpuCtx *ctx) {
    u32 old = s_cd_ready_cb;
    s_cd_ready_cb = ctx->r[4];
    ctx->r[2] = old;
}

static void hle_CdSyncCallback(CpuCtx *ctx) {
    u32 old = s_cd_sync_cb;
    s_cd_sync_cb = ctx->r[4];
    ctx->r[2] = old;
}

static void hle_CdControl(CpuCtx *ctx) {
    u8 com = (u8)ctx->r[4];
    u32 param = ctx->r[5];
    u32 res = ctx->r[6];

    switch (com) {
    case 0x0E: /* CdlSetmode */
        if (param) s_cd_mode = mem_r8(ctx, param);
        break;
    case 0x15: /* CdlSeekL */
    case 0x16: /* CdlSeekP */
    case 0x02: /* CdlSetloc */
        if (param) {
            u8 msf[4];
            for (int i = 0; i < 4; i++) msf[i] = mem_r8(ctx, param + i);
            s_cd_cur_lba = msf_to_lba(msf);
        }
        break;
    case 0x06: /* CdlReadN */
    case 0x1B: /* CdlReadS */
        if (param) {
            u8 msf[4];
            for (int i = 0; i < 4; i++) msf[i] = mem_r8(ctx, param + i);
            s_cd_cur_lba = msf_to_lba(msf);
        }
        s_cd_reading = true;
        break;
    case 0x09: /* CdlPause */
    case 0x08: /* CdlStop */
        s_cd_reading = false;
        /* When a CD load pauses, bind any freshly loaded overlay in RAM! */
        cpu_bind_loaded_overlays(ctx, 0x800C7000u, 0x138000u);
        break;
    default:
        break;
    }

    if (res) {
        mem_w8(ctx, res, 0x02); /* Motor on */
    }
    /* Immediately pump sectors when starting a read if callback is active */
    if (s_cd_reading && s_cd_ready_cb) {
        pump_cd_sectors(ctx, 64);
    }
    ctx->r[2] = 1;
}

static void hle_CdGetSector(CpuCtx *ctx) {
    u32 madr = ctx->r[4];
    u32 n_words = ctx->r[5];
    u32 n_bytes = n_words * 4;
    if (s_sector_pos + n_bytes > sizeof(s_sector_buf)) {
        n_bytes = sizeof(s_sector_buf) - s_sector_pos;
    }
    u8 *dst = psx_ptr(ctx, madr);
    if (dst && n_bytes > 0) {
        memcpy(dst, s_sector_buf + s_sector_pos, n_bytes);
    }
    s_sector_pos += n_bytes;
    ctx->r[2] = 1;
}

static void hle_CdSync(CpuCtx *ctx)       { pump_cd_sectors(ctx, 64); if (ctx->r[5]) mem_w8(ctx, ctx->r[5], 0x02); ctx->r[2] = 2; /* CdlComplete */ }
static void hle_CdReady(CpuCtx *ctx)      { ctx->r[2] = 2; }
static void hle_CdFlush(CpuCtx *ctx)      { s_cd_reading = false; ctx->r[2] = 1; }
static void hle_CdStatus(CpuCtx *ctx)     { ctx->r[2] = 0x02; }
static void hle_CdMode(CpuCtx *ctx)       { ctx->r[2] = s_cd_mode; }
static void hle_CdMix(CpuCtx *ctx)        { ctx->r[2] = 1; }
static void hle_CdDiskReady(CpuCtx *ctx)  { ctx->r[2] = 2; /* CdlComplete */ }
static void hle_CdGetDiskType(CpuCtx *ctx){ ctx->r[2] = 2; /* CdlStatShellOpen=0, PlayStation disc */ }
static void hle_CdGetToc(CpuCtx *ctx)     { ctx->r[2] = 1; }
static void hle_CdRead2(CpuCtx *ctx)      { ctx->r[2] = 1; }

/* --- LIBPAD --- */
static void hle_PadInitDirect(CpuCtx *ctx) {
    s_pad_buf1 = ctx->r[4];
    s_pad_buf2 = ctx->r[5];
    s_pad_active = true;
    update_pad_buffers(ctx);
}
static void hle_PadStartCom(CpuCtx *ctx)   { s_pad_active = true; }
static void hle_PadStopCom(CpuCtx *ctx)    { s_pad_active = false; }
static void hle_PadGetState(CpuCtx *ctx)   { ctx->r[2] = (ctx->r[4] == 0) ? 6u : 0u; /* 6 = PadStateStable */ }
static void hle_PadInfoMode(CpuCtx *ctx)   {
    u32 port = ctx->r[4], term = ctx->r[5];
    if (port != 0) { ctx->r[2] = 0; return; }
    if (term == 2) ctx->r[2] = 7; /* DualShock Analog ID (0x73 >> 4 = 7) */
    else if (term == 1) ctx->r[2] = 1;
    else ctx->r[2] = 1;
}
static void hle_PadSetAct(CpuCtx *ctx)     { (void)ctx; }
static void hle_PadSetActAlign(CpuCtx *ctx){ ctx->r[2] = 1; }

/* --- LIBSPU / LIBSND --- */
static void hle_SpuInit(CpuCtx *ctx)                { spu_init(); ctx->r[2] = 0; }
static void hle_SpuQuit(CpuCtx *ctx)                { spu_shutdown(); }
static void hle_SpuSetTransferStartAddr(CpuCtx *ctx){ spu_set_transfer_addr(ctx->r[4]); ctx->r[2] = ctx->r[4]; }
static void hle_SpuWrite(CpuCtx *ctx) {
    u8 *src = psx_ptr(ctx, ctx->r[4]);
    ctx->r[2] = spu_write(src, ctx->r[5]);
}
static void hle_SpuIsTransferCompleted(CpuCtx *ctx) { ctx->r[2] = 1; }
static void hle_SpuSetKey(CpuCtx *ctx)              { spu_set_key((int)ctx->r[4], ctx->r[5]); }
static void hle_SpuSetCommonAttr(CpuCtx *ctx) {
    u32 a = ctx->r[4];
    u32 mask = mem_r32(ctx, a + 0);
    if (mask & 3) {
        s16 vl = (s16)mem_r16(ctx, a + 4);
        s16 vr = (s16)mem_r16(ctx, a + 6);
        spu_set_master_vol(vl, vr);
    }
}
static void hle_SpuNSetVoiceAttr(CpuCtx *ctx) {
    int v = (int)ctx->r[4];
    u32 a = ctx->r[5];
    u32 mask = mem_r32(ctx, a + 4);
    if (mask & 0x03) spu_set_voice_vol(v, (s16)mem_r16(ctx, a + 8), (s16)mem_r16(ctx, a + 10));
    if (mask & 0x10) spu_set_voice_pitch(v, mem_r16(ctx, a + 16));
    if (mask & 0x80) spu_set_voice_start_addr(v, mem_r32(ctx, a + 24));
    if (mask & 0x10000) spu_set_voice_loop_addr(v, mem_r32(ctx, a + 32));
}
static void hle_SpuRGetAllKeysStatus(CpuCtx *ctx) {
    int min_v = (int)ctx->r[4], max_v = (int)ctx->r[5];
    u32 dst = ctx->r[6];
    for (int v = min_v; v <= max_v && v < 24; v++) {
        mem_w8(ctx, dst + (v - min_v), spu_get_voice_status(v));
    }
}
static void hle_SpuNoop(CpuCtx *ctx) { ctx->r[2] = 0; }
static void hle_SpuRet1(CpuCtx *ctx) { ctx->r[2] = 1; }

/* --- LIBMCRD (Memory Card) --- */
static void hle_MemCardInit(CpuCtx *ctx)      { ctx->r[2] = 1; }
static void hle_MemCardStart(CpuCtx *ctx)     { ctx->r[2] = 1; }
static void hle_MemCardStop(CpuCtx *ctx)      { ctx->r[2] = 1; }
static void hle_MemCardExist(CpuCtx *ctx)     { s_mcrd_last_cmd = 1; s_mcrd_last_res = 0; ctx->r[2] = 1; }
static void hle_MemCardAccept(CpuCtx *ctx)    { s_mcrd_last_cmd = 2; s_mcrd_last_res = 0; ctx->r[2] = 1; }
static void hle_MemCardSync(CpuCtx *ctx) {
    u32 cmds = ctx->r[5], res = ctx->r[6];
    if (cmds) mem_w32(ctx, cmds, s_mcrd_last_cmd);
    if (res)  mem_w32(ctx, res, s_mcrd_last_res);
    ctx->r[2] = 1; /* Complete */
}
static void hle_MemCardRet0(CpuCtx *ctx) { ctx->r[2] = 0; }

/* --- LIBC2 / LIBAPI --- */
static void hle_printf(CpuCtx *ctx) {
    const char *fmt = (const char *)psx_ptr(ctx, ctx->r[4]);
    if (fmt) fprintf(stderr, "[PSX] %s", fmt);
    ctx->r[2] = 0;
}
static void hle_InitHeap(CpuCtx *ctx)   { (void)ctx; }
static void hle_CritSec(CpuCtx *ctx)    { ctx->r[2] = 1; }
static void hle_StopRCnt(CpuCtx *ctx)   { ctx->r[2] = 1; }

/* --- GameModeDispatch Wrapper (captures direct-OT prims & scene for 120+ FPS interpolation) --- */
static void hle_GameModeDispatch_Wrapper(CpuCtx *ctx) {
    interp_before_game_mode(ctx);
    if (s_orig_game_mode_dispatch) {
        s_orig_game_mode_dispatch(ctx);
    }
    interp_after_game_mode(ctx);
}

/* ============================================================================
 * BIOS A0 / B0 / C0 vector dispatch
 * ============================================================================ */
void psyq_bios_call(CpuCtx *ctx, u32 vector) {
    u32 fn = ctx->r[9]; /* $t1 = BIOS function number */
    if (vector == 0xA0) {
        switch (fn) {
        case 0x39: /* InitHeap */ return;
        case 0x3F: /* printf */ hle_printf(ctx); return;
        case 0x44: /* FlushCache */ return;
        }
    } else if (vector == 0xB0) {
        switch (fn) {
        case 0x17: /* ReturnFromException */ return;
        case 0x18: /* SetDefaultExitFromException */ return;
        case 0x19: /* SetCustomExitFromException */ return;
        case 0x5B: /* ChangeClearPad */ ctx->r[2] = 0; return;
        }
    }
    ctx->r[2] = 0;
}

u16  psyq_io_r16(CpuCtx *ctx, u32 addr) {
    (void)ctx;
    if (addr >= 0x1F801C00u && addr < 0x1F802000u) return spu_io_r16(addr);
    return 0;
}
u32  psyq_io_r32(CpuCtx *ctx, u32 addr) {
    (void)ctx;
    if (addr == 0x1F801814u) return 0x1C000000u; /* GPUSTAT: ready */
    if (addr >= 0x1F801C00u && addr < 0x1F802000u) return spu_io_r16(addr);
    return 0;
}
void psyq_io_w16(CpuCtx *ctx, u32 addr, u16 val) {
    (void)ctx;
    if (addr >= 0x1F801C00u && addr < 0x1F802000u) spu_io_w16(addr, val);
}
void psyq_io_w32(CpuCtx *ctx, u32 addr, u32 val) {
    (void)ctx;
    if (addr >= 0x1F801C00u && addr < 0x1F802000u) spu_io_w16(addr, (u16)val);
}

void psyq_set_auto_test(int max_frames, const char *screenshot_path) {
    s_auto_max_frames = max_frames;
    s_auto_screenshot = screenshot_path ? screenshot_path : "";
}

void psyq_hle_init(CpuCtx *ctx, const char *data_dir, const char *save_dir) {
    (void)ctx;
    s_data_dir = data_dir ? data_dir : "extracted/retail";
    s_save_dir = save_dir ? save_dir : "port/saves";
    mkdir(s_save_dir.c_str(), 0755);
    scan_cd_dir(s_data_dir);

    /* Save original recompiled GameModeDispatch (0x80010B40) before wrapping it */
    s_orig_game_mode_dispatch = g_code_map[(0x80010B40u & 0x1FFFFFFFu) >> 2];
    if (s_orig_game_mode_dispatch) {
        cpu_register_hle(0x80010B40u, hle_GameModeDispatch_Wrapper);
    }

    /* Register LIBETC HLE */
    cpu_register_hle(0x8004239Cu, hle_VSync);
    cpu_register_hle(0x80042580u, hle_ResetCallback);
    cpu_register_hle(0x800425E0u, hle_DMACallback);
    cpu_register_hle(0x80042610u, hle_VSyncCallback);
    cpu_register_hle(0x80042674u, hle_StopCallback);
    cpu_register_hle(0x80042FFCu, hle_GetVideoMode);
    cpu_register_hle(0x80043060u, hle_SetVideoMode);

    /* Register LIBGPU HLE (hardware-facing calls only; SetPoly/AddPrim/CatPrim/ClearOTagR/GetTPage run natively!) */
    cpu_register_hle(0x80059234u, hle_ResetGraph);
    cpu_register_hle(0x8005943Cu, hle_SetGraphDebug);
    cpu_register_hle(0x800594CCu, hle_SetGraphDebug);
    cpu_register_hle(0x800595FCu, hle_DrawSyncCallback);
    cpu_register_hle(0x80059658u, hle_SetDispMask);
    cpu_register_hle(0x800596F4u, hle_DrawSync);
    cpu_register_hle(0x80059888u, hle_ClearImage);
    cpu_register_hle(0x800599B8u, hle_LoadImage);
    cpu_register_hle(0x80059A1Cu, hle_StoreImage);
    cpu_register_hle(0x80059A80u, hle_MoveImage);
    cpu_register_hle(0x80059B44u, hle_ClearOTag);
    cpu_register_hle(0x80059BFCu, hle_ClearOTagR);
    cpu_register_hle(0x80059CF4u, hle_DrawOTag);
    cpu_register_hle(0x80059D68u, hle_PutDrawEnv);
    cpu_register_hle(0x80059FC0u, hle_PutDispEnv);
    cpu_register_hle(0x8005A03Cu, hle_DrawPrim);

    /* Register LIBCD HLE */
    cpu_register_hle(0x80043088u, hle_SpuNoop);     /* StSetRing */
    cpu_register_hle(0x800430B8u, hle_CdGetToc);
    cpu_register_hle(0x80043300u, hle_CdInit);
    cpu_register_hle(0x80043410u, hle_CdStatus);
    cpu_register_hle(0x80043420u, hle_CdMode);
    cpu_register_hle(0x800434BCu, hle_CdFlush);
    cpu_register_hle(0x8004355Cu, hle_CdSync);
    cpu_register_hle(0x800435B4u, hle_CdReadyCallback);
    cpu_register_hle(0x800435CCu, hle_CdControl);
    cpu_register_hle(0x80043704u, hle_CdControl);   /* CdControlF */
    cpu_register_hle(0x80043830u, hle_CdControl);   /* CdControlB */
    cpu_register_hle(0x80043974u, hle_CdMix);
    cpu_register_hle(0x80043994u, hle_CdGetSector);
    cpu_register_hle(0x800439D4u, hle_CdSyncCallback);
    cpu_register_hle(0x80043A18u, hle_CdIntToPos);
    cpu_register_hle(0x80043B1Cu, hle_CdPosToInt);
    cpu_register_hle(0x80045374u, hle_CdSearchFile);
    cpu_register_hle(0x8004657Cu, hle_CdRead2);
    cpu_register_hle(0x80046630u, hle_CdDiskReady);
    cpu_register_hle(0x8004674Cu, hle_CdGetDiskType);
    cpu_register_hle(0x800468FCu, hle_SpuNoop);     /* StClearRing */
    cpu_register_hle(0x80046ABCu, hle_SpuNoop);     /* StSetStream */
    cpu_register_hle(0x80046B44u, hle_SpuNoop);     /* StFreeRing */
    cpu_register_hle(0x80046C38u, hle_SpuRet1);     /* StGetNext (returns 1 = no frame so FMVs skip cleanly until MDEC added) */
    cpu_register_hle(0x80046D1Cu, hle_SpuNoop);     /* StCdInterrupt */

    /* Register LIBPAD HLE */
    cpu_register_hle(0x8005F0C8u, hle_PadInitDirect);
    cpu_register_hle(0x8005D0F8u, hle_PadStartCom);
    cpu_register_hle(0x8005D118u, hle_PadStopCom);
    cpu_register_hle(0x8005D184u, hle_PadGetState);
    cpu_register_hle(0x8005D244u, hle_PadInfoMode);
    cpu_register_hle(0x8005D4B8u, hle_PadSetActAlign);
    cpu_register_hle(0x8005D538u, hle_PadSetAct);

    /* Register LIBSPU HLE (hardware boundary; LIBSND sequencer runs recompiled on top of SPU!) */
    cpu_register_hle(0x8003A444u, hle_SpuInit);
    cpu_register_hle(0x8003B170u, hle_SpuQuit);
    cpu_register_hle(0x8003B1ECu, hle_SpuNoop);     /* SpuSetEnv */
    cpu_register_hle(0x8003B250u, hle_SpuNSetVoiceAttr);
    cpu_register_hle(0x8003B280u, hle_SpuNoop);     /* SpuSetReverb */
    cpu_register_hle(0x8003B45Cu, hle_SpuNoop);     /* SpuSetReverbModeParam */
    cpu_register_hle(0x8003BE24u, hle_SpuRet1);     /* SpuReserveReverbWorkArea */
    cpu_register_hle(0x8003BE74u, hle_SpuNoop);     /* SpuSetReverbVoice */
    cpu_register_hle(0x8003C23Cu, hle_SpuSetKey);
    cpu_register_hle(0x8003C438u, hle_SpuWrite);
    cpu_register_hle(0x8003C498u, hle_SpuSetTransferStartAddr);
    cpu_register_hle(0x8003C4F0u, hle_SpuIsTransferCompleted);
    cpu_register_hle(0x8003C598u, hle_SpuSetCommonAttr);
    cpu_register_hle(0x8003D25Cu, hle_SpuRGetAllKeysStatus);
    cpu_register_hle(0x8003D3B4u, hle_SpuNoop);     /* SpuSetVoiceRR */
    cpu_register_hle(0x8003D3F8u, hle_SpuNoop);     /* SpuSetReverbModeDepth */
    cpu_register_hle(0x80042374u, hle_SpuRet1);     /* SsVabTransCompleted */

    /* Register LIBMCRD HLE */
    cpu_register_hle(0x8005FC68u, hle_MemCardInit);
    cpu_register_hle(0x8005FCB8u, hle_MemCardStart);
    cpu_register_hle(0x8005FD58u, hle_MemCardExist);
    cpu_register_hle(0x8005FFB4u, hle_MemCardAccept);
    cpu_register_hle(0x8006023Cu, hle_MemCardRet0); /* MemCardOpen */
    cpu_register_hle(0x800603BCu, hle_MemCardRet0); /* MemCardClose */
    cpu_register_hle(0x80060404u, hle_MemCardRet0); /* MemCardReadData */
    cpu_register_hle(0x80060614u, hle_MemCardRet0); /* MemCardWriteData */
    cpu_register_hle(0x80060AE0u, hle_MemCardRet0); /* MemCardWriteFile */
    cpu_register_hle(0x80060D9Cu, hle_MemCardRet0); /* MemCardGetDirentry */
    cpu_register_hle(0x80061024u, hle_MemCardSync);
    cpu_register_hle(0x80061114u, hle_MemCardRet0); /* MemCardCreateFile */
    cpu_register_hle(0x80061524u, hle_MemCardRet0); /* MemCardFormat */

    /* Register LIBC2 / LIBAPI HLE */
    cpu_register_hle(0x8005C604u, hle_printf);
    cpu_register_hle(0x8005CE18u, hle_InitHeap);
    cpu_register_hle(0x8005CF08u, hle_CritSec);
    cpu_register_hle(0x8005CF18u, hle_CritSec);
    cpu_register_hle(0x8005D06Cu, hle_StopRCnt);
}

void psyq_hle_shutdown(void) {
    if (s_gamepad) {
        SDL_GameControllerClose(s_gamepad);
        s_gamepad = nullptr;
    }
    spu_shutdown();
}
