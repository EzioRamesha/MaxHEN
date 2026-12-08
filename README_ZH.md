<p align="center">
  <img src="assets/logo.png" alt="MaxHEN" height="128" width="128"/>
</p>

<p align="center">
  <b>MaxHEN</b><br/>
  面向 PlayStation 5 的一体化 HEN 与工具箱
</p>

<p align="center">
  <b>简体中文</b>
  ·
  <a href="README.md">English</a>
</p>

<p align="center">
  <b><a href="#功能">功能</a></b>
  ·
  <b><a href="#运行">运行</a></b>
  ·
  <b><a href="#构建">构建</a></b>
  ·
  <b><a href="#配置">配置</a></b>
  ·
  <b><a href="#赞助">赞助</a></b>
</p>

---

<p align="center">
  <a href="LICENSE"><img src="https://img.shields.io/badge/License-GPLv3-blue.svg" alt="license"/></a>
  <img src="https://img.shields.io/badge/Platform-PlayStation%205-003791?style=flat&logo=playstation" alt="PlayStation 5"/>
  <img src="https://img.shields.io/badge/C-00599C?style=flat&logo=c&logoColor=white" alt="C"/>
  <img src="https://img.shields.io/badge/C++-00599C?style=flat&logo=cplusplus&logoColor=white" alt="C++"/>
  <img src="https://img.shields.io/badge/Build-CMake-064F8C?style=flat&logo=cmake" alt="CMake"/>
</p>

<p align="center">
  MaxHEN 是一套模块化的 PS5 payload。一个入口 ELF 完成系统准备、注入<br/>
  ShellUI 工具箱，再拉起监控条、金手指、用户 payload、WebUI 工具和后台服务。
</p>

<br>

# 功能

MaxHEN 面向已越狱的 PS5，提供一套能日常使用、也方便维护的自制环境。

- **ShellUI 工具箱** — 注入 PS5 ShellUI 的设置页，支持多选操作与彩色图标
- **系统准备** — 提权、重新挂载文件系统、阻断系统更新分区
- **fSELF / fPKG** — 使用你自己加载的 kstuff；MaxHEN 不再内嵌，启动时也不再拉起它
- **插件与 SPRX 运行时** — 发现、校验、启动、停止和删除带 descriptor 的插件 ELF，并支持管理 `.sprx` 模块
- **PS5 FTP 服务器** — 由可选的外部 `maxHEN-ftpsrv-plugin` 提供
- **ShadowMount+** — 由可选的外部 `maxHEN-shadowmountplus-plugin` 提供
- **DPI v2** — 由可选的外部 `maxHEN-dpiv2-plugin` 提供
- **远程游玩配对** — 在网络菜单中启用 PS5 原生远程游玩服务、生成配对 PIN 并注册客户端
- **用户 Payload 管理与 USB 导入** — 启动和停止用户添加的 `.elf` payload（可选自动启动），并支持从 USB 存储直接导入 `.elf`
- **自定义 PKG 安装器** — 扫描最多 8 个已配置的 `/data` 或 `/mnt` 目录中的 PS4 PKG 文件并提交到系统安装器
- **远程 PKG 安装与 Web UI（`:9080`）** — 在局域网浏览器打开 `http://<PS5-IP>:9080/`，支持拖拽上传 `.pkg`（或粘贴 HTTP URL）自动安装、同步金手指及在线编辑 `config.ini`
- **Web 与 ShellUI 文件管理器** — 在浏览器（`:9080`）或工具箱内浏览、复制、移动、删除、上传和在线预览 PS5 文件
- **远程音乐播放器（`:9080`）** — 内置音乐库扫描、10 段均衡器、频谱可视化、定时睡眠及 Hi-Res AudioOut 串流播放
- **游戏监控条** — 游戏中显示 FPS、CPU、GPU、内存、温度和网络信息
- **金手指** — 位于 `/data/MaxHEN/cheats/` 的本地 JSON、SHN、MC4 与 ShnExt 文件，游戏运行中即可开关
- **游戏补丁 (XML)** — 独立于金手指菜单与生命周期，面向 `/data/MaxHEN/patches/xml/` 的 `PS-Game-Patch` XML 文件，在 `/data/MaxHEN/patches/state/` 持久化开关状态并在启动游戏时自动生效
- **强制 120Hz 输出** — 可选全局开关（默认关闭），在 `SceShellCore` 解锁 `kHFR`/`kVRR` 应用属性并在游戏启动时强制启用 `120Hz` VideoOut 输出
- **主机工具** — 账号激活、外接硬盘、Title ID、风扇、快捷键和游戏选项
- **应用越狱** — 白名单自制软件可通过守护进程沙盒 FIFO 申请提权
- **可恢复运行时与休息模式恢复** — 关键守护进程和工具守护进程分开；主进程可拉起工具进程，并在休息模式唤醒后自动恢复 ShellUI/IPC
- **统一配置** — 工具箱和守护进程共用一份带版本号的 `config.ini`

MaxHEN 不内置内核漏洞。第一次引导仍需要外部 **9021** 上的 `elfldr`。
之后会启动自己的私有 **9020** 加载器，用来加载后续 ELF 和用户 payload。

<br>

# 运行

### 运行要求

1. 一台已越狱的 PS5
2. 一个监听 **9021**、用于第一次引导的外部 [PS5 `elfldr`](https://github.com/ps5-payload-dev/elfldr)

### 加载 MaxHEN

1. 运行内核漏洞利用，并启动外部 `elfldr` 服务。
2. 用漏洞加载端提供的加载器发送 `MaxHEN.elf`。
3. 先自己加载 kstuff，再发送 MaxHEN。没检测到 kstuff 时会停下并提示。
4. 打开 PS5 设置，进入 MaxHEN 工具箱。

启动是按固定顺序进行的。第一次引导之后，MaxHEN 使用自己的
`max_elfldr.elf`（端口 **9020**），**9021** 只作为兼容回退。

```text
MaxHEN.elf → bootstrapper → max_elfldr.elf (:9020) → util.elf → daemon.elf → Toolbox
```

外部插件由 daemon 发现并启动。kstuff 得你自己先加载，MaxHEN 不会帮你加载。启动时要是没检测到，就停在这里，不再往下走。

### FTP 服务器

FTP 由独立的
[`maxHEN-ftpsrv-plugin`](https://github.com/OnionBuddies/maxHEN-ftpsrv-plugin)
提供。将其安装为 `/data/MaxHEN/plugins/FTPS00001.elf` 后，MaxHEN 会自动发现
并启动；插件动态设置页提供启用、端口和重启控制。插件保留上游 `ftpsrv` 的
`KILL`、`SELF`、`SCHK`、`MTRW`、`AUTHID` 等命令（视固件支持而定）。

### ShadowMount+

ShadowMount+ 由可选的外部
[`maxHEN-shadowmountplus-plugin`](https://github.com/OnionBuddies/maxHEN-shadowmountplus-plugin)
提供。将带 descriptor 的 ELF 安装到 `/data/MaxHEN/plugins/` 后，daemon 统一负责
发现、启动、停止、替换和删除；插件动态页面提供立即扫描操作。它依赖
你自己的 `kstuff`，自身选项保存在 `/data/shadowmount/config.ini`。

### DPI（网络包安装器）

DPI v2 由可选的外部
[`maxHEN-dpiv2-plugin`](https://github.com/OnionBuddies/maxHEN-dpiv2-plugin)
提供。将其安装为 `/data/MaxHEN/plugins/DPIV00001.elf` 后，MaxHEN 会自动发现
并启动；插件动态设置页提供启用、API 端口、WebUI 端口和重启控制。浏览器仍是
安装操作界面，保留分块上传、队列管理、暂存文件复用和 SSE 实时进度。默认 WebUI
地址是 `http://<console>:12800`。

### 远程游玩

远程游玩配对位于 **工具箱 → 网络 → 远程游玩**。
当前账号必须已经激活；未激活时，MaxHEN 会阻止进入远程游玩页面，并提示前往
**工具箱 → 账号 → 账号激活**。账号激活后，MaxHEN 会启用远程游玩注册表设置并显示
配对 PIN。保持页面打开，在官方远程游玩客户端中输入该 PIN；MaxHEN 会调用 PS5
原生远程游玩服务确认已注册的设备。

此功能只负责配对和设备注册。视频串流与客户端传输仍由 Sony 的原生远程游玩服务处理。

### Payload

把独立 payload 放到：

```text
/data/MaxHEN/payloads/
```

只支持普通 `.elf`。可在工具箱里打开自动启动；MaxHEN 会在 ELF 旁边写一个
同名的 `.auto_start` 文件记住这个选择。

所有 `.elf` 文件名都使用相同的 Payload 页面、加载器和自动启动流程。已有有效 PID
记录的用户 Payload 会保持运行，后续启动和自动启动请求直接跳过。
MaxHEN 插件属于独立类别，应放在 `/data/MaxHEN/plugins/`。

### 金手指

把金手指文件放到同一目录。文件名为 `TITLEID_VERSION`，进程名和 8 位十六进制 `SOURCE_ID` 都可省略：

```text
/data/MaxHEN/cheats/<TITLE_ID>_<VERSION>[_<PROCESS>][_<SOURCE_ID>].json
/data/MaxHEN/cheats/<TITLE_ID>_<VERSION>[_<PROCESS>][_<SOURCE_ID>].shn
/data/MaxHEN/cheats/<TITLE_ID>_<VERSION>[_<PROCESS>][_<SOURCE_ID>].mc4
/data/MaxHEN/cheats/<TITLE_ID>_<VERSION>[_<PROCESS>][_<SOURCE_ID>].ShnExt
```

`SOURCE_ID` 只用于标识物理来源。没有 `PROCESS` 的文件是通用来源；带进程名的文件只匹配对应进程。相同游戏、版本和进程的多个 JSON、SHN、MC4、ShnExt 来源会同时加载。

金手指从磁盘加载。文件有改动时会重新载入，不必重启整套进程。

`DOWNLOAD_CHEATS` 会通过 HTTPS 下载金手指仓库 ZIP，解压 `cheats/` 子树，再把 `json/`、`shn/`、`mc4/` 里的文件按原名拷进上述目录；同步完成后会清理临时 ZIP。镜像由 `[cheats] mirror` 控制：`auto` 时简体中文走 cnb.cool，其它地区走 GitHub。

### 游戏补丁 (XML)

游戏补丁与金手指生命周期不同（金手指仅在游戏运行时生效，而补丁需要按游戏预先配置并在每次启动游戏时自动生效），因此拆分为独立菜单与独立存储目录：

```text
/data/MaxHEN/patches/xml/<TITLE_ID>.xml
/data/MaxHEN/patches/xml/<TITLE_ID>_<VERSION>.xml
```

- **导入与状态持久化**：支持直接将 `PS-Game-Patch` 格式的 `.xml` 放入上述目录或通过内置文件管理器导入（暂不接入在线同步）。每个游戏的开关状态保存在 `/data/MaxHEN/patches/state/<TITLE_ID>.json`。
- **操作入口**：可在 **工具箱 → 游戏与金手指 → 游戏补丁 (XML)** 查看与预设补丁，或在 PS5 主界面选中游戏图标按 `Options` 进入 **★ MaxHEN 游戏补丁**；未运行游戏时开启的补丁会在下次启动该游戏（`BigAppStarted`）时自动应用，游戏运行中也可实时开关。
- **格式支持**：按当前游戏的 `TitleID` 和 `AppVer` 匹配元数据（支持逗号分隔的版本列表及 `mask` 通配版本）。直接地址类型支持 `byte`、`bytes16/32/64`、`bytes`（最多 1024 字节）、`float32/64`、`utf8` 与 `utf16`；特征码类型 `mask` 和 `mask_jump32` 支持两位十六进制字节对、`?`/`??` 通配符与有符号 `Offset`，其中 `mask_jump32` 要求源签名与精确 `Target` 代码洞在可执行范围内唯一匹配且 `Size >= 5`。整数值支持十进制、`0x`/`#`/`$` 前缀以及 `PS-Game-Patch` 常见的无前缀十六进制。关闭补丁时会还原启用前保存的原始字节；若内存中目标字节已被其他途径修改，则拒绝覆盖。

<br>

# 构建

### 依赖

| 依赖 | 用途 |
| --- | --- |
| [PS5 Payload SDK](https://github.com/ps5-payload-dev/sdk) | Prospero 编译器、目标头文件、运行库和 CMake 封装 |
| CMake 3.20+ 与 Ninja | 配置并构建整套 payload |
| Clang / LLVM | 编译 `x86_64-sie-ps5` 目标 |
| Python 3 | 生成 i18n 目录并对 bootstrapper 做 LZMA 打包 |
| `rsvg-convert` 或 ImageMagick | 光栅化 SVG 菜单图标 |
| Git | 检出源码 |

### 完整构建

```shell
export PS5_PAYLOAD_SDK=/path/to/ps5-payload-sdk
./scripts/build.sh --jobs 8
```

脚本会配置项目，并按所需顺序构建整条嵌入链。kstuff 不会被下载或打进 payload。

使用 Docker 进行可复现构建：

```shell
docker compose build maxhen-build
docker compose run --rm maxhen-build
```

### 常用选项

| 选项 | 说明 |
| --- | --- |
| `--build-type Debug\|Release` | 选择 CMake 构建类型 |
| `--build-dir <path>` | 覆盖默认的 `build/` 目录 |
| `--cache-dir <path>` | 覆盖 `.cache/dependencies/` |
| `--stub-missing` | 为兼容保留；不会再放入外部 ELF |
| `--skip-unpacker` | 构建完 bootstrapper 后停止 |

运行 `./scripts/build.sh --help` 查看完整选项列表。

### 构建产物

| 路径 | 说明 |
| --- | --- |
| `build/bin/MaxHEN.elf` | 发送到主机的最终 payload |
| `build/bin/bootstrapper.elf` | 未压缩的 bootstrapper |
| `build/bin/bootstrapper.elf.lzma` | 嵌入最终 payload 的 bootstrapper |
| `build/bin/daemon.elf` | 关键守护进程 |
| `build/bin/util.elf` | 工具守护进程 |
| `build/bin/shellui.elf` | Toolbox 注入 payload |
| `build/lib/*.a` | 本仓库静态库 |

构建产物都在 `build/`。下载的依赖缓存在 `.cache/dependencies/`。
不会往 `source/` 里写产物。

### 测试

主机侧测试覆盖配置、IPC、payload 辅助逻辑、金手指解析、重定位、工具箱路由和共享平台代码：

```shell
make -C source/util/tests clean
make -C source/util/tests test -j8
```

链接主机侧测试时需要能找到 Keystone（默认通过 `pkg-config` 或 `/opt/homebrew`、`/usr/local`、`/usr` 自动探测，也可手动传入 `KEYSTONE_PREFIX=...`）。Linux 上先跑 `scripts/install-libkqueue.sh`。发行版自带的 `libkqueue` 能编过，但监视目录时不会把新建文件报出来，目录监视测试会失败。

<br>

# 配置

MaxHEN 在下面两处读写同一份配置：

```text
/data/MaxHEN/config.ini
/user/data/MaxHEN/config.ini
```

大部分选项都可以在工具箱里改。配置格式是 `schema_version=1`。
如果还没有配置文件，MaxHEN 会按 [`config.ini.example`](config.ini.example)
写出一份带注释的默认文件。

自定义 PKG 安装器在 `[pkg]` 段用逗号分隔的 `pkg.search_paths`（扫描目录）和 `pkg.quick_paths`（常用快捷目录）保存配置。安装进度由 PS5 系统安装器显示。不同固件对包的支持仍需要在主机上验证。

| 配置项 | 默认值 | 可用值 |
| --- | --- | --- |
| `meta.schema_version` | `1` | `1` |
| `toolbox.language` | `system` | `system`, `zh-Hans`, `zh-Hant`, `en`, `ja`, `ko`, `fr`, `de`, `it`, `es`, `pt-BR`, `pt-PT`, `pl`, `ru`, `ar`, `th`, `nl`, `fi`, `sv`, `da`, `no`, `tr`, `cs`, `hu`, `el`, `ro`, `vi`, `id`, `uk` |
| `pkg.search_paths` | `/data/MaxHEN/pkgs` | 逗号分隔的 `/data` 或 `/mnt` 绝对路径（最多 8 个） |
| `pkg.quick_paths` | `/data/MaxHEN/pkgs,/data/pkg,/data,/data/downloads` | 逗号分隔的常用快捷目录（最多 8 个；留空禁用） |
| `startup.open_after_load` | `none` | `none`, `home_menu` |
| `home_screen.show_title_ids` | `false` | `true`, `false` |
| `game_menu.show_maxhen_options` | `true` | `true`, `false` |
| `display.force_120hz` | `false` | `true`, `false` |
| `rest_mode.resume_reinject_delay_seconds` | `10` | `0` 到 `255` 秒 |
| `cheats.mirror` | `auto` | `auto`, `github`, `cnb` |
| `app_jailbreak.debug_notifications` | `false` | `true`, `false` |
| `cooling.fan_control` | `automatic` | `automatic`, `temperature_threshold` |
| `cooling.temperature_threshold_celsius` | `77` | `0` 到 `100` |
| `overlay.enabled` | `true` | `true`, `false` |
| `overlay.background` | `true` | `true`, `false` |
| `overlay.edge` | `top` | `top`, `bottom` |
| `overlay.align` | `center` | `left`, `center`, `right` |
| `overlay.font_size` | `medium` | `small`, `medium`, `large` |
| `overlay.order` | `fps,cpu,gpu,memory,ip,fan` | 逗号分隔的 `fps`、`cpu`、`gpu`、`memory`、`ip`、`fan` |
| `overlay.show_cpu` / `overlay.show_gpu` / `overlay.show_memory` / `overlay.show_fps` | `true` | `true`, `false` |
| `overlay.cpu_usage_mode` | `average` | `average`, `per_core` |
| `overlay.show_ip_address` | `false` | `true`, `false` |
| `shortcuts.cheats_menu` | `off` | `off`, `r3_l3`, `l2_triangle`, `long_options`, `long_share`, `share` |
| `shortcuts.toolbox` | `off` | `off`, `l2_r3`, `long_share`, `share` |

### 运行时数据

| 路径 | 用途 |
| --- | --- |
| `/data/MaxHEN/payloads/` | 用户 payload ELF |
| `/data/MaxHEN/plugins/` | 带 descriptor 的 MaxHEN 插件 ELF |
| `/data/MaxHEN/cheats/` | 金手指文件 |
| `/data/MaxHEN/cheats_tmp/` | HTTPS ZIP 与解压临时文件（同步后清理） |
| `/data/MaxHEN/MaxHEN.log` | 主运行日志 |
| `/data/MaxHEN/MaxHEN_crash.log` | 保留的 daemon 崩溃信号与回溯日志 |
| `/data/MaxHEN/MaxHEN_util_daemon.log` | Utility daemon 日志 |

<br>

# 主机侧工具

| 工具 | 用途 |
| --- | --- |
| [`scripts/daemon_log.py`](scripts/daemon_log.py) | 从主机拉取守护进程日志 |
| [`scripts/shutdown_max.py`](scripts/shutdown_max.py) | 关闭 MaxHEN 用户态进程，但不结束 `kstuff` |
| [`scripts/sync_dependencies.sh`](scripts/sync_dependencies.sh) | 获取或构建外部 payload 输入 |

<br>

# 仓库结构

```text
.
├── assets/                    项目图片资源
├── docs/                      架构与技术文档
├── scripts/                   构建、依赖和主机侧辅助脚本
├── source/                    本仓库的 PS5 源码
│   ├── bootstrapper/          启动与内嵌 payload 链
│   ├── daemon/                关键守护进程与工具箱注入
│   ├── util/                  工具守护进程、IPC 与金手指
│   ├── shellui/               工具箱与 ShellUI 挂钩
│   ├── i18n/                  共享的工具箱 / 通知多语言目录
│   ├── unpacker/              最终 MaxHEN payload 包装
│   ├── libmax_*/            本仓库共享库
│   ├── common/                共享底层实现
│   └── platform/ps5/stubs/    PS5 系统库链接 stub
├── third_party/               外部源码和预编译库
├── tools/                     仓库侧生成工具
├── build/                     生成的构建产物（忽略提交）
└── .cache/dependencies/       下载的外部输入（忽略提交）
```

完整模块与 IPC 关系见[架构文档](docs/arch.md)。

<br>

# 故障排查

1. 加载 MaxHEN 前，确认外部 `elfldr` 能从 **9021** 连上。
2. 确认这份 payload 是用完整的 PS5 Payload SDK、按当前固件构建的。
3. 工具箱没出现时，先确认已经手动加载 kstuff。没有的话 MaxHEN 会停下。有的话再等 `util → daemon` 启动完，并看日志。
4. 报问题时请附上固件、漏洞加载端、SDK 版本、构建类型、日志和复现步骤。

<br>

# 参与贡献

见 [CONTRIBUTING.md](CONTRIBUTING.md)。

<br>

# 赞助

<a href="https://ko-fi.com/0xp0co"><img src="https://img.shields.io/badge/Ko--fi-Support-FF6433?style=for-the-badge&logo=kofi&logoColor=white" alt="在 Ko-fi 上支持 MaxHEN"/></a>

国内用户也可以扫描下方二维码进行捐赠：

| 支付宝（国内） | 微信（国内） |
| --- | --- |
| <img src="assets/donation_alipay_cn.JPG" width="200" alt="支付宝"/> | <img src="assets/donation_wechat_cn.JPG" width="200" alt="微信"/> |

如果 MaxHEN 对你有用，欢迎支持后续开发。谢谢。

<br>

# 许可证

本项目基于 [GNU General Public License v3.0](LICENSE) 发布。
第三方组件保留各自的许可证与声明。

> MaxHEN 是非官方自制项目，与 Sony Interactive Entertainment 无关。
> 请只在你自己的主机上使用，风险自负。本项目不提供任何担保。
