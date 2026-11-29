# pollnet

基于 [MengRao/pollnet](https://github.com/MengRao/pollnet) 重构的跨平台（Linux + Windows）、零堆分配、极简模块化 C++20 高性能网络库。

## 特性

- **六层模块化 Header-Only 设计（Linux + Windows 全平台一致，支持 `-fno-exceptions`）**：
  - [core.h](include/pollnet/core.h)：后端无关核心（`Endpoint`、`pinThread`、`ByteRange`/`IoSlice`、`SendPart`、`TcpServerOptions`/`TcpClientOptions`/`UdpOptions` 及 `lowLatency` 预设、`Concepts`、零开销 `FixedFrameHandler`/`LengthPrefixedHandler`/`DelimiterFrameHandler` 拆帧器）。
  - [socket.h](include/pollnet/socket.h)：标准忙轮询后端（`TcpClient` / `TcpServer` / `UdpSocket`；支持可选静态环形发送缓冲 `SendBufSize`、可变参聚集写 `sendParts`、`accept` 节流、Linux `sendmmsg`/`recvmmsg` UDP 批量收发、`sendStruct`/`recvStruct` 及 `SO_TIMESTAMPNS` 内核级收包打点 `recvWithTimestamp`）。
  - [eventloop.h](include/pollnet/eventloop.h)：跨平台事件循环后端 `EventLoopTcpServer`（Linux `epoll` / Windows `WSAPoll` / 通用 POSIX `poll`），支持多连接 $O(\text{active})$ 派发与可选 `SendBufSize` 可写事件续发。
  - [backend.h](include/pollnet/backend.h)：策略化外观层 `BasicTcpServer<Backend, ...>` / `BasicTcpClient<Backend, ...>`，支持通过模板参数在 `BusyPollBackend`、`EventLoopBackend` 与 `MemoryBackend` 间一行切换。
  - [hft.h](include/pollnet/hft.h)：高频交易扩展组件（`ClockSource`/`SteadyClock`/`TscClock` 用户态时钟、`PollGroup` 编译期折叠单时钟多通道轮询器、`FeedArbiter` A/B 双路行情仲裁器、`HeartbeatTracker` 连接级心跳状态机）。
  - [memory.h](include/pollnet/memory.h)：纯内存确定性回放后端（`MemoryConnection` / `MemoryTcpServer` / `MemoryTcpClient` / `MemoryBackend`），零 Socket/零系统调用注入历史字节流与虚拟时间推进。
- **现代 C++20 编译期零开销抽象**：基于 `concepts` 约束静态多态、`<ranges>`/`<span>` 零拷贝视图、`if constexpr` 按需派发可选回调、编译期 `std::apply` 折叠展开通道步进。
- **零堆分配与确定性行为**：连接池、接收缓冲、可选发送缓冲与状态机均静态预分配，满足低延迟交易核心线程不抖动、不动态分配内存的严苛要求。

## 完整文档（由浅入深）

为方便团队成员（含对高频交易背景尚不熟悉的新入职同学）快速上手并在真实业务中正确选型，[docs/](docs/README.md) 目录整理了速查手册与 8 个专题章节：

- **★ [00 · 新人场景速查手册（11 大场景复制即用 Cookbook）](docs/00-quickstart-cookbook.md)** — **入职必看**：不用先啃原理，直接按业务需求复制模板并对应 `examples/*.cpp` 开箱即用！
- **[文档总览与角色学习路线](docs/README.md)**（新入职速查路线 / 网关服务路线 / 高频策略路线 / 功能速查表）
- **基础入门**：
  - [第 1 章：快速上手与核心设计理念](docs/01-getting-started.md) — 环境接入、5 分钟 **Echo Server + Client 联调示例**、零堆分配与 `Concepts` 原理
  - [第 2 章：TCP 编程基础与生产实践](docs/02-tcp-basics.md) — `UserData` 状态挂载、`Options` 调优、`sendParts` / `SendBufSize` 背压与 **Server/Client 时序协同及重连**
  - [第 3 章：UDP、组播与内核批量收发](docs/03-udp-and-multicast.md) — 单播/Connected UDP、组播加入、结构体直发、`sendmmsg`/`recvmmsg` 与 `SO_TIMESTAMPNS`
- **架构进阶**：
  - [第 4 章：协议拆帧器与零拷贝解析](docs/04-framing-protocols.md) — 粘包/半包处理、三大拆帧器与 **Client 发包 ↔ Server 拆帧对称配对实战**
  - [第 5 章：执行后端对比与一行切换架构](docs/05-backends-and-architecture.md) — Busy-Poll vs `epoll`/`WSAPoll` 对比、`BasicTcpServer/Client<Backend>` 与 **同进程 Server+Client 报单风控网关**
- **高频交易实战、回放与设计哲学**：
  - [第 6 章：HFT 高频交易金融场景实战指南](docs/06-hft-financial-guide.md) — 零基础科普 Tick-to-Trade 交易链路、尾延迟成因、A/B 冗余行情仲裁、全链路打点、单核多通道与报单心跳风控
  - [第 7 章：纯内存确定性回放、回测与单元测试](docs/07-memory-replay-and-testing.md) — 历史字节流注入、`EAGAIN` 模拟、虚拟时钟超时及 **MemoryBackend 全双工 Server+Client 完整单测**
  - [第 8 章：pollnet 核心设计思想与架构权衡](docs/08-design-philosophy.md) — 配 Mermaid 架构图与状态机，深入讲解调用方轮询、零堆内存布局、静态多态、背压不变量、无状态拆帧器设计与选型边界
  - [第 9 章：网络与通信组件技术选型指南](docs/09-tech-selection-guide.md) — 横向对比 **ZeroMQ、改进版 `tcpshm`（TCP+SHM）、`pollnet`、`libhv`/`libuv`/`Asio`/`Beast`** 各自适用场景、优缺点与分层混用架构

## 功能模块与适用业务场景

| 模块 / 组件 | 核心能力 | 典型适用业务场景 |
| :--- | :--- | :--- |
| **`TcpServer` / `TcpClient`** (`socket.h`) | 极短非阻塞忙轮询路径 + `lowLatency` 预设 | 高频做市商、策略主执行线程、少量关键网关长连接（追求极端 P99/P999 尾延迟） |
| **`EventLoopTcpServer`** (`eventloop.h`) | `epoll` / `WSAPoll` 事件驱动，$O(\text{active})$ 派发 | 数十至数百路客户端网关、行情转发代理、低频配置/监控服务（兼顾延迟与 CPU 占用） |
| **`BasicTcpServer<Backend>` / `BasicTcpClient<Backend>`** (`backend.h`) | 一行模板参数切换后端策略 | **同一份业务策略代码**同时覆盖：实盘跑 `BusyPollBackend`、网关服务跑 `EventLoopBackend`、回测/CI 跑 `MemoryBackend` |
| **静态 `SendBufSize` + `sendParts`** (`socket.h` / `core.h`) | 遇 `EAGAIN` 自动入静态环并在 `poll` 中续发 | 行情爆发期防写满断线、零临时缓冲拼装协议包头+包体，且全程零 `malloc`/`new` |
| **三大编译期拆帧器** (`core.h`) | 零虚函数/零分配自动处理粘包与半包 | `FixedFrameHandler`：二进制固定结构行情/内部指令；<br>`LengthPrefixedHandler`：变长二进制金融网关协议；<br>`DelimiterFrameHandler`：FIX 变体、命令行/JSONL 行协议 |
| **`TscClock` + `PollGroup`** (`hft.h`) | 单轮循环仅读一次用户态 RDTSC 时钟，折叠驱动多通道 | 单核绑核策略主循环同时轮询 A/B 行情口 + 多条交易所报单通道，消除重复 `clock_gettime` 系统调用 |
| **`FeedArbiter` + `SO_TIMESTAMPNS`** (`hft.h` / `socket.h`) | 按序列号瞬间判重/检测跳号 + 取内核网卡/协议栈收包时间 | 交易所 A/B 双路冗余 UDP 组播行情实时择优仲裁、监测网络丢包与精准统计机内 `wire-to-order` 延迟 |
| **`HeartbeatTracker`** (`hft.h`) | 零堆分配 Ping 发送节拍与断线超时计数 | 交易所报单 TCP 长连接、风控/清结算通道的心跳保活与静音断线自动识别 |
| **`MemoryBackend` / `MemoryConnection`** (`memory.h`) | 零 Socket 进程内双向直连、历史流注入、部分写与虚拟时间 | 策略逻辑离线逐笔历史字节流回放、单元测试/CI 无网络模拟 `EAGAIN` 背压与亚秒级超时触发 |

## 何时用 `pollnet`？（与其他通信组件对比速览）

详细选型矩阵、优缺点分析与混合分层架构见 **[第 9 章：网络与通信组件技术选型指南](docs/09-tech-selection-guide.md)**：

| 技术方案 | 核心优势与最适用场景 | 刻意取舍 / 不适合的场景 |
| :--- | :--- | :--- |
| **`ZeroMQ (libzmq)`** | **Python/Go/C++ 跨语言内部胶水**、PUB/SUB/ROUTER 多种拓扑开箱即用 | 走私有 ZMTP 协议，**不能直连交易所标准 TCP**；WS 属 Draft/ZWS 非通用 Web 服务；后台 I/O 线程 + HWM 队列不适合实盘报单热路径 |
| **改进版 `tcpshm`** | **同机 SHM 亚微秒级（~0.34 μs）极限 IPC**；TCP 模式内置 Seq/Ack **断线自动重传不丢在途消息** | 私有双端协议无法直连第三方外部接口；纯忙轮询占核，不适合海量并发与公网 |
| **当前改进版 `pollnet`** | **跨物理机标准 TCP/UDP/组播低延迟与零堆分配**（单连接 p50 5.9 μs / 64 连接 Epoll avg 7.3 μs）、**可与 `tcpshm` 单核共驱**、支持内存确定性回放 | 无 SHM 共享内存，无内置 HTTP/WebSocket/TLS（公网加密请前置网关或用通用库） |
| **`libhv` / `libuv` / `Asio + Beast`** | **公网服务端、原生 HTTPS / `wss://` (TLS)、HTTP/2、C++20 协程 (`Asio`)、异步磁盘 (`libuv`)** 与高并发业务后台 | 包含通用事件调度/协程/堆分配与 TLS 开销，不适合微秒级无锁忙轮询交易核心 |

## 快速示例

### 1. 基础 Echo 服务与高频零拷贝拆帧

```cpp
#include <iostream>
#include <span>
#include "pollnet/socket.h"

struct EchoHandler {
    size_t onData(pollnet::TcpConnection<>& conn, std::span<const uint8_t> data) {
        (void)conn.writeNonblock(data);
        return data.size();  // 返回已消费字节数
    }
};

int main() {
    using namespace std::chrono_literals;
    pollnet::TcpServer<> server;
    if (!server.listen({.host = "127.0.0.1", .port = 1234, .recv_timeout = 10s})) {
        std::cerr << server.lastError() << '\n';
        return 1;
    }
    EchoHandler handler;
    while (true) server.poll(handler);
}
```

### 2. 后端一行切换 + 多通道单时钟 HFT 主循环

完整可运行闭环示例见 [hft_strategy_demo.cpp](examples/hft_strategy_demo.cpp)（串联 `TscClock`、`PollGroup`、双路 UDP `SO_TIMESTAMPNS` 行情 + `FeedArbiter`、`MemoryBackend` 报单网关及 `HeartbeatTracker`）：

```cpp
#include "pollnet/hft.h"
#include "pollnet/memory.h"

// 运行时切换到 BusyPollBackend / EventLoopBackend / MemoryBackend 仅需修改这一行别名
using OrderClient = pollnet::BasicTcpClient<pollnet::BusyPollBackend,
                                            pollnet::EmptyUserData, 4096, 65536>;

pollnet::TscClock clk;
clk.calibrate();  // 标定用户态 RDTSC 纳秒比例

pollnet::FeedArbiter<uint64_t> arbiter{1};
pollnet::UdpSocket<1500> feed_a, feed_b;
OrderClient order_cli;

auto on_feed_a = [&](std::span<const uint8_t> data, const pollnet::Endpoint&, int64_t rx_ns) {
    // 提取行情 seq，仲裁为 Accept/Gap 时触发报单并对比 rx_ns 计算机内延迟
};
auto on_feed_b = [&](std::span<const uint8_t> data, const pollnet::Endpoint&, int64_t rx_ns) {
    // B 路先到则由 B 路触发，A 路随后到达自动判定 Duplicate 并统计胜率
};

// 每轮 pollOnce 仅采样一次时钟并编译期依次步进全部通道
auto pg = pollnet::makePollGroup(clk,
                                 pollnet::bindChannel(feed_a, on_feed_a),
                                 pollnet::bindChannel(feed_b, on_feed_b),
                                 pollnet::bindChannel(order_cli, order_handler));
// pg.run(running, /*pin_cpu=*/2);
```

### 3. 纯内存确定性回放与单元测试 (`memory.h`)

```cpp
#include "pollnet/memory.h"

using MemConn = pollnet::MemoryConnection<pollnet::EmptyUserData, 4096, 1024>;
MemConn conn;
conn.open(/*now=*/0, pollnet::Endpoint::loopback(9000),
          /*send_timeout=*/std::chrono::milliseconds{10},
          /*recv_timeout=*/std::chrono::milliseconds{50});

conn.feedIncoming(history_chunk_1);
conn.poll(strategy_handler, /*now=*/1'000'000);   // 传入虚拟时间推进
conn.setWriteLimit(64);                           // 模拟部分写与 EAGAIN 背压
conn.poll(strategy_handler, /*now=*/60'000'000);  // 无真实 sleep 直接验证超时逻辑
```

## 集成到其他项目

`pollnet` 为纯 **header-only** 库（无 `.cpp` 源文件、零第三方依赖），可通过以下两种方式集成：

### 方式一：直接拷贝头文件（如放到 `third_party/pollnet/`）

将 `include/pollnet/` 目录拷贝至目标项目（包含 `core.h`、`socket.h`、`eventloop.h`、`backend.h`、`hft.h`、`memory.h`），内部通过 `"pollnet/..."` 互相引用，只需将 `third_party` 加入 include 搜索路径即可：

```cmake
add_executable(your_app src/main.cpp)

target_include_directories(your_app PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party
)

target_compile_features(your_app PRIVATE cxx_std_20)

if(WIN32)
    target_link_libraries(your_app PRIVATE ws2_32)
endif()
```

代码中按需包含：

```cpp
#include "pollnet/socket.h"     // TcpClient / TcpServer / UdpSocket
#include "pollnet/eventloop.h"  // EventLoopTcpServer
#include "pollnet/backend.h"    // BasicTcpServer / BasicTcpClient / 后端策略切换
#include "pollnet/hft.h"        // TscClock / PollGroup / FeedArbiter / HeartbeatTracker
#include "pollnet/memory.h"     // MemoryConnection / MemoryBackend（确定性回放与无 Socket 单测）
```

### 方式二：作为 CMake 子目录引入

将仓库放到子目录并通过 `add_subdirectory` 引入时，示例、测试与基准目标会自动关闭，直接链接 `pollnet::pollnet` 即可：

```cmake
add_subdirectory(third_party/pollnet)
target_link_libraries(your_app PRIVATE pollnet::pollnet)
```

### 集成注意事项

- **C++20 标准库支持**：使用了 `<concepts>`、`<span>`、`<ranges>`、`<format>`，需使用支持完整 C++20 特性集的编译器（如 GCC 13+ / Clang 16+ / MSVC 2022）。
- **系统库链接**：Linux 下无需额外链接第三方或系统网络库；Windows 下 MSVC 会通过 `#pragma comment(lib, "ws2_32.lib")` 自动链接，但 MinGW 会忽略该指令，建议在 CMake 中统一通过 `if(WIN32)` 显式链接 `ws2_32`。
- **Windows `<windows.h>` 包含顺序**：若业务代码同时包含 `<windows.h>`，请先包含 `"pollnet/socket.h"`（或在包含 `<windows.h>` 前定义 `WIN32_LEAN_AND_MEAN`），避免旧版 `<winsock.h>` 与 `<winsock2.h>` 冲突。

## 目录结构

```text
.
├── docs/                          # 分章节使用文档（入门 / 协议 / 后端 / HFT 金融场景 / 内存回放）
├── include/pollnet/
│   ├── core.h                     # 后端无关核心：Endpoint、IoSlice、Options、Concepts、3 种拆帧器
│   ├── socket.h                   # Linux + Windows 忙轮询后端（TCP + 统一 UdpSocket + SO_TIMESTAMPNS）
│   ├── eventloop.h                # 跨平台 EventLoop 后端（Linux epoll / Windows WSAPoll）
│   ├── backend.h                  # 后端策略外观层（BasicTcpServer/Client + BusyPoll/EventLoopBackend）
│   ├── hft.h                      # HFT 扩展层（TscClock、PollGroup、FeedArbiter、HeartbeatTracker）
│   └── memory.h                   # 纯内存确定性回放后端（MemoryConnection/Server/Client/Backend）
├── examples/                      # TCP / UDP / 拆帧器 / HFT 综合闭环示例程序
├── tests/                         # 模块化单元测试 (TCP/UDP/Framer/HFT/Memory/ODR)
├── benchmarks/
│   ├── bench_common.h             # Benchmark 公共计时、绑核与统计工具
│   └── bench.cpp                  # 性能基准程序 (CMake target: pollnet_bench)
├── .github/workflows/ci.yml       # Linux (GCC/Clang/ASan+UBSan/-fno-exceptions) & Windows CI
├── .github/workflows/release.yml
└── CMakeLists.txt
```

## 构建与测试

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Debug
cmake --build build -j
ctest --test-dir build --output-on-failure
```

Windows (MSVC):

```powershell
cmake -S . -B build
cmake --build build --config Debug -j
ctest --test-dir build -C Debug --output-on-failure
```

## 性能基准（支持跨平台 CPU 绑核）

```bash
cmake -S . -B build-rel -DCMAKE_BUILD_TYPE=Release
cmake --build build-rel --target pollnet_bench -j
./build-rel/pollnet_bench --warmup 5000 --iters 50000 --throughput-iters 200000 --payload 64 --server-cpu 2 --client-cpu 4
```

## todo

- [x] Add udp examples
- [x] C++20 & cross-platform hardening + unit tests
- [x] Modular C++20 v2.0 API refactoring (`core.h` + `socket.h`)
- [x] Performance benchmark (`pollnet_bench`)
- [x] Eventloop version (`include/pollnet/eventloop.h`)
- [x] Zero-overhead framing adapters (`FixedFrameHandler` / `LengthPrefixedHandler` / `DelimiterFrameHandler`) & `framer_demo`
- [x] Backend policy facade (`include/pollnet/backend.h`)
- [x] HFT utilities (`TscClock` / `PollGroup` / `FeedArbiter` / `HeartbeatTracker`) & kernel UDP `SO_TIMESTAMPNS`
- [x] Deterministic in-memory replay backend (`include/pollnet/memory.h`) & `hft_strategy_demo`
