#pragma once
#include "cpu.h"

#ifdef __cplusplus
extern "C" {
#endif

void psyq_hle_init(CpuCtx *ctx, const char *data_dir, const char *save_dir);
void psyq_hle_shutdown(void);
void psyq_bios_call(CpuCtx *ctx, u32 vector);

u16  psyq_io_r16(CpuCtx *ctx, u32 addr);
u32  psyq_io_r32(CpuCtx *ctx, u32 addr);
void psyq_io_w16(CpuCtx *ctx, u32 addr, u16 val);
void psyq_io_w32(CpuCtx *ctx, u32 addr, u32 val);

void psyq_fire_vsync_callback(CpuCtx *ctx);
void psyq_poll_pad_latch(void);

/* Optional scripted test inputs / headless screenshot triggers */
void psyq_set_auto_test(int max_frames, const char *screenshot_path);

#ifdef __cplusplus
}
#endif
