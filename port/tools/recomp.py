#!/usr/bin/env python3
"""
BFM-PC Static Recompiler: MIPS R3000A + GTE (COP2) -> Native C.

Reads config/splat.<alias>.yaml and the extracted retail binary from extracted/retail/,
discovers all functions and jump-table targets inside code subsegments, and emits
native C functions compatible with port/src/cpu.h.
"""

import argparse
import glob
import hashlib
import os
import re
import struct
import sys
from pathlib import Path
import yaml

REPO_ROOT = Path(__file__).resolve().parents[2]

# Hardware-facing PsyQ functions in SLUS_007.26 that are intercepted by native HLE
# (their addresses are STILL registered via psyq_hle.cpp, so we skip recompiling
# hardware-I/O-heavy PsyQ modules like libgpu/libcd/libpad/libspu/libmcrd/libapi
# when generating SLUS_007.26, OR we let psyq_hle override code_map entries at startup!).
# Note: Letting the recompiler emit all pure-CPU/GTE code (game code + libgte + libgs +
# pure libgpu prim builders + libc2) and overriding hardware-boundary symbols in code_map
# at runtime is cleanest and guarantees zero missing helper functions.

REG_NAMES = [f"r[{i}]" for i in range(32)]


def s16(v):
    return v - 0x10000 if (v & 0x8000) else v


def u32(v):
    return v & 0xFFFFFFFF


def parse_symbols_file(path):
    funcs = set()
    if not os.path.exists(path):
        return funcs
    with open(path, "r", encoding="utf-8", errors="ignore") as f:
        for line in f:
            if "=" in line and "// func" in line:
                try:
                    addr = int(line.split("=", 1)[1].split(";")[0].strip(), 16)
                    funcs.add(addr)
                except ValueError:
                    pass
    return funcs


def load_splat_config(alias):
    if alias == "SLUS_007.26":
        yml_path = REPO_ROOT / "config" / "splat.us.exe.yaml"
    else:
        yml_path = REPO_ROOT / "config" / f"splat.{alias}.yaml"
    with open(yml_path, "r", encoding="utf-8") as f:
        cfg = yaml.safe_load(f)

    opts = cfg["options"]
    target_path = REPO_ROOT / opts["target_path"]
    raw = target_path.read_bytes()

    code_ranges = []  # list of (vram_start, vram_end, file_start, file_end)
    vram_base = None
    file_base = 0
    total_size = len(raw)

    # Determine segment layout
    segs = cfg["segments"]
    for idx, seg in enumerate(segs):
        if isinstance(seg, dict) and seg.get("type") == "code":
            seg_start = seg["start"]
            seg_vram = seg["vram"]
            if vram_base is None:
                vram_base = seg_vram
                file_base = seg_start
            # Next segment's start (or EOF)
            if idx + 1 < len(segs):
                nxt = segs[idx + 1]
                seg_end = nxt[0] if isinstance(nxt, list) else nxt.get("start", total_size)
            else:
                seg_end = total_size

            subsegs = seg.get("subsegments", [])
            if not subsegs:
                code_ranges.append((seg_vram, seg_vram + (seg_end - seg_start), seg_start, seg_end))
            else:
                for si, ss in enumerate(subsegs):
                    if isinstance(ss, list):
                        ss_start = ss[0]
                        ss_type = ss[1]
                    elif isinstance(ss, dict):
                        ss_start = ss["start"]
                        ss_type = ss.get("type", "c")
                    else:
                        continue
                    if si + 1 < len(subsegs):
                        nss = subsegs[si + 1]
                        ss_end = nss[0] if isinstance(nss, list) else nss["start"]
                    else:
                        ss_end = seg_end
                    if ss_type in ("c", "asm", "hasm"):
                        vr0 = seg_vram + (ss_start - seg_start)
                        vr1 = seg_vram + (ss_end - seg_start)
                        code_ranges.append((vr0, vr1, ss_start, ss_end))

    # Merge contiguous code ranges
    merged = []
    for vr0, vr1, fs, fe in sorted(code_ranges):
        vr1 = vr0 + ((vr1 - vr0) & ~3)
        fe = fs + (vr1 - vr0)
        if vr1 <= vr0:
            continue
        if merged and merged[-1][1] == vr0 and merged[-1][3] == fs:
            p = merged[-1]
            merged[-1] = (p[0], vr1, p[2], fe)
        else:
            merged.append((vr0, vr1, fs, fe))

    # Collect known symbols
    known_funcs = set()
    for sp in opts.get("symbol_addrs_path", []):
        known_funcs |= parse_symbols_file(REPO_ROOT / sp)

    return {
        "alias": alias,
        "target_path": str(target_path.relative_to(REPO_ROOT)),
        "raw": raw,
        "vram_base": vram_base,
        "file_base": file_base,
        "code_ranges": merged,
        "known_funcs": known_funcs,
    }


def is_valid_mips_insn(w):
    op = (w >> 26) & 0x3F
    if op == 0:
        fn = w & 0x3F
        return fn in (0x00, 0x02, 0x03, 0x04, 0x06, 0x07, 0x08, 0x09,
                      0x0C, 0x0D, 0x10, 0x11, 0x12, 0x13, 0x18, 0x19,
                      0x1A, 0x1B, 0x20, 0x21, 0x22, 0x23, 0x24, 0x25,
                      0x26, 0x27, 0x2A, 0x2B)
    if op in (0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07,
              0x08, 0x09, 0x0A, 0x0B, 0x0C, 0x0D, 0x0E, 0x0F,
              0x10, 0x12,
              0x20, 0x21, 0x22, 0x23, 0x24, 0x25, 0x26,
              0x28, 0x29, 0x2A, 0x2B, 0x2E, 0x32, 0x3A):
        return True
    return False


def discover_functions(info):
    raw = info["raw"]
    code_ranges = info["code_ranges"]
    known_funcs = info["known_funcs"]

    def in_code(addr):
        if addr & 3:
            return False
        for vr0, vr1, _, _ in code_ranges:
            if vr0 <= addr < vr1:
                return True
        return False

    def read_word(addr):
        for vr0, vr1, fs, _ in code_ranges:
            if vr0 <= addr < vr1:
                return struct.unpack_from("<I", raw, fs + (addr - vr0))[0]
        return 0

    func_starts = set()
    # 1. Start of each code range
    for vr0, vr1, fs, fe in code_ranges:
        func_starts.add(vr0)

    # 2. Known symbols inside code ranges
    for a in known_funcs:
        if in_code(a):
            func_starts.add(a)

    # 3. All JAL targets inside code ranges
    for vr0, vr1, fs, fe in code_ranges:
        for off in range(0, fe - fs, 4):
            w, = struct.unpack_from("<I", raw, fs + off)
            op = (w >> 26) & 0x3F
            if op == 3:  # jal
                pc = vr0 + off
                tgt = (pc & 0xF0000000) | ((w & 0x03FFFFFF) << 2)
                if in_code(tgt):
                    func_starts.add(tgt)

    # 4. Function prologues (addiu $sp, $sp, -N) and post-(jr $ra + delay slot + nops)
    for vr0, vr1, fs, fe in code_ranges:
        n_words = (fe - fs) // 4
        i = 0
        while i < n_words:
            w, = struct.unpack_from("<I", raw, fs + i * 4)
            # jr $ra = 0x03E00008
            if w == 0x03E00008:
                # Next instruction is delay slot; after that skip 0x00000000 padding
                j = i + 2
                while j < n_words:
                    w2, = struct.unpack_from("<I", raw, fs + j * 4)
                    if w2 != 0:
                        break
                    j += 1
                if j < n_words:
                    cand = vr0 + j * 4
                    # Heuristic: check if not jumped over by an earlier local branch in current func
                    # We'll verify branch targets below and merge any split functions!
                    func_starts.add(cand)
                i = j
                continue
            i += 1

    # 5. Scan data/rodata for 32-bit pointers into code_ranges (callbacks / vtables / jump tables)
    # We collect ALL code pointers found in data/rodata; those that land on a function prologue
    # or right after jr $ra are added as func_starts; ALL of them are recorded as possible jump-table targets.
    data_code_ptrs = set()
    code_file_spans = [(fs, fe) for _, _, fs, fe in code_ranges]
    for off in range(info["file_base"], (len(raw) // 4) * 4, 4):
        # Skip inside code ranges
        inside = False
        for fs, fe in code_file_spans:
            if fs <= off < fe:
                inside = True
                break
        if inside:
            continue
        val, = struct.unpack_from("<I", raw, off)
        if in_code(val):
            data_code_ptrs.add(val)

    # Add data_code_ptrs that look like function starts (addiu $sp,-N or preceded by jr $ra / nop)
    for ptr in data_code_ptrs:
        w = read_word(ptr)
        op = (w >> 26) & 0x3F
        rs = (w >> 21) & 0x1F
        rt = (w >> 16) & 0x1F
        imm = s16(w & 0xFFFF)
        is_prologue = (op == 9 and rs == 29 and rt == 29 and imm < 0)
        prev_is_end = False
        if in_code(ptr - 4):
            pw = read_word(ptr - 4)
            if pw == 0:
                prev_is_end = True
            elif in_code(ptr - 8) and read_word(ptr - 8) == 0x03E00008:
                prev_is_end = True
        if is_prologue or prev_is_end:
            func_starts.add(ptr)

    # 6. Merge false splits caused by mid-function `jr $ra` (early returns!):
    # If any instruction in function A has a local branch (`beq`/`bne`/etc.) OR local `j`
    # that crosses into function B (adjacent), B is NOT a separate function — merge B into A!
    # Repeat to fixed point.
    sorted_starts = sorted(func_starts)
    changed = True
    while changed:
        changed = False
        to_remove = set()
        # Build intervals per code range
        for vr0, vr1, fs, fe in code_ranges:
            r_starts = [a for a in sorted_starts if vr0 <= a < vr1]
            for idx, fn_s in enumerate(r_starts):
                fn_e = r_starts[idx + 1] if idx + 1 < len(r_starts) else vr1
                for pc in range(fn_s, fn_e, 4):
                    w, = struct.unpack_from("<I", raw, fs + (pc - vr0))
                    op = (w >> 26) & 0x3F
                    # Conditional branches ALWAYS stay inside the same function!
                    if op in (1, 4, 5, 6, 7):
                        tgt = pc + 4 + (s16(w & 0xFFFF) << 2)
                        if vr0 <= tgt < vr1:
                            lo_b, hi_b = (fn_s, tgt) if tgt > pc else (tgt, fn_e - 4)
                            # Any split strictly inside (lo_b, hi_b] is a false split (early return)
                            for other in r_starts:
                                if other > lo_b and other <= hi_b and other != fn_s:
                                    # Don't merge across an explicit known symbol or JAL target unless branch crosses it
                                    to_remove.add(other)
        if to_remove:
            func_starts -= to_remove
            sorted_starts = sorted(func_starts)
            changed = True

    # Build final function list: (fn_start, fn_end, file_start, range_vram0)
    functions = []
    for vr0, vr1, fs, fe in code_ranges:
        r_starts = [a for a in sorted_starts if vr0 <= a < vr1]
        for idx, fn_s in enumerate(r_starts):
            fn_e = r_starts[idx + 1] if idx + 1 < len(r_starts) else vr1
            # Trim trailing 0x00000000 nops (except keep at least 1 word, and keep delay slot after branch/jump)
            trim_e = fn_e
            while trim_e - 8 >= fn_s:
                last_w, = struct.unpack_from("<I", raw, fs + (trim_e - 4 - vr0))
                prev_w, = struct.unpack_from("<I", raw, fs + (trim_e - 8 - vr0))
                prev_op = (prev_w >> 26) & 0x3F
                prev_is_ctrl = (prev_op in (1, 2, 3, 4, 5, 6, 7) or
                                (prev_op == 0 and (prev_w & 0x3F) in (8, 9)))
                if last_w == 0 and not prev_is_ctrl:
                    trim_e -= 4
                else:
                    break
            functions.append((fn_s, trim_e, fn_e, fs + (fn_s - vr0)))

    return functions, data_code_ptrs


def emit_insn(w, pc):
    """Return C statement(s) for a single non-branch/non-jump MIPS R3000A instruction."""
    if w == 0:
        return ""
    op = (w >> 26) & 0x3F
    rs = (w >> 21) & 0x1F
    rt = (w >> 16) & 0x1F
    rd = (w >> 11) & 0x1F
    sh = (w >> 6) & 0x1F
    fn = w & 0x3F
    imm_u = w & 0xFFFF
    imm_s = s16(imm_u)

    def setr(reg, expr):
        if reg == 0:
            return f"(void)({expr});"
        return f"ctx->r[{reg}] = (u32)({expr});"

    r = lambda idx: "0u" if idx == 0 else f"ctx->r[{idx}]"
    rs_s = lambda idx: "0" if idx == 0 else f"(s32)ctx->r[{idx}]"

    if op == 0:
        if fn == 0x00:  # sll
            return "" if rd == 0 else setr(rd, f"{r(rt)} << {sh}")
        if fn == 0x02:  # srl
            return "" if rd == 0 else setr(rd, f"{r(rt)} >> {sh}")
        if fn == 0x03:  # sra
            return "" if rd == 0 else setr(rd, f"(u32)({rs_s(rt)} >> {sh})")
        if fn == 0x04:  # sllv
            return "" if rd == 0 else setr(rd, f"{r(rt)} << ({r(rs)} & 31)")
        if fn == 0x06:  # srlv
            return "" if rd == 0 else setr(rd, f"{r(rt)} >> ({r(rs)} & 31)")
        if fn == 0x07:  # srav
            return "" if rd == 0 else setr(rd, f"(u32)({rs_s(rt)} >> ({r(rs)} & 31))")
        if fn == 0x0C:  # syscall
            return f"psx_syscall(ctx, 0x{pc:08X}u);"
        if fn == 0x0D:  # break
            return f"psx_break(ctx, 0x{pc:08X}u);"
        if fn == 0x10:  # mfhi
            return setr(rd, "ctx->hi")
        if fn == 0x11:  # mthi
            return f"ctx->hi = {r(rs)};"
        if fn == 0x12:  # mflo
            return setr(rd, "ctx->lo")
        if fn == 0x13:  # mtlo
            return f"ctx->lo = {r(rs)};"
        if fn == 0x18:  # mult
            return f"{{ s64 _m = (s64){rs_s(rs)} * (s64){rs_s(rt)}; ctx->lo = (u32)_m; ctx->hi = (u32)((u64)_m >> 32); }}"
        if fn == 0x19:  # multu
            return f"{{ u64 _m = (u64){r(rs)} * (u64){r(rt)}; ctx->lo = (u32)_m; ctx->hi = (u32)(_m >> 32); }}"
        if fn == 0x1A:  # div
            return f"psx_div(ctx, {rs_s(rs)}, {rs_s(rt)});"
        if fn == 0x1B:  # divu
            return f"psx_divu(ctx, {r(rs)}, {r(rt)});"
        if fn in (0x20, 0x21):  # add, addu
            return setr(rd, f"{r(rs)} + {r(rt)}")
        if fn in (0x22, 0x23):  # sub, subu
            return setr(rd, f"{r(rs)} - {r(rt)}")
        if fn == 0x24:  # and
            return setr(rd, f"{r(rs)} & {r(rt)}")
        if fn == 0x25:  # or
            return setr(rd, f"{r(rs)} | {r(rt)}")
        if fn == 0x26:  # xor
            return setr(rd, f"{r(rs)} ^ {r(rt)}")
        if fn == 0x27:  # nor
            return setr(rd, f"~({r(rs)} | {r(rt)})")
        if fn == 0x2A:  # slt
            return setr(rd, f"({rs_s(rs)} < {rs_s(rt)}) ? 1u : 0u")
        if fn == 0x2B:  # sltu
            return setr(rd, f"({r(rs)} < {r(rt)}) ? 1u : 0u")
        return f"/* unknown R-op 0x{w:08X} @ 0x{pc:08X} */"

    if op in (0x08, 0x09):  # addi, addiu
        return setr(rt, f"{r(rs)} + (u32)({imm_s})")
    if op == 0x0A:  # slti
        return setr(rt, f"({rs_s(rs)} < {imm_s}) ? 1u : 0u")
    if op == 0x0B:  # sltiu
        return setr(rt, f"({r(rs)} < (u32)({imm_s})) ? 1u : 0u")
    if op == 0x0C:  # andi
        return setr(rt, f"{r(rs)} & 0x{imm_u:X}u")
    if op == 0x0D:  # ori
        return setr(rt, f"{r(rs)} | 0x{imm_u:X}u")
    if op == 0x0E:  # xori
        return setr(rt, f"{r(rs)} ^ 0x{imm_u:X}u")
    if op == 0x0F:  # lui
        return setr(rt, f"0x{imm_u << 16:08X}u")
    if op == 0x10:  # COP0
        if rs == 0:
            return setr(rt, f"psx_mfc0(ctx, {rd})")
        if rs == 4:
            return f"psx_mtc0(ctx, {rd}, {r(rt)});"
        return "/* cop0 */"
    if op == 0x12:  # COP2 (GTE)
        if rs & 0x10:
            return f"gte_exec(&ctx->gte, 0x{w:08X}u);"
        if rs == 0:
            return setr(rt, f"gte_mfc2(&ctx->gte, {rd})")
        if rs == 2:
            return setr(rt, f"gte_cfc2(&ctx->gte, {rd})")
        if rs == 4:
            return f"gte_mtc2(&ctx->gte, {rd}, {r(rt)});"
        if rs == 6:
            return f"gte_ctc2(&ctx->gte, {rd}, {r(rt)});"
        return f"/* unknown cop2 0x{w:08X} */"
    if op == 0x20:  # lb
        return setr(rt, f"(u32)(s32)(s8)mem_r8(ctx, {r(rs)} + (u32)({imm_s}))")
    if op == 0x21:  # lh
        return setr(rt, f"(u32)(s32)(s16)mem_r16(ctx, {r(rs)} + (u32)({imm_s}))")
    if op == 0x22:  # lwl
        return setr(rt, f"mem_lwl(ctx, {r(rs)} + (u32)({imm_s}), {r(rt)})")
    if op == 0x23:  # lw
        return setr(rt, f"mem_r32(ctx, {r(rs)} + (u32)({imm_s}))")
    if op == 0x24:  # lbu
        return setr(rt, f"(u32)mem_r8(ctx, {r(rs)} + (u32)({imm_s}))")
    if op == 0x25:  # lhu
        return setr(rt, f"(u32)mem_r16(ctx, {r(rs)} + (u32)({imm_s}))")
    if op == 0x26:  # lwr
        return setr(rt, f"mem_lwr(ctx, {r(rs)} + (u32)({imm_s}), {r(rt)})")
    if op == 0x28:  # sb
        return f"mem_w8(ctx, {r(rs)} + (u32)({imm_s}), (u8){r(rt)});"
    if op == 0x29:  # sh
        return f"mem_w16(ctx, {r(rs)} + (u32)({imm_s}), (u16){r(rt)});"
    if op == 0x2A:  # swl
        return f"mem_swl(ctx, {r(rs)} + (u32)({imm_s}), {r(rt)});"
    if op == 0x2B:  # sw
        return f"mem_w32(ctx, {r(rs)} + (u32)({imm_s}), {r(rt)});"
    if op == 0x2E:  # swr
        return f"mem_swr(ctx, {r(rs)} + (u32)({imm_s}), {r(rt)});"
    if op == 0x32:  # lwc2
        return f"gte_mtc2(&ctx->gte, {rt}, mem_r32(ctx, {r(rs)} + (u32)({imm_s})));"
    if op == 0x3A:  # swc2
        return f"mem_w32(ctx, {r(rs)} + (u32)({imm_s}), gte_mfc2(&ctx->gte, {rt}));"
    return f"/* unknown op 0x{w:08X} @ 0x{pc:08X} */"


def recompile_function(prefix, fn_start, fn_end, next_addr, raw, fs, all_fn_starts, data_code_ptrs):
    n_words = (fn_end - fn_start) // 4
    words = [struct.unpack_from("<I", raw, fs + i * 4)[0] for i in range(n_words)]

    # Pass 1: collect all local labels needed inside [fn_start, fn_end)
    labels = set()
    has_jr_non_ra = False
    for i, w in enumerate(words):
        pc = fn_start + i * 4
        op = (w >> 26) & 0x3F
        if op in (1, 4, 5, 6, 7):  # conditional branch
            tgt = pc + 4 + (s16(w & 0xFFFF) << 2)
            if fn_start <= tgt < fn_end:
                labels.add(tgt)
        elif op == 2:  # j
            tgt = (pc & 0xF0000000) | ((w & 0x03FFFFFF) << 2)
            if fn_start <= tgt < fn_end:
                labels.add(tgt)
        elif op == 0 and (w & 0x3F) == 8:  # jr
            rs = (w >> 21) & 0x1F
            if rs != 31:
                has_jr_non_ra = True

    # If the function has a non-$ra `jr` (switch jump table!), add all data_code_ptrs in (fn_start, fn_end)
    jtbl_targets = []
    if has_jr_non_ra:
        for ptr in sorted(data_code_ptrs):
            if fn_start <= ptr < fn_end:
                labels.add(ptr)
                jtbl_targets.append(ptr)

    # Pass 2: emit C
    lines = []
    lines.append(f"static void {prefix}_{fn_start:08X}(CpuCtx *ctx) {{")
    # Check if any instruction needs label L_fn_start
    i = 0
    while i < n_words:
        pc = fn_start + i * 4
        w = words[i]
        if pc in labels:
            lines.append(f"L_{pc:08X}:;")

        op = (w >> 26) & 0x3F
        rs = (w >> 21) & 0x1F
        rt = (w >> 16) & 0x1F
        rd = (w >> 11) & 0x1F
        fn = w & 0x3F
        imm_s = s16(w & 0xFFFF)

        r = lambda idx: "0u" if idx == 0 else f"ctx->r[{idx}]"
        rs_s = lambda idx: "0" if idx == 0 else f"(s32)ctx->r[{idx}]"

        # Helper to grab delay slot safely
        has_delay = (i + 1 < n_words)
        delay_pc = pc + 4
        delay_w = words[i + 1] if has_delay else 0
        delay_c = emit_insn(delay_w, delay_pc) if has_delay else ""
        # Check if delay slot itself is a branch target (rare, e.g. branch to delay slot);
        # if NOT a label, we consume i+1 together with i! If it IS a label, we still execute
        # delay_c inline on the control-flow path AND emit the label for fall-through/target.
        delay_is_label = has_delay and (delay_pc in labels)

        # Control flow instructions
        if op in (1, 4, 5, 6, 7):  # conditional branches
            tgt = pc + 4 + (imm_s << 2)
            link = False
            if op == 1:
                if rt == 0x00:
                    cond = f"{rs_s(rs)} < 0"
                elif rt == 0x01:
                    cond = f"{rs_s(rs)} >= 0"
                elif rt == 0x10:
                    cond = f"{rs_s(rs)} < 0"
                    link = True
                elif rt == 0x11:
                    cond = f"{rs_s(rs)} >= 0"
                    link = True
                else:
                    cond = "0"
            elif op == 4:
                cond = f"{r(rs)} == {r(rt)}"
            elif op == 5:
                cond = f"{r(rs)} != {r(rt)}"
            elif op == 6:
                cond = f"{rs_s(rs)} <= 0"
            elif op == 7:
                cond = f"{rs_s(rs)} > 0"

            lines.append(f"  {{ int _t = ({cond});")
            if link:
                lines.append(f"    ctx->r[31] = 0x{pc + 8:08X}u;")
            if delay_c:
                lines.append(f"    {delay_c}")
            if fn_start <= tgt < fn_end:
                lines.append(f"    if (_t) goto L_{tgt:08X}; }}")
            else:
                lines.append(f"    if (_t) {{ cpu_call(ctx, 0x{tgt:08X}u); return; }} }}")
            i += 1 if delay_is_label else 2
            continue

        if op == 2:  # j
            tgt = (pc & 0xF0000000) | ((w & 0x03FFFFFF) << 2)
            if delay_c:
                lines.append(f"  {delay_c}")
            if fn_start <= tgt < fn_end:
                lines.append(f"  goto L_{tgt:08X};")
            else:
                lines.append(f"  cpu_call(ctx, 0x{tgt:08X}u); return;")
            i += 1 if delay_is_label else 2
            continue

        if op == 3:  # jal
            tgt = (pc & 0xF0000000) | ((w & 0x03FFFFFF) << 2)
            lines.append(f"  ctx->r[31] = 0x{pc + 8:08X}u;")
            if delay_c:
                lines.append(f"  {delay_c}")
            lines.append(f"  cpu_call(ctx, 0x{tgt:08X}u);")
            i += 1 if delay_is_label else 2
            continue

        if op == 0 and fn == 8:  # jr
            lines.append(f"  {{ u32 _tgt = {r(rs)};")
            if delay_c:
                lines.append(f"    {delay_c}")
            if rs == 31:
                lines.append("    (void)_tgt; return; }")
            else:
                if jtbl_targets:
                    lines.append("    switch (_tgt) {")
                    for jt in jtbl_targets:
                        lines.append(f"      case 0x{jt:08X}u: goto L_{jt:08X};")
                    lines.append("      default: cpu_call(ctx, _tgt); return;")
                    lines.append("    } }")
                else:
                    lines.append("    cpu_call(ctx, _tgt); return; }")
            i += 1 if delay_is_label else 2
            continue

        if op == 0 and fn == 9:  # jalr
            lines.append(f"  {{ u32 _tgt = {r(rs)};")
            if rd != 0:
                lines.append(f"    ctx->r[{rd}] = 0x{pc + 8:08X}u;")
            if delay_c:
                lines.append(f"    {delay_c}")
            lines.append("    cpu_call(ctx, _tgt); }")
            i += 1 if delay_is_label else 2
            continue

        # Normal instruction
        stmt = emit_insn(w, pc)
        if stmt:
            lines.append(f"  {stmt}")
        i += 1

    # Fallthrough guard: if execution can reach the end of this function without returning/jumping,
    # chain into the next function address!
    ends_uncond = False
    if n_words >= 2:
        w2 = words[-2]
        op2 = (w2 >> 26) & 0x3F
        if op2 == 2 or (op2 == 0 and (w2 & 0x3F) == 8):
            ends_uncond = True
    if n_words >= 1:
        w1 = words[-1]
        if ((w1 >> 26) & 0x3F) == 0 and (w1 & 0x3F) == 0x0D:
            ends_uncond = True
    if not ends_uncond and next_addr in all_fn_starts:
        lines.append(f"  cpu_call(ctx, 0x{next_addr:08X}u);")

    lines.append("}")
    return "\n".join(lines)


def fnv1a64(data):
    h = 0xCBF29CE484222325
    for b in data:
        h ^= b
        h = (h * 0x100000001B3) & 0xFFFFFFFFFFFFFFFF
    return h


def recompile_binary(alias, out_dir, as_plugin=False):
    info = load_splat_config(alias)
    functions, data_code_ptrs = discover_functions(info)
    safe_name = re.sub(r"[^A-Za-z0-9_]", "_", alias)
    prefix = f"fn_{safe_name}"
    raw = info["raw"]
    code_start = info["code_ranges"][0][0]
    code_end = info["code_ranges"][-1][1]
    # Fingerprint: FNV-1a 64-bit of the last 512 bytes of the code region (where every overlay's unique code lives)
    last_vr0, last_vr1, last_fs, last_fe = info["code_ranges"][-1]
    fp_len = min(last_fe - last_fs, 512)
    fp_addr = last_vr1 - fp_len
    fp_bytes = raw[last_fe - fp_len:last_fe]
    fp_hash = fnv1a64(fp_bytes)

    all_fn_starts = {f[0] for f in functions}

    out_c = Path(out_dir) / f"{safe_name}.c"
    out_c.parent.mkdir(parents=True, exist_ok=True)

    parts = []
    parts.append('#include "cpu.h"')
    parts.append(f"/* Auto-generated from {info['target_path']} ({len(functions)} functions, "
                 f"vram 0x{info['vram_base']:08X}, code 0x{code_start:08X}..0x{code_end:08X}) */\n")

    for fn_s, fn_e, next_a, fs in functions:
        parts.append(recompile_function(prefix, fn_s, fn_e, next_a, raw, fs, all_fn_starts, data_code_ptrs))

    parts.append(f"\nstatic const PsxFnEntry s_{safe_name}_entries[] = {{")
    for fn_s, _, _, _ in functions:
        parts.append(f"  {{ 0x{fn_s:08X}u, {prefix}_{fn_s:08X} }},")
    parts.append("};")

    export_attr = '__attribute__((visibility("default"))) ' if as_plugin else ""
    parts.append(f"""
{export_attr}const PsxOverlayDesc psx_mod_{safe_name} = {{
    "{alias}",
    0x{info['vram_base']:08X}u,
    0x{code_start:08X}u,
    0x{code_end:08X}u,
    0x{fp_addr:08X}u,
    0x{fp_hash:016X}ULL,
    {fp_len}u,
    s_{safe_name}_entries,
    {len(functions)}u,
}};
""")
    if as_plugin:
        parts.append(f"""
{export_attr}const PsxOverlayDesc *psx_get_overlay_desc(void) {{
    return &psx_mod_{safe_name};
}}
""")

    out_c.write_text("\n".join(parts), encoding="utf-8")
    return {
        "alias": alias,
        "safe_name": safe_name,
        "c_file": str(out_c),
        "vram_base": info["vram_base"],
        "code_start": code_start,
        "code_end": code_end,
        "fp_addr": fp_addr,
        "fp_hash": fp_hash,
        "fp_len": fp_len,
        "n_funcs": len(functions),
    }


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("aliases", nargs="*", help="Binary aliases (e.g. SLUS_007.26 resident md_MAIN_001)")
    ap.add_argument("--all", action="store_true", help="Recompile all 218 binaries")
    ap.add_argument("--out", default=str(REPO_ROOT / "port" / "generated"))
    ap.add_argument("--plugins", action="store_true", help="Emit plugin entrypoint for overlays")
    args = ap.parse_args()

    aliases = list(args.aliases)
    if args.all:
        aliases = ["SLUS_007.26", "resident"]
        for p in sorted(glob.glob(str(REPO_ROOT / "config" / "splat.*.yaml"))):
            base = os.path.basename(p)[len("splat."):-len(".yaml")]
            if base in ("us.exe", "resident", "us.overlay.template"):
                continue
            aliases.append(base)

    results = []
    for a in aliases:
        is_plug = args.plugins and (a != "SLUS_007.26")
        r = recompile_binary(a, args.out, as_plugin=is_plug)
        results.append(r)
        print(f"Recompiled {a:18s}: {r['n_funcs']:5d} funcs  vram=0x{r['vram_base']:08X}  fp=0x{r['fp_hash']:016X}")

    # Emit registry header for statically linked modules + plugin manifest
    reg_h = Path(args.out) / "mod_registry.h"
    lines = ["#pragma once", '#include "cpu.h"', ""]
    if not args.plugins:
        for r in results:
            lines.append(f"extern const PsxOverlayDesc psx_mod_{r['safe_name']};")
        lines.append("\nstatic const PsxOverlayDesc *const g_static_modules[] = {")
        for r in results:
            lines.append(f"    &psx_mod_{r['safe_name']},")
        lines.append("};")
        lines.append(f"static const size_t g_static_module_count = {len(results)};")
    else:
        lines.append("extern const PsxOverlayDesc psx_mod_SLUS_007_26;")
        lines.append("\ntypedef struct { const char *alias; const char *so_name; u32 vram_base; u32 fp_addr; u64 fp_hash; u32 fp_len; } PsxPluginMeta;")
        lines.append("static const PsxPluginMeta g_plugin_metas[] = {")
        for r in results:
            if r["alias"] == "SLUS_007.26":
                continue
            lines.append(f'    {{ "{r["alias"]}", "ov_{r["safe_name"]}.so", 0x{r["vram_base"]:08X}u, 0x{r["fp_addr"]:08X}u, 0x{r["fp_hash"]:016X}ULL, {r["fp_len"]}u }},')
        lines.append("};")
        lines.append(f"static const size_t g_plugin_meta_count = {max(0, len(results)-1)};")
    reg_h.write_text("\n".join(lines) + "\n", encoding="utf-8")


if __name__ == "__main__":
    main()
