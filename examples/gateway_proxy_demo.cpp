/**
 * @file gateway_proxy_demo.cpp
 * @brief 同进程 Server + Client 协同示例（多策略报单风控网关 / OMS 代理）。
 *
 * 演示架构（单线程 PollGroup 零锁协同运行）：
 *   [策略 A / 策略 B (TcpClient)]
 *          | (TCP 二进制报单/回报)
 *          v
 *   [OrderGatewayProxy]
 *     - 下游 Server : BasicTcpServer<EventLoopBackend>（接收多路策略，按 slot_id 建表管理）
 *     - 事前风控    : 本地拦截异常数量（qty == 0 或 qty > 1000），直接就地拒单
 *     - 上游 Client : BasicTcpClient<BusyPollBackend>（转发合规报单给交易所并回收回报路由回原策略）
 *          |
 *          v
 *   [模拟交易所 (TcpServer)]
 */

#include <array>
#include <chrono>
#include <cstdint>
#include <format>
#include <iostream>
#include <span>
#include <thread>
#include <type_traits>

#include "pollnet/backend.h"
#include "pollnet/hft.h"

namespace {

using namespace std::chrono_literals;

struct WireOrder {
    uint16_t route_slot = 0;  // 网关写入下游槽位编号，上游成交回报原样带回
    uint16_t pad = 0;
    uint32_t cl_ord_id = 0;
    int64_t price_x100 = 0;
    uint32_t qty = 0;
    uint32_t reserved = 0;
};

struct WireExec {
    uint16_t route_slot = 0;
    uint16_t status = 0;  // 0 = 成交回报, 1 = 网关事前风控拒单
    uint32_t cl_ord_id = 0;
    int64_t fill_price_x100 = 0;
    uint32_t filled_qty = 0;
    uint32_t reserved = 0;
};

static_assert(std::has_unique_object_representations_v<WireOrder>);
static_assert(std::has_unique_object_representations_v<WireExec>);

// 1. 模拟上游交易所撮合服务端
using ExchangeServer = pollnet::TcpServer<pollnet::EmptyUserData, 4096, 8, 65536>;

struct MockExchangeHandler {
    int orders_filled = 0;

    void onMessage(ExchangeServer::Conn& ex_conn, const WireOrder& req) {
        ++orders_filled;
        WireExec fill{};
        fill.route_slot = req.route_slot;
        fill.status = 0;
        fill.cl_ord_id = req.cl_ord_id;
        fill.fill_price_x100 = req.price_x100;
        fill.filled_qty = req.qty;
        (void)ex_conn.sendParts(fill);
    }
};

// 2. 同进程报单风控网关代理（下游 EventLoopBackend Server + 上游 BusyPollBackend Client）
struct ProxySlotData {
    uint16_t slot_id = 0;
};

constexpr size_t kMaxStrategies = 16;
constexpr uint32_t kMaxOrderQty = 1000;

using DownstreamServer =
    pollnet::BasicTcpServer<pollnet::EventLoopBackend, ProxySlotData, 4096, kMaxStrategies, 65536>;
using UpstreamClient =
    pollnet::BasicTcpClient<pollnet::BusyPollBackend, pollnet::EmptyUserData, 4096, 65536>;

struct GatewayState {
    DownstreamServer downstream;
    UpstreamClient upstream;
    std::array<DownstreamServer::Conn*, kMaxStrategies> slots{};
    int upstream_connected = 0;
    int forwarded_orders = 0;
    int risk_rejected = 0;
    int routed_fills = 0;
};

struct DownstreamHandler {
    GatewayState& gw;

    void onConnect(DownstreamServer::Conn& ds_conn) {
        for (uint16_t idx = 0; idx < static_cast<uint16_t>(kMaxStrategies); ++idx) {
            if (gw.slots[idx] == nullptr) {
                ds_conn.slot_id = idx;
                gw.slots[idx] = &ds_conn;
                return;
            }
        }
        ds_conn.close("strategy slots full");
    }

    void onDisconnect(DownstreamServer::Conn& ds_conn) {
        if (ds_conn.slot_id < kMaxStrategies && gw.slots[ds_conn.slot_id] == &ds_conn) {
            gw.slots[ds_conn.slot_id] = nullptr;  // 清零槽位，防止连接复用后出现悬空指针
        }
    }

    void onMessage(DownstreamServer::Conn& ds_conn, const WireOrder& ord) {
        // 事前风控检查 + 上游在线状态检查
        if (!gw.upstream.isConnected() || ord.qty == 0 || ord.qty > kMaxOrderQty) {
            ++gw.risk_rejected;
            WireExec reject{};
            reject.route_slot = ds_conn.slot_id;
            reject.status = 1;
            reject.cl_ord_id = ord.cl_ord_id;
            (void)ds_conn.sendParts(reject);
            return;
        }

        WireOrder fwd = ord;
        fwd.route_slot = ds_conn.slot_id;
        if (gw.upstream.sendParts(fwd)) {
            ++gw.forwarded_orders;
        }
    }
};

struct UpstreamHandler {
    GatewayState& gw;

    void onConnect(UpstreamClient::Conn&) { gw.upstream_connected = 1; }
    void onDisconnect(UpstreamClient::Conn&) { gw.upstream_connected = 0; }

    void onMessage(UpstreamClient::Conn&, const WireExec& rep) {
        if (rep.route_slot >= kMaxStrategies) return;
        DownstreamServer::Conn* dst = gw.slots[rep.route_slot];
        if (dst != nullptr && dst->isConnected()) {
            if (dst->sendParts(rep)) {
                ++gw.routed_fills;
            }
        }
    }
};

// 3. 下游策略客户端
using StrategyClient = pollnet::TcpClient<pollnet::EmptyUserData, 4096, 16384>;

struct StrategyHandler {
    bool connected = false;
    int fills = 0;
    int rejects = 0;

    void onConnect(StrategyClient::Conn&) { connected = true; }
    void onDisconnect(StrategyClient::Conn&) { connected = false; }

    void onMessage(StrategyClient::Conn&, const WireExec& exec) {
        if (exec.status == 0) {
            ++fills;
        } else {
            ++rejects;
        }
    }
};

}  // namespace

int main() {
    // 1. 启动模拟交易所
    ExchangeServer exchange;
    if (!exchange.listen({.host = "127.0.0.1", .port = 0})) {
        std::cerr << std::format("exchange listen failed: {}\n", exchange.lastError());
        return 1;
    }

    // 2. 启动同进程报单风控网关：下游开监听端口，上游连交易所
    GatewayState gw;
    gw.slots.fill(nullptr);
    if (!gw.downstream.listen({.host = "127.0.0.1", .port = 0})) {
        std::cerr << std::format("gateway downstream listen failed: {}\n",
                                 gw.downstream.lastError());
        return 1;
    }
    if (!gw.upstream.connect({.host = "127.0.0.1", .port = exchange.localPort()})) {
        std::cerr << std::format("gateway upstream connect failed: {}\n", gw.upstream.lastError());
        return 1;
    }

    // 3. 两个下游策略连接到报单网关
    StrategyClient strat_a;
    StrategyClient strat_b;
    if (!strat_a.connect({.host = "127.0.0.1", .port = gw.downstream.localPort()}) ||
        !strat_b.connect({.host = "127.0.0.1", .port = gw.downstream.localPort()})) {
        std::cerr << "strategy connect failed\n";
        return 1;
    }

    MockExchangeHandler ex_inner;
    DownstreamHandler ds_inner{gw};
    UpstreamHandler us_inner{gw};
    StrategyHandler sa_inner;
    StrategyHandler sb_inner;

    auto ex_framed = pollnet::makeFixedFrameHandler<WireOrder>(ex_inner);
    auto ds_framed = pollnet::makeFixedFrameHandler<WireOrder>(ds_inner);
    auto us_framed = pollnet::makeFixedFrameHandler<WireExec>(us_inner);
    auto sa_framed = pollnet::makeFixedFrameHandler<WireExec>(sa_inner);
    auto sb_framed = pollnet::makeFixedFrameHandler<WireExec>(sb_inner);

    // 用 PollGroup 单时钟驱动模拟交易所 + 网关双端 + 两个策略客户端
    auto pg = pollnet::makePollGroup(
        pollnet::SteadyClock{}, pollnet::bindChannel(exchange, ex_framed),
        pollnet::bindChannel(gw.upstream, us_framed),
        pollnet::bindChannel(gw.downstream, ds_framed),
        pollnet::bindChannel(strat_a, sa_framed),
        pollnet::bindChannel(strat_b, sb_framed));

    // 等待全部 3 条本地 TCP 链路建连完成
    for (int wait_i = 0; wait_i < 2000 && !(gw.upstream_connected == 1 && sa_inner.connected &&
                                           sb_inner.connected && gw.downstream.connCount() == 2);
         ++wait_i) {
        (void)pg.pollOnce();
        std::this_thread::sleep_for(1ms);
    }
    if (gw.upstream_connected != 1 || !sa_inner.connected || !sb_inner.connected) {
        std::cerr << "timed out waiting for gateway links\n";
        return 1;
    }

    // 策略 A 发 1 笔合规单 (qty=100 -> 成交) + 1 笔超限大单 (qty=5000 -> 网关就地风控拦截)
    // 策略 B 发 1 笔合规单 (qty=200 -> 成交)
    if (!strat_a.sendParts(WireOrder{0, 0, 1001, 10050, 100, 0},
                           WireOrder{0, 0, 1002, 10060, 5000, 0}) ||
        !strat_b.sendParts(WireOrder{0, 0, 2001, 10080, 200, 0})) {
        std::cerr << "strategy sendParts failed\n";
        return 1;
    }

    for (int wait_i = 0;
         wait_i < 2000 && (sa_inner.fills + sa_inner.rejects < 2 || sb_inner.fills < 1);
         ++wait_i) {
        (void)pg.pollOnce();
        std::this_thread::sleep_for(1ms);
    }

    std::cout << std::format(
        "[gateway_proxy_demo] forwarded={}, risk_rejected={}, ex_filled={}, routed_fills={}, "
        "strat_a=(fills={}, rejects={}), strat_b=(fills={}, rejects={})\n",
        gw.forwarded_orders, gw.risk_rejected, ex_inner.orders_filled, gw.routed_fills,
        sa_inner.fills, sa_inner.rejects, sb_inner.fills, sb_inner.rejects);

    if (gw.forwarded_orders != 2 || gw.risk_rejected != 1 || ex_inner.orders_filled != 2 ||
        gw.routed_fills != 2 || sa_inner.fills != 1 || sa_inner.rejects != 1 ||
        sb_inner.fills != 1 || sb_inner.rejects != 0) {
        std::cerr << "[gateway_proxy_demo] unexpected summary counters\n";
        return 1;
    }
    return 0;
}
