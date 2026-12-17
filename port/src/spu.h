#pragma once
#include "cpu.h"

#ifdef __cplusplus
extern "C" {
#endif

void spu_init(void);
void spu_shutdown(void);
void spu_set_transfer_addr(u32 addr);
u32  spu_write(const u8 *src, u32 size);
void spu_set_key(int on_off, u32 voice_bits);
void spu_set_voice_vol(int v, s16 vl, s16 vr);
void spu_set_voice_pitch(int v, u16 pitch);
void spu_set_voice_start_addr(int v, u32 addr);
void spu_set_voice_loop_addr(int v, u32 addr);
void spu_set_voice_adsr(int v, u16 adsr1, u16 adsr2);
void spu_set_master_vol(s16 vl, s16 vr);
u8   spu_get_voice_status(int v);

/* Hardware register I/O for 0x1F801C00..0x1F801FFF */
u16  spu_io_r16(u32 addr);
void spu_io_w16(u32 addr, u16 val);

#ifdef __cplusplus
}
#endif
