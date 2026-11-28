#include <array>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "pollnet/hft.h"
#include "pollnet/memory.h"
#include "test_common.h"

namespace {

bool test_memory_standalone_replay_and_backpressure() {
    using namespace std::chrono_literals;
    using MemConn = pollnet::MemoryConnection<pollnet::EmptyUserData, 128, 32>;

    static_assert(pollnet::TcpConnectionLike<MemConn>);
    static_assert(pollnet::TcpServerBackend<pollnet::MemoryTcpServer<>>);
    static_assert(pollnet::TcpClientBackend<pollnet::MemoryTcpClient<>>);

    struct Tick {
        uint32_t seq;
        uint64_t px;
    };

    MemConn conn;
    conn.open(1000, pollnet::Endpoint::loopback(9000), 100ms, 200ms);
    CHECK(conn.isConnected());

    struct ReplayHandler {
        int send_timeouts = 0;
        int recv_timeouts = 0;
        int disconnected = 0;
        std::vector<Tick> ticks;
        void onSendTimeout(MemConn&) { ++send_timeouts; }
        void onRecvTimeout(MemConn&) { ++recv_timeouts; }
        void onDisconnect(MemConn&) { ++disconnected; }
        void onMessage(MemConn& c, const Tick& t) {
            ticks.push_back(t);
            (void)c.sendParts(t);
        }
    } inner;

    auto framed = pollnet::makeFixedFrameHandler<Tick>(inner);

    // 1. 历史字节流分片回放（粘包 + 半包）
    Tick t1{1, 100}, t2{2, 200}, t3{3, 300};
    std::array<uint8_t, sizeof(Tick) * 2 + 4> first_chunk{};
    std::memcpy(first_chunk.data(), &t1, sizeof(Tick));
    std::memcpy(first_chunk.data() + sizeof(Tick), &t2, sizeof(Tick));
    std::memcpy(first_chunk.data() + sizeof(Tick) * 2, &t3, 4);
    CHECK(conn.feedIncoming(first_chunk));
    conn.poll(framed, 2000);
    CHECK(inner.ticks.size() == 2);
    CHECK(conn.feedIncoming(reinterpret_cast<const uint8_t*>(&t3) + 4, sizeof(Tick) - 4));
    conn.poll(framed, 3000);
    CHECK(inner.ticks.size() == 3 && inner.ticks[2].px == 300);

    // 检查独立模式下 outgoingBytes & drainOutgoing
    CHECK(conn.outgoingBytes() == sizeof(Tick) * 3);
    std::array<uint8_t, sizeof(Tick) * 3> out_buf{};
    CHECK(conn.drainOutgoing(out_buf.data(), out_buf.size()) == out_buf.size());
    CHECK(conn.outgoingBytes() == 0);

    // 2. 模拟部分写 + SendBufSize=32 无损背压 + 恢复 drain
    conn.setWriteLimit(8);
    std::array<uint8_t, 20> p1{};
    p1.fill(0x41);
    CHECK(conn.writeNonblock(p1));  // 写入 8B 到 out_wire_，剩余 12B 入 send_buf_
    CHECK(conn.outgoingBytes() == 8 && conn.pendingSendBytes() == 12);

    conn.setWriteLimit(0);  // 模拟内核发送缓冲区此时写满不可写 (EAGAIN)
    std::array<uint8_t, 20> p2{};
    p2.fill(0x42);
    CHECK(conn.writeNonblock(p2));  // 再追加 20B 入 send_buf_ (12+20 == 32 满)
    CHECK(conn.pendingSendBytes() == 32 && conn.freeSendBytes() == 0);

    std::array<uint8_t, 4> p3{};
    CHECK(!conn.writeNonblock(p3));  // 满队列阻塞写入失败但连接不断
    CHECK(conn.isConnected());

    conn.clearWriteLimit();
    conn.poll(framed, 4000);
    CHECK(conn.pendingSendBytes() == 0);
    CHECK(conn.outgoingBytes() == 40);

    // 3. 确定性虚拟时钟超时验证（无需任何真实 sleep）
    int64_t t_send_base = 100'000'000LL;
    conn.poll(framed, t_send_base + 110'000'000LL);
    CHECK(inner.send_timeouts >= 1);
    conn.poll(framed, t_send_base + 220'000'000LL);
    CHECK(inner.recv_timeouts >= 1);

    // 4. 远端关闭 EOF 语义
    conn.pushRemoteClose();
    conn.poll(framed, t_send_base + 230'000'000LL);
    CHECK(!conn.isConnected() && conn.lastError() == "remote close");

    return true;
}

bool test_memory_backend_duplex_and_poll_group() {
    using Server = pollnet::BasicTcpServer<pollnet::MemoryBackend, pollnet::EmptyUserData, 512, 2, 1024>;
    using Client = pollnet::BasicTcpClient<pollnet::MemoryBackend, pollnet::EmptyUserData, 512, 1024>;

    Server server;
    CHECK(server.listen({.host = "127.0.0.1", .port = 0}));
    CHECK(server.localPort() != 0);

    struct SrvHandler {
        bool allow = false;
        int rejected = 0;
        int connected = 0;
        int disconnected = 0;
        std::vector<std::string> rx;
        bool allowNewConnection(const pollnet::Endpoint&) {
            if (!allow) {
                ++rejected;
                return false;
            }
            return true;
        }
        void onConnect(Server::Conn&) { ++connected; }
        void onDisconnect(Server::Conn&) { ++disconnected; }
        void onMessage(Server::Conn& c, std::span<const uint8_t> frame) {
            std::string s(reinterpret_cast<const char*>(frame.data()), frame.size());
            rx.push_back(s);
            (void)c.sendParts(s, std::string_view{"\r\n"});
        }
    } srv_inner;

    struct CliHandler {
        int failed = 0;
        int connected = 0;
        int disconnected = 0;
        std::vector<std::string> replies;
        void onConnectFailed() { ++failed; }
        void onConnect(Client::Conn&) { ++connected; }
        void onDisconnect(Client::Conn&) { ++disconnected; }
        void onMessage(Client::Conn&, std::span<const uint8_t> frame) {
            replies.emplace_back(reinterpret_cast<const char*>(frame.data()), frame.size());
        }
    } cli_inner;

    auto srv_h = pollnet::makeDelimiterHandler("\r\n", srv_inner);
    auto cli_h = pollnet::makeDelimiterHandler("\r\n", cli_inner);

    // allowNewConnection 拒绝测试
    Client c_rej;
    CHECK(c_rej.connect({.host = "127.0.0.1", .port = server.localPort()}));
    for (int i = 0; i < 4; ++i) {
        c_rej.poll(cli_h, i * 10);
        server.poll(srv_h, i * 10);
    }
    CHECK(srv_inner.rejected == 1 && cli_inner.failed == 1 && server.connCount() == 0);

    // 允许接入 + 通过 PollGroup 单时钟驱动完整请求-响应回环
    srv_inner.allow = true;
    Client c1;
    CHECK(c1.connect({.host = "127.0.0.1", .port = server.localPort()}));
    cli_inner.connected = 0;

    auto pg = pollnet::makePollGroup(pollnet::SteadyClock{},
                                     pollnet::bindChannel(c1, cli_h),
                                     pollnet::bindChannel(server, srv_h));

    for (int i = 0; i < 6 && !(srv_inner.connected == 1 && cli_inner.connected == 1); ++i) {
        (void)pg.pollOnce();
    }
    CHECK(srv_inner.connected == 1 && cli_inner.connected == 1 && server.connCount() == 1);

    CHECK(c1.sendParts(std::string_view{"mem-1\r\nmem-2\r\n"}));
    for (int i = 0; i < 6 && cli_inner.replies.size() < 2; ++i) {
        (void)pg.pollOnce();
    }
    CHECK(srv_inner.rx.size() == 2 && cli_inner.replies.size() == 2);
    CHECK(cli_inner.replies[0] == "mem-1" && cli_inner.replies[1] == "mem-2");

    c1.close("client exit");
    pg.pollOnce(999);
    CHECK(srv_inner.disconnected == 1 && server.connCount() == 0);

    return true;
}

}  // namespace

int main() {
    const pollnet_test::TestCase cases[] = {
        {"memory_standalone_replay_and_backpressure", test_memory_standalone_replay_and_backpressure},
        {"memory_backend_duplex_and_poll_group", test_memory_backend_duplex_and_poll_group},
    };
    return pollnet_test::run_test_suite("test_memory", cases);
}
