# 第 3 章：UDP、组播与内核批量收发

在金融行情接入、内部状态广播与监控遥测场景中，UDP 因为**无连接开销、无队头阻塞（Head-of-Line Blocking）、天然支持组播（Multicast）一对多扇出**而成为绝对主力。

`pollnet` 通过统一的模板类 `pollnet::UdpSocket<RecvBufSize>`（默认 `RecvBufSize = 1500`）同时覆盖单播、Connected UDP、组播收发、批量 `sendmmsg`/`recvmmsg` 以及 Linux 内核时间戳打点。

> 可结合示例源码阅读：[udp_server.cpp](../examples/udp_server.cpp)、[udp_client.cpp](../examples/udp_client.cpp) 与 [udp_multicast.cpp](../examples/udp_multicast.cpp)。

---

## 3.1 `UdpOptions` 全字段与低延迟预设

| 字段 | 默认值 | 说明 |
| :--- | :--- | :--- |
| `bind_ip` / `bind_port` | `"0.0.0.0"` / `0` | 本地绑定 IP 和端口（`0` 由内核随机分配，可用 `localPort()` 取回） |
| `dest_ip` / `dest_port` | `{}` / `0` | **填写后底层调用 UDP `connect()` 锁定默认对端**，随后可用更短路径的 `send()`/`recv()`/`sendBatch()`/`recvBatch()`；留空则使用 `sendTo()`/`recvFrom()` 收发任意对端 |
| `multicast_group_ip` | `{}` | 填写 D 类组播地址（如 `"239.255.0.1"`）后，自动加入该组播组（`IP_ADD_MEMBERSHIP`）并开启 `SO_REUSEADDR` |
| `multicast_interface_ip` | `{}` | 接收组播所使用的本地网卡 IP；**多网卡行情机务必显式指定行情网口 IP**，否则内核可能走默认路由网卡导致一包都收不到！ |
| `iface` | `{}` | 可选绑定设备名（Linux `SO_BINDTODEVICE`） |
| `multicast_ttl` | `64` | 组播报文跳数（通常机房局域网发包设为 `1`，避免误穿透路由器） |
| `busy_poll_us` | `0` | Linux 下启用 `SO_BUSY_POLL` 忙轮询微秒数（如 `50`） |
| `recv_buf_bytes` / `send_buf_bytes` | `0` / `0` | 内核 `SO_RCVBUF` / `SO_SNDBUF`；**行情突发强烈建议调大 `recv_buf_bytes`（如 `1024 * 1024`）** 以防内核缓冲溢出静默丢包 |
| `enable_rx_timestamp` | `false` | Linux 下开启 `SO_TIMESTAMPNS`，使 `recvWithTimestamp()` 提取到精确到纳秒的内核级收包时间 |

### 两个快捷低延迟预设

```cpp
// 组播行情低延迟接收端（1MiB 内核接收缓冲 + 50us busy poll）
auto rx_opts = pollnet::UdpOptions::lowLatencyRecv(
    "0.0.0.0", 12345, /*mcast_group=*/"239.255.0.1", /*mcast_iface=*/"10.0.1.5");
rx_opts.enable_rx_timestamp = true;

// 低延迟单播/组播发送端（256KiB 发送缓冲，multicast_ttl=1）
auto tx_opts = pollnet::UdpOptions::lowLatencySend("239.255.0.1", 12345);
```

> **Windows 组播注意点**：Windows 不允许将 UDP socket 直接 `bind` 到组播 D 类 IP 上；当设置了 `multicast_group_ip` 时，`pollnet` 已自动兼容处理 `INADDR_ANY` 绑定行为，你的上层代码无需为双平台写 `#ifdef`。

---

## 3.2 四种典型收发模式

### 模式 1：无连接收发（服务端收多个对端请求并按对端地址回包）
不填 `dest_ip`，使用 `recvFrom` 获取对端 `Endpoint`，然后用 `sendTo` 定点回复：

```cpp
pollnet::UdpSocket<1500> srv;
srv.open({.bind_ip = "0.0.0.0", .bind_port = 9001});

srv.recvFrom([&](std::span<const uint8_t> pkt, const pollnet::Endpoint& peer) {
    (void)srv.sendTo(pkt, peer);  // 回显给这个具体客户端
});
```

### 模式 2：Connected UDP（点对点固定通道）
填写 `dest_ip` / `dest_port` 后，内核会预先缓存路由表且自动过滤非目标源的包，直接使用无地址参数的 `send` 和 `recv` 更快：

```cpp
pollnet::UdpSocket<1500> cli;
cli.open({.bind_ip = "0.0.0.0", .bind_port = 0, .dest_ip = "127.0.0.1", .dest_port = 9001});

std::string_view hello = "ping";
(void)cli.send(pollnet::IoSlice{hello});
(void)cli.recv([](std::span<const uint8_t> reply) {
    // 处理回复
});
```

### 模式 3：POD 结构体零样板收发（`sendStruct` / `recvStruct`）
当协议包恰好是一个定长结构体时（如内部定长行情 Tick），不必手写 `memcpy` 和包长判断：

```cpp
struct MarketTick {
    uint64_t seq;
    int64_t price_x100;
};

// 发送端：
MarketTick t{101, 452300};
(void)tx.sendStruct(t);                    // 已 connect 到默认目的地址
// 或 (void)tx.sendStructTo(t, target_ep); // 指定目标 Endpoint

// 接收端：自动校验数据报长度恰好等于 sizeof(MarketTick)，不符自动忽略
bool got = rx.recvStruct<MarketTick>([](const MarketTick& tick, const pollnet::Endpoint& peer) {
    // 也支持只收 1 个参数的 lambda：[](const MarketTick& tick) { ... }
});
```

### 模式 4：组播加入接收（金融行情核心模式）
参考 [udp_multicast.cpp](../examples/udp_multicast.cpp)：
```cpp
pollnet::UdpSocket<2048> mcast_rx;
mcast_rx.open({
    .bind_ip = "0.0.0.0",
    .bind_port = 12345,
    .multicast_group_ip = "239.255.0.1",
    .multicast_interface_ip = "10.0.1.5",  // 行情专用万兆网卡 IP
    .recv_buf_bytes = 4 * 1024 * 1024
});
```

---

## 3.3 高吞吐批量收发：`sendBatch` / `recvFromBatch`

开盘瞬间行情如洪水涌来时，每收 1 个 UDP 报文就触发 1 次 `recvfrom()` 系统调用，内核态/用户态上下文切换会成为主要开销。

`pollnet` 的批量接口在 **Linux 下自动编译为一次 `sendmmsg` / `recvmmsg` 系统调用收发最多 `MaxBatch` 个包**（Windows 与非 Linux 平台自动循环回退，接口完全一致）：

```cpp
// 1. 批量收包：最多一次收 16 个包，缓冲直接在栈上对齐分配，零堆分配
size_t count = mcast_rx.recvFromBatch<16>(
    [](std::span<const uint8_t> pkt, const pollnet::Endpoint& from) {
        // 依次处理这批收到的每一个完整 UDP 报文
    });

// 若已连接固定对端，还可用无需解析来源地址的 recvBatch<16>([](std::span<const uint8_t> pkt){ ... });

// 2. 批量发包（IoSlice 数组提交）
std::array<pollnet::IoSlice, 4> batch_pkts{/* ... */};
size_t sent_cnt = tx.sendBatch(batch_pkts);
// 或指定目标端：tx.sendToBatch(batch_pkts, dst_ep);
```

> **编译期安全限制**：`MaxBatch` 允许范围为 `[1, 64]`，且栈上总临时数组 `MaxBatch * RecvBufSize <= 256 KiB`（由 `static_assert` 编译期强校验，防止大模板参数撑爆线程栈）。因此若 `RecvBufSize = 8192`，`MaxBatch` 最大可设为 `32`。

---

## 3.4 内核收包时间戳 `recvWithTimestamp`

为了精确拆解 **“外部网络到达本机 -> 本机策略处理发出”** 的延迟，需要知道内核何时收到了这个 UDP 包（而不是我们在应用层循环轮询到它时的时间）。

```cpp
pollnet::UdpSocket<1500> rx;
rx.open({.bind_ip = "127.0.0.1", .bind_port = 9002, .enable_rx_timestamp = true});

(void)rx.recvWithTimestamp(
    [](std::span<const uint8_t> data, const pollnet::Endpoint& peer, int64_t rx_ts_ns) {
        // Linux: rx_ts_ns 来自内核辅助控制消息 SCM_TIMESTAMPNS（高精度纳秒时间戳）
        // 非 Linux 或未启用选项时：自动平滑回退到 pollnet::now_ns()
    });
```

> 金融场景深入解读见 [第 6 章：HFT 金融场景实战指南](06-hft-financial-guide.md) 第 6.3 节“Wire-to-Order 全链路延迟拆解”。

---

## 下一步阅读

- 掌握三大编译期零开销协议拆帧器，彻底告别繁琐的字节流状态机：[第 4 章：协议拆帧器与零拷贝解析](04-framing-protocols.md)
