# tea_a2 tunnel 配置手册

> **说明**：隧道侧载已编进 `tea_a2`，用 `tea_a2 tunnel --role ...` 启动（`tea_a2 --role ...` 也可）。
> 不再有独立的侧载可执行文件。

> 两件套（tea_a2 + a2_broker）怎么配合、三分钟怎么跑通：见 [内网穿透运维手册](ops_manual.md)。

> 侧载（sidecar）是 `tea_a2 tunnel` 启动的隧道角色，给那台 a2 开一条通向外网的隧道。
> 它已经编进 `tea_a2`：a2 正常服务时不会运行隧道模式。
>
> 这一页给运维/实施照着做：装、起、四种角色分别怎么用、参数、常见问题。

---

## 一、它是什么

一个二进制文件。**一个文件就是全部**，没有依赖。

它有四个角色：

| 角色 | 装在哪 | 干什么 |
| --- | --- | --- |
| `--role agent` | **客户那台设备上**（a2 旁边） | 等着外面的人来连 |
| `--role client` | **运维/外面那台机器上** | 连进去，本地多一个端口 |
| `--role desktop` | **客户那台设备上** | 除了等连接，还把自己的屏幕推出去 |
| `--role control` | **运维/外面那台机器上** | 除了代理，还把画面解出来给浏览器 |

两边通过 **broker**（公网上的那台，见《a2_broker 配置手册》）会合。

**隧道上有两条数据通道**（靠标签分开，见第五章）：

- `a2` —— **a2 自己的字节**（SSE 那条流）。一直是它。
- `screen` —— **画面**（只在远程桌面这一对角色里才有）。

---

## 二、装

把对应平台的二进制放到机器上：

```
linux_x86_64/tea_a2     linux_aarch64/tea_a2     win_x86_64/tea_a2.exe
```

```bash
sudo install -m 755 tea_a2 /usr/local/bin/tea_a2
```

设备上（a2 旁边）：

```bash
tea_a2 tunnel --role agent
```

外面那台机器：

```bash
tea_a2 tunnel --role client --session <码>
```

---

## 三、agent 侧（设备上）

```bash
tea_a2 tunnel --role agent
```

起来之后它会打印：

```
sidecar: ready. Waiting in room "s43910a0a" for the other side.
  broker        : 103.232.92.54:8382
  room token    : 43910a0ab1600dc462b072114fe90132
  target        : 127.0.0.1:8383
  give this to whoever connects from the outside:
      tea_a2 tunnel --role client --session 43910a0ab1600dc462b072114fe90132
```

**把那行 `tea_a2 tunnel --role client --session ...` 发给外面那个人**，他直接粘上跑就行。

> ⚠️ **这串 session 码就是房间的钥匙**：谁拿着它谁能进。
> **别发到群里、别贴到工单上。**
> 侧载**每次启动都会换一个新码**（旧码会被 broker 拒绝）。

它默认连本机的 a2（`127.0.0.1:8383`）。a2 在别的端口就写上：

```bash
tea_a2 tunnel --role agent --target 127.0.0.1:8383
```

### 要一个终端（不是 a2 的网页）

设备上**没有 a2 也行**：侧载自己能开一个真的 shell（Linux 上是 pty，
Windows 上是 ConPTY），隧道把它带到外面。

```bash
tea_a2 tunnel --role agent --target terminal
```

外面那个人照旧跑 client 侧，然后**浏览器打开 http://127.0.0.1:9931/** ——
打开的就是设备上那个终端（不是 a2 的界面）。

client 侧会自己说一声：

```
sidecar: the other end is a terminal
  The far end is a terminal: open http://127.0.0.1:9931/ in the browser.
```

终端里能干什么：敲命令、往回翻、鼠标选字复制、上传下载文件。

> ⚠️ **这个 shell 是那台机器上侧载的权限**（设备上通常是 root）。
> **拿到 session 码的人，就能在那台机器上敲命令。**
> 房间令牌是唯一的门，所以 session 码还是别乱发。

### 等多久

默认等 **5 分钟**，没人连就自己退出（省得在设备上留个空进程）。
想一直等着：

```bash
tea_a2 tunnel --role agent --wait-timeout 0
```

---

## 四、client 侧（外面那台机器）

```bash
tea_a2 tunnel --role client --session <码>
```

起来之后：

```
sidecar: listening on 127.0.0.1:9931
sidecar: the data channel is open (client)
```

**本机多了一个 9931 端口**，它后面就是设备上那台 a2。

用浏览器打开 **http://127.0.0.1:9931/** 就是那台设备上 a2 的界面。
（对面跑的是 `--target terminal` 的话，打开的就是**那个终端**。）

用命令行问它：

```bash
curl -s http://127.0.0.1:9931/api/health | head -c 200
```

> 隧道**刚建好但还没通**的时候，这个端口会**直接拒绝连接**（不是干等着），
> 免得调用方等到自己的超时。

### 想让别的机器也能用这个端口

```bash
tea_a2 tunnel --role client --session <码> --host 0.0.0.0 --port 9931
```

同网段任何机器都能打开 `http://<这台机器>:9931/`。

> ⚠️ **开 0.0.0.0 前想清楚**：代理转过去的是那台设备的**完整 API**，
> 而它的对话接口（`/api/chat`）本来就不需要令牌 → **能连到这个端口的人就能驱动那台的
> agent**（agent 有跑命令的工具）。只在可信网段这么做。

---

## 五、远程桌面：看对面的屏幕，动对面的鼠标

侧载还能当**远程桌面**用：设备那一边抓自己的屏幕，外面那一边看画面、动鼠标。

| 角色 | 装在哪 | 干什么 |
| --- | --- | --- |
| `--role desktop` | **客户那台设备上** | 抓自己的屏幕，编码，给外面的人看；接收鼠标和键盘 |
| `--role control` | **运维/外面那台机器上** | 把画面解码出来给浏览器；把鼠标键盘送回去 |

设备上（跟 `--role agent` 一样，它就是 agent 那边多了一台屏幕）：

```bash
tea_a2 tunnel --role desktop
```

外面那台机器：

```bash
tea_a2 tunnel --role control --session <码>
```

然后浏览器打开 **http://127.0.0.1:9932/**（端口可以用 `--viewer-port` 改）。

画面：每秒 2 张（`--fps`，可以是小数，比如 `2.0` / `2.5`），**H.264**
（`--bitrate`，默认 **200k** ✓），尺寸默认是**主显示器**的真实像素
（`--resize 1280x720` 把它拉成正好那么大 —— 比例不一样也拉，**会变形** ✓；
`--width 1280` 只限宽度，高度跟着走 ✓）。
鼠标和键盘原路回去：鼠标是**对面主显示器上的坐标**，键盘是按键和字符。
**中文与特殊字符**：看图页面底部有个输入框，在自己的输入法里打好字回车，
整串送到对面（对面 Windows 上是**原样注入**，不会被对面的输入法翻译）；
对面开着输入法时状态行会写出来，也能点按钮开关它。

> **Windows 上要控制「以管理员身份运行」的窗口（任务管理器 / UAC），桌面端
> 本身得是管理员**：Windows 的 UIPI 不让普通权限的进程往更高权限的窗口送键鼠。
> 侧载**不会自己提权**（不弹 UAC）：需要的话请自己用管理员身份启动
> （右键终端「以管理员运行」）。没提权时看图页面会说明原因，普通窗口照常能控。

**两条通道，各走各的**：

隧道上现在有**两条**数据通道，靠 DCEP 的 OPEN 消息里的**标签**分开：

| 通道 | 标签 | 走什么 |
| --- | --- | --- |
| a2 | `a2` | **a2 自己的字节**（SSE 那条流）—— 隧道一直在走的那条 |
| 画面 | `screen` | **H.264 码流**（设备推给外面）+ 鼠标键盘（外面推给设备） |

画面**不再**塞进 HTTP 里绕一圈：设备那边一编好就往 `screen` 通道上推，外面那边收到
就存着给浏览器。这样**慢的画面不会拖住聊天** ✓，两条流互不干扰 ✓。

外面那台的两个端口分工不同：

- **9931 = 隧道本身**（控制端 a2 就是 curl 这个口）—— 现在它代理的是**远端那个 a2 的
  SSE/API** ✓（设备那台的 a2 自己的字节）。
- **9932 = 给人看画面的**（`--viewer-port` 可以改）—— 浏览器在这里看。

**要注意的**：

- **Windows**：抓屏用 GDI，键鼠用 `SendInput`。
- **Linux**：抓屏用**合成器自带的工具**（`spectacle` / `grim` / `gnome-screenshot` /
  `maim`，装了就用第一个）✓，键鼠走 **`/dev/uinput`** 的虚拟设备 ✓（需要
  `/dev/uinput` 的写权限 —— 通常是把用户加进 `input` 组，或者给 udev 规则）。
  Wayland 和 X11 都能用 ✓。合成器工具找不到时会说「没有桌面」✓。
  支持的截图工具（装了哪个用哪个）：

  | 工具 | 用在哪 |
  | --- | --- |
  | `spectacle` | KDE（X11 和 Wayland 都行） |
  | `gnome-screenshot` | GNOME（X11 和 Wayland 都行） |
  | `grim` | wlroots（只有 Wayland） |
  | `maim` / `scrot` | X11 |

  **纯 X11 的机器上装 `scrot` 或 `maim` 就行** ✓（`apt install scrot`）。
- **多块屏幕只显示「主屏幕」** ✓：哪块是主屏幕由系统说了算（KDE 按
  priority，X11 按 `primary` 标记），那一块被从整张截图里裁出来，
  **鼠标的坐标也只相对那一块** ✓。
  - KDE：`kscreen-doctor -o --json`（它给的尺寸是物理像素，位置是逻辑的，
    要乘缩放比）。
  - X11：`xrandr --current`（X11 没有物理/逻辑之分，两边一致）。
  - 别的桌面（wayland 上没有 KDE 也没有 X11）：看不出来就显示整张，
    也就是整块虚拟桌面 —— 这时鼠标坐标也是相对整块桌面的。
  - 排查时设 `A2_DESKTOP_DEBUG=1`，日志里会写出「主屏幕是哪个、多大」。
- **HiDPI（缩放不是 100%）是可以的** ✓：整条链用的都是**物理像素** ——
  合成器截图给的就是物理像素（spectacle / grim / gnome-screenshot / maim
  都是），uinput 的绝对坐标范围也按物理像素声明。
  实测（Plasma Wayland，物理 1920x1080，缩放 1.1，逻辑 1746x982）：
  发 (100,700) 指针落在物理 (99,699)，发 (1919,1079) 落在右下角，
  **一比一，不偏** ✓。
  原理：合成器把设备的绝对坐标**按比例**映射到屏幕的逻辑尺寸，
  声明的范围就是物理尺寸，比例正好抵消，落点还是物理像素。
  **前提是「截图的坐标系」和「uinput 的坐标系」一致** —— 当前实现用同一个
  来源（先抓一张探测屏幕多大），所以自洽 ✓。
  **多块屏幕且缩放不一样时不保证** ✓（现在只按一张截图推屏幕大小）。
- 画面走的就是隧道（数据通道，还是字节透明的），所以它占的是隧道那条河的带宽。
  默认压得很低：**200 kbps** ✓ —— 实测（2560x1600，一秒两张）稳态 **201 kbps**
  ✓，非关键帧一张 10 KB 出头 ✓、关键帧 70 KB 出头 ✓（同一张屏幕编成 JPEG 要
  200 KB 出头 ✓）。代价是画面**软**：文字看不清 ✓。**鼠标和键盘走 `screen` 通道，
  不跟 a2 那条混 ✓**。
- **这个码率是真的**：编码器走的是 x264 的**平均码率**模式（ABR），所以配了多少
  就是多少（以前没切模式，`--bitrate` 形同虚设，实际骑在 VBV 的上限上 = 配额的
  1.5 倍）。关键帧允许比平均值大（省下的预算攒起来给它），所以偶尔有一张大的
  是正常的。
- 想清楚一点：`--resize 1280x720`（像素少四倍，同样的码率下清楚得多 ✓，整个桌面
  照样看得全 ✓），或者 `--bitrate 2000`。
- **只抓主显示器**：别的显示器不管 ✓，鼠标的坐标也是相对主显示器的 ✓。
- **只走 libx264**（x264 ✓）：设备那边只编 H.264，不编 JPEG ✓。浏览器用
  **WebCodecs** 解 ✓（Chrome / Edge / Firefox 都行 ✓）；浏览器不会解的话它会直说 ✓。
- `--keyint <秒>`：关键帧的间隔（默认 **30 秒** ✓）。中间的是 P 帧 ✓，小得多 ✓
  （安静的屏幕一张只有几 KB ✓），但它们**要靠前面的帧** ✓ —— 所以画面是**成流**
  的 ✓：一张都不能少 ✓，少一张解码器就得等下一个关键帧 ✓。
- **屏幕不动就不发**：设备那边把画面切块算哈希 ✓，**没变的那一块不重算**，
  整张没变就**既不编码也不发** ✓ —— 安静的机器一点带宽都不占 ✓
  （编码器也不白转 ✓）。变了才发那一张 ✓。
- **变化的矩形跟着画面走** ✓：设备算出来「哪一块变了」一起给出去 ✓，
  浏览器**只重画那一块** ✓ —— 其余的地方保持原样 ✓。
- **要关键帧随时能要** ✓：刚进来的人没有画面可解 ✓，浏览器就**要一张关键帧**
  （`/api/control/keyframe` ✓），设备那边下一张就是关键帧 ✓。
  所以关键帧间隔可以拉长（省带宽 ✓）而不怕看的人干等 ✓。

**例子**：

```bash
tea_a2 tunnel --role desktop --bitrate 100k --fps 2.0 --resize 1280x720
```

这样下来 1280x720 的画面一张 2~3 KB ✓，一秒两张 5 KB 出头 ✓（40 kbps ✓ —— 比
默认的 200 kbps 省得多，够用就够）。
- 外面那台的机器上，浏览器和看图页面都在本机（127.0.0.1），画面**只有解码出来之后**
  才交给浏览器 —— 隧道上跑的是压缩过的图。

## 六、broker 在哪儿

默认是公网上那台 broker（`103.232.92.54:8382`）。

**地址变了不用改命令** —— 改一个文件就行，两边都改：

```
~/.tea_agent/tunnel/broker.txt
```

```
address=新地址:8382
pin=3f9a1c...
```

`pin` 是 broker 的证书指纹（broker 启动时打印）。

**地址也可以用环境变量**（命令行不方便的时候：单元文件、脚本）：

```bash
export TEA_TUNNEL_BROKER=bjzk.zonekey.com.cn:58382
```

优先级：**内置默认 → 配置文件 → 环境变量 → 命令行 `--broker`**。只给主机名不给
端口 = 标准端口 58382。

**文件里的 pin 只属于文件里那台 broker** ✓ —— 换了地址它就不用了（否则每次连接
都白报一句「证书不是钉住的那个」，比的是另一台 broker 的证书）。要给新 broker
钉指纹：`--tls-pin <sha256>` 或 `TEA_TUNNEL_BROKER_PIN`。

> ⚠️ **指纹只是「看着」，不是「拦着」。**
> broker 的证书是**自签的**（它自己造的，没有 CA 签），所以：
>
> - **证书不验**（没有链可走，证书库里也永远找不到它）→ 这条路上没有证书库；
>   命令行里**没有** `--ca-bundle` 这个开关了；
> - 配了指纹，broker 递上别的证书时，**侧载会说一声，但继续用**：
>
>   ```
>   sidecar: the broker's certificate is not the one that was pinned (3f9a1c...)
>   sidecar:   continuing anyway - the room token is what gates the room
>   ```
>
>   **不断隧道**：指纹这东西，离「过期」只有一次编辑的距离（broker 重装、
>   证书换了），断了隧道比没验证书更糟。
>
> **真正把门守住的是房间令牌**：令牌不对，broker 直接不理 join。

也可以命令行覆盖：

```bash
tea_a2 tunnel --role client --session <码> --broker 新地址:8382 --tls-pin 3f9a1c...
```

**Windows 上的路径**是 `%USERPROFILE%\.tea_agent\tunnel\broker.txt`
（比如 `C:\Users\<用户名>\.tea_agent\tunnel\broker.txt`）——
文件夹还没有就自己建一个。

---

## 七、参数

| 参数 | 默认 | 说明 |
| --- | --- | --- |
| `--role agent\|client` | client | 自己是哪一边 |
| `--session <码>` | 无 | 一次隧道的码（房间名和令牌都从它推出来） |
| `--room <名>` | 无 | 房间名（一般不用管，用 --session 就够） |
| `--token <密>` | 无 | 房间令牌（同上） |
| `--broker <host:port>` | 见配置文件 | broker 的地址 |
| `--broker_addr <host:port>` | 同 `--broker` | broker 的地址（`--broker` 的新写法，两者等价）。可以写域名：静态版会把 NSS 钉在 glibc 内置的 `files dns` 上，域名才解析得动 |
| `--listen <host:port>` | 127.0.0.1:9931 | client 侧本地代理听在哪 |
| `--host <addr>` | 无 | 同上，分开写（跟 a2 的 --host 一个意思） |
| `--port <n>` | 9931 | 同上，分开写 |
| `--target <host:port>` | 127.0.0.1:8383 | agent 侧要连的 a2 |
| `--target terminal` | — | agent 侧改成开一个真的 shell（pty / ConPTY），隧道把它带出去 |
| `--stun <host:port>` | 跟 broker 走 | STUN 服务器 |
| `--turn <host:port>` | 跟 broker 走 | TURN 服务器 |
| `--turn-user <名>` | 内置 | TURN 账号 |
| `--turn-pass <密>` | 内置 | TURN 口令 |
| `--turn-db <file>` | a2_broker.db（当前目录） | 账号簿（跟 broker 同一个 sqlite 文件） |
| `--ice-relay-only` | 关 | 只走中继（测 TURN 账号时用） |
| `--tls` / `--no-tls` | 开 | 信令要不要 TLS |
| `--tls-pin <sha256>` | 无 | broker 证书的指纹，**只看不拦**：对不上会说一声，但不断隧道 |
| `--wait-timeout <秒>` | 300 | agent 侧等多久没人连就退出（0 = 一直等） |
| `--idle-timeout <秒>` | 1800 | 隧道连续多久**没有数据**就自己结束（0 = 永不）。窗口是滑动的：每过一字节重新计时；心跳（信令 ping）不算数据 |
| `--verbose` | 关 | 打印 ICE 的详细日志 |
| `--version` | — | 打印版本号（`tea_a2 tunnel 1.5.2`），**和 a2 报的是同一个**（版本号只有一处真相：`src/version.cpp`） |

---

## 八、TURN 账号从哪来

侧载用哪套 TURN 账号，**按这个顺序**：

1. 命令行给了 `--turn-user` / `--turn-pass` → **用它**；
2. 否则，账号簿（`--turn-db`，默认 `a2_broker.db`，当前目录）里有账号 →
   **用第一个**，并且会打印一行告诉你用的是哪个；
3. 都没有 → 用**内置**的那套。

账号簿是 broker 的那个 sqlite 文件（见《a2_broker 配置手册》）——
`a2_broker.db`，里面有一张表 `turn_accounts(user, pass)`，
一行一个账号，**明文存**，方便手改。

broker 那边改完账号簿，**把同一个文件拷到这台机器上**（或者放在同一个目录里），
侧载就会用里面的账号：

```bash
# 侧载跟 broker 用同一个账号簿
tea_a2 tunnel --role client --session <码> --turn-db /etc/a2/a2_broker.db
```

日志里会有这样一行（说明用的是哪个账号）：

```
sidecar: using the TURN account "alice" from /etc/a2/a2_broker.db
```

---

## 九、怎么确认通了

**客户端那边**：

```
sidecar: the data channel is open (client)
sidecar:   path: local ... - direct (no relay)      ← 打洞成功了
sidecar:   path: local ... - through the broker      ← 走中继（正常，主路径）
```

两种都算通。

**真的通了**再问一下：

```bash
curl -s http://127.0.0.1:9931/api/health
```

返回那台 a2 的健康信息就对了。

---

## 十、常见问题

| 现象 | 大概率原因 | 怎么办 |
| --- | --- | --- |
| `broker says: bad token` | 码是旧的 | 让设备侧**重新起**侧载，拿新的码 |
| `not the one that was pinned` | broker 换了证书 | **只是提醒**，隧道照用；想安静就把 `broker.txt` 里的 `pin=` 删掉 |
| `X509 - Certificate verification failed` | 老版本的侧载（1.2.9 及以前） | 升级到 1.2.10 以后：证书不再验，这种错不会再有 |
| `cannot reach the broker` | 地址错 / broker 没起 | 查 `broker.txt` 里的 address |
| 隧道通了但网页打不开 | `--target` 指错了 | 查 agent 侧的 `--target` |
| 打开 9931 是终端不是 a2 | agent 侧用了 `--target terminal` | 想看 a2 就把它改回 `--target 127.0.0.1:8383` |
| 端口起来了但连不上 | 隧道还没建好 | 等 `the data channel is open` |
| 设备上侧载自己退出了 | 5 分钟没人连 | 正常；要一直等着加 `--wait-timeout 0` |
| 隧道用着用着断了，两边都退了 | 30 分钟没有数据（`--idle-timeout`） | 正常：没人用的隧道自己散掉，把 broker 的房间和中继端口放掉；要一直留着加 `--idle-timeout 0` |
| 中间断了 | broker 重启 / 网络抖 | **两边都会自己重连**，不用管 |
| `there is no desktop on this platform` | Linux 上没装截图工具 | 装 `spectacle`（KDE）/ `grim`（wlroots）/ `gnome-screenshot` / `maim` 里任意一个 |
| 画面能看但鼠标不动 | Linux 上没有 `/dev/uinput` 的写权限 | 把用户加进 `input` 组，或给 udev 规则 |
| Linux 上截图程序直接崩 | 环境里没有 `WAYLAND_DISPLAY` | 侧载会自己从 `XDG_RUNTIME_DIR` 里找 `wayland-N` 补上；手动跑截图工具时也要自己设 |
