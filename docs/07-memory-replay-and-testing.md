# 第 7 章：纯内存确定性回放、回测与单元测试

在高频交易和金融网关研发中，直接连着真实网卡和外部测试环境做开发测试会遭遇四大痛点：
1. **CI / 本地单测脆弱**：端口号冲突、随机 TCP 建连耗时、宿主机负载波动导致超时断言偶发失败（Flaky Tests）；
2. **极端异常极难稳定构造**：你想验证“写入 8 字节后内核突然返回 `EAGAIN`、静态发送环 `SendBufSize` 刚好打满、再恢复可写后数据丝毫不乱”或者“故意把一条消息拆成前 4 字节和后 8 字节分两次到达”，真实 Socket 很难精确控制内核拆分行为；
3. **历史行情/故障流回放缓慢且不纯粹**：用 `std::this_thread::sleep_for` 等真实时间跑超时测试不仅慢，而且没法确定性复现生产抓包（PCAP 提取出的逐笔 TCP 字节流）踩过的 bug；
4. **策略代码和回测代码脱节**：如果实盘套一套接口、回测另写一套完全不同的 mock 接口，就无法真正验证实盘拆帧和发单状态机是否一致。

为此，[include/pollnet/memory.h](../include/pollnet/memory.h) 实现了完整的 **零 Socket、零系统调用、零堆分配纯内存后端**：`MemoryConnection`、`MemoryTcpServer`、`MemoryTcpClient` 与策略标签 `MemoryBackend`。

> 对照单测与实战代码：[tests/test_memory.cpp](../tests/test_memory.cpp)、[examples/hft_strategy_demo.cpp](../examples/hft_strategy_demo.cpp)。

---

## 7.1 模式一：独立连接回放模式（`MemoryConnection`）

当你只想测试一个业务 `Handler` 或 `FixedFrameHandler` / `LengthPrefixedHandler` / `DelimiterFrameHandler` 时，**连 Server 和 Client 都不用创建**，直接用一条 `pollnet::MemoryConnection`：

### 核心控制 API 速览

| API | 功能描述 |
| :--- | :--- |
| `conn.open(now, peer_ep, send_timeout, recv_timeout)` | 用给定的虚拟起始纳秒时间戳 `now` 初始化连接 |
| `conn.feedIncoming(data, len)` / `feedIncoming(range)` / `feedIncomingParts(...)` | 注入对端发来的字节流（可分批多次故意拆半包、粘多包注入！） |
| `conn.poll(handler, virtual_now)` | 携带外部**虚拟时钟**推进一步：解析 `in_wire_`、分发 `onData`/`onMessage`、检查虚拟超时 |
| `conn.outgoingBytes()` / `conn.drainOutgoing(dst, max_len)` | 检查及取出业务层写向“内核”的所有已发送字节，校验撤单、报单序列化是否正确 |
| `conn.setWriteLimit(n)` / `conn.clearWriteLimit()` | 人为限制底层每次最多接收 `n` 字节（填 `0` 即 100% 精准模拟 `EAGAIN` 发送阻塞！） |
| `conn.pushRemoteClose()` | 模拟对端发送 TCP FIN 优雅关闭连接（EOF） |

### 完整实战示例：半包粘包 + 部分写背压 + 无 Sleep 虚拟超时回放

```cpp
#include <array>
#include <cstring>
#include "pollnet/memory.h"

using namespace std::chrono_literals;
// RecvBufSize=128, SendBufSize=32（故意设小环形缓冲方便测试满队列临界点）
using MemConn = pollnet::MemoryConnection<pollnet::EmptyUserData, 128, 32>;

MemConn conn;
// 1. 使用虚拟起点时间戳 1000ns 打开连接，设置 100ms 发送超时、200ms 接收超时
conn.open(/*now=*/1000, pollnet::Endpoint::loopback(9000), 100ms, 200ms);

// 2. 故意把 1 条 TickMsg 劈成两半注入：验证拆帧器半包保护逻辑
TickMsg t1{1, 10050};
conn.feedIncoming(&t1, 4);
conn.poll(framed_handler, 2000);  // 此时只收到 4B，不会触发 onMessage

conn.feedIncoming(reinterpret_cast<const uint8_t*>(&t1) + 4, sizeof(TickMsg) - 4);
conn.poll(framed_handler, 3000);  // 剩余字节补齐，立刻完整触发一次 onMessage！

// 3. 核对业务响应有没有精确发出来：
std::array<uint8_t, 64> out_buf{};
size_t sent_len = conn.drainOutgoing(out_buf.data(), out_buf.size());

// 4. 精准模拟“部分写 + SendBufSize 背压”：
conn.setWriteLimit(8);                    // 模拟内核先勉强吃下 8 字节
(void)conn.writeNonblock(p1_20_bytes);    // 8B 直接发出，剩余 12B 无损滑入 send_buf_！
conn.setWriteLimit(0);                    // 随后内核写满进入 EAGAIN 阻塞态
(void)conn.writeNonblock(p2_20_bytes);    // 20B 全部进入 send_buf_（12 + 20 == 32 刚好装满！）

conn.clearWriteLimit();                   // 模拟内核发送窗口恢复畅通
conn.poll(framed_handler, 4000);          // flushSendBuffer 自动把积压的 32B 全部冲向对端！

// 5. 无需真实 sleep：直接传虚拟时钟 +110ms / +220ms 即可触发超时回调并断言！
conn.poll(framed_handler, 100'000'000LL + 110'000'000LL);  // 触发 onSendTimeout
conn.poll(framed_handler, 100'000'000LL + 220'000'000LL);  // 触发 onRecvTimeout

// 6. 模拟远端关闭：
conn.pushRemoteClose();
conn.poll(framed_handler, 100'000'000LL + 230'000'000LL);  // !conn.isConnected() && "remote close"
```

---

## 7.2 模式二：进程内零 Socket 全双工回环（`MemoryBackend` 双端协同完整实战）

如果你希望测试 **完整的主被动建连流程、`allowNewConnection` 拦截、`onConnectFailed`、`Disconnect` 传递、多客户端连接池复用以及与 `PollGroup` 的协同运行**，只要把 [backend.h](../include/pollnet/backend.h) 的策略参数换成 `pollnet::MemoryBackend` 即可！

底层的进程内虚拟交换中心 `detail::MemoryHub` 支持最多 **64** 个同时监听的内存服务端（支持 `.port = 0` 自动分配虚拟端口号、跨不同 `Server` / `Client` 实例的内存直通传输），全程零 Socket 句柄消耗，绝对不会在 CI 机器出现地址被占用（`EADDRINUSE`）或内核缓冲随机拆包延迟。

下面给出一个完整的 **Server Handler + Client Handler 双端闭环联调模板**（演示准入拒绝、正常建连、分隔符粘包双向交互与主动断线通知，完整单元测试见 [tests/test_memory.cpp](../tests/test_memory.cpp)）：

```cpp
#include <cassert>
#include <string>
#include <string_view>
#include <vector>
#include "pollnet/hft.h"
#include "pollnet/memory.h"

using MemServer = pollnet::BasicTcpServer<pollnet::MemoryBackend, pollnet::EmptyUserData, 512, 4, 1024>;
using MemClient = pollnet::BasicTcpClient<pollnet::MemoryBackend, pollnet::EmptyUserData, 512, 1024>;

struct MemSrvHandler {
    bool allow = false;
    int rejected = 0;
    int connected = 0;
    int disconnected = 0;

    bool allowNewConnection(const pollnet::Endpoint&) {
        if (!allow) { ++rejected; return false; }
        return true;
    }
    void onConnect(MemServer::Conn&) { ++connected; }
    void onDisconnect(MemServer::Conn&) { ++disconnected; }
    void onMessage(MemServer::Conn& conn, std::span<const uint8_t> frame) {
        std::string s(reinterpret_cast<const char*>(frame.data()), frame.size());
        (void)conn.sendParts(std::string_view{"ack:"}, s, std::string_view{"\r\n"});
    }
};

struct MemCliHandler {
    int failed = 0;
    int connected = 0;
    std::vector<std::string> replies;

    void onConnectFailed() { ++failed; }
    void onConnect(MemClient::Conn&) { ++connected; }
    void onMessage(MemClient::Conn&, std::span<const uint8_t> frame) {
        replies.emplace_back(reinterpret_cast<const char*>(frame.data()), frame.size());
    }
};

void run_memory_duplex_test() {
    MemServer server;
    assert(server.listen({.host = "127.0.0.1", .port = 0}));

    MemSrvHandler srv_inner;
    MemCliHandler cli_inner;
    auto srv_h = pollnet::makeDelimiterHandler("\r\n", srv_inner);
    auto cli_h = pollnet::makeDelimiterHandler("\r\n", cli_inner);

    // 1. 测试服务端 allowNewConnection 拒绝分支（客户端自动触发 onConnectFailed）
    MemClient c_rej;
    assert(c_rej.connect({.host = "127.0.0.1", .port = server.localPort()}));
    for (int i = 0; i < 4; ++i) {
        c_rej.poll(cli_h, i * 10);
        server.poll(srv_h, i * 10);
    }
    assert(srv_inner.rejected == 1 && cli_inner.failed == 1 && server.connCount() == 0);

    // 2. 开启放行，用 PollGroup 同步驱动双端建连、请求响应与断线事件传递
    srv_inner.allow = true;
    MemClient c_ok;
    assert(c_ok.connect({.host = "127.0.0.1", .port = server.localPort()}));

    auto pg = pollnet::makePollGroup(pollnet::SteadyClock{},
                                     pollnet::bindChannel(c_ok, cli_h),
                                     pollnet::bindChannel(server, srv_h));

    for (int i = 0; i < 6 && !(srv_inner.connected == 1 && cli_inner.connected == 1); ++i) {
        (void)pg.pollOnce();
    }
    assert(c_ok.sendParts(std::string_view{"ping\r\nhello\r\n"}));
    for (int i = 0; i < 6 && cli_inner.replies.size() < 2; ++i) {
        (void)pg.pollOnce();
    }
    assert(cli_inner.replies[0] == "ack:ping" && cli_inner.replies[1] == "ack:hello");

    c_ok.close("done");
    pg.pollOnce(999);  // 客户端关闭后，服务端立即感知 EOF 并减少活跃连接数
    assert(srv_inner.disconnected == 1 && server.connCount() == 0);
}
```

---

## 7.3 工程最佳实践：同一套策略代码，一套跑实盘，一套跑回测/单测

利用 C++20 策略化后端抽象，我们推荐团队把核心交易/业务模块模板化为 `<typename TcpBackend>`：

```cpp
template <typename TcpBackend>
class TradingApp {
   public:
    using OrderClient = pollnet::BasicTcpClient<TcpBackend, OrderSessionState, 8192, 65536>;

    void step(int64_t now_ns) {
        order_client_.poll(framed_exec_handler_, now_ns);
        // 策略信号与发单逻辑（完全不知道底下跑的是真实网卡还是内存模拟！）
    }

   private:
    OrderClient order_client_;
    // ...
};

// 生产环境二进制（hft_prod_runner.cpp）：
TradingApp<pollnet::BusyPollBackend> live_engine;

// 回测 / CI 自动化测试（test_trading_app.cpp）：
TradingApp<pollnet::MemoryBackend> sim_engine;
```

这套模式的价值在于：**在单测和历史数据回测里验证通过的每一行拆包、序列号仲裁、发送流控、断线重连和心跳判定代码，就是实盘原封不动运行的二进制逻辑**，彻底消灭“mock 套壳测试与生产实现脱节”的风险。

---

## 总结

至此你已经完成从入门 Echo 到 HFT 高频实战、再到纯内存回放的全部开发技巧学习。
- 强烈建议继续阅读 **[第 8 章：pollnet 核心设计思想与架构权衡](08-design-philosophy.md)**，通过架构图体系化掌握“调用方轮询、零堆布局、C++20 静态多态与同构抽象边界”。
- 需要快速查找接口或学习路线，返回 **[文档总览目录](README.md)**；实操检验可运行仓库 [CMakeLists.txt](../CMakeLists.txt)、[tests/](../tests) 与 [examples/](../examples)。
