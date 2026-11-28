#pragma once

// ==========================================
// 后端策略抽象层 (Backend Policy Facade)
// ==========================================
// 目标：以零运行期虚函数开销的 C++20 策略模板，将策略代码与底层 I/O 引擎彻底解耦。
// 同一套业务 Handler 可在以下后端间一行切换：
//   - BusyPollBackend  : 标准非阻塞轮询 (SocketTcpServer / SocketTcpClient)
//   - EventLoopBackend : 跨平台事件循环 (EventLoopTcpServer: epoll / WSAPoll / poll)
//   - 未来扩展         : MemoryBackend (memory.h)、EfviBackend / TcpDirectBackend

#include "pollnet/eventloop.h"
#include "pollnet/socket.h"

#include <concepts>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>

namespace pollnet {

namespace detail {

template <typename Conn>
struct ConceptProbeHandler {
    size_t onData(Conn&, std::span<const uint8_t> data) { return data.size(); }
};

template <typename Impl, typename Handler>
concept HasWaitPoll = requires(Impl& s, Handler& h, int timeout_ms, int64_t now) {
    s.poll(h, timeout_ms);
    s.poll(h, timeout_ms, now);
};

}  // namespace detail

template <typename Server>
concept TcpServerBackend =
    requires { typename Server::Conn; } && TcpConnectionLike<typename Server::Conn> &&
    requires(Server& s, const Server& cs, const TcpServerOptions& opts, const char* reason) {
        { s.listen(opts) } -> std::convertible_to<bool>;
        s.close(reason);
        { cs.lastError() } -> std::convertible_to<std::string_view>;
        { cs.isClosed() } -> std::convertible_to<bool>;
        { cs.connCount() } -> std::convertible_to<size_t>;
        { cs.localPort() } -> std::convertible_to<uint16_t>;
    } &&
    (requires(Server& s, detail::ConceptProbeHandler<typename Server::Conn>& h, int64_t now) {
         s.poll(h);
         s.poll(h, now);
     } || detail::HasWaitPoll<Server, detail::ConceptProbeHandler<typename Server::Conn>>);

template <typename Client>
concept TcpClientBackend =
    requires { typename Client::Conn; } && TcpConnectionLike<typename Client::Conn> &&
    TcpConnectionLike<Client> &&
    requires(Client& c, const Client& cc, detail::ConceptProbeHandler<typename Client::Conn>& h,
             const TcpClientOptions& opts, const char* reason, int64_t now) {
        { c.connect(opts) } -> std::convertible_to<bool>;
        c.allowReconnect();
        c.close(reason);
        { c.conn() } -> std::same_as<typename Client::Conn&>;
        { cc.conn() } -> std::same_as<const typename Client::Conn&>;
        c.poll(h);
        c.poll(h, now);
    };

// 策略 1：标准轮询后端（极简忙轮询，单连接最低单跳延迟）
struct BusyPollBackend {
    template <typename UserData, size_t RecvBufSize, size_t MaxConns, size_t SendBufSize>
    using ServerType = SocketTcpServer<UserData, RecvBufSize, MaxConns, SendBufSize>;

    template <typename UserData, size_t RecvBufSize, size_t SendBufSize>
    using ClientType = SocketTcpClient<UserData, RecvBufSize, SendBufSize>;
};

// 策略 2：跨平台事件循环后端（多连接 O(active) 派发，适合数十到上百连接）
struct EventLoopBackend {
    template <typename UserData, size_t RecvBufSize, size_t MaxConns, size_t SendBufSize>
    using ServerType = EventLoopTcpServer<UserData, RecvBufSize, MaxConns, SendBufSize>;

    template <typename UserData, size_t RecvBufSize, size_t SendBufSize>
    using ClientType = SocketTcpClient<UserData, RecvBufSize, SendBufSize>;
};

// 统一策略化的 TCP 服务端外观：支持在不同 Backend 之间零成本切换
template <typename Backend = BusyPollBackend, typename UserData = EmptyUserData,
          size_t RecvBufSize = 4096, size_t MaxConns = 64, size_t SendBufSize = 0>
class BasicTcpServer {
   public:
    using BackendPolicy = Backend;
    using Impl = typename Backend::template ServerType<UserData, RecvBufSize, MaxConns, SendBufSize>;
    using Conn = typename Impl::Conn;

    static_assert(TcpServerBackend<Impl>, "Backend::ServerType must satisfy TcpServerBackend");

    static constexpr size_t kRecvBufSize = RecvBufSize;
    static constexpr size_t kMaxConns = MaxConns;
    static constexpr size_t kSendBufSize = SendBufSize;

    BasicTcpServer() = default;
    BasicTcpServer(const BasicTcpServer&) = delete;
    BasicTcpServer& operator=(const BasicTcpServer&) = delete;
    BasicTcpServer(BasicTcpServer&&) = delete;
    BasicTcpServer& operator=(BasicTcpServer&&) = delete;

    [[nodiscard]] bool listen(const TcpServerOptions& opts) noexcept { return impl_.listen(opts); }

    void close(const char* reason, bool check_errno = false, int err_override = 0) noexcept {
        if constexpr (requires { impl_.close(reason, check_errno, err_override); }) {
            impl_.close(reason, check_errno, err_override);
        } else {
            (void)check_errno;
            (void)err_override;
            impl_.close(reason);
        }
    }

    [[nodiscard]] std::string_view lastError() const noexcept { return impl_.lastError(); }
    [[nodiscard]] bool isClosed() const noexcept { return impl_.isClosed(); }
    [[nodiscard]] size_t connCount() const noexcept { return impl_.connCount(); }
    [[nodiscard]] uint16_t localPort() const noexcept { return impl_.localPort(); }

    template <typename Handler>
        requires std::invocable<Handler&, Conn&>
    void foreachConn(Handler handler) {
        impl_.foreachConn(handler);
    }

    // 统一非阻塞步进接口（忙轮询策略直接轮询；事件循环策略默认 timeout_ms = 0）
    template <typename Handler>
        requires TcpHandler<Handler, Conn>
    void poll(Handler& handler) {
        if constexpr (detail::HasWaitPoll<Impl, Handler>) {
            impl_.poll(handler, 0);
        } else {
            impl_.poll(handler);
        }
    }

    template <typename Handler>
        requires TcpHandler<Handler, Conn>
    void poll(Handler& handler, int64_t now) {
        if constexpr (detail::HasWaitPoll<Impl, Handler>) {
            impl_.poll(handler, 0, now);
        } else {
            impl_.poll(handler, now);
        }
    }

    // 统一可等待步进接口（若后端不支持阻塞 timeout_ms 则退化为非阻塞 poll）
    template <typename Handler>
        requires TcpHandler<Handler, Conn>
    void pollWait(Handler& handler, int timeout_ms) {
        if constexpr (detail::HasWaitPoll<Impl, Handler>) {
            impl_.poll(handler, timeout_ms);
        } else {
            (void)timeout_ms;
            impl_.poll(handler);
        }
    }

    template <typename Handler>
        requires TcpHandler<Handler, Conn>
    void pollWait(Handler& handler, int timeout_ms, int64_t now) {
        if constexpr (detail::HasWaitPoll<Impl, Handler>) {
            impl_.poll(handler, timeout_ms, now);
        } else {
            (void)timeout_ms;
            impl_.poll(handler, now);
        }
    }

    [[nodiscard]] Impl& native() noexcept { return impl_; }
    [[nodiscard]] const Impl& native() const noexcept { return impl_; }

   private:
    Impl impl_;
};

// 统一策略化的 TCP 客户端外观
template <typename Backend = BusyPollBackend, typename UserData = EmptyUserData,
          size_t RecvBufSize = 4096, size_t SendBufSize = 0>
class BasicTcpClient {
   public:
    using BackendPolicy = Backend;
    using Impl = typename Backend::template ClientType<UserData, RecvBufSize, SendBufSize>;
    using Conn = typename Impl::Conn;

    static_assert(TcpClientBackend<Impl>, "Backend::ClientType must satisfy TcpClientBackend");

    static constexpr size_t kRecvBufSize = RecvBufSize;
    static constexpr size_t kSendBufSize = SendBufSize;

    BasicTcpClient() = default;
    BasicTcpClient(const BasicTcpClient&) = delete;
    BasicTcpClient& operator=(const BasicTcpClient&) = delete;
    BasicTcpClient(BasicTcpClient&&) = delete;
    BasicTcpClient& operator=(BasicTcpClient&&) = delete;

    [[nodiscard]] bool connect(const TcpClientOptions& opts) noexcept { return impl_.connect(opts); }
    void allowReconnect() noexcept { impl_.allowReconnect(); }
    void close(const char* reason) noexcept { impl_.close(reason); }

    [[nodiscard]] Conn& conn() noexcept { return impl_.conn(); }
    [[nodiscard]] const Conn& conn() const noexcept { return impl_.conn(); }

    [[nodiscard]] bool isConnected() const noexcept { return impl_.isConnected(); }
    [[nodiscard]] std::string_view lastError() const noexcept { return impl_.lastError(); }
    [[nodiscard]] std::optional<Endpoint> peer() const noexcept { return impl_.peer(); }

    [[nodiscard]] size_t pendingSendBytes() const noexcept { return impl_.pendingSendBytes(); }
    [[nodiscard]] size_t freeSendBytes() const noexcept { return impl_.freeSendBytes(); }
    bool flushSendBuffer() noexcept { return impl_.flushSendBuffer(); }

    [[nodiscard]] int writeSome(const void* data, size_t size, bool more = false) noexcept {
        return impl_.writeSome(data, size, more);
    }
    [[nodiscard]] int writeSome(IoSlice slice, bool more = false) noexcept {
        return impl_.writeSome(slice, more);
    }
    [[nodiscard]] int writeSome(std::span<const IoSlice> slices, bool more = false) noexcept {
        return impl_.writeSome(slices, more);
    }

    [[nodiscard]] bool writeNonblock(const void* data, size_t size, bool more = false) noexcept {
        return impl_.writeNonblock(data, size, more);
    }
    [[nodiscard]] bool writeNonblock(IoSlice slice, bool more = false) noexcept {
        return impl_.writeNonblock(slice, more);
    }
    [[nodiscard]] bool writeNonblock(std::span<const IoSlice> slices, bool more = false) noexcept {
        return impl_.writeNonblock(slices, more);
    }

    template <SendPart... Parts>
        requires(sizeof...(Parts) > 0)
    [[nodiscard]] bool sendParts(const Parts&... parts) noexcept {
        return impl_.sendParts(parts...);
    }

    [[nodiscard]] bool write(const void* data, size_t size, bool more = false) noexcept {
        return impl_.write(data, size, more);
    }
    [[nodiscard]] bool write(IoSlice slice, bool more = false) noexcept {
        return impl_.write(slice, more);
    }
    [[nodiscard]] bool write(std::span<const IoSlice> slices, bool more = false) noexcept {
        return impl_.write(slices, more);
    }

    template <typename Handler>
        requires TcpHandler<Handler, Conn>
    void poll(Handler& handler) {
        impl_.poll(handler);
    }

    template <typename Handler>
        requires TcpHandler<Handler, Conn>
    void poll(Handler& handler, int64_t now) {
        impl_.poll(handler, now);
    }

    [[nodiscard]] Impl& native() noexcept { return impl_; }
    [[nodiscard]] const Impl& native() const noexcept { return impl_; }

   private:
    Impl impl_;
};

}  // namespace pollnet
