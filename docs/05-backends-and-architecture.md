# 第 5 章：执行后端对比与一行切换架构

当我们的服务跑在不同定位的机器上时，需求截然不同：
- **策略核心 / 做市引擎**：只连 1~4 个交易所通道，要求 **P99 尾延迟越低越好**，愿意为一个逻辑核烧满 100% CPU；
- **行情分发网关 / 管理代理**：要同时挂载几百上千个内部客户端，大部分连接平时处于静默或低频读写，要求 **省电、多连接下不退化**；
- **回测 / 自动化单元测试**：根本不想真的起网卡、占端口。

`pollnet` 通过 [socket.h](../include/pollnet/socket.h)、[eventloop.h](../include/pollnet/eventloop.h)、[memory.h](../include/pollnet/memory.h) 提供了三种底层实现，并在 [backend.h](../include/pollnet/backend.h) 用零开销 C++20 策略外观将它们统一在同一个接口下。

---

## 5.1 Busy-Poll（标准忙轮询）vs EventLoop（事件循环）

```mermaid
flowchart LR
    subgraph BP["Busy-Poll 模式: TcpServer"]
        B1["遍历 conns_[0..N-1]"] --> B2["逐个调用 recv(MSG_DONTWAIT)"]
        B2 --> B3["有数据立即处理，无数据返回 EAGAIN"]
        B3 --> B1
    end

    subgraph EL["EventLoop 模式: EventLoopTcpServer"]
        E1["调用 epoll_wait / WSAPoll"] --> E2["仅返回有可读/可写事件的活跃槽位"]
        E2 --> E3["只处理活跃连接，O(active) 复杂度"]
        E3 --> E1
    end
```

### 真实性能基准对比（源自本仓库 `pollnet_bench` 实测）

在同一台物理机绑核（`--payload 64 --server-cpu 2 --client-cpu 4`）下的参考测试结果：

| 对比维度 | Busy-Poll (`TcpServer`) | EventLoop (`EventLoopTcpServer` / Linux `epoll`) |
| :--- | :--- | :--- |
| **单连接 64B Ping-Pong 延迟** | **5.7 μs min / 5.9 μs p50 / 16.3 μs p99**（无 `epoll_wait` 额外调度跳转） | **6.3 μs min / 6.6 μs p50 / 17.3 μs p99**（多一次 `epoll_wait`） |
| **64 并发连接（1 活跃 + 63 空闲）延迟** | avg **32.1 μs** / p99 **54.1 μs**（每轮都要空扫描 63 次空闲 `recv`） | avg **7.3 μs** / p99 **16.7 μs**（**领先 4.4 倍！** 仅派发 1 个活跃连接） |
| **无数据时 CPU 占用** | 空转轮询，单核占满 100% | 可通过 `poll(handler, timeout_ms)` 在内核睡眠挂起，几乎 0% CPU |
| **热路径每轮复杂度** | $O(N_{\text{conn}})$ | $O(N_{\text{active}})$ |
| **发送背压触发方式** | 每次循环扫描所有连接的 `flushSendBuffer()` | `SendBufSize > 0` 时动态注册 `EPOLLOUT`（或 `POLLWRNORM`/`POLLOUT`），可写时按需唤醒 |

> **选型黄金法则**：
> - 连接数 ≤ 8 且绑定独占 CPU 核心追求极致抖动控制 → **Busy-Poll (`TcpServer` / `BusyPollBackend`)**。
> - 连接数 > 16、或与大量非实时控制/风控端混合、或需要低 CPU 占用 → **EventLoop (`EventLoopTcpServer` / `EventLoopBackend`)**。

---

## 5.2 `EventLoopTcpServer` 使用说明

完整代码参见 [examples/eventloop_tcp_server.cpp](../examples/eventloop_tcp_server.cpp)：

```cpp
#include "pollnet/eventloop.h"

using GwServer = pollnet::EventLoopTcpServer<ConnData, /*RecvBufSize=*/4096,
                                             /*MaxConns=*/256, /*SendBufSize=*/65536>;

GwServer server;
server.listen({.host = "0.0.0.0", .port = 9000});

// 1. 纯非阻塞调用（timeout_ms = 0）：适合与其他轮询通道配合在同一线程循环里
server.poll(handler, 0);

// 2. 低功耗事件等待调用（timeout_ms = 10）：无事件时在 epoll_wait / WSAPoll 中最多休眠 10ms
server.poll(handler, 10);
```

底层跨平台映射：
- **Linux**：使用 `epoll_create1` + `epoll_wait`（ET/LT 安全驱动并内置 `WriteInterestState` 按需开关 `EPOLLOUT`，避免空转）。
- **Windows**：使用 `WSAPoll`。
- **其他 POSIX（如 macOS）**：自动退化为标准 `poll`。

---

## 5.3 `backend.h`：一行模板参数切换执行后端

在真实研发团队中，经常遇到这个痛点：
*“策略逻辑写好了，但本地笔记本调试想省 CPU（或者 CI 里想用纯内存跑无网络单元测试），上生产实盘机器又必须切回 Busy-Poll 独占绑核，难道要维护两三份重复制代码？”*

`backend.h` 定义了编译期静态多态契约（`TcpServerBackend` / `TcpClientBackend` concepts）以及统一的策略外观类：**`BasicTcpServer<Backend, ...>`** 与 **`BasicTcpClient<Backend, ...>`**。

### 三种内置后端策略（一行切换）

| 后端策略 Tag | 头文件 | 底层 Server 实现 | 底层 Client 实现 | 适用场景 |
| :--- | :--- | :--- | :--- | :--- |
| **`pollnet::BusyPollBackend`** | `pollnet/backend.h` | `SocketTcpServer` | `SocketTcpClient` | 生产实盘低延迟核心线程 |
| **`pollnet::EventLoopBackend`** | `pollnet/backend.h` | `EventLoopTcpServer` | `SocketTcpClient` | 多并发网关、低功耗服务端 |
| **`pollnet::MemoryBackend`** | `pollnet/memory.h` | `MemoryTcpServer` | `MemoryTcpClient` | 零 Socket 确定性回测 / CI 单测 |

### 统一接口对比与代码实战

```cpp
#include "pollnet/backend.h"
// 若需纯内存测试，额外引入：
// #include "pollnet/memory.h"

// ★ 只需修改这一行 Backend 类型别名，整套业务 Handler、发包、超时代码一字不用改！
using ActiveBackend = pollnet::BusyPollBackend;
// using ActiveBackend = pollnet::EventLoopBackend;
// using ActiveBackend = pollnet::MemoryBackend;

using StrategyServer = pollnet::BasicTcpServer<ActiveBackend, MyUserData, 4096, 64, 65536>;
using StrategyClient = pollnet::BasicTcpClient<ActiveBackend, MyUserData, 4096, 65536>;

StrategyServer srv;
srv.listen({.host = "127.0.0.1", .port = 9000});

// 1. 统一非阻塞轮询（EventLoopBackend 下等价于传 timeout_ms = 0；其余后端直接轮询）
srv.poll(handler);
// 支持传入外部共享纳秒时钟：
srv.poll(handler, now);

// 2. 统一可等待轮询（EventLoopBackend 会真正等待 timeout_ms；BusyPoll/Memory 自动优雅退化为非阻塞 poll）
srv.pollWait(handler, /*timeout_ms=*/5);
srv.pollWait(handler, /*timeout_ms=*/5, now);

// 3. 如需访问底层特有方法（例如 MemoryTcpServer 的特殊方法），随时使用 .native() 逃生舱口：
auto& raw_impl = srv.native();
```

---

## 5.4 进阶架构实战：同进程 Server + Client 协同（多策略报单风控网关 / OMS 代理）

在量化机房和柜台系统里，有一类高频基础设施组件**同时既当 Server 又当 Client**：
- **对下游（N 个策略进程 / 内部客户）**：它是一个 `EventLoopBackend` 服务端，承载数十上百条本地高速连接，接收报单请求并做集中事前风控（限额、流控、权限校验）；
- **对上游（1 个交易所 / 期货柜台接口）**：它是一个 `BusyPollBackend` 客户端，把通过风控的请求发往外部交易所，并把收到的成交回报精准路由回原先发出该报单的那条下游策略连接。

使用 `pollnet`，这整个 **“Server + Client 路由代理”** 可以由 `PollGroup` 跑在 **同一个单核线程** 上，做到 **零互斥锁、零线程间队列、微秒级透明转发**：

```mermaid
flowchart LR
    S1["策略实例 A"] -->|"TCP 报单 / 回报"| DS
    S2["策略实例 B"] -->|"TCP 报单 / 回报"| DS
    subgraph PROXY["同进程单一轮询线程: PollGroup"]
        DS["BasicTcpServer (EventLoopBackend)\n管理下游 N 路策略槽位"] -->|"事前风控 + 写入 slot_id"| ROUTER["slots_[kMaxStrategies]\nO(1) 无锁直连路由表"]
        ROUTER -->|"UpstreamClient::sendParts"| UC["BasicTcpClient (BusyPollBackend)\n直连交易所报单通道"]
        UC -->|"上游成交回报携带 slot_id"| ROUTER
        ROUTER -->|"按 slot_id 精准 sendParts 回传"| DS
    end
    UC <-->|"交易所二进制协议"| EX["交易所 / 外部柜台"]
```

### 完整实现骨架（零堆分配、防悬空连接指针、上游断线安全保护）

重点注意两个实战细节：
1. **绝不在 `slots_` 里长期裸存容易变野的指针**——必须在下游连接的 `onConnect` 给它分配空闲槽位，**并在 `onDisconnect` 时立刻将对应槽位指针置空**（因为 `TcpServer`/`EventLoopTcpServer` 断开时会复用连接对象）；
2. **用 `route_slot`（`UserData` + 协议透传字段）做 $O(1)$ 回包路由**，不要每次回报回来去全连接线性查找。

```cpp
#include <array>
#include <cstdint>
#include "pollnet/backend.h"
#include "pollnet/hft.h"

struct WireOrder {
    uint16_t route_slot;  // 由网关统一改写为下游槽位索引，上游成交回报原样带回
    uint16_t pad;
    uint32_t cl_ord_id;
    int64_t price_x100;
    uint32_t qty;
    uint32_t reserved;
};

struct WireExec {
    uint16_t route_slot;
    uint16_t status;      // 0=成交, 1=风控/网关拒单
    uint32_t cl_ord_id;
    int64_t fill_px_x100;
    uint32_t filled_qty;
    uint32_t reserved;
};

struct DownstreamUserData {
    uint16_t slot_id = 0;
};

constexpr size_t kMaxStrategies = 64;
using DownstreamServer =
    pollnet::BasicTcpServer<pollnet::EventLoopBackend, DownstreamUserData, 4096, kMaxStrategies, 65536>;
using UpstreamClient =
    pollnet::BasicTcpClient<pollnet::BusyPollBackend, pollnet::EmptyUserData, 4096, 65536>;

class OrderGatewayProxy {
   public:
    bool start(const pollnet::TcpServerOptions& listen_opts,
               const pollnet::TcpClientOptions& upstream_opts) {
        slots_.fill(nullptr);
        return downstream_.listen(listen_opts) && upstream_.connect(upstream_opts);
    }

    // 下游策略 -> 上游交易所
    struct DownstreamHandler {
        OrderGatewayProxy& proxy;

        void onConnect(DownstreamServer::Conn& conn) {
            for (uint16_t i = 0; i < kMaxStrategies; ++i) {
                if (proxy.slots_[i] == nullptr) {
                    conn.slot_id = i;
                    proxy.slots_[i] = &conn;
                    return;
                }
            }
            conn.close("strategy slots exhausted");
        }

        void onDisconnect(DownstreamServer::Conn& conn) {
            if (conn.slot_id < kMaxStrategies && proxy.slots_[conn.slot_id] == &conn) {
                proxy.slots_[conn.slot_id] = nullptr;  // 关键！断开立即清槽，绝不留下悬空指针
            }
        }

        void onMessage(DownstreamServer::Conn& conn, const WireOrder& req) {
            // 1. 事前风控检查 & 上游在线检查：若上游未连上或单笔数量越限，直接就地发回拒单回报
            if (!proxy.upstream_.isConnected() || req.qty == 0 || req.qty > 10000) {
                WireExec rej{conn.slot_id, 1, req.cl_ord_id, 0, 0, 0};
                (void)conn.sendParts(rej);
                return;
            }
            // 2. 打上网关路由槽位编号，零拷贝直接转发给上游交易所客户端连接
            WireOrder fwd = req;
            fwd.route_slot = conn.slot_id;
            (void)proxy.upstream_.sendParts(fwd);
        }
    };

    // 上游交易所 -> 按 route_slot 精准路由回对应下游策略
    struct UpstreamHandler {
        OrderGatewayProxy& proxy;

        void onMessage(UpstreamClient::Conn&, const WireExec& rep) {
            if (rep.route_slot >= kMaxStrategies) return;
            DownstreamServer::Conn* dst = proxy.slots_[rep.route_slot];
            if (dst != nullptr && dst->isConnected()) {
                (void)dst->sendParts(rep);
            }
        }
    };

    void run(const std::atomic<bool>& running, int pin_cpu = -1) {
        DownstreamHandler ds_inner{*this};
        UpstreamHandler us_inner{*this};
        auto ds_framed = pollnet::makeFixedFrameHandler<WireOrder>(ds_inner);
        auto us_framed = pollnet::makeFixedFrameHandler<WireExec>(us_inner);

        // ★ 单核单线程同驱 Server 与 Client：下游收单、风控、发往上游、回收回报全在同一调用栈闭环完成！
        auto pg = pollnet::makePollGroup(
            pollnet::SteadyClock{},
            pollnet::bindChannel(upstream_, us_framed),
            pollnet::bindChannel(downstream_, ds_framed));
        pg.run(running, pin_cpu);
    }

   private:
    DownstreamServer downstream_;
    UpstreamClient upstream_;
    std::array<DownstreamServer::Conn*, kMaxStrategies> slots_{};
};
```

> **完整可运行示例**：见 **[examples/gateway_proxy_demo.cpp](../examples/gateway_proxy_demo.cpp)**（直接执行 `./build/gateway_proxy_demo` 即可跑通“两路策略客户端 → 同进程风控网关代理 → 模拟交易所”本地回环全流程）。
> 如果把该代理模板参数化为 `<typename DownBackend, typename UpBackend>` 并在测试里双双填入 `pollnet::MemoryBackend`，还能进一步在纯内存里完成零网卡确定性联调！

---

## 下一步阅读

- 最核心篇章：**面向对 HFT 了解较少的新人**，系统性科普金融电子交易业务链路并逐一落地实操方案：[第 6 章：HFT 高频交易金融场景实战指南](06-hft-financial-guide.md)
- 如何不碰网络把整个策略放进内存里 100% 确定性回放和测试：[第 7 章：纯内存确定性回放、回测与单元测试](07-memory-replay-and-testing.md)
