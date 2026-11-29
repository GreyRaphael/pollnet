#include <cstdint>
#include <memory>
#include <new>
#include <span>

#include "pollnet/backend.h"
#include "pollnet/eventloop.h"
#include "pollnet/hft.h"
#include "pollnet/memory.h"
#include "pollnet/socket.h"

namespace {

struct OdrTick {
    uint32_t seq;
    uint64_t ts;
};

struct OdrHandler {
    size_t onData(auto&, std::span<const uint8_t> data) { return data.size(); }
};

struct OdrFramingHandler {
    void onMessage(auto&, const OdrTick&) {}
};

}  // namespace

// 在独立翻译单元中实例化 pollnet 全核心模板与内联符号，用于多 TU 链接 ODR 校验
bool odr_helper_smoke() {
    auto ep = pollnet::Endpoint::from("127.0.0.1", 12345);
    if (!ep.has_value() || ep->port() != 12345) return false;

    pollnet::TcpClient<> client;
    pollnet::TcpServer<pollnet::EmptyUserData, 4096, 4> server;
    pollnet::EventLoopTcpServer<pollnet::EmptyUserData, 4096, 4, 1024> ev_server;
    // 默认 MaxConns=64 的 BasicTcpServer 体积约 275KB~805KB，改用 nothrow 动态分配以兼容 Windows 默认 1MiB 栈
    std::unique_ptr<pollnet::BasicTcpServer<pollnet::BusyPollBackend>> bs1(
        new (std::nothrow) pollnet::BasicTcpServer<pollnet::BusyPollBackend>());
    std::unique_ptr<pollnet::BasicTcpServer<pollnet::EventLoopBackend>> bs2(
        new (std::nothrow) pollnet::BasicTcpServer<pollnet::EventLoopBackend>());
    std::unique_ptr<pollnet::BasicTcpServer<pollnet::MemoryBackend>> bs_mem(
        new (std::nothrow) pollnet::BasicTcpServer<pollnet::MemoryBackend>());
    if (!bs1 || !bs2 || !bs_mem) return false;
    pollnet::BasicTcpClient<pollnet::BusyPollBackend> bc1;
    pollnet::BasicTcpClient<pollnet::MemoryBackend> bc_mem;
    pollnet::MemoryConnection<> mem_conn;
    pollnet::UdpSocket<1500> udp;
    pollnet::TscClock tsc;
    pollnet::FeedArbiter<> arb{1};
    pollnet::HeartbeatTracker hb;

    OdrHandler h;
    OdrFramingHandler fh;
    auto framed = pollnet::makeFixedFrameHandler<OdrTick>(fh);
    auto pg = pollnet::makePollGroup(pollnet::SteadyClock{}, pollnet::bindChannel(*bs1, framed),
                                     pollnet::bindChannel(bc1, h));
    (void)pg.pollOnce();
    (void)tsc.nowNs();
    (void)arb.onPacket(0, 1);
    (void)hb.step(0);
    client.poll(h);
    server.poll(framed);
    ev_server.poll(h, 0);
    bs1->poll(framed);
    bs2->pollWait(h, 0);
    bs_mem->poll(framed);
    bc1.poll(h);
    bc_mem.poll(h);
    mem_conn.open();
    mem_conn.poll(h);
    (void)udp.isClosed();
    return client.freeSendBytes() == 0 && mem_conn.outgoingBytes() == 0;
}
