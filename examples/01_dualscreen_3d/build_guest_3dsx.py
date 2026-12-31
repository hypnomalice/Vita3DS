#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""
Clean-room ARMv6K + VFPv2 assembler that builds a genuine Nintendo 3DS .3dsx
guest binary (`guest_demo.3dsx`) for Vita3DS end-to-end verification and the
live PS Vita Dual-Screen 3D Showcase.

Exports two ARM11 functions discovered & lifted by tools/v3ds_recomp.py:
  - fn_00100000 (guest_init_3ds_os):
      r0 = GuestState* VA
      Calls SVC 0x01 (ControlMemory LINEAR 256 KiB), SVC 0x2D ("srv:"),
      SVC 0x32 (GetServiceHandle("gsp::Gpu"), RegisterInterruptRelayQueue,
                GetServiceHandle("hid:USER"), GetIPCHandles),
      SVC 0x17 (CreateEvent), SVC 0x1F (MapMemoryBlock for GSP & HID shmem).
  - fn_001000XX (guest_frame_step):
      r0 = GuestState* VA
      Increments frame_count, advances yaw/pitch using VFPv2 VLDR/VADD.F32/VSTR,
      reads live 3DS touch state from HID SharedMem (0x100200A8),
      and triggers GSP GPU command submission via SVC 0x32 TriggerCmdReqQueue!
"""

import argparse
import os
import struct


class ArmAsm:
    def __init__(self, base_va=0x00100000):
        self.base_va = base_va
        self.words = []
        self.labels = {}
        self.lit_fixups = []  # (word_idx, reg, value)
        self.literals = []    # (value, label_idx)

    def pc(self):
        return self.base_va + len(self.words) * 4

    def label(self, name):
        self.labels[name] = self.pc()

    def emit(self, w):
        self.words.append(w & 0xFFFFFFFF)

    def stmfd_sp(self, regmask):
        self.emit(0xE92D0000 | (regmask & 0xFFFF))

    def ldmfd_sp(self, regmask):
        self.emit(0xE8BD0000 | (regmask & 0xFFFF))

    def mov_imm(self, rd, imm8):
        self.emit(0xE3A00000 | (rd << 12) | (imm8 & 0xFF))

    def mov_reg(self, rd, rm):
        self.emit(0xE1A00000 | (rd << 12) | (rm & 0xF))

    def add_imm(self, rd, rn, imm8):
        self.emit(0xE2800000 | (rn << 16) | (rd << 12) | (imm8 & 0xFF))

    def add_reg(self, rd, rn, rm):
        self.emit(0xE0800000 | (rn << 16) | (rd << 12) | (rm & 0xF))

    def lsl_imm(self, rd, rm, sh):
        self.emit(0xE1A00000 | (rd << 12) | ((sh & 31) << 7) | (rm & 0xF))

    def ldr_imm(self, rd, rn, off):
        self.emit(0xE5900000 | (rn << 16) | (rd << 12) | (off & 0xFFF))

    def str_imm(self, rd, rn, off):
        self.emit(0xE5800000 | (rn << 16) | (rd << 12) | (off & 0xFFF))

    def ldr_lit(self, rd, val):
        idx = len(self.words)
        self.emit(0xE59F0000 | (rd << 12))
        self.lit_fixups.append((idx, rd, val & 0xFFFFFFFF))

    def mrc_tls(self, rd):
        # MRC p15, 0, Rd, c13, c0, 3
        self.emit(0xEE1D0F70 | (rd << 12))

    def svc(self, num):
        self.emit(0xEF000000 | (num & 0xFFFFFF))

    def vldr_s(self, sn, rn, off_bytes):
        assert (off_bytes & 3) == 0
        d = sn & 1
        vd = (sn >> 1) & 0xF
        self.emit(0xED900A00 | (d << 22) | (rn << 16) | (vd << 12) | ((off_bytes >> 2) & 0xFF))

    def vstr_s(self, sn, rn, off_bytes):
        assert (off_bytes & 3) == 0
        d = sn & 1
        vd = (sn >> 1) & 0xF
        self.emit(0xED800A00 | (d << 22) | (rn << 16) | (vd << 12) | ((off_bytes >> 2) & 0xFF))

    def vadd_f32(self, sd, sn, sm):
        d = sd & 1
        vd = (sd >> 1) & 0xF
        n = sn & 1
        vn = (sn >> 1) & 0xF
        m = sm & 1
        vm = (sm >> 1) & 0xF
        self.emit(0xEE300A00 | (d << 22) | (vn << 16) | (vd << 12) | (n << 7) | (m << 5) | vm)

    def flush_literals(self):
        pool_map = {}
        for idx, rd, val in self.lit_fixups:
            if val not in pool_map:
                pool_map[val] = self.pc()
                self.emit(val)
            lit_va = pool_map[val]
            insn_va = self.base_va + idx * 4
            delta = lit_va - (insn_va + 8)
            assert 0 <= delta < 0x1000, f"Literal out of range: {delta}"
            self.words[idx] = 0xE59F0000 | (rd << 12) | delta
        self.lit_fixups.clear()

    def to_bytes(self):
        return b"".join(struct.pack("<I", w) for w in self.words)


def build_guest_3dsx(out_path: str):
    a = ArmAsm(0x00100000)

    # Rodata sits at 0x00101000 (code_al = 0x1000)
    ro_srv_str = 0x00101000

    # ================================================================
    # Function 1: guest_init_3ds_os(GuestState *st) at 0x00100000
    # ================================================================
    a.label("guest_init_3ds_os")
    a.stmfd_sp(0x40F0)  # push {r4-r7, lr}
    a.mov_reg(4, 0)     # r4 = GuestState*
    a.mrc_tls(5)        # r5 = TLS VA
    a.add_imm(5, 5, 0x80)  # r5 = TLS IPC cmdbuf (TLS + 0x80)

    # 1. SVC 0x01 ControlMemory: commit 256 KiB linear FCRAM (MEMOP_COMMIT|MEMOP_LINEAR = 0x10003)
    a.ldr_lit(0, 0x00010003)
    a.mov_imm(1, 0)
    a.mov_imm(2, 0)
    a.ldr_lit(3, 0x00040000)  # 256 KiB
    a.svc(0x01)
    a.str_imm(1, 4, 0x00)     # st->linear_va = r1

    # 2. SVC 0x2D ConnectToPort("srv:")
    a.mov_imm(0, 0)
    a.ldr_lit(1, ro_srv_str)  # "srv:" in .rodata
    a.svc(0x2D)
    a.mov_reg(6, 1)           # r6 = h_srv
    a.str_imm(6, 4, 0x04)     # st->h_srv = h_srv

    # 3. GetServiceHandle("gsp::Gpu") via SVC 0x32
    a.ldr_lit(0, 0x00050100)
    a.str_imm(0, 5, 0x00)
    a.ldr_lit(0, int.from_bytes(b"gsp:", "little"))
    a.str_imm(0, 5, 0x04)
    a.ldr_lit(0, int.from_bytes(b":Gpu", "little"))
    a.str_imm(0, 5, 0x08)
    a.mov_imm(0, 8)
    a.str_imm(0, 5, 0x0C)
    a.mov_reg(0, 6)
    a.svc(0x32)
    a.ldr_imm(7, 5, 0x0C)     # r7 = h_gsp
    a.str_imm(7, 4, 0x08)     # st->h_gsp = h_gsp

    # 4. CreateEvent (SVC 0x17) + RegisterInterruptRelayQueue (0x00130042)
    a.mov_imm(0, 0)
    a.mov_imm(1, 0)
    a.svc(0x17)               # r1 = h_irq_event
    a.ldr_lit(0, 0x00130042)
    a.str_imm(0, 5, 0x00)
    a.mov_imm(0, 1)
    a.str_imm(0, 5, 0x04)
    a.mov_imm(0, 0)
    a.str_imm(0, 5, 0x08)
    a.str_imm(1, 5, 0x0C)     # h_irq_event
    a.mov_reg(0, 7)           # h_gsp
    a.svc(0x32)
    a.ldr_imm(0, 5, 0x10)     # r0 = h_gsp_shmem

    # MapMemoryBlock(h_gsp_shmem, 0x10010000, 3, 3) via SVC 0x1F
    a.ldr_lit(1, 0x10010000)
    a.mov_imm(2, 3)
    a.mov_imm(3, 3)
    a.svc(0x1F)
    a.ldr_lit(0, 0x10010000)
    a.str_imm(0, 4, 0x0C)     # st->gsp_shmem_va = 0x10010000

    # 5. GetServiceHandle("hid:USER") via SVC 0x32
    a.ldr_lit(0, 0x00050100)
    a.str_imm(0, 5, 0x00)
    a.ldr_lit(0, int.from_bytes(b"hid:", "little"))
    a.str_imm(0, 5, 0x04)
    a.ldr_lit(0, int.from_bytes(b"USER", "little"))
    a.str_imm(0, 5, 0x08)
    a.mov_imm(0, 8)
    a.str_imm(0, 5, 0x0C)
    a.mov_reg(0, 6)           # h_srv
    a.svc(0x32)
    a.ldr_imm(0, 5, 0x0C)     # r0 = h_hid

    # HID GetIPCHandles (0x000A0000) -> cmd[3] = h_hid_shmem
    a.ldr_lit(1, 0x000A0000)
    a.str_imm(1, 5, 0x00)
    a.svc(0x32)
    a.ldr_imm(0, 5, 0x0C)     # r0 = h_hid_shmem
    a.ldr_lit(1, 0x10020000)
    a.mov_imm(2, 3)
    a.mov_imm(3, 3)
    a.svc(0x1F)
    a.ldr_lit(0, 0x10020000)
    a.str_imm(0, 4, 0x10)     # st->hid_shmem_va = 0x10020000

    a.mov_imm(0, 0)
    a.ldmfd_sp(0x80F0)  # pop {r4-r7, pc}
    a.flush_literals()

    # ================================================================
    # Function 2: guest_frame_step(GuestState *st)
    # ================================================================
    a.label("guest_frame_step")
    a.stmfd_sp(0x40F0)  # push {r4-r7, lr}
    a.mov_reg(4, 0)     # r4 = GuestState*
    a.mrc_tls(5)
    a.add_imm(5, 5, 0x80)  # r5 = TLS IPC cmdbuf

    # 1. frame_count++
    a.ldr_imm(0, 4, 0x14)
    a.add_imm(0, 0, 1)
    a.str_imm(0, 4, 0x14)

    # 2. VFPv2 single-precision float integration: yaw += yaw_step; pitch += pitch_step
    a.vldr_s(0, 4, 0x18)      # s0 = yaw
    a.vldr_s(1, 4, 0x1C)      # s1 = yaw_step
    a.vadd_f32(0, 0, 1)       # s0 = yaw + yaw_step
    a.vstr_s(0, 4, 0x18)

    a.vldr_s(2, 4, 0x20)      # s2 = pitch
    a.vldr_s(3, 4, 0x24)      # s3 = pitch_step
    a.vadd_f32(2, 2, 3)       # s2 = pitch + pitch_step
    a.vstr_s(2, 4, 0x20)

    # 3. Read live 3DS touch ring entry from HID SharedMem (0x100200A8):
    #    index at +0x10, entries start at +0x20, each entry is 8 bytes (xy, pressed)
    a.ldr_imm(6, 4, 0x10)     # r6 = hid_shmem_va
    a.add_imm(6, 6, 0xA8)     # r6 = touch_ring base
    a.ldr_imm(1, 6, 0x10)     # r1 = cur index (0..7)
    a.lsl_imm(1, 1, 3)        # r1 = idx * 8
    a.add_imm(6, 6, 0x20)     # r6 = entries base
    a.add_reg(6, 6, 1)        # r6 = &entries[idx]
    a.ldr_imm(2, 6, 0x00)     # r2 = touch_x | (touch_y << 16)
    a.ldr_imm(3, 6, 0x04)     # r3 = touch_pressed
    a.str_imm(2, 4, 0x28)     # st->touch_xy
    a.str_imm(3, 4, 0x2C)     # st->touch_pressed

    # 4. Submit queued PICA200 commands via GSP TriggerCmdReqQueue (0x000C0000)
    a.ldr_lit(0, 0x000C0000)
    a.str_imm(0, 5, 0x00)
    a.ldr_imm(0, 4, 0x08)     # r0 = st->h_gsp
    a.svc(0x32)

    a.mov_imm(0, 0)
    a.ldmfd_sp(0x80F0)  # pop {r4-r7, pc}
    a.flush_literals()

    code_bytes = a.to_bytes()
    ro_bytes = b"srv:\x00\x00\x00\x00"
    data_bytes = b""

    # Package as a clean-room Nintendo 3DS .3dsx file (32B hdr + 3x8B reloc hdrs + segments)
    hdr = struct.pack(
        "<4sHHIIIIII",
        b"3DSX",
        32,   # hdr_size
        8,    # reloc_hdr_size
        0,    # format_ver
        0,    # flags
        len(code_bytes),
        len(ro_bytes),
        len(data_bytes),
        0,    # bss_size
    )
    reloc_hdrs = struct.pack("<IIIIII", 0, 0, 0, 0, 0, 0)
    blob = hdr + reloc_hdrs + code_bytes + ro_bytes + data_bytes

    os.makedirs(os.path.dirname(os.path.abspath(out_path)), exist_ok=True)
    with open(out_path, "wb") as f:
        f.write(blob)

    print(
        f"Wrote {out_path} ({len(blob)} bytes): "
        f"guest_init_3ds_os=0x{a.labels['guest_init_3ds_os']:08X}, "
        f"guest_frame_step=0x{a.labels['guest_frame_step']:08X}"
    )
    return a.labels, blob


if __name__ == "__main__":
    ap = argparse.ArgumentParser()
    ap.add_argument("-o", "--output", required=True)
    ap.add_argument("--c-header", default="", help="Optional C header embedding the .3dsx bytes")
    args = ap.parse_args()
    labels, blob = build_guest_3dsx(args.output)
    if args.c_header:
        os.makedirs(os.path.dirname(os.path.abspath(args.c_header)), exist_ok=True)
        with open(args.c_header, "w", encoding="utf-8") as hf:
            hf.write("/* Auto-generated clean-room 3DSX binary */\n#pragma once\n#include <stdint.h>\n#include <stddef.h>\n\n")
            hf.write(f"#define V3DS_DEMO_INIT_VA 0x{labels['guest_init_3ds_os']:08X}u\n")
            hf.write(f"#define V3DS_DEMO_STEP_VA 0x{labels['guest_frame_step']:08X}u\n")
            hf.write(f"static const uint8_t kGuestDemo3dsx[{len(blob)}] = {{\n")
            for i in range(0, len(blob), 16):
                chunk = ", ".join(f"0x{b:02X}u" for b in blob[i : i + 16])
                hf.write(f"    {chunk},\n")
            hf.write("};\n")
