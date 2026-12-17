#pragma once
#include "cpu.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct PsxRect {
    s16 x, y, w, h;
} PsxRect;

typedef struct PsxDrawEnv {
    PsxRect clip;
    s16 ofs[2];
    PsxRect tw;
    u16 tpage;
    u8 dtd;
    u8 dfe;
    u8 isbg;
    u8 r0, g0, b0;
} PsxDrawEnv;

typedef struct PsxDispEnv {
    PsxRect disp;
    PsxRect screen;
    u8 isinter;
    u8 isrgb24;
    u8 pad0, pad1;
} PsxDispEnv;

int  gpu_init(int scale, int target_fps, int headless);
void gpu_shutdown(void);
void gpu_reset(int mode);
void gpu_set_disp_mask(int mask);
void gpu_put_draw_env(const PsxDrawEnv *env);
void gpu_put_disp_env(const PsxDispEnv *env);
void gpu_clear_image(const PsxRect *rect, u8 r, u8 g, u8 b);
void gpu_load_image(const PsxRect *rect, const u16 *src);
void gpu_store_image(const PsxRect *rect, u16 *dst);
void gpu_move_image(const PsxRect *src, int dst_x, int dst_y);
void gpu_draw_otag(CpuCtx *ctx, u32 ot_addr);
void gpu_draw_prim(CpuCtx *ctx, u32 prim_addr);
void gpu_present_frame(double sim_hz, double render_fps, int interp_active);
void gpu_poll_events(CpuCtx *ctx);
int  gpu_save_screenshot(const char *path);

/* Accessors for interpolation / diagnostics */
u16 *gpu_get_vram(void);
const PsxDispEnv *gpu_get_disp_env(void);
const PsxDrawEnv *gpu_get_draw_env(void);
void gpu_begin_frame_clear(void);

#ifdef __cplusplus
}
#endif
