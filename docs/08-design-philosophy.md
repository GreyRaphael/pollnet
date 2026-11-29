# 第 8 章：pollnet 核心设计思想与架构权衡

前面 7 章围绕“怎么使用各个模块”展开，本章从架构设计者视角还原 **pollnet 为什么设计成今天这样**，以及背后的六大核心设计思想与架构权衡，帮助团队在选型、扩展或二次开发时守住系统的性能边界。

---

## 设计思想 1：把控制权完全交给调用方（Caller-Driven Polling）

传统通用异步网络库（如 `libuv`、`libhv`、`Boost.Asio`）通常由库内部持有工作线程和事件循环（调用 `loop.run()` 后控制权交由库接管），业务事件通过线程池或异步任务投递回来。而 **在低延迟系统里，“线程由谁控制、消息跨核投递几次”直接决定尾延迟下限**：

```mermaid
flowchart LR
    subgraph TRAD["传统通用异步库模式"]
        T1["IO 线程 epoll_wait 唤醒"] -->|"跨线程无锁/互斥队列"| T2["工作线程唤醒并加锁取任务"]
        T2 -->|"堆内存 Task 对象传递"| T3["业务逻辑执行"]
        T3 -->|"二次投递回 IO 线程"| T4["最终 write 发送"]
    end

    subgraph POLL["pollnet 调用方主导模式"]
        P1["单核独占线程主循环"] --> P2["PollGroup::pollOnce() 读一次时钟"]
        P2 --> P3["直接 inline 轮询并回调 onData/onMessage"]
        P3 --> P4["同调用栈直接 conn.sendParts(...) 发出"]
    end
```

### 为什么这样做？
- **控制流透明且零隐藏线程**：`pollnet` 自身**不创建任何后台线程**。什么时候收、先轮询哪路行情还是先轮询哪个交易所报单口、一轮循环多久采一次时间，100% 由你的 `main` 循环决定。
- **消除跨核缓存抖动（Share-Nothing）**：收包、拆包、更新订单簿、策略判断和 TCP 发单在同一个 L1/L2 Cache 热核内按函数调用顺序直接贯穿，零互斥锁、零条件变量唤醒延迟。

---

## 设计思想 2：零堆分配与缓存局部性（Zero Heap Allocation & Cache Locality）

在高频热路径上调用一次 `malloc` / `new`，平均耗时可能只需几十纳秒，但一旦恰好撞上内存分配器页扩缩或锁竞争，就会直接砸出几十微秒的 P99.9 延迟毛刺。

因此 `pollnet` 把整条连接生命周期涉及的**全部数据结构静态嵌入编译器可计算布局的对象中**：

```mermaid
flowchart TB
    SRV["SocketTcpServer [UserData, RecvBufSize, MaxConns, SendBufSize]"]
    SRV --> POOL["conns_data_[MaxConns]: 连续静态内存池"]
    SRV --> IDX["conns_[MaxConns]: O(1) swap-pop 活跃连接指针表"]
    POOL --> CONN["SocketTcpConnection"]
    CONN --> UD["基类混入 UserData: 零哈希表直访业务状态"]
    CONN --> RB["recvbuf_[RecvBufSize]: 惰性紧缩线性缓冲"]
    CONN --> SB["StaticSendBuffer [SendBufSize]: 可选静态环 (0字节空基类消除)"]
```

### 内存设计中的三个精致巧思
1. **惰性紧缩（Lazy Compaction）接收缓冲**：`recvbuf_[RecvBufSize]` 靠一对游标 `head_` / `tail_` 管理。绝大多数定长/小包场景每次 `onData` 消费完，直接 `head_ = tail_ = 0`，**没有任何内存拷贝**；只有出现半包留存且 `head_` 超过半仓（`RecvBufSize / 2`）或触顶时，才做一次极小范围的 `std::memmove`。
2. **连接断开 $O(1)$ 原地交换回收**：`SocketTcpServer` 内部维护 `conns_[0 .. conns_cnt_-1]`，某条连接关闭时只需与最后一个槽位 `swap` 并递减计数，热路径循环永不留“空洞槽位”，遍历缓存完全紧凑。
3. **`[[no_unique_address]]` 零代价可选缓冲**：通过模版特化 `StaticSendBuffer<0>` 配合 C++20 `[[no_unique_address]]`，当用户填默认 `SendBufSize = 0` 时，发送环形缓冲**真实占用 0 字节**；一旦传入正整数（如 `65536`），无需改动上层调用代码即原地开启抗 `EAGAIN` 发送环。

---

## 设计思想 3：C++20 静态多态体系（消灭虚函数与类型擦除开销）

传统库习惯写接口类 `class ITcpCallback { virtual void onData(...) = 0; };` 或 `std::function<void(...)>`，这会阻止编译器把几行短小的业务拆包逻辑内联进网络轮询点。`pollnet` 全面采用 **C++20 Concepts + `if constexpr` + 模板组合**：

```mermaid
flowchart LR
    H["用户业务 Handler\n只需写 onData / onMessage"] -->|"Compiler Concept Check"| FW["拆帧器 HandlerForwarder\n编译期自动转发可选生命周期回调"]
    FW -->|"TcpHandler Concept"| BE["BasicTcpServer [Backend]\n编译期选择 BusyPoll / EventLoop / Memory"]
    BE -->|"PollChannel + ClockSource"| PG["PollGroup\nstd::tuple 存储 + std::apply 折叠展开"]
```

这一分层带来了三项工程红利：
- **最小可用侵入面**：`EchoHandler` 只需要 1 个 `onData`，其余 6 个回调按需定义即可，不存在空虚函数调用开销；
- **多通道 0 虚表组装**：`PollGroup` 用 `std::tuple<Channels...>` 保存异构通道（UDP + TCP Client + TCP Server + 匿名策略 Lambda），每次 `pollOnce()` 通过 `std::apply` 展开为一组顺序内联调用；
- **全库 `-fno-exceptions` Clean**：不依赖异常栈展开表，错误处理通过返回值 + 内联固定长度字符缓冲 `last_error_[128]`（无 `std::string` 堆分配错误拼接）传递。

---

## 设计思想 4：确定性非阻塞状态机与发送背压不变量

网络是不可靠的：对端可能还没启动、可能连接半途拥塞触发内核 `EAGAIN`、可能半开静默失联。`pollnet` 对 **客户端重连状态机** 与 **非阻塞背压写入** 定义了非常严谨、没有模糊地带的行为契约：

### 客户端建连与重连状态机（`TcpClient` / `MemoryTcpClient` 完全同构）

```mermaid
stateDiagram-v2
    [*] --> Disconnected : "connect(opts) 仅校验并存配置"
    Disconnected --> Connecting : "首次 poll() / 满足 retry_interval / allowReconnect()"
    Connecting --> Connected : "握手完成 -> dispatch_connect"
    Connecting --> Disconnected : "被拒或 connect_timeout -> dispatch_connect_failed"
    Connected --> Disconnected : "EOF / error / invalid consumed -> dispatch_disconnect"
    Connected --> Connected : "每次 pollConn(): flush + recv + timeout check"
```

### 非阻塞写入的帧完整性不变量（`writeNonblock`）

在允许部分写入底层内核（比如只写出半条结构体的前 12 字节）时，绝对不能简单返回 `false` 却又不记住剩下字节——否则下一次写入新消息就会彻底打乱整条 TCP 字节流！`pollnet` 通过清晰分支守住这一底线：

```mermaid
flowchart TD
    IN["调用 writeNonblock / sendParts"] --> CHK{"SendBufSize == 0 ?"}
    CHK -->|"是"| RAW0["writeSomeRaw 尝试发全部"]
    RAW0 -->|"全发出"| OK0["返回 true"]
    RAW0 -->|"未发全或遇 EAGAIN"| CLOSE0["立即 close('send buffer full') 并返回 false"]

    CHK -->|"否 (静态环形缓冲开启)"| FLUSH["先尝试 flushSendBuffer() 清老数据"]
    FLUSH --> PEND{"仍有老数据未发完 ?"}
    PEND -->|"是"| FIT1{"新包 <= freeSendBytes() ?"}
    FIT1 -->|"是"| ENQ1["整包追加进环 -> 返回 true"]
    FIT1 -->|"否"| REJ1["未动字节流, 返回 false (不断连, 交由上层限流或降级)"]

    PEND -->|"否 (环已清空)"| RAW1["直接尝试 writeSomeRaw"]
    RAW1 -->|"全部发完"| OK1["返回 true"]
    RAW1 -->|"遇到部分写或 EAGAIN"| FIT2{"剩余字节 <= freeSendBytes() ?"}
    FIT2 -->|"是"| ENQ2["剩余尾部入环 -> 返回 true"]
    FIT2 -->|"否"| PART{"本次已向内核发出 > 0 字节?"}
    PART -->|"0 字节未出"| REJ2["未破坏帧界, 返回 false (不断连)"]
    PART -->|"已发半帧且环溢出"| CLOSE2["close('send buffer full') 防止流错乱, 返回 false"]
```

---

## 设计思想 5：让实盘、网关、回测共享同一套上层策略（同构抽象边界）

很多量化团队写出一套策略后，回测部门重写了一版 Python/C++ 模拟器，风控/测试组又写了一套 Mock 测试桩——三套代码各跑各的，导致“回测赚钱、上线踩雷”。

`pollnet` 通过 **时钟抽象 (`ClockSource`)** 与 **传输后端抽象 (`TcpServerBackend` / `TcpClientBackend`)** 彻底把“业务逻辑”与“时间怎么来 / 字节怎么传”正交解耦：

```mermaid
flowchart TB
    STRAT["业务策略与拆帧器源码 (完全零改动)"]
    STRAT -->|"Backend 策略参数"| B1["BusyPollBackend -> 实盘独占低延迟核"]
    STRAT -->|"Backend 策略参数"| B2["EventLoopBackend -> 百路连接分发网关"]
    STRAT -->|"Backend 策略参数"| B3["MemoryBackend -> 历史逐笔流回放 / CI 无网单测"]

    STRAT -->|"ClockSource + now 参数"| C1["TscClock -> 用户态 RDTSC 热路径无系统调用"]
    STRAT -->|"ClockSource + now 参数"| C2["SteadyClock -> 标准单调时钟"]
    STRAT -->|"ClockSource + now 参数"| C3["Virtual Clock (外部 int64_t now) -> 无需 sleep 秒级验证超时"]
```

---

## 设计思想 6：零状态装饰器拆帧架构（Stateless Framing Adapters）

很多网络库（如 Netty 的 `ByteToMessageDecoder` 或传统手写解码器）会为 **每一条连接单独 `new` 一个带状态缓冲的解码器实例**，随着连接数上升不仅增加堆内存分配和指针跳转，拆帧逻辑还和网络 I/O 高度耦合。

`pollnet` 反其道而行之：把三大拆帧器（`FixedFrameHandler`、`LengthPrefixedHandler`、`DelimiterFrameHandler`）设计成 **完全无连接状态的栈上轻量装饰器**：

```mermaid
flowchart LR
    subgraph CONNS["多条并发连接 (各自持有半包缓冲状态)"]
        C1["Conn 1: recvbuf_[RecvBufSize]\n游标 head_ / tail_"]
        C2["Conn N: recvbuf_[RecvBufSize]\n游标 head_ / tail_"]
    end

    subgraph FRAMER["单个栈上无状态拆帧器 (全连接共享)"]
        F1["FramingAdapter::onData(conn, span)"] --> F2["while 循环切分完整帧\nstd::memcpy / memchr / find"]
        F2 -->|"每解出1帧"| U["回调用户 handler_.onMessage(conn, ...)"]
        U -->|"检查 conn.isConnected()"| F3["若业务主动关闭, 立刻 return data.size() 短路"]
        F2 -->|"尾部遇半包跳出"| F4["返回已消费 offset\n未消费半包由 Conn 自动惰性紧缩留存"]
    end

    C1 -->|"传入 span 零拷贝切片"| F1
    C2 -->|"传入 span 零拷贝切片"| F1
    F4 -->|"return offset"| C1
```

这背后藏着五个非常精巧的工程设计决策：

1. **半包状态留在 `Conn`，拆帧器本身完全无状态（1 个实例服务全部连接）**：
   拆帧器内部**不存放任何接收缓冲区或按连接哈希表**。遇到半包时它只需停在当前帧起点返回已消费字节数 `offset`，剩余不完整字节由各自连接 `Conn` 的 `recvbuf_` 自动保留并在下次 `recv` 时自然拼接。结果就是：**整个 `TcpServer` 即便同时挂载 64 或 1024 条连接，也只需在栈上创建一个 `auto framed = make...Handler(inner)` 实例，零内存倍增**。
2. **精确概念透传（`HandlerForwarder<Handler>` + 编译期 `requires` 转发）**：
   拆帧器必须把业务 `Handler` 包装起来交给 `server.poll(framed)`，但如果简单把 `onConnect` / `onDisconnect` 等转发函数直接写死在基类里，就会破坏原本“未定义回调时 `if constexpr` 零成本跳过”的承诺。因此 `detail::HandlerForwarder<Handler>` 为每个转发方法同样加了精确约束（例如 `void onConnect(Conn& conn) requires HasOnConnect<Handler, Conn>`）——**业务没写，包装器在编译期就不生成对应转发能力**，彻底做到透明零开销。
3. **无未定义行为（UB-Free）解析与自动防 DoS 钳位**：
   - 包头和定长结构体绝不直接 `reinterpret_cast<const HeaderT*>(ptr)` 强转读取（避免 TCP 任意偏移下的内存未对齐和严格别名 UB），而是通过定长 `std::memcpy(&hdr, ...)` 交由编译器直接优化成寄存器 `MOV` 加载；
   - `LengthPrefixedHandler` 与 `DelimiterFrameHandler` 通过 `if constexpr (requires { Conn::kRecvBufSize; })` 在编译期感知连接容量，哪怕调用方忘了传上限参数，框架也会自动把最大允许帧长钳位到缓冲区安全上限以内，并在发现负长度（`"invalid message length"`）、超长包头（`"message too large"`）或未闭合长串超过 `max_unmatched`（`"frame too large"`）时立刻断线止损。
4. **定长 SIMD 快路径 + 业务中途断连短路不变量**：
   - `DelimiterFrameHandler` 内部仅静态预留 `kMaxDelimLen = 16` 字节数组（零堆分配），单字符分隔直接走 C 标准库 SIMD 化的 `std::memchr`，多字符走零拷贝 `std::string_view::find`；
   - 每次调用完用户 `onMessage(...)` 后立刻检查 `if (!conn.isConnected()) return data.size();`——如果业务在处理第 1 帧时因鉴权失败或风控原因主动调用了 `conn.close(...)`，框架会瞬间短路跳过同一个 TCP 包里后续粘连的所有垃圾/恶意帧，避免向已断开的连接误触发逻辑。
5. **渐进式接口签名与跨后端天然同构**：
   - `LengthPrefixedHandler` 通过编译期 `requires` 同时兼容 `(conn, hdr, body)` 和简洁的 `(conn, body)` 两种业务回调签名；
   - `FixedFrameHandler` 与另外两种适配器只依赖传入 `Conn&` 的零拷贝视图及 `isConnected()` / `close()` 基础语义，业务 `onMessage` 参数写为模板/泛型 `auto& conn` 后，同一套拆帧代码即可零改动无缝跑在 `TcpServer`、`EventLoopTcpServer` 与 `MemoryConnection` 上。

---

## 架构取舍：什么场景不该用 pollnet？（刻意不做的事）

极简和极致低延迟，本质上来自于“**克制不做通用冗余功能**”。团队在做技术选型时，可以用下表快速判断边界：

| `pollnet` 刻意不做的事 | 取而代之的设计原则 | 若业务强依赖该能力该如何配合？ |
| :--- | :--- | :--- |
| **内置 HTTP / WebSocket / TLS 协议栈** | 聚焦传输层极短路径与二进制拆帧 | 若需要对外提供 REST/WebSocket 控制面，建议控制线程独立使用 `libhv` 等通用库，交易/行情热线程专注用 `pollnet`（两套库完全可以同进程分线程协同） |
| **无限自动扩容的 `std::deque` 发送队列** | 固定容量 `SendBufSize` 杜绝慢客户端耗尽全机内存 OOM | 需要持久化积压海量离线消息的场景应落地消息中间件（Kafka/本地文件日志），而不是留在网络发送缓存中 |
| **内置多线程调度器 / ThreadPool** | 保证全库无锁、不干扰用户 CPU 绑核方案 | 多核横向扩展时，直接按品种/分片拉起多个各自绑定独立物理核的 `PollGroup` 线程 |
| **动态海量（10万+）长连接无上限自动扩展** | 连接池大小 `MaxConns` 编译期静态连续排布 | 若要做十万并发长连接互联网IM接入网关，请选择专注该赛道的常规 Reactor 服务框架 |

---

## 延伸阅读

- 想回到实操或查阅全部章节，返回 **[文档总览与学习路线](README.md)**。
- 需要对比 `ZeroMQ`、`tcpshm`、`pollnet` 与 `libhv`/`libuv`/`Asio`/`Beast` 的工程选型边界：阅读 **[第 9 章：网络与通信组件技术选型指南](09-tech-selection-guide.md)**。
- 动手验证上述所有设计思想在实盘与内存测试中的协同表现：查看 **[hft_strategy_demo.cpp](../examples/hft_strategy_demo.cpp)** 与 **[test_memory.cpp](../tests/test_memory.cpp)**。
