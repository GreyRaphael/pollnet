# 第 9 章：网络与通信组件技术选型指南

在实际量化交易、金融系统与高性能后台研发中，**不存在“一个库打天下”的银弹**。同一套系统里，不同链路对“延迟、协议标准、公网加密、多语言、断线可靠性、并发数”的诉求完全不同。

本章基于主流通信组件的设计模型与真实能力边界，给出以下四大技术路线的**客观对比、适用场景、核心优缺点与分层混用建议**：
1. **`ZeroMQ (libzmq)`**
2. **改进版 `tcpshm`（支持 TCP 模式也支持 SHM 共享内存模式，基于 MengRao/tcpshm 架构体系）**
3. **当前改进版 `pollnet`（本项目）**
4. **通用异步网络库（`libhv` / `libuv` / `Boost.Asio` / `Boost.Beast`）**

---

## 9.1 全景横向对比矩阵

| 对比维度 | **ZeroMQ (`libzmq`)** | **改进版 `tcpshm` (TCP + SHM)** | **当前改进版 `pollnet`** | **通用网络库 (`libhv` / `libuv` / `Asio+Beast`)** |
| :--- | :--- | :--- | :--- | :--- |
| **核心定位** | 跨语言多模式异步消息队列 | 双模（SHM+TCP）极低延迟持久化可靠消息队列 | 零堆分配 C++20 传输层 + HFT 扩展原语 | 全能型通用网络事件循环 / 应用层协议栈 |
| **底层传输协议** | **私有 ZMTP**（含 handshake/framing；`ZMQ_STREAM` 为裸 TCP 适配） | **SHM 共享内存**（同机）/ **私有 TCP+Seq/Ack**（跨机） | **标准裸 TCP / UDP / 组播**（直通标准协议） | **标准 TCP / UDP / HTTP / WebSocket / TLS** |
| **参考延迟量级** | 十数 ~ 数十微秒级（经由 I/O 线程 + 帧封装） | SHM 约亚微秒级（官方基准约 ~0.34 μs）；TCP 本机约 ~8.8 μs（含 Seq/Ack 队列） | 本机 Busy-Poll 单连接 p50 5.9 μs；64 连接 Epoll avg 7.3 μs（见本库 Benchmark） | 十数微秒 ~ 亚毫秒级（含事件/协程调度与 TLS 开销） |
| **线程与驱动模型** | **库内置后台 `ZMQ_IO_THREADS` 线程池** | **无后台线程**，调用方主动忙轮询（可同核共驱） | **无后台线程**，调用方主动轮询 / `epoll`（支持与 `tcpshm` 单核共驱） | 库接管 EventLoop / Proactor 线程或协程调度 |
| **内存与尾延迟抖动** | 消息/帧内部涉及内存池与堆管理，P99.9 抖动较明显 | **热路径无锁、无异常、零堆分配**，极致稳态尾延迟 | **全程零堆分配**、`Recv/SendBuf` 静态固定、无锁无异常 | 连接/HTTP/协程帧普遍涉及动态内存分配，重业务易出现长尾 |
| **多语言生态** | **极强**（Python / Go / C++ / Node 等原生互连） | 主要是 C++ 原生节点间通信（两端均需接入 `tcpshm`） | C++20 接口（网络线上跑标准 TCP/UDP，可接任何语言写对端） | C/C++ 为主（`libuv` 擅长为脚本语言提供运行时底座） |
| **WebSocket / TLS** | **Draft 扩展 (`ws://`/`wss://`, ZWS 2.0) + CurveZMQ**；不直接等价于通用前端 REST/WS 服务 | 无 | **无内置**（故意不做，保持零依赖零堆分配） | **`libhv` 与 `Asio+Beast` 原生强项**（完整 RFC 6455 + OpenSSL 等） |
| **适用并发规模** | 中高并发消息节点 | **中低连接数**（官方说明约千连接级以上退化、占满轮询核） | Busy-Poll 适合少连接极速热路径；`EventLoop` 适合数十~数千内网连接 | **数千至十万级并发**与公网长连接服务 |

---

## 9.2 四类方案逐一深度剖析

### 一、ZeroMQ (`libzmq`)

#### 架构特点
`libzmq` 是一个消息中间件形态的传输库（无独立 Broker，嵌入进程内运行），提供 `PUB/SUB`、`PUSH/PULL`、`REQ/REP`、`ROUTER/DEALER` 等消息模式。库内部维护全局上下文 **`ZMQ_IO_THREADS`**（默认 1 个后台 I/O 线程跑 `epoll`/`kqueue`/`poll`），业务线程通过内存管道/无锁队列向 I/O 线程收发完整“消息帧”，底层网络走自有的 **ZMTP (ZeroMQ Message Transport Protocol)** 协议。

#### 核心优点
- **跨语言多模式协作极快**：Python 算法研究进程、Go 监控与 C++ 服务之间无需各自写粘包拆包状态机，直接用标准模式就能通，支持多路聚合扇入/扇出。
- **自动重连与高水位流控（HWM）**：内建断线退避重连与 `ZMQ_SNDHWM` / `ZMQ_RCVHWM` 队列流控上限。

#### 缺点、局限与真实踩坑点
1. **不能直接对接标准外部 TCP/交易所接口**：`tcp://` 默认走 ZMTP 握手封装；虽然存在 `ZMQ_STREAM` 用于原始 TCP 适配，但使用时不仅失去 ZMQ 核心消息模式优势，还要求业务手拼路由 `identity` 帧，反而比直接用 `pollnet` 更别扭。
2. **WebSocket / TLS 并不能替代 `libhv` / `Beast`**：
   - `libzmq` 里的 `ws://` / `wss://`（ZWS 2.0 / RFC 45）目前属 Draft API 且要求构建时开启对应特性，**帧负载内嵌的是 ZeroMQ 的消息/信封语义（如首字节 `MORE` 标志）**，并不是面向浏览器 JSON/REST 的通用 Web 服务框架；
   - ZeroMQ 主力原生加密协议是 **CurveZMQ**，标准公网客户端、浏览器和外部 API 网关并不通用。
3. **黑盒队列与 Slow Joiner 对实盘交易有致命风险**：
   - `PUB/SUB` 模式存在经典的 **Slow Joiner（慢加入丢首包）** 问题；
   - 更关键的是发送侧队列与静音机制：对端断网瞬间，业务层调用 `send` 仍可能把消息悄悄压入本地排队队列（直至 HWM），等网络恢复突然把几秒前过期价格的报单发给交易所，造成严重实盘事故——而交易报单口必须像 `pollnet` 一样显式立刻感知 `onDisconnect` 并拒单/撤单。
4. **后台 I/O 线程跳转开销**：业务线程 → I/O 线程 → 内核系统调用的多段接力与内存生命周期管理，使其无法提供 HFT 所需的亚微秒或极低 P99.9 抖动控制。

#### 选型结论
- **最适合**：非热路径的内部跨语言数据管道（如 Python 离线策略回测/研究服务 ↔ C++ 数据网关/日志监控收集）。
- **不适合**：交易所报单/组播行情入口、同机亚微秒核内撮合、公网面向前端浏览器的标准 HTTP/WSS 接入。

---

### 二、改进版 `tcpshm`（支持 TCP 模式与 SHM 共享内存模式）

#### 架构特点
基于 `MengRao/tcpshm` 架构体系（及其工程改良版），`tcpshm` 定位为**面向连接、具备持久/可重传语义的极低延迟 IPC 与内部消息框架**。它完全 Header-Only、无后台线程、无锁无异常、通过统一队列接口（如 `Alloc` / `Push` / `Front` / `Pop`）屏蔽底层差异：
- **SHM 模式**：同一物理机内进程间通过映射同一块共享内存环形队列通信，彻底绕开内核协议栈与系统调用，实现 **亚微秒级 RTT（参考基准约 ~0.34 μs）**；
- **TCP 模式**：跨机器节点之间在 TCP 上封装了 **应用层序号（Seq）+ 显式确认（Ack）** 机制。已发送但尚未被对端确认的消息保存在队列中；即使中途网络闪断重连，也能自动断点重传续接，不丢失任何在途内部状态。

#### 核心优点
- **同机延迟天花板**：SHM 模式下任何走内核态的 TCP（哪怕本地 loopback 也约 5~6 μs）都无法与之竞争。
- **双模无缝且“不断线丢状态”**：内部节点迁移到同机跑 SHM、分机部署切 TCP，甚至进程重启/网络闪断重连时，在途消息不丢失，极适合“内部撮合引擎 ↔ 事前风控 ↔ 核心订单状态机”这类容不得半条消息丢失的内部链路。
- **同样是调用方驱动忙轮询**：可以与 `pollnet` 一样把线程绑死在单核，**毫无锁地直接放进同一条主循环中交替轮询**。

#### 缺点与边界限制
1. **私有协议绑定双端，无法接第三方外部接口**：交易所、期货/券商柜台提供的 TCP Binary / FIX 接口与 UDP 组播行情根本不会跑 `tcpshm` 私有 Seq/Ack 头部协议。
2. **连接规模与 CPU 代价**：纯忙轮询会 100% 占满所属逻辑核，并发连接数通常只适合几十条关键链路（连接数达千级时轮询扫描显著退化）；此外单连接通常约束只能由其轮询所属线程写入。
3. **跨平台与基础载荷约束**：核心共享内存与极致优化重点针对 Linux 生产环境，且原版默认帧长头部为 `uint16_t` 等紧凑字段（通常需团队像你的改良版一样针对自身业务补充工程特性）。

#### 选型结论
- **最适合**：同机超低延迟核心通信（撮合 / 订单簿分发 / 内部风控核内总线），以及两头完全由己方掌控的跨机可靠内部专线。
- **不适合**：对接任意第三方标准 TCP/UDP 外部设备、多语言客户端或公网连接。

---

### 三、当前改进版 `pollnet`（本项目）

#### 架构特点
在保留原版 MengRao `pollnet` 极简轮询理念之上，当前 C++20 改进版进化为**兼具极致热路径、多连接网关能力与可测性的传输层底座**：
- **标准裸传输协议全覆盖**：标准 `TcpClient` / `TcpServer`、统一 `UdpSocket`（单播 / Connected UDP / 组播 / `sendmmsg` & `recvmmsg` 批量收发 / Linux `SO_TIMESTAMPNS` 收包打点）；
- **双执行后端 + 内存回放一行切换**（`backend.h` + `memory.h`）：
  - `BusyPollBackend`：单连接 64B RTT p50 **5.9 μs**，适合 1~8 条核心通道抢极限尾延迟；
  - `EventLoopBackend`（Linux `epoll` / Windows `WSAPoll`）：64 并发下平均 **7.3 μs** 且可低 CPU 休眠，支持千连接以内的多用户登录分发网关；
  - `MemoryBackend` / `MemoryConnection`：零 Socket 注入历史字节流回放、`EAGAIN` 部分写背压模拟、虚拟时间推进单元测试；
- **HFT 扩展能力**（`hft.h`）：`TscClock` 用户态时钟、`PollGroup` 单时钟折叠多通道、`FeedArbiter` A/B 双路行情仲裁、`HeartbeatTracker` 心跳状态机，外加三大无状态零拷贝拆帧器与 `SendBufSize` 静态发送环。
- **Linux + Windows 原生一致 + `-fno-exceptions` 兼容**，与 `tcpshm` 完美兼容同单核合驱。

#### 缺点与边界限制
- **不支持 SHM 共享内存**：同机内部通信延迟不如 `tcpshm`（5.9 μs vs 0.34 μs）。
- **不内置应用层重型协议（TLS / HTTP / WebSocket）**：公网暴露面或浏览器接入需前置 Nginx/Envoy 或改用通用网络库。
- **静态编译期容量池**：`MaxConns` 与 `RecvBufSize`/`SendBufSize` 固定大小，不适合十万级不可预测动态连接或数百 MB 巨帧。

#### 选型结论
- **最适合**：跨机接入交易所/柜台标准 TCP & A/B 组播行情、内网多用户二进制网关（含 Protobuf/FlatBuffers 路由）、需要与 `tcpshm` 跑在同一热核主循环内的外部网卡层，以及策略离线回测/CI 确定性回放。

---

### 四、通用网络库家族（`libhv` / `libuv` / `Boost.Asio` / `Boost.Beast`）

这四者在 C/C++ 后端工程中名气最大，但各自定位并不相同：

| 库名 | 设计模型与语言 | 原生协议栈 (HTTP / WS / TLS) | 核心长板 | 主要短板与取舍 |
| :--- | :--- | :--- | :--- | :--- |
| **`libhv`** (`ithewei/libhv`) | Reactor (`epoll`/`kqueue`/`IOCP`/`wepoll`)，C/C++ API 极其友好 | **开箱全家桶**：内置 HTTP/1 & HTTP/2、WebSocket、MQTT、Redis、KCP、**多 TLS 后端** (OpenSSL/mbedTLS/WinTLS) | 国内企业/物联网/内部平台开发速度极快，不用自己拼 HTTP 解析器与 TLS 握手 | 热路径伴随事件抽象与堆分配；不是零堆/微秒忙轮询设计 |
| **`libuv`** (`libuv/libuv`) | Reactor (`epoll`/`kqueue`/`IOCP`)，纯 C 语言（Node.js 底座） | **无内置**（仅裸 TCP/UDP/Pipe，需自行整合 llhttp/OpenSSL） | **跨平台异步文件 I/O (`uv_fs_*`)、子进程/管道 IPC 极其强悍**，多语言绑定生态稳 | Handle/Request 回调与缓冲管理偏 C 繁琐风格；写 Web 服务仍要自己接协议栈 |
| **`Boost.Asio`** | Proactor（Windows 原生 IOCP，Linux `epoll` 模拟），现代 C++ | DNS/TCP/UDP/SSL (`asio::ssl::stream`)；HTTP/WS 交由 `Beast` | **C++20 无栈协程 (`co_await`)** 写复杂异步状态机优雅可读，生态最稳健 | 模板编译慢、学习曲线陡；协程帧管理与通用 `io_context` 调度带来微秒级尾部开销 |
| **`Boost.Beast`** | 基于 `Boost.Asio` 的纯头文件协议库 | 专注 **HTTP/1 与 RFC 6455 WebSocket** 底层协议原语 | 高度精细的内存/分片可控性，与 Asio 协程和 `ssl::stream` 无缝组合 | **不是开箱即用高层框架**，路由/超时/连接管理仍需大量样板代码 |

#### 通用网络库家族总结
- **最适合**：面向公网的服务端、必须支持 **HTTPS / `wss://` (TLS 1.2/1.3)** 的 Web 交易监控台、复杂业务 API 网关（需查异步数据库/Redis）、十万级高并发通用服务端。
- **不适合**：量化交易 Tick-to-Trade 策略核内部通信、A/B 组播微秒级仲裁、必须消除堆分配与背景线程跳转延迟的场景。

---

## 9.3 成熟系统的“各司其职”分层架构范式

真正稳定且性能顶尖的生产系统，通常按 **“物理距离 + 协议边界”** 让四类工具各守其职，而不是强迫同一个库干所有脏活：

```mermaid
flowchart TB
    subgraph EXT["外部交易网络 (跨物理机标准协议)"]
        EX_MD["交易所 A/B 组播行情"] -->|"UDP + SO_TIMESTAMPNS"| PN
        EX_OE["交易所 / 柜台报单 TCP 口"] <-->|"TCP Binary / FIX + HeartbeatTracker"| PN
    end

    subgraph CORE["超低延迟交易热区 (同机独占绑核 + 零堆分配)"]
        PN["pollnet (PollGroup + TscClock)\n外部标准网卡收发与拆帧"] <-->|"同单核主循环交替 poll() 零锁调用"| SHM["改进版 tcpshm (SHM 模式)\n撮合 / 订单簿 / 风控亚微秒队列"]
    end

    subgraph MID["非热路径跨语言研究与控制面"]
        SHM -.->|"跨核异步旁路转发"| ZMQ["ZeroMQ (libzmq)\nPython 因子/研究/监控指标分发"]
        SHM -.->|"内网聚合指令/状态上报"| HV["libhv 或 Asio+Beast\n用户认证 · 管理 REST API · Web 前端 wss://"]
    end

    WEB["交易员浏览器 / 运维控制台 / 公网接入端"] <-->|"HTTPS / wss:// (TLS)"| HV
```

---

## 9.4 30 秒技术选型决策树

团队拿到一个新需求时，按下面四个问题依次排查即可立刻定案：

```mermaid
flowchart TD
    Q1{"是否需要公网 HTTPS / wss:// TLS\n或完整 HTTP REST 服务?"}
    Q1 -->|"是"| ANS1["选通用库: libhv (快速开发)\n或 Boost.Asio + Beast + C++20 协程 (深度定制)"]
    Q1 -->|"否"| Q2{"通信双方是否在同台物理机,\n且己方可控两端代码并要求亚微秒级?"}
    Q2 -->|"是"| ANS2["选改进版 tcpshm (SHM 模式)\n跨机且双方可控求断线不丢消息可选其 TCP 模式"]
    Q2 -->|"否"| Q3{"是否主要是 Python 等跨语言内部协作,\n且可接受十数~数十微秒延迟?"}
    Q3 -->|"是"| ANS3["选 ZeroMQ (libzmq) 或 gRPC"]
    Q3 -->|"否 (标准 TCP/UDP/组播 跨机低延迟\n或与 tcpshm 同核合驱 / 离线字节流回测)"| ANS4["选当前改进版 pollnet\n核心热核用 BusyPoll, 多并发内网网关用 EventLoop"]
```

---

## 延伸阅读

- 查看具体怎么把 `pollnet` 用在 11 种日常开发与高频场景中：**[00 · 新人场景速查手册](00-quickstart-cookbook.md)**。
- 查看 `pollnet` 为何刻意保持“只做纯传输 + 无状态拆帧”的设计思想：**[第 8 章：pollnet 核心设计思想与架构权衡](08-design-philosophy.md)**。
