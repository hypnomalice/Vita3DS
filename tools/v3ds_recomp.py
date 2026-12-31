#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""
Vita3DS Static ARMv6K + VFPv2 -> C++ Recompiler (v3ds_recomp.py)

Reads a decrypted Nintendo 3DS .cci (or .cxi), decompresses ExeFS .code (BLZ),
discovers functions and ARMCC switch tables, and emits chunked C++ translation
units + an O(1) indirect call dispatch table for Vita3DS.
"""

import argparse
import os
import struct
import sys
from collections import Counter, deque


def blz_decompress(data: bytes) -> bytes:
    if len(data) < 8:
        return data
    extra_size = struct.unpack_from("<I", data, len(data) - 4)[0]
    header_info = struct.unpack_from("<I", data, len(data) - 8)[0]
    comp_size = header_info & 0x00FFFFFF
    hdr_len = (header_info >> 24) & 0xFF
    out_len = len(data) + extra_size
    out = bytearray(out_len)
    out[:len(data)] = data
    in_pos = len(data) - hdr_len
    out_pos = out_len
    stop_pos = len(data) - comp_size
    while in_pos > stop_pos:
        in_pos -= 1
        flags = data[in_pos]
        for _ in range(8):
            if in_pos <= stop_pos:
                break
            if flags & 0x80:
                in_pos -= 2
                d1, d2 = data[in_pos], data[in_pos + 1]
                length = ((d2 >> 4) & 0xF) + 3
                disp = (((d2 & 0xF) << 8) | d1) + 3
                for _ in range(length):
                    out_pos -= 1
                    out[out_pos] = out[out_pos + disp]
            else:
                in_pos -= 1
                out_pos -= 1
                out[out_pos] = data[in_pos]
            flags <<= 1
    return bytes(out)


def load_cci(path: str):
    with open(path, "rb") as f:
        hdr = f.read(0x200)
        if hdr[0x100:0x104] == b"NCSD":
            p0_off = struct.unpack_from("<I", hdr, 0x120)[0] * 0x200
        elif hdr[0x100:0x104] == b"NCCH":
            p0_off = 0
        else:
            raise ValueError(f"Not a valid NCSD/NCCH file: {path}")

        f.seek(p0_off)
        ncch = f.read(0x200)
        exefs_off = struct.unpack_from("<I", ncch, 0x1A0)[0] * 0x200
        f.seek(p0_off + 0x200)
        exhdr = f.read(0x400)
        app_title = exhdr[0:8].rstrip(b"\x00").decode("ascii", "replace")
        compress_code = bool(exhdr[0x0D] & 1)
        text_addr, text_pages, text_size = struct.unpack_from("<III", exhdr, 0x10)
        stack_size = struct.unpack_from("<I", exhdr, 0x1C)[0]
        ro_addr, ro_pages, ro_size = struct.unpack_from("<III", exhdr, 0x20)
        data_addr, data_pages, data_size = struct.unpack_from("<III", exhdr, 0x30)
        bss_size = struct.unpack_from("<I", exhdr, 0x3C)[0]

        f.seek(p0_off + exefs_off)
        exefs_hdr = f.read(0x200)
        code_off = code_sz = None
        for i in range(10):
            name = exefs_hdr[i * 16 : i * 16 + 8].rstrip(b"\x00").decode("ascii", "replace")
            eo, es = struct.unpack_from("<II", exefs_hdr, i * 16 + 8)
            if name == ".code":
                code_off, code_sz = eo, es
                break
        if code_off is None:
            raise ValueError(".code not found in ExeFS")

        f.seek(p0_off + exefs_off + 0x200 + code_off)
        raw_code = f.read(code_sz)
        code = blz_decompress(raw_code) if compress_code else raw_code

    return {
        "title": app_title,
        "code": code,
        "text_addr": text_addr, "text_pages": text_pages, "text_size": text_size,
        "ro_addr": ro_addr,     "ro_pages": ro_pages,     "ro_size": ro_size,
        "data_addr": data_addr, "data_pages": data_pages, "data_size": data_size,
        "bss_size": bss_size,   "stack_size": stack_size,
    }


def load_3dsx(path: str, base_va: int = 0x00100000):
    with open(path, "rb") as f:
        b = f.read()
    if len(b) < 32 or b[0:4] != b"3DSX":
        raise ValueError(f"Not a valid 3DSX file: {path}")
    hdr_sz, reloc_hdr_sz = struct.unpack_from("<HH", b, 4)
    code_sz, ro_sz, data_bss_sz, bss_sz = struct.unpack_from("<IIII", b, 16)
    data_sz = data_bss_sz - bss_sz
    seg_off = hdr_sz + 3 * reloc_hdr_sz
    reloc_abs = []
    reloc_rel = []
    for s in range(3):
        ra, rr = struct.unpack_from("<II", b, hdr_sz + s * reloc_hdr_sz)
        reloc_abs.append(ra)
        reloc_rel.append(rr)

    def align_pg(v):
        return (v + 0xFFF) & ~0xFFF

    code_al = max(0x1000, align_pg(code_sz))
    ro_al = align_pg(ro_sz)
    data_al = align_pg(data_sz)
    code_va = base_va
    ro_va = code_va + code_al
    data_va = ro_va + ro_al

    packed = bytearray(code_al + ro_al + data_al)
    packed[0:code_sz] = b[seg_off : seg_off + code_sz]
    packed[code_al : code_al + ro_sz] = b[seg_off + code_sz : seg_off + code_sz + ro_sz]
    packed[code_al + ro_al : code_al + ro_al + data_sz] = b[
        seg_off + code_sz + ro_sz : seg_off + code_sz + ro_sz + data_sz
    ]

    def resolve_off(raw_off):
        if raw_off < code_al:
            return code_va + raw_off
        raw_off -= code_al
        if raw_off < ro_al:
            return ro_va + raw_off
        raw_off -= ro_al
        return data_va + raw_off

    rel_pos = seg_off + code_sz + ro_sz + data_sz
    seg_bases = [code_va, ro_va, data_va]
    seg_offs = [0, code_al, code_al + ro_al]
    for s in range(3):
        for kind in range(2):
            cnt = reloc_abs[s] if kind == 0 else reloc_rel[s]
            pos_words = 0
            for _ in range(cnt):
                skip, patch = struct.unpack_from("<HH", b, rel_pos)
                rel_pos += 4
                pos_words += skip
                for _ in range(patch):
                    bo = pos_words * 4
                    raw = struct.unpack_from("<I", packed, seg_offs[s] + bo)[0]
                    sub = raw >> 28
                    addr = resolve_off(raw & 0x0FFFFFFF)
                    if kind == 0:
                        val = addr
                    else:
                        val = (addr - (seg_bases[s] + bo)) & 0xFFFFFFFF
                        if sub == 1:
                            val &= 0x7FFFFFFF
                    struct.pack_into("<I", packed, seg_offs[s] + bo, val)
                    pos_words += 1

    return {
        "title": os.path.splitext(os.path.basename(path))[0][:8],
        "code": bytes(packed),
        "text_addr": code_va, "text_pages": code_al >> 12, "text_size": code_sz,
        "ro_addr": ro_va,     "ro_pages": ro_al >> 12,     "ro_size": ro_sz,
        "data_addr": data_va, "data_pages": data_al >> 12, "data_size": data_sz,
        "bss_size": bss_sz,   "stack_size": 0x10000,
    }


def load_raw_arm(path: str, base_va: int = 0x00100000):
    with open(path, "rb") as f:
        raw = f.read()
    code_al = max(0x1000, (len(raw) + 0xFFF) & ~0xFFF)
    packed = bytearray(code_al)
    packed[:len(raw)] = raw
    return {
        "title": os.path.splitext(os.path.basename(path))[0][:8],
        "code": bytes(packed),
        "text_addr": base_va, "text_pages": code_al >> 12, "text_size": len(raw),
        "ro_addr": base_va + code_al, "ro_pages": 0, "ro_size": 0,
        "data_addr": base_va + code_al, "data_pages": 0, "data_size": 0,
        "bss_size": 0, "stack_size": 0x10000,
    }


def load_image(path: str, raw_arm: bool = False):
    if raw_arm:
        return load_raw_arm(path)
    with open(path, "rb") as f:
        magic4 = f.read(4)
    if magic4 == b"3DSX":
        return load_3dsx(path)
    return load_cci(path)


def ror32(v, n):
    n &= 31
    return ((v >> n) | ((v << (32 - n)) & 0xFFFFFFFF)) if n else v


def is_valid_arm_prologue(w: int) -> bool:
    # STMFD sp!, {..., lr} (cond=AL, 0xE92D4xxx or 0xE92D5xxx)
    if (w & 0xFFFF4000) == 0xE92D4000:
        return True
    # STR lr, [sp, #-4]! (0xE52DE004)
    if w == 0xE52DE004:
        return True
    return False


def is_uncond_term_word(w: int) -> bool:
    if (w >> 28) != 0xE:
        return False
    if (w & 0x0F000000) == 0x0A000000: return True  # B
    if (w & 0x0FFFFFF0) == 0x012FFF10: return True  # BX
    if (w & 0x0E108000) == 0x08108000: return True  # LDM {..., pc}
    if (w & 0x0C50F000) == 0x0410F000: return True  # LDR pc, [...]
    if (w & 0x0C00F000) == 0x0000F000 and ((w >> 21) & 0xF) not in (8, 9, 10, 11): return True
    return False


def discover_functions(img):
    text_addr = img["text_addr"]
    text_size = img["text_size"]
    text_end = text_addr + text_size
    code = img["code"]
    text = code[:text_size]
    ro_off = img["text_pages"] * 0x1000
    rodata = code[ro_off : ro_off + img["ro_size"]]
    da_off = (img["text_pages"] + img["ro_pages"]) * 0x1000
    data = code[da_off : da_off + img["data_size"]]

    def rd32(va):
        return struct.unpack_from("<I", text, va - text_addr)[0]

    # Collect literal pool addresses first so we never mistake data for code
    # Strict LDR Rd, [pc, #+/-imm12] (P=1, W=0, I=0, B=0, L=1, Rn=15, Rd!=15) and VLDR [pc, #+/-imm8*4]
    lit_addrs = set()
    for off in range(0, text_size - 3, 4):
        va = text_addr + off
        w = struct.unpack_from("<I", text, off)[0]
        cond = (w >> 28) & 0xF
        if cond == 0xF:
            continue
        if (w & 0x0F7F0000) == 0x051F0000 and ((w >> 12) & 0xF) != 15:
            imm12 = w & 0xFFF
            lit = (va + 8 + imm12) if (w & 0x00800000) else (va + 8 - imm12)
            if text_addr <= lit < text_end and (lit & 3) == 0:
                if not is_valid_arm_prologue(rd32(lit)):
                    lit_addrs.add(lit)
        elif (w & 0x0F3F0E00) == 0x0D1F0A00:
            imm8 = (w & 0xFF) << 2
            lit = (va + 8 + imm8) if (w & 0x00800000) else (va + 8 - imm8)
            if text_addr <= lit < text_end and (lit & 3) == 0:
                if not is_valid_arm_prologue(rd32(lit)):
                    lit_addrs.add(lit)
                    if (w & 0x100) and lit + 4 < text_end and not is_valid_arm_prologue(rd32(lit + 4)):
                        lit_addrs.add(lit + 4)

    # 1. Seed entry point, all BL targets, and all STMFD sp!, {..., lr} prologues
    fn_starts = {text_addr}
    for off in range(0, text_size - 3, 4):
        va = text_addr + off
        if va in lit_addrs:
            continue
        w = struct.unpack_from("<I", text, off)[0]
        cond = (w >> 28) & 0xF
        if cond != 0xF and (w & 0x0F000000) == 0x0B000000:
            imm = w & 0xFFFFFF
            if imm & 0x800000:
                imm -= 0x1000000
            tgt = (va + 8 + (imm << 2)) & 0xFFFFFFFF
            if text_addr <= tgt < text_end:
                fn_starts.add(tgt)
        elif is_valid_arm_prologue(w):
            fn_starts.add(va)

    # 2. Seed valid vtable / callback pointers from .rodata, .data, literal pools, and ADR instructions
    def maybe_add_indirect_fn(v):
        if not (text_addr <= v < text_end and (v & 3) == 0) or v in lit_addrs:
            return
        w = rd32(v)
        if (w >> 28) != 0xE:
            return
        if is_valid_arm_prologue(w) or w == 0xE12FFF1E or w == 0xE1A0F00E:
            fn_starts.add(v)
            return
        # Unconditional branch trampoline (e.g. Mobiclip VXS2 entry 0x11A300: B 0x11B9E4)
        if (w & 0xFF000000) == 0xEA000000:
            imm = w & 0xFFFFFF
            if imm & 0x800000:
                imm -= 0x1000000
            btgt = (v + 8 + (imm << 2)) & 0xFFFFFFFF
            if text_addr <= btgt < text_end:
                fn_starts.add(v)
                fn_starts.add(btgt)
                return
        # Shrink-wrapped functions (e.g. CMN r1, #1; BNE +4; MOV r0, #0; BX lr; PUSH {...})
        for fwd in (4, 8, 12, 16):
            if v + fwd < text_end:
                fw = rd32(v + fwd)
                if is_valid_arm_prologue(fw) or fw == 0xE12FFF1E:
                    fn_starts.add(v)
                    return
        if v > text_addr:
            for back in (4, 8, 12, 16):
                prev = v - back
                if prev < text_addr:
                    break
                pw = rd32(prev)
                if prev in lit_addrs or pw == 0 or pw == 0xFFFFFFFF or is_uncond_term_word(pw) or ((pw >> 28) < 0x8 and back == 4):
                    fn_starts.add(v)
                    return

    for buf in (rodata, data):
        for off in range(0, len(buf) - 3, 4):
            maybe_add_indirect_fn(struct.unpack_from("<I", buf, off)[0])
    for lit in lit_addrs:
        maybe_add_indirect_fn(rd32(lit))
    # Also check inline literal pool words immediately following RET (bx lr / mov pc, lr)
    # that point to a valid ARM prologue or standalone branch trampoline (e.g. Mobiclip VXS2 0x11A300)
    for off in range(4, text_size - 3, 4):
        pw = struct.unpack_from("<I", text, off - 4)[0]
        if pw in (0xE12FFF1E, 0xE1A0F00E):  # bx lr / mov pc, lr
            v = struct.unpack_from("<I", text, off)[0]
            if text_addr <= v < text_end and (v & 3) == 0 and v not in lit_addrs:
                tw = rd32(v)
                if is_valid_arm_prologue(tw) or ((tw & 0xFF000000) == 0xEA000000 and v >= text_addr + 4 and rd32(v - 4) in (0xFFFFFFFF, 0)):
                    maybe_add_indirect_fn(v)
    # Scan ADR (ADD/SUB Rd, pc, #imm) and PIC (LDR Rd, [pc, #imm]; ADD Ry, pc, Rd) callback pointers
    for off in range(0, text_size - 3, 4):
        va = text_addr + off
        if va in lit_addrs:
            continue
        w = struct.unpack_from("<I", text, off)[0]
        cond = (w >> 28) & 0xF
        if cond == 0xF:
            continue
        if (w & 0x0FBF0000) == 0x028F0000 or (w & 0x0FBF0000) == 0x024F0000:
            rd = (w >> 12) & 0xF
            if rd not in (14, 15):
                imm = ror32(w & 0xFF, ((w >> 8) & 0xF) * 2)
                tgt = (va + 8 + imm) if (w & 0x00800000) else (va + 8 - imm)
                maybe_add_indirect_fn(tgt & 0xFFFFFFFF)
                # 2-instruction ADRL: ADD/SUB Rd, pc, #imm1; ADD/SUB Rd, Rd, #imm2
                if off + 4 < text_size - 3:
                    w2 = struct.unpack_from("<I", text, off + 4)[0]
                    if ((w2 & 0x0FBF0000) == (0x02800000 | (rd << 16)) or
                        (w2 & 0x0FBF0000) == (0x02400000 | (rd << 16))) and ((w2 >> 12) & 0xF) == rd:
                        imm2 = ror32(w2 & 0xFF, ((w2 >> 8) & 0xF) * 2)
                        tgt2 = (tgt + imm2) if (w2 & 0x00800000) else (tgt - imm2)
                        maybe_add_indirect_fn(tgt2 & 0xFFFFFFFF)
        elif (w & 0x0F7F0000) == 0x051F0000:
            rd = (w >> 12) & 0xF
            if rd not in (14, 15):
                imm12 = w & 0xFFF
                lit = (va + 8 + imm12) if (w & 0x00800000) else (va + 8 - imm12)
                if text_addr <= lit < text_end - 3 and (lit & 3) == 0:
                    delta = rd32(lit)
                    for step in (4, 8, 12):
                        if off + step >= text_size - 3:
                            break
                        w2 = struct.unpack_from("<I", text, off + step)[0]
                        if ((w2 & 0x0FEF0FF0) == 0x008F0000 and (w2 & 0xF) == rd) or \
                           ((w2 & 0x0FEF000F) == 0x0080000F and ((w2 >> 16) & 0xF) == rd):
                            tgt = (va + step + 8 + delta) & 0xFFFFFFFF
                            maybe_add_indirect_fn(tgt)
                            break

    # 2b. Seed ARMCC self-relative .init_array (__cpp_initialize__aeabi_) entries
    for off in range(0, text_size - 28, 4):
        va = text_addr + off
        if va in lit_addrs:
            continue
        if (struct.unpack_from("<I", text, off)[0] == 0xE5940000 and
            struct.unpack_from("<I", text, off + 4)[0] == 0xE28FE004 and
            struct.unpack_from("<I", text, off + 8)[0] == 0xE0800004 and
            struct.unpack_from("<I", text, off + 12)[0] == 0xE1A0F000 and
            off >= 20):
            # Preceding: ldr r4, [pc, #i1]; add r4, pc, r4; ldr r5, [pc, #i2]; add r5, pc, r5
            w_r4 = struct.unpack_from("<I", text, off - 20)[0]
            w_r5 = struct.unpack_from("<I", text, off - 12)[0]
            if (w_r4 & 0x0FFF0000) == 0x059F0000 and (w_r5 & 0x0FFF0000) == 0x059F0000:
                l4 = (va - 20) + 8 + (w_r4 & 0xFFF)
                l5 = (va - 12) + 8 + (w_r5 & 0xFFF)
                if text_addr <= l4 < text_end - 3 and text_addr <= l5 < text_end - 3:
                    t_start = ((va - 16) + 8 + rd32(l4)) & 0xFFFFFFFF
                    t_end   = ((va - 8) + 8 + rd32(l5)) & 0xFFFFFFFF
                    if text_addr <= t_start < t_end <= text_end:
                        for p in range(t_start, t_end, 4):
                            lit_addrs.add(p)
                            rel = struct.unpack_from("<i", text, p - text_addr)[0]
                            tgt = (p + rel) & 0xFFFFFFFF
                            if text_addr <= tgt < text_end and (tgt & 3) == 0:
                                fn_starts.add(tgt)

    # 2c. Seed PIC indirect-call offset tables (e.g. Mobiclip: SUB/ADD rK, pc, #imm; ...; LDR rX, [rK, rI, lsl #2]; ADD pc, rX, rK)
    for off in range(0, text_size - 16, 4):
        va = text_addr + off
        if va in lit_addrs:
            continue
        w = struct.unpack_from("<I", text, off)[0]
        if ((w & 0x0FFF0000) == 0x024F0000 or (w & 0x0FFF0000) == 0x028F0000):
            rk = (w >> 12) & 0xF
            if rk in (14, 15):
                continue
            imm = ror32(w & 0xFF, ((w >> 8) & 0xF) * 2)
            tbl = ((va + 8 + imm) if (w & 0x00800000) else (va + 8 - imm)) & 0xFFFFFFFF
            if not (text_addr <= tbl < text_end - 4 and (tbl & 3) == 0):
                continue
            matched = False
            for d1 in range(4, 48, 4):
                if off + d1 + 4 >= text_size:
                    break
                w1 = struct.unpack_from("<I", text, off + d1)[0]
                # LDR rX, [rK, rI, lsl #2] (0x07900100) OR LDR rX, [rK, rI] (0x07900000)
                if (w1 & 0x0FFF0EF0) == (0x07900000 | (rk << 16)):
                    rx = (w1 >> 12) & 0xF
                    for d2 in (4, 8, 12):
                        if off + d1 + d2 >= text_size:
                            break
                        w2 = struct.unpack_from("<I", text, off + d1 + d2)[0]
                        # ADD pc, rx, rk  OR  ADD pc, rk, rx
                        if (w2 & 0x0FFFFFFF) == (0x0080F000 | (rx << 16) | rk) or \
                           (w2 & 0x0FFFFFFF) == (0x0080F000 | (rk << 16) | rx):
                            matched = True
                            break
                    if matched:
                        break
            if matched:
                for k in range(256):
                    ea = tbl + k * 4
                    if ea >= text_end - 3:
                        break
                    rel = struct.unpack_from("<i", text, ea - text_addr)[0]
                    tgt = (tbl + rel) & 0xFFFFFFFF
                    if rel == 0 or (rel & 3) != 0 or not (text_addr <= tgt < text_end):
                        break
                    tw = rd32(tgt)
                    if (tw >> 28) == 0xF:
                        break
                    lit_addrs.add(ea)
                    fn_starts.add(tgt)

    fn_starts -= lit_addrs
    fn_starts.add(text_addr)

    # 3. Seed cross-function tail-call B targets (fixed-point)
    for _ in range(4):
        sorted_fns = sorted(fn_starts)
        added = 0
        import bisect
        for off in range(0, text_size - 3, 4):
            va = text_addr + off
            if va in lit_addrs:
                continue
            w = struct.unpack_from("<I", text, off)[0]
            cond = (w >> 28) & 0xF
            if cond != 0xF and (w & 0x0F000000) == 0x0A000000:
                imm = w & 0xFFFFFF
                if imm & 0x800000:
                    imm -= 0x1000000
                tgt = (va + 8 + (imm << 2)) & 0xFFFFFFFF
                if text_addr <= tgt < text_end and tgt not in lit_addrs and tgt not in fn_starts:
                    idx = bisect.bisect_right(sorted_fns, va) - 1
                    f_start = sorted_fns[idx] if idx >= 0 else text_addr
                    f_end = sorted_fns[idx + 1] if (idx + 1) < len(sorted_fns) else text_end
                    if not (f_start <= tgt < f_end):
                        fn_starts.add(tgt)
                        added += 1
        if added == 0:
            break

    # 3b. Seed cross-function ADD lr, pc, #imm (+ optional ADD lr, lr, #imm2) continuation targets
    # (e.g. Mobiclip 0x11c228 sets lr=0x11c2ec across fn_0011C240 to share epilogue after push)
    sorted_fns = sorted(fn_starts)
    import bisect
    for off in range(0, text_size - 8, 4):
        va = text_addr + off
        if va in lit_addrs:
            continue
        w = struct.unpack_from("<I", text, off)[0]
        if (w >> 28) != 0xF and (w & 0x0FFFF000) == 0x028FE000:
            imm = ror32(w & 0xFF, ((w >> 8) & 0xF) * 2)
            ret_va = (va + 8 + imm) & 0xFFFFFFFF
            nw = struct.unpack_from("<I", text, off + 4)[0]
            if ((nw >> 28) & 0xF) == ((w >> 28) & 0xF) and (nw & 0x0FFFF000) == 0x028EE000:
                imm2 = ror32(nw & 0xFF, ((nw >> 8) & 0xF) * 2)
                ret_va = (ret_va + imm2) & 0xFFFFFFFF
            if va < ret_va <= va + 512 and ret_va < text_end and (ret_va & 3) == 0 and ret_va not in lit_addrs:
                idx = bisect.bisect_right(sorted_fns, va) - 1
                f_start = sorted_fns[idx] if idx >= 0 else text_addr
                f_end = sorted_fns[idx + 1] if (idx + 1) < len(sorted_fns) else text_end
                if not (f_start <= ret_va < f_end):
                    fn_starts.add(ret_va)

    sorted_fns = sorted(fn_starts)
    return sorted_fns, lit_addrs


def emit_reg(r: int, pc: int) -> str:
    return f"0x{(pc + 8) & 0xFFFFFFFF:08X}u" if r == 15 else f"c->r[{r}]"


class ArmLifter:
    def __init__(self, img, fn_starts_set, lit_addrs):
        self.text_addr = img["text_addr"]
        self.text_size = img["text_size"]
        self.text_end = self.text_addr + self.text_size
        self.text = img["code"][:self.text_size]
        self.fn_set = fn_starts_set
        self.lit_addrs = lit_addrs
        self.unhandled = Counter()

    def rd32(self, va: int) -> int:
        return struct.unpack_from("<I", self.text, va - self.text_addr)[0]

    def lr_pc_call_return_va(self, pc: int, w: int, start_va: int, end_va: int):
        cond = (w >> 28) & 0xF
        if cond == 0xF:
            return None
        is_mov_pc = (w & 0x0FFFFFF0) == 0x01A0F000 and (w & 0xF) != 14
        is_bx_r   = (w & 0x0FFFFFF0) == 0x012FFF10 and (w & 0xF) != 14
        is_add_pc = (w & 0x0FE0FFF0) == 0x0080F000 and ((w >> 16) & 0xF) != 15 and (w & 0xF) != 15
        is_ext_b  = False
        if (w & 0x0F000000) == 0x0A000000:
            imm = w & 0xFFFFFF
            if imm & 0x800000:
                imm -= 0x1000000
            tgt = (pc + 8 + (imm << 2)) & 0xFFFFFFFF
            is_ext_b = not (start_va <= tgt < end_va)
        if not (is_mov_pc or is_bx_r or is_add_pc or is_ext_b):
            return None
        for back in range(4, 52, 4):
            pva = pc - back
            if pva < self.text_addr:
                break
            pw = self.rd32(pva)
            if pva < start_va and is_uncond_term_word(pw):
                break
            pcond = (pw >> 28) & 0xF
            if is_ext_b and pcond != cond and pcond != 0xE:
                continue
            ret_va = None
            if (pw & 0x0FFFFFFF) == 0x01A0E00F:  # MOV lr, pc
                ret_va = (pva + 8) & 0xFFFFFFFF
            elif (pw & 0x0FFFF000) == 0x028FE000:  # ADD lr, pc, #imm
                imm = ror32(pw & 0xFF, ((pw >> 8) & 0xF) * 2)
                ret_va = (pva + 8 + imm) & 0xFFFFFFFF
                # Check optional immediately-following ADD lr, lr, #imm2
                if pva + 4 < pc:
                    nw = self.rd32(pva + 4)
                    if ((nw >> 28) & 0xF) == pcond and (nw & 0x0FFFF000) == 0x028EE000:
                        imm2 = ror32(nw & 0xFF, ((nw >> 8) & 0xF) * 2)
                        ret_va = (ret_va + imm2) & 0xFFFFFFFF
            if ret_va is not None:
                if start_va <= ret_va < end_va and (ret_va & 3) == 0 and ret_va > pc:
                    return ret_va
                if ret_va == ((pc + 4) & 0xFFFFFFFF):
                    return ret_va
                if pc < ret_va <= pc + 512 and ret_va in self.fn_set:
                    return ret_va
                return None
        return None

    def is_lr_pc_indirect_call(self, pc: int, w: int, start_va: int, end_va: int = 0) -> bool:
        if end_va == 0:
            end_va = self.text_end
        return self.lr_pc_call_return_va(pc, w, start_va, end_va) is not None

    def lift_function(self, start_va: int, end_va: int):
        # Trace reachable basic blocks inside [start_va, end_va) to skip embedded literal pools!
        reachable = set()
        labels = set()
        switch_tables = {}  # pc -> (idx_reg, [target_vas])
        q = deque([start_va])

        while q:
            pc = q.popleft()
            if pc in reachable or pc < start_va or pc >= end_va or (pc & 3):
                continue
            reachable.add(pc)
            w = self.rd32(pc)
            cond = (w >> 28) & 0xF

            # Branch B / BL
            if cond != 0xF and (w & 0x0E000000) == 0x0A000000:
                is_bl = bool(w & 0x01000000)
                imm = w & 0xFFFFFF
                if imm & 0x800000:
                    imm -= 0x1000000
                tgt = (pc + 8 + (imm << 2)) & 0xFFFFFFFF
                if not is_bl:
                    ret_va = self.lr_pc_call_return_va(pc, w, start_va, end_va)
                    if ret_va is not None:
                        if start_va <= ret_va < end_va:
                            if ret_va != pc + 4:
                                labels.add(ret_va)
                            q.append(ret_va)
                        if cond != 0xE:
                            q.append(pc + 4)
                        continue
                if not is_bl and start_va <= tgt < end_va:
                    labels.add(tgt)
                    q.append(tgt)
                if is_bl or cond != 0xE:
                    q.append(pc + 4)
                continue

            # ARMCC branch-table switch: ADD<cc> pc, pc, rM, lsl #2 (followed by default B + case B's)
            if cond != 0xF and (w & 0x0FFFFFF0) == 0x008FF100:
                rm = w & 0xF
                tbl_base = pc + 8
                entries = []
                max_cnt = 128
                if pc - 4 >= start_va:
                    pw = self.rd32(pc - 4)
                    if (pw & 0x0FE0F000) == 0x03500000 and ((pw >> 16) & 0xF) == rm:
                        rot = ((pw >> 8) & 0xF) * 2
                        max_cnt = ror32(pw & 0xFF, rot)
                        if cond == 0x9:  # LS (<=) includes max_cnt
                            max_cnt += 1
                for k in range(max_cnt):
                    ea = tbl_base + k * 4
                    if ea >= end_va:
                        break
                    sw = self.rd32(ea)
                    if (sw & 0xFF000000) == 0xEA000000:
                        imm = sw & 0xFFFFFF
                        if imm & 0x800000:
                            imm -= 0x1000000
                        tv = (ea + 8 + (imm << 2)) & 0xFFFFFFFF
                        if start_va <= tv < end_va:
                            entries.append(tv)
                            labels.add(tv)
                            q.append(tv)
                        else:
                            break
                    else:
                        break
                if entries:
                    switch_tables[pc] = (rm, entries, True)
                    if cond != 0xE:
                        q.append(pc + 4)
                    continue

            # ARMCC switch: LDR<cc> pc, [pc, rM, lsl #2]
            if cond != 0xF and (w & 0x0E5FF010) == 0x061FF000:
                rm = w & 0xF
                tbl_base = pc + 8
                entries = []
                # Recover upper bound from preceding CMP rM, #imm if present
                max_cnt = 128
                if pc - 4 >= start_va:
                    pw = self.rd32(pc - 4)
                    if (pw & 0x0FE0F000) == 0x03500000 and ((pw >> 16) & 0xF) == rm:
                        rot = ((pw >> 8) & 0xF) * 2
                        max_cnt = ror32(pw & 0xFF, rot)
                for k in range(max_cnt):
                    ea = tbl_base + k * 4
                    if ea >= end_va:
                        break
                    tv = self.rd32(ea)
                    if start_va <= tv < end_va and (tv & 3) == 0:
                        entries.append(tv)
                        labels.add(tv)
                        q.append(tv)
                    else:
                        break
                switch_tables[pc] = (rm, entries, False)
                if cond != 0xE:
                    q.append(pc + 4)
                continue

            # Explicit LR=PC+imm indirect call (MOV pc, BX, ADD pc)
            lr_ret = self.lr_pc_call_return_va(pc, w, start_va, end_va)
            if lr_ret is not None:
                if start_va <= lr_ret < end_va:
                    if lr_ret != pc + 4:
                        labels.add(lr_ret)
                    q.append(lr_ret)
                if cond != 0xE and lr_ret != pc + 4:
                    q.append(pc + 4)
                continue

            # Unconditional terminators
            is_term = False
            if cond == 0xE:
                if (w & 0x0FFFFFF0) == 0x012FFF10:  # BX rM
                    is_term = True
                elif (w & 0x0E108000) == 0x08108000:  # LDM {..., pc}
                    is_term = True
                elif (w & 0x0C50F000) == 0x0410F000:  # LDR pc, [...]
                    is_term = True
                elif (w & 0x0C00F000) == 0x0000F000 and ((w >> 21) & 0xF) not in (8, 9, 10, 11):
                    is_term = True

            if not is_term:
                q.append(pc + 4)

        lines = [f"void fn_{start_va:08X}(V3dsCpu *c) {{"]
        lines.append("  const uint32_t _ret_lr = c->r[14]; (void)_ret_lr;")
        lines.append("  uint32_t t0, t1; uint8_t sc;")
        lines.append("  (void)t0; (void)t1; (void)sc;")
        for pc in sorted(reachable):
            if pc in labels:
                lines.append(f"L_{pc:08X}:;")
            w = self.rd32(pc)
            stmt = self.lift_insn(pc, w, start_va, end_va, switch_tables)
            if stmt:
                lines.append("  " + stmt)
        # Preserve fallthrough if the last instruction at end_va - 4 did not unconditionally terminate
        last_va = end_va - 4
        if last_va in reachable and end_va in self.fn_set:
            lw = self.rd32(last_va)
            if (not is_uncond_term_word(lw)) or self.lr_pc_call_return_va(last_va, lw, start_va, end_va) == end_va:
                lines.append(f"  fn_{end_va:08X}(c); return;")
        lines.append("}")
        return "\n".join(lines)

    def lift_insn(self, pc: int, w: int, fn_start: int, fn_end: int, switch_tables) -> str:
        cond = (w >> 28) & 0xF
        if cond == 0xF:
            # PLD / DMB / DSB / ISB / BLX_imm
            if (w & 0xFD70F000) == 0xF550F000:
                return ""  # PLD hint
            if (w & 0xFFFFFF00) == 0xF57FF000:
                return "__sync_synchronize();"
            return f"/* uncond 0x{w:08X} */"

        body = self.lift_body(pc, w, fn_start, fn_end, switch_tables)
        if not body:
            return ""
        if cond == 0xE:
            return body
        return f"if (v3ds_cond(c, {cond})) {{ {body} }}"

    def emit_pc_jump(self, expr: str, fn_start: int, fn_end: int) -> str:
        return f"{{ uint32_t _t = ({expr}) & ~3u; if (_t == _ret_lr || _t == c->r[14] || _t == 0xDEADC0DEu) return; v3ds_call_indirect(c, _t); return; }}"

    def lift_body(self, pc: int, w: int, fn_start: int, fn_end: int, switch_tables) -> str:
        # 1. Switch table site
        if pc in switch_tables:
            rm, entries, is_branch_tbl = switch_tables[pc]
            cases = " ".join(f"case {i}: goto L_{t:08X};" for i, t in enumerate(entries))
            if is_branch_tbl:
                return f"switch (c->r[{rm}]) {{ {cases} default: break; }}"
            return f"switch (c->r[{rm}]) {{ {cases} default: v3ds_call_indirect(c, v3ds_ld32(0x{pc+8:08X}u + (c->r[{rm}] << 2))); return; }}"

        # 1b. ARMv5 / Mobiclip explicit LR=PC+imm indirect or branch call idiom
        lr_ret = self.lr_pc_call_return_va(pc, w, fn_start, fn_end)
        if lr_ret is not None:
            if lr_ret == ((pc + 4) & 0xFFFFFFFF):
                tail = ""
            elif fn_start <= lr_ret < fn_end:
                tail = f" goto L_{lr_ret:08X};"
            else:
                tail = f" fn_{lr_ret:08X}(c); return;"
            if (w & 0x0F000000) == 0x0A000000:
                imm = w & 0xFFFFFF
                if imm & 0x800000:
                    imm -= 0x1000000
                tgt = (pc + 8 + (imm << 2)) & 0xFFFFFFFF
                call = f"fn_{tgt:08X}(c);" if tgt in self.fn_set else f"v3ds_call_indirect(c, 0x{tgt:08X}u);"
                return call + tail
            if (w & 0x0FE0FFF0) == 0x0080F000:
                rn = (w >> 16) & 0xF
                rm = w & 0xF
                return f"v3ds_call_indirect(c, c->r[{rn}] + c->r[{rm}]);" + tail
            rm = w & 0xF
            return f"v3ds_call_indirect(c, c->r[{rm}]);" + tail

        op1 = (w >> 25) & 7

        # Branch B / BL
        if op1 == 5:
            is_bl = bool(w & 0x01000000)
            imm = w & 0xFFFFFF
            if imm & 0x800000:
                imm -= 0x1000000
            tgt = (pc + 8 + (imm << 2)) & 0xFFFFFFFF
            if is_bl:
                if tgt in self.fn_set:
                    return f"c->r[14] = 0x{pc+4:08X}u; fn_{tgt:08X}(c);"
                return f"c->r[14] = 0x{pc+4:08X}u; v3ds_call_indirect(c, 0x{tgt:08X}u);"
            else:
                if fn_start <= tgt < fn_end:
                    return f"goto L_{tgt:08X};"
                if tgt in self.fn_set:
                    return f"fn_{tgt:08X}(c); return;"
                return f"v3ds_call_indirect(c, 0x{tgt:08X}u); return;"

        # SVC
        if op1 == 7 and (w & 0x01000000):
            return f"v3ds_svc_call(c, 0x{w & 0xFFFFFF:02X}u);"

        # CP15 (TLS, DSB, DMB)
        if op1 == 7 and ((w >> 8) & 0xF) == 15 and (w & 0x10):
            is_mrc = bool((w >> 20) & 1)
            crn = (w >> 16) & 0xF
            rd = (w >> 12) & 0xF
            crm = w & 0xF
            opc2 = (w >> 5) & 7
            if is_mrc and crn == 13 and crm == 0 and opc2 == 3:
                return f"c->r[{rd}] = c->tls_va;"
            if not is_mrc and crn == 7 and crm == 10 and opc2 in (4, 5):
                return "__sync_synchronize();"
            return f"/* cp15 0x{w:08X} */"

        # VFP Load/Store (op1 == 6, cp10/cp11)
        if op1 == 6 and ((w >> 8) & 0xE) == 0xA:
            return self.lift_vfp_ldst(pc, w)

        # VFP Data Processing / Register Transfer (op1 == 7, cp10/cp11)
        if op1 == 7 and ((w >> 8) & 0xE) == 0xA:
            return self.lift_vfp_dp(pc, w)

        # LDM / STM (op1 == 4)
        if op1 == 4:
            return self.lift_ldm_stm(pc, w)

        # Single Data Transfer LDR/STR (op1 == 2 or (op1 == 3 and bit4 == 0))
        if op1 == 2 or (op1 == 3 and (w & 0x10) == 0):
            return self.lift_ldr_str(pc, w, fn_start, fn_end)

        # Media instructions (op1 == 3 and bit4 == 1)
        if op1 == 3 and (w & 0x10):
            return self.lift_media(pc, w)

        # op1 == 0: Multiply, Extra Load/Store, Misc, Data Processing (reg)
        if op1 == 0:
            bit4 = (w >> 4) & 1
            bit7 = (w >> 7) & 1
            if bit4 and bit7:
                op2 = (w >> 5) & 3
                if op2 == 0:
                    return self.lift_mul_excl(pc, w)
                else:
                    return self.lift_extra_ldst(pc, w)
            # Misc (BX, BLX, CLZ, MRS, MSR, SMLAxy, QADD/QSUB)
            if (w & 0x0F900000) == 0x01000000 and not (w & 0x00100000):
                if (w & 0x0FFFFFF0) == 0x012FFF10:  # BX rM
                    rm = w & 0xF
                    if rm == 14:
                        return "return;"
                    return self.emit_pc_jump(f"c->r[{rm}]", fn_start, fn_end)
                if (w & 0x0FFFFFF0) == 0x012FFF30:  # BLX rM
                    rm = w & 0xF
                    return f"t0 = c->r[{rm}]; c->r[14] = 0x{pc+4:08X}u; v3ds_call_indirect(c, t0);"
                if (w & 0x0FFF0FF0) == 0x016F0F10:  # CLZ
                    rd = (w >> 12) & 0xF; rm = w & 0xF
                    return f"c->r[{rd}] = v3ds_clz32(c->r[{rm}]);"
                if (w & 0x0FBF0FFF) == 0x010F0000:  # MRS
                    rd = (w >> 12) & 0xF
                    return f"c->r[{rd}] = v3ds_get_cpsr(c);"
                if (w & 0x0FB0FFF0) == 0x0120F000:  # MSR reg
                    rm = w & 0xF
                    return f"if ({(w >> 19) & 1}) v3ds_set_cpsr_nzcvq(c, c->r[{rm}]);"
                if (w & 0x0F900090) == 0x01000080:  # SMLAxy / SMULxy / SMLAWy / SMULWy / SMLALxy
                    return self.lift_halfword_mul(w)
                if (w & 0x0F9000F0) == 0x01000050:  # QADD / QSUB / QDADD / QDSUB
                    return self.lift_qadd(w)
            return self.lift_dp(pc, w, is_imm=False, fn_start=fn_start, fn_end=fn_end)

        # op1 == 1: Data Processing (imm), MOVW/MOVT, MSR imm
        if op1 == 1:
            if (w & 0x0FB0F000) == 0x0320F000:  # MSR imm / NOP / hints
                if (w & 0x00080000):
                    imm = ror32(w & 0xFF, ((w >> 8) & 0xF) * 2)
                    return f"v3ds_set_cpsr_nzcvq(c, 0x{imm:08X}u);"
                return ""
            if (w & 0x0FF00000) == 0x03000000:  # MOVW
                rd = (w >> 12) & 0xF
                imm16 = ((w >> 4) & 0xF000) | (w & 0xFFF)
                return f"c->r[{rd}] = 0x{imm16:04X}u;"
            if (w & 0x0FF00000) == 0x03400000:  # MOVT
                rd = (w >> 12) & 0xF
                imm16 = ((w >> 4) & 0xF000) | (w & 0xFFF)
                return f"c->r[{rd}] = (c->r[{rd}] & 0xFFFFu) | 0x{imm16 << 16:08X}u;"
            return self.lift_dp(pc, w, is_imm=True, fn_start=fn_start, fn_end=fn_end)

        self.unhandled[f"op1={op1}"] += 1
        return f"/* unhandled 0x{w:08X} */"

    def lift_dp(self, pc: int, w: int, is_imm: bool, fn_start: int, fn_end: int) -> str:
        op = (w >> 21) & 0xF
        s_bit = bool((w >> 20) & 1)
        rn = (w >> 16) & 0xF
        rd = (w >> 12) & 0xF

        if is_imm:
            rot = ((w >> 8) & 0xF) * 2
            imm = ror32(w & 0xFF, rot)
            op2_setup = f"t1 = 0x{imm:08X}u;"
            if s_bit and rot != 0:
                op2_setup += f" sc = {(imm >> 31) & 1};"
            else:
                op2_setup += " sc = c->cf;"
        else:
            rm = w & 0xF
            stype = (w >> 5) & 3
            rm_e = emit_reg(rm, pc)
            if (w & 0x10) == 0:
                imm5 = (w >> 7) & 0x1F
                if stype == 0 and imm5 == 0:
                    op2_setup = f"t1 = {rm_e}; sc = c->cf;"
                else:
                    op2_setup = f"t1 = v3ds_shift_imm({rm_e}, {stype}, {imm5}, c->cf, &sc);"
            else:
                rs = (w >> 8) & 0xF
                op2_setup = f"t1 = v3ds_shift_reg({rm_e}, {stype}, c->r[{rs}], c->cf, &sc);"

        rn_e = emit_reg(rn, pc)
        if op in (8, 9, 10, 11):  # TST, TEQ, CMP, CMN
            if op == 8:  return f"{op2_setup} v3ds_set_nz(c, {rn_e} & t1); c->cf = sc;"
            if op == 9:  return f"{op2_setup} v3ds_set_nz(c, {rn_e} ^ t1); c->cf = sc;"
            if op == 10: return f"{op2_setup} v3ds_sub_flags(c, {rn_e}, t1, 1u);"
            return f"{op2_setup} v3ds_add_flags(c, {rn_e}, t1, 0u);"

        if op == 0:   expr = f"({rn_e} & t1)"; logic = True
        elif op == 1: expr = f"({rn_e} ^ t1)"; logic = True
        elif op == 2: expr = f"v3ds_sub_flags(c, {rn_e}, t1, 1u)" if s_bit else f"({rn_e} - t1)"; logic = False
        elif op == 3: expr = f"v3ds_sub_flags(c, t1, {rn_e}, 1u)" if s_bit else f"(t1 - {rn_e})"; logic = False
        elif op == 4: expr = f"v3ds_add_flags(c, {rn_e}, t1, 0u)" if s_bit else f"({rn_e} + t1)"; logic = False
        elif op == 5: expr = f"v3ds_add_flags(c, {rn_e}, t1, c->cf)" if s_bit else f"({rn_e} + t1 + c->cf)"; logic = False
        elif op == 6: expr = f"v3ds_sub_flags(c, {rn_e}, t1, c->cf)" if s_bit else f"({rn_e} - t1 - (1u - c->cf))"; logic = False
        elif op == 7: expr = f"v3ds_sub_flags(c, t1, {rn_e}, c->cf)" if s_bit else f"(t1 - {rn_e} - (1u - c->cf))"; logic = False
        elif op == 12: expr = f"({rn_e} | t1)"; logic = True
        elif op == 13: expr = "t1"; logic = True
        elif op == 14: expr = f"({rn_e} & ~t1)"; logic = True
        else:          expr = "(~t1)"; logic = True

        fl = " v3ds_set_nz(c, t0); c->cf = sc;" if (s_bit and logic) else ""
        if rd == 15:
            return f"{op2_setup} t0 = {expr};{fl} {self.emit_pc_jump('t0', fn_start, fn_end)}"
        return f"{op2_setup} t0 = {expr}; c->r[{rd}] = t0;{fl}"

    def lift_ldr_str(self, pc: int, w: int, fn_start: int, fn_end: int) -> str:
        is_reg = bool((w >> 25) & 1)
        p_bit = bool((w >> 24) & 1)
        u_bit = bool((w >> 23) & 1)
        b_bit = bool((w >> 22) & 1)
        w_bit = bool((w >> 21) & 1)
        l_bit = bool((w >> 20) & 1)
        rn = (w >> 16) & 0xF
        rd = (w >> 12) & 0xF

        # Fast-path constant folding for PC-relative literal pool LDR!
        if l_bit and not is_reg and not b_bit and p_bit and not w_bit and rn == 15 and rd != 15:
            imm12 = w & 0xFFF
            lit = (pc + 8 + imm12) if u_bit else (pc + 8 - imm12)
            if self.text_addr <= lit < self.text_end - 3:
                val = self.rd32(lit)
                return f"c->r[{rd}] = 0x{val:08X}u;"

        if not is_reg:
            off_e = f"0x{w & 0xFFF:X}u"
        else:
            rm = w & 0xF
            stype = (w >> 5) & 3
            imm5 = (w >> 7) & 0x1F
            if stype == 0 and imm5 == 0:
                off_e = f"c->r[{rm}]"
            else:
                off_e = f"v3ds_shift_imm(c->r[{rm}], {stype}, {imm5}, c->cf, &sc)"

        rn_e = emit_reg(rn, pc)
        sign = "+" if u_bit else "-"
        addr_calc = f"t0 = {rn_e} {sign} ({off_e});" if p_bit else f"t0 = {rn_e};"
        wb = ""
        if not p_bit:
            wb = f" c->r[{rn}] = t0 {sign} ({off_e});"
        elif w_bit:
            wb = f" c->r[{rn}] = t0;"

        if l_bit:
            ld = "v3ds_ld8(t0)" if b_bit else "v3ds_ld32(t0)"
            if rd == 15:
                if rn == 13 and not is_reg and not b_bit and not p_bit:
                    return f"{addr_calc}{wb} return;"
                return f"{addr_calc} t1 = {ld};{wb} {self.emit_pc_jump('t1', fn_start, fn_end)}"
            return f"{addr_calc} t1 = {ld};{wb} c->r[{rd}] = t1;"
        else:
            val_e = f"0x{(pc + 12) & 0xFFFFFFFF:08X}u" if rd == 15 else f"c->r[{rd}]"
            st = f"v3ds_st8(t0, (uint8_t)({val_e}));" if b_bit else f"v3ds_st32(t0, {val_e});"
            return f"{addr_calc} {st}{wb}"

    def lift_extra_ldst(self, pc: int, w: int) -> str:
        p_bit = bool((w >> 24) & 1)
        u_bit = bool((w >> 23) & 1)
        i_bit = bool((w >> 22) & 1)
        w_bit = bool((w >> 21) & 1)
        l_bit = bool((w >> 20) & 1)
        rn = (w >> 16) & 0xF
        rd = (w >> 12) & 0xF
        op2 = (w >> 5) & 3  # 1=H, 2=SB/LDRD, 3=SH/STRD

        if i_bit:
            imm8 = ((w >> 4) & 0xF0) | (w & 0xF)
            off_e = f"0x{imm8:X}u"
        else:
            off_e = f"c->r[{w & 0xF}]"

        rn_e = emit_reg(rn, pc)
        sign = "+" if u_bit else "-"
        addr_calc = f"t0 = {rn_e} {sign} {off_e};" if p_bit else f"t0 = {rn_e};"
        wb = ""
        if not p_bit:
            wb = f" c->r[{rn}] = t0 {sign} {off_e};"
        elif w_bit:
            wb = f" c->r[{rn}] = t0;"

        if l_bit:
            if op2 == 1:   op_s = f"t1 = v3ds_ld16(t0);{wb} c->r[{rd}] = t1;"
            elif op2 == 2: op_s = f"t1 = (uint32_t)(int32_t)v3ds_lds8(t0);{wb} c->r[{rd}] = t1;"
            else:          op_s = f"t1 = (uint32_t)(int32_t)v3ds_lds16(t0);{wb} c->r[{rd}] = t1;"
            return f"{addr_calc} {op_s}"
        else:
            if op2 == 1:   return f"{addr_calc} v3ds_st16(t0, (uint16_t)c->r[{rd}]);{wb}"
            elif op2 == 2: return f"{addr_calc} c->r[{rd}] = v3ds_ld32(t0); c->r[{rd+1}] = v3ds_ld32(t0 + 4u);{wb}"  # LDRD
            else:          return f"{addr_calc} v3ds_st32(t0, c->r[{rd}]); v3ds_st32(t0 + 4u, c->r[{rd+1}]);{wb}"   # STRD

    def lift_ldm_stm(self, pc: int, w: int) -> str:
        p_bit = bool((w >> 24) & 1)
        u_bit = bool((w >> 23) & 1)
        w_bit = bool((w >> 21) & 1)
        l_bit = bool((w >> 20) & 1)
        rn = (w >> 16) & 0xF
        rmask = w & 0xFFFF
        regs = [i for i in range(16) if (rmask >> i) & 1]
        n = len(regs)
        if n == 0:
            return ""
        # Base address of lowest register in memory
        if u_bit and not p_bit:     start_e = f"c->r[{rn}]"
        elif u_bit and p_bit:       start_e = f"(c->r[{rn}] + 4u)"
        elif not u_bit and not p_bit: start_e = f"(c->r[{rn}] - {(n - 1) * 4}u)"
        else:                       start_e = f"(c->r[{rn}] - {n * 4}u)"

        parts = [f"t0 = {start_e};"]
        if l_bit:
            has_pc = False
            for idx, r in enumerate(regs):
                if r == 15:
                    has_pc = True
                else:
                    parts.append(f"c->r[{r}] = v3ds_ld32(t0 + {idx * 4}u);")
            if w_bit and (rn not in regs):
                delta = n * 4
                parts.append(f"c->r[{rn}] {'+=' if u_bit else '-='} {delta}u;")
            if has_pc:
                pc_idx = regs.index(15)
                if rn == 13:
                    parts.append("return;")
                else:
                    parts.append(f"t1 = v3ds_ld32(t0 + {pc_idx * 4}u); v3ds_call_indirect(c, t1); return;")
        else:
            for idx, r in enumerate(regs):
                val = f"0x{pc + 12:08X}u" if r == 15 else f"c->r[{r}]"
                parts.append(f"v3ds_st32(t0 + {idx * 4}u, {val});")
            if w_bit:
                delta = n * 4
                parts.append(f"c->r[{rn}] {'+=' if u_bit else '-='} {delta}u;")
        return " ".join(parts)

    def lift_mul_excl(self, pc: int, w: int) -> str:
        # LDREX / STREX (true atomic CAS)
        if (w & 0x0F8000F0) == 0x01800090:
            rn = (w >> 16) & 0xF
            rd = (w >> 12) & 0xF
            op = (w >> 20) & 7
            if op == 1:    return f"c->r[{rd}] = v3ds_ldrex32(c, c->r[{rn}]);"
            elif op == 0:  rm = w & 0xF; return f"c->r[{rd}] = v3ds_strex32(c, c->r[{rn}], c->r[{rm}]);"
            elif op == 5:  return f"c->r[{rd}] = v3ds_ldrex8(c, c->r[{rn}]);"
            elif op == 4:  rm = w & 0xF; return f"c->r[{rd}] = v3ds_strex8(c, c->r[{rn}], (uint8_t)c->r[{rm}]);"
            elif op == 7:  return f"c->r[{rd}] = v3ds_ldrex16(c, c->r[{rn}]);"
            elif op == 6:  rm = w & 0xF; return f"c->r[{rd}] = v3ds_strex16(c, c->r[{rn}], (uint16_t)c->r[{rm}]);"
            return ""
        # MUL / MLA / UMULL / UMLAL / SMULL / SMLAL
        op = (w >> 21) & 0xF
        s_bit = bool((w >> 20) & 1)
        rd = (w >> 16) & 0xF
        rn = (w >> 12) & 0xF
        rs = (w >> 8) & 0xF
        rm = w & 0xF
        if op == 0:  # MUL
            fl = " v3ds_set_nz(c, t0);" if s_bit else ""
            return f"t0 = c->r[{rm}] * c->r[{rs}]; c->r[{rd}] = t0;{fl}"
        if op == 1:  # MLA
            fl = " v3ds_set_nz(c, t0);" if s_bit else ""
            return f"t0 = c->r[{rm}] * c->r[{rs}] + c->r[{rn}]; c->r[{rd}] = t0;{fl}"
        if op == 3:  # MLS
            return f"c->r[{rd}] = c->r[{rn}] - c->r[{rm}] * c->r[{rs}];"
        if op in (4, 5, 6, 7):
            signed = op >= 6
            acc = (op & 1) != 0
            cast = "(int64_t)(int32_t)" if signed else "(uint64_t)"
            res_e = f"({cast}c->r[{rm}] * {cast}c->r[{rs}])"
            if acc:
                res_e = f"((uint64_t)({res_e}) + (((uint64_t)c->r[{rd}] << 32) | c->r[{rn}]))"
            fl = f" c->nf = (uint8_t)(_m >> 63); c->zf = (uint8_t)(_m == 0ULL);" if s_bit else ""
            return f"{{ uint64_t _m = (uint64_t)({res_e}); c->r[{rn}] = (uint32_t)_m; c->r[{rd}] = (uint32_t)(_m >> 32);{fl} }}"
        return f"/* mul 0x{w:08X} */"

    def lift_halfword_mul(self, w: int) -> str:
        op = (w >> 21) & 3
        rd = (w >> 16) & 0xF
        rn = (w >> 12) & 0xF
        rs = (w >> 8) & 0xF
        rm = w & 0xF
        x_hi = bool((w >> 5) & 1)
        y_hi = bool((w >> 6) & 1)
        op1 = f"(int32_t)(int16_t)(c->r[{rm}] >> {16 if x_hi else 0})"
        op2 = f"(int32_t)(int16_t)(c->r[{rs}] >> {16 if y_hi else 0})"
        if op == 0:    return f"c->r[{rd}] = (uint32_t)({op1} * {op2} + (int32_t)c->r[{rn}]);"
        elif op == 1:
            if not x_hi: return f"c->r[{rd}] = (uint32_t)(((int64_t)(int32_t)c->r[{rm}] * {op2} >> 16) + (int32_t)c->r[{rn}]);"
            else:        return f"c->r[{rd}] = (uint32_t)((int64_t)(int32_t)c->r[{rm}] * {op2} >> 16);"
        elif op == 2:  return f"{{ int64_t _m = (int64_t)({op1} * {op2}) + (int64_t)(((uint64_t)c->r[{rd}] << 32) | c->r[{rn}]); c->r[{rn}] = (uint32_t)_m; c->r[{rd}] = (uint32_t)((uint64_t)_m >> 32); }}"
        else:          return f"c->r[{rd}] = (uint32_t)({op1} * {op2});"

    def lift_qadd(self, w: int) -> str:
        op = (w >> 21) & 3
        rn = (w >> 16) & 0xF; rd = (w >> 12) & 0xF; rm = w & 0xF
        if op == 0: return f"{{ int64_t _s = (int64_t)(int32_t)c->r[{rm}] + (int64_t)(int32_t)c->r[{rn}]; c->r[{rd}] = (uint32_t)(_s > 0x7FFFFFFFLL ? 0x7FFFFFFF : (_s < -0x80000000LL ? -0x80000000 : _s)); }}"
        if op == 1: return f"{{ int64_t _s = (int64_t)(int32_t)c->r[{rm}] - (int64_t)(int32_t)c->r[{rn}]; c->r[{rd}] = (uint32_t)(_s > 0x7FFFFFFFLL ? 0x7FFFFFFF : (_s < -0x80000000LL ? -0x80000000 : _s)); }}"
        return f"c->r[{rd}] = c->r[{rm}];"

    def lift_media(self, pc: int, w: int) -> str:
        rd = (w >> 12) & 0xF; rn = (w >> 16) & 0xF; rm = w & 0xF
        # ARMv6 Parallel Add/Sub (S/Q/SH/U/UQ/UH x ADD16/ASX/SAX/SUB16/ADD8/SUB8)
        if (w & 0x0F800010) == 0x06000010:
            prefix = (w >> 20) & 7
            op = (w >> 5) & 7
            if prefix in (1, 2, 3, 5, 6, 7) and op in (0, 1, 2, 3, 4, 7):
                return f"c->r[{rd}] = v3ds_paddsub(c->r[{rn}], c->r[{rm}], {prefix}u, {op}u);"
        # SXTB / UXTB / SXTH / UXTH / SXTAB / UXTAB / SXTAH / UXTAH
        if (w & 0x0F8000F0) == 0x06800070:
            rot = ((w >> 10) & 3) * 8
            op = (w >> 20) & 7
            val = f"v3ds_ror32(c->r[{rm}], {rot})" if rot else f"c->r[{rm}]"
            if op == 2:   ext = f"(uint32_t)(int32_t)(int8_t){val}"      # SXTB
            elif op == 3: ext = f"(uint32_t)(int32_t)(int16_t){val}"     # SXTH
            elif op == 6: ext = f"({val} & 0xFFu)"                       # UXTB
            elif op == 7: ext = f"({val} & 0xFFFFu)"                     # UXTH
            else:         ext = val
            return f"c->r[{rd}] = {(f'c->r[{rn}] + ' if rn != 15 else '')}{ext};"
        # REV / REV16 / REVSH
        if (w & 0x0FFF0FF0) == 0x06BF0F30:
            return f"c->r[{rd}] = __builtin_bswap32(c->r[{rm}]);"
        if (w & 0x0FFF0FF0) == 0x06BF0FB0:
            return f"t0 = c->r[{rm}]; c->r[{rd}] = ((t0 & 0x00FF00FFu) << 8) | ((t0 & 0xFF00FF00u) >> 8);"
        if (w & 0x0FFF0FF0) == 0x06FF0FB0:
            return f"t0 = c->r[{rm}]; c->r[{rd}] = (uint32_t)(int32_t)(int16_t)(((t0 & 0xFFu) << 8) | ((t0 >> 8) & 0xFFu));"
        # PKHBT / PKHTB
        if (w & 0x0FF00010) == 0x06800010:
            imm5 = (w >> 7) & 0x1F
            tb = bool((w >> 6) & 1)
            if not tb:
                return f"c->r[{rd}] = (c->r[{rn}] & 0xFFFFu) | ((c->r[{rm}] << {imm5}) & 0xFFFF0000u);"
            else:
                sh = imm5 if imm5 else 32
                rhs = f"((uint32_t)((int32_t)c->r[{rm}] >> {sh}) & 0xFFFFu)" if sh < 32 else f"(((int32_t)c->r[{rm}] < 0) ? 0xFFFFu : 0u)"
                return f"c->r[{rd}] = (c->r[{rn}] & 0xFFFF0000u) | {rhs};"
        # SSAT / USAT
        if (w & 0x0FA00030) == 0x06A00010:
            is_u = bool((w >> 22) & 1)
            sat_imm = (w >> 16) & 0x1F
            imm5 = (w >> 7) & 0x1F
            sh_asr = bool((w >> 6) & 1)
            op_e = f"(int32_t)v3ds_shift_imm(c->r[{rm}], {2 if sh_asr else 0}, {imm5}, 0, &sc)"
            if is_u: return f"c->r[{rd}] = v3ds_usat({op_e}, {sat_imm}, &c->qf);"
            else:    return f"c->r[{rd}] = (uint32_t)v3ds_ssat({op_e}, {sat_imm + 1}, &c->qf);"
        # SMMUL / SMMLA / SMMLS
        if (w & 0x0FF00030) == 0x07500010:
            rd2 = (w >> 16) & 0xF; ra = (w >> 12) & 0xF; rs = (w >> 8) & 0xF
            rnd = bool((w >> 5) & 1)
            sub = bool((w >> 6) & 1)
            prod = f"((int64_t)(int32_t)c->r[{rm}] * (int64_t)(int32_t)c->r[{rs}])"
            if ra == 15:
                return f"c->r[{rd2}] = (uint32_t)((uint64_t)({prod} + {0x80000000 if rnd else 0}LL) >> 32);"
            sign = "-" if sub else "+"
            return f"c->r[{rd2}] = (uint32_t)((uint64_t)(((int64_t)(int32_t)c->r[{ra}] << 32) {sign} {prod} + {0x80000000 if rnd else 0}LL) >> 32);"
        # UBFX / SBFX
        if (w & 0x0FA00070) == 0x07A00050:
            is_u = bool((w >> 22) & 1)
            lsb = (w >> 7) & 0x1F
            width = ((w >> 16) & 0x1F) + 1
            if is_u:
                mask = (1 << width) - 1 if width < 32 else 0xFFFFFFFF
                return f"c->r[{rd}] = (c->r[{rm}] >> {lsb}) & 0x{mask:X}u;"
            else:
                sh_l = 32 - lsb - width
                sh_r = 32 - width
                return f"c->r[{rd}] = (uint32_t)((int32_t)(c->r[{rm}] << {sh_l}) >> {sh_r});"
        # BFI / BFC
        if (w & 0x0FE00070) == 0x07C00010:
            lsb = (w >> 7) & 0x1F
            msb = (w >> 16) & 0x1F
            width = msb - lsb + 1
            mask = (((1 << width) - 1) << lsb) & 0xFFFFFFFF
            if rm == 15:
                return f"c->r[{rd}] &= ~0x{mask:08X}u;"
            return f"c->r[{rd}] = (c->r[{rd}] & ~0x{mask:08X}u) | ((c->r[{rm}] << {lsb}) & 0x{mask:08X}u);"
        self.unhandled["media"] += 1
        return f"/* media 0x{w:08X} */"

    def lift_vfp_ldst(self, pc: int, w: int) -> str:
        p = bool((w >> 24) & 1); u = bool((w >> 23) & 1)
        d_bit = (w >> 22) & 1; w_bit = bool((w >> 21) & 1); l_bit = bool((w >> 20) & 1)
        rn = (w >> 16) & 0xF; vd_lo = (w >> 12) & 0xF
        is_dp = (((w >> 8) & 0xF) == 11)
        imm8 = w & 0xFF

        # VMOV two core <-> double/two singles (P=0, U=0, W=1)
        if not p and not u and w_bit:
            rt = (w >> 12) & 0xF; rt2 = (w >> 16) & 0xF
            vm = (w & 0xF) | (((w >> 5) & 1) << 4)
            if is_dp:
                dm = w & 0xF
                if l_bit: return f"c->r[{rt}] = (uint32_t)c->vfp.u64[{dm}]; c->r[{rt2}] = (uint32_t)(c->vfp.u64[{dm}] >> 32);"
                return f"c->vfp.u64[{dm}] = ((uint64_t)c->r[{rt2}] << 32) | c->r[{rt}];"
            else:
                sm = ((w & 0xF) << 1) | ((w >> 5) & 1)
                if l_bit: return f"c->r[{rt}] = c->vfp.u32[{sm}]; c->r[{rt2}] = c->vfp.u32[{sm+1}];"
                return f"c->vfp.u32[{sm}] = c->r[{rt}]; c->vfp.u32[{sm+1}] = c->r[{rt2}];"

        # VLDR / VSTR (P=1, W=0)
        if p and not w_bit:
            off = imm8 * 4
            rn_e = emit_reg(rn, pc)
            addr = f"({rn_e} {'+' if u else '-'} {off}u)"
            if is_dp:
                dd = vd_lo
                if l_bit: return f"c->vfp.u64[{dd}] = v3ds_ld64({addr});"
                return f"v3ds_st64({addr}, c->vfp.u64[{dd}]);"
            else:
                sd = (vd_lo << 1) | d_bit
                if l_bit: return f"c->vfp.u32[{sd}] = v3ds_ld32({addr});"
                return f"v3ds_st32({addr}, c->vfp.u32[{sd}]);"

        # VLDM / VSTM
        bytes_tot = imm8 * 4
        start_e = f"c->r[{rn}]" if u else f"(c->r[{rn}] - {bytes_tot}u)"
        parts = [f"t0 = {start_e};"]
        if is_dp:
            cnt = imm8 >> 1
            dd = vd_lo
            for i in range(cnt):
                if l_bit: parts.append(f"c->vfp.u64[{dd+i}] = v3ds_ld64(t0 + {i*8}u);")
                else:     parts.append(f"v3ds_st64(t0 + {i*8}u, c->vfp.u64[{dd+i}]);")
        else:
            sd = (vd_lo << 1) | d_bit
            for i in range(imm8):
                if sd + i < 32:
                    if l_bit: parts.append(f"c->vfp.u32[{sd+i}] = v3ds_ld32(t0 + {i*4}u);")
                    else:     parts.append(f"v3ds_st32(t0 + {i*4}u, c->vfp.u32[{sd+i}]);")
        if w_bit:
            parts.append(f"c->r[{rn}] {'+=' if u else '-='} {bytes_tot}u;")
        return " ".join(parts)

    def lift_vfp_dp(self, pc: int, w: int) -> str:
        is_dp = (((w >> 8) & 0xF) == 11)
        # Register transfer (bit 4 == 1): VMOV core<->single, VMRS, VMSR
        if (w & 0x10):
            op = (w >> 20) & 0xF
            rt = (w >> 12) & 0xF
            vn = ((w >> 16) & 0xF)
            n_bit = (w >> 7) & 1
            sn = (vn << 1) | n_bit
            if op == 0xF and vn == 1:  # VMRS rt, FPSCR
                if rt == 15:
                    return "c->nf=(c->fpscr>>31)&1; c->zf=(c->fpscr>>30)&1; c->cf=(c->fpscr>>29)&1; c->vf=(c->fpscr>>28)&1;"
                return f"c->r[{rt}] = c->fpscr;"
            if op == 0xE and vn == 1:  # VMSR FPSCR, rt
                return f"c->fpscr = c->r[{rt}];"
            if op == 0x1:  # VMOV rt, sn
                return f"c->r[{rt}] = c->vfp.u32[{sn}];"
            if op == 0x0:  # VMOV sn, rt
                return f"c->vfp.u32[{sn}] = c->r[{rt}];"
            return f"/* vfp_xfer 0x{w:08X} */"

        # VFP arithmetic (bit 4 == 0)
        d_bit = (w >> 22) & 1; n_bit = (w >> 7) & 1; m_bit = (w >> 5) & 1
        vd_f = (w >> 12) & 0xF; vn_f = (w >> 16) & 0xF; vm_f = w & 0xF
        if is_dp:
            vd, vn, vm = f"c->vfp.d[{vd_f}]", f"c->vfp.d[{vn_f}]", f"c->vfp.d[{vm_f}]"
            ft = "double"
        else:
            vd = f"c->vfp.s[{(vd_f << 1) | d_bit}]"
            vn = f"c->vfp.s[{(vn_f << 1) | n_bit}]"
            vm = f"c->vfp.s[{(vm_f << 1) | m_bit}]"
            ft = "float"

        opc1 = ((w >> 23) & 1) << 2 | ((w >> 20) & 3)
        opc3 = (w >> 6) & 1

        if opc1 == 0:   return f"{vd} {'-=' if opc3 else '+='} {vn} * {vm};"                  # VMLA/VMLS
        if opc1 == 1:   return f"{vd} = -({vd}) {'-' if opc3 else '+'} ({vn} * {vm});"        # VNMLS(0)/VNMLA(1)
        if opc1 == 2:   return f"{vd} = {'-' if opc3 else ''}({vn} * {vm});"                  # VMUL/VNMUL
        if opc1 == 3:   return f"{vd} = {vn} {'-' if opc3 else '+'} {vm};"                    # VADD/VSUB
        if opc1 == 4:   return f"{vd} = {vn} / {vm};"                                         # VDIV
        if opc1 == 7:
            if opc3 == 0:  # VMOV imm (VFPv3)
                imm8 = ((w >> 12) & 0xF0) | (w & 0xF)
                return f"/* vmov_imm {imm8} */"
            # Unary ops (opc1 == 7, opc3 == 1, opc2 = vn_f, bit 7 distinguishes pairs)
            b7 = (w >> 7) & 1
            if vn_f == 0:
                return f"{vd} = ({ft})fabs({vm});" if b7 else f"{vd} = {vm};"                 # VABS(1) / VMOV(0)
            if vn_f == 1:
                return f"{vd} = ({ft})sqrt({vm});" if b7 else f"{vd} = -({vm});"              # VSQRT(1) / VNEG(0)
            if vn_f == 4:   return f"v3ds_vfp_cmp_{'f64' if is_dp else 'f32'}(c, {vd}, {vm});"  # VCMP
            if vn_f == 5:   return f"v3ds_vfp_cmp_{'f64' if is_dp else 'f32'}(c, {vd}, 0.0);"   # VCMP #0
            if vn_f == 7:   # VCVT f32 <-> f64
                if is_dp:
                    sd = (vd_f << 1) | d_bit
                    return f"c->vfp.s[{sd}] = (float)c->vfp.d[{vm_f}];"
                else:
                    sm = (vm_f << 1) | m_bit
                    return f"c->vfp.d[{vd_f}] = (double)c->vfp.s[{sm}];"
            if vn_f == 8:   # VCVT int -> float/double (s32 if bit7 else u32)
                sm = (vm_f << 1) | m_bit
                src = f"(int32_t)c->vfp.u32[{sm}]" if b7 else f"c->vfp.u32[{sm}]"
                return f"{vd} = ({ft})({src});"
            if vn_f == 12:  # VCVT float/double -> u32
                sd = (vd_f << 1) | d_bit
                return f"c->vfp.u32[{sd}] = (uint32_t)({vm} < 0 ? 0 : {vm});"
            if vn_f == 13:  # VCVT float/double -> s32
                sd = (vd_f << 1) | d_bit
                return f"c->vfp.u32[{sd}] = (uint32_t)(int32_t)({vm});"

        self.unhandled["vfp_dp"] += 1
        return f"/* vfp_dp 0x{w:08X} */"


def main():
    ap = argparse.ArgumentParser(description="Vita3DS ARMv6K+VFPv2 -> C++ Static Recompiler")
    ap.add_argument("cci", help="Path to decrypted .cci, .cxi, .3dsx, or raw ARM binary (with --raw-arm)")
    ap.add_argument("-o", "--out-dir", required=True, help="Output directory for generated C++")
    ap.add_argument("--chunks", type=int, default=16, help="Number of .cpp translation unit chunks")
    ap.add_argument("--emit-code-bin", action="store_true", help="Also emit decompressed code.bin into out-dir")
    ap.add_argument("--raw-arm", action="store_true", help="Treat input as raw ARMv6K machine code at 0x00100000")
    args = ap.parse_args()

    os.makedirs(args.out_dir, exist_ok=True)
    img = load_image(args.cci, raw_arm=args.raw_arm)
    print(f"Loaded '{img['title']}': .text=0x{img['text_addr']:08X} ({img['text_size']}B), "
          f".rodata=0x{img['ro_addr']:08X}, .data=0x{img['data_addr']:08X}, .bss=0x{img['bss_size']:X}")

    sorted_fns, lit_addrs = discover_functions(img)
    fn_set = set(sorted_fns)
    print(f"Discovered {len(sorted_fns):,} functions ({len(lit_addrs):,} literal pool words)")

    lifter = ArmLifter(img, fn_set, lit_addrs)
    text_end = img["text_addr"] + img["text_size"]

    # Emit header declaring all functions + ExHeader layout metadata
    with open(os.path.join(args.out_dir, "gen_meta.h"), "w", encoding="utf-8") as hf:
        hf.write("#pragma once\n#include <vita3ds/v3ds_os.h>\n\n")
        hf.write(f"#define V3DS_GEN_TEXT_ADDR  0x{img['text_addr']:08X}u\n")
        hf.write(f"#define V3DS_GEN_TEXT_PAGES {img['text_pages']}u\n")
        hf.write(f"#define V3DS_GEN_TEXT_SIZE  0x{img['text_size']:08X}u\n")
        hf.write(f"#define V3DS_GEN_RO_ADDR    0x{img['ro_addr']:08X}u\n")
        hf.write(f"#define V3DS_GEN_RO_PAGES   {img['ro_pages']}u\n")
        hf.write(f"#define V3DS_GEN_DATA_ADDR  0x{img['data_addr']:08X}u\n")
        hf.write(f"#define V3DS_GEN_DATA_PAGES {img['data_pages']}u\n")
        hf.write(f"#define V3DS_GEN_BSS_SIZE   0x{img['bss_size']:08X}u\n")
        hf.write(f"#define V3DS_GEN_STACK_SIZE 0x{img['stack_size']:08X}u\n")
        hf.write(f"#define V3DS_GEN_FN_COUNT   {len(sorted_fns)}u\n\n")
        hf.write("extern \"C\" {\n")
        hf.write("void v3ds_gen_register_table(void);\n")
        for va in sorted_fns:
            hf.write(f"void fn_{va:08X}(V3dsCpu *c);\n")
        hf.write("}\n")

    # Emit chunked .cpp files
    n_chunks = max(1, args.chunks)
    per_chunk = (len(sorted_fns) + n_chunks - 1) // n_chunks
    for ci in range(n_chunks):
        lo = ci * per_chunk
        hi = min(len(sorted_fns), lo + per_chunk)
        cpath = os.path.join(args.out_dir, f"gen_{ci:02d}.cpp")
        with open(cpath, "w", encoding="utf-8") as cf:
            cf.write('#include "gen_meta.h"\n\nextern "C" {\n\n')
            for i in range(lo, hi):
                s = sorted_fns[i]
                e = sorted_fns[i + 1] if i + 1 < len(sorted_fns) else text_end
                cf.write(lifter.lift_function(s, e))
                cf.write("\n\n")
            cf.write("} // extern C\n")

    # Emit O(1) indirect dispatch table
    with open(os.path.join(args.out_dir, "gen_table.cpp"), "w", encoding="utf-8") as tf:
        tf.write('#include "gen_meta.h"\n#include <stdlib.h>\n\n')
        tf.write("extern \"C\" void v3ds_gen_register_table(void) {\n")
        tf.write("    const uint32_t nslots = (V3DS_GEN_TEXT_SIZE + 3u) >> 2;\n")
        tf.write("    V3dsFn *tbl = (V3dsFn *)calloc(nslots, sizeof(V3dsFn));\n")
        tf.write("    if (!tbl) return;\n")
        for va in sorted_fns:
            slot = (va - img["text_addr"]) >> 2
            tf.write(f"    tbl[{slot}] = fn_{va:08X};\n")
        tf.write("    v3ds_set_fn_table(tbl, V3DS_GEN_TEXT_ADDR, V3DS_GEN_TEXT_SIZE);\n")
        tf.write("}\n")

    if args.emit_code_bin:
        with open(os.path.join(args.out_dir, "code.bin"), "wb") as bf:
            bf.write(img["code"])

    print(f"Emitted {n_chunks} chunks + gen_table.cpp into {args.out_dir}")
    if lifter.unhandled:
        print("Unhandled opcode counts:", dict(lifter.unhandled))


if __name__ == "__main__":
    main()
