#!/usr/bin/env python3
"""Convert MaxHEN-PS4.elf to a verified flat MaxHEN-PS4.bin payload.

Guarantees required by PS4 WebKit (pOOBs4), Vue, BinLoader (:9090), PPPwn,
and ESP hosts that jump directly to offset 0 of the loaded .bin buffer:
  1. ELF entry point (e_entry) is 0x0 (_bin_entry -> jmp _start).
  2. Lowest PT_LOAD vaddr is 0x0 (file offset == VMA).
  3. Byte 0 of the resulting .bin is 0xE9 (x86-64 near relative jmp to _start).
  4. Output .bin is zero-padded to align_up(max(p_vaddr + p_memsz), 0x4000)
     so .bss is covered inside the loader's RWX allocation and pre-zeroed.
"""

import argparse
import os
import struct
import subprocess
import sys

PS4_PAGE_SIZE = 0x4000
PT_LOAD = 1
ELF64_EHDR_FMT = "<16sHHIQQQIHHHHHH"
ELF64_PHDR_FMT = "<IIQQQQQQ"


def align_up(value: int, alignment: int) -> int:
    return (value + alignment - 1) & ~(alignment - 1)


def inspect_elf(elf_path: str) -> tuple[int, int, int]:
    with open(elf_path, "rb") as f:
        ehdr_bytes = f.read(struct.calcsize(ELF64_EHDR_FMT))
        if len(ehdr_bytes) < struct.calcsize(ELF64_EHDR_FMT):
            raise RuntimeError(f"{elf_path}: truncated ELF64 header")
        (
            e_ident,
            _e_type,
            _e_machine,
            _e_version,
            e_entry,
            e_phoff,
            _e_shoff,
            _e_flags,
            _e_ehsize,
            e_phentsize,
            e_phnum,
            _e_shentsize,
            _e_shnum,
            _e_shstrndx,
        ) = struct.unpack(ELF64_EHDR_FMT, ehdr_bytes)

        if e_ident[:4] != b"\x7fELF" or e_ident[4] != 2:
            raise RuntimeError(f"{elf_path}: not a 64-bit ELF")

        phdr_size = struct.calcsize(ELF64_PHDR_FMT)
        if e_phentsize < phdr_size or e_phnum == 0:
            raise RuntimeError(f"{elf_path}: invalid program headers")

        min_vaddr = None
        max_vaddr = 0
        for i in range(e_phnum):
            f.seek(e_phoff + i * e_phentsize)
            ph_bytes = f.read(phdr_size)
            if len(ph_bytes) < phdr_size:
                raise RuntimeError(f"{elf_path}: truncated PT_LOAD header {i}")
            p_type, _p_flags, _p_off, p_vaddr, _p_paddr, _p_filesz, p_memsz, _p_align = (
                struct.unpack(ELF64_PHDR_FMT, ph_bytes)
            )
            if p_type != PT_LOAD:
                continue
            if min_vaddr is None or p_vaddr < min_vaddr:
                min_vaddr = p_vaddr
            end_vaddr = p_vaddr + p_memsz
            if end_vaddr > max_vaddr:
                max_vaddr = end_vaddr

    if min_vaddr is None or max_vaddr <= min_vaddr:
        raise RuntimeError(f"{elf_path}: no valid PT_LOAD segments")
    return e_entry, min_vaddr, max_vaddr


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("elf", help="Input MaxHEN-PS4.elf path")
    parser.add_argument("bin", help="Output MaxHEN-PS4.bin path")
    parser.add_argument("--objcopy", default="llvm-objcopy", help="objcopy binary")
    args = parser.parse_args()

    e_entry, min_vaddr, max_vaddr = inspect_elf(args.elf)
    if min_vaddr != 0:
        raise RuntimeError(f"Expected min PT_LOAD vaddr 0x0, got 0x{min_vaddr:x}")
    if e_entry != 0:
        raise RuntimeError(
            f"Expected e_entry == 0x0 (_bin_entry trampoline), got 0x{e_entry:x}"
        )

    subprocess.run(
        [args.objcopy, "-O", "binary", args.elf, args.bin],
        check=True,
    )

    with open(args.bin, "r+b") as f:
        head = f.read(5)
        if len(head) < 5 or head[0] != 0xE9:
            got = head.hex() if head else "<empty>"
            raise RuntimeError(
                f"Expected offset 0 of {args.bin} to start with 0xE9 (jmp _start), got {got}"
            )
        rel32 = struct.unpack("<i", head[1:5])[0]
        target = 5 + rel32
        if target <= 0 or target >= max_vaddr:
            raise RuntimeError(
                f"Entry jump target 0x{target:x} is outside image [0x0, 0x{max_vaddr:x})"
            )

        f.seek(0, os.SEEK_END)
        raw_size = f.tell()
        padded_size = align_up(max_vaddr, PS4_PAGE_SIZE)
        if padded_size > raw_size:
            f.write(b"\x00" * (padded_size - raw_size))
        final_size = f.tell()

    print(
        f"[elf_to_ps4_bin] OK: entry=0x{e_entry:x} -> jmp 0x{target:x}, "
        f"raw={raw_size} B, memsz=0x{max_vaddr:x}, padded={final_size} B"
    )
    return 0


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except Exception as exc:
        print(f"[elf_to_ps4_bin] ERROR: {exc}", file=sys.stderr)
        raise SystemExit(1)
