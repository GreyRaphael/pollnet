#pragma once

// ==========================================
// 纯内存确定性回放后端 (In-Memory Deterministic Backend)
// ==========================================
// 目标：零 Socket、零系统调用、零堆分配，完全满足 TcpConnectionLike / TcpServerBackend / TcpClientBackend：
//   1. MemoryConnection : 支持 feedIncoming 注入历史字节流、drainOutgoing 检查发出报文、
//                         setWriteLimit 模拟内核部分写与 SendBufSize 背压，以及外部时间戳超时回放；
//   2. MemoryTcpServer / MemoryTcpClient / MemoryBackend : 支持 BasicTcpServer<MemoryBackend> 与
//                         BasicTcpClient<MemoryBackend> 同进程无 Socket 双工联调。

#include "pollnet/backend.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <optional>
#include <span>
#include <string_view>

namespace pollnet {

namespace detail {

struct MemoryWireSink {
    virtual ~MemoryWireSink() = default;
    [[nodiscard]] virtual size_t pushWireBytes(const uint8_t* data, size_t len) noexcept = 0;
    virtual void onPeerClosed() noexcept = 0;
    virtual void detachPeer(MemoryWireSink* expected) noexcept = 0;
};

struct MemoryConnectTicket {
    bool active = false;
    bool accepted = false;
    bool rejected = false;
    bool client_alive = false;
    Endpoint client_ep{};
    MemoryWireSink* client_sink = nullptr;
    MemoryWireSink** client_peer_slot = nullptr;
    void (*wire_client_fn)(void* cli_conn_ptr, uint16_t srv_port, MemoryWireSink* srv_sink) = nullptr;
    void* client_conn_ptr = nullptr;
    MemoryConnectTicket* next = nullptr;
};

class MemoryServerBase {
   public:
    virtual ~MemoryServerBase() = default;
    virtual void onHubUnregister() noexcept = 0;
    [[nodiscard]] virtual bool enqueueTicket(MemoryConnectTicket* ticket) noexcept = 0;
    virtual void cancelTicket(MemoryConnectTicket* ticket) noexcept = 0;
};

class MemoryHub {
   public:
    static constexpr size_t kMaxServers = 64;

    static MemoryHub& instance() noexcept {
        static MemoryHub hub;
        return hub;
    }

    struct LockGuard {
        explicit LockGuard(std::atomic_flag& flag) noexcept : flag_(flag) {
            while (flag_.test_and_set(std::memory_order_acquire)) {
            }
        }
        ~LockGuard() { flag_.clear(std::memory_order_release); }
        std::atomic_flag& flag_;
    };

    [[nodiscard]] std::atomic_flag& mutex() noexcept { return lock_; }

    [[nodiscard]] bool registerServer(MemoryServerBase* srv, uint16_t requested_port,
                                      uint16_t& assigned_port) noexcept {
        LockGuard guard(lock_);
        size_t free_idx = kMaxServers;
        for (size_t i = 0; i < kMaxServers; ++i) {
            if (slots_[i].srv == nullptr) {
                if (free_idx == kMaxServers) free_idx = i;
            } else if (requested_port != 0 && slots_[i].port == requested_port) {
                return false;
            }
        }
        if (free_idx == kMaxServers) return false;

        uint16_t port = requested_port;
        if (port == 0) {
            for (size_t tries = 0; tries < 50000; ++tries) {
                uint16_t cand = static_cast<uint16_t>(10000 + (next_ephemeral_++ % 50000));
                if (!portInUseLocked(cand)) {
                    port = cand;
                    break;
                }
            }
            if (port == 0) return false;
        }
        slots_[free_idx] = Entry{srv, port};
        assigned_port = port;
        return true;
    }

    void unregisterServer(MemoryServerBase* srv) noexcept {
        LockGuard guard(lock_);
        for (size_t i = 0; i < kMaxServers; ++i) {
            if (slots_[i].srv == srv) {
                slots_[i] = Entry{};
            }
        }
        srv->onHubUnregister();
    }

    [[nodiscard]] bool submitConnect(uint16_t port, MemoryConnectTicket* ticket) noexcept {
        LockGuard guard(lock_);
        for (size_t i = 0; i < kMaxServers; ++i) {
            if (slots_[i].srv != nullptr && slots_[i].port == port) {
                return slots_[i].srv->enqueueTicket(ticket);
            }
        }
        return false;
    }

    void cancelConnect(uint16_t port, MemoryConnectTicket* ticket) noexcept {
        LockGuard guard(lock_);
        for (size_t i = 0; i < kMaxServers; ++i) {
            if (slots_[i].srv != nullptr && slots_[i].port == port) {
                slots_[i].srv->cancelTicket(ticket);
            }
        }
        ticket->active = false;
        ticket->client_alive = false;
    }

    [[nodiscard]] uint16_t allocClientPort() noexcept {
        LockGuard guard(lock_);
        return static_cast<uint16_t>(20000 + (next_client_port_++ % 40000));
    }

   private:
    struct Entry {
        MemoryServerBase* srv = nullptr;
        uint16_t port = 0;
    };

    [[nodiscard]] bool portInUseLocked(uint16_t port) const noexcept {
        for (size_t i = 0; i < kMaxServers; ++i) {
            if (slots_[i].srv != nullptr && slots_[i].port == port) return true;
        }
        return false;
    }

    std::atomic_flag lock_ = ATOMIC_FLAG_INIT;
    std::array<Entry, kMaxServers> slots_{};
    uint32_t next_ephemeral_ = 0;
    uint32_t next_client_port_ = 0;
};

}  // namespace detail

template <typename UserData, size_t RecvBufSize, size_t SendBufSize>
class MemoryTcpClient;

template <typename UserData, size_t RecvBufSize, size_t MaxConns, size_t SendBufSize>
class MemoryTcpServer;

template <typename UserData = EmptyUserData, size_t RecvBufSize = 4096, size_t SendBufSize = 0>
class MemoryConnection : public UserData, private detail::MemoryWireSink {
    static_assert(RecvBufSize > 0 &&
                      RecvBufSize <= static_cast<size_t>(std::numeric_limits<int>::max()),
                  "RecvBufSize must be in (0, INT_MAX]");
    static_assert(SendBufSize <= static_cast<size_t>(std::numeric_limits<int>::max()),
                  "SendBufSize must be <= INT_MAX");

    static constexpr size_t kStandaloneWireCap =
        (RecvBufSize > SendBufSize ? RecvBufSize : SendBufSize) > 4096
            ? (RecvBufSize > SendBufSize ? RecvBufSize : SendBufSize)
            : 4096;

   public:
    static constexpr size_t kRecvBufSize = RecvBufSize;
    static constexpr size_t kSendBufSize = SendBufSize;

    MemoryConnection() = default;
    MemoryConnection(const MemoryConnection&) = delete;
    MemoryConnection& operator=(const MemoryConnection&) = delete;
    MemoryConnection(MemoryConnection&&) = delete;
    MemoryConnection& operator=(MemoryConnection&&) = delete;

    ~MemoryConnection() override { close("destruct"); }

    // 独立回放模式初始化（无需 MemoryTcpServer/Client 即可直接喂入历史流测试 Handler）
    void open(int64_t now = 0, Endpoint peer_ep = Endpoint::loopback(0),
              std::chrono::milliseconds send_timeout = {},
              std::chrono::milliseconds recv_timeout = {}) noexcept {
        openInternal(now, peer_ep, detail::to_timeout_ns(send_timeout),
                     detail::to_timeout_ns(recv_timeout), nullptr);
    }

    // 注入对端发来的字节流（支持分片多次注入，测试粘包/半包拆帧）
    [[nodiscard]] bool feedIncoming(const void* data, size_t len) noexcept {
        if (!connected_) return false;
        if (len == 0) return true;
        return in_wire_.append(data, len);
    }

    template <ByteRange R>
    [[nodiscard]] bool feedIncoming(const R& range) noexcept {
        return feedIncoming(std::ranges::data(range), std::ranges::size(range));
    }

    template <SendPart... Parts>
        requires(sizeof...(Parts) > 0)
    [[nodiscard]] bool feedIncomingParts(const Parts&... parts) noexcept {
        std::array<IoSlice, sizeof...(Parts)> slices{detail::make_io_slice(parts)...};
        return in_wire_.appendSlices(std::span<const IoSlice>{slices}, 0);
    }

    void pushRemoteClose() noexcept { remote_closed_ = true; }

    // 读取独立回放模式下本连接已“发向内核”的数据
    [[nodiscard]] size_t outgoingBytes() const noexcept { return out_wire_.size(); }

    size_t drainOutgoing(void* dst, size_t max_len) noexcept {
        size_t total = 0;
        std::array<IoSlice, 2> parts{};
        size_t cnt = out_wire_.peekSlices(parts);
        for (size_t i = 0; i < cnt && total < max_len; ++i) {
            size_t take = std::min(parts[i].size, max_len - total);
            if (dst != nullptr && take > 0) {
                std::memcpy(static_cast<uint8_t*>(dst) + total, parts[i].data, take);
            }
            total += take;
        }
        if (total > 0) {
            out_wire_.consume(total);
        }
        return total;
    }

    // 模拟内核单次发送上限（0 表示模拟 EAGAIN 完全阻塞，clearWriteLimit 恢复无限制）
    void setWriteLimit(size_t max_bytes) noexcept {
        write_limit_ = max_bytes;
        write_blocked_ = (max_bytes == 0);
    }

    void clearWriteLimit() noexcept {
        write_limit_ = std::numeric_limits<size_t>::max();
        write_blocked_ = false;
    }

    [[nodiscard]] std::string_view lastError() const noexcept { return last_error_; }
    [[nodiscard]] bool isConnected() const noexcept { return connected_; }
    [[nodiscard]] size_t pendingSendBytes() const noexcept { return send_buf_.size(); }
    [[nodiscard]] size_t freeSendBytes() const noexcept { return send_buf_.free(); }

    [[nodiscard]] std::optional<Endpoint> peer() const noexcept {
        if (!connected_) return std::nullopt;
        return peer_ep_;
    }

    void close(const char* reason, bool check_errno = false, int err_override = 0) noexcept {
        (void)check_errno;
        (void)err_override;
        detail::MemoryWireSink* sink = peer_sink_;
        peer_sink_ = nullptr;
        if (sink != nullptr) {
            sink->onPeerClosed();
            sink->detachPeer(this);
        }
        if (connected_) {
            saveError(reason);
            connected_ = false;
        }
        send_buf_.clear();
    }

    bool flushSendBuffer() noexcept {
        if constexpr (SendBufSize == 0) {
            return isConnected();
        } else {
            if (!connected_) return false;
            while (!send_buf_.empty()) {
                std::array<IoSlice, 2> parts{};
                size_t cnt = send_buf_.peekSlices(parts);
                int sent = writeSomeRaw(std::span<const IoSlice>{parts.data(), cnt}, false);
                if (sent < 0) return false;
                if (sent == 0) break;
                send_buf_.consume(static_cast<size_t>(sent));
            }
            return true;
        }
    }

    [[nodiscard]] int writeSome(const void* data, size_t size, bool more = false) noexcept {
        if constexpr (SendBufSize > 0) {
            if (!send_buf_.empty()) {
                if (!flushSendBuffer()) return -1;
                if (!send_buf_.empty()) return 0;
            }
        }
        return writeSomeRaw(data, size, more);
    }

    [[nodiscard]] int writeSome(IoSlice slice, bool more = false) noexcept {
        return writeSome(slice.data, slice.size, more);
    }

    [[nodiscard]] int writeSome(std::span<const IoSlice> slices, bool more = false) noexcept {
        if constexpr (SendBufSize > 0) {
            if (!send_buf_.empty()) {
                if (!flushSendBuffer()) return -1;
                if (!send_buf_.empty()) return 0;
            }
        }
        return writeSomeRaw(slices, more);
    }

    [[nodiscard]] bool writeNonblock(const void* data, size_t size, bool more = false) noexcept {
        if (size == 0) return isConnected();
        if (!data) {
            close("invalid send buffer");
            return false;
        }
        if (size > static_cast<size_t>(std::numeric_limits<int>::max())) {
            close("send size overflow");
            return false;
        }
        if constexpr (SendBufSize == 0) {
            int sent = writeSomeRaw(data, size, more);
            if (sent < 0) return false;
            if (static_cast<size_t>(sent) != size) {
                close("send buffer full");
                return false;
            }
            return true;
        } else {
            if (!connected_) return false;
            if (!send_buf_.empty()) {
                if (!flushSendBuffer()) return false;
                if (!send_buf_.empty()) {
                    if (size > send_buf_.free()) return false;
                    [[maybe_unused]] bool ok = send_buf_.append(data, size);
                    return true;
                }
            }
            int sent = writeSomeRaw(data, size, more);
            if (sent < 0) return false;
            size_t rem = size - static_cast<size_t>(sent);
            if (rem == 0) return true;
            if (rem <= send_buf_.free()) {
                [[maybe_unused]] bool ok =
                    send_buf_.append(static_cast<const uint8_t*>(data) + sent, rem);
                return true;
            }
            if (sent == 0) return false;
            close("send buffer full");
            return false;
        }
    }

    [[nodiscard]] bool writeNonblock(IoSlice slice, bool more = false) noexcept {
        return writeNonblock(slice.data, slice.size, more);
    }

    [[nodiscard]] bool writeNonblock(std::span<const IoSlice> slices, bool more = false) noexcept {
        constexpr size_t kMaxIov = 64;
        size_t total_bytes = 0;
        for (const auto& s : slices) {
            if (s.size == 0) continue;
            if (!s.data) {
                close("invalid io slice");
                return false;
            }
            if (s.size > static_cast<size_t>(std::numeric_limits<int>::max()) - total_bytes) {
                close("send size overflow");
                return false;
            }
            total_bytes += s.size;
        }
        if (total_bytes == 0) return isConnected();

        if constexpr (SendBufSize > 0) {
            if (!connected_) return false;
            if (!send_buf_.empty()) {
                if (!flushSendBuffer()) return false;
                if (!send_buf_.empty()) {
                    if (total_bytes > send_buf_.free()) return false;
                    [[maybe_unused]] bool ok = send_buf_.appendSlices(slices, 0);
                    return true;
                }
            }
        }

        size_t offset = 0;
        size_t total_sent = 0;
        while (offset < slices.size()) {
            size_t count = std::min(kMaxIov, slices.size() - offset);
            size_t chunk_bytes = 0;
            for (size_t i = 0; i < count; ++i) chunk_bytes += slices[offset + i].size;
            bool chunk_more = more || (offset + count < slices.size());
            int sent = writeSomeRaw(slices.subspan(offset, count), chunk_more);
            if (sent < 0) return false;
            total_sent += static_cast<size_t>(sent);
            if (static_cast<size_t>(sent) != chunk_bytes) {
                if constexpr (SendBufSize > 0) {
                    size_t rem = total_bytes - total_sent;
                    if (rem <= send_buf_.free()) {
                        [[maybe_unused]] bool ok = send_buf_.appendSlices(slices, total_sent);
                        return true;
                    }
                    if (total_sent == 0) return false;
                }
                close("send buffer full");
                return false;
            }
            offset += count;
        }
        return true;
    }

    template <SendPart... Parts>
        requires(sizeof...(Parts) > 0)
    [[nodiscard]] bool sendParts(const Parts&... parts) noexcept {
        std::array<IoSlice, sizeof...(Parts)> slices{detail::make_io_slice(parts)...};
        return writeNonblock(std::span<const IoSlice>{slices});
    }

    [[nodiscard]] bool write(const void* data_, size_t size, bool more = false) noexcept {
        if (size == 0) return isConnected();
        if (!data_) {
            close("invalid send buffer");
            return false;
        }
        if constexpr (SendBufSize > 0) {
            while (!send_buf_.empty()) {
                size_t before = send_buf_.size();
                if (!flushSendBuffer()) return false;
                if (send_buf_.size() == before) {
                    close("send buffer full");
                    return false;
                }
            }
        }
        const uint8_t* data = static_cast<const uint8_t*>(data_);
        do {
            int sent = writeSomeRaw(data, size, more);
            if (sent <= 0) {
                if (sent == 0) close("send buffer full");
                return false;
            }
            data += sent;
            size -= static_cast<size_t>(sent);
        } while (size != 0);
        return true;
    }

    [[nodiscard]] bool write(IoSlice slice, bool more = false) noexcept {
        return write(slice.data, slice.size, more);
    }

    [[nodiscard]] bool write(std::span<const IoSlice> slices, bool more = false) noexcept {
        constexpr size_t kMaxIov = 64;
        size_t total_bytes = 0;
        for (const auto& s : slices) {
            if (s.size == 0) continue;
            if (!s.data) {
                close("invalid io slice");
                return false;
            }
            total_bytes += s.size;
        }
        if (total_bytes == 0) return isConnected();

        if constexpr (SendBufSize > 0) {
            while (!send_buf_.empty()) {
                size_t before = send_buf_.size();
                if (!flushSendBuffer()) return false;
                if (send_buf_.size() == before) {
                    close("send buffer full");
                    return false;
                }
            }
        }

        size_t idx = 0;
        size_t slice_off = 0;
        while (idx < slices.size()) {
            std::array<IoSlice, kMaxIov> cur{};
            size_t cnt = 0;
            for (size_t i = idx; i < slices.size() && cnt < kMaxIov; ++i) {
                size_t off = (i == idx) ? slice_off : 0;
                if (slices[i].size <= off) continue;
                cur[cnt++] = IoSlice{static_cast<const uint8_t*>(slices[i].data) + off,
                                     slices[i].size - off};
            }
            if (cnt == 0) break;

            int sent = writeSomeRaw(std::span<const IoSlice>{cur.data(), cnt}, more);
            if (sent <= 0) {
                if (sent == 0) close("send buffer full");
                return false;
            }
            size_t adv = static_cast<size_t>(sent);
            while (adv > 0 && idx < slices.size()) {
                size_t avail = slices[idx].size - slice_off;
                if (adv < avail) {
                    slice_off += adv;
                    adv = 0;
                } else {
                    adv -= avail;
                    ++idx;
                    slice_off = 0;
                }
            }
            while (idx < slices.size() && slices[idx].size == 0) {
                ++idx;
                slice_off = 0;
            }
        }
        return true;
    }

    // 独立回放模式步进单次连接（无需包装 Server/Client）
    template <typename Handler>
        requires TcpHandler<Handler, MemoryConnection>
    void poll(Handler& handler, int64_t now = 0) {
        if (connected_) {
            pollConn(now, handler);
        }
    }

   protected:
    template <typename, size_t, size_t>
    friend class MemoryTcpClient;

    template <typename, size_t, size_t, size_t>
    friend class MemoryTcpServer;

    [[nodiscard]] detail::MemoryWireSink* asWireSink() noexcept { return this; }
    [[nodiscard]] detail::MemoryWireSink** peerSinkSlot() noexcept { return &peer_sink_; }

    void openInternal(int64_t now, Endpoint peer_ep, int64_t send_timeout_ns,
                      int64_t recv_timeout_ns, detail::MemoryWireSink* sink) noexcept {
        peer_sink_ = sink;
        peer_ep_ = peer_ep;
        connected_ = true;
        remote_closed_ = false;
        head_ = tail_ = 0;
        last_now_ = now;
        send_ts_ = now;
        recv_ts_ = now;
        send_timeout_ns_ = send_timeout_ns;
        recv_timeout_ns_ = recv_timeout_ns;
        write_limit_ = std::numeric_limits<size_t>::max();
        write_blocked_ = false;
        in_wire_.clear();
        out_wire_.clear();
        send_buf_.clear();
        last_error_[0] = '\0';
    }

    template <typename Handler>
    void pollConn(int64_t now, Handler& handler) {
        last_now_ = now;
        if constexpr (SendBufSize > 0) {
            if (!flushSendBuffer()) return;
        }
        if (send_timeout_ns_ > 0 && now - send_ts_ >= send_timeout_ns_) {
            detail::dispatch_send_timeout(handler, *this);
            send_ts_ = now;
        }
        bool got_data = readStep(handler);
        if (recv_timeout_ns_ > 0 && isConnected()) {
            if (!got_data && now - recv_ts_ >= recv_timeout_ns_) {
                detail::dispatch_recv_timeout(handler, *this);
                got_data = true;
            }
            if (got_data) {
                recv_ts_ = now;
            }
        }
    }

    void saveError(const char* msg) noexcept {
        detail::format_socket_error(last_error_, sizeof(last_error_), msg, false, 0);
    }

   private:
    [[nodiscard]] size_t pushWireBytes(const uint8_t* data, size_t len) noexcept override {
        if (!connected_ || len == 0 || !data) return 0;
        size_t take = std::min(len, in_wire_.free());
        if (take == 0) return 0;
        [[maybe_unused]] bool ok = in_wire_.append(data, take);
        return take;
    }

    void onPeerClosed() noexcept override { remote_closed_ = true; }

    void detachPeer(detail::MemoryWireSink* expected) noexcept override {
        if (peer_sink_ == expected) {
            peer_sink_ = nullptr;
        }
    }

    [[nodiscard]] int writeSomeRaw(const void* data, size_t size, bool more = false) noexcept {
        (void)more;
        if (!connected_) return -1;
        if (size == 0) return 0;
        if (!data) {
            close("invalid send buffer");
            return -1;
        }
        if (size > static_cast<size_t>(std::numeric_limits<int>::max())) {
            close("send size overflow");
            return -1;
        }
        if (write_blocked_) return 0;
        size_t capped = std::min(size, write_limit_);
        size_t written = 0;
        if (peer_sink_ != nullptr) {
            written = peer_sink_->pushWireBytes(static_cast<const uint8_t*>(data), capped);
        } else {
            written = std::min(capped, out_wire_.free());
            if (written > 0) {
                [[maybe_unused]] bool ok = out_wire_.append(data, written);
            }
        }
        if (written > 0 && send_timeout_ns_ > 0) {
            send_ts_ = last_now_;
        }
        return static_cast<int>(written);
    }

    [[nodiscard]] int writeSomeRaw(std::span<const IoSlice> slices, bool more = false) noexcept {
        (void)more;
        if (!connected_) return -1;
        if (slices.empty()) return 0;

        size_t total_len = 0;
        for (const auto& s : slices) {
            if (s.size == 0) continue;
            if (!s.data) {
                close("invalid io slice");
                return -1;
            }
            if (s.size > static_cast<size_t>(std::numeric_limits<int>::max()) - total_len) {
                close("send size overflow");
                return -1;
            }
            total_len += s.size;
        }
        if (total_len == 0) return 0;
        if (write_blocked_) return 0;

        size_t budget = std::min(total_len, write_limit_);
        size_t written_total = 0;
        for (const auto& s : slices) {
            if (s.size == 0) continue;
            size_t want = std::min(s.size, budget - written_total);
            if (want == 0) break;
            size_t got = 0;
            if (peer_sink_ != nullptr) {
                got = peer_sink_->pushWireBytes(static_cast<const uint8_t*>(s.data), want);
            } else {
                got = std::min(want, out_wire_.free());
                if (got > 0) {
                    [[maybe_unused]] bool ok = out_wire_.append(s.data, got);
                }
            }
            written_total += got;
            if (got < want) break;
        }
        if (written_total > 0 && send_timeout_ns_ > 0) {
            send_ts_ = last_now_;
        }
        return static_cast<int>(written_total);
    }

    template <typename Handler>
    bool readStep(Handler& handler) {
        if (!connected_) return false;
        if (tail_ >= RecvBufSize) {
            close("recv buf full");
            return false;
        }

        size_t pulled = 0;
        if (!in_wire_.empty()) {
            size_t space = RecvBufSize - tail_;
            std::array<IoSlice, 2> parts{};
            size_t cnt = in_wire_.peekSlices(parts);
            for (size_t i = 0; i < cnt && pulled < space; ++i) {
                size_t take = std::min(parts[i].size, space - pulled);
                if (take > 0) {
                    std::memcpy(recvbuf_ + tail_ + pulled, parts[i].data, take);
                    pulled += take;
                }
            }
            if (pulled > 0) {
                in_wire_.consume(pulled);
                tail_ += pulled;
            }
        }

        if (pulled == 0) {
            if (remote_closed_) {
                close("remote close");
            }
            return false;
        }

        size_t avail = tail_ - head_;
        size_t consumed =
            static_cast<size_t>(handler.onData(*this, std::span<const uint8_t>{recvbuf_ + head_, avail}));
        if (!isConnected()) {
            head_ = tail_ = 0;
            return false;
        }
        if (consumed > avail) {
            close("invalid consumed size");
            return false;
        }

        size_t remaining = avail - consumed;
        if (remaining == 0) {
            head_ = tail_ = 0;
        } else if (remaining < RecvBufSize) {
            head_ += consumed;
            if ((head_ >= RecvBufSize / 2 || tail_ == RecvBufSize) && head_ > 0 &&
                head_ + remaining <= RecvBufSize) {
                std::memmove(recvbuf_, recvbuf_ + head_, remaining);
                head_ = 0;
                tail_ = remaining;
            } else if (tail_ == RecvBufSize) {
                close("recv buf full");
            }
        } else {
            close("recv buf full");
        }
        return true;
    }

    detail::MemoryWireSink* peer_sink_ = nullptr;
    Endpoint peer_ep_{};
    bool connected_ = false;
    bool remote_closed_ = false;
    bool write_blocked_ = false;
    size_t head_ = 0;
    size_t tail_ = 0;
    size_t write_limit_ = std::numeric_limits<size_t>::max();
    int64_t last_now_ = 0;
    int64_t send_ts_ = 0;
    int64_t recv_ts_ = 0;
    int64_t send_timeout_ns_ = 0;
    int64_t recv_timeout_ns_ = 0;
    uint8_t recvbuf_[RecvBufSize]{};
    detail::StaticSendBuffer<RecvBufSize> in_wire_;
    detail::StaticSendBuffer<kStandaloneWireCap> out_wire_;
    [[no_unique_address]] detail::StaticSendBuffer<SendBufSize> send_buf_;
    char last_error_[128] = "";
};

template <typename UserData = EmptyUserData, size_t RecvBufSize = 4096, size_t SendBufSize = 0>
class MemoryTcpClient {
   public:
    using Conn = MemoryConnection<UserData, RecvBufSize, SendBufSize>;

    MemoryTcpClient() = default;
    MemoryTcpClient(const MemoryTcpClient&) = delete;
    MemoryTcpClient& operator=(const MemoryTcpClient&) = delete;
    MemoryTcpClient(MemoryTcpClient&&) = delete;
    MemoryTcpClient& operator=(MemoryTcpClient&&) = delete;

    ~MemoryTcpClient() { closePendingConnect(); }

    [[nodiscard]] bool connect(const TcpClientOptions& opts) noexcept {
        conn_.close("reinit");
        closePendingConnect();
        initialized_ = false;
        report_disconnect_ = false;
        pending_connect_notify_ = false;
        can_connect_immediately_ = true;
        last_retry_ts_ = 0;
        conn_start_ts_ = 0;
        server_port_ = 0;
        server_ep_ = {};
        local_port_ = opts.local_port;
        retry_interval_ns_ = detail::to_timeout_ns(opts.retry_interval);
        connect_timeout_ns_ = detail::to_timeout_ns(opts.connect_timeout);
        send_timeout_ns_ = detail::to_timeout_ns(opts.send_timeout);
        recv_timeout_ns_ = detail::to_timeout_ns(opts.recv_timeout);

        auto ep = Endpoint::from(opts.host, opts.port);
        if (!ep) {
            conn_.saveError("invalid host");
            return false;
        }
        server_ep_ = *ep;
        server_port_ = opts.port;
        if (local_port_ == 0) {
            local_port_ = detail::MemoryHub::instance().allocClientPort();
        }
        initialized_ = true;
        return true;
    }

    void allowReconnect() noexcept { can_connect_immediately_ = true; }

    void close(const char* reason) noexcept {
        pending_connect_notify_ = false;
        closePendingConnect();
        conn_.close(reason);
    }

    [[nodiscard]] Conn& conn() noexcept { return conn_; }
    [[nodiscard]] const Conn& conn() const noexcept { return conn_; }

    [[nodiscard]] bool isConnected() const noexcept { return conn_.isConnected(); }
    [[nodiscard]] std::string_view lastError() const noexcept { return conn_.lastError(); }
    [[nodiscard]] std::optional<Endpoint> peer() const noexcept { return conn_.peer(); }
    [[nodiscard]] size_t pendingSendBytes() const noexcept { return conn_.pendingSendBytes(); }
    [[nodiscard]] size_t freeSendBytes() const noexcept { return conn_.freeSendBytes(); }
    bool flushSendBuffer() noexcept { return conn_.flushSendBuffer(); }

    [[nodiscard]] int writeSome(const void* data, size_t size, bool more = false) noexcept {
        return conn_.writeSome(data, size, more);
    }
    [[nodiscard]] int writeSome(IoSlice slice, bool more = false) noexcept {
        return conn_.writeSome(slice, more);
    }
    [[nodiscard]] int writeSome(std::span<const IoSlice> slices, bool more = false) noexcept {
        return conn_.writeSome(slices, more);
    }

    [[nodiscard]] bool writeNonblock(const void* data, size_t size, bool more = false) noexcept {
        return conn_.writeNonblock(data, size, more);
    }
    [[nodiscard]] bool writeNonblock(IoSlice slice, bool more = false) noexcept {
        return conn_.writeNonblock(slice, more);
    }
    [[nodiscard]] bool writeNonblock(std::span<const IoSlice> slices, bool more = false) noexcept {
        return conn_.writeNonblock(slices, more);
    }

    template <SendPart... Parts>
        requires(sizeof...(Parts) > 0)
    [[nodiscard]] bool sendParts(const Parts&... parts) noexcept {
        return conn_.sendParts(parts...);
    }

    [[nodiscard]] bool write(const void* data, size_t size, bool more = false) noexcept {
        return conn_.write(data, size, more);
    }
    [[nodiscard]] bool write(IoSlice slice, bool more = false) noexcept {
        return conn_.write(slice, more);
    }
    [[nodiscard]] bool write(std::span<const IoSlice> slices, bool more = false) noexcept {
        return conn_.write(slices, more);
    }

    template <typename Handler>
        requires TcpHandler<Handler, Conn>
    void poll(Handler& handler) {
        int64_t now = (!conn_.isConnected() || pending_connect_notify_ || send_timeout_ns_ > 0 ||
                       recv_timeout_ns_ > 0)
                          ? now_ns()
                          : 0;
        poll(handler, now);
    }

    template <typename Handler>
        requires TcpHandler<Handler, Conn>
    void poll(Handler& handler, int64_t now) {
        if (!initialized_) return;
        if (pending_connect_notify_) {
            pending_connect_notify_ = false;
            ticket_ = detail::MemoryConnectTicket{};
            report_disconnect_ = true;
            detail::dispatch_connect(handler, conn_);
            if (!conn_.isConnected()) {
                return;
            }
            conn_.pollConn(now, handler);
            return;
        }
        if (!conn_.isConnected()) {
            if (report_disconnect_) {
                detail::dispatch_disconnect(handler, conn_);
                report_disconnect_ = false;
            }
            int ret = stepConnect(now);
            if (ret <= 0) {
                if (ret < 0) detail::dispatch_connect_failed(handler);
                return;
            }
            report_disconnect_ = true;
            detail::dispatch_connect(handler, conn_);
        }
        conn_.pollConn(now, handler);
    }

   private:
    static void wireAcceptedConn(void* raw_ptr, uint16_t /*srv_port*/,
                                 detail::MemoryWireSink* srv_sink) noexcept {
        auto* self = static_cast<MemoryTcpClient*>(raw_ptr);
        self->conn_.openInternal(self->last_step_now_, self->server_ep_, self->send_timeout_ns_,
                                 self->recv_timeout_ns_, srv_sink);
        self->pending_connect_notify_ = true;
    }

    void closePendingConnect() noexcept {
        if (ticket_.active) {
            detail::MemoryHub::instance().cancelConnect(server_port_, &ticket_);
        }
        ticket_ = detail::MemoryConnectTicket{};
    }

    int stepConnect(int64_t now) noexcept {
        last_step_now_ = now;
        if (!ticket_.active) {
            if (!can_connect_immediately_) {
                if (retry_interval_ns_ <= 0 || now - last_retry_ts_ < retry_interval_ns_) {
                    return 0;
                }
            }
            can_connect_immediately_ = false;
            last_retry_ts_ = now;

            ticket_ = detail::MemoryConnectTicket{};
            ticket_.active = true;
            ticket_.client_alive = true;
            ticket_.client_ep = Endpoint::loopback(local_port_);
            ticket_.client_sink = conn_.asWireSink();
            ticket_.client_peer_slot = conn_.peerSinkSlot();
            ticket_.wire_client_fn = &MemoryTcpClient::wireAcceptedConn;
            ticket_.client_conn_ptr = this;

            if (!detail::MemoryHub::instance().submitConnect(server_port_, &ticket_)) {
                ticket_ = detail::MemoryConnectTicket{};
                conn_.saveError("connect error: connection refused");
                return -1;
            }
            conn_start_ts_ = now;
            return 0;
        }

        bool acc = false;
        bool rej = false;
        {
            detail::MemoryHub::LockGuard guard(detail::MemoryHub::instance().mutex());
            acc = ticket_.accepted;
            rej = ticket_.rejected;
        }
        if (acc) {
            ticket_ = detail::MemoryConnectTicket{};
            return 1;
        }
        if (rej) {
            ticket_ = detail::MemoryConnectTicket{};
            conn_.saveError("connect error: connection refused");
            return -1;
        }
        if (connect_timeout_ns_ > 0 && now - conn_start_ts_ >= connect_timeout_ns_) {
            closePendingConnect();
            conn_.saveError("connect expired");
            return -1;
        }
        return 0;
    }

    Conn conn_;
    bool initialized_ = false;
    bool report_disconnect_ = false;
    bool pending_connect_notify_ = false;
    bool can_connect_immediately_ = true;
    detail::MemoryConnectTicket ticket_{};
    Endpoint server_ep_{};
    uint16_t server_port_ = 0;
    uint16_t local_port_ = 0;
    int64_t last_step_now_ = 0;
    int64_t last_retry_ts_ = 0;
    int64_t conn_start_ts_ = 0;
    int64_t retry_interval_ns_ = 0;
    int64_t connect_timeout_ns_ = 0;
    int64_t send_timeout_ns_ = 0;
    int64_t recv_timeout_ns_ = 0;
};

template <typename UserData = EmptyUserData, size_t RecvBufSize = 4096, size_t MaxConns = 64,
          size_t SendBufSize = 0>
class MemoryTcpServer : private detail::MemoryServerBase {
    static_assert(MaxConns > 0, "MaxConns must be > 0");

   public:
    using Conn = MemoryConnection<UserData, RecvBufSize, SendBufSize>;

    MemoryTcpServer() noexcept {
        for (size_t i = 0; i < MaxConns; ++i) conns_[i] = conns_data_ + i;
    }
    MemoryTcpServer(const MemoryTcpServer&) = delete;
    MemoryTcpServer& operator=(const MemoryTcpServer&) = delete;
    MemoryTcpServer(MemoryTcpServer&&) = delete;
    MemoryTcpServer& operator=(MemoryTcpServer&&) = delete;

    ~MemoryTcpServer() override { close("destruct"); }

    [[nodiscard]] bool listen(const TcpServerOptions& opts) noexcept {
        for (size_t i = 0; i < conns_cnt_; ++i) {
            conns_[i]->close("reinit");
        }
        conns_cnt_ = 0;
        close("reinit");

        auto ep = Endpoint::from(opts.host, opts.port);
        if (!ep) {
            saveError("invalid host");
            return false;
        }

        uint16_t assigned = 0;
        if (!detail::MemoryHub::instance().registerServer(this, opts.port, assigned)) {
            saveError("bind error");
            return false;
        }

        listening_ = true;
        local_port_ = assigned;
        send_timeout_ns_ = detail::to_timeout_ns(opts.send_timeout);
        recv_timeout_ns_ = detail::to_timeout_ns(opts.recv_timeout);
        last_error_[0] = '\0';
        return true;
    }

    void close(const char* reason, bool check_errno = false, int err_override = 0) noexcept {
        (void)check_errno;
        (void)err_override;
        if (listening_) {
            detail::MemoryHub::instance().unregisterServer(this);
            listening_ = false;
            local_port_ = 0;
            saveError(reason);
        }
    }

    [[nodiscard]] std::string_view lastError() const noexcept { return last_error_; }
    [[nodiscard]] bool isClosed() const noexcept { return !listening_; }
    [[nodiscard]] size_t connCount() const noexcept { return conns_cnt_; }
    [[nodiscard]] uint16_t localPort() const noexcept { return local_port_; }

    template <typename Handler>
        requires std::invocable<Handler&, Conn&>
    void foreachConn(Handler handler) {
        for (size_t i = 0; i < conns_cnt_; ++i) {
            handler(*conns_[i]);
        }
    }

    template <typename Handler>
        requires TcpHandler<Handler, Conn>
    void poll(Handler& handler) {
        int64_t now = (send_timeout_ns_ > 0 || recv_timeout_ns_ > 0) ? now_ns() : 0;
        poll(handler, now);
    }

    template <typename Handler>
        requires TcpHandler<Handler, Conn>
    void poll(Handler& handler, int64_t now) {
        while (listening_ && conns_cnt_ < MaxConns) {
            detail::MemoryConnectTicket* t = nullptr;
            Endpoint peer_ep{};
            {
                detail::MemoryHub::LockGuard guard(detail::MemoryHub::instance().mutex());
                t = popTicketLocked();
                if (t != nullptr) {
                    peer_ep = t->client_ep;
                }
            }
            if (t == nullptr) break;

            bool allowed = detail::dispatch_allow_new_connection(handler, peer_ep);
            Conn* accepted_conn = nullptr;
            {
                detail::MemoryHub::LockGuard guard(detail::MemoryHub::instance().mutex());
                if (!t->client_alive || !t->active) {
                    continue;
                }
                if (!allowed || conns_cnt_ >= MaxConns) {
                    t->rejected = true;
                    continue;
                }
                Conn& c = *conns_[conns_cnt_++];
                c.openInternal(now, peer_ep, send_timeout_ns_, recv_timeout_ns_, t->client_sink);
                t->wire_client_fn(t->client_conn_ptr, local_port_, c.asWireSink());
                t->accepted = true;
                accepted_conn = &c;
            }
            if (accepted_conn != nullptr) {
                detail::dispatch_connect(handler, *accepted_conn);
            }
        }

        for (size_t i = 0; i < conns_cnt_;) {
            Conn& c = *conns_[i];
            c.pollConn(now, handler);
            if (c.isConnected()) {
                ++i;
            } else {
                std::swap(conns_[i], conns_[--conns_cnt_]);
                detail::dispatch_disconnect(handler, c);
            }
        }
    }

   private:
    void onHubUnregister() noexcept override {
        detail::MemoryConnectTicket* cur = pending_head_;
        while (cur != nullptr) {
            detail::MemoryConnectTicket* next = cur->next;
            cur->next = nullptr;
            cur->rejected = true;
            cur = next;
        }
        pending_head_ = pending_tail_ = nullptr;
    }

    [[nodiscard]] bool enqueueTicket(detail::MemoryConnectTicket* ticket) noexcept override {
        if (!listening_ || ticket == nullptr) return false;
        ticket->next = nullptr;
        if (pending_tail_ == nullptr) {
            pending_head_ = pending_tail_ = ticket;
        } else {
            pending_tail_->next = ticket;
            pending_tail_ = ticket;
        }
        return true;
    }

    void cancelTicket(detail::MemoryConnectTicket* ticket) noexcept override {
        detail::MemoryConnectTicket* prev = nullptr;
        detail::MemoryConnectTicket* cur = pending_head_;
        while (cur != nullptr) {
            if (cur == ticket) {
                if (prev != nullptr) {
                    prev->next = cur->next;
                } else {
                    pending_head_ = cur->next;
                }
                if (pending_tail_ == cur) {
                    pending_tail_ = prev;
                }
                cur->next = nullptr;
                return;
            }
            prev = cur;
            cur = cur->next;
        }
    }

    [[nodiscard]] detail::MemoryConnectTicket* popTicketLocked() noexcept {
        detail::MemoryConnectTicket* t = pending_head_;
        if (t == nullptr) return nullptr;
        pending_head_ = t->next;
        if (pending_head_ == nullptr) {
            pending_tail_ = nullptr;
        }
        t->next = nullptr;
        return t;
    }

    void saveError(const char* msg) noexcept {
        detail::format_socket_error(last_error_, sizeof(last_error_), msg, false, 0);
    }

    bool listening_ = false;
    uint16_t local_port_ = 0;
    size_t conns_cnt_ = 0;
    int64_t send_timeout_ns_ = 0;
    int64_t recv_timeout_ns_ = 0;
    detail::MemoryConnectTicket* pending_head_ = nullptr;
    detail::MemoryConnectTicket* pending_tail_ = nullptr;
    Conn* conns_[MaxConns]{};
    Conn conns_data_[MaxConns];
    char last_error_[128] = "";
};

// 策略 3：纯内存回放后端（零 Socket、零系统调用、完全确定性回放/单测）
struct MemoryBackend {
    template <typename UserData, size_t RecvBufSize, size_t MaxConns, size_t SendBufSize>
    using ServerType = MemoryTcpServer<UserData, RecvBufSize, MaxConns, SendBufSize>;

    template <typename UserData, size_t RecvBufSize, size_t SendBufSize>
    using ClientType = MemoryTcpClient<UserData, RecvBufSize, SendBufSize>;
};

}  // namespace pollnet
