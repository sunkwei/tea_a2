# a2_broker 配置手册

> 两件套（tea_a2 + a2_broker）怎么配合、三分钟怎么跑通：见 [内网穿透运维手册](ops_manual.md)。

> broker 是隧道的中枢：**STUN + 信令 + TURN 中继**，一个进程。
> 它是整个方案里**唯一必须站在公网上的东西**。
>
> 这一页给运维/实施照着做：怎么装、怎么起、要开哪些端口、怎么确认起来了。

---

## 一、它是什么

一个二进制文件。没有别的依赖：不需要 Python、不需要 Docker、不需要数据库、
**也不需要 nginx**（以前要 nginx 终结 TLS，现在 broker 自己来）。

一个进程干三件事：

| 干什么 | 端口 | 说明 |
| --- | --- | --- |
| STUN | UDP 3478 | 问 ICE「你看到我是谁」，拿到 srflx 候选 |
| TURN 中继 | UDP 3478 + 49160-50175 | 打洞不通时中继（**转发的是 DTLS 密文**） |
| 信令 | TCP 8382（TLS） | 两边交换 SDP/ICE 候选、校验房间令牌 |

> **中继是主路径**：客户那条网络（家用宽带 + 家用路由器）实测是对称 NAT，
> 打洞不通。所以 TURN 的端口一定要开。

---

## 二、装

把对应平台的二进制放到机器上：

```
linux_x86_64/a2_broker     linux_aarch64/a2_broker     win_x86_64/a2_broker.exe
```

```bash
sudo install -m 755 a2_broker /usr/local/bin/a2_broker
```

**一个文件就是全部**。没有配置文件要写。

---

## 三、起

```bash
a2_broker
```

起来之后它会打印这几行：

```
broker: STUN+TURN on udp/3478 (realm a2, relay 49160-50175, 1016 ports)
broker: capacity: 256 peer pairs (512 allocations max, shared by all TURN accounts)
broker: signalling on tcp/8382 (TLS, bound to :: (IPv4+IPv6))
broker: certificate fingerprint (sha256): 3f9a1c...
broker: the client can pin it with --tls-pin 3f9a1c...
broker: the certificate itself is in /root/.tea_agent/tunnel/broker.crt
```

**把那串指纹（fingerprint）抄下来** —— 想看着它的人可以把它写进客户端的
`broker.txt`（`pin=`）。**它不是门槛**：指纹对不上，客户端会说一声但照常连
（真正把门守住的是**房间令牌**）。所以**客户端什么都不配也能用**。

### 第一次启动会自己造一张证书

broker 第一次启动时自己生成一张证书，存在：

```
~/.tea_agent/tunnel/broker.crt     证书（可以给别人装）
~/.tea_agent/tunnel/broker.key     私钥（只有 broker 自己看）
```

**重启不会换证书**，所以指纹一直不变。

### 想用自己买的证书

```bash
a2_broker --cert-name broker.example.com
```

这只改证书里的名字。指纹还是会打印出来。

---

## 四、要开哪些端口

| 端口 | 协议 | 干什么 | 必须？ |
| --- | --- | --- | --- |
| **8382** | TCP | 信令（TLS） | ✅ 必须 |
| **3478** | UDP | STUN + TURN | ✅ 必须 |
| 49160-50175 | UDP | TURN 中继的端口池 | ✅ 必须 |

```bash
# 云厂商的安全组 + 机器上的防火墙，两层都要开
sudo ufw allow 8382/tcp
sudo ufw allow 3478/udp
sudo ufw allow 49160:50175/udp
```

> ⚠️ **安全组和机器内 firewall 是两层**，只开一层不通。

### 这个 broker 能服务多少对 peers

| 说法 | 是多少 | 换算 |
| --- | --- | --- |
| `--max-peer-pair N` | **N 对** | 一对 = 内网侧载 + 外网侧载 = **2 个侧载** |
| 每个侧载 | 1 个 TURN 分配 + 1 个中继端口 + 1 条信令连接 | 侧载一启动就分配（直连也在用这个分配） |
| 所以 N 对要 | **2N 个分配、2N 个端口、2N 条信令连接** | 默认 256 对 → 512 个分配、512 个端口 |
| 端口池默认 | 49160-50175 = **1016 个端口** | 512 个够用，多出来的是余量（宿主机占端口也不影响承诺值） |

- **所有 TURN 账号共用这一个上限**（`max_allocations`），账号簿里加账号不会抬高它。
- 端口池装不下时**启动就报错**（不会等到第一个连接失败才发现）：
  `the relay port pool is too small: 513 ports for 512 allocations ...`。
- 端口范围写反（begin > end）也启动就报错：那样所有分配会抢同一个端口。
- 想改容量：改 `--max-peer-pair` 和 `--relay-begin/--relay-end`，**两个要一起改**
  （池子至少要 2N 个端口）。

---

## 五、systemd 单元

仓库里有一份现成的模板：**[`scripts/a2_broker.service`](../scripts/a2_broker.service)**
（它带 `LimitNOFILE` / `TasksMax`，这两个不设的话 256 对 peers 会撞 systemd 的默认上限）。

```bash
cp scripts/a2_broker.service ~/.config/systemd/user/a2_broker.service
systemctl --user daemon-reload
systemctl --user enable --now a2_broker
systemctl --user status a2_broker
```

日志直接落在文件里（这台机器的 journald 是 `Storage=none`，user 单元读不到）：
`~/.tea_agent/logs/a2_broker.log`。

### 升级的顺序（不能反）

1. **先**放行新端口（云安全组 + ufw，`49160:50175/udp`）；
2. **再**换二进制；
3. **再**换单元（带 `LimitNOFILE` / `TasksMax`）并 `systemctl --user restart a2_broker`；
4. **再**调内核参数（见下）；
5. 最后才灌真实流量。

> ⚠️ 第 2 步早于第 1 步 = **中继静默不通**：Allocate 在本机绑端口照样成功，
> 但数据出不去（Allocate 成功、隧道没数据），这是最难排查的故障形态。

### 内核参数（256 对 peers 建议调）

```bash
# ⚠️ 必须放 /etc/sysctl.d：`sysctl --system` 只读 /etc/sysctl.d、/run/sysctl.d
# 和 /usr/local/lib/sysctl.d，**不读 ~/.config/sysctl.d**（那是 user 级 systemd
# 管的，而内核参数本身又是主机级的）。放错地方不会报错，只是没生效。
sudo tee /etc/sysctl.d/99-a2-broker.conf >/dev/null <<'EOF'
net.core.rmem_default = 65536
net.core.wmem_default = 65536
EOF
sudo sysctl --system
# 确认一下：
sysctl net.core.rmem_default net.core.wmem_default
```

1024 个 socket 的内核内存从 ~425 MB 降到 ~128 MB。
**注意这是主机级的设置**，同机其它服务也会受影响（它们带宽很小，可忽略）。

---

## 六、参数

| 参数 | 默认 | 说明 |
| --- | --- | --- |
| `--stun-port <n>` | 3478 | STUN/TURN 的 UDP 端口 |
| `--signal-port <n>` | 8382 | 信令的 TCP 端口 |
| `--signal-bind <addr>` | `::` | 信令绑在哪个地址（默认 `::` 同时听 IPv4+IPv6；`0.0.0.0` 只 IPv4） |
| `--relay-begin <n>` | 49160 | TURN 中继端口池的起点（必须在 49152-65535 内） |
| `--relay-end <n>` | 50175 | TURN 中继端口池的终点 |
| `--max-peer-pair <n>` | 256 | **能力上限**：多少对 peers。0 = 不限（端口池说了算）。所有 TURN 账号共用 |
| `--peer-idle-timeout <s>` | 600 | 侧载多久没说话就放掉（0 = 永不）。半断的链路会一直占着房间，见「半断的链路」一节 |
| `--handshake-timeout <s>` | 15 | 一个对端连上来以后，多久之内必须完成 TLS 握手（0 = 一直等）。超时的对端被踢掉，见「一个不说话的对端」一节 |
| `--realm <name>` | a2 | TURN 的 realm |
| `--token <secret>` | 无 | 给所有房间定一个令牌（不设就每房间自己定） |
| `--turn-user <name>` | 内置 | TURN 账号 |
| `--turn-pass <secret>` | 内置 | TURN 口令 |
| `--turn-db <file>` | a2_broker.db（当前目录） | 账号簿（sqlite 文件，用量也记在这里） |
| `--usage` | 关 | 打印中继的用量报表然后退出 |
| `--usage-days <n>` | 15 | 明细保留几天（0 = 一直留） |
| `--cert-name <name>` | a2-broker | 自签证书里的名字（可给多个） |
| `--broker_addr <host:port>` | 本机默认路由地址:8382 | 告诉对端「用哪个地址找我」。IP 或域名都行；不写端口就用 `--signal-port`。见下一节 |
| `--no-tls` | 关 | 信令走明文（只在内网用） |

**写法**：`--flag value` 和 `--flag=value` 都行（`--max_peer_pair` 是 `--max-peer-pair`
的别名）。**写错不会把 broker 搞崩**：它打印原因、退出码 2，
不会变成 systemd 的崩溃循环。

### 四个不改配置的命令

`a2_broker` 还有四个**子命令**（第一个参数是命令名，不是 `--flag`），
它们只动账号簿、不起任何服务：

```bash
a2_broker add_user   <user> <password> [device|operator] [--turn-db <file>]
a2_broker ch_pass    <user> <password>                     [--turn-db <file>]
a2_broker rm_user    <user> [--force]                      [--turn-db <file>]
a2_broker list_users [--role device|operator]              [--turn-db <file>]
```

- `add_user` 建一个 MQTT 账号（角色 `device` 或 `operator`，默认 `device`）；
  `ch_pass` 改一个已存在账号的口令（**按 user 定位，只能改口令**）；
  `rm_user` 删一个账号；`list_users` 列账号（`--role` 只看一种角色，默认全列）。
  **都立即生效**，不用重启 broker。
- **角色建号时定死，改不了**：`ch_pass` 见到 role 参数（位置参数或 `--role`）直接
  拒绝，`add_user` 见到同名账号直接拒绝。要换角色 = `rm_user` + `add_user`。
- `rm_user` 有**两道闸**：删的是 operator 且它是**最后一个** operator，或它的 zone 里
  **还有设备**（`mqtt_devices.oper_name`），就拒绝并把后果写出来，`--force` 才删。
  删完账号登不进去，但**已经连着的会话不断**（要等它自己断）；`mqtt_devices` 里的
  设备登记留着（它带着 zone），只是再也没法用这个账号登录。
- `list_users` **只读，任何账号簿都能读**（不需要本版 broker 准备过），而且**从不打印
  口令或哈希** —— 只说口令存在哪：`md5` / `clear` / `none`。
- **口令在库里只存 md5**（`mqtt_accounts.hash_pass`），不存明文 —— 拿到这个文件
  的人拿不到口令，只能拿一个 md5 去撞。
- 口令不想出现在 `ps` 里：`ch_pass <user> --pass-stdin`（从标准输入读）。
- **命令的路径跟 broker 同源**：`--turn-db` 不给就是当前目录的 `a2_broker.db`；
  在 shell 里手敲记得给全路径（`--turn-db ~/.tea_agent/tunnel/a2_broker.db`）。
- `add_user` / `ch_pass` **只认本版 broker 准备过的账号簿**（`PRAGMA user_version`）：
  一个还被旧版 broker 服务着的账号簿，口令列被清空后旧版会当成「空口令」放人进来，
  所以这两条命令会拒绝并让你先起一次新版 broker。`rm_user` / `list_users` 不要这道闸
  （删一行不会制造「空口令」洞，列账号只读），但**两条命令都不建库**：路径不存在直接
  报错，不会像 `sqlite3` 那样顺手建一个空文件。
  准备它的是**带 `--mqtt` 的那次启动**（只有它会碰 `mqtt_accounts` 这张表）；
  只跑 TURN 的 broker 不算。
- 旧的账号簿（没有 `hash_pass` 列）**不用管**：新版 broker 第一次启动就把它
  迁移掉（明文口令就地变成 md5），日志里会说迁了几个。

### broker 在内网、映射到公网

`--broker_addr` 是 broker 对外的自我介绍：「对端请用这个地址找我」。它同时喂给三处：

- `tea_a2 tunnel` 的 `--broker_addr` / `--broker`（agent 侧与 client 侧都用它）；
- `mqtt_cli.py` 打印的 `broker_addr` 与 `next` 行（`next` 里直接带 `--broker_addr <host:port>`）；
- MQTT 唤醒命令（broker 盖进 `args.broker_addr`），设备照它起侧载——**压过设备自己的 `--tunnel-broker`**。

不写时用**本机默认路由地址 + 信令端口**，公网直连的 VPS 这就够了。下面两种必须写：

- broker 在**内网、映射到公网**（例如 `10.0.0.5:8382` 映射成 `tunnel.example.com:8382`）；
- 对端要用**域名**访问。

```bash
a2_broker ... --broker_addr tunnel.example.com:8382
```

启动横幅会回显它；如果是私有地址（10/172.16-31/192.168/169.254/127），横幅会多一句提醒——那通常意味着你漏了公网映射。写错了不会悄悄跑：空主机、非数字端口、端口越界、非法绑定地址都在启动时拒绝，退出码 2。

> ⚠️ 域名要能解析得动。静态编译的 `tea_a2` 会把自己钉在 glibc **内置**的 `files dns` 上（`src/net_nss.h`），这是静态链接下解析域名的唯一办法；不带这个 pin，静态 arm64 侧载拿域名去 `getaddrinfo` 会直接 abort（`dl-call-libc-early-init.c:37 ... Assertion 'sym != NULL' failed`，rc=134）。

### 半断的链路：10 分钟没动静就放掉

信令是「谁有话说谁才说话」，一条**半断**的链路（对端断电、家用路由回收了 NAT 映射、
笔记本睡了）在 broker 眼里和一条安静的好链路**一模一样**：`recv` 一直阻塞着，
没有数据可超时，也没开 `SO_KEEPALIVE`。后果是房间看着被占着——对面新来的那条被告诉
「对方在」，然后干等一个永远不来的 offer。

所以：

- **侧载每 30 秒发一句 `{"type":"ping"}`**，broker 回 `{"type":"pong"}`——两边都算「有话说」；
- broker 里有个清扫线程：**`--peer-idle-timeout`（默认 600 秒 = 10 分钟）没收到任何一行**就
  `shutdown` 掉它（`recv` 立刻返回，`drop_peer` 把房间腾出来），日志里写
  `a peer in room X has been silent for Ns - dropping it`；
- **为什么是 10 分钟而不是 1 分钟**：`--peer-idle-timeout` 内的中断，**还是同一条 TCP 连接**——
  网络回来就接着用。断得太早只会让一个能用的隧道重新协商一遍，比等着更糟；
- **只清扫会 ping 的侧载**：老版本侧载（不认识 ping）保持原来的行为，不会被每 10 分钟踢一次。

### 一个不说话的对端：15 秒内不握手就踢掉

每个进来的连接都要做一次 TLS 握手。握手**曾经是在 accept 循环里同步做的** ——
一个连上来就不吭声的对端（扫描器、NAT 中间设备、卡住的客户端）会让 accept 循环
永远停在那里，**整个 broker 从此谁也不服务**：信令和 MQTT 一起死，运维看到的
症状只有一句「TLS 握手超时」。

现在握手在**每个 peer 自己的线程**里做，accept 循环只管接连接；再加上
`--handshake-timeout`（默认 15 秒）：到期就把那个 socket 切断，握手失败退出，
线程和 socket 都不会一直挂着。

自查：`ss -tnp | grep <信号端口>` —— 一堆 CLOSE-WAIT / FIN-WAIT-2 卡在端口上，
就是有对端在握手中途消失。

> **握手是并发的，所以随机数要加锁**：mbedTLS 的 CTR-DRBG 是共享且**非线程安全**的，
> 不锁的话并发握手会偶发把 ServerHello 搞坏，客户端直接挂断（broker 日志里是
> `the TLS handshake failed: SSL - The connection indicated an EOF`）。

---

## 七、TURN 账号

账号簿（`a2_broker.db`）**就是** broker 收的账号清单：
第一次启动时它被建好、里面写着默认的那一套；之后改这个文件、重启，就换账号了。

### 内置的那一套（账号簿的初始内容）

账号口令**内置在二进制里**，两边（broker 和侧载）用的是同一套，
所以**不用配置、不用拷文件**：

```
用户  1hblsqt.
口令  2ghlmcl,
```

这套凭据不是机密：它只决定「谁能用这台机器的中继带宽」，
而中继里跑的是 DTLS 密文，broker 看不到会话内容。

要换一套就命令行覆盖（**broker 和所有侧载必须一起换**）：

```bash
a2_broker --turn-user myuser --turn-pass mypass
```

### 账号簿（sqlite 文件，人手改）

账号放在一个 sqlite 文件里：**加一行、改一列、删一行**，不用重编任何东西。

文件叫 **`a2_broker.db`，就在 broker 启动的那个目录里**。
**第一次启动时 broker 会自己建好它，并把默认账号写进去**：

```
broker: the TURN account book is a2_broker.db (1 account, created now)
broker:   the default account is in it; change it with:
           sqlite3 a2_broker.db "UPDATE turn_accounts SET user='name', pass='secret';"
broker: TURN accounts accepted: 1
```

里面有一张表：

```sql
CREATE TABLE turn_accounts (
  user TEXT NOT NULL,
  pass TEXT NOT NULL
);
```

**一行就是一个账号**（明文存，就是为了让改动一眼看懂）：

```sql
INSERT INTO turn_accounts (user, pass) VALUES ('alice', 's3cret');
```

怎么改？用**任何** sqlite 工具都行（broker 就在旁边，路径是相对的）：

```bash
# 看现在有哪些
sqlite3 a2_broker.db "SELECT user, pass FROM turn_accounts;"

# 加一个
sqlite3 a2_broker.db \
  "INSERT INTO turn_accounts (user, pass) VALUES ('bob', 'hunter2');"

# 改一个
sqlite3 a2_broker.db \
  "UPDATE turn_accounts SET pass = 'newpass' WHERE user = 'bob';"

# 删一个
sqlite3 a2_broker.db \
  "DELETE FROM turn_accounts WHERE user = 'bob';"
```

**改完要重启 broker**（它启动时读一次）。

账号簿在别处也行（`--turn-db <file>`）：

```bash
a2_broker --turn-db /etc/a2/turn.db
```

### 想临时换一套

`--turn-user` / `--turn-pass` **这一轮**直接用它们，**账号簿就不看了**：

```bash
a2_broker --turn-user bob --turn-pass hunter2
```

启动时会说清楚用的是哪一套：

```
broker: the TURN accounts come from the command line (1)
```

> 账号簿里的账号**明文存**在这个文件里，所以文件权限是 0600（只有本人能读）。
> 侧载也可以读同一个文件（`--turn-db`），这样它挑的账号一定是 broker 收的。

---

## 八、TURN 中继的用量记账

谁用了这台机器的中继、用了多少，都记在**同一个 `a2_broker.db`** 里。

### 两张表

| 表 | 是什么 | 留多久 |
| --- | --- | --- |
| `turn_usage` | **明细**：一次中继会话一行（谁、什么时候、多久、多少字节） | **默认 15 天**（`--usage-days` 可改），过了就自动删 |
| `turn_usage_daily` | **汇总**：按天按账号（会话数、总时长、总字节） | 一直留着（一天一个账号一行，很小） |
| `broker_meta` | **这次运行的容量**（多少对 peers、端口池多大、版本） | 一直留着（几行） |

明细表的每一行：

| 列 | 是什么 |
| --- | --- |
| `account` | 用的哪套 TURN 凭据（就是 `turn_accounts` 里的 `user`） |
| `client` | 客户端地址（`ip:端口`） |
| `relayed` | 中继地址（`ip:端口`，在 broker 这台机器上） |
| `started_at` / `ended_at` | 开始和结束（unix 秒）。**还在跑的行 `ended_at` 是空的** |
| `seconds` | 用了多久 |
| `bytes_in` / `bytes_out` | 客户端收到 / 发出去了多少字节 |
| `packets_in` / `packets_out` | 收发的包数 |

### 怎么看

**用 broker 自己打印**（不用记 sqlite 的语法）：

```bash
a2_broker --usage --turn-db a2_broker.db
```

```
TURN usage in a2_broker.db (the last 15 days)

day         account         sessions   duration      bytes in   bytes out
2026-11-11  1hblsqt.               3     12m30s       12.3 MB       4.5 MB
2026-11-10  1hblsqt.               1      3m01s        1.2 MB       0.4 MB

15 days in total: 4 sessions, 15m31s, 13.5 MB in, 4.9 MB out

capacity: 256 peer pairs (512 allocations max, shared by all accounts)
          relay pool 49160-50175 (1016 ports)
now:      118 allocations in use (23% of 512), 118 of 1016 relay ports in use
1 session running right now
```

> 「现在有几个在用」是从 `turn_usage` 里数 `ended_at` 为空的行。
> 老账本没有 `broker_meta` → 打印 `capacity: unknown`（不是错误）。

看多少天：`--usage-days 30`。

**或者直接问 sqlite**：

```bash
# 明细
sqlite3 a2_broker.db "SELECT account, client, seconds, bytes_in, bytes_out FROM turn_usage ORDER BY started_at DESC LIMIT 10;"

# 某个账号一共用了多少
sqlite3 a2_broker.db "SELECT account, COUNT(*), SUM(bytes_in + bytes_out) FROM turn_usage GROUP BY account;"

# 按天的汇总
sqlite3 a2_broker.db "SELECT * FROM turn_usage_daily ORDER BY day DESC;"
```

### 保留多久

- **明细留 15 天**（`--usage-days 15`，改成 0 就是一直留）；
  超过期限的行在 broker 启动时和**每小时**清一次。
- **汇总一直留着**（`turn_usage_daily`），所以「这个月用了多少」永远查得到。

### 有几件事要说清楚

- **字节是 broker 数的**：只有走过中继的流量才算（直连的不算，
  因为直连根本不经过 broker）。
- **一次会话 = 一次中继分配**（TURN 的 allocation）。
  **一条隧道不一定只有一次会话**：ICE 反复协商的时候会多分配几次，
  多出来的那几次**马上就被还掉了**（不到 1 秒），所以它们的字节数是 0。
- **会话结束的时刻**：客户端把侧载关掉的时候，中继立刻把端口放出来；
  客户端**被 SIGTERM 杀掉**的话（析构函数不会跑），
  要等到**租期到期**（最多 10 分钟）才放。
- **明细的字节数是最后写进去的**：broker 中途挂掉的那一次会话，
  字节数会停在最后一次写下的地方（不会丢账号和次数）。
  broker 自己重启时，也会把还开着的会话结掉。

---

## 九、broker 的地址变了怎么办

（IP 换了、机器换了、域名换了。）

**broker 侧不用动** —— 证书和指纹都还在原处。

**客户端侧改一个地方**：`~/.tea_agent/tunnel/broker.txt`

```
address=新地址:8382
pin=3f9a1c...
```

改完这个文件，侧载就知道去哪儿连了 —— STUN 和 TURN 的地址会跟着 broker 走。

也可以直接命令行覆盖：

```bash
tea_a2 tunnel --role client --session <码> --broker 新地址:8382 --tls-pin 3f9a1c...
```

---

## 十、怎么确认起来了

```bash
# 1) 端口通不通
nc -z -w2 <地址> 8382

# 2) STUN 有没有应答（用我们自己的探针）
python3 tools/tunnel_probe/nat_probe.py probe --stun <地址>:3478

# 3) 指纹对不对
a2_broker --help
# 指纹在启动日志里，也存在 broker.crt 里
```

**真的通了**要看侧载的日志：客户端那边出现
`the data channel is open`，就说明整条链路是通的。

---

## 十一、常见问题

| 现象 | 大概率原因 | 怎么办 |
| --- | --- | --- |
| 客户端连不上 8382 | 端口没开 / 云安全组没开 | 8382/TCP 放开 |
| 运维说「MQTT 连不上，一直握手超时」 | **accept 循环被一个不说话的对端堵住**（旧版本） | 换 1.9.2 以上的 broker；`ss -tnp \| grep 8382` 看有没有一堆 CLOSE-WAIT |
| 中继不工作 | 3478/UDP 或端口池没开 | 三个端口都放开 |
| `bad token` | 客户端的码是旧的 | 让设备侧重新起侧载，拿新的码 |
| 客户端说 `not the one that was pinned` | broker 换了证书 | **只是提醒**，隧道照用（1.2.10 起不再拦） |
| `rm_user` 说「refusing to remove the operator account」 | 它是最后一个 operator，或它的 zone 里还有设备 | 先建接替的 operator（`add_user`），确认后果后加 `--force` |
| `ch_pass` 说「the role of an account cannot be changed」 | 角色建号时定死，改不了 | 删了重建：`rm_user` + `add_user` |
| `ch_pass` 说「这个账号簿不是本版准备的」 | 还没用**带 `--mqtt` 的**新版 broker 打开过这个文件 | 先用 `a2_broker --mqtt` 起一次（它会就地迁移），再来改口令 |
| MQTT 客户端登不进去，密码明明没错 | 账号簿里的口令是 md5（`hash_pass`），不是明文 | 用 `a2_broker ch_pass` 改，别手写 `UPDATE ... SET pass=`（哈希优先，那条会被忽略） |
| 打洞一直失败 | 客户那边是对称 NAT | **正常**，走中继（这是主路径） |
| 日志里 `the relay is full: 512 allocations are in use` | 到了能力上限 | 加 `--max-peer-pair`（**同时**把 `--relay-begin/--relay-end` 的池子放大） |
| 日志里 `the relay is full for the account 'xxx'` | 这个账号的配额用完了 | 账号簿里换一套账号，或把 `--max-peer-pair` 调大 |
| 日志里 `no free relay port in 49160-50175` | 端口池真的没有空闲端口了 | 宿主机上有服务占了这个范围：`ss -lun` 查一下 |
| 启动就报 `the relay port pool is too small` | 池子装不下 `--max-peer-pair` | 把 `--relay-begin/--relay-end` 的范围放大（要 ≥ 2×对数） |
| 启动就报 `the relay port pool is empty` | `--relay-begin` 大于 `--relay-end` | 把两个值写对 |
| 隧道能建但没有数据 | **新端口没在云安全组里放行** | 放行 `49160:50175/udp`（Allocate 成功 ≠ 数据能通） |
