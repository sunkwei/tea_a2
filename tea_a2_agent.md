# tea_a2 开发笔记

> 这份文件在**仓库里**，因为这个项目会在不同的机器上被开发：一个坑踩过一次，就该留在这里，
> 别让下一个人（或者下一个会话）再踩一遍。
>
> 它只记**跟这个项目有关**的事：命令、平台的差异、这套代码里的陷阱、做事的约定。
> 一次做完一件有坑的事，就在这里加一段。
>
> 目录（先看这几节）：
> [先看这十一条](#先看这十一条) ·
> [构建](#构建) ·
> [测试](#测试) ·
> [额度查询](#额度查询provider-级) ·
> [模型配置页](#模型配置页设置页的模型配置) ·
> [文件页的预览](#文件页的预览右边那块) ·
> [工作区包](#工作区包把一个工作区搬到另一台设备) ·
> [语音输入](#语音输入sensevoicesmall) ·
> [MCP](#mcpmodel-context-protocolagent-当客户端) ·
> [插话](#插话两种时机2026-11-13-落地) ·
> [平台差异](#平台差异) ·
> [约定](#约定) ·
> [进行中](#进行中红着的测试) ·
> [工作区约定汇总（各机器 agent.md 里的项目级部分）](#工作区约定汇总各机器-agentmd-里的项目级部分) ·
> [开发流程与文档分层（2026-12-05 落地）](#开发流程与文档分层2026-12-05-落地)
>
> 全部章节（按文件顺序）：
> [先看这十一条](#先看这十一条) ·
> [构建](#构建) ·
> [测试](#测试) ·
> [首次运行：快捷通道（只填一个 API key）](#首次运行快捷通道只填一个-api-key) ·
> [额度查询（provider 级）](#额度查询provider-级) ·
> [这套代码里的坑](#这套代码里的坑) ·
> [平台差异](#平台差异) ·
> [约定](#约定) ·
> [模型配置页（设置页的「模型配置」）](#模型配置页设置页的模型配置) ·
> [文件页的预览（右边那块）](#文件页的预览右边那块) ·
> [网页搜索与抓取（provider 级能力）](#网页搜索与抓取provider-级能力) ·
> [工作区搜索（0.17.0）：完全字符串匹配](#工作区搜索0170完全字符串匹配) ·
> [历史搜索（0.17.0，对话 + 轨迹）：`toolkit_history_search`](#历史搜索0170对话--轨迹toolkit_history_search) ·
> [工作区包：把一个工作区搬到另一台设备](#工作区包把一个工作区搬到另一台设备) ·
> [语音输入（SenseVoiceSmall）](#语音输入sensevoicesmall) ·
> [MCP（Model Context Protocol）：agent 当客户端](#mcpmodel-context-protocolagent-当客户端) ·
> [Router 与 Watchdog（2026-11-01 落地，M0~M5 全做完）](#router-与-watchdog2026-11-01-落地m0m5-全做完) ·
> [机群（多级协同）](#机群多级协同) ·
> [跨设备（原「级联」）：一台 tea_a2 驱动另一台](#跨设备原级联一台-tea_a2-驱动另一台) ·
> [机制层与策略层：a2 与 a2_task 的分工（2026-11-04 评估）](#机制层与策略层a2-与-a2_task-的分工2026-11-04-评估) ·
> [插话：两种时机（2026-11-13 落地）](#插话两种时机2026-11-13-落地) ·
> [进行中：红着的测试](#进行中红着的测试) ·
> [坑：a2_task.service 偶尔 100% CPU（2026-10-28）](#坑a2_taskservice-偶尔-100-cpu2026-10-28) ·
> [坑：知乎发文章（专栏）的接口（2026-10-28）](#坑知乎发文章专栏的接口2026-10-28) ·
> [坑：任务做完时发到聊天端的消息不是完整答案（2026-10-29）](#坑任务做完时发到聊天端的消息不是完整答案2026-10-29) ·
> [与其他应用对接：watcher（2026-10-29）](#与其他应用对接watcher2026-10-29) ·
> [百度网盘同步配置（2026-10-30）](#百度网盘同步配置2026-10-30) ·
> [计划：复杂活儿拆成几步，做完汇总（M6，2026-11-02）](#计划复杂活儿拆成几步做完汇总m62026-11-02) ·
> [`task_model:`：排队任务用哪个 provider+模型（0.18.1）](#task_model排队任务用哪个-provider模型0181) ·
> [工具的时间：什么时候开始、用了多久、上限多少（0.18.2）](#工具的时间什么时候开始用了多久上限多少0182) ·
> [一次调用的旋钮：/api/llm/chat 也能带「别思考、便宜、稳一点」（0.18.3）](#一次调用的旋钮apillmchat-也能带别思考便宜稳一点0183) ·
> [接口文档进二进制：GET /api/doc（0.18.4）](#接口文档进二进制get-apidoc0184) ·
> [原语层也能联网搜索：/api/tools/call 与 web_tools（0.18.4）](#原语层也能联网搜索apitoolscall-与-web_tools0184) ·
> [发版包带上完整的 sched/ 与 scripts/（0.18.5）](#发版包带上完整的-sched-与-scripts0185) ·
> [历史留存：GC + 冷数据 gzip（2026-11-06）](#历史留存gc--冷数据-gzip2026-11-06) ·
> [桌面三件套：截图 / 鼠标 / 键盘（扩展层，Linux 与 Windows 都有了）](#桌面三件套截图--鼠标--键盘扩展层linux-与-windows-都有了) ·
> [隧道（侧载）：让外网访问内网的 tea_a2（2026-11-09 评估）](#隧道侧载让外网访问内网的-tea_a22026-11-09-评估) ·
> [隧道：客户已确认支持 NAT 打洞（2026-11-09 追加）](#隧道客户已确认支持-nat-打洞2026-11-09-追加) ·
> [隧道：客户网络画像 = 家用路由器出口（2026-11-09 追加）](#隧道客户网络画像--家用路由器出口2026-11-09-追加) ·
> [隧道：第一次现场实测 + 判据踩坑（2026-11-09）](#隧道第一次现场实测--判据踩坑2026-11-09) ·
> [隧道：zonekey 第二次实测 + 两个补丁（2026-11-09 晚）](#隧道zonekey-第二次实测--两个补丁2026-11-09-晚) ·
> [隧道：打洞实测失败 → 主路径改成中继（2026-11-09 晚，zonekey）](#隧道打洞实测失败--主路径改成中继2026-11-09-晚zonekey) ·
> [隧道：反向测 + 改成忠实 ICE 的两阶段协议（2026-11-09 晚）](#隧道反向测--改成忠实-ice-的两阶段协议2026-11-09-晚) ·
> [隧道：broker 落到 VPS 上（2026-11-09 定）](#隧道broker-落到-vps-上2026-11-09-定) ·
> [网页终端：鼠标选文字（2026-11-10）](#网页终端鼠标选文字2026-11-10) ·
> [发版包：一个 zip，三个平台目录（2026-11-10 改）](#发版包一个-zip三个平台目录2026-11-10-改) ·
> [传输层压缩：答案可以 gzip（2026-11-10）](#传输层压缩答案可以-gzip2026-11-10) ·
> [隧道里的终端：侧载自己开一个 shell（2026-11-11）](#隧道里的终端侧载自己开一个-shell2026-11-11) ·
> [重启不再打断正在跑的对话（1.2.12）](#重启不再打断正在跑的对话1212) ·
> [定时任务：cron（1.2.13）](#定时任务cron1213) ·
> [角色：工作区的阶段档案（2026-11-13）](#角色工作区的阶段档案2026-11-13) ·
> [角色：内置的五个阶段（2026-11-13 追加）](#角色内置的五个阶段2026-11-13-追加) ·
> [定时任务的结果推给谁（2026-11-13）](#定时任务的结果推给谁2026-11-13) ·
> [web terminal 里跑 tmux：绿色的状态条会被弄坏（2026-11-14）](#web-terminal-里跑-tmux绿色的状态条会被弄坏2026-11-14) ·
> [轨迹行的「进行中」骗人（2026-11-14）](#轨迹行的进行中骗人2026-11-14) ·
> [隧道多了一个角色：远程桌面（2026-11-14）](#隧道多了一个角色远程桌面2026-11-14) ·
> [Linux x86_64 也改成静态链接（2026-11-16）](#linux-x86_64-也改成静态链接2026-11-16) ·
> [思考档位加上 `none`：小米 MiMo 的「不思考」不叫 off（2026-11-16）](#思考档位加上-none小米-mimo-的不思考不叫-off2026-11-16) ·
> [web 终端里输入中文（2026-11-17）](#web-终端里输入中文2026-11-17) ·
> [把 tea_a2 tunnel 部署到 zonekey，撞出终端的三个真问题（2026-11-17）](#把-tea_a2 tunnel-部署到-zonekey撞出终端的三个真问题2026-11-17) ·
> [中断之后：把状态从记录里恢复回来（1.5.7）](#中断之后把状态从记录里恢复回来157) ·
> [工作区按「最近用过」排（1.5.8）](#工作区按最近用过排158) ·
> [一个大任务拆成并行子任务（1.6.0 / 1.6.1；复审的七个修复在 1.6.2）](#一个大任务拆成并行子任务160--161复审的七个修复在-162) ·
> [HTTP 层的并发天花板：cc_task 能不能救 SSE（2026-11-27 评估）](#http-层的并发天花板cc_task-能不能救-sse2026-11-27-评估) ·
> [MQTT 多隧道 + 隧道空闲自退（2026-11-27）](#mqtt-多隧道--隧道空闲自退2026-11-27) ·
> [broker 的 TLS 握手曾把整个 broker 卡死（2026-11-30）](#broker-的-tls-握手曾把整个-broker-卡死2026-11-30) ·
> [不再校验对端证书（2026-12-01）](#不再校验对端证书2026-12-01) ·
> [`--broker_addr`：broker 自己声明对端可达地址 + 静态侧载的域名解析（2026-12-01）](#--broker_addrbroker-自己声明对端可达地址--静态侧载的域名解析2026-12-01) ·
> [1.10.2 部署到新的 broker：bj_a2（内网机 + 公网映射）（2026-12-01）](#1102-部署到新的-brokerbj_a2内网机--公网映射2026-12-01) ·
> [静态 a2 的 MQTT 域名解析：NSS pin 必须放在启动最早处（2026-12-01）](#静态-a2-的-mqtt-域名解析nss-pin-必须放在启动最早处2026-12-01) ·
> [网页终端上传 100 MB：按路由限额 + 流式落盘（2026-12-02）](#网页终端上传-100-mb按路由限额--流式落盘2026-12-02) ·
> [「中断」必须真的结束这一轮和正在执行的工具（2026-12-02）](#中断必须真的结束这一轮和正在执行的工具2026-12-02) ·
> [夜间日记轮次：一个会话、越写越长，最后自己读自己（2026-12-02）](#夜间日记轮次一个会话越写越长最后自己读自己2026-12-02) ·
> [网页工具的预算要读**工作区**设置（2026-12-02）](#网页工具的预算要读工作区设置2026-12-02) ·
> [「思考等级」调的是 `reasoning_effort`，`enable_thinking` 是死键（2026-12-05）](#思考等级调的是-reasoning_effortenable_thinking-是死键2026-12-05)

> [机制层 subagent：池、闭包子任务、`rw` 独占（2026-12-07）](#机制层-subagent池闭包子任务rw-独占2026-12-07) ·
> [思考强度这条链：`auto` 到底算什么（2026-12-07）](#思考强度这条链auto-到底算什么2026-12-07))
> [角色：钉死思考档位与只有两个工具的内置角色（2026-12-08）](#角色钉死思考档位与只有两个工具的内置角色2026-12-08) ·
> [MQTT 账号口令只存 md5（hash_pass）](#mqtt-账号口令只存-md5hash_pass2026-12-10)
> [MQTT 设备描述 show_name](#mqtt-设备描述-show_name2026-12-11)
> [选择控件：AI 给出选项时摆成可点的控件（2026-12-14）](#选择控件ai-给出选项时摆成可点的控件2026-12-14)
> [重建二进制时不再掐断正在跑的那一轮（2026-12-14）](#重建二进制时不再掐断正在跑的那一轮2026-12-14)
> [夜间日记轮次：撞预算的轮次被记成了「跑过了」（2026-12-09）](#夜间日记轮次撞预算的轮次被记成了跑过了2026-12-09)
> [记忆块按日历日冻结：午夜自己换版（2026-12-19）](#记忆块按日历日冻结午夜自己换版2026-12-19)
> [打转闸门改成两段式：「停在哪一轮」是不变量（2026-12-10）](#打转闸门改成两段式停在哪一轮是不变量2026-12-10)
> [角色：新建时能一起填人设（2026-12-14）](#角色新建时能一起填人设2026-12-14)

---

## 先看这十一条

1. **改完 `web/` 必须重建二进制**。Web UI 在构建期被嵌进二进制，e2e 会逐字节比对内嵌资源与
   `web/` 里的文件——只改文件不重建，那 3 项会挂，而且挂得莫名其妙。
2. **换行符不统一**。仓库里存的是 LF（`.gitattributes` 的 `* text=auto`），Windows 上签出是
   CRLF；但历史上有些文件是 LF（`src/env.h`、`src/env.cpp`、`src/server.h`）。**动手改之前先数一遍**，
   用 LF 片段去匹配 CRLF 文件会 0 命中。
3. **版本号只有一处真相**：`src/version.cpp` 里的 `kVersionString`（CMake 用正则从那里解析）。
   改版本 = 改它 + `docs/api.md`、`docs/build.md`、`docs/deploy.md`、`docs/source.md`、
   `docs/tea_a2_manual.md`、`docs/mcp.md` 这 6 个文件里引用版本的地方（CMakeLists.txt 错误
   提示里的字面量也要一起改）。commit hash 不在源码里也不在二进制里，
   它是构建期产物 `tea_agent.buildinfo`（放在二进制旁边）。
4. **一个端口一个实例**。Windows 上 httplib 设了 `SO_REUSEADDR`，第二个实例会**静默**绑到同一个
   端口，流量被两个实例分走——浏览器可能连到错的那个，症状是「写不进某个工作区」。
5. **受限机器上 TEMP/TMP 要指到仓库里**（`set TMP=%CD%\.tmp`）。g++、python 的 tempfile、
   node 的 mkdtemp 都会因为写不了系统 `%TEMP%` 而失败（EPERM / "Permission denied"）。
6. **Windows 上 `python3` 是 Microsoft Store 的占位符**，`python3 -c` 会失败——用 `python`。
7. **别用 `git add -A`**。工作区里可能有**别的会话**暂存的东西；提交前先看 `git status` 的第一列，
   自己只 `git add` 明确的文件。
8. **运行中的 exe 覆盖不了**（Windows）。`cmake/free-running-exe.cmake` 会在链接前把旧 exe 改名
   让位、链接后删掉，所以「程序开着也能构建」。**而且跑着的那个会自己换成新版本**：agent 盯着
   自己的二进制，文件变了就起新版本、等端口，旧版本排空（`TEA_AGENT_DRAIN_SECONDS`，默认 600 秒，
   正在跑的那一轮会跑完）后退出。`--no-reload-on-rebuild` 关掉；只在 Windows 上有。
9. **长构建要前台跑**。`start /b` / `start /min` 起的后台进程会随着命令结束被杀；用
   `cmd /c scripts\build-mingw.bat > log 2>&1` 前台跑，再单独去看 log。
10. **浏览器测试需要 `CHROME_BIN`**。没装 Chrome 时 Edge 也是 Chromium：
    `set CHROME_BIN=C:\Program Files (x86)\Microsoft\Edge\Application\msedge.exe`；
    同时 `TMP/TEMP` 仍要指到仓库内。
11. **接了 MCP 之后**：工具表是**每轮现算**的（`openai_tools()` 会去连服务器），所以启动
    横幅、任何不打算用工具的地方都要 `include_mcp=false`。细节见下面的「MCP」一节。

---

## 构建

| 平台 | 命令 | 备注 |
| --- | --- | --- |
| Windows / MinGW | `scripts\build-mingw.bat` | **Windows 上只有这一条路**；脚本自己设 PATH 与 TEMP，并显式 configure |
| Linux / macOS | `cmake --preset posix && cmake --build build` | |
| 交叉（aarch64） | `cmake --preset arm64-linux` | 需要 aarch64-linux-gnu 工具链 |

- **不要**在没把 MinGW 工具链加进 PATH 时直接对 `build-mingw` 跑 `cmake --build`：改版本会触发
  重新配置，这时它找不到 `mingw32-make`，会把缓存里的 `CMAKE_MAKE_PROGRAM` 写成空，之后整个目录
  全量重编。用 `scripts\build-mingw.bat`。
- 改版本号只会重编 `src/version.cpp` + 链接（版本串在 .cpp 里，不在头文件里）。
- 编译中断留下的损坏 `.obj` 会报 **LNK1136 无效或损坏的 object 文件**：删掉对应的
  `build-mingw\CMakeFiles\tea_agent.dir\src\*.obj` 重编即可。
- 同一 commit 两次构建得到逐字节相同的二进制（`-Wl,--no-insert-timestamp`）。

---

## 测试

```bash
pwsh -File tests/e2e.ps1 -Exe build-mingw/bin/tea_agent.exe   # 端到端（HTTP/SSE/工具/资产）
bash scripts/test-all.sh            # 全部 python + 浏览器测试
bash scripts/test-all.sh smoke_todo # 只跑名字里含 smoke_todo 的
pwsh -File scripts/test-all.ps1     # Windows 上同一个
python tests/smoke_shell.py         # 单个冒烟测试
node tests/ui_shell.mjs             # 单个浏览器测试（需 CHROME_BIN）
```

- **已知的常失败**：`tests/e2e.ps1` 里有 5 项任务队列检查（`POST /api/tasks creates a task` 等）
  在本机恒失败——那是 e2e 的期望跟当前 `sched/task_server.py` 的返回结构对不上，与本仓库无关，
  别去追。
- 浏览器测试要 `TMP/TEMP` 指向仓库内，否则 node 的 `mkdtemp` 会 EPERM。
- **本机 `/tmp` 是 tmpfs，安装器按设计跳过它**（写在 tmpfs 上的东西重启就没了），
  所以 `smoke_install_base` / `smoke_install_upgrade` 在这里必然红（候选目录全被否掉，
  报 `no writable directory found`）。把 `TMPDIR` 指到持久盘（`~/` 是 btrfs）就绿——
  **但反过来**：`smoke_log_rotate` 在持久盘的 TMPDIR 下会卡死（它有个
  `while size(log_file) <= THRESHOLD` 的忙等，tmpfs 上才过得去）。两者要求相反：
  **整套跑用默认 TMPDIR，安装那两项单独跑**。
- **想知道失败项是不是自己引入的，别读代码猜**：另开一个 worktree 停在改动之前的
  commit、编一份二进制，把同一批失败项在上面重跑——同样红就是既有红。
  （`git worktree add /tmp/x <commit>` + `cmake -S . -B build-pre` + `--target tea_agent`）
- **Linux 上「关掉一个监听端口」不能只 `close()` 那个 fd**：还有线程阻塞在
  `accept()` 里时，**监听套接字继续活着**，端口照收连接（`connect()` 照样成功）。
  写假服务必须先 `shutdown(SHUT_RDWR)` 再 `close()`；否则「服务已停」这个前提是假的，
  后面所有基于它的断言都是假的。
- 预置会话的 UI 测试必须同时写 `sessions/index.json`，否则新建/分叉第一个会话时索引重建会把
  预置会话从侧栏弄丢。

---

## 首次运行：快捷通道（只填一个 API key）

`POST /api/config/quickstart`（界面上是「设置 → 配置 → 快捷开始」）只要一个 API key，服务端就生成
一份**只含该 provider** 的 `provider.yaml` 并落盘。生成函数在 `src/server.cpp`：
`deepseek_config_yaml()` / `minimax_config_yaml()` / `mimo_config_yaml()`；落盘走
`apply_config_yaml()`——先写临时文件、用一个 scratch 配置校验，通过才换名，POSIX 上权限 `0600`
（文件里是 key）。key 不出现在任何响应里。

- **默认模型 = 第一个 provider 的第一个模型**（顺序即开关），`default_model:` 只是「provider 没有
  `models:` 列表」时的兜底。所以生成的文件里**不写** `default_model:`，也不写旧的 `roles:` 块
  （C++ 版根本不读 `roles:`，只在启动时打一条告警）。
- **生成的配置不查额度**（`supports_usage` 关着）——理由和那几个键的规则见下一节。
- **小米 MiMo 有两个网关，key 决定走哪个**：`sk-…` 是按量付费 `https://api.xiaomimimo.com/v1`，
  `tp-…` / `ttp-…` 是 Token Plan `https://token-plan-cn.xiaomimimo.com/v1`。两者**不能混用**
  （用错就是 401），所以快捷通道按 key 的形状自己选；显式传 `api_url` 仍然优先。默认模型
  `mimo-v2.6-flash`（1M 上下文 / 128K 输出），另附 `mimo-v2.6-pro`。
- **MiMo 的 v2.6 模型默认开启思考**，小米要求思考模式下把上一轮的 `reasoning_content` 原样带回去，
  所以生成的 yaml 里写 `reasoning_content: keep`。`auto` 其实也是带（只有 deepseek.com 例外），
  写出来是为了不依赖「哪个端点要」的猜测。
- **实测（2026-10-26，真实 Token Plan key）**：网关接受本程序发的 `max_tokens`（小米文档只写
  `max_completion_tokens`，但 OpenAI 兼容的旧名字它也收，所以 `src/llm.cpp` 不用改）；
  `reasoning_content` 带与不带都跑得通——小米文档说的 400 是指「历史里有的 assistant 消息带、
  有的不带」这种不一致，而本程序按 provider 统一策略，不会混。小米文档的机器可读版：
  <https://mimo.mi.com/llms.txt>（每页正文在 `/static/docs/....md`）。
- 测试：`tests/smoke_config_quickstart.py`、`tests/ui_setup_quickstart.mjs`。

### 配好 provider 之后：没有工作区就把 `$HOME` 顶上

快捷通道和上传（`POST /api/config/quickstart` / `POST /api/config`）成功后，如果这台机器
**一个工作区都没有**，服务端就把 **`$HOME` 注册成一个工作区**（`ensure_default_workspace()`，
`src/server.cpp`）：对话、文件、记忆都要有个落脚的地方，默认就用家目录，省得第一次用还要
先去建一个目录。

- **只在索引为空时做**：已经注册过的工作区一个都不动，也不会在旁边再加一个家目录。
  （「重置 provider」走的就是同一个上传路由，所以重置后行为一样：有就不动，没有就补一个。）
- 落进 `workspaces.json`，所以重启后还在；`.tea_agent_run/` 当场建出来（跟 CLI 一样），
  第一次对话就有地方写。
- 响应里多一个 `workspace` 字段（新工作区的 JSON）；没建就不带这个字段——前端不用猜。
- 家目录用不了（不是目录、建 `.tea_agent_run` 失败）**不算失败**：配置照样生效，
  前端照旧让人自己加工作区。
- `$HOME` 是 `home_dir()` 读出来的（POSIX 读 `HOME`，Windows 读 `USERPROFILE`）。
- 测试：`tests/smoke_default_workspace.py`（上传、快捷通道、重启后还在、已有工作区不动）。

### 路径可以写成 `$HOME`

注册工作区（`POST /api/workspaces`、`--workspace`）时，路径里的 `~` / `$HOME` / `${HOME}`
（Windows 上还有 `%USERPROFILE%`）会展开成**服务端那台机器**的用户目录。

- 展开在 `expand_user()`（`src/platform_fs.cpp`）里做，`expand_home_vars()` 是新加的那一段：
  手工扫一遍字符串，`${HOME}` 优先，然后 `$HOME`——**后面必须不是变量名的一部分**
  （`$HOMEDIR/x` 是另一个变量，相对路径，仍然拒绝）。
- 值一律取 `home_dir()`：POSIX 上它就是 `$HOME`；Windows 上取 `USERPROFILE`
  （Git-Bash 的 `HOME=/c/Users/me` 不是 agent 能打开的路径）。
- 因为 `expand_user()` 本来就被 `WorkspaceRegistry::add()` 调用，所以**命令行、HTTP 接口、
  界面表单是同一套规则**，索引里存的也是展开后的绝对路径。
- 界面那一侧（`web/app.js` 的 `looksAbsolutePath()`）本来只认盘符/UNC/`/` 开头，
  `$HOME/...` 会被当相对路径挡下来——所以客户端也得改，两边要一起。
- 测试：`tests/smoke_workspace_home_var.py`(20) + `tests/ui_workspace_home_var.mjs`(7)。

---

## 额度查询（provider 级）

「订阅还剩多少」没有标准接口，每家的形状都不一样，所以按 provider **声明**而不是探测——探错了
就是把 key 发到一个不该去的地方。完整的键表在 `docs/config.md`，这里记代码里的规则：

- **`supports_usage: true`** = 这个 provider 有账号级的额度接口。**默认关**（关着就完全不查）。
- **写了 `usage_type:` 或 `usage_url:` 会自动把额度查询打开**（`src/config.cpp`），并告警一句
  「你写了 usage_type 却没写 supports_usage，已替你打开」。所以**生成**的 provider.yaml 里这两行
  只能待在**注释**里；`usage_console_url` 不发请求，可以照写。**上传**的 provider.yaml 不受这条
  限制——那是操作者写的，按原样生效。
- **`usage_auth`**：`bearer`（默认）/ `api-key` / `none`——key 怎么送出去（`api-key: <key>` 是
  MiMo Token Plan 的写法，`none` 是端点靠会话 cookie）。
- **`usage_type: json_fields` + `usage_fields`**：通用形状，点的路径 → 数字
  （`data.remainingPercent`）。另一个取值是 `minimax_token_plan`。
- **UI 三态**：有额度接口 → 顶栏「额度 NN%」；只有 `usage_console_url` → 「额度 ↗」（点开控制台，
  **不发请求**）；都没有 → 不显示。
- **与 `stream_include_usage` 是两回事**：那个是「在对话响应里附带 token 用量」，这个是「另外的
  账号接口，问还剩多少」。两个名字挨得近，所以代码里分开写了。
- **批量部署时别默认开着**：`supports_usage: true` 意味着**每台设备**都问一次，一个账号上成千
  上万个请求，这种模式最容易把账号弄进风控。快捷通道生成的配置一律关着。

---

## 这套代码里的坑

### 二进制读：别用 `read_file()` 读图片

`read_file()` 会把结尾那个「像半个 UTF-8 字符」的字节削掉（对文本是对的，JSON 层不接受非法
UTF-8）。但 JPEG 结尾是 `FF D9`，而 `0xD9` 正是 2 字节序列的前导符 → **副本少一个字节 → 坏图 →
模型回 `invalid params, 400` → 坏图留在会话历史里 → 之后每个请求都同样 400，整个会话锁死**。
图片路径一律用 `read_file_binary()`（不修剪）。

**2026-10-30 已修**（`src/util.h` / `src/platform_fs.cpp`）：`read_file_binary()` 这次真的存在了，
图片这条路上全换过去——`toolkit_load_image` 存副本、agent 把图编成 data: URL、导出 HTML 内联
图片、`/raw` 给浏览器送字节、归档打包，统统按字节读，一个字节都不削。

那次的现场：微信工作区里「搜索 DL20 推理卡的相关介绍」那个会话，加载了一张
`analysis_terminal_01.jpg`（51150 字节，结尾 `FF D9`）。副本存成了 51149 字节——少了最后一个
字节。MiniMax 收到这张坏图，整个请求被拒：`invalid params, 400 (2013)`。

**而且它的拒绝是时灵时不灵的**：2026-10-30 在 api.minimax.cn 实测，同一张坏图发 10 次，5 次
被拒、5 次通过；完好的图发 10 次全过。所以「这个会话续不上」不是每轮都死，而是**看运气**——
坏图留在会话历史里，每一轮都要重发它，那一轮就有大约一半的机会被拒。截图里那句
`request_id` 就是这么来的。

### provider 拒了带图的请求：丢图再试，别锁死会话

坏图已经躺在会话历史里的时候，光修代码救不回那个会话——历史里那张图还在，每一轮都会被拒。
所以请求被拒时（HTTP 400）如果带着图，就把图从请求里摘掉再试一次：这一轮继续，只是模型这一
次看不到图（`src/agent.cpp` 的 `strip_image_parts`；日志里一行 `the picture(s) are dropped and
the request is retried without them`）。会话因此还能接着用——这比「每个请求都 400」强得多。

注意：**摘图只是止血**，模型这一轮真的看不见那张图。坏图要另外修（把完好的源文件重新拷进
`.tea_agent_run/artifacts/images/`），下一轮模型才又能看见。

### 上下文超窗（长回合被 400 打死）

`HTTP 400 invalid params, context window exceeds limit` 有三条根因：

1. 压缩只在**回合开始**做一次，长回合（几十次工具调用）里没人检查压力；
2. 摘要请求只给 `max_tokens=800`，思考模型先把预算花在 `reasoning_content` 上、正文为空 →
   `compact_history` 判定失败 → 历史一条没折 → 原始 400 直接把回合打死（日志证据：
   `compaction: summarisation failed (200)`）；
3. 本地 token 估算太乐观（ASCII 4 字符/token、reasoning 打五折）。

**2026-10-26 已修**（`src/agent.cpp`）：迭代循环内加压力检查、思考模型摘要预算 4096 且
「只回 reasoning」时用 4 倍预算重试、估算改 3 字符/token + reasoning 全额 + 硬上限留 10% 余量、
折叠边界对齐到 user 消息、摘要彻底失败时退回丢弃最旧消息。钉住它的测试是
`tests/smoke_compaction_overflow.py`（10/10）。

**踩过的坑**：折叠边界的对齐写错过一格——`messages[keep_from - 1]` 是 user 消息时，代码会把
**那条 user 消息折进摘要**、把没有问题的回答留在窗口里，模型看到的是一个它没问过的回合。
对齐要看 `messages[keep_from]` 本身是不是 user 消息。

### 服务端繁忙（HTTP 529）：等，不是失败

MiniMax 整点高峰会直接拒绝请求：`HTTP 529: 当前为整点高峰时段，服务器短暂繁忙，通常 1-5
分钟内恢复`，body 里是 `{"type":"error","error":{"type":"overloaded_error",…,"http_code":"529"}}`。
同一个请求过一两分钟照样成功——**所以这一轮不该失败，该等**。

原来的重试只有 400ms / 800ms（`llm.cpp` 里的 `400 * (attempt + 1)`），对 529 毫无意义：
一分钟后才是同一堵墙。2026-10-27 改成两套预算：

- **hiccup**（连接断了、502、429）：照旧几百毫秒，重试 `max_retries` 次（默认 2）；
  provider 给了 `Retry-After` 就听它的。
- **overloaded**（529，或错误里带 `overloaded_error` / 「繁忙」/「高峰」）：按分钟退避
  （默认 60s → 120s → 240s，上限 5 分钟/次、10 分钟/次请求），重试 `overload_retries` 次
  （默认 3）。等待可被「停止」打断（每 50ms 查一次 cancel 标志）。

坑与取舍：

- **「繁忙」要认字，不能只看状态码**：有的网关 HTTP 200 + 流里一个 error 事件
  （`http_code` 是字符串 `"529"`）——状态码在错误对象里，`attempt_once` 得把它取出来，
  否则这次失败看起来像普通的 200，直接被当成致命错误。
- **已经吐过内容的请求不重试**：否则 provider 的回答会被贴两遍。
- **等待必须有上限**：`overload_max_total_ms`（默认 10 分钟）兜底，不然 provider 一直忙
  下去就会变成一场没有尽头的等待。
- 等待期间要**告诉用户在等什么**：`agent.cpp` 把 `RetryNotice` 变成一个 `retry` SSE 事件，
  界面显示带倒计时的提示（`web/app.js` 的 `retryNoticeText`）——否则几分钟的空白看起来
  就是卡死了。

设置项：`overload_retries` / `overload_backoff_ms` / `overload_max_backoff_ms` /
`overload_max_total_ms`（`settings:` 里，可按工作区覆盖）。钉住它的测试：
`tests/smoke_overload_retry.py`（14/14）、`tests/ui_retry_notice.mjs`。

### 中断：尽量结束，结束之后还要能继续

用户点「中断」时想要的是「尽快停下来」，但**停下之后不能把会话弄坏**。2026-10-27 之前
这两件事都没做到：

1. `toolkit_exec` 跑的命令**根本停不掉**——`run_command` 只看超时，不看取消标志。
   于是一条 `sleep 60` 让这一轮多活 60 秒，`{"interrupt":true}` 15 秒内等不到就返回
   `409 turn_still_running`。
2. 更要命的是**历史会坏**：工具循环里 `if (out.cancelled) break;` 只给**第一个**没跑的
   调用补了结果，同一批剩下的调用就悬着。悬着的调用 = 下一次请求 provider 直接拒
   （MiniMax：`invalid params, 400 (2013)`，「工具调用没有对应的结果」）。
   `message.cpp` 的 `repair_tool_calls()` 会在**发出去之前**把悬着的调用删掉，所以请求
   不会报错——但会话记录里那一段是残的，模型也不知道自己问过什么。

现在的做法：

- `CommandOptions::cancel`（`std::atomic<bool>*`）：`run_command` 的轮询循环（~30ms 一次）
  看到标志就杀**整个进程组**（SIGTERM → 300ms → SIGKILL），返回 `cancelled`、退出码 130。
  Windows 那边是 `TerminateJobObject`（job object 本来就是为超时准备的）。
- 工具循环**不再提前 break**：被取消的调用照常得到结果（内容是「cancelled by user…」），
  同一批剩下的调用也各自得到一份「没有执行」的结果——这样每个调用都有答案。
- 收尾还有一道保险：`close_dangling_tool_calls()` 扫一遍会话，把**任何**没有答案的调用
  补上（万一还有别的路径留下悬空调用）。补的时候写明「被中断，没有执行」。
- 被中断的工具结果会写清楚「命令被中断，可能只跑了一部分，它写过的东西还在」——
  这不是失败，是停在了半路，下一轮不能当成做完了。
- 界面上：工具行显示「已中断」（方块图标，不是红叉），轨迹徽标也是「已中断」；
  补齐了调用时多一条 `interrupted` 事件。

坑：

- **杀进程组，不是杀进程**：`command.cpp` 的子进程 `setsid()` 自己是组长，所以
  `kill(-pid, …)` 能连它 spawn 的孙子一起收掉；只杀 pid 会留下孤儿在后台跑。
- **别在中断后重发请求**：`repair_tool_calls()` 会静默删掉悬空的调用，看起来「没事」，
  但那是在**掩盖**问题。真正的修复是把结果补回去。
- 测试：`tests/smoke_interrupt.py`（13/13）、`tests/ui_interrupt.mjs`。

### 计划（toolkit_todo）是**这一轮**的脚手架

会话结束了，界面上还挂着一份没做完的 todo 列表——看着像「还有人没干完的活」，其实没人���做它。
所以计划在**每一轮结束时就被关掉**（做完没做完都关）：`session.todos` 清空，没做完的步骤
记进 `session.todo_carry`（会话文件里的一个数组），下一轮一开始把它们接回成这一轮的计划，
跨重启也还在（`fold` 回来时 prompt 里会写「these steps were left open when the previous
turn ended」）。

坑与取舍：

- **`save_todos` 与回合的 `save_session` 抢同一个列表**：回合手里的是自己的副本，别人（浏览器
  点一下、脚本写文件）在这期间改了列表。所以回合结束时算 carry 用的是**磁盘上最新的那份**
  （`Workspace::load_todos`），不是内存里的。
- **`PUT /api/sessions/:id/todos` 在两轮之间改的是 carry**：计划关着的时候列表是空的，改一条
  leftover 就是把计划接回来（`todos` 重新变成活的，carry 清空）。
- 导出的 HTML 与导入走的是「活着的计划，否则用 carry」，所以导出的快照里进度不会丢。

### 并发写状态

`workspace.cpp` 用进程级 `state_mutex()`（recursive，故意 leak）串起所有状态写入，写文件一律
`write_file_atomic`（同目录的 tmp + rename；rename 只在同盘才是原子的，所以 tmp 必须放在目标旁边）。
轨迹 jsonl 是原地刷最后一行，所以 `load_trajectories` 也要拿 `trajectory_file_mutex`。

### Windows 的 ConPTY（网页终端）

- `PROC_THREAD_ATTRIBUTE_PSEUDOCONSOLE` 的值是 **0x20016**（= 22 | INPUT），不是 0x40016；
  用错 `UpdateProcThreadAttribute` 直接失败。
- **必须显式把 `hStdInput/hStdOutput/hStdError` 设成 NULL 并加 `STARTF_USESTDHANDLES`**，否则子进程
  会继承服务端自己的控制台句柄，PowerShell 会把提示符打到服务端控制台上、永远不看 pty
  （`cmd.exe` 却正常，很容易误判成「ConPTY 坏了」）。
- `WindowsApps` 里的 `pwsh.exe` 是**应用执行别名（重解析点）**，它启动的打包应用看不到 ConPTY；
  选默认 shell 时要用 `GetFileAttributesA` 排除 `FILE_ATTRIBUTE_REPARSE_POINT`。
- 子进程退出后 conhost 仍握着输出管道，`PeekNamedPipe` 不会失败——读循环里要额外
  `WaitForSingleObject(process, 0)` 才知道 shell 已经没了。

### CMake 的字符串

`set(a "x" "y")` 会变成 `;` 分隔的**列表**，多行内容要用 `string(CONCAT ...)`。

### 审批闸门不在本仓库

用户看到的「执行」确认框来自**外层 Python 框架**（`tea_agent/tool_approval.py`），本仓库（C++ 这一份）
没有任何审批代码。白名单放在**进程启动目录**的 `.tea_agent_run/approval_allow.json`
（不是工作区！），环境变量 `TEA_APPROVAL_TOKEN` 最稳（会被子进程继承）。

---

## 平台差异

- **Windows**：路径是宽字符（`utf8_to_wide`），没有 fork（用 `_spawn`），终端是 ConPTY；
  符号链接需要 `CreateSymbolicLinkW(..., ALLOW_UNPRIVILEGED_CREATE)`，普通 token 里
  `New-Item -ItemType SymbolicLink` 不传那个标志就一定要管理员。
- **POSIX**：终端是 pty（`posix_openpt` + `fork` + `exec`）；SIGPIPE 的处理在 `net_compat.h`。
- **跨机器开发**：POSIX 那一半在 Windows 上编译不了时，可以用
  `scripts\posix-syntax-check.bat src\shell_posix.cpp`——它用 `scripts/posix_stub/` 的桩头做
  **-fsyntax-only** 解析，只能抓拼写/参数错，**不能代替真机跑**。

---

## 约定

- **一次一件事**：一个 commit 一件事；`chore: bump to X` 单独一个 commit；发版前核对文档里写的
  测试项数。
- **文档跟着代码走**：新增/改动接口 → `docs/api.md`；新增测试 → `docs/testing.md`；
  新增/改名源文件 → `docs/source.md`；改界面 → `docs/using.md`。
- **中文注释解释「为什么」，不是「是什么」**。
- **改文件的换行符按原样**（新文件用 LF，仓库里存 LF）。
- **提交前看 `git status` 的第一列**：工作区里可能有别的会话的改动，别一把 `git add -A`。
- 精确替换大文件不要手改：本地工作区里有 `.tea_agent_run/scripts/agent_edit.py`（按片段精确替换，
  每处必须命中一次）、`patch-block.py`（整体替换一个 JS 函数）、`replace-block.py`（替换两个标记行
  之间的块）。片段文件用 LF 写，脚本会自己保持目标的 CRLF/LF。

---


### 开发流程与文档分层（2026-12-05 落地）

这几条是本仓库「默认开发流程」的约定。来源是对 OpenAI / Anthropic 官方 harness 文章的学习报告（`BV1ChsU6kE2d_学习报告.md`），机制部分在本机实测验证过。

| 层 | 放什么 | 怎么进来 |
| --- | --- | --- |
| 工作区记忆 | 本机特有、跨会话要用的结论 | 按权重注入 |
| ~~`agent.md`~~ | **已删除**（2026-12-19）：工具/路由/文件/面板全部下线 | 经验改记本文件与当日日记页 |
| 本文件 | 项目级约定（跨机器共享） | 在 git 里，按需读 |
| `journal/` | 过程记录（今天做了什么） | 按天一页，按需读 |

- **agent.md 是一份索引，不是一份文档**：一行一条，写清「是什么」+「**细节在哪**」（文件、小节标题、记忆条目）。细节写在被指向的地方；写进 `agent.md` 的段落每轮都要注入一次，等于每轮付钱。指针指向的落点就那几处：本文件（项目级）、workspace memory（本机/部署/通道的事实）、`.tea_agent_run/journal/YYYY-MM-DD.md`（今天做了什么）、`.tea_agent_run/scripts/`（脚本，只记路径）。
- ~~**注入预算是 6000 字节**~~：2026-12-19 起 `agent.md` **不再注入**（整个机制删除）。留着这段是因为它记着一件事：**每轮都注入的东西，每轮都付钱**——26 KB 的文件只有 23% 进过上下文，新写的条目在文件末尾、模型根本没看见。教训搬到本文件和日记页上。
- ~~**磁盘上限 32 KB**~~（同机制删除）。
- **项目级约定只存一份**，就在本文件；各工作区不再留副本。
- **本文件的目录要覆盖全部章节**：以前目录只列了 75 节里的 15 节，80% 的内容从目录进不去。

### 工作区约定汇总（各机器 agent.md 里的项目级部分）

这些条目原本每台机器各存一份在自己的 `.tea_agent_run/agent.md` 里 —— 那是每轮都注入上下文的地方，预算只有 6000 字节（`src/agent.cpp` 的 `kAgentDocPromptBytes`），超出就从**尾部**截断，最新的、最该被看见的反而先没了。现在只存一份在这里：在 git 里，跨机器共享。2026-12-19 起各工作区那份也删了（`agent.md` 机制整体下线），本文件与当天的日记页是新的落点。

- 分叉（fork）：`POST /api/sessions/{sid}/fork {message_index}` + `Workspace::fork_session`；UI 在右侧跳转索引点编号=选中分叉点。回归 `tests/ui_fork.mjs`；预置会话的 UI 测试必须同时写 `sessions/index.json`。
- 「添加工作区」对话框：**目录浏览器是 web UI 自己画的**（`makeDirBrowser()` in `web/app.js`），不画在服务端桌面上、也不依赖浏览器所在机器 ⇒ 面板列的是**服务端**那台机器的目录，路径天然可被后端打开（WSL2 上服务端自然列 `/mnt/c/...`，**不需要任何 Windows→Linux 路径映射**）。服务端接口 `GET /api/dirs?path=`（`src/server_routes_dirs.cpp`，只列子目录、复用现有错误码）。选目录**只填路径框**，还要再点「添加」才登记；成功后**关掉对话框**（`addWorkspace()` 返回 true/false 才知道成没成）。回归 `tests/ui_workspace_add.mjs`。
- ⚠️ **扫源码的两个测试**（`smoke_error_catalog.py` / `smoke_api_docs.py`）在代码瘦身把路由搬出 `src/server.cpp` 之后**扫不全**：只读 server.cpp ⇒ 错误码目录只看到 9 对（实际 69）、api.md 覆盖检查**一个路由都扫不到**（空跑通过）。现已改成扫 `src/server*.cpp` + `src/server_internal.h`；**以后在 `src/server_routes_*.cpp` 里加路由或错误码，这两个测试才算真的在管**。
- 版本真相：版本串只在 `src/version.cpp` 的 `kVersionString`；commit hash 是构建期元数据。**引用版本号的文档**：`docs/{api,build,deploy,source,tea_a2_manual}.md`；README 不出现版本号。改版本的固定动作：`python .tea_agent_run\scripts\bump_version.py <旧> <新>`，**功能与版本分成两个 commit**。
- 启动横幅：`--host 0.0.0.0` 时不打印 127.0.0.1（`env.cpp::local_ipv4_addresses()` + `server.h::reachable_urls()`）。
- 并发：`workspace.cpp` 里 `state_mutex()`（进程级 recursive_mutex，故意 leak）+ 所有状态写入改 `write_file_atomic`（tmp+rename，tmp 放目标旁边才同盘原子）；轨迹 jsonl 原地刷最后一行，`load_trajectories` 也要拿 `trajectory_file_mutex`。回归 `tests/smoke_concurrency.py`。
- 审批闸门不在本仓库：用户看到的「执行」确认框来自外层框架 `C:\Users\Hetin\work\git\tea_agent`（`tool_approval.py`）。放行来源优先级：env `TEA_APPROVAL_TOKEN` ②`<run>/approval_token` ③`<run>/approval_allow.json` ④运行时 toolkit_approve。
- 「没有写权限」多半是工作区围栏（`path escapes the workspace`）；修法：设置页「文件访问范围」切「全局」或 `settings: {allow_outside_workspace: true}`。另有 `WorkspaceEntry` 带 `writable`/`write_error`（`refresh_flags()` 里**真的写一次**才知道）。
- 下载菜单（右上角 → 二级菜单 4 项：「会话」= 一问一答按右侧索引当前那条，「主题」= 整个会话）：服务端 `GET /api/sessions/{sid}/export?scope=turn|topic&detail=brief|full&turn=N`；新渲染在 `src/html_export.cpp::export_conversation_html`。坑：「轮次」按**用户消息**切，turn=0 = 最新一条，越界 404；简版要清掉工具调用；工具输出不进新文件。
- 隧道侧载（a2_broker）：`tunnel/` 是独立 CMake 工程，父工程的 `tea_tunnel_binaries` 目标**不在 ALL 里** → 要 `--target tea_tunnel_binaries`；嵌套工程不继承父工程的编译器。产物只依赖系统 DLL。⚠️ `_WIN32_WINNT` 只能在两个二进制上 target 级加；Windows 的 SOCKET 是 64 位 → 存进 int 报 overflow。
- Android：`src/android_jni.cpp` + `android/`；同一个 agent 编成 APK，默认听 0.0.0.0:8383。Shizuku 在真机上跑通。
- GUI 自动化三条硬规矩：①先抢焦点再打字；②抓屏坐标要标定（PNG 物理像素 2560×1440，view 缩到 1504 宽 → ×1.702）；③用 UIA 验证别靠眼睛猜。
- appstub（Windows 托盘宿主）：按 JSON 配置拉起并看护子进程。坑：①`add_custom_command(TARGET appstub ...)` 必须写在创建该 target 的目录里；②部署要**优雅停止**旧实例（`taskkill` 不带 /F → WM_CLOSE），否则留**幽灵图标**；③托盘图标要手绘 AND 掩码，`CreateIconIndirect` **不复制**位图（建完不能 DeleteObject）；④图标消失时每 30 秒 `NIM_MODIFY` 探一次，失败就 `NIM_ADD` 补回；⑤appstub 没有自更新，换版本靠 `tools\appstub\scripts\deploy.ps1` 或 `.tea_agent_run\scripts\update_appstub.cmd`（会**连带掐掉 agent 和任务队列**，要挑时机且脱离进程树跑）。测托盘菜单：`build_test_appstub.py` 编副本 + `Invoke-CimMethod` 起 + `show-tray-menu.ps1 -Hwnd <句柄>`（句柄在 appstub.log 的 "the tray icon was added (window …)" 那行）。
- SWE-bench-Live/Windows 基准（`bench/`）：本机**没有容器运行时** → 官方镜像跑不了，评测改成**原生**跑。`python bench/sweb.py run|eval|report --jobs N [--gold]`。坑：`proxy.golang.org` 连不上 → `GOPROXY=https://goproxy.cn`；Windows split 的测试名被弄坏 → **连 gold patch 都是 0/6**，必须先跑 gold 才知道哪些实例有效。
- CPython 3.15.2 free-threaded（MinGW）：装在 %LOCALAPPDATA%\Programs\Python\Python315t（用户 PATH 最前 → `python` 指向它）。源码树 `C:\Users\Hetin\build\py315`，MSYS2 在 `C:\Users\Hetin\msys64`。坑：configure 必须 `--host=x86_64-w64-mingw32`；补丁树用 `git merge-file` 三方合并；venv 是 POSIX 布局（bin/、lib/）。
- MQTT 的 zone（operator 账号）：设备用 `--mqtt_oper_name` 报 operator 账号名，broker 按 `mqtt_accounts` 校验（role=operator 且 enabled），查不到落回 zonekey。**broker 在 Windows 上会误杀空闲会话**（SO_RCVTIMEO 回 WSAETIMEDOUT 被 mbedtls 当致命错误）→ 已加 `read_timed_out()`。回归 `tests/smoke_mqtt_zone.py`。
- 远端 192.168.3.75（DESKTOP-C7NIEFK，用户 X1C）：tea_a2.exe 都在 `C:\Windows`，看护是计划任务 `tea_agent_watchdog`（参数读 `C:\ProgramData\tea_agent\mqtt.conf`）。从那台机连 VPS 的 tea_a2 tunnel 信令 TLS 常失败（握手慢）；远端 shell 用 `python .tea_agent_run\scripts\remote_sh.py http://192.168.3.75:8383 "<powershell>"`，传文件用 `remote_file.py get|put`（**8 KB 上限**，大的改远端 PowerShell 原地 patch + `[IO.File]::Replace`）。
- **四层记忆模型**（2026-11-28，借鉴 dsh-world 的分层）：设计基线 `docs/memory-design.md`；P0 已落地——新工具 `toolkit_memory_find` / `toolkit_memory_read` / `toolkit_knowledge_open`，一次查完 L1 会话原文、L2 `.tea_agent_run/journal/YYYY-MM-DD.md`、L3 `.tea_agent_run/knowledge/<slug>.md`、L4 `knowledge/index.md`；回归 `tests/smoke_memory_layers.py`（23 项）。结论层（memory.json 的 v1.2 权重基线）不动。**游标记的是命中本身（时间+ref）不是序号**——列表在读的时候还会长。
- 2026-11-28T12:15:52Z - **四层记忆模型全部落地**（2026-11-28，借鉴 dsh-world 的分层）：设计基线 `docs/memory-design.md`。P0=四层存储 + `toolkit_memory_find`/`toolkit_memory_read`/`toolkit_knowledge_open`（一次查完 L1 会话原文 / L2 `.tea_agent_run/journal/YYYY-MM-DD.md` / L3 `.tea_agent_run/knowledge/<slug>.md` / L4 `knowledge/index.md`）；P0b=**易变块从系统提示词头部挪到上下文尾消息**（role=system，网关不认就折回头部重试）；P0c=压缩只留对话（工具输出不进摘要，摘要后附一行用过的工具）；P1=主题页网页可读/改/删（`/api/workspaces/{id}/knowledge[/slug]`）；P2=日记层（`/api/workspaces/{id}/journal[/date]`，写法写进尾块）。回归：smoke_memory_layers(30) + ui_memory_layers(10) + smoke_memory_weights(45) + e2e(158)。结论层（memory.json 的 v1.2 权重基线）不动。**游标记的是命中本身（时间+ref）不是序号**——列表在读的时候还会长。
- 2026-11-29T10:07:24Z 改了请求的**消息形状**（尾块方案：多一条尾部 system 消息）→ 既有 mock 按**位置**读消息（messages[-1]、第一条 system）就全错（一次就打红 8 个测试：smoke_exec_fence/queue_spec/task_turn_handle 按位置找用户消息，smoke_agent_doc/system_prompt/todo 取第一条 system 当 agent.md）。**mock 一律按 role 读**：用户消息找 role=="user"，尾块找「最后一条且 role==system」。另：文档里写过的功能要当验收项自查（报告指出我漏了「目录块里的日记日期指针」）；报告在 docs/memory-test-report.md，探针 scripts/probe_memory_request_shape.py、复现 scripts/repro_memory_journal_pointer.py（放 scripts/ 不放 .tea_agent_run/，后者被 gitignore 会丢）。
- 2026-11-29T15:13Z **写日记页要按当前本地日期重新算文件名**：nightly 触发器（R1，C++ 后台线程，每天 23:00）自动叫醒写日记后，一个跨天的会话（11-28 19:14 开着的）在 11-29 18:07 那轮把「今天的日记页」又写成了 `journal/2026-11-28.md`——尾块没过期（`journal_pointers` 每轮重算 `out.today = local_date_string(now)`，`build_tail_block` 每轮都调），是**沿用了本会话早先叫过的那个文件名**。教训：写页面前用当前本地日期算 `journal/<date>.md`，别沿用同一会话早先的路径；写完确认「今天」那页确实存在。
- 2026-12-01T15:12Z **nightly 日记触发器漏跑不补**：R1 触发器是 tea_agent 服务端的后台线程（`src/server.cpp` 的 `journal_nightly_loop`/`journal_nightly_check`），到本地 `journal_nightly_hour`（默认 23）就给**当天用过**的工作区发一轮；状态按天记在 `.tea_agent_run/journal_nightly.json` 的 `date` 字段（当天已跑过就跳过，见 `out["skipped"]`）。⚠️ 服务端那个钟点没在位就**没有那一页，而且不补昨天**——`journal/` 里缺一天**不等于**那天没事（2026-11-30 就缺了一页，那天有 11 个 commit 的改动），缺页得去会话轨迹里翻。
- 2026-12-02T11:53:24Z - **cmd 里 `;` 不是命令分隔符，`&` 也不是「后台」**：`;` 后半句被当成前一条命令的参数（实测 `echo hello ; echo WORLD` → `hello ; echo WORLD`）；`A & B` 是「先 A 再 B」。构建要写成**一条 `&&` 串起来的前台命令 + 输出重定向到日志**，事后读日志确认——否则 toolkit_exec 会回 `(no output)`，看起来像被掐了，其实是我把命令写坏了（2026-12-02 连踩两次）。
- **构建后运行中的实例怎么交班**：重链接会让旧实例自己发现「二进制变了」→ `server: draining`（拒新轮次）→ 给在跑的轮次最多 600 s → 旧实例退出、新实例接管端口。**已经在跑的轮次不会立刻被掐断**，但新轮次会被拒（比 agent.md 里旧的说法准）。
- **日记页缺一天先查两件事**：① `agent.log` 里那个钟点有没有 `journal:` 行（每分钟一条的 `journal: no nightly round ...`）；② Windows 事件日志 System id=42/107/1 看机器是不是睡了。2026-11-30 缺页的真正原因是**机器 22:38 休眠到次日 18:48**，服务端整晚不在位，触发器自然没跑（且不补昨天）。
- 装新版：`python sched/release_deploy.py`（从 GitHub release 下载，按本机 arch/platform 落地 tea_a2，sha256 校验，认不出平台就报错停下）。--dry-run 先看计划；--agent-name 改落地名字（包里叫 tea_a2，systemd 单元要 a2；Windows 还得带 .exe）。换掉运行中的文件靠改名让开（`<名字>.prev-<stamp>`），同 `cmake/free-running-exe.cmake`。release 包里只有三个平台目录：`linux_x86_64/`、`linux_aarch64/`、`win_x86_64/`。
- 2026-12-02T12:11:03Z - **MQTT 设备名要全名**：broker 上的注册名是 `<mqtt_name>@<ip>-<mac>`（如 `sunkw_wsl2@172.16.1.219-000000000100`）；`mqtt_cli.py wake/stop/status` 只认全名，短名会报 "device is not online"（2026-12-02 踩过）。
- **起常驻 sidecar 用 `.cmd` 包装**：`Invoke-CimMethod Win32_Process Create` 配 `cmd /c "C:\长路径\exe" --arg ...` 时 **cmd 会剥掉那对引号**，后面的参数跑到引号外面 → 进程一起来就死、日志文件都不生成。改成把命令写进**路径不含空格**的 `.cmd` 再 `cmd.exe /c 那个.cmd` 就好了。⚠️ `Win32_Process Create` 不能重定向输出，要看日志用 `Start-Process -RedirectStandardOutput`（但那样活不过 harness 的进程树清理）。
- **隧道 carry 的是对端 agent 的 HTTP**（设备侧 sidecar 是 `--role agent --target 127.0.0.1:<agent port>` 拉起来的）→ 隧道口的 `http://127.0.0.1:9931/` 就是那台机器的网页 UI，网页终端用 `/api/shell*` 测。
- **网页终端的输出是 base64**（`data_b64`），不是明文 → 断言前先 `base64.b64decode`；否则会误判成「终端坏了」。
- **跨机器判输出别写死英文**：远端可能是中文 locale（`ls` 报「没有那个文件或目录」而不是 "No such file"）→ 按标记/退出码判断，别匹配英文报错串。
- Windows 的 `timeout` 不是 coreutils 那个（`timeout 25 cmd` 报 "Invalid syntax"）。
- 2026-12-02T12:29:30Z - **WinHTTP 的接收超时不是「切片」**：`WinHttpSetTimeouts` 的超时一到就**重置连接**，之后这个 request 句柄再问只会得 12019 (CONNECTION_ERROR)；第一次是 12017 (OPERATION_CANCELLED)。所以**不能**用短接收超时去轮询停止标志（1.10.4 这么干过，让所有超过 1 秒才应答的 provider 变成「HTTP 0」）。正确中断方式：另起线程，置位后 `WinHttpCloseHandle(request)`，挂起调用返回 12017（2026-12-02 修复 a32b726）。
- **「请求失败（HTTP 0）」= 一个字节都没回来**（`llm.cpp`：http_status==0 → transient，「the request never arrived」）。查这个别从 provider 侧查，从传输层查：`agent.log` 里按天统计 `WinHTTP error <code>`，看错误码是哪天开始出现的（对比版本切换时间即可定位回归）。
- **补丁脚本的截断坑（又踩一次，换了个形式）**：`io.open(path,"wb").write(text)` 先把文件截断再 write，若 write 抛异常（比如传了 str 不是 bytes）文件就是 0 字节。正确顺序：读→在内存改完→`encode()`→再开文件写。踩了先 `git checkout -- <file>` 恢复，别慌。
- 2026-12-02T12:35:07Z - **`--target tea_agent` 不会更新 `bin/tea_agent.buildinfo`**：它是独立的 ALL 目标 `tea_build_info`（故意不挂 POST_BUILD，否则不重链接时元数据会停在旧 commit）。只编 tea_agent 时 `generated/tea_agent.buildinfo` 是新的、`bin/` 旁边那份还是旧的 → `--version` 说新版本但 buildinfo 说旧版本/旧 commit。**发版前补一次 `cmake --build build-mingw --target tea_build_info`**。判据：`--version` = 编进去的 kVersionString，buildinfo = 这份二进制来自哪个 commit，两者一起看。
- 2026-12-02T12:40:28Z - **跨机器判文件在不在要看退出码**：`test -e <path>; echo RC=$?`（RC=1 就是没了）。别匹配英文报错串——远端可能中文 locale（`ls` 报「没有那个文件或目录」不是 "No such file"），上轮就是这么误判的（2026-12-02）。
- **隧道文件传输要两端都算 sha256**：上传后让远端自己 `sha256sum` 一遍，再把文件下回来算一遍，三者一致才算过；只看接口回 200 什么也证明不了。网页终端的输出是 base64（`data_b64`），先解再断言。
- 2026-12-03T11:17:17Z 2026-12-03 - cmd 里 `if not exist X mkdir X && <后面的命令>`：那个 `&&` 属于 if 的命令体，条件为假时**整串都不执行**（我以为 mkdir 已存在就直接跳过，结果后面的构建根本没跑，还以为构建输出丢了）→ 别把 `if` 和 `&&` 串在一起，先单独建目录再起命令串。
- 2026-12-03T12:34:51Z 2026-12-03 - **tea_a2 tunnel 的新旧混搭**（1.11.0 的 ssh 改动落在 v1.11.0，不是 v1.10.6；v1.10.4/1.10.5/1.10.6 隧道代码完全相同）：新 a2 + 旧 sidecar（≤1.10.6）**兼容且自动降级**（新 a2 先带 `--a2` 起，旧 sidecar 报 `unknown option '--a2'` → 新 a2 认这个串 → 改用老写法 `--target <a2地址>` 重起，带 a2 不带 ssh，回执 note=sidecar_too_old；老 sidecar 那句措辞自 v1.9.2 起没变，输出仅 3.1 KB 不会被 8 KB 尾缓冲截掉）；旧 a2 + 新 sidecar 兼容（老 a2 总显式给 `--target <地址>`，不进 auto 分支）；但**新 mqtt_cli.py + 旧 a2 不兼容**（新 CLI 每次 wake 都带 target:"auto"，旧 a2 的 do_start 只认「空」或「它自己的地址」→ not_allowed）→ 修法：CLI 在 target=="auto" 时**不带这个字段**（新 a2 把空 target 也读成 auto）。
- **上游 bug：`--target a2` 在 sidecar 里没有分支** → 落进「当主机名拨」→ 拨主机名 "a2"（split_hostport 无冒号 → port 80）→ 隧道起得来但不载字节。而 MQTT 的 do_start 把 args.target=="a2" 映射成拼写 "a2" 传下去，正好踩中。已修（sidecar 加 `raw=="a2"` 分支 → 用 --a2 指的地址）。探针 `.tea_agent_run/scripts/probe_target_a2.py`（真 broker + 两端 sidecar + 假 a2）可复现：`--target a2` FAIL / `--target auto` ok。
- 判据：**别用 `git diff v1.10.5..v1.10.6` 推断「这批改动属于哪个版本」** → 用 `git tag --contains <commit>`。
- cmd 的坑再加两条：`if not exist X mkdir X && <命令串>` 里 `&&` 属于 if 的命令体，条件为假时整串不执行；`for %t in (...) do @(...)` 在 cmd 里会炸 → 循环逻辑写进 .py 文件跑。
- 2026-12-04T12:24:25Z 验证用的构建走 `build-review`（另一个 MinGW build 目录，同一源码同一编译器，增量编 `--target tea_agent`）：build-mingw 的 exe 就是常驻实例，重链接会把它换新重启、掐掉当前这一轮。测试就用 `build-review\bin\tea_agent.exe`。
- 2026-12-05T05:18:53Z 2026-12-05: 问 provider「哪种请求形状会被拒 / reasoning_effort 有没有用」的探针存成 `.tea_agent_run/scripts/probe_provider_shapes.py` 和 `probe_reasoning_effort.py`（读 tea home 的 provider.yaml 取 key，不打印 key）；实测 MiniMax 拒「全是 system 消息」的请求、认 low/medium/high/xhigh/max（off 会 400）。改动用 `build-review` 构建，别动常驻的 `build-mingw` 实例。
- 2026-12-05T06:26:56Z **多行 commit message 走 cmd 会被截断**：`git commit -m "标题\n正文…"` 经 cmd 包装后换行被当命令分隔符 → 正文只剩标题（中文还会被 cmd 当命令报错）。改用 `git commit -F <文件>`（文件用 python 写 UTF-8/LF）；验证用 python 读 `git cat-file commit HEAD`——cmd 直接打印中文行会被吞掉看着像丢内容。

#### 搬回来的项目级条目（2026-12-08 从各工作区的 agent.md 归位）

这些条目在这里各存一份。2026-12-19 起各工作区的 `agent.md` 本身也删了，这里是唯一落点。

- 交叉编译必须 `-DCMAKE_SYSTEM_NAME`（preset），只换编译器不算交叉编译。
- MinGW：必须用 `x86_64-w64-mingw32-g++-posix`（win32 线程模型版 GCC 12 的 `<mutex>` 是空的）；
- aarch64：Linaro 6.5 静态版会炸（pthread_cond_wait）；用 Arm GNU 11.3 静态版（strip 用
- `position:fixed` 的提示框别用 `left`+`max-width`，用 `right`+固定 `width`。深色模式颜色必须是 `:root` 变量。
- 进 JSON 的文本先 `sanitize_utf8()`；provider 给的字节解析前先清洗；`dump_json()` 用 error_handler=replace；
- **程序运行期输出用英文**（用户 2026-11-09 要求）：中文只留文档和注释。
- **改了 printf 的占位符要数一遍**（1.2.5 修的就是这个）。
- 打包 zip 要**在暂存目录里打**，只 strip 暂存副本，先清 `__pycache__`；发版前 `rm -rf release/tmp`。
- ⚠️ **远端装自动升级的脚本必须 `chmod +x`**：少了它 systemd 报 `ExecMainStatus=203`（exec 失败），
- **远端 ssh 用 `bash -c '<整条命令>'` 执行** → `pkill -f "xxx"` 会匹配到**自己那条命令行**并杀掉会话
- **本机 rsync 3.2.7 没有 `--retries/--retry`**（只有 `--partial`/`--timeout`）→ 重试用 shell 循环。
- 后台起的服务会随 shell 死 → `setsid nohup … &`；但**服务要用 systemd 托管**。
- **别在自己身上 restart 自己**：`a2.service`（8383）就是跑着当前这轮的进程，重启 = 掐掉自己（exit 143）。
- **部署别先 stop**：先 `GET /api/chat/turns` 查有没有在跑的轮次 → `mv` 新二进制上去（原子替换，
- 队列的 API 统一信封 `{code,message,request_id,data}`；客户端先问 health 里的 `version`。
- `py36_compat.py` 会重写 `from http.server import …ThreadingHTTPServer` 的导入写法 → 新文件按它的规范形式写。
- **远端偶尔有别的会话推的提交** → 推之前先 `git fetch` + `git rebase origin/main`，别硬推。
- **broker 的中继端口池必须在 49152-65535**（否则启动直接报错退出）⇒ 写测试时别拿临时端口当 relay 池。
- **「端口能连上」不能当 broker 的就绪判据**：本机临时端口区被一堆进程占着监听 → 改成等 broker 自己
- **tea_a2 tunnel 客户端本地端口被占时会打印 `cannot listen on 127.0.0.1:<port>` 但继续跑**，
- 进程名被截断到 15 字符；`git stash push -u` 会把未跟踪文件也收进去。
- **重链接正在运行的二进制不会 ETXTBSY**（ld 先 unlink）→ 旧进程跑旧 inode，新二进制要重启才生效。
- ⚠️ **别整个 sched/ 覆盖**到远端：远端的 sched 可能**比仓库新**（也可能更旧 —— 要 diff 单个文件再传）。
- ⚠️ **旧的二进制不认 `--print-registration`** → 它会**直接起服务**占住 8383 并把 broker 上的注册顶掉。
- ⚠️ `docs/diagrams/` 被 `.git/info/exclude` 排除（配图放 `docs/images/tunnel/`）。
- ⚠️ **改了带 `#ifdef _WIN32` 的代码，四个平台都要编一遍**。
- **精确改大文件：按函数边界替换，别手打长锚点**（2026-12-19 踩了 8 次）：锚点多一个字符就整条不匹配 ⇒ 改用「行号区间」或「花括号深度扫描」定位。⚠️ **行号≠字符偏移**（`len(line)+1` 累加会算错），按行号批改曾把 `web/app.js` 的链式调用改坏。
- **写长文件时同一行容易写两遍** → 改完先过语法：`node --check` / `python -m py_compile`。
- **长命令不要放前台**：前台 Ctrl+C 传不到独立进程组 ⇒ `scripts/start_build.ps1`（`Start-Process -WindowStyle Hidden`），退出码写进 `.tea_agent_run/tmp/*.rc` 后轮询。
- **校验「一组定义还在不在」用编译器当判据**（`nm -C` 比符号），正则统计和深度扫描都会骗人。
- **cmd 没有 heredoc**：`git commit -F - <<EOF` 报 `<< was unexpected` ⇒ 提交信息先写进文件，再 `git commit -F <文件>`；push 可能被用户打断（exit 130），重跑一次即可，不会留半截状态。
- **推之前先 `git fetch` 看 `origin/main` 有没有被别的会话推进**；`main` 是分支祖先时用 `git merge --ff-only`（快进、无冲突）。
- ⚠️ 本机 `~/.ssh/known_hosts` 里可能**没有 github.com 的条目** ⇒ `scripts/trust_github_host_key.py`（从 GitHub 官方文档页取指纹表并交叉核对后再写，别关校验）。


## 模型配置页（设置页的「模型配置」）

参考 deepseek harness 的模型配置界面做的：设置页每个 provider 卡片上多了一个
**「模型配置」**按钮，打开一个对话框，一个模型一行，点开就能改。

改的东西：上下文长度、输出长度、思考强度（off/minimal/low/medium/high/xhigh/max）、
温度、top_p、top_k、频率与存在惩罚、随机种子，外加「能不能用工具 / 思考 / 看图」和备注。
还能加模型、删模型、把某个模型设成默认模型（= `models:` 里的第一个）。

**几个设计决定，别改回去：**

- **「没设」和「设成 0」是两回事。** 每个采样参数都有一个 `has_*` 标志：没设的
  参数**不进请求**——网关不认识的字段会回 400。设成 0 会进请求。
  `ModelInfo` 里的 `has_temperature` / `has_top_p` / `has_top_k` / `has_seed` 就是干这个的。
- **`reasoning_effort` 以前是解析了但从不发出去的**（`agent.cpp` 里
  `request.send_reasoning_effort = false` 写死了）。现在发了，但有三重闸：
  值不是 `auto`、模型自己声明了 `supports_reasoning: true`、全局设置没有更优先的值。
  一个不会思考的模型不该被要求思考。
- **`auto` 的思考强度不发表。** 全局 `settings.reasoning_effort` 是**兜底**：模型自己的
  值是 `auto` 或空的时候才用它。
- **写文件有两个接口，语义不同**：
  `POST /api/providers/{name}/models` = **换掉整个列表**（「更新模型」：问 provider 有哪些模型，
  确认后整份替换）；`PUT /api/providers/{name}/models` = **就地改**（「模型配置」：没提到的
  模型留着、没提到的字段保持原值、`null` 清掉、`remove` 删掉、`default` 挪到第一位）。
  两个都只改这个 provider 的 `models:` 块，别的一个字节都不动。
- **容量能写 `128K` / `1M`**，文件里存的是数字。界面上那两个框是 `type=text` 不是
  `type=number`——数字框写不进 `K` / `M`，浏览器会把值清空。

**踩过的坑：**

- `input.list = 'x'` 在现代浏览器里是**只读 getter**，会抛
  `TypeError: Cannot set property list`。用 `setAttribute('list', …)`。
- 滚动容器（`max-height` + `overflow:auto`）里的 flex 子项会被**压扁**
  （默认 `flex-shrink:1`），展开的行只剩一个标签。写 `flex:none`。
- 行对象（entry）和 DOM 节点是两回事：按钮的回调里改的是 entry 上的字段
  （`entry.removed` / `entry.isDefault`），不是 DOM 节点上的属性。写错了保存时
  一点反应都没有。

钉住它的测试：`tests/smoke_model_config.py`（55 条，含「这些参数真的进了请求」）和
`tests/ui_model_config.mjs`（25 条，浏览器里点一遍）。

---

## 文件页的预览（右边那块）

在左边的目录里点一个文件，右边**立刻**显示它：文本上色、图片直接看、markdown 渲染、
二进制文件说「预览不了」并给一个下载按钮。右上角的「编辑 / 预览」在文本文件上一直可用。

**踩过的坑（这个 bug 藏了很久）：**

`web/index.html` 里 `<div class="files-grid">` 写了两遍。HTML 解析器不报错，它把多出来的
那个 `</div>` 悄悄补到别处，于是**外层 grid 只有一个子元素** → 它落进第一列（280px）→
内层 grid 只剩 0px → 右边那块 `.file-pane` 实际宽度是 **2px**（只剩两条边框）。
表现是：文件能打开、状态栏写着「未修改」、但右边**什么都没有**。

- **教训：改了 HTML 结构，数一遍 div 的开合**（`grep -c '<div'` vs `'</div>'`，或者按缩进
  打印深度）。浏览器的容错机制会把不平衡的标签藏起来，症状出现在几层之外。
- 症状和原因隔得很远的时候，先量一下尺寸：`getBoundingClientRect().width` 直接告诉你
  哪块塌了（这里 764 vs 2）。

**几个决定：**

- **默认是预览，不是编辑。** 点一下文件是「看」，改东西要点「编辑」——文件浏览器的老规矩。
- **没设的语言不瞎猜**：扩展名对不上就纯文本。高亮错了比不高亮难看。
- **大文件不高亮**（> 200 KB）：一屏几十万个 span 会把浏览器拖垮。
- **二进制由服务端说**（`/file` 的 `binary` 字段：头 8 KB 里有 NUL 就算），前端不自己猜。

钉住它的测试：`tests/ui_file_preview.mjs`（19 条，浏览器里点一遍）。

---

## 网页搜索与抓取（provider 级能力）

DeepSeek 的 `POST /v1/tools/{search,fetch}` 不是 OpenAI 标准协议，探测不了，所以**按 provider
声明**（`supports_search` / `supports_fetch`），默认全关——每次成功调用都按次计费
（各 5 元 / 1000 次）。

### 独立的 search provider（0.12.2 起）

`provider.yaml` 顶层多了一个 `search:` 段，指定**哪个 provider 提供 web 工具**：

```yaml
search:
  provider: DeepSeek      # providers: 里的一个名字
  always: false           # true = 所有 web 调用都走它（默认是「回退」）
```

为什么要有它：对话用哪个 provider 和搜索用哪个 provider **通常不是同一个账号**——本地模型
没有联网能力，而搜索要花钱。以前只能把能力挂在对话用的 provider 上，等于把两件事绑死。

- 解析与生效：`AppConfig::resolve_web_tool()`（config.cpp）——**本轮 provider 自己能搜就先用它**
  （便宜、同一套凭据），不能搜才走 `search:` 段；`always: true` 反过来。
- 工具表：`ToolRegistry::openai_tools()` 多收一个 `AppConfig*`，两个 web 工具在
  「本轮 provider 能」**或**「search provider 能（有 key）」时才出现。
- 调用：`tool_search` / `tool_fetch` 走解析出来的那个 provider——URL、key、端点路径全跟着换，
  工具结果 meta 里记 `provider`。
- 段写错（provider 不存在 / 没有 api_key）→ 启动时 WARN + 横幅 `Search : X (unusable: …)`，
  `/api/providers` 的 `search_provider.error` 里也有；web 工具保持关闭。

### 坑

- `search:` 段是**全局**的（一个文件一份），所以「不支持搜索的 provider 不给工具」这种断言
  只能在**单独的 agent 实例**里测——`tests/smoke_web_tools.py` 为此起了第二个 agent。
- 测「请求到底是谁应的」时，mock 要能分辨来源：两个 mock 端口，records 里记 port、
  chat 记录里塞 `_auth`/`_port`。

---

---

## 工作区搜索（0.17.0）：完全字符串匹配

在**工作区里**搜文件名和文件内容。三处共用同一套核心（`Workspace::search()`，
`src/workspace.cpp`）：

| 位置 | 入口 |
| --- | --- |
| 网页「文件」页的搜索框 | `GET /api/workspaces/{id}/search`（`src/server.cpp`） |
| agent 的工具 | `toolkit_workspace_search`（`src/tools.cpp`） |
| 脚本 | 同一个 HTTP 接口（`docs/api.md` 有字段表） |

### 语义：**完全字符串匹配**，没有别的花样

查询串**按原样逐字节比较**——不是正则、不是通配符、不是模糊匹配。查 `.*` 找的是字面量
`.*`。`exact=1` 是「完全匹配」：路径（或文件名）必须整串相等，内容则是整行相等。
默认大小写不敏感，**只折 ASCII 大写**（折非 ASCII 需要 locale，折错比不折更糟）。

这是刻意的取舍：搜索是给人用的，猜错意图比找不到更让人火大；正则和模糊以后想加再加，
现在先把「完全匹配」这一档做扎实。

### 坑（改这个功能前先看）

- **走查必须有上限，而且上限要说出来**：最多访问 10000 个文件、深度 12、单次读 32 MB 文本、
  单文件 > 2 MB 只搜文件名、二进制文件不搜内容。撞到上限时 `truncated` / `files_skipped`
  为 true，界面和工具输出都要写明「还有更多」——**结果不完整时不能装作这就是全部**。
- **不能走出工作区**：`path=` 参数要过 `resolve_path()` + `path_is_within(root_)`，
  越界直接不搜（不是报错，是空结果）。
- **`.tea_agent_run` / `node_modules` / `.git` 不参与搜索**：里面全是会话、日志和依赖，
  搜它们只会把真结果淹掉。（2026-12-19：agent.md 机制删除，agent 的经验改记本文件与日记页。）
- **二进制判定**：先看扩展名（省得把 40 MB 视频读进内存），再看内容前 8 KB 里有没有 NUL。
- **改完 `web/` 要重建二进制**，Web UI 是构建期嵌进去的（见本文件开头第 1 条）。
- 测试：`tests/smoke_workspace_search.py`（28 项，含工具那一半）、
  `tests/ui_workspace_search.mjs`（浏览器那一半：输入框、结果、点开文件、完全匹配、返回目录）。

---

---

## 历史搜索（0.17.0，对话 + 轨迹）：`toolkit_history_search`

搜「这个工作区里发生过什么」：会话标题、说过的话、想过的、模型调用过的工具，以及
**轨迹**（命令的输出在那里）。跟「搜文件」是两回事，两套核心、各自一个接口：

| 搜什么 | 核心 | 接口 | 界面入口 |
| --- | --- | --- | --- |
| 文件名 + 文件内容 | `Workspace::search()` | `GET /api/workspaces/{id}/search` | 「文件」页的搜索框 |
| 历史对话 + 轨迹 | `Workspace::search_history()` | `GET /api/workspaces/{id}/sessions/search` | 侧栏「会话」下面的搜索框 |

### 坑

- **会话的内容在会话文件里，不在 index.json 里**。`list_sessions()` 走 index.json 时只有
  标题和时间；搜内容必须**逐个读 `<run_dir>/sessions/<id>.json`**（`load_session()`）。
  所以这个搜索是 O(会话数 × 会话大小)，必须卡上限：最多 200 个会话、单会话 > 4 MB
  只读标题、每会话最多 5 条片段。撞到上限时 `truncated` / `sessions_skipped` 为 true，
  界面和工具输出都要说「还有更多」——**结果不完整时不能装作这就是全部**。
- **轨迹是命令输出的所在地**：会话文件里有 tool 消息（工具的输出），轨迹里另外记了
  **工具名 + 原始参数 + 输出**（每轮一行 jsonl，`<run_dir>/trajectories/<id>.jsonl`）。
  只在命令输出里出现过的词，靠搜轨迹才找得到。
- **`num()` 只认 number**（`web/app.js`）：`dataset.mid` 是字符串，`num()` 会把它变成 0。
  从搜索结果跳到某条消息时要用 `parseInt` 自己解析，否则永远落在最后一条用户消息上。
- **助手消息没有 id**：只有用户消息有 `data-mid`。所以「跳到命中的那一条」落在**它之前
  最近的一条用户消息**上（那正是这一轮的开头），再给它加一个 `.hit` 类闪一下。
- 改完 `web/` 要重建二进制（Web UI 是构建期嵌进去的）。
- 测试：`tests/smoke_history_search.py`（31 项，含工具那一半）、
  `tests/ui_history_search.mjs`（浏览器那一半：结果、标粗、跳到落点、Esc 返回）。

---

## 工作区包：把一个工作区搬到另一台设备

一个**工作区包**是一个 zip：主题（会话）+ 每轮的轨迹 + 贴过的图片 + 记忆（2026-12-19 起不含 `agent.md`）。
拷到另一台设备上导入，那边就多出这些主题，**id 不变**（主题链接还是原来那个）。

**两条路，同一个格式**：

| 路 | 在哪 | 适合 |
| --- | --- | --- |
| 服务端 | `GET /api/workspaces/{id}/bundle` + `POST …/bundle/import`（界面上的两个按钮） | 已经跑新版本的设备 |
| 独立工具 | `tools/workspace_bundle.py`（纯标准库，设备上有 Python 就行） | 设备上还没升级，或者要脚本化 |

工具导出的包服务端能导入，服务端导出的包工具能导入——这一点由
`tests/smoke_workspace_bundle_tool.py` 钉住（两个方向都试）。

### 冲突一律保留本地

本地已经有的主题、轨迹、记忆条目**都不动**，报告里说清留了哪些。所以同一个包导入两次，
第二次什么也不会变；把 A 设备的主题搬进 B 设备，B 设备自己的同名主题还在。

### 坑（写的时候踩到的）

- ~~**新工作区的 `agent.md` 不是「没有」，是「空模板」**~~（2026-12-19 机制删除，以下作废）：`Workspace::open()` 会建一个带
  标题的空文件。所以「本地已有 → 保留本地」这条规则会把**导入的那份永远挡掉**。
  办法：本地那份还是模板时（`agent_doc_is_pristine()`）就替换它——模板里什么都没说，
  替换不丢东西。
  （2026-12-19：整个 `agent.md` 机制下线，以上两条不再适用。）
- **图片存的是路径，不是字节**：消息里存 `.tea_agent_run/artifacts/images/img_x.png`，
  字节在运行时目录里。所以包里图片要**单独**装，导入时还要把路径**改写**成本机的位置
  （运行目录不在工作区里时路径是绝对路径，两台机器当然不一样）。改不动的时候（本地已有
  同名但内容不同的图）另存一个名字，两张都在。
- **会话文件是逐字节还原的**：不改写图片路径时，导入的文件与导出的**一个字节都不差**
  （写原文，不重新序列化）。测试就是这么钉的。
- **侧栏索引要一起更新**：会话列表读的是 `sessions/index.json`，不是目录。导入完不更新
  索引，主题就「在那里但看不见」。
- **miniz 这个版本没有 `MZ_INVALID_INDEX`**：`mz_zip_reader_locate_file` 找不到时返回
  **-1**（`int`，不是 `mz_uint`）。
- **轨迹文件名是 `<id>.jsonl`**，不是 `.json`——按会话文件那样取 id 会取到空串，
  轨迹就一个也导不进去。
- **工具的 `--json` 要能放在子命令后面**：`argparse` 里子命令的 `--json` 用
  `default=argparse.SUPPRESS`，否则它会把主解析器已经定的值重置成 False。

---

## 语音输入（SenseVoiceSmall）

界面上的麦克风按钮：录音 → 转写 → **文字填进输入框**（不自动发，转写会错）。

### 分工

| 谁 | 干什么 |
| --- | --- |
| 浏览器（`web/app.js`） | 录音、解码成 PCM、重采样到 16 kHz 单声道、编码成 WAV、POST |
| agent（`src/asr.cpp`） | 把 WAV 转成 `multipart/form-data`，转发给转写服务，取回 `text` |
| 转写服务（`sched/asr_server.py`） | 真的跑模型（sherpa-onnx + SenseVoiceSmall int8 ONNX） |

**为什么模型不在 C++ 里面**：sherpa-onnx 要拖进 onnxruntime（十几 MB），还要拖
tokens 和 240 MB 的模型文件——这个项目的规矩是「一个文件丢上设备就能跑」。所以模型
跑在**同机的一个小服务**里（`sched/` 里的 Python 伴生件，和任务队列一个位置），
agent 只当通道。

### 协议

`asr:` 段（provider.yaml 顶层，仿 `search:` 段）说服务在哪：

```yaml
asr:
  url: http://127.0.0.1:8284
  model: sense-voice
  api_key: sk-...        # 可选
  timeout_ms: 30000
```

接口用 OpenAI 的转写那套：`POST <url>/v1/audio/transcriptions`，multipart，
答 `{"text": "..."}`。所以**任何** OpenAI 兼容的服务都能换上去（云上的也行），
本地那个只是默认选项。

agent 自己的两个接口：`GET /api/asr/status`（配了没）和 `POST /api/asr/transcribe`
（请求体是原始 WAV 字节）。

### 整段，不是流式（做「伪实时」之前先读这段）

现在这套是**整段识别**：浏览器把整段 WAV 一次性 POST，服务端一次
`accept_waveform` + 一次 `decode_stream`，返回一个 `{"text": ...}`。

**SenseVoice 在 sherpa-onnx 里没有流式形态**：`OnlineRecognizer` 的 factory 只有
`from_nemo_ctc / from_paraformer / from_t_one_ctc / from_transducer / from_wenet_ctc /
from_zipformer2_ctc`——**没有 `from_sense_voice`**。所以用 sherpa 跑 SenseVoice
**只有整段这一种可能**，「边说边出字」得靠别的办法。

延迟不是问题（int8 实测，比实时快 **30 倍**：10 秒音频 → 0.325 秒）：

```
 1 s -> 0.046 s (21.5x)   5 s -> 0.168 s (29.7x)   10 s -> 0.325 s (30.8x)
```

整段的等待 = 说话时间 + 0.1~0.5 秒。

**要做「伪实时」的话**（分块累加重解码：每 1 秒重发已录的音频，服务端对累计音频
重新整段识别，返回最新文本）：

- 模型代价很小：15 次增量重解码，模型总耗时 3.9 秒（比实时便宜 10 倍以上），CPU 吃得下。
- **协议要变**：`POST /v1/audio/transcriptions` 现在是一次性契约，伪实时需要会话式接口
  （带 session id 的 partial 端点，或 chunked multipart）。
- 副作用：中间结果是「未完句」的猜测，文字会跳变（`系.` → `开饭时间。` →
  `开饭时间早上9点。` → …）。做草稿输入其实整段更合适（一次拿到正确完整的句子）。

交互现在也是**点一下开始/再点一下结束**（toggle），不是按住-松开；按住式要改
`pointerdown`/`pointerup` 代替 `click`。

### 坑

- **浏览器只在安全上下文里给麦克风**（https 或 localhost）。`http://192.168.x.x` 上
  `navigator.mediaDevices` 是 undefined，按钮因此不出现——**这是浏览器的规矩**，
  不是代码的 bug。测试里用 `http://127.0.0.1` 绕开。
- **MediaRecorder 给的是 webm/opus**，模型要 PCM。所以浏览器里要 `decodeAudioData`
  解回采样点、重采样到 16 kHz、再自己拼 44 字节 WAV 头。**服务端不做这个转换**
  （C++ 里塞一个音频库不值得）。
- **浏览器测试里的假麦克风**：容器里没有声卡，`getUserMedia` 会失败。用 Chrome 的
  `--use-fake-device-for-media-stream`（+ `--use-fake-ui-for-media-stream` 自动放行
  权限），它给一段合成的音调，**是真的音频**，`decodeAudioData` 能解。
  标志加在 `tests/chrome_pool.mjs` 和 `scripts/test-all.sh` 里。
  踩过的坑：自己用 `AudioContext` + 振荡器造流，**AudioContext 是挂起的**（没有
  用户手势），录出来只有 110 字节的头，解码直接 `EncodingError`——别自己造流。
- **侧车服务只听 127.0.0.1**：录音不该在没有认证的情况下暴露给局域网。
- **`sched/` 里其他文件都是纯标准库**，`asr_server.py` 是唯一的例外（它要
  `pip install sherpa-onnx` 才能真的跑推理）——因为它做的是真的神经网络推理。
- 模型从 ModelScope 拉（`fengge2024/sherpa-onnx-sense-voice-zh-en-ja-ko-yue-2024-07-17`），
  HuggingFace 那份是备选。int8 模型 239 MB，tokens.txt 316 KB。

---

## MCP（Model Context Protocol）：agent 当客户端

`provider.yaml` 顶层 `mcp:` 段里配一组**独立的程序**，agent 把它们启动起来、用 stdio 上的
JSON-RPC 跟它们说话，它们提供的工具就并进模型的工具表（`mcp__<服务器>__<工具>`）。

### 配置在**自己的文件**里

`mcp.yaml`，和 provider.yaml 同目录（`--config` 指到哪，它就在哪旁边）。
provider.yaml 装的是 API key，`mcp.yaml` 装的是「给模型装新手」的程序——两回事，
也不该互相牵扯。provider.yaml 里如果还留着旧的 `mcp:` 段，**不再被读**，只留一条警告
（`AppConfig::reload_mcp()`）。

### 分工

| 谁 | 干什么 |
| --- | --- |
| `src/config.cpp` | 读 `mcp.yaml`（`servers:` 可以是映射也可以是列表）；`AppConfig::reload_mcp()` |
| `src/server.cpp` | `POST /api/mcp/refresh` 会**先重新读一遍文件**再重连（改完文件点一下刷新就行）；文件坏了 → 400，正在跑的服务器不受影响 |
| `src/mcp.cpp` | 起进程、握手（initialize → notifications/initialized → tools/list）、调工具（tools/call） |
| `src/tools.cpp` | 把 MCP 工具并进 `openai_tools()`，`mcp__` 开头的调用分发给 MCP 注册表 |
| `src/server.cpp` | `/api/mcp/servers`、`/api/mcp/refresh`、`/api/mcp/servers/{n}/call` |

### 协议（stdio）

每条消息**一行 JSON**（MCP 的 stdio 传输不是 LSP 那种 `Content-Length:` 帧——但客户端
顺手也认那种帧）。握手固定四步：`initialize` → `notifications/initialized` → `tools/list`
→ `tools/call`。协议版本默认要 `2024-11-05`（.NET 的 ModelContextProtocol 0.3.0-preview.3
认这个）；服务器嫌版本老会报错，客户端会自动换 `2025-06-18` / `2025-03-26` 再试。

`tools/call` 的回答里 `content` 是内容块：`text` / `image`（base64）/ `resource`。
**图片会存进工作区并附在对话里**（跟 `toolkit_load_image` 一样），所以模型得声明
`supports_vision: true` 才看得到。

### 坑（写的时候踩到的）

- **服务器是按需启动的，但工具表是每轮现算的**：`openai_tools()` 会去连接服务器，
  所以**启动横幅不能带 MCP 工具**（否则一个连不上的服务器会把启动拖慢 20 秒）。
  `openai_tools(..., include_mcp=false)` 就是给横幅用的。
- **连不上的服务器一分钟内不重试**（`retry_after_ms`）：不然每一轮都要等它握手超时。
- **服务器发来的请求（sampling / roots）要回「方法未实现」**：不回的话服务器会一直等
  一个不会来的答案（.NET SDK 会卡住）。
- **读管道和关管道有顺序**：先杀进程（管道到头 → 读线程退出），**再 join 读线程**，
  **最后**关句柄。反过来做就是在另一个线程阻塞的句柄上关句柄（句柄值会被复用）。
- **函数名有 64 字符上限**（OpenAI 兼容）：`mcp__<服务器>__<工具>` 超了就截断加哈希。
- **配置文件坏了不能拖垮正在跑的东西**：`reload_mcp()` 解析失败时**保留旧配置**并返回
  错误，`/api/mcp/refresh` 因此返回 400 而不是把服务器全停了。
- **Windows 上 `python3` 是 Microsoft Store 的占位符**（见上面第 6 条）——测试脚本里用
  `sys.executable` 才靠谱。
- **`CreateProcessW` 传了环境块就必须带 `CREATE_UNICODE_ENVIRONMENT`**：环境块是按 UTF-16
  拼的，不带这个 flag 时 Windows 当成 ANSI 读，spawn 直接失败，报
  「Windows error 87: 参数错误」（error 87 = ERROR_INVALID_PARAMETER）。
- **YAML 里的 Windows 路径要用单引号**：`"C:\Tools\x.exe"`（双引号 + 双反斜杠）或者
  `'C:\Tools\x.exe'`（单引号更省心）。写成 `"C:\Tools"` 里的单反斜杠会被 YAML 当成转义
  序列（`\T` 是合法转义，`\m` 不是）→ 整个配置解析失败。

### 联调（Windows 上的 uiautomation-mcp）

`uiautomation-mcp` 是 .NET 写的 Windows UI Automation 服务器，只能在 Windows 上跑。
本机（wsl2）验不了它，所以仓库里给了两个 PowerShell 脚本：

- `scripts\mcp_probe.ps1`——**不经过 agent** 直接跟服务器说话（判断「服务器本身有没有问题」）
- `scripts\mcp-check.ps1`——查正在跑的 agent 的 MCP 状态、调一个工具

另外注意：**UI Automation 需要交互式桌面会话**（不能把 agent 跑成 session 0 的服务）。

### 测试

`tests/mock_mcp_server.py` 是一个假的 MCP 服务器（echo / add / picture 三个工具，
还能 `--crash` / `--garbage` 模拟坏掉的服务器）。`tests/smoke_mcp.py` 用它钉住整条链，
`tests/ui_mcp.mjs` 钉住设置页上的那张卡。

### 怎么在 wsl2 里验 Windows 的代码路径

WSL2 能直接跑 Windows 的 exe（互操作），所以**不用切到 Windows 就能验 Windows 那条路**：

```bash
# Windows 侧的程序和文件放在 /mnt/c 下
cd /mnt/c/temp/teatest
cp build-win64/bin/tea_agent.exe .
./tea_agent.exe --config 'C:\temp\teatest\provider.yaml' --port 8391 --workspace 'C:\temp\teatest\ws'
# 进程 cwd 是 UNC 路径 → Windows 程序看不到相对路径，参数一律写 Windows 绝对路径
```

- WSL → Windows 的 HTTP：Windows 侧监听 127.0.0.1，WSL 里 `curl 127.0.0.1:端口` 就能通。
- Windows → WSL 的 HTTP：WSL 里的服务要 `--host 0.0.0.0`（默认只听 127.0.0.1，Windows
  那边连不上），地址用 `hostname -I` 里的地址。
- **后台起的东西会随 shell 一起死**：要用 `setsid nohup ... &`；不然「curl 连不上」
  其实是对面进程已经没了。
- Windows 上没有 Python/Node 时，mock 服务器可以写成 **PowerShell**（`[Console]::In.ReadLine()`
  读行、`[Console]::Out.WriteLine()` 写行，记得 `[Console]::OutputEncoding = UTF8`）。

---

## Router 与 Watchdog（2026-11-01 落地，M0~M5 全做完）

DeepSeek Harness 团队 2026-10-31 发了《Super-agent 设计探索》，里面有两个角色我们原来
**完全没有**：把人和任务连起来的 **Router**（全局上下文 + 分派 + 对外说话），和在外面盯着
Worker 的 **Watchdog**（外部控制回路）。现在都落地了：
**触发器入口**（`sched/triggers.py`）、**Router**（`sched/router.py`）、**看门狗**
（`sched/watchdog.py`），使用文档在 [docs/router-watchdog.md](docs/router-watchdog.md)。

改这块时记住这几件事：

1. **Watchdog 默认不动手**。默认动作只有 escalate（告警），`--auto` 才允许 fail / retry，
   而且每次动作都写审计。误杀一个正在跑的长任务，代价比晚发现大得多。
   判「卡住」要**双阈值**：`updated_at` 过了 **且** `progress` 没变——只看时间会误杀正在
   慢慢干活的任务。
2. **别动 agent 内核**。Worker 还是现在这个 agent、session 还是隔离的；Router 和 Watchdog
   都在**外面**。Watchdog 必须是**独立进程**：它要是跑在 agent 里，一个卡死的 Worker 就能
   把它一起关掉。
3. **线索的记录由队列写，router 只做「要判断或要花钱」的事**（收拢摘要、说话）。
   这样 router 挂了线索照样记——只是没人收拢、没人说话。
4. **模型只产建议，不动手**：看门狗问模型「跑偏了没有」，模型说跑偏也只是**说一声**，
   动作仍然由规则决定。

可以复用的零件（别重写）：`sched/channel.py` 的 `Queue`（队列 API 客户端）、
agent 的 `POST /api/llm/chat`（一次模型调用，判读用）、agent 的
`GET /api/sessions/{id}/trajectory`（轨迹，判「跑偏了没有」用）、队列记录里已有的
`updated_at` / `progress` / `note`、机群 `run_job()` 的金丝雀+验证+回滚。

---

## 机群（多级协同）

学校场景：一台服务器 + 40 台设备，服务器和设备上都跑 `a2.service`。

### 三条下发的路子（别混用）

| 路子 | 通道 | 模型在哪 | 用在哪 |
| --- | --- | --- | --- |
| 确定性 | 服务器 → 设备 `POST /api/exec` | 不在 | 采集、升级、重启 |
| 机群编排 | 服务器 a2 → `toolkit_fleet` → 机群服务 → 设备 | 在服务器 | 「把 3 号机房升一下」 |
| 认知 | 机群服务 → 设备 `POST /api/chat` | **在设备** | 「这台机器不亮了，查查」 |

日常运维**不进模型**：40 台设备一次采集就是 40 次模型调用，慢、贵、还不确定。

### 设备侧新增

- `GET /api/status` —— 结构化快照（版本、运行时长、系统、CPU、内存、磁盘、工作区数）。
- `POST /api/exec` —— 跑一条命令，**不经过模型**，复用 `command.cpp` 的 `run_command`。
- `--api-token` / `TEA_AGENT_API_TOKEN` —— 机群通道的令牌。**没配令牌时 `/api/exec`
  根本不存在（404）**，默认安装不多出任何新的攻击面；配了就要带
  `Authorization: Bearer <token>`（或 `X-Api-Token`），比对是常数时间的。
  `/api/status` 是只读的，没令牌时也能读。

### 服务器侧新增（`sched/`，纯标准库）

- `sched/fleet.py` —— 机群引擎：台账、并发采集、批量作业（灰度/分批/失败阈值/回滚/校验）、
  审计日志、每日快照与日报。
- `sched/fleet_server.py` —— 把引擎变成 HTTP API，供服务器级 a2（`toolkit_fleet`）、
  机器人和定时任务调用。

### 坑（写的时候踩到的）

- **argparse 的 `dest` 会被子命令的同名选项覆盖**：`add_subparsers(dest="command")` 遇上
  `exec --command` 时，`args.command` 变成了选项的值（"echo"），程序以为没给子命令，
  只会打印帮助。子命令名要另起一个名字（`dest="subcommand"`）。
- **两个令牌是两回事**：「谁能调用机群服务」和「机群服务拿什么去访问设备」是**两个**
  秘密。合成一个的时候，机群服务会拿着自己的令牌去访问设备，设备全部 401，作业全挂。
  现在是 `--token` / `--device-token` 两个参数、两个文件。
- **模型接口默认是流式的**：mock provider 返回普通 JSON 的话，`/v1/chat/completions`
  的回答会被当成空流，工具调用根本不会发生。mock 要吐 `data: {...}` 的 SSE 块。
- **JSON schema 里的引号**：工具的 description 里写 `{"room": "A"}` 会让整个 schema
  解析失败，而且是在 ToolRegistry 构造函数里炸——agent 启动即死。描述里别写裸引号。

### 约定

- 批量作业**先金丝雀后全量**：金丝雀失败就别动其余设备。
- 升级**必须带回滚命令**；没有回滚的升级等于没有回滚。
- 采集**一台设备不回答只是一行错误**，不能拖垮其他 39 台（并发 + 逐台兜住异常）。
- 审计日志**只追加**，一行一个 JSON 对象。

---

## 跨设备（原「级联」）：一台 tea_a2 驱动另一台

**不用新协议。** HTTP/SSE 本来就是总线（`POST /api/chat` = 一台 agent 的完整入口）。

### 现在是什么（1.9.3 起）

对端就是**一个普通 HTTP 端点**，控制端在 `toolkit_exec` 里 curl 它：

| 路由 | 干什么 |
| --- | --- |
| `POST /api/chat?s=<会话>` | 跑对端自己的 agent loop（SSE） |
| `GET /api/chat/turn?s=` / `POST /api/chat/stop?s=` | 查/停那一轮 |
| `GET /api/status` / `POST /api/exec` | 要 `--api-token`（没配时这两条路由**不存在**） |

会话寻址 `?s=` 就是网页主题链接那个短写法（`query_session_id()`），body 里的
`session_id` 优先。

**删掉的东西**（别再往回加）：
- `toolkit_peer`（工具、注册、`ToolRegistry::timeout_ms` 分支、`PeerConfig`/`parse_peers`、
  `peer_*` 那一整段辅助函数）；
- `/api/peer/*` 镜像（pre_route 里那个改 `req.path` 的 handler）；
- settings 的 `peers:` 段（没人读了；留着只会让 `pan_sync`、tunnel 文档继续引用它）。

### 防环（X-A2-Chain）

两个 a2 互相驱动时 A→A、A→B→A 会串成环：每跳占一条 SSE 线程（32/128），一直烧 token。
现在每个请求带**链**：

- 响应头 `X-A2-Instance: i_<12hex>`（`util.cpp::a2_instance_id()`，进程启动生成）+
  `X-A2-Chain`（收到的链 + 自己）；
- 请求头 `X-A2-Chain` 里**出现本实例** → pre_route 直接 `409 loop_detected`
  （错误目录里那条），连路由都不进；
- 链长度 ≥ `kMaxChainDepth`（8）也按环拒绝；
- `toolkit_exec` 给每条命令注入 `TEA_A2_INSTANCE` / `TEA_A2_CHAIN`
  （`CommandOptions::env` → 写进生成的脚本：sh `export`、cmd `set`、ps `$env:`），
  系统提示里那行告诉模型 curl 时带 `-H "X-A2-Chain: $TEA_A2_CHAIN"`。

### 坑

- **环境变量不是进程级注入，是写进脚本**：Windows 的 `CreateProcess` 要整块环境，写进
  脚本最简单，三种 shell 各自一行就够（`command.cpp::env_line()`）。
- **pre_route 只能有一个**（cpp-httplib 单 hook）：请求 id、链头、`/api/peer` 的 404
  都在同一个函数里，加东西别另外注册一个 handler。
- **`/api/peer` 现在只回 404 指路**：旧脚本靠这条消息知道该换成普通路由；别删。
- **链只在请求里传递**：模型不带这个头，链就断（长度上限是兜底）。所以系统提示里那行
  是功能的一部分，不是注释。
- 测试：`tests/smoke_peer.py`（28 项）——链头、A→A/A→B→A 拒绝、`TEA_A2_CHAIN` 注入、
  两台真 agent 端到端。

### 约定

- **确定性的事别烧模型**：`POST /api/exec` 跑一条命令就完事（要 token）。
- **结果里要带对端干了什么**：`POST /api/chat` 的 SSE 帧里有 `tool_call`/`tool_result`，
  上层模型看到的不只是对端的一句话。
- **长任务（自检等）用 `async:true` + 轮询 `/api/turns/<turn_id>`**，不要用一条 SSE 撑到
  任务结束：A 自己的轮次要能接着收用户消息（系统提示里那段 playbook 就是教模型这么做的）。
- **`POST /api/chat` 认 `workspace`（name / path / id）与 `title`**：`workspace` 由设备从
  自己的 registry 解析（用户说的是「工作区 video_analyse」而不是 `ws_…`）；`title` 给新
  会话命名（如 `自检`），202 回答里回显。停用 `/api/turns/<id>/stop`（或 `/api/chat/stop`），
  插话用 `/api/chat`（同 `session_id` + `insert: now/after`）或 `/api/chat/queue`。
- **A 的决策**：B 的一轮结束只是输入，A 自己读 `result` 判断是否继续，带同一 `session_id`
  再 `POST /api/chat`（`async:true`）发下一条指令并轮询新的 `turn_id`，直到目标达成或确需
  用户拍板（系统提示里的 playbook 明说了「不要每一跳都等用户」）。
- 回归：`tests/smoke_peer.py`（含按名字解析工作区 + title + async 轮询 + 插话 + 停止 +
  A 自主续发下一步指令）。

---

## 机制层与策略层：a2 与 a2_task 的分工（2026-11-04 评估）

一份对 8282 上 a2 0.18.5 的接口评估（`~/Downloads/tea_a2-8282-mechanism-gaps.md`）问的是
「a2 能不能当机制层」。我们的答案是：**能，而且两层早就天然成型了**——
a2 = 通道（回合、工具、文件、轨迹），a2_task = 队列（什么时候干、干哪件、要不要问人）。
完整评估与扩展清单在 [docs/mechanism-strategy.md](docs/mechanism-strategy.md)。

改这两块之前先记住四件事：

1. **先定前提**：a2_task 与 a2 **同机同用户**——它能 `os.system`、能直接写工作区文件，
   所以 a2 的围栏**对策略层没有强制力**。要么承认 a2 是「记账 + 审计的执行器」
   （围栏约束的是**模型**，推荐），要么把策略层关进容器/换用户（那是一次架构改造，不是加接口）。
2. **a2 的回合循环没有上界**：`src/agent.cpp:1308` 是 `for (int iteration = 0; ; ++iteration)`。
   `agent.cpp:2089` 那句「迭代上限」的注释是**误导**——真正的自动停止是「同样的输出连着 3 次」。
   任何"跑一轮最多花多少"的需求，现在都得由机制层加硬上限（`limits`），别靠客户端超时。
3. **任务与轨迹现在是断的**：`src/trajectory.cpp` 不记 `task_id`；队列的 `_consume()` 在
   `done` 帧里只取 `content`，把 `trajectory_id` / `usage` / `metrics` 全丢了。
   所以看门狗只能去猜"最近两轮"（`sched/watchdog.py:315`）。
   **补 `task_id` 进轨迹 + 队列记 `turn_id`/`usage` 是最便宜的两处改动。**
4. **围栏漏了命令工具**：`allow_paths` 只管文件工具，`toolkit_exec` 完全不受限
   （`docs/tasks.md` 里写明了）。给任务开的「额外目录」授权，对能执行任意命令的模型形同虚设。

下一步的三步（句柄 → 幂等/能力 → 审批/围栏）与验收标准都在那份文档里。

### 2026-11-04：回合句柄 + 异步提交（M1，0.19.0）

机制层现在有**句柄**了：调用方可以把一轮交出去，然后走开。

- `POST /api/chat {"async":true}` → **202** + `{"turn_id":"t_…","session_id":"s_…",
  "state":"running","status_url":…,"events_url":…}`。**不传 `async` 就还是老样子**
  （一条 SSE 流，行为一个字没变）——这条是硬要求，别为了统一把老客户端改了。
- `GET /api/turns/{id}` → 状态：`running` / `done` / `failed` / `stopped` / **`budget`**
  （撞到预算**不是失败**），外加 `result` / `usage` / `metrics` / `iterations` /
  `stop_reason` / `files_changed` / `elapsed_ms`。
- `GET /api/turns/{id}/events?since=` → 回放 + 直播；**轮次跑完了也能读**（缓冲区还在）。
- `POST /api/turns/{id}/stop` → 精确停这一轮（不用 session_id）。
- `GET /api/turns` → 最近的句柄（最新的在前）。

**句柄就是审计 id**：`turn_id` 与 `done` 事件里的 `trajectory_id`、轨迹文件里的 `turn_id`
是**同一个字符串**（`TrajectoryRecorder::begin()` 多收一个 `turn_id`，agent 从
`TurnOptions::turn_id` 传进去）。所以「这一轮怎么样了」与「这一轮干了什么」用同一个 id 查，
调用方不用记两套 id。

几个当时踩到的点：

- **句柄要在轮次开始前就有**，所以不能等轨迹生成——`ChatTurn` 自己先生成 id，
  再通过 `TurnOptions::turn_id` 交给 recorder。两边共用一个 id 的代价是：
  `turn_id` 必须是**能当文件名用**的（`trajectory_id_is_safe()`）：它是 URL 的一段，
  也是轨迹文件里的一行。
- **跑完的轮次也得能读**：`add_subscriber()` 原来一看到 `closed` 就拒绝（那是给
  「接回正在跑的轮次」用的）。事件流要读**已完成**轮次的回放缓冲区，所以加了
  `replay_only` 参数：只放开「已完成」这一种情况，人数上限照旧。
- **别在锁里读文件**：`handle_json()` 里的 `files_changed` 是从轨迹文件读的，
  读文件放在 `mu` 外面——worker 每发一帧都要拿这把锁，卡在磁盘上会把 agent 拖住。
- 状态是从**事件**里推出来的（`observe_event()` 看 `done` / `error` / `stopped`），
  不是从 `cancel` 标志推的：`stopped` 是「被人停了」，`failed` 是「出错」，
  `budget` 是「撞到预算」，三件事在轨迹里也是分开记的。
- 客户端（`sched/a2_ext_py/client.py`）多了 `submit()` / `turn_status()` /
  `turn_events()` / `stop_turn()`；`chat()` 与 `submit()` 共用 `_chat_body()`，
  免得两条路慢慢长歪。
- 测试：`tests/smoke_turn_handle.py`（36 项）。

### 2026-11-04：队列改「提交 + 订阅」（S1，0.19.0）

队列（`sched/task_server.py`）不再「一个任务占一条 SSE 撑到底」。现在是一轮**交出去**
（`POST /api/chat {"async":true}` → 拿 `turn_id`），再**订**它的帧
（`GET /api/turns/{id}/events?since=`）。三个好处：

1. **断线不再等于失败**：订的过程断了，先问 `GET /api/turns/{id}`，再从最后一个 `seq`
   接回去；真的结束了（done/failed/stopped/budget）就从状态里把结论取回来写进记录。
2. **队列重启能认领**：任务记录里存着 `turn_id`，新起的队列看到「running 的旧记录」
   会去问 agent 那一轮怎么样——还在跑就**接回**它，已经跑完就把结论写回记录，
   agent 也不认得了才判失败。老记录（没有 `turn_id`）照旧判失败。
3. **超时停的是那一轮**：到点先 `POST /api/turns/{id}/stop` 再判失败——不留一个没人看的
   轮次继续烧 token（这正是 M1 要解决的问题）。看门狗判死任务时也一样（`fail_task()`）。

几个当时踩到的点：

- **`log()` 只收一个参数**（`sched/task_server.py:182`）！我按别处的习惯写了
  `log("...", a, b)` → `TypeError`，任务直接判失败。这个文件里**本来就有两处**这样写的
  （`start_task()` 里两条只在冷路径上走的），顺手改了。**改这个文件时注意**。
- **重启恢复不能靠「记录旧不旧」**：原来 `recover_stale_tasks()` 用 `stale_after`（默认
  300 秒）判断「没人管了」，结果重启后 5 分钟内根本不碰那条记录——正好把「认领」这件事
  废掉了。改成**启动时 `min_age=0`**：这个进程刚起来，不可能是它自己在做的那件事。
  （另一个实例正在做的任务被接走也不要紧：两边都订同一轮，**先到的结论算数**
  —— `_finalize()` 本来就有这个保护。）
- **别在锁里读文件**、**读状态要在锁外**这类老规矩继续适用。
- **老 agent 要能配**：队列可能指着没升级的设备（0.18.x）。按 `GET /api/health` 的
  `version` 判断（≥ 0.19.0 才走新路），否则照旧走「一条 SSE 撑到底」的老路——
  两套路径共用同一个事件处理函数（`_on_event()`），别写成两份。
- 测试：`tests/smoke_task_turn_handle.py`（24 项：句柄在记录上、重启被接回、
  轮次已完时从状态取结论、超时停轮次不留孤儿、老 agent 照旧能用）。

### 2026-11-06：请求 id、错误目录、能力清单（M5 + M7，0.19.2）

三件让**程序**（而不是人）用得上接口的事：

1. **`X-Request-Id`**：每个回答都带。调用方自己带的**回显**（可以自己编 trace id），
   没带的生成一个（`req_` 开头）。同一个 id 出现在**错误体**和**每一帧 SSE** 里——
   所以「客户端说它卡住了」可以用一个字符串在日志里查到底。
2. **错误目录**（`GET /api/errors`）：每个错误带 `{code, http, retryable, retry_after,
   meaning, hint}`。`retryable` 是给程序的（「能不能再来一次」），429 一律带
   `Retry-After`。
3. **能力清单**（`GET /api/capabilities`）：`features` 里的每个键都是实打实的开关。
   队列**读它降级**（`features.async_turns` 为 false 就走老路），读不到就用版本号兜底。

几个当时踩到的点：

- **cpp-httplib 只有一个 `pre_routing` 钩子，后注册的会顶掉先注册的**！我把
  「给每个请求发 id」注册成 pre-routing，结果**完全不生效**——因为对端通道
  （当时 `/api/peer/*` 的令牌门）早就注册了一个，在它后面注册就把我的顶掉了。
  现在所有事合成一个函数 `pre_route()`（请求 id + X-A2-Chain 防环 + `/api/peer` 的
  404 指路），只注册一次。
  **症状是「代码明明写了却不生效」，日志里一行都没有**——查这个要记得先怀疑钩子。
- **`Request::headers` 是 const 的**：`req.headers.insert(...)` 编不过。请求 id 因此
  放在**响应**上（`res.set_header`），处理函数再从 `res` 读回来（`response_request_id()`）。
- **错误码目录要按 (状态, 码) 配对，不能只按码**：`config_missing` 既是 404（根本没有
  provider.yaml）又是 409（没东西可替换），`session_error` / `write_failed` /
  `no_active_turn` / `images_not_queued` 同理。按码建 map 会**静默丢掉**其中一条
  （map 的重复键保留第一个）——所以目录是一个 **vector**，每条自带状态。
- 目录对着源码核：`tests/smoke_error_catalog.py` 读 `src/server.cpp` 里的
  `send_error(res, 状态, "码")`，两边集合必须**完全一样**（少一条 = 目录有洞，
  多一条 = 目录里有个发不出去的条目）。
- 测试：`tests/smoke_error_catalog.py`（30 项）。

### 2026-11-06：幂等键——同一个请求问两次，就是一个请求（M4，0.19.3）

会重试的调用方（队列、看门狗、信号不好的手机）最怕**重试把活儿做两遍**：多烧一次钱，
多跑一遍命令。所以写请求可以带 **`Idempotency-Key`**（头里或 body 的 `idempotency_key`
字段里都行）。

- **同键同请求** → **同一个答案**（同一个 `turn_id`），活儿只做一次。流式那条路也一样：
  重试**接回**已经在跑的那一轮，不是再开一轮。
- **同键不同请求** → `409 idempotency_conflict`（拿错了钥匙：照着回答会给调用方别人的答案）。
- **不带键** → 一切照旧。
- 答案记在 **tea home**（`<tea_home>/idempotency/`，与 `workspaces.json` 同级），**重启不丢**。
- **只记 2xx**：失败的那次必须能重试——重试得还能再来一次。

实现上的几处：

- **答案要在发出去之前就记住**（`send_json` 里顺手记，不是在路由末尾），否则「刚发出去
  就重试」的那一瞬间会做两遍。`IdempotencyContext` 握着 store 的锁，从「查」到
  「记住」是同一把锁——两个同键请求不能都开工。
- **键不能当路径用**：文件名是键的 **sha256**（`src/sha256.cpp`，自己写的，因为
  mbedtls 不是每个平台都有，而指纹必须**跨平台一致**：一个机器写的文件另一个机器要读）。
- **只记 2xx**：失败的那次不记，不然重试会被钉死在第一次的失败上。
- **死掉的轮次要重做**：agent 重启后，记住的那一轮已经没了 → 重试**再做一遍**（活儿本来
  就没了，重做是对的），而不是把一个死掉的 `turn_id` 交回去。
- **队列那一侧的键是 `task:<任务号>:<第几轮>`**：第几轮是**这一轮**的序号（记录里的
  `turn_seq`），**不是重试次数**——我一开始用了 attempt，结果「等人回答后继续做」的
  那一轮拿到了同一个键，agent 把上一轮的答案重放了（任务卡住不往下走）。测试抓到的。
- 测试：`tests/smoke_idempotency.py`（21 项）。

### 2026-11-06：exec 围栏 + 额度当预算 + 事件桥接（M3 / S5 / S6，0.20.0）

剩下的三件，一起做掉：

**M3 exec 围栏**（命令工具终于有围栏了）。文件工具一直有（工作区 + `allow_paths`），
命令工具没有——一轮被限制了目录，照样能跑一条碰别处的命令。现在
`POST /api/chat` 收 `policy:{"exec":{"allow":[…],"deny":[…]}}`：
`deny` **先**看（命中的命令**根本不跑**，工具回一句「策略不许」），`allow` 非空时清单外
都不跑，模式是**前缀**（`"npm *"` 匹配 `npm install`，**不**匹配 `sudo npm install`）。
**不给 policy 就不围**——开放语义不变，老用法什么都不受影响。

**S5 额度当预算**。额度以前只是「开工前看一眼」。队列多了 `--quota-tokens`（100% 的额度
值多少 token）与 `--quota-share`（一个任务最多用剩下的多少），剩下的额度就换算成**这一轮
能花多少**（`max_total_tokens`）随任务下发。**百分比本身换不成 token**——「100% 值多少」
得操作者自己说，所以这个换算是**显式**的，不配就还是老样子（只当闸门）。

**S6 事件桥接**。机制层的事件也上队列自己的 `/api/events`：`turn_done` /
`turn_error` / `turn_stopped` / `budget_exhausted` / `tool_error`（带 `turn_id` 和任务
记录）。看门狗、router、网页**只订一处**，而且顺序是定的：**先** agent 的视角，
**后**队列的判决（以前两套事件各说各的，谁先谁后没人知道）。

几个坑：

- **`tool_exec` 在匿名 namespace 里**（`src/tools.cpp` 开头就 `namespace {`）：我把它旁边
  新加的 `exec_command_allowed()` 也写在了匿名 namespace 里 → 头文件里那个声明和它
  **同名同签名** → 调用时 "ambiguous"。公共的函数要放在 `namespace tea` 里（匿名 namespace
  里的工具函数只能内部用）。
- **围栏要在跑命令之前判**，不是在跑完看结果——被拒的命令**根本没跑**（测试用一个
  「删掉某个文件」的命令验证文件还在）。
- 队列的幂等键用「第几轮」（`turn_seq`）而不是 attempt 仍然是关键：**换了请求就是换了
  活儿**，同键不同请求会被机制层 409 掉。

测试：`tests/smoke_exec_fence.py`（10 项）、`tests/smoke_queue_policy.py`（9 项）。

### 2026-11-06：需求书剩下的六条（0.21.0）

`docs/pending_task.md`（那份「LLM Agent 任务排队接口需求说明书」的对照表）里最后六条都做完了。

**版本段**（第 1 条）：`/v1/agent-tasks...` 都有了，**旧路径 `/api/tasks...` 照样能用**
——加的是版本段，不是搬家。实现上只有一层：`_versioned(path)` 把新路径**翻译**成旧路径，
后面还是同一套 handler。队列客户端、队列网页、看门狗都改成了新路径。

**检查点与接着做**（第 2 条）：任务记录里存着**检查点**（这一轮的句柄、会话、轨迹）。
agent **不能**把跑到一半的循环存起来——但**会话在**：轮次没了而会话还在时，任务**可以**
回到队列里接着做（同一会话里的新的一轮）。

**但这件事默认不做**（0.21.1 起）：要 `--resume-on-restart` 才接着做，默认是**判失败**并
写明原因。理由：一轮被切断的活儿**可能已经做了一半**（写了一半文件、改了别的东西），
没人叫你别重跑，那就别重跑——自动重跑比停下来更危险。

**异步导出 + 生成物按 id 下载**（第 3 条）：`POST .../export` 起一个导出任务（202 +
`export_id`），`GET /v1/exports/{id}` 看进度，做完了下载（带有效期）。生成物每个有**自己
的 id**（路径的哈希——路径改名，id 不变，下载链接就一直有效）。

**交互的编号与期限**（第 4 条）：问题有 `interaction_id` 与 `expires_at`；回答要带上那个
id（对不上 → 409）；`--interaction-timeout` 到了没人回答 → 判失败。

**request_id / trace_id、限流、保留**（第 5 条）：调用方自己的 `X-Request-Id` **回显**
（信封与头里都是）；每个任务有 `trace_id`；`--rate-limit-per-minute`（按钥匙）→ 429 +
`Retry-After`；`--retention-days` → 旧记录自动清掉。

**租户与身份**（第 6 条）：钥匙带租户与身份（`POST /v1/projects` 领钥匙时写），
任务记录里写着；`X-Tenant-Id` 与钥匙的租户对不上 → 403。

几个坑：

- **`Engine` 里没有 `self.app`**（只有 `self.args`）：我在 Engine 的方法里写
  `self.app.args` → AttributeError → 那个方法里的更新**没写进记录**，而异常被
  「订阅断了就重订」的逻辑吃掉，任务表面上还跑完了——**测试才发现**（记录里的
  `interaction` 是空的）。**Engine 与 Handler 的字段不一样**。
- **钥匙的格式变了**：一个项目现在可以有多把钥匙（每个租户/身份一把），所以
  `projects.json` 里从 `{"key": ...}` 变成 `{"keys": [{...}]}`。**读的时候要认老格式**
  （老钥匙不能因为升级而作废）。
- **导出拆成了「造字节」与「送出去」两半**（`_export_bytes`），同步的那条路与异步的
  导出任务才能共用同一份实现——不然两份代码很快会长歪。

测试：`tests/smoke_queue_spec.py`（42 项）。

### 2026-11-06：队列也有 /api/doc（跟 agent 同一个思路）

agent 早就有 `GET /api/doc`（服务 docs/api.md，构建期嵌进二进制）。队列现在也有：

- `GET /api/doc` → 网页；`?format=md` → Markdown；`?format=json` → 版本 + 全文 + 渲染好的页面；
- **服务的就是 `docs/tasks.md`**（队列自己的文档）——不是第二份拷贝，开发者写的那份就是读者看的那份；
- 队列把 **docs/ 整个目录**都服务出来（`/api/doc/tea_a2_manual.md`），页面里的相对链接
  会重写成 `/api/doc/<名字>`，**点得通**；
- 队列是 Python 脚本，本来就住在仓库里，所以**不用嵌进二进制**——要就现读。

**坑**：

- **别依赖 pip 装的 `markdown` 包**：发版包里没有它，用户那边会 ImportError（本机装了 3.4.1，
  但发版清单里没有）。所以自己写了个小渲染器（标题/代码块/表格/列表/引用/行内标记）。
- **`_doc()` 的参数**：路由按路径给名字（`/api/doc/xxx.md`），一开始只在查询参数里读，
  结果 handler 抛 TypeError → **连接被直接掐掉**（客户端看到的是「远端关闭连接」，不是 500）。
- 顺手修了**文档里的坏链接**：`manual.md` → `tea_a2_manual.md`（文件改名时链接没跟上，
  10 个文件都指着它），以及 `sched/README.md` 里跨目录的 `fleet.md`。

**队列的版本号该报自己的**：先改成「跟着 agent 走」（同包发布），但那是**问错了问题**——
客户端问队列「你认不认识 /v1/agent-tasks」，答案得是**队列自己的**版本，不是它哥们的。
（agent 与队列同包发布，但 agent 可能还没重启 → 报出来的是旧版本。）于是：队列报自己的
`QUEUE_VERSION`，agent 的版本另开一个字段 `agent_version`；并且用**测试**把两处版本号钉住
（队列报的 == `src/version.cpp` 里的），免得发版时改了一个忘了另一个。

测试：tests/smoke_queue_spec.py 多了 7 项（59 项全过）。

### 2026-11-04：扩展层 a2_ext_py（机制层能长出新能力）

**名字**：`a2_ext_py`（不是 `a2_py`——它不是「a2 的封装」，是「a2 的扩展层」）。
位置 `sched/a2_ext_py/`，三层于是说清楚了：`a2`（C++ 内核）/ `a2_task`（策略）/
`a2_ext_py`（扩展）。

两件事：

1. **客户端只有一份**。以前有三份拷贝：`tea_api.Tea`、`channel.Agent`、
   `task_server.Agent`（连 `_sse` 都抄了两遍），而且 `channel.Queue.project_key`
   是容错的（吞掉 404 返回空）、`tea_api.Queue.project_key` 是抛的——合并时**这个差异
   差点被抹掉**，微信/telegram 两个 bot 直接挂了（`ensure_workspace` 那里）。
   **教训**：合并两份抄本时，先把它们的**行为差异**列出来，别只合并方法。
2. **机制层能长出新能力**。`sched/a2_ext_py/toolkit/` 是一个 **MCP 服务器**
   （stdio，a2 按 `mcp.yaml` 启动它）：模块 = 一个 `.py` 文件（`toolkit_<名字>.py`
   + `meta_toolkit_<名字>()`），加载后就是 a2 的工具。**a2 一行 C++ 都不用改**。
   模型自己也能写（`toolkit_save` → `toolkit_reload`），保存前有检查（名字前缀、
   schema、`ast.parse`、函数在不在、缺依赖报出来但不偷偷装），每次保存留旧版本
   （`toolkit_rollback` 能退）+ 审计（`~/.tea_agent/ext-audit.jsonl`）。

C++ 那侧只动了两处（`src/mcp.cpp`、`src/agent.cpp`）：

* `McpClient::refresh_tools()` / `McpRegistry::refresh_tools()`：**不重启服务器**，
  只重问一遍 `tools/list`；
* agent 的工具清单**每轮迭代重建一次**——所以模型存了工具、reload 一下，
  **同一轮里就能用**（服务器不用重启，状态也不丢）。
  代价：每个有 MCP 的回合每轮多一次 `tools/list` 往返。

**坑**：用户模块住在 `~/.tea_agent/ext/`，**不在发版包里**（发版会覆盖它），
**也不在工作区里**（模型的 `toolkit_file` 够不着——围栏到工作区为止）。

**自举的闸门不做了**（用户 2026-11-04 决定：「这个风险是值得的，都是成年人了，
要为自己的决定负责」）。模型能写以后要执行的代码——跟 DSH 的创造模式是同一个风险，
这里接受它。留下四道便宜的防线：模块目录不在任何工作区里（启动时检查并警告）、
保存前检查、每次保存有审计（含代码）、**能一键关掉模型自存**
（`--no-save` / `TEA_EXT_SAVE=0`，出事时不用改代码）。
机制层的 M3 因此只剩「策略层下发的权限」那部分，审批闸门不再做。

### 2026-11-04：预算回来了（这次是有上界的）

**改主意了**：2026-10-28 那次提交（`c582996`）把「一轮最多几轮」这个旋钮**删掉**了，
理由是「配置不该替 agent 做决定」。现在反过来了——一轮必须有上界，否则策略层
（任务队列）不敢把活儿撒手出去。用户拍板：**默认 300 轮**。

现在的规矩：

- **机器的上限是天花板**：设置里的 `max_iterations`（默认 300）/ `max_wall_ms` /
  `max_tool_calls` / `max_total_tokens`。`GET /api/health` 的 `limits` 报当前生效的那套。
- **请求只能收紧，不能放宽**：`TurnBudget::tightened_by()`（src/config.cpp）取两者的
  **较小值**。所以「这台机器一轮最多花多少」是机器说了算，队列只能在范围里再切一刀。
- **到点是正常结束**：`stop_reason: "budget"` + `budget_used` + 一条 `budget` 事件，
  **不是 error**。做过的部分算数，对话里留一句「预算用完了」。别把它做成失败——
  调用方要能分清「活干完了」和「没地方了」。
- **工具调用撞到上限时那一次不执行**，但仍然给它一个回答（provider 不接受没有结果的
  工具调用，MiniMax 会 400）。

坑：

1. **provider.yaml 的 `settings:` 块有一个例外**：那四个预算键**也**在那里读
   （用户点名要的），其余设置仍然不读。启动日志里那句话改了——`smoke_port_guard.py`
   之类的测试会 grep 它。
2. **工具白名单原来只是「不给模型看」**：`options.tools` 只过滤了发给模型的 schema，
   模型点名要一个没给它的工具，**它照样执行**。现在改成了**真的拒绝**
   （src/agent.cpp：不在白名单里的工具得到一句「这一轮不准用这个工具」）。
   队列的 `policy.tools` 靠这个才是真的权限。
3. **`trajectory.cpp` 现在记 `task_id`**：任务 → 回合 → 轨迹终于是一条链。
   队列的 `_consume()` 也记 `trajectory_id` / `usage` / `stop_reason` 了
   （以前只取 `content`，用量和轨迹 id 全丢了，看门狗只能去猜「最近两轮」）。
4. **墙钟对长工具也生效**：`ToolContext::deadline_ms`（绝对时间），`toolkit_exec`
   把它算进自己的 `timeout_ms`——不然一条长命令能把超了预算的这一轮拖下去。

---

## 插话：两种时机（2026-11-13 落地）

一轮 agent 会跑很久。这段时间里用户又说了两句 —— 什么时候让它们生效？现在的答案是**两种时机**：

| `insert` | 生效点 | 谁来执行 |
| --- | --- | --- |
| `after`（默认） | 这一轮**跑完之后** | 服务端**交接**：队列里最早的一条开**新一轮** |
| `now` | 正在跑的这一轮，**下一次模型请求之前** | 正在跑的这一轮（它把消息当普通 user 消息进上下文） |

设计文档在 `docs/insert.md`（那一页是这次的设计稿，含被否掉的备选方案）。

### 三个决定性的取舍

1. **队列从「轮次级」搬到「会话级」**（`src/prompt_queue.h` → `src/insert_queue.h`，
   多一个 `InsertMode{after,now}`）。理由很硬：「等这轮结束」的消息**必须活过这一轮**，
   挂在轮次上的队列做不到。服务端持有 `session_queues[session_id]`，轮次持一份
   `shared_ptr`；轮次结束时队列还在，交接才有可能。
2. **交接开的是「新的一轮」，不是同一轮续跑**。每一段有独立的句柄、独立的轨迹、独立的 SSE 流，
   审计清晰，UI 的「一个气泡 = 一轮」模型不用改。代价：客户端要重连一次（UI 收到
   `turn_handover` 后自动 `POST /api/chat/attach` 接上去）。
3. **只有用户叫停才退回**。轮次**自己**结束（答完 / 到预算 / 报错）→ 交接；用户按了停止 →
   排队消息原样退回（`queue_unconsumed`），字还给输入框，什么都不自动开始。
   「叫停 = 这一轮连同它排队的都停」。

### 交接那段的顺序（race 都在这儿）

`src/server.cpp` 的 `launch_turn()` 与 worker 尾巴：

1. `run_turn` 返回（`done` 已发，会话**已落盘**）；
2. `begin_shutdown()`；用户叫停 → 把队列里的消息退回（`queue_unconsumed`）；
   否则把没被采纳的「立即」条目**降级**成「等这轮结束」；
3. **把旧轮次从 `turns[session_id]` 里摘掉**（它的流还开着，只是不再占位子）——
   不摘的话 `launch_turn()` 会以为「有人正在跑，要顶掉它」，发出那条警告并取消它；
4. `launch_turn()` 开新一轮（它从**磁盘**上读会话：旧 worker 手里那份是它自己的拷贝）；
5. 在**旧**轮次的流上发 `turn_handover`（带新轮次的 id）；
6. `close()` 旧轮次 → 旧流结束；
7. 兜底：轮次收尾那一瞬间挤进来的消息，由 `start_queued_turn_if_idle()` 接手，
   否则它会**留在队列里没人跑**（队列在内存里，没人跑 = 用户的字丢了）。

### 几个容易踩的地方

- **队列对象不能在还有轮次在跑的时候从 `session_queues` 里删掉**：轮次从它那里采纳消息，
  换成另一个队列对象，那条「立即」消息就没人看得见了（`drop_empty_queue_locked()` 因此还要看
  「这个会话有没有轮次在跑」）。
- **交接的两条锁的顺序**：`handover_mu` 在 `mu` **之外**拿（反过来会死锁）。
  两个交接同时来会开两轮跑同一个会话。
- **`/api/chat/queue` 在没有轮次在跑时自己开一轮**（不再报 `409 no_active_turn`）：
  轮次恰好在那一刻结束，消息不能被吞掉。它需要知道这个会话的工作区 → 从
  `session_specs[session_id]` 里拿（那是这个会话上一轮的参数）。会话根本没见过 →
  `404 not_found`。
- **「立即插入」不打断正在执行的工具**，也不撤销模型已经决定的工具调用。它的保证只是
  「下一次模型请求之前生效」。第一轮例外：那一轮的工具调用是消息到达之前就定好的。
- **`smoke_error_catalog.py` 扫源码找错误码**：它认 `send_error(res, 400, "code", …)`
  这种写法。错误从 handler 挪进 `launch_turn()` 之后，它就认不出来了 → 扫描的正则里
  补了 `fail(400, "code", …)`。同理，**新增的错误码要进 `src/errors.cpp` 的目录**
  （`already_exists` / `shutting_down` 当初就漏了，测试红了好几天）。

### 怎么验

```bash
python3 tests/smoke_insert_queue.py    # 服务端：两种时机、取消、叫停退回、无轮次时自己开一轮
node tests/ui_insert_mode.mjs           # 浏览器：指示器、Alt+Enter、排队条的时机标签、交接后自动跟上
python3 tests/smoke_prompt_queue.py     # 「立即插入」的旧回归（现在显式带 insert:"now"）
python3 tests/smoke_multi_session.py    # 同会话排队 → 交接
```

## 进行中：红着的测试

下面三个测试是红的：前两个是**上一轮留下的规格**（测试在仓库里，但**对应的实现不在树里**，
那次会话的代码没落地），第三个是**测试自己的顺序问题**。跑它们会红——这是**已知状态**，不是新回归：

| 测试 | 现在 | 它钉住的东西（还没实现） |
| --- | --- | --- |
| `tests/smoke_port_guard.py` | 4/7 | 启动前独占端口（`SO_EXCLUSIVEADDRUSE`），被占就拒绝启动并指名占用者；`<tea_home>/tea_agent.port` 写 pid + 启动时间，退出时删掉 |
| `tests/smoke_workspace_writable.py` | 3/6 | 工作区列表要报 `writable`；写不进去的工作区是只读，并给出原因 |
| `tests/smoke_shell.py` | 28/38 | **实现是在的**（`/api/shell/session/{id}/upload` 与 `…/file` 都有），但测试先把会话 `exit` 掉了，再拿同一个 session id 去做上传/下载 → 全是 404。文件那几项要另开一个会话 |

要动手时先跑一遍它们：**前两个变绿，就是那件事做完了**；第三个要改的是测试本身。

---

## 坑：a2_task.service 偶尔 100% CPU（2026-10-28）

用户报「偶尔几次 `a2_task.service` 占满一个核」。查下来**不是死循环，是三处 O(N²)**：
队列的存储层是「一个任务一个文件」，几乎每个查询都是**全目录扫描**
（`os.listdir` + 逐个 `json.load`），而调用方把扫描放进了循环里。

### 三处（都在 `sched/task_server.py`）

1. **`Engine.round()`** —— 对**每个**排队任务问一次「这个项目忙不忙」
   （`running_count()` → `store.list(status=RUNNING)` → 全扫描）。
   「项目忙」的分支 `continue` **不增加 `started`**，所以 `--max-per-round` 的 break
   永远轮不到 → 队列里每个任务都扫一遍。O(Q×N)。
   实测：N=500 排队任务时一轮 **2.2 秒 > `--interval` 2 秒** → 调度器从此
   **永不停歇**（一轮跑完睡 2 秒，队列越长越追不上）→ 100% CPU 且自我加剧。
2. **`App.decorate()` → `queue_position()`** —— 每个排队任务再问一次「我排第几」
   （又一次全扫描）→ `GET /api/tasks` 是 O(Q×N)。实测 N=1000 时 **21.3 秒**；
   而 `sched/task_ui.html` 有 `setInterval(refresh, 5000)` → **队列页面开着就每 5 秒烧一次**。
3. **`Store.record_event()`** —— 每写一条事件，把该任务的**整份事件日志**读回来算
   `event_id` → O(M²)。实测单个任务 3000 条事件 = 5.2 秒，10000 条 = 59 秒。
   触发条件：agent 在任务里频繁 `toolkit_task` 汇报进度（每次汇报 publish 一次）。

### 帮凶

- **`Store.lock` 是全局 RLock，而 `list()` / `record_event()` 持锁做全部磁盘 IO**
  → 一次 21 秒的扫描把所有 HTTP 请求（健康检查、事件流、提交任务）全堵住。
- **日志风暴**：round 里「task %s waits: its project is busy」每个排队任务每 2 秒一行
  → 实测 20 秒 2893 行。
- **`Agent.chat()` 用 `timeout=None`** → SSE 流可以永久挂住，那个 running 任务就永远
  占着项目槽位 → 正好喂给 1。
- **SSE `_events` 的 `state["alive"]` 永远是 True**（没人把它置 False）→ 连接只靠
  写失败才退出；客户端半开时线程一直留着，每 0.3 秒醒一次。

### 改法（O(N²) → O(N)）

| 地方 | 改法 |
| --- | --- |
| `Store.list()` | 扫描**放到锁外**（写是原子的：mkstemp + `os.replace`，读者不会看到半条记录） |
| `Store.record_event()` | `event_id` **在内存里数**；进程第一次遇到某任务时**只读文件尾**（`_last_event_id()`） |
| `Engine.round()` | 一轮里 running **只算一次**（快照），启动的任务加进快照；「项目忙」改成**计数汇总**一行 |
| `App.decorate()` | `queue_position()` 接受一个 `order`（`App.queue_order()` 一次算好）；`GET /api/tasks` 整批复用 |
| `Agent.chat()` | 加 `--chat-timeout`（默认 3600 秒），超时算任务失败 |
| SSE `_events` | 加 `--sse-idle-timeout`（默认 3600 秒）+ `select()` peek 探测客户端断开 |

### 效果（同一个复现脚本）

| | 改前 | 改后 |
| --- | --- | --- |
| 调度器 CPU（600 排队 + 1 running，20 秒） | 66% | **1%** |
| 调度器 CPU（1000 排队） | 90% | **2%** |
| `GET /api/tasks`（1000 任务） | 21.3 秒 | **0.7 秒** |
| 一轮 round（800 任务） | 5.7 秒 | **0.02 秒** |
| 3000 条事件 | 5.6 秒 | **0.03 秒** |

### 教训

- **「一个文件一条记录」的存储层，配上「全目录扫描」的查询方式 = 队列一长就平方级。**
  凡是「对每个元素问一次集合」的地方，问之前先问一句：**这个答案能不能只算一次？**
- 写回归测试要**能证明它抓得住回归**：把旧版文件 `git show HEAD:sched/task_server.py`
  放到临时目录跑同一个测试，三项都 FAIL（5.66s / 6.75s / 5.61s）才算数。
  探针：`.tea_agent_run/scripts/task_cpu_probe.py`、`task_round_probe.py`、
  `task_events_probe.py`、`task_cpu_repro.py`（端到端复现，配 `mock_agent.py`）。
- 顺手改掉的 bug：`--interval` 的 help 写「default: 60」实际是 2；
  `Store.list()` 里 `name.endswith(".events.jsonl")` 是死条件（`.jsonl` 不以 `.json` 结尾）。
- 回归测试：`tests/smoke_task_queue_perf.py`（测工作量，不测形状：慢盘就是慢盘，
  但平方级在哪种盘上都是平方级）。

---

## 坑：知乎发文章（专栏）的接口（2026-10-28）

`sched/zhihu.py post article` 原来是 `raise SystemExit("发文章暂未实现")`。这次把它做出来了，
顺便加了 `post llm`（读最近看过的 → 让 LLM 分析 → 写一篇新的）。接口全是抓包确认的。

### 浏览历史没了

知乎的「浏览历史」**整条路都断了**（2026-10 实测）：

| 试过的 | 结果 |
| --- | --- |
| `GET /api/v4/history`、`/api/v4/history/list`、`/api/v4/browsing_histories`、`/api/v4/users/{t}/histories`、`/api/v4/me/histories` | 全 404 |
| `GET /api/v4/activities`、`/api/v4/users/{t}/activities` | 404 |
| `GET /api/v4/creators/publish/column`、`/api/v4/columns/{t}/articles` | 404 |
| 网页 `https://www.zhihu.com/history` | **404 页面**（浏览器里也是「你似乎来到了没有知识存在的荒原」） |
| `GET /api/v3/moments/{t}/activities` | 200，但那是**自己的动态**，不是读过什么 |

所以「最近读过的」只能从**收藏夹**（按收藏时间）和**本地语料**（`fetch` 抓过的）凑。

### 发文章的流程（抓包）

```
1) POST https://zhuanlan.zhihu.com/api/articles/drafts
   {"title":..., "content": <html>, "delta_time":0, "can_reward":false, "table_of_contents":false}
   → 响应里有 id（草稿 id）
2) POST https://www.zhihu.com/api/v4/content/publish
   {"action": "article", "data": {...}}
```

`data` 的字段（和**发回答**不一样，别照抄回答那份）：

| 字段 | 值 |
| --- | --- |
| `draft` | `{"disabled":1, "id":"<草稿 id>", "isPublished":false}` |
| `hybrid` | `{"html": <正文 html>, "textLength": <纯文本长度>}` ← **正文在这里**（文章没有 `content` 字段） |
| `title` | `{"title": "<标题>"}` |
| `extra_info.pc_business_params` | 一个 **JSON 字符串**：commentPermission/disclaimer_type/disclaimer_status/table_of_contents_enabled/**content**/**title**/commercial_report_info/commercial_zhitask_bind_info/canReward |
| `commentsPermission` | `{"comment_permission": "anyone"}` ← **文章是 anyone，回答是 all** |
| 其余 | `creationStatement`、`contentsTables`、`commercialReportInfo`、`appreciate`、`hybridInfo`（空对象）、`publish.traceId` |

- **`action` 是 `"article"`**（不是 bundle 里看到的 `"publish"`/`"update"`——那三个是 API 客户端的
  内部动作名，落到请求里的是 type）。
- `textLength` 是**纯文本**长度（去掉 HTML 标签），不是 HTML 长度。
- 正文 HTML 是 `<p>段落</p>` 连起来的片段（网页端编辑器存的就是这个）。

### zhuanlan 域不需要签名，www 域要

| 接口 | 域 | 签名 |
| --- | --- | --- |
| `POST /api/articles/drafts` | zhuanlan | **不要**（`zsAutoSignature:false`） |
| `GET /api/articles/my_drafts?limit=10&offset=0` | **zhuanlan** | **不要** |
| `DELETE /api/articles/{id}/draft` | zhuanlan | **不要** |
| `GET /api/v4/articles/my_drafts` | www | 要 x-zse-96 → **403** |
| `GET /api/v4/articles/my_drafts/count` | www | 不要（`{"count":3}`） |
| `POST /api/v4/content/publish` | www | 不要（cookie 就够） |

**坑**：草稿列表在 **zhuanlan** 域（`zhuanlan.zhihu.com/api/articles/my_drafts`），
在 www 域是 403。我先试 www 域绕了半天才发现。列表**不要**带 `include=$.data[*].schedule`
（带了反而 403）。

### 坑

- **时间戳两种格式**：知乎的 `created` 有时是 epoch（`1790003655`），有时是 ISO
  （`2026-09-21T23:14:15+08:00`）。`int()` 一下就把**整个来源块**炸掉了（异常在循环里，
  一条坏时间戳 = 后面全丢）。zhihu.py 里的 `to_epoch()` 两种都认（自己解析 ISO，别用
  `datetime.fromisoformat`——这仓库还支持 Python 3.6）。
- **本地语料别过 `entry_from_generic()`**：那函数认的是原始对象（description/excerpt/content），
  语料条目正文在 `text` 字段里 → 整条被丢掉。语料已经是条目了，直接用。
- **`llm_chat` 别把 `reasoning_content` 当答案**：deepseek-flash 这种模型会先思考，
  token 花完了 `content` 就是空的，老代码 `content or reasoning_content` 于是把**思考过程**
  当成回复返回（症状：模型回复是「The user wants a new Chinese hard sci-fi story...」）。
  改法：`content` 空就当空回复（报 finish_reason 和 token 用量），重试。
  另外**思考很吃 token**：创作正文要 `max_tokens=8000` 才够。
- **给模型的材料要每篇一份预算**，不是总量封顶：总量封顶的话前面两篇长文就把额度用完，
  后面八篇模型根本没见过——那还叫什么「分析最近读过的十篇」。
- **测试的 `check()` 别忘了记失败**：`if not ok: failures.append(name)` 漏了的话，
  测试会永远打印「22/22 checks passed」——我第一版就这样，藏了 2 个真失败。

### 工具

- `sched/zhihu.py post llm [--count N] [--provider] [--model] [--out] [--yes]`
  （默认只打印文稿，`--yes` 才投递；文稿写到 `~/.tea_agent/zhihu/draft.md`）
- 探针 `.tea_agent_run/scripts/zhihu_publish_capture.mjs`（**拦截并 abort** 发布请求，
  拿到 payload 但不真发）、`zhihu_drafts.py`（列出/清理草稿箱）

### 这条链路的验证到哪一步了

| 环节 | 状态 |
| --- | --- |
| `recent_reading`（收藏夹 + 本地语料） | 实跑过（真知乎账号） |
| LLM 分析 + 创作 | 实跑过（deepseek-flash，出了 2476 字的《授缰人》） |
| `POST zhuanlan.zhihu.com/api/articles/drafts` | **实跑过**（纯 requests，200 + 拿到草稿 id；试完立刻删了） |
| `POST www.zhihu.com/api/v4/content/publish` | payload 逐字段核对过（浏览器里拦截 abort 抓的），**但没有真发过** |

最后一步没有真发，是因为它会往用户的知乎账号里公开发一篇文章——那是人的决定，不是我的。

### 另一个坑：打包后 release/ 里多出来的散文件

0.16.0 打包时，`release/` 里除了 zip 还多出 `docs/`、`tasks/` 和三个二进制
（暂存目录内容的副本，时间戳和 cp 那一刻一样）。`git status` 显示成 `?? release/`，
很容易被 `git add release/` 一起提交进去。**打���完要检查 `release/` 里只剩那个 zip**。

原因没查清（每个命令的路径都是对着暂存目录写的），但结论是可靠的：
`ls -la release/` 之后应该是「一个 zip」的状态。

---

## 坑：任务做完时发到聊天端的消息不是完整答案（2026-10-29）

用户报「测试发现实际收到的内容相比完整的最终回复，差了很多」。查下来不是模型的问题，
是通知那一行取错了字段。

### 根因

`sched/channel.py` 的 `notify_event()`：

```python
text = "做完了 %s\n%s" % (task_id, (task.get("note") or (task.get("result") or "")[:300]))
```

- **`note` 排在前面**：那是模型汇报进度的**一句话**（`toolkit_task` 的 note 参数）。
- **模型是被明确要求汇报进度的**：`src/agent.cpp` 的 `build_system_prompt()` 里，
  `task_context` 非空就加一段「This turn works on a QUEUED TASK: … Report on the task
  with toolkit_task (op=update): progress=0-100 and a one-line note of what you just did」。
  → 所以排队任务的记录里**几乎总有 note** → 通知发出去的就是那句「我正在做 X」。
- 没有 note 时才用 `result`，而且**只有前 300 字**。

用真实队列里的 8 个已完成任务量了一下：修复前发出 57～209 字（全是 note），
完整答案是 233～1894 字。

### 修法

- `notify_event()`：**只发最后的完整答案**（`result`），没有答案才退回那句 note
  （不再把 note 当脚注附在后面——用户要的是「仅最后的完整消息」）。
- `task_server.py` 那层**不用改**：`result` 存的就是 agent 的 `out.content`
  （`agent.cpp` 的 `if (!chat.content.empty()) out.content = chat.content;` —— 最后一个
  有内容的轮次 = 最后的完整消息），多轮任务（confirm 后继续）也是后一轮覆盖前一轮，
  正好是「最后的」。实测记录里的 result 是 1600/1894 字这种完整答案 ✓。
- **长答案分段发**（不截断）：`chunks()` 从 `telegram_bot.py` 挪到 `channel.py` 共用；
  Telegram 每段 3800 字（原来就有），**微信原来是一条整发** → 现在也按 1800 字分段，
  每段带同一个 `context_token`。

### 教训

- 「模型汇报进度」和「模型给出答案」是两个字段，通知要的是后者。**别让进度占住答案的位置。**
- 平台限制要分段解决，**不要用「截前 N 字」糊弄**——那是静默丢答案。
- 测试要钉住「完整答案发出去」这件事本身（`tests/smoke_wechat_bot.py` /
  `tests/smoke_telegram_bot.py` 各加了四条：完整答案、note 不顶替答案、长答案分段、
  每个字都到）。

## 与其他应用对接：watcher（2026-10-29）

tea_a2 是被动的，缺的从来不是「再加一个内置功能」，而是**触发**和**出口**。三个方向
（它调别人 = MCP、别人调它 = HTTP/级联、别人那边发生事 = watcher）在
`docs/integrations.md` 里；落地的是第三个：`sched/mail_watch.py`（Gmail/任意 IMAP）。

### 形状

`fetch_new()` 拿新东西 + 书签 → `judge()` 一次 `/api/llm/chat` 出结构化 JSON →
`apply_decision()` 动邮箱 → digest 留痕 → **只在 `needs_me` 时** `notify()` →
`follow_up` 非空就排一个队给 tea_a2。

### 几个刻意的取舍

- **不发信**。最后一步是往草稿箱 `APPEND`（带 `In-Reply-To`/`References`，所以是同一线程的回复），
  发不发由人按。自动发信不是待办功能，是边界。
- **判不准就打扰**：模型不给 JSON / 空回复 / agent 连不上 → `needs_me=True, action=keep`，
  留在收件箱、通知人。任何「猜一个 archive」的兜底都是静默丢信。
- **Gmail 标签用 `X-GM-LABELS`**：归档就是 `-X-GM-LABELS (\Inbox)`（不删、不 COPY）；
  没有这个扩展的服务器退回「建文件夹 + COPY + \Deleted」。`archive()` 里两条路。
- **UIDVALIDITY 变了一切作废**（Gmail 会重置）；`n:*` 搜索在 n 超过最大 uid 时会返回最后一封，
  所以 `uid > last` 要自己再筛一遍。这两条不写就会重复处理老信。
- **`imaplib` 的日期不吃 locale**：`strftime("%d-%b-%Y")` 在 zh_CN 下给「26-10月-2026」，
  服务器直接 NO。要自己拼英文月份（`imap_date()`）。
- **dry-run 不推进书签**（否则真跑时那几封会被当成处理过）；**每次动作前都记账**，
  通知失败也能从 digest 里查。
- **单实例锁**（pid 文件，进程死了会被接管），否则两个 watcher 会把同一封信处理两遍。
- 判读借 agent 的 `/api/llm/chat`，不自己读 provider.yaml —— 换模型只改一个键，
  思考型 provider 的空正文也有 agent 那边兜着。

### 测试怎么钉（`tests/smoke_mail_watch.py`，95 条）

- **假 IMAP 服务器是真的协议对话**：CAPABILITY / LOGIN / SELECT（UIDVALIDITY）/
  UID SEARCH / UID FETCH（literal，imap 的 `_command` 在 `self.literal` 上拼 `{n}`）/
  UID STORE（`X-GM-LABELS` 加与减）/ APPEND（`+ Ready for literal data` 之后才发正文）。
  这样「标签贴没贴上、信移没移出收件箱、草稿是不是回复」是按服务器记录验的。
- 假 agent / 假队列 / 假 Telegram / 假 webhook 一个本地 `ThreadingHTTPServer` 全包
  （路径分流 `bot*`、`/hook`、`/api/tasks`、`/api/llm/chat`）。
- 陷阱：`BaseHTTPRequestHandler` 忘了继承 → `MockWorld() takes no arguments`；
  Telegram 的域要可配（`telegram_api`），否则测试会去打真的 api.telegram.org（这台机器无网时
  每封等 20 秒超时）。

### 现状：Gmail 这条路先搁着（2026-10-29，用户判断）

从没对着真账号跑过。用户看过 Google 现在的风控（应用专用密码也不再是「有密码就能连」：
账号、设备、IP、登录历史一起参与判断，新机器第一次连就可能被拦，拦了还要人工解），
判断不值得为它继续投入 —— **不要再花时间试 Gmail 应用专用密码**。代码是通用 IMAP，
换一家只是 `host`/`port`/`password` 三个值；要真接 Gmail 只剩 OAuth2（XOAUTH2 +
refresh token + Google Cloud 的 OAuth 客户端），入口在 `ImapSource.connect()` 的 `login()`。

### 还缺的（排在 docs/integrations.md 文末）

队列没有「只通知不干活」的记录类型（watcher 只好自己发通知，网页队列里看不到）；没有
`watch.py` 基类（第二个源落地时再抽）；agent 侧没有 `callback_url`；Gmail 只有应用专用密码
（Workspace 关了这条通道就得写 XOAUTH2）；回信之后没有标签闭环。

## 百度网盘同步配置（2026-10-30）

用户的需求：**多台机器共用一份 tea_a2 配置**。配置住在机器本地（`<tea_home>/provider.yaml`
等），换机器就要重抄一遍，而 provider.yaml 里有 API key、模型顺序、peers 令牌。

### 放在 Python 侧（`sched/pan_sync.py`）

和任务队列、watcher 同一个理由：同步哪些文件、远端放哪、冲突了怎么办，都是**策略**，
改一行配置就该生效，不该重新编译；而且同步挂了不影响本体。它不用 C++ 的 HTTP 栈，
只用标准库（urllib / hashlib / hmac / zlib），所以能在没 pip 的机器上跑。

### 百度网盘开放平台的要点（查文档 + 官方 MCP Server 的源码得来的）

- 三种授权：**授权码 / 简化 / 设备码**。这里用**设备码**（`/oauth/2.0/device/code`）：
  终端里不用粘 code，给个网址 + 用户码就行；`scope=basic,netdisk` 必填。
- **access_token 30 天过期**；**refresh_token 只能用一次**，刷新响应里给的是**新的**
  refresh_token —— 所以刷新后必须马上落盘（旧的那个已经废了）。
- 上传是三步：`precreate`（拿 uploadid，rtype=3=覆盖）→ `superfile2` 传分片（4MB 一片，
  multipart，字段名 `file`）→ `create`（isdir=0，合并）。少一步文件就是坏的。
  **两个真机才发现的坑**（2026-10-30 联调）：①**上传域名是动态的** —— 官方文档明说「必须通过
  获取上传域名接口获取，不要在生产代码中固定使用示例域名」；把 `superfile2` 打在
  `pan.baidu.com` 上是 `HTTP 403 页面不存在`（网页前端的 404 页），要打在
  `d.pcs.baidu.com`，更好是先问 `GET d.pcs.baidu.com/rest/2.0/pcs/file?method=locateupload
  &appid=250528&access_token=…&path=…&uploadid=…&upload_version=2.0`（返回 host/servers）。
  ②**分片参数的位置**：`path`/`uploadid`/`partseq`/`type` 都是**查询参数**，multipart 体里只有
  `file`（官方 SDK 的 `location_map` 也是这么写的）。照文档写，别照别人的 SDK 抄。
- 建目录也是 `create`（isdir=1），**目录已存在返回 errno -8**，当成功处理。
- 下载：先 `filemetas`（`fsids` 是 JSON 数组，URL 编码，`dlink=1`）拿 dlink，再顺着 dlink
  下载（dlink 里没有 access_token 要自己补）。
- 错误码：鉴权类的 20016（过期）/ 20017（无效，要重新授权）/ -6（token 无效或 scope 不对）；
  31034 = 风控要验证。errno != 0 一律当失败，不重试到死。
- 官方还发了一个 MCP Server（`github.com/baidu-netdisk/mcp`，SSE 在
  `https://mcp-pan.baidu.com/sse`）—— 要更细的网盘能力（分享、转存、搜索）接它更划算。
- **文档说 precreate「仅支持访问 /apps/{appname} 目录下的文件」**，但官方 MCP Server 传的是
  普通目录（`/来自：mcp_server`）—— 所以普通目录大概率能用。真账号上如果不行，把
  `remote_dir` 改成 `/apps/<应用名>/tea_a2`。

### 三个刻意的取舍

- **只同步配置，不同步历史、也不同步清单**。provider.yaml / tea_agent.yaml / mcp.yaml 同步；
  会话记录、记忆、日志不同步（每台机器自己的历史）；**`workspaces.json` 也不同步** ——
  它是**工作区清单**，里面是本机的绝对路径（`/home/sunkw/...`）和会话计数，搬到另一台上
  （Windows 那台的路径是 `C:\...`）会把它的清单覆盖成一堆不存在的路径。
  **拉取时只写 `files:` 白名单里的文件**：远端包里名单外的（比如上一版留下的
  workspaces.json）跳过并报出来，不写进 tea home；范围改了（少一个文件）会重推一份，
  远端包里不留旧文件。
- **推之前先加密**。provider.yaml 里有 API key，明文躺在网盘里等于把钥匙挂在门上。
  口令 → PBKDF2-HMAC-SHA256（200000 轮 + 16 字节随机盐）→ 64 字节密钥 →
  HMAC-SHA256 当伪随机流做计数器模式加密 → encrypt-then-MAC（标签覆盖 magic+盐+随机数+密文）。
  没口令不推（`allow_plain: yes` 才明文）。
- **两边都改了就不动手**。远端比上次同步新、本地也改了 —— 谁覆盖谁都是猜。判据是三样：
  本地每个文件的 sha256、远端清单（谁在什么时候推的）、本地 state.json（上次两边什么样）。
  冲突时两边都不动，把话说清楚，`--force` 才覆盖。**默默覆盖是同步工具最糟的失败方式。**
  另外：拉之前先备份到 `~/.tea_agent/pan-sync/backup/<时间戳>/`；删除不传播（拉取不会删
  别的机器上的文件）；顺序永远先拉后推。

### 测试怎么钉（`tests/smoke_pan_sync.py`，97 条）

- **假开放平台是协议级的**：设备码、换令牌、刷新、用户信息、列目录、建目录（已存在返 -8）、
  预上传、分片上传（multipart 要自己解析）、合并、filemetas 拿 dlink、下载，一个不落地实现。
  协议写错（比如把 `isdir` 当 1/0 传反）在测试里就会露。
- 钉住的是：配置格式（写错键带行号）、加密（密文里没有明文、口令错解不开、篡改一个字节
  验不过）、打包（名字不许带路径、校验对不上要报错）、授权（令牌 0600、过期会刷新）、
  推拉、**冲突不动手**、`--force` 才覆盖、备份、删除不传播、两台机器拉到同一份、
  **新机器第一次拉**（不该被「冲突」挡住，但本地那份要先备份）、**本地有远端没有的文件**
  （下一次 push 要把它带上去 —— 少了这条它永远传不上去）、**同步范围**：默认名单里没有
  workspaces.json、拉取只写白名单里的文件（名单外的跳过并报出来）、范围改小要重推一份。
- 陷阱：`Syncer` 的状态文件是**每台机器一份**（`home` 参数），不是每个网盘账号一份 ——
  一开始写成全局的，测试里两台机器共用一个 state，冲突永远测不出来。

### 发版：包传到百度网盘，不进 git（2026-10-30 起）

**发布产物（zip）不再提交到 git。** 仓库只留源码和文档；每一版的包传到网盘的
`/tea_a2/releases/<版本>/`，远端留一份 `release-manifest.json`。理由很直白：每版一个
6~40MB 的二进制塞在版本库里，clone 变慢、`git log` 变成噪声，而源码和产物混在一起，
回头想「这版到底发了什么」都不好翻。

```bash
.tea_agent_run/scripts/release.sh 0.18.5                      # 打包 + 上传 + 清理旧版本，一步到位
git add -A && git commit -m "release: 0.18.5"                 # **不**提交 release/*.zip
```

`release.sh` 是这台机器上的流程（`.tea_agent_run/scripts/`，不进 git）：打包 → 传到
`/tea_a2/releases/<版本>/` → **网盘上只留最新的 5 个发布包**（按版本号排，`0.17.10` 比
`0.17.3` 新；像版本号的目录才算发布目录，手工建的目录不碰）。

- `.gitignore` 加了 `release/*.zip` 和 `release/tmp/`；旧的那一版 zip 已经
  `git rm --cached`（文件还在本地，也还在网盘上）。
- **4MB 分片**：百度网盘的上传接口按 4MB 一片传（`partseq` 是片号，`block_list` 给每片
  md5）。分片数 = `ceil(大小 / 4MB)`，整 4MB 一片、最后一片是余数；**小于 4MB 的文件走
  单片**（官方文档那条「首片不得小于 4MB」说的是「非最后一片」；官方 MCP Server 的
  小文件分支也是单片）。实测：6.6MB = 2 片、12MB = 3 片，回读校验都对。
- **回读校验**：传完把网盘上的文件下下来比对 sha256 —— 发版的东西不能只看「上传成功」。
- 清理旧版本：`PanClient.delete_path()`（`opera=delete` 在**查询串**里，`filelist` 是
  路径的 JSON 数组在表单里；照表单发会 errno=2）。删目录要连里面的东西一起删（先删目录，
  再删残留，再删目录）。
- 看网盘上有哪些版本：`python3 sched/pan_publish.py --list`。

### 现状：对着真账号跑通了（2026-10-30）

授权（设备码，扫码）→ 推送 → 远端目录 `/tea_a2/default` 里出现 `config.tea`（加密，2146 字节，
明文里搜不到 API key）+ `manifest.json`（明文清单）→ 另一台机器（空 tea home）拉下来，
两边的 provider.yaml sha256 完全一样 → 冲突检测也验过（两边都改 → 停手，两边都不动）。

**普通目录能用**：文档说 precreate「仅支持访问 /apps/{appname} 目录下的文件」，实测
`/tea_a2/default` 下建目录、上传、下载都正常，不用绕到 `/apps/`。

还没验的：令牌 30 天过期后的自动刷新（真账号上要等 30 天）、配额上限、多账号多组、
大文件（>4MB 的分片）——配置包才 2KB，真实场景里 provider.yaml 也只有几 KB。

### 还缺的

没有「远端更新了就通知我」——现在只有 `watch` 的日志；要通知就把它挂到 watcher 那套出口上。
没有多账号（一个网盘账号只能同步一个 profile，要多组就多账号或者改远端目录）。
没有同步「工作区的 `.tea_agent_run/settings.yaml`」（工作区路径各机器不同，没做映射）。

## 计划：复杂活儿拆成几步，做完汇总（M6，2026-11-02）

Super-agent 的原型里，Worker 各干各的；我们这边多一层：**步骤之间可以互相等**，而且做完要有
一个人把它们**合成**一份交付物。问的是「能不能自主规划、分解、汇总」——答案是能，但**差三样
东西**，这次把它们补上了。

### 原来差什么（2026-11-02 之前的代码事实）

- 队列里**没有父子、没有依赖、没有汇总**：`sched/task_server.py` 里 grep `parent_id` /
  `depends_on` / `aggregate` 全是空的；任务记录只有 `trigger_id` / `thread_id` 两个关系字段。
- **只有一个 workspace 时任务是串行的**：`round()` 里「一个工作区同时一个任务」
  （`One task at a time per project`）。所以「并行子任务」不是加个字段的事——子任务得分到
  不同工作区（机群设备各有各的），或者给计划单开一条并发口子。这次没做，记在这里。
- **只有触发器创建的任务才带 `thread_id`**（`make_task_from_trigger` 才设，`new_task()` 恒为空）。
  直接 `POST /api/tasks` 排的任务不在任何线索里，router 记不住它们。这次计划里的步骤是队列自己
  建的，所以显式挂了 `thread_id`。
- agent 内核的 `toolkit_todo` 是**会话内**的计划：同一个 session 里自己列步骤自己做。它不是
  「一个计划拆成 N 个队列任务」。

### 这次的取舍

| 决定 | 为什么 |
| --- | --- |
| 汇总放在**队列**里，不放 router | router 有「线索」容器和唯一那次模型调用，看起来该归它；但**队列知道最后一步什么时候做完的**，router 只是隔 30 秒看一眼。汇总放队列，计划才不会因为 router 恰好不在就悬着。router 照旧负责**说话**（`task_done` → `speech`） |
| 父任务状态用 `queued` + `kind: "plan"` | 父任务是容器，不干活。**不能用 `running`**：`running_tasks()` 按工作区数运行中的任务，父任务占着槽位的话，同工作区的步骤就永远排不上 |
| 依赖失败 → 依赖它的步骤被**取消** | 等一个永远等不到的东西，就是永远排队。停掉（`cancelled` + 原因）比挂着强 |
| 规划是**独立一步**（`sched/planner.py`），计划写成 JSON 给人改 | 模型拆的步不一定对，而且它不知道这台机器今天能做什么。**计划是建议，不是命令**——中间留人 |
| 步骤数上限 32（`plans.MAX_STEPS`），规划器默认 6 | 「自主」最容易变成「拆出 40 步烧钱」 |
| 汇总只用 `content`，**永远不把 `reasoning` 当答案** | 踩过的坑：deepseek-flash 先思考（reasoning 2000+ 字符），`max_tokens=1200` 被思考吃光 → `content` 空 → 当时回退到 reasoning，**把思考过程写进了最终交付物**。现在：只用 content；空了就重试；`finish_reason == "length"` 就把预算加倍（4000 → 8000 → 16000）再试 |
| 汇总失败重试 3 次，然后计划判失败 | 一个永远汇总不出来的计划不该永远挂着；3 次之后父任务 `failed` 并写明原因 |
| 看门狗加 `plan_stuck` | 步骤都做完了、父任务却一直没写结果——这种「工作做完了但没人交差」的状态，规则化的「卡住」检查看不见（它只看 `running` 的任务）。看门狗是从外面看的那双眼睛 |

### 新的接口

| 方法 | 路径 | 说明 |
| --- | --- | --- |
| `POST` | `/api/plans` | 交一个计划：`{title, goal, steps:[{key,title,prompt,depends_on[]}], workspace_id?, thread_key?, aggregate_prompt?}`。变成一个父任务（`kind: "plan"`）+ 每步一个子任务（带 `parent_id` / `plan_id` / `depends_on`）。同一个 `Idempotency-Key` 只排一次 |
| `GET` | `/api/plans` | 计划列表 |
| `GET` | `/api/plans/{id}` | 计划 + 父任务 + 每步的任务 |
| `POST` | `/api/plans/{id}/cancel` | 取消计划：停掉还在跑的步骤和父任务 |

计划的记录在 `<数据目录>/plans/<id>.json`（**不放根目录**：队列的任务列表会读数据目录下每一个
`*.json`，计划不是任务）。校验在 `sched/plans.py`（不联网，能单测）：步骤要有内容、依赖要存在、
不许互相对着等成环。

### 发版清单的坑（顺手修的）

`release/tea_a2-0.17.4.zip` 里的 `tasks/` 有 `task_server.py`，**却没有它 `import` 的
`triggers.py`** —— 终端用户拿到包，`python3 tasks/task_server.py` 直接 ImportError。
`pack_release.sh` 现在把 `task_server.py` import 的模块（`triggers.py`、`plans.py`）一起打进去，
外加 `planner.py`（用户用得上的规划器）。**以后加一个 `import` 就要看一眼发版清单。**

### 还没做的

- **网页上看不到计划**：队列的页面（`sched/task_ui.html`）只画普通任务卡，父任务现在显示成
  「排队中」的一个任务。计划要能点开看几步、谁在等谁，UI 得改。
- **计划不能中途改**：模型拆错了只能取消重来，没有「replan」（把没开始的步骤换掉）。
- **步骤之间不能传数据**：只能靠同一条线索的上下文（prompt 里带上前一步的结果）。要显式传
  产物（比如第 1 步写了个文件，第 2 步要知道路径），得有个「步骤的产出」字段。
- **并行**：同一工作区的步骤还是串行（见上）。要并行得让步骤分到不同工作区。

## `task_model:`：排队任务用哪个 provider+模型（0.18.1）

provider.yaml 顶层加一行，指定**所有排队任务**用哪个 provider 和模型：

```yaml
task_model: minimax+MiniMax-M3.1-Flash
```

### 为什么是「一个 provider+模型」而不是「每个任务各自」

排队任务和聊天页不是一回事：聊天页用**这个文件的默认**（第一个 provider 的第一个模型），
队列是后台干活、花你托付给它的那张卡。以前队列只有一个硬编码的 `--provider`（minimax），
改它要改 systemd 单元；现在改一行配置就行。

但队列**一次只跑一个 provider**：额度闸门是「一个 provider 的额度」，跑别的 provider 就是
假账（查的是 A 的额度、跑的是 B）。所以这是一条「队列级别的决定」，不是每个任务的决定；
单个任务仍然可以写自己的 `model`（那个优先）。

### 为什么 agent 解析、队列问 agent

provider.yaml 是 **agent 的**文件（它热加载、设置页能改）。如果队列自己再解析一遍 yaml，
同一个文件就有两个主人、两份解析代码——迟早对不上。所以队列**问 agent**
（`GET /api/health` 的 `task_model` 字段），不自己装 yaml 解析器（设备上没有 pyyaml）。

例外：agent 挂了、或者还是不认识这个 key 的老版本时，队列自己**扫那一行**——顶层一个标量，
`split(":")` 就够，不用 yaml。这条兼底让新配置在 agent 没重启时也照样生效。

### 别的取舍

- **优先级**：命令行 `--provider` > `task_model:` > 内置默认（minimax）。命令行是起服务的人
  明确说的，配置文件是机器上的默认。
- **额度闸门跟着走**：闸门查的就是这个 provider 的额度。**provider 没有额度端点 → 队列不开工**
  （除非 `--allow-without-quota`）——这条对「task_model 指到一个不报额度的 provider」同样成立。
- **改完不用重启**：队列 60 秒缓存一次这个值（一分钟之内自己看到）。
- **写错不致命**：少了 `+`、`providers:` 里没有这个 provider → agent 警告一句，这一行当没写。

### 顺手修的：任务的 `model` 字段以前是死的

API 和任务单都收 `model:`，也存进任务记录，但队列的 `Agent.chat()` **只传 provider**，
从不传 model → 模型永远是那个 provider 的首选模型。现在真传了（agent 的 `/api/chat` 本来就
支持 `model`；不认识的模型名按 agent 的老规矩回退到首选）。

## 工具的时间：什么时候开始、用了多久、上限多少（0.18.2）

一个跑三分钟的构建，在界面上和一个卡死的 agent 一模一样：只有一行转圈。用户没法判断
「还在干活」还是「已经死了」，也没法判断「再等一分钟值不值」。**跑得久的工具必须报时间。**

### 三个数

- **`started_at`**（`tool_start` + `tool_result` 都带）：这次调用什么时候开始，ISO8601 UTC
  （毫秒精度，`now_iso8601_ms()`）。
- **`elapsed_ms`**（`tool_result`，早就有）：服务端量的耗时。
- **`timeout_ms`**（`tool_start` + `tool_result` 都带）：这一次的**上限**。
  **0 = 这个工具没有自己的上限**（读文件、记笔记这类毫秒级工具），不是「没有上限」。

`Message`（role == "tool"）也存这两个，所以**刷新页面后数字还在**（`to_store()` /
`from_store()` 各加一行）。

### 上限是真值，不是猜的

`ToolRegistry::timeout_ms(name, args, ctx)` 算这个数，各工具再把**自己正在用的那个**
报上来（`result.meta["timeout_ms"]`）——两边指向同一个值，所以界面上写的和工具真的执行的
不会打架：

| 工具 | 上限从哪来 |
| --- | --- |
| `toolkit_exec` | 命令自己拿到的 `timeout_ms`（没写就用 `command_timeout_ms`，下限 1 s） |
| `toolkit_search` / `toolkit_fetch` | 读超时（`web_tool_timeout_ms`，默认 60 s） |
| `toolkit_fleet` | 15 分钟（一次机群作业不是一次网页请求） |
| `mcp__<server>__<tool>` | 那个 MCP 服务器在 `mcp.yaml` 里的 `timeout_ms` |
| 文件 / 记忆 / 待办 | 没有上限 → 0 |

**MCP 的坑**：发布出来的工具名是 `mcp__<净化后的服务器名>__<工具>`，服务器名太长会被
截断加哈希——所以「从名字反查服务器」不能靠字符串匹配。`mcp_server_prefix()` 是唯一知道
这件事的地方（`mcp_tool_full_name()` 和 `McpRegistry::timeout_ms_for()` 都用它）。

### 秒针在浏览器这边走

服务端只在**开始和结束**时报两次，中间那几十秒是空的——工具没返回，它就一直在等。
所以界面上的「已用 Xs」是**浏览器自己按 `started_at` 走的秒针**
（`web/app.js` 的 `tickToolElapsed()`，每 500 ms 刷一次带 `data-started-at` 的元素）。
这样工具还在跑，用户就知道它还活着；结束的那一刻换回服务端量的 `elapsed_ms`。

### 坑

- **时间只挂在 `tool_start` 上**：模型可以一次请求好几个工具，`tool_call` 是**预告**
  （全都发出来），`tool_start` 才是**真开始**——预告的那一刻工具还没跑，谈「用了多久」没有意义。
- **live 结构签名要带上 `started_at`**：界面按结构签名决定要不要重画，签名不变就不重画——
  工具开始的那一帧不重画，秒针就没有落脚点。
- **`tool_call` 的预告行也会显示「运行中」**：预告 ≠ 真的开始。老样子，没改。

## 一次调用的旋钮：/api/llm/chat 也能带「别思考、便宜、稳一点」（0.18.3）

`/api/llm/chat` 原来只接了 `temperature` / `top_p` / `max_tokens`，**`reasoning_effort`
被静默忽略**——传了跟没传一样。一个机制接口给不出策略组合，就只能当「问一句话」用，
不能当「按我的策略调一次模型」用（比如一个 Firefox 翻译插件：便宜、不要思考、翻译要稳）。

### 现在能带的旋钮

`reasoning_effort`（思考强度）、`temperature`、`top_p`、`top_k`、
`frequency_penalty`、`presence_penalty`、`seed`、`max_tokens`。
`/api/chat` 的**这一轮**也吃同一套（`TurnOptions::knob_overrides`）。

### 三条规则

1. **优先级：请求体 > 机器设置 > 模型自己的配置。** 没人设的旋钮**不会出现在请求里**
   ——网关不认识某个字段会回 400。没设 ≠ 设成 0。
2. **`null` 是「清掉」**：`"temperature": null` 让这个字段离开请求，哪怕模型配置里设了它。
3. **写错了会 400，不会被悄悄忽略**。这是这次改动里最要紧的一条：原来传
   `"temperature": "很冷"` 不报错也不生效，调用方只能靠猜。

### 落点：`llm.cpp` 里的两个函数

```cpp
apply_default_knobs(&request, st, model_info);   // 机器设置 → 模型配置
apply_knob_overrides(&request, body, &knob_err); // 请求体（赢）
knobs_to_json(request);                          // 响应里报「真正发出去的是什么」
```

**为什么放在 llm.cpp 而不是 agent.cpp**：以前这段逻辑写在 `Agent::run` 里，
`/api/llm/chat` 各写一份 —— 两份必然漂移。现在两条路共用一个函数，
`agent.cpp` 里那段内联代码删掉换成 `apply_default_knobs()`，行为一模一样。

### `reasoning_effort` 的两个特例

- **显式值照发**：`supports_reasoning` 只挡着**默认**那一条路。调用方显式写了
  `reasoning_effort`，就发 —— 调用方知道自己的网关。「禁用思考」正是这么用的
  （模型没声明 `supports_reasoning` 也照样发 `off`）。
- **`auto` = 不发这个字段**（不是「自动强度」）。网关不认这个字段时会回 400。
  值原样上线，所以 `none` 这种它自己的写法也照发；不在已知列表里的值会**在日志里
  提一句**（拼错了不会立刻看出来，但至少留了痕迹）。

### 响应带 `knobs`

调用方能确认「我说的禁思考，真的禁了」：
`knobs.reasoning_effort` 是实际值，`knobs.reasoning_effort_sent` 说明字段**有没有上线**。

**但它证明不了网关照做了** —— 网关不认 `off` 就会**忽略**这个字段，模型照样思考。
要绝对不思考，只能选一个本来就不思考的模型。这句话写进了 api.md，不能只写在代码里。

### 顺带修的

- `/api/llm/chat` 以前**不回退**到模型配置里的采样参数（你传就用你的，不传就发 provider
  的默认）。现在跟 agent loop 一样回退，规则统一了。

## 接口文档进二进制：GET /api/doc（0.18.4）

设备上可能没有网、没有仓库、连 `docs/` 目录都没有——但**要查接口的人手上只有这个设备**。
所以 `docs/api.md` 在**编译期就进了二进制**（跟网页资源一起），`GET /api/doc` 从二进制里读出来。

### 三个格式

| 请求 | 回答 |
| --- | --- |
| `GET /api/doc` | 渲染好的 HTML（自带样式，深浅色跟系统走） |
| `GET /api/doc?format=md` | Markdown 原文（`Accept: text/markdown` 也一样） |
| `GET /api/doc?format=json` | `{ok, version, title, markdown, html}`——脚本不用挑格式 |

不认识的 `format` 是 400，不静默当成 html。

### 嵌入机制改了：`tools/embed_assets.cpp`

以前资源只有一个根目录（`web/`），命令行是 `<out> <web-dir> <relpath>...`，
**相对路径既是源文件也是虚拟名**。现在资源不止住一个地方（网页在 `web/`，
文档在 `docs/`），所以改成显式的一一对应：

```
tea_embed_assets <out-dir> <root-dir> <name>=<relpath> ...
```

`name` 是运行时要的虚拟名，`relpath` 是源文件（相对 root-dir）。CMake 里：

```cmake
set(TEA_ASSET_SPECS index.html=web/index.html ... api.md=docs/api.md)
```

**两份资源一份机制**——以后再要往二进制里塞东西（一个图标、一份 schema），
加一行就行，不用改工具。

### 顺带修的 markdown 渲染 bug

`**粗体 `code` 粗体**` 渲染出来是 `**粗体 `code` 粗体**`（星号没变成粗体）。
原因：`inline_md()` 原来按 `<code>` 把文本切成段，**每段单独跑一遍加粗**——
跨着代码块的加粗，第二个 `**` 落在另一段里，永远配不上对。

改成：**先把代码块提出来**（内容存进数组，原地留一个占位符），整段文本跑完加粗/斜体/
删除线**之后**再把代码块放回去。代码块里的 `*` 仍然是字面量（它不在文本里），
而包着代码块的标记现在跨得过去了。

**这个 bug 不只影响文档页**：会话导出（`/api/sessions/{id}/export`）用的是同一个渲染器，
模型回答里一句「**重点 `code` 重点**」以前也是坏的。

### 文档不能落后于代码

`tests/smoke_api_docs.py` 做两件事：

1. **比对字节**：`/api/doc?format=md` 的内容必须跟仓库里的 `docs/api.md` 一模一样——
   改了文档没重新编译，这里会失败（错误信息会说「重新编译」）。
2. **路由覆盖**：`src/server.cpp` 里注册的每一条路由都必须在 `docs/api.md` 里出现过——
   **代码里有、文档里没写的路由**算失败。

第 2 条的坑：两边拼路由的方式不一样（代码 `([^/]+)`、文档 `{sid}`；文档还常带
查询串），所以要先把两边归一成同一个形状再比。归一化写错过一次：
`\[\^/\]+` 里的 `+` 在字符类里是「一个或多个 `]`」，不是「`]` 后面跟个 `+`」——
所以那个替换**根本没生效**，测试却「通过」了（它只是把更多路由算成没写）。
现在的写法是 `\(\[\^/\]\+\)`。

## 原语层也能联网搜索：/api/tools/call 与 web_tools（0.18.4）

DeepSeek 的搜索和抓取是 **provider 上的两个端点**（`/v1/tools/search`、
`/v1/tools/fetch`），不是模型自己执行的工具——tea_a2 去调它们，把结果当工具结果喂回模型。
这在 `/api/chat`（agent loop）里一直能用，但 **`/api/llm/chat` 是原语层，它不执行任何
工具**：想在那条路上搜索的脚本，今天只能自己拼 DeepSeek 的端点。

现在两条路都有了：

- **`POST /api/tools/call`** —— 调一个网页工具，不要模型。
  `{"tool":"toolkit_search","arguments":{…}}` → `{ok, tool, provider, output, elapsed_ms}`。
  只有 `toolkit_search` / `toolkit_fetch` 两个：别的工具要工作区、要会话，属于一轮对话。
- **`/api/llm/chat` 带 `web_tools: true`** —— 一次调用就完事。服务端把 provider 能提供的
  网页工具告诉模型；模型要搜时服务端替它调那个端点，把结果喂回去，模型接着回答（最多 4 轮）。
  回答里带 `web_tool_calls`（服务端替模型做了什么）。

**只有网页工具会被执行**：模型要是调了别的工具，那个调用照旧回到调用方手里——这条路由
答应的是「一次模型调用」，不是「一个 agent」。没开 `web_tools` 时，服务端一个工具都不执行。

### 坑：流式分支里 provider 会被反复调用（真 bug，已修）

`/api/llm/chat` 的流式分支用 `set_chunked_content_provider`，**但没有调 `sink.done()`**。
httplib 的 chunked provider 是个循环：

```cpp
while (data_available && !is_shutting_down()) {
  ... else if (!content_provider(offset, 0, data_sink)) return false;
}
```

`data_available` 只有 `sink.done()` 才会变成 false。所以 httplib 会**一遍又一遍地调用这个
provider**——而 provider 里是「调一次模型」：**同一个问题被问了一遍又一遍，每一遍都计费**，
直到客户端断开。

`/api/chat` 那条 SSE 路由没这个问题：它的 provider 是 `turn->pump()`，pump 结束时
调了 `sink.done()`（那里的注释已经写清楚了为什么：返回 false 会让传输被中断，浏览器报
"Error in input stream"）。

修法就一行：`sink.write(frame...)` 之后 `sink.done();`。

**为什么这么久没人发现**：这条路由的流式分支很少有人用；用的人多半是 `curl` 一次，
看到答案就断了——循环在断开的瞬间停掉，模型也被多问了几次（钱照扣）。

### `resolve_reasoning_echo` 搬到了 agent.h

`/api/llm/chat` 的 web_tools 分支要把助手的 `reasoning_content` 一起发回去（thinking 模式的
网关要求这样，DeepSeek 拒绝这样）。这个判断以前是 `agent.cpp` 里的一个匿名函数，
现在两条路都要用 → 挪到 `agent.h`（实现还在 agent.cpp，因为它要用 `parse_url`，
而 `ParsedUrl` 在 `http.h` 里，config.cpp 不该拖上整个 HTTP 客户端）。

## 发版包带上完整的 sched/ 与 scripts/（0.18.5）

包里的 `tasks/` 一直是**一份手写清单**（`task_server.py`、`triggers.py`、`plans.py`……），
Python 侧每加一个 `import`，打包脚本就得跟着改一次——忘了改，终端用户拿到包就是一次
ImportError。`0.17.4` 就这么翻过一次车（包里少了 `triggers.py`）。

现在**没有清单了**：

```
docs/tea_a2_manual.md
sched/          整个目录
scripts/        整个目录
tea_a2-linux-x86_64-<版本> / -aarch64- / tea_a2-win-x86_64-<版本>.exe
tea_agent.buildinfo
```

（2026-11-10 起这个清单变了，见下面那节。）

**目录名跟仓库里一样**，这一点比「文件全了」还重要：

- systemd 单元（`scripts/a2_task.service`）里写的是 `<路径>/sched/task_server.py`。
  以前包里只有 `tasks/`，单元指向的 `sched/` 根本不存在——**包其实是不自洽的**。
- `scripts/install-units.sh` 用 `$(dirname "$0")/..` 当仓库根，解包后跑它，
  单元里的路径就被换成解包目录 → `<解包目录>/sched/task_server.py` ✓ 现在真的存在。
  所以**解包出来的包现在能自己装服务**（`systemctl --user enable --now a2_task`）。

**打包脚本自己会再查一遍**：打完包后把仓库里 `sched/`、`scripts/` 的文件列表跟包里的
条目比，少一个就中止发版。清单能出错，目录不能。

`__pycache__` 与 `*.pyc` 仍然不进包（脚本打完会清）。
包大了约 300 KB（压缩后）——sched/ 去掉 pycache 是 788 KB，scripts/ 是 172 KB。

---

## 历史留存：GC + 冷数据 gzip（2026-11-06）

**问题**：轨迹（`trajectories/<sid>.jsonl`）本来就有上限（`trajectory_max_turns` /
`trajectory_max_bytes`，按**单个文件**算），但整个工作区的历史只增不减。实测本机：

| 目录 | 大小 |
|---|---|
| `sessions/`（会话记录） | 164 MB |
| `trajectories/`（轨迹） | 96 MB |
| `logs/` | 37 MB |
| `artifacts/` | 36 MB |

**会话记录比轨迹还大，而且一个上限都没有**（一场长对话 1800 条消息 = 4.4 MB）。
另外删会话时轨迹文件**留在盘上**（孤儿）。

**做法**（`src/history_gc.h`、`src/workspace.cpp` 的 `Workspace::gc_history`）：

1. **太旧的删**：`history_max_age_days`（按文件 mtime，会话在用就会刷新 mtime）；
2. **冷数据压**：`history_compress_after_days` → `foo.json` 变成 `foo.json.gz`
   （**真的 gzip**，`gunzip` 能读；miniz 出 deflate，自己包 RFC1952 头尾 + crc32）；
3. **超预算删最旧**：`history_max_bytes`（run_dir 总量，含日志/产物/索引——不是历史的部分
   删不动，所以超了会在 `notes` 里说清楚）；
4. `history_keep_recent`（默认 5）保护最新 N 个会话——**只对预算删生效**，年龄删不保
   （年龄是显式指令；在用的会话 mtime 是新的，删不到）。

**读路径透明解压**：`read_file_maybe_gzip()`（`src/gzip.cpp`）——路径不存在时自动找
`path + ".gz"`。所以被压过的会话照旧能打开、能搜（`load_session` /
`read_json_file_maybe_gzip` / `load_trajectories` / `find_session_workspace` 都走这条）。
会话一旦变热（`save_session` / `save_todos`）就写回 plain 并删掉 `.gz`。

**入口**：

- `POST /api/workspaces/{id}/gc`（body 可覆盖上限，`{"dry_run":true}` 只报告）；
- 每轮跑完自动清一次（同一工作区 10 分钟一次；没设任何上限就**不扫盘**）；
- `tea_agent --gc [--gc-dry-run] [--max-age-days N] [--max-bytes N]
  [--compress-after-days N] [--keep-recent N]`——**服务没开也能清**（设备上「磁盘满了」
  不是启动服务的时刻）。

**坑**：

- `read_file_maybe_gzip(path, out, err, max_bytes)` 的第 3 个参数是 **err** 不是上限，
  传错会编译不过（编译器会拦住，但别浪费一轮编译）。
- `Workspace::open()` 会把 `<run_dir>/settings.yaml` 叠在机器设置上，所以**每个工作区
  可以有自己的一套留存上限**（`history_*` 四个键）。
- `delete_session()` 现在连带删 `trajectories/<sid>.jsonl`（和 `.gz`）——不然删了会话，
  搜索还能搜到它的轨迹。
- `find_session_workspace()` 之前只看 `e.path + "/.tea_agent_run"`（忽略了 `run_dir` 兜底
  路径）和 plain 文件；两处都修了。
- 测试：`tests/smoke_gc.py`（29 项）。

---

## 桌面三件套：截图 / 鼠标 / 键盘（扩展层，Linux 与 Windows 都有了）

扩展层那三个例子（`sched/a2_ext_py/examples/toolkit_{screenshot,mouse,keyboard}.py`）
原来是**只有 Windows 的**（Win32 + SendInput）。这次把 **Linux 补上了**——本机是
KDE Plasma 6 **Wayland**（`DISPLAY=:1` 是 rootless 的 XWayland，Firefox/Konsole 都是
原生 Wayland 程序），所以三个工具都得换一套后端。

**为什么 Linux 上不能用 X11 那套**：

- **XTest 到不了原生 Wayland 程序**。XWayland 是 rootless 的，X11 的指针/键盘事件
  只走 XWayland 那一层；Wayland 程序（这里是浏览器、终端）根本收不到。
  → 键鼠走 **uinput**（内核里的虚拟设备，`/dev/uinput`）：合成器把它当真的键盘
  鼠标，于是每个程序都收得到。实测：uinput 注入的事件被 KWin 转发给了 XWayland
  客户端（`xev` 看得见 MotionNotify/ButtonPress/KeyPress）。
- **XWayland 抓不到屏**。它的根窗口不是屏幕（只有 X11 程序那点内容）。
  → 截图问合成器要：`spectacle -b -n -f -p -o <file>`（约 0.7 s；没有 spectacle
  就 grim / gnome-screenshot / maim；再没有才用 X11 的 XGetImage）。

**坐标是一个空间**：鼠标的坐标 = 截图的像素（屏幕物理像素）。本机屏幕是
1920×1080 物理、缩放 1.1（xrandr 报 1745×982 的逻辑大小）。所以：

- 屏幕大小从 `~/.config/kwinoutputconfig.json`（KDE 的输出配置，`mode.width/height`
  是物理大小，`scale` 是缩放）拿；拿不到就用 xrandr 的逻辑大小 × 缩放。
- 截图缩小过（`max_width`）时，把图片宽度告诉鼠标（`image_width`），它换算回屏幕。
- X11 指针的位置（xdotool）是**逻辑**像素，要乘缩放才是我们的空间；而且 Wayland
  上它只在指针悬在 X11 窗口上方时才跟着动——所以它只是兜底，工具自己记着上次
  放到哪儿。

**中文怎么打进去**：中文不在键盘上（keymap 里没有那个 keysym），uinput 也发不了
任意 Unicode。→ **走剪贴板**：KDE 的 Klipper 有 DBus 接口
（`org.kde.klipper.klipper.setClipboardContents`，用 `gdbus call`），把文本放进去，
再按 `shift+insert` 粘贴。没有 Klipper 就 `wl-copy`/`xclip`/`xsel`。
实测（kdialog 输入框）：`hello 测试中文 tea_a2` 原样进去 ✓。

**输入法会翻译**（本机有 fcitx5 + 云拼音）：开着的时候打 `hello` 出来的是「和来咯」。
→ 工具默认（`ime="auto"`）在打字那一瞬间 `fcitx5-remote -c` 关掉输入法、打完
`-o` 打开。`ime="keep"` 可以不管它。

**模块怎么回传图片**：MCP 的 tools/call 结果可以有 image block，a2 那头已经支持
（`src/mcp.cpp` 收 image、`src/tools.cpp` 的 `tool_mcp` 把它存进工作区并附到对话）。
所以扩展层加了一条约定：模块返回 `{"text": "...", "image": "<路径>"}` →
服务器发一个文本块**加一个图片块**（`loader.py` 的 `call()`、`mcp_server.py` 的
`module_result()`）。模型于是**直接看见屏幕**，不用再 `toolkit_load_image`。

**Linux 后端放在扩展层里**（`sched/a2_ext_py/desktop_linux.py`），不在 examples 里：
uinput 那套（ioctl + struct uinput_user_dev + input_event）有三个文件都要用，
抄三遍不合适。模块用 `from a2_ext_py import desktop_linux` 拿它——扩展服务器启动
时把 `<repo>/sched` 放进了 `sys.path`，所以模块找得到。

**坑**：

- `ctypes.c_uchar` **不存在**（是 `c_ubyte`）——XGetKeyboardMapping 的第一个
  keycode 参数用它。
- `png_size()` 别用整张解码去拿尺寸：1920×1080 的 PNG 在纯 Python 里 unfilter
  要 3.4 s。只读 IHDR（`png_dimensions()`）是 0.03 s。
- ImageMagick 的 `convert` 在这台机器上是有的（`import` 反而报
  「missing an image filename」，别用 `import`）。
- `struct.input_event` 是 `qqHHi`（timeval 两个 long + u16 + u16 + s32 = 24 字节）。
- uinput 设备**用完就销毁**（`UI_DEV_DESTROY`）：每次调用建一个、0.2 s 后销毁，
  合成器认得新设备。建完要 `sleep` 一下，不然第一个事件没人接。
- 键码：X 的 keycode 比 evdev 的**大 8**；布局从 X 服务器读（Xwayland 的键盘布局
  是合成器给的），读不到就用内置的 US 表。
- **内核的字母键码是按物理位置编号的，不是按字母表**：'a'=30、'b'=48、'z'=44。
  所以**不能拿 `KEY_A + (c - 'a')` 算**——那样 26 个字母里错 25 个（只有 'a'
  碰巧对，因为 'a' 恰好是 30）。**逐个具名**：`{'b','B',KEY_B}`。真值看
  `/usr/include/linux/input-event-codes.h`。这个错**在屏幕上完全看不出来**：
  键确实按下去了，只是按错键，远端看到的全是乱码，日志里一点异常都没有。
  `tests/smoke_desktop_keys.py` 钉住它（C++ 表和 Python 兜底表都跟内核头文件比，
  并且禁止出现 `KEY_A + (c-'a')` 这种算式）。
- `fcntl.ioctl` 的常量自己算：`_IOW('U', 100, int) = 0x40045564`（SET_EVBIT）、
  `UI_DEV_SETUP = 0x405c5503`；用旧的 `uinput_user_dev` 写法更省事。
- `/dev/uinput` 本机有 ACL（`user:sunkw:rw`），不需要 root；换机器可能要
  `usermod -aG input`。
- 测「打字」要小心：按键进的是**当前焦点窗口**。测试里先起一个 `xev` 当证人
  （它会打印每个键），或者拿 `kdialog --inputbox` 当靶子（它把输入打到 stdout，
  答案不是猜的）。别在用户正在用的窗口上试。
- **`xev` 是验键盘最好的证人**：`DISPLAY=:1` 下起 `xev -event keyboard`，注入
  事件后 `grep keysym` 就看见本机真正收到了哪个键。比读 `/dev/input/event*` 强
  ——那个节点是 `root:input` 0600，本机没进 input 组读不了。

**测试**：`tests/smoke_ext_desktop.py`（23 项 + `--live` 3 项）。
**装法**：`~/.tea_agent/ext/` 放三个模块 + `~/.tea_agent/mcp.yaml` 注册 a2ext
（`--agent-url http://127.0.0.1:8383`，端口按机器实际的来）。

---

## 隧道（侧载）：让外网访问内网的 tea_a2（2026-11-09 评估）

**问题**：客户设备在内网，运维只能远程桌面（ToDesk/RustDesk）进去再点内网的 a2。
**设想**：单二进制走 WebRTC 数据通道 + STUN 打洞，代理 a2 的 HTTP 传输。

**结论：可行**（已实测，见下）。设计细节在 [docs/tunnel.md](docs/tunnel.md)。

**第一原则（用户定的）：a2 不依赖隧道。** 隧道是**侧载（sidecar）**，不是 a2 的模块：

- 内网那台：侧载连 `http://127.0.0.1:8383`，**a2 一行代码都不用改**。
- 外网那台：侧载在本机开 `127.0.0.1:9931`，运维的 a2 只是知道这个地址
  （`toolkit_exec` + curl；`--api-token` 只在 `/api/status`、`/api/exec` 时才要）——
  a2 本来就只会说 HTTP，零改动。
- 三个角色：内网侧载 / 公网 broker（信令 + 中继兜底）/ 外网侧载。
- 两种模式：**中继**（永远可用）+ **P2P**（打洞成功时直连）；隧道里跑同一套
  帧化 HTTP，外层换「字节从哪来」，回退逻辑只有一处。

**为什么必须是侧载（不只是风格问题）**：

- libdatachannel 0.19+ 要 **mbedtls ≥ 3**（`find_package(MbedTLS 3 REQUIRED)`），
  a2 自带的是 **2.28.9 LTS**。两份 mbedtls **不能链进同一个二进制**（符号同名、
  结构体不同）。塞进 a2 就得先把 a2 的 mbedtls 升到 3.6 LTS；做成侧载就各带各的。
- 顺带查过：`src/tls.cpp` + `src/http.cpp` 用 mbedtls 3.5 的头文件**原样编译通过**
  （只用到 25 个标准 API）。所以真要升级 a2 的 mbedtls，移植量不大——但那是另一件事。
- 体积：侧载 strip 后约 2.4 MB；**a2 本体不变**（4.89 MB strip 后）。

**实测（2026-11-09，本机）**：

| 平台 | 静态构建 | 链接 | 体积 |
| --- | --- | --- | --- |
| Linux x86_64 | ✅ | ✅ | 2.38 MB (strip) |
| Windows x64 (mingw 交叉) | ✅ | ✅ | 3.91 MB |
| Linux aarch64 (Arm GNU 11.3 交叉) | ✅ | ✅ | 2.80 MB |

HTTP 真的跑在数据通道上：`GET /api/health` → `HTTP/1.1 200 OK`。
原型 + 一键构建脚本：`tools/tunnel_probe/`（见那目录的 README）。

**STUN 探测**（手写 30 行 RFC 5389 binding 请求）：打 `stun.l.google.com` 拿到
reflexive 地址 `39.65.223.83:60567` → 本机 UDP 出站正常、是 cone 类 NAT。
**但企业内网大概率是对称 NAT，STUN 单打洞会失败** → TURN/中继兜底是必需品。

**坑**：

- `MBEDTLS_SSL_DTLS_SRTP` 默认关，而 libdatachannel 的 DTLS 要
  `mbedtls_ssl_conf_dtls_srtp_protection_profiles()` → 编译报
  `'srtpSupportedProtectionProfiles' was not declared`。打开它。
- Windows 静态链接：消费者要 `-DRTC_STATIC`（否则一堆 `__imp_` 未定义），
  usrsctp 还要 `-liphlpapi`（`GetAdaptersAddresses`）；**没有 `-ldl`**（Linux 才有）。
- ICE 候选早于 `setRemoteDescription` 会被丢（`Got a remote candidate without
  remote description`）→ 先缓存，等描述到了再补。
- libdatachannel **建数据通道时会自动产生 offer**：`onLocalDescription` 必须在
  `createDataChannel` **之前**注册，否则 offer 丢了；之后再
  `setLocalDescription(Offer)` 会报 `Unexpected local description in signaling
  state have-local-offer`；服务端那边 answer 也会自动产生（状态已是 stable 时
  再手动 answer 会报 `Unexpected local desciption type answer`——libdatachannel
  的拼写错误照抄）。
- libdatachannel 的 tarball 里 **子模块是空的**（plog/usrsctp/libjuice），要手动塞。
- mbedtls **3.6 LTS 的源码树拆成了 `framework/` 子模块**（tarball 里空的），
  3.5.x 没这个问题——vendor 时注意版本。
- 这台机器上 `git clone` GitHub 会被 reset 掉，**用 codeload 的 tar.gz**。

**还没验证**：真实对称 NAT 的打洞、TURN、macOS、SSE 长连接穿隧道不被缓冲、
同一台 a2 被多个侧载并发连。

**要不要自研**：先用 frp 的 `xtcp`（自带 STUN 打洞 + 中继回退）在 1 个真实客户
环境验证「外网能不能稳定访问内网 a2」+ 量打洞失败率，再决定要不要自研 P2P 段。

---

## 隧道：客户已确认支持 NAT 打洞（2026-11-09 追加）

**新信息**：客户那面**确认支持 NAT 打洞**。于是 P2P 从「第二阶段优化」变成**主路径**，
broker 的角色也变轻了：**STUN 服务器 + 信令服务器**（几百字节，**看不到内容**），
中继只是兜底。阶段计划相应调整：

| 阶段 | 内容 | 验收 |
| --- | --- | --- |
| P0 | 现场跑 `nat_probe.py`（真客户那台 + 运维那台） | 两边都打印「P2P 打洞成立」 |
| P1 | 侧载 + broker + libdatachannel/ICE（**P2P 主路径**） | curl `http://127.0.0.1:9931` 就能驱动内网 a2；日志显示走 P2P |
| P2 | 中继兜底（自动切换）+ 多设备台账 + 令牌吊销 | 打洞条件没了时**用户无感**切中继 |
| P3 | TURN（coturn）——给「外网侧也是对称 NAT」的运维同事兜底 | — |

**打洞要满足三个条件**（客户的确认只覆盖第一个）：
① 内网侧 NAT 是 cone 类（对称 NAT 基本没戏）；② **外网侧**（运维同事的机器）
也要能被 ICE 发现（有公网 IP 或 cone 类 NAT）；③ 两边能 UDP 到 broker
（ICE 第一步就是问 STUN；公共 STUN 在企业网里常被屏蔽/劫持 → **STUN 放 broker 上**）。

**`tools/tunnel_probe/nat_probe.py`**（新，纯标准库，Python 3.6+）：两台机器各跑一条，
人肉复制一行 token，判定「srflx ↔ srflx 打洞成没成」+ **NAT 类型**（问几个 STUN 服务器，
看映射端口是否一致）+ 往返延迟。那两行输出就是验收依据。
自检：`nat_probe.py agent --port 45999 &` + `nat_probe.py client --direct 127.0.0.1:45999`。

**坑**：

- NAT 判定要问**几个不同的 STUN 服务器**才准（只问一个，端口一样可能只是碰巧）；
  所以第一个 STUN 有回应就先印 token（别让人等），再继续问后面的。
- 打洞包 **5 个/秒**就够（写成洪水会被网关丢，还不礼貌）。
- 本机自测（回环）会打出「P2P 打洞成立」，但那**只证明脚本逻辑对**，不证明 NAT 能被打洞
  ——本机自测走的是 `--direct 127.0.0.1`，跟 NAT 无关。

---

## 隧道：客户网络画像 = 家用路由器出口（2026-11-09 追加）

**新信息**：客户侧的网络出口就是**一台家用路由器**；外网侧条件、到 broker 的 UDP 路径
都确认可用 → **打洞的三个条件全满足，P2P 直连是主路径，可以直接进 P1**。

**但「家用路由器」≠「没有运营商 NAT」**：家用宽带常有 CGNAT（100.64/10），
那从公网看就是**对称 NAT**，打洞必败。**唯一的判据是实测**：
`nat_probe.py` 问几个不同的 STUN 服务器看映射端口是否一致（cone / symmetric）。
客户口头说「支持」不算数，跑一次 5 分钟的脚本才算数（见 `docs/tunnel_ops.md`）。

**源码核实（libjuice 0.x，deps/libjuice/src/）**：

- **ICE 自带 NAT 保活**：`agent.c` 的 `STUN_KEEPALIVE_PERIOD` + consent freshness
  → 家用路由 30~120 秒的 UDP 空闲超时不用自己写心跳。但**侧载别在没请求时主动关连接**，
  保活就白搭了。
- **libjuice 自带 server 模式**：`juice_server_create`（`juice.h`）→ 同一个库能当
  **STUN 服务器**；给了 credentials 就能开 **TURN 中继**（`max_allocations` /
  `relay_port_range` / `realm` 都现成）→ **broker 一个进程搞定 STUN+信令+TURN，
  不用装 coturn**（P3 从「引入 coturn」变成「broker 开个开关」，0.5 天）。
- libjuice 的 `juice_config_t` **没有 keepalive 字段**（保活是内部实现的）；
  `rtc::Configuration`（libdatachannel 0.22）也没有 ICE keepalive 选项——
  要调只能改 libjuice 或自己在应用层做。

**broker 端口建议**：信令走 **TCP 443**（一定通），STUN 同时监听 **UDP 3478 + UDP 443**
（有些网络只放行 443）。

**家用宽带双栈**：设备和运维侧都有公网 IPv6 的话，ICE 会直接拿到 IPv6 host candidate，
**连打洞都不用**，NAT 那层的问题直接消失（不用专门做，ICE 自己会选）。

**新增文件**：`docs/tunnel_ops.md`（一页纸现场指引：两台机器各一条命令 + 验收标准 +
打不通怎么办），`tools/tunnel_probe/nat_probe.py`（现场验证脚本）。

---

## 隧道：第一次现场实测 + 判据踩坑（2026-11-09）

在 36.112.70.164 那台（家用路由器出口）跑了 `nat_probe.py agent`：

```
[agent] STUN stun.l.google.com:19302 -> 反射地址 36.112.70.164:41904
[agent] NAT 判定：symmetric（映射端口 stun.l.google.com:19302:41904,
                              stun1.l.google.com:19302:41904,
                              stun.cloudflare.com:3478:44839）
```

**这个「symmetric」是我工具下早了结论。** `stun.l.google.com` 与
`stun1.l.google.com` **是同一个 IP**（74.125.250.129，Google anycast，
本机 getent 验证过），它们映射端口一样是必然的，什么也证明不了。
有信息量的只有「换 IP 就换端口」→ 正确分类是 **address-dependent**
（映射依赖目标地址），不是 symmetric（连目标端口都依赖）。
**教训**：判 NAT 类型必须用「**同一个 IP 的不同端口**」做对照才算数；
不同 IP 端口不同只能说明「映射依赖目标地址」。

**工具已改**（`nat_probe.py`）：

- 默认 STUN 列表换成 `stun.l.google.com:19302` / `stun.cloudflare.com:3478` /
  **`stun.nextcloud.com:3478` 与 `:443`（同一个 IP 46.225.95.169 的两个端口，
  专门用来测 symmetric）** / `stun.miwifi.com:3478`（国内的，省得出不去 google）。
- 每条记录打印**服务器的 IP + 映射端口**（原来只打印端口，看不出是不是同一个 IP）。
- 三分类 + 直接给「含义」：`cone`（基本必成）/ `address-dep`（不一定成，看过滤规则，
  必须实测）/ `symmetric`（大概率失败 → 必须有 TURN）。四种合成数据都验过。

**由此带来的架构简化（重要）**：**「打不通就回退」不用我们手写 if/else——ICE 自己会做。**
ICE 的候选类型里本来就有 relay（TURN）候选：侧载 ICE 配置里给一个
`turn:broker(带凭据)`，ICE 打洞失败时会自己选中继。
所以 broker = **STUN + 信令 + TURN 中继一个进程**（libjuice server 模式，给凭据就开 TURN），
侧载只管配两个 iceServers。**TURN 从 P3 提前到 P1.5**（0.5~1 天），
把「打不通」从事故降级成降速。

**顺带**：broker 侧 TURN 走的是标准协议 → **broker 作为中继方看得到明文**
（token/prompt/文件内容），这是 TURN 的固有属性，安全边界那节要写清楚。

---

## 隧道：zonekey 第二次实测 + 两个补丁（2026-11-09 晚）

36.112.70.164 那台第二次跑（`--wait 1200`），输出仍是**旧版脚本**的格式
（没有打印服务器 IP）——说明 zonekey 上那份是旧拷贝，要更新。
数据形态与第一次一致：Google 两个域名同一端口、Cloudflare 另一个端口
→ 仍是 **address-dependent**（换 IP 就换端口），映射端口每次不同是正常的。

**补丁一：NAT 过滤才是打不通的常见原因（比映射更隐蔽）。**
NAT 有「映射」和「过滤」两件事，上面测的是映射。家用路由的过滤规则通常是
**「只放行我主动联系过的地址」**（address-dependent filtering）→ 死锁：

```
客户端 ──(打洞包)──▶ 内网公网地址:端口   ✗ 被内网 NAT 丢了
内网侧收不到 → 不知道客户端在哪 → 不回包 → 死锁
```

**解法：broker 兼「打洞引导器」（几十行，不是 TURN）**：
broker 自己就是 STUN 服务器 → 天然知道双方 srflx 地址 → 它给内网侧发一个带
「对端在 X:Y」的包（来源是 broker 自己，而内网侧刚向 broker 问过 STUN →
broker 地址在放行名单里 → **收得到**）→ 内网侧主动打过去 → 它的 NAT 放行对端 →
对端打回来的包就进得来了。

**补丁二：回退不用手写。** ICE 候选本来就有 relay(TURN)：侧载 ICE 配置里给
`turn:broker(凭据)`，ICE 打不通时自己选中继 → broker = STUN+信令+TURN 一个进程
（libjuice server 模式，给凭据即开 TURN）→ **TURN 从 P3 提前到 P1.5**（1 天）。
⚠️ TURN 中继时 broker 看得到明文（token/prompt/文件）——TURN 的固有属性。

---

## 隧道：打洞实测失败 → 主路径改成中继（2026-11-09 晚，zonekey）

把新版 `nat_probe.py` 复制到 `root@192.168.12.12:/opt/zonekey/`（md5 一致）并启动：

```
[agent] NAT 判定：symmetric
[agent]   依据：同一个 IP(46.225.95.169) 换个端口，映射端口就变（27889, 46693）
[agent]   stun.l.google.com:19302    ip=74.125.250.129  端口 19302 -> 映射端口 32940
[agent]   stun.cloudflare.com:3478   ip=162.159.207.0   端口 3478  -> 映射端口 50917
[agent]   stun.nextcloud.com:3478    ip=46.225.95.169   端口 3478  -> 映射端口 27889
[agent]   stun.nextcloud.com:443     ip=46.225.95.169   端口 443   -> 映射端口 46693
[agent]   stun.miwifi.com:3478       ip=111.206.174.2   端口 3478  -> 映射端口 26208
```

**打洞实测（外网那台 = 本机，NAT 是 cone，路由确认不经 VPN 直出公网）：**

```
[client] NAT 判定：cone（所有服务器映射端口都一样 50906）
[client] 目标 36.112.70.164:32940，开始打洞…
[client] 发了 23 个包，收到 0 个回包 → 打不通
```

对端 agent 也是 0 个包。**结论：教科书式 STUN 打洞在这个网络上失败。**
家用宽带 + 家用路由器 → 运营商侧大概率还有一层 CGNAT → 对外就是对称 NAT。
**「客户支持打洞」只答了「UDP 出站通」这半句。**

**计划改（这是实测带来的最大变化）**：

- **中继（TURN）从 P1.5 提前到 P1，成为主路径**；直连降级为 P2 的优化。
- 侧载 ICE 候选同时给 `stun:broker` 和 `turn:broker(凭据)` → **切换由 ICE 做，不用手写**。
- broker = **STUN + 信令 + TURN 一个进程**（libjuice server 模式，给凭据即开 TURN，不用 coturn）。
- 「打洞引导器」（broker 主动把对端 srflx 推给对方，绕过入站过滤）仍然值得做，放 P2。

**修正一个之前说错的地方**：~~TURN 中继时 broker 看得到明文~~ → **不对**。
WebRTC 的 **DTLS 在两个端点之间终结**，TURN 只转发 **DTLS 密文**，
broker 看得到包的大小和节奏，看不到 token/prompt/文件。
反过来，**自己写「HTTP 式中继」才会让 broker 看到明文** → 选 TURN 多一个隐私理由。

**本机（sunkw-legion）自测**：NAT 判定 address-dep（换 IP 换端口，同 IP 换端口不变）
→ 不是最坏的对称 NAT；STUN 反射地址 39.65.223.83。**到 36.112.70.164 的路由经 172.16.1.1
正常出网，不走 VPN** → 本机可以充当外网侧的测试机。

---

## 隧道：反向测 + 改成忠实 ICE 的两阶段协议（2026-11-09 晚）

**第一轮测试协议本身有缺陷**：那时内网侧是「被动等回包」，它不知道外网在哪，
所以没有主动打洞；而**真实 ICE 是双方都知道对方地址、都主动打**
（NAT 的入站放行规则要靠「双方都发过包」才打开）。已把 `nat_probe.py` 改成两阶段：

```
probe  → 打印 NAT 判定 + token（<ip>:<port>:<rand>）   两边各跑一次，token 互换
punch  → --mine <自己的token> --peer <对方的token>     两边同时跑，互相主动打洞
```

⚠️ **两边必须用同一个 STUN 服务器**（脚本会打印「用的 STUN 服务器」）——
对称 NAT 映射端口随目标变，只有「双方经同一个服务器看到的地址」才可比。

**三种组合的实测结果（全部失败，两边都 0 收 0 发）**：

| 组合 | 结果 |
| --- | --- |
| 内网 agent / 外网 client，单向打 | 23 包 0 回包 |
| 外网 agent / 内网 client，单向打 | 25 包 0 回包 |
| **两边同时主动打（真实 ICE）** | 各 100 包，0 回包 |

→ 结论不变而且更硬：**这条网络（家用宽带 + 家用路由器，36.112.70.164）打洞不通**。
且「内网侧收到 0 个包」说明**运营商 CGNAT 很可能直接丢弃外来 UDP**（不只是 NAT 类型问题）。

**计划不变**：中继(TURN) 是 P1 主路径，直连是 P2 优化；
**broker 的「打洞引导器」仍然值得做**（在允许打洞的网络上能把直连救回来）。

**本机（sunkw-legion / 172.16.1.219）**：NAT 是 cone（映射端口恒定），
但**入站过滤是端口级的**（收到 zonekey 的包时源端口已变 → 被丢）。
到 36.112.70.164 的路由经 172.16.1.1 正常出网、不走 VPN → 可充当外网侧测试机。

---

## 隧道：broker 落到 VPS 上（2026-11-09 定）

用户决定**建一台 VPS 跑 broker**（STUN + 信令 + TURN 一个进程）——
这是唯一必须站在公网上的东西（自己家/办公室的机器没公网 IP 或 IP 不固定）。

**VPS 准备清单**（详见 `docs/tunnel_broker.md`）：

| 项 | 值 |
| --- | --- |
| 规格 | 1 核 / 1 GB / 20 GB 起步（broker 闲着，中继转发是 IO） |
| 地区 | **香港/新加坡**（免 ICP 备案；大陆要备案要几周，省下的时间比 20 ms 值钱） |
| 端口 | **443/TCP 信令**、**3478/UDP STUN**、**443/UDP STUN 备用**、**5349/TCP TURN over TLS**（UDP 全封时的救命通道）、**49160-49260/UDP TURN 中继池** |
| 成本 | 轻量机 ¥30~60/月；**带宽另算**（中继模式下所有会话流量过 VPS，DTLS 密文） |

**两条容易被忽略的**：
① 云厂商**安全组 + 机器内 firewall 是两层**，只开一层不通；
② **TURN over TLS（5349/TCP）是保险**：客户网络 UDP 全封时，整条隧道退化成
一条普通 TLS over TCP 也能通（libjuice 支持 `TurnTls`）——**这条不能省**。

**带宽是真正的成本**：流量小的场景（远程问几句、看看状态）一个月几十 MB 几乎不花钱；
经常传文件/看视频就明显上去 → 要么加带宽包，**要么把 broker 放到客户自己的公网机器上**
（协议一样，流量不出客户网络，也没有我们的带宽账单）。

---

## 网页终端：鼠标选文字（2026-11-10）

终端画面是**自己画的**（`web/app.js` 里那个小型 VT100 模拟器 `TermScreen`，
每次输出都 `innerHTML` 重建一遍），所以**浏览器自己的选区在这里用不了**：
画面一重建，原生选区当场就没了。于是选区只能自己实现一套。

### 三件事

1. **选区记「绝对位置」** = `行号 * 列数 + 列号`，选中的格子是 `[from, to)`。
   - 行号要**稳**：内容滚进回滚缓冲（`back`）时行号不变（`all = back.concat(lines)`
     的下标天然不变），只有回滚缓冲满了（2000 行）丢掉最老的一行时，
     `TermScreen.dropped` 加一，把下标补回来 → **新输出不会把选区冲掉**。
   - 列数一变（窗口改大小）绝对位置就没意义了 → 改大小、清屏、新会话都清掉选区。
2. **命中测试用 DOM 量宽度**，不用「格号 × 字宽」：
   - 中文在等宽字体里占两格，按格子数算会偏（选中的位置会错一格）；
   - 做法：在渲染出来的行里找**指针压着的那个字符**（TreeWalker + Range + 二分），
     字符下标就是格号（模拟器里一个格子正好一个字符）。
3. **高亮画在行里的 span 上**（跟着文字流走），所以宽度自然对得上；
   底色用行内 `background-color: … !important` 盖住终端自己写的背景色（字色不动）。

### 交互

| 操作 | 效果 |
| --- | --- |
| 按住左键拖 | 选一段（往后拖算到指针压着的字符，往前拖算到它之前） |
| 双击 | 选一个词（`-` `.` 算词内字符，`tea-sel-marker` 是一个词） |
| 三击 | 选整行 |
| 松开鼠标 | **自动复制**（并弹「已复制 N 个字符」） |
| 右键 | 菜单：复制 / 粘贴 / 全选画面 |
| 工具栏「复制」 | 有选区就复制选区，没有就复制整个画面 |
| Esc | 清掉选区 |

### 坑

- **剪贴板**：`navigator.clipboard` 只在**安全上下文**（https / localhost）里有；
  局域网 http 上访问时它根本不存在 → 必须留 `execCommand('copy')` 那条老路
  （`legacyCopy()`，仓库里本来就有）。复制用的临时文本框会**抢焦点**，复制完要
  `shellFocus()` 把键盘还给终端。
- **Esc 会被终端吃掉**：`SHELL_KEYS.Escape = '\x1b'`，文档级 keydown 里「键盘归终端」
  那条分支会先把 Esc 送进 shell 然后 `return`，后面的 Esc 分支根本走不到 →
  清选区要放在那条分支**之前**。
- **鼠标按下时别 `preventDefault` 之外的事**：浏览器的默认动作会把焦点抢走，
  所以 `mousedown` 里 `preventDefault()` + `shellFocus()`（焦点还给隐藏的输入框）。
- 选区状态放在 `shell.sel`（**不是 DOM 上**）：画面重建以后还在，
  `shellRender()` 每次按它重画高亮。
- 测试要**重试**：shell 的输出是异步来的，画面可能在「量位置」和「拖」之间滚一行 →
  `tests/ui_shell.mjs` 里是「量 → 拖 → 看选中的对不对，不对就再来一次」。

---

## 发版包：一个 zip，三个平台目录（2026-11-10 改）

**以前的规矩**：a2 本体一个包（`tea_a2-<版本>.zip`），隧道侧载另一个包
（`tea_a2-tunnel-<版本>.zip`）。两个包要**一次传完**——`pan_publish.py` 每次运行都重写
`release-manifest.json`（只列这一轮的文件），分两次传的话后传的会把先传的从清单上抹掉。

**现在的规矩**（用户定的）：**一个 zip 全齐**，平台分目录：

```
tea_a2-1.2.3.zip
  linux_aarch64/tea_a2
  linux_x86_64/tea_a2
  win_x86_64/tea_a2.exe
  a2_broker-linux-x86_64-<版本>     broker（只在公网那台上跑，不进平台目录）
  docs/ sched/ scripts/ provider.yaml.sample 如何配置模型.txt
  nginx-stream-tunnel.conf tea_agent.buildinfo
```

- **平台目录里的文件名不带版本号**：目录名已经说明平台了，版本在包名和 `buildinfo` 里，
  脚本取文件不用猜名字（用户拿到包：看自己是哪台机器 → 进目录 → 拿 `tea_a2`）。
- `a2_broker` 只跑在公网那台机器（VPS）上，客户设备用不到 → 留在根目录，不进平台目录。
- 隧道那三个平台都要（侧载要塞到客户设备旁边），所以进平台目录。
- `docs/tunnel.md` 与 `nginx-stream-tunnel.conf` 跟着一起走：隧道二进制在包里，
  说明不能不在。
- 打包脚本打完包**自己再查一遍**：三个平台的 `tea_a2` 一个都不能少，
  `sched/` 与 `scripts/` 的文件列表也一个都不能少 → 少一个就中止发版。
- `pack_tunnel.sh` 这个脚本**删了**（隧道包没有了），`release.sh` 照旧传那一个 zip。

**发版顺序**（别搞反）：

```
bump_version.py 1.2.2 1.2.3   →   提交（工作区必须干净！）   →   三个平台都构建
   →   rm -rf release/tmp   →   scripts/pack_release.sh <版本>   →   pan_publish.py 传网盘
   →   提交 + push
```

**为什么先提交再构建**：`tea_agent.buildinfo` 记的是 commit，工作区脏了它就写 `-dirty`，
发出去的包说不清自己是从哪个提交来的（三个平台的 buildinfo 都是构建时现写的）。

---

## 传输层压缩：答案可以 gzip（2026-11-10）

**为什么做**：隧道（`tea_a2 tunnel`）把这些字节原样搬到手机信号/VPN 上。隧道这一层
（SCTP/DTLS）**不能压**——SCTP 没有压缩扩展，DTLS 的 TLS compression 早就被
TLS 1.3 删了，libdatachannel 也没有压缩开关。所以省带宽只能**在 HTTP 里面做**：
a2 收到 `Accept-Encoding: gzip` 就把答案压了再发。

**做了什么**：

- `src/http_gzip.{h,cpp}`：`accepts_gzip()`（认 `Accept-Encoding` 的 q 值与 `*`）+
  `content_type_compressible()`（只压文本类；`text/event-stream` 不在这里）。
- `src/gzip_stream.{h,cpp}`：miniz 上的**流式** gzip（`tdefl_compress_buffer` +
  `TDEFL_SYNC_FLUSH`），一帧压完立刻 flush，所以 SSE 压完还是流。
- `src/server.cpp`：`set_post_routing_handler` 里压普通回答（正文在内存里的那些）；
  四条 SSE 路由（`/api/chat`、`/api/chat/attach`、`/api/turns/{id}/events`、
  `/api/llm/chat` 的网页工具流）用 `gzip_stream()` 包一层 provider。
- 回归：`tests/smoke_http_gzip.py`（35 项）。e2e 157 项照旧全过。

**踩的坑（重要）**：**httplib 的 `set_header()` 是「加一行」，不是「换一行」**
（`headers.emplace()`，Headers 是 multimap）。改 `Content-Length` 时如果直接
`set_header`，回答里会有**两行 Content-Length**：第一行还是压缩前的老长度，
客户端按它等后面的字节 → **永远等不到 → 浏览器报「数据错误」，页面打不开**
（Firefox：「数据无效」；curl：`IncompleteRead`）。
修法：先 `res.headers.equal_range(key)` 把旧的 erase 掉，再 `set_header`——
本仓库的 `replace_header()` 就是干这个的。

**另一个坑**：SSE 的 provider 会被 httplib **反复调用**（直到 `done()`），
所以 gzip 的流状态不能放在 provider 的局部变量里 → 用 `shared_ptr<GzipStreamState>`
跨调用共享。

**效果**：首页 31 KB → 8.9 KB，`app.js` 359 KB → 108 KB（约七成）。

## 隧道里的终端：侧载自己开一个 shell（2026-11-11）

**为什么做**：隧道已经能把外网接到内网那台机器，但接过去的是 **a2 的 HTTP**。
现场真正缺的是「能敲命令」——设备上常常**根本没有 a2**，只有一个侧载；
或者 a2 在跑，但它的网页给不了一个能交互的 shell。

**关键约束（不变）**：**隧道还是字节透明的**。不发明「终端专用协议」，
不往隧道里塞第二种帧。做法是：**侧载在它自己那台机器上开一个 HTTP 服务**
（真的 pty / ConPTY），隧道照旧把浏览器和它之间的字节原样搬过去。

**做了什么**：

- `src/tunnel_term.{h,cpp}`：侧载里的 HTTP 终端服务。复用 agent 的
  `ShellSession`（`src/shell*.cpp`，Linux 上 pty、Windows 上 ConPTY），
  接口是 `/api/term/*`（形状和 a2 的 `/api/shell/*` 一样）。
  只听 `127.0.0.1` 的随机端口——它只通过隧道被访问。
- 侧载接线：`--target terminal`。agent 侧起这个服务，把 `--target` 换成它；
  client 侧从信令里知道「对面是终端」（两条消息：`ask-target` / `target`，
  broker 原样转发给房间里的另一头）。
- `web/term.js`：VT 引擎（屏幕模型、颜色、按键映射）从 `app.js` 里抽出来，
  **agent 的终端和隧道终端共用同一个引擎**，两个屏幕长得一模一样。
- `web/tunnel_terminal.html` + `web/tunnel_terminal.js`：隧道终端的页面
  （自己画的选区、滚轮回滚、上传下载）。
- CMake：隧道工程（`tunnel/`）多编 `src/shell*.cpp` + `util` + `platform_fs`
  + `log`；网页资源**单独一张表**（`build/generated-tunnel/`）——
  agent 的那张表里还有整个聊天界面，侧载背着没用的几百 KB 没意思。

**踩的坑**：

- **页面是从远端送过来的**：浏览器打开的是 client 侧的本地端口（9931），
  拿到的 HTML 是**远端那个终端服务**的。所以页面里的请求全用**相对 URL**，
  走的还是同一条隧道——不需要任何「隧道专用」的浏览器端逻辑。
- **httplib 的 `set_content_provider`** 自己不管文件的生命周期：响应析构时
  才关，所以文件句柄得用 `shared_ptr` 兜着（否则下载大文件时句柄泄漏）。
- **浏览器测试里 `Input.dispatchMouseEvent` 的 `mouseWheel` 在后台标签页里
  不返回**（合成器不接手这个标签页，CDP 一直等）→ 测试里改成页面内自己派发
  `WheelEvent`。共享一个 Chrome 时更要小心。
- **拖动选区**：往后拖时「指针压着的那个字符」要**算进**选区，往前拖时
  要**算到它之前**——app.js 里那套 `after`（指针在字符的哪半边）的逻辑
  少了这一句就会少选一个字符（隧道终端第一版就少了一个）。
- **包里的 `docs/tunnel.md` 改了就要重打包重传**（运维同事照着它做）。

## 重启不再打断正在跑的对话（1.2.12）

**问题**：`systemctl --user restart a2` 是「上新版本」的动作，通常在**另一个窗口**里敲——
而敲的人往往正在跟这个 agent 说话（今天上午就是这样连着三次掐掉了
video_analyse 那一轮：08:25:54 / 08:27:59 / 08:30:38，每一次的轨迹都写着
`cancelled: true`）。以前 SIGTERM 立刻把进程拆了，**正在跑的那一轮当场死掉**，
回答永远不来。

**做法：优雅退场（drain）**。

- `src/main.cpp`：收到第一个信号 → `server.begin_drain()`（新来的对话用 503 明确拒绝，
  并说明「正在重启，等一下」）→ 等正在跑的轮次做完（`TEA_AGENT_DRAIN_SECONDS`，
  默认 600 秒）→ 再 `server.stop()`。**第二个信号不等了**（想立刻停就按两次）。
- `src/server.{h,cpp}`：`active_turns()`（还在跑的轮数）、`begin_drain()`、`draining()`；
  `/api/chat` 在退场期间回 503 `shutting_down`。
- `scripts/a2.service`：**`TimeoutStopSec=660`**——systemd 默认只等 90 秒就 SIGKILL，
  那会把「等对话做完」变成「对话还是被砍」。三台机器的单元都改了。
- `sched/watchdog.py`：**连续两次**健康检查失败才算「agent 掉了」。以前重启那一秒的空档
  就会报 `agent_down`（假警报），报多了人就学会无视它了。

**坑**：

- **别在自己身上 restart 自己**（老规矩）：新起的进程要等旧进程退出才能占住端口，
  而旧进程在等我的这一轮结束 → 死等。所以本地换新二进制要用
  `setsid nohup bash -c 'sleep 20; systemctl --user restart a2' &`：
  那一轮结束后再重启，没有正在跑的对话，重启是瞬时的。
- 退场期间**不要再开新对话**：它们会被 503 拒绝（这是故意的——新开的轮次反正会跟着进程死）。
- 回归测试 `tests/smoke_drain.py`（8 项）：拿旧二进制跑**必须 FAIL**（进程当场就死了）。

---

## 定时任务：cron（1.2.13）

**要什么**：让活儿按时间**自己回来**（每五分钟看一眼日志、每天早上整理收件箱），
而不是人守着点一下。`not_before` 只能「晚点做一次」，所以另起了一件事：
**定时任务（schedule）**——一份**菜谱**，到点了就变成一条新任务。

**放在哪**：队列（`sched/task_server.py`）本来就是策略层，所以它住在队列里，
不碰 C++ 那边（agent 什么都不知道，和触发器、计划一样）。

- `sched/cron.py`：五段表达式（`分 时 日 月 周`）的解析与求值，**最小粒度一分钟**。
  标准 crontab 写法 + `@daily` / `@hourly` / `@weekly` / `@monthly`；月份和星期有名字
  （`JAN`、`MON`）。**本机时间**（和 crontab 一样，不是 UTC）。
- `sched/schedules.py`：菜谱的记录与校验（`<数据目录>/schedules/sc_xxx.json`）。
- 队列这边：`POST/GET/DELETE /api/schedules`、`/pause`、`/resume`；引擎每轮看一眼，
  到点了就 `new_task()`；命令行 `--schedule "*/5 * * * *" "…"` / `--list-schedules`；
  队列网页里多了一块「定时任务」。

**几个刻意的选择**（都是被现实逼出来的）：

- **最小粒度一分钟，没有「秒」**：要按秒来的东西不该用 cron；秒级的排期是另一个
  东西（`systemd timer` 的 `OnUnitActiveSec` 之类），别混。
- **上一次没做完，下一次就不排**（`overlap: true` 可以改）：agent 一轮要跑几分钟，
  一个每分钟的定时任务会立刻把队列塞满。跳过的这一次**写在记录里**
  （`skipped_count` / `last_error`），不装作没发生。
- **错过的分钟合成一次**：队列停了十分钟，醒来只补**一次**（判据是「上一次点到的
  分钟」到「现在」之间有没有新的命中分钟）。不补齐——补齐就是涌出十条任务。
- **到点只是排进队列**：定时任务和手排的任务走同一条路（同一个额度闸门、同一个
  工作区、同一串事件）。定时任务不是特权。
- **表达式写错当场挡下**（400，并说清是哪一段）：`60 * * * *`、`* * * *`、`5-1 * * * *`
  都不行。队列里的东西最怕「配错了但没人知道」。

**坑**：

- **判据要用「上一次点到的分钟」，不是「上一次检查的时间」**：用后者的话，
  队列晚醒 30 秒就会把同一分钟算两遍（多排一条任务）。
- **求「上一个命中的分钟」要倒着找**：正着找会拿到当天最早的那一个（`prev` 返回
  了 00:00 而不是 19:10）。
- **`prev_at_or_before` 的结果按分钟缓存**（`Cron._prev_cache`）：队列每 2 秒问一次，
  每次重算会把一天 1440 个 `mktime` 跑一遍。
- **回归测试**：`tests/smoke_cron.py`（42 项：表达式解析 + 真队列跑一轮）与
  `tests/ui_cron.mjs`（11 项，Chrome：网页上那一块）。
  真队列那一段靠**改写记录文件里的 `last_fired_at`** 把时间往前拨——
  测试不该真的等一分钟。

---

## 角色：工作区的阶段档案（2026-11-13）

**要什么**：一个项目分阶段——先分析，再设计，再开发，再测试。每个阶段要的东西不一样：
分析阶段只想读代码，开发阶段要能改文件，测试阶段只想跑测试还不能提交。以前这件事只能
靠人每次手工改 `system_prompt.md`（换个说法还要改回来），现在做成**角色**：一个工作区里
几份可切换的档案。

**长什么样**：

```
<workspace>/.tea_agent_run/roles/<id>.yaml    # 角色定义（一份一个文件）
<workspace>/.tea_agent_run/settings.yaml       # settings.role: <id>（当前角色）
```

一份角色是 YAML：`name`（显示名）、`description`、`system_prompt`（替换人设）、
`checklist`（本阶段的规矩）、`tools`（这一阶段能用的工具）、`exec`（命令围栏）、
`model`、`limits`。源码 `src/role.{h,cpp}`。

**几个刻意的选择**：

- **agent.md 不按角色拆**。经验（构建命令、目录约定、路径陷阱）大部分与阶段无关，
  拆开就变成几份互相看不见的碎片——开发阶段不知道测试阶段踩过什么坑。
  阶段的差别体现在**角色自己的边界**上，不体现在记忆的分区上。
- **只有使用者能切，agent 自己不能**。切角色的接口是 HTTP（网页 / 另一个 a2 走
  `POST /api/workspaces/{id}/role`），**不给 agent 任何工具**：能自己升格的阶段，
  也能自己松绑。
- **切换从下一轮生效**：角色在一轮开始时定下并冻结（`TurnOptions::role` 是
  `shared_ptr<const Role>`，随那一轮走完）。指针每轮重读 → 切换不用重开工作区，
  正在跑的那一轮也不受影响。
- **角色只收紧，不放宽**（跟 `TurnBudget` 一个规矩）：工具取交集、命令要同时过了角色
  和这一轮两道围栏、预算取更小的那个、模型是调用方没点名时才用角色指定的。
  所以两处**没有合并**而是**各管一道**：`ToolContext::exec_policy`（这一轮的）与
  `ToolContext::exec_policy_role`（角色的）。
- **角色文件只放工作区**（没有全局库）：阶段是项目的事。机器级 `tea_agent.yaml` 的
  `role:` 只是默认指针，文件仍然要在工作区里存在。
- **人设的优先级**：调用方 > 角色 > `system_prompt.md` > `settings.yaml` > 内置。

**坑**：

- **`ExecPolicy` 从 `tools.h` 挪到了 `config.h`**：`role.h` 要用它，而
  `tools.h → workspace.h → role.h` 会成环（`tools.h` 里有 `Workspace*`）。
  策略类的结构体放在 `config.h`（那里已经有 `TurnBudget`）最自然。
- **`POST /api/chat` 的 `tools: []` 以前是「不限制」**：空清单和「没这个字段」被混成
  一件事（`options.tools.empty()`）。现在有 `tools_given` 标志：给了空清单 = 一个工具
  都不给，没给 = 常规那套。文档早就写的是后者，代码一直没做到。
- **任务队列发的 `policy.tools` 以前没人读**（服务端只读顶层的 `tools`）：现在两处都读，
  队列那种 `"a, b; c"` 字符串也认。
- **角色指针每轮重读**：`settings.yaml` 平时是「打开工作区时读一次」（为了让 prompt
  前缀稳定），所以角色指针单独再读一遍那个文件。
- **角色路由从来不在 `/api/peer/*` 之外**：另一个 a2 切角色走的就是普通路由
  `POST /api/workspaces/{id}/role`（`/api/peer/*` 已整体删除）。
- 回归：`tests/smoke_role.py`（47 项，含 peer 通道）与 `tests/ui_role.mjs`（17 项，Chrome：
  顶栏的角色徽标 + 设置页的角色卡）。截图脚本 `.tea_agent_run/scripts/role_shot.mjs`。

---

## 角色：内置的五个阶段（2026-11-13 追加）

角色这件事的骨架在上一节；这一节是**内置的那五个**（需求分析 / 项目设计 / 开发 /
测试 / 运维），源码 `src/role_builtin.cpp`。

**怎么进工作区的**：**不进去**——它们是**程序里的模板**（`src/role_builtin.cpp`），
工作区只放用户自己做的角色。要改内置角色，先**复制**一份
（`POST /api/workspaces/{id}/roles/{name}/copy`）：副本落在 `roles/<新id>.yaml`，
是**普通角色**（可写、可删、能当当前角色），显示名带「（副本）」。
复制内置角色拿到的永远是**原始模板**（不是谁改过的版本）。

工作区里有一个与内置角色**同名**的文件时，那个文件是用户的版本（盖住模板）；
删掉它，模板就回来。内置角色本身**不能删**（它不是文件）。

**按真实 toolkit 修正过**：每个角色的「工具/能力」清单列的是 a2 **真有的**工具
（`toolkit_exec` / `toolkit_file` / `toolkit_workspace_search` /
`toolkit_history_search` / `toolkit_memory` / `toolkit_todo` / `toolkit_task` /
`toolkit_load_image` / `toolkit_search` / `toolkit_fetch`），
而不是「可以读取和整理文档」这种没有对应工具的话。回归里有一条检查：**角色里出现的
每个工具名都必须是真工具**（或一族 `mcp__*`）——将来改了工具表，这条会先红。

**结构化的限制**（不只是在提示词里说说）：

- `tools:` 白名单。名字要么是工具名，要么是**一族**（结尾一个 `*`）：`mcp__*` 是所有
  MCP 服务器的工具。过滤在 `agent.cpp` 的 `tool_allowed_by()`（原来只有全等比较）。
- `read_only: true`：文件工具的 write/append/mkdir/delete/move **一律被拒**
  （`ToolContext::read_only` → `tool_file()`）。这是**机制层**的只读——多 agent 的
  `ro` 子任务靠它（`readonly` 角色）。内置的五个角色**都不再**用它：2026-11-26 起
  「需求分析」也能写需求文档了（见下面的复评）。
- `exec.deny:`：这个阶段不许跑的命令（`git push --force*`、`rm -rf` 之类）。

**几个坑**：

- **一个角色文件可以写一个角色（映射），也可以写几个（列表）**：人一口气写五个角色时
  自然会写成列表（`RoleSet::load` 两种都认；列表里的每一项要自己带 `id:`，因为文件名
  只能给一个角色起名）。
- **列表里的角色要先把 YAML 节点转回文本再解析**（`dump_yaml()` + yaml-cpp 的
  `Emitter`）：一个解析器服务两种形状，省掉第二套解析逻辑。
- **内置角色的 id 用 ASCII**（`analysis` / `design` / `dev` / `test` / `ops`），中文放在
  `name:` 里：id 是文件名，中文文件名在某些文件系统/编码上是雷。
- **`mcp.yaml` 在 provider.yaml 旁边，不在 tea home 里**（写测试时别搞反）。
- 回归：`tests/smoke_role.py`（内置模板、复制、五个阶段都可写、围栏矩阵、mcp__* 一族、
  peer 通道）与 `tests/ui_role.mjs`（Chrome：内置模板只读 → 复制 → 可写、只读标记）。
- **角色占了 run_dir 的字节 → 历史的清理器会把它们算进预算**（`smoke_gc.py` 抓到的）：
  角色是**用户的文件**（跟 `settings.yaml` 一个性质），清理器不会删它们，
  却会因为它们占地方去删会话。修法：`tree_size(run_dir)` 减去 `tree_size(roles/)`，
  预算只管历史。
- **内置角色是模板，不是文件**：所以 `set_current_role()` 不能只认文件（内置角色没有
  文件！）→ 要 `role_has_file(id) || builtin_role_text(id)` 才算数。
  「切换到内置角色」曾经直接 400，就是这个坑。

### 复评：按积累的经验重写五个角色（2026-11-26）

**为什么要改**：五个角色的提示词是 2026-11-13 写的，当时的围栏把 `git push` 全挡了，
「需求分析」还是只读的。实际用下来三件事对不上：

1. **产出出不了机器**：开发 / 测试 / 设计的成果要人手动推——而「提交和推送照常」正是
   这套工作流的常态。
2. **分析阶段的产出只在回答里**：下一阶段（设计）读不到，除非它能写文件。
3. **踩过的坑没进提示词**：推之前先 `fetch` + `rebase`（远端随时有别的会话推上来的
   提交）、老失败基线不算回归、测试里写死的日期会过期、替换运行中的二进制要用原子
   替换 + 回读校验、发版是另一台机器的活——这些一条都没写进去。

**改了什么**（`src/role_builtin.cpp`）：

- **需求分析 / 项目设计 / 开发 / 测试** 四个阶段开放 `git add` / `commit` / `push`；
  「需求分析」同时去掉 `read_only: true`（它要能写需求文档）；四个统一挡**强推**
  （`git push --force*` + `git push -f*`）。
- **运维** 改「git 只读」：能 `status` / `diff` / `log` / `show`，不能 `add` /
  `commit` / `push` / `pull` / `merge` / `rebase` / `reset` / `checkout` / `switch` /
  `restore` / `clean` / `stash` / `revert` / `cherry-pick` / `tag`。
- 工具表跟上真工具：**测试**与**运维**加 `toolkit_load_image`（核对界面截图），
  **运维**加 `toolkit_fleet`（机群）。
- 五段提示词按上面的经验重写（每段 ~25 行）：验收标准要可测、改完要跟基线对比、
  推之前先 `fetch` + `rebase`、只 `git add` 自己的文件、原子替换 + 回读校验、
  不擅自打包发版。

**几个要注意的机制细节**：

- 围栏是**前缀匹配**（`exec_pattern_matches`，`tools.cpp`）：`git push --force*` 挡住
  `git push --force origin main`，**挡不住** `git push --force-with-lease …`——
  那是安全变体，故意放行。
- 围栏是**声明不是沙箱**：`sudo git push …`、`bash -c 'git push …'`、`git -C dir push`
  都绕得过去 → 所以提示词里必须写明「先 fetch + rebase、不要 --force」。
- **需求分析阶段不再有机制层的只读保证**了（原来靠 `read_only: true`），现在只靠
  提示词「只写需求说明、不改代码」。多 agent 的 `ro` 子任务不受影响：它用的是另一个
  `readonly` 角色（`read_only: true` 仍在，`tools.cpp:424`）。
- **测试里有一条真命令要改**：`tests/smoke_role.py` 的 mock 原来发
  `git push origin main` 来验证「围栏挡住 push」——围栏一撤，这条用例会**真的推一次**。
  改成 `git push --force origin main`（各角色仍然挡住它），另加两个场景：
  `git status`（只读 git，四个阶段与运维都放行）和 `git add --dry-run .`（运维挡住）。

---

## 定时任务的结果推给谁（2026-11-13）

**要什么**：a2_task 的定时任务，结果必须**按账号**推回微信——**谁建的，推给谁**。

**查出来的事**（在 172.16.1.31 上）：

1. **每个微信账号有自己的工作区**（`wechat-<账号>-workspace`），队列的事件流**按项目
   过滤**（每个账号的通道拿的是自己工作区的项目键）→ 定时任务跑在谁的工作区，
   **就只有那个账号的通道看得见它的结果**。这是「按账号推」的地基。
2. **但收件人只认 meta 里手写的 id**（`channel.py` 的 `notify_event`）：
   `self.owner.get(task_id) or task["meta"][META_USER_KEY]`。定时任务的那份 meta 是
   **人手写进去的**（让 agent 建定时任务时顺手抄的）——抄错了就石沉大海。
   设备上那条「每日 AI 论文摘要」的配方里就带着一个 id，抄对时能推到，抄错时就没了。
3. **仓库落后于两台机器**（这次才发现的）：
   - VPS 的 `sched/channel.py` 里有**聊天里的 `/cron` 命令**（`split_cron` + 一整套
     `/cron` `/crons` `/cronpause` `/cronresume` `/crondel`），**仓库里没有**；
   - 设备的 `sched/wechat_bot.py` 里有 **CDN 走 IPv4 优先**的绕法（那个 CDN 也有
     IPv6 地址，这台机器连不上；`socket.create_connection` 会先把 IPv6 等满 120 秒，
     于是上传票据过期 → **「prepare failed」**，五个文件推了二十分钟），
     **仓库里也没有**。
   → 两份都并回仓库了（仓库是真相，发布包带着 `sched/`）。

**改法**：

- `channel.py`：`own_user_id()`（这个通道自己的账号，微信有、Telegram 没有）+ 
  `recipient_of(task)` 统一判收件人：**① 这个通道排的任务 → 排队的人；② 定时任务 →
  这个工作区属于谁（不认配方里手写的 id）；③ meta 点名的人；④ 本通道的账号**。
- `wechat_bot.py`：`own_user_id()` → 凭证里的 `ilink_user_id`（就是账号自己）。
- 定时任务的结果因此**不再依赖配方里那个手写的 id**：工作区在谁名下，就推给谁。

**坑**：

- **`/cron` 这类只在一台机器上写过的代码，仓库不会知道** → 发版前拿两台机器上的
  `sched/` 跟仓库对一遍 diff（本次差了两处，都是「机器上有、仓库里没有」）。
- 微信的 CDN 推送要**IPv4 优先**（`http_open()`）：不然「prepare failed」。

---

## web terminal 里跑 tmux：绿色的状态条会被弄坏（2026-11-14）

**现象**：web terminal（浏览器里的那个终端）里起了 tmux 之后，tmux 底下那条绿色的
状态条有时候会散掉——不是整行绿的了，只剩右下角一小截，或者整条跑到屏幕中间
去了；屏幕上的内容还会多出一份重复的。**跟窗口缩放有关**：一缩放，tmux 重画整屏，
就更容易坏。

**根因**（都在 `web/term.js` 这个 VT 引擎里）：

1. **「挂着的那次换行」没有在光标移动时作废**。真终端的规矩：字符写到最后一列
   的时候，光标停在最后一列，**挂着**一次换行——下一个字符来了才换行；
   **任何挪动光标的操作（CR/BS/TAB/CUP/CUU/…）都把这口气作废**。引擎没作废 →
   tmux 画完满宽的状态条（正好写到最后一列）之后，下一个字符就莫名其妙地换行 →
   换行发生在最后一行 → **整屏往上滚一行** → 状态条被顶掉；要是滚到一半，
   状态条就只画了一半 → 就是截图里那个「右下角一小截」。
   （这就是为什么它跟缩放有关：缩放让 tmux 重画，重画就会撞上这个坑。）
2. **没有备用屏幕**（DECSET 1049）。tmux 启动时切到备用屏幕画自己的界面，退出时
   切回来。没有这块，tmux 的界面会把 shell 的屏幕冲掉，退出 tmux 以后连提示符
   都找不回来。
3. **光标上下移动被滚动区卡住**（`CSI A/B` 停在 `top`/`bot`）——真终端里上下左右
   是相对**整屏**挪的，滚动区只管「滚不滚」。
4. **resize 处理不对**：变高时把回滚缓冲里的历史又拉回屏幕；变矮时最上面几行直接
   没了（应该进回滚缓冲）；光标不跟着内容走；宽度变了以后还留着「挂着的换行」。

**改法**（`web/term.js`）：

- 任何挪光标的操作都清掉 `wrapNext`（`CSI A/B/C/D/E/F/G/H/f/d`、`ESC D/E/M`、
  `CR`/`BS`/`TAB`/`LF`、存/取光标）。
- 加**备用屏幕**（`?47`/`?1047`/`?1049`，`?1048` 存/取光标）：主屏幕整套存起来，
  退出时原样还回来，回滚缓冲各算各的。
- 光标上下左右相对整屏；`?6`（原点模式）时相对滚动区。
- `?7`（自动换行）关掉时，写到最后一列就停在那儿反复覆盖。
- resize：变高→下面补空白行（历史留在回滚缓冲里）；变矮→最上面几行进回滚缓冲、
  光标跟着内容上移；宽度变了每行裁一下；宽度变了以后 `wrapNext` 作废。

**怎么验的**：

- `tests/smoke_term_vt.mjs`（node，不用浏览器、不用服务端）：把 tmux 的画法
  （满宽状态条、`CSI H`、`CSI K`、`?1049h/l`）喂进引擎，钉住上面每一条。
- 真机对照：Edge + CDP 打开终端、起 tmux、连续改视口大小，量「状态条是不是还
  整行绿」。**旧引擎 26/26 次采样全坏（永久错位），新引擎最多 1/26**——剩下那
  一下是缩放后、tmux 重画之前的 ~150ms 抖动，真终端也是这样。

**顺手记的两条**：

- 这台机器上的 tmux 是 WinGet 装的 **psmux 3.4.0**（原生 Windows 版）。
- 想抓 tmux 的真输出：走 agent 自己的 `/api/shell/session`（ConPTY 里跑 tmux，
  再用 `/output?cursor=N` 把字节一段段读出来），比在浏览器里截屏有用得多——
  能直接看到 tmux 是怎么画状态条的（`CSI 30m` `CSI 42m` + 文字 + `CSI K`）。

---

## 轨迹行的「进行中」骗人（2026-11-14）

**现象**：一轮明明跑完了，轨迹那一行还挂着「进行中」；被中断的那一轮更是永远
「进行中」。

**根因**：轨迹是「一轮一行、写在同一处反复改写」的文件（`<run>/trajectories/
<session>.jsonl`）。**只有最后一笔才会盖上 `finished_at` / `ok`、把 `partial`
去掉**（`TrajectoryRecorder::finish()` → `flush()`）。进程在中途没了，这一笔就
永远盖不上 → 记录停在 `partial: true` → 前端把 `ok === false && partial` 画成
「进行中」。

**什么时候会中途没了**：appstub 看管的 agent 在**二进制被换掉之后会自动重启**
（appstub.log 里写着 `the program file is newer than the running instance`）。
所以「改完代码 build 一遍」= 把正在跑的那一轮掐掉 → 那一轮的轨迹永远停在
「进行中」。手工 `taskkill` 掉 agent 也一样。

**改法**（`web/app.js`）：徽标不再只看记录里的 `partial`，还要问服务端「这一轮
还在跑吗」——`GET /api/chat/turns` 返回正在跑的轮次和它们的 `turn_id`，而
`turn_id` 就是轨迹那一行的 id（`make_id("t_")`，HTTP 层把它同时当审计 id 用）：

- 服务端说它还活着 → 「进行中」；
- 没人管了 → 「**未完成**」（鼠标停上去有说明：进程被中断、断电，或被重启；
  不会再有人接着它跑了）。

记录里的 `partial` 字段照旧留着——它是审计信息，不是给人看的状态。

**顺带记住的工作流坑**：

- **在跑着的 agent 旁边 build = 掐断当前这一轮**（appstub 会重启它）。要避开就
  用另一个 build 目录/端口起一个实例做验证，或者先把要验证的东西做完再 build。
- 那一轮被掐断后，界面上的轨迹行会留一个「未完成」（修好之前是「进行中」）。

---

## 隧道多了一个角色：远程桌面（2026-11-14）

`tea_a2 tunnel` 多了两个角色（`--role desktop` / `--role control`）：设备那边抓屏、
外面那边看画面并把鼠标键盘送回去。做法与细节在 `docs/tunnel.md`（「远程桌面：
两个新角色」那一节）与 `docs/tunnel_sidecar_manual.md`（第五节）。

**这一版走 JPEG，不是 H.264**：H.264 那条路也写好了（Media Foundation 的
H.264 编码器/解码器 MFT，`src/tunnel_video.cpp`），但本机的编码器不接
NV12→H.264 的类型组合，所以第一个版本用 GDI+ 的 JPEG（2 帧/秒、质量 50、
最宽 1280）。要切 H.264 只需要换 `tunnel_video` 里那层。

**踩出来的几件事（换机器也会遇到）**：

- **WIC 的 JPEG 编解码器不一定在**（本机就没有：`CreateDecoderFromFilename`
  直接失败），**GDI+ 的在**（`GdipSaveImageToStream` ✓）。找 JPEG 编码器要
  **按 MIME（image/jpeg）找**，别写死 CLSID —— 写死的那个在本机认成了 PNG，
  一张 1 MB 的图把数据通道塞爆了，后面全卡住。
- **别让客户端复用穿过代理的连接**：代理那条连接对端会收掉，httplib 的客户端
  不会自己重连 → 从那以后每个请求都失败。`set_keep_alive(false)`（每个请求
  一条连接）+ 设备端 `set_keep_alive_max_count(1)`（一个连接一个请求，
  keep-alive 会把工作线程占住几秒，线程池会被占满）。
- **尺寸跟着画面走**（响应的 `X-Screen-*` 头）：另外单开一个请求去问尺寸，
  那条连接在代理里活不久 → 失败 → 后面整条链路都卡住。
- **隧道关连接时别直接 close**：socket 缓冲区里还没被读走的字节会被丢掉 →
  读的人看到「连接被重置」。半关（`shutdown(SD_SEND)`，Windows 的名字）→
  读的人先把剩下的字节读完，再看到 EOF。
- **这版 MinGW 的 COM/MF 头跟 MSDN 不一样**：`IStream` 是老版
  （ISequentialStream 形状，`Read`/`Write` 三个参数）、`IMFTransform` 没有
  `GetOutput`（用 `ProcessOutput`）、`IMFMediaBuffer::Lock` 三个参数、
  `IWICBitmapEncoder::CreateNewFrame` 两个参数、GDI+ 的扁平 API 在
  `Gdiplus::DllExports` 里、状态码是 `Gdiplus::Ok`。照着 MSDN 写会编不过。

### 远程桌面：为什么不再禁止锁屏、睡眠、关屏（2026-12-05）

旧版本会在远程桌面起来时把机器“持醒”着（Windows：
`SetThreadExecutionState(ES_CONTINUOUS | ES_SYSTEM_REQUIRED | ES_DISPLAY_REQUIRED)`；Linux：
`systemd-inhibit --what=idle:sleep sleep infinity`）。**现在这部分已经删掉**（1.11.3）。

**为什么删**：睡觉、熏屏、锁屏是**坐在这台机器前面的那个人**的事，
不是一个刚好在当它面前看屏幕的程序的事。屏幕不变就说“当它睡着”，
而不是“我们替你决定你不能睡”。把机器拒绝睡觉是在人的背后改人的设置，
而这个请求本来也不属于远程桌面（Windows 把权力请求给了最后要的那个程序，
不是持续持有者）。

**删掉之后怎么办**：不需要办。屏幕锁了就是锁了，视频流里的 `locked` + `note`
已经会告诉对面“对面锁屏了”（见下面“锁屏了就说话”）。机器睡着时屏幕不变，
对面看到的是一帧不动的画面 —— 这是事实，不需要掩饰。

**保留的部分（不是禁止，是判断）**：锁屏判断一律保留 —— Windows 侧的
`WTSQuerySessionInformation` + 输入桌面名字（`Winlogon` vs `Default`）、Linux 侧的屏幕保护程序列表。
它们只是“告诉对面锁屏了”，不去意外解锁。


## Linux x86_64 也改成静态链接（2026-11-16）

客户在他的老服务器上跑发版包里的 `linux_x86_64/tea_a2`，第一句就是：

```
a2: /lib/x86_64-linux-gnu/libstdc++.so.6: version `GLIBCXX_3.4.29' not found
a2: /lib/x86_64-linux-gnu/libc.so.6: version `GLIBC_2.34' not found
```

**原因**：发版包里的 x86_64 二进制是**动态链接**的（`posix` preset，默认
`TEA_AGENT_STATIC_RUNTIME=OFF`），构建机是 Debian 12（glibc 2.36 / libstdc++ 12），
目标机是 Ubuntu 20.04（glibc 2.31 / libstdc++ 10）——**符号版本比目标机新**，
于是连启动横幅都打印不出来就退出了。aarch64 一直是静态的（toolchain 里默认打开），
所以只有 x86_64 这一路漏了。

**改法**（三处）：

1. **`CMakePresets.json` 新增 `posix-static`**：产物在 `build-static/`，打开
   `TEA_AGENT_STATIC_RUNTIME` + `TEA_AGENT_STATIC_LIBC`（`-static -no-pie`）。
   `scripts/build.sh --static` 是同一个东西的快捷方式。
2. **`pack_release.sh` 的 `linux_x86_64/` 改从 `build-static/` 取**，并且在打包前
   用 `readelf -d` 查六个 Linux 二进制：只要有一个的动态段里还有 `NEEDED`，
   脚本就报错退出。**「打包目录刚好是静态的那个」这种事不能靠记性**。
3. 文档（`docs/build.md` / `docs/deploy.md`）写清哪个 preset 出哪个产物。

**实测**（这次是真的在老系统上跑过，不是推断）：

| 机器 | glibc | 动态版 | 静态版 |
| --- | --- | --- | --- |
| 构建机（Debian 12, WSL2） | 2.36 | ✅ | ✅ |
| `cloud`（39.98.35.40, Ubuntu 20.04） | **2.31** | ❌ **报出跟客户一模一样的六行错** | ✅ `--version` 正常 |
| `cloud2`（39.103.179.151, Ubuntu 20.04） | 2.31 | — | ✅ |
| 客户 zonekey（Ubuntu 20.04） | 2.31 | ❌（客户报的） | ✅（预期，未直连验证） |

静态版在 glibc 2.31 的机器上还跑了完整的一轮：起服务、`/api/health`、
`POST /api/chat` 的 SSE、工具调用、写文件、读文件，全通；**DNS 也正常**
（`http_socket.cpp` 在 `TEA_STATIC_LIBC` 下把 hosts 库钉到 `files dns`，
绕开 `libnss_resolve.so.2` 那个会让静态二进制段错误的坑）。

**几个要记住的点**：

- 静态版**大一圈**：strip 后 7.2 MB（动态 5.4 MB）——换来的是「拷过去就能跑」。
- 静态版的 DNS 走 glibc 内建的 `files dns`：**systemd-resolved 的 NSS 前端被绕开了**
  （`/etc/resolv.conf` 指着 127.0.0.53 的 stub 的话，名字照样解析得出来）。
  mDNS（`mdns4_minimal`）也不走了。
- **别用 `ldd` 判断跨架构的产物**：`ldd` 对 aarch64 的静态 ELF 也回答
  `not a dynamic executable`，看起来像通过、其实什么都没验证。用 `readelf -d`。
- 静态 ELF **正在运行时不能覆盖写**（ETXTBSY），换二进制用 `mv` 原子替换。

## 思考档位加上 `none`：小米 MiMo 的「不思考」不叫 off（2026-11-16）

需求是「把模型设成不思考」，落地时发现**同一个意思有两种拼法，网关只认一种**。

### 实测（直连 token-plan-cn.xiaomimimo.com，mimo-v2.6-flash）

| 请求里的字段 | 结果 |
| --- | --- |
| 不传 | 思考：`reasoning_content` 有内容，`reasoning_tokens` ≈ 119 |
| `reasoning_effort: "off"` | ❌ **HTTP 400**：`reasoning_effort must be one of 'none', 'low', 'medium' or 'high'` |
| `reasoning_effort: "none"` | ✅ **不思考**：没有 `reasoning_content`，`reasoning_tokens = 0` |
| `reasoning_effort: "low"` | ✅ 思考变短（`reasoning_tokens` 46） |
| `enable_thinking: false` | ⚠️ **被忽略**，照样思考（这是 Qwen 一系的写法） |
| `thinking: {"type": "disabled"}` | ✅ 有效（Anthropic 的写法），但 tea_a2 不发这个字段 |

`none` 下工具调用、流式、历史里带 `reasoning_content` 全部正常（200，无报错）——
小米要求的「思考模式下把 `reasoning_content` 带回去」和「这一轮不思考」不冲突。

### 为什么以前没踩到

`kEfforts`（`llm.cpp`）里的名单是 OpenAI 的那套：`auto/off/minimal/low/medium/high/xhigh/max`。
名单只决定两件事：**日志里要不要说「这个值怪怪的」**，以及**设置页给不给这个选项**；
值本身是原样上线的（`reasoning_effort` 不做翻译）。所以写 `none` 早就能用，
只是会被记一条 `LOG_WARN`，在设置页的候选里也没有——**用起来像是不支持**。

### 改了什么

- `src/config.cpp` 的 `kReasoningEfforts`：加 `none`（`/api/providers` 的
  `reasoning_efforts` 就是它，设置页的下拉从这份列表画）。
- `src/llm.cpp` 的 `kEfforts`：加 `none`（不再打那条「unusual」的警告）。
- `web/app.js`：`none` → 「关闭思考（none）」，`off` → 「关闭思考（off）」。
- `docs/api.md` / `docs/config.md` / `provider.example.yaml`：取值表补上 `none`，
  并写清 **「不思考」有两种拼法，网关只认一种**。
- `tests/smoke_model_config.py`：期望的档位列表跟着改。

### 验证

- tea_a2 端到端（临时实例 + 真实 provider.yaml）：`/api/llm/chat` 返回
  `knobs.reasoning_effort = "none"`、`reasoning_effort_sent = true`、`reasoning` 为空；
  走整轮 `/api/chat` **一个 reasoning_delta 事件都没有**。
- 写 `off` 时，tea_a2 把上游的 400 原样报出来（502 `upstream_error` + 小米原文）——
  **不会被悄悄忽略**，这正是「值写错了要有人说话」的约定。
- 回归：`smoke_llm_knobs` 30/30、`smoke_model_config` 57/57、
  `smoke_provider_models` 45/45、`smoke_config_quickstart` 77/77、浏览器
  `ui_model_config` 25/25。

### 两点要注意

- **改了 provider.yaml 不等于生效**：运行中的实例是启动时读的配置。
  `POST /api/config/reload` 在有轮次跑着的时候返 409（`turn_running`），
  所以要等空窗时 reload，或者等下次重启。
- **不思考不等于变笨，但会飘**：同一道「9.11 和 9.9 哪个大」，`none` 下出过一次
  答反（`medium` 一直对）。四个小题的对照（`none` / `medium`）都是 4/4。
  干确定性的活儿用 `none` 省 token，要它推理就换 `low`/`medium`。

---

## web 终端里输入中文（2026-11-17）

**现象**：浏览器里的终端（主界面那个「终端」和隧道那个「隧道终端」）**打不了中文**。
在主界面里用输入法打「你好」，屏幕上什么也没有——字根本没进 shell；
隧道终端里能进去，但**拼音也一起进去了**（shell 收到的是 `ni你好`）。

**根因**（两处，都在前端）：

1. **键盘是从一个隐藏的 `<textarea>` 里读的**（输入法要有一个真的输入框来合成）。
   以前只听 `keydown`：可合成的时候浏览器发过来的 keydown 一律 `isComposing=true`，
   **里面没有字**——汉字是在 `compositionend` / `input` 这两个事件里出现的。
   主界面那个终端压根没监听这两个事件，所以中文一个都送不出去。
2. **隧道终端监听的是 `input`，但没看 `isComposing`**：合成过程中浏览器每改一次
   拼音就发一次 `input`（`isComposing=true`），于是 `ni` 被当成正文发给了远端。

**顺带发现的第三个问题**：`web/term.js` 这个 VT 引擎**一个字符只占一格**，
而真终端里一个汉字占两格。于是中文就算打进去了，画面也是歪的（光标跑到字左边去了）。

**改法**：

- `web/app.js` / `web/tunnel_terminal.js`：加 `compositionend`（字定下来了）和
  `input`（`isComposing=false` 才算正文）两个监听；**合成中的拼音不发**。
  同一个词别发两遍（有些浏览器既发 `compositionend` 又发 `input`）→ 300ms 去重。
- 那个看不见的输入框**跟着光标走**（`shellCursorUpdate` / `cursorUpdate` 里改
  `left/top`）：不然输入法的候选词窗口老出现在屏幕角落里。
- `web/term.js`：`termCharWidth()` 判宽字符（CJK 占两列），`putChar` 里宽字符占
  两格（第二格是空的「尾巴」），画的时候宽字符自己一个盒子（`width:2ch`）——
  这样不管字体里汉字多宽，格子的位置都是准的。
  宽字符在屏幕最右边放不下时换到下一行（真终端不画半个字）。

**怎么验的**：

- `tests/smoke_term_vt.mjs`（node，不用浏览器）：宽字符占两列、尾巴格子、
  自己一个盒子、最后一行放不下就换行、选区能盖住宽字符。
- `tests/ui_shell_ime.mjs`（浏览器，**用 CDP 的 `Input.imeSetComposition` +
  `Input.insertText` 模拟输入法**）：字送到了 shell、拼音没送、只送了一次、
  画面上两个字正好两格宽、光标列号对得上。
- `tests/ui_tunnel_terminal.mjs`：同样的两条（字到了远端、拼音没到）。

**踩到的坑**：

- **改完 `web/term.js` 要重建**（`cmake --build build -j8`）——它是嵌进二进制的。
- 写 `web/term.js` 的时候手滑把 `TERM_WIDE_RANGES` 拼成 `TERM_WIDE_RAGES`，
  结果**宽字符一进 `feed()` 就抛异常**，屏幕从那个字起就全白了。
  这种错 VT 的老测试测不出来（它们不喂宽字符）→ 新的宽字符用例得跟着加。

---

## 把 tea_a2 tunnel 部署到 zonekey，撞出终端的三个真问题（2026-11-17）

把 `tea_a2 tunnel` 装到 zonekey（客户侧那台 Ubuntu 20.04）跑 `--role agent --target terminal`，
本机起 `--role client` 配对，浏览器开 `http://127.0.0.1:9941/` —— 隧道通了（经 broker 中继），
但**中文打不进 shell**。一路挖出三个问题，都不是「隧道」的问题，是终端自己的。

### 一、locale：字是好的，坏的是 locale

现象：打一个中文词，zonekey 的 bash 回的是
`Display all 2159 possibilities? (y or n)`，字一个都没进去。

**别被现象骗了**：字其实是好的。`cat > /tmp/in.bin` 接住再 `xxd`，看得清清楚楚
`e4bd a0e5 a5bd`（就是「你好」的 UTF-8）。坏的是 **zonekey 的 locale**：
它的环境要 `zh_CN.UTF-8`（没装），`setlocale()` 失败 → shell 落在 **C locale** 里，
而 readline 在 C locale 下把每个高位字节变成 **ESC 序列**（ESC + 其余），
于是「你好」变成 12 个 meta 键 → bash 以为你在补全 → 列出 2159 个候选。

**改法**（`src/shell_posix.cpp`）：fork 之前问一句「这台机器能用哪个 UTF-8 locale」
（`C.UTF-8` → `C.utf8` → `en_US.UTF-8` → `en_US.utf8`），有就交给子进程
（`LC_ALL` 和 `LANG` 都设）；**agent 自己的 locale 不动**（问完要还原）。

**怎么验**：新测试 `tests/smoke_shell_locale.py` —— 用一个**装不上的** locale
（`zz_ZZ.NOPE`）起 agent，再检查 shell 里的 `locale charmap` 是不是 UTF-8。
⚠️ **要把 `HOME` 指到一个空目录**：开发机的 `~/.bashrc` 里 `export LANG=zh_CN.UTF-8`
会把问题遮住（本机 zh_CN.UTF-8 装着）——不 neutralizing 的话，测试根本复现不出来。
不改动代码时，这个测试 FAIL 的症状和 zonekey 一模一样。

### 二、按键会乱序（这个更要命）

打 `abcdefghij`，对面收到的是 **`abcdfeghij`**。

**每个按键都是自己的 HTTP 请求**，而同时在路上的两个请求回来的顺序不保证
（浏览器会另开一条连接）。本地回环时看不出来，**过隧道时这是常态**。

**改法**（`web/app.js` + `web/tunnel_terminal.js`）：输入排成一条队，一次只发一个
请求，积压的合并进下一个（这样请求数也少了）。

**怎么验**：别指望「打一串字母看对不对」——本地隧道太快，复现不了（我试过，
本地测试不修也过）。要钉的是**契约**：同一时刻在路上的输入请求只能有一个。
测试里把 `fetch` 拦下来数「同时在飞几个」：不修是 3~4 个，修完是 1 个。
（`tests/ui_shell.mjs`、`tests/ui_tunnel_terminal.mjs` 各一条。）

### 三、刷新页面会漏掉 shell 会话

会话上限 8 个，刷新八次终端就说 `too many shell sessions are open`，
而且要等**一小时**（空闲回收）才清掉。

**改法**：页面在 `pagehide` 时用 `navigator.sendBeacon` 关掉自己的会话；
beacon 只能是 **POST**，所以服务端加了 `POST .../close` 路由
（`/api/shell/session/<id>/close` 和 `/api/term/session/<id>/close`）。

### 顺手修的一个构建坑

`CMakeLists.txt` 里隧道二进制的依赖表只有 `src/tunnel_*.cpp`，
可它**也编 `src/shell*.cpp`** —— 改了 shell 不会重编侧载，
拿到的还是旧代码（这次差点把旧二进制发到 zonekey）。依赖表补齐。

### 现场记录（zonekey）

- 侧载：`/usr/bin/tea_a2 tunnel`（静态版，glibc 2.31 的机器上必须静态），
  日志 `/root/tunnel_terminal.log`，房间令牌在里面（**别外传**）。
- broker：`103.232.92.54:8382`（TLS），STUN/TURN 同一台的 `3478/UDP`；
  地址和证书指纹写在 `/root/.tea_agent/tunnel/broker.txt`（侧载读它）。
- 本机 client：`./build/bin/tea_a2 tunnel --role client --session <码> --port 9941`，
  浏览器开 `http://127.0.0.1:9941/`。
- 路径实测：`local 39.65.223.83:xxxxx (srflx) <-> remote 103.232.92.54:1147xx (relayed)`。
- 探针：`.tea_agent_run/scripts/tunnel_ime_probe.mjs`（对着已经跑起来的 client 端口
  测中文输入/输出）、`tunnel_dump.mjs`（把整个会话的原始字节倒出来）。

## 中断之后：把状态从记录里恢复回来（1.5.7）

**要解决的问题**：一轮会话可以因为不是程序自己的原因而结束——SSE 断了（这一轮照样
跑完，客户端接回去就行）、provider 报错（这一轮失败）、**机器没了**（进程被杀、
断电、重启——这一轮连同进程的记忆一起没了）。

第三种是这次做的：**http（a2）恢复之后，要尽量把状态找回来**。

### 之前是什么样

句柄（`turn_id`）是**审计 id**：`GET /api/turns/<id>` 与轨迹文件里的 `turn_id` 是同一个
字符串。但它**只活在内存里**（`Impl::turns_by_id`）。于是进程一重启：

- `GET /api/turns/<id>` → 404 `unknown_turn`——**哪怕轨迹文件里那一行就在那儿**；
- `GET /api/chat/turn?session_id=` → `running:false`——界面看不出「上一轮被砍了」，
  用户只看到一句没人回答的话；
- 队列（a2_task）重启后按 FR-15 把这种轮次**判死**——其实它可能只是被重启带走了。

### 现在的做法

新模块 `src/recovery.{h,cpp}`（**只读，不写**）：

| 来源 | 它知道什么 |
| --- | --- |
| 轨迹文件 | 跑到哪一步、token、动过的文件、provider 的错。**进程死在半路 → 这一行停在 `partial`**（`TrajectoryRecorder::build()` 在 `finished_` 为假时写 `partial:true`，且**没有** `finished_at`） |
| 会话记录 | 用户问了什么、模型答了什么。**最后一条是用户消息 → 那一轮没有回答**（连轨迹行都没写下来的那种，轨迹根本不知道） |
| 日志 | 收尾行 `turn finished ok=…`（人工看的时候用；接口不依赖它） |

接口：

- `read_trajectory_states(path, ws_id, out, err)`：一个轨迹文件里的每一轮 + 它的状态
  （`done` / `failed` / `interrupted` / `stopped` / `budget`）；**没正常结束的**用
  `RecoveredTurn::abnormal()` 挑出来；
- `read_transcript_state(...)` / `recover_session(ws, sid, out, err)`：把轨迹与会话记录
  合起来说**这个会话的最后一轮怎么了**。

服务端（`src/server.cpp`）：

- `Impl::scan_recovery(refresh)`：扫所有工作区的轨迹目录（**有界**：每个工作区最多 64
  个文件、总共最多 32 MB，按 mtime 从新到旧），把每一轮的小字段记在
  `Impl::recovered_turns`（按句柄索引）。**扫一次就够**（记录在进程跑的时候不会变），
  `?refresh=1` 可以强制重扫。
- `GET /api/turns/<id>`：内存里没有就**回落到记录**（回答带 `recovered:true`）；
- `GET /api/turns`：列表里**额外带上没正常结束的那几轮**；
- `GET /api/recovery`（新）：运维视角——「我丢了什么？」；
- `GET /api/chat/turn?session_id=`：没有轮次在跑时，回答里多一个 `recovered`。

网页（`web/app.js`）：会话里最后一轮被中断/失败时，对话顶部一条提示
（`.msg-notice.recovery-notice`），写清楚是中断还是失败、做到几步、provider 说了什么；
旁边的「重新问一次」把那句没被回答的话**放回输入框**（不发出去——重跑是人的决定）。

### 三条边界（别越过去）

1. **恢复的是状态，不是结果**。模型的回答在**会话记录**里，不在轨迹里，所以恢复出来的
   是「这一轮怎么了、做到哪一步」，不是「答案是什么」。
2. **不重跑**。被切断的活儿可能已经做了一半（命令跑了一半、文件写了一半），没人叫你
   别重跑，那就别重跑。
3. **别撒谎**。用户手动停掉的一轮（`cancelled`）**不算**「中断」，不报；
   `budget`（撞到预算）**不算**失败。`recover_session()` 里
   `newest_cancelled` 那一条就是干这个的——光看会话记录分不出「用户停了」和「被砍了」。
4. **只答「没正常结束」的**。`GET /api/turns/<id>` 的落盘兜底**只**回
   `interrupted` / `failed`；正常结束的那一轮仍然 404（`dropped after it finished`）。
   原因：模型的回答在**会话记录**里、不在轨迹里，回一个 `state:"done"` 而 `result`
   是空的，比不回更坏——队列（a2_task）会把任务判成「做完了」，而答案是空的。
   队列那边也补了一条：`interrupted` → 任务判失败，写明「这一轮被砍了」。

### 坑

- `load_trajectories()` 返回的是**新到旧**；`read_trajectory_states()` 又翻回了旧到新，
  所以「一个会话最新那轮」= `records[0]`（`load_trajectories` 的顺序），
  而「按会话记最新」要在遍历时**覆盖**（文件是追加的，遍历顺序即时间顺序）。
- 扫目录要按 **mtime 从新到旧**排（`DirEntryInfo::mtime` 是 ISO 字符串，直接比字符串），
  否则一个工作区有几百个会话时会把老的先读完。
- 文件读取**不放锁里**：`scan_recovery()` 先在锁外读文件，最后才在锁里换掉缓存。

### 验证

- `tests/smoke_recovery.py`（29 条）：真的把 agent **SIGKILL** 掉再起来，检查句柄、
  列表、`/api/recovery`、`/api/chat/turn` 的 `recovered`，以及 provider 报错那一轮
  恢复成 `failed`（而不是 `interrupted`）。
- `tests/ui_recovery_notice.mjs`（6 条）：浏览器里那条提示条 + 「重新问一次」。

## 工作区按「最近用过」排（1.5.8）

**要解决的**：左边的工作区下拉框里，条目是**登记顺序**——先加的在前。可人用的是
「刚才在干活的那个」应该在最上面。

**改法**（服务端记时间戳，列表按它排）：

- `WorkspaceRegistry::touch(id)`（src/workspace.cpp）：把 `last_used_at` 记成现在，
  写回索引文件（`workspaces.json`）。**在一轮开始时调用**（`launch_turn` 里）——
  「用过」= 「有轮次在里面跑过」，这是最硬的那个信号。
- `GET /api/workspaces` 按 `last_used_at` **新到旧**排（`workspace_used_before`）。
- 网页上再排一次（`workspaceUsedFirst`），并在 tooltip 里写「上次使用 …」；
  打开下拉框时先拉一遍列表（`refreshWorkspaces()`——不能用 `loadWorkspaces()`，
  它会顺手把页面重新落到某个主题上）。

**三个坑**：

1. **时间戳要毫秒精度**。`now_iso8601()` 只有秒级：同一秒里用过两个工作区，
   时间戳一样，就分不出先后了（顺序会随机——`std::sort` 不稳定）。用
   `now_iso8601_ms()`。
2. **字符串比较时间戳会错**。"...:11Z"（秒级）按字节比**大于** "...:11.500Z"
   （毫秒级）——点号比 'Z' 小。要**解析成时间再比**（服务端 `iso8601_to_unix_ms`，
   网页 `Date.parse`）。
3. **排序要稳定**（`std::stable_sort` + 比较器对相等的时间戳返回 false）：
   从没用过的工作区保持登记顺序。用 `std::sort` 的话，顺序会随运行而变。
4. **老索引里的「上次使用」是登记时间**：1.5.8 之前 `last_used_at` 是**添加**工作区
   时写的（重新登记一遍也会再写一次，所以它不一定等于 `created_at`）。升级时要把
   这些戳清掉——否则列表按登记时间排（新登记的在前，与登记顺序正好相反），
   tooltip 还会说「上次使用」在某天，其实是登记那天。
   **做法**：索引文件有格式版本号（`version`）：1 = 那个字段是登记时间，
   2 = 那个字段是使用时间。读索引时版本 < 2 就把 `last_used_at` 全清掉，并把索引
   写回版本 2（**不要靠猜格式**——靠版本号，明明白白）。

测试：`tests/smoke_workspace_order.py`（10 条）+ `tests/ui_workspace_order.mjs`
（8 条，浏览器里点开下拉框看顺序）。

## 一个大任务拆成并行子任务（1.6.0 / 1.6.1；复审的七个修复在 1.6.2）

**为什么放在策略层**：a2 的内核早就能并发跑多轮（一个会话 = 一个 agent，`launch_turn`
起一个 worker 线程），缺的只是「谁去拆、谁去汇总」。所以这一版 C++ 一行没动，全在
`sched/`：

| 落在哪 | 是什么 |
| --- | --- |
| `sched/planning.py` | 共用内核：模型出计划（每步标 `ro`/`rw`）、校验、模型汇总、只读角色的 YAML |
| `sched/a2_ext_py/modules/toolkit_plan.py` | 两段式 MCP 工具（`op=start` 秒回、`op=status` 取结果）+ 调度器 + 闸门 + 回收器 |
| `sched/task_server.py` | 队列那一侧：任务的记录带 `mode`，`--parallel-ro-steps` 打开后 ro 并行 |
| `web/app.js` | 「并行中的轮次」：右下角热区（一个进行中的轮次一个）+ 悬停浮层；**子 agent 池**：左下角的跑马灯（浮层、蓝色、横着滚）+ 抽屉（实时镜像 + 磁盘上的闭包提示词）；子 agent 各自一个会话，轨迹不在父会话里，这里是它们唯一的去处 |

**只读是机制层的保证，不是提示词里的一句话**：`ro` = 角色 `readonly`
（`read_only: true` → `src/tools.cpp:424` 拒绝写/建/删/移） + 工具白名单（没有
`toolkit_exec`、内存、agent doc、编排工具）。白名单靠 `launch_turn` 的工具交集生效，
MCP 工具也在工具表里，所以 `mcp__a2ext__toolkit_plan` 天然被挡在只读之外。

**复审（1.6.2 之前）修掉的七个坑**——都是「看起来对、跑起来不对」：

1. **依赖失败 → 调度器空转**。`_deps_done()` 只认 `done`，失败/超时/被停的进的是
   `failed`；于是「s2 等 s1、s1 失败」时 s2 永远起不来也永远不算结束，`while` 不退出、
   `running` 又是空的（没有 `sleep`）→ **100% 占一个核**直到 deadline（默认 300 秒 ×
   步数）。而且汇总里 s2 是空串。修法：依赖不可达就标 `skipped`；没有在跑的也没有能跑的
   就收尾。复现/回归：`.tea_agent_run/scripts/review_plan_checks.py`、
   `tests/smoke_plan_orchestrator.py`（「it ends without waiting for the deadline」）。
2. **`_set_slot(plan, "__aggregate__", …)` 是空操作**。`_set_slot` 只在槽位已存在时才写，
   `__aggregate__` 从来不存在 → 汇总失败的**原因整个丢掉**，计划只留一个空 `result`。
   修法：把错误记到 `plan["error"]`，`op="status"` 报「出错了：…」。
3. **回收器只在第一次 `op=start` 时起**。扩展进程重启（a2 重启、网页里刷新 MCP）之后，
   老计划既没有调度器也没有回收器，永远停在 `running`。修法：模块**加载时**就起；过了
   「自身 deadline + 5 分钟」还没跑完且没人在跑的计划标 `interrupted`。
4. **回收器用旧快照整份写盘**。它 load 一份、改一格、整份存回；中间调度器刚写好的
   `result`/`state` 会被盖回旧值（重启后看历史就错了）。修法：写之前在同一把锁里重读，
   只改那一格。
5. **`write_paths` 的绝对路径校验是死代码**：先 `.strip("/")` 再判 `startswith("/")`，
   永远为假；`/etc/passwd` 被**静默改写成** `etc/passwd`，`a/../../etc` 更是直接放过。
   修法：按原样判绝对路径/盘符/`..` 段。
6. **`aggregate_prompt()` 的兜底写错了分支**：`text.strip() if isinstance(text, str) else
   str(text) or "（没有留下结果）"`——三元优先级让兜底只落在非字符串分支上，`result == ""`
   （最常见的失败形态）时给汇总的是一个**空段落**，读起来像「这个子任务什么都没找到」。
   修法：抽 `result_text()`，空串就说没留下结果；顺带把单步结果截到 8000 字（四步结果
   很容易超模型上下文，超了就是一次 400 → 空汇总）。
7. **队列：只读角色装不上就静默降级**。`_ensure_readonly_role()` 失败只打一行日志，任务
   继续以 `role=""` 跑，而记录里还是 `mode: "ro"` → 调度器让它和别的只读任务并行，它却
   握着全套工具。修法：装不上/不合规**不跑**（`stop_reason: read_only_role_missing`）。
   顺带：已存在的 `readonly` 角色要**校验内容**（`read_only` + 非空工具清单 + 不在禁止
   名单）——只断言名字等于没断言；空清单在 a2 里是「全部工具」，最容易漏。

**判断标准**：只读的承诺必须能在**机制层**被验证（工具层拒绝 + 工具清单），凡是「名字对了
就算」的检查都要再看一眼内容。

**回归**：`tests/smoke_planning_rules.py`（28：纯函数，校验/汇总提示词/角色判定）、
`tests/smoke_plan_orchestrator.py`（37：两段式、并行与独占、依赖失败、汇总失败、
planner 被要求的上限）、`tests/smoke_plan_parallel.py`（19：开关、只读角色、不合规角色）、
`tests/ui_parallel_turns.mjs`（12）。

**部署注意**：`toolkit_plan.py` 是**拷贝**到 `~/.tea_agent/ext/` 的（不是从源码目录加载），
改完要重新 `cp` + `POST /api/mcp/refresh`；队列侧改的是 `sched/task_server.py`，要换
那份文件再重启队列。P1-2 之后，**旧版 `a2_ext_py`（没有 `roles()` 接口）会让只读任务以
`read_only_role_missing` 失败**——换二进制/模块时把 `client.py` 一起换。

### 2026-11-28：消息平台（bus）落地 —— router / watchdog / channel 接入

需求 `docs/message-platform.md`、设计 `docs/message-platform-design.md`，实现分六个提交
（`03ed6a2` 平台 → `630bc10` 桥接 → `332b952` router → `73cd1a3` watchdog →
`dbd4a08` channel 心跳 → `231b981` e2e + 单元 + Windows 脚本）。

```bash
python3 sched/bus_server.py --port 8299 --data-dir ~/.tea_agent/bus   # 平台
python3 sched/bus_pump.py --status                                    # 桥接看到了什么
python3 sched/router.py   --bus http://127.0.0.1:8299                 # 说话 + 心跳
python3 sched/watchdog.py --bus http://127.0.0.1:8299 \
        --expect-heartbeat a2/heartbeat/router --expect-heartbeat a2/heartbeat/channel
python3 sched/telegram_bot.py --bus http://127.0.0.1:8299            # 前端报「我在」
```

测试（都在 `tests/`，本机全过）：`smoke_bus.py`、`smoke_bus_pump.py`、`smoke_bus_router.py`、
`smoke_bus_watchdog.py`、`smoke_channel_heartbeat.py`、`smoke_bus_e2e.py`。后四个各要
十几到几十秒（看门狗一轮最快 5 秒，这是它自己的下限）。

坑（都是这次踩到的）：

- **SSE 消息帧的 `data:` 行就是消息本身**（`{"id","topic","at","payload"}`），
  **没有**再包一层 `data`。我按 `frame["data"]["topic"]` 解析 → `last_seen` 永远是空的
  → 在发心跳的 router 也被报 `router_missing`。`tests/smoke_bus_watchdog.py` 抓到的。
  `event: gap` / `event: closed` 是另一种帧（没有 `topic`），只认 `topic` 就不会误收。
- **`since` 落在窗口外要明说**：`since` 大于最新 id（平台重启后客户端带着旧大数字）时
  发 `gap` + `reason:no_history`，**不能**当成「从 1 重放」——两者对客户端的意思相反。
- **回填不能走实时队列**：`since` 的回填单独一条路（只受窗口约束），否则补 1000 条的
  订阅者会先被判「太慢」，连 `gap` 帧都发不出去。
- **桥接的心跳**：第一版漏了（Q4 的固定名单里没有 `a2/heartbeat/pump`，于是桥接
  死了没人报）。2026-11-28 补上：需求 §2.5 登记 topic → `bus_pump.py` 每 30 秒发
  retain 心跳（带 `queue_connected` / 计数 / 缺口数）→ watchdog 映射 `pump_missing`。
  **默认仍只期待 router**：没跑桥接的机器不该被误报，要查就加
  `--expect-heartbeat a2/heartbeat/pump`（Windows 安装脚本默认加了）。
- **改这三个文件前先看行尾**：`sched/*.py` 在 Windows 检出是 CRLF，写补丁要「读入→
  归一化成 LF→匹配→写回时还原 CRLF」，否则 `count(old) == 0` 全部 MISS。
- **看门狗告警的冷却表在 `state.json`**：测试里等「同一个告警再来一次」会等不到，
  这是设计（默认 600 秒）。

### 2026-11-28：这些 python 测试在本机（Python 3.15t）的已知红

- `tests/smoke_wechat_bot.py`：`bot.login()` 里 `IPv4FirstHandler._check_hostname`，
  3.15 的 `HTTPSHandler` 不再把这个属性放在子类上。**与业务改动无关**（stash 掉改动同样报）。

---

## HTTP 层的并发天花板：cc_task 能不能救 SSE（2026-11-27 评估）

起因：看了 <https://github.com/ivan7wl/cc_task>（C 写的协程库，栈无关/栈有关两套，
Apache-2.0），想拿它改进 `3rd/cpp-httplib`。结论先说：

**能进这个仓，但解决不了我们真正的问题。** cc_task 本身没有 HTTP 服务器，它只是协程原语；
而我们真正的瓶颈不是「线程太贵」，是**每条 SSE 会占住一个 httplib 工作线程直到流结束**，
到 128 条时整个 API 停止应答。要解决它，要么改 vendored httplib 的写路径（路线 A），
要么另起一个事件驱动的 SSE 服务（路线 B）。

### 现状：SSE 与普通 API 抢同一个线程池

- `3rd/cpp-httplib/httplib.h` 是 0.61.0。`Server::listen()` 每 accept 一个连接就往线程池
  投一个任务（`httplib.h:14180`），**整个请求处理（含 chunked 的 provider）都在这个连接
  线程里跑**（`process_and_close_socket` → `process_server_socket` → `process_request` →
  `write_response`）。
- 线程池：`CMakeLists.txt:156` 设 `CPPHTTPLIB_THREAD_POOL_COUNT=32`，上限是它的 4 倍
  （`CPPHTTPLIB_THREAD_POOL_MAX_COUNT`）= **128 个线程**；超过就不再生线程，连接在队列里
  排队等一个空闲线程。
- 四个 SSE 端点全都是 `set_chunked_content_provider` + 阻塞 provider：
  `src/server.cpp:1492`（chat attach）、`:4005`（llm web）、`:7073`（chat）、`:7298`
  （turn events）。`ChatTurn::pump()`（`:1399`）在条件变量上等下一帧，最长 15 秒一次心跳。
- 代码里其实已经写明了这个代价：`src/server.cpp:1209`「Each one pins an HTTP worker
  thread for as long as it lives」。
- 上限是自相矛盾的：`max_subscribers_per_turn()`=8（`TEA_AGENT_MAX_SUBSCRIBERS`）×
  `max_active_turns()`=24（`TEA_AGENT_MAX_ACTIVE_TURNS`）= **192 条可能的 SSE > 128 个线程**。
  **2026-12-03 已落地护栏**：全局 SSE 上限 `TEA_AGENT_MAX_SSE`（默认 64），超过时
  `/api/chat`、`/api/chat/attach`、`/api/turns/{id}/events` 一律 `503 too_many_streams`
  + `Retry-After`，并在 `/api/capabilities` 的 `limits.max_sse` 报出来。容量核算按
  「全局 64 条流 + 每条占 1 线程 + 32/128 线程池」算，别再按 8×24 估。
- 网页端每个标签页会开：1 条 chat 流（`web/app.js:3402` 用 fetch+getReader）+
  **每个其它在跑的轮次一条 EventSource**（`web/app.js:1242`）。多标签页 × 并行轮次很容易
  逼近 128。

### 实测（脚本在 `.tea_agent_run/scripts/http_concurrency_bench/`）

同样的两个接口（`GET /hello`、`GET /stream`），httplib 用 tea_a2 现在的线程池设置：

| 并发 SSE | 线程数 | RSS | `/hello` 延迟 |
| --- | --- | --- | --- |
| 100 | 101 | 8.3 MB | 6 ms |
| 127 | 128 | 9.4 MB | 14 ms |
| **128** | 129 | 9.2 MB | **超时（>30 s）** |
| 200 | 129（封顶） | 9.5 MB | **超时**，而且只有 128 条流拿到数据 |

关掉**一条**流，空出一个线程，排队中的 `/hello` 立刻在 0.24 s 内返回。
也就是说：**SSE 铺满时不是「流变慢」，是整个 API 变哑**——浏览器只会一直转圈。

### cc_task 能不能进这个仓

能，进来的成本很低：

- **许可**：Apache-2.0，与 GPL-3.0-or-later 兼容（单向：Apache-2.0 → GPLv3）。
  要把 `LICENSE` + `NOTICE` 收进 `3rd/cc_task/`，并在 `docs/license.md`、
  `docs/source.md` 的表里加一行（和 mbedTLS 一样的处理）。
- **编译**：它是 C 代码（`cc_task/*.c` + 头文件，共约 2600 行，其中 878 行是各架构的
  汇编）。用 GCC 12 按项目现有 flag（`-std=gnu17 -Wall -Wextra -Werror`）**零警告**通过。
  它**不能当 C++ 编**（`CC_NULL` 的 `void*` 转换），但 `CMakeLists.txt:39` 本来就是
  `LANGUAGES C CXX`，把 `.c` 交给 C 编译器即可。
- **交叉编译**：mingw-w64 与 aarch64 都能编。**MinGW 上有个坑**：`cc_port.c` 里
  `cc_port_panic` 是 weak 符号，PE 链接器会把它丢掉 →
  `undefined reference to cc_port_panic`。自己提供一个 strong 的 `cc_port_panic`
  就好（README 也是这么建议的）。
- **它的测试套件**在 GCC 下全过，只有一项过不了：`-Wconditional-uninitialized` 是
  clang 独有的选项。也就是说**用 GCC 编译时，编译器不会告诉你「你在挂起点之后用了栈上
  变量」**——栈无关协程最大的坑，少了护栏。
- **它的价值定位**：它不是「快的协程」，是「小的协程」——单条任务 32 字节、无依赖、不需要
  C++20。这一点对我们特别重要：项目要兼容 C++14（`CMakeLists.txt:102`），`co_await`
  用不了；C++20 协程这条路要先把标准抬上去，而 cc_task 绕开了这个前提。

### 原型：把 SSE 换成事件驱动（cc_task + epoll，单线程）

`.tea_agent_run/scripts/http_concurrency_bench/bench_cc.c` 是一个最小原型：epoll +
cc_task（conventional task，GCC 没有 `-fblocks`），每条连接一个协程，非阻塞读写，
帧用定时器驱动。两个接口和 httplib 版一样，实测：

| 并发 SSE | 线程数 | RSS | `/hello` 延迟 |
| --- | --- | --- | --- |
| 128 | **1** | 2.6 MB | 6 ms |
| 500 | **1** | 5.6 MB | 110 ms |

500 条流、1 个线程、API 照常应答。对照 httplib 的 128 条就哑。

原型也暴露了真实成本：**协程库只占 2600 行，事件循环的胶水（部分写、背压、定时器、
连接清理）才是大头**——原型里 epoll 前后处理、定时器扫描、连接链表大约 400 行 C，
比协程库本身还多。

### 三条路线

**A. 改 vendored httplib，让 SSE 脱离线程池**（同端口，架构不动）

要动的地方（都在我们已经在打补丁的 `3rd/cpp-httplib/httplib.h` 里）：
`DataSink`（`:1513`）要能表达「暂时没数据」；`ContentProviderWithoutLength`（`:1556`）
的返回值语义要扩展；`write_content_chunked`（`:8927`）要能中途让出；
`process_server_socket`（`:6722`）里的 stream 是**栈对象**，要让连接能被挂起就必须把
socket/stream 的所有权转移出去；`process_and_close_socket`（`:14949`）挂起时不能
`drain_and_close_socket`。恢复时（新帧到达）再把这条连接交回写线程。

- 成本：400～600 行补丁 + 200 行写循环 + 测试；风险中高（TLS 的 `SSLSocketStream`
  所有权、keep-alive、httplib 升级时补丁要重打）。
  注意 SSE 响应**会**被压缩：四个端点都用 `gzip_stream()`（`src/server.cpp:648`）包了
  一层流式 gzip（浏览器都发 `Accept-Encoding: gzip`），压缩状态在 provider 的
  `shared_ptr` 里，跟着 provider 一起搬走即可，但写路径上确实多一层状态。
- 收益：SSE 线程数 → 0。

**B. 另起一个事件驱动的 SSE 服务**（不动 httplib）

把四个 SSE 端点搬到第二个端口的协程服务器（cc_task + epoll，或 C++20 协程），
httplib 继续只服务普通 API。

- 成本：自己写一小套 HTTP 解析 + chunked + keep-alive；跨端口要处理 CORS（响应里
  已经有 `Access-Control-Allow-Origin: *`）与鉴权（`EventSource` 不能带自定义 header，
  token 只能走 query）；端口可达性（防火墙、隧道、运维手册都要跟着改）。
- 收益：SSE 与 API 彻底隔离；**升级 httplib 不用重打补丁**。

**C. 不改架构，只把失败变好看**（几十行）

1. 把「每轮 8 个订阅者 × 24 个在跑的轮次 = 192」和「线程池 128」对齐：加一个
   **全局 SSE 上限**，超了立刻返回 503 + `Retry-After`，而不是让连接在队列里排队
   （排队 = 浏览器无限等待 = 看起来像服务器死了）。
2. 需要更多容量时先把 `CPPHTTPLIB_THREAD_POOL_COUNT` 调大（线程是贵，但实测 100 条
   SSE 才 8.3 MB RSS，能扛）。
3. **前端要配退避，否则 503 会变成压测**：`EventSource` 遇到非 200 响应按规范是
   「彻底失败」，不会自己重连；本项目的 `es.onerror`（`web/app.js:1250`）直接把流关掉，
   而并行面板每 2 秒刷新一次又会 `openParallelStream()` 重开（`web/app.js:972`）→
   服务端越忙，越被 2 秒一次的重试打。快速失败必须配「记住失败、隔一段时间再试」。

### 建议的顺序

1. **先做 C**：它便宜、直击真正的故障形态（「整个 API 变哑」）。这件事跟引不引入
   cc_task 无关，是本来就该有的护栏。
2. **真的需要 >100 条并发流时再做 B**：那时 cc_task 才有用武之地——它是 C 的、不依赖
   C++20、单线程能扛几百条流，正好是「一个专职 SSE 小服务」的形状。（也可以用纯
   callback + epoll 写，cc_task 只是让代码好看一点。）
3. **A 只在「不想开第二个端口」时才做**：它是把补丁打进第三方文件里，升级 httplib
   就要重打，风险最高。

**现在不引入 cc_task 到主二进制**：它解决不了当前的瓶颈（SSE 占线程），而我们真正缺
的是「SSE 不再和 API 抢线程」这件事本身。原型证明这件事可做（500 条流 / 1 线程），
但落地是路线 B 的一整套新服务，不是一个库的引入。

---

## MQTT 多隧道 + 隧道空闲自退（2026-11-27）

需求：一台设备上**同时跑多条隧道**（上限 4），每次 `wake` 都新建一条（新的 session），
`stop` 必须带 session；另加一条 `tea_a2 tunnel --idle-timeout`：**连续 30 分钟没有数据传输
就自己结束这条隧道**，把 broker 的房间、TURN 分配、中继端口和两端的进程放掉。

### 设备侧：一张表，不是一个实例

`TunnelController` 从「一个侧载」变成「一张表」：

- `entries`：`id → Entry`（`id` 自增，**session 是后来才知道的**，侧载打印出来才有）。
  所以查隧道有两条路：`find_by_session()`（给 `stop`/`status` 用）和 `list()`（给状态用）。
- **墓碑**：侧载退出后条目**不立刻删**（否则 `wait_for()` 拿不到最终状态），改成
  `state=stopped/failed` + `finished_at`，5 分钟后才 prune。`list()` 只吐活着的，
  所以「已退出的隧道」在列表里看不见（符合需求：查不到就是 `unknown_session`）。
- 上限 4 数的是**活着的**条目（`starting` 也占名额，因为它已经在拉侧载了）。

**坑（老代码里踩过的）**：读侧载输出的线程不能被新线程覆盖 —— 给一个还 joinable 的
`std::thread` 赋值会 `std::terminate`（设备日志里那句 "terminate called without an
active exception" 就是它）。现在这些 reader 线程都存在 `Impl::readers` 这个 vector 里，
`shutdown()` 时统一 join。

### 命令处理：从一条队列变成一个小池

以前 `CommandHandler` 只有**一个** worker，`tunnel.start` 会阻塞它最多 25 秒（等 session 码）。
四条隧道一起唤醒时会排队，第 4 条可能撞上 CLI 的 60 秒超时。现在是 **4 个 worker**
（= 上限的隧道数），谁抢到谁执行。

**命令 id 的幂等必须留着**：MQTT QoS1 是「至少一次」，broker 会重投。同一个 id 重投
**不能**再起一条隧道（那会白占一个名额）。做法是 `answers[id] → Slot{done, record}`：
命中就直接回上次的记录，**不执行**。

但注意：**重投时仍然要把回执再发一次** —— 运维可能没收到第一次。幂等的是「不执行」，
不是「不回答」（第一版把回答也省了，测试直接超时）。

### session 就是句柄

`stop`/`status` 都用 session 定位隧道。带来的后果：

- 别人的 session 一律 `unknown_session`（不能拿别的设备的 session 去停别人的隧道）。
- `tunnel.stop` 忘了带 session → `rejected: session_required`。
- **设备侧不监听任何端口**（9931 是客户端侧的），所以回执里那个写死的
  `"listen": "127.0.0.1:9931"` 字段是误导，删了；`mqtt_cli.py` 改成打印
  `--port 9931` 的命令模板，端口由使用者自己定（每条隧道一个）。

### 三个计时器，别搞混

| 计时器 | 语义 | 默认 |
| --- | --- | --- |
| `--wait-timeout`（侧载） | **等 peer** 的倒计时；隧道一旦打开就不计数了 | 300 秒（MQTT 拉起的是 1800） |
| `--idle-timeout`（侧载，新增） | 隧道开着但**没有数据** → 整条隧道结束 | 1800 秒 |
| broker 的 `--peer-idle-timeout` | **信令**静默就丢连接 | 600 秒 |

broker 那个对侧载**实际不触发**：侧载每 30 秒发一次 `{"type":"ping"}`（信令不静默）。
而且它管的是 broker 上的连接，不是端到端的业务数据。所以「隧道 30 分钟没人用就自己散」
必须**新做**。

**什么算「有数据」**：数据通道（和屏幕通道）上真正走过去的字节。心跳不算 —— 信令 ping、
SSE 的空注释行都不算。（a2 自己的 SSE 不发 keepalive，所以「页面开着不动」= 真空闲，
30 分钟后隧道会断、页面上的流被切断；这是需求要的效果，文档里写明。）

**空闲自退的退出码 = 3**（`src/tunnel_idle.h` 里的 `kIdleExitCode`，两侧共用）。
设备侧读到 3 就知道是「人走了」而不是「侧载崩了」，`/api/status` 里报成
`mqtt.last_exit_reason = "idle"`。

### broker 不用改

每个 agent 侧载**每次启动都自己造一个 session**（`room = "s" + session 前 8 位`），
所以四条隧道就是四个房间，天然隔离。broker 的「一个 agent + 一个 client」规则是
**按房间**的，所以每条隧道各配一个 client 即可。

### 测试

- `tests/smoke_mqtt_multi.py`：真 broker + 真 a2，24 项 —— 四条并存、第 5 条被拒、
  stop 按 session、status 列表/单条、命令 id 重投只起一条、`mqtt_cli.py` 的行为。
- `tests/smoke_tunnel_idle.py`：6 项 —— 没数据的隧道自己退（退出码 3）、
  `--idle-timeout 0` 不退、有流量的隧道不退。

### 行为变更（发版时要写进 release notes）

1. 重复 `wake` **不再**返回现有 session，而是**新建**一条（旧的语义作废）。
2. `tunnel.stop` **必须**带 session（旧 CLI 的 `stop <device>` 对新设备会被拒）。
3. `status` 不带 session 时返回**列表**（以前只有单数形态）。
4. 回执里没有 `listen` 字段了。

---

## broker 的 TLS 握手曾把整个 broker 卡死（2026-11-30）

**症状**：运维报「`mqtt_cli` 一直 TLS 握手超时」。TCP 连得上（0.2 秒），握手永远不完成。

**排查顺序**（下次照着走）：
1. 先怀疑自己：本地连不上 ≠ 我改坏了（我只动了 CLI 的命令语义，`connect()` 没碰）；
2. TCP 通 → 不是网络；
3. **在 VPS 上连 127.0.0.1 也一样超时** → 不是网络，是 broker 自己；
4. `ss -tnp | grep 8382` → 一堆 CLOSE-WAIT（接收队列里挂着 518 字节）/ FIN-WAIT-2，
   源 IP 多是公网随机地址（扫描器）；broker 的容量行一直 `signalling 0, fds 15`；
5. 读 `src/tunnel_broker.cpp` 的 accept 循环 → **TLS 握手在循环里同步做**：
   `accept()` 之后立刻 `tls_server->wrap()`，握手没完成就不 accept 下一个。
   **一个连上不说话的对端 = accept 循环永远停在那里 = 整个 broker 谁也不服务**
   （信令与 MQTT 一起死）。VPS 上那个 broker 已经这样卡了 **1 天 18 小时**。

**修法**（1.9.2）：
- 握手挪进 peer 线程（`TlsServer` 的类注释本来就写着「the handshake is quick and doing it
  there keeps the accept loop free」，代码不知什么时候漂了）；
- 握手加截止时间 `--handshake-timeout`（默认 15 秒）：到期用 `shutdown()` 切 socket，
  让阻塞在读里的握手失败退出。**靠 `SO_RCVTIMEO` 没用** —— mbedTLS 拿到 `WANT_READ` 会重试；
- 握手真并发了以后暴露第二个问题：**mbedTLS 的 CTR-DRBG 是共享且非线程安全的** →
  并发握手会偶发把 ServerHello 搞坏、客户端直接挂断（broker 日志里是
  `the TLS handshake failed: SSL - The connection indicated an EOF`）。
  解法：自己写一个带锁的 RNG 回调（**只锁取随机数那一下**，握手本身照旧并行）。

**教训**：
- **串行的代码搬到并发里，共享的可变状态就露出来了** —— 那个 DRBG 一直共享着，
  只是握手串行时看不出来。
- 顺手把 `TlsServer` 的注释与实现对齐了（注释说的是「在 peer 线程里握手」）。

**回归**：`tests/smoke_broker_handshake.py`（5 项）——静默对端不挡下一个、真被超时踢掉、
broker 说得出原因、**8 个握手同时来都成功**（DRBG 那条）、结束 broker 仍健康。
写完先在旧代码上跑一遍确认它**真的红**（`git checkout 9248754^ -- src/tunnel_conn.h
src/tunnel_broker.cpp` + 重编 → 2 项红），再把新代码放回去。

## 不再校验对端证书（2026-12-01）

用户拍板：「不需要验证 provider 的证书」，随后要求「删除 a2 / a2_broker 的 `--ca` 相关参数」。
这一版把整件事做完了。

### 为什么之前 a2 还在验

我上一轮评估时的结论是「broker/MQTT/tunnel 三条路都不验证书，只有 a2→provider 的 HTTPS 仍验，
所以 ca-bundle 机制在 a2 上不能删」。那个结论本身没错（当时确实在验），
但**前提被推翻了** —— 用户要的是不验。于是机制没有「保留」的价值，
整套为校验而存在的东西都得跟着走：内嵌的根证书包（188900 字节）、构建期的打包器、
磁盘上找 PEM 的回退逻辑、两个开关。

### 两条 TLS 路径，最容易漏的是第二条

| 路径 | 平台 | 原来 |
| --- | --- | --- |
| mbedTLS | Linux / macOS / Android / Windows 回退 | 加载内嵌根证书，`VERIFY_REQUIRED` |
| **WinHTTP** | **Windows 默认走它** | **拿系统证书库验签** |

只改 mbedTLS 的话，Windows 上 provider 请求**仍然在校验**（而且校验的是系统证书库，
不是内嵌那份）—— 平台之间行为不一致，且用户要的「不验」在 Windows 上根本没生效。
必须显式告诉 WinHTTP 别查：

```cpp
DWORD security_flags = SECURITY_FLAG_IGNORE_UNKNOWN_CA |
                       SECURITY_FLAG_IGNORE_CERT_CN_INVALID |
                       SECURITY_FLAG_IGNORE_CERT_DATE_INVALID |
                       SECURITY_FLAG_IGNORE_CERT_WRONG_USAGE;
WinHttpSetOption(request.get(), WINHTTP_OPTION_SECURITY_FLAGS, &security_flags,
                 sizeof(security_flags));
```

MinGW 的 `winhttp.h` 有这四个常量，**没有** `SECURITY_FLAG_IGNORE_REVOCATION`（别写）。
mbedTLS 那边把加载 CA 的整段删掉，恒定 `VERIFY_NONE`；`set_hostname()` 仍然调用 ——
它是发 SNI 的，很多服务器按 SNI 挑证书。

### 一个容易犯的错：删掉 flag 之前先看参数解析器

`a2` 的 `kBooleanFlags` 名单决定某个 flag **吃不吃下一个参数**：
名单里的当布尔开关（不吃），名单外的当「`--flag value`」（吃）。
`--insecure` 虽然已经没有任何作用，但把它从名单里删掉，
老命令行 `--insecure --port 8383` 就会**把 `--port` 吞掉**。

所以：`--insecure` 从 usage 和逻辑里删掉，**但留在 `kBooleanFlags` 名单里**（加注释说明为什么）。
这跟「删掉 `--ca-bundle`」是矛盾的，但两个二进制的处境本来就不一样：
`a2` 对未知的 `--flag` 静默忽略，`tea_a2 tunnel` 遇未知参数直接 usage() 退出码 2。

### 删掉的东西

`3rd/ca-bundle/`（根证书 + UPSTREAM_VERSION.txt）、`src/ca_bundle.h`、`tools/embed_ca_bundle.cpp`
（连带 CMake 里那套 embedder 与 `tools/host_embed/` 子项目里的第二个工具）、
`TlsOptions`（`ca_bundle`/`ca_pem`/`verify_peer` 三个字段）、`http_set_tls_config`/`http_tls_config`、
`main.cpp` 的 `find_ca_bundle()`、三个二进制上的 `--ca-bundle`/`--insecure`。

顺带：**每个二进制瘦了约 190KB**（内嵌的根证书没有了）。

### 验证：行为要翻转，不只是「编译过」

光编译过不算数 —— 要看到行为真的反过来了。自签证书的 provider：
改动前报 `X509 - Certificate verification failed`，改动后正常接受，
日志一行 `tls: peer certificates are not verified`。

⚠️ 那个自签 HTTPS 服务器**必须 `setsid` 起**，否则随 shell 退出 →
报的是 Connection refused，会被误判成「没校验」（这个坑我上一轮就踩过一次）。

### 顺带修好的 e2e 脚本

`.tea_agent_run/scripts/mqtt_e2e.py` 稳定红 2 项。**用 `git stash` 回到基线跑同一个脚本对比**，
证明红的是同样两项 —— 与本次改动无关，是脚本落后于 broker 的 zone 分组（`aa70e0f`）
与多隧道的 session 要求（1.9.2）：设备要带 `--mqtt_oper_name`，
`tunnel.stop` 必须带 `args.session`。补上后 11 项全绿。

**教训**：判断回归红项是不是自己的锅，**要在旧代码上跑一遍对比**，别只推理。
（又一次印证 2026-10-28 立的那条规矩。）

### 一句要说清的话

现在 **TLS 只保证「链路是加密的」，不保证「对面是谁」**。provider 的 API key
从此不再有证书这一层保护 —— 在不可信的网络上跑 provider 时要自己掂量。
真正的门在别处：provider 那边是 API key，隧道那条路是**房间令牌**（session 码）。

## `--broker_addr`：broker 自己声明对端可达地址 + 静态侧载的域名解析（2026-12-01）

- 需求：通过 a2_broker MQTT 拉起的 tea_a2 tunnel 应该用 broker 声明的地址（broker 可能在内网、映射到公网）。
- 链路：`a2_broker --broker_addr <host:port>`（默认本机默认路由 IPv4 + `--signal-port`，host 可域名）
  → `mqtt_server` 中继时盖进 `mt_control/*/cmd`（`args.broker_addr`）与 `*/resp`（顶层 `broker_addr`）
  → 设备 a2 用它 spawn 侧载（压过 `--tunnel-broker`；老 broker 不盖就沿用旧值）
  → `mqtt_cli` 打印 `broker_addr` 并把 `--broker_addr <host:port>` 放进 `next` 行。
  侧载的 `--broker_addr` 与 `--broker` 等价（新写法）。
- **真坑：静态链接的域名解析**。`src/net_nss.h` 把 `__nss_configure_lookup("hosts","files dns")`
  抽成共享函数，`http_socket.cpp` 与 `tunnel_sidecar.cpp` 共用；`tunnel/CMakeLists.txt` 现在也定义
  `TEA_STATIC_LIBC=1`——以前**只有 tea_agent 有**，静态 `tea_a2 tunnel` 一直是裸奔的。
  设备实测（aarch64 / glibc 2.35）：给域名时旧二进制 rc=134
  `dl-call-libc-early-init.c:37 ... Assertion 'sym != NULL' failed`；带 pin 的 rc=1
  `cannot reach the broker 127.0.0.1.nip.io:8382`（解析成功）。
- **别试 glibc FAQ 的 `-lnss_files -lnss_dns -lresolv`**：glibc ≥2.34 已把这两个模块并进
  `libc.so.6`，工具链里没有 `.a`（`ld: cannot find -lnss_files`）。pin 能用是因为
  `_nss_files_gethostbyname4_r` / `_nss_dns_gethostbyname4_r` 就编在 `libc.a` 里，
  pin 把查找钉到它们上、绕开 dlopen 型模块（设备的 nsswitch 里有 `mdns4_minimal`/`myhostname`）。
- `split_hostport` 不再用裸 `std::stoi`：`--broker_addr host:` 这类输入以前会 `std::invalid_argument` abort。
- 测试：新增 `tests/smoke_broker_addr.py`（12 项）；`mqtt_e2e.py` 加两项（answer 带 `broker_addr`、
  侧载用了 broker 声明的地址）共 13 项；`smoke_tunnel.py` 23/23。四平台编译干净。
  ⚠️ 测 broker 时记得给 `--max-peer-pair`（否则中继端口池太小直接退出），并**等
  `signalling on tcp/N (TLS` 日志**再起侧载——用裸 TCP 探活会让 broker 的 TLS 握手失败。

## 1.10.2 部署到新的 broker：bj_a2（内网机 + 公网映射）（2026-12-01）

- 版本 1.10.2（八处版本号），提交 `f238a17 release: 1.10.2`，已推 origin/main；四平台重配重编
  （buildinfo 全是 `1.10.2/f238a17d03d5`）。**未发版、未打包**（用户明确说不要发版）。
- 目标机 `ssh bj_a2` = 用户 `a2`（uid 1002）、x86_64、Ubuntu 24.04.5、内网 `192.168.12.139/24`。
  公网入口 `bjzk.zonekey.com.cn` → `36.112.70.164:58382` → 内网 `:8382`（**端口映射是别人做好的**，
  我们只是把 broker 声明成这个地址）。
- 只部署了 `a2_broker`（用户只要它）：`~/bin/a2_broker` 1.10.1 → 1.10.2（posix-static 全静态、strip 过，
  sha256 `d1a04fbc5023cb2c7b5302c11cb7b75f3e69472c708bd272163ef2983896b93c`），
  备份 `~/bin/a2_broker.bak-20261201-044002`；unit `~/.config/systemd/user/a2_broker.service`
  备份 `.bak-20261201-044002`，ExecStart 末尾加 `--broker_addr bjzk.zonekey.com.cn:58382`。
  替换用 mv（rename）不用 cp（静态 ELF 覆盖写 ETXTBSY）。
- 验收：横幅 `peers reach this broker at bjzk.zonekey.com.cn:58382`；unit active；外网 TLS 握手
  0.12s 成功、证书指纹 `2bfaa208…` 与 broker 自报一致（**证书没换**，broker.crt/key 还是 02:28 的，
  钉指纹的客户端不受影响）；MQTT 设备 `ai_server_cloud@172.27.85.142-00163e05f11b`（1.8.4）重连后，
  status answer 里带 `broker_addr: bjzk.zonekey.com.cn:58382`；wake → session `c82ac10b…` → stop
  收尾，broker 日志 `signalling 0`，无残留。
- ⚠️ **broker 一旦声明域名，收命令的设备侧载必须是 1.10.2+**：静态侧载没有 NSS pin 时解析域名直接
  SIGABRT（rc=134）。这台机上的 `tea_a2 tunnel`/`tea_a2` 仍是 1.10.1（Dec 1 01:23 装的，没动，用户只要 broker）。

## 静态 a2 的 MQTT 域名解析：NSS pin 必须放在启动最早处（2026-12-01）

gpu 机（`ssh gpu`，172.18.229.158，Ubuntu 20.04 / glibc 2.31）上 1.10.2 起不来：

```
tea_a2: dl-call-libc-early-init.c:37: _dl_call_libc_early_init: Assertion `sym != NULL' failed.
```

`zonekey_a2.service` 一直 crash-loop（`status=6/ABRT`）。命令行是
`--mqtt bjzk.zonekey.com.cn:58382` —— **broker 地址写的是域名**。

- 根因：`src/mqtt_client.cpp` 的 `connect_tcp()` 调 `getaddrinfo()`，**没有做 NSS pin**。
  1.10.2 的 pin 只在 `http_socket.cpp`（HTTP 路径）和 `tunnel_sidecar.cpp`（侧载）里，
  **a2 自己的 MQTT 路径漏了**。那台机的 `nsswitch` 是
  `files mdns4_minimal [NOTFOUND=return] dns myhostname` —— 后两个是 dlopen 型模块，
  静态二进制一解析域名就 dlopen → glibc 的 `_dl_call_libc_early_init` 断言 → abort。
- 修法：把 pin 提到 **`tea_agent_main()` 的第一句**（`src/main.cpp`），一次覆盖
  MQTT / HTTP / 本机地址（`env.cpp` 的 hostname→IP）三条路；`mqtt_client.cpp` 的
  `connect_tcp()` 里再加一道（模块自足）。pin 是 per-process 的，**必须早于第一次解析**。
- 真机对照（同一台机、同一个域名、同一组参数）：
  旧件 `rc=134`（`dl-call-libc-early-init.c` 断言）→ 新件 `rc=124`（**域名解析成功、
  连到了 broker**，只是我故意传错口令）。修好后 `zonekey_a2.service` active，
  MQTT `connected: true`，注册名 `ai_server_aligpu@172.18.229.158-00163e2372b4`。
- ⚠️ **本地复现不了**：开发机（Debian 12 / glibc 2.36）的 nsswitch 只有 `files mdns4_minimal
  [NOTFOUND=return] dns`，**没装 `libnss_myhostname.so.2`**，静态二进制照样连上 → 第一次"复现"
  其实是连成功了。只有装了 mdns/myhostname 模块的机器（Ubuntu 18.04/20.04 常见）会崩。
  判断一台机器会不会崩：看 `/etc/nsswitch.conf` 的 hosts 行里有没有 mdns4_minimal / myhostname，
  且 `ls /lib*/libnss_mdns4_minimal.so* /lib*/libnss_myhostname.so*` 有没有。
- **为什么不自己实现 DNS 协议**：崩的不是 DNS 实现，是**静态 glibc 不能 dlopen NSS 模块**
  这个加载器限制。自己写要重写 resolv.conf/hosts/CNAME 链/压缩指针/截断回退 TCP/超时重试/
  IPv6，而且动态构建仍走 getaddrinfo → 两套行为不一致。`__nss_configure_lookup("hosts",
  "files dns")` 一行就把查找钉回 libc.a 里**自己编进去的** files+dns，绕开所有 dlopen。

## 网页终端上传 100 MB：按路由限额 + 流式落盘（2026-12-02）

- 需求：终端的上传要能传 **100 MB**（原来 32 MB），而且不能把整个文件读进内存——设备内存小。
- **httplib 的补丁**（`3rd/cpp-httplib/httplib.h`，带 `PATCH (tea_a2)` 注释）：新增
  `Server::Post(pattern, HandlerWithContentReader, size_t payload_limit)`。**只有走 content-reader 的
  路由**能用这个大限额（body 逐块交给 handler，不驻留内存）；普通 handler 的 `req.body` 仍受
  server-wide `payload_max_length_`（64 MB）保护。实现上 `payload_limit_for(req)` 在
  `read_content_with_content_receiver` 里按 `req.matched_route` 查表——**`matched_route` 在
  handler 之前写入**，所以时序没问题。
- **写盘是原子的**：`tea::AtomicFileWriter`（`util.h` / `platform_fs.cpp`）写 `<目标>.tmp-<pid>-<n>`，
  最后一个字节到了才 `rename`；中途失败/取消 `abort()` 删临时文件。`AppendFile` 新增
  `write(const char*, size_t)`，不复制 socket 的缓冲。
- **超限要在 body 发出之前拒**：先看 `Content-Length`，超过 `upload_max_bytes()` 直接
  `413 too_large` 并返回（不调用 reader）。4xx 响应会让 httplib 加 `Connection: close`，所以
  没读的 body 不会被当成下一个请求。
  ⚠️ **chunked 请求超限时 httplib 会清掉我们写的响应体**（`content_reader_payload_too_large`），
  只能得到裸 413——浏览器 XHR 一定带 `Content-Length`，所以正常路径不受影响。
- **上限只有一个真相**：`tea::upload_max_bytes()`（`src/util.cpp`，默认 100 MB，
  `TEA_AGENT_UPLOAD_MB` 覆盖，1–10240，非法值忽略并 WARN）。agent 的 `/api/shell` 与侧载终端的
  `/api/term` 都在响应里报 `upload_max_bytes` / `upload_max_text`，前端据此**选完文件就拒**并显示上限。
  agent 与内置 tunnel 模式编译同一份 util.cpp，不会各说各话。
- **隧道数据面也改了**（`tunnel_sidecar.cpp`）：pump 的 socket 缓冲 16 KB → 64 KB（帧头带长度，
  新旧侧载互通），并加了**背压**：`dc->bufferedAmount() > 8 MB` 时暂停读本地 socket，否则一条慢
  隧道会把整个上传堆进侧载进程的内存。终端服务的全局 JSON body 限额降到 8 MB，上传路由单独用
  `upload_max_bytes()`。
- **前端**：两个终端页都改成 `XMLHttpRequest` 直传 `File`（不再 `file.arrayBuffer()`），
  `upload.onprogress` 画进度条；**>1 MB 才显示**进度条。隧道终端页的上传按钮 title 里写上上限。
- 测试：`tests/smoke_shell_upload.py`（100 MB 真传 + sha256 + 峰值 RSS 增长 < 64 MB + 413 不传 body +
  `TEA_AGENT_UPLOAD_MB=5` 生效）；`tests/smoke_tunnel_terminal.py` 里加了「100 MB 穿过整条隧道」。
  ⚠️ 写这类测试的两个坑：①启动的二进制**必须绝对路径**（测试会 chdir 到临时目录）；
  ② `tests/smoke_tunnel_terminal.py` 里有个本地函数叫 `http`，`import http.client` 会被它遮蔽 →
  用 `import http.client as http_client`。
  ⚠️ **shell 会话 id 是 `sh_…`，聊天会话是 `s_…`**：上传/下载用的是 `POST /api/shell/session` 返回的 id，
  拿 `/api/workspaces/{id}/sessions` 的 id 去上传只会得到 404。

## 「中断」必须真的结束这一轮和正在执行的工具（2026-12-02）

- 现象：点了停止（中断）后，卡在「模型请求」或「MCP 工具」上的轮次不结束，界面像是没反应。
- 根因有两个：
  1. **HTTP 客户端只在收到 chunk 时看 cancel 标志**（`llm.cpp` 的 chunk 回调）。provider 在
     「深度思考」/半开连接上一个字节都不发时，读循环会阻塞到 `read_timeout_ms`（默认 **10 分钟**）。
  2. **MCP 工具调用没有取消**：`McpClient::request` 用一次 `cv_.wait_for(timeout_ms)` 等答案，
     工具不返回就等满 `timeout_ms`（mcp.yaml 里常配几分钟）。
- 修法：
  - `HttpRequest` 新增 `cancel` 指针（`http.h`）。socket 后端（`http_socket.cpp`）的等待改成
    **200 ms 一片**的 `select`，每片看一次标志；connect 也按片等。WinHTTP 后端把 receive timeout
    切成 1 s 片并在 `WinHttpReceiveResponse` / `WinHttpQueryDataAvailable` 的超时错误上重试，
    直到 cancel 或 `read_timeout_ms` 到点。
  - **TLS 层的等待在 TLS 层自己身上**（`TlsStream::set_wait_policy(cancel, timeout_ms)`，
    `tls.h` / `tls.cpp`）。⚠️ 这是第一版踩的坑：原来只在 `Conn::fill` 外层切片、TLS 后端靠
    `SO_RCVTIMEO`，结果 `bio_recv` 把 `EAGAIN`/`WANT_READ` 交回 `MbedTlsStream::read()` 之后
    那里是 `for(;;) continue` 空转 —— 一条半截 record 就能让线程永远回不来：**读超时到不了、
    停止标志也看不到**（HTTPS provider 上「中断」完全失效，且吃满一个核）。
    现在 read/write/handshake 都在自己的循环里 `select` 等 socket（200 ms 一片），每片查
    cancel 与截止时间；`WANT_READ` 只代表「这片刻没数据」，不再立即重试。回归：
    `tests/smoke_tls_timeout.py`（7 项，真 TLS mock：正常往返 / 静默超时 / **stop 打断静默读**）。
  - 所有会等网络的地方都传了 `cancel`：LLM（`llm.cpp`）、网页搜索/抓取（`tools.cpp`
    `web_tool_post`）、机群（`toolkit_fleet`）、MCP（`McpRegistry::call` / `McpClient::request`）。
    MCP 的取消语义是**杀掉服务器进程**（协议层没法取消一个 tools/call），下一次用工具时
    `ensure_connected` 会重开一个——`tests/smoke_interrupt.py` 里用「中断后再调同一个 MCP 服务器
    的另一个工具必须成功」钉住这件事。
  - **前端停止按钮**（`web/app.js` 的 `stopStream`）：不再 3 秒后自己断开并提示「这一轮仍在服务端继续」
    ——那正是「按了停止它还在跑」的观感来源。现在发完 stop 继续跟着，`stopped` 事件到了才收尾；
    按钮在停止过程中禁用并显示「正在停止…」；20 秒兜底（真有不可中断的外部调用时）才断流并如实说明。
- 测试：`tests/smoke_interrupt.py` 从 13 项扩到 20 项——新增「provider 收了请求但一个字节都不发」
  与「MCP 工具永不返回」两种场景，都要求中断后 **15 秒内**收到 `stopped`，且 MCP 的服务器能被重开。

## 夜间日记轮次：一个会话、越写越长，最后自己读自己（2026-12-02）

- 现象：`夜间日记` 会话攒到 340 条消息，第二轮**首帧 187k prompt**，跑 116 步还没收尾。
- 根因四条，都在 `src/server.cpp::journal_nightly_fire` 一带：
  1. 轮次复用**同一个会话**且从不清理 → 上一轮的 tool 调用全进了下一轮的 prompt；
  2. 没有墙钟/迭代预算（`max_wall_ms` 默认 0 = 无限）→ 一轮能跑到天亮；
  3. 轮次自己的会话出现在 `memory_find(kinds=["conversation"])` 里 → 它读到的是自己昨晚的思考，
     每一读又变成下一轮的材料（自指）；
  4. `Workspace::active_on()` 把夜间会话自己算成「那天用过」→ 轮次成为自己再跑一次的理由。
- 修法：每轮开跑前**清空该会话的 transcript**（页面才是记录，思考不是）；给轮次
  `max_wall_ms=15min / max_iterations=100 / max_tool_calls=200`（2026-12-15 从 40/80 提到 100/200，
  并且提示词开跑前明说「必须在 100 轮之内结束」，常量 `kNightlyMaxIterations` 提示词与预算共用）；`memory_find_layers` 与
  `active_on` 都跳过 `journal_nightly.json` 里记的那个 session；上一轮还在跑时不抢（否则
  `launch_turn` 会把正在跑的那轮换掉）；`journal_nightly.json` 写不进去时用**进程内 map** 兜住
  一天一轮（否则只读盘会让它每分钟发一轮）。
- 测试：`tests/smoke_memory_journal_nightly.py` 21 → 28 项（新增「第二轮不继承上一轮 transcript」
  三条，靠把状态文件的日期改回昨天来模拟第二晚）。

## 夜间日记轮次：撞预算的轮次被记成了「跑过了」（2026-12-09）

- 现象：12-08 23:00 那轮跑了 951 s、**撞上 15 分钟的墙钟预算**，一个字节的页都没写
  （`video_analyse` 至今没有 `journal/2026-12-08.md`，而那天它白天是有活的）；12-08 那轮
  的 prompt token 从 20885 涨到 200161（**每轮把它自己再发一遍**，1M 的上下文窗口所以
  从没触发压缩），92456 个 output token 换回来 0 字节的页。
- 根因三条：
  1. **提示词没有终止条件**——没告诉轮次「页通常已经在了，先读、缺什么补什么、然后停」，
     于是它把整个预算花在「核对」上；
  2. **工具集里有注定空转的搜索**——`toolkit_workspace_search` 搜的是工作区**文件内容**，
     而 `.git` 被跳过、commit hash 又不在索引里 ⇒ 搜 commit 必然 0 命中（12-08 那轮 17 次全空），
     还把上下文撑大；
  3. **账记在开跑那一刻**——`journal_nightly_fire` 是 `launch_turn()` 之后**立刻**写
     `journal_nightly.json` 的，日志那句「the nightly round wrote <date>」也在开跑时就打了。
     ⇒ 撞预算被砍断的轮次跟写成了的轮次**在账上长得一模一样**，失败是隐形的，
     `state.date == today` 又让那天不会再跑第二次。
- 修法：
  - 提示词加终止条件（「页通常已经在了，先读、缺什么补什么、然后停」+「这轮没有 shell、
    没有 git，不要去找 commit hash」+「预算有上限，花在发生了什么上，不是花在检查上」）；
  - 轮次的工具集去掉 `toolkit_workspace_search`（那 17 次空搜索）；
  - **记账移到轮次结束之后**：`TurnSpec::on_complete` 回调（轮次结束时触发，带轮次的
    handle json）把「那天的页在不在 + 为什么停（`stop_reason`）」写回 `journal_nightly.json`；
    状态多出 `attempts`/`outcome`/`stop_reason` 三个字段（`src/workspace.h`）。
    撞预算且没写页 ⇒ 记成 `missing` + 日志告警 + **当天允许再跑一次**（`kNightlyMaxAttempts=2`）。
  - 三个「running ≠ 失败」的坑：轮次**还在跑**（不是失败）、轮次**崩了**（进程没了 → 读轨迹
    的 `stop_reason`）、页**已经在了**（白天会话写的也算数 → 不用再跑）。
- 教训：**「开跑」不等于「跑成」**——任何后台轮次的账都该在它**结束**时记；结束的方式
  （正常 / 撞预算 / 被杀）要一起记，不然失败就是隐形的。
- 测试：`tests/smoke_memory_journal_nightly.py` 28 → 42 项（新增「轮次结束时才记账」
  四条 + 「没写页当天可再跑一次、再跑一次仍没写就拒绝」七条 + 「页已在了就不重跑」两条；
  mock provider 加了个开关让轮次**不写页**，用来造「空跑」的轮次）。

## 记忆块按日历日冻结：午夜自己换版（2026-12-19）

- 现象：记忆块（进提示词的结论层）**按本地日冻结**——版本键是 `local_date_string(now)`。
  于是①**午夜一过就换版**（哪怕夜间日记被禁用、当天根本没写页）；②当天写的条目
  在第二天**自动**进了块，没人决定过它该不该进。
- 根因：把「一天」当成了推进信号，而真正的推进信号应该是**夜间日记**——日记写下哪一天，
  记忆才走到哪一天。之前那句注释（「the nightly journal is what moves the day forward」）
  跟代码对不上：代码里推进的是钟，不是日记。
- 修法（`Workspace::daily_memory_block()`，`src/workspace_memory.cpp`）：
  - 版本键改成 `memory_journal_version(journal_nightly_state())`：取
    `journal_nightly.json` 的 `outcome=written` 的那天；**没写页 / 没跑 / 被禁用 ⇒ 空**，
    空版本**不推进**（`memory_version_advanced()` 直接返回 false）。
  - 落盘的头换成 `# tea_agent memory snapshot (journal <日期>)`（旧头是本地日，
    形状故意不同 ⇒ 老文件重建一次，不会被当成旧版本读回来）。
  - 版本**只进不退**（`candidate > stored` 字符串比）：补写更早的一天不把记忆拉回去。
- 教训：**「冻结」要钉在推进信号上，不是钉在日历上**。钉日历 = 到点就变，
  等于「每天自动改一次提示词」，缓存前缀天天作废；钉日记 = 没人写日记就不变。
- 预算那条（同一批确认）：夜间日记轮的三个上限**都在提示词里声明**、都用同一处常量：
  `kNightlyMaxIterations=100`（轮）、`kNightlyMaxWallMs=15min`（墙钟）、
  `max_tool_calls=200`。用户要求「最多 100 轮、耗时不超过 20 分钟」⇒ 15 分钟留了余量。
  墙钟常量原先是散在预算里的 `15 * 60 * 1000` 字面量，提示词里没说 ⇒ 补上常量并写进声明。
- 测试：新增 `tests/smoke_memory_daily_freeze.py`（11 项）：日记不动 ⇒ 请求逐字节不变；
  写页的日记推进一版；没写页的轮次不推进；补写更早的一天不回退；重启后仍是同一份。
  `tests/smoke_memory_journal_nightly.py` 52 → 55 项（补「提示词声明 15 分钟」
  「预算里的墙钟是 15 分钟」「不超过 20 分钟」三条）。

## 网页工具的预算要读**工作区**设置（2026-12-02）

- `toolkit_search` / `toolkit_fetch` 原来只读 `ctx.config->settings`（机器级），而
  `web_tool_timeout_ms` 是文档里写的**按工作区**可覆盖项（`settings.yaml`）→ 写了也不生效，
  工具退回默认 60 s。改成 `ctx.workspace->settings()`（机器设置 + 工作区 settings.yaml 的叠加）。
  `ToolRegistry::timeout_ms` 同样改，否则工具的看门狗与传输层的超时对不上。
- 回归暴露方式：`tests/smoke_web_tools.py` 的 turn 3 原本靠「socket 读被 connect 超时(2 s)兜住」
  才过的；去掉那个误用之后露出真问题（60 s）。测试现在把预算写进工作区 `settings.yaml`。

## 「思考等级」调的是 `reasoning_effort`，`enable_thinking` 是死键（2026-12-05）

一次 77 轮迭代的长回合死在 `HTTP 400: invalid params, chat content is empty (2013)`，
查下来是两件事，都不是「模型笨」。

### 死键：`provider.yaml` 的 `settings:` 段已经不读了

`src/config.cpp` 里明确写着：provider.yaml 的 `settings:` 段**不再被读**，只有 4 个预算键
（`max_iterations` / `max_wall_ms` / `max_tool_calls` / `max_total_tokens`）例外，其余要去
`<tea_home>/tea_agent.yaml`（机器级）或工作区 `.tea_agent_run/settings.yaml`（工作区级）。
所以写在 provider.yaml 的 `enable_thinking: true` / `thinking_strength: 0.7` **等于没写**
（全仓只有 `tea_a2_agent.md` 里记着「被忽略」这一句）。

真旋钮是 `reasoning_effort`，取值优先级：**模型级**（`provider.yaml` 的
`models.<名>.reasoning_effort`）> 机器级 `settings.reasoning_effort`；
`auto` = **不发这个字段** = 网关自己定。MiniMax 只认 `low/medium/high/xhigh/max`
（`off` 会 400；`minimal` 认但没测出差别）。实测同一道难题：不带字段 reasoning 5212 tokens，
`low` 745，`medium` 1913。**改 provider.yaml 不等于生效**——实例是启动时读的，
`POST /api/config/reload` 在有轮次跑着时返 409。

### 坑：请求里全是 system 消息会被 MiniMax 拒

直连 api.minimax.cn 实测：`[system]` 和 `[system, system]` 都报
`chat content is empty (2013)`；`[system, user]`、`[system, assistant]` 正常。

触发路径：压缩把 743/744 条消息折进摘要后，留在窗口里的最后一条是**孤儿 tool 结果**
（它对应的 assistant tool_call 已经进了摘要）→ `repair_tool_calls` 把它当孤儿删掉 →
请求只剩 system 消息 → provider 拒 → 回合死。**修法**（`src/agent.cpp`）：
保留的窗口里优先留最后一条**问题**（user 消息），且请求里至少要有一轮对话
（user/assistant），否则补一条占位 user 消息。

### 前缀缓存：头必须逐字节不变

实测（api.minimax.cn，同一份前缀改动只动一处）：头部 system 消息**改一个字**，命中率
从 98.9% 掉到 3.5%；改尾块只掉到 75.6%。所以**压缩摘要必须走尾块**（和 memory/journal/
agent.md/todo 一起），它每次压缩都变，放头部等于每次压缩都清零一次缓存。
判据用请求体的**头部哈希**（`tests/smoke_memory_tail_block.py` 就是这么钉的），
不是 provider 的 `cache_read`——后者 mock provider 根本不返回。

## 机制层 subagent：池、闭包子任务、`rw` 独占（2026-12-07）

分支 `feat/subagent-mechanism`（基线 536136c = origin/main）。§10/§11 的多 agent 在**策略/扩展层**
（`sched/`），这一版做的是**内核里的一等公民**：模型自己决定拆，内核只管并行与收口。

### 形状：工具，不是内核偷偷摊开

新增工具 `toolkit_subagent`（`src/subagent.cpp`）。**该不该拆由调用它的模型判断**——它手里有完整
对话，「这个任务能不能并行」它最擅长；内核不猜。工具收 `goal`（整体任务）+ 可选 `tasks`
（模型已经想好的闭包子任务）；不给 `tasks` 就内核自己拆一次（一次 `llm_chat`，`stream=false`，
输出 `{"title","steps":[{"title","prompt","mode"}]}`）。

**闭包是硬要求**：子任务的 prompt 必须写清做什么/在哪儿做/做成什么样，因为子 agent **看不到**
这段对话。子 agent 继承父轮次的 provider/model/`allow_paths`/exec 围栏/persona，**拿不到**
`toolkit_subagent` 本身（`TurnOptions::subagent_depth` + 工具清单收窄 + 工具本身再拒一次）——
套娃不是调用者要的。

### 池：`ro` 并行、`rw` 独占

`Pool`（`src/subagent.cpp`）：池大小 `subagent_pool_size`（默认 4，**0 = 工具根本不上模型的桌**，
`src/agent.cpp` 里从 tools_json 里剔掉）。规则与队列版一致（`sched/planning.py` 的 `check_modes`）：
`ro` 与 `ro` 可以同时跑；**`rw` 独占**——它跑的时候没有别的子任务在跑，它在跑的时候也不许别人起。
理由是同一个：工作区是一份，两个会写的任务同时改一个文件，谁赢取决于时序。

`ro` 子任务跑在**只读角色**下：`read_only=true`（文件工具的写/删/移被工具层拒）+ 显式
`options.tools` 白名单（没有 `toolkit_exec`/`toolkit_memory`——命令能写任何
东西，那两个会改共享状态）。**`Role.tools` 只是提示不是强制**，强制必须走 `options.tools`
（`src/agent.cpp` 的 `tool_allowed_by`）。

### 子轮次的事件绝不能叫 done/error/stopped

服务端 `ChatTurn::observe_event` 把 `done`/`error`/`stopped`/`budget` 当作**父轮次**的终态——
子任务跑完就把父轮次判成结束了。所以子事件全部改名成 `type="subagent"` + `phase`
（`plan`/`start`/`tool`/`result`/`done`），子轮次自己的 `done` 被丢掉。网页上是一条**跑马灯**
（标题 + ro/rw + 状态点 + 秒数），跟着 SSE 走；**不转发子任务的正文流**（几个子 agent 的
token 灌一个气泡没法读），要看正文去它自己的会话。

**跑马灯不是「一块面板」，是一条浮在对话上的横带**（2026-12-08）。原来那块面板贴在输入框
上方，**占对话区的布局**（把对话压下去几十像素），而且和 todo 面板长得一样，分不清谁是谁。
现在：

- **浮层，不占布局**：fixed + body 级，锚在**对话列的左缘**、输入框的上方。对话照跑，
  气泡、滚动位置、输入框都原样留在下面。
- **跟「并行中的轮次」的热区分开**：那边是**同工作区的其它活跃主题**（别的会话正在跑的轮次），
  在**右下角**、**中性灰**；这边是**这一轮拆出来的子 agent 池**，在**左下角**、**品牌蓝**
  （`--dsw-alias-subagent-accent`）。位置和颜色都分开，一眼分得清。
- **无缝滚动**：位移量必须正好是「一份内容」的宽度（`--sa-shift`，JS 算的 px —— **不能用
  百分比**，百分比是按整条算的，差一点也不接缝）；窗口装不下一份时，后面接足够多的**回卷副本**
  （`#subagent-list-echo`，内容一模一样，`aria-hidden`），滚到最后也不露白。
- **悬停停住**：不然点不中。
- **回卷副本也是真牌子**：点击用**事件委托**（读 `data-index`）——副本是克隆出来的，
  `onclick` 不会跟着克隆走。
- **秒数固定占位**（`.subagent-time{width:3.4em}`）：它一出现牌子就变宽、位移量跟着变，
  整条会跳一下。
- **抽屉里的「派给它的活」**：内核写的那段闭包提示词，**只有磁盘上那个会话里才有**
  （实时镜像转发过来的只有回答、思考、工具调用）。所以抽屉打开时读一次子会话的
  `GET /api/sessions/{id}`。回答**只画一遍**（实时优先、落盘兜底）——两处都画，
  同一段话会出现两遍。

### 父轮次的钱袋子要看得见子 agent 花的

子轮次是**真的轮次**（同一个 `Agent::run_turn`），花的是父轮次的钱。所以池把子轮次的 usage 挂在
工具结果上（`meta["usage"]`），父轮次把它加进 `tokens_used()`——一轮通过池子买来的一百次模型
调用不能看起来像没花钱。子任务写出的文件也并进**父会话**的产物清单（`meta["artifacts"]`）。

### 真坑：子会话被「别的会话的近期对话」引用回父上下文

`build_tail_block` 有一段「别的会话的近期对话」（`Workspace::recent_conversation`）。子任务用的是
**同一个工作区**里的独立会话，于是**父轮次第二轮请求的提示词里出现了子任务的闭包提示词**——
父模型自己写的提示词被抄回来喂给它自己；反方向也一样（子轮次引用到父会话的对话，「闭包」就漏了）。
smoke 测试里表现为「父请求被误判成子请求」，一连串用例连锁塌。

修法：`SessionInfo` 加 `subagent_parent`（父会话 id，随会话落盘），`recent_conversation` **跳过
带它的会话**（子任务是干活，不是人话会话）；子轮次的尾块再把父会话排除掉（`RecentQuery::
exclude_session_ids`）。顺带把「子任务不能套娃」也钉住。

### 回归

`tests/smoke_subagent.py` 39 项，假 provider 用**闸门**证明并行（两个子任务的请求必须同时在飞，
否则 5 秒超时失败），并钉住：只读子任务拿不到 `toolkit_exec`、内核拆分走一次规划调用、子任务会话
真的落了盘、产物并进父会话、SSE 里有 `subagent` 事件而**没有**把父轮次提前判成结束、父预算累计、
`subagent_pool_size: 1` 串行、`0` 时工具不出现。

写 mock 时踩的一个坑：**「最后一条消息是 tool」不等于「工具结果回来了」**——内核在上下文末尾会追加
一条 system 消息（尾块），所以判据得是「**存在** role==tool 的消息」。


## 思考强度这条链：`auto` 到底算什么（2026-12-07）

被问「模型配了 `reasoning_effort: auto`，会用 default 还是 high」——追代码发现**两个都不是**：
`auto` 不是某个强度值，是**这个字段根本不上线**（`src/llm.cpp:759`：`send_reasoning_effort`
为假或值为 `auto` 时，请求体里没有 `reasoning_effort`）。取值表 `kEfforts` 里也**根本没有
`default`**（auto/none/off/minimal/low/medium/high/xhigh/max）。

但底下埋着一个真尾巴：**模型级的 `auto` ≠ 不上线**，它先回落到全局那层
（`src/llm.cpp:568-569`）。整条链（假网关实测钉死）：

| 层 | 语义 |
| --- | --- |
| 请求级（`/api/llm/chat` 请求体 / 本轮 knob） | `auto` 或 null = **无条件不发**，压过下面两层 |
| 模型级（`provider.yaml` 的 `models:`） | **模型级优先**（唯一如此的旋钮，其余都是全局优先）；`auto` = 跟随全局 |
| 全局级（`tea_agent.yaml` 的 `settings:`；agent 轮次还叠加工作区 `settings.yaml`） | 全局也是 `auto` 才真的不上线 |

另有一道闸：模型没声明 `supports_reasoning: true` 时，**模型级**配的值也不发（不会思考的模型
不该被要求思考，不认识的字段会让网关回 400）；**请求级不管这道闸**——调用方知道自己的网关
（`off` 照发）。这也解释了「改 provider.yaml 不等于生效」的一部分。

**体感上"像 high"是网关自己的默认档**，不是 tea_a2 选的：12-05 实测 MiniMax 同一道难题，
不带字段 reasoning 5212 tokens，而 `low` 745、`medium` 1913 ⇒ 隐式默认比 `medium` 重得多。
今天重建探针又测出更硬的一条：**MiniMax 收到 `reasoning_effort: "auto"` 直接回 400**
（`invalid reasoning_effort: "auto"`），`off` 也 400 → `auto` 绝对不能上线。

**改掉的是「说错了」（行为本身没错）**：模型配置页把 `auto` 标成「自动（不发这个字段）」——
它其实是「跟随全局设置」，全局那层设成 high 时这个模型就会真的发 high 出去；`docs/api.md`
同样漏了回落规则，且旋钮优先级那句把 effort 也算成"全局优先"（它恰恰是唯一的模型级优先）。
两处都改准了。

**新增 `tests/smoke_effort_chain.py`**（14 项全绿）：原来只有 `smoke_llm_knobs` 钉了请求级
`auto`，模型级→全局的回落、`supports_reasoning` 闸、工作区级那条路**都没有回归兜底**。

**自己的坑**：给新探针起名 `probe_reasoning_effort.py`，**覆盖了 12-05 已有的同名脚本**
（`.tea_agent_run/` 不在 git 里 → 覆盖了就是没了，找不到原件）→ 按开发笔记重建了一份等价的、
改名 `probe_provider_effort.py`；自己的离线探针改名 `probe_effort_chain.py`。
**`.tea_agent_run/scripts/` 里的脚本不在 git 里 ⇒ 起名先看目录。**

---

## 角色：钉死思考档位与只有两个工具的内置角色（2026-12-08）

用户要求：内置一个新角色「阿巴阿巴」——**只准用 `toolkit_memory` 和
`toolkit_load_image` 两个工具**（其它一律禁止）、**思考强度钉死 `low`**、系统提示词
固定成一句「你是一个有用的助手，认真回到任何问题」。

**角色从此能钉思考档位**（`src/role.{h,cpp}`）：`Role` 多了一个 `reasoning_effort`
字段，角色 YAML 里写 `reasoning_effort: low`。解析时**对着已知的档位表校验**
（`config.h` 的 `kReasoningEfforts`，与设置页同一张表），写错就**报错**（这个角色文件
读不出来、角色列表里会报出来），而不是把 `turbo` 原样发到线上。
优先级（`src/agent.cpp` 的 `run_turn`）：**这一轮请求体里显式给的 `reasoning_effort`
> 角色 > 模型级 > 全局**——角色压得过机器设置，压不过调用方这一轮点名要的档位
（调用方更具体，这与角色其它旋钮「调用方赢」的规矩一致）。仍然过**模型级那道闸**：
模型没声明 `supports_reasoning: true` ⇒ 字段不上线（不认识的字段会让网关回 400）。

**新内置角色**（`src/role_builtin.cpp` 的 `kAbab`，id `abab`）：它**不是**一个阶段，
是「只会聊天」的小角色。`tools:` 里只有那两个名字 ⇒ 白名单是**精确匹配**（不是 `*`
家族），所以 `toolkit_memory_find` / `toolkit_memory_read` / `toolkit_memory_image`
这些**同前缀的工具也不给**（`tool_allowed_by()` 只认全等或结尾 `*`）；模型不支持视觉时
`toolkit_load_image` 还会被另一道过滤摘掉。`system_prompt` 替换人设那一段，所以这一轮
提示词的开头就是那句话。

**坑**：

- **角色 id 必须是 ASCII**：`valid_role_id()` 只认字母数字与 `-_.`；中文只能放在
  `name:`（显示名）里。所以内置角色的 id 是 `abab`，显示名才是「阿巴阿巴」。
- **内置角色也能当当前角色**：它们不是文件，但 `set_current_role()` 认
  `builtin_role_text()` 里的 id ⇒ `POST /api/workspaces/{id}/role {"role":"abab"}`
  直接可用（工作区里同名的文件会盖住模板）。
- **工具白名单要在两处都生效**：给模型看的那份（`build_tools()`）与模型真去调用时拦的
  那份（`tool_allowed_by()`）——只做前者，模型叫了别的工具照样会跑。
- **mock provider 的模型要声明能力**：`supports_reasoning: true`（否则档位过不了闸门，
  线上看不到那个字段）、`supports_vision: true`（否则看图工具被摘掉）。
- 内置角色数从 5 变 6 ⇒ `tests/smoke_role.py` 与 `tests/ui_role.mjs` 里钉住「五个」的地方
  都要改成 6。

## MQTT 账号口令只存 md5（hash_pass）（2026-12-10）

`a2_broker.db` 的 `mqtt_accounts` 多了一列 `hash_pass`（可空），**口令的 md5 放这里**，
`pass` 列（明文）迁移后是空的。broker 认证时算 `md5(客户端发来的口令)` 再比 `hash_pass`。

**为什么是 md5 而不是 bcrypt/argon2**：要跟**已有的**客户端和运维脚本对齐（客户端发的是
明文口令，broker 自己哈希），而且 `hash_pass` 要能被别的工具算出来（运维手工改库、
脚本核对）。代价是**无盐 md5 可被字典表撞** ⇒ 口令本身必须够强。将来换 KDF 时，
`hash_pass` 换列、认证路径换实现，老的明文口令列仍然是迁移入口。

**哈希口径**（错了就是「改了口令却登不上」，且没有任何报错）：
输入是口令的原始 UTF-8 字节，**无盐、无换行、不 trim**；输出是**小写 16 进制 32 字符**。
⚠️ `echo "pw" | md5sum` **多带一个换行**，算出来的哈希对不上 ⇒ 手工算要用
`printf '%s' "pw" | md5sum`（macOS 是 `md5 -q`）。

**账号只由 broker 自己的四个子命令管**，它们跟认证用**同一份** md5 实现，
不会出现「自己算的哈希和 broker 认的不一样」：

```bash
a2_broker add_user   <user> <pass> [device|operator] [--turn-db <file>]  # 新建
a2_broker ch_pass    <user> <pass>                    [--turn-db <file>]  # 修改（key=user，只改口令）
a2_broker rm_user    <user> [--force]                 [--turn-db <file>]  # 删除
a2_broker list_users [--role device|operator]         [--turn-db <file>]  # 列出（默认全部）
```

四条规格（2026-12-11）：①新建 = user + pass + role；②删除 = user；③修改按 **key=user**
定位，**只能改 pass、不能改 role**（`ch_pass` 见到 role 参数直接拒绝，`add_user` 见到同名
账号直接拒绝 —— 换角色 = `rm_user` + `add_user`，因为 role 决定这个账号能碰哪些 topic /
zone）；④列出可选 `--role`，默认全列，**从不打印口令或哈希**，只说口令存在哪
（`md5` / `clear` / `none`）。

`rm_user` 的两道闸（都是「宁可拒绝，也不悄悄改掉别的东西」）：删的若是 operator 且它是
**最后一个** operator，或它的 zone 里**还有设备**（`mqtt_devices.oper_name`，`oper_name`
为空的行也算在默认 zone `zonekey` 里），就拒绝并把后果写出来，`--force` 才删。删完账号
登不进去，但**已经连着的会话不断**（认证只在 CONNECT 时查库）；设备登记留在
`mqtt_devices`（带着 zone），只是再也没法用这个账号登录。默认 zone 名 `zonekey` 的常量
从 `src/mqtt_server.cpp` 的匿名 namespace 挪到 `src/mqtt_accounts.h`（`kDefaultZone`），
broker 与账号工具共用一份（`rm_user` 靠它判断「默认 zone 的 operator 走了，那些设备就没人
能管了」）。

子命令必须在 **argv[1]** 判定（`parse_options` 循环把任何非 `--xxx` 的参数当
「unknown option」）。`--turn-db` **复用**已有的那个 flag（`a2_broker.db` 是同一个账号簿
文件：`turn_accounts` + `mqtt_accounts` + `turn_usage` 三张表都在里面，broker 启动时
`opts.turn_db` 直接当 `mqtt_options.db_path` 传下去）⇒ 运维只需记一个 flag。
`--pass-stdin` 让口令从标准输入进来（argv 里会出现在 `ps`）。

**两条安全闸**（都是「宁可拒绝，也不弄出一个能被人钻的空子」）：

- **`PRAGMA user_version` = 账号簿的 schema 版本**。新 broker 启动时在加完 `hash_pass`
  列后置 1；`ch_pass`/`add_user` 读到 ≠1 就**拒绝执行**并提示「先用新版 broker 起一次」。
  理由：**旧 broker 读到 `pass=''` 的行时空口令可以登录** —— `sqlite3_column_text`
  对空串返回的是**非 NULL** 指针，`src/mqtt_server.cpp` 里那句 `password == stored`
  于是成立，而 MQTT CONNECT 不带 password flag 时 `out->password` 默认就是 `""`。
  所以绝不能让工具在旧 broker 仍在服务同一文件时把 `pass` 清空。
  ⚠️ **回滚必须连库一起还原**（迁移前备份 `a2_broker.db`），不能只换回旧二进制：
  否则 user_version 还是 1，旧 broker 照样读出空口令可登录。
- **空口令永远不匹配**（认证路径直接拒），并且账号簿里 `pass` 为空的行迁移时**跳过**
  （不给它算一个 `md5("")`）。
- **`rm_user` / `list_users` 刻意不要 user_version 这道闸**：删一行**不会**制造「空口令」
  洞（不在簿里的账号谁也登不进，新旧 broker 都一样），列账号只读 ⇒ 任何账号簿都能用；
  但两条命令**都不建库**（路径不存在直接报错，不会像 `sqlite3` 那样顺手建个空文件 ——
  现场就有过 0 字节的 `~/.tea_agent/tunnel/a2_broker.db` 红鲱鱼）。`list_users` 用
  `SQLITE_OPEN_READONLY` 打开，`rm_user` 用 READWRITE 但不带 CREATE。

**启动时的迁移**（幂等、单事务、并发安全）：哈希优先于明文 —— 一行既有 `hash_pass`
又有明文 `pass` 时**哈希赢**，明文被丢掉并在日志里**点名那个 user**（让人知道
`UPDATE ... SET pass=` 是无效的，命令行里那条被静默忽略）。哈希格式不对的行当成
「没有哈希」处理（用它的明文口令重算一份）。**迁移失败不阻止 broker 启动**：
只读库/被锁的库降级成明文路径继续服务，并打印「口令仍是明文」。

**运维侧**：库里只有 md5，**operator 的明文口令要自己另存一份**（密码管理器/离线笔记）。
本机取口令的脚本（`.tea_agent_run/scripts/op_pass.py` 等 7 个）已改成从
`~/.tea_agent/mqtt_operator.pass`（`TEA_MQTT_PASS_FILE` 可改路径）读，并拿它跟库里的
哈希对一遍再吐出来。文档：`docs/ops_manual.md` §5.4.1、`docs/mqtt_control.md`、
`docs/tunnel_broker_manual.md` §六。

**回归**：`tests/smoke_mqtt_hash_pass.py`（45 项：迁移/幂等/回填/冲突行/坏哈希/空口令/
只读库降级/`ch_pass`/`add_user`/user_version 闸门/哈希口径对 `md5sum` 与 `hashlib`）。

**认证失败计数与退避（测认证时必踩）**：`src/mqtt_server.cpp` 的 `authenticate()` 按**用户**
记失败次数（`failures` map），**连错 5 次后该账号被锁 `1<<n` 秒**（第 5 次失败后锁
`1<<5`=32s，第 6 次起封顶 `1<<6`=64s），锁定期内**连正确的口令也返回 connack=4**。
认证成功会 `failures.erase(user)` 清零。⇒ **写「错误口令被拒」的测试时，正向用例
必须排在负向用例前面**，否则会误判成「正确的口令也登不上」。
**别拿真账号去压测这个脚本**——它本来就会把账号锁住。

**协议级认证矩阵**：`tests/mqtt_raw_auth.py`（纯标准库裸 MQTT，直发 CONNECT 看
CONNACK 返回码）：正确口令 `ACCEPTED(0)`；**空口令 / 无 password 字段 / 错误口令 /
无凭据 全部 `connack=4` 被拒**。
⚠️ `mqtt_cli.py` 测不到这一层：它 `--pass ""` 在**客户端侧**就被参数校验挡了
（报「--user and --pass are required」），根本打不到 broker ⇒ 验「空口令进不去」
必须用裸 MQTT 或协议级工具。`mqtt_cli.py` 的 `stop` 要带 `--session`（位置参数是
device，不是 session 码）。

---

## 打转闸门改成两段式：「停在哪一轮」是不变量（2026-12-10）

模型**同名同参调同一个工具、而且连回来的结果也一样**连着来几次，内核就当成「在原地打转」
掐掉这一轮（`max_identical_outputs`，默认 3）。但内核分不出两件**长得一样**的事：模型在原地
打转，和模型在**等**一个还没变的东西（构建还在编译、端口还没起来、日志还没长出来）——在它
眼里两者都是「同一个调用、同一个结果」。**只有模型自己分得出**它在等什么。

⇒ 闸门改成两段式（提交 `e2c8bb0`，1.12.5）：

- **阈值前一轮先提醒**：新增 SSE 事件 `repeat_warning`；提醒随**下一次**请求进模型的上下文
  （走 `build_tail_block` 的尾块，每轮重建、不落盘），教它把等待变成看得见的差异（命令里
  带上时间或计数，或换一个信号看）。
- **被提醒过的那个调用再原样重复**，才判定打转并停这一轮（`stop_reason: "repeated_output"`）。
- 模型改了做法 ⇒ 一轮跑到模型自己收尾，**不算打转**。
- 阈值 **≤ 2 时不提醒**：提醒至少要等到**第二次**相同结果才说得出口，而那一次就是停下来的
  那一次，发一个模型根本没机会反应的提醒只是噪声。此时闸门与从前一字不差。

⚠️ **不变量：停下来的那一轮与从前一模一样**（阈值 3 ⇒ 第 3 次相同结果上停）。这条不能动。

早先的版本让闸门「到阈值才提醒、再原样重复一次才停」，停的那一轮**往后挪了一轮** ⇒ 撞上
轮次预算，「在原地打转」被记成「**预算用完**」，在任务队列里就是一次「**正常完成**」，比停下
来更糟。**是基线对照抓到的**：`smoke_task_budget` 在旧代码上 21/21 全绿，改完红 3 项
（症状：任务状态变成 done、`stop_reason` 变成 budget）。

⇒ **闸门与轮次预算会撞车**。凡是要动「停在哪一轮」，先拿 `smoke_task_budget` 做基线对照。

另：收尾消息只在提醒**真的进了模型的请求**时（`notice_delivered`）才说「提醒过它之后它仍然
这样」——阈值 ≤ 2 时模型没机会反应，说那句话就是假的。

代码：`src/agent.cpp`（`build_repeat_notice` / `run_turn` 里的 `streak_warned`、`repeat_notice`、
`notice_delivered`）、`src/agent.h`（`build_tail_block` 与 `build_context` 各多一个
`repeat_notice` 参数）、`web/app.js`（`repeat_warning` → 一条 notice）。
文档：`docs/api.md`（事件表）、`docs/config.md`、`docs/tools.md`、`docs/testing.md`。
测试：`tests/smoke_repeat_guard.py`（34 项）。

## MQTT 设备描述 show_name（2026-12-11）

注册名 `<name>@<ipv4>-<mac>` 只能是 `A-Z a-z 0-9 . _ -`（`src/main.cpp` 启动时校验），因为它是 MQTT
client_id、也是 topic（`mt_register/<注册名>`、`mt_control/<注册名>/cmd|resp`），ACL 与 zone 都按它
精确匹配。**给人看的描述另开一个字段**：`--mqtt_show_name <desc>`，任意文字（中文可以，最多 96 字节、
不能有控制字符，过 `sanitize_utf8()`），**只显示、不匹配**。

三处各做了什么：

- **tea_agent**：`MqttSettings::show_name`（`src/config.h`）+ `--mqtt_show_name` / `--mqtt-show-name`
  （`src/main.cpp`）；注册 JSON 里**非空才加** `show_name`（`src/server.cpp`）⇒ 不给这个参数时注册载荷
  与以前一字不差。
- **a2_broker**：`mqtt_devices` 多一列 `show_name TEXT`（建表即有；已存在的表启动时 `ALTER TABLE`
  自愈，失败只告警不致命）；`update_device_info` 读 `show_name` 存进去（列不存在时退回旧 SQL，
  设备信息照旧存）；**broker 自己发的那条离线 retained 也带上它**（`stored_show_name()` 从库里读）
  —— 那条记录会顶掉设备那条注册，不带就丢了描述。
- **mqtt_cli**：`collect_devices` 按注册名**合并**（一条不带描述的记录不会抹掉已见到的描述），
  `list` 在**最后一列**打印 `SHOW`（放最后是为了前面几列的位置不变，按列位读的老脚本照常工作），
  `--json` 原样带出。

**老版本兼容**（都实测过）：新设备 + 老 broker ⇒ 注册载荷原样转发（`with_broker_addr` 只改
`mt_control/*`），新 CLI 照样看得到；老设备 + 新 broker ⇒ 列存空、SHOW 列留空；老 CLI + 新设备 ⇒
只取认识的键，无变化。唯一会丢描述的是**老 broker 的离线记录**（它只会发 `name/online/ts`），
所以 CLI 侧那次合并是兜底。

测试：`tests/smoke_mqtt_show_name.py`（新构建 15/15；旧二进制 10/15，红在 broker 存列、离线记录
保留描述、agent 带描述注册、控制字符被拒）。既有回归：`smoke_mqtt_hash_pass` 45/45、
`smoke_mqtt_account_admin` 42/42、`smoke_mqtt_zone` 14/14、`smoke_mqtt_cli_subscribe` 6/6、
`smoke_mqtt_multi` 28 项 0 失败。

## 选择控件：AI 给出选项时摆成可点的控件（2026-12-14）

需求：AI 在最终回答里提出选项时，Web UI 除了那段文字，还要把**同一批选项**摆成可点的
控件，点一下就等于替用户回了那句话（不用把选项抄一遍）。

**全在前端**（`web/app.js` + `web/app.css`），服务端零改动：

| 落在哪 | 是什么 |
| --- | --- |
| `parseChoiceOptions(text)` | 从一条回答里认出「模型给的选项」；认不出返回 null |
| `choiceControl(options, multi)` | 画那一排按钮（`.msg-choices` > `.choices-row` > `.choice-btn`） |
| `stageChoice(key, texts, multi)` | 把选中的内容写进输入框（**不发送**）；回车/发送才发出这一轮 |
| `clearChoice()` | 选中的内容发出去了（或用户把输入框里那段改了）→ 忘掉这个选择 |
| `renderChat()` | 最终回答下面挂控件（且只在**这条回答还没被回答**时挂） |
| `sendMessage()` / `queueMessage()` | 照旧从输入框取正文 —— 选中内容已经写进输入框了 |

**认法要窄**：认错了比没有更糟（正文里的清单被当成选项，用户一点就是替他做了个决定）。
要同时满足：① 选项是回答**末尾**的一段连续列表（2~8 条、每条一行、≤120 字、顶格，
围栏代码块里的行不算）；② 紧挨着列表的那句在问「选哪个」——以冒号/问号收尾，且带
请选择/挑一个/回复/要哪个/which one 这类口气。问句写在列表**后面**也认
（"1. … 2. … 你选哪个？"）。所以「这次改了三个文件：- a - b - c」这种普通清单**不会**
变成按钮。

**选中只是「取值」，发送是用户的动作**（2026-12-14 追加）：点 radio / 勾 checkbox
**不发请求**——选中的内容写进输入框，用户按回车或点「发送」才发出这一轮。
表单控件只管取值，提交是用户自己的动作：这样点错了还能改，也不用怕手一抖就发出去。

**选中不吃用户写的东西**：写进输入框时把「上一次写进去的那段」摘掉再写新的
（换了一个选项，输入框里不该留着上一个），用户自己写的那部分（`draft`）原样留在后面。
用户如果把输入框里我们写的那段改了（多半是删了），选择就作废、对勾一起去掉
（`clearChoice()` + `choicePaint`）。

**只在还没被回答时挂**：`renderChat()` 里算「这条最终回答后面没有用户消息」——
用户回过之后按钮就没了（不然会让人以为还能再选一次）。回答还在跑（`state.live`）时
也不挂：那不是最终回答。

**测试**：`tests/ui_choices.mjs`（浏览器，43 项）——按钮出现/顺序/文案、**点击不发送**、
选中内容进输入框、草稿不被吃掉、回车/发送才发出这一轮、单选 radio 只有一个选中、
多选 checkbox 可多选、答完按钮消失、普通清单不变成按钮、问句在列表后面则变成按钮。
⚠️ 断言要按「**最后一条 user 消息**」取，而不是「最后一条消息」：工作区的
（2026-12-19：记忆块与压缩摘要现在在 head 之后的**第二条 system 消息**（稳定区），
尾块只剩逐轮会变的那几块。）

**基线对照**：同一套 harness 配 `TEA_TEST_WEB_DIR=<HEAD 的 web/>` 跑旧前端 → 5 项红
（4 项选择控件断言 + harness 因找不到按钮中断），证明这份测试真的在测新东西。
这个环境变量也是 `--web-dir` 的出口：改前端时不必每次重建二进制就能跑浏览器测试。

### 选择控件：单选 radio / 多选 checkbox（2026-12-14 追加）

在上面那个选项控件上补一层语义：**单选长成 radio，多选长成 checkbox**。
用户看形状就知道能不能多选，不用猜。

判定多选靠问句的口气：问句（或选项本身）里出现「可多选/能多选/多选/最多选**两项**…」→
多选；否则是单选。判定范围只看列表上方两行 + 问句 + 选项本身，远处正文里的「多选」不算。
**「最多选一个」「只能选一个」说的还是单选** —— 判定前先把这类说法从上下文里摘掉，
否则「最多选」三个字会把 radio 的场合判成多选；明说「单选 / one choice / only one」时以它为准。

- **单选**（默认）：radio 圆点。点一下 = **选中**（别的自动取消），内容写进输入框，
  按回车/发送才发出这一轮。
- **多选**：方形 checkbox。勾选/取消也只是选中，多项用「、」拼起来写进输入框。
- **没有「确定」按钮**：输入框就是提交口 —— 多一个按钮反而多一处能点错的地方。

形状用 `.choice-mark` 这个真实元素画（不是 `::before`）：radio 是 12px 圆圈 + 选中时
圈里一个实心点，checkbox 是 12px 方块 + 选中时**填亮色、深色勾**（深底深勾看不见）。
按钮带 `role=radio|checkbox` + `aria-checked`，读屏软件也知道选没选中。

改动只在 `web/app.js`（`parseChoiceOptions` 返回 `{options, multi}`、
`choiceControl(options, multi)`、`stageChoice` / `clearChoice`）和 `web/app.css`。
服务端零改动。

测试：`tests/ui_choices.mjs`（浏览器，43 项）——radio/checkbox 形状与 role、
**点击/勾选都不发请求**、选中内容进输入框、换选项时输入框里旧的那段被替换、
草稿保留、单选只有一个选中、多选两项用「、」拼起来、回车和发送按钮都能发出这一轮。

真机截图：`.tea_agent_run/scripts/shot_choices.mjs`（起真实例 + mock 模型 + CDP 截图）——
DOM 测试测不到像素级问题（这一版就是靠它确认 radio 的实心点、checkbox 的深色勾
和输入框里的选中项都看得清）。

## 重建二进制时不再掐断正在跑的那一轮（2026-12-14）

问题：开发机上每重建一次，正在跑的那一轮就被腰斩（`turn finished ok=false`），
用户那一轮的对话凭空没了。日志里的时间线一对就露馅：

```
19:21:19  main: the binary changed on disk - the new build takes over
19:31:19  shutdown: 1 turn(s) did not finish in time; stopping anyway   ← 正好 600 秒后
19:31:19  turn finished ok=false iterations=35
```

机制在 `src/main.cpp`：常驻实例盯着自己的 exe（`watch_own_binary`，每 2 秒轮询）。
重新链接一换掉这个文件，它就起一个新构建接管端口，自己进入 drain，最多等
`TEA_AGENT_DRAIN_SECONDS`（默认 **600 秒**）——那一轮跑了 823 秒还没完，600 秒一到
就被硬切。**每重建一次就腰斩一轮对话**。

改法（`src/main.cpp`，只动 Windows 自替换那条路径，Linux 的 systemd 语义不变）：

- 重建**只置一个标志**（`g_rebuild_pending`），不再当场停自己；
- 交接由主循环做：**没有轮次在跑的时候**才交接（`server.active_turns() == 0`）——
  正在跑的那一轮是用户的对话，不能为了换二进制把它掐断；
- 等太久（`TEA_AGENT_HANDOVER_WAIT_SECONDS`，默认 3600 秒）才退而求其次：
  `begin_drain()` 不再接新活，把手上那一轮做完再交接 —— 仍然不切它；
- 排空预算在交接场景按交接预算算（`g_self_replace`），别在 600 秒处把那一轮切了；
- 新实例等端口的时间也按同一个预算算（`--takeover`）——旧实例要先把手上那轮做完。

顺带修了个小毛病：`spawn_takeover` 把 `argv[0]`（自己的路径）也抄了一遍，
每交接一次命令行就长一截（连着交接十几次，命令行里能塞下十几个一模一样的路径）。
现在从 `argv[1]` 开始抄。

验证：新二进制的交接路径要真的跑一遍才能确认，所以改了 `src/main.cpp` 之后
**这一轮跑在旧二进制的实例里**（旧逻辑还是 600 秒硬切）——改完二进制先看一眼
`agent.log`：应该看到 `the binary changed on disk - the new build takes over
as soon as no turn is running`，而不是 `turn finished ok=false`。

## 角色：新建时能一起填人设（2026-12-14）

需求：新建角色时能**同时**填 id、显示名、说明和 system prompt，不用建完再回 YAML 编辑器
补写人设。

**全在前端**（`web/app.js`），服务端只补了一个 bug 修复：

| 落在哪 | 是什么 |
| --- | --- |
| `newRole()` | 「新建」弹表单：id（文件名）/ 显示名 / 说明 / system prompt，一次填完 |
| `roleYamlScalar(v)` | 单行值写成 YAML 标量：能原样写就原样写，有歧义就加双引号 |
| `roleYamlQuoted(s)` | 双引号标量 + 转义（`\"` `\\` 控制字符走 `\u00XX`） |
| `roleYamlBlock(key, text)` | 多行值写成块标量：`key: \|2`，每行统一加两格 |
| `src/role.cpp` 的 `copy_role_text()` | 复制角色时的新名字也按同一口径写成标量 |

**YAML 的两个坑（都是 yaml-cpp + PyYAML 双探针实测）**：

1. **多行值不能用 `\|`**——块标量的缩进按**首行**自动探测，首行比后行缩进深就整份读不回来
   （400）。用 `\|2` 把缩进钉死，每行再统一加两格 ⇒ **相对缩进原样保留**，两个解析器读回一致。
   服务端 `ystr()` 会 trim 整个值：**首尾空白丢失，中间相对缩进保留**。
2. **单行值里有 `: ` 会被读成映射**（`name: 阶段: 评审` → 坏 YAML → 400）。所以名字含冒号时
   要写成带引号的标量。`yaml-cpp` 的 `YAML::Literal` 发射器会生成读不回来的多行 YAML，不可用；
   普通 `Emitter` 会自动加引号，但以 `---`/`...` 开头的值会变成文档标记 ⇒ 手写标量更可控。

**顺带修掉的既有 bug**：`copy_role_text()` 是纯文本替换 `name:` 行，复制一个名字带 `: ` 的角色
（`name: "阶段: 评审"`）会写出坏 YAML ⇒ 复制直接 400。现在新名字也按标量写（`name: "阶段: 评审（副本）"`），
复制能成。替换时还要**把旧值的多行续行一起摘掉**（块标量的正文行跟着旧名字走），否则新名字下面
会挂着一段旧正文。

**id 冲突在前端就挡下**：撞上已有的角色（含内置的五个阶段）不覆盖——内置的请用「复制」拿一份
自己的；工作区里已有的请换个 id 或直接选中它改。服务端 `PUT` 仍是无条件覆盖（那是「编辑并保存」的
语义），这条规矩只管「新建」这条路。

**测试**：`tests/ui_role.mjs`（浏览器，33 项）——对话框字段、id/显示名/system prompt 写盘、
名字含 `: ` 被写成带引号的标量、system prompt 往返不丢缩进；`tests/smoke_role.py`（服务端，
96 项）——名字带 `: ` 的角色**复制得成**（旧代码这一项 400）。

**基线对照**：同一套 harness 跑旧代码 ⇒ 服务端 3 项红（旧 `role.cpp` 复制 400）、前端 4 项红
（旧 `web/` 没有对话框，harness 找不到输入框就中断）。前端基线用
`TEA_TEST_WEB_DIR=<旧 web/>`（`--web-dir` 的出口）：新二进制 + 旧前端就能跑同一套断言。

## Windows 事件日志：没有安装过程也能写进去（2026-12-21）

需求：Windows 版的日志写进事件查看器的「应用程序」（Application）组。常规做法是
「安装时注册事件源 + 编译消息表」，但本项目的 Windows 部署**没有安装过程**，
也没有提权的机会 —— 源键在 `HKLM\SYSTEM\CurrentControlSet\Services\EventLog\Application\`
下面，写它要管理员。所以先证明「不注册能不能写」。

**实测的结论**（PowerShell + P/Invoke 探针）：

| 测的东西 | 结果 |
| --- | --- |
| `RegisterEventSourceW(NULL, "tea_agent")` 要不要管理员 | **不要** |
| 事件落到哪 | **Application** 组，源名 `tea_agent`（MS-EVEN 3.1.1.3：没注册的源照样进 Application） |
| 等级映射 | type 1/2/4 → Level 2/3/4（错误/警告/信息），对 |
| 没有消息表时的描述列 | **空的**，文字只在 `EventData` 里 |
| HKLM 源键 | 建不了（非管理员） |
| HKCU 每用户源键 | 建得了，但**读取端不认** |
| `EventLogRegisterEx` / `EventReport` | 本机（Win10 19045）**没有**，没有官方的 per-user 注册通道 |

HKCU 那条要做对照实验才能下结论：同一个 `wer.dll`、同一事件 ID、同一组插入串，
**HKLM 已注册的源**渲染出完整消息表文本，**HKCU 的源**只得到一句 `N/A`。
读取端只认 HKLM —— 所以 per-user 注册这条路是死的。

另外：GNU 的 `windmc` 解析不了 MS 格式 `.mc`（`missing end of message text`；它要
`LanguageNames=(English=0x409:MSG00409)` 且消息块结构不同，试了十几种组合都不成）。
消息表这条路本来也断了 —— 但既然不注册就能写，它也不需要。

**最终形态**：经典 API 直写，不碰注册表。

- `src/log_event.h` + `src/log_event_win32.cpp` + `src/log_event_posix.cpp`
  （其它平台空实现），挂在 `tea::Logger::write()` 上。
- 独立阈值 `--event-log-level`（默认 `warn`）：日志文件留全量，事件日志只留问题。
- 事件日志是**全机器共享**、有大小上限的资源（默认 20MB，满了覆盖旧的），所以
  默认不写 INFO，且每进程每分钟最多 120 条；被挡掉的行数写进下一条成功事件里，
  不静默丢。
- 每个线程一个句柄（经典 API 要一个线程一个），线程结束时 `DeregisterEventSource`。
- 事件日志的写调用**放在 logger 的锁外** —— 它是系统调用，握着锁等它会把别的
  线程一起拖住。

**踩过的坑**：

- 用 `EventLogReader`/`Get-WinEvent` 读回来看渲染结果会误导：`Get-WinEvent` 要遍历
  所有日志，非管理员下会因 Security 日志直接失败；`.NET EventLogReader` 的
  `FormatDescription()` 对没消息表的源返回**空**。要看清到底渲染成什么，用
  `wevtutil qe Application /q:... /f:text`，并且**先把控制台代码页改成 65001**
  （`chcp 65001`），否则中文兜底句会被打成 `????`。
- `cmd` 里 `for %v in (a b)` 那套语法在 `.bat` 之外不成立，写成 bat 文件跑。
- Python 多行脚本别用 `python -c "..."` 经 cmd 传（`;` `(` `)` 会被 cmd 拆开），
  写成 `.py` 文件再跑。
- PowerShell 里 `$home` 是**只读**变量（`$HOME`），拿它当临时目录名会报错。

**验证**：`tests/smoke_event_log.py`（Windows 专属）4/4；`tests/e2e.ps1` 159/159。

## 记忆层给页面上限：日记页 64 KB，读一次只给 8000 字节（2026-12-21）

日记层（L2）的页面**正文不进 prompt**（注入的只是最近几天的日期指针），但
`toolkit_memory_read` 读它时整页进上下文。一页没有上限地长，就是一页把窗口
吃掉的量。

| 常量 | 值 | 落点 |
| --- | --- | --- |
| `kJournalPageMaxBytes` | 64 KB | `src/workspace.h` |
| `kKnowledgePageMaxBytes` | 512 KB | `src/workspace.h`（主题页天生小，这个上限只抓跑飞的写） |
| `kJournalReadMaxBytes` | 8000 | 一次读给的量，剩下的用 `nextOffset` 翻页 |
| `kJournalRetentionDays` | 180 | 超过这个岁数的页**归档**（移到 `journal_archive/`，不删） |
| `kJournalKeepRecentPages` | 30 | 最新 30 页无论多老都留着 |

**为什么写闸要下到文件工具里**：页是 agent 用 `toolkit_file` 写的，不是 API 写的。
只在 API 上设上限，等于 agent 绕过它——所以 `tool_write` 也查
`Workspace::page_write_ceiling()`，超了报「too big … 64 KB is the ceiling」。

**几个决定**：

- **截断要说出来**：读被切断时给 `truncated: true`（API 的 `journal/{date}` 和
  `toolkit_memory_read` 都带）。静默截断看起来像整页，模型会以为那就是全部。
- **归档不是删除**：超过 180 天的页移到 `.tea_agent_run/journal_archive/`，还在磁盘上、
  `memory_find` 还搜得到（家务活不是失忆），只是不再占工作集的指针位。
- **最新 30 页无条件留着**：安静的���作区不能一次扫描就把记忆扫没。
- **按 run_dir 归档**（`gc_journal_pages_at`）：每日扫描不该为了归档去打开每个工作区。
- **修了一个真 bug**：`memory_read_layer` 的 journal/knowledge 分支**忽略了 `offset`**，
  翻页时又从头读了一遍；现在优先用 `offset`。

**验证**：`tests/smoke_memory_journal_limits.py`（18 项）、`tests/smoke_memory_journal_nightly.py`
（55 项）、`tests/smoke_memory_layers.py`（30 项）、`tests/e2e.ps1`（159 项）。

## 桌面角色在 Linux Wayland 上：截图程序退出 ≠ 文件写完（2026-12-27）

用户的要求是「为 `tea_a2 tunnel --role desktop` 支持 wayland 抓屏 + h264 压缩」。
先查现状，结论跟直觉相反：**h264 那条链路本来就已经通了**。

- H.264 编码是 **x264**（`3rd/x264/`，跨平台，`src/tunnel_video.cpp` 里
  `H264Encoder` 对 Windows 和 Linux 是同一份代码）；Windows 的 Media Foundation
  只用在**解码**那一侧，而解码根本不在 C++ 里做——**浏览器自己解**（WebCodecs，
  `web/tunnel_desktop.js`）。所以「Linux 上没有 h264」是错觉，端到端测试
  `tests/smoke_tunnel_desktop.py` 42/42 通过（本机 KDE Plasma 6 Wayland 实跑）。
- Wayland 抓屏走的是**合成器自己的截图程序**（`spectacle` / `grim` /
  `gnome-screenshot` / `maim` / `scrot`），这条路本来就有。

真正的缺口是**抓屏这一环会整个把角色弄死**。本机实跑 `--role desktop` 报：

```
sidecar: cannot start the desktop: that is not a PNG
```

**根因**（用实验钉死的，不是猜的）：合成器的截图程序有时把请求**转交给一个
已经在运行的实例**——KDE 的 Spectacle 走 D-Bus：命令行那个进程把请求递过去就
退出了，文件由**那个已经在跑的实例**过一会儿写出来。于是**子进程退出时文件
还没写完**（空文件，或只有头没有尾）。老代码 `take_picture()` 只看退出码，
然后 `png_read_file()` 读一次就下结论 → 拿到半截 PNG → 整个 desktop 角色
**拒绝启动**。这不是偶发：用户自己开着 Spectacle、或上一轮隧道留了个实例在，
就必然踩到。

**修法**（`src/tunnel_png.{h,cpp}` + `src/tunnel_desktop_linux.cpp`）：

1. **按 PNG 的头尾判断文件完整**（新 `png_file_state()`）：头 8 字节是签名、
   尾 12 字节是 `IEND` 块 → `kComplete`；只有头 → `kPartial`；不是 PNG →
   `kGarbage`。**不整幅解码**，只看头尾。
2. `take_picture()` 等那个文件变成 `kComplete`（成功 4 秒 / 程序自己失败 1.5 秒）。
   `kGarbage` 立刻放弃（等也不会变好）。
3. **一个工具不行就换下一个**：以前只挑第一个装了的截图程序，它不行整个角色就死；
   现在启动时挨个试，抓帧时也试（先试上次好用的那个），并记住哪个能用。

**踩过的坑**：

- 复现这个 bug **不能靠"跑一次看看"**：它是竞态，得**构造**——假截图工具先写个
  空文件、隔 2 秒再补上（`tests/smoke_desktop_capture.py` 这么干）。改动前这个
  测试 0/3（报的正是 `that is not a PNG`），改动后 3/3。
- 测这个**不需要真的显示器**：PATH 里只留假的截图程序（把装着真程序的目录整个
  从 PATH 去掉，`sh`/`cp`/`sleep` 链接进假目录——它们和真程序常常在同一个目录
  里）。但**要能开 `/dev/uinput`**（虚拟鼠标键盘），否则跳过。
- 别把「退出码 0」当成「文件写好了」——这是这次的全部教训。**别的进程写的文件
  更要等**：谁退出都不代表谁写完了。

**顺带查过、结论是不走的路**（省得下次再查）：

- **wlr-screencopy**：KWin 不实现（全局里没有 `zwlr_screencopy_manager_v1`），
  只对 wlroots 有用。
- **xdg-desktop-portal 的 ScreenCast**：KDE 的 portal 后端装着
  （`/usr/lib/x86_64-linux-gnu/libexec/xdg-desktop-portal-kde`），但要 libpipewire
  的**开发头**（本机没装，`sudo` 要密码）+ 首次要用户点同意 + 得自己实现
  PipeWire 客户端——做不了。
- **KWin 自己的 D-Bus 截图接口** `org.kde.KWin.ScreenShot2.CaptureScreen`：
  Plasma 6.7 起**要授权**，直接调被拒（`The process is not authorized to take a
  screenshot`）。
- **常驻一个 `spectacle -s` 再用 D-Bus 叫它**：能省掉每帧 fork 的 Qt 启动
  （实测每次截图 ~0.7s / 230% CPU，其中 ~0.35s 是 Qt 启动），但本机**没有
  libdbus 开发头**（只有 `gdbus`/`dbus-send` 命令行），而且 `FullScreen` 写的是
  它自己 `-o` 指定的路径、信号 `ScreenshotTaken` 给的是**空文件名**，还得自己猜
  文件写完没有——为省 0.35s 引入一堆脆皮，不划算。
- 顺带记一笔：**H.264 的解码在浏览器里**（WebCodecs），C++ 侧只有编码器是
  x264；`jpeg_encode`/`jpeg_decode` 是 Windows 独有的（GDI+），Linux 上是空实现
  ——别以为「Linux 上 jpeg 不通」是 h264 不通的原因。

**验证**：`tests/smoke_desktop_capture.py`（新增，3/3；改动前 0/3）、
`tests/smoke_tunnel_desktop.py`（42/42）、本机 KDE Plasma 6 Wayland 实跑
（常驻 Spectacle 实例在场也能正常起来）。

## 桌面的输入法和中文：输入法要能问能关，中文要走剪贴板（2026-12-27）

远端打键盘有两个老毛病，桌面这边一直没人管：

1. **对面的输入法开着** → 打的字母被翻译（"hello" 出来是中文），候选框还弹在
   对面的屏幕上（看画面的人得用键盘挑）。远端**不知道**这件事，只能猜。
2. **键盘上没有的键** → 中文、emoji 根本打不进去（键盘事件一次只有一个键）。

**做法**（`src/tunnel_ime_linux.{h,cpp}`，Linux；Windows 那侧不需要）：

- **问输入法**：用桌面上现成的程序，不自己实现协议。`fcitx5-remote` /
  `fcitx-remote` 回一个数字（0 = 没跑、1 = 关着、2 = 开着），`-o` 开 `-c` 关；
  `ibus` 看 `ibus engine`（引擎是 `xkb:us::eng` 就不翻译）。
  **回答缓存两秒**——每按一个键都去 fork 一个程序是不能接受的。
- **整串字**：键盘上有的字符**直接敲**（快、什么都不依赖）；敲不进去的才走
  剪贴板（Klipper 的 D-Bus 接口 → `wl-copy` → `xclip` → `xsel`）。
  粘完**把原来的剪贴板放回去**：等 1.2 秒，而且**只在剪贴板里还是我们放的
  那个字时**才放回去（免得把人家刚复制的东西冲掉）。
- **协议**：设备端多认 `{"t":"text"}`（整串字）和 `{"t":"ime","active":bool}`
  （开关输入法）；`info` 里多一个 `ime`（`kind`/`active`/`supported`）；
  控制端的 `/api/control/info` 转发它；页面多了输入框和输入法开关按钮。

**踩过的坑**：

- **gdbus 把参数当 GVariant 读**：原样丢进去的 `C:\temp` 会变成 `C:temp`
  （反斜杠被当成转义吃掉了）。所以文字先被引成 GVariant 的**字符串字面量**
  再送（`"C:\\temp"`）。这条只有真去写剪贴板才会发现——**读回来的时候
  看着好好的，写进去的已经坏了**。
- **Windows 那边不要照抄**：Windows 的输入法是**按窗口**切的（Win+Space），
  没有程序能说现在是哪个；而字符是用 `KEYEVENTF_UNICODE` **原样**送进去的，
  对面的输入法不翻译它——中文就是中文。所以 `Desktop::ime()` 在 Windows 上
  答「不知道、也切不了」是对的，不是偷懒。
- **别把「探到了输入法」当成「能关」**：`ibus` 没有开关，只有引擎——用
  `xkb:us::eng` 换回去。`supported` 这个字段说的是这个。

**回归**：`tests/smoke_desktop_ime.py`（新增，20/20）——用**假程序**替掉
`fcitx5-remote` 和 `gdbus`（PATH 里只留假的），现场编译一个小程序链上
`src/tunnel_ime_linux.cpp` 跑真实行为：认得出 fcitx5、开/关真的调了 `-o`/`-c`、
中文和空格原样过去、反斜杠被转义了、读回来还是原来那句。**不需要真的屏幕**。

## 这台机器上装 mingw-w64（没有 root）：windres 会退回宿主机的 gcc（2026-12-27）

用户要求「别把 Windows 版本搞崩了，本机应该装 mingw toolkit 编译测试」。
本机 `sudo` 要密码，所以走**用户目录**：下载 deb → `dpkg-deb -x` 解到
`~/.local/mingw64` → PATH 指过去。

**真正的坑**：`mingw-w64` 的 Debian 包把编译器装成 `x86_64-w64-mingw32-gcc-posix`
（带线程模型后缀），**没有** `x86_64-w64-mingw32-gcc` 这个名字（那是
`update-alternatives` 建的软链）。而 **windres 找预处理器是按自己所在目录
找同名文件**的：找不到 `x86_64-w64-mingw32-gcc`，它就**退回宿主机的 `gcc`**——
Linux 的 gcc 当然没有 `winver.h`，于是报了个完全误导人的错：

```
tools/appstub/resources/appstub.rc:3:10: fatal error: winver.h: 没有那个文件或目录
```

看起来像「缺头文件」，其实是**用错了编译器**。解法就是自己把那条软链补上：

```
ln -sf x86_64-w64-mingw32-gcc-posix  x86_64-w64-mingw32-gcc
ln -sf x86_64-w64-mingw32-g++-posix  x86_64-w64-mingw32-g++
ln -sf x86_64-w64-mingw32-cpp-posix  x86_64-w64-mingw32-cpp
```

**教训**：交叉编译报「找不到头文件」时，先确认**用的是不是交叉编译器**
（`windres -v` 会打出它实际调的那一条命令），别急着装头文件。

**验证**：`cmake --preset win64-mingw-cross` + `cmake --build build-win64` 全绿，
产出 `tea_agent.exe` / `a2_broker.exe` / `appstub.exe`（PE32+，x86-64）；
Linux 侧同一次改动也照常编译。
