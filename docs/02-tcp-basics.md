# 第 2 章：TCP 编程基础与生产实践

本章系统介绍 `TcpServer`、`TcpClient` 和 `TcpConnection` 的完整用法，包括连接状态绑定、参数调优、可选回调契约、四种发送接口选择以及发送背压缓冲机制。

> 可结合实际源码对照阅读：[examples/tcp_server.cpp](../examples/tcp_server.cpp) 与 [examples/tcp_client.cpp](../examples/tcp_client.cpp)。

---

## 2.1 模板参数详解与容量规划

服务端和客户端在编译期通过模板参数确定全部静态内存布局：

```cpp
// 服务端模板签名
template <
    typename UserData = EmptyUserData, // 每条连接混入的自定义用户状态类型
    size_t RecvBufSize = 4096,         // 每条连接的接收缓冲区大小（字节）
    size_t MaxConns = 64,              // 最大允许的并发连接数（连接池槽位数）
    size_t SendBufSize = 0             // 每条连接的静态环形发送缓冲大小（0 表示关闭，零开销）
>
using TcpServer = SocketTcpServer<UserData, RecvBufSize, MaxConns, SendBufSize>;

// 客户端模板签名
template <
    typename UserData = EmptyUserData,
    size_t RecvBufSize = 4096,
    size_t SendBufSize = 0
>
using TcpClient = SocketTcpClient<UserData, RecvBufSize, SendBufSize>;
```

### 怎么合理设定 `RecvBufSize` 与 `SendBufSize`？
- **`RecvBufSize` 必须大于业务协议允许的最大单条消息长度**。因为 TCP 是流式协议，如果单帧尚未收齐就已经占满 `RecvBufSize` 却一字节都无法消费，继续阻塞只会死锁缓冲区，框架会主动断开并记录 `"recv buf full"`。
- **`SendBufSize == 0`**：连接对象使用 `[[no_unique_address]]` 空类型占位，**不占用任何额外内存**；适合发送频率远小于网络带宽、或者调用方自己能承受发送队列满即重连的场景。
- **`SendBufSize > 0`**（如 `65536`）：连接内分配固定大小的零堆分配环形发送缓冲。当内核 socket 发送缓冲区已满（触发 `EAGAIN`/`WSAEWOULDBLOCK`）时，未发出的数据会自动落入该环形缓冲，并在后续 `poll()` 时自动续发（见 2.5 节）。

> 注：由于客户端和服务端均禁止拷贝与移动（Rule of Five），且当 `MaxConns * (RecvBufSize + SendBufSize)` 较大时（如几 MB），**建议将其声明为静态变量、全局/单例成员或放入大栈线程之前注意栈大小限制**（也可直接托管于应用生命周期管理结构体中）。

---

## 2.2 使用 `UserData` 零成本挂载每条连接的状态

传统写法需要维护一张 `std::unordered_map<int, ClientState>`，每次收包先查哈希表再做业务。
在 `pollnet` 里，`SocketTcpConnection<UserData, ...>` **公有继承**自你的 `UserData`！

```cpp
struct SessionData {
    uint64_t session_id = 0;
    uint64_t msg_count = 0;
    bool authenticated = false;
};

using MyServer = pollnet::TcpServer<SessionData, 8192, 128>;
// 回调拿到的 conn 本身就是 SessionData 的子类！
// 直接用点号访问字段，零指针解引用、零哈希表查找：
// conn.authenticated = true;
// conn.msg_count++;
```

**最佳实践**：在 `onConnect(Conn& conn)` 中对 `UserData` 的字段重新初始化清零！因为当旧连接断开后，它的内存槽位会被后续新连接复用，框架只重置自身的底层网络状态，用户自定义字段由你的 `onConnect` 初始化是最快最安全的做法。

---

## 2.3 配置项 `Options` 与低延迟预设

### 服务端配置 `TcpServerOptions`

| 字段 | 默认值 | 说明 |
| :--- | :--- | :--- |
| `host` | `"0.0.0.0"` | 监听绑定 IP |
| `port` | `0` | 监听端口；**填 `0` 时由内核自动分配临时可用端口**，可通过 `server.localPort()` 取回（常用于测试和动态服务发现） |
| `iface` | `{}` | 可选网卡名绑定（Linux 上走 `SO_BINDTODEVICE`，需对应网络权限） |
| `backlog` | `128` | `listen` 系统调用半连接/全连接队列长度 |
| `send_timeout` | `0ms` | 发送超时阈值（`0` 表示不启用）；连续超过该时间未完成有效写入且启用了超时，触发 `onSendTimeout` |
| `recv_timeout` | `0ms` | 接收超时阈值（`0` 表示不启用）；连续超过该时间未收到任何数据，触发 `onRecvTimeout` |
| `accept_poll_interval` | `64` | `accept` 节流间隔：已有连接后每隔多少次 `poll()` 检查一次新连接 `accept`（降低热路径空闲 `accept` 系统调用开销；`conns_cnt_ == 0` 或填 `1` 时每次都检查） |
| `tcp_quickack` | `false` | Linux 下启用 `TCP_QUICKACK`（并在每次 `recv` 后按需重设），关闭内核延迟 ACK 避免协议请求-响应卡出 40ms 尖刺 |
| `busy_poll_us` | `0` | Linux 下设置 `SO_BUSY_POLL` 微秒数，允许内核在 NAPI 层短时忙轮询收包（如 `50`） |
| `recv_buf_bytes` / `send_buf_bytes` | `0` / `0` | 内核 `SO_RCVBUF` / `SO_SNDBUF` 大小设置（`0` 保持系统默认） |

### 客户端配置 `TcpClientOptions`

| 字段 | 默认值 | 说明 |
| :--- | :--- | :--- |
| `host` / `port` | `{}` / `0` | 目标服务端 IP 与端口 |
| `local_port` | `0` | 可选指定本地源端口（部分交易所报单口白名单会校验证券柜台或客户机源端口） |
| `iface` | `{}` | 可选绑定出口网卡（Linux `SO_BINDTODEVICE`） |
| `retry_interval` | `3000ms` | **断线或建连失败后的自动重连间隔**。设为 `0ms` 可禁用自动重连（配合手动调用 `client.allowReconnect()` 按需触发重连） |
| `connect_timeout` | `5000ms` | 单次非阻塞 `connect` 的最长握手等待超时 |
| `send_timeout` / `recv_timeout` | `0ms` / `0ms` | 同服务端连接级读写超时 |
| `tcp_quickack` / `busy_poll_us` | `false` / `0` | 同服务端内核低延迟选项 |
| `recv_buf_bytes` / `send_buf_bytes` | `0` / `0` | 同服务端内核收发缓冲设置 |

### 一行开启低延迟调优：`lowLatency(...)` 预设

如果你不想记上述调优参数，可以直接调用静态工厂方法，并按需再微调个别字段：

```cpp
// 服务端低延迟预设：tcp_quickack=true, busy_poll_us=50, 内核收发缓冲各 256KiB
auto srv_opts = pollnet::TcpServerOptions::lowLatency("0.0.0.0", 9000);
srv_opts.recv_timeout = std::chrono::seconds{15};
server.listen(srv_opts);

// 客户端低延迟预设：retry_interval=1s, connect_timeout=3s, tcp_quickack=true, busy_poll_us=50, 256KiB 缓冲
client.connect(pollnet::TcpClientOptions::lowLatency("127.0.0.1", 9000));
```

---

## 2.4 Handler 回调契约：哪些必选？哪些可选？

`pollnet` 会在每次收到数据/状态变化时，按你的 `Handler` 拥有哪些成员函数做编译期静态派发：

| 回调方法签名 | 必选/可选 | 触发时机与语义 |
| :--- | :--- | :--- |
| `size_t onData(Conn& conn, std::span<const uint8_t> data)` | **必选** | 读到新数据后触发，`data` 包含接收缓冲区中当前全部**尚未消费的累积字节**（含上次半包留存）。返回值必须在 `[0, data.size()]` 内，表示本次消费了多少字节（**返回大于 `data.size()` 会导致框架认为异常并立即断开连接**）。 |
| `bool allowNewConnection(const Endpoint& peer)` | 可选（仅服务端） | `accept()` 到客户端句柄、加入连接池前触发。返回 `false` 立即拒绝并关闭 socket（可用于 IP 白名单或连接限流）。 |
| `void onConnect(Conn& conn)` | 可选 | 服务端 `accept` 成功或客户端非阻塞 `connect` 握手成功后触发；适合初始化 `UserData` 或发送握手认证包。 |
| `void onDisconnect(Conn& conn)` | 可选 | 连接断开（远端 FIN、读写出错、`recv buf full` 或本地关闭）后触发；此时可通过 `conn.lastError()` 读取断开原因。 |
| `void onConnectFailed()` | 可选（仅客户端） | 某次 `connect` 被拒或超过 `connect_timeout` 时触发；可通过 `client.lastError()` 查看具体错误。 |
| `void onSendTimeout(Conn& conn)` | 可选 | 超过 `send_timeout` 未完成任何有效发送数据时触发（不会自动断开，你可在回调内发心跳包或自行调用 `conn.close(...)`）。 |
| `void onRecvTimeout(Conn& conn)` | 可选 | 超过 `recv_timeout` 未收到任何数据时触发（也不会自动断开，决定权完全在业务层）。 |

### 其他常用控制方法
- **`server.foreachConn([](Conn& c) { ... })`**：遍历当前所有活跃连接（如行情广播、统一发心跳）。
- **`client.allowReconnect()`**：当设置了 `retry_interval` 等待重连、但你希望立即触发下一轮建连（例如收到“切换主备地址”指令），先调用该方法再调用 `client.poll(handler)`。
- **`poll(handler, int64_t now)`**：当外部循环已经获取了纳秒时间戳（例如 `TscClock::nowNs()`）时，可直接传入 `now`，避免 `poll()` 内部再多做一次时钟系统调用。

---

## 2.5 四种发送接口选择与 `SendBufSize` 背压详解

### 1. 发送接口怎么选？

| API | 遇 `EAGAIN`/缓冲区满时行为 | 适用场景 |
| :--- | :--- | :--- |
| **`conn.sendParts(part1, part2, ...)`** | **最推荐！** 编译期把 POD 结构体、`IoSlice`、`ByteRange` 组装为 `IoSlice` 数组并调用 `writeNonblock` 向量写 | 协议头 + 协议体聚集发送（一次 `sendmsg`，零中间拼包拷贝） |
| **`conn.writeNonblock(buf, len)` / `(slice)` / `(slices)`** | 若 `SendBufSize == 0`：未一次发完即视为发送拥塞并断开返回 `false`；若 `SendBufSize > 0`：剩余未发数据自动进入环形发送缓冲并返回 `true` | 非阻塞事件循环、普通请求-响应、不允许卡死单线程 |
| **`conn.writeSome(...)`** | 仅尝试写一次内核，返回 `> 0`（实际写入字节数）、`0`（当前不可写 `EAGAIN`）或 `-1`（已断开出错） | 自行精确控制分片续传或流量整形 |
| **`conn.write(...)`** | 循环阻塞自旋直到全部发出，或遇到致命错误才断开返回 `false` | 仅限小控制工具或独立发送测试线程；**生产热路径慎用（可能长时间自旋卡住其他连接）** |

> 小技巧：`writeSome` / `writeNonblock` / `write` 的最后一个可选参数 `bool more = false` 在 Linux 下会传递 `MSG_MORE`，提示内核先攒一下帧减少碎包；**大多数低延迟场景保持默认 `false` 即可**（`pollnet` 已默认开启 `TCP_NODELAY`）。

### 2. `SendBufSize > 0` 静态环形缓冲的精准工作流程

当某条连接处于公网或突发大流量推送场景时，内核发送缓冲可能瞬间写满：
1. 开启 `SendBufSize > 0`（如 `65536`）后，调用 `conn.sendParts(...)` / `conn.writeNonblock(...)`：
   - 若发送环不空，框架会**先**尝试 `flushSendBuffer()` 把老数据发掉；
   - 如果还是发不完（或内核本次部分写后遇到 `EAGAIN`），剩余数据会零拷贝/环形追加到 `send_buf_`，保持数据包字节顺序绝对不乱，并返回 `true`。
   - **例外情况**：如果本次写入既超出当前 `freeSendBytes()` 又确实把部分前置字节送进了内核（已破坏帧原子性），框架必须关闭连接并报 `"send buffer full"` 以防后续字节流错位；如果一个字节都没动且环也不够放，则返回 `false`（连接不断开，业务层可选择本次丢弃低优先级广播）。
2. 下一次调用 `server.poll(handler)` / `client.poll(handler)` 时：
   - 标准 `TcpServer` 会在每次 connection step 开头自动调用 `flushSendBuffer()`；
   - `EventLoopTcpServer` 会把 socket 挂上 `EPOLLOUT` / 可写兴趣事件，仅在内核恢复可写时才触发续发，效率更高。
3. 你还可以随时通过 `conn.pendingSendBytes()` 和 `conn.freeSendBytes()` 监控某条连接是否存在慢客户端积压，必要时主动踢掉消费不过来的慢连接（保护服务端延迟不受慢消费者拖垮！）。

---

## 2.6 Server 与 Client 完整协同实战（建连、交互、断线与重连）

很多同学第一次写双端协同程序时，容易困惑两个问题：
1. **为什么 `client.connect(...)` 返回 `true` 却还没连上？** 因为 `connect()` 只做参数解析与目标端点校验，非阻塞 TCP 握手和失败重试状态机完全由后续循环里的 `client.poll(handler)` 步进推进。
2. **一端 `close()` 后，另一端怎么感知？** 一端关闭 socket 后，另一端会在自己的下一次 `.poll(handler)` 时读到 EOF/重置，并触发各自的 `onDisconnect(conn)` 回调。

下面这张时序图展示了 `TcpClient` 与 `TcpServer` 从建立连接到断线重连的完整生命周期协同：

```mermaid
sequenceDiagram
    participant C as "TcpClient (业务客户端)"
    participant H_C as "ClientHandler"
    participant S as "TcpServer (业务服务端)"
    participant H_S as "ServerHandler"

    C->>C: "connect({host, port, retry_interval=1s})"
    S->>S: "listen({host, port, send_timeout, recv_timeout})"
    C->>S: "client.poll(): 非阻塞发起 TCP SYN"
    S->>H_S: "server.poll(): accept 成功 -> allowNewConnection(peer)?"
    H_S-->>S: "返回 true 放行"
    S->>H_S: "触发 onConnect(srv_conn)"
    C->>H_C: "client.poll(): 握手完成 -> 触发 onConnect(cli_conn)"
    H_C->>S: "cli_conn.sendParts(req)"
    S->>H_S: "server.poll(): 读取并触发 onData(srv_conn, data)"
    H_S->>C: "srv_conn.sendParts(ack)"
    C->>H_C: "client.poll(): 读取并触发 onData(cli_conn, data)"
    Note over C,S: "任一端调用 conn.close() 或网络中断"
    S->>H_S: "server.poll(): 检出 EOF/错误 -> onDisconnect(srv_conn)"
    C->>H_C: "client.poll(): 检出 EOF/错误 -> onDisconnect(cli_conn)"
    C->>S: "经过 retry_interval 后自动发起重连"
```

### 双端协同完整示例代码（共享协议 + `UserData` 状态追踪 + 自动重连）

在工程里，推荐用一个公共协议头文件定义请求与应答结构，双方各自开启 `SendBufSize` 静态环形缓冲：

```cpp
// shared_proto.h —— 双端约定的极简定长心跳/探测协议
#include <cstdint>

struct PingReq {
    uint64_t seq;
    int64_t send_ns;
};

struct PongAck {
    uint64_t seq;
    int64_t server_recv_ns;
};
```

**服务端侧（带白名单校验与每连接请求计数）：**
```cpp
#include "pollnet/socket.h"
#include "shared_proto.h"

struct SrvSession {
    uint64_t handled_reqs = 0;
};
using AppServer = pollnet::TcpServer<SrvSession, 4096, 64, /*SendBufSize=*/65536>;

struct AppServerHandler {
    bool allowNewConnection(const pollnet::Endpoint& peer) {
        return peer.ip() == "127.0.0.1";  // 示例：仅放行本机来源
    }

    void onConnect(AppServer::Conn& conn) {
        conn.handled_reqs = 0;  // 连接槽位可能复用，务必在 onConnect 清零 UserData
    }

    size_t onData(AppServer::Conn& conn, std::span<const uint8_t> data) {
        size_t offset = 0;
        while (data.size() - offset >= sizeof(PingReq)) {
            PingReq req{};
            std::memcpy(&req, data.data() + offset, sizeof(PingReq));
            ++conn.handled_reqs;

            PongAck ack{req.seq, pollnet::now_ns()};
            (void)conn.sendParts(ack);  // 开启了 SendBufSize，遇 EAGAIN 会自动缓存在发送环
            offset += sizeof(PingReq);
        }
        return offset;
    }

    void onDisconnect(AppServer::Conn& conn) {
        // 可记录 conn.handled_reqs 与 conn.lastError()
        (void)conn;
    }
};
```

**客户端侧（携带 `UserData` 重连次数统计、按需定时发请求与主动重连）：**
```cpp
#include "pollnet/socket.h"
#include "shared_proto.h"

struct CliSession {
    uint64_t next_seq = 1;
    int reconnect_count = 0;
};
using AppClient = pollnet::TcpClient<CliSession, 4096, /*SendBufSize=*/16384>;

struct AppClientHandler {
    AppClient& client;

    void onConnectFailed() {
        // 比如服务端尚未启动或被 allowNewConnection 拒绝时触发；无需手动重连，poll() 会按 retry_interval 重试
    }

    void onConnect(AppClient::Conn& conn) {
        ++conn.reconnect_count;
        PingReq first{conn.next_seq++, pollnet::now_ns()};
        (void)conn.sendParts(first);
    }

    size_t onData(AppClient::Conn& conn, std::span<const uint8_t> data) {
        size_t offset = 0;
        while (data.size() - offset >= sizeof(PongAck)) {
            PongAck ack{};
            std::memcpy(&ack, data.data() + offset, sizeof(PongAck));
            // 收到上一条回复后继续发送下一条（Ping-Pong 交互闭环）
            if (conn.next_seq <= 10) {
                PingReq next{conn.next_seq++, pollnet::now_ns()};
                (void)conn.sendParts(next);
            }
            offset += sizeof(PongAck);
        }
        return offset;
    }

    void onDisconnect(AppClient::Conn& conn) {
        // 若需要不等待 retry_interval 立即开始新一轮连接（如切备机），可调用 client.allowReconnect();
        (void)conn;
    }
};
```

> 完整的进程级双工样例也可直接对照仓库中的 [examples/tcp_server.cpp](../examples/tcp_server.cpp) 与 [examples/tcp_client.cpp](../examples/tcp_client.cpp)。

---

## 2.7 常见踩坑自查清单

1. **返回了比 `data.size()` 更大的 `consumed`**：会立即触发框架保护逻辑断开连接，报 `"invalid consumed size"`。
2. **协议单帧大于 `RecvBufSize`**：收半包收满整个 `RecvBufSize` 依然拼不出一整帧时，连接断开报 `"recv buf full"`。请确保 `RecvBufSize >= 协议最大帧长`。
3. **没有检查 `writeNonblock` / `sendParts` 的返回值**：返回 `false` 可能意味着发送超时/环满或连接已断开（若开启超时或限流检查尤为关键），核心发单路径务必校验返回值并做降级/告警。
4. **未启用 `SendBufSize` 却一次发送巨量响应（如几百 KB）**：内核一次接收不了那么多，`writeNonblock` 在 `SendBufSize == 0` 下会立即以 `"send buffer full"` 断线；大报文或爆发推送请务必打开足够的 `SendBufSize`。

---

## 下一步阅读

- 学习 UDP 单播、组播与高频行情常用的内核批量收发及内核收包时间戳：[第 3 章：UDP、组播与内核批量收发](03-udp-and-multicast.md)
- 不想自己手写 `while` 拆包？直接看编译器帮你生成的三大零开销拆帧器：[第 4 章：协议拆帧器与零拷贝解析](04-framing-protocols.md)
