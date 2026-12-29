# MaxHEN 架构

MaxHEN 是 PS5 的 All-in-One Homebrew Enabler，提供提权、后台服务、Toolbox UI 和 fPKG/fSELF 支持。

| 维度 | 说明 |
|------|------|
| 目标平台 | PS5（Prospero），目标三元组 `x86_64-sie-ps5` |
| 定位 | 内核 exploit 之后加载的 **payload 套件**：提权、服务、Toolbox UI、fPKG/fSELF 支持等 |
| 许可证 | GPLv3 |
| 构建 | CMake + Ninja + `PS5_PAYLOAD_SDK`（clang） |

**运行时前置条件：** 必须先有 **外部 elfldr（端口 9021）** 完成首跳。bootstrapper 启动后会拉起 MaxHEN 自己的私有 **9020** `max_elfldr.elf`。用户 Payload 只能走 9020，并且必须取得加载器返回的精确 PID；失败时不做进程快照、不自动重试、也不回退 9021。9021 仅作为首次引导和 9020 恢复通道。

---

## 1. 总体架构

### 1.1 加载链路

```
[WebKit / IPV6 等 Kernel Exploit]
        │
        ▼
  MaxHEN.elf  (unpacker)
        │  LZMA 解压内嵌 bootstrapper
        │  经 9021 送出 bootstrapper.elf
        ▼
  bootstrapper.elf
        │  1. 提权 (elfldr_raise_privileges)
        │  2. remount /system、/system_ex
        │  3. unmount /update（阻止系统更新）
        │  4. 经 9021 启动内嵌 max_elfldr.elf（监听 9020）
        │  5. 将内嵌 ELF 字节经 9020 顺序启动：util → daemon
        │  6. 扫描并启动 /data/MaxHEN/plugins/ 下带 descriptor 的 .elf
        ▼
┌──────────────────────────┬──────────────────────────┐
│  util.elf                │  daemon.elf              │
│  工具服务守护 / Cheats   │  核心守护进程            │
└────────────┬─────────────┴────────────┬─────────────┘
             │                          │
             ▼                          ▼
          Unix IPC              inject shellui.elf
                                → SceShellUI (Toolbox)
```

用户自行加载 kstuff（fself / fpkg）。MaxHEN 不内嵌、不启动第二份。

**启动顺序串行：** util → daemon。

- util 先提供网络/IPC 等服务
- daemon 启动插件管理器，发现并管理 `/data/MaxHEN/plugins/` 中的外部插件
- daemon 再注入 Toolbox
- 注入前假定用户的 kstuff 已经稳定；再启动一份 kstuff 会内核 panic

若并行 ptrace 同一进程，容易导致 Toolbox 超时或崩溃。

### 1.2 构建嵌入关系

```
shellui.elf ───────┐
util.elf ──────────┼──► 单份嵌入 bootstrapper.elf
daemon.elf ────────┤         ▼ LZMA
max_elfldr.elf ──┘    bootstrapper.elf.lzma
                            │
                            ▼ 嵌入
                       MaxHEN.elf  (最终用户 payload)
```

运行时 `bootstrapper.elf` 将 `max_elfldr.elf`、`util.elf`、`daemon.elf`、`shellui.elf` 校验落盘至 `/data/MaxHEN/bin/` 并在 `/system_tmp/maxhen/runtime_bins.manifest` 发布当次引导权威大小与 SHA-1 清单；`daemon.elf` 不再重复 `.incbin` 大体积 ELF（释放 ~14.5 MB 常驻内存），仅在需要时按清单校验后通过私有 `:9020` `file:` URI 拉起 `util.elf`，或按需读入堆内存完成 `:9021` 裸字节恢复 / `SceShellUI` 注入后立即释放。

构建阶段（`scripts/build.sh`）：

1. 依赖检查与兼容 sync（不再下载或嵌入 kstuff）
2. CMake configure（`prospero-cmake` + Ninja）
3. 单次全量 `cmake --build` 按依赖图并行产出内部库、`shellui.elf`、`max_elfldr.elf`、`util.elf`、`daemon.elf`、`bootstrapper.elf`（及 `.lzma` 打包）与最终 `MaxHEN.elf`

> 用户 Payload 使用裸 `.elf` 文件，存放在 `/data/MaxHEN/payloads/`
> 或 USB 的 `.../payloads/` 目录。插件也是标准 `.elf`，但必须包含
> `.max_plugin` descriptor，并存放在 `/data/MaxHEN/plugins/`。

产物落在仓库根目录 `build/bin/`（静态库 `build/lib/`；CMake 树 `build/`）。

### 1.3 仓库布局

```
MaxHEN/
├── assets/           # 图标等
├── docs/             # 技术文档（含本文）
├── scripts/          # 构建与主机侧工具
├── source/           # CMake 主工程
│   ├── bootstrapper/ # 启动器
│   ├── daemon/       # 核心守护
│   ├── util/         # 工具守护（金手指、IPC 等）
│   ├── shellui/      # Toolbox
│   ├── unpacker/     # 最终 MaxHEN.elf
│   ├── max_elfldr_server/ # 私有 9020 运行时加载器
│   ├── libNineS/     # ShellUI 注入编排
│   ├── libmax_*    # 共享内部静态库（ipc/settings/proc/platform/ready/detour/fps/patch/payload/conflict/elfldr/sprx/rtld/lifecycle/plugin_*）
│   ├── common/       # 项目共享的底层实现
│   ├── include/      # 公共头文件
│   └── platform/ps5/stubs/ # PS5 系统库链接 stub
├── third_party/      # 外部源码与预编译依赖（miniz、cjson、7zip_sdk、unrar 等），无 git submodule
├── tools/            # NID stub 等仓库侧生成工具
└── .cache/           # 本地缓存（不提交；不再存放内嵌 kstuff）
```

---

## 2. 模块职责

### 2.1 `unpacker` → `MaxHEN.elf`

- 用户侧最终 payload
- 内嵌 **LZMA 压缩** 的 `bootstrapper.elf`
- 解压后通过 **9021** 发送并执行
- 依赖 7zip-sdk 的 LZMA 解码实现

### 2.2 `bootstrapper` → `bootstrapper.elf`（再压成 `.lzma`）

- 提权、分区 remount、阻止更新
- 以 `.incbin` 嵌入 `max_elfldr.elf`、`daemon.elf`、`util.elf` 与图标资源
- 先用外部 9021 启动内置 `max_elfldr.elf`，再通过 9020 启动 util / daemon
- 扫描并自动启动带 `.auto_start` 标记的用户 Payload ELF
- 可选日志端口 **9088**

关键启动策略：

1. 检查 `127.0.0.1:9021` 上的外部 elfldr（首跳必需）
2. 启动内置 `max_elfldr.elf`，并通过握手确认 `127.0.0.1:9020`
3. 顺序发送内部 ELF 字节：util → daemon；9020 是正常路径，9021 仅承担引导/恢复职责
4. 各子 ELF 启动后把主线程名设为稳定进程名（`max_util.elf` / `max_daemon.elf`）
5. 仅在 9020 健康时加载 `/data/MaxHEN/payloads/` 下带 `.auto_start` 的用户 `.elf`；插件由
   `libmax_plugin_manager` 扫描 `/data/MaxHEN/plugins/`，校验 `.max_plugin`
   descriptor 后按 `AUTO_START` 启动。已有有效 PID 记录时保持现有实例，否则必须取得精确 PID

不探测后补发 kstuff。用户的 kstuff 需在 MaxHEN 之前加载；`/data/MaxHEN/kstuff.elf` 与 `/mnt/usb0/no_kstuff` 不再被读取。

### 2.3 `daemon` → `daemon.elf`（Critical 守护进程）

- 依赖 `bootstrapper` 落盘的 `/data/MaxHEN/bin/{shellui,util,max_elfldr}.elf` 及 `/system_tmp/maxhen/runtime_bins.manifest` SHA-1 清单（不在进程内存中常驻大体积 `.incbin` 副本）
- 按需读盘校验 `shellui.elf` 后经 **libNineS** 注入 `SceShellUI` 并立即释放缓冲
- 按依赖顺序监视私有 9020 与 util：9020 异常时读盘校验 `max_elfldr.elf` 并通过外部 9021 发送裸字节恢复（兼容低于 v0.22 的外部 elfldr），再通过 9020 `file:` URI 恢复 util
- 9020 在同步加载 Payload 时发布 busy 标记，避免健康检查误杀；超过有界宽限期仍未恢复则按卡死处理
- Unix socket：`/system_tmp/maxhen/ipc/crit_service`
- IPC 前缀 `0x9000000`（`BREW_*`）
- 休息后 Toolbox 恢复：SceSysCore `NOTE_EXEC` 认出新 `NPXS40087`，等 `libSceNpTrophy.sprx` 与 `libSceNpTrophy2.sprx`，再按 `rest_mode.resume_reinject_delay_seconds` 等待后注入（参考 [kstuff-lite](https://github.com/EchoStretch/kstuff-lite)）
- Unix IPC 与 TCP **9048** 在 `accept` 失败时关闭并重新 listen（参考 [ps5-payload-manager](https://github.com/itsplk/ps5-payload-manager)）

主要能力：

- 重挂载、拷贝/删除目录、stat、chmod
- 启用 Toolbox
- 风扇阈值调整
- 强制杀进程 / 杀守护进程

### 2.4 `util` → `util.elf`（Utility 守护进程）

- 与 critical 分离，承载网络/IO 与较重业务，提高稳定性
- Unix socket：`/system_tmp/maxhen/ipc/util_service`
- IPC 前缀 `0x8000000`（`BREW_UTIL_*`）

| 服务 | 端口 / 入口 | 说明 |
|------|-------------|------|
| Cheats | IPC | flat-file cheat engine（multi-source `TITLE_VERSION[_PROCESS][_SOURCE_ID].ext` + mdbg/kdirect）；详见 [util_arch](util_arch/) |
| Toolbox 请求 | IPC | util 崩溃重拉后向 crit 请求 `BREW_ENABLE_TOOLBOX`；休息恢复在 daemon |

`ps5/klog.h` 的 `klog_printf` / `klog_puts` 用于写入内核日志，不提供 TCP 网络服务。

### 2.5 `shellui` → `shellui.elf`（Toolbox UI）

- 注入 `SceShellUI` 的 Mono 层
- 提供 Debug Settings 风格菜单与扩展入口
- 工具箱与子页菜单 XML 均由 `ps5ui::Page` 动态组装（`toolbox_xml.cpp`）

主要菜单能力：

- 内容安装与管理（系统 PkgInstaller UI、附加内容管理）
- Payload 与内核组件（用户 Payload；已安装外部插件。kstuff 由用户自行加载）
- 游戏辅助（金手指引擎、MaxHEN 游戏选项）
- 监控与显示（ShellUI 监控条、Title ID）
- 账号激活
- 系统与硬件（风扇、外置 HDD、BD 激活）
- 网络服务（Remote Play 配对）
- 操作偏好（工具箱语言、手柄快捷键）
- 高级调试 / 关于

USB Payloads uses `Sce.Vsh.AutoMounterWrapper`, following the native Package
Installer: `requestUsbMap(deviceId, "/", 1, 0, ...)`, read the returned root,
then `requestUsbUnmap(deviceId, "/")`. Scans and imports obtain separate access
scopes; import keeps access until the copy to `/user/data/MaxHEN/payloads`
finishes. New imports copy staged data into an exclusively created destination
instead of using hard links, with partial-file cleanup on handled failures.
The destination is visible during this copy. Replacement requires confirmation
and publishes the staged copy with `rename()`.

Installed payload details end with a confirmed Remove action, disabled while
the payload is running or launching. Stopped internal payloads can be deleted
with their auto-start, schedule and PID files; USB sources are excluded.
Removing a payload returns to the refreshed payload list.

Remote Play 由 `remote_play.cpp` 负责：通过 `libSceRemoteplay.sprx` 解析
原生 `sceRemoteplay*` API，启用 Remote Play 注册表设置，生成 PIN，并在后台
确认客户端注册。视频串流与客户端传输仍由 PS5 原生 Remote Play 服务处理；
MaxHEN 只负责配对和设备注册。配对信息可从网络页面保存到 USB。

注入路径详见 [shellui-injection.md](shellui-injection.md)。

HomeUI 顶部导航和 Settings Debug Settings 入口按固件 profile 覆盖 2.30–13.60；11.00 起 Settings 走 `debug_settings_old`。

监控条 FPS 由 daemon skip-hook 采样：`libmax_fps` 通过 `/dev/dce` ioctl
和 DMAP 读取游戏加载的 `libSceAgcDriver`，ShellUI 负责显示 FPS、CPU、GPU、
RAM 与 IP。采样实现参考 [PHU Games Tools](https://github.com/ArkSama)（ArkSama）。

### 2.6 内部静态库

| 库 | 作用 |
|----|------|
| **libmax_elfldr** | **唯一** ptrace/`pt_*` + inject 侧 `elfldr_load` / `elfldr_payload_args` / 内置 loader 侧 `elfldr_spawn` / `elfldr_read` / `elfldr_raise_privileges`；**authid 不在每条 ptrace 上翻转**（由 inject 入口一次提权） |
| **libNineS** | 进程注入编排（`inject_elf` / stager）；**proc/ucred → libmax_proc**；**pt/elfldr → libmax_elfldr** |
| **libmax_ipc** | **客户端**（injectee 双单例）+ **服务端传输环**（`ipc_server`：listen/accept/loop/reply；`accept` 失败重绑参考 ps5-payload-manager）；daemon/util/shellui 共用 |
| **libmax_settings** | 统一 `config.ini` schema；各进程以 `max::Settings g_settings` 为真相源 |
| **libmax_fps** | skip-hook FPS 采样（PHU Tier 1A/1E/1F 公式、100 样本 multi-pass 校准、缓存 DMAP 物理地址、`/dev/dce` / AgcDriver / seqlock 发布）；实现来自 [PHU Games Tools](https://github.com/ArkSama) |
| **libmax_sprx** | 标准 SPRX/PRX 加载用例与最小 INI `SprxCatalog`；策略层与 ptrace 运行时解耦，生产适配器通过远程 `pthread_create` 调用 `sceKernelLoadStartModule`，支持幂等检查、超时、返回码、依赖排序和临时内存清理 |
| **libmax_detour** | 共享 Detour 钩子栈（底层反汇编/重定位来自 `max_x64_reloc`） |
| **max_x64_reloc** | 共享 `hde64` + `x64_relocator`（供 `libmax_detour`、`libmax_fps` 与 `daemon` 共用，避免重复编译） |
| **libmax_proc** | 共享 proc/ucred（allproc 遍历、dynlib、authid）+ **sysctl 进程查询**（`find_pid` / `max_find_pid_ex` / `isProcessAlive`）；daemon / util / shellui / bootstrapper 共用 |
| **libmax_platform** | 平台叶子：`if_exists` / `touch_file` / `rmtree` / `max_base64_encode`、`MaxHEN_log`（可配置 tag/路径；sink 状态是**进程内**的，每个进程必须自己调 `max_log_configure`，否则只进 klog/stdout；多进程共享同一路径时靠单次 `O_APPEND` 写入 + `<path>.lock` 非阻塞轮转锁保证一致；上限经 `max::apply_log_settings` 由 `[logging] max_bytes` 驱动）、`max_notify`；修一处全树受益 |
| **libmax_ready** | 跨进程 ready/runtime 标记（`/system_tmp/maxhen/ready/<name>`）及 wait/timeout 协调 |
| **max/lnc.h** | 共享 LNC 启动 ABI（`LncAppParam` / `Flag` / 错误码）；daemon `launcher.hpp` 仅为 shim |

#### Daemon 模块

| 模块 | 职责 |
|------|------|
| **msg.cpp** | 仅 `IPC_loop` + transport 胶水 |
| **ipc_handle.cpp** | crit 命令表分发 |
| **daemon_inject.cpp** | Toolbox 注入：冷启动/IPC 立即注入；休息恢复参考 kstuff-lite（SysCore EXEC + trophy sprx + 可配置延时） |
| **daemon_settings.cpp** | LoadSettings + mtime 缓存 |
| **daemon_fs.cpp** | remount / chmod / test_sb / reply / fan / ForceKill / pid 查找 |
| **daemon_fps.cpp** | render/skip-hook FPS 线程 + 独立 V-sync 采样线程；原始值无效时由 V-sync 线程兜底；仅 render 线程发布 `/system_tmp/maxhen/fps_sample` |
| **archive_manager.cpp** | 多格式归档解压与压缩（`miniz` ZIP、`third_party/7zip_sdk` 7Z、`third_party/unrar` RAR4/RAR5 加密与分卷、TAR/TAR.GZ），供 `FsTaskQueue` 与 WebUI Mod 导入共用 |
| **game_profiles.cpp** | 按 Title ID 管理 `/data/MaxHEN/profiles/<TID>.cfg`（风扇目标温度、120Hz、Overlay 等游戏启动自动应用与退出恢复） |
| **pkg_installer.cpp** | 守护侧 PKG 安装（CNT/FIH/LIH、`param.json`/`icon0.png`、PS5 `AppInstUtil`/`BGFT` + `AppInstUtilAppInstallTitleDir` 游戏目录安装、完成后异步清理暂存 PKG、`/api/pkgs/status` 与 `/api/pkgs/icon`） |
| **fs_task_queue.cpp** | 单工作线程文件任务队列（30s 滑动速度/ETA、5 分钟完成态保留、`completion_id` 去重、支持 `Copy`/`Move`/`Delete`/`Zip`/`Unzip`/`UrlDl`/`Custom`） |
| **storage_analyzer.cpp** | 存储空间分析与安全清理（同卷 `st_dev` 树扫描、按 Title ID 聚合游戏/补丁/DLC/存档/媒体/`mount.lnk` 占用、PKG 头识别、Sony 更新残留识别、越狱入口保护与 Dry-Run 清理；供 `/api/storage/{analyze,tree,games,scan_cleanup,clean_selected}` 使用） |
| **daemon_resume.cpp** | 电源状态与休眠恢复协调器（支持 `power.skip_rest` 关机替代休眠与 `debug.no_rest` 唤醒退出） |
| **payload_autostart.c** | 自启动 payload 管理；同次启动通过 `/system_tmp/maxhen/autoload_<key>.done` 避免一次性 payload 重复触发 |

#### ShellUI 模块

| 模块 | 职责 |
|------|------|
| **ipc.hpp** | 仅 `max/ipc_client`（**不**拉 HookedFuncs） |
| **shellui_types.hpp** | 枚举 / 插件 / overlay / settings 类型 |
| **hooked_funcs.hpp** | Mono hooks + UI API（include types） |
| **mono_runtime** | Mono 反射 / 属性读写 / 类查找 |
| **toolbox_xml** | `generate_*_xml` / `generate_toolbox_xml` 菜单 XML（`ps5ui::Page`） |
| **settings_ui** | `settings_commit` / SaveSettings 等 UI 侧设置 |
| **shellui_notify / shellui_proc** | UI 用 `notify(const char*)` 与进程/USB 辅助 |
| **hook_onpress + onpress_*** | 页面所有权策略 + 表驱动 OnPress：原生 Settings 页面纯透传，Toolbox 按 root / cheats / payloads / account 等拆域 |
| **toolbox_hero_ui** | Toolbox 顶部 `UI3` Command Deck（Obsidian Atelier 主题、后台 1 Hz 遥测轮询与 `/user/data/MaxHEN/hero_theme.cfg` 异步原子写入，零 UI 线程阻塞 I/O） |
| **quick_drawer_ui** | 游戏内 / 主界面通用的原生 `UI2` 右侧 Quick Deck（`L1 + R1 + Options` 唤出、`GamePad.GetData` 独占捕获、SafeArea 适配、异步 worker 执行 `settings_commit` 与 IPC） |
| **home_folders_scripts (`kHubJs`)** | `NPXS40002` HomeUI 注入的 RNPS 文件夹与可选 MaxHEN Hub 弹窗（经 `[MaxHEN]` `ConsoleLog` ↔ `EvalScript` 双向桥推送 `cJSON` 遥测，未适配固件自动回退 Toolbox） |

#### Ready / runtime flags 协议

| 标记名 | 发布方 | 等待方 / 用途 |
|--------|--------|----------------|
| `util` | util 在 IPC 线程启动后，内容为自身 PID | bootstrapper、runtime supervisor 与关栈流程识别内置 util 实例 |
| `kstuff` | bootstrapper 标记就绪，不启动 kstuff | daemon 注入 toolbox 前 |
| `daemon` | daemon 在 IPC 线程启动后，内容为自身 PID | bootstrapper 识别内置 daemon 实例 |
| `toolbox` | shellui 注入完成后，内容为自身 PID | daemon 按当前 SceShellUI PID 判断跳过或重注入 |
| `fps_overlay` | 启动时 clear | ABI 占位标记；实时 FPS 状态发布在 `/system_tmp/maxhen/fps_sample` |
| `util_booted` | util 冷启动完成后 | util 崩溃/重拉后向 daemon 请求再注入 Toolbox |

#### IPC 分层（加深后）

```
ipc_wire.hpp     统一 24B 变长帧头（FrameHeader、Channel、request_id）
msg.hpp          路径与命令枚举（DaemonCommands、IPC_Ret）
ipc_server.*     传输：Unix listen/accept/recv/send + 线程环 + reply
handleIPC (进程) 业务：crit 与 util 各自命令表
ipc_client.*     注入侧客户端
```

#### 配置分层

```
max::Settings       持久化 schema（双路径 twin：primary + shellui）
max::SettingsStore  进程内线程安全真相源（mutex + snapshot/store/update）
g_settings            daemon/util：SettingsStore；shellui：Settings（UI 线程）
LoadSettings()        统一 bool 契约：刷新 store；缺文件用默认并成功
mtime 门控            settings_config_newest_mtime — 任一 twin 更新即失效
运行时原子量          util rest-mode / network 标志等
OverlayLayout         仅 shellui：由 overlay.edge + overlay.align 派生；纯函数在 overlay_layout.hpp
```

### 2.8 主机工具（`scripts/`）

| 脚本 | 用途 |
|------|------|
| `build.sh` | 一键构建流水线 |
| `sync_dependencies.sh` | 依赖同步；不再下载或嵌入 kstuff |
| `send_elf.py` / `send_payload.ps1` | 网络发送 ELF |
| `launch.py` | IPC 控制应用 |
| `shutdown_max.py` / `kill_daemon.py` | 从 PC 关栈：util → 重启 ShellUI → daemon 退出；**不杀 kstuff**（TCP **9048**） |
| `daemon_log.py` | 守护进程日志 |
| `pack_bootstrapper.py` | bootstrapper 尺寸、SHA-1 与 LZMA 打包（跨平台 Python） |

---

## 3. IPC 与通信模型

```
shellui / homebrew
        │ Unix domain socket
        ├─► /system_tmp/maxhen/ipc/crit_service  (daemon, 0x9xxxxxxx)
        └─► /system_tmp/maxhen/ipc/util_service  (util,   0x8xxxxxxx)

homebrew (app jailbreak)
        └─► sandbox file  …/download0/etahen_jailbreak|maxhen_jailbreak
             (SceSysCore 进程事件触发 Running Big App 补扫 + 沙盒 vnode + 白名单 TID)
```

### 3.1 消息格式

三条本地 Unix stream 通道（`crit_service` / `util_service`、`plugin_service`、`shellui_plugin_bridge`）统一使用 `source/include/max/ipc_wire.hpp` 定义的 24 字节小端帧头 + 精确 `payload_size` 字节变长载荷流：

```cpp
namespace max::wire {
struct FrameHeader {
  uint32_t magic = 0x5058414Du; // 'MAXP'
  uint16_t version = 1;
  Channel channel;              // DaemonRpc=1, PluginSession=2, PluginBridge=3
  uint32_t command = 0;
  uint32_t request_id = 0;      // 请求-响应关联 ID（单向 Bridge 帧固定为 0）
  int32_t status = 0;           // 0 表示成功，负值表示错误码
  uint32_t payload_size = 0;
};
}
```

### 3.2 主要命令族

**Critical（daemon，约 `0x9000000`）：**

- `BREW_REMOUNT_FOLDER` / `BREW_STAT_CMD` / `BREW_COPY_*` / `BREW_DELETE_DIR`
- `BREW_CHMOD_DIR` / `BREW_ENABLE_TOOLBOX`
- `BREW_ADJUST_FAN_SPEED`
- `BREW_KILL_DAEMON` / `BREW_FORCE_KILL_PID`

**Util（约 `0x8000000`）：**

- `BREW_UTIL_LAUNCH_PAYLOAD`
- `BREW_UTIL_GET_GAME_VER` / `BREW_UTIL_GET_GAME_CHEAT` / `BREW_UTIL_TOGGLE_CHEAT`
- `BREW_UTIL_DOWNLOAD_CHEATS` / `BREW_UTIL_CHEAT_SYNC_STATUS` / `BREW_UTIL_CANCEL_CHEAT_SYNC`（git catalog 同步）
- `BREW_UTIL_SET_SYSTEM_LANG`（daemon 轮询到控制台系统语言变化时经 IPC 推送；util 重新存储 SCE 语言并刷新通知语言）

**ABI 占位命令：**

- `BREW_UTIL_UNUSED_FTP_TOGGLE` / `BREW_UTIL_UNUSED_FTP_STATUS` /
  `BREW_UTIL_UNUSED_FTP_RECOVER` 保留旧版已发布数值，不再处理
- `BREW_UTIL_UNUSED_SHADOWMOUNT_TOGGLE` /
  `BREW_UTIL_UNUSED_SHADOWMOUNT_STATUS` 保留旧版已发布数值，不再处理
- `BREW_UTIL_UNUSED_DPI_TOGGLE` / `BREW_UTIL_UNUSED_DPI_STATUS`
  保留旧版已发布数值，不再处理

| 命令 | 当前行为 |
|------|----------|
| `BREW_UNUSED_ACTIVATE_DUMPER` | 固定占用 `0x9000004` 并返回 unsupported，保持后续命令序号稳定 |
| `BREW_UNUSED_DECRYPT_DIR` / `BREW_UNUSED_TESTKIT_CHECK` | 返回 unsupported |
| `BREW_UTIL_UNUSED_KLOG` / `BREW_UTIL_UNUSED_DPI_TOGGLE` / `BREW_UTIL_UNUSED_DPI_STATUS` | 返回 unsupported |
| `BREW_UTIL_UNUSED_SHELLUI_ON_STANDBY` | 返回 unsupported；休息恢复由 daemon 的 SceSysCore `NOTE_EXEC` 处理 |
| `BREW_UTIL_UNUSED_RELOAD_CHEATS` | 返回 unsupported；金手指按文件签名热重载 |
| `BREW_UTIL_UNUSED_DOWNLOAD_KSTUFF` / `BREW_UTIL_UNUSED_LEGACY_CMD_SERVER` | 返回 unsupported |
| `BREW_UTIL_UNUSED_LEGACY_SERVICE_SCAN` / `BREW_UTIL_UNUSED_LEGACY_SERVICE_TOGGLE` | 返回 unsupported |
| `BREW_UTIL_LAUNCH_ELFLDR` | 返回 unsupported；私有 9020 由 bootstrapper 管理 |

### 3.3 运行时路径

| 路径 | 用途 |
|------|------|
| `/data/MaxHEN/` | 数据根目录 |
| `/data/MaxHEN/config.ini` | 配置 |
| `/data/MaxHEN/MaxHEN.log` | 主日志；daemon、ShellUI、bootstrapper 三个进程共用（各自 tag 区分）。**ShellUI 在 vsh 沙箱内，打开的是同一文件的沙箱视图 `/user/data/MaxHEN/MaxHEN.log`**；`/data` 在沙箱内不可达，写成 `/data/...` 会导致 open 失败、ShellUI 只进 klog 不进文件（`max_log_configure` 失败时会往 klog 报一条 error）。每条记录一次 `O_APPEND` 写入保证追加原子；轮转由 `<path>.lock` 跨进程串行，锁以非阻塞方式获取，抢不到则跳过本轮轮转。单文件上限由 `config.ini` 的 `[logging] max_bytes` 控制（默认 768 KiB，加 3 份备份共 3 MiB） |
| `/data/MaxHEN/MaxHEN_util_daemon.log` | util 进程独立日志 |
| `/data/MaxHEN/MaxHEN_crash.log` | 崩溃信号与回溯日志；daemon / util / bootstrapper 写入，跨重启追加保留。超过 1 MiB 时下一次配置 sink 会把它移到 `.1`（仅保留一代），避免 `/data` 被无界占满 |
| `/data/MaxHEN/payloads/` | 用户 payload `.elf`（启动时 stage 到同目录） |
| `/data/MaxHEN/plugins/` | MaxHEN plugin `.elf`（含 `.max_plugin` descriptor） |
| `pkg.search_path_0`…`pkg.search_path_7` | Custom PKG folders; ShellUI scans their `/user/data` or `/usb*` views and submits the system-visible paths to AppInstUtil |
| `/system_tmp/maxhen/ipc/*` | Unix IPC socket |
| `/system_tmp/maxhen/ready/<name>` | ready/runtime 标记；`toolbox` 内容为 SceShellUI PID |
| `/system_tmp/maxhen/pid/<key>.PID` | 用户 Payload PID 状态 |
| `/system_tmp/maxhen/app_launched` | ShellUI LaunchApp 返回值 |
| `/system_tmp/maxhen/patch_plugin` | LaunchApp patch gate（外部标记；ShellUI 只读取） |

### 3.4 Itemzflow 兼容状态

- `ITEM00001` 默认位于 `app_jailbreak.exact_title_ids`，避免 Loader 因未进入 jailbreak 流程而等待 30 秒；精确 Title ID 与前缀白名单均可通过 `config.ini` 覆盖。
- Critical IPC 的 `0x9000004` 是稳定 ABI 占位值，后续命令序号与 Itemzflow 客户端一致。
- ItemzCore 连接 `/system_tmp/etaHEN_crit_service`，daemon 监听
  `/system_tmp/maxhen/ipc/crit_service`；使用固定前一路径的客户端可能等待最长一分钟。

---

## 4. 功能清单

### 4.1 系统 / HEN 核心

- 提权与分区 remount
- 阻止系统更新（unmount `/update`）
- **kstuff**：fself / fpkg 由用户自行加载的 kstuff 提供，MaxHEN 不内嵌也不启动
- App jailbreak（按设置启停；SceSysCore 生命周期事件触发 Running Big App 补扫，再跟沙盒 vnode 与白名单 TID。EXEC 身份未就绪或 NOTE_TRACK 跟丢时短重试，无沙盒常驻扫描）
- 休息后 Toolbox 恢复（kstuff-lite：新 ShellUI PID + trophy sprx，再按 `rest_mode.resume_reinject_delay_seconds` 等待）
- 休息后监听套接字重绑（ps5-payload-manager：IPC / TCP `accept` 失败自愈）
- 双守护进程架构（util 可被 daemon 拉起）

### 4.2 用户界面（Toolbox）

- Debug Settings 风格菜单
- 内容安装与管理、Payload 与内核组件
- 插件（FTP 服务器、ShadowMount+；kstuff 不在工具箱里管理）
- 游戏辅助、监控与显示
- 账号激活
- 系统与硬件、操作偏好
- 高级调试、关于与支持
- 金手指（flat 文件 + mdbg/kdirect）

### 4.3 网络服务

- 首跳依赖外部 **9021 elfldr**；它同时是私有 9020 的恢复根。用户 Payload 严格使用内置 **9020 max_elfldr**，不回退 9021
- **FTP**：由可选的外部 `maxHEN-ftpsrv-plugin` 提供；daemon 负责进程生命周期，插件通过动态 UI 提供启用、端口与重启控制
- **ShadowMount+**：由可选的外部 `maxHEN-shadowmountplus-plugin` 提供；daemon 负责进程生命周期，插件通过动态 UI 提供立即扫描操作
- **DPI v2**：由可选的外部 `maxHEN-dpiv2-plugin` 提供；浏览器负责上传与安装操作，插件动态 UI 提供启停、API/WebUI 端口与重启配置
- **Remote Play**：ShellUI 调用 PS5 原生 Remote Play API 完成 PIN 生成和客户端注册确认

用户 Payload 的所有 `.elf` 文件名都使用相同的 Payload 页面、自动启动扫描和共享
加载器。用户 Payload 仅由 Payload 页的明确停止操作终止；已有有效 PID 记录时，
后续启动和自动启动请求保持现有实例。带 `.max_plugin` descriptor 的插件则放在
`/data/MaxHEN/plugins/`，由插件管理器独立发现、校验和管理。

### 4.4 扩展

- 自定义插件（使用 [MaxHEN Plugin SDK](https://github.com/EzioRamesha/maxHEN-plugin-sdk)）
- `config.ini` 驱动的开关（overlay、快捷键等）

## 5. 依赖组件

### 5.1 构建与运行时（外部）

| 依赖 | 说明 |
|------|------|
| **ps5-payload-sdk** (`PS5_PAYLOAD_SDK`) | Prospero 工具链、`prospero-cmake`、系统头文件 |
| **clang** | 目标 `x86_64-sie-ps5` |
| **elfldr @ 9021** | 首跳必需，不随 MaxHEN 打包 |
| **max_elfldr @ 9020** | MaxHEN 内置私有运行时 loader；由 bootstrapper 拉起 |
| Kernel exploit | 如 IPV6 等，用于先获得代码执行 |

### 5.2 第三方依赖（`third_party/`）

本仓库没有 git submodule。kstuff-lite 不在树内检出。休息后 Toolbox 恢复仍参考其已公开的 ShellUI PID 监视，上游是 [EchoStretch/kstuff-lite](https://github.com/EchoStretch/kstuff-lite)。

### 5.3 树内第三方源码

| 库 | 用途 |
|----|------|
| **7zip-sdk (LZMA)** | unpacker 解压 bootstrapper |
| **cJSON** | JSON（通知、IPC 载荷等） |

金手指解析器使用 `third_party/cheat_support/` 内直接编译的 AES、base64、miniz、SHA-256 实现。

### 5.4 预编译静态库

| 库 | 用途 |
|----|------|
| **libkeystone** (`third_party/keystone/`) | ShnExt 汇编 |

C++ runtime 由 `PS5_PAYLOAD_SDK/target/lib` 提供。金手指仓库同步链接 SDK
`target/user/homebrew` 的 libcurl/OpenSSL，嵌入 SDK CA bundle 校验证书，并用
miniz 定向提取 HTTPS ZIP 中的 `cheats/`。用户 Payload 通过
`common/elfldr_remote.c` 使用私有 9020；外部 9021 用于首次引导和恢复 9020。

### 5.5 PS5 系统库 stub（`source/platform/ps5/stubs/*.so`）

当前链接目标：

- `libkernel_sys`
- `SceSystemService` / `SceUserService`
- `SceNetCtl` / `SceNet`
- `SceNotification` / `SceRegMgr`
- `SceSysCore` / `SceAppInstUtil`
- `SceGnmDriver`

运行时解析到主机系统模块。

### 5.6 构建期工具

| 工具 | 用途 |
|------|------|
| **Go stubber**（`tools/stubber/`） | NID stub 生成 |
| **Python3** | 构建辅助脚本（如 `encryptver.py`） |
| **lzma / xz** | bootstrapper 打包 |

### 5.7 SDK 动态 XML UI

动态 UI 分为三个职责边界：

1. SDK 用稳定 C ABI 构造 neutral UI document，并通过插件 IPC 命令（`10 = Register`、`14 = Unregister`、`15 = SetValue`）在单条变长帧内提交完整文档、取消注册和更新控件状态。
2. `libmax_plugin_ui` 校验 wire document、维护 owner 隔离的 registry，并在注册或更新成功后发布不可变 snapshot。`ProtocolBroker` 只接收连接会话绑定的 owner，不使用 document 自报的 `plugin_id` 进行路由。
3. `libmax_plugin_session` 为每条连接处理一次 `HELLO`，绑定插件自报的 ID 与 capability；连接存活期间身份不可改变，重复的活跃 ID 会被拒绝，断连时自动清理该 owner 的所有 contribution。
4. ShellUI adapter 将 snapshot 中的页面、菜单、分组、标签、按钮、开关、列表
   和输入框转换为 Legacy Settings XML；resource/control ID 使用稳定 hash，
   页面返回由动态页面栈恢复。
5. daemon 通过独立的 `shellui_plugin_bridge` Unix stream 向 ShellUI 发布完整
   snapshot。ShellUI 将动作送回 daemon 校验，daemon 按 registry 中解析出的
   owner 入队；插件在原有 `plugin_service` 连接上用 9 号命令轮询事件。

```text
SDK plugin -> HELLO -> connection session -> ProtocolBroker -> Registry snapshot
                                           -> bridge -> ShellUI XML adapter
ShellUI action -> bridge -> ProtocolBroker validation -> owner event queue
                                                  -> command 9 -> SDK UI event
```

文档上限为 256 KiB、256 节点、8 层深度；依托统一变长帧（`kMaxPluginPayloadSize = 512 KiB`）单帧原子注册替换可见 contribution，断连通过 owner 一次性清理所有 UI contribution。当前 ShellUI profile 对 2.30–13.x 开放，未知固件 fail closed。

这里采用的是适合自制软件生态的协作式身份，不是安全认证：`HELLO` 不校验签名、
ELF、PID 或启动来源，capability 也只是功能协商与 API 门禁，不能防御恶意插件。
它解决的是误用、连接中途换 ID、重复 ID 和断连遗留 UI。daemon 中的
`/system_tmp/maxhen/ipc/plugin_service` 使用独立持久连接 listener，每条
accepted stream 拥有一个 `ConnectionSession`。它处理完整 SDK frame、`HELLO`、
`PING`、9 号非阻塞事件轮询和 10–15 号 UI 命令。跨进程 snapshot 使用独立
`/system_tmp/maxhen/ipc/shellui_plugin_bridge` stream，避免异步消息破坏插件
socket 的 request/response 配对。休眠恢复会关闭旧连接并重新监听，整体关停会
停止 listener 并触发 contribution 与待处理事件清理。日志、通知、配置等其它
Host Service handler 仍属于后续集成。

---

## 6. 架构特点小结

1. **分层嵌入**  
   用户只下发一个 `MaxHEN.elf`，内部层层解压/拉起全套服务。

2. **双守护进程**  
   critical（注入/监视）与 util（网络/IO）分离，util 可崩溃恢复。

3. **elfldr 边界清晰**
   外部 9021 只负责首跳；运行时使用内置 9020，并通过握手避免误用其它占端口服务。

4. **UI = 进程注入**  
   Toolbox 不是独立 App，而是 ptrace 注入 ShellUI 的 Mono 代码。

5. **kstuff 来源**
   fPKG/fSELF 来自用户自己的 kstuff。MaxHEN 不打包、不启动，关栈时也不结束它。

6. **IPC 协议稳定**  
   Unix socket；ABI 占位命令保持已发布的命令序号稳定。

7. **动态 UI 与固件隔离**
   插件只提交 neutral document；owner registry、ShellUI XML 与固件 profile
   分层实现，未知固件不生成动态页面。

---

## 7. 相关文档

| 文档 | 说明 |
|------|------|
| [../README.md](../README.md) | 项目总览、功能列表、配置、加载方式 |
| [shellui-injection.md](shellui-injection.md) | ShellUI 注入路径、安全契约与失败行为 |
| [pkg-writeup.md](pkg-writeup.md) | PS5 PKG 技术说明 |
| [../source/README.md](../source/README.md) | 源码树与构建说明 |
| [../third_party/README.md](../third_party/README.md) | 第三方源码与运行时依赖 |

---

## 8. 构建速查

```bash
export PS5_PAYLOAD_SDK=/path/to/ps5-payload-sdk

./scripts/build.sh
# 或缺 vendor 时仅编译验证：
# ./scripts/build.sh --stub-missing
```

手动 CMake（支持 `source/CMakePresets.json` 或直接调用 SDK 包装）：

```bash
# 使用预设配置与构建（ps5-debug 或 ps5-release）
cmake -S source --preset ps5-debug
cmake --build build/ps5-debug

# 或直接调用 SDK 自带 CMake 包装
"$PS5_PAYLOAD_SDK/bin/prospero-cmake" -S source -B build -G Ninja
cmake --build build
```

---

## Deepened Daemon & ShellUI Modules (v1.0.128+)

See [GLOSSARY.md](../GLOSSARY.md) for the canonical domain vocabulary.

- **PKG Installer (`source/daemon/include/daemon_pkg_installer.hpp`, `source/daemon/source/pkg_installer.cpp`)**: Single daemon-owned PKG installation module behind a `PkgInstallBackend` seam (`Ps5AppInstBgftAdapter`, `Ps4BgftAdapter`, `ShellUiFallbackAdapter`). Exposed to ShellUI via `BREW_INSTALL_PKG` (`0x9000130u`) in `ipc_routes_fs.cpp` / `libmax_ipc`, replacing ShellUI's raw `:9080` HTTP client and removing AppInstUtil/BGFT code from `plugin_ui_bridge_server.cpp`.
- **SaveDataStore & GDriveSync (`source/daemon/include/save_data_store.hpp`, `source/daemon/source/save_data_store.cpp`, `source/daemon/include/daemon_gdrive.hpp`)**: Root-parameterized PS4/PS5 4-directory save discovery (`savedata_prospero`, `savedata_prospero_meta`, `savedata`, `savedata_meta`), fingerprinting, safe TAR archive/extract, Save Vault sync/restore, and USB mirroring, shared by `game_profiles.cpp` and `daemon_gdrive.cpp` (with an injectable `HttpClient` seam).
- **Web Studio Assets & HTTP Modules (`assets/web_studio/index.html`, `http_codec.cpp`, `http_router.cpp`, `pkg_meta_reader.cpp`, `fs_task_queue.cpp`, `pkg_stream.cpp`, `dl_queue.cpp`, `http_routes_{fs,pkg,system,mem,gdrive}.cpp`)**: Embedded `:9080` SPA extracted via `.incbin` (`MAX_WEB_STUDIO_HTML`). `remote_pkg_http.cpp` is a thin TCP transport adapter dispatching all routes through `HttpRouter` to 5 domain route registration modules (`http_routes_fs.cpp`, `http_routes_pkg.cpp`, `http_routes_system.cpp`, `http_routes_mem.cpp`, `http_routes_gdrive.cpp`), backed by `FsTaskQueue` (`FsTaskOp`), `PkgStreamManager` (delegating base-game install guards to `PkgInstaller`), and `DlQueue` (`DlStatus`). `GET /api/fs/list` resolves cached game/app `title` and `has_icon` metadata via `resolve_entry_title_info()`, while `http_routes_fs.cpp` enforces `is_protected_resolved_path()` (`realpath()` symlink-safe root guard) and exposes `POST /api/fs/undo` (bounded 16-entry rename/move undo stack).
- **GDriveSync (`daemon_gdrive.hpp`, `daemon_gdrive.cpp`, `daemon_gdrive_curl.cpp`)**: Curl-free OAuth/delta-sync module (`set_roots(data_root, tmp_root)`, `run_delta_sync_pass(store)`, `parse_resumable_location`) behind a complete `HttpClient` seam (`request`, `download_to_file`, `upload_resumable` using `HttpResponse`), with `CurlHttpAdapter` (2-step resumable streaming from `FILE*`) and its `.incbin` CA bundle isolated in `daemon_gdrive_curl.cpp`.
- **PS4 Flat-BIN Packaging (`source/bootstrapper/ps4/ps4_bin_entry.S`, `source/bootstrapper/ps4/ps4_bootstrapper.cpp`, `scripts/elf_to_ps4_bin.py`)**: `MaxHEN-PS4.elf` links `_bin_entry` (`jmp _start`) at VMA `0x0` (`-Wl,-e,_bin_entry`) and logs via `libmax_platform` (`/data/MaxHEN/MaxHEN.log`); `scripts/elf_to_ps4_bin.py` converts to `MaxHEN-PS4.bin`, verifies `e_entry == 0x0` and the `0xE9` jump stub, and zero-pads `.bss` to a 16 KB page boundary for WebKit/Vue/BinLoader (`:9090`) hosts (FW 5.05–14.04 via `ps4-payload-dev/sdk` `v0.9`).
- **MemScanner & Shared AobPattern (`aob_pattern.hpp/.cpp`, `mem_scanner.hpp/.cpp`, `daemon_mem_scan.cpp`)**: Instance-owned memory/AOB scanner (`ScanResult`) behind a `ProcessMemory` seam (`enumerate_sections`, `read`, `write`, `is_process_alive`), with `daemon_mem_scan.cpp` reduced to `Ps5ProcMemoryAdapter` + freeze worker.
- **Force120HzPlanner (`force_120hz_planner.hpp/.cpp`, `force_120hz.cpp`)**: `Force120HzPlanner` class + `ModuleSpace` allocator behind a `TargetPatchMemory` seam, sharing `AobPattern` with `MemScanner`, leaving `force_120hz.cpp` as a thin `Ps5DmapMdbgAdapter`.
- **RuntimeSupervisorEngine (`runtime_supervisor_engine.hpp/.cpp`, `runtime_supervisor.cpp`)**: Pure value-in/value-out 5-phase state machine (`step(now_sec, ProbeSnapshot) -> SupervisorAction`) with lazy `.busy` grace gating and exponential backoff (`5s, 10s, 20s, 30s`), driven by a thin `KqueueReactor` adapter in `runtime_supervisor.cpp`.
- **Shared DCE Sampler & Overlay Telemetry (`source/libmax_fps/source/fps_dce.cpp`, `source/shellui/src/overlay_telemetry.cpp`)**: `libmax_fps::DceSource` accepts an injected `IoctlFn` seam and is compiled into `shellui` so `daemon_fps` and `prx_overlay` share one `/dev/dce` implementation.
- **KlogRingAnalyzer (`source/daemon/include/klog_ring_analyzer.hpp`, `source/daemon/source/klog_ring_analyzer.cpp`)**: Pure clock-injected kernel log ring buffer, `tail()` pagination, SIGSEGV `"normal"` filtering, and PFS unmount sliding-window deadlock detector fed by a thin `daemon_klog.cpp` I/O adapter.
- **Daemon Dependencies & Durability**: `daemon` links `third_party/cheat_support/sha256.c` (shared by plugin/SPRX hashing and Web Studio file hashing) and uses `libmax_platform`'s `write_file_atomic()` (`O_EXCL` + file `fsync` + `rename` + parent-dir `fsync`) and `rmtree()` across config, profile, playtime, cheat export, and save-staging paths.
- **GitHub Auto-Updater (`source/daemon/include/daemon_auto_updater.hpp`, `source/daemon/source/daemon_auto_updater.cpp`)**: One-click and boot-time GitHub release updater exposed via `POST /api/system/auto_update` and `GET/POST /api/system/auto_update_config`. Boot flags (`general.auto_update_on_boot`, `general.auto_update_apply_on_boot`) persist in `max::Settings` (`config.ini`); downloads go through `util_service` (`handle_download_update`), verify `\x7fELF` + `>= 64 KiB` + `fsync()`, stage to `/data/MaxHEN/updates/MaxHEN.elf`, and optionally hot-apply via `:9021` (`elfldr_remote`).
- **Toolbox Command Deck & Multi-Theme Assets (`source/shellui/src/toolbox_hero_ui.cpp`, `source/bootstrapper/source/bootstrap_assets.c`)**: Renders the `1300×236` live telemetry Command Deck with 6 built-in themes (`sunset` default, `aero`, `aurora`, `emerald`, `crimson`, `obsidian`), embedded backdrops (`/user/data/MaxHEN/assets/hero_bg_{sunset,aero,aurora,obsidian}.png`), optional custom wallpaper (`/user/data/MaxHEN/hero_bg_custom.png`), and Web Studio configuration via `GET/POST /api/hero-theme` and `POST /api/hero-banner`.
- **Remote Music Spectrum & Playback Relay (`source/include/max/audio_relay.h`, `source/daemon/source/remote_audio.cpp`, `source/shellui/src/shellui_audio.cpp`, `source/shellui/src/music_focus_ui.cpp`)**: Daemon streams 48 kHz S16 PCM and `max_audio_relay_meta_t` (`MAX_AUDIO_RELAY_CMD_META = 5`) over `127.0.0.1:9081` (`MXAU`). ShellUI computes a 256-point Hann radix-2 FFT into 20 logarithmic bands published via a lock-free seqlock (`AudioVisSnapshot`), driving 60 fps cached-`MonoMethod` `UI3` spectrum bars and `UI3.ProgressBar` in Music Focus Mode, while on-console playback controls enqueue ordered loopback commands to `POST /api/audio/control` (`RemoteCmd`).
- **Built-In PS5 Web Browser Fullscreen (`third_party/browser_fullscreen/`, `source/daemon/include/browser_fullscreen.hpp`, `source/daemon/source/browser_fullscreen.cpp`)**: Integrates the Hermes/RNPS (`NPXS40036` + `NPXS40003`) & JSC in-memory browser layout patcher (`1920x1080` fullscreen & restore) on PS5 inside `daemon` (post-`shellui.elf` injection, serialized via mutex, cache at `/data/MaxHEN/browser_fullscreen.ini`), exposed via `GET/POST /api/system/browser_fullscreen`, `general.browser_fullscreen` (`config.ini` boot auto-apply), WebUI Settings, and `BREW_BROWSER_FULLSCREEN` (`0x9000131u`) in ShellUI Toolbox.
- **Built-In PS5 FPKG Builder (`source/daemon/include/ps5_pkg_crypto.hpp`, `source/daemon/source/ps5_pkg_crypto.cpp`, `source/daemon/include/ps5_pkg_builder.hpp`, `source/daemon/source/ps5_pkg_builder.cpp`, `source/daemon/include/ps5_image_reader.hpp`, `source/daemon/source/ps5_image_reader.cpp`)**: Streaming PS5 debug/FPKG (`\x7FFIH` + AES-128-XTS outer PFS + `\x7FCNT` + PlayGo + install metadata archive) builder ported from `Packwright.Pkg` (GPL-3.0) with read-only `.exfat`, `.ffpkg`/`.ffpfs` (UFS2), and `.ffpfsc` (unsigned PFS + PFSC/zlib via `miniz`) unwrapping, exposed via `GET /api/pkgs/inspect_dir` and `POST /api/pkgs/build` on `FsTaskQueue` with Choose-and-Convert WebUI controls in `assets/web_studio/index.html`.
- **System Telemetry, Direct Ethernet & Resilient Download Queue (`daemon_sys_telemetry.hpp/.cpp`, `daemon_direct_eth.hpp/.cpp`, `buffered_fd_writer.hpp`, `dl_queue.cpp`)**: Zero-allocation `FAN BAPM` / `VM Stats` telemetry, Fan Guard / Night Mode / Self-Test, Direct Ethernet (`eth0` `10.55.0.2/30`), 4 MiB `BufferedFdWriter`, Gofile/AkiraBox/VikingFile resolvers, and persistent download queue state at `/data/MaxHEN/dlqueue_state.json` (written via `atomic_write_file()`).
- **FW 14.xx Memory Scanner Safety & PKG SDK/FW Inspector (`daemon_mem_scan.cpp`, `pkg_meta_reader.cpp`, `http_routes_pkg.cpp`)**: Skips `SectionKind::XoText` (execute-only) segments during memory scans for FW 14.00–14.42 stability and extracts `sdk_version` / `required_fw` via `GET /api/pkg/sdk_info` and `GET /api/pkg/preview`.
