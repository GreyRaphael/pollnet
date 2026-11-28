/**
 * @file hft_strategy_demo.cpp
 * @brief 高频交易闭环扩展组件综合示例（零堆分配、单核单线程、确定性可重复运行）。
 *
 * 综合演示以下模块协同工作：
 *   1. TscClock + PollGroup：单轮仅采样一次用户态 RDTSC 时钟，折叠驱动多条网络通道；
 *   2. UdpSocket + SO_TIMESTAMPNS + FeedArbiter：A/B 双路回环行情接收、内核收包打点与序号去重/跳号检测；
 *   3. BasicTcpServer/Client<MemoryBackend> + FixedFrameHandler + sendParts：报单网关零拷贝回环联调；
 *   4. HeartbeatTracker：报单长连接零堆分配心跳保活与应答计时。
 */

#include <chrono>
#include <cstdint>
#include <cstring>
#include <format>
#include <iostream>
#include <span>
#include <thread>
#include <type_traits>

#include "pollnet/hft.h"
#include "pollnet/memory.h"

namespace {

using namespace std::chrono_literals;

enum class WireMsgType : uint8_t { Business = 0, Heartbeat = 1 };

struct MarketTick {
    uint64_t seq = 0;
    int64_t price_x100 = 0;
    uint32_t size = 0;
    uint32_t pad = 0;
};

struct OrderMsg {
    uint64_t seq = 0;
    int64_t price_x100 = 0;
    uint32_t qty = 0;
    uint8_t msg_type = static_cast<uint8_t>(WireMsgType::Business);
    uint8_t pad[3]{};
};

struct ExecReport {
    uint64_t seq = 0;
    int64_t fill_price_x100 = 0;
    uint32_t filled_qty = 0;
    uint8_t msg_type = static_cast<uint8_t>(WireMsgType::Business);
    uint8_t pad[3]{};
};

static_assert(std::has_unique_object_representations_v<MarketTick>);
static_assert(std::has_unique_object_representations_v<OrderMsg>);
static_assert(std::has_unique_object_representations_v<ExecReport>);

using GatewayServer =
    pollnet::BasicTcpServer<pollnet::MemoryBackend, pollnet::EmptyUserData, 1024, 4, 2048>;
using StrategyClient =
    pollnet::BasicTcpClient<pollnet::MemoryBackend, pollnet::EmptyUserData, 1024, 2048>;

// 模拟交易所报单网关（后端可无缝替换为 BusyPollBackend / EventLoopBackend）
struct GatewayHandler {
    int orders_recv = 0;
    int heartbeats_recv = 0;

    void onMessage(GatewayServer::Conn& gw_conn, const OrderMsg& ord_msg) {
        if (ord_msg.msg_type == static_cast<uint8_t>(WireMsgType::Heartbeat)) {
            ++heartbeats_recv;
            ExecReport pong{};
            pong.seq = ord_msg.seq;
            pong.msg_type = static_cast<uint8_t>(WireMsgType::Heartbeat);
            (void)gw_conn.sendParts(pong);
            return;
        }
        ++orders_recv;
        ExecReport fill{};
        fill.seq = ord_msg.seq;
        fill.fill_price_x100 = ord_msg.price_x100;
        fill.filled_qty = ord_msg.qty;
        fill.msg_type = static_cast<uint8_t>(WireMsgType::Business);
        (void)gw_conn.sendParts(fill);
    }
};

// 策略客户端报单与心跳处理器
struct StrategyHandler {
    bool connected = false;
    int fills_recv = 0;
    int pongs_recv = 0;
    pollnet::HeartbeatTracker* hb_ptr = nullptr;
    const pollnet::TscClock* clk_ptr = nullptr;

    void onConnect(StrategyClient::Conn&) {
        connected = true;
        if (hb_ptr != nullptr && clk_ptr != nullptr) {
            hb_ptr->reset(clk_ptr->nowNs());
        }
    }

    void onDisconnect(StrategyClient::Conn&) { connected = false; }

    void onMessage(StrategyClient::Conn&, const ExecReport& rep_msg) {
        if (hb_ptr != nullptr && clk_ptr != nullptr) {
            hb_ptr->onRecv(clk_ptr->nowNs());
        }
        if (rep_msg.msg_type == static_cast<uint8_t>(WireMsgType::Heartbeat)) {
            ++pongs_recv;
        } else {
            ++fills_recv;
        }
    }
};

}  // namespace

int main() {
    // 1. 标定用户态 TSC 纳秒时钟
    pollnet::TscClock tsc_clk;
    (void)tsc_clk.calibrate(10ms);

    // 2. 启动纯内存撮合网关 + 策略连接（零 Socket 开销，逻辑与真实 Socket 完全等价）
    GatewayServer gateway;
    if (!gateway.listen({.host = "127.0.0.1", .port = 0})) {
        std::cerr << std::format("gateway listen failed: {}\n", gateway.lastError());
        return 1;
    }

    StrategyClient strategy;
    if (!strategy.connect({.host = "127.0.0.1", .port = gateway.localPort()})) {
        std::cerr << std::format("strategy connect failed: {}\n", strategy.lastError());
        return 1;
    }

    // 3. 建立 A/B 双路 UDP 行情接收通道，并启用 Linux 内核级 SO_TIMESTAMPNS 收包打点
    pollnet::UdpSocket<512> feed_a;
    pollnet::UdpSocket<512> feed_b;
    if (!feed_a.open({.bind_ip = "127.0.0.1", .bind_port = 0, .enable_rx_timestamp = true}) ||
        !feed_b.open({.bind_ip = "127.0.0.1", .bind_port = 0, .enable_rx_timestamp = true})) {
        std::cerr << "feed udp open failed\n";
        return 1;
    }

    pollnet::UdpSocket<512> tx_a;
    pollnet::UdpSocket<512> tx_b;
    if (!tx_a.open({.bind_ip = "127.0.0.1",
                    .bind_port = 0,
                    .dest_ip = "127.0.0.1",
                    .dest_port = feed_a.localPort()}) ||
        !tx_b.open({.bind_ip = "127.0.0.1",
                    .bind_port = 0,
                    .dest_ip = "127.0.0.1",
                    .dest_port = feed_b.localPort()})) {
        std::cerr << "feed sender open failed\n";
        return 1;
    }

    // 4. 初始化双路行情仲裁器与连接心跳状态机
    pollnet::FeedArbiter<uint64_t> arbiter{1};
    pollnet::HeartbeatTracker heartbeat{10ms, 100ms, 3};

    GatewayHandler gw_inner;
    StrategyHandler cli_inner;
    cli_inner.hb_ptr = &heartbeat;
    cli_inner.clk_ptr = &tsc_clk;

    auto srv_framed = pollnet::makeFixedFrameHandler<OrderMsg>(gw_inner);
    auto cli_framed = pollnet::makeFixedFrameHandler<ExecReport>(cli_inner);

    int orders_sent = 0;
    int64_t last_rx_ts_ns = 0;
    uint64_t packets_seen = 0;

    auto handle_feed = [&](uint8_t feed_id, std::span<const uint8_t> pkt_bytes,
                           int64_t rx_ts_ns) {
        if (pkt_bytes.size() != sizeof(MarketTick)) return;
        MarketTick tick_msg{};
        std::memcpy(&tick_msg, pkt_bytes.data(), sizeof(MarketTick));
        ++packets_seen;
        if (rx_ts_ns > 0) {
            last_rx_ts_ns = rx_ts_ns;
        }

        auto dec = arbiter.onPacket(feed_id, tick_msg.seq);
        if (dec == pollnet::FeedDecision::Accept || dec == pollnet::FeedDecision::Gap) {
            OrderMsg ord{};
            ord.seq = tick_msg.seq;
            ord.price_x100 = tick_msg.price_x100;
            ord.qty = tick_msg.size;
            ord.msg_type = static_cast<uint8_t>(WireMsgType::Business);
            if (strategy.sendParts(ord)) {
                ++orders_sent;
                heartbeat.onSent(tsc_clk.nowNs());
            }
        }
    };

    auto on_feed_a = [&](std::span<const uint8_t> pkt_a, const pollnet::Endpoint&,
                         int64_t ts_a) { handle_feed(0, pkt_a, ts_a); };
    auto on_feed_b = [&](std::span<const uint8_t> pkt_b, const pollnet::Endpoint&,
                         int64_t ts_b) { handle_feed(1, pkt_b, ts_b); };

    // 5. 编译期折叠组装 4 通道统一单时钟 PollGroup
    auto poll_group = pollnet::makePollGroup(
        tsc_clk, pollnet::bindChannel(feed_a, on_feed_a), pollnet::bindChannel(feed_b, on_feed_b),
        pollnet::bindChannel(strategy, cli_framed), pollnet::bindChannel(gateway, srv_framed));

    // 等待 MemoryBackend 握手完成
    for (int step_i = 0; step_i < 16 && !cli_inner.connected; ++step_i) {
        (void)poll_group.pollOnce();
    }
    if (!cli_inner.connected) {
        std::cerr << "strategy failed to connect\n";
        return 1;
    }

    // 6. 先经过 1 个 10ms 窗口触发 HeartbeatTracker 心跳 Ping/Pong
    int heartbeats_sent = 0;
    std::this_thread::sleep_for(12ms);
    int64_t hb_now = poll_group.pollOnce();
    if (heartbeat.step(hb_now) == pollnet::HeartbeatAction::SendHeartbeat) {
        OrderMsg ping{};
        ping.seq = 0;
        ping.msg_type = static_cast<uint8_t>(WireMsgType::Heartbeat);
        if (strategy.sendParts(ping)) {
            ++heartbeats_sent;
        }
    }
    for (int step_i = 0; step_i < 8 && cli_inner.pongs_recv < 1; ++step_i) {
        (void)poll_group.pollOnce();
    }

    // 7. 分步发送 A/B 双路行情：覆盖 A胜出 / B重复 / B胜出 / 跳号Gap / 迟到包去重
    struct FeedEvent {
        uint8_t feed_id;
        MarketTick tick;
    };
    const FeedEvent schedule[] = {
        {0, MarketTick{1, 10050, 10}},  // A 路到达 seq=1 -> Accept
        {1, MarketTick{1, 10050, 10}},  // B 路重复 seq=1 -> Duplicate
        {1, MarketTick{2, 10060, 20}},  // B 路先到 seq=2 -> Accept
        {0, MarketTick{2, 10060, 20}},  // A 路重复 seq=2 -> Duplicate
        {0, MarketTick{4, 10080, 15}},  // A 路跳到 seq=4 -> Gap (缺口 seq=3)
        {1, MarketTick{3, 10070, 12}},  // B 路迟到 seq=3 -> Duplicate (低于当前预期 5)
        {1, MarketTick{5, 10090, 25}},  // B 路到达 seq=5 -> Accept
        {0, MarketTick{6, 10100, 30}},  // A 路到达 seq=6 -> Accept
    };

    for (const auto& ev : schedule) {
        bool ok = (ev.feed_id == 0) ? tx_a.sendStruct(ev.tick) : tx_b.sendStruct(ev.tick);
        if (!ok) {
            std::cerr << "udp sendStruct failed\n";
            return 1;
        }
        const uint64_t target_seen = packets_seen + 1;
        for (int wait_i = 0; wait_i < 200 && packets_seen < target_seen; ++wait_i) {
            (void)poll_group.pollOnce();
            if (packets_seen < target_seen) {
                std::this_thread::sleep_for(1ms);
            }
        }
        if (packets_seen < target_seen) {
            std::cerr << "timed out waiting for loopback udp tick\n";
            return 1;
        }
    }

    // 排空网关撮合回报
    for (int step_i = 0; step_i < 16 && cli_inner.fills_recv < 5; ++step_i) {
        (void)poll_group.pollOnce();
    }

    const auto& arb_stats = arbiter.stats();
    std::cout << std::format(
        "[hft_strategy_demo] tsc_calibrated={}, a_wins={}, b_wins={}, dups={}, gaps={}, "
        "orders={}, fills={}, hb_ping={}, hb_pong={}, last_rx_ts_ns={}\n",
        tsc_clk.isCalibrated(), arb_stats.feed_a_wins, arb_stats.feed_b_wins,
        arb_stats.duplicates, arb_stats.gaps, orders_sent, cli_inner.fills_recv, heartbeats_sent,
        cli_inner.pongs_recv, last_rx_ts_ns);

    if (arb_stats.feed_a_wins != 3 || arb_stats.feed_b_wins != 2 || arb_stats.duplicates != 3 ||
        arb_stats.gaps != 1 || orders_sent != 5 || cli_inner.fills_recv != 5 ||
        heartbeats_sent != 1 || cli_inner.pongs_recv != 1 || last_rx_ts_ns <= 0) {
        std::cerr << "[hft_strategy_demo] unexpected summary counters\n";
        return 1;
    }
    return 0;
}
