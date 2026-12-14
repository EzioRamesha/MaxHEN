/* Copyright (C) 2026 MaxHEN / Ezio/Ramesh
 *
 * Flat-BIN entry trampoline placed at offset 0 of MaxHEN-PS4.bin / .elf.
 *
 * PS4 WebKit (pOOBs4), Vue, BinLoader (:9090), PPPwn, and ESP hosts load
 * MaxHEN-PS4.bin into RWX memory and jump directly to byte offset 0.
 * Tail-jumping to ps4-payload-sdk's _start preserves the caller's stack
 * alignment and return address while executing full CRT initialization
 * (__klog_init, __kernel_init, __rtld_init, __patch_init, .init_array, main).
 *
 * ELF loaders (elfldr :9021) jump to e_entry (_bin_entry == 0x0) and follow
 * the exact same tail-jump to _start.
 */

.section .text, "ax", @progbits
.global _bin_entry
.type _bin_entry, @function
_bin_entry:
  jmp _start
.size _bin_entry, . - _bin_entry
