#include <atomic>
#include <chrono>
#include <cstdint>
#include <string>
#include <string_view>

#include "pollnet/hft.h"
#include "test_common.h"

namespace {

bool test_clocks_steady_and_tsc() {
    pollnet::SteadyClock steady;
    static_assert(pollnet::ClockSource<pollnet::SteadyClock>);
    static_assert(pollnet::ClockSource<pollnet::TscClock>);

    int64_t s1 = steady.nowNs();
    int64_t s2 = steady.nowNs();
    CHECK(s1 > 0 && s2 >= s1);

    pollnet::TscClock tsc;
    CHECK(!tsc.isCalibrated());
    int64_t before_cal = tsc.nowNs();
    CHECK(before_cal > 0);

    CHECK(tsc.calibrate(std::chrono::milliseconds{25}));
    CHECK(tsc.isCalibrated());
    int64_t t1 = tsc.nowNs();
    int64_t t2 = tsc.nowNs();
    CHECK(t2 >= t1);

    // 验证标定后 TSC 与 steady_clock 在短窗口内时间推进比例基本一致
    int64_t wall_a = pollnet::now_ns();
    int64_t tsc_a = tsc.nowNs();
    std::this_thread::sleep_for(std::chrono::milliseconds{20});
    int64_t wall_b = pollnet::now_ns();
    int64_t tsc_b = tsc.nowNs();
    int64_t wall_dt = wall_b - wall_a;
    int64_t tsc_dt = tsc_b - tsc_a;
    CHECK(tsc_dt > wall_dt / 3 && tsc_dt < wall_dt * 3);

    return true;
}

bool test_feed_arbiter() {
    using pollnet::FeedDecision;

    // 显式起始序号 1
    pollnet::FeedArbiter<uint64_t> arb{1};
    CHECK(arb.onPacket(0, 1) == FeedDecision::Accept);
    CHECK(arb.onPacket(1, 1) == FeedDecision::Duplicate);
    CHECK(arb.onPacket(1, 2) == FeedDecision::Accept);
    CHECK(arb.onPacket(0, 2) == FeedDecision::Duplicate);
    CHECK(arb.onPacket(0, 5) == FeedDecision::Gap);  // 跳号 3,4
    CHECK(arb.onPacket(1, 4) == FeedDecision::Duplicate);
    CHECK(arb.onPacket(1, 6) == FeedDecision::Accept);

    const auto& st = arb.stats();
    CHECK(st.expected_seq == 7);
    CHECK(st.feed_a_wins == 2);  // seq 1, 5
    CHECK(st.feed_b_wins == 2);  // seq 2, 6
    CHECK(st.duplicates == 3);
    CHECK(st.gaps == 1);

    // 首包自动对齐模式
    auto auto_arb = pollnet::FeedArbiter<uint32_t>::autoSync();
    CHECK(auto_arb.onPacket(1, 100) == FeedDecision::Accept);
    CHECK(auto_arb.expectedSeq() == 101);
    CHECK(auto_arb.onPacket(0, 100) == FeedDecision::Duplicate);
    CHECK(auto_arb.onPacket(0, 101) == FeedDecision::Accept);

    return true;
}

bool test_heartbeat_tracker() {
    using namespace std::chrono_literals;
    using pollnet::HeartbeatAction;

    pollnet::HeartbeatTracker hb{100ms, 250ms, 2};
    hb.reset(0);

    CHECK(hb.step(50'000'000LL) == HeartbeatAction::None);
    CHECK(hb.step(100'000'000LL) == HeartbeatAction::SendHeartbeat);
    CHECK(hb.step(150'000'000LL) == HeartbeatAction::None);

    // 收到业务包清零 missed_count 并刷新 recv 时间戳
    hb.onRecv(180'000'000LL);
    CHECK(hb.missedCount() == 0);

    // 250ms 未收包：第 1 次超时发送探测心跳
    CHECK(hb.step(430'000'000LL) == HeartbeatAction::SendHeartbeat);
    CHECK(hb.missedCount() == 1);

    // 再过 250ms 仍未收包：第 2 次超时达到 max_missed=2，断开连接
    CHECK(hb.step(680'000'000LL) == HeartbeatAction::Disconnect);
    CHECK(hb.missedCount() == 2);

    return true;
}

bool test_poll_group_single_clock_multi_channel() {
    pollnet::BasicTcpServer<pollnet::BusyPollBackend, pollnet::EmptyUserData, 1024, 4> srv;
    CHECK(srv.listen({.host = "127.0.0.1", .port = 0}));
    pollnet::BasicTcpClient<pollnet::BusyPollBackend, pollnet::EmptyUserData, 1024> cli;
    CHECK(cli.connect({.host = "127.0.0.1", .port = srv.localPort()}));

    pollnet::UdpSocket<> udp_rx;
    pollnet::UdpSocket<> udp_tx;
    CHECK(udp_rx.open({.bind_ip = "127.0.0.1", .bind_port = 0}));
    CHECK(udp_tx.open({.bind_ip = "127.0.0.1",
                       .bind_port = 0,
                       .dest_ip = "127.0.0.1",
                       .dest_port = udp_rx.localPort()}));

    struct SrvInner {
        int connected = 0;
        std::string last_tcp;
        void onConnect(decltype(srv)::Conn&) { ++connected; }
        void onMessage(decltype(srv)::Conn& c, std::span<const uint8_t> frame) {
            last_tcp.assign(reinterpret_cast<const char*>(frame.data()), frame.size());
            (void)c.sendParts(last_tcp, std::string_view{"\n"});
        }
    } srv_inner;

    struct CliInner {
        int connected = 0;
        std::string echoed;
        void onConnect(decltype(cli)::Conn&) { ++connected; }
        void onMessage(decltype(cli)::Conn&, std::span<const uint8_t> frame) {
            echoed.assign(reinterpret_cast<const char*>(frame.data()), frame.size());
        }
    } cli_inner;

    auto srv_h = pollnet::makeDelimiterHandler('\n', srv_inner);
    auto cli_h = pollnet::makeDelimiterHandler('\n', cli_inner);

    std::string udp_got;
    int64_t custom_last_now = 0;
    size_t custom_ticks = 0;
    std::atomic<bool> running{true};

    auto udp_cb = [&](std::span<const uint8_t> data, const pollnet::Endpoint&) {
        udp_got.assign(reinterpret_cast<const char*>(data.data()), data.size());
    };
    auto custom_ch = [&](int64_t now) {
        custom_last_now = now;
        ++custom_ticks;
        if (!cli_inner.echoed.empty() && !udp_got.empty()) {
            running.store(false, std::memory_order_relaxed);
        }
    };

    pollnet::BasicTcpServer<pollnet::EventLoopBackend, pollnet::EmptyUserData, 1024, 4> ev_srv;
    CHECK(ev_srv.listen({.host = "127.0.0.1", .port = 0}));
    struct IdleHandler {
        size_t onData(decltype(ev_srv)::Conn&, std::span<const uint8_t> d) { return d.size(); }
    } ev_h;

    auto group = pollnet::makePollGroup(pollnet::SteadyClock{},
                                        pollnet::bindChannel(srv, srv_h),
                                        pollnet::bindChannel(cli, cli_h),
                                        pollnet::bindChannel(ev_srv.native(), ev_h),
                                        pollnet::bindChannel(udp_rx, udp_cb),
                                        custom_ch);

    CHECK(pollnet_test::poll_until([&]() {
        (void)group.pollOnce();
        return srv_inner.connected == 1 && cli_inner.connected == 1;
    }));

    CHECK(cli.sendParts(std::string_view{"pg-tcp\n"}));
    CHECK(udp_tx.send(std::string_view{"pg-udp"}));

    group.run(running);
    CHECK(!running.load());
    CHECK(srv_inner.last_tcp == "pg-tcp");
    CHECK(cli_inner.echoed == "pg-tcp");
    CHECK(udp_got == "pg-udp");
    CHECK(custom_ticks > 0 && custom_last_now > 0);

    return true;
}

}  // namespace

int main() {
    const pollnet_test::TestCase cases[] = {
        {"clocks_steady_and_tsc", test_clocks_steady_and_tsc},
        {"feed_arbiter", test_feed_arbiter},
        {"heartbeat_tracker", test_heartbeat_tracker},
        {"poll_group_single_clock_multi_channel", test_poll_group_single_clock_multi_channel},
    };
    return pollnet_test::run_test_suite("test_hft", cases);
}
