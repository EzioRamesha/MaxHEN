# MaxHEN PS4 (`__ORBIS__`) Platform Target

This directory holds PS4-specific stubs and platform shims for `MAXHEN_PLATFORM=PS4` (`PS4_PAYLOAD_SDK` / `orbis-clang`, `-march=btver2`, `-D__ORBIS__ -DPS4`).

## Porting Phases (on `feat/ps4-support`)
1. **Build & Toolchain:** `MAXHEN_PLATFORM=PS4` in `source/CMakeLists.txt` and `source/cmake/MaxTarget.cmake` + `source/include/max/console.h`.
2. **PS4 Kernel & `SceShellUI` Injection:** `ptrace`-based ELF injection into PS4 `SceShellUI` and PS4 4.74–14.04 firmware tables in `libmax_platform` / `libmax_proc` / `bootstrapper`.
3. **PS4 Toolbox & Quick Menu:** `#ifdef __ORBIS__` Mono/PUI Settings detours, `Sce.Vsh.ShellUI.QuickMenu` shortcuts, and `libkernel` debug gates in `source/shellui`.
4. **PS4 Daemon Services:** PS4 PKG installer (`12800`), BIN loader (`9090`), and `kstuff` integration.
