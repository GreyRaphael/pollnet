# 第 4 章：协议拆帧器与零拷贝解析

TCP 是**面向字节流的传输协议**，不保留应用层的消息边界。当你连续发送消息 `A` 和消息 `B` 时，接收方的 `onData` 可能遇到四种情况：
1. 一次只收到完整 `A`；
2. **粘包**：一次同时收到 `A + B`（甚至更多条）；
3. **半包**：第一次只收到 `A` 的前一半，第二次才收到 `A` 的后一半 + `B`；
4. 混合粘包+半包。

`pollnet` 接收缓冲采用“消费多少返回多少，剩余未消费字节自动前移紧凑合并”的设计。在此基础上，[core.h](../include/pollnet/core.h) 提供了 **3 种编译期零堆分配拆帧适配器（Framers）**，让你完全不用写容易出错的字节偏移循环，只需关注 `onMessage(...)`。

> 强烈建议先运行并阅读综合示例：[examples/framer_demo.cpp](../examples/framer_demo.cpp)。

---

## 4.1 三大拆帧器一览与选型指南

| 拆帧器 | 构造工厂函数 | 业务 Handler 签名 | 典型适用协议 |
| :--- | :--- | :--- | :--- |
| **`FixedFrameHandler`** | `makeFixedFrameHandler<MsgT>(handler)` | `onMessage(Conn&, const MsgT& msg)` | 内部定长结构体行情、固定 64B 报单/回报指令 |
| **`LengthPrefixedHandler`** | `makeLengthPrefixedHandler<HeaderT>(len_fn, handler, max_body_len=0)` | `onMessage(Conn&, const HeaderT&, std::span<const uint8_t>)` **或** `onMessage(Conn&, std::span<const uint8_t>)` | 金融二进制网关协议（如深交所 Binary、CTP/柜台定长包头+变长包体） |
| **`DelimiterFrameHandler`** | `makeDelimiterHandler(delim, handler, max_frame_len=0, include_delimiter=false)` | `onMessage(Conn&, std::span<const uint8_t> frame)` | 文本行协议（`\n` / `\r\n`）、JSON Lines、FIX 类分隔协议（分隔符最大 16 字节） |

---

## 4.2 拆帧器一：`FixedFrameHandler`（定长结构体）

适合协议消息体就是固定长度的 POD / `trivially copyable` 结构体场景。框架循环切分出每一个完整的 `sizeof(MsgT)`，安全地按 `std::memcpy` 对齐读出（无严格别名 UB）后派发给你的 `onMessage`：

```cpp
struct TickMsg {
    uint32_t seq;
    int64_t price_x100;
};

struct StrategyHandler {
    void onConnect(pollnet::TcpConnection<>&) { /* 可选回调会自动透传！ */ }

    void onMessage(pollnet::TcpConnection<>& conn, const TickMsg& tick) {
        // 这里保证拿到的必定是一个完整的 TickMsg，且可以直接用 conn 回包
        TickMsg ack{tick.seq, tick.price_x100 + 1};
        (void)conn.sendParts(ack);
    }
};

StrategyHandler inner;
auto framed = pollnet::makeFixedFrameHandler<TickMsg>(inner);

// poll 时直接传入包装后的 framed 即可：
while (running) {
    server.poll(framed);
}
```

> **提示**：如果你要跨不同架构主机发结构体，记得把各字段显式清零（或 `static_assert(std::has_unique_object_representations_v<TickMsg>)` 保证无未定义填充字节），并自行处理大小端约定。

---

## 4.3 拆帧器二：`LengthPrefixedHandler`（包头长度前缀）

几乎所有严肃的商业二进制协议都长这样：`[固定包头 HeaderT | 变长包体 Body]`。包头里包含包体长度（或者包总长，你只需要在 lambda 里减去包头大小即可）。

```cpp
struct MsgHeader {
    uint16_t msg_type;
    uint16_t flags;
    uint32_t body_len_be;  // 大端（网络字节序）存储的包体长度
};

struct BinaryGatewayHandler {
    void onConnect(pollnet::TcpConnection<>& conn) { /* 可选回调自动透传 */ }

    // 重载 A：既需要读包头信息也需要读包体（推荐）
    void onMessage(pollnet::TcpConnection<>& conn, const MsgHeader& hdr,
                   std::span<const uint8_t> body) {
        uint16_t type = ntohs(hdr.msg_type);
        // 业务处理...
        // 注意：body 是零拷贝切片，指向当前连接 recvbuf 内部，请不要把 span 保存到函数返回之后！
        (void)conn.sendParts(hdr, body);  // 零拷贝原样聚集写回
    }

    // 重载 B（同样支持）：若业务只关心 body，也可写成：
    // void onMessage(pollnet::TcpConnection<>& conn, std::span<const uint8_t> body)
};

BinaryGatewayHandler inner;
auto framed = pollnet::makeLengthPrefixedHandler<MsgHeader>(
    [](const MsgHeader& hdr) { return ntohl(hdr.body_len_be); },
    inner,
    /*max_body_len=*/2048  // 超过 2048 字节的恶意/损坏包头会立即断线报错 "message too large"
);
```

### 安全边界自动保护
- 如果 `len_fn` 返回**有符号负整数**（例如损坏的包头解码出了 `-5`），框架自动断开连接并报 `"invalid message length"`。
- 即使你留 `max_body_len = 0`（不手动指定上限），如果连接类型提供了 `Conn::kRecvBufSize`（如所有 `pollnet` 连接类），框架也会**自动把上限钳制为 `kRecvBufSize - sizeof(HeaderT)`**，彻底杜绝恶意畸形大包头把连接缓冲区永久卡死！

---

## 4.4 拆帧器三：`DelimiterFrameHandler`（分隔符切帧）

适合以 `\n`、`\r\n`、`|`、`\0` 或自定义最多 16 字节起止分隔标志划定帧边界的协议：

```cpp
struct LineHandler {
    void onMessage(pollnet::TcpConnection<>& conn, std::span<const uint8_t> frame) {
        std::string_view line{reinterpret_cast<const char*>(frame.data()), frame.size()};
        if (line == "PING") {
            (void)conn.sendParts(std::string_view{"PONG\r\n"});
        }
    }
};

LineHandler inner;
// 单字符分隔：底层走 std::memchr SIMD 高速查找路径
// 多字节分隔：例如 "\r\n"（最大支持 16 字节分隔符）
// 参数说明：(分隔符, inner, max_frame_len=0表示默认RecvBufSize上限, include_delimiter=false不包含分隔符)
auto framed = pollnet::makeDelimiterHandler("\r\n", inner);
```

- 超过允许的最大帧长仍找不到分隔符，连接会自动关闭报 `"frame too large"`，防止未闭合长串打爆缓冲。
- `include_delimiter` 设为 `true` 时，回调收到的 `frame` 会保留末尾分隔符本身，适合需要原样透传或文本协议按特定尾缀继续解析的场景。

---

## 4.5 客户端发包与服务端拆帧双端对称配对实战

新手最常踩的坑是“服务端用上了 `LengthPrefixedHandler` 拆帧，结果客户端随便调用 `conn.sendParts(msg)` 忘了把长度包头一起拼进去”，导致协议根本对不上。**发包协议和拆帧器永远是对称成对设计的**：

| 拆帧器类型 | 发送方（Client/Server 回发）典型写法 | 接收方（Server/Client 收包）对应适配器 |
| :--- | :--- | :--- |
| **`FixedFrameHandler`** | `conn.sendParts(tick_struct)` | `makeFixedFrameHandler<TickStruct>(handler)` |
| **`LengthPrefixedHandler`** | `conn.sendParts(hdr, body)` | `makeLengthPrefixedHandler<HeaderT>(len_fn, handler)` |
| **`DelimiterFrameHandler`** | `conn.sendParts(payload, std::string_view{"\r\n"})` | `makeDelimiterHandler("\r\n", handler)` |

下面以最通用的 **`LengthPrefixedHandler`** 为例，演示 `Client` 与 `Server` 如何对称收发、如何自然承受“粘包”（Client 连续提交两条请求在内核合并发出）与“半包”：

```cpp
// 1. 双端共用的定长包头约定：[MsgHdr | 变长 UTF-8/二进制 Body]
struct MsgHdr {
    uint16_t type_be;
    uint16_t flags_be;
    uint32_t body_len_be;
};

// 2. 服务端：收请求 -> 原样把包头里的 type 加 1 作为响应发回
struct FramedServerInner {
    void onMessage(pollnet::TcpConnection<>& conn, const MsgHdr& hdr,
                   std::span<const uint8_t> body) {
        MsgHdr ack_hdr{
            htons(static_cast<uint16_t>(ntohs(hdr.type_be) + 1)),
            hdr.flags_be,
            hdr.body_len_be,
        };
        // 零拷贝聚集写：包头 + 包体一次提交给内核
        (void)conn.sendParts(ack_hdr, body);
    }
};

// 3. 客户端：建连后连发两条消息（故意制造粘包），并用同一套拆帧器解析服务端回发
struct FramedClientInner {
    int replies = 0;

    void onConnect(pollnet::TcpConnection<>& conn) {
        std::string_view msg1 = "ORDER_NEW";
        std::string_view msg2 = "ORDER_CANCEL";
        MsgHdr h1{htons(100), 0, htonl(static_cast<uint32_t>(msg1.size()))};
        MsgHdr h2{htons(102), 0, htonl(static_cast<uint32_t>(msg2.size()))};

        // 支持一次 sendParts 聚集发出两整帧（内核极大概率打包成单个 TCP 段触发服务端粘包路径）
        (void)conn.sendParts(h1, msg1, h2, msg2);
    }

    void onMessage(pollnet::TcpConnection<>&, const MsgHdr& hdr,
                   std::span<const uint8_t> body) {
        ++replies;
        uint16_t ack_type = ntohs(hdr.type_be);
        std::string_view text{reinterpret_cast<const char*>(body.data()), body.size()};
        // 收到 ack_type=101 "ORDER_NEW" 与 ack_type=103 "ORDER_CANCEL"
        (void)ack_type;
        (void)text;
    }
};

// 两侧使用完全相同的拆帧器工厂装配：
FramedServerInner srv_inner;
auto srv_framed = pollnet::makeLengthPrefixedHandler<MsgHdr>(
    [](const MsgHdr& h) { return ntohl(h.body_len_be); }, srv_inner);

FramedClientInner cli_inner;
auto cli_framed = pollnet::makeLengthPrefixedHandler<MsgHdr>(
    [](const MsgHdr& h) { return ntohl(h.body_len_be); }, cli_inner);
```

> 完整的 3 种拆帧器可编译双端闭环演示程序见 [examples/framer_demo.cpp](../examples/framer_demo.cpp)，内置了 `FixedFrameHandler`、`LengthPrefixedHandler` 和 `DelimiterFrameHandler` 各自独立的 Client ↔ Server 对测流程。

---

## 4.6 生命周期透传（`HandlerForwarder`）与注意细节

所有 3 个拆帧器内部都继承了 `detail::HandlerForwarder<Handler>`：
- 只要你的 `inner` Handler 实现了 `onConnect`、`onDisconnect`、`onConnectFailed`、`onSendTimeout`、`onRecvTimeout`、`allowNewConnection`，包装成 `framed` 后会自动 **零开销透传给 `server.poll(framed)` / `client.poll(framed)`**！
- **生命周期注意事项**：拆帧器只保存 `Handler&` 引用（没有所有权），因此要保证 `inner` 的生存期**长于** `framed`！
- **主动踢掉连接**：如果你在 `onMessage(...)` 中调用了 `conn.close("reason")`，拆帧器的 `while` 循环会在当前消息返回后**立刻终止剩余字节解析**，不会再对已关闭连接继续派发后续帧。
- **跨后端无缝复用**：使用 `FixedFrameHandler` / `LengthPrefixedHandler` / `DelimiterFrameHandler` 时，若在 `onMessage` 参数中使用连接泛型（`auto& conn`）或 `typename Server::Conn& conn`，同一套拆帧 Handler 无需修改任何代码即可跑在真实 `TcpServer`、`EventLoopTcpServer` 和 `MemoryConnection` 上！

---

## 下一步阅读

- 深入理解 `pollnet` 拆帧器为何“无连接状态、一个栈实例即可零拷贝服务全连接池”：[第 8 章 · 设计思想 6：零状态装饰器拆帧架构](08-design-philosophy.md#设计思想-6零状态装饰器拆帧架构stateless-framing-adapters)
- 深入对比忙轮询与 `epoll` 事件循环，并了解如何一行切换后端：[第 5 章：执行后端对比与一行切换架构](05-backends-and-architecture.md)
