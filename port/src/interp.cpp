#include "interp.h"
#include "gpu_gl.h"
#include "psyq_hle.h"
#include <SDL2/SDL.h>
#include <math.h>
#include <string.h>
#include <stdio.h>
#include <vector>

/* Key PS1 RAM addresses from BFM-decomp */
static constexpr u32 ADDR_RENDER_WORK      = 0x800AF630u;
static constexpr u32 ADDR_CAMERA_WS_MAT    = 0x800AF648u; /* RenderWork + 0x18 */
static constexpr u32 ADDR_GS_WSMATRIX      = 0x800AE688u;
static constexpr u32 ADDR_ACTIVE_CAMERA    = 0x801151D4u;
static constexpr u32 ADDR_VSYNC_MODE       = 0x800B9A18u; /* RenderWork + 0xA3E8 */
static constexpr u32 ADDR_PAUSE_FLAG       = 0x800B9A13u; /* RenderWork + 0xA3E3 */
static constexpr u32 ADDR_HIDE_FLAGS       = 0x800B9A11u; /* RenderWork + 0xA3E1 */
static constexpr u32 ADDR_DB_INDEX         = 0x800B9A02u; /* RenderWork + 0xA3D2 */
static constexpr u32 ADDR_PRIM_ALLOC_PTR   = 0x800A5E60u;
static constexpr u32 ADDR_PRIM_BUF_BASE    = 0x8007BA70u;
static constexpr u32 ADDR_OT_TABLE         = 0x800A651Cu;
static constexpr u32 ADDR_FRONT_OT_ORG     = 0x800AE7BCu;
static constexpr u32 ADDR_CAT_Z_OFFSET     = 0x80074778u;

/* Engine render function addresses */
static constexpr u32 FN_RENDER_HUD         = 0x80015498u;
static constexpr u32 FN_RENDER_SCENE       = 0x8001C00Cu;
static constexpr u32 FN_GS_SET_PROJECTION  = 0x80053308u;
static constexpr u32 FN_GS_SET_REFVIEW2L   = 0x80054DCCu;
static constexpr u32 FN_CAT_PRIM           = 0x80058CE4u;

/* Model & Sprite slot ranges inside guess_g_RenderWork */
struct SlotRange { u32 start; int count; u32 stride; };
static constexpr SlotRange kModelRanges[] = {
    { 0x800AF8D8u,  4, 0x84 },
    { 0x800AFAE8u,  1, 0x84 },
    { 0x800AFB6Cu,  1, 0x84 },
    { 0x800AFBF0u, 16, 0x84 },
    { 0x800B0430u, 16, 0x84 },
    { 0x800B0C70u, 96, 0x84 },
    { 0x800B3DF0u, 58, 0x84 },
};
static constexpr int TOTAL_MODEL_SLOTS = 4 + 1 + 1 + 16 + 16 + 96 + 58; /* 192 */

static constexpr SlotRange kSpriteRanges[] = {
    { 0x800B5BD8u,   4, 0x38 },
    { 0x800B5CB8u,   2, 0x38 },
    { 0x800B5D28u,  16, 0x38 },
    { 0x800B60A8u,  40, 0x38 },
    { 0x800B6968u,  64, 0x38 },
    { 0x800B7768u, 130, 0x38 },
};
static constexpr int TOTAL_SPRITE_SLOTS = 4 + 2 + 16 + 40 + 64 + 130; /* 256 */

static constexpr int MAX_LIMBS = 40;

struct LimbPose {
    s16 rot[3];
    s16 pos[3];
};

struct ModelSnap {
    u32 addr;
    u16 tag;        /* +0x00 (1 = active model) */
    u16 mode;       /* +0x02 */
    s32 attr;       /* +0x04 */
    s16 pos[3];     /* +0x08..+0x0C */
    s16 rot[3];     /* +0x10..+0x14 */
    s16 scale[3];   /* +0x18..+0x1C */
    u32 pose_ptr;   /* +0x20 */
    u32 tmd_ptr;    /* +0x24 */
    u16 flags;      /* +0x2C */
    u8  coord_raw[32]; /* +0x34..+0x53 (MATRIX) */
    int num_limbs;
    bool packed_pose;
    bool hero_pose;
    LimbPose limbs[MAX_LIMBS];
    u8  raw_slot[0x84];
};

struct SpriteSnap {
    u32 addr;
    u16 tag;        /* +0x00 (2 = active sprite) */
    u16 mode;       /* +0x02 */
    s32 attr;       /* +0x04 */
    s16 pos[3];     /* +0x08..+0x0C */
    s16 rot[3];     /* +0x10..+0x14 */
    s16 scale[3];   /* +0x18..+0x1C */
    u32 data_ptr;   /* +0x20 */
    u8  raw_slot[0x38];
};

struct CameraSnap {
    bool valid;
    u32 cam_ptr;
    s32 proj;
    s32 rview[7];   /* vpx, vpy, vpz, vrx, vry, vrz, rz */
    u8  ws_mat[32];
};

struct FrameSnap {
    bool valid;
    CameraSnap cam;
    ModelSnap  models[TOTAL_MODEL_SLOTS];
    SpriteSnap sprites[TOTAL_SPRITE_SLOTS];
};

/* Direct-OT capture (primitives written by GameModeDispatch before func_80015498/func_8001C00C) */
struct DirectOtCapture {
    bool valid;
    u16 db_idx;
    u32 prim_start;
    u32 prim_end;
    std::vector<u8> prim_bytes;
    u32 main_ot_org;
    u32 front_ot_org;
    std::vector<u32> main_ot_words;
    u32 front_ot_words[4];
};

static int s_target_fps = 120;
static int s_replaying = 0;
static FrameSnap s_prev_snap = {};
static FrameSnap s_curr_snap = {};
static DirectOtCapture s_ot_cap = {};

/* Scratch area inside PS1 RAM unused tail for temporary interpolated bone pose arrays
   Note: PS1 RAM 0x801F4000..0x801FF000 is below the stack (0x801FFFF0) and heap (0x801FF800).
   Even safer: we can back up/restore or only use a small area of unused RAM at 0x801F8000 (16KB),
   OR check stack pointer $sp before writing! */
static constexpr u32 INTERP_POSE_SCRATCH_BASE = 0x801F2000u;
static constexpr u32 INTERP_POSE_SCRATCH_SIZE = 0x6000u; /* 24 KB */
static u8 s_pose_scratch_backup[INTERP_POSE_SCRATCH_SIZE];

static Uint64 s_perf_freq = 0;
static Uint64 s_last_sim_tick = 0;
static Uint64 s_last_vsync_cb_tick = 0;
static double s_measured_fps = 120.0;
static double s_measured_sim_hz = 30.0;
static int s_fps_frame_count = 0;
static Uint64 s_fps_window_start = 0;

static inline s16 lerp_s16(s16 a, s16 b, float t) {
    return (s16)lrintf((float)a + ((float)b - (float)a) * t);
}

static inline s32 lerp_s32(s32 a, s32 b, float t) {
    return (s32)lrintf((float)a + ((float)b - (float)a) * t);
}

/* Shortest-arc interpolation for PS1 12-bit angles (0..4095) */
static inline s16 lerp_angle12(s16 a, s16 b, float t) {
    int diff = ((int)b - (int)a) & 0xFFF;
    if (diff >= 0x800) diff -= 0x1000;
    return (s16)(((int)a + (int)lrintf((float)diff * t)) & 0xFFF);
}

static void unpack_model_limbs(CpuCtx *ctx, ModelSnap &ms) {
    ms.num_limbs = 0;
    ms.packed_pose = false;
    ms.hero_pose = false;
    if (ms.tag != 1 || ms.attr < 0 || !ms.tmd_ptr || !ms.pose_ptr) return;
    if ((ms.tmd_ptr & 0x1FFFFFFFu) >= PSX_RAM_SIZE) return;

    /* Count TMD list entries */
    int n = 0;
    u32 lp = ms.tmd_ptr;
    while (n < MAX_LIMBS && (lp & 0x1FFFFFFFu) < PSX_RAM_SIZE - 4) {
        u32 w = mem_r32(ctx, lp);
        if (w == 0) break;
        n++;
        lp += 4;
    }
    if (n <= 0) return;

    u32 objs = ms.pose_ptr;
    bool packed = ((objs & 0x01000000u) != 0) || ((ms.flags & 0x40u) != 0);
    bool hero   = (ms.flags & 0x40u) != 0;
    u32 paddr   = objs & 0xFEFFFFFFu;
    if ((paddr & 0x1FFFFFFFu) >= PSX_RAM_SIZE - 16) return;

    ms.num_limbs = n;
    ms.packed_pose = packed;
    ms.hero_pose = hero;

    if (!packed) {
        /* Unpacked format (OBJ_80020248, 12 bytes): x, y, z (s16 at +0..+4), rot[3] (s16 at +6..+A) */
        for (int i = 0; i < n; i++) {
            u32 a = paddr + i * 12;
            ms.limbs[i].pos[0] = (s16)mem_r16(ctx, a + 0);
            ms.limbs[i].pos[1] = (s16)mem_r16(ctx, a + 2);
            ms.limbs[i].pos[2] = (s16)mem_r16(ctx, a + 4);
            ms.limbs[i].rot[0] = (s16)mem_r16(ctx, a + 6);
            ms.limbs[i].rot[1] = (s16)mem_r16(ctx, a + 8);
            ms.limbs[i].rot[2] = (s16)mem_r16(ctx, a + 10);
        }
    } else {
        /* Packed 12-bit format (OBJ598, 8 bytes): b0,b1,b2 (packed rot1/rot2), s8 t[3], u16 rot0 */
        /* Note: for hero_pose (flags & 0x40), entries are indexed slightly differently (n-1 entries),
           so we unpack raw OBJ598 entries [0..n-1] verbatim for BOTH packed formats! */
        int entries = hero ? (n > 1 ? n - 1 : 1) : n;
        if (entries > MAX_LIMBS) entries = MAX_LIMBS;
        ms.num_limbs = entries;
        for (int i = 0; i < entries; i++) {
            u32 a = paddr + i * 8;
            u8 b0 = mem_r8(ctx, a + 0);
            u8 b1 = mem_r8(ctx, a + 1);
            u8 b2 = mem_r8(ctx, a + 2);
            if (hero && i == 0) {
                /* Entry 0 of hero_pose stores limb0 translation in b0,b1,b2 (s8) and limb1 translation in t[0..2] */
                ms.limbs[i].rot[0] = (s16)(s8)b0;
                ms.limbs[i].rot[1] = (s16)(s8)b1;
                ms.limbs[i].rot[2] = (s16)(s8)b2;
            } else {
                ms.limbs[i].rot[0] = (s16)(mem_r16(ctx, a + 6) & 0xFFF);
                ms.limbs[i].rot[1] = (s16)(b1 | ((b0 & 0x0F) << 8));
                ms.limbs[i].rot[2] = (s16)(b2 | ((b0 & 0xF0) << 4));
            }
            ms.limbs[i].pos[0] = (s16)(s8)mem_r8(ctx, a + 3);
            ms.limbs[i].pos[1] = (s16)(s8)mem_r8(ctx, a + 4);
            ms.limbs[i].pos[2] = (s16)(s8)mem_r8(ctx, a + 5);
        }
    }
}

static void capture_scene(CpuCtx *ctx, FrameSnap &snap) {
    snap.valid = true;

    /* 1. Camera */
    u32 cam_ptr = mem_r32(ctx, ADDR_ACTIVE_CAMERA);
    snap.cam.valid = false;
    if ((cam_ptr & 0x1FFFFFFFu) >= 0x00010000u && (cam_ptr & 0x1FFFFFFFu) < PSX_RAM_SIZE - 0xA0) {
        snap.cam.valid = true;
        snap.cam.cam_ptr = cam_ptr;
        snap.cam.proj = (s32)mem_r32(ctx, cam_ptr + 8);
        for (int i = 0; i < 7; i++) {
            snap.cam.rview[i] = (s32)mem_r32(ctx, cam_ptr + 0x5C + i * 4);
        }
        memcpy(snap.cam.ws_mat, psx_ptr(ctx, ADDR_CAMERA_WS_MAT), 32);
    }

    /* 2. All 192 Model slots */
    int mi = 0;
    for (const auto &rng : kModelRanges) {
        for (int k = 0; k < rng.count; k++, mi++) {
            u32 a = rng.start + k * rng.stride;
            ModelSnap &ms = snap.models[mi];
            ms.addr = a;
            u8 *p = psx_ptr(ctx, a);
            memcpy(ms.raw_slot, p, 0x84);
            ms.tag   = mem_r16(ctx, a + 0x00);
            ms.mode  = mem_r16(ctx, a + 0x02);
            ms.attr  = (s32)mem_r32(ctx, a + 0x04);
            ms.pos[0]   = (s16)mem_r16(ctx, a + 0x08);
            ms.pos[1]   = (s16)mem_r16(ctx, a + 0x0A);
            ms.pos[2]   = (s16)mem_r16(ctx, a + 0x0C);
            ms.rot[0]   = (s16)mem_r16(ctx, a + 0x10);
            ms.rot[1]   = (s16)mem_r16(ctx, a + 0x12);
            ms.rot[2]   = (s16)mem_r16(ctx, a + 0x14);
            ms.scale[0] = (s16)mem_r16(ctx, a + 0x18);
            ms.scale[1] = (s16)mem_r16(ctx, a + 0x1A);
            ms.scale[2] = (s16)mem_r16(ctx, a + 0x1C);
            ms.pose_ptr = mem_r32(ctx, a + 0x20);
            ms.tmd_ptr  = mem_r32(ctx, a + 0x24);
            ms.flags    = mem_r16(ctx, a + 0x2C);
            memcpy(ms.coord_raw, p + 0x34, 32);
            unpack_model_limbs(ctx, ms);
        }
    }

    /* 3. All 256 Sprite slots */
    int si = 0;
    for (const auto &rng : kSpriteRanges) {
        for (int k = 0; k < rng.count; k++, si++) {
            u32 a = rng.start + k * rng.stride;
            SpriteSnap &ss = snap.sprites[si];
            ss.addr = a;
            u8 *p = psx_ptr(ctx, a);
            memcpy(ss.raw_slot, p, 0x38);
            ss.tag   = mem_r16(ctx, a + 0x00);
            ss.mode  = mem_r16(ctx, a + 0x02);
            ss.attr  = (s32)mem_r32(ctx, a + 0x04);
            ss.pos[0]   = (s16)mem_r16(ctx, a + 0x08);
            ss.pos[1]   = (s16)mem_r16(ctx, a + 0x0A);
            ss.pos[2]   = (s16)mem_r16(ctx, a + 0x0C);
            ss.rot[0]   = (s16)mem_r16(ctx, a + 0x10);
            ss.rot[1]   = (s16)mem_r16(ctx, a + 0x12);
            ss.rot[2]   = (s16)mem_r16(ctx, a + 0x14);
            ss.scale[0] = (s16)mem_r16(ctx, a + 0x18);
            ss.scale[1] = (s16)mem_r16(ctx, a + 0x1A);
            ss.scale[2] = (s16)mem_r16(ctx, a + 0x1C);
            ss.data_ptr = mem_r32(ctx, a + 0x20);
        }
    }
}

static void apply_interpolated_scene(CpuCtx *ctx, const FrameSnap &a, const FrameSnap &b, float alpha) {
    /* 1. Interpolate Camera (with cut detection!) */
    if (a.cam.valid && b.cam.valid && a.cam.cam_ptr == b.cam.cam_ptr) {
        int dx = abs(b.cam.rview[0] - a.cam.rview[0]);
        int dy = abs(b.cam.rview[1] - a.cam.rview[1]);
        int dz = abs(b.cam.rview[2] - a.cam.rview[2]);
        bool is_cut = (dx > 800 || dy > 800 || dz > 800);
        float ct = is_cut ? 1.0f : alpha;

        s32 proj = lerp_s32(a.cam.proj, b.cam.proj, ct);
        /* Call GsSetProjection(proj) */
        ctx->r[4] = (u32)proj;
        cpu_call(ctx, FN_GS_SET_PROJECTION);

        /* Write temporary interpolated GsRVIEW2 at active camera + 0x5C and call GsSetRefView2L */
        u32 rv_addr = b.cam.cam_ptr + 0x5C;
        for (int i = 0; i < 6; i++) {
            mem_w32(ctx, rv_addr + i * 4, (u32)lerp_s32(a.cam.rview[i], b.cam.rview[i], ct));
        }
        /* rview[6] is roll angle rz (in 1/1024 deg * 4096) */
        mem_w32(ctx, rv_addr + 24, (u32)lerp_s32(a.cam.rview[6], b.cam.rview[6], ct));

        ctx->r[4] = rv_addr;
        cpu_call(ctx, FN_GS_SET_REFVIEW2L);
        /* Copy updated GsWSMATRIX -> guess_g_RenderWork + 0x18 */
        memcpy(psx_ptr(ctx, ADDR_CAMERA_WS_MAT), psx_ptr(ctx, ADDR_GS_WSMATRIX), 32);
    }

    /* 2. Interpolate 192 Model slots */
    u32 scratch_cur = INTERP_POSE_SCRATCH_BASE;
    u32 scratch_end = INTERP_POSE_SCRATCH_BASE + INTERP_POSE_SCRATCH_SIZE;

    for (int i = 0; i < TOTAL_MODEL_SLOTS; i++) {
        const ModelSnap &ma = a.models[i];
        const ModelSnap &mb = b.models[i];
        u8 *dst = psx_ptr(ctx, mb.addr);
        memcpy(dst, mb.raw_slot, 0x84);

        if (mb.tag != 1 || mb.attr < 0) continue;
        if (ma.tag != 1 || ma.attr < 0 || ma.tmd_ptr != mb.tmd_ptr || ma.mode != mb.mode) continue;

        /* Skip lerp on large teleports */
        if (abs(mb.pos[0] - ma.pos[0]) > 400 ||
            abs(mb.pos[1] - ma.pos[1]) > 400 ||
            abs(mb.pos[2] - ma.pos[2]) > 400) {
            continue;
        }

        s16 px = lerp_s16(ma.pos[0], mb.pos[0], alpha);
        s16 py = lerp_s16(ma.pos[1], mb.pos[1], alpha);
        s16 pz = lerp_s16(ma.pos[2], mb.pos[2], alpha);
        mem_w16(ctx, mb.addr + 0x08, (u16)px);
        mem_w16(ctx, mb.addr + 0x0A, (u16)py);
        mem_w16(ctx, mb.addr + 0x0C, (u16)pz);

        mem_w16(ctx, mb.addr + 0x10, (u16)lerp_angle12(ma.rot[0], mb.rot[0], alpha));
        mem_w16(ctx, mb.addr + 0x12, (u16)lerp_angle12(ma.rot[1], mb.rot[1], alpha));
        mem_w16(ctx, mb.addr + 0x14, (u16)lerp_angle12(ma.rot[2], mb.rot[2], alpha));

        mem_w16(ctx, mb.addr + 0x18, (u16)lerp_s16(ma.scale[0], mb.scale[0], alpha));
        mem_w16(ctx, mb.addr + 0x1A, (u16)lerp_s16(ma.scale[1], mb.scale[1], alpha));
        mem_w16(ctx, mb.addr + 0x1C, (u16)lerp_s16(ma.scale[2], mb.scale[2], alpha));

        /* If flags & 1, the engine pre-built a world coord matrix at +0x34: interpolate its translation + clear bit 0 if Euler-based or interpolate matrix! */
        if (mb.flags & 1) {
            /* Interpolate 3x3 entries & translation words of MATRIX at +0x34 */
            const s16 *ra = (const s16 *)ma.coord_raw;
            const s16 *rb = (const s16 *)mb.coord_raw;
            s16 *rd = (s16 *)(dst + 0x34);
            for (int m = 0; m < 9; m++) {
                rd[m] = lerp_s16(ra[m], rb[m], alpha);
            }
            const s32 *ta = (const s32 *)(ma.coord_raw + 20);
            const s32 *tb = (const s32 *)(mb.coord_raw + 20);
            s32 *td = (s32 *)(dst + 0x34 + 20);
            for (int k = 0; k < 3; k++) {
                td[k] = lerp_s32(ta[k], tb[k], alpha);
            }
        }

        /* Interpolate skeletal limb poses (BOTH unpacked OBJ_80020248 and packed 12-bit OBJ598 / Musashi hero!) */
        if (ma.num_limbs == mb.num_limbs && mb.num_limbs > 0 && ma.packed_pose == mb.packed_pose && ma.hero_pose == mb.hero_pose) {
            if (!mb.packed_pose) {
                u32 need = (u32)mb.num_limbs * 12;
                if (scratch_cur + need <= scratch_end) {
                    for (int l = 0; l < mb.num_limbs; l++) {
                        u32 la = scratch_cur + l * 12;
                        mem_w16(ctx, la + 0,  (u16)lerp_s16(ma.limbs[l].pos[0], mb.limbs[l].pos[0], alpha));
                        mem_w16(ctx, la + 2,  (u16)lerp_s16(ma.limbs[l].pos[1], mb.limbs[l].pos[1], alpha));
                        mem_w16(ctx, la + 4,  (u16)lerp_s16(ma.limbs[l].pos[2], mb.limbs[l].pos[2], alpha));
                        mem_w16(ctx, la + 6,  (u16)lerp_angle12(ma.limbs[l].rot[0], mb.limbs[l].rot[0], alpha));
                        mem_w16(ctx, la + 8,  (u16)lerp_angle12(ma.limbs[l].rot[1], mb.limbs[l].rot[1], alpha));
                        mem_w16(ctx, la + 10, (u16)lerp_angle12(ma.limbs[l].rot[2], mb.limbs[l].rot[2], alpha));
                    }
                    mem_w32(ctx, mb.addr + 0x20, scratch_cur);
                    scratch_cur += need;
                }
            } else {
                u32 need = (u32)mb.num_limbs * 8;
                if (scratch_cur + need <= scratch_end) {
                    for (int l = 0; l < mb.num_limbs; l++) {
                        u32 la = scratch_cur + l * 8;
                        if (mb.hero_pose && l == 0) {
                            mem_w8(ctx, la + 0, (u8)(s8)lerp_s16(ma.limbs[l].rot[0], mb.limbs[l].rot[0], alpha));
                            mem_w8(ctx, la + 1, (u8)(s8)lerp_s16(ma.limbs[l].rot[1], mb.limbs[l].rot[1], alpha));
                            mem_w8(ctx, la + 2, (u8)(s8)lerp_s16(ma.limbs[l].rot[2], mb.limbs[l].rot[2], alpha));
                            mem_w16(ctx, la + 6, 0);
                        } else {
                            u16 r0 = (u16)lerp_angle12(ma.limbs[l].rot[0], mb.limbs[l].rot[0], alpha);
                            u16 r1 = (u16)lerp_angle12(ma.limbs[l].rot[1], mb.limbs[l].rot[1], alpha);
                            u16 r2 = (u16)lerp_angle12(ma.limbs[l].rot[2], mb.limbs[l].rot[2], alpha);
                            u8 b0 = (u8)(((r1 >> 8) & 0x0F) | (((r2 >> 8) & 0x0F) << 4));
                            mem_w8(ctx, la + 0, b0);
                            mem_w8(ctx, la + 1, (u8)(r1 & 0xFF));
                            mem_w8(ctx, la + 2, (u8)(r2 & 0xFF));
                            mem_w16(ctx, la + 6, r0 & 0xFFF);
                        }
                        mem_w8(ctx, la + 3, (u8)(s8)lerp_s16(ma.limbs[l].pos[0], mb.limbs[l].pos[0], alpha));
                        mem_w8(ctx, la + 4, (u8)(s8)lerp_s16(ma.limbs[l].pos[1], mb.limbs[l].pos[1], alpha));
                        mem_w8(ctx, la + 5, (u8)(s8)lerp_s16(ma.limbs[l].pos[2], mb.limbs[l].pos[2], alpha));
                    }
                    u32 hi_flag = mb.pose_ptr & 0x01000000u;
                    mem_w32(ctx, mb.addr + 0x20, scratch_cur | hi_flag);
                    scratch_cur += need;
                }
            }
        }
    }

    /* 3. Interpolate 256 Sprite slots */
    for (int i = 0; i < TOTAL_SPRITE_SLOTS; i++) {
        const SpriteSnap &sa = a.sprites[i];
        const SpriteSnap &sb = b.sprites[i];
        u8 *dst = psx_ptr(ctx, sb.addr);
        memcpy(dst, sb.raw_slot, 0x38);

        if (sb.tag != 2 || sb.attr < 0) continue;
        if (sa.tag != 2 || sa.attr < 0 || sa.data_ptr != sb.data_ptr || sa.mode != sb.mode) continue;
        if (abs(sb.pos[0] - sa.pos[0]) > 400 ||
            abs(sb.pos[1] - sa.pos[1]) > 400 ||
            abs(sb.pos[2] - sa.pos[2]) > 400) {
            continue;
        }
        mem_w16(ctx, sb.addr + 0x08, (u16)lerp_s16(sa.pos[0], sb.pos[0], alpha));
        mem_w16(ctx, sb.addr + 0x0A, (u16)lerp_s16(sa.pos[1], sb.pos[1], alpha));
        mem_w16(ctx, sb.addr + 0x0C, (u16)lerp_s16(sa.pos[2], sb.pos[2], alpha));
        mem_w16(ctx, sb.addr + 0x10, (u16)lerp_angle12(sa.rot[0], sb.rot[0], alpha));
        mem_w16(ctx, sb.addr + 0x12, (u16)lerp_angle12(sa.rot[1], sb.rot[1], alpha));
        mem_w16(ctx, sb.addr + 0x14, (u16)lerp_angle12(sa.rot[2], sb.rot[2], alpha));
        mem_w16(ctx, sb.addr + 0x18, (u16)lerp_s16(sa.scale[0], sb.scale[0], alpha));
        mem_w16(ctx, sb.addr + 0x1A, (u16)lerp_s16(sa.scale[1], sb.scale[1], alpha));
        mem_w16(ctx, sb.addr + 0x1C, (u16)lerp_s16(sa.scale[2], sb.scale[2], alpha));
    }
}

static void restore_scene_exact(CpuCtx *ctx, const FrameSnap &b) {
    if (b.cam.valid) {
        u32 rv_addr = b.cam.cam_ptr + 0x5C;
        for (int i = 0; i < 7; i++) {
            mem_w32(ctx, rv_addr + i * 4, (u32)b.cam.rview[i]);
        }
        ctx->r[4] = (u32)b.cam.proj;
        cpu_call(ctx, FN_GS_SET_PROJECTION);
        ctx->r[4] = rv_addr;
        cpu_call(ctx, FN_GS_SET_REFVIEW2L);
        memcpy(psx_ptr(ctx, ADDR_CAMERA_WS_MAT), b.cam.ws_mat, 32);
    }
    for (int i = 0; i < TOTAL_MODEL_SLOTS; i++) {
        memcpy(psx_ptr(ctx, b.models[i].addr), b.models[i].raw_slot, 0x84);
    }
    for (int i = 0; i < TOTAL_SPRITE_SLOTS; i++) {
        memcpy(psx_ptr(ctx, b.sprites[i].addr), b.sprites[i].raw_slot, 0x38);
    }
}

void interp_init(int target_fps) {
    s_target_fps = target_fps < 30 ? 30 : target_fps;
    s_perf_freq = SDL_GetPerformanceFrequency();
    s_last_sim_tick = SDL_GetPerformanceCounter();
    s_last_vsync_cb_tick = s_last_sim_tick;
    s_fps_window_start = s_last_sim_tick;
    s_fps_frame_count = 0;
    s_measured_fps = (double)s_target_fps;
    interp_reset_history();
}

void interp_set_target_fps(int target_fps) { s_target_fps = target_fps < 30 ? 30 : target_fps; }
int  interp_get_target_fps(void) { return s_target_fps; }
int  interp_is_replaying(void) { return s_replaying; }
double interp_get_measured_fps(void) { return s_measured_fps; }
double interp_get_sim_hz(void) { return s_measured_sim_hz; }

void interp_reset_history(void) {
    s_prev_snap.valid = false;
    s_curr_snap.valid = false;
    s_ot_cap.valid = false;
}

void interp_before_game_mode(CpuCtx *ctx) {
    u16 db = mem_r16(ctx, ADDR_DB_INDEX);
    s_ot_cap.valid = false;
    s_ot_cap.db_idx = db;
    s_ot_cap.prim_start = mem_r32(ctx, ADDR_PRIM_ALLOC_PTR);
    s_ot_cap.main_ot_org = mem_r32(ctx, ADDR_OT_TABLE + db * 20);
    s_ot_cap.front_ot_org = mem_r32(ctx, ADDR_FRONT_OT_ORG + db * 20);
}

void interp_after_game_mode(CpuCtx *ctx) {
    u32 vsync_mode = mem_r32(ctx, ADDR_VSYNC_MODE);
    u8 pause_flag  = mem_r8(ctx, ADDR_PAUSE_FLAG);
    u8 hide_flags  = mem_r8(ctx, ADDR_HIDE_FLAGS);

    if (vsync_mode != 2 || pause_flag != 0 || hide_flags == 1) {
        s_ot_cap.valid = false;
        return;
    }

    /* Capture direct-OT primitives emitted during GameModeDispatch (skybox, textboxes, overlay VFX) */
    u32 prim_end = mem_r32(ctx, ADDR_PRIM_ALLOC_PTR);
    if (prim_end >= s_ot_cap.prim_start && prim_end - s_ot_cap.prim_start <= 80000) {
        u32 len = prim_end - s_ot_cap.prim_start;
        s_ot_cap.prim_end = prim_end;
        s_ot_cap.prim_bytes.resize(len);
        if (len > 0) memcpy(s_ot_cap.prim_bytes.data(), psx_ptr(ctx, s_ot_cap.prim_start), len);

        s_ot_cap.main_ot_words.resize(0x1000);
        memcpy(s_ot_cap.main_ot_words.data(), psx_ptr(ctx, s_ot_cap.main_ot_org), 0x1000 * 4);
        memcpy(s_ot_cap.front_ot_words, psx_ptr(ctx, s_ot_cap.front_ot_org), 4 * 4);
        s_ot_cap.valid = true;
    }

    capture_scene(ctx, s_curr_snap);
}

static void record_presented_frame(void) {
    s_fps_frame_count++;
    Uint64 now = SDL_GetPerformanceCounter();
    double dt = (double)(now - s_fps_window_start) / (double)s_perf_freq;
    if (dt >= 0.5) {
        s_measured_fps = (double)s_fps_frame_count / dt;
        s_fps_frame_count = 0;
        s_fps_window_start = now;
    }
}

static void pace_until(CpuCtx *ctx, Uint64 target_tick) {
    while (!ctx->quit_requested) {
        Uint64 now = SDL_GetPerformanceCounter();
        /* Pump 60Hz VSyncCallback (audio sequencer) on schedule */
        double vdt = (double)(now - s_last_vsync_cb_tick) / (double)s_perf_freq;
        if (vdt >= (1.0 / 60.0)) {
            s_last_vsync_cb_tick += (Uint64)((double)s_perf_freq / 60.0);
            if (now - s_last_vsync_cb_tick > s_perf_freq / 10) s_last_vsync_cb_tick = now;
            psyq_fire_vsync_callback(ctx);
        }
        if (now >= target_tick) break;
        double rem_ms = (double)(target_tick - now) * 1000.0 / (double)s_perf_freq;
        if (rem_ms > 2.0) {
            SDL_Delay(1);
        }
    }
}

void interp_on_frame_submit(CpuCtx *ctx, u32 main_ot_end, u32 front_ot_end) {
    u32 vsync_mode = mem_r32(ctx, ADDR_VSYNC_MODE);
    u8 pause_flag  = mem_r8(ctx, ADDR_PAUSE_FLAG);

    /* Non-30Hz or non-interpolatable screens: present directly & pace to 60Hz (or 30Hz if mode==2) */
    if (vsync_mode != 2 || pause_flag != 0 || !s_ot_cap.valid || !s_prev_snap.valid || !s_curr_snap.valid || s_target_fps <= 30) {
        double sim_hz = (vsync_mode == 0) ? 60.0 : 30.0;
        s_measured_sim_hz = sim_hz;
        gpu_present_frame(sim_hz, s_measured_fps, 0);
        record_presented_frame();
        gpu_poll_events(ctx);

        Uint64 step_ticks = (Uint64)((double)s_perf_freq / sim_hz);
        s_last_sim_tick += step_ticks;
        Uint64 now = SDL_GetPerformanceCounter();
        if (now > s_last_sim_tick + step_ticks * 2) s_last_sim_tick = now;
        pace_until(ctx, s_last_sim_tick);

        if (s_curr_snap.valid) s_prev_snap = s_curr_snap;
        return;
    }

    /* Full 120+ FPS Decoupled 30Hz Simulation + Fractional Interpolation! */
    int subframes = s_target_fps / 30;
    if (subframes < 2) subframes = 2;
    if (subframes > 16) subframes = 16;

    s_measured_sim_hz = 30.0;
    double sub_sec = (1.0 / 30.0) / (double)subframes;
    Uint64 sub_ticks = (Uint64)((double)s_perf_freq * sub_sec);

    /* Backup CPU registers & temporary pose scratch RAM */
    u32 saved_regs[32];
    memcpy(saved_regs, ctx->r, sizeof(saved_regs));
    u32 saved_hi = ctx->hi, saved_lo = ctx->lo;
    memcpy(s_pose_scratch_backup, psx_ptr(ctx, INTERP_POSE_SCRATCH_BASE), INTERP_POSE_SCRATCH_SIZE);

    s_replaying = 1;
    u16 db = s_ot_cap.db_idx;
    u32 cat_z = mem_r32(ctx, ADDR_CAT_Z_OFFSET);

    /* Render sub-frames 1 .. (subframes - 1) at alpha = k / subframes, then final alpha = 1.0 */
    for (int k = 1; k <= subframes && !ctx->quit_requested; k++) {
        float alpha = (float)k / (float)subframes;

        if (k < subframes) {
            /* 1. Interpolate camera, 192 models (+ bones), 256 sprites */
            apply_interpolated_scene(ctx, s_prev_snap, s_curr_snap, alpha);

            /* 2. Restore direct-OT packets from GameModeDispatch */
            mem_w32(ctx, ADDR_PRIM_ALLOC_PTR, s_ot_cap.prim_end);
            if (!s_ot_cap.prim_bytes.empty()) {
                memcpy(psx_ptr(ctx, s_ot_cap.prim_start), s_ot_cap.prim_bytes.data(), s_ot_cap.prim_bytes.size());
            }
            memcpy(psx_ptr(ctx, s_ot_cap.main_ot_org), s_ot_cap.main_ot_words.data(), 0x1000 * 4);
            memcpy(psx_ptr(ctx, s_ot_cap.front_ot_org), s_ot_cap.front_ot_words, 4 * 4);

            /* 3. Re-run retained scene renderers natively (func_80015498 + func_8001C00C) */
            cpu_call(ctx, FN_RENDER_HUD);
            cpu_call(ctx, FN_RENDER_SCENE);

            /* 4. Link & submit OT to OpenGL */
            gpu_begin_frame_clear();
            ctx->r[4] = s_ot_cap.main_ot_org + 0x3FF0u;
            ctx->r[5] = s_ot_cap.main_ot_org + cat_z * 4u;
            cpu_call(ctx, FN_CAT_PRIM);
            gpu_draw_otag(ctx, main_ot_end);
            gpu_draw_otag(ctx, front_ot_end);
        } else {
            /* Final sub-frame (alpha = 1.0): restore exact tick-N state & draw tick-N cleanly */
            restore_scene_exact(ctx, s_curr_snap);
            mem_w32(ctx, ADDR_PRIM_ALLOC_PTR, s_ot_cap.prim_end);
            if (!s_ot_cap.prim_bytes.empty()) {
                memcpy(psx_ptr(ctx, s_ot_cap.prim_start), s_ot_cap.prim_bytes.data(), s_ot_cap.prim_bytes.size());
            }
            memcpy(psx_ptr(ctx, s_ot_cap.main_ot_org), s_ot_cap.main_ot_words.data(), 0x1000 * 4);
            memcpy(psx_ptr(ctx, s_ot_cap.front_ot_org), s_ot_cap.front_ot_words, 4 * 4);
            cpu_call(ctx, FN_RENDER_HUD);
            cpu_call(ctx, FN_RENDER_SCENE);
            gpu_begin_frame_clear();
            ctx->r[4] = s_ot_cap.main_ot_org + 0x3FF0u;
            ctx->r[5] = s_ot_cap.main_ot_org + cat_z * 4u;
            cpu_call(ctx, FN_CAT_PRIM);
            gpu_draw_otag(ctx, main_ot_end);
            gpu_draw_otag(ctx, front_ot_end);
        }

        gpu_present_frame(30.0, s_measured_fps, 1);
        record_presented_frame();
        gpu_poll_events(ctx);
        psyq_poll_pad_latch();

        s_last_sim_tick += sub_ticks;
        Uint64 now = SDL_GetPerformanceCounter();
        if (now > s_last_sim_tick + sub_ticks * 4) s_last_sim_tick = now;
        pace_until(ctx, s_last_sim_tick);
    }

    s_replaying = 0;
    /* Restore scratch RAM, exact tick-N scene, and CPU registers */
    memcpy(psx_ptr(ctx, INTERP_POSE_SCRATCH_BASE), s_pose_scratch_backup, INTERP_POSE_SCRATCH_SIZE);
    restore_scene_exact(ctx, s_curr_snap);
    memcpy(ctx->r, saved_regs, sizeof(saved_regs));
    ctx->hi = saved_hi;
    ctx->lo = saved_lo;
    (void)db;

    s_prev_snap = s_curr_snap;
}
