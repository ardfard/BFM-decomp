#pragma once
#include "cpu.h"

#ifdef __cplusplus
extern "C" {
#endif

void interp_init(int target_fps);
void interp_set_target_fps(int target_fps);
int  interp_get_target_fps(void);

/* Called by PsyQ HLE hooks around GameModeDispatch and frame submission */
void interp_before_game_mode(CpuCtx *ctx);
void interp_after_game_mode(CpuCtx *ctx);
void interp_on_frame_submit(CpuCtx *ctx, u32 main_ot_end, u32 front_ot_end);
void interp_reset_history(void);
int  interp_is_replaying(void);

/* Telemetry */
double interp_get_measured_fps(void);
double interp_get_sim_hz(void);

#ifdef __cplusplus
}
#endif
