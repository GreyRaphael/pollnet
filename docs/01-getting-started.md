# 第 1 章：快速上手与核心设计理念

本章帮助你在 **5 分钟内把项目接进工程并跑通第一个示例**，同时用通俗语言解释 `pollnet` 背后的架构原则，让你后续写业务代码时“知其然也知其所以然”。

---

## 1.1 环境与编译要求

- **操作系统**：Linux（完整支持）与 Windows（完整支持）
- **编译器**：支持完整 C++20 标准库（`<concepts>`、`<span>`、`<ranges>`、`<format>`）：
  - Linux：GCC 13+ / Clang 16+
  - Windows：Visual Studio 2022 (MSVC 19.30+)
- **异常策略**：库内全部代码 **完全兼容 `-fno-exceptions`**（不会抛出任何 C++ 异常），可安全嵌入禁用异常的实时系统或高频引擎中。

---

## 1.2 接入项目的两种方式

`pollnet` 是**纯 Header-Only** 库，没有任何 `.cpp` 需要提前编译，也零第三方依赖。

### 方式 A：CMake 子目录引入（推荐）

将仓库放入项目的 `third_party/pollnet/`，只需两行即可（作为子目录引入时，`pollnet` 自身的示例、测试和 Benchmark 构建会自动关闭，不会污染主工程）：

```cmake
add_subdirectory(third_party/pollnet)
target_link_libraries(your_app PRIVATE pollnet::pollnet)
```

`pollnet::pollnet` 会自动声明 C++20 标准要求、配置 `include/` 搜索路径，并在 Windows 平台自动链接 `ws2_32`。

### 方式 B：直接拷贝头文件（适合极简构建或无 CMake 项目）

直接将 [include/pollnet/](../include/pollnet) 目录复制到你工程的头文件搜索路径下，代码中按需 `#include` 对应头文件即可：

```cpp
#include "pollnet/socket.h"     // 标准忙轮询 TcpClient / TcpServer / UdpSocket（自动包含 core.h）
#include "pollnet/eventloop.h"  // 跨平台 EventLoopTcpServer（自动包含 socket.h）
#include "pollnet/backend.h"    // 策略外观 BasicTcpServer / BasicTcpClient
#include "pollnet/hft.h"        // TscClock / PollGroup / FeedArbiter / HeartbeatTracker
#include "pollnet/memory.h"     // MemoryConnection / MemoryBackend
```

Linux 下单文件直接编译运行（例如直接编译示例）：
```bash
g++ -std=c++20 -O2 -fno-exceptions -Iinclude examples/tcp_server.cpp -o tcp_server
```

> **Windows 集成注意事项**：
> 1. MinGW 编译器会忽略 `#pragma comment(lib, "ws2_32.lib")`，因此 CMake 中建议统一写上 `if(WIN32) target_link_libraries(your_app PRIVATE ws2_32) endif()`。
> 2. 如果你的业务代码也要 `#include <windows.h>`，**请务必把 `"pollnet/..."` 放在 `<windows.h>` 之前**，或在 `<windows.h>` 前定义 `WIN32_LEAN_AND_MEAN` 与 `NOMINMAX`，防止旧版 `<winsock.h>` 和 `<winsock2.h>` 发生类型重定义冲突。

---

## 1.3 第一个程序：5 分钟写完 TCP Echo 服务端

传统的网络库（如 `libuv` / `libevent` / `Asio`）往往需要注册一堆回调函数、管理堆上的会话对象指针或智能指针。而在 `pollnet` 中，一个服务端只需要一个 **栈对象 + Handler 结构体**：

```cpp
#include <iostream>
#include <span>
#include "pollnet/socket.h"

// 1. 定义消息处理器：最小实现只需要这 1 个 onData 方法！
struct EchoHandler {
    size_t onData(pollnet::TcpConnection<>& conn, std::span<const uint8_t> data) {
        // 原样回发收到的数据（非阻塞写入）
        (void)conn.writeNonblock(data);
        // 返回本次实际消费的字节数；未消费的字节框架会自动保留并与下次收到的数据拼接
        return data.size();
    }
};

int main() {
    using namespace std::chrono_literals;

    pollnet::TcpServer<> server;
    if (!server.listen({.host = "127.0.0.1", .port = 9000, .recv_timeout = 30s})) {
        std::cerr << "listen failed: " << server.lastError() << '\n';
        return 1;
    }

    EchoHandler handler;
    while (true) {
        server.poll(handler);  // 非阻塞步进一次：处理新连接、读数据、检查超时
    }
}
```

### 配对的 TCP Echo 客户端

有了上面的服务端，只需再写一个 `EchoClientHandler` + `pollnet::TcpClient<>`，就能组成完整的 Client ↔ Server 闭环（含非阻塞建连、自动重连与回显接收）：

```cpp
#include <chrono>
#include <iostream>
#include <span>
#include <string_view>
#include "pollnet/socket.h"

struct EchoClientHandler {
    pollnet::TcpClient<>& client;

    void onConnect(pollnet::TcpConnection<>& conn) {
        std::cout << "connected to server!\n";
        // 建连成功后发送一条测试消息（推荐统一用 sendParts / writeNonblock）
        (void)conn.sendParts(std::string_view{"hello pollnet"});
    }

    size_t onData(pollnet::TcpConnection<>&, std::span<const uint8_t> data) {
        std::string_view echo{reinterpret_cast<const char*>(data.data()), data.size()};
        std::cout << "echo reply: " << echo << '\n';
        return data.size();
    }

    void onConnectFailed() {
        std::cout << "connect failed: " << client.lastError() << '\n';
    }

    void onDisconnect(pollnet::TcpConnection<>& conn) {
        std::cout << "disconnected: " << conn.lastError() << '\n';
    }
};

int main() {
    using namespace std::chrono_literals;

    pollnet::TcpClient<> client;
    // 注意：connect() 仅校验并保存连接配置，真正发起异步建连与重连由后续 poll() 驱动
    if (!client.connect({.host = "127.0.0.1", .port = 9000, .retry_interval = 1s})) {
        std::cerr << "invalid options: " << client.lastError() << '\n';
        return 1;
    }

    EchoClientHandler handler{client};
    while (true) {
        client.poll(handler);
    }
}
```

在两个终端中分别编译运行即可观察交互（若先启动 Client 再启动 Server，Client 会每隔 `1s` 自动重试直到握手成功）：
```bash
# 终端 1（服务端）：
g++ -std=c++20 -O2 -fno-exceptions -Iinclude echo_server.cpp -o echo_server && ./echo_server
# 终端 2（客户端）：
g++ -std=c++20 -O2 -fno-exceptions -Iinclude echo_client.cpp -o echo_client && ./echo_client
```

看看上面这段代码有几个令人耳目一新的地方：
- **没有 `shared_ptr`、没有 `new`**：所有连接对象与缓冲区均静态内嵌在 `TcpServer<>` 对象内部，随作用域自动析构释放。
- **使用 C++20 Designated Initializers（指定初始化器）**：`{.host = "127.0.0.1", .port = 9000, .recv_timeout = 30s}`，只写关心的配置，其余自动取合理默认值。
- **使用 `std::chrono::milliseconds` 字面量**：`30s`、`500ms` 类型安全且支持亚秒级超时，告别“传 3000 到底是毫秒还是微秒”的困惑。
- **不需要写全生命周期回调**：如果你不关心 `onConnect` / `onDisconnect` / `onRecvTimeout`，直接不写，框架会在**编译期**通过 `if constexpr` 跳过调用，零运行时开销。

---

## 1.4 理解 pollnet 的核心设计哲学

对于刚接触系统的同学，只需记住下面 **四个关键词**，就能准确把握 `pollnet` 的行为特征：

### 1. 主动步进（Polling / 反应器由调用方掌握）
`pollnet` 不会悄悄在后台创建工作线程，也不会自己启动阻塞死循环去接管你的 CPU。
**什么时候网络 I/O 发生，完全由你在自己的主循环里调用 `.poll(handler)` 来决定。**
这样做有三个巨大好处：
- **零锁与单线程亲和**：网络收发和业务逻辑跑在同一条线程上，不需要任何互斥锁（Mutex）或跨线程无锁队列来同步数据。
- **可被外部组合调度**：你可以把 TCP、UDP、行情仲裁、策略逻辑全部放在同一个单核单线程 `while` 循环（或 `PollGroup`）里依次触发，毫无线程切换开销。
- **完全确定性**：配合纯内存后端，即使没有真实时间和网络，也能精确控制何时步进、何时超时。

### 2. 零堆分配（Zero Heap Allocation）
无论是连接数组（`MaxConns`）、单条连接的接收缓冲区（`RecvBufSize`），还是可选发送环形缓冲（`SendBufSize`），全部通过 **模板非类型参数** 在编译期固定大小并连续排布在对象内存里：
- 热路径运行期间 **零 `malloc`/`free`/`new`/`delete`**。
- 没有内存碎片，CPU L1/L2 Cache 命中率极高，彻底消除因内存分配器锁竞争导致的偶发长尾抖动。

### 3. 编译期静态多态（Concepts 代替虚函数）
你可能注意到 `EchoHandler` 并没有继承某个 `ITcpHandler` 基类，也没有 `override` 任何虚函数：
- `pollnet` 使用 C++20 的 `concept`（例如 `TcpHandler<Handler, Conn>`）在编译期约束并直接调用你的 `Handler` 方法。
- `server.poll(handler)` 内联展开后没有任何 `vptr` 间接跳转，编译器能够把你的拆包和业务回调直接内联进 `poll` 循环里！

### 4. 核心基础工具（`core.h`）

在进入第 2 章前，先认识 `core.h` 中最常用的 4 个基础工具类型：

| 工具 | 作用与常见用法 |
| :--- | :--- |
| **`pollnet::Endpoint`** | 轻量 IPv4 + 端口封装：`Endpoint::from("192.168.1.10", 8080)`（返回 `std::optional<Endpoint>`）、`Endpoint::loopback(port)`、`Endpoint::any(port)`；支持 `.ip()`、`.port()`、`.to_string()`、`==` 比较。 |
| **`pollnet::IoSlice` 与 `ByteRange`** | 跨平台聚集写视图（等价于统一版的 `iovec` / `WSABUF`）。只要是连续内存字节容器（如 `std::string`、`std::string_view`、`std::vector<uint8_t>`、`std::array<std::byte, N>`、`std::span<const uint8_t>`），都满足 `ByteRange` 概念，**无需拷贝即可直接隐式转成 `IoSlice`**。 |
| **`pollnet::SendPart`** | 涵盖 `IoSlice`、所有 `ByteRange` 容器以及所有可平凡拷贝的 POD 结构体（如协议包头 `MsgHeader`）。用于连接上的可变参聚集写 `conn.sendParts(hdr, body)`。 |
| **`pollnet::pinThread(int cpu_id)`** | 跨平台（Linux `sched_setaffinity` / Windows `SetThreadAffinityMask`）把当前线程绑定到指定物理核，避免操作系统把线程调度到不同核心上造成 Cache 失效。 |
| **`pollnet::now_ns()`** | 基于 `std::chrono::steady_clock` 的单调纳秒时间戳，保证时钟单调递增，不受系统 NTP 校时跳变影响。 |

---

## 下一步阅读

- 学会写完整的生产级 TCP 服务端和断线重连客户端：[第 2 章：TCP 编程基础与生产实践](02-tcp-basics.md)
- 构建本项目自身运行测试与示例：[根目录 README.md](../README.md)
