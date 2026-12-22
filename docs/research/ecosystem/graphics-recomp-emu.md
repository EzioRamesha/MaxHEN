# Graphics, Recompilations, Emulators & Compatibility Runtimes

> Synthesized from Batch 6 (`65` emulator repos) & Batch 7 (`74` recomp/port repos) + `ps5_ia` (`9` GPU/AI repos).

---

## 1. Dominant PS5 Graphics & Compute Stacks
1. **Vulkan / Mesa RADV (`mihawk-99/PS5_Vulkan`, `PS5_VulkanTemplate`):**
   - Powers heavy 3D ports (Xbox 360 ReXGlue, Switch/Wii U/GC Aurora+Dawn, RT64, `Quake3e`, `vkQuake`, `Doom 3`, Zink+RADV, Wine/DXVK/`vkd3d-proton`, and `llama.cpp` / `stable-diffusion.cpp` ggml-Vulkan AI). Supports 4K120 via `VK_KHR_display` on `VideoOut`.
2. **OpenGL / AGC (`blackbearreloaded/ps5-opengl`, direct AGC compute):**
   - Powers `oot64-ps5`, `tmm64-ps5`, `ac-ps5`, `PS5_Sunshine`, `morrowind-ps5`, `stk-ps5`, `ps5-doom`.
3. **Memory Budget Reality (Payloads vs Native Titles):**
   - Background **ELF payloads** get **`~6 GiB` RAM and NO GPU**.
   - **Native signed/fake-signed titles** get **`~11.4–12 GiB` shared direct memory + RDNA 2 GPU** (`PS5LM-Plus`: 124 tok/s vs ~1 tok/min as CPU payload; `GETSU-SOTF` uses Wine pagefile + lazy commit + VRAM budget cap).

---

## 2. Critical Runtime & Sandbox Contracts for Titles/Emulators
- **>2× `kstuff` FPS Penalty (`mihawk-99/PS5_vkQuake`):**
  - 4K120 benchmark: **119.88 FPS** with `kstuff` paused vs **52–55 FPS** with `kstuff` active.
- **Directory Listing Blocked in Title Sandbox (`psp5`, `mupen64plus-ps5`, `pico8-ps5`):**
  - Sandboxed titles can open known paths but **cannot `readdir` `/mnt/usb*` or `/mnt/ext*`** without a HEN whitelist or `elfldr:9021` elevation helper.
- **Mandatory Safe Exit & Power Ticks (`Yahballon/*`, `Vita3K-PS5`):**
  - `exit(0)` triggers **`SIGSYS` (signal 12)** -> must use `sceSystemServiceLoadExec("exit", nullptr)`.
  - `Boost::filesystem::remove_all` fails in sandbox -> use `unlinkat` traversal.
  - Long installs/unpacks need `sceSystemServicePowerTick` to prevent idle sleep.
- **`statfs` Not Exported to Titles (`LostOdysseyRecompPS5`):**
  - Fallback to a small test-write check when selecting writable storage.
- **RPCS3 Licensing Rule (`KB-RPCS3`, `PS5_RPCS3`, `rpcs3-PS5`):**
  - RPCS3 is **GPL-2.0-only**, while `PS5_Vulkan` / `PS5_RetroArch` / `ps5-payload-sdk` are **GPL-3.0**. Combined binaries **cannot** be legally redistributed.

---

## 3. Solving "No Dynamic Code Loading" in Recomp Ports
1. **Static Symbol Prefixing / Prelinking (`Spider-Man-Edge-Of-Time-PS5`):** Merge `GameLogic.dll` via `prelink_module.py` into one static object.
2. **Runtime + Private `.module` Split (`fh-ps5`, `naruto-ps5`):** `eboot.bin` loads user-built `.module` onto PS5 direct memory with **16 KiB-page write watches**.
3. **On-Console Codegen / Extraction (`SavageWindRecomp`, `sfiii-ps5`, `PS5_Ghostship`):** Recompile/extract assets directly on console into `/data/<app>/` (atomic stage-then-move so ShadowMountPlus never indexes partial dirs).
4. **ARM64→x86-64 Dynamic Translation (`ZiZc3/Hydroid`):** Loads `arm64-v8a` Android `.so`s and translates ARM64→x86-64 on the fly with bionic/syscall/OpenAL shims.
