# 新人场景速查手册（复制即用 Cookbook）

> **一句话原则**：不需要先啃底层原理。先从下表找到你要做的业务场景，**直接复制代码模板开箱使用**，或者打开对应可运行的 `examples/*.cpp` 文件对照改写即可！

---

## 一、全场景快速索引表（对照选型）

| # | 我要做什么场景？ | 直接用什么组件？ | 编译需要哪份头文件？ | 开箱可运行示例 |
| :-: | :--- | :--- | :--- | :--- |
| **1** | **极低延迟 TCP 服务端**（少连接、核心策略/做市） | `pollnet::TcpServer<>` | `"pollnet/socket.h"` | [tcp_server.cpp](../examples/tcp_server.cpp) |
| **2** | **带自动重连的 TCP 客户端**（连接服务端/交易所） | `pollnet::TcpClient<>` | `"pollnet/socket.h"` | [tcp_client.cpp](../examples/tcp_client.cpp) |
| **3** | **多并发连接、省 CPU 的 TCP 服务端**（网关/分发/控制台） | `pollnet::EventLoopTcpServer<>` | `"pollnet/eventloop.h"` | [eventloop_tcp_server.cpp](../examples/eventloop_tcp_server.cpp) |
| **4** | **TCP 拆帧：固定长度二进制结构体** | `makeFixedFrameHandler<T>` | `"pollnet/socket.h"` | [framer_demo.cpp](../examples/framer_demo.cpp) |
| **5** | **TCP 拆帧：长度头 + 变长包体 + 防写满阻塞** | `makeLengthPrefixedHandler<Hdr>` + `SendBufSize` + `sendParts` | `"pollnet/socket.h"` | [framer_demo.cpp](../examples/framer_demo.cpp) |
| **6** | **TCP 拆帧：文本行 / `\r\n` / 分隔符协议** | `makeDelimiterHandler("\r\n", ...)` | `"pollnet/socket.h"` | [framer_demo.cpp](../examples/framer_demo.cpp) |
| **7** | **UDP 单播收发 & 结构体直接发送** | `pollnet::UdpSocket<>` + `sendStruct`/`recvStruct` | `"pollnet/socket.h"` | [udp_server.cpp](../examples/udp_server.cpp), [udp_client.cpp](../examples/udp_client.cpp) |
| **8** | **UDP 组播收发 & 高吞吐批量收发** | `UdpOptions::lowLatencyRecv` + `recvFromBatch`/`sendBatch` | `"pollnet/socket.h"` | [udp_multicast.cpp](../examples/udp_multicast.cpp) |
| **9** | **同进程既做 Server 又做 Client**（报单风控网关/转发代理） | `BasicTcpServer` + `BasicTcpClient` + `PollGroup` | `"pollnet/backend.h"`, `"pollnet/hft.h"` | [gateway_proxy_demo.cpp](../examples/gateway_proxy_demo.cpp) |
| **10** | **高频策略主循环**（A/B 行情去重 + 打点 + 心跳 + 单核多通道） | `TscClock` + `PollGroup` + `FeedArbiter` + `HeartbeatTracker` | `"pollnet/hft.h"` | [hft_strategy_demo.cpp](../examples/hft_strategy_demo.cpp) |
| **11** | **不连网卡写策略单测 / 历史流回放 / 一行切后端** | `MemoryConnection` / `BasicTcpServer<MemoryBackend>` | `"pollnet/memory.h"` | [test_memory.cpp](../tests/test_memory.cpp), [hft_strategy_demo.cpp](../examples/hft_strategy_demo.cpp) |

---

## 二、编译运行一键命令

如果你已通过 CMake 编译了本仓库（推荐新同学先跑一遍全部示例感受效果）：

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release && cmake --build build -j
./build/framer_demo          # 跑通 3 种 TCP 拆帧器（也可传 fixed / length / delimiter）
./build/gateway_proxy_demo   # 跑通同进程 Server + Client 风控路由代理
./build/hft_strategy_demo    # 跑通 A/B 行情仲裁 + TSC 时钟 + 心跳 + 报单全闭环
```

自己新建一个单文件 `main.cpp` 时，无需链接复杂第三方库，直接编译即可：

```bash
# Linux
g++ -std=c++20 -O2 -fno-exceptions -I/path/to/pollnet/include main.cpp -o my_app
# Windows CMake 只需加上：target_link_libraries(my_app PRIVATE pollnet::pollnet)
```

---

## 三、11 大场景：复制即用最小模板

---

### 场景 1 & 2：最简 TCP 服务端 + 自动重连客户端（最小两件套）

- **参考完整示例**：[examples/tcp_server.cpp](../examples/tcp_server.cpp) | [examples/tcp_client.cpp](../examples/tcp_client.cpp)

**服务端模板（复制到 `server.cpp`）：**
```cpp
#include <iostream>
#include <span>
#include "pollnet/socket.h"

struct SrvData { uint64_t msg_cnt = 0; };  // 每条连接自带自定义状态（不想要可删掉，改用 TcpServer<>）
using MyServer = pollnet::TcpServer<SrvData, /*RecvBufSize=*/4096, /*MaxConns=*/64, /*SendBufSize=*/65536>;

struct MySrvHandler {
    void onConnect(MyServer::Conn& conn) { conn.msg_cnt = 0; }
    size_t onData(MyServer::Conn& conn, std::span<const uint8_t> data) {
        ++conn.msg_cnt;
        // 在这里写你的业务逻辑，例如原样回发：
        (void)conn.writeNonblock(data);
        return data.size();  // 告诉框架这批字节全消费掉了
    }
};

int main() {
    MyServer server;
    if (!server.listen(pollnet::TcpServerOptions::lowLatency("0.0.0.0", 9000))) {
        std::cerr << server.lastError() << '\n';
        return 1;
    }
    MySrvHandler h;
    while (true) server.poll(h);
}
```

**客户端模板（复制到 `client.cpp`）：**
```cpp
#include <chrono>
#include <iostream>
#include <span>
#include <string_view>
#include "pollnet/socket.h"

struct MyCliHandler {
    pollnet::TcpClient<>& cli;
    void onConnect(pollnet::TcpConnection<>& conn) {
        (void)conn.sendParts(std::string_view{"hello"});  // 连上立即发首包
    }
    size_t onData(pollnet::TcpConnection<>&, std::span<const uint8_t> data) {
        std::cout << std::string_view{reinterpret_cast<const char*>(data.data()), data.size()} << '\n';
        return data.size();
    }
    void onConnectFailed() { std::cerr << cli.lastError() << '\n'; }
};

int main() {
    using namespace std::chrono_literals;
    pollnet::TcpClient<> client;
    // 连不上或断线后会每隔 1 秒自动重连
    (void)client.connect({.host = "127.0.0.1", .port = 9000, .retry_interval = 1s});
    MyCliHandler h{client};
    while (true) client.poll(h);
}
```

---

### 场景 3：并发连接多、空闲时不希望烧满 CPU 的 TCP 服务端

- **适用**：公司内部管理台、几十上百路客户端长连接、配置推送服务
- **参考完整示例**：[examples/eventloop_tcp_server.cpp](../examples/eventloop_tcp_server.cpp)

```cpp
#include "pollnet/eventloop.h"

// 最大并发设 256，开启 64KiB 静态发送防阻塞缓冲
using GwServer = pollnet::EventLoopTcpServer<pollnet::EmptyUserData, 4096, 256, 65536>;

struct GwHandler {
    bool allowNewConnection(const pollnet::Endpoint& peer) {
        return true;  // 在这里可按 peer.ip() 做黑白名单拦截
    }
    size_t onData(GwServer::Conn& conn, std::span<const uint8_t> data) {
        (void)conn.writeNonblock(data);
        return data.size();
    }
};

int main() {
    GwServer server;
    if (!server.listen({.host = "0.0.0.0", .port = 9001})) return 1;
    GwHandler h;
    // 第二个参数 10 表示：无网络事件时最多在 epoll/WSAPoll 里休眠 10ms，几乎不耗 CPU！
    while (true) server.poll(h, /*timeout_ms=*/10);
}
```

---

### 场景 4：TCP 定长结构体协议收发（零粘包/半包代码）

- **适用**：内部定长二进制行情包、定长报单/回报结构体
- **参考完整示例**：[examples/framer_demo.cpp](../examples/framer_demo.cpp)（运行 `./build/framer_demo fixed`）

```cpp
#include "pollnet/socket.h"

struct TickMsg { uint32_t seq; int64_t price_x100; };

struct TickHandler {
    void onMessage(pollnet::TcpConnection<>& conn, const TickMsg& tick) {
        // 保证拿到完整的 1 条 TickMsg！回发也只需传入结构体：
        TickMsg ack{tick.seq, tick.price_x100 + 1};
        (void)conn.sendParts(ack);
    }
};

int main() {
    pollnet::TcpServer<> server;
    (void)server.listen({.host = "127.0.0.1", .port = 9002});

    TickHandler inner;
    auto framed = pollnet::makeFixedFrameHandler<TickMsg>(inner);
    while (true) server.poll(framed);
}
// 对端发送方只需写：client.sendParts(TickMsg{1, 10050});
```

---

### 场景 5：TCP “包头长度 + 变长包体” 协议收发（最常用金融/网关协议）

- **适用**：`[MsgHeader | 变长 JSON/Protobuf/二进制 Body]` 协议，且突发发送不允许被踢断线
- **参考完整示例**：[examples/framer_demo.cpp](../examples/framer_demo.cpp)（运行 `./build/framer_demo length`）

```cpp
#include <string_view>
#include "pollnet/socket.h"

struct MsgHdr { uint16_t type_be; uint32_t body_len_be; };
using ProtoServer = pollnet::TcpServer<pollnet::EmptyUserData, 4096, 64, 65536>;

struct ProtoHandler {
    void onMessage(ProtoServer::Conn& conn, const MsgHdr& hdr, std::span<const uint8_t> body) {
        // 在这里直接读取 body，并用 sendParts 把“新包头 + 新包体”零拷贝合发出去：
        std::string_view text{reinterpret_cast<const char*>(body.data()), body.size()};
        MsgHdr resp_hdr{hdr.type_be, htonl(static_cast<uint32_t>(text.size()))};
        (void)conn.sendParts(resp_hdr, text);
    }
};

int main() {
    ProtoServer server;
    (void)server.listen({.host = "127.0.0.1", .port = 9003});

    ProtoHandler inner;
    auto framed = pollnet::makeLengthPrefixedHandler<MsgHdr>(
        [](const MsgHdr& h) { return ntohl(h.body_len_be); }, inner);
    while (true) server.poll(framed);
}
// 对端客户端发送代码：
// std::string_view payload = "ORDER_NEW";
// MsgHdr hdr{htons(1), htonl(static_cast<uint32_t>(payload.size()))};
// (void)client.sendParts(hdr, payload);
```

---

### 场景 6：TCP 分隔符文本行协议（`\n` / `\r\n` / JSONL / 类 FIX）

- **参考完整示例**：[examples/framer_demo.cpp](../examples/framer_demo.cpp)（运行 `./build/framer_demo delimiter`）

```cpp
#include <string_view>
#include "pollnet/socket.h"

struct LineHandler {
    void onMessage(pollnet::TcpConnection<>& conn, std::span<const uint8_t> frame) {
        std::string_view line{reinterpret_cast<const char*>(frame.data()), frame.size()};
        if (line == "PING") (void)conn.sendParts(std::string_view{"PONG\r\n"});
    }
};

int main() {
    pollnet::TcpServer<> server;
    (void)server.listen({.host = "127.0.0.1", .port = 9004});

    LineHandler inner;
    auto framed = pollnet::makeDelimiterHandler("\r\n", inner);
    while (true) server.poll(framed);
}
```

---

### 场景 7：UDP 单播收发与 POD 结构体直发直收

- **参考完整示例**：[examples/udp_server.cpp](../examples/udp_server.cpp) | [examples/udp_client.cpp](../examples/udp_client.cpp)

```cpp
#include "pollnet/socket.h"

struct Packet { uint32_t seq; uint64_t val; };

// 接收方：
pollnet::UdpSocket<1500> rx;
(void)rx.open({.bind_ip = "0.0.0.0", .bind_port = 9100});
// 方式 A（任意字节回显）：rx.recvFrom([&](auto data, const pollnet::Endpoint& from) { (void)rx.sendTo(data, from); });
// 方式 B（直接解码定长结构体）：
(void)rx.recvStruct<Packet>([](const Packet& pkt, const pollnet::Endpoint& from) { /* 处理 pkt */ });

// 发送方：
pollnet::UdpSocket<1500> tx;
(void)tx.open({.bind_ip = "0.0.0.0", .bind_port = 0, .dest_ip = "127.0.0.1", .dest_port = 9100});
(void)tx.sendStruct(Packet{1, 42});
```

---

### 场景 8：UDP 组播接收 + 高吞吐批量收发（`recvmmsg` / `sendmmsg`）

- **参考完整示例**：[examples/udp_multicast.cpp](../examples/udp_multicast.cpp)（支持 `./build/udp_multicast recv` 与 `./build/udp_multicast send` 对跑）

```cpp
#include "pollnet/socket.h"

pollnet::UdpSocket<2048> mcast_rx;
// 多网卡机器请把 4 个参数中的 mcast_iface 换成实际行情网卡 IP（例如 "10.0.1.5"）
(void)mcast_rx.open(pollnet::UdpOptions::lowLatencyRecv("0.0.0.0", 12345, "239.255.0.1", "0.0.0.0"));

while (true) {
    // 一次系统调用最多批收 16 个包，无堆分配
    size_t cnt = mcast_rx.recvFromBatch<16>([](std::span<const uint8_t> pkt, const pollnet::Endpoint& from) {
        // 逐个处理这批组播包
    });
    (void)cnt;
}
```

---

### 场景 9：同进程 Server + Client 网关代理 / 报单风控路由

- **适用**：进程自己对内开服务收下游多路策略请求，同时对外连着上游交易所（如 OMS / 盘前风控代理）
- **开箱即用可运行示例**：**[examples/gateway_proxy_demo.cpp](../examples/gateway_proxy_demo.cpp)**（直接运行 `./build/gateway_proxy_demo`）

核心套路只需三步（完整防悬空指针 + 拒单回流代码已封装在该示例内，直接照抄）：
1. 下游用 `BasicTcpServer<EventLoopBackend>` 接待多路策略，连接时分配槽位存进 `slots_[slot_id]`，断开时置空；
2. 收到下游报单，检查风控与 `upstream.isConnected()`，打上 `slot_id` 调用 `upstream.sendParts(order)`；
3. 用 `makePollGroup` 把 `downstream` 与 `upstream` 放进一条线程协同步进，上游成交回报携带 `slot_id` 经 `slots_[slot_id]->sendParts(exec)` 精准回传。

---

### 场景 10：高频策略单线程闭环（A/B 双路行情去重 + 收包打点 + TSC 时钟 + 心跳）

- **适用**：实盘低延迟行情处理与报单策略主线程
- **开箱即用可运行示例**：**[examples/hft_strategy_demo.cpp](../examples/hft_strategy_demo.cpp)**（直接运行 `./build/hft_strategy_demo`）

```cpp
#include "pollnet/hft.h"

pollnet::TscClock tsc;
tsc.calibrate();  // 开盘启动时标定一次，后续 nowNs() 纯用户态零系统调用

pollnet::FeedArbiter<uint64_t> arbiter{1};
pollnet::HeartbeatTracker hb{std::chrono::seconds{1}, std::chrono::seconds{3}, /*max_missed=*/3};

// 打开 A/B 行情口并开启 Linux 内核级 SO_TIMESTAMPNS
pollnet::UdpSocket<1500> feed_a, feed_b;
auto opts_a = pollnet::UdpOptions::lowLatencyRecv("0.0.0.0", 12001, "239.1.1.1", "0.0.0.0");
opts_a.enable_rx_timestamp = true;
(void)feed_a.open(opts_a);
// feed_b 同理...

auto on_feed_a = [&](std::span<const uint8_t> pkt, const pollnet::Endpoint&, int64_t rx_ns) {
    // 提取 seq 后送入 arbiter.onPacket(0, seq)：
    // Accept / Gap -> 触发策略计算并发报单；Duplicate -> 另一路先到了，直接丢弃！
};
auto on_feed_b = [&](std::span<const uint8_t> pkt, const pollnet::Endpoint&, int64_t rx_ns) { /* arbiter.onPacket(1, seq) */ };

pollnet::BasicTcpClient<pollnet::BusyPollBackend, pollnet::EmptyUserData, 4096, 65536> order_cli;
// 一行把全部通道折进同一个单核循环：
auto pg = pollnet::makePollGroup(tsc,
                                 pollnet::bindChannel(feed_a, on_feed_a),
                                 pollnet::bindChannel(feed_b, on_feed_b),
                                 pollnet::bindChannel(order_cli, order_handler));
// pg.run(running, /*pin_cpu=*/2);
```

---

### 场景 11：不依赖真实网络跑测试、回放历史数据、或一行切换后端

- **参考完整单测**：[tests/test_memory.cpp](../tests/test_memory.cpp) | [examples/hft_strategy_demo.cpp](../examples/hft_strategy_demo.cpp)

```cpp
#include "pollnet/memory.h"

// ★ 技巧 1：写代码时把策略类模板化为 <typename Backend>，一行切换测试/网关/实盘：
// 实盘用：pollnet::BusyPollBackend | 网关用：pollnet::EventLoopBackend | 无网单测用：pollnet::MemoryBackend
using TestServer = pollnet::BasicTcpServer<pollnet::MemoryBackend, pollnet::EmptyUserData, 1024, 8, 4096>;
using TestClient = pollnet::BasicTcpClient<pollnet::MemoryBackend, pollnet::EmptyUserData, 1024, 4096>;

// ★ 技巧 2：如果只是回放历史二进制字节流直接测你的 Handler，连 Server/Client 都不用建：
pollnet::MemoryConnection<pollnet::EmptyUserData, 4096, 1024> conn;
conn.open(/*now=*/0);
(void)conn.feedIncoming(historical_bytes_chunk_1);  // 注入半包历史数据
conn.poll(my_framed_handler, /*now=*/1000);         // 推进虚拟时钟执行逻辑
```

---

## 四、新人记住这 3 条避坑口诀就行

1. **`onData` 消费了多少字节就返回多少**：不能返回超过 `data.size()` 的值（否则框架会立即断开连接保护内存安全）。
2. **协议最长单帧一定要小于 `RecvBufSize`**：默认 `RecvBufSize = 4096`；如果你的单条消息有 8KB，记得在模板参数把第 2 个参数放大，并建议把第 4 个参数 `SendBufSize` 设成 `65536` 抗发送突发拥塞。
3. **非阻塞写了要看返回值、拆帧器别保存局部短命 `span`**：`sendParts` / `writeNonblock` 返回 `false` 代表没发成；`onMessage` 传给你的 `std::span` 仅在本次函数返回前有效，要跨包保留请立刻拷贝成自己的结构体。

---

> 想进一步搞懂低延迟金融业务背景或底层设计思想，可按需翻阅 **[完整分章文档目录](README.md)**。
