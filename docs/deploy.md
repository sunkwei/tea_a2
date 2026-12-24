# 部署

## 部署到嵌入式设备

### 交叉编译

通用的交叉编译方法（编译矩阵、toolchain 文件、宿主工具、产物校验、错误对照）在
[跨平台编译](#跨平台编译) 一节。嵌入式这边只多两件事：

```bash
cmake --preset arm64-linux          # 工具链位置用 TEA_AARCH64_PREFIX 覆盖
cmake --build --preset arm64-linux -j"$(nproc)"
```

- **默认全静态**：aarch64 的 toolchain 文件打开 `TEA_AGENT_STATIC_RUNTIME` 与
  `TEA_AGENT_STATIC_LIBC`，目标机的 glibc 版本无关紧要；构建机与目标机环境一致时用
  `-DTEA_AGENT_STATIC_LIBC=OFF` 改回动态（静态 glibc 无法 `dlopen` NSS 模块，域名解析行为
  会变，详见下文「单文件部署」）。
- **选对工具链**：默认用 Arm GNU Toolchain 11.3（glibc 2.35）。Linaro 6.5 会被选中时
  toolchain 文件会给 WARNING——它的静态 glibc 2.23 在 4.14 内核设备上一进
  `std::condition_variable::wait()` 就抛错，进程启动约 1 秒即
  `terminate called without an active exception`（真机结论：Linaro 静态 ❌、Linaro 动态 ✅、
  11.3 静态 ✅）。

### 体积

| 构建 | 大小 | 运行库依赖 |
| --- | --- | --- |
| Windows x64 / MinGW-w64（0.15.1 实测，`win64-mingw-cross`） | 7.5 MB（`strip` 后 4.9 MB） | 仅 Windows 10+ 自带的 UCRT 与系统 DLL，可单文件分发 |
| Linux x64（动态，`posix` preset） | 5.4 MB（1.5.2 实测，`strip` 后） | 动态链接目标机的 glibc：目标机 glibc 比构建机老就起不来（`GLIBC_2.34 not found`） |
| Linux x64（**全静态**，`posix-static` preset，**发版包里的 `linux_x86_64/` 就是它**） | 7.2 MB（1.5.2 实测，`strip` 后） | **完全静态**：不依赖目标机的 glibc 版本（glibc 2.31 的 Ubuntu 20.04 实测能跑） |
| Linux aarch64（0.15.1 实测，`arm64-linux` preset） | 4.9 MB | 默认完全静态（Arm GNU 11.3 + 静态 glibc）；该工具链的 libstdc++ 自带调试信息，链接出来会大很多，部署前记得 `strip` |

（发布包 `release/tea_a2-<版本>.zip` 里的二进制都是 `strip` 过的。语音输入的模型
**不在包里**——那是 240 MB 的独立文件，按需下载。）

想进一步压：`-DCMAKE_BUILD_TYPE=MinSizeRel` + `strip`；不需要 HTTPS 可
`-DTEA_AGENT_USE_MBEDTLS=OFF`（体积显著下降，但 Linux 上就没有 `https://` 了）；
还可以用自定义 `MBEDTLS_CONFIG_FILE` 裁掉 mbedTLS 里用不到的算法。

### 单文件部署（完全静态）

一个 ELF 拷到目标机就能跑：**不依赖目标机的 glibc 版本**，也**不需要旁边的 PEM 文件**。
这正是「部署到比构建机更老的系统」所需要的——动态链接的二进制在那种机器上会先报
`version 'GLIBC_2.xx' not found` 再退出，连一句有用的错误都来不及打印。

| 平台 | 链接方式 | 目标机需要什么 |
| --- | --- | --- |
| Windows / MinGW-w64 | `-static-libgcc -static-libstdc++ -static`（自动） | 只有 Windows 自带的 `KERNEL32/ADVAPI32/SHELL32/WINHTTP/WS2_32` + UCRT |
| Linux / 其它 ELF（GCC/Clang） | `-static -no-pie`（**需显式打开**：aarch64 toolchain 与 `posix-static` preset 已默认打开） | **什么都不需要**，连 glibc 都不用 |
| macOS | 不适用 | 系统不提供静态 `libc++`，自动跳过 |

本机构建默认是**动态**的（能跑、编译快）；要做单文件部署就显式打开两个开关：

```bash
cmake --preset posix-static
cmake --build --preset posix-static -j"$(nproc)"
file    build-static/bin/tea_agent     # → statically linked
readelf -d build-static/bin/tea_agent  # → There is no dynamic section in this file.

# 手敲也行（等价）：
# cmake -S . -B build-static -DCMAKE_BUILD_TYPE=Release \
#   -DTEA_AGENT_STATIC_RUNTIME=ON -DTEA_AGENT_STATIC_LIBC=ON
```

> **发版包里的 `linux_x86_64/` 就是这个静态版本**（2026-11-16 起）。
> 客户的老服务器（Ubuntu 20.04 / glibc 2.31）跑动态链接的 a2 会在启动前就报
> `version 'GLIBC_2.34' not found` 再退出；静态版跟目标机的 glibc 无关。
> `pack_release.sh` 打包前会用 `readelf -d` 检查一遍，动态链接的包发不出去。

三个相关开关：

| 选项 | 默认 | 作用 |
| --- | --- | --- |
| `TEA_AGENT_STATIC_RUNTIME` | `OFF`（aarch64 toolchain 与 `posix-static` preset: `ON`） | 静态链接 `libstdc++`/`libgcc` |
| `TEA_AGENT_STATIC_LIBC` | `OFF`（aarch64 toolchain 与 `posix-static` preset: `ON`） | 再静态链接 libc（`-static -no-pie`） |
| `TEA_AGENT_USE_MBEDTLS` | `ON` | 关掉可显著减小体积，但 Linux 上就没有 `https://` 了 |

#### glibc 的 NSS 陷阱（已处理）

静态链接的 glibc **不能**安全地 `dlopen` NSS 模块：`getaddrinfo` 会按
`/etc/nsswitch.conf` 加载 `libnss_resolve.so.2`（systemd-resolved）或
`libnss_mdns*.so.2`，把共享模块混进静态二进制里会 **SIGSEGV**。这在 `resolve` 出现在
nsswitch 里的现代发行版上是必现的（本项目实测崩溃过）。

所以 `TEA_STATIC_LIBC` 打开时，`http_socket.cpp` 会把 hosts 数据库钉到 glibc 内建的两种实现：

```c
__nss_configure_lookup("hosts", "files dns");   // 仅静态构建
```

代价（只影响静态构建）：绕过 systemd-resolved 的 NSS 前端与 mDNS。普通 DNS 仍然工作——
这类机器的 `/etc/resolv.conf` 指向 `127.0.0.53` 这个 stub，域名照样由 systemd-resolved 解析，
只是不经过它的 NSS 模块。musl 工具链没有 NSS 模块，无需这层处理。

`tests/smoke_single_file.py` 把这条钉住了：它确认网页资源嵌在 ELF 里、`ldd` 无共享库依赖、
把二进制单独拷到一个空目录也能启动（旁边不需要任何证书文件），最后**用真实域名走一遍解析**——
回归时的表现是进程被 SIGSEGV 杀掉，而不是一个难查的线上问题。

#### 单文件部署里没有什么

「单文件」指的是 **C++ 内核（机制层）** 一个二进制。**Python 侧的两层不在里面**：

| 层 | 是什么 | 单文件部署里有吗 |
| --- | --- | --- |
| `a2` | 机制层：执行、沙箱、轨迹、预算 | ✅ 就是这个二进制 |
| `a2_task` | 策略层：排队、调度、交互挂起 | ❌ `sched/task_server.py`（Python 3） |
| `a2_ext_py` | 扩展层：模型自己长出新工具 | ❌ `sched/a2_ext_py/`（Python 3） |

所以**单文件部署的设备没有「模型扩展工具」**（`toolkit_save` / `toolkit_reload` 那一套），
也没有任务队列。这是架构决定的：C++ 内核对扩展层**一无所知**（`src/` 里没有一处提到它），
扩展层在 a2 眼里就是一个普通的 MCP 服务器。

**这不是缺陷，是嵌入式场景该有的样子：设备上就一个 a2，够了。** 队列与扩展层是给
桌面/开发机那侧用的（那里本来就有 Python）。真要在别的机器上用扩展层，见
[扩展层](a2_ext_py.md)。

### TLS 与证书

- Windows 默认走 WinHTTP；拿不到状态行时自动回退内置 mbedTLS。
  **两个后端都不验对端证书**：WinHTTP 原本用 Windows 的证书库，mbedTLS 原本用编译进
  二进制的根证书包，现在两边都显式关掉了校验。所以 Windows 上不需要任何证书文件，
  别的平台也不需要——二进制里不再有根证书包。

  少数 Windows 环境下 WinHTTP 会连不上（常见于 `WinHttpSendRequest failed (WinHTTP error
  12029)`：schannel 被策略禁用、系统代理只配在 Internet 选项里、或者域名只解析到 IPv6 而
  WinHTTP 不会 Happy Eyeballs），这时会自动回退到内置 mbedTLS，用户无感。现在的行为：

  - 每个主机**只探测一次**：回退成功后记住该主机，后续请求直接走 mbedTLS，不再每次先失败
    一次（以前每轮模型调用都会多一次失败的连接尝试和一行 WARN）；
  - 首次回退记一行 WARN 并提示可以用 `--http-engine socket`（或配置里写
    `settings: { http_engine: socket }`，可持久化、也可按工作区覆盖）彻底跳过探测，
    之后降为 DEBUG；
  - 两个后端都失败时，错误信息同时带上两边的原因，而不是只留 WinHTTP 那句；
  - `GET /api/health` 的 `http_socket_fallback` 会列出已经改用内置 TLS 的主机（没有则为空）。
- 其它平台走内置 mbedTLS。**对端证书一律不验**：broker 的证书是自签的，provider
  是公网 API，中间没有根证书库能说出什么有用的东西，所以 TLS 只保证「链路是加密的」，
  不保证「对面是谁」。启动日志会写 `tls: peer certificates are not verified`。
- 单文件部署因此**不需要随附任何 PEM**：没有 `--ca-bundle` 这个开关，磁盘上也没有
  证书库要放。

---

## 服务（systemd 单元）

可以用 user systemd service 把这些跑成常驻：

| 单元 | 是什么 | 端口 |
| --- | --- | --- |
| `a2.service` | agent —— 工作区通道（内置网页 UI） | 8383 |
| `a2_task.service` | 任务队列（Python）：排队 / 执行 / 状态 / 结果 | 8283 |
| `a2_wechat.service` | 队列的微信前端（走触发器入口 → 带线索） | — |
| `a2_wechat@<名字>.service` | 微信前端的一个实例 = 一个微信号（多账号） | — |
| `a2_wechat_mul.service` | 微信前端：一个进程跑目录里的每个账号（共用一个队列） | — |
| `a2_wechat_pair.service` | 配对页面：浏览器里扫码，扫完自动起服务 | 8391 |
| `a2_telegram.service` | 队列的 Telegram 前端（走触发器入口 → 带线索） | — |
| `a2_watchdog.service` | 看门狗：在 agent 和队列**外面**盯着卡住的任务、agent 的健康、额度 | — |
| `a2_router.service` | Router：把分开的工作区会话串成一条线索（下一个任务知道之前发生了什么） | — |

单元文件在 `scripts/` 里，是**跟机器无关的模板**（路径用 `%h`，也就是运行单元的用户的主目录）。
装的时候用 `scripts/install-units.sh [仓库路径]`：它把单元装到 `~/.config/systemd/user/` 并把
仓库路径换成本机的。

```bash
scripts/install-units.sh                 # 不给参数 = 本仓库
systemctl --user enable --now a2.service a2_task.service
```

各单元干什么、怎么配，见 [任务队列](tasks.md) 与 [Router 与 Watchdog](router-watchdog.md)。

## Windows 上的本地脚本

三个只给 Windows 用的脚本（开发机上的日常）：

| 脚本 | 干什么 |
| --- | --- |
| `scripts/start-local.ps1` | 起一个**能用**的实例：自己挑一个空着的端口、用你自己的 tea home（`~/.tea_agent`，配置和工作区都在里面）、把外层 Python 框架的审批闸门设成 advisory（不然每条命令都要你点确认）。`pwsh -File scripts\start-local.ps1 -Port 8283` |
| `scripts/deploy-local.ps1` | 把构建好的二进制发布到启动路径（默认 `%USERPROFILE%\bin\a2.exe`）。目标通常**正在运行**——运行中的镜像换不掉（Windows 锁着），所以脚本会说明白，`-Stop` 会先把那个实例停掉 |
| `scripts/make-link.ps1` | 不用管理员权限建符号链接（`CreateSymbolicLinkW` 带 `ALLOW_UNPRIVILEGED_CREATE`）。`New-Item -ItemType SymbolicLink` 和 `mklink` 都不传这个标志，所以开着 Developer Mode 也要管理员 |

### 把二进制挂到 `~/bin`（敲名字就能起）

`%USERPROFILE%\bin` 已经在 PATH 里，所以挂上软连接之后，`tea_agent`、`tea_a2 tunnel`、
`a2_broker` 就能直接敲名字起。**是软连接，不是复制**：复制的那份是旧的，重编之后
不会跟着变；软连接指的是**路径**，重编完还是新的那个。

```powershell
pwsh -File scripts\make-link.ps1 -Link "$env:USERPROFILE\bin\tea_agent.exe" `
      -Target "$PWD\build-mingw\bin\tea_agent.exe" -Force
```

> ⚠️ **PATH 顺序**：`...\Python314\Scripts` 里可能装着**另一个**同名命令
> （比如 pip 装的另一个 `tea_agent`），它在 PATH 里更靠前，敲名字就轮到它了。
> 把自己那个目录挪到 PATH 前面，或者用全路径。

## Windows 登录自启动（相当于 `systemctl --user enable`）

Windows 没有用户级 systemd。最接近的三种做法，差别在于「跟不跟人走」：

| 方案 | 相当于 | 是否推荐 |
| --- | --- | --- |
| **任务计划程序 + 登录触发**（`InteractiveToken`） | `systemctl --user enable --now` + `Restart=` | ✅ 本仓库自带脚本 |
| `HKCU\Software\Microsoft\Windows\CurrentVersion\Run` / 启动文件夹 | 只有 `enable`：没有重启、没有任务管理 | 临时用 |
| Windows 服务（`sc create`，session 0） | 机器级 `systemctl enable`，**与用户登录无关** | 需要开机即起、多用户共享时 |

Windows 服务不适合这个程序：它跑在 session 0，看不到用户桌面会话，`%USERPROFILE%`、映射的
网络驱动器、`TEA_AGENT_HOME` 都可能不是你以为的那一个，而且注册要管理员权限。所以这里用
任务计划程序——在你自己的会话里跑，不弹 UAC，也不用存密码。

```bat
:: 注册：登录后 5 秒启动（自动找 build-mingw → build-gcc）
scripts\install-autostart.bat

:: 注册并立刻启动一次；后面的参数原样透传给 tea_agent
scripts\install-autostart.bat -Start --port 8383 --workspace C:\work\proj

:: 查看 / 停止 / 卸载
scripts\install-autostart.bat -Status
schtasks /End /TN tea_agent
scripts\install-autostart.bat -Uninstall

:: 只看会注册什么（生成 launcher 与任务 XML，不写进计划程序）
scripts\install-autostart.bat -DryRun
```

`pwsh -File scripts/install-autostart.ps1 ...` 与 `.bat` 等价。

**它做了什么**

- **没有黑窗口**：Windows 上的 a2.exe 本身就是**Windows 应用**（不是控制台程序），
  双击、快捷方式、自启动都不会弹出控制台。脚本仍然生成
  `%TEA_AGENT_HOME%\autostart\start-hidden.vbs`，但那是为了下一条的崩溃重启；
  `--no-console` 会自动补上，日志照旧写 `~/.tea_agent/logs/tea_agent.log`。
  从终端里跑（`a2.exe --version`、`--gc`）输出照常可见——程序会挂到父进程的控制台上；
  输出被重定向（管道、日志文件）时一概不动。
- **重建后不用手动重启**：Windows 上跑着的 agent 会盯着自己的二进制，重新编译之后
  新版本接管端口、旧版本排空后退出（见 docs/build.md「重新构建之后，跑着的那个自己
  换成新版本」）。`--no-reload-on-rebuild` 可以关掉。
- **崩溃重启**：VBS 在退出码非 0 时 3 秒后重拉；任务本身还配了 `<RestartOnFailure>`
  （1 分钟一次，最多 999 次），两者叠加接近 `Restart=always`。
- **单实例**：`<MultipleInstancesPolicy>IgnoreNew</MultipleInstancesPolicy>`，拨弄两下
  也不会起两个抢同一个端口的进程。
- **不超时**：`<ExecutionTimeLimit>PT0S</ExecutionTimeLimit>`，服务不该被计划程序杀掉。
- **只用当前用户身份**：`<LogonType>InteractiveToken</LogonType>` + 正常权限，
  不需要管理员，也不保存密码。

**注意**

- 端口默认仍是 `127.0.0.1:8383`。要在局域网访问就加 `--host 0.0.0.0`，并先读「安全须知」。
  启动信息会把该网卡的活跃地址（如 `http://192.168.1.38:8383`）直接打印出来。
- 自启动用的参数固定在任务里。改参数就重新跑一次脚本（`/F` 会覆盖同名任务）。
- `-NoHide` 可让任务直接执行 exe（调试时想看到控制台就用它）。
- 注销/重启时进程随会话结束；下次登录由触发器重新拉起。
- Linux 上对应的做法是 `~/.config/systemd/user/tea_agent.service` +
  `systemctl --user enable --now tea_agent`，条件不合适（没有 systemd）时用 `@reboot` 的
  crontab 也能达到同样效果。

## Windows 事件查看器（应用程序组）

Windows 版把日志行**同时**写进事件查看器的「应用程序」（Application）组，来源名
`tea_agent`：

| 项 | 值 |
| --- | --- |
| 组 | 应用程序（Application） |
| 来源 | `tea_agent` |
| 等级 | 与日志行一致（`[WARN]` → 警告，`[ERROR]` → 错误，`[INFO]` → 信息） |
| 事件 ID | 1=信息 2=警告 3=错误 |
| 文字 | 事件的 data 字段（整行：时间 + 等级 + 标签 + 消息） |

打开方式：事件查看器 → Windows 日志 → 应用程序 → 右侧「筛选当前日志」→ 来源 =
`tea_agent`。

**不需要安装过程，也不需要管理员。** `RegisterEventSourceW()` 只拿到一个句柄，
不写注册表；事件日志服务把没注册过的源的事件照样放进「应用程序」组
（MS-EVEN 3.1.1.3）。代价是**描述列为空**：源没配消息表就没有描述可渲染，
文字在事件的 data 字段里（`EventData` / 导出 XML 能看到）。给源配消息表要在
`HKLM\SYSTEM\CurrentControlSet\Services\EventLog` 下建键，那是管理员的事，
这个程序不干。

调档用 `--event-log-level`（默认 `warn`）：

```
a2.exe --event-log-level info     # 连 INFO 行也写进去
a2.exe --event-log-level off      # 只留日志文件，事件日志一个字不写
```

事件日志是**全机器共享**的资源（默认 20 MB，满了就覆盖旧的），所以默认只写
`warn` 以上，而且每个进程每分钟最多 120 条 —— 超出的行不写（还在日志文件里），
下一条写出去的事件会带上「+N line(s) not written」的计数。

其它平台没有事件日志可写，这段是 Windows 专属；代码里 `src/log_event_posix.cpp`
是空实现。

## Windows 托盘宿主（appstub）

想在 Windows 上有个图标管着这几样东西（agent、任务队列……），仓库里带了 **appstub**：
一个通知栏图标 + 一个看护程序。

| | |
| --- | --- |
| 源码 | `tools/appstub/`（**只支持 Windows**；Linux 上同样的活儿由 systemd --user 单元干） |
| 编译 | 跟着仓库一起编（Windows 上默认会编它）：`scripts\build-mingw.bat` → `build-mingw\bin\appstub.exe`；不要它就 `-DTEA_BUILD_APPSTUB=OFF` |
| 部署 | `tools\appstub\scripts\deploy.ps1`（复制到 `%LOCALAPPDATA%\appstub`，那才是真正在跑的那份） |
| 开机自启 | `tools\appstub\scripts\install-autostart.ps1`（任务计划程序，登录触发，`InteractiveToken`） |
| 详细 | [`tools/appstub/README.md`](../tools/appstub/README.md) |

它能做的：

- **菜单**：左键/右键出菜单（启动、停止、打开网页、退出）。
- **看护**：子进程退出码非 0 就拉起来（`"restart": "on-failure"`）。
- **盯构建产物**：`watch_file`（默认就是子程序自己的 exe）比正在跑的那份新，就重启它——
  「改代码 → 编译 → 服务自己换新」不用手动重启。

**注意**

- 别和手动实例同时跑：两边用同一个 tea home（`~/.tea_agent`），会抢 `workspaces.json`。
- 部署脚本是**优雅停止**旧实例的（发 `WM_CLOSE`，程序在窗口销毁时删掉自己的托盘图标）；
  直接杀进程会在通知栏里留下一个**幽灵图标**，shell 要等鼠标滑上去才把它清掉。

---


---

← 回到 [README](../README.md) · 命令清单见 [使用手册](tea_a2_manual.md)
