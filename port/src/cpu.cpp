#include "cpu.h"
#include "psyq_hle.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <dlfcn.h>
#include <vector>
#include <string>
#include <unordered_map>
#include <setjmp.h>

static jmp_buf s_exit_jmp;
static int s_exit_jmp_armed = 0;

void cpu_request_exit(CpuCtx *ctx) {
    ctx->quit_requested = 1;
    if (s_exit_jmp_armed) {
        longjmp(s_exit_jmp, 1);
    }
}

void cpu_enter(CpuCtx *ctx, u32 start_pc) {
    s_exit_jmp_armed = 1;
    if (setjmp(s_exit_jmp) == 0) {
        cpu_call(ctx, start_pc);
    }
    s_exit_jmp_armed = 0;
}

PsxFn g_code_map[PSX_RAM_SIZE / 4] = {nullptr};
static uint8_t s_hle_pinned[PSX_RAM_SIZE / 4] = {0};

struct PluginSlot {
    std::string alias;
    std::string so_name;
    u32 vram_base;
    u32 fp_addr;
    u64 fp_hash;
    u32 fp_len;
    const PsxOverlayDesc *loaded_desc = nullptr;
    void *dl_handle = nullptr;
};

static std::vector<const PsxOverlayDesc *> s_known_overlays;
static std::vector<PluginSlot> s_plugins;
static std::unordered_map<u32, u64> s_bound_overlay_hash;
static std::string s_plugin_dir;
static u32 s_cop0_sr = 0x10900000u;

static u64 fnv1a64_mem(const u8 *data, u32 len) {
    u64 h = 0xCBF29CE484222325ULL;
    for (u32 i = 0; i < len; i++) {
        h ^= data[i];
        h *= 0x100000001B3ULL;
    }
    return h;
}

void cpu_init(CpuCtx *ctx) {
    memset(ctx, 0, sizeof(*ctx));
    ctx->ram = (u8 *)calloc(1, PSX_RAM_SIZE);
    ctx->scratch = (u8 *)calloc(1, PSX_SCRATCH_SIZE);
    gte_reset(&ctx->gte);
    memset(g_code_map, 0, sizeof(g_code_map));
    memset(s_hle_pinned, 0, sizeof(s_hle_pinned));
}

void cpu_shutdown(CpuCtx *ctx) {
    free(ctx->ram);
    free(ctx->scratch);
    ctx->ram = nullptr;
    ctx->scratch = nullptr;
}

void cpu_register_module(const PsxOverlayDesc *desc) {
    if (!desc) return;
    for (u32 i = 0; i < desc->entry_count; i++) {
        u32 phys = desc->entries[i].addr & 0x1FFFFFFFu;
        if (phys < PSX_RAM_SIZE && !s_hle_pinned[phys >> 2]) {
            g_code_map[phys >> 2] = desc->entries[i].fn;
        }
    }
}

void cpu_register_known_overlay(const PsxOverlayDesc *desc) {
    if (desc) s_known_overlays.push_back(desc);
}

void cpu_register_hle(u32 addr, PsxFn fn) {
    u32 phys = addr & 0x1FFFFFFFu;
    if (phys < PSX_RAM_SIZE) {
        g_code_map[phys >> 2] = fn;
        s_hle_pinned[phys >> 2] = 1;
    }
}

void cpu_set_plugin_dir(const char *dir) {
    s_plugin_dir = dir ? dir : "";
}

void cpu_add_plugin_meta(const char *alias, const char *so_name, u32 vram_base, u32 fp_addr, u64 fp_hash, u32 fp_len) {
    PluginSlot ps;
    ps.alias = alias;
    ps.so_name = so_name;
    ps.vram_base = vram_base;
    ps.fp_addr = fp_addr;
    ps.fp_hash = fp_hash;
    ps.fp_len = fp_len;
    s_plugins.push_back(std::move(ps));
}

void cpu_invalidate_range(u32 addr, u32 len) {
    u32 start = addr & 0x1FFFFFFFu;
    if (start >= PSX_RAM_SIZE) return;
    u32 end = start + len;
    if (end > PSX_RAM_SIZE) end = PSX_RAM_SIZE;
    for (u32 a = start & ~3u; a < end; a += 4) {
        if (!s_hle_pinned[a >> 2]) {
            g_code_map[a >> 2] = nullptr;
        }
    }
    for (auto it = s_bound_overlay_hash.begin(); it != s_bound_overlay_hash.end(); ) {
        u32 bp = it->first & 0x1FFFFFFFu;
        if (bp >= start && bp < end) it = s_bound_overlay_hash.erase(it);
        else ++it;
    }
}

static bool try_bind_overlay_at(CpuCtx *ctx, u32 hint_addr) {
    u32 hint_phys = hint_addr & 0x1FFFFFFFu;
    // Check statically registered overlays first
    for (const PsxOverlayDesc *d : s_known_overlays) {
        u32 fp_phys = d->fp_addr & 0x1FFFFFFFu;
        if (fp_phys + d->fp_len > PSX_RAM_SIZE) continue;
        if (hint_phys != 0) {
            u32 base_phys = d->vram_base & 0x1FFFFFFFu;
            u32 end_phys = d->code_end & 0x1FFFFFFFu;
            if (hint_phys < base_phys || hint_phys >= end_phys) continue;
        }
        if (fnv1a64_mem(ctx->ram + fp_phys, d->fp_len) == d->fp_hash) {
            auto it = s_bound_overlay_hash.find(d->vram_base);
            if (it != s_bound_overlay_hash.end() && it->second == d->fp_hash) {
                return false; /* Already bound — avoid infinite re-bind */
            }
            cpu_invalidate_range(d->code_start, d->code_end - d->code_start);
            cpu_register_module(d);
            s_bound_overlay_hash[d->vram_base] = d->fp_hash;
            fprintf(stderr, "[OV] Bound static overlay %s (0x%08X..0x%08X, %u funcs)\n",
                    d->alias, d->code_start, d->code_end, d->entry_count);
            return true;
        }
    }
    // Check dynamic .so plugins
    for (PluginSlot &p : s_plugins) {
        u32 fp_phys = p.fp_addr & 0x1FFFFFFFu;
        if (fp_phys + p.fp_len > PSX_RAM_SIZE) continue;
        if (hint_phys != 0 && (hint_phys < (p.vram_base & 0x1FFFFFFFu) || hint_phys >= fp_phys + p.fp_len))
            continue;
        if (fnv1a64_mem(ctx->ram + fp_phys, p.fp_len) == p.fp_hash) {
            if (!p.loaded_desc && !s_plugin_dir.empty()) {
                std::string full = s_plugin_dir + "/" + p.so_name;
                p.dl_handle = dlopen(full.c_str(), RTLD_NOW);
                if (p.dl_handle) {
                    using GetDescFn = const PsxOverlayDesc *(*)();
                    auto fn = (GetDescFn)dlsym(p.dl_handle, "psx_get_overlay_desc");
                    if (fn) p.loaded_desc = fn();
                }
            }
            if (p.loaded_desc) {
                cpu_invalidate_range(p.loaded_desc->code_start,
                                     p.loaded_desc->code_end - p.loaded_desc->code_start);
                cpu_register_module(p.loaded_desc);
                fprintf(stderr, "[OV] Loaded plugin %s (%u funcs)\n",
                        p.alias.c_str(), p.loaded_desc->entry_count);
                return true;
            }
        }
    }
    return false;
}

void cpu_bind_loaded_overlays(CpuCtx *ctx, u32 dest_addr, u32 len) {
    cpu_invalidate_range(dest_addr, len);
    try_bind_overlay_at(ctx, dest_addr);
}

u32 psx_mfc0(CpuCtx *ctx, int reg) {
    (void)ctx;
    if (reg == 12) return s_cop0_sr;
    return 0;
}

void psx_mtc0(CpuCtx *ctx, int reg, u32 val) {
    (void)ctx;
    if (reg == 12) s_cop0_sr = val;
}

void psx_syscall(CpuCtx *ctx, u32 pc) {
    (void)pc;
    u32 fn = ctx->r[4];
    if (fn == 1) { /* EnterCriticalSection */
        ctx->r[2] = 1;
    } else if (fn == 2) { /* ExitCriticalSection */
        ctx->r[2] = 1;
    }
}

void psx_break(CpuCtx *ctx, u32 pc) {
    fprintf(stderr, "[CPU] BREAK at 0x%08X\n", pc);
    ctx->quit_requested = 1;
}

u32 psx_io_r8(CpuCtx *ctx, u32 addr)  { (void)ctx; (void)addr; return 0; }
u32 psx_io_r16(CpuCtx *ctx, u32 addr) { return psyq_io_r16(ctx, addr); }
u32 psx_io_r32(CpuCtx *ctx, u32 addr) { return psyq_io_r32(ctx, addr); }
void psx_io_w8(CpuCtx *ctx, u32 addr, u8 val)   { (void)ctx; (void)addr; (void)val; }
void psx_io_w16(CpuCtx *ctx, u32 addr, u16 val) { psyq_io_w16(ctx, addr, val); }
void psx_io_w32(CpuCtx *ctx, u32 addr, u32 val) { psyq_io_w32(ctx, addr, val); }

void cpu_call_slow(CpuCtx *ctx, u32 target) {
    if (ctx->quit_requested) return;
    u32 phys = target & 0x1FFFFFFFu;

    // PS1 BIOS vectors (A0 / B0 / C0)
    if (phys == 0xA0 || phys == 0xB0 || phys == 0xC0) {
        psyq_bios_call(ctx, phys);
        return;
    }

    if (phys >= PSX_RAM_SIZE || (phys & 3u) != 0) {
        fprintf(stderr, "[CPU] Invalid call target 0x%08X (ra=0x%08X)\n", target, ctx->r[31]);
        return;
    }

    // Try lazy overlay binding in case code was copied via memcpy/LZSS without explicit hook
    if (phys >= 0x000C7000u && try_bind_overlay_at(ctx, target)) {
        PsxFn fn = g_code_map[phys >> 2];
        if (fn) {
            fn(ctx);
            return;
        }
    }

    // Fallback: execute MIPS R3000A instructions directly from RAM!
    cpu_interpret(ctx, target);
}

/* Fast, exact MIPS R3000A fallback interpreter for uncompiled overlays / mid-function jumps */
static void exec_one_nonbranch(CpuCtx *ctx, u32 pc, u32 w) {
    if (w == 0) return;
    u32 op = (w >> 26) & 0x3Fu;
    u32 rs = (w >> 21) & 0x1Fu;
    u32 rt = (w >> 16) & 0x1Fu;
    u32 rd = (w >> 11) & 0x1Fu;
    u32 sh = (w >> 6)  & 0x1Fu;
    u32 fn = w & 0x3Fu;
    u32 imm_u = w & 0xFFFFu;
    s32 imm_s = (s16)imm_u;
    u32 *r = ctx->r;

    switch (op) {
    case 0x00:
        switch (fn) {
        case 0x00: if (rd) r[rd] = r[rt] << sh; break;
        case 0x02: if (rd) r[rd] = r[rt] >> sh; break;
        case 0x03: if (rd) r[rd] = (u32)((s32)r[rt] >> sh); break;
        case 0x04: if (rd) r[rd] = r[rt] << (r[rs] & 31); break;
        case 0x06: if (rd) r[rd] = r[rt] >> (r[rs] & 31); break;
        case 0x07: if (rd) r[rd] = (u32)((s32)r[rt] >> (r[rs] & 31)); break;
        case 0x0C: psx_syscall(ctx, pc); break;
        case 0x0D: psx_break(ctx, pc); break;
        case 0x10: if (rd) r[rd] = ctx->hi; break;
        case 0x11: ctx->hi = r[rs]; break;
        case 0x12: if (rd) r[rd] = ctx->lo; break;
        case 0x13: ctx->lo = r[rs]; break;
        case 0x18: { s64 m = (s64)(s32)r[rs] * (s64)(s32)r[rt]; ctx->lo = (u32)m; ctx->hi = (u32)((u64)m >> 32); break; }
        case 0x19: { u64 m = (u64)r[rs] * (u64)r[rt]; ctx->lo = (u32)m; ctx->hi = (u32)(m >> 32); break; }
        case 0x1A: psx_div(ctx, (s32)r[rs], (s32)r[rt]); break;
        case 0x1B: psx_divu(ctx, r[rs], r[rt]); break;
        case 0x20: case 0x21: if (rd) r[rd] = r[rs] + r[rt]; break;
        case 0x22: case 0x23: if (rd) r[rd] = r[rs] - r[rt]; break;
        case 0x24: if (rd) r[rd] = r[rs] & r[rt]; break;
        case 0x25: if (rd) r[rd] = r[rs] | r[rt]; break;
        case 0x26: if (rd) r[rd] = r[rs] ^ r[rt]; break;
        case 0x27: if (rd) r[rd] = ~(r[rs] | r[rt]); break;
        case 0x2A: if (rd) r[rd] = ((s32)r[rs] < (s32)r[rt]) ? 1u : 0u; break;
        case 0x2B: if (rd) r[rd] = (r[rs] < r[rt]) ? 1u : 0u; break;
        }
        break;
    case 0x08: case 0x09: if (rt) r[rt] = r[rs] + (u32)imm_s; break;
    case 0x0A: if (rt) r[rt] = ((s32)r[rs] < imm_s) ? 1u : 0u; break;
    case 0x0B: if (rt) r[rt] = (r[rs] < (u32)imm_s) ? 1u : 0u; break;
    case 0x0C: if (rt) r[rt] = r[rs] & imm_u; break;
    case 0x0D: if (rt) r[rt] = r[rs] | imm_u; break;
    case 0x0E: if (rt) r[rt] = r[rs] ^ imm_u; break;
    case 0x0F: if (rt) r[rt] = imm_u << 16; break;
    case 0x10:
        if (rs == 0 && rt) r[rt] = psx_mfc0(ctx, rd);
        else if (rs == 4)  psx_mtc0(ctx, rd, r[rt]);
        break;
    case 0x12:
        if (rs & 0x10)      gte_exec(&ctx->gte, w);
        else if (rs == 0) { if (rt) r[rt] = gte_mfc2(&ctx->gte, rd); }
        else if (rs == 2) { if (rt) r[rt] = gte_cfc2(&ctx->gte, rd); }
        else if (rs == 4)   gte_mtc2(&ctx->gte, rd, r[rt]);
        else if (rs == 6)   gte_ctc2(&ctx->gte, rd, r[rt]);
        break;
    case 0x20: if (rt) r[rt] = (u32)(s32)(s8)mem_r8(ctx, r[rs] + (u32)imm_s); break;
    case 0x21: if (rt) r[rt] = (u32)(s32)(s16)mem_r16(ctx, r[rs] + (u32)imm_s); break;
    case 0x22: if (rt) r[rt] = mem_lwl(ctx, r[rs] + (u32)imm_s, r[rt]); break;
    case 0x23: if (rt) r[rt] = mem_r32(ctx, r[rs] + (u32)imm_s); break;
    case 0x24: if (rt) r[rt] = (u32)mem_r8(ctx, r[rs] + (u32)imm_s); break;
    case 0x25: if (rt) r[rt] = (u32)mem_r16(ctx, r[rs] + (u32)imm_s); break;
    case 0x26: if (rt) r[rt] = mem_lwr(ctx, r[rs] + (u32)imm_s, r[rt]); break;
    case 0x28: mem_w8(ctx, r[rs] + (u32)imm_s, (u8)r[rt]); break;
    case 0x29: mem_w16(ctx, r[rs] + (u32)imm_s, (u16)r[rt]); break;
    case 0x2A: mem_swl(ctx, r[rs] + (u32)imm_s, r[rt]); break;
    case 0x2B: mem_w32(ctx, r[rs] + (u32)imm_s, r[rt]); break;
    case 0x2E: mem_swr(ctx, r[rs] + (u32)imm_s, r[rt]); break;
    case 0x32: gte_mtc2(&ctx->gte, rt, mem_r32(ctx, r[rs] + (u32)imm_s)); break;
    case 0x3A: mem_w32(ctx, r[rs] + (u32)imm_s, gte_mfc2(&ctx->gte, rt)); break;
    }
    r[0] = 0;
}

void cpu_interpret(CpuCtx *ctx, u32 start_pc) {
    u32 exit_ra = ctx->r[31];
    u32 pc = start_pc;

    while (!ctx->quit_requested) {
        if (pc == exit_ra) return;
        u32 phys = pc & 0x1FFFFFFFu;
        if (phys >= PSX_RAM_SIZE) return;
        u32 w = mem_r32(ctx, pc);
        u32 op = (w >> 26) & 0x3Fu;
        u32 rs = (w >> 21) & 0x1Fu;
        u32 rt = (w >> 16) & 0x1Fu;
        u32 rd = (w >> 11) & 0x1Fu;
        u32 fn = w & 0x3Fu;
        s32 imm_s = (s16)(w & 0xFFFFu);

        if (op == 0 && (fn == 8 || fn == 9)) { // jr / jalr
            u32 tgt = ctx->r[rs];
            u32 d = mem_r32(ctx, pc + 4);
            if (fn == 9 && rd != 0) ctx->r[rd] = pc + 8;
            exec_one_nonbranch(ctx, pc + 4, d);
            if (fn == 8) {
                if (tgt == exit_ra) return;
                u32 tp = tgt & 0x1FFFFFFFu;
                if (tp < PSX_RAM_SIZE && g_code_map[tp >> 2]) {
                    g_code_map[tp >> 2](ctx);
                    return;
                }
                pc = tgt;
            } else {
                cpu_call(ctx, tgt);
                pc += 8;
            }
            continue;
        }
        if (op == 2) { // j
            u32 tgt = (pc & 0xF0000000u) | ((w & 0x03FFFFFFu) << 2);
            u32 d = mem_r32(ctx, pc + 4);
            exec_one_nonbranch(ctx, pc + 4, d);
            if (tgt == exit_ra) return;
            u32 tp = tgt & 0x1FFFFFFFu;
            if (tp < PSX_RAM_SIZE && g_code_map[tp >> 2]) {
                g_code_map[tp >> 2](ctx);
                return;
            }
            pc = tgt;
            continue;
        }
        if (op == 3) { // jal
            u32 tgt = (pc & 0xF0000000u) | ((w & 0x03FFFFFFu) << 2);
            u32 d = mem_r32(ctx, pc + 4);
            ctx->r[31] = pc + 8;
            exec_one_nonbranch(ctx, pc + 4, d);
            cpu_call(ctx, tgt);
            pc += 8;
            continue;
        }
        if (op == 1 || (op >= 4 && op <= 7)) { // conditional branch
            bool taken = false;
            bool link = false;
            if (op == 1) {
                if (rt == 0x00) taken = (s32)ctx->r[rs] < 0;
                else if (rt == 0x01) taken = (s32)ctx->r[rs] >= 0;
                else if (rt == 0x10) { taken = (s32)ctx->r[rs] < 0; link = true; }
                else if (rt == 0x11) { taken = (s32)ctx->r[rs] >= 0; link = true; }
            } else if (op == 4) taken = (ctx->r[rs] == ctx->r[rt]);
            else if (op == 5)   taken = (ctx->r[rs] != ctx->r[rt]);
            else if (op == 6)   taken = ((s32)ctx->r[rs] <= 0);
            else if (op == 7)   taken = ((s32)ctx->r[rs] > 0);
            u32 d = mem_r32(ctx, pc + 4);
            if (link) ctx->r[31] = pc + 8;
            exec_one_nonbranch(ctx, pc + 4, d);
            pc = taken ? (pc + 4 + ((u32)imm_s << 2)) : (pc + 8);
            continue;
        }

        exec_one_nonbranch(ctx, pc, w);
        pc += 4;
    }
}
