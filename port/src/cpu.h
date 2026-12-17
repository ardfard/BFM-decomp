#pragma once
#include <stdint.h>
#include <stddef.h>
#include "gte.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef uint8_t  u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;
typedef int8_t   s8;
typedef int16_t  s16;
typedef int32_t  s32;
typedef int64_t  s64;

#define PSX_RAM_SIZE     (2 * 1024 * 1024)
#define PSX_RAM_MASK     (PSX_RAM_SIZE - 1)
#define PSX_SCRATCH_SIZE 1024

typedef struct CpuCtx {
    u32 r[32];
    u32 hi;
    u32 lo;
    GteState gte;
    u8 *ram;
    u8 *scratch;
    int quit_requested;
} CpuCtx;

typedef void (*PsxFn)(CpuCtx *ctx);

typedef struct PsxFnEntry {
    u32 addr;
    PsxFn fn;
} PsxFnEntry;

typedef struct PsxOverlayDesc {
    const char *alias;
    u32 vram_base;
    u32 code_start;
    u32 code_end;
    u32 fp_addr;
    u64 fp_hash;
    u32 fp_len;
    const PsxFnEntry *entries;
    u32 entry_count;
} PsxOverlayDesc;

/* Hardware I/O fallback (SPU / timers / GPU / DMA) */
u32  psx_io_r8(CpuCtx *ctx, u32 addr);
u32  psx_io_r16(CpuCtx *ctx, u32 addr);
u32  psx_io_r32(CpuCtx *ctx, u32 addr);
void psx_io_w8(CpuCtx *ctx, u32 addr, u8 val);
void psx_io_w16(CpuCtx *ctx, u32 addr, u16 val);
void psx_io_w32(CpuCtx *ctx, u32 addr, u32 val);

static inline u8 *psx_ptr(CpuCtx *ctx, u32 addr) {
    u32 phys = addr & 0x1FFFFFFFu;
    if (phys < PSX_RAM_SIZE) {
        return ctx->ram + phys;
    }
    if ((phys & 0xFFFFFC00u) == 0x1F800000u) {
        return ctx->scratch + (phys & 0x3FFu);
    }
    return NULL;
}

static inline u8 mem_r8(CpuCtx *ctx, u32 addr) {
    u32 phys = addr & 0x1FFFFFFFu;
    if (phys < PSX_RAM_SIZE) return ctx->ram[phys];
    if ((phys & 0xFFFFFC00u) == 0x1F800000u) return ctx->scratch[phys & 0x3FFu];
    return (u8)psx_io_r8(ctx, phys);
}

static inline u16 mem_r16(CpuCtx *ctx, u32 addr) {
    u32 phys = addr & 0x1FFFFFFFu;
    if (phys < PSX_RAM_SIZE - 1) {
        u16 v;
        __builtin_memcpy(&v, ctx->ram + phys, 2);
        return v;
    }
    if ((phys & 0xFFFFFC00u) == 0x1F800000u) {
        u16 v;
        __builtin_memcpy(&v, ctx->scratch + (phys & 0x3FFu), 2);
        return v;
    }
    return (u16)psx_io_r16(ctx, phys);
}

static inline u32 mem_r32(CpuCtx *ctx, u32 addr) {
    u32 phys = addr & 0x1FFFFFFFu;
    if (phys < PSX_RAM_SIZE - 3) {
        u32 v;
        __builtin_memcpy(&v, ctx->ram + phys, 4);
        return v;
    }
    if ((phys & 0xFFFFFC00u) == 0x1F800000u) {
        u32 v;
        __builtin_memcpy(&v, ctx->scratch + (phys & 0x3FFu), 4);
        return v;
    }
    return psx_io_r32(ctx, phys);
}

static inline void mem_w8(CpuCtx *ctx, u32 addr, u8 val) {
    u32 phys = addr & 0x1FFFFFFFu;
    if (phys < PSX_RAM_SIZE) { ctx->ram[phys] = val; return; }
    if ((phys & 0xFFFFFC00u) == 0x1F800000u) { ctx->scratch[phys & 0x3FFu] = val; return; }
    psx_io_w8(ctx, phys, val);
}

static inline void mem_w16(CpuCtx *ctx, u32 addr, u16 val) {
    u32 phys = addr & 0x1FFFFFFFu;
    if (phys < PSX_RAM_SIZE - 1) {
        __builtin_memcpy(ctx->ram + phys, &val, 2);
        return;
    }
    if ((phys & 0xFFFFFC00u) == 0x1F800000u) {
        __builtin_memcpy(ctx->scratch + (phys & 0x3FFu), &val, 2);
        return;
    }
    psx_io_w16(ctx, phys, val);
}

static inline void mem_w32(CpuCtx *ctx, u32 addr, u32 val) {
    u32 phys = addr & 0x1FFFFFFFu;
    if (phys < PSX_RAM_SIZE - 3) {
        __builtin_memcpy(ctx->ram + phys, &val, 4);
        return;
    }
    if ((phys & 0xFFFFFC00u) == 0x1F800000u) {
        __builtin_memcpy(ctx->scratch + (phys & 0x3FFu), &val, 4);
        return;
    }
    psx_io_w32(ctx, phys, val);
}

static inline u32 mem_lwl(CpuCtx *ctx, u32 addr, u32 cur) {
    u32 aligned = addr & ~3u;
    u32 w = mem_r32(ctx, aligned);
    switch (addr & 3u) {
    case 0: return (cur & 0x00FFFFFFu) | (w << 24);
    case 1: return (cur & 0x0000FFFFu) | (w << 16);
    case 2: return (cur & 0x000000FFu) | (w << 8);
    default: return w;
    }
}

static inline u32 mem_lwr(CpuCtx *ctx, u32 addr, u32 cur) {
    u32 aligned = addr & ~3u;
    u32 w = mem_r32(ctx, aligned);
    switch (addr & 3u) {
    case 0: return w;
    case 1: return (cur & 0xFF000000u) | (w >> 8);
    case 2: return (cur & 0xFFFF0000u) | (w >> 16);
    default: return (cur & 0xFFFFFF00u) | (w >> 24);
    }
}

static inline void mem_swl(CpuCtx *ctx, u32 addr, u32 val) {
    u32 aligned = addr & ~3u;
    u32 w = mem_r32(ctx, aligned);
    switch (addr & 3u) {
    case 0: w = (w & 0xFFFFFF00u) | (val >> 24); break;
    case 1: w = (w & 0xFFFF0000u) | (val >> 16); break;
    case 2: w = (w & 0xFF000000u) | (val >> 8);  break;
    default: w = val; break;
    }
    mem_w32(ctx, aligned, w);
}

static inline void mem_swr(CpuCtx *ctx, u32 addr, u32 val) {
    u32 aligned = addr & ~3u;
    u32 w = mem_r32(ctx, aligned);
    switch (addr & 3u) {
    case 0: w = val; break;
    case 1: w = (w & 0x000000FFu) | (val << 8);  break;
    case 2: w = (w & 0x0000FFFFu) | (val << 16); break;
    default: w = (w & 0x00FFFFFFu) | (val << 24); break;
    }
    mem_w32(ctx, aligned, w);
}

static inline void psx_div(CpuCtx *ctx, s32 n, s32 d) {
    if (d == 0) {
        ctx->lo = (n < 0) ? 1u : 0xFFFFFFFFu;
        ctx->hi = (u32)n;
    } else if (n == (s32)0x80000000u && d == -1) {
        ctx->lo = 0x80000000u;
        ctx->hi = 0;
    } else {
        ctx->lo = (u32)(n / d);
        ctx->hi = (u32)(n % d);
    }
}

static inline void psx_divu(CpuCtx *ctx, u32 n, u32 d) {
    if (d == 0) {
        ctx->lo = 0xFFFFFFFFu;
        ctx->hi = n;
    } else {
        ctx->lo = n / d;
        ctx->hi = n % d;
    }
}

u32  psx_mfc0(CpuCtx *ctx, int reg);
void psx_mtc0(CpuCtx *ctx, int reg, u32 val);
void psx_syscall(CpuCtx *ctx, u32 pc);
void psx_break(CpuCtx *ctx, u32 pc);

/* Dispatch & Overlay management */
extern PsxFn g_code_map[PSX_RAM_SIZE / 4];

void cpu_init(CpuCtx *ctx);
void cpu_shutdown(CpuCtx *ctx);
void cpu_register_module(const PsxOverlayDesc *desc);
void cpu_register_known_overlay(const PsxOverlayDesc *desc);
void cpu_register_hle(u32 addr, PsxFn fn);
void cpu_set_plugin_dir(const char *dir);
void cpu_add_plugin_meta(const char *alias, const char *so_name, u32 vram_base, u32 fp_addr, u64 fp_hash, u32 fp_len);
void cpu_invalidate_range(u32 addr, u32 len);
void cpu_bind_loaded_overlays(CpuCtx *ctx, u32 dest_addr, u32 len);
void cpu_call_slow(CpuCtx *ctx, u32 target);

static inline void cpu_call(CpuCtx *ctx, u32 target) {
    u32 phys = target & 0x1FFFFFFFu;
    if (phys < PSX_RAM_SIZE && (phys & 3u) == 0) {
        PsxFn fn = g_code_map[phys >> 2];
        if (fn) {
            fn(ctx);
            return;
        }
    }
    cpu_call_slow(ctx, target);
}

/* Built-in MIPS R3000A interpreter fallback (executes from target until returning to caller's $ra) */
void cpu_interpret(CpuCtx *ctx, u32 start_pc);

/* Clean exit jump back to main() when quit_requested is set */
void cpu_request_exit(CpuCtx *ctx);
void cpu_enter(CpuCtx *ctx, u32 start_pc);

#ifdef __cplusplus
}
#endif
