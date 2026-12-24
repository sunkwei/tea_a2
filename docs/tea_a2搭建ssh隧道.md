# 用 tea_a2 隧道搭一条 SSH 连接内网设备

> 这一页是**照着做**的：运维机在外网，设备在内网（没有公网 IP、也没有 22 端口映射），
> 要在设备上登录、传文件、跑命令，就靠 `tea_a2 tunnel` 拉一条隧道出来。
>
> 全文用 `bjzk.zonekey.com.cn:58382` 这个 broker、operator 账号 `zonekey` / `ddkk1212`
> 演示，**口令是明文的**——这套东西的定位就是内部运维，别外传。

四步：

```
① 看设备在不在          ② 唤醒它，拿 session 码
   mqtt_cli list            mqtt_cli wake --target ssh --ssh-user root
        ↓                        ↓
   ┌──────────────────────────────────────────┐
   │  运维机 ──tea_a2 tunnel --role client──▶ broker ──▶ 设备 │
   │     127.0.0.1:9931        (公网会合点)   tea_a2 tunnel --role agent │
   └──────────────────────────────────────────┘
        ↓
③ 运维机起 client      ④ ssh 连进去
   tea_a2 tunnel --role client   ssh -p 9931 root@127.0.0.1
```

---

## 一、准备：运维机上要有的东西

| 要什么 | 从哪来 | 放哪 |
| --- | --- | --- |
| `mqtt_cli.py` | 发布包里的 `sched/mqtt_cli.py`（纯标准库，只用 Python 3 就行） | 任意目录 |
| `tea_a2` | 发布包里的 `win_x86_64/tea_a2.exe`（Windows）或 `linux_x86_64/tea_a2`（Linux） | 任意目录 |

```bat
:: Windows
copy PKG\sched\mqtt_cli.py .
copy PKG\win_x86_64\tea_a2.exe .
```

```bash
# Linux
install -m 755 PKG/sched/mqtt_cli.py ~/bin/mqtt_cli.py
install -m 755 PKG/linux_x86_64/tea_a2 ~/bin/tea_a2
```

设备那头不用装别的——**设备的 a2 自己会带起侧载**（`tea_a2 tunnel --role agent`），
但设备的 `a2` 要 **1.11.0 以上**（`--target ssh` 是 1.11.0 才有的）。

---

## 二、① 看设备在不在

```bat
python mqtt_cli.py --broker bjzk.zonekey.com.cn:58382 --user zonekey --pass ddkk1212 list
```

![① broker 上的设备列表](images/tunnel/ssh/01-list.png)

输出里每一行是一台在线设备：

```
DEVICE                                         VERSION  IP              MAC           PORT  SEEN   SHOW
ai_server_aligpu@172.18.229.158-00163e2372b4   1.11.1   172.18.229.158  00163e2372b4  9187  39s    GPU 服务器
```

**设备名就是第一列**（`名字@内网IP-网卡MAC`），下一步要用它。

---

## 三、② 唤醒它，拿 session 码

```bat
python mqtt_cli.py --broker bjzk.zonekey.com.cn:58382 --user zonekey --pass ddkk1212 wake ai_server_aligpu@172.18.229.158-00163e2372b4 --target ssh --ssh-user root
```

![② wake 拿到 session](images/tunnel/ssh/02-wake.png)

```
device  : ai_server_aligpu@172.18.229.158-00163e2372b4 (1.11.1, 2026-12-04 13:15:10)
state   : starting
state   : ready
session : 64b9b8b18dc4ac3232eec408e5c949a2
broker  : bjzk.zonekey.com.cn:58382
expires : 1800s
target  : ssh
next    : tea_a2 tunnel --role client --session 64b9b8b18dc4ac3232eec408e5c949a2 --broker_addr bjzk.zonekey.com.cn:58382 --port 9931
ssh     : ssh -p 9931 root@127.0.0.1
```

几个参数的意思：

| 参数 | 说明 |
| --- | --- |
| `--target ssh` | **要什么**：`ssh` = 载 ssh 会话（设备的 22 端口）；`auto` = 有 sshd 就走 ssh、没有就退回载 a2 自己的接口；`a2` = 载 a2 |
| `--ssh-user root` | **用什么账号**登录。隧道不知道设备的账号，这个由你说——它只负责把命令拼好给你 |
| `state: ready` | 隧道已在设备侧等着了。`starting` 就是在等 |

> `expires: 1800s` = 半小时内没人来连就自己退。所以**先 wake 再起 client**，
> 别提前太久。

**`next` 那行就是第三步的命令**，直接抄。

---

## 四、③ 运维机上起 client

```bat
tea_a2 tunnel --role client --session 64b9b8b18dc4ac3232eec408e5c949a2 --broker_addr bjzk.zonekey.com.cn:58382 --port 9931
```

![③ client 起隧道](images/tunnel/ssh/03-client.png)

```
[13:10:34] sidecar: client side, room s64b9b8b1, broker bjzk.zonekey.com.cn:58382
[13:10:34] sidecar: listening on 127.0.0.1:9931
[13:10:35] sidecar: the data channel "a2" arrived
[13:10:35] sidecar: path: local 39.65.223.83:128762 (srflx) <-> remote 8.129.230.37:113547 (srflx)
[13:10:35] sidecar: the other end is an SSH server
The far end is SSH. On this machine:
    ssh -p 9931 <account>@127.0.0.1
```

看到 **`listening on 127.0.0.1:9931`** 就是好了，这个窗口**要留着**。
等它打出 `the other end is an SSH server`，说明隧道两头都通了。

> ⚠️ **端口自己挑，别都写 9931**：一条隧道占一个本地端口，同时开第二条要 `--port 9932`。
> `9931` 被占时报 "address already in use"，换端口即可。

---

## 五、④ ssh 连进去

```bat
ssh -p 9931 root@127.0.0.1
```

![④ ssh 穿隧道进设备](images/tunnel/ssh/04-ssh.png)

```
iZwz95lb2ii55lumr44141Z
root
x86_64
# tea_agent build information
version=1.11.1
commit=0e7ce4bf8ec0
```

连的是**设备自己的 sshd**（22 端口），认证照常走 ssh 账号/密钥——
**隧道只负责把字节送到，不代管认证**。所以：

- 设备上 `root/.ssh/authorized_keys` 里要有你的公钥；
- 或者用口令（`ssh -p 9931 root@127.0.0.1` 后输密码）。

连进去之后就是那台设备了：

```bash
# 传文件
scp -P 9931 somefile.zip root@127.0.0.1:/tmp/

# 顺便把设备的 a2 接口也拉出来（a2 在 9187）
ssh -p 9931 -L 18383:127.0.0.1:9187 root@127.0.0.1
# 之后本机 http://127.0.0.1:18383/ 就是那台设备的 a2
```

---

## 六、收尾

用完了，两边都要收：

```bat
:: 1) 停掉设备侧那条隧道
python mqtt_cli.py --broker bjzk.zonekey.com.cn:58382 --user zonekey --pass ddkk1212 stop ai_server_aligpu@172.18.229.158-00163e2372b4 --session 64b9b8b18dc4ac3232eec408e5c949a2
```

```
state   : stopped
stopped : 64b9b8b18dc4ac3232eec408e5c949a2
```

```bat
:: 2) 关掉运维机的 client 窗口（Ctrl+C 或直接关窗）
```

不收也不会立刻出事（隧道 30 分钟自己退），但设备上会多一个侧载进程挂着。

查还剩几条隧道：

```bat
python mqtt_cli.py --broker bjzk.zonekey.com.cn:58382 --user zonekey --pass ddkk1212 status ai_server_aligpu@172.18.229.158-00163e2372b4
```

```
tunnels :
  64b9b8b18dc4ac3232eec408e5c949a2   ready     expires in 1684s
```

---

## 七、命令速查

```bash
BROKER=bjzk.zonekey.com.cn:58382
DEV=ai_server_aligpu@172.18.229.158-00163e2372b4

# 看设备
python3 mqtt_cli.py --broker $BROKER --user zonekey --pass ddkk1212 list

# 唤醒（拿 session 码）
python3 mqtt_cli.py --broker $BROKER --user zonekey --pass ddkk1212 wake $DEV --target ssh --ssh-user root

# 起 client（端口自己挑）
tea_a2 tunnel --role client --session <码> --broker_addr $BROKER --port 9931

# 连进去
ssh -p 9931 root@127.0.0.1

# 停掉
python3 mqtt_cli.py --broker $BROKER --user zonekey --pass ddkk1212 stop $DEV --session <码>
```

---

## 八、出问题按症状查

| 症状 | 多半是 | 怎么办 |
| --- | --- | --- |
| `wake` 卡在 `starting` | 设备离线，或设备上的侧载起不来 | `list` 看它还在不在；设备上查 `tea_a2` 隧道进程（`--role agent`） |
| `wake` 报 `sidecar_too_old` | 设备上的 `tea_a2 tunnel` 版本太老 | 设备侧 `tea_a2 tunnel --version`，要 **1.11.0 以上** |
| `wake` 报 `not_allowed` | 设备太老，不认 `target` 字段 | 升级设备；或**不要传 `--target`**（老设备只认空或它自己的地址） |
| client 起不来 / 一直 `waiting for the other side` | 设备侧那条隧道已经过期或被 stop 了 | 重新 `wake` 一次（**session 码会变**） |
| `address already in use` | 本地端口被占 | 换 `--port 9932` |
| `ssh` 连上但要密码、密钥不认 | 认证问题，**不是隧道问题** | 隧道是通的（`the other end is an SSH server` 已打印）→ 把公钥放进设备 `~/.ssh/authorized_keys` |
| 连进去发现不是 ssh | 设备 22 端口上不是 ssh | `--target ssh` 是**严格模式**，不通会当场失败；用 `--target auto` 可退回载 a2 |
| 隧道过一会儿自己断 | ssh 目标下 `--idle-timeout` 默认 0（不掐） | 若设备侧显式设了 idle 超时，改成 0 |

> `--target ssh` 在 22 上不是 ssh 时**当场失败**（并说出对方回了什么），
> 不会出现「隧道看似正常、连进去才发现是 HTTP」。

---

## 相关文档

- [内网穿透运维手册](ops_manual.md) —— 两件套（tea_a2 / a2_broker）整体
- [隧道侧载配置手册](tunnel_sidecar_manual.md) —— 侧载的四种角色、全部参数
- [a2_broker 配置手册](tunnel_broker_manual.md) —— 公网那台 broker 怎么装、怎么建账号
- [MQTT 控制通道](mqtt_control.md) —— `mqtt_cli` 这条通道的协议细节
