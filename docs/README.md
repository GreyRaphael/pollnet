# pollnet 文档中心

欢迎阅读 **pollnet** 开发手册！本系列文档按 **“由浅入深、场景驱动”** 的方式编写，既能帮助新入职的同事在 30 分钟内写出高性能 TCP/UDP 服务，也详细拆解了 **高频交易（HFT）与低延迟金融基础设施** 背后的业务语义与工程实践。

---

## 一、六层模块化架构总览

`pollnet` 采用纯 Header-Only（无 `.cpp`、零第三方依赖）、零堆分配的 C++20 模块化设计：

```mermaid
flowchart TB
    subgraph L1["核心基础层 (后端无关)"]
        CORE["include/pollnet/core.h\nEndpoint · pinThread · IoSlice · Options · Concepts · 3种拆帧器"]
    end

    subgraph L2["网络与执行后端层"]
        SOCK["include/pollnet/socket.h\nTcpClient · TcpServer · UdpSocket · SO_TIMESTAMPNS · sendmmsg/recvmmsg"]
        EV["include/pollnet/eventloop.h\nEventLoopTcpServer (Linux epoll / Windows WSAPoll / poll)"]
        MEM["include/pollnet/memory.h\nMemoryConnection · MemoryTcpServer/Client (纯内存确定性回放)"]
    end

    subgraph L3["策略外观层 (一行切换后端)"]
        BACK["include/pollnet/backend.h\nBasicTcpServer · BasicTcpClient"]
    end

    subgraph L4["高频交易扩展层"]
        HFT["include/pollnet/hft.h\nTscClock · PollGroup · FeedArbiter · HeartbeatTracker"]
    end

    CORE --> SOCK
    SOCK --> EV
    EV --> BACK
    BACK --> HFT
    BACK --> MEM
```

---

## 二、分章节阅读导航

> **刚入职只想快速查代码直接用？** 请直接先看 **[00 · 新人场景速查手册（11 大场景复制即用 Cookbook）](00-quickstart-cookbook.md)**，无需研究底层原理！

| 章节 | 难度 | 核心内容 | 对应代码与示例 |
| :--- | :--- | :--- | :--- |
| **[00 · 新人场景速查手册（复制即用）](00-quickstart-cookbook.md)** | 速查 | **按“我要做什么”直接复制即用代码模板**，覆盖全部 11 种基础与高级场景 | 对应全仓库全部 `examples/*.cpp` |
| **[第 1 章：快速上手与核心设计理念](01-getting-started.md)** | 入门 | 环境要求、两种集成方式、5 分钟跑通 **Echo Server + 配对 Client**、零堆分配与编译期 `Concepts` | [core.h](../include/pollnet/core.h), [README.md](../README.md) |
| **[第 2 章：TCP 编程基础与生产实践](02-tcp-basics.md)** | 基础 | 模板参数、`UserData` 绑定、`Options` 调优、`sendParts`/`SendBufSize` 背压与 **Server/Client 时序协同及断线重连** | [tcp_server.cpp](../examples/tcp_server.cpp), [tcp_client.cpp](../examples/tcp_client.cpp) |
| **[第 3 章：UDP、组播与内核批量收发](03-udp-and-multicast.md)** | 基础 | 单播与 Connected UDP、组播加入、结构体直发、Linux `sendmmsg`/`recvmmsg`、`SO_TIMESTAMPNS` 收包打点 | [udp_server.cpp](../examples/udp_server.cpp), [udp_client.cpp](../examples/udp_client.cpp), [udp_multicast.cpp](../examples/udp_multicast.cpp) |
| **[第 4 章：协议拆帧器与零拷贝解析](04-framing-protocols.md)** | 进阶 | 粘包/半包本质、三大拆帧器（定长/长度头/分隔符）、**Client 发包与 Server 拆帧双端对称配对**、`HandlerForwarder` | [framer_demo.cpp](../examples/framer_demo.cpp) |
| **[第 5 章：执行后端对比与一行切换架构](05-backends-and-architecture.md)** | 进阶 | Busy-Poll vs EventLoop 延迟对比、`BasicTcpServer/Client<Backend>` 切换、**同进程 Server+Client 报单风控网关代理** | [eventloop_tcp_server.cpp](../examples/eventloop_tcp_server.cpp), [backend.h](../include/pollnet/backend.h) |
| **[第 6 章：HFT 高频交易金融场景实战指南](06-hft-financial-guide.md)** | 高级 | **零基础普及金融交易链路（Tick-to-Trade）**：A/B 冗余行情仲裁、全链路打点归因、单核多通道、报单保活 | [hft_strategy_demo.cpp](../examples/hft_strategy_demo.cpp), [hft.h](../include/pollnet/hft.h) |
| **[第 7 章：纯内存确定性回放、回测与单元测试](07-memory-replay-and-testing.md)** | 高级 | 历史流注入、`EAGAIN` 模拟、虚拟时钟超时、**`MemoryBackend` 全双工 Server+Client 完整单测模板** | [test_memory.cpp](../tests/test_memory.cpp), [memory.h](../include/pollnet/memory.h) |
| **[第 8 章：pollnet 核心设计思想与架构权衡](08-design-philosophy.md)** | 架构 | 配多张 **Mermaid 架构图与状态机** 深度剖析调用方轮询、零堆内存布局、静态多态、背压不变量、**无状态拆帧器设计** 与选型取舍 | [backend.h](../include/pollnet/backend.h), [core.h](../include/pollnet/core.h) |
| **[第 9 章：网络与通信组件技术选型指南](09-tech-selection-guide.md)** | 选型 | **横向深度对比 ZeroMQ、改进版 `tcpshm`、`pollnet`、`libhv`/`libuv`/`Asio`/`Beast`** 适用边界、踩坑与分层架构 | 30 秒选型决策树 & 分层架构图 |

---

## 三、按角色推荐学习路线

### 路线 A：刚入职的工程/开发新人（10 分钟直接写业务 / 30 分钟建立系统认知）
0. **最快上手（推荐首看）**：打开 **[新人场景速查手册](00-quickstart-cookbook.md)**，按表格定位你负责的模块场景，直接复制模板并对照跑通对应 `examples/` 程序。
1. 想进一步理解原理时，看 [第 1 章：快速上手与核心设计理念](01-getting-started.md) 与 [第 8 章：设计思想](08-design-philosophy.md) 建立全局心智模型。
2. 精读 [第 2 章：TCP 编程基础与生产实践](02-tcp-basics.md)（重点看 2.6 节双端时序协同）和 [第 4 章：协议拆帧器与零拷贝解析](04-framing-protocols.md)（重点看 4.5 节双端对称发包与拆帧）。
3. 想要理解我们团队所在的低延迟金融领域业务，接着读 [第 6 章：HFT 高频交易金融场景实战指南](06-hft-financial-guide.md) 的前半部分“交易系统全景科普”。

### 路线 B：后端服务 / 行情转发与风控网关开发者
1. [第 1 章](01-getting-started.md) → [第 2 章](02-tcp-basics.md) → [第 5 章：执行后端对比与一行切换架构](05-backends-and-architecture.md)（重点看 `EventLoopTcpServer` 以及 5.4 节“同进程 Server + Client 报单风控代理”架构）。
2. 如涉及组播行情订阅转发，补充阅读 [第 3 章：UDP、组播与内核批量收发](03-udp-and-multicast.md)。

### 路线 C：策略引擎 / 极低延迟行情研发
1. 快速浏览 [第 2 章](02-tcp-basics.md) 和 [第 3 章](03-udp-and-multicast.md) 的 `lowLatency*` 预设与 `SO_TIMESTAMPNS`。
2. 精读 [第 5 章](05-backends-and-architecture.md) + [第 6 章](06-hft-financial-guide.md) + [第 7 章：纯内存确定性回放、回测与单元测试](07-memory-replay-and-testing.md)，掌握“同一份策略代码同时跑 `BusyPollBackend` 实盘与 `MemoryBackend` 历史流回测”的工程范式，并用 [第 8 章](08-design-philosophy.md) 校验性能边界。

---

## 四、“我要做什么？”速查表

| 需求场景 | 推荐组件 / API | 所在头文件 | 详述章节 |
| :--- | :--- | :--- | :--- |
| 写一对联调可运行的 TCP Client 与 Server | `TcpClient` + `TcpServer` + `lowLatency` | `pollnet/socket.h` | [第 1 章](01-getting-started.md), [第 2 章](02-tcp-basics.md) |
| 支撑上百个连接且不希望 CPU 空转 100% | `EventLoopTcpServer` | `pollnet/eventloop.h` | [第 5 章](05-backends-and-architecture.md) |
| 在同一进程用 Server 接策略 + 用 Client 连交易所做风控路由 | `BasicTcpServer` + `BasicTcpClient` + `PollGroup` | `pollnet/backend.h` | [第 5 章 5.4 节](05-backends-and-architecture.md#54-进阶架构实战同进程-server--client-协同多策略报单风控网关--oms-代理) |
| 发小包同时把包头和包体发出去，避免两次系统调用或拷贝 | `conn.sendParts(hdr, body)` | `pollnet/socket.h` | [第 2 章](02-tcp-basics.md) |
| 处理 TCP 粘包与半包，不想自己维护偏移量 | `FixedFrameHandler` / `LengthPrefixedHandler` / `DelimiterFrameHandler` | `pollnet/core.h` | [第 4 章](04-framing-protocols.md) |
| 加入 UDP 组播并批量收包 | `UdpSocket::open` + `recvFromBatch<16>` | `pollnet/socket.h` | [第 3 章](03-udp-and-multicast.md) |
| 测量报文进网卡/内核那一刻的精准时间 | `UdpOptions{.enable_rx_timestamp = true}` + `recvWithTimestamp` | `pollnet/socket.h` | [第 3 章](03-udp-and-multicast.md), [第 6 章](06-hft-financial-guide.md) |
| 策略主循环同时驱动行情与多个报单口且避免重复获取时间 | `TscClock` + `PollGroup` | `pollnet/hft.h` | [第 6 章](06-hft-financial-guide.md) |
| 接入交易所 A/B 双路冗余行情，自动去重和监测丢包 | `FeedArbiter<uint64_t>` | `pollnet/hft.h` | [第 6 章](06-hft-financial-guide.md) |
| 给长连接做零分配心跳保活和断线判定 | `HeartbeatTracker` | `pollnet/hft.h` | [第 6 章](06-hft-financial-guide.md) |
| 不启真实 Socket，喂入历史二进制流做策略单测与回放 | `MemoryConnection` / `BasicTcpServer<MemoryBackend>` | `pollnet/memory.h` | [第 7 章](07-memory-replay-and-testing.md) |
| 了解为什么这样设计（图解状态机、零堆布局与选型边界） | 设计思想总览与取舍表 | — | [第 8 章](08-design-philosophy.md) |
| 判断该项目该选 `pollnet`、`tcpshm`、`zmq` 还是 `libhv`/`Asio` | 4 类通信组件横向选型与分层搭配 | — | [第 9 章](09-tech-selection-guide.md) |
