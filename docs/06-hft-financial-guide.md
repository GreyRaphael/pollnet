# 第 6 章：HFT 高频交易金融场景实战指南

> **写给刚入职团队的同学**：即使你此前完全没有接触过量化金融或高频交易（High-Frequency Trading, HFT），本章也会从最基本的市场微观结构与交易链路讲起，再带你把每一个真实金融场景一一对应到 [hft.h](../include/pollnet/hft.h) 与 [socket.h](../include/pollnet/socket.h) 的具体能力上。

---

## 6.1 零基础科普：一条量化高频交易链路长什么样？

与电商、社交或常规互联网并发后端（追求高 QPS，能容忍几十毫秒偶尔卡顿）完全不同，高频量化引擎的整个核心闭环——业内称为 **Tick-to-Trade（收到行情到发出订单）**——发生在一瞬间：

```mermaid
flowchart LR
    EX["交易所撮合引擎\n(上交所/深交所/期货所等)"] -->|"A路 + B路 UDP 冗余组播行情"| NIC["主机万兆/超低延迟网卡"]
    NIC -->|"内核收包时间戳 SO_TIMESTAMPNS"| FH["行情接收与去重仲裁\nFeedArbiter + UdpSocket"]
    FH -->|"清洗后的连续序列 Tick"| STRAT["单线程策略与订单簿\nOrderBook · 信号计算 · 事前风控"]
    STRAT -->|"TCP 二进制协议 sendParts"| GW["交易所报单网关 / 柜台\n(HeartbeatTracker 保活)"]
    GW -->|"成交/撤单回报 ExecReport"| STRAT
```

### 为什么团队要拼那“几微秒”？
在电子化集中竞价市场中，交易所按 **价格优先、时间优先** 撮合订单。例如在以下常见策略场景中：
- **做市商（Market Making）报价更新**：当期货主连合约价格刚跳动 1 个最小变动价位，做市商必须赶在“有毒流量（Adverse Flow）”把你的旧报价吃掉之前完成**撤旧单、挂新单**。慢了 5 微秒，原本准备撤回的便宜单就会被手更快的对手方打穿导致亏损。
- **跨品种 / 期现货套利**：关联品种之间出现短暂定价偏差，全市场几十家策略都在盯着同一张盘口快照。只有跑在最前面的几笔订单能成交，排在后面的订单要么“踏空”，要么在价差收敛时反向成交。

> **关键认知差异**：在互联网后端，“P50 平均 2ms、P999 50ms”可能是优秀系统；但在 HFT 中，哪怕平均延迟只有 3 微秒，只要某次 `malloc` 或线程切换导致 **P99.9 抖到 80 微秒**，那一瞬间发出的订单就可能因为价格已失效而产生实打实的资金损失！因此 **HFT 追求极致且稳定的 P99 / P99.9 尾延迟与低抖动（Jitter）**。

---

## 6.2 为什么 HFT 架构如此“反直觉”？（延迟杀手对照表）

新人读高频代码常会疑惑：“为什么不直接用多线程队列？为什么不用 `epoll_wait` 省点电？为什么要自己校准 RDTSC？”下面这张表直接对照“常规后端习惯”和“低延迟代价”：

| 常规编程习惯 | 在 HFT 热路径下的真实代价 | `pollnet` 对应的消除方案 |
| :--- | :--- | :--- |
| **`epoll_wait(timeout > 0)` 阻塞等数据** | 内核挂起线程并在事件到来时重新唤醒调度，往往引入 **5~30 μs** 不可控唤醒抖动 | 热核采用 `BusyPollBackend` / `TcpServer` + `pinThread(cpu_id)`，配合 `SO_BUSY_POLL` |
| **使用 `std::shared_ptr` / `std::vector` 频繁 `new`** | 堆分配器的互斥锁竞争与缺页中断会制造 **数十微秒级尖刺** | 连接池、`recvbuf_`、`SendBufSize` 环及拆帧器全程 **零堆分配** |
| **多线程拆解“收行情线程 → 队列 → 策略线程 → 队列 → 发单线程”** | 两次跨核原子队列同步 + L1/L2 Cache 缓存行失效，平白浪费 **几百纳秒至数微秒** | **`PollGroup` 单核单线程** 把行情、策略、报单全部折叠在同一个紧密轮询循环中 |
| **依赖操作系统默认 TCP 行为** | Linux Nagle 算法攒小包 + 延迟 ACK 机制可能把交互请求-响应拖慢 **40ms** | 连接创建即强启 `TCP_NODELAY`，`lowLatency*` 预设再打开 Linux **`TCP_QUICKACK`** |
| **每条通道每次都调用 `std::chrono::steady_clock::now()`** | 大量冗余 `clock_gettime` 耗时及多个通道各自拿到微小错位的时间戳 | **`TscClock`** 用户态 `RDTSC` 读取 + **`PollGroup`** 单轮循环只采集 1 次时钟分发全通道 |
| **收到包就发一条，用 `send()` 系统调用分别发包头和包体** | 连续两次 `send` 增加一次内核态切换，甚至因切分发送触发内核延迟交互 | **`conn.sendParts(hdr, body)`** 在一次聚集写调用中发完（零中间缓冲拷贝） |

---

## 6.3 五大真实金融场景与 `pollnet` 落地实战

下面把交易所通信与策略主循环最常见的 5 个生产课题逐一拆解落地。

---

### 场景 1：交易所 A/B 双路冗余 UDP 组播行情仲裁（`FeedArbiter`）

#### 金融业务背景
几乎所有主流交易所或低延迟行情专线都会提供 **物理上完全独立的两套行情通道（A 路和 B 路）**：两路走不同的交换机和光纤，广播着 **内容完全一致、带有递增全局序列号 `seq` 的行情报文**。为什么要花两倍网络成本同时收两路？
1. **高可用容灾**：任意一根光纤闪断、某台交换机轻微拥塞，另一路依然毫秒不差地送达。
2. **微突发择优（谁快听谁的）**：某一时刻 A 路可能刚好少经过一个缓冲区领先 B 路 3 微秒，下一秒可能 B 路反超 A 路 2 微秒。我们希望 **永远抢先消费每一号包最早到达的那一路**，把晚到的那一路作为冗余包静默丢弃；同时若两路都漏了某一个号（`Gap`），必须立刻识别出发生了真丢包并触发快照补齐或风险报警！

#### `pollnet` 代码落地
`pollnet::FeedArbiter<SeqT>`（见 [hft.h](../include/pollnet/hft.h)）用 64 字节左右零堆分配状态实现 O(1) 仲裁：

```cpp
#include "pollnet/hft.h"

// 模式 A：明确从第 1 号包开始（例如开盘前启动，或者已完成盘中快照同步确定下一预期 seq）
pollnet::FeedArbiter<uint64_t> arbiter{1};

// 模式 B：盘中随时重启接入，首包到达什么 seq 就自动对齐期望下一号（seq + 1）
// auto arbiter = pollnet::FeedArbiter<uint64_t>::autoSync();

auto handle_packet = [&](uint8_t feed_id, uint64_t seq, const MarketTick& tick) {
    // feed_id: 0 表示 A 路，1（非 0）表示 B 路
    switch (arbiter.onPacket(feed_id, seq)) {
        case pollnet::FeedDecision::Accept:
            // 正好是期待的下一号行情！立即更新本地 OrderBook 并触发策略信号
            on_tick_update(tick);
            break;

        case pollnet::FeedDecision::Duplicate:
            // 另一路已经抢先到达处理过了（或迟到的过期包），零代价直接丢弃
            break;

        case pollnet::FeedDecision::Gap:
            // 严重事件：seq > expected_seq，说明 A/B 两路都丢失了中间序号的行情！
            // 注意：arbiter 会自动把 expected_seq 前进到 seq + 1 以便不卡死后续行情，
            //       业务层应在此上报告警、暂停危险开仓策略或发起 TCP 重传补单/快照刷新！
            on_market_data_gap(arbiter.expectedSeq(), seq);
            on_tick_update(tick);
            break;
    }
};
```

#### 盘中网络质量监控
随时读取 `const auto& st = arbiter.stats();` 写入日志/Prometheus 指标：
- `st.feed_a_wins` / `st.feed_b_wins`：如果平时 A/B 基本五五开，突然某天 B 路胜出率暴涨到 99%，就证明 A 路网卡或机房光模块/交换机出现了隐性排队劣化！
- `st.duplicates`：正常冗余率指标；若显著偏低则可能其中一路已经断流（单边在工作，失去了冗余保护）。
- `st.gaps`：两路并发丢包数（生产行情机最核心告警指标之一，原则上开盘期间应为 `0`）。

---

### 场景 2：机房 Wire-to-Order 延迟统计与故障定界（`SO_TIMESTAMPNS`）

#### 金融业务背景
线上策略汇报“今天下单似乎慢了 10 微秒”，团队很容易陷入扯皮：到底是交易所慢了、机房交换机拥塞、网卡中断卡住了，还是策略算法循环自己写了慢代码？
要客观定界，需要两个时间点的高精度拆解：
1. **内核收到数据包的时刻（Kernel RX Time）**：在 Linux 开启 `enable_rx_timestamp = true` 后，内核在网卡软中断收包存入 socket 队列的那一刻，会把纳秒时间戳写进 `SCM_TIMESTAMPNS` 随数据包一同传给应用层（`recvWithTimestamp`）。即便用户态循环当时正忙着算别的信号晚了 5 微秒才 `recv`，内核打下的依然是“刚到本机协议栈那一刻”的真实时间。
2. **A/B 两路到达 Skew 与用户态处理耗时**：
   - **时钟域提醒（重要！）**：在 Linux 上，内核 `SCM_TIMESTAMPNS` 默认使用的是 **`CLOCK_REALTIME`（系统实时墙钟）**，而 `pollnet::now_ns()` 与 `TscClock` 校准的是 **`std::chrono::steady_clock`（单调时钟）**。因此：
     - **A/B 到达相对时间差（Skew）**：同一主机上 `feed_a` 与 `feed_b` 的 `rx_ts_ns` 处于同一时钟源，可以直接互减统计“B 路比 A 路慢了几纳秒”。
     - **内核驻留/应用侧延迟评估**：不要直接用未做同源校准的 `steady_clock` 减去 `CLOCK_REALTIME`；若要测算“用户态从 `recvWithTimestamp` 返回到策略完成 `sendParts` 发单”的程序耗时，请在 `recvWithTimestamp` 回调入口和 `sendParts` 返回后统一采 **`tsc.nowNs()`** 做差值（二者同属 `TscClock` 单调时钟域，完全无系统调用开销！）；若要评估“系统墙钟口径的外部到达延迟”，`rx_ts_ns` 可直接作为可信墙钟参考（机房机器同步 PTP 后误差可控制在亚微秒级）。

```cpp
pollnet::UdpSocket<1500> feed_a;
auto opts = pollnet::UdpOptions::lowLatencyRecv("0.0.0.0", 12345, "239.255.0.1", "10.0.1.5");
opts.enable_rx_timestamp = true;
feed_a.open(opts);

feed_a.recvWithTimestamp([&](std::span<const uint8_t> pkt,
                             const pollnet::Endpoint& from,
                             int64_t rx_realtime_ns) {
    // 一进入用户态立即读取用户态纳秒时间戳，用于严谨测量机内处理耗时 (proc_end - proc_start)
    int64_t proc_start_ns = tsc.nowNs();
    process_market_tick(pkt, rx_realtime_ns);
    int64_t proc_cost_ns = tsc.nowNs() - proc_start_ns;
    record_latency_histogram(proc_cost_ns);
});
```

---

### 场景 3：单核绑核 + 多通道单时钟驱动主循环（`TscClock` + `PollGroup`）

#### 金融业务背景
一只活跃的做市或套利策略，主循环里常常需要同时照顾 **4~8 个通道**：
- 股指期货 A 路 UDP 行情、B 路 UDP 行情
- 现货/ETF 行情订阅端口
- 主交易所报单 TCP 长连接
- 备选通道 / 本地风控汇报连接

如果按传统写法把每个连接塞进不同线程，就会引入锁和上下文切换；如果全放在单线程里手动一个一个写 `if/else` 并分别调 `now()`，既容易写漏，又白白多做多次 `clock_gettime` 系统调用。

#### `pollnet` 代码落地
`PollGroup` 做了两件极致优化：
1. **一轮循环只采一次时间**：默认调用 `clock_.nowNs()` 一次，并将同一个 `int64_t now` 传给需要计时超时的所有 `BasicTcpServer` / `BasicTcpClient` 通道；
2. **编译期零开销展开**：所有通道打包存储在 `std::tuple` 内，靠 C++20 `std::apply` 折叠表达式依次步进（支持 `BasicTcpServer`、`BasicTcpClient`、`TcpServer`、`EventLoopTcpServer`、`UdpSocket`，甚至任意自定义匿名回调对象），**零堆分配、零 `std::function`、零虚函数表**。

```cpp
#include "pollnet/hft.h"

pollnet::TscClock tsc;
tsc.calibrate(std::chrono::milliseconds{20});  // 启动期 20ms 整数定点数标定，热路径纯 RDTSC 无系统调用

// 组装策略主循环全部通道（按优先级顺序排布：行情优先于普通控制台/监控）
auto pg = pollnet::makePollGroup(
    tsc,
    pollnet::bindChannel(feed_a, on_feed_a),           // UdpTimestampHandler -> 自动选 recvWithTimestamp
    pollnet::bindChannel(feed_b, on_feed_b),           // UdpTimestampHandler -> 自动选 recvWithTimestamp
    pollnet::bindChannel(order_client, order_framed),  // BasicTcpClient -> 自动传单轮共享 now
    pollnet::bindChannel(risk_server, risk_handler),   // BasicTcpServer -> 自动适配 BusyPoll 或 EventLoop
    [&](int64_t now_ns) {                              // 也可直接嵌入自定义策略定时/风控任务
        strategy_on_idle(now_ns);
    }
);

std::atomic<bool> running{true};
// 自动把当前线程绑定到物理隔离核 CPU 2，然后全速运行主循环！
pg.run(running, /*pin_cpu=*/2);
```

> **性能提醒**：`TscClock::calibrate()` 在内部采用定点数乘法+右移 `mulShr`，在 x86_64/x86 平台上热路径纯 `rdtsc` + 整数位运算，无需 `__uint128_t` 且兼容 Linux 与 Windows MSVC；在不支持 x86 `rdtsc` 的非 x86 平台上（或未调用 `calibrate()` 前）会自动安全回退到 `pollnet::now_ns()`。

---

### 场景 4：交易所报单长连接保活与静音假死识别（`HeartbeatTracker`）

#### 金融业务背景
交易系统中最可怕的一类线网故障叫 **“静默假死 / 半开连接（Half-Open Socket）”**：对端交易所前置机或中间防火墙出现异常、或链路物理静默丢包，TCP FIN 包根本没发过来！此时内核认为连接依然处于 `ESTABLISHED`，如果你傻傻地继续发订单却没有任何提示，策略就会误以为订单已经上交易所。

因此交易所与期货公司网关（如 FIX、Binary 接口）通常会约定严格的心跳协议：
1. 若本方连续一段时间内没有发送任何业务报单，主动发送一条轻量 `Heartbeat / Ping`；
2. 若超过接收窗口仍未收到任何回报（包括成交、挂单确认或对端回的 `Pong`），递增连续失联次数；
3. 当连续失联次数达到容忍上限（例如 `max_missed = 3`），**必须在策略层面立即判定对端失联（Disconnect），触发风控保护（停止新开仓、切换备用通道、必要时人工介入/紧急平仓）！**

#### `pollnet` 代码落地
`pollnet::HeartbeatTracker` 将这组严谨状态机浓缩在一个几十字节的零分配类里：

```cpp
using namespace std::chrono_literals;

// 每 1s 无发出则发心跳探测；每 3s 无收到任何数据计 1 次超时发送探测；连续 3 次超时判定 Disconnect
pollnet::HeartbeatTracker hb{1s, 3s, /*max_missed=*/3};

// 1. 建连成功时重置基线时间：
void onConnect(OrderClient::Conn&) {
    hb.reset(tsc.nowNs());
}

// 2. 每次成功发送业务报单时通知刷新发送时间戳（有业务发送即等价于心跳，不必重复发 Ping）：
if (order_client.sendParts(order_msg)) {
    hb.onSent(tsc.nowNs());
}

// 3. 每次收到对端任意业务回报或 Pong 心跳包时通知：既刷新收包时间，也将 missedCount() 清零！
void onMessage(OrderClient::Conn&, const ExecReport&) {
    hb.onRecv(tsc.nowNs());
    // 处理回报...
}

// 4. 在主循环每轮调用 step(now)：
switch (hb.step(now)) {
    case pollnet::HeartbeatAction::None:
        break;
    case pollnet::HeartbeatAction::SendHeartbeat:
        (void)order_client.sendParts(make_ping_msg());
        break;
    case pollnet::HeartbeatAction::Disconnect:
        order_client.close("heartbeat timeout");
        trigger_kill_switch_alert();
        break;
}
```

#### 对外并发突发期的 `SendBufSize` 与零拷贝写
开盘集合竞价或行情剧烈波动时，策略可能在 1 毫秒内连续吐出几十笔报单/撤单。强烈建议给 `BasicTcpClient<BusyPollBackend, UserData, 8192, /*SendBufSize=*/65536>` 打开 `64 KiB` 静态发送环并用 `sendParts(hdr, body)` 发包：即便瞬间把内核发送缓冲塞满遇到 `EAGAIN`，也不会莫名其妙被踢下线，下一微秒内核窗口腾出空位 `PollGroup` 就会自动续发完毕。

---

### 场景 5：对照综合闭环示例学习实操代码

我们特意在仓库内置了一个**不依赖任何外部交易所网络、在普通 Linux/Windows PC 上秒级跑通全流程的真实综合示范程序**：[examples/hft_strategy_demo.cpp](../examples/hft_strategy_demo.cpp)。

它完整串起了本章所有核心概念，建议结合源码逐行阅读并编译运行一次：
1. 标定 `TscClock::calibrate(10ms)`；
2. 用 `MemoryBackend` 搭建零 Socket 的交易所模拟撮合网关 `GatewayServer` 与策略端 `StrategyClient`（使用 `FixedFrameHandler<OrderMsg>` 和 `FixedFrameHandler<ExecReport>`）；
3. 用两路回环 `UdpSocket` 模拟 A 路、B 路组播，开启 `enable_rx_timestamp = true`；
4. 用 `makePollGroup` 一行把 A/B 行情口 + 报单客户端 + 撮合网关装入单时钟单线程循环；
5. 运行过程中故意注入：**A 胜出 → B 重复去重 → B 抢先胜出 → 故意跳号触发 `Gap` → B 迟到去重 → 心跳触发 Ping/Pong**，最终核验所有统计计数。

```bash
./build/hft_strategy_demo
# 预期输出示例：
# [hft_strategy_demo] tsc_calibrated=true, a_wins=3, b_wins=2, dups=3, gaps=1, orders=5, fills=5, hb_ping=1, hb_pong=1, last_rx_ts_ns=...
```

---

### 场景 6（架构组合）：同进程兼作策略接入端 + 交易所报单端（OMS / 盘前风控网关）

如果你的服务不是单一终端策略，而是团队共享的 **多策略接入网关 / 集中风控代理（同时挂载多个内部策略并向交易所统一报单）**，需要同时在一条线程内运行“对下游策略的 Server”和“对上游交易所的 Client”——请直接查阅 **[第 5 章 5.4 节：同进程 Server + Client 协同（多策略报单风控网关 / OMS 代理）](05-backends-and-architecture.md#54-进阶架构实战同进程-server--client-协同多策略报单风控网关--oms-代理)** 中的完整实现代码。

---

## 6.4 生产环境部署与 Linux 机房 OS 调优清单（供参考）

即使上层网络代码做到了极致，若操作系统底座未调优，依然可能产生意外尾部尖刺。上实盘前建议运维/系统同事核对以下项目：
1. **编译选项**：务必使用 Release 模式 `-O3 -DNDEBUG -fno-exceptions` 编译交易核心可执行文件。
2. **核心隔离（CPU Isolation）**：Linux 内核启动参数配置 `isolcpus` / `nohz_full` / `rcu_nocbs` 把策略核从操作系统通用调度器与时钟滴答中断中摘除，再在代码中调用 `pinThread(core_id)`。
3. **网卡硬/软中断隔离**：通过 `/proc/irq/*/smp_affinity` 确保网卡收发中断绑在其他通用核或独立内核旁路核上，避免打断正在跑 `BusyPollBackend` 的策略逻辑核。
4. **放宽内核 Socket 最大缓冲上限**：在代码里设置 `recv_buf_bytes = 4 * 1024 * 1024` 时，实际生效值受 Linux 系统上限 `net.core.rmem_max` / `net.core.wmem_max` 限制；实盘前需用 `sysctl` 调大系统上限。
5. **稳频与电源模式**：关闭 CPU 变频节能（启用 `performance` governor）并禁用深度休眠 `C-states`，保证 `RDTSC` 与主频绝对稳定。

---

## 下一步阅读

- 学会用 **不启用真实网卡的纯内存后端** 为你的金融策略写回放引擎和全链路单元测试：[第 7 章：纯内存确定性回放、回测与单元测试](07-memory-replay-and-testing.md)
