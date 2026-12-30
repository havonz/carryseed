# Carryseed：在 Apple Silicon macOS 上运行 iOS 用户态的落地方案

本文所有路径均相对本仓库根目录。`build/` 与 `work/` 不入库：构建产物在本机生成，固件由容器下载到数据卷。

当前状态（2026-12-13）：Phase 1 已完成（第 3、4、7 节），iOS 在 Mac 上以 CPU 渲染运行，有原生窗口、触控、键盘、声音和电池设置。接下来的工作见第 8 节。

## 0. 项目信息

### 0.1 名称与定位

- **名称**：Carryseed（2026-12-13 由 Pipsill 改名；GitHub 仓库 `carryseed`，应用内写作 Carryseed）。carry + seed，随身带的种子：同一份 iOS 像一粒种子，带到哪台电脑上都能种下。0.1.0 以 Pipsill 的名字发布。
- **定位**：基于 iDroid 的衍生项目，沿用其 `ikernel`、`fwprep` 与 Docker 路线，把 iOS 用户态带到桌面电脑上。
- **目标平台**：先做 Apple Silicon Mac，之后是 ARM 版 Windows 和 ARM 版 Linux（2026-12-13 定）。三者都要求 ARM 处理器：x86 电脑需要 CPU 模拟，不在本项目范围内。
- **对外表述**：名字用 Carryseed，来源写作 "based on iDroid"。不把 iDroid 用作本项目的名字。

名称查重（2026-12-13）：网页搜索无同名产品、公司或商标；GitHub 无同名仓库、用户或组织（只有一个 2023 年的个人仓库 `CarrySeeds`）；npm、PyPI 无同名包；`carryseed.com`、`.org`、`.io`、`.dev`、`.app` 无注册记录。未在 USPTO 与中国商标网正式检索，域名与 GitHub 组织尚未注册。

### 0.2 仓库形态：带上游历史，独立发展

在本仓库（带上游完整历史的 fork，`github.com/everettjf/carryseed`）里开发，今后独立发展（2026-12-13 定）。

- **协议上没有区别**：只要使用 `ikernel`、`fwprep` 的代码，Carryseed 就是 iDroid 的衍生作品，无论仓库怎么组织都要整体以 GPL-3.0-or-later 发布。
- **必须改内核**：Phase 1 已经改了 `kernel/`（`aio`、`net_dgram_write`）、`tools/fwprep`（`drawing`）和 `docker/`（电池）；Mac 上用 GPU 还要换宿主层（5.3）。这些改动与上游代码分不开。
- **历史即署名**：完整的提交记录保留了原作者信息。
- **与上游的关系**：短期内不向上游提 PR。上游的修复按需挑着合并，不追求保持同步；分歧变大后合并成本会上升，这是接受的代价。

工程约定：

- 新功能优先放新目录（如 `tools/mac-panel`），改上游已有文件时保持改动集中，便于以后挑上游的修复。
- 每个提交仍带 `Signed-off-by`（`git commit -s`），沿用仓库既有约定。

### 0.3 协议与合规

依据仓库内的 `LICENSE`、[CONTRIBUTING.md](CONTRIBUTING.md)、[TRADEMARKS.md](TRADEMARKS.md)。以下是对这些文件的理解，不是法律意见。

| 要求 | 做法 |
| --- | --- |
| 整体 GPL-3.0-or-later | 保留 `LICENSE`；每个新源文件第一行写 `SPDX-License-Identifier: GPL-3.0-or-later` |
| 保留原有版权与许可声明 | 不删改已有文件头；`gpu/patches/`、`gpu/bundle/compat/` 与 `tools/fwprep/aea/` 保持各自的许可 |
| 标明修改 | README 写明基于 iDroid、改了什么及日期；提交历史作为补充 |
| 发布二进制时提供源码 | 发布 App 或镜像时，同时公开对应版本的完整源码 |
| 不含 Apple 的东西 | 不提交固件、从固件提取或反汇编的任何内容、密钥与证书；不拷贝 Apple 的开源代码，只阅读后净室重写 |
| 商标条款 | 改动过的版本不得使用 iDroid 的名字和图标，也不得使用包名 `dev.idroid.panel` |

公开发布前要完成的改名：

- README、网站与文档中作为项目名出现的 iDroid。
- 若发布 Android 应用：应用名、包名、图标和启动画面，位置见 [TRADEMARKS.md](TRADEMARKS.md) 的表格。只发布 Mac 端时不涉及。

只在本地使用时，以上改名都不是必须的。

## 1. 架构选型

### 1.1 为什么不把 `ikernel` 移植成原生 macOS 进程

`ikernel` 是静态 arm64 Linux 二进制。移植为 macOS 用户态进程有三个硬阻塞：

1. **虚拟地址空间冲突**：guest 需要的地址区间和 commpage 地址，在 macOS 进程里已被宿主自己的 shared cache、主程序和真 commpage 占用。
2. **代码签名与 W^X**：不关 SIP/AMFI 时，`fwprep` 改写过的 shared cache 不能以可执行方式文件映射；改用匿名 JIT 内存则各 daemon 无法共享物理页。
3. **`svc #0x80` 同号**：macOS 没有 `seccomp`，这条指令本身就是宿主的系统调用，漏拦一条就直接穿透到宿主 XNU。

### 1.2 `ikernel` 必须跑在 Linux 里吗

原理上不必须：`ikernel` 的本质是拦住 iOS 程序的系统调用并代替 XNU 应答。但现有代码的拦截方式和宿主层是照着 Linux 写的：

- **拦截**：用 `seccomp` 捕获 guest 的 `svc #0x80`。
- **进程模型**：每个 iOS 进程是一个 Linux 进程（`fork`），共享状态放在一块共享内存里。
- **内核接口**：`memfd`、`pidfd`、`/proc`，以及控制 PAC 密钥的 `prctl`。
- **地址空间**：guest 占用固定的地址区间和 commpage 地址。

因此在 macOS 上只有两条路：把 Linux 带上（VM，本方案 Phase 1），或者换掉拦截方式和宿主层（Hypervisor.framework，见 5.3）。

### 1.3 选定方案：arm64 Linux VM + 仓库现有 Docker 路线

仓库已官方支持在 Apple Silicon Mac 的 Docker VM 里运行（[Dockerfile](Dockerfile)、[docker-compose.yml](docker-compose.yml)、[docker/entrypoint.sh](docker/entrypoint.sh)，README "Running in Docker"）。本方案直接以它为底座：

- **构建**：镜像内用 gcc 原生编 `ikernel`、用 Go 编 `fwprep`，不需要 NDK。
- **固件**：入口脚本自动下载所需 IPSW 成员，或使用放进数据卷的本地 IPSW，然后跑 `fwprep install`。
- **存储**：rootfs 位于 named volume（VM 内 ext4），不经过 virtiofs，大小写、链接和 socket 语义都正确。
- **前后端解耦**：面板链路 `27042`、音频链路 `27043` 是 TCP，compose 已映射到宿主 `127.0.0.1`；另有 `8080` 网页交互面板。

在这个底座上，Phase 1 实际新增的是：macOS 原生客户端 `mac-panel`、三处内核与固件准备的修复（见第 7 节 M1、M2）、容器里的电池上报。GPU 加速仍是待调研项（Phase 2，见第 5 节）。

```text
┌──────────────────────────────────────────────────────────────────────┐
│ macOS 宿主 (Apple Silicon)                                            │
│   浏览器  http://127.0.0.1:8080      网页面板（已有）                   │
│   tools/panel.py                     截屏/触控/按键冒烟（已有）          │
│   tools/mac-panel（新增）             AppKit 窗口 + 音频播放 + 设置       │
│        ├── 127.0.0.1:27042  面板链路（kernel/hostlink.h）              │
│        ├── 127.0.0.1:27043  音频链路                                   │
│        └── 127.0.0.1:8080   /api/battery（电池设置）                   │
├──────────────────────────────────────────────────────────────────────┤
│ Docker VM (arm64 Linux, Virtualization.framework)                     │
│   容器 idroid：entrypoint.sh → fwprep install → ikernel /sbin/launchd  │
│   卷 idroid-data:/data   firmware/ 与 root/（VM 内 ext4）              │
└──────────────────────────────────────────────────────────────────────┘
```

---

## 2. 前置条件

| 项 | 本机现状（2026-12-13） | 新环境要做的 |
| --- | --- | --- |
| 容器运行时 | OrbStack，VM 12 核 / 15.7 GiB | 安装 OrbStack、Colima 或 Docker Desktop 之一；给 VM 至少 8 GB 内存（建议 12 GB）、6 核、约 40 GB 磁盘（保留固件时更多） |
| 固件 | 已在数据卷里 | `iPhone14,7` 与 `Watch7,1` 首次启动自动下载（约 11 GB，可续传）；也可把 `*.ipsw` 放进数据卷的 `firmware/` |
| Guest 组件 | 已构建在 `build/guest-*` | 需要 Xcode 与 iOS SDK，在 macOS 上构建（见 Step 3） |
| 内核能力 | 内核 7.2.12，VM 不暴露 PAuth，`fwprep` 已自动走 `-nopauth` | Docker VM 内核需 5.13+；PAuth 是否暴露由 `fwprep` 读 `AT_HWCAP` 自动适配，无需手动加 `-nopauth` |

设备选择：先用默认的 `iPhone14,7` 打通，它是仓库的主要目标且固件可自动下载。`iPad14,1` 属实验性，`docker/fetch-firmware.py` 不带它的下载条目，需要自备 IPSW，放到打通之后再试。

---

## 3. Phase 1：CPU 渲染闭环

### Step 1：构建镜像并首启

```sh
docker compose up --build
```

- compose 已设置 `seccomp=unconfined`、`IDROID_PANEL_BIND=0.0.0.0`（否则面板只绑容器内回环，端口映射不通）和三个端口映射。
- 首次启动依次是：下载固件、`fwprep install`、首启迁移 49 个系统 App（数分钟）。之后的启动不到一分钟。
- 额外的 `ikernel` 参数经 `IDROID_ARGS` 传入，例如排障时用 `--log trap,missing --only SpringBoard`。

**PAuth 分支**：若 VM 不暴露 PAuth，`fwprep` 自动走 `-nopauth` 重写，功能不变、启动略慢。只有启动失败时才需要跑 `spikes/p0probe.c` 排查。

### Step 2：冒烟验证

```sh
tools/panel.py shot boot.png
```

```sh
tools/panel.py swipe 0.5 0.98 0.5 0.3 shot home.png
```

再用浏览器打开 `http://127.0.0.1:8080`，确认网页面板能看到画面并响应点击。

### Step 3：Guest 组件（联网、声音、IPA 安装）

在 macOS 上构建：

```sh
scripts/build-dns.sh
```

```sh
scripts/build-audio.sh
```

```sh
scripts/build-installer.sh
```

然后取消 [docker-compose.yml](docker-compose.yml) 里三行可选挂载的注释并重启容器。入口脚本会把它们拷进 root 并执行 `fwprep job -root` 刷新 launchd 的 job 缓存（本固件的 `launchd` 只读该缓存）。

- **DNS**：Network.framework 的解析桥。网卡与默认路由由 `kernel/bsd_if.cpp` 从 Linux 的 `getifaddrs()` 取得。
- **Audio**：系统混音经 `/dev/idroid-audio` 输出到 `27043`。
- **Installer**：安装未加密的 `.ipa`，可选。

验收：Safari 能打开网页；`tools/panel.py listen` 能收到 PCM。

### Step 4：macOS 原生客户端 `tools/mac-panel`

网页面板走 MJPEG 且没有声音，适合验证；`mac-panel` 提供低延迟画面、正确的滑动惯性和音频。已完成，用法见 [tools/mac-panel/README.md](tools/mac-panel/README.md)。

实现形式：单文件 Swift（AppKit + AVAudioEngine），零第三方依赖，`tools/mac-panel/build.sh` 用 `swiftc` 编译成 `Carryseed.app`（`dev.carryseed.panel`）。

**协议**（以 [kernel/hostlink.h](kernel/hostlink.h) 为准，全部小端）：

服务端到客户端，16 字节头：

| Magic | 头部字段 | 后续 | 处理 |
| --- | --- | --- | --- |
| `IDFB` | `u32 w, u32 h, u32 seq` | `w*h*4` 字节 RGBA | 更新图层 |
| `IDPW` | `u32 on, u32 refresh_hz, u32 0` | 无 | `on=0` 黑屏；刷新率用于驱动窗口刷新 |
| `IDSR` | `u32 sensor, u32 us, u32 0` | 无 | 桌面端忽略 |

客户端到服务端，每条 20 字节：

| Magic | 字段 | 用途 |
| --- | --- | --- |
| `IDTM` | `u64 monotonic_ns, u64 0` | `mac-panel` 不发送：`ikernel` 拿它和自己的 `CLOCK_MONOTONIC` 比（`mach_time_of()`，`kernel/iokit.cpp`），那是 VM 的时钟，不是 Mac 的；不发时按到达时间算 |
| `IDTC` | `u32 finger, u32 phase(0/1/2/3), f32 x, f32 y` | 归一化 0..1 触控，原点左上 |
| `IDKY` | `u32 page, u32 usage, u32 down, u32 0` | Home / 电源 / 音量键，以及硬件键盘（HID 第 7 页） |
| `IDPT` | `u32 buttons, u32 flags, f32 x, f32 y` | 指针事件，iPad 上可用 |
| `IDCR` | `f32 dy, f32 dx, u32 0, u32 0` | 滚轮 / 表冠 |
| `IDNP` | `u32 1`，其余为 0 | 不接收 GPU 宿主自己显示的帧（仅 Phase 2 用） |

音频（`27043`）：16 字节头 `IDAU, u32 rate, u32 channels, u32 bits`，随后是交错 PCM。服务端对跟不上的客户端丢整个 IO 周期，所以客户端要有小的抖动缓冲。

**设计要点**：

- CPU 路径上限 30 FPS（`kMaxFps`）。iPhone 帧约 11.9 MB（1170×2532×4），实测吞吐见第 4 节；窗口不可见或最小化时断开面板连接（`CARRYSEED_KEEP_CONNECTED=1` 可关闭这一行为）。
- 首启迁移期间不要连接面板，进度条每帧都会走链路并拖慢迁移。
- 设备按键：标题栏右侧有一个 Device 菜单按钮（Home、电源、音量、捏合开关、安装 App、设置），菜单栏的 Device 菜单里也有；快捷键 `Cmd+H` Home、`Cmd+L` 电源、`Cmd+↑/↓` 音量。
- 触控：左键拖动为单指触控；滚轮发 `IDCR`；按住 Option 拖动，或打开 Device > Two-Finger Drag（标题栏也有开关），为双指捏合。
- 键盘：其余按键作为硬件键盘转发给 iOS。
- 两个端口都以 1 秒间隔自动重连，等待期间窗口显示状态。
- 设置窗口（`Cmd+,`）：电池电量和是否充电，见下；底部是网站、问题反馈和上游 iDroid 的链接，Help 菜单里也有。

**电池**：`ikernel` 的 `--battery-socket` 接收 40 字节的 `IDBT` 记录。容器里由 `docker/web-panel.py` 上报，状态存在数据卷的 `battery.json`，默认 100%、充电中，初值可用环境变量 `IDROID_BATTERY_PERCENT`、`IDROID_BATTERY_CHARGING` 设定。运行中经 `GET/POST http://127.0.0.1:8080/api/battery` 读写，网页面板和 `mac-panel` 的设置窗口都走这个接口。只在网页面板启用时有效。

---

## 4. 性能预期

下表是按代码和架构做的推断；实测数字在表后。

| 方面 | 相对 Android 手机 | 原因 |
| --- | --- | --- |
| CPU 密集（启动、首启迁移、`fwprep install`、App 冷启动） | 更快 | M 系列单核和多核都强于手机 SoC；VM 内 arm64 指令原生执行，没有翻译；没有手机的温控降频 |
| 系统调用密集 | 机制相同，不会更省 | 每个 `svc #0x80` 仍经 `seccomp` 陷入再由 `ikernel` 应答 |
| 缺页与 `mmap` 密集 | 略有额外成本 | VM 多一层嵌套页表 |
| 图形（动画、游戏、Watch 表盘） | 更差 | 只有 CPU 渲染；面板链路上限 30 FPS（`kMaxFps`）；每帧整幅 RGBA 走 TCP；依赖 Metal 的内容无法运行 |

**实测**（2026-12-13，OrbStack 2 上的 Docker，VM 12 核 / 15.7 GiB，内核 7.2.12，iPhone14,7 画面 1170×2532，CPU 渲染）：

| 项目 | 结果 | 测法 |
| --- | --- | --- |
| 启动到主屏幕（Data 卷已迁移过） | 7–9 秒（两次：9.1、6.6） | 从 `docker-compose up -d` 起计时，到面板链路送出第一幅主屏幕画面；面板端口在 2–3 秒时已可连接 |
| 首次启动（全新 Data 卷，含 49 个系统 App 迁移） | 约 2 分钟 | 同上，只测过一次 |
| 空闲占用 | CPU 约 2%，内存 1.7 GiB，约 1700 个线程 | 主屏幕静置 20 秒后 `docker stats` |
| 界面帧率 | 滑动时 29–30 FPS，即 `kMaxFps` 上限 | 设置列表上下滑动 4 秒收到 98 帧（其中约 2.4 秒在动），`mac-panel` 标题栏读数 29 |
| 滑动时 CPU | 约 3.8 个核 | 同一次滑动期间容器 cgroup 的 `cpu.stat` |
| 面板链路吞吐 | 滑动时 330–355 MB/s，没有丢帧迹象 | 每帧 11.85 MB 未压缩 RGBA；在 macOS 侧经 OrbStack 端口转发读 `27142` |
| `net_dgram_write` 的额外开销 | 每次 `write` 多一次 `getsockopt`，约 0.2 微秒 | 容器内对非套接字 fd 连续调用一百万次取平均；与一次 `seccomp` 陷入相比可忽略 |

iPhone 一帧实际是 11.85 MB（1170×2532×4），不是先前估的 4.5 MB；30 FPS 时链路要承受约 355 MB/s，本机回环转发够用。

结论：Phase 1 的 Mac 是一台"CPU 很快、没有 GPU"的设备。日常界面应当可用，图形要超过手机取决于第 5 节。

---

## 5. Phase 2：GPU 加速（已完成：路线 A，见第 8 节 0.2.x 与 0.3）

> 2026-12-14 选定路线 A：保留 Linux VM，换成 libkrun（Hypervisor.framework），客体内存与 `gpu-host` 共享；0.2 经 Vulkan，0.3 起直接调 Mac 的 Metal。本节保留当时的调研记录。

### 5.1 Mac 的 GPU 很强，为什么用不上

问题不在 GPU 本身，而在 iOS 的绘图指令送不到它那里：

- **iOS 在 VM 里，GPU 在 VM 外**：`ikernel` 需要 Linux，所以整个 iOS 用户态都在 VM 内；Mac 的 GPU 由 macOS 管理。
- **VM 内没有可用的 GPU**：Virtualization.framework 给 Linux guest 的图形设备不提供 Vulkan，而仓库现有路线（Metal 转 Vulkan，[gpu/README.md](gpu/README.md)）要求本机有 Vulkan。
- **现有 GPU 链路假设同一个内核**：`ikernel` 与 `gpu-host` 经 Unix socket 通信，`gpu-host` 用 `SCM_RIGHTS` 传文件描述符，`ikernel` 再把宿主授予的 region 以 `MAP_SHARED` 映射进 guest 进程（`kernel/gpu.cpp`）。vsock 和 TCP 既传不了文件描述符，也共享不了页，所以把 `--gpu` 扩展成网络地址并不能跨 VM 边界工作。

潜力其实比手机大：iOS 应用发出的本来就是 Metal 指令，Mac 的 GPU 原生支持 Metal，不需要像 Android 那样翻译成 Vulkan。

### 5.2 路线 A：保留 Linux VM，让内存过 VM 边界

| 做法 | 优点 | 问题 |
| --- | --- | --- |
| region 改为跨 VM 拷贝 | 实现最简单，`ikernel` 主体不动 | 每帧多一次拷贝，失去零拷贝；性能待测 |
| VM 内沿用现有 Vulkan 路线（virtio-gpu Venus） | 复用现有 `gpu-host` 与 `metal2vulkan` | Virtualization.framework 不提供，要换 hypervisor；Metal 到 Vulkan 再到 Metal，多一层翻译 |
| 宿主与 VM 之间的共享内存设备 | 最接近现有设计 | 依赖 hypervisor 能力，待查 |

除第二种外，都还需要 5.4 的 macOS GPU 宿主。

### 5.3 路线 B：去掉 Linux，改用 Hypervisor.framework

让 `ikernel` 成为 macOS 进程，iOS 的代码跑在一个不带操作系统的裸 VM 里，`svc` 一执行就陷入回 `ikernel`。

**好处**

- 1.1 的三个阻塞都消失：guest 有自己独立的地址空间；guest 内存对 macOS 只是数据，不受代码签名约束；`svc` 不会碰到宿主内核。
- VM 边界不存在了：`ikernel` 和 GPU 宿主都是普通 macOS 进程，可以照常共享内存，`ikernel` 再把这块内存直接映射进 guest。现有链路"授予一块内存、guest 映射它"的设计可以保留，画面也能零拷贝交给窗口。
- guest 可以用 16K 页，和 iOS 一致。
- 不再需要 Docker、VM 镜像和端口转发，面板与音频可以直接做进原生 App。

**代价**

- 重写 `ikernel` 的整个宿主层：陷入方式、进程与线程模型、缺页与内存管理、文件系统语义（macOS 默认卷大小写不敏感）。
- BSD 与 Mach 的应答逻辑可以保留，但这仍是一次大移植，工作量远大于路线 A 的任何一项。
- 之后要同时维护 Linux 与 macOS 两套宿主层。

**未验证**

- 每次系统调用的陷入开销相比 `seccomp` 是快还是慢。
- PAC 密钥在这种 VM 里的行为。
- "每个 iOS 进程一个宿主进程"的模型如何对应到 Hypervisor.framework 的 VM 与 vCPU。

**注意**：用了 Hypervisor.framework 并不等于自动有 GPU。它只去掉了共享内存这个最硬的阻塞，5.4 的两项仍然要做；而且前提是移植本身已经完成。

### 5.4 两条路线都要解决的事

- **macOS 上的 GPU 宿主**：仓库里的 `gpu-host` 面向 Android，后端是 Metal 转 Vulkan，显示走 Android 的缓冲区。

  **已调研**（2026-12-13，`reims-vgpu` 固定提交 `abc5591f`，只读源码，未编译运行）：
  - **能作为普通 macOS 进程运行**：它的宿主库（C ABI `reims_vgpu.h`）不依赖任何 hypervisor，上游的测试就是在同一个进程里模拟 guest 驱动。
  - **但 Mac 上的后端是 Vulkan**：经 Mesa 的 KosmicKrisp 再到 Metal（MoltenVK 不满足要求），没有直接的 Metal 后端。
  - **跨 VM 边界没有现成的传输**：上游假设宿主能直接访问 guest 内存；Mac 上的 region 是私有匿名映射，不像 Linux 那样有可传递的 memfd。
  - **可复用的部分**：本仓库的 `gpu/host/gpu-host.cpp` 已经是一个不依赖 QEMU 的宿主（代替 guest 内核扩展处理提交、门铃和完成）。要换的是 Android 专属的显示链路，以及从 `/proc/self/fd` 找 memfd 的做法。

  结论：先接上这个宿主库，Carryseed 要写的是内存同步和 Mac 窗口显示这一层；直接的 Metal 后端作为以后的优化。最小验证分三步，每步都能单独判断值不值得继续：
  1. 在 Mac 上跑上游的 `peer_tests`，确认 KosmicKrisp 能建设备、能算。
  2. 做一个拷贝版的跨 VM 宿主，单客户端、串行提交，跑 `tests/guest/metaltri.m`。
  3. 跑 `tests/guest/metalsurf.m`，接上 Mac 窗口，测每帧传输量、同步往返和延迟。

  最大的未知是双向内存一致性，比如 ring 计数器、完成状态轮询和 CPU 回读。
- **iOS 的 Metal 内容能否直接交给 Mac 的 Metal**：guest 发出的是为 iOS 编译的着色器和指令。预计大体兼容，但像素格式与特性集的差异需要实测。

### 5.5 调研顺序与取舍

1. ~~读 `reims-vgpu` 源码，回答 5.4 的第一项~~（已完成，结论见 5.4）。
2. 做一个拷贝版 region 的原型（路线 A 第一种），测出帧率和延迟，得到"最省事方案"的上限。
3. 做一个 Hypervisor.framework 的最小原型：在裸 VM 里跑一个只发几个系统调用的 arm64 程序，测陷入开销和 PAC 行为。
4. 依据以上数据在路线 A 与 B 之间选择。

取舍：只想尽快看到 iOS 在 Mac 上运行，Linux VM 加 CPU 渲染最快；目标是让 Mac 的 GPU 充分发挥，路线 B 最彻底但最贵。在调研完成前，`Watch7,1` 的表盘和重度 3D 应用不在范围内。

---

## 6. 排障速查

| 现象 | 原因 | 处理 |
| --- | --- | --- |
| 首启很慢 | 新 Data 卷迁移 49 个系统 App | 正常；期间不要连接面板客户端 |
| 启动慢或某进程无响应 | daemon 死锁或反复崩溃 | 查日志里的 watchdog（10/60/240/300 秒）；对卡住的宿主 PID 发 `kill -30` 导出 guest 线程栈 |
| 看不到 guest 日志 | 默认不转发 guest `stderr` 与 `os_log` | `IDROID_ARGS="--log trap --only 进程名 --guest-env OS_ACTIVITY_DT_MODE=1"` |
| 宿主连不上 `27042` | 面板只绑了容器内回环 | 确认 `IDROID_PANEL_BIND=0.0.0.0`（compose 已设） |
| `tools/panel.py` 截到的是别的系统 | 宿主的 `27042`/`27043` 已被 `adb forward` 占用，容器的端口映射没有生效也不报错 | 在仓库根目录的 `.env`（不入库）里设 `IDROID_PANEL_HOST_PORT`、`IDROID_AUDIO_HOST_PORT` 换宿主端口，客户端用 `IDROID_PANEL_PORT`、`IDROID_AUDIO_PORT` 指过去 |
| SpringBoard 偶发重启（CPU 渲染） | Core Animation 异步图层路径的时序问题 | `IDROID_ARGS="--guest-env CA_DISABLE_ASYNCHRONOUS=1"`，Android App 同样这么做 |
| iPad 每 100 秒重启 SpringBoard | 缺背光驱动 | 用 `IDROID_DEVICE=iPad14,1` 让 `fwprep install` 生成 iPad 自己的 registry，不要套用手机设备树 |

---

## 7. 里程碑

- [x] **M1 首启**（2026-12-13，OrbStack，内核 7.2.12，VM 不暴露 PAuth）：`docker compose up --build` 完成固件准备并启动到主屏幕；`tools/panel.py shot` 拿到截图，网页面板可交互。首启卡在 `tzinit`，修复见 `kernel/bsd_net.cpp` 的 `net_dgram_write`。
- [x] **M2 组件**（2026-12-13）：三个 guest 组件已构建，经 `docker-compose.override.yml`（不入库）挂载，`idroid-dns`、`idroid-installd` 在运行。
  - 联网：Safari 能建立到 443 端口的连接并收到响应。
  - 声音：已验证。在"设置 > 声音与触感 > 铃声"里点铃声，`tools/panel.py listen` 8 秒内录到 6.5 秒非静音 PCM（48 kHz、双声道、16 位，峰值 25300）。此前录不到是因为音频链路同一时间只服务一个客户端，开着的 `mac-panel` 占着它。
  - `mediaplaybackd` 空转：已修复。原因是 `aio_write` 等调用未实现，返回 `ENOSYS` 后被不停重试；`kernel/bsd_aio.cpp` 同步实现了 `aio_*` 与 `lio_listio`，修复后该进程不再占 CPU。`tests/abi/aio.c` 已录制 XNU 记录，`ikernel` 在容器里的回答与之一致。
  - Safari 网页内容：已修复，apple.com 的文字和图片正常显示。原因是没有 GPU 宿主时，WebKit 的 GPU 进程经 CoreGraphics 往 IOSurface（`&w3r`，由 `kernel/iosurface.cpp` 当作线性 `w30r` 提供）里画的内容是空的（导出表面内存确认全为 0）。把全局偏好 `WebKitDebugAcceleratedDrawingEnabled` 设为 `false` 后 WebKit 改用位图后备存储。`fwprep drawing -root DIR -accelerated=false` 负责写入，`docker/entrypoint.sh` 每次启动前调用。Android 端的 CPU 渲染路径没有改，见 `KNOWN-ISSUES.md`。
- [x] **M3 原生客户端**（2026-12-13）：`tools/mac-panel` 逐项实测通过：点击、拖动滚动列表、滚轮、Home（`Cmd+H` / Device 菜单）、音量键（出现音量条）、铃声经 Mac 扬声器播放链路（客户端收到非静音 PCM 并开始播放）、硬件键盘输入（字母、数字、符号、Shift、退格、回车，在 Safari 地址栏验证）。说明：
  - 电源键（`Cmd+L`）：按键链路正常。默认准备的数据卷里 `fwprep` 写了 SpringBoard 的 `SBDontLockEver`（上游的有意设计，见 `tools/fwprep/data.go`），所以按下不锁屏、不熄屏，只用于唤醒。临时去掉该设置后实测：按下 0.23 秒内面板报告熄灭，唤醒后是锁屏界面。要保留锁屏用 `fwprep data -lockscreen`。
  - 捏合：在 Safari 的 apple.com 上实测，`mac-panel` 的双指拖动把放大的页面缩回原大小。两个入口都测过：Device > Two-Finger Drag 菜单开关，以及向窗口发送 Option 按下事件后的普通拖动。
  - 声音：点铃声后 `mac-panel` 先后打印 `Audio … playing 48000 Hz, 2 channels` 和 `Audio output: the output device is pulling sound`，即 Mac 默认输出设备（Mac mini Speakers）的渲染线程取到了非静音采样。扬声器实际出声已由人耳确认（2026-12-13）。
- [x] **M4 实测**（2026-12-13）：第 4 节已补上启动时间、界面帧率、面板链路吞吐和 `net_dgram_write` 开销的实测数字。
- [x] **M4 之后的补充**（2026-12-13）：`mac-panel` 标题栏的设备按键与捏合开关；电池电量可设（容器上报、`/api/battery`、网页面板控件、`mac-panel` 设置窗口），实测状态栏图标随设置变化。
- [x] **M5 GPU 调研**（2026-12-14）：选路线 A（Linux VM 加共享内存），0.2.0 用 Mac 的 GPU，0.3.0 改为 Metal 直连，见第 8 节。

发布相关的事项归入第 8 节的 0.1.0。

---

## 8. 版本路线图

M1–M4 完成后的方向（2026-12-13 定）。

**版本号**：第一个公开发布版是 **0.1.0**。在此之前是内部版本 0.0.x：0.0.1 是 M1–M4 的成果，0.0.2、0.0.3、0.0.4 各对应下面一个目标，三个都完成后发 0.1.0。0.2.x 改为用 Mac 的 GPU（2026-12-14 调整，见下）。之后的版本（2026-12-14 定，12-15 调整）：装 App 的改进并入 0.2.x，按 patch 版本陆续发布；0.3 Metal 直连；0.4 包管理与插件注入，照上游 #2113 用 rootless 方式（原定的 RootHide 方式往后放）。三者都已发布（2026-12-15）；0.4 之后的顺序见「之后的版本」。

顺序：

1. 0.0.2 系统 App。先摸底，GPU 调研的第一项（读 `reims-vgpu` 源码，回答 5.4 第一项）并行做，它决定有多少项能真正解决。
2. 0.0.3 安装 IPA。
3. 0.0.4 墙纸与视觉。
4. 0.1.0 发布。

### 0.0.1 Mac 上的第一次完整运行（已完成）

M1–M4 的成果：Mac 上以 CPU 渲染运行，原生窗口、触控、键盘、声音、电池设置。

### 0.0.2 系统自带 App 全部可用

目标：49 个系统 App 逐个能打开、主要功能能用。

- [x] 摸底：`scripts/app-audit.py` 经 `/dev/idroid-open-app` 逐个打开 49 个 App、截图、查崩溃，自动关掉定位弹窗。结果见 [KNOWN-ISSUES.md](KNOWN-ISSUES.md) 的 "Carryseed on the Mac"：41 能用、4 部分、4 需要 Metal 打不开。
- [x] 已知问题：电话等 App 的玻璃标签栏有黑色噪点（已修，见 0.0.4）；地图依赖 Metal（0.2 起用 Mac 的 GPU）；时区是 UTC（已修：mac-panel 把 Mac 的时区报给容器，见 tools/mac-panel/README.md）。默认不锁屏（`SBDontLockEver`，见 M3 说明）移到 0.4.x。
- [x] 已修：Journal（屏幕色域报 P3，只带 P3 图的 App 不再取不到图）；Passwords（`AppleCredentialManager` 服务，无密码设备可解锁）；Wallet（恢复 `passd`、`financed`，不再被看门狗杀掉）；Files 与预览（恢复 Spotlight 的 `searchd`，"最近项目"能显示）；`fileindexerd` 启动即断言，保持禁用。
- [x] 不修（需要 GPU，见 M5）：Apple Vision Pro、游戏、天气、测距仪；地图的地图区域。
- [x] 余项（2026-12-15 分流）：WebKit 内容随 GPU 解决；相机（0.2 起用 Mac 的摄像头或影片，0.3.1 录像可用）、定位（Mac App 提供）已做；缺的系统调用和 IOKit 接口、运动、蓝牙等移到 0.6。
- 验收：表里每个 App 有明确状态，"能用"的比例作为版本指标。

### 0.0.3 安装 IPA

- [x] 打通最小路径（已验证：`guest/hello` 的示例 App 装上并能点）：`idroid-installd` 已在运行（M2），但还没装过任何 IPA；先装一个自己编译的示例 App。
- [x] 入口：`mac-panel` 拖入、菜单 Install App…、Finder 的"打开方式"；网页面板上传（`POST /api/install`）；`scripts/install-ipa.sh --docker`。
- [ ] 兼容性清单：从开源 App 和自己编译的 App 开始（0.1.0 后继续，不阻塞发布）。移到 0.4.x，写成文档。
- 边界：App Store 的 IPA 带 FairPlay 加密，不解密无法运行；解密工具和绕过手段不进仓库（0.3 节与 `AGENTS.md`）。本版本只面向未加密的 IPA。

### 0.0.4 墙纸与视觉完整性

- [x] 墙纸：默认海报 Mercury（celosia）没有 Metal 建不出渲染协调器；CPU 合成时 PosterBoard 改走固件自己的 CollectionsPoster 分支，显示设备默认墙纸。原记录：启动日志里墙纸和小组件的扩展进程被信号 9 杀掉，且它们申请的 `&8f0` 压缩表面被拒绝（`IOSurface create refused`，`0xe00002c7`）。与 Safari 空白页同类（没有 GPU 时压缩表面没人写），先确认是哪一个原因在起作用。
- [x] 毛玻璃：CPU 渲染器取不到背景，材质改画不透明底色，弹窗有底板（"降低透明度"试过，弹窗仍无底板且栏变红，弃用）。
- [x] 控制中心：CPU 下背景画成半透明黑，模块底板画成深灰（`_Glass.controlCenter` 与 `CCUIOverlayBackgroundView` 的补丁）。
- [x] 玻璃标签栏、Dock、搜索按钮：CPU 下 `_UIViewGlass` 等玻璃材质画成 `secondarySystemBackgroundColor`，标签栏的选中胶囊不再出现黑色噪点。
- [x] 天气小组件（需要 Metal）、动画流畅度：0.2 起用 Mac 的 GPU 解决；天气预报要 FairPlay 签名，不做（见 0.2.x）。

### 0.1.0 第一个公开发布版

0.0.2–0.0.4 完成后发布。

- [x] README 写明来源与致谢、独立发展、只支持 macOS。
- [x] 完成 0.3 节其余的改名与合规项：介绍本项目的文档用 Carryseed，沿用的 iDroid 文档在开头注明。
- [x] 把开发分支合入 `main`，打标签 `v0.1.0`，在 GitHub 上建 Release，写明对应源码（2026-12-13 发布：https://github.com/everettjf/carryseed/releases/tag/v0.1.0）。
- [x] 一份面向使用者的上手说明（[docs/user-guide.md](docs/user-guide.md)）：装容器运行时、`docker compose up --build`、构建并打开 `mac-panel`。
- [x] 域名：carryseed.com（项目网站，`site/`）。
- [ ] 注册 GitHub 组织、商标检索：不阻塞 0.1.0。

### 0.2.x 用 Mac 的 GPU

2026-12-14 调整方向：只做 Mac、只走 GPU，一条路线。去掉 VZ 虚拟机、Docker 外部模式、lavapipe、QEMU 和 Android，也不再保留 CPU 渲染回退；要求 macOS 27 及以上（0.2.1）。架构见 [docs/mac-gpu.md](docs/mac-gpu.md) 与 README 的架构图。

- [x] 一个 libkrun 虚拟机（`krun-vm`，基于 Hypervisor.framework），客体内存是共享内存，`gpu-host` 也映射它；网络走 gvproxy（0.2.0）。
- [x] Metal：客体的 Metal 驱动经 `ikernel` 的 `RgfxAccelerator`、vsock 交给 Mac 上的 `gpu-host`（`reims-vgpu` + `metal2vulkan`），在 KosmicKrisp（Mesa 的 Vulkan on Metal）上跑在 Mac 的 GPU 上；屏幕直接画进 App 窗口（0.2.0）。
- [x] 视频编解码走 Mac 的 VideoToolbox（半虚拟化编解码器）（0.2.0）。
- [x] OpenGL ES：固件自带的 OpenGL ES on Metal 渲染器（0.2.3）。
- [x] 进程连 GPU 主机慢时重试，不再丢掉 GPU（ScriptWidget 编辑器发黑）（0.2.4）。
- [x] 墙纸白条：IOSurface 的 bulk attachments 跨进程保留，非预乘图层不再被当成预乘混合（移植上游 [tiann/iDroid#1605](https://github.com/tiann/iDroid/pull/1605)）（0.2.5）。
- [x] 余项（见 [KNOWN-ISSUES.md](KNOWN-ISSUES.md)）：相机录制 0.3.1 修好；定位由 Mac App 提供；天气预报要 FairPlay 签名，不做；运动等硬件移到 0.6。
- [x] 数据盘安全：App 结束时虚拟机随之关机，同一块数据盘不会被两个虚拟机同时使用（0.2.7）；每次启动先检查并修复数据盘（0.2.8）。
- [x] 用 GPU 把 49 个系统 App 重新逐个检查一遍：49 个都能打开、无崩溃；修了打开通讯录时 iOS 重启（两平面 XR10 屏幕混合）（0.2.9）。

装 App 好用（原定 0.3，2026-12-15 并入 0.2.x，分几个 patch 版本发布）。IPA 安装在 0.0.3 已经打通（拖入窗口、Command-O、Finder 打开、网页上传），Aidoku、Delta、UTM Remote、ScriptWidget 能用；这里补齐兼容性、体验和管理：


- [x] 兼容性一（0.2.9）：微信 8.0.81 能打开（#1 的 `brk` 没再出现）；QQ（exec 字符串按 XNU 排布）、Goodnotes（`memorystatus_available_memory`）修好；微博、小红书、X、Reddit、Obsidian 等 11 个解密 App 能打开；GPU 回复慢时 vsock 不再卡死所有连接（libkrun 补丁）。
- [x] Flutter（0.2.10 检查）：微博、World Clock 能打开并画出界面，没有上游记录的黑屏（tiann/iDroid#341）。
- [x] 兼容性二（0.2.11）：App 扩展注册（PluginKit 的数据容器、小组件出现在小组件库并能放到主屏，如微博）、App Group 容器（微信写入 `group.com.tencent.xin`）、App 与扩展共用钥匙串访问组，都已验证；`guest/extprobe`（`scripts/build-extprobe.sh`）是带小组件的探针 App，可重复检查。更新或卸载时先结束 App 及其扩展的进程，不再继续跑旧版本。
- [x] 体验（0.2.9）：多个 IPA 排队安装、显示进度；上传前检查 FairPlay 加密（`LC_ENCRYPTION_INFO` 的 `cryptid`），直接说明"App Store 的加密包无法运行"，不再装完才崩；失败时给出具体原因。
- [x] 管理：Mac App 的菜单里列出已装的 App，能卸载（0.2.9）；覆盖安装即更新，数据容器保留（0.2.10 验证）。
- [x] 原子安装：安装失败时回滚，不留半装的 App（安装日志 `.install.plist`，上游 #759）；卸载时同时清掉 LaunchServices 里的记录（0.2.9）。
- [x] iOS 正常关机（0.2.10）：Mac App 退出时，`vm/init` 经 `idroid-installd` 调 `reboot3(RB_HALT)`，launchd 按 iOS 自己的流程停掉服务再 `reboot()`，约 7 秒；超过 8 秒才退回到 Linux 的 TERM/KILL。为此 ikernel 补了 `proc_terminate`（launchd 停服务用的调用，之前未实现，launchd 等不到服务退出）和 `EVFILT_SIGNAL`（libdispatch 的信号源）。
- 边界不变：只面向未加密的 IPA；解密工具和绕过手段不进仓库。

### 0.3 Metal 直连

方案、里程碑和风险见 [docs/metal-backend-plan.md](docs/metal-backend-plan.md)：在 reims-vgpu 里新写 `MetalPlatform`，直接调 Mac 的 Metal，取代 metal2vulkan 与 KosmicKrisp 的两次翻译；iOS、协议、ikernel 不变。

- [x] 可行性（2026-12-14）：协议传的就是 Metal 调用和 iOS 的 metallib；reims-vgpu 的核心对一个照着 Metal 定义的 `Platform` trait 泛型；iOS 编译的 metallib 在 macOS 的 Metal 上能直接加载并算对。
- [x] M0 基准数据（`tools/mac-gpu-bench.py`）、M1 compute 原型、M2 进主屏幕、M3 显示与性能、M4 补齐功能并逐个 App 对比（49 个系统 App 和 13 个装的 App 两个后端都能打开；相机、照片、地图、Safari 在 Mac App 里实测），0.3.0 发布（2026-12-15）。
- [x] 发布时 Metal 为默认，Vulkan 保留一个小版本作备用（`defaults write dev.carryseed.panel GPUBackend vulkan`）。
- [x] 之后连同 Mesa、KosmicKrisp、Vulkan loader 一起删掉（0.3.1：应用只带 Metal 后端）。
- [x] 录像：0.3.1 上 8 次录像都由 Mac 的编码器编码，照片里能播放。
- [x] iOS 锁屏时从 Mac 的菜单打开 App 不出现（0.3.1）：idroid-installd 改用 FrontBoard 的解锁选项打开，像手机上从外部打开 App 一样先解锁。
- [x] Safari 网页里播放视频几秒后 backboardd 自己 abort、主屏幕重启（0.3.1）：Core Animation 在 IOKit 里找到为 cameracaptured 放的设备缩放器（AppleM2ScalerCSCDriver），把缩放的视频帧交给它，打不开就 abort。ikernel 现在只让被告知是真机的程序（cameracaptured）看到它。
- 不走 Apple 的 ParavirtualizedGraphics：它要求客体里有 Apple 的半虚拟化 GPU 驱动，我们的 iOS 固件没有；从别的固件移植这个驱动、逆向两头的私有协议，都不符合 0.3 节的规则。

### 0.4 Sileo 包管理与插件注入（rootless，照 iDroid#2113；0.4.0 于 2026-12-15 发布）

2026-12-15 定：照上游 [tiann/iDroid#2113](https://github.com/tiann/iDroid/pull/2113)（#1381 的后续，未合并）的 rootless 方式做，包管理和插件注入都在 0.4，原定的 RootHide 方式往后放。两个开关，都默认关闭：先开 Sileo（包管理），再单独开插件注入；安全启动时都跳过。关掉开关下次冷启动生效，已装的包和图标保留。

这里不需要越狱：内核是自己的，没有要攻破的东西；不搬真机越狱工具和漏洞利用。插件只在本环境内使用，不专门做对付 App 越狱检测（银行、游戏反作弊等）的功能。默认软件源只放开源源。

我们与 Android 的不同：数据盘是 VM 里的 ext4，以 root 运行，没有 SELinux，所以 #2113 里绕过 SELinux 硬链接限制的 `copy_jb_link` 不需要；Android 的 Java 部分换成 fwprep（Go）和 Mac App（Swift）。

- [x] 内核（照搬 #2113）：`#!` 脚本执行（dpkg 维护脚本需要）、`LOCAL_PEERPID`（installd 核实调用者）、`set_guest_mode` 的权限位修正、`/var/jb/var/mobile` 归 mobile、`kern.idroid.packages`、`--sileo` 与 `--tweaks`、开启时 PATH 加上 `/var/jb`。连同 #2113 的测试：`pathtest`、`pkgspawntest`、`socktest`、`xattrtest` 通过；guest 的 `installtxn` 通过，`bootfixes` 里 #2113 加的两项通过（`multi-spawn` 一项要 `/usr/local/bin/hello`，VM 的根里没有，与此无关）。
- [x] 另修：`utimes`/`futimes` 把 Darwin `timeval` 的 32 位 `tv_usec` 当 64 位读，填充里的垃圾让 Linux 报 EINVAL，dpkg 解包时 "error setting timestamps"。现按 32 位读，超范围的微秒按 XNU 进位；新 ABI 测试 `tests/abi/utimes.c`，ikernel 与 Mac 的 XNU 记录一致。
- [x] bootstrap：`fwprep jb`（Go，取代 #2113 的 `SileoBootstrap.java`，`jb_test.go`）。Procursus rootless bootstrap 1900 与 Sileo 2.5.1 在第一次开着开关启动时下载到数据盘（`/data/cache/packages`），按 #2113 固定 SHA-256，不随 App 分发；只在第一次解压（中断可续），之后只刷新我们管理的替身（uicache、sbreload、launchctl、ldrestart、reboot、giveMeRoot），用户删掉的包不恢复；补虚拟包（firmware、cy+os.ios 等，带空文件清单免得 dpkg 警告）。VM 镜像加了 `zstd`。
- [x] 托管替身用 dpkg 本地 diversion（`Library/dpkg/diversions`）：升级 uikittools 或 Sileo 自更新时，包里的 uicache、giveMeRoot 等装到 `.distrib`，不覆盖我们的替身（实测 dpkg 重装 uikittools 后 uicache 仍是替身）。Sileo 源列表里的数字是「已装几个」，不是总包数，Chariz、Havoc 显示 0 正常。
- [x] guest：`idroid-installd` 的 `/var/jb` 同步（`jb_sync.h`）、`pkg_spawn.h`、`idroid-pkgclient`，进 rootfs，entrypoint 每次启动复制到 `/usr/libexec`。
- [x] 插件注入：ikernel 给 SpringBoard 和 App 加 ElleKit / TweakInject 的 `DYLD_INSERT_LIBRARIES`（有插件 dylib 才加；`_SafeMode`、`.eksafemode` 时不加）；只对这些进程放宽 `csops` 报的签名状态。
- [x] 安全模式：注入的 SpringBoard 连续崩两次，第三次不注入；从崩溃栈找出插件（测试 dylib 被准确认出），Mac App 在主窗口弹出表单（sheet，不阻塞与 VM 的连接），可直接重启 iOS。
- [x] Mac App：Settings 新增 Packages 页，两个开关和确认框，默认关；开关经 krun-vm 的 `CARRYSEED_PACKAGES` → 内核命令行 `carryseed.packages=` → `vm/init` → entrypoint 给 ikernel 加参数，iOS 重启生效。`GET /api/packages` 报告实际状态、出错原因与安全模式。
- [x] 许可证：Sileo、Procursus 与各包都在用户打开开关时从上游下载，二进制不进仓库也不进 App；默认源只有 Procursus、Chariz、Havoc（与 #2113 相同）。
- [x] 验收（真正的 Carryseed.app，数据盘用 APFS 克隆）：Sileo 打开、Featured 加载；装 `tree`、`debianutils` 5.17→5.19 与 `uikittools` 升级、卸载 `tree`；加 ElleKit 源与 0xilis 源，装 ElleKit 1.2 与 Dotless，Sileo 的 Reboot Device 后主屏页点消失（SpringBoard 映射里有注入库），关掉注入冷启动后页点回来、映射里没有；故意崩溃的插件触发安全模式并点名；关掉 Sileo 冷启动，没有 `pkgd.sock`、dpkg status 的 SHA-256 不变、SpringBoard 不注入。
- [x] 回归（开关默认关）：49 个系统 App 都打开、无崩溃；Reddit、Runestone、Obsidian、X 四个 IPA 装上并打开。NewTerm 3 beta 能开 zsh（#2113 里的 `Exec format error` 这里没有）。
- [x] 另修：ikernel 加 `kern.ngroups`（16，与 XNU 一致，新 ABI 测试 `tests/abi/ngroups.c`）。Darwin 的 `sysconf(_SC_NGROUPS_MAX)` 读它，apt 降权到 `_apt` 前用它分配组列表，之前 sysctl 失败让 apt 崩溃（`std::bad_alloc`）；Sileo 传 `APT::Sandbox::User=root` 所以没碰到，命令行 apt 会。fwprep 写 `/var/jb/etc/zshenv`（没有包拥有它，用户改过的不动）：App 继承的 PATH 没有 `/var/jb`，zsh 首次设置脚本先于 zprofile 运行，找不到 `rm`。
- [x] DNS：`idroid-dns` 之前对 A 以外的问题一律答「没有记录」（存在的 SRV、TXT、MX 也查不到，不存在的名字也不报 NXDOMAIN）。现在 ikernel 加 `net.idroid.dnsquery`，把原样的查询发给 VM 的 DNS 服务器、原样带回回答；AAAA、SVCB、HTTPS 仍答空（guest 没有 IPv6 和 QUIC）。实测 jabber.org 的 SRV、google.com 的 TXT、gmail.com 的 MX 都能查到，不存在的名字回 NXDOMAIN，经 mDNSResponder 的 `DNSServiceQueryRecord` 也拿到真实 SRV。

### 之后的版本（2026-12-15 定）

0.4 之后按这个顺序。0.5 与 0.6 可以对调；先做 RootHide，因为 0.4 刚发布，用插件的人正多。

#### 0.4.x 收尾（小版本，随时发）

- [ ] 网站放上 0.4 的使用视频（视频 ID 加进 `site/src/data/videos.js`）。
- [ ] IPA 兼容性清单写成文档：已验证的 17 个装的 App，加上 0.4 测过的 NewTerm。
- [ ] 锁屏：Settings 加「启用锁屏」开关（`fwprep data -lockscreen`），默认保持现在的不锁屏（`SBDontLockEver`）。
- [x] 清除 rootless（0.4.1）：之前关掉开关后 `/var/jb` 和图标都留着，没有办法彻底删掉。Packages 页加「清除 rootless…」按钮，确认框写明删什么、不动什么、不能撤销；下次 iOS 重启时执行，完成后回到未开启。
  - iOS 启动前：`fwprep jb -remove` 删掉 `/var/jb`（包、插件、Sileo 与软件源、dpkg 数据库）、根目录的 `/bin/sh` 链接、安装中断标记与安全模式文件，以及下载缓存 `/data/cache/packages`。先改名移走再删，中途断电下次接着删。
  - iOS 启动后：`idroid-installd` 的图标同步在开关关了但登记表不空时再跑一次，注销包里的 App（Sileo、NewTerm 等）并删掉它们的数据容器（现在 `registerJBApps` 只在开关开着时运行）。
  - 不动：装的 IPA 及其数据、系统 App、iOS 设置。插件运行时写在 `/var/mobile/Library/Preferences` 的设置文件不在 dpkg 清单里，无法可靠归属，保留（没有插件加载就不起作用），确认框里说明。
  - 当前方式记在数据盘上，经 `/api/packages` 报告，不只存在 Mac 的偏好设置里；换数据盘或恢复备份后页面仍然正确。
  - 实现：`fwprep jb -remove`（`jb_test.go` 三项测试）、entrypoint 的 `carryseed.packages=remove`、`packages.json` 的 `installed`、`idroid-installd` 的 `removeJBApps`（复用 `-uninstall`）、Mac App 的 Remove Packages… / Keep Packages（`packagesRemove`，iOS 报告已删后自动清掉）。
  - 验收（APFS 克隆的数据盘）：开着 Sileo 时有 Sileo 与 NewTerm；清除后 `/var/jb`、`.jb-removing`、`jb-apps.plist`、下载缓存、`/bin/sh` 链接都没了（debugfs 检查），两个图标消失，数据容器被清空（与卸载 IPA 相同，只留 containermanagerd 的元数据）；再开 Sileo 重新下载、能打开 Featured，NewTerm 不回来；从 Settings 的存储值走完整路径，标记在 iOS 报告后自动清掉。

#### 0.5 RootHide：按 App 开启插件（已发布）

详见下面「RootHide 方式」。

- [x] 前提：arm64e 插件在 libkrun 里能加载（RootHide 的包都是 arm64e）。0.4 验收已经证明：SpringBoard 是 arm64e 进程，只能加载 arm64e 的库，ElleKit 与 Dotless 都注入了进去。开工时用 `lipo -info` 再核实一次。
- [x] 摸底（2026-12-15）：在 APFS 克隆的数据盘上照 RootHide Bootstrap 的 `InstallBootstrap` 手工摆好 jbroot（不带它的 basebin / bootstrapd），结论是能做，没有拦路的问题。
  - 来源与许可证：RootHide 的 Procursus bootstrap（`bootstrap-1900.tar.zst`）和 Sileo（RootHide 版）在 [roothide/Bootstrap](https://github.com/roothide/Bootstrap)（MIT）仓库里，可按提交固定（试用的是 `053072440b88`，bootstrap 的 SHA-256 `420f72d1…`，sileo.deb `e85ab12f…`）；ElleKit 的 RootHide 版在 roothide.github.io 的 `debfiles/`（1.2-3，`741d3ffd…`，BSD-3-Clause）；libroothide 是 MIT，Procursus-roothide 是 0BSD，Sileo 是 BSD-4-Clause（与 0.4 一样只在用户打开时下载，不随 App 分发）。软件源：`roothide.github.io/procursus`（`iphoneos-arm64e/1900`）与 `roothide.github.io`。iOS 27 没有对应的 RootHide bootstrap，与 0.4 一样用 1900。
  - jbroot 怎么找到：全在用户态。每个装 Mach-O 的目录有 `.jbroot` 相对链接指回 jbroot，库按 `@loader_path/.jbroot/usr/lib/...` 链接；libroothide 用 `dladdr` 取 `roothideinit.dylib` 的真实路径，从中解出 `.jbroot-<16 位十六进制>`。这要 dyld 拿到解析过链接的路径（`F_GETPATH`），ikernel 已经是这样。随机值的最低字节必须是其余 7 字节的异或（libroothide 的 `is_jbrand_value`），不然断言失败。
  - 实测结果：ElleKit（RootHide）经 `DYLD_INSERT_LIBRARIES` 注入计算器，计算器正常打开，测试插件从 jbroot 的 `usr/lib/TweakInject` 加载（arm64e）；以 mobile 运行 RootHide 的 sh：`/` 是 jbroot、`/rootfs` 是 iOS 的根、`jbroot`/`rootfs` 命令换算正确，`dpkg-query`、`apt-config`、`dpkg --version`（`iphoneos-arm64e`）都正常。bootstrap 里的命令行工具是 arm64，库和插件是 arm64e。
  - 还没验的（实现时做）：以 root 跑 `dpkg -i`（RootHide 的 dpkg 装包时建 `.jbroot` 链接）、`prep_bootstrap.sh` 的几步（用 fwprep 做，同 0.4）、Sileo 打开与装包；Sileo 等 App 留在 jbroot 原地注册（`@loader_path` 不能挪），idroid-installd 的图标同步要另写一套，不能像 rootless 那样复制进容器；Bootstrap 的 bootstrapd 不带，若有包依赖它再看。
  - 与 rootless 不共存：Bootstrap 自己就先删 `/var/jb`，免得 `@rpath` 载错库。
- [x] 定（2026-12-15）：与 rootless 二选一，两套 dpkg 互不通用。Packages 页的包管理方式三选一（未开启 / rootless / RootHide）；选定后另一种不能选，要先用「清除」（0.4.x 做的 rootless 清除，加上同样做法的 RootHide 清除，删 jbroot）回到未开启才能改选。
- [x] 定（2026-12-15）：按 App 开启只作隔离与稳定性功能来做和宣传，不额外隐藏任何东西（0.4 的边界：不专门对付越狱检测）。
- [x] 清除 RootHide：与 0.4.x 的清除 rootless 同一做法（`fwprep jb -remove`），删 jbroot、它的第二目录（`/var/mobile/Containers/Shared/AppGroup/.jbroot-…`，放 `var`）、下载缓存与 Sileo 的图标；中途断掉下次接着删。按 App 的清单留着。
- [x] 二选一：fwprep 装一种前先查另一种，装着就拒绝；`fwprep jb -status` 报装的是哪种，`/api/packages` 的 `scheme` 带给 Mac App，Mac App 记下来，另一种在菜单里变灰。
- [x] jbroot 随机命名（16 位十六进制，最低字节为其余 7 字节的异或）。按 2026-12-15 的决定不另外隐藏：没选的 App 只是不注入，看得到 jbroot。
- [x] bootstrap：`fwprep jb -roothide` 下载 RootHide 版 Procursus bootstrap 与 Sileo（固定在 Bootstrap 的 `053072440b88`，SHA-256 同上），解到 jbroot，给每个放 Mach-O 的目录建 `.jbroot`；ElleKit 不预装，从 RootHide 源装（Sileo 搜得到）。giveMeRoot 等与 0.4 一样换成 idroid-pkgclient，dpkg diversion 保护。
- [x] dpkg 装的包不带 `.jbroot`（实测 ElleKit 的 `usr/lib/ellekit` 没有）：ikernel 的路径解析在 jbroot 里遇到不存在的 `.jbroot` 时当作指向 jbroot 的链接（`--roothide JBROOT`）。
- [x] Sileo 的图标：idroid-installd 把 Sileo.app 复制进容器，`.jbroot` 改成指向 jbroot 的绝对链接。包服务（Sileo 经 giveMeRoot 调 apt/dpkg）认 jbroot 路径。
- [x] Mac App：Packages 页的「Packages」菜单三选一（Off / Rootless / RootHide）；RootHide 时「Choose Apps…」列出 iOS 自带的 App（Home Screen 在最前）和装的 App，存进数据盘的 `/var/idroid/tweak-apps.txt`（`GET`/`POST /api/tweak-apps`）。ikernel 读 App 的 Info.plist 拿 bundle id，只给清单里的 App（及其扩展）加 ElleKit 的 injector。
- [x] 验收（2026-12-15，克隆盘）：选 RootHide 启动后 Sileo 出现、能打开、Featured 能载入；从 RootHide 源装 ElleKit 1.2-3 成功；清单里只有计算器时测试插件只进了计算器；清除后 jbroot、第二目录、下载与 Sileo 图标都没了，再选 rootless 正常，Sileo（rootless）能打开；Mac App 的测试副本（另一个 bundle id，不碰用户设置）里菜单、Choose Apps 存清单都正常。`go test`、`test_install.py` 通过。
- [x] 发布 0.5.0（2026-12-15）。之后的小版本：0.5.1 工具栏的 Settings 按钮；0.5.2 界面文字写作 RootHide；0.5.3、0.5.5 Choose Apps 列表滚动（改成 Settings 窗口上的表单和表格，原来的 `runModal` 嵌在主线程任务里卡住滚动）；0.5.4 Device > Restart SpringBoard；0.5.5 默认位置改为檀香山 Waikiki，只在选 This Mac's Location 时才向 macOS 要定位权限，退出时显示 "Stopping iOS…"；0.5.6 Choose Apps 不列主屏不显示的系统 App（`LSApplicationLaunchProhibited`、`SBIconVisibilityDefaultVisible` 为假）。
- [x] 天气（2026-12-16 复查）：位置与网络都通，请求卡在 Mescal 签名（`AMSErrorDomain` 12，要 `fairplayd` 与 SEP），仍归「不做」；上游 main 同样禁用 `fairplayd`。

#### 0.6 硬件与系统接口（0.6.0 已发布，2026-12-16）

- [x] 转屏：Device > Rotate Left / Right（⌘← / ⌘→）。iOS 收到方向（copyEvent 答当前方向，移植自上游 f2adafd），有横屏布局的 App 跟着转；窗口转画面、触摸和截图跟着转，画面比例不变。
- [ ] 摇一摇：没有 App 为摇一摇打开加速度计，iOS 走的是协处理器的手势事件，格式不公开；先不做。
- [x] 内存回收：记下 runningboardd 给每个进程的 jetsam 优先级；内存不到 20% 先回收空闲档（挂起的 App 和它的 WebKit 进程），不到 12% 再回收后台 App 和扩展。以前连开几十个 App 后内存耗尽，Safari 打不开网页。
- [x] Network.framework 常用的 socket 选项：SO_NREAD、SO_NWRITE、TCP keepalive、TCP_NOTSENT_LOWAT、TCP_CONNECTION_INFO 等，按这台 Mac 的 XNU 实现（ABI 测试 netopt）。
- [x] 蓝牙、NFC、蜂窝：48 个系统 App 摸底，没有卡在等待上的（Remote 提示开 Wi-Fi，电话提示插 SIM，都是正常提示）。
- [ ] 缺的系统调用和 IOKit 接口：`--log missing` 摸底已跑；其余高频项都是不影响使用的查询。

0.6.1（补丁，2026-12-16）：

- [x] 健身启动黑屏：重新启用（按需）healthd、fitcored 和 fitcoresessiond，健身和健康都能进入设置流程。
- [x] 地图瓦片的 4:4:4 RGB 双平面表面（`_RB4`，Metal 542）在 Mac 上包成纹理（reims-vgpu 补丁 0043）。
- [ ] 定位授权弹窗里的小地图仍是黑的，原因未明。
- [x]（0.16.0）Wi-Fi 显示关闭：要模拟一块 Wi-Fi 芯片（wifid 的驱动接口），单独立项。

0.6.2（补丁，2026-12-16）：

- [x] DCO 签名检查的 CI：每个 PR 的每个提交都要带 `Signed-off-by`（`.github/workflows/dco.yml`）。
- [x] locationd 重启后丢位置：web-panel 除了每次开机，还在 locationd 换了新进程时重新给它位置（内存紧张时 iOS 会重启它）。
- [ ] 定位授权弹窗里的小地图仍是黑的，已查清到这一步：地图在 GPU 上画对了（读出缓冲看得到 Apple Park），弹窗再用 VTPixelTransferSession 在 CPU 上把这张图拷到另一块缓冲去显示，拷出来是黑的。表面排序（SURFACE_ORDER）试过，不是它。下一步查这次 CPU 拷贝：源缓冲的 CPU 只读锁和目的缓冲的写回。
- [ ] 地图的卫星视图是暗的：卫星瓦片是 HEVC 单色（profile 4，4:0:0）和静态图（profile 3）两种，Mac 端不接；iOS 里没有软件 HEVC 可退。profile 3 按 Main 接的改动在 reims-vgpu 的 `mainstill-wip` 分支上，单接它看不出变化，单色那种要在 Mac 上软件解或换格式。

0.6.3（多设备的地基，2026-12-16）：

- [x] 设备目录：每台一个 `Devices/<UUID>/`（`data.img`、`vm.lock`、`gpu/`、`device.plist`），日志在 `Logs/Carryseed/<UUID>/`。
- [x] 老数据迁移：原来的 `data.img` 和 `gpu/` 整个改名搬进第一台的目录（不复制、不覆盖），中断了下次启动接着做；磁盘还被占着就不动。
- [x] 设备窗口（Window > Devices，⇧⌘2）：列表、打开、停止、复制（APFS 克隆，秒完成，不占空间）、改名、删除（放进废纸篓，先确认）、每台的 CPU 和内存。
- [x] 每台一个窗口、一套设置（相机、位置、软件包、内存等），可以同时跑几台；Dock 和 Window 菜单列出所有设备。启动前内存不够会提示，不硬拦。
- [x] 审查（agy）找出的问题已修：崩溃后虚拟机还在刷盘时不碰它的磁盘；退出过程中不再启动新虚拟机、不再装 .ipa；一台的 device.plist 坏了不影响 App 启动。
- [x] 测试：迁移真实数据的克隆；两台同时开机、各自解锁、一台开地图一台开相机；`CARRYSEED_DATA_DIR` 单设备旧模式。
- [ ] 复制出来的设备序列号相同（`tools/fwprep/registry.go` 固定），日后每台给自己的序列号。

0.6.4（Apple Watch，2026-12-16）：

- [x] 型号从 device.plist 一路传到虚拟机（krun-vm 的 carryseed.device=，vm/init 只认 iPhone14,7 和 Watch7,1）；磁盘里装的系统和型号不符就不启动。
- [x] 固件：首次启动在虚拟机里从 Apple 按需下载（约 5 GB），fwprep install 做 watchOS 根。fwprep、内核、表冠协议、watchOS 的 Metal 驱动包上游都已在树里，这次没动。
- [x] 手表窗口：352×430（@2x），表冠 = 滚轮，Home = 按表冠，加侧键；手机专用的按钮和旋转对手表关掉。新设备时可选 iPhone 或 Apple Watch。
- [x] backboardd 走 CPU 合成（--gpu-not backboardd，和上游一样）：放在 GPU 上时 Carousel 切显示状态卡住、被背光看门狗杀掉，表盘出不来。应用仍走 GPU。
- [x] 测试：从 Apple 下载安装、进表盘、应用网格、天气、表冠转动和按下、侧键、点按；手表和 iPhone 同时运行。
- [ ] 不和 iPhone 配对；没有心率、运动、手腕传感器；表壳和表带外观（上游 4d6d72d）没做。

0.6.6（iPhone Duo，2026-12-16）：

- [x] 固件：iPhone19,4（V68AP），iOS 27.2.1 / 24B91034，首次启动按需下载约 12 GB（System、OS cryptex，加上 ExclaveOS cryptex）。go-apfs 补丁读 SHA-256 以外的封印哈希（cryptex 用的）。
- [x] 共享缓存 dyld_shared_cache_arm64e_x1：内核按文件名找缓存，x1 不用手机的固定地址补丁，fwprep 对未知 UUID 的 x1 缓存打 0 个补丁。
- [x] 内核按固件报 CPU：hw.cpusubtype 和 host_info 在 x1 上报 12；回答 kern.grade_cputype（arm64 9、arm64e 12、x1 14）。没有它 installd 把所有 App 判为不兼容，SpringBoard 弹"需要更新"。
- [x] ExclaveOS cryptex：SILManager 从里面读相机、麦克风指示灯的清单；没有它 QuartzCore 抛 CASecureIndicatorLayerInvalidName，SpringBoard 起不来。
- [x] 触摸：设备树有两个触摸传感器（multi-touch 对 disp0，multi-touch2 对 dispsec），触摸屏取外屏的 LocationID 和主屏的 displayUUID，backboardd 才把触摸送到外屏。
- [x] 相机按设备的 target type 找采集配置，找不到就不带相机启动；数据盘只保留真有 APFS 容器的镜像。
- [x] Mac 端：新设备可选 iPhone Duo，窗口 1398×2034（@3x）；设置页写的是正在设置的那台设备。
- [x] 测试：从 Apple 下载安装、锁屏、主屏（宽布局、侧边 Dock）、打开地图和设置、点按、返回、滚动。
- [ ] 内屏（dispsec 1878×2670）、铰链和姿态（合上、半开、打开）；相机。

0.6.7（iPad，2026-12-16）：

- [x] iPad mini 6（iPad14,1，J310AP），iPadOS 27.2.1 / 24B156。fwprep 的 iPad 部分（padFills、背光服务等）原本就在树里；从上游移植了设备和固件、GPU、J310 相机配置、单平面帧缓冲、四声道扬声器（混成立体声送到 Mac）。
- [x] iPad 的共享缓存和 iPhone 14 的不是同一份（UUID a9b5c49d… 对 2031cc2c…）：补丁按缓存 UUID 选，iPad 一份（40 处，3 处指向 iPad 自己的字符串和颜色，都对 iPad 的代码核对过），认不出的缓存一处不打；内核的合成器和计数器改动也按 UUID。
- [x] Mac 端：新设备可选 iPad，窗口 1488×2266（@2x），能左右旋转；Sileo 和插件只给 iPhone 14。
- [x] 合入 PR #7（Ryan Nair）：启动更快（libkrun 并行读盘、来宾内核跳过清零大页）、空闲省电（不再一直传屏幕画面）、屏幕支持时 120 Hz。
- [x] 测试：从 Apple 下载安装、锁屏、主屏、地图（GPU）、点按、横竖屏、声音；iPhone 14 回归（设置、地图、主屏、锁屏声音）。
- [x] iPhone 18 Pro 这一代排进 0.6.10，iPad Air 排进 0.6.11（见下）；新一代 Apple Watch 不做（2026-12-17 用户定：手表有一台就够了）。

#### 0.6.x 补丁（随时发）

- [ ] Wi-Fi 调研：wifid 要哪些驱动接口（IO80211 的 IOKit 服务、Apple80211 ioctl：开关、SSID、BSSID、信号、扫描）才能报"已连接"；先出方案和工作量，可控就排进 0.6.x。

#### 0.6.9 上游的修复，只拿真正有用的（2026-12-16 定，2026-12-17 发布）

分叉点是 2026-12-13（`bde0c02d`），之后上游合了约 490 个我们没有的改动。不整体合并，也不为了迁移而迁移：只拿能说出"修的是哪个 App 或哪个具体问题"、而且读代码确认缺陷在我们这里还在的。每批一个提交，提交说明里列出上游的提交号。下面每一项都读过上游的改动、PR 说明和我们对应位置的代码；没有一项在 Carryseed 上实测过，上游的验证都来自 Android 设备。

第一批，小而确定（已拿）。在设备上对照过的：俄语键盘在 0.6.8 打到第三个字母卡死，0.6.9 不卡；关机再取消不再要密码；`./Payload/` 写法的 IPA 能装能开。其余的靠编译、单元测试和启动回归，没有逐个复现原故障：

- [x] #1334：非英文键盘打几个字母就卡死，重启 iOS 才恢复（commpage 的 quiescent 计数器）。
- [x] #1585、#1755、#1748：IOKit 查询和两类内核对象的端口不回收，系统端口耗尽，App 崩溃时把守护进程一起带走。
- [x] #2733：HLS 视频卡住，100 秒后播放服务被看门狗杀掉（停用 `com.apple.lskdd`）。
- [x] #2015：图书打不开、导不进本地的 EPUB 和 PDF（`bookassetd` 改为按需）。
- [x] #2749：设置里点关机再取消，出现"输入密码"，而设备没有设密码。
- [x] #2494、#2493：TikTok 首次启动崩溃（挂起创建的线程、AppleKeyStore 的 43 号调用）。
- [x] #1586：每次启动在 `/private/var/dirs_cleaner` 留下 4 个目录，磁盘越用越大。
- [x] #1584：信号量在等待者醒来前被销毁，进程被 libdispatch 中止。
- [x] #1659：进程退出时别的线程接着跑，多报一次假崩溃；我们这里还可能让插件的安全模式误触发（推断）。
- [x] #2760：会扫描自身线程的 App 启动崩溃（`task_threads`；要带上 #1674 里 ipc 的两个辅助函数）。
- [x] #1950、#1735：相机 App 读曝光时长时抛异常；成员路径带 `./` 前缀的 IPA 装不上。

第二批，两个大的（已拿）。删 TV 再重启：0.6.8 的布局下会回来，0.6.9 不回来；旧数据首次启动搬一次系统 App，主屏位置、Safari 的数据、已装的 IPA 和 Sileo 都在。重签名：签名里不带权限的 IPA 能装能开，钥匙串本身没有在客体里单独验证：

- [x] #1530、#2698：删掉的自带 App 下次启动又回来。会把现有设备的 43 个系统 App 搬一次位置，先在设备副本上测，并确认 RootHide 的"选择 App"列表不受影响。
- [x] #2147：已有签名但缺钥匙串权限的 IPA 装上后登录失败。约 1300 行，上游只跑了单元测试。

先验证，属实才拿（0.6.9 没有验证完，都没拿，留着）。空转一项看过：主屏空闲时虚拟机占单核 6%–20%，没看出明显空转，但没有进客体里按进程看：

- [ ] #2084：主屏的地图小组件是否是黑的。
- [ ] #2083：允许地图定位后重启 iOS，蓝点是否还在、是否再问一次。
- [ ] #2035：Safari 下载大文件，大小是否完整。
- [ ] #2514：设备日志里有没有 PosterBoard 的 StandBy 时钟断言。
- [ ] #2167：设一张照片壁纸，日志里有没有拒绝创建 `&20h` 表面。
- [ ] #2387：进主屏几分钟后 assetsd 和 launchd 是否空转。
- [ ] #650 的余下部分：跑 Speedtest，看有没有未实现的 `recvmsg_x`、`sendmsg_x`。
- [ ] #2829、#2832：软件包自带的守护进程、tweak 注入系统守护进程。先找一个带守护进程的常用包确认有人要；两项都要改造（`fwprep job` 现在跑在 `fwprep jb` 之前，RootHide 的路径不同），#2832 上游只用替身库测过。

看过、不拿的：

- 所有 metal2vulkan、Vulkan、Adreno、Mali 的改动：我们是 Metal 直连，Mac 的 Metal 原生就能处理。
- Android App、Android 桥接（Wi-Fi、定位、麦克风、亮度、方向锁）、CI、macOS 客体（含 Firefox 多进程 #2718、Safari 下载 #2704）。
- 家庭、屏幕使用时间（#2364、#2025、#2088）：修好后只是"需要 iCloud"的登录墙，或没有数据可显示。
- #2762：放宽的是上游 #1651 加的限制，我们没有那个限制。#1651（App 的 fork 返回 EPERM）要拿的话，得先给 RootHide 放在同一目录下的 jbroot 留出例外。
- 没有观察到故障的内核改动（理论上的竞态、加固、微优化），以及 #478、#1729、#2255、#1138、#1541：证据不够或影响面太小。
- 定位授权弹窗的黑地图上游没有修（#2084 里写明根本原因未解决）。线索：先查清是哪个进程在做那次拷贝，如果它走的是地图的快照服务，照 #2084 的办法让它在进程内渲染。

#### 0.6.10 机型列表（2026-12-16 定，2026-12-17 发布）

新建设备时给用户的就是一个机型列表，每个机型能不能选由这台 Mac 的配置决定。

- [x] 机型数据表 `tools/fwprep/devices.json`：固件地址和成员、屏幕、芯片和主板标识、所属的代、能力标志。fwprep 内嵌它，虚拟机镜像和 Mac 应用各带一份副本，取代原来分散的几处。
- [x] 支持两代：`arm64e`（iPhone 14 这一代，所有 Apple 芯片的 Mac 都能跑）和 `arm64e_x1`（iPhone 18 Pro 这一代，和 Duo 同代）。
- [x] 按 Mac 决定可用：普查发现 x1 这一代的共享缓存大量使用 CSSC（约 68 万处）和 PAuth_LR 的返回指令（约 698 万处），iPhone 14 的缓存里几乎没有，内核也没有兜底。应用启动时用 `sysctl hw.optional.arm.FEAT_CSSC`、`FEAT_PAuth_LR` 问这台 Mac，没有的话这一代的机型显示为不可用并写明原因；不维护芯片名单。`CARRYSEED_FAKE_MISSING_CPU=1` 用来在开发机上看这个状态。没有在缺这两项的真机上试过。
- [x] 新机型，都是全新安装实测到主屏、能装能开 IPA：
  - iPhone 14 Plus（iPhone14,8）：共享缓存的 UUID 和 iPhone 14 不同，但大小相同、补丁位置上的代码和数据相同（每一处校验都通过），所以沿用 iPhone 14 的补丁。相机可用。Sileo 能装能开，软件包对它开放。
  - iPhone 18 Pro（iPhone19,2）、iPhone 18 Pro Max（iPhone19,3）：共用一个固件包，0 补丁启动。屏幕宽度（1206、1320）是从设备树的环境光分区宽度推出来的，实测画面没有拉伸。没有相机（同 Duo）。
- [x] 指令集普查并进 `fw/isa_census.py`。
- [ ] x1 这一代的软件包：Sileo 在 iPhone 18 Pro 上能装能开，但没验证插件能不能加载（当时软件源没刷出包列表，没装成），所以先不开放。
- [ ] iPhone 18 Pro Max 上 `gpsd` 每次启动崩溃约 15 次后停下（18 Pro 上没有）；x1 机型首次启动时 `searchd` 崩溃十几次，第二次启动不再出现。都不影响使用，原因没查清。
- [ ] 退出应用后几秒内再打开，设备不会自动启动（上一个虚拟机还没退完）。
- [ ] 以后的候选：iPhone 13 系列和 SE 3（同为 A15，27.2.1 有固件，各自要实测缓存是否同布局）、iPad mini 蜂窝版、Series 9 的其他尺寸。
- [ ] 最好有一台 M1 或 M2 实测 `arm64e` 这一代的速度，以及"不可用"的判断。

#### 0.6.11 iPad Air（2026-12-17 定，同日发布）

- [x] iPad Air 11 英寸（M4，Wi-Fi，iPad16,8）：全新安装实测到主屏，设置、Safari、地图、控制中心、旋转、装和开 IPA、重启都正常。指令集普查显示它是普通的 `arm64e` 缓存，所有 Mac 都能跑。
- [x] 共享缓存的 40 处补丁位置和 iPhone 14、iPad mini 相同，39 处校验原样通过，PosterBoard 那一处和控制中心的颜色槽用 Air 自己的地址（读它原来的指令得到，逐处校验）。
- [x] 设备树里芯片和主板标识是没有占位标记的零，改为表里有就填表里的数（M4 是 0x8132，主板 0x10）。
- [x] iPad 上打开相机会让界面重启回锁屏（iPad mini 从 0.6.7 起就这样，这次才发现）：iPadOS 相机服务的一个着色器让 Mac 的 Metal 编译服务崩溃，连带 backboardd 中止。先让 iPad 的相机服务不走 GPU，相机能打开但预览是黑的，表里把两台 iPad 标为没有相机。
- [x] 让 GPU host 处理那个着色器（`#main` 管线在 `llvm::air::upgradeAIRModule` 里崩），恢复 iPad 的相机：0.8.6 在 reims-vgpu 里拒掉这种库（补丁 0044），0.8.8 把 iPad 的相机开回。
- [ ] 没测：声音、麦克风、Mac 窗口本身的旋转（只测了 iPadOS 的横屏布局）。控制中心在这台 Wi-Fi 机型上有一个"蜂窝数据"按钮，没查 iPad mini 是否一样。
- Apple Watch Series 12 不做。

#### 0.7 AI 操作 iOS（2026-12-17 定方案，同日做完第一步并发布 0.7.0）

目标：在 Carryseed 里说一句话或给一个任务，AI 看着 iOS 的屏幕把它做完；人看得见它在做什么，随时能停。对象只是 Carryseed 里的 iOS，不碰 Mac。

**已定的取舍**

- 不接 OpenAI Skydive 的非公开接口，不用别的工具的登录凭据（2026-12-22 用户改了主意：0.11.1 起，用户同意后直接用本机 ChatGPT App / Codex 的登录，见 0.11）。
- 不依赖实时视频模型。用普通的视觉模型加 macOS 自带的语音识别，这是 Stardive 和 MiniSkydive 证明可行的路。实时视频留作以后的可选项。
- 核心是 Mac App 里的一层设备控制服务，每台设备一份。内置助手和 MCP 都是它上面的入口。
- 读屏靠文字识别加模型看图，不做无障碍树。

**0.7.0 做了什么**（用户文档 `docs/agents.md`，开发说明 `tools/mac-panel/README.md` 的 Agents 一节）

- [x] 设备控制服务 `tools/mac-panel/ControlService.swift`：Unix 套接字（只有本用户能开），一行一个 JSON 请求。每台设备有它自己的一条面板连接，只在 agent 工作时要画面，窗口那条连接不受影响。
- [x] 帧：每张不同的画面一个编号。`screen` 返回长边不超过 1568 像素的 JPEG、帧号，以及 Vision 识别出的每段文字和位置（每帧只识别一次；App 一开服务就在后台预热识别模型）。
- [x] 动作带"依据哪一帧"：目标周围的画面和那一帧不同就不执行，让调用方重看。实测：锁屏时取的帧号，解锁后再用，被拒绝。
- [x] 等画面稳定：GPU 模式下内核只在屏幕静止约 0.1 秒后才上报画面（`kernel/iokit.cpp` 的 `show_swaps`），所以"稳定"就是等到上报；之后再主动要一张当前画面，视频这类一直在动的屏幕也能得到结果，并标明没有静止。
- [x] 动作：`tap`（坐标或文字）、`press`、`swipe`、`drag`、`type`、`key`、`open`、`rotate`；只读的有 `devices`、`screen`、`apps`、`wait`。坐标按返回的图算，设备横过来时跟着换算（实测横屏游戏里按文字点按钮）。
- [x] 入口：App 包里的 `carryseed` 命令（`Contents/MacOS/carryseed`，Homebrew 会放到 PATH 上）。`carryseed mcp` 是 stdio 上的 MCP 服务；`carryseed OP KEY=VALUE` 是给脚本用的。
- [x] MCP：手写的 JSON-RPC（构建不用 SwiftPM，所以没用官方 SDK；只提供工具，代码很小），同时回答带 `initialize` 握手的旧客户端（2025-11-25 及以前）和 2026-07-28 起无握手、每个请求在 `_meta` 里带版本的新客户端。`tools/mac-panel/cli/test_mcp.py` 对着一个假的服务检查两种协议。
- [x] 开关在 Settings > Agents：看屏幕和动手各一个，默认都关；动手的要先开看的。每个动作记在 `~/Library/Logs/Carryseed/agent.log`（输入的文字只记长度）。
- [x] 验收（iPhone 14 的测试设备）：我自己经 MCP 逐步完成了改设备名、Safari 搜索、打开第三方 App 并在横屏里点按钮；Claude Code（无界面模式，Sonnet）接上后一次完成"看设置里的系统版本和机型名，再在 Safari 里搜一个词并报告第一个结果"，49 秒，中途自己拒绝了 Safari 的定位请求。没有做"每件事连续 5 次里成功 4 次"的统计，iPad 和手表上没试。

**0.7.0 没做到、留给后面的**

- [ ] 整段文字输入：`type` 走的是接在设备上的键盘（HID 按键），只有美式键盘上的字符；中文、表情不行。设备上有多种键盘语言时，打出来的可能是另一种文字（实测过俄语），`next_keyboard` 键可以切换。查过粘贴板这条路：上游的剪贴板助手要把自己的 App 切到前台才能读写粘贴板，会抢走输入框的焦点，不能用。要另找办法（例如 guest 里一个能写粘贴板的后台进程，或者直接送文字事件）。
- [x] 主屏上按文字点图标下面的名字没有反应（iOS 如此）：0.7.1 由服务端改点图标。
- [ ] HTTP 入口（只听本机、带令牌）没做，stdio 够用。
- [x] 文字识别只在英文界面上用过：0.7.1 量了中文并改了设置。键盘按键这类单个字母仍识别不全。
- [ ] 没有图标的定位能力（没有文字的图标要靠模型自己看图）。

**0.7.1（2026-12-17）：命令行补全，skill 随 App 走**

- [x] `carryseed start`（启动一台停着的设备，等到 SpringBoard 起来才回答；靠 guest 里 idroid-installd 写的 home-ready 标记，entrypoint 在每次启动前清掉它）、`stop`（关机，窗口留着；只有一台设备时关窗口会退出 App，agent 就没法再启动了）、`install file=x.ipa`（走网页面板的 `/api/install`，回答里带包名）。三个都算"动手"，也是 MCP 工具。
- [x] `screen` 多返回 `app`：前台 App 的包名，主屏和锁屏为空。idroid-installd 按需问 SpringBoard（`SBSCopyFrontmostApplicationDisplayIdentifier`），一次约 30 毫秒。先试过 FrontBoard 的 display layout monitor，没有授权拿不到内容，弃用。
- [x] 主屏上按文字点图标名字：点了没变化、且前台没有 App 时，服务端改点文字正上方的图标，并在回答里说明。只在主屏这样做，App 里的文字上方可能是别的按钮。
- [x] skill 放进 App 包：`carryseed skill` 打印，`carryseed skill install` 写到 `~/.claude/skills`、`~/.codex/skills`、`~/.cursor/skills`、`~/.gemini/skills`、`~/.agents/skills` 里本机有的那些（`for=`、`dir=` 可指定）。安装 prompt 缩成一句。各家目录来自它们的文档和第三方安装工具的表，Codex 的位置两种说法都有（`~/.codex/skills` 和 `~/.agents/skills`），所以两个都写。只实测了 Claude Code。
- [x] 文字识别：量了中文。纯中文的行本来就读得对；中英混在一行时中文会变成乱码。给识别加上语言表（中文在前，仍自动检测）后混排读对，英文页面的结果不变。韩文和别的文字混在一行仍然读错。
- [x] 评测脚本 `tests/agent/run.py`：每个任务新起一个 agent（默认 Claude Code），只给它 skill，事后按设备自己的状态判定（前台 App、屏幕文字、agent 的回答）。手动跑，不进 CI。0.7.1 上的结果（iPhone 14 测试设备，Claude Code 无界面模式，Sonnet）：7 个任务各 2 遍，14 遍里判定通过 12 遍，每遍 10 到 35 秒；没过的 2 遍任务其实做成了，是判定时文字识别把随机字母串读错一个字母，随机串改成数字后这两个任务重跑 4 遍全过。任务是：看系统版本、看机型名、计算器算乘法、备忘录新建、提醒事项新建、Safari 搜索、地图搜索。iPad 和手表没跑。
- [x] guest 里已经带上了"写粘贴板并替前台 App 预先批准这一次粘贴"的能力（0.8 的整段文字输入用），0.7.1 的 `type` 还没用它。

**0.8.0（2026-12-17）：看得见、停得下、不越界，整段文字输入**

- [x] 整段文字输入（含中文、带重音的字母、表情）：guest 里的 idroid-installd 是后台进程，带上 `com.apple.Pasteboard.background-access` 就能写通用粘贴板（上游的做法是把一个 App 切到前台去写，会抢走输入框的焦点）。Mac 侧再按 Command-V。iOS 对"别的程序复制的内容、又不是用户亲手触发的粘贴"会弹"允许粘贴"，试了两条路：给粘贴内容标上来源为前台 App（`specify-originator`），服务端不认；改用 pasted 自己的代理授权接口（`preauthorizePasteForAuditToken:…`，授权 `proxy-paste-authorization`）为前台 App 预先批准这一次的粘贴板状态，成了。`type` 的规则：美式键盘上有的字符仍逐键输入，其余整段粘贴；`paste=true` 强制粘贴（设备键盘语言不是英语时用）。会覆盖 iOS 的粘贴板，没有恢复。手表上没有这个助手，仍只能逐键。
- [x] 设备窗口上显示 AI 的动作：点的位置一个圈，滑动一条线，顶部一条"Agent：做了什么"，带 Stop 按钮。画在 Mac 窗口上，agent 拿到的画面里没有。
- [x] 停止：窗口上的 Stop，或 Device > Stop Agents（Command-句点）。之后每个动作都被拒绝并告诉 agent"用户叫停了"，直到用户点 Resume。看屏幕不受影响。不跨启动保存。
- [x] 人的触摸优先：用户在设备窗口里点、滚、打字后的 1.5 秒内，agent 的动作等着；等满 20 秒就拒绝。
- [x] 确认：agent 自己声明（动作上的 `risk` 参数，skill 和工具说明要求在付款、发送、删除前填），或者被碰的控件上的字像这类动作（英、中、日的一组词，宁可多问）。在设备窗口上弹出，默认按钮是"不允许"，两分钟没人答算不允许。Settings > Agents 里可改成每个动作都问或从不问。
- [x] 不让 AI 碰的 App：Settings > Agents 里填包名，默认是"密码"和"钱包"。这些 App 在前台时不给画面也不给文字，只许按 Home；也不许 `open`。
- [x] 评测集加了中文输入一项。0.8.0 上的结果（同一台测试设备，Claude Code，Sonnet）：8 个任务各 2 遍，16 遍里 14 遍做成，每遍 10 到 55 秒，中文那项两遍都过；另外 2 遍 agent 根本没碰到设备（一遍是评测脚本自己的权限配置拦了它用完整路径调用命令，一遍是模型服务拒绝了会话），修了脚本后重跑通过。没有一遍被确认框拦住。确认框（拒绝、允许）、Stop 和 Resume、禁用名单是用测试设备手动验证的；"人优先"只看到用户点击时动作变慢约 1 秒，没有做更严格的测量。iPad 和手表没试。
- [ ] 没做：AI 动手前给数据盘存快照（留给 1.0 的快照功能一起做）；密码框不读不回传（没有无障碍信息，分不出密码框；iOS 自己把密码显示成圆点）。
- 已知的局限：确认靠控件上的字和 agent 的声明，没有字的按钮认不出来；Mac 上的确认框挡得住 iOS 里注入的输入，挡不住同一台 Mac 上另一个能点 Mac 界面的程序。

**0.8.1（2026-12-17）**：滑动的标记原来是两个圈中间一条线，看不出从哪滑到哪。改成一颗飞过去的彗星：白色圆头，尾巴由粗到尖，颜色从头到尾是绿、蓝、紫、玫红；点击和落点是同色系的圆环。状态条的边框只在"已停止"时是橙色。

**0.8.2（2026-12-17）**：去掉"每个动作都问"（用户定：太啰嗦；选过它的回到默认）。在 iPad Air 和 iPhone Duo 上各试了一轮 agent（用户定：重点是 iPhone、iPad、iPhone Duo，手表弱一点可以）：

- iPad Air：解锁、读屏、按文字点（重复的文字报出两处让 agent 选）、主屏按标签点图标、前台 App、中文和表情粘贴输入、逐键输入、Home 键、禁用名单，都正常。从底边长滑在 App 里进的是 App 切换器，不是主屏：skill 改成回主屏一律用 Home 键。
- iPhone Duo：App 内的读屏、按文字点、滚动、Home 键、`open` 正常。
- [x] iPad：地图在前台时设备不收任何输入。**不是 bug**（2026-12-17 查清）：是地图的定位权限询问挡在前面。系统弹窗在时 Home 键和底边上滑都不起作用，iPhone（Duo）上一样（没有和真机对比过）；点弹窗上的按钮（如 Don't Allow）后一切恢复。当时点的位置没落在按钮上。skill 里补了一条：按 Home 没反应先读屏，有系统询问就先回答。
- [x] iPhone Duo：主屏的图标、翻页、锁屏上滑和系统弹的权限询问不收触摸（App 内和小组件正常）。**不是回归**：0.6.6 同样如此（当时没测到主屏点击，之前写"0.6.6 是好的"有误）。原因：SpringBoard 从 CoreMotion 读铰链姿态，我们没有铰链传感器，它判定两块屏都不是当前主屏，在外屏上盖了一层"辅助内容窗口"（SBWindowSceneAuxiliaryContentWindow），触摸全被它接走。修法：fwprep 给 Duo 的共享缓存加一条补丁，让"完全合上"这条显示策略恒生效（一条指令），外屏成为主屏。已有的 Duo 设备下次启动时自动补上。以后要做内屏和开合时，改成模拟铰链传感器并撤掉这条补丁。

**0.8.3（2026-12-17）**：机型精简（用户定）。只提供并在发版前测试六个型号：iPhone 14、iPhone 18 Pro、iPhone Duo、iPad mini、iPad Air、Apple Watch Series 9。iPhone 14 Plus 和 iPhone 18 Pro Max 在表里标 `retired`：新建设备的列表里不再出现，已有的这两种设备照常启动，但不再测试、不再修。另：skill 补了"按 Home 没反应先回答系统询问"，"iPad 地图不收输入"查清不是 bug。

之后分批发 patch 版（用户定：修好一项发一版）：
- [x] **0.8.5（2026-12-17，跳过 0.8.4）** iPhone Duo 内屏和开合：已做。除两块屏和铰链服务外还需要三样：`kern.bootargs` 里的 `display-support=3`；SpringBoard、backboardd、MobileGestaltHelper 不被告知是虚拟机（CoreMotion 在虚拟机上不打开物理 HID 传感器；MobileGestalt 的答案缓存在 Data 卷，注册表重建时清一次）；不是虚拟机后合成器输出 10 位 XR 颜色 + 8 位透明度的双平面表面，面板链路读颜色平面。Mac 端：Device > Unfold/Fold（⌥⌘F）和只在 Duo 上出现的工具栏按钮，gpu-host 的显示层跟随当前屏的尺寸，内屏画面转 90°。未做：半开姿态、`carryseed fold`、浏览器面板里内屏是侧的。原计划：上游 tiann/iDroid#2456（未合并）已做了两块屏、铰链角度（HID 传感器页 0xE4，事件类型 44）和设备状态，移植到我们的内核和 Mac 窗口；做完撤掉 `duoCodePatches` 那条"恒为合上"。
- [x] **0.8.6（2026-12-17）** iPhone Duo / 18 Pro 的相机：这一代的共享缓存里自带 Apple 的 `ISP.mediacapture`（dyld 不看磁盘上的文件），所以把 CMCapture 里的插件路径字符串改一个字（`ISH.mediacapture`，`x1ProviderPatch`），我们的采集插件装到那个名字下；采集配置里关掉照片风格渲染和对象对焦跟踪（要 ISP 出语义/分割遮罩）；18 Pro 的前置相机条目要沿 `deviceInfoBase` 链合并。另：相机服务的 OpenGL ES 着色器库没有 `air.version`，会让 Mac 的 Metal 编译服务崩溃并连带 backboardd abort（iPad 相机问题的同一根因），宿主在送编译前拒绝这种库（reims-vgpu 0044）。未做：Duo 展开后内屏预览是黑的（预览缓冲池要 `&8f0` 压缩格式；内核把它映射成 420f 会让前置和录像变绿，已回退），相机界面的文字在内屏上是侧着的。
- [x] **0.8.7（2026-12-17）** Duo 铰链的任意角度：Device > Hinge（合上 / 半开 / 展平）、工具栏 Hinge 按钮下的滑杆（0°–180°，在 0/90/180 处吸附）、`carryseed fold | unfold | hinge to=…|angle=…`。窗口把内屏画成绕中缝对折的两页（`PanelView.spread`：两个裁剪层各带一个同一 context 的 CALayerHost，透视 + 中缝阴影），跟着铰链角度走（指数跟随，τ=0.09 s），窗口绕中线变宽变窄；触摸按透视反算（`unfolded(_:)`）。窗口的缩放比例和中线单独记（`FoldScale`、`foldMiddle`），否则每次开合取整会漂一点。半开（设备状态 2）时 iOS 自己选屏，和速度、时间有关（慢慢从合上打开：外屏一直留到约 150°；一次扫到 125°–149°：直接上内屏；从展平合上：内屏留到约 30°；20° 这种“开一条缝”会来回跳，所以 30° 以下一律当合上）。内核在状态 2 不再指定屏（`hinged = -1`），面板链路跟随 iOS 点亮并绘制的那块；窗口在外屏阶段把另一半机身的背面画在左边（`PanelView.swing`）。半开时没见到应用有专门布局。滑杆的实时拖动没法用后台自动化验证（点窗口会关掉弹出面板），按钮、菜单、命令和动画中间帧验证过。
- [x] **0.8.8（2026-12-18）** iPad 相机。黑预览不是渲染问题：0.6.11 把 `devices.json` 里两台 iPad 的 `camera` 能力关掉之后，(1) `fwprep camera` 不再给 iPad Air 写采集插件读的 `D27/AVCaptureSession.plist`（`cameracaptured` 建设备失败 -12780，插件的 `open` 得 ENOENT），(2) Mac 端 `CameraLink` 不启动，流里没有帧。0.8.6 已经在 reims-vgpu 里拒掉会弄崩 Metal 编译器的着色器库，所以把能力开回即可。遗留：iPad 启动时 `cameracaptured` 会 `abort()` 一次（CoreAnimation 查不到显示，backboardd 还没起来），launchd 重新拉起后正常。
- [x] **0.8.9（2026-12-18）** M1 系列黑屏（issue #6，PR #10，G5t4r；根因由 tyyyyyyyyyyyyyyyy 在 issue 里定位）：Metal 平台的上下文 GPU 地址段写死在 [2 TiB, 3 TiB)（M6 实测可固定），M1 的 Metal 只接受 [96 GiB, 432 GiB)。gpu-host 启动时用一个小的 placement heap 探测 2 TiB 能否固定（`metal_pins_gpu_address`），不能就用 [128 GiB, 384 GiB)、每单位 256 MiB；不按芯片名字判断。`CARRYSEED_GPU_LOW_ADDRESSES=1` 可在任何 Mac 上强制低地址段。本机（M6）两条路径都验证过；没有 M1 可测。
- [x] **0.8.10（2026-12-18）** File > Devices（和 Window > Devices 同一个首页窗口，快捷键留在 Window 那项）；只有一台设备时，上次退出时它在运行就自动启动（`RunningDevices`），否则停在 Start 页。多台设备的行为不变。

- [x] **0.8.11（2026-12-18）** Duo 半开时窗口一阵一阵变黑（用户录的视频）：半开（设备状态 2）时 iOS 会把没在用的那块屏反复打开约一秒再关掉，每次画一帧黑的（`--log missing` 的 `framebuffer: display N power` 可见；内屏在用时是外屏，外屏在用时是内屏；展平静止时外屏也在被这样开关）。原来的规则是"刚打开并画了东西的屏就接管链路"，于是链路 5 秒切 5 次。现在 `shows()` 在铰链不指定屏时，正在显示的屏只要开着就不换，它被关掉才换（`display_power()`）。试过"内屏刚打开就可以接管"的不对称规则，慢慢打开时又来回跳，撤回。实测 17 段来回拖动，每次真正的转换只切一次。
- [x] **0.8.12（2026-12-18）** 新建设备可选存储位置（用户提的）：New Device 多一行 Location（默认 Carryseed 自己的文件夹，Choose… 选文件夹，记住上次选的）。device.plist 仍在 Application Support，多一个 `storage` 路径；`data.img`、`gpu/`、`vm.lock` 在 `<所选>/Carryseed/<UUID>/`。只收 APFS；卷不在时显示 Storage not connected、不能启动、也不在那个路径上建任何东西；Duplicate 的副本放在原设备旁边。
- [x] **0.8.13（2026-12-18）** 已有设备搬位置：详情里的 Move…（同 New Device 的位置菜单）。同卷是 rename；跨卷按数据段（SEEK_DATA/SEEK_HOLE）复制稀疏盘，带进度条和 Cancel，先在目标旁的 `.<id>.moving` 里做完整，再一次 rename 发布、改 device.plist，最后才清旧位置。copyfile(3) 的 COPYFILE_DATA_SPARSE 在这种文件上只有约 8 MB/s（每块都 lseek），自己写的约 800 MB/s。空间不够先提示（磁盘镜像卷的 "important usage" 可用空间读数是 0，取两个读数里大的）。
- [x] **0.8.14（2026-12-18）** M5 的 Mac 能建 iPhone 18 Pro 和 iPhone Duo（用户在推特上收到 M5 Max 的反馈）。原因不是误判：这一代系统用了 PAuth_LR（约 2100 万处 PACIBSPPC/AUTIBSPPC/RETABSPPC）和 CPA（约 470 万处 ADDPT），Apple 的芯片里只有 M6 有；M5 有 CSSC（LLVM 的 apple-m5 定义为证）。密钥关着、CPA 检查关着时它们等价于普通指令，所以 fwprep 在所有主机上把共享缓存里的换成 NOP/RET/ADD/SUB/MADD/MSUB（`plainNewer`），缓存外的程序由 ikernel 在首次陷入时整页改写，corecrypto（自检代码，不能改）逐条软件执行；ikernel 启动时各执行一条来探测有没有这两项。已有设备下次启动时补做一次（`.plain-newer` 标记）。机型表的要求降为只要 `FEAT_CSSC`。在 M6 上验证了改写后的 Duo 正常启动和使用；**没有在 M5 真机上跑过**，M5 还缺 LUT、FAMINMAX、FP8（缓存里没数到无条件使用），要等用户反馈。M1 到 M4 缺 CSSC（约 68 万处，没有一对一的普通形式），仍不支持。
- [ ] 存储位置还没实测的：实体外置盘、真实 iOS 盘跨卷搬完启动（测试机空间不够）、外置卷上的 Move to Trash、非 APFS 的提示框。
- [ ] iOS 为什么反复开关没在用的那块屏（展平静止时也有）：可能是我们少回了它等的某个通知，也可能和反复重发的设备状态有关。
- [ ] 展开时外屏淡出到内屏出现之间约 0.3 秒是黑的（iOS 自己的过渡；链路要等到 150° 或外屏关掉才换）。合上时偶尔有几帧外屏画面是侧着的（画面先到、窗口的朝向后到）。

**接下来的两个大版本（2026-12-18 用户定；同日晚对调：先 tweak 开发平台，后 Skydive）**

- [ ] **0.9：iOS tweak 开发平台**。出发点是在 Carryseed 里验证 tweak 很容易：不用真机、不用越狱，装上就能看效果，崩了有安全模式，设备可以 Duplicate 出一份随便折腾。现有的基础是 0.4/0.5 的 Sileo、ElleKit 注入、安全模式和 `--log trap` 的日志。要做的方向（未细化）：从 Mac 一条命令把编好的 tweak（.deb 或 dylib）装进设备并重载 SpringBoard 或目标 App；把 tweak 的日志和崩溃直接送回 Mac；和 Theos 之类现成工具链接上；让 agent 也能走这条路（改、装、看屏幕验证）。不做：绕过 App 的越狱检测、FairPlay、任何保护的绕过。
- [x] **0.11：Skydive**（2026-12-19 由 0.10 改为 0.11，0.10 给了设备上的开发工具）。0.7 方案里还没做的那一半：Carryseed 自己的内置助手，说一句话或给一个任务，AI 看着 iOS 的屏幕把它做完（0.7/0.8 做的是给外部 agent 用的 `carryseed` 命令和 MCP，以及看得见、能停、会问的那一层）。沿用上面已定的取舍：不接 Skydive 的非公开接口，普通视觉模型加 macOS 自带语音识别，入口建在现有的设备控制服务上。动手前要先定：用哪家模型、密钥放哪、按住说话的交互。 **（2026-12-22 起已做，做法见下面 0.11.0 到 0.11.6）**

- [x] **0.8.15（2026-12-18）** 收尾的一版。(1) Mac 复制、iOS 粘贴（PR #8，PoomSmart 的想法和 Mac 端入口；传输改走主线已有的后台通路）：文字和图片（PNG，`idroid-installd` 的 `-paste-image`，面板 `/api/paste {"image"}`），Command-V 或工具栏 Paste；Command-V 只在 Mac 剪贴板比上次新时才带上 Mac 的内容，在 iOS 里按过 Command-C/X 之后就是 iOS 自己的粘贴；手表没有。原 PR 的助手应用（切到前台、用户自己切回去粘贴）没有采用。(2) 芯片提示写明"需要 M5 或更新"和缺的指令名。(3) 退出后马上重开或磁盘还被上一个虚拟机占着时，启动等它（最多 30 秒）而不是失败。(4) 本地通知：iPhone 14 上 Clock 的计时器到点弹出提醒，正常；远程推送没测。测试：在 iPhone 14 测试设备上，文字（含中文）和图片粘进备忘录都成功；"重复按不重复传""iOS 里复制后不被覆盖""工具栏总是取 Mac 的"几种情形通过；用的是开发用的通知触发口（`CARRYSEED_TEST_PASTE`）和私有剪贴板（`-PasteboardName`），**真实的键盘 Command-V 和工具栏点击没有点过**（当时没拿到屏幕操作权限）。没在 iPad、Duo、18 Pro 上测。

**规划调整（2026-12-18，0.9.10 之后，用户定）**

现状：0.9.0 到 0.9.10 已发布；tweak 开发这条线上，构建、查看视图和类、agent 的 skill 由姊妹项目 Modern Tweaks 的 `mtweak` 承担（mtweak.dev），Carryseed 提供通路（装、日志、屏幕、倾斜、铰链、摇动）。演示视频和两篇文章已发。

1. **0.9 收尾**（细节和逐个项目的分析在 `PLAN-0.9.md` 的「0.9 剩下的」和「OwnGoal 的六个工具」）。思路（2026-12-19 用户定）：把 OwnGoal Studio 的一套开源工具（Irisin、Xrash、Apelin、iGhostVT、Inspector、Fila，都是 MIT，rootless 和 RootHide 两种包，源是 apt.owngoal.dev）当作装进设备里的工具来做兼容。不捆绑、不搬代码；跑不起来的地方按已知问题修，修一项发一版，标准仍是和 XNU 行为一致。下面的版本号是顺序，每项先在测试设备上摸底，摸底结果可能改变顺序或省掉某一版：
   - [x] 0.9.11 崩溃报告（2026-12-19 发布）：进程崩溃时 ikernel 自己写 `.ips` 到 iOS 的 CrashReporter 目录（有意的替身，ReportCrash 要的尸体和 Mach 异常还没有），`carryseed crash list|show` 读它；验收通过：故意崩溃的 tweak，Xrash 里能看到报告并指出它。真正的 Mach 异常投递当时没做（异常端口是桩），0.10.7 做了任务一级的。同版合了 PR #12、#13（各跟一个修正提交），#14 没合（见 PLAN-0.9.md）。
   - [x] 0.9.12 iOS 自己重启后设备停掉：SpringBoard 一分钟内崩三次左右，launchd 重启 iOS，设备随后停止而不是再起来。（2026-12-19 发布：设备自己再启动，5 分钟内最多 3 次；iOS 自己关机显示为已停止。）
   - [ ] 靠后：Duo 上原始加速度计和陀螺仪没有数据（设备运动是通的）。
   - Frida 和调试器（gdb-remote）仍然看反馈再定。
   - 0.9 到 0.9.12 为止（2026-12-19 用户定：不要 0.9.13，从 Irisin 起直接是 0.10.0）。
   - mtweak 那边并行、不占这里的版本号：目录收录这六个工具并写明在 Carryseed 里试到什么程度；Tumble 的 README 加 "Open in Apelin" 按钮；0.9.11 之后 `mtweak install` 报 `crashed` 时附上带符号的崩溃栈；文档加一页「设备上的工具」。
2. **机型不再限于六个**（用户定：现在比较稳定了，可以加新的）。0.8.3 定的"只提供并测试六个型号"到此为止：原六个仍是每次发版前必测的；新机型可以加，加的时候写明验证到什么程度，没验证的写"未验证"。第一个候选是 Apple Vision Pro（PR #14，visionOS 27.2.1）。
3. **社区的 PR 和 issue**：
   - [ ] PR #13（gpu-host：macOS 上 CAMetalLayer 画面冻结，卡顿回退）：审，可以就合并；可能和 issue #6 有关。
   - [ ] PR #12（设备列表右键菜单）：审，可以就合并。
   - [ ] PR #14（Apple Vision Pro）：审，可以就合并。2026-12-19：作者按评审把通用部分拆成 #15–#19（每次启动的 bootsessionuuid、IOSurfaceSharedEvent、IOSurface 的 values 字典、面板链路跨进程、跨进程共享纹理），互相有两处冲突，合在一起经 #20 进了 main（作者的提交原样保留；先在 Test Duo 和 Test 14 上启动、Safari 载网页、地图、相机、微信、respring、折叠都试过；iPad、手表、GPU 测试、帧率没试；还没进任何发布版）。#14 本身（只剩 vision 开关后面的部分）没合：在这台 M6 上固件能下载、launchd 能起，但 backboardd 每十秒 abort 一次（FusedDepth "Failed creating archive"，gpu-host 拒绝两条 …ProgrammableBlending 管线），窗口没有画面；手机不受影响。已在 PR 上回复，等作者。
   - [ ] PR #9（性能优化的大 PR，等对方拆分）：不再只等。自己评估里面哪些确实有用，逐项自己做，每项单独验证、单独发版；用到对方代码的地方在提交里写明来源并保留署名。原则不变：必须真正有用，不为了合并而合并。
     - 2026-12-19 评估（只读了 diff，head 4ff82a93，+12846/−1737，与 main 有 8 个文件冲突；PR 里的数字都是整个 PR 在一台 M4 Pro 上的合计，没有逐项的）。值得自己做的，按顺序，每项单独量、单独发版：
       1. 每个进程的定时线程空闲时不再每秒醒一次（`kernel/kevent.cpp` 的 `timer_main`：`wl_watchdog` 每秒、`necp_route_tick` 每 3 秒）。约 50 行。注意 watchdog 本身是抓丢失唤醒的，改成"有活动的 workloop 才开"要先证明不会漏；量法：空闲 10 秒的上下文切换数。
       2. 被禁用的周期 `EVFILT_TIMER` 不再重装，`EV_ENABLE` 时把漏掉的周期补上（约 20 行）；要先加一个 `tests/abi` 用例对着 XNU 的计数。
       3. `host_region` 用 `PROCMAP_QUERY` 代替每次解析 `/proc/self/maps`（`kernel/memobj.cpp`，约 60 行，只做每次调用的简单版）。
       4. 音频引擎有声才启动、静音约 2 秒后暂停（`tools/mac-panel/main.swift` 的 `AudioLink`，约 30 行；风险是第一声的延迟）。
       5. 默认 vCPU 数取性能核数（6 行；4P+4E 的机器会从 6 降到 4，没量过，先在 M1/M2 上量）。
       6. `/data` 挂 `noatime`、干净时跳过 `e2fsck`（约 25 行，收益可能只有毫秒）。
     - 不取：SHM GPU RPC v3（新传输层）、reims-vgpu 0044–0052（约 3500 行）、`displaySyncEnabled = NO`（main 明确不要）、libkrun 0004–0007、`entry.S` 快路径和各种缓存（跟了四个修复提交，且是在骁龙上验证的）、放松磁盘同步和 `mitigations=off`（耐久与安全的代价）、全局 `-O3 -march`、fwprep 多禁约 30 个守护进程（改了固件行为）。
   - [ ] issue #1（微信启动即崩溃，`brk` 在同一个地址）：已回复近期会尝试。先查这个 `brk` 是缺了哪个内核行为；微信的风控很严，能启动不等于能登录，登录和风控不在范围内（不做绕过检测）。
   - [ ] issue #6（M1 Max 黑屏）：等对方确认；PR #13 合并后请对方再试。
4. **0.10 设备上的开发工具**（2026-12-19 用户定：原来排在 0.9.13 之后的这一段改成 0.10）。**已完成**：0.10.0 到 0.10.16 都在 2026-12-19 发布，0.10.16（build 93）是最后一版，下一版是 0.11（Skydive，走 B）：
   - [x] 0.10.0 Irisin（包管理器）：新开包的设备装 Irisin 5.1.11，不再装 Sileo（2026-12-19 用户定：Irisin 测试没问题就默认，能完全替代就只留 Irisin；已有设备的 Sileo 不动）。rootless（iPhone Duo）和 RootHide（iPhone 14）都走通：加源、安装、卸载、升级、重载主屏幕。为它改了三处底层，对 Sileo 的老设备同样生效：
     - 包的 LaunchDaemons 每次开机加载（`idroid-installd` 的 `loadJBDaemons`，跳过 Disabled 和引导包自带的 shshd）。Irisin 的安装全靠它的 root 守护进程 irisind。
     - 包里的 `launchctl` 除了重启类命令以外都转给真的 launchctl（Procursus 1.2.0，`fwprep jb` 按固定 SHA-256 下载，只取程序本身，放在 `usr/libexec/idroid/launchctl`）。以前是什么都不做的替身，包的安装脚本加载不了自己的守护进程。
     - 包的 App 原地运行（`/var/jb/Applications` 或 jbroot 的 Applications）。irisind 只认包根目录里的可执行文件，从容器副本启动的 App 会被拒绝（"You can browse, but not install"）。试过的路：iOS 27 的 `registerApplicationDictionary:` 已经废掉（日志原话 "You cannot use ... anymore"）；容器里放链接、或者只把主程序换成链接，LaunchServices 重建时都不认。最后的做法：重建时登记副本，等 SpringBoard 认到这个 App（`FBSSystemService canOpenApplication:`，6 秒后开始每 3 秒问一次，最多 5 分钟）再把副本挪到容器里的 `.jb-inplace`，原名换成指向包里 App 的链接；任何重建之前先换回来（`jb_sync.h` 的 `jbMaterializeApps` / `jbLinkApps`）。立刻换的话 SpringBoard 要重启才认新 App。
     - `uicache` 替身改成等安装器登记完才返回（root 调用时在收件目录留一个请求文件，安装器扫完删掉；最多等两分钟）。原因：Irisin 在 uicache 返回后马上自己去调 LaunchServices（icli 的 `registerApplicationDictionary`），这时我们的登记还在半路，结果第一个 App（按路径排序，批量装时是 Fila）SpringBoard 一直不认，重启 SpringBoard 才出现。改成等之后，Irisin 发现 App 已登记就不再动它，只留下两条警告（"Unable to add … to the home screen: … is already installed at …" 和 "the home screen was not updated"），App 实际能用。要去掉警告得改 icli（让它认 Carryseed 登记的副本），可以给 owngoal-dev/icli 提 PR，还没做。
     - 调试时踩的坑：在设备里热替换 `idroid-installd` 再 `launchctl kickstart -k`，旧进程不一定退，两个进程抢同一个 `.wake` 管道，表现为 uicache 随机卡满两分钟。验证这类改动要用重建的镜像整机重启。
     - 没做、记在已知问题里：`irisin-cli` 找不到 App 的目录数据（这里包的 App 有自己的数据容器，真机上是 /var/mobile；要彻底对齐得把包的 App 登记成系统 App，没有现成的路）；Irisin 自己升级自己没试。
   - [x] 0.10.1 Apelin（设备上的 IDE，agent 在设备里写、编、装 tweak）：在设备里建一个 tweak 工程，编译、安装、加载。要在 iOS 里跑编译器，最重。（2026-12-19 做完，build 78。缺的只有一处：`apelind` 是 root，用 `posix_spawnattr_set_uid_np` / `set_gid_np` 把工作进程起成 mobile，再用 `proc_pidinfo(PROC_PIDTBSDINFO)` 核对它确实降了权；ikernel 的 `posix_spawn` 没读 `_posix_spawn_posix_cred_info`（参数描述里第 12、13 项），子进程还是 root，Apelin 就把它杀掉，报 "Process N kept elevated privileges"。现在按标志位设 uid、gid（real、effective、saved 一起），非 root 给 EPERM，在这台 Mac 的 XNU 上核对过；测试 `tests/guest/spawncred.c`。验证（Test Duo，rootless）：Toolchains 里从 Apple 下 Command Line Tools 27.3，七步含自检全过；装 `wiki.qaq.apelin.dev.tweak` 后 New Project 出现 Objective-C Tweak 模板；Distribute > rootless > Build 五步全过，出 `local.apelin.cherry_0.0.1_iphoneos-arm64.deb`；`carryseed tweak install` 后 SpringBoard 报 loaded。没试：agent 写代码（要用户自己登录模型）、RootHide、Swift 工程；`ApelinWidgets` 小组件扩展一直 SIGTRAP。）
   - [x] 0.10.2 Mac 到设备的端口转发：Fila 的共享、iGhostVT 的远程访问、以后的 Frida 都要它。（2026-12-19 做完，build 79。`carryseed forward port=N [local=M]`、`forward list`、`forward remove local=M`，MCP 里同名工具。先试了 gvproxy 的 `/services/forwarder/expose`，不通：ikernel 在 `listen` 时把每个 inet 监听 socket `SO_BINDTODEVICE` 到 `lo`（iDroid 的设计，iOS 的服务不露到外面），gvproxy 从 VM 外拨 192.168.127.2 被拒。保留这个性质，改走 vsock：新端口 27048，`vm/vsock-relay any:27048` 先读一行端口号，连 VM 里的 127.0.0.1:PORT，回 "ok"/"no" 再对拷；Mac 端 `PortForward`（GuestVM.swift）只在 127.0.0.1 监听，不设 SO_REUSEADDR（AirPlay 占着 *:5000 时要报占用）；转发记在 ControlService 里，relay 的 socket 在每次运行的临时目录里，设备一停就失效并被清掉。面板自己的端口（8080、27042–27048）拒绝转发，免得绕过 Develop 开关。验证（Test Duo）：只听 127.0.0.1 的测试监听程序、手动起的 `sshd -D -p 2223`（Mac 上读到 SSH-2.0-OpenSSH_9.7 横幅）都通；无监听时连接立即关闭；冲突、删除、越界端口、停止的设备各给出明确的话。没做：UI、UDP、重启后恢复。发现：OpenSSH 包的 launchd 任务（按连接唤起，inetd 式）在这里不应答，连接被接受后立刻关闭，原因没查。）
   - [x] 0.10.3 起 iGhostVT（终端）、Inspector（进程查看）、Fila（文件管理）：逐个验证，坏一项修一项。（2026-12-19 做完，build 80。iGhostVT 卡在 "Connecting…" 的原因是内核缺陷：ikernel 的 exec 不关 close-on-exec 的描述符（`execve` 和 `posix_spawn` 都是；这台 Mac 的 XNU 上 1 ms 内关，这里要等子进程退出）。`ighostvtd-io` forkpty 后等一根 CLOEXEC 管道在 exec 时关闭来确认 shell 起来了，zsh 一直握着写端，它就永远等下去（用 VM 的调试 shell 对卡住的进程 `kill -30` 取线程栈，再看 `/proc/PID/fd` 定位的）。修法：`exec_image` 在换映像前关掉 900 以下带 FD_CLOEXEC 的描述符（900 起是 ikernel 自己的：kevent 的边沿副本、kLogFd、fileport::kPrivate 以上）。顺带的效果：以前守护进程起的每个子进程都带着它的私有文件（installd 的 fifo、`.wake` 被每个 `exec` 出来的程序握着）。测试 `tests/guest/cloexec.c`。另外：`FIODTYPE` 对终端答 D_TTY；`sysctl kern.proc.all`（及 uid、ruid）给出进程表，root 看全部、其他人只看自己，`ps -ax` 能用了。验证（Test Duo rootless、Test 14 RootHide）：iGhostVT 出提示符，`id` 输出 uid=501(mobile)；Irisin、Fila、Inspector、Apelin、设置、Safari、微信都能开；`tweak install` 后 SpringBoard 报 loaded。没解决：`ttyname` 仍失败（Darwin 的 `devname` 只扫 `/dev` 一层，这里的 pty 叫 `/dev/pts/N`，要改成 `/dev/ttysNNN` 并让 `/dev` 列得出）；Inspector 只列出自己的守护进程（日志里有没答的 `proc_info pidinfo flavor 1` 等，没查）；包里 app 的小组件扩展 SIGTRAP：ExtensionFoundation 报 "Invalid bundle record for current process"，进程路径是 `/var/jb/Applications/…` 而 LaunchServices 登记的是容器路径，0.10.0 的原地运行带来的；OpenSSH 的 launchd 按连接唤起不应答。）
   - [x] 0.10.4（2026-12-19，build 81）Inspector 列出全部进程：它的守护进程对每个 pid 调 `proc_pid_rusage`，ikernel 一律答全零，启动时间和内存为 0 的进程被它滤掉。现在按 Linux 的 `/proc/PID/stat` 填 rusage_info_v0 的时间、常驻内存（footprint 也用它）和启动时刻。Test Duo 上列出 158 个进程，带内存和 CPU。这一版也带上了 #15–#19（经 #20 合入）。
   - [x] 0.10.5（2026-12-19，build 82）包里应用的扩展能运行：应用原地运行靠容器里一个指向包内 `.app` 的链接，扩展经这个链接启动后进程路径是包里的文件，而 LaunchServices 登记的是容器路径，lsd 答不出 `getBundleRecordForCurrentProcess`，ExtensionFoundation 就地 trap（"Invalid bundle record for current process"）。现在带 `PlugIns` 的应用换一种原地形式：容器里是一个目录，里面逐项链接到包内的东西，只有 `PlugIns` 是那份副本自己的（`guest/installer/jb_sync.h` 的 `jbMixApp`/`jbUnmixApp`，重建前照旧还原成副本；`tests/guest/installtxn.m` 加了用例）。副作用：这类应用自己的进程路径是容器路径（可执行文件是链接，ikernel 记的是启动时的名字，不是 vnode 的路径；XNU 记后者），试过改内核按链接目标记，但会连 `sh`→`dash` 这类工具的名字一起变，没做。验证：Test Duo（rootless）和 Test 14（RootHide）上 iGhostVTWidgets 从容器路径运行且不再崩，iGhostVT 的 Live Activity 出现在时钟旁，iGhostVT、Fila、Apelin（重新 Build 五步通过）、Irisin、Inspector 都能开。主屏幕上放小组件没试。
   - [x] 0.10.6（2026-12-19，build 83）伪终端有 Darwin 的名字：`ttyname` 是列出 `/dev`、逐项 `lstat` 比设备号，而这里的 `/dev` 是空目录、从端叫 `/dev/pts/N`。现在 `TIOCPTYGNAME` 给 `/dev/ttysNNN`，路径解析把它引到 Linux 的 `/dev/pts/N`（后面没有终端时引到根里同名的空文件），启动时在根的 `/dev` 里放好 256 个名字。`tests/guest/ttyname.c`（这台 Mac 的 XNU 上同样通过）。iGhostVT 里 `tty` 答 `/dev/ttys000`。
   - [x] 0.10.7（2026-12-19，build 84）Mach 异常投递（任务一级）：`task_set_exception_ports`/`task_get_exception_ports`/`task_swap_exception_ports` 真的记下端口、behavior 和 flavor（fork 继承，任务结束时放掉）；客体线程出错（SIGSEGV/SIGBUS → EXC_BAD_ACCESS，SIGILL → EXC_BAD_INSTRUCTION，brk → EXC_BREAKPOINT）时，出错线程按 behavior 发 `mach_exc.defs`/`exc.defs` 的消息（EXCEPTION_DEFAULT、_STATE、_STATE_IDENTITY，带不带 MACH_EXCEPTION_CODES 都行），等回信；回 KERN_SUCCESS 就带着回信里的线程状态继续跑，否则照旧变成信号并写崩溃报告。等回信的线程可以被 `thread_get_state`/新加的 `thread_set_state` 读写。`tests/guest/machexc.c` 在设备里和这台 Mac 的 XNU 上输出一致。**没做**：线程一级和主机一级的端口（照收不存）、两个 PROTECTED behavior、不是出错引起的异常（EXC_SOFTWARE、EXC_CRASH、EXC_RESOURCE、EXC_GUARD、EXC_CORPSE_NOTIFY）、ReportCrash 要的尸体；`thread_set_state` 对签过名的指针只去掉签名位、不验证（XNU 会验）。崩溃报告仍由 ikernel 自己写。
   - [x] 0.10.8（2026-12-19，build 85）Irisin 开机后第一次打开常崩（Test Duo 上 7 次开机崩 4 次，`memmove` 往新内存写时 SIGSEGV/保护错）：出错地址所在的映射在报告时已经是可写的。原因是写时复制的只读范围被两个线程同时写：两个都出错，第一个把范围恢复成可写并忘掉它（`memobj::on_write_fault`），第二个进处理函数时找不到记录，就当成真错。现在最近恢复过的范围记 2 秒，第二个线程的写照样重来；`vm::write_held` 同理记住最近放开的 8 个范围（连续把几段内存变成可共享时，前一段里出的错可能在后一段被占着时才到处理函数）。修后连续 5 次开机首次打开都没崩。另：出错报告现在带出错地址处宿主的映射（`map` 行）和最近占用的范围，分得清"内存在但不让写"和"内存不在"。
   - [x] 0.10.9（2026-12-19，build 86）Mach 异常投递补到线程一级：`thread_set_exception_ports`/`thread_get_exception_ports`/`thread_swap_exception_ports` 记在线程上（线程结束时放掉，fork 的子进程不继承，同 XNU）；出错时先问线程自己的处理端口，它不接再问任务的。`tests/guest/machexc.c` 加了这两种情况，设备里和这台 Mac 的 XNU 上输出一致。仍没做：主机一级、两个 PROTECTED behavior、非出错类异常、调试器。
   - [x] 0.10.10（2026-12-19，build 87）launchd 按连接启动的任务（`inetdCompatibility`，OpenSSH 的 sshd）拿到连接：launchd accept 之后把套接字做成 fileport，由 xpcproxy 用 `posix_spawn` 的文件动作 FILEPORT_DUP2（类型 4）接到任务的 0 和 1 上；内核没实现这一种动作，sshd 的标准输入输出不是套接字，写完 banner 就以 255 退出。现在实现了（`kernel/proc.cpp`），`posix_spawn` 的文件动作也进了 `--log load`。验证：设备里和经 `forward port=22` 从 Mac 上都读到 `SSH-2.0-OpenSSH_9.7`，`ssh` 走到认证阶段。用一把测试密钥登录 mobile 成功（`id`、带终端时 `tty` 答 `/dev/ttysNNN`）；密钥要放在包环境的家目录 `/var/jb/var/mobile/.ssh/authorized_keys`（第一次放到 `/var/mobile` 被拒，是放错了地方）。`scp`（新旧两种协议）、`sftp`、管道输入、30 万字节输出都通，3 MB 文件上传三次、下载比对一致；第一次 `scp` 卡住过一回，之后没再出现，原因不明。
   - PR #9 第 6 项量过后不做：开机时 `e2fsck -p` 在两台测试设备的 64 GiB 数据盘上不到 10 毫秒，没有可省的；`noatime` 不取（Linux 默认的 relatime 与 APFS 默认只在 atime 早于 mtime 时更新的做法相当，改成 noatime 反而偏离）；`commit=30` 是拿耐久换的，不取。
   - PR #9 的"vCPU 数取性能核数"（`hw.perflevel0.physicalcpu`）核对后不做：这台 M6 有三级核（Super 2、Performance 4、Efficiency 6），按它取会把默认从 8 个 vCPU 降到 2 个。现在的默认 `min(max(2, 核数 - 2), 8)` 留着。其余五项仍未做。
   - issue #1（微信启动即 brk）2026-12-19 关闭：0.9.11 起不再出现，0.10.8 在 RootHide 的 iPhone 14 上多次开机都停在登录页；登录没试。
   - CI 的 `loopdgram` 只在 CI（ubuntu-24.04-arm，`IDROID_TARGET=local`）上失败、设备里通过：已连接的客户端在服务端重启后 `write` 得到 ECONNREFUSED，即 `net_lo_reconnect` 没接上。读代码没找到原因（CI 的共享目录路径长，走的是 `/proc/self/fd/N/./udpPORT` 这种名字，设备里走短路径，这是已知的唯一差别），本机没有能复现的环境。
   - 这一晚看到、没修的：SpringBoard 在 Duo 上崩过一次（SIGBUS，reims-graphics 里 ImageIO 的 ASTC 拷贝按未压缩的 158×158 去读一个 25864 字节的 ASTC 文件，读过了映射的末尾）；locationd 每几分钟崩一次是栈溢出（sp 到了 8 MiB 主线程栈的底，像是无限递归）；Irisin 的两条外观警告；按需启动的 sshd 不给 banner；CI 上 loopdgram。
   - 版本号是顺序；摸底时一装就能用的那一项不单独发版。
   - [x] 0.10.11（build 88）设置了 set-user-ID 位的程序以文件主人的身份运行，包里的 setuid 和 sticky 位保留下来（老设备修一次）；mobile 能用 `sudo`。
   - [x] 0.10.12（build 89）Inspector 的 Loaded Modules：dyld 登记的 `dyld_all_image_infos` 记在进程上，`task_info(TASK_DYLD_INFO)` 照 XNU 回答；实现 `mach_vm_read_overwrite`（任务端口和只读任务端口）。

**已知问题总表与后续版本（2026-12-19 整理，用户定"写进规划并开始"）**

为什么总有新问题：ikernel 里没实现的调用记一笔、回个空答案（代码里这样的地方还有 92 处）。系统 App 早已跑通；OwnGoal 的工具专用内核里平时没人碰的角落，每接一个就踩到一个。今后不等用户撞上再修，主动把缺口扫出来（0.10.14）；几个修复攒成一版再发，不再一项一版。

已知问题（不含"不做"的那些）：
- 内核兼容：ssh 会话输出完不退出、`scp` 卡过一次；RootHide 上 `carryseed exec sh=` 找 `/var/jb` 的 shell；RootHide 的 `/var/tmp` 没有 sticky 位；CI 的 `loopdgram`；locationd 栈溢出反复崩（0.10.15：只在关机时，不再留报告）；Duo 上 SpringBoard 一次 SIGBUS（ASTC，0.10.15 修了文件末页）；故障信号不交给程序自己的处理函数（0.10.16 修了）；`PROC_PIDREGIONPATHINFO` 没实现（0.10.14 补上）；Mach 异常缺主机一级、PROTECTED、非出错类和尸体；崩溃报告无符号；经链接启动的进程路径记链接本身（XNU 记目标）；ApelinWidgets 在 0.10.5 之后没复核（0.10.14 看过，能显示）。
- Irisin：`irisin-cli` 找不到 App 目录；装 App 后误报 "Unable to add"；刚装好几秒内打开的 App 从副本运行。
- 硬件和机型：Duo 展开瞬间黑屏、合上时偶有横着的帧、不能横屏、展开后相机预览黑、原始加速度计和陀螺仪无数据；旋转不转 CoreMotion 的重力；定位弹窗小地图黑、卫星图暗（HEVC）；iPad Air 的包、18 Pro 上的 tweak、M5 Mac 没验证（Fila 0.8.9 在 0.10.14 验过）。
- Mac 端：剪贴板单向；端口转发无界面、无 UDP、重启不恢复。
- PR：#14 Vision Pro（backboardd 反复中止）；#9 还有五项。

顺序：
- [x] 0.10.13（2026-12-19，build 90）收尾稳定。CI 的 `loopdgram`：`write`/`writev` 走 `net_dgram_write`（4d81ed53 起），那里没有 `net_lo_reconnect`，设备上同样会错（在 CI 上加跟踪找到的），CI 全绿。ssh 命令不退出：`pselect` 丢掉了信号掩码，sshd 屏蔽 SIGCHLD 后在 `pselect` 里等它，子进程成了没人收的僵尸；现在照 `sigsuspend` 的做法等待（`guest_pselect_wait`），`sigpending` 也不再总答空集；`tests/abi/pselect` 与这台 Mac 的 XNU 一致。RootHide 的 `exec sh=`（web panel 把 `/var/jb/` 换成 jbroot）和 `var/tmp` 的 sticky 位。用户加的两项：Irisin 旁边手动装 Sileo 可行（RootHide 上 apt 装 2.5.1，开、手动加源、装 Tumble；它的 `sileo://source/` 链接答 "Invalid URL"）；mtweak.dev 源页面加了 Add to Irisin（`irisin://repository/add?url=…`，Irisin 开着和关着都试过）。另见：新 RootHide 设备的 `apt-get update` 说 RootHide 的 Procursus 源未签名（bootstrap 的 keyring 缺 `664421BE84375685`），上游的事。没试：rootless 上手动装 Sileo。
- [x] 0.10.14（2026-12-19，build 91）主动排查。RootHide 的 Test 14 上装 OwnGoal 六个工具（Irisin、Fila 0.8.9、iGhostVT、Inspector、Xrash、Apelin），连同 22 个常用 App 都操作一遍，开着 `--log missing` 计数。按次数补上：`thread_info`（basic、identifier、extended，线程名）、`kern.clockrate`、`proc_info` 的打开文件列表、工作目录、`PROC_PIDREGIONPATHINFO`、线程列表和线程信息、`proc_pidfdinfo`（文件和套接字）、`task_info` 的 basic、VM、power、`__disable_threadsignal`、`F_PREALLOCATE`、`F_SINGLE_WRITER`、`FIODTYPE`、`quotactl`（ENOTSUP，同 APFS）、`EVFILT_VNODE`（用 inotify）；sysctl 缓冲区不够时字符串也回 ENOMEM。12 个新 ABI 测试在这台 Mac 的 XNU 上录，设备上一致；唯一列入 deviations 的是 vnodenote 里 ftruncate 加长文件（inotify 当写）。效果：Inspector 的 Threads 和 Open Files 能用了（别的进程的线程名只有 15 个字符，Linux 的限制）。复核：Fila 0.8.9 能浏览；ApelinWidgets 在主屏上显示（Chats）；Wallet 打不开是 Carryseed 不让 agent 碰它（设计如此）。还剩的缺口（下次）：IOKit 显示和 IOSurface 的近似、`MEMORYSTATUS`（-14）、`fcntl 94`、`map_with_linking_np`、`fchmod_extended`、`LISTCOALITIONS`。
- [x] 0.10.15（2026-12-19，build 92）locationd 栈溢出、SpringBoard 的 ASTC SIGBUS。
   - locationd：只在关机时崩。launchd 关机先停掉 systemstatusd，locationd 收到 SIGTERM 后在清理里由 SystemStatus 的发布端重发状态记录（"Re-sending change record"），同步发送立刻失败、错误处理又重发，直到 8 MiB 栈用完；真机上这时 ReportCrash 已停，不留报告。现在 ikernel 记下 launchd 关机时写的 `kern.willshutdown`（照 XNU 可读回，只有 root 能写），之后不再写崩溃报告；递归本身是固件的，没改。`tests/abi/willshutdown` 与这台 Mac 的 XNU 一致。
   - SpringBoard 的 SIGBUS：iOS 的页是 16 KiB，VM 里 Linux 的页是 4 KiB。映射一个文件，文件结尾所在那一页剩下的部分在 XNU 读到 0，在这里结尾之后整个的 4 KiB 页读了就 SIGBUS（25864 字节的 ASTC 文件，28672 到 32767）。`mmap` 现在给那几页放上零页；`tests/abi/mmapeof`（私有、可写、共享三种）与 XNU 一致。Duo 上那次没能重现，原因按崩溃记录和这个差异判断。
   - 顺带：`--only` 可以重复给（Mac 应用按逗号拆内核参数）。
   - 查到没修的：程序自己为 SIGSEGV/SIGBUS 装的信号处理函数不会被调用（故障只走 Mach 异常端口，否则写崩溃报告）。
- [x] 0.10.16（2026-12-19，build 93）两项合成一版（照"几个修复攒成一版"）。0.10 到此结束。
   - 故障信号：没有 Mach 异常处理端口接的故障，照 XNU 变成信号交给程序自己的处理函数（`fault_signal_deliver`）。这台 Mac 上录到的规则：没映射的地址 SIGSEGV（code 2），映射拒绝访问（PROT_NONE、只读、文件末页之后）SIGBUS（code 1），`udf` SIGILL（2），`brk` SIGTRAP（0）。guest 的地址范围整体预留成不可访问，Linux 在空洞里也报 SEGV_ACCERR，所以按 vm 自己的映射记录区分；Mach 异常码和没人接时进程结束的信号也照此改。信号栈帧改用 `copy_out` 写，栈写不了时不再让 ikernel 自己出错。屏蔽或忽略了的故障信号，XNU 会无限重试同一个故障，这里写崩溃报告结束（列入 deviations）。`tests/abi/faultsignal` 与 XNU 一致。
   - 剩下的缺口（codex 起草，审过并在设备上验证）：`map_with_linking_np` 在 dyld 宣布结束（DYLD_VM_END_MWL）前答 ENOSYS（dyld 自己做修正；答 EINVAL 会让每个进程启动时在 libmalloc 中止），之后答 EINVAL 同 XNU；`EVFILT_MEMORYSTATUS` 照 XNU 接受注册、不会自己触发，kevent 回执保留原来的 flags；`fcntl` 的 `F_GETLKPID`（66）、`F_OFD_GETLKPID`（94）、`F_RECYCLE`（84，EPERM），`F_GETLK` 没有冲突时只改 `l_type`；`fchmod_extended`；`proc_info` 的 `LISTCOALITIONS`。测试 maplink、memorystatus、fcntlpid、fchmodext、listcoalitions。Test 14 上 41 个 ABI 测试都与 XNU 一致，十个 App 走一遍没有故障，日志里不再有这几个缺口。
- [x] （原定 0.10.16 的内容）故障信号交给程序自己的处理函数（2026-12-19 用户定：放进 0.10 最后的补丁）：Mach 异常没人接时，照 XNU 转成 BSD 信号（SIGSEGV、SIGBUS、SIGILL、SIGTRAP、SIGFPE），程序装了处理函数就调用它，能 `siglongjmp` 回去或改上下文继续；没装或是默认动作才写崩溃报告结束。崩溃收集 SDK（Sentry、Crashlytics）、Mono 一类运行时靠它。对照这台 Mac 的 XNU 写 ABI 测试。
- [x] （原定 0.10.17，并入 0.10.16）0.10.14 扫描剩下的缺口：`map_with_linking_np`、`EVFILT_MEMORYSTATUS`（-14）、`fcntl` 94（还有 66、84）、`fchmod_extended`、`LISTCOALITIONS`，每个一个 XNU 对照测试。
- [x] 0.11 Skydive：2026-12-19 定的 B（App 里不接模型）2026-12-22 作废，改为 App 内助手，走用户自己的 ChatGPT 账号，见 0.11.0 起各版。
- [x] ~~0.12（候选）Vision Pro（#14），#9 里真正有用的性能项~~：都在 0.10.x 里做了（见下面的重审）。
- [ ] 1.0 KNOWN-ISSUES 里能修的修完。

**规划重审（2026-12-20，0.10.31 之后，用户要求整理并发布）**

0.10.16 之后 0.10 没有结束，按"已知问题修一项或几项发一版"一直发到 0.10.31（build 108），主要是：
- 0.10.17–0.10.19：Irisin 设备上的 tweak setup；包环境关掉的设备不再被碰；主屏幕卡住时命令照样能用；粘贴不再占着命令通道。
- 0.10.20–0.10.23、0.10.31：Apple Vision Pro（PR #14，后拆成 #15–#19 经 #20 合入）。联网、agent 命令、2560×1440 清晰显示、窗口标题、顶部按钮是拍照（没有 Lock），`makod` 关掉。
- 0.10.24–0.10.27：PR #9 里挑出来的性能项（PR 已关）。量出基线（`docs/performance.md`）、空闲时一个核占满的修复（kqueue 的 eventfd）、`vm_region` 用 `PROCMAP_QUERY`。
- 0.10.28：#21（M1–M4 上跑 18 Pro 和 Duo 的 CSSC islands）、#22（Duo 圆角）、#24（旧版 metallib，抖音画面定格），#23 关闭（取了其中两处检查）。
- 0.10.29：Apple TV 4K（tvOS 27.3，来自 Apple 给 Apple TV 的更新包，Mac 帮忙解 LZRaven）。
- 0.10.30：`launchctl unload`、`carryseed stacks`，安全模式之后不再误报崩溃。

GitHub 现状（2026-12-20）：没有开着的 issue、PR 和讨论；最近 12 个 PR 都已合入或关闭（#13–#24）；476 星，26 个 fork。

还开着的已知问题，按用户能感到的程度排（详见 KNOWN-ISSUES.md）：
- Vision Pro：Environments 打不开（下面单列）；没有包、tweak 和装 App；Mac 的滚轮不是 Digital Crown；启动器里悬停的环境图块画成品红条纹。
- Apple TV：主屏顶排 Photos 图块获得焦点时是黑的；电视（HDMI）相关的设置不起作用。
- 地图：定位权限弹窗里的小地图黑（Duo 外屏上更明显）、卫星图暗。
- Duo：展开后内屏相机预览黑、展开瞬间约 0.3 秒黑、不能横屏、原始加速度计和陀螺仪无数据；旋转不转 CoreMotion 的重力。
- 偶发：Duo 启动时 backboardd 的 ikernel host fault（堆损坏）、iPad 启动时 `cameracaptured` 中止一次。
- 没验证：M5 上的 18 Pro/Duo（等反馈），M2–M4 的 GPU 地址范围，iPad Air 的包，18 Pro 上的 tweak。
- 不做或靠后：Wi-Fi 显示已连接（上游约 3700 行，收益小，有人要再做）。

接下来的顺序（建议）：

1. **0.10.32 起：Vision Pro 的 Environments**（2026-12-20 用户："应该得继续做"）。调查结论见 [docs/vision-environments.md](docs/vision-environments.md)：四个阻碍里，前两个（虚拟机里全部 Unavailable、场景等不到地板）在本地分支 `wip/vision-environments` 上解决了，第三个（网格的 payload 通路）有绕法，第四个是 GPU：缺 tile pipeline、部分渲染管线建不出来、一个由函数常量算出的贴图槽位被拒，画面全黑。Mac 上 gpu-host 跑的是 Mac 自己的 Metal，它有 tile pipeline，所以第一项是"把创建经线路带到宿主"，不是在 Vulkan 上重写。分三步，每步都先在 Test Vision 上验证：
   - [ ] a. tile pipeline 经线路在宿主的 Metal 上创建（先看 RealityKit 在设备不报 tile 支持时是否走别的路，能绕就先绕）。
   - [ ] b. 在这台 Mac 的 Metal 上用同样的常量值建 `realitykit::fsSurfacePbr`，看 Metal 本身拒不拒；不拒就把 bundle 的检查放宽到与 Metal 一致。查清 "did not fit the ring" 和网格 payload 失败的原因。
   - [ ] c. 画出来以后：Mac 的滚轮当 Digital Crown（调沉浸度），试下载一个环境（Mount Hood），再把分支上的改动整理成正式提交。
   - GPU 的改动是 `gpu/patches/reims-vgpu` 里的补丁，发版前 iPhone、iPad、Apple Watch、Apple TV 都要回归。画不出来就不发，分支一直留着。
   - **0.10.32 进度**（2026-12-20）：a 完成（tile pipeline 经线路建在 Mac 的 Metal 上）；b 完成（"did not fit the ring" 是 linked functions 太多，改成 linked-function set；bool 常量不给值算 false，按 Metal 放宽）；地板（世界锚点）和网格默认值随版本发。新的阻碍：CoreRE 在虚拟机里关掉 argument buffer，打开后 GPU page fault。Crown：consumer-control 滚动不进 visionOS 的沉浸度（SurfBoard 读的是 `SFBRealityDialEvent`），原型在 `wip/vision-environments-2`。下一步：argument buffer → Crown 的 dial 通路 → 放开 Ready。
   - **0.10.33**（2026-12-21）：材质反射按 Metal 折叠未给值的常量（补丁 0055），bundle 自带测试恢复全过。argument buffer 的 GPU page fault 仍未找到根因：多数开机出现、少数开机没有；已排除反射内容、零地址、heap 与缓冲区位置、对象在飞行中被释放、AB 指针未驻留、CPU/GPU 数据同步（见 docs/vision-environments.md）。用户定：先发 0.10.33，之后交给 agy 重新审视。
   - **0.10.34**（2026-12-21）：HEIC 图片（单张图、带透明通道、Main Still Picture）由 Mac 解码（补丁 0056–0059），Apple TV app 的竖版海报显示；地图卫星视图显示（0060–0063：两平面 sRGB 贴图、pass 的 tile 内存、argument buffer 数组的每一项、residency set 传给主机）。Vision Pro 开 argument buffer 仍有 page fault，这三项不是根因。
   - **0.10.35**（2026-12-22）：去掉 Android 时代遗留的 5 个图形开关，RenderBox 上 GPU；tvOS 的 Photos / Podcasts 动态图标不再变黑（补丁 0064、`PIDORIGINATORINFO`）。iPhone Duo：展开后相机可用（告诉 CMCapture 没有压缩格式的硬件）、外屏定位弹窗的地图显示（`CA_DISABLE_DETACHED`：Duo 不知道自己在虚拟机里，CA 会给 Metal 图层单独的显示平面）、合上时不再横着闪（每种面板尺寸一个图层，有了画面才告诉 app）、内屏按自己的分辨率画（0065）。两平面表面的首次填充改由 CPU 做（0066：同一块内存有两个 GPU 地址，GPU 填充会盖掉后面的绘制）。
   - **0.10.36**（2026-12-22）：Vision Pro 的“环境”打通。数码表冠是独立的 HID 服务（0xFF0B/1，滚动事件，每格 0.375%），Mac 上按住 Option 滚动。查了四轮的 GPU page fault 根因：RealityKit 用可见函数表取顶点，渲染管线的函数表没有实现，gpu-host 也没有接受 FUNCTION_POINTERS（补丁 0067）；是 macOS 的 gpuEvent 报告（出错地址全是 0）和 Metal 校验层指出的。网格跨进程共享靠 `newBufferWithIOSurface:`（0068）。环境下移 1.5 米，眼睛不再埋在地里。同时清理了上游 Android 遗留：docs/gpu、gpu-host 里只在 Linux/Android 编译的分支、帧提示、Vulkan 构建选项，AGENTS.md 等文档按现状重写。
   - **0.10.37**（2026-12-22）：iPhone Duo 折叠再展开后，内屏的 widget 不再空白。WidgetRenderer 允许同时在前台的 widget 总面积是主屏的 3 倍，Duo 的主屏是外屏，展开后两块屏的 widget 一起在前台就超了，超出的永远不画；上限改为两块屏面积之和的 3 倍（`duoCodePatches`）。脚本和 CI 只为 arm64 Linux 构建，不再需要 NDK，Android 目标去掉。iPad 和 iPhone 18 Pro / Pro Max 每次启动少等 30 秒：IOMobileFramebuffer 数设备树里的显示通道，等到有同样多的 framebuffer 或 30 秒为止，外接显示通道（dispext0/1）没有对应的 framebuffer，以前只对 Duo 和 Apple TV 去掉，现在都去掉。iPad 上每次启动 `chronod` 中止一次也是因此。
   - **0.10.38**（2026-12-22）：新机型 Apple HomeView（桌面款 HomeAccessory17,1，27.3 / 24V669，固件从 Apple 的 IPSW 下载）。系统是 tvOS，主程序 BreadBoard，1088×1088 触摸屏；用 Apple TV 的 Metal bundle 和辅助程序。usermanagerd 首次启动要建一个以用户 UUID 命名的 User 卷（注册表和卷来自 tiann/iDroid#4356）。Home 是从底边上滑；有 App 在前时 BreadBoard 不接受打开另一个，所以 agent 的 `open` 先上滑离开。有声音（音频插件改 tvOS 平台标记）。17 个 App 都打开用过。音频插件在 Apple TV 和 Vision Pro 上能加载但没听到声音，没有启用，待查。
   - **0.10.39**（2026-12-22）：Apple TV 和 HomeView 能播流媒体（TV app 的预告片）。27.3 的 Network.framework 在 `SO_TRAFFIC_CLASS` 被拒绝时放弃连接，ikernel 以前不认这个选项；按真 XNU 的回答补上它和另外四个策略选项、`IP_DONTFRAG`，加进 ABI 测试 `sockopt`。CI 的 `guest-build` 一直等不到 macOS 机器（换 `macos-26` 也一样），在本机的真固件上跑了全部 55 项 guest 测试和 45 项 ABI 测试，全过。
     没解决的，和排除了什么：tvOS / HomeView 的媒体声音走系统自己的 AirPlay 输出（`vmus` 端口，要 TimeSync 时钟），报 -15486；visionOS Safari 的暗色矩形是一层颜色对、透明度当成 1 来合成，约四分之一的加载出现，与 `CA_DISABLE_*` 开关、双平面表面的首次填充、每个贴图各建一个 IOSurface 都无关。
   - **0.10.40**（2026-12-22）：磁盘：每次启动 `fstrim`，把删掉的文件占的块还给 Mac。实测 iPhone 14 40.4 → 26.0 GB，Duo 40.6 → 28.4，HomeView 23.7 → 16.2，Apple TV 约 20 → 14.4。
     本地固件：New Device 可以选 Mac 上的固件文件（各机型的 IPSW，Apple TV 的 OTA）。App 用 APFS 克隆一份、补齐到整扇区，作为只读磁盘 `/dev/vdc` 给虚拟机，fwprep 直接从中读（`-local-size` 是文件原来的大小），装完就删。实测 tvOS 和 HomeView 从本地文件装好并启动。
     解包：OTA 的块解码限制同时持有的块数，出错时先停下预读再关文件（参考 tiann/iDroid#4391）。同一 PR 的 Go 版 LZRaven 不需要：Carryseed 要求 macOS 27，系统自带解码器。
     iPhone 和 iPad 补装 App cryptex（9 MB），“设置”里的 Safari 页不再空白；已有设备下次联网启动时自动补（同样来自那个 PR）。
     HomeView 视频验证：流媒体能取到、能解码第一帧，但时间不走，原因与没有声音相同，0.10.41 解决。
   - **0.10.41**（2026-12-22）：Apple TV 和 HomeView 有媒体声音了，HomeView 的 Safari 视频不再停在第一帧。根因是缺 TimeSync 的内核服务：播放从它的时钟取起始时间，没有就得到 NaN（-15486）。ikernel 补上 `IOTimeSyncClockManager`、换算时钟、gPTP manager 和系统域、`IOTimeSyncDaemonService`（只在 tvOS 上发布）；方法编号和回答是用 TimeSync.framework 问这台 Mac 自己的服务得到的。`clocksyncd` 要等到 gPTP manager 才受理请求，没有它 mediaplaybackd 会超时自杀。Apple TV 的声音设备改报 HDMI，它的路由不认扬声器。
   - **0.10.50**（2026-12-22，用户定：跳过 0.10.42–0.10.49）：只修问题。
     映射文件：0.10.15 起，文件末尾所在 16K 页里、末尾之后的 4K 页在映射时就铺了零页，文件再变长读到的仍是零。CoreSpotlight 的索引正是边写边映射，`searchd` 首次建索引时反复崩溃。改为读到时才补零，文件长到那里就换回文件内容（`kernel/mapeof.cpp`，ABI 测试 `mmapgrow`）。
     Vision Pro 的 Safari 深色矩形：WebKit 建 `b3a8` 表面时不给每像素字节数，IOSurface 报 1，bundle 算出的行宽只有四分之一，写回内存的颜色缺了四分之三；XR10 的原始零是 -0.75，叠上去就是暗块（补丁 0069）。修复前约四成，修复后 24 次 0 次。
     CI：GitHub 的 `xcode-27` 机器常常排不到，机器上的 27.0.1 也答不了 `originator`。`scripts/guest-kept.sh publish` 在本机编译、在本机 XNU 上验证，放到预发布 `ci-guest`，工作流先用它；`tests/abi/since.txt` 让旧系统跳过答不了的测试。改了 tests/guest、tests/abi 或 guest/installer 的头文件后要跑一次 publish。
     iPhone 14 偶发启动卡住：专门测的 72 次启动没有复现，按用户意见关闭。
   - **0.10.51**（2026-12-22）：合入 ryannair05 的 7 个 PR（#25–#31），合入后的小修另行提交。
     内容：`lseek` 的 SEEK_HOLE/SEEK_DATA 编号；libkrun 补丁 0005、0006（不给没要数据报的客户系统发数据报，连接被拒就复位，发送缓冲 256 KiB）；`getpid`、`getppid`、身份、`task_self` 等在 svc trampoline 里直接回答；定时器 knote 的修改按 XNU 重新起算，定时线程没事就睡；代码签名解析的边界检查（`kernel/codesign_parse.h`）；fork 前先拿住签名缓存、IOSurface 映射、VM 分配器三把锁，信号处理保留 errno；显示链路发包不等 App。
     我们补的：gpu-host 回程的发送缓冲也改 256 KiB；去掉只对会休眠的宿主（Android）有用的 1 秒上限；`build-libkrun.sh` 重建分支前把旧分支留作 `idroid-before`。
     实测（M6，对 0.10.50）：10 万次 `getppid` 1.52 → 0.32 ms；1 MiB 消息往返 401 → 52 µs；其余 rtbench 各项基本不变。
   - **0.10.52**（2026-12-22）：设备用久了小组件变黑。进程退出（包括被内存清理杀掉）时，它持有的 IOSurface 没人归还，1 GiB 的 surface RAM 逐渐占满，之后的画面落到单独的文件、走复制的退路，小组件就是黑的，重启才恢复。现在每个 surface 按进程记引用，父进程回收子进程时替它归还（`iosurface::process_gone`）。内存紧张时轮流开地图和 Safari，以前 4 到 7 轮变黑，现在四十多轮正常。
   - **0.11.0**（2026-12-22，做法改了：2026-12-19 定的 B“App 里不接模型”作废，用户定改为 App 内助手，走用户自己的 ChatGPT 账号）：设备窗口旁的助手，说话或打字。
     分工：GPT-Live 听和说（Codex app-server 的 `thread/realtime`，v3，WebRTC），GPT-6.1 Terra 看屏幕和操作（一次回答多行动作，写完一行做一行，`tap "文字"` 在画面流里等文字出现）。官方 Skydive 的模型没有公开接口，不接它的内部接口。
     0.11.1（build 123）：登录不再单独做，助手的 CODEX_HOME 里放一个指向 ~/.codex/auth.json 的链接（刷新写回原文件，退出只删链接，两个版本的 Codex 都试过）；只共用登录，插件和 MCP 仍然隔离；API key 登录不用。
     0.11.2（build 124）：设备窗口变宽（Duo 展开、设备横过来）盖住助手面板时，面板重新挪到窗口旁边。
     0.11.3（build 125）：下载固件时读取文件目录的小请求被网络中途切断，也会接着读，不再让设置整个失败。
     0.11.4（build 126）：助手出故障时说清楚怎么了、怎么办：连不上 OpenAI（25 秒后放弃，给“Try Again”）、额度用完、登录失效、Codex 太旧或中途退出、麦克风没授权、语音连不上。套餐额度用完、OpenAI 改扣账号点数时，先问用户，同意之前不发任何请求。`tests/assistant/` 用假的 Codex、假的语音对端和 `say` 生成的声音把这些故障跑一遍，不用模型和账号。
     0.11.5（build 127）：助手的操作记录，默认关（Settings > Agents）。每个任务一个文件夹：`record.html`（每步、动手前的画面、点在哪里，图都在页面里，可以直接发给别人）和 `record.json`；只存本机，留最近 50 个，可以全部删除；不让 agent 看的 App 没有画面。`carryseed records` 列出。
     0.11.6（build 128）：助手的“手”更可靠，用脚本化的动作查出来的（`tests/assistant/hands.py`，不用模型）：拼音键盘会吃掉英文里的空格，改为粘贴；`open` 之后等 App 真的到前台；iPad 和展开的 Duo 左右两栏分开滚动查找；名称差一两个字也能找到；识别文字把 iPhone 读成 ¡Phone；内存不够时 agent 启动设备直接得到原因，不再弹窗把所有 agent 卡住。真模型的成功率这一版没有重测（额度用完）。
     0.11.7（build 129）：用真模型和模拟的声音完整测过一遍后的修正。iPhone 18 Pro、iPad Air、展开的 Duo 上 27 种任务都做成过；语音中英文下任务、中途喊停、中途改口都对。修了：计时器的滚轮不收打字（以前会按错的时长开始）；设置里两个相近页面的说明；悬浮搜索框盖住的行先滚开再点；页面上有计时在走时也能认出滚到底；识别出的西里尔字母按形近的拉丁字母比对；agent 的操作锁改成每台设备一把，一台在等用户回答时不再卡住别的。Apple Watch 能用 `open` 打开 App（安装器为 watchOS 重新标记），但助手仍不开放：三个任务里约有一个做不成，闹钟 App 等睡眠服务等不到，被系统结束。
     安全：Codex 用 Carryseed 自己的 CODEX_HOME。实测用户自己的 Codex 里的 MCP 服务器（node_repl、rea）能读文件、跑命令，逐个关不可靠；启动前查 MCP 列表为空，模型一用工具就中断。
     实测（iPhone 14，M6，普通档）：8 个简单任务中位 7.3 秒，14 个较难的 15.2 秒，44 遍都做成（一遍判定误报）；中途改口、喊停、朗读结果用合成语音测过。
   - 同版 Apple TV：`open`、粘贴和开发命令能用了（idroid-installd、idroid-dns 的 tvOS 版），Home 回主屏幕（TV 按钮设置默认 Home Screen），遥控器加 App Switcher、Control Center（`key count=2` / `duration=1`），13 个 App 都点过。
2. **0.11 Skydive**：已做（App 内助手，见 0.11.0 起各版）。
3. 穿插：上面已知问题里的小修照旧攒几项发一版；有新 issue 先处理。
4. **1.0**：KNOWN-ISSUES 里能修的修完。
5. **0.11 Skydive**（本文件里更早写的"0.10 Skydive""0.10 内置助手"指的都是它）：已做，见 0.11.0 起各版。
6. **1.0**：打磨。不提前。

挂着的小事：carryseed.com 路线图里 0.9 的文字过时（还写着 "on an iPhone Duo first"，没列 0.9.5 之后）；Tumble 还没在真实越狱设备上跑过，等社区反馈。

**接下来的顺序（2026-12-18 晚，0.8.14 之后，结合当天推特上的反馈）**（已过时：以上面 2026-12-19 的已知问题总表和顺序为准；issue #6 已关，PR #8 以 #11 合入，Skydive 是 0.11 并走 B）

1. 这两天，收尾和回应：
   - [ ] 等 M5 的反馈（0.8.14，报告人 caschy 的 M5 Max）。能启动就结束；报非法指令就按设备日志接着修，优先级最高。
   - [x] 0.8.15（见上面的条目）。原计划：应用里的芯片提示写明需要 M5 或更新、缺的是 CSSC（现在只说 "Needs a newer Mac"）；测本地通知能不能用（有人问），结果写进用户指南，远程推送不行的话也写清楚（不做 Apple Account 登录）。
   - [x] 网站加一段"和 Xcode 模拟器有什么不同"（2026-12-18，首页对比表下）：当天七条回复里两条在问"有 Xcode 为什么要用这个"。只改站点，不发版。
2. 0.9 tweak 开发平台（2026-12-18 晚用户定：和 Skydive 对调，先做这个）。用户已在推特上对外说了要做。有人问能不能当 Xcode 的运行目标：和这一版同一条通路（从 Mac 一条命令装进设备并看到日志），到时一起评估；Xcode 那套设备协议工作量大，不承诺。
3. 0.10 Skydive（内置助手）。动手前要用户定：用哪家模型或让用户自己选、key 存哪、语音是按住说话还是说出几个词自动开始。
4. 穿插着修已知问题，修一项发一版，顺序见下。半开姿态的布局要先找到一个真有半开布局的应用来验证（有人问）。

不做或靠后：数据盘快照不急。

**当前待办（2026-12-18 整理，0.8.9 之后）**（已过时，同上；下面还开着的已知问题仍然有效）

等别人回应：

- [ ] issue #6（M1 黑屏）：已回复，等 M1 用户确认 0.8.9 后关闭；仍黑屏就按日志里 `contexts' GPU addresses from …` 一行继续查。
- [ ] PR #9（Ryan Nair，性能，现 84 个文件）：2026-12-18 已回复（对着 4ff82a9 重新核对过；冲突已由作者合并 main 解决），等作者拆分。结论是请作者拆分：与主线冲突（`docker/entrypoint.sh`、`kernel/gpu.h`、`kernel/iokit.cpp`），补丁编号与 0044 相撞，CI 没跑；共享内存通道里 gpu-host 的 `claim_one` 用来宾可写的 32 位掩码取槽位而只有 31 个槽（第 31 位越界），`execute_shm_slot` 校验后仍按引用读共享内存；对所有机型去掉五个 CA/RenderBox 规避开关而证据只有一台 M4 Pro；多禁用 23 个守护进程；基准工具不在 PR 里。约一半没读（reims、libkrun 补丁正文和几个内核大文件），没构建。
- [ ] PR #8（PoomSmart，Mac 到 iOS 剪贴板）：2026-12-18 已回复，等作者；其中 `tests/host` 两个文件的桩修复 main 需要（main 的 Test 工作流 build 一步从 0.8.1x 起一直因缺 `vt::`、`gpu::present_surface` 符号链接失败）。结论是暂不合：与主线冲突，要把助手应用切到前台、用户自己切回去粘贴；主线已有经 `idroid-installd` 的后台粘贴（`/api/paste`），给它加一个粘贴按钮更简单；这个 PR 真正新增的是图片。

已知问题，修一项发一版（建议顺序）：

- [x]（0.16.0）Wi-Fi 显示已连接（上游 `kernel/wifi.cpp` 可参考）。2026-12-18 评估过，没有做：上游是三个提交约 3700 行（给 wifid 模拟 Apple80211 驱动的 ioctl 和内核事件、IOKit 注册表、launchd 里放开 wifid、fwprep 写 SystemConfiguration），直接套到主线有 5 个文件冲突；Mac 上还要另造一个 Wi-Fi 状态来源，并在六个机型上各验证一遍启动（放开一个新守护进程，x1 这一代的 wifid 上游没验证过）。收益只是设置里显示已连接和个别查 Wi-Fi 服务的应用，按"迁移必须真正有用"的原则先不迁，等有用户明确需要再做。
- [ ] Duo 内屏相机预览（`&8f0`；映射到 420f 的做法会让前置和录像变绿，已撤回），相机界面文字在内屏上是侧着的。
- [x] 退出后几秒内重开，设备不会自动启动（上一个虚拟机还没退完）：0.8.15，启动最多等 30 秒。
- [ ] 地图的卫星图；定位权限弹窗里的小地图。
- [x] （2026-12-24 重启 20 多次未再出现）Duo 启动时 backboardd 的 ikernel 偶发 host fault（约 14 次启动见到 2 次，`pc` 在 malloc 的 tcache 里，调用链是 `iokit::load` → `add_haptics` 的 `push_back`：堆在此之前已损坏；launchd 会重新拉起 backboardd，用户看不出来）。
- [x] （2026-12-24 重启 12 次未再出现）iPad 启动时 `cameracaptured` `abort()` 一次（CoreAnimation 查不到显示，backboardd 还没起来），launchd 重新拉起后正常。
- [ ] iPad mini 首次启动后的那一轮里，切到前置后预览黑过一次，没复现；再遇到时带 `REIMS_VGPU_LOG=warn` 抓日志。
- [ ] 浏览器面板里 Duo 的内屏是侧着的。

0.8.x 收尾的结论（2026-12-18，0.8.15 之后）：计划里的收尾项都做完了（M5 支持 0.8.14、剪贴板、芯片提示、重开自启、本地通知、网站对比、CI 的 build 和 local）。上面还开着的已知问题都不是小修：Duo 内屏相机和地图卫星图是渲染通路的深层问题，backboardd 的 host fault 是偶发的堆损坏，Wi-Fi 是一次大迁移。它们不再挡 0.9，遇到用户报告再排。CI 的 guest 一步（上限 90 分钟）从没见它跑完，没查。

没测到的：

- [x] Duo 铰链滑杆的手动拖动：用户 2026-12-18 的录像里拖动正常。
- [ ] M2 到 M5 的 GPU 地址范围没人测过，靠启动时探测兜底；0.8.9 没在 M1 上跑过。
- [ ] 半开姿态下没见到应用有专门布局，找到支持的应用再补测。

可以考虑提前：

- 不做：自动安装更新（用户定，2026-12-23）。有新版会提示，安装用 `brew upgrade` 或手动替换。

0.11 之后（2026-12-23 用户同意的顺序；原来的"0.11 Skydive（B）"已作废，其中的操作记录和加任务两项已在 0.11.5、0.11.6 做了）：

- [x] 0.11 余项：0.11.7 用真模型跑了完整基准并修了失败项（2026-12-23，用户同意花 credits）；Apple Watch 上先不开助手。
- [ ] 0.11 余项：真麦克风和真实登录由用户试；手表的闹钟（sleepd 不回答）和计时器。
- [ ] 上游的几个内核修正按需挑：系统调用遇到坏指针返回 EFAULT、fdatasync/msync、拒绝运行仍加密的程序。
- [x] 0.12.0：设备快照，做成一棵树（2026-12-23，用户定）。运行中存一次约 1 秒（FIFREEZE 冻住 /data，APFS 克隆，再解冻），退回要重启，约 14 秒；退回后再存就是新分支；删中间一个，后面的接到前一个上；自动存的只留最近 5 个，用户自己存的不自动删；可用快照新建设备；搬到别的卷时只复制各快照不同的部分。命令和 MCP 都有 `snapshot`，agent 只能删 agent 存的。
- [x] 0.12.1（build 131，2026-12-23）：消息自带的发送权在收走或销毁时归还（ipc.cpp 的 `hold_dest`、`drop_dest`），no-senders 通知按 XNU 发出；端口死时，任务和主机按编号留着的特殊端口一并作废，不会错减后来同编号的端口。新 ABI 测试 `nosenders`，与 Mac 的 XNU 逐条一致。实测连开约 12600 个程序，logd 的映射稳定在 200 个上下（之前约 4000 个就用完）；iOS、iPadOS、watchOS、tvOS、visionOS、HomeView 都启动并打开过应用。
- [x] 0.12.2（build 132，2026-12-23）：把所有自带应用在九台设备上逐个打开一遍，修掉查到的崩溃。(1) 日记一打开就退出：fwprep 补丁让 UIKit 报广色域屏（日记的图只有 P3 版本）。(2) promotedcontentd 用了 Apple 私有的向量指令（等同 GFNI），虚拟机里没有，isa_compat.cpp 模拟，测试 `applegf`。(3) Vision Pro 连开二十来个应用后 backboardd 可能退出：合成器用读第 2 号附件的着色器画没有这个附件的通道，Metal 拒绝建管线；主机端给一个不写入的替身附件再建一次（补丁 0070）。(4) iPhone Duo 窗口里装不了 IPA：机型表里 `appInstall` 写成了 false（用户反馈）；不能装应用的机型现在会说明。(5) iOS 里复制的文字和图片带到 Mac 剪贴板：Command-C 之后，或离开设备窗口时；idroid-installd 的主线程让给系统通知，否则 UIPasteboard 的计数不更新。
- [ ] Vision Pro 上备忘录退出过一次："Unable to create default system Metal device"（几百次打开里一次，日志没有原因）。再遇到时查。
- [ ] 手表第一次打开播客会退出一次（PodcastsSiriDonation 里的断言），之后正常。没查。
- [ ] 之后：让 AI 写 tweak（说出想改什么，AI 写、装、看效果、再改）；动手前先存快照。
- 不做：Apple 账号登录。上游也没有做成，缺的是硬件认证，伪造它属于绕过保护。

**接下来的版本（2026-12-23 逐台实测能力之后重排；与上面的顺序不同处以这里为准）**

原则：同一种能力默认每台设备都开；要关必须实测过做不到，并在表里写明原因。以前是反过来的，"没试过"被写成了"不支持"（iPhone Duo 装不了 IPA 就是这样）。
实测办法：临时把 `devices.json` 的开关全打开。装 App 在四台上都成了，只是自己做的最小测试 App，没试第三方的。

| 能力 | 实测结果 |
| --- | --- |
| 装 App | Vision Pro（visionOS 版和 iPhone 版都行）、Apple TV、HomeView、Apple Watch 都能装能开，现在被关着 |
| tweak | iPhone 18 Pro：Irisin 能开，ElleKit 和 LockText 装上并生效，现在被关着。iPad Air 也通过了 |
| 开发命令 | Apple Watch：push、pull 可用，日志是空的，exec 没有结论（拿来试的程序不会自己退出） |
| 横屏 | iPhone Duo：窗口会转，iOS 不跟着转，不能只开开关 |
| 没测 | Vision Pro 的相机；手表、Apple TV、HomeView 的剪贴板；18 Pro 和 Duo 的 RootHide |

- [x] 0.12.3（build 133，2026-12-23）能力对齐：手表、Vision Pro、Apple TV、HomeView 能装 App，18 Pro 能用软件包和 tweak，手表有开发命令；给错系统的 App 会说明；新增 `uninstall`；`tests/devices/check.py` 在每种机型上跑同一张清单。RootHide 在 18 Pro 和 Duo 上能装好并进 shell（tweak 没试）。剪贴板：watchOS 和 tvOS 没有这个功能；Vision Pro 的应用拿不到相机画面，不做。
- [x] 0.12.4（build 134，2026-12-24）iPhone Duo 内外屏都能横屏，原始加速度计和陀螺仪有数据了（两个原因：方向变了没有再发一次设备状态；CoreMotion 按 LocationID 找传感器）；手表的播客（缺芯片名）、闹钟和计时器（时钟服务在等和手机的首次同步）能开了。
- [x] 0.12.5（build 135，2026-12-24）稳：程序给系统调用传了坏指针时得到 `EFAULT`，不再被杀掉（`kernel/args.cpp` 一张表管所有 BSD 调用，和 XNU 逐项对过）；`sigwait`、`sendfile` 照 XNU 做；容器数据库被断电清零时先移开，不再卡在启动；每台新建或复制的设备有自己的序列号、UDID、网卡地址（`fwprep registry -unit`，老设备不变）。
- [x] 0.13.0（build 136，2026-12-24）让 AI 写 tweak：用户自己的编程 agent 通过 `carryseed` 命令来做，不需要应用内的模型和额度。新增 `views`（屏幕上的视图、类名和控制器，可按坐标查）、`classes`（类和它的方法）、`tweak new`（项目模板）、`tweak install dir=`（构建并安装）；第一次装某个 tweak 前自动存快照“Before 名字”。skill 重写成从一句话到成品的步骤，并让一个没看过仓库的 agent 只照 skill 写过两个 tweak 来验证。
- [x] 0.13.1（build 137，2026-12-24）修 0.12.5 带来的回归：新建或复制的 iPhone 14 第一次之后再启动就起不来（issue 32）。发版清单加了一项：关机再开机。
- [x] 0.13.2（build 138，2026-12-24）稳：`open` 现在等 iOS 自己的回答，打不开会说原因并再试一次（以前问一次“谁在前台”超时后，30 秒内不再核对）；用 0.11.7 和 0.12.5 建的设备升级后，App、文件、再次启动都正常，写进发版清单；反复重启 30 多次，backboardd 和 cameracaptured 没再崩过。
- [x] 0.14.0（build 139，2026-12-24）App 开发：`carryseed app run` 编译 Xcode 项目（或 `build.sh`），按各 target 的 entitlements 临时签名，安装、打开，报告打印的内容；崩溃帧用这次构建的符号指到源码行。`app new`、`app build`、`log follow=true`。App 的 `print` 不再攒着，`Logger` 也进日志。
- [x] 0.14.1（build 140，2026-12-24）断点调试：自己写的 gdb-remote 服务（`tools/gdbserve`，虚拟机的 Linux 侧，ptrace），Mac 上的 lldb 连进来。`carryseed app debug`（编译、安装、停在第一条指令）、`attach=true`、`script=`；`carryseed debug` 给别的 lldb 用，也能附加系统程序。五种系统都行，没有观察点。
  - 同版修了发布前检查时撞到的两处老问题：两个线程同时要同一个地址（`VM_FLAGS_FIXED`，或 `mmap` 的提示地址）会都拿到，一个释放后另一个的内存就没了（手表首启时 ClockFace 崩溃；malloc 原地扩块就这样要，任何程序都可能碰到，以前那些查不出原因的偶发堆损坏多半是它）。现在查和占是一步（`vm::claim`），ABI 测试 `vmclaim`：旧内核次次崩，XNU 和新内核次次过。安装接口答完就关连接却不说，紧接着的下一次安装会报"does not answer"。
- [x] 0.15.0（build 141，2026-12-24）Mac 和 iOS 互传文件（2026-12-24 提到 Wi-Fi 前面：天天用得上，风险小）。拖到设备窗口：图片、视频进“照片”（installd 用 PhotoKit），其余进“文件”（On My iPhone），`.ipa` 照旧安装；Device > Files… 一个窗口列出“文件”、“照片”和每个已装 App 的 Documents，可拖出、保存、删除；`carryseed files`。虚拟机一侧是 `docker/devicefiles.py`，不跟随符号链接，不覆盖同名文件。
  - 做的时候发现“文件”App 不刷新：内核从没给过 `fseventsd` 事件。`kernel/fsevents.cpp` 用 Linux 的 fanotify 看整个文件系统（写文件的调用不变慢，待机 CPU 不变）；`getattrlist` 补 `ATTR_CMNEXT_*`，不然每个监视者都收到整个卷的事件（`tests/abi/cmnext.c`）。
- [x] 0.16.0（build 142，2026-12-24）Wi-Fi 显示已连接：一个网络"Carryseed"，就是 Mac 的网。设置、控制中心、飞行模式能关能开，关了 iOS 立刻离线，重启后保持。从上游 iDroid 的 `kernel/wifi.cpp` 移植并改成只有一个网络；待机 CPU 和启动时间不变。
  - 清单加了"wifi"一项，八个机型都过。加这一项时发现 Apple Watch 从来没有网络（没有 watchOS 版的 `idroid-dns`，域名都解析不了），补上了。
  - en0 的地址改用设备树里这台设备自己的（0.12.5 起每台不同，接口以前一直是同一个）。
  - 小问题以后用 0.16.x 修。
- [x] 0.16.1（build 143，2026-12-24）收 0.16.0 留下的小问题：
  - 控制中心的 Wi-Fi 按钮关掉后再按不会重新连上：现在 wifid 自己会连。扫描结果要带"看到它的时刻"（0x8d0，纳秒），否则 wifid 当作过期；网络改成 OWE（不要密码），fwprep 把它放进 wifid 的已知网络一次。"忽略此网络"和"自动加入"因此都是真的。代价：设置里写"Unsecured Network"。同时声明 SAE 试过，wifid 就不自动加入。
  - 切换飞行模式时 bluetoothd 会中止一次：它以为蓝牙平时是开的，去启动不存在的芯片。保存值改成"关"。
  - 每启动一个设备在 `/tmp` 留下的套接字文件夹：应用启动时清掉没人用的。
  - 检查表加一项：像控制中心那样离开网络，再自己连回来。
- [x] 0.16.2（build 144，2026-12-24）0.16.1 检查时一台 iPad mini 显示已连接却上不了网，查到并重现了：
  - 内核问域名只发一次包，没回就当成"这个名字没有地址"，mDNSResponder 把它记住将近一分钟。现在每个服务器问三次；都没回就不回答，iOS 自己会再问。
  - IPConfiguration 把 en0 的地址换成 169.254 时，idroid-dns 只看配置在不在，不看内容，所以一直不修。现在比较内容，两秒内改回。
- [x] 0.16.3（build 145，2026-12-25）两处按 XNU 补全的内核行为，看 tiann/iauth 时发现，参考上游 iDroid#4766、#4767：
  - 系统的网络路径带上 DNS（NECP 的 DNSAgent）：以前 `NWPath.supportsDNS` 一直是假，有的程序当成没网。
  - Mach 消息带上 voucher（`MACH_RCV_VOUCHER`），`kpersona_find` 按条件查找。细节以真 XNU 的 ABI 记录为准，和上游有三处不同。
  - Mac 的网络断一下，iOS 不再半分钟到一分钟查不到域名：macOS 的 `getaddrinfo` 断网时也说“没有这个域名”，
    gvproxy 照传。现在再用 SOA 问一次真正的 DNS 服务器，确认了才算没有，没人回应就让 iOS 重问（5 秒的故障，7 秒恢复；原来 30–50 秒）。
  - iauth 本身不接入：它伪造设备身份、跳过硬件认证，属于绕过保护。
- [x] 0.16.5（build 146，2026-12-25，跳过 0.16.4）合入 PR #33（Hieu Tran）：iPhone 和 iPad 的窗口平时只剩屏幕，
  控件靠近顶部才展开，圆角按机型，启动有过渡动画。在它上面我们改了：横屏保存的窗口再打开形状和比例都对
  （`setFrameAutosaveName` 会把旧尺寸读回来）；「⋯」菜单在窗口未激活时也可用；标题栏有设备名、截图和安装；
  鼠标进窗口时有小横条提示，开机时控件一直在；View > Always Show Device Controls（⌥⌘T）可固定；全屏两侧不透明。
  没测的：真实鼠标悬停（只用测试钩子调过）、旁白、减弱动态效果。
- [x] 0.16.6（build 147，2026-12-25）修已知的小问题：
  - iPhone 和 iPad 窗口的控件：旋转或缩放后不再停在屏幕上不走；固定显示的控件进全屏时收起，出来时恢复，小横条不留在全屏里。
  - Irisin 装完应用不再误报「无法加到主屏幕」（rootless）。原因在 ikernel：它没有 `F_SETNOSIGPIPE`，Irisin 就以为
    安装服务不在。现在按 XNU 做全（`F_GETNOSIGPIPE`、`SO_NOSIGPIPE`，ABI 测试 `nosigpipe`）。首次安装的 Irisin 换成 5.2.1。
    RootHide 上的误报在 icli 里，已提 owngoal-dev/icli#35。
  - 量过：横屏时重力和加速度本来就跟着转（0.6 起），已知问题里那句是错的，删掉。
- [x] 0.16.7（build 148）：可选 Apple Account 包的兼容支持、Irisin 5.2.2、CLI 和安装服务检查。
  RootHide 的 iPhone Duo 上人工登录成功，App Store 的 Today 和 Search 加载成功；系统 App Store
  迁移到 Data 卷后，前台进程也要加载兼容库。下载和交易未测；其他机型及 rootless 的真实登录未测。
- [x] 0.16.8（build 149）：Mac 端 App Store 窗口默认使用账号所属商店区域，可选其他区域搜索，跨区下载会禁用并说明原因；
  登录状态不直接展示邮箱，安装过程显示账号、下载、IPA 准备和设备安装阶段。搭配 IPATOOL-RS 0.7.0，
  iPhone Duo 上的免费应用下载、明文验证和安装已实测。系统 App Store 的设备内下载仍待验证。
- [x] 0.17.0（build 150）：将 0.16.8 的 Mac 端 App Store 安装流程作为次版本发布，功能与 0.16.8 相同。
- [x] 0.17.1（build 151）：商店可粘贴链接、识别已安装版本、直接打开、更新或重装；显示下载速度和预计时间，失败可分阶段重试，设备安装提示自动收起。
  本机 iPhone 14、iPad mini、Duo 均验证了 iVim 2.55 安装、打开、关机重启后再打开。Duo 验证重装后 Documents 文件逐字节一致。
  跨版本更新和故障分支由 tests/store/StoreTests.swift 的替身覆盖；仍需真实新旧版本升级验证。
- [x] 0.17.2（build 152）：商店详情显示按机型、系统、包环境与版本匹配的兼容性结果。carryseed apps 返回已装应用的版本和构建号。
  iVim 在三款设备上完成编辑、保存和重启读回，Goodnotes 和 TradingView 在 Duo 上验证到登录页。
- [ ] 1.0 稳定版：不加新功能；连续两周没有新的严重问题再发。

**风险和怎么先排除**

- 文字输入做不出整段输入：退路是逐键输入（已有），慢但能用；中文要先确认。动手的第一周先做这项探查。
- 文字识别对中文、小字、低对比度不够准：验收任务里加一组中文界面；不够就把原图交给模型自己看，文字清单只作辅助。
- 模型给的坐标不准：先用文字定位，其次才是模型坐标；再不够，评估本地的手机界面定位模型（先查权重的许可）。
- 首次识别要加载半分钟：App 启动后在后台预热。
- 安全靠服务端，不靠模型自觉：0.8 的确认和黑名单在 0.7 的 MCP 默认开放动手工具之前就要到位，所以 0.7 的动手工具默认关。

**不做**：操作 Mac 本身；Skydive 的非公开接口；无障碍树（只有上面的路确实不够时再议）；为了通过 App 的检测而伪装。

**参考过的项目和许可**：Stardive、MiniSkydive（Apache-2.0，可借鉴代码）；Manina（BSL 1.1）、Poki（AGPL）、AXe（GPL-3.0-only）、mobilecli（FSL）只看做法不拿代码。"依据哪一帧"的规则出自 Manina 的文档。都只读了文档，没有运行，数字是它们自己说的。

#### 0.17.x 应用生态与后续路线

Carryseed 的 Mac 界面保持英文，不计划提供其他语言版本。

0.17.2 已完成本机五组复测，详见 [应用兼容性记录](compatibility/README.md)。后续版本号表示优先顺序，不承诺发布日期。遇到数据丢失、无法启动、账号信息泄露或已验证流程回退，先发补丁。

| 版本 | 用户能感受到的变化 | 发版前如何验证 |
| --- | --- | --- |
| 0.17.2 | 在现有商店详情中展示真实兼容性记录。 | 3 款免费应用、至少 5 组配置，区分安装、启动、核心任务、重启。 |
| 0.17.3 | Installed 已安装应用列表，支持过滤、查看版本、打开和定位文档。 | 不登录、未装商店工具、离线时也能管理；三款设备验证重启和快照恢复。 |
| 0.17.4 | 网站 /apps 和 Mac 使用同一批已审数据。 | 至少 10 款、16 组配置；旧版本、其他机型、未测状态不混用。 |
| 0.17.5 | 用户主动预览并提交兼容性报告。 | 脱敏、去重、复核，未验证报告不能改变官方结论。 |
| 0.17.6 | 保护已有数据，加强更新前的来源与版本检查。 | 自有应用 A/B 实测保留数据及失败恢复，商店真实跨版本另测。 |
| 后续次版本候选 | 独立更新中心、tvOS 遥控（#40）分别评估。 | tvOS 联网回归独立处理，真机配对、操作和断线重连通过后再发布遥控。 |

详见 [0.17.x 应用生态提案](docs/app-ecosystem-plan.md)。紧急修复优先，计划编号顺延。

并行维护：每周评估 iDroid 的通用修复，记录上游提交、依赖、适用平台和回归用例。先选一个网络或文件系统修复试跑，按需移植。商店安装继续使用 Mac 端 IPATOOL-RS，设备内 Apple 账号登录独立验证。

#### 1.0 稳定版

- [x] 数据盘快照与恢复：0.12.0 做了。
- [ ] KNOWN-ISSUES 里能修的修完；首次启动与整体性能打磨。

#### 以后，不阻塞版本

- GitHub 组织、商标检索（0.1.0 的余项）。

#### 不做

- 天气预报（FairPlay 签名）、直接运行仍加密的 IPA、专门对付 App 越狱检测的功能。可选的 Apple 账号支持和 Mac 端商店安装范围见 0.16.7 至 0.17.0 的记录。

### RootHide 方式（0.5 已做）

原定 0.4（2026-12-14），12-15 改为 rootless 先做，0.5 做完（见上）。下面是当时的设想：RootHide 的 jbroot 随机命名、只对开启插件的进程可见（ikernel 的路径解析可以直接做到），插件按 App 开启，没开启的 App 看到原厂系统。arm64e 插件能加载，0.4 已经证明（见 0.5）。

- [x] 验证原理（2026-12-13）：`ikernel` 已替 AMFI 回答 dyld"全部允许"，`--only Calculator --guest-env DYLD_INSERT_LIBRARIES=...` 把一个临时签名的测试库注入了系统计算器，构造函数成功执行。
- 许可证（2026-12-14 查）：libroothide、Bootstrap、Dopamine-roothide 是 MIT，RootHide 的 ellekit 是 BSD 风格，都与 GPL-3.0 兼容；二进制不进仓库。

### 贯穿各版本

- **GPU（M5）**：地图、相机预览、游戏、部分墙纸和动画最终都卡在没有 Metal 上。与 0.0.2 并行调研，它决定 0.0.2 和 0.0.4 有多少项能真正解决。0.2.x 已经做到：Metal 和 OpenGL ES 跑在 Mac 的 GPU 上（见上）。
- **上游**：独立发展，短期不提 PR（0.2 节）。上游修了与本项目相关的问题时按需挑着合并。
- **命名**：项目名定为 Carryseed（2026-12-13 由 Pipsill 改名，0.1.0 仍叫 Pipsill），对外以"based on iDroid"说明来源。上游 `TRADEMARKS.md` 不允许改动过的版本使用 iDroid 的名字或相近的名字，因此不叫 iDroidMac。

### 平台

只做 Mac（2026-12-16 定）。原定 Mac 之后再做 ARM Windows 与 ARM Linux（2026-12-13），现在都不做；x86 电脑要 CPU 模拟，也不在范围内。

## 9. 多设备设计：iPhone Duo、iPad、Apple Watch，多台同时运行（2026-12-16，草案，未开发）

### 9.1 调研结论

上游 iDroid（origin/main，2026-12-16）的情况：

| 设备 | 固件 | 上游现状 | 移植到 Mac 的难度 |
| --- | --- | --- | --- |
| iPad mini 6（iPad14,1，J310AP） | iPadOS 27.2.1 / 24B156，与 iPhone 同一构建；IPSW 11.1 GB，需约 50 GB | 完整：fwprep 的 `padFills`/`padAdded`、背光服务（没有它 SpringBoard 约 100 s 被看门狗杀掉）、1488×2266@326、双指缩放 | 低：内核与 fwprep 基本现成，主要是 Mac 窗口 |
| Apple Watch Series 9 41 mm（Watch7,1，N207sAP） | watchOS 27.2 / 24S118；IPSW 5.6 GB，没有 OS cryptex，需约 24 GB | 完整：`isWatch` 的 launchd 规则、跳过配对（ForceNoBuddy）、数码表冠（panel 链路 `IDCR` → IOHID 滚动）、watchOS 重链的 Metal bundle、表壳与表带 | 中：表冠和 watchOS 的 Metal bundle 要接到 Mac 的 GPU 路线上 |
| iPhone Duo（iPhone19,4，V68AP） | iOS 27.2.1 / **24B91034**（不是 24B156，共享缓存不同）；IPSW 13.4 GB | **上游没有**，从零开始 | 高：两块屏（内屏、外屏）、铰链和姿态（合上、半开、打开）、新的共享缓存补丁，还要确认这颗芯片的指令能在 Mac 的 M 系列上原生跑（`fw/isa_census.py`） |
| Mac（MacBookAir10,1） | macOS 27.2.1 / 26B131；IPSW 25.6 GB，需约 65 GB | 实验性：`macos.go` 2373 行，Aqua 桌面、鼠标、HiDPI | 中到高，但价值低：Mac 上跑 macOS 用系统自带的虚拟化更好。**建议不做** |

上游一次只能运行一个设备（`Kernel.switchTo()` 先杀掉旧设备）。限制在 Android App 的单例上，内核这一侧已经隔离好了：每个设备有自己的目录、root 和 socket，共享内存 arena 是每个 ikernel 进程树自己的 memfd，不会互相冲突。

Mac 版这一侧：

- 一台设备就是一个 VM（krun-vm + gpu-host + gvproxy，各自是独立进程），本来就互相隔离。
- 端口桥已经是 127.0.0.1 上的随机端口，VM 的 socket 也在每次启动的临时目录里。
- rootfs.img 只读挂载，多台可以共用。
- `vm.lock` 锁的是数据目录：换一个目录就能再起一台（测试用的 `CARRYSEED_DATA_DIR` 已经这样同时跑过）。
- 还要改成每台各一份的单例和全局状态：
  - `GuestVM.shared`、`HostDisplaySocket.shared`；
  - 日志路径；
  - UserDefaults 里的设置（内存、CPU、插件包、相机、位置）；
  - `vm/init` 写死的 `IDROID_DEVICE=iPhone14,7`；
  - 菜单动作默认指向唯一的窗口。
- **配对做不到**：iPhone 和 Watch 之间没有配对通道（IDS/terminus 需要虚拟的蓝牙或 Wi-Fi 链路），两边都按"没有配对"启动。Watch 单独可用，但不能和 iPhone 同步。

资源（这台 Mac 32 GB）：

- 每台的内存是 VM 内存加上 GPU 的 2 GB。iPhone 约 6 GB 加 2 GB，iPad 约 8 GB 加 2 GB，Watch 约 3 GB 加 2 GB。
- iPhone、iPad 和 Watch 同时开约需 23 GB，32 GB 的 Mac 能撑住，16 GB 的只能同时开一台。
- 磁盘按需增长，固件下载一次只装在它自己的那台设备里。

### 9.2 架构

- **设备目录**：`~/Library/Application Support/Carryseed/Devices/<UUID>/`，里面有 `data.img`、`device.plist`（名字、型号、固件、内存、CPU、插件包、相机、位置等设置）、GPU 缓存、`vm.lock` 和日志。
  - 老用户的 `data.img` 第一次启动时就地改名搬进去（同一个卷，瞬间完成），成为第一台"iPhone"。
- **一个 App 进程，多个 VM**：
  - `GuestVM` 去掉单例，按设备建实例；每台的子进程、端口桥、显示 socket 和日志都归自己。
  - 型号通过内核参数或 krun-vm 的环境变量传进 `vm/init`，再交给 `docker/entrypoint.sh` 的 `IDROID_DEVICE`。
- **固件**：
  - 每种型号第一次创建时，在那台设备的数据盘里下载。
  - 同型号再建一台，用"复制设备"：对停着的设备做 APFS 克隆（`cp -c`，几秒，几乎不占空间），不用再下载。
  - 复制时换一个序列号和 UDID（ikernel 的序列号已经可以配置）。
- **fwprep 与 ikernel**：从上游按功能挑出来移植，各自带出处，像这次的 f2adafd：
  - iPad：`b9aee5a`、`c53c65e`、`092e93f`、`b745758` 等；
  - Watch：`73a2caa`、`4d6d72d`、`d61fbb8` 等。
  - 固件表加入 iPhone19,4、iPad14,1、Watch7,1。
- **iPhone Duo（自己做）**：
  1. 从它的设备树读出两块屏和铰链的节点（只读，不进仓库）；
  2. ikernel 提供两块帧缓冲和铰链的 HID 服务（角度、姿态），按设备树和 backboardd 的实际行为来做；
  3. 为 24B91034 的共享缓存移植 `codePatches`；
  4. 先用 `fw/isa_census.py` 确认指令集。
  - 先做到在一个姿态下进主屏，再做切换。

### 9.3 界面

- **设备窗口**（Window > Devices，⇧⌘2；第一次没有设备时自动出现），左边是列表，右边是详情：
  - 每行有型号图标、名字（可改）、系统版本、状态（停止、启动中、运行中）、占用磁盘；
  - 按钮有打开、停止、复制、删除（删除前确认，说明不可恢复）、在 Finder 中显示；
  - 详情里放这台的设置：内存、CPU、插件包、相机、位置。现在 Settings 里按设备区分的项搬到这里，Settings 只留全局项（更新、日后的 MCP）。
- **添加设备**（+）：选型号 iPhone 13 mini、iPhone Duo、iPad mini、Apple Watch，然后填名字。
  - 每种型号显示下载大小、需要的磁盘和建议内存。
  - 内存不够同时运行时，提前说明。
- **每台运行中的设备一个窗口**，标题是设备名字，菜单作用于当前窗口：
  - iPhone：和现在一样；
  - iPad：更大的默认窗口，可横竖转；
  - Apple Watch：小窗口，带表壳；触控板或滚轮转表冠，点表冠是按下，按键对应侧边按钮；
  - iPhone Duo：Device > Fold，可以选合上（外屏）、半开、打开（内屏）；窗口按姿态切换画面，默认快捷键 ⌥⌘F。
- **Dock 菜单和 Window 菜单**列出所有设备，可以直接打开或切换。
- **启动前检查**：正在运行的设备加上这一台的内存，如果超过本机内存减 6 GB，提示先停掉一台。不硬拦。
- 日后的 MCP（0.7）：每个工具带一个设备参数，不带就用当前窗口的那台。

### 9.4 顺序（2026-12-16 定）

1. **0.6.2**：DCO 签名检查的 CI，以及定位弹窗的地图（地图没修好，查到的原因记在 0.6.2 下；locationd 重启丢位置修了）。
2. **0.6.3 多设备的地基**（已发布）：设备目录、老数据迁移、设备窗口、每台一个窗口、多台同时运行；这一版只有 iPhone，可以复制出第二台、第三台。
3. **0.6.4 Apple Watch**（已发布）。
4. **0.6.5**：设置页的种子在矮窗口里被工具栏挡住（已发布）。
5. **0.6.6 iPhone Duo**（已发布，先只有外屏）：上游没有，从零开始（原定 0.6.5，2026-12-16 顺延）。
6. **0.6.7 iPad**（已发布）：移植上游的 iPad mini 6（原定 0.6.4 时跳过，2026-12-16 重新排上），同时合入 PR #7。Mac guest：不做（见 9.1）。
7. **0.6.8 首页是设备库**（已发布）：见第 10 节。

## 10. 界面重设计：首页是设备库（2026-12-16 设计，0.6.8 发布）

起因：0.6.3 起可以有多台设备，但启动后看到的"设置页"仍是单设备时代的：它属于某一台设备，却画着 iPhone、iPhone Duo、iPad、Apple Watch 四张卡片，后三张写着"In Devices"，点了没反应；两台 iPhone 时也说不清首页是哪一台。新设计把"管理设备"和"使用设备"分开：首页是设备库，设备窗口只放屏幕。

### 10.1 首页（设备库）

- 一个窗口，左右两栏，样子类似 Xcode 的设备列表、虚拟机软件的主界面。
- **左栏**：
  - 顶部是小号种子 logo（约 20 px）加 "Carryseed" 字样，这是首页上唯一一直看得到的 logo；
  - 下面是 "Devices" 列表，每行是图标、名字、状态（Stopped / Running / Not set up）；
  - 窗口右上角的 **+** 新建设备。
- **右栏**：选中设备的详情。
  - 设备大图、名字、型号和系统（如 "iPhone 14 · iOS 27.2.1"）；
  - 没在运行：一个主按钮 **Start**；正在运行：**Show window**（把它的窗口拿到前面）和 **Stop**；
  - 一行小字：内存、磁盘占用；
  - 次要按钮：Settings、Rename、Duplicate、Move to Trash。
- Window > Devices 窗口取消，它的功能都并进首页。

### 10.2 没有设备时（第一次打开）

- 不显示左栏。中间是大号种子 logo、"Carryseed"、"iOS on your Mac"，下面是 **New device** 按钮和一句说明（每台设备第一次启动时从 Apple 下载它的系统）。
- 建好第一台设备后换成 10.1 的样子。
- 现在设置页的大种子和四张卡片就不要了；大 logo 只出现在这一页。

### 10.3 新建设备（弹出面板）

- 四张卡片：iPhone（iPhone 14）、iPhone Duo（合上）、iPad（iPad mini）、Apple Watch（Series 9）。
- 选中一张时显示它第一次启动要下载多少、要占多少磁盘。
- 名字自动编号（iPhone 2、iPhone 3），可以改。
- Create 后在首页选中这台，等用户点 Start 才开始下载。

### 10.4 设备窗口

- 点 Start 后这台设备开自己的窗口：只有 iOS 屏幕和顶部那排按键，不放 logo，也不再有选设备的界面。
- 两台 iPhone 就是两个窗口，标题是各自的名字。
- Device 菜单、截图、安装 App 都只作用于最前面的那个设备窗口。
- "第一次启动要下载约 11 GB"只在还没装好系统的设备上显示。

### 10.5 打开 App 时进哪里

| 情况 | 打开什么 |
| --- | --- |
| 还没有设备 | 10.2 的空白页 |
| 只有一台设备 | 直接打开它的窗口；上次退出时在运行就自动启动（0.8.10） |
| 多台设备，上次退出时有在运行的 | 把那几台的窗口重新打开，首页留在后面 |
| 多台设备，上次都没运行 | 首页，选中上次用的那台 |

另外：Window > Devices（⇧⌘2，⌘0 已被 View > Actual Size 占用）随时回到首页；File > New Device（⌘N）新建设备；Dock 图标的右键菜单列出所有设备，可以直接启动。有多台设备时，关掉最后一个设备窗口会回到首页，而不是退出。

### 10.6 其他位置的 logo

- App 图标（Dock）就是种子。
- Carryseed > About Carryseed 里显示大图标和版本号。

### 10.7 定下来的（0.6.8）

- [x] 只有一台设备时：直接打开它的窗口（省一步，和以前一样）。
- [x] 关掉设备窗口时：像以前一样停掉这台设备（后台继续跑以后再说）。
- [x] 设备窗口在 iOS 起来之前的启动页保留种子动画（它会发芽），标题换成设备自己的名字，不再有四张卡片；已经装好的设备不再提示要下载。
