#pragma once

// ==========================================
// 高频交易可选扩展组件 (HFT Utilities)
// ==========================================
// 独立可选头文件，完全零堆分配、无锁、兼容 -fno-exceptions：
//   - ClockSource / SteadyClock / TscClock : 单调与用户态 RDTSC 低开销时钟源
//   - PollGroup / bindChannel / makePollGroup : 单时钟多通道编译期折叠轮询驱动
//   - FeedArbiter : A/B 双路冗余行情去重仲裁与丢包统计
//   - HeartbeatTracker : 零堆分配连接级心跳状态机

#include "pollnet/backend.h"
#include "pollnet/core.h"

#if defined(_MSC_VER) && (defined(_M_X64) || defined(_M_IX86))
#include <intrin.h>
#endif

#include <atomic>
#include <chrono>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <thread>
#include <tuple>
#include <type_traits>
#include <utility>

namespace pollnet {

// ==========================================
// 1. 低开销时钟源 (SteadyClock & TscClock)
// ==========================================

template <typename C>
concept ClockSource = requires(const C& clk) {
    { clk.nowNs() } -> std::same_as<int64_t>;
};

struct SteadyClock {
    [[nodiscard]] int64_t nowNs() const noexcept { return pollnet::now_ns(); }
};

class TscClock {
   public:
    TscClock() noexcept = default;

    [[nodiscard]] static uint64_t readRaw() noexcept {
#if defined(_MSC_VER) && (defined(_M_X64) || defined(_M_IX86))
        return static_cast<uint64_t>(__rdtsc());
#elif (defined(__GNUC__) || defined(__clang__)) && (defined(__x86_64__) || defined(__i386__))
        uint32_t lo = 0;
        uint32_t hi = 0;
        __asm__ __volatile__("rdtsc" : "=a"(lo), "=d"(hi));
        return (static_cast<uint64_t>(hi) << 32) | static_cast<uint64_t>(lo);
#else
        return static_cast<uint64_t>(pollnet::now_ns());
#endif
    }

    // 标定 RDTSC 与 steady_clock 的整数定点数换算系数；标定窗口默认 20ms
    bool calibrate(std::chrono::milliseconds window = std::chrono::milliseconds{20}) noexcept {
        int64_t win_ms = window.count();
        if (win_ms <= 0) win_ms = 1;
        if (win_ms > 5000) win_ms = 5000;

        int64_t t0 = pollnet::now_ns();
        uint64_t c0 = readRaw();
        std::this_thread::sleep_for(std::chrono::milliseconds{win_ms});
        int64_t t1 = pollnet::now_ns();
        uint64_t c1 = readRaw();

        if (t1 <= t0 || c1 <= c0) {
            calibrated_ = false;
            return false;
        }

        uint64_t dt_ns = static_cast<uint64_t>(t1 - t0);
        uint64_t dc = c1 - c0;
        constexpr uint32_t kShift = 24;
        if (dt_ns >= (uint64_t{1} << (64 - kShift))) {
            calibrated_ = false;
            return false;
        }

        uint64_t mult = (dt_ns << kShift) / dc;
        if (mult == 0) {
            calibrated_ = false;
            return false;
        }

        base_tsc_ = c1;
        base_ns_ = t1;
        mult_ = mult;
        shift_ = kShift;
        calibrated_ = true;
        return true;
    }

    [[nodiscard]] bool isCalibrated() const noexcept { return calibrated_; }

    // 标定成功后热路径纯用户态读取 TSC 并定点缩放为纳秒（零系统调用、无浮点）
    [[nodiscard]] int64_t nowNs() const noexcept {
        if (!calibrated_) {
            return pollnet::now_ns();
        }
        uint64_t raw = readRaw();
        if (raw >= base_tsc_) {
            return base_ns_ + static_cast<int64_t>(mulShr(raw - base_tsc_, mult_, shift_));
        }
        return base_ns_ - static_cast<int64_t>(mulShr(base_tsc_ - raw, mult_, shift_));
    }

   private:
    [[nodiscard]] static constexpr uint64_t mulShr(uint64_t a, uint64_t b,
                                                   uint32_t shift) noexcept {
        uint64_t a_lo = a & 0xFFFFFFFFULL;
        uint64_t a_hi = a >> 32;
        uint64_t b_lo = b & 0xFFFFFFFFULL;
        uint64_t b_hi = b >> 32;

        uint64_t p0 = a_lo * b_lo;
        uint64_t p1 = a_lo * b_hi;
        uint64_t p2 = a_hi * b_lo;
        uint64_t p3 = a_hi * b_hi;

        uint64_t mid = (p0 >> 32) + (p1 & 0xFFFFFFFFULL) + (p2 & 0xFFFFFFFFULL);
        uint64_t lo = (p0 & 0xFFFFFFFFULL) | (mid << 32);
        uint64_t hi = p3 + (p1 >> 32) + (p2 >> 32) + (mid >> 32);

        if (shift == 0) return lo;
        return (lo >> shift) | (hi << (64 - shift));
    }

    uint64_t base_tsc_ = 0;
    int64_t base_ns_ = 0;
    uint64_t mult_ = 1;
    uint32_t shift_ = 0;
    bool calibrated_ = false;
};

// ==========================================
// 2. 多通道单时钟驱动 (PollGroup)
// ==========================================

namespace detail {

template <typename Dev, typename Handler>
inline void step_channel(Dev& dev, Handler& handler, int64_t now) {
    if constexpr (requires { dev.poll(handler, 0, now); }) {
        dev.poll(handler, 0, now);
    } else if constexpr (requires { dev.poll(handler, now); }) {
        dev.poll(handler, now);
    } else if constexpr (requires { dev.poll(handler); }) {
        (void)now;
        dev.poll(handler);
    } else if constexpr (requires { dev.recvWithTimestamp(handler); }) {
        (void)now;
        (void)dev.recvWithTimestamp(handler);
    } else if constexpr (requires { dev.template recvFromBatch<16>(handler); }) {
        (void)now;
        (void)dev.template recvFromBatch<16>(handler);
    } else if constexpr (requires { dev.template recvBatch<16>(handler); }) {
        (void)now;
        (void)dev.template recvBatch<16>(handler);
    } else if constexpr (requires { dev.recvFrom(handler); }) {
        (void)now;
        (void)dev.recvFrom(handler);
    } else if constexpr (requires { dev.recv(handler); }) {
        (void)now;
        (void)dev.recv(handler);
    }
}

template <typename Ch>
inline void invoke_poll_entry(Ch& ch, int64_t now) {
    if constexpr (requires { ch(now); }) {
        ch(now);
    } else {
        (void)now;
        ch();
    }
}

}  // namespace detail

template <typename Dev, typename Handler>
struct ChannelBinding {
    Dev* dev = nullptr;
    Handler* handler = nullptr;

    void operator()(int64_t now) const { detail::step_channel(*dev, *handler, now); }
};

template <typename Dev, typename Handler>
[[nodiscard]] inline ChannelBinding<Dev, Handler> bindChannel(Dev& dev, Handler& handler) noexcept {
    return ChannelBinding<Dev, Handler>{&dev, &handler};
}

template <typename Ch>
concept PollChannel = std::invocable<Ch&, int64_t> || std::invocable<Ch&>;

template <ClockSource Clock, PollChannel... Channels>
class PollGroup {
   public:
    explicit PollGroup(Clock clock, Channels... channels)
        : clock_(std::move(clock)), channels_(std::move(channels)...) {}

    // 每轮仅采集一次时钟，并依次编译期展开步进全部通道（零堆分配、零虚函数）
    int64_t pollOnce() {
        int64_t now = clock_.nowNs();
        pollOnce(now);
        return now;
    }

    void pollOnce(int64_t now) {
        std::apply([&](auto&... ch) { (detail::invoke_poll_entry(ch, now), ...); }, channels_);
    }

    void run(const std::atomic<bool>& running, int pin_cpu = -1) {
        if (pin_cpu >= 0) {
            (void)pollnet::pinThread(pin_cpu);
        }
        while (running.load(std::memory_order_relaxed)) {
            (void)pollOnce();
        }
    }

    [[nodiscard]] Clock& clock() noexcept { return clock_; }
    [[nodiscard]] const Clock& clock() const noexcept { return clock_; }

   private:
    Clock clock_;
    std::tuple<Channels...> channels_;
};

template <ClockSource Clock, PollChannel... Channels>
[[nodiscard]] inline PollGroup<std::remove_cvref_t<Clock>, std::remove_cvref_t<Channels>...>
makePollGroup(Clock&& clock, Channels&&... channels) {
    return PollGroup<std::remove_cvref_t<Clock>, std::remove_cvref_t<Channels>...>{
        std::forward<Clock>(clock), std::forward<Channels>(channels)...};
}

// ==========================================
// 3. A/B 双路组播行情去重仲裁 (FeedArbiter)
// ==========================================

enum class FeedDecision : uint8_t { Accept, Duplicate, Gap };

template <std::unsigned_integral SeqT = uint64_t>
class FeedArbiter {
   public:
    struct Stats {
        SeqT expected_seq = 1;
        uint64_t feed_a_wins = 0;
        uint64_t feed_b_wins = 0;
        uint64_t duplicates = 0;
        uint64_t gaps = 0;
        bool initialized = false;
    };

    constexpr FeedArbiter() noexcept = default;
    explicit constexpr FeedArbiter(SeqT first_expected) noexcept {
        stats_.expected_seq = first_expected;
        stats_.initialized = true;
    }

    [[nodiscard]] static constexpr FeedArbiter autoSync() noexcept {
        FeedArbiter arb;
        arb.stats_.initialized = false;
        return arb;
    }

    void reset(SeqT next_expected = 1) noexcept {
        stats_ = Stats{};
        stats_.expected_seq = next_expected;
        stats_.initialized = true;
    }

    void resetAutoSync() noexcept { stats_ = Stats{}; }

    // feed_idx: 0 代表 A 路，非 0 代表 B 路
    [[nodiscard]] FeedDecision onPacket(uint8_t feed_idx, SeqT seq) noexcept {
        if (!stats_.initialized) {
            stats_.initialized = true;
            stats_.expected_seq = static_cast<SeqT>(seq + 1);
            recordWin(feed_idx);
            return FeedDecision::Accept;
        }
        if (seq == stats_.expected_seq) {
            stats_.expected_seq = static_cast<SeqT>(seq + 1);
            recordWin(feed_idx);
            return FeedDecision::Accept;
        }
        if (seq < stats_.expected_seq) {
            ++stats_.duplicates;
            return FeedDecision::Duplicate;
        }
        ++stats_.gaps;
        stats_.expected_seq = static_cast<SeqT>(seq + 1);
        recordWin(feed_idx);
        return FeedDecision::Gap;
    }

    [[nodiscard]] const Stats& stats() const noexcept { return stats_; }
    [[nodiscard]] SeqT expectedSeq() const noexcept { return stats_.expected_seq; }

   private:
    void recordWin(uint8_t feed_idx) noexcept {
        if (feed_idx == 0) {
            ++stats_.feed_a_wins;
        } else {
            ++stats_.feed_b_wins;
        }
    }

    Stats stats_{};
};

// ==========================================
// 4. 零堆分配连接心跳状态机 (HeartbeatTracker)
// ==========================================

enum class HeartbeatAction : uint8_t { None, SendHeartbeat, Disconnect };

class HeartbeatTracker {
   public:
    constexpr HeartbeatTracker() noexcept = default;
    constexpr HeartbeatTracker(std::chrono::milliseconds send_interval,
                               std::chrono::milliseconds recv_timeout,
                               uint32_t max_missed = 3) noexcept
        : send_interval_ns_(detail::to_timeout_ns(send_interval)),
          recv_timeout_ns_(detail::to_timeout_ns(recv_timeout)),
          max_missed_(max_missed) {}

    void reset(int64_t now) noexcept {
        last_send_ns_ = now;
        last_recv_ns_ = now;
        missed_cnt_ = 0;
    }

    void onSent(int64_t now) noexcept { last_send_ns_ = now; }

    void onRecv(int64_t now) noexcept {
        last_recv_ns_ = now;
        missed_cnt_ = 0;
    }

    [[nodiscard]] HeartbeatAction step(int64_t now) noexcept {
        if (recv_timeout_ns_ > 0 && now - last_recv_ns_ >= recv_timeout_ns_) {
            ++missed_cnt_;
            if (missed_cnt_ >= max_missed_) {
                return HeartbeatAction::Disconnect;
            }
            last_recv_ns_ = now;
            if (send_interval_ns_ > 0) {
                last_send_ns_ = now;
            }
            return HeartbeatAction::SendHeartbeat;
        }
        if (send_interval_ns_ > 0 && now - last_send_ns_ >= send_interval_ns_) {
            last_send_ns_ = now;
            return HeartbeatAction::SendHeartbeat;
        }
        return HeartbeatAction::None;
    }

    [[nodiscard]] uint32_t missedCount() const noexcept { return missed_cnt_; }

   private:
    int64_t send_interval_ns_ = 0;
    int64_t recv_timeout_ns_ = 0;
    int64_t last_send_ns_ = 0;
    int64_t last_recv_ns_ = 0;
    uint32_t max_missed_ = 3;
    uint32_t missed_cnt_ = 0;
};

}  // namespace pollnet
