// 队列基准：加锁 RingBuffer vs 无锁 SPSC
//
// 1) 吞吐：单生产者/单消费者各 1 线程，传递 N 个 uint64_t，统计 Mops/s 与 ns/item；
// 2) 时延：记录每个 token 从 push 到 pop 的耗时，统计 avg / p50 / p99 / max；
// 3) 流水线过载模拟：使用 frame_queue.h 中的 IFrameQueue 适配器，
//    生产者固定 25fps 生成 614400B 帧，消费者每帧耗时 5ms（正常）或 50ms（过载，
//    超过 40ms 帧周期），对比两种队列的采集帧率、输出帧率、队列丢帧与背压行为。
//
// 构建：make bench_queue   （CMake 目标）
// 运行：./bench_queue [--no-sim] [--items N]
// 说明：为测量数据结构本身，SPSC 在空/满时采用 spin+yield 忙等；
//       流水线里则用 SpscFrameQueue 的退避睡眠策略避免空闲 CPU 空转。

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <iomanip>
#include <iostream>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "frame_queue.h"
#include "ring_buffer.h"
#include "spsc_ring_buffer.h"

using Clock = std::chrono::steady_clock;

namespace {

inline void cpuRelax() {
#if defined(__x86_64__) || defined(_M_X64) || defined(__i386__) || defined(_M_IX86)
    __builtin_ia32_pause();
#elif defined(__aarch64__)
    asm volatile("yield" ::: "memory");
#endif
}

inline uint64_t nowNs() {
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            Clock::now().time_since_epoch()).count());
}

double medianOf(std::vector<double> values) {
    if (values.empty()) return 0.0;
    std::sort(values.begin(), values.end());
    const size_t n = values.size();
    if (n % 2 == 1) return values[n / 2];
    return 0.5 * (values[n / 2 - 1] + values[n / 2]);
}

// 加锁版 token 队列：push/pop 内部阻塞等待（条件变量）
class LockedTokenQueue {
public:
    explicit LockedTokenQueue(size_t capacity) : m_q(capacity) {}
    bool tryPush(uint64_t v) { return m_q.push(v); }
    bool tryPop(uint64_t& v) { return m_q.pop(v); }
private:
    RingBuffer<uint64_t> m_q;
};

// 无锁版 token 队列：空/满时 spin + yield 重试
class SpscTokenQueue {
public:
    explicit SpscTokenQueue(size_t capacity) : m_q(capacity) {}
    bool tryPush(uint64_t v) {
        int spins = 0;
        while (!m_q.push(v)) {
            if (++spins < 64) {
                cpuRelax();
            } else {
                std::this_thread::yield();
                spins = 0;
            }
        }
        return true;
    }
    bool tryPop(uint64_t& v) {
        int spins = 0;
        while (!m_q.pop(v)) {
            if (++spins < 64) {
                cpuRelax();
            } else {
                std::this_thread::yield();
                spins = 0;
            }
        }
        return true;
    }
private:
    SpscRingBuffer<uint64_t> m_q;
};

struct ThroughputRound {
    double wallSec;
    double mops;
    double nsPerItem;
    bool error;
};

template <typename Queue>
ThroughputRound benchThroughputOnce(size_t capacity, uint64_t total) {
    Queue q(capacity);
    std::atomic<int> ready(0);
    std::atomic<bool> start(false);
    std::atomic<bool> error(false);

    std::thread producer([&] {
        ready.fetch_add(1, std::memory_order_acq_rel);
        while (!start.load(std::memory_order_acquire)) {
            cpuRelax();
        }
        for (uint64_t i = 0; i < total; ++i) {
            q.tryPush(i);
        }
    });
    std::thread consumer([&] {
        ready.fetch_add(1, std::memory_order_acq_rel);
        while (!start.load(std::memory_order_acquire)) {
            cpuRelax();
        }
        for (uint64_t i = 0; i < total; ++i) {
            uint64_t v = 0;
            q.tryPop(v);
            if (v != i) {
                error.store(true);
            }
        }
    });

    while (ready.load(std::memory_order_acquire) < 2) {
        cpuRelax();
    }
    const auto t0 = Clock::now();
    start.store(true, std::memory_order_release);
    producer.join();
    consumer.join();
    const auto t1 = Clock::now();

    ThroughputRound r;
    r.wallSec = std::chrono::duration<double>(t1 - t0).count();
    r.mops = (static_cast<double>(total) / 1e6) / r.wallSec;
    r.nsPerItem = (r.wallSec * 1e9) / static_cast<double>(total);
    r.error = error.load();
    return r;
}

struct LatencyRound {
    double avgUs;
    double p50Us;
    double p99Us;
    double maxUs;
    bool error;
};

template <typename Queue>
LatencyRound benchLatencyOnce(size_t capacity, uint64_t count) {
    Queue q(capacity);
    std::vector<uint64_t> pushNs(static_cast<size_t>(count), 0);
    std::vector<uint64_t> latencies(static_cast<size_t>(count), 0);
    std::atomic<int> ready(0);
    std::atomic<bool> start(false);
    std::atomic<bool> error(false);

    std::thread producer([&] {
        ready.fetch_add(1, std::memory_order_acq_rel);
        while (!start.load(std::memory_order_acquire)) {
            cpuRelax();
        }
        for (uint64_t i = 0; i < count; ++i) {
            pushNs[static_cast<size_t>(i)] = nowNs();
            q.tryPush(i);
        }
    });
    std::thread consumer([&] {
        ready.fetch_add(1, std::memory_order_acq_rel);
        while (!start.load(std::memory_order_acquire)) {
            cpuRelax();
        }
        for (uint64_t i = 0; i < count; ++i) {
            uint64_t v = 0;
            q.tryPop(v);
            const uint64_t t = nowNs();
            if (v >= count) {
                error.store(true);
                continue;
            }
            const uint64_t pushed = pushNs[static_cast<size_t>(v)];
            latencies[static_cast<size_t>(v)] = (t >= pushed) ? (t - pushed) : 0;
        }
    });

    while (ready.load(std::memory_order_acquire) < 2) {
        cpuRelax();
    }
    start.store(true, std::memory_order_release);
    producer.join();
    consumer.join();

    LatencyRound r;
    std::sort(latencies.begin(), latencies.end());
    double sum = 0.0;
    for (size_t i = 0; i < latencies.size(); ++i) {
        sum += static_cast<double>(latencies[i]);
    }
    r.avgUs = latencies.empty() ? 0.0 : (sum / static_cast<double>(latencies.size())) / 1000.0;
    r.p50Us = latencies.empty() ? 0.0 : latencies[latencies.size() / 2] / 1000.0;
    r.p99Us = latencies.empty() ? 0.0 : latencies[(latencies.size() * 99) / 100] / 1000.0;
    r.maxUs = latencies.empty() ? 0.0 : latencies.back() / 1000.0;
    r.error = error.load();
    return r;
}

} // namespace

namespace {

struct SimResult {
    uint64_t captured;
    uint64_t consumed;
    uint64_t dropped;
    double captureFps;
    double outputFps;
};

SimResult runPipelineSim(QueueMode mode, size_t capacity, int periodMs,
                         int serviceMs, double durationSec, size_t frameBytes) {
    std::unique_ptr<IFrameQueue> q = createFrameQueue(mode, capacity);
    std::atomic<uint64_t> captured(0);
    std::atomic<uint64_t> consumed(0);
    std::atomic<uint64_t> dropped(0);

    const auto start = Clock::now();
    const auto endTime =
        start + std::chrono::duration_cast<Clock::duration>(
                    std::chrono::duration<double>(durationSec));
    auto produceEnd = start;
    auto firstPop = start;
    auto lastPopDone = start;
    std::atomic<bool> hasPopped(false);

    std::thread producer([&] {
        auto next = start;
        for (;;) {
            auto now = Clock::now();
            if (now >= endTime) {
                break;
            }
            if (next > now) {
                std::this_thread::sleep_until(next);
            }

            FrameBuffer frame(frameBytes, 0);
            captured.fetch_add(1);
            const PushResult result = q->push(std::move(frame));
            if (result == PushResult::Closed) {
                break;
            }
            if (result == PushResult::Full) {
                dropped.fetch_add(1);
            }

            next += std::chrono::milliseconds(periodMs);
            const auto after = Clock::now();
            if (next < after) {
                next = after; // 已落后时不再补发，模拟真实采集节拍
            }
        }
        produceEnd = Clock::now();
        q->close();
    });

    std::thread consumer([&] {
        FrameBuffer out;
        while (q->pop(out)) {
            if (serviceMs > 0) {
                // 用 CPU 忙等模拟编码计算，避免不同系统 sleep 精度（如 Windows
                // 15.6ms 定时器粒度）扭曲过载模拟结果。
                const auto until =
                    Clock::now() + std::chrono::milliseconds(serviceMs);
                while (Clock::now() < until) {
                    cpuRelax();
                }
            }
            const auto done = Clock::now();
            if (!hasPopped.exchange(true)) {
                firstPop = done;
            }
            lastPopDone = done;
            consumed.fetch_add(1);
        }
    });

    producer.join();
    consumer.join();
    const auto finish = Clock::now();

    SimResult r;
    r.captured = captured.load();
    r.consumed = consumed.load();
    r.dropped = dropped.load();
    const double produceSeconds =
        std::chrono::duration<double>(produceEnd - start).count();
    r.captureFps = produceSeconds > 0.0
                       ? static_cast<double>(r.captured) / produceSeconds
                       : 0.0;
    // 输出帧率按“第一帧消费开始 -> 最后一帧处理完成”的实际忙碌时间计算，
    // 避免把收尾排空时间算进去拉低负载率。
    const auto busyStart = hasPopped.load() ? firstPop : start;
    const auto busyEnd = (finish > lastPopDone) ? lastPopDone : finish;
    const double consumeSeconds =
        std::chrono::duration<double>(busyEnd - busyStart).count();
    r.outputFps = consumeSeconds > 0.0
                      ? static_cast<double>(r.consumed) / consumeSeconds
                      : 0.0;
    return r;
}

} // namespace

int main(int argc, char** argv) {
    bool runSim = true;
    uint64_t items = 2000000;
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--no-sim") {
            runSim = false;
        } else if (arg == "--items" && i + 1 < argc) {
            items = std::strtoull(argv[++i], nullptr, 10);
        }
    }
    if (items < 1000) {
        items = 1000;
    }
    const uint64_t latencyCount = 200000;
    const size_t throughputCapacity = 1024;
    const size_t latencyCapacity = 64;
    const int rounds = 3;

    std::cout << std::fixed << std::setprecision(2);

    // ---------------- 1) 吞吐 ----------------
    std::cout << "=== 1) 队列吞吐（token=uint64_t, capacity=" << throughputCapacity
              << ", items=" << items << ", rounds=" << rounds << "）==="
              << std::endl;

    // 预热，避免首次线程创建/缓存冷启动影响
    benchThroughputOnce<LockedTokenQueue>(throughputCapacity, 100000);
    benchThroughputOnce<SpscTokenQueue>(throughputCapacity, 100000);

    std::vector<double> lockedMops, spscMops, lockedNs, spscNs;
    bool benchError = false;
    for (int r = 0; r < rounds; ++r) {
        ThroughputRound lr = benchThroughputOnce<LockedTokenQueue>(throughputCapacity, items);
        ThroughputRound sr = benchThroughputOnce<SpscTokenQueue>(throughputCapacity, items);
        lockedMops.push_back(lr.mops);
        lockedNs.push_back(lr.nsPerItem);
        spscMops.push_back(sr.mops);
        spscNs.push_back(sr.nsPerItem);
        benchError = benchError || lr.error || sr.error;
    }
    const double lockedMopsMed = medianOf(lockedMops);
    const double spscMopsMed = medianOf(spscMops);
    const double lockedNsMed = medianOf(lockedNs);
    const double spscNsMed = medianOf(spscNs);

    std::cout << "  locked : " << std::setw(9) << lockedMopsMed
              << " Mops/s   " << std::setw(9) << lockedNsMed << " ns/item"
              << std::endl;
    std::cout << "  spsc   : " << std::setw(9) << spscMopsMed
              << " Mops/s   " << std::setw(9) << spscNsMed << " ns/item"
              << std::endl;
    std::cout << "  加速比 : " << std::setw(9)
              << (lockedMopsMed > 0.0 ? spscMopsMed / lockedMopsMed : 0.0)
              << "x" << std::endl;

    // ---------------- 2) 时延 ----------------
    std::cout << "\n=== 2) 单条消息延迟（push -> pop, capacity=" << latencyCapacity
              << ", n=" << latencyCount << ", rounds=" << rounds << "）==="
              << std::endl;
    std::cout << "  队列       avg(us)    p50(us)    p99(us)    max(us)" << std::endl;

    benchLatencyOnce<LockedTokenQueue>(latencyCapacity, 20000);
    benchLatencyOnce<SpscTokenQueue>(latencyCapacity, 20000);

    std::vector<double> lockedAvg, lockedP50, lockedP99, lockedMax;
    std::vector<double> spscAvg, spscP50, spscP99, spscMax;
    for (int r = 0; r < rounds; ++r) {
        LatencyRound lr = benchLatencyOnce<LockedTokenQueue>(latencyCapacity, latencyCount);
        LatencyRound sr = benchLatencyOnce<SpscTokenQueue>(latencyCapacity, latencyCount);
        lockedAvg.push_back(lr.avgUs);
        lockedP50.push_back(lr.p50Us);
        lockedP99.push_back(lr.p99Us);
        lockedMax.push_back(lr.maxUs);
        spscAvg.push_back(sr.avgUs);
        spscP50.push_back(sr.p50Us);
        spscP99.push_back(sr.p99Us);
        spscMax.push_back(sr.maxUs);
        benchError = benchError || lr.error || sr.error;
    }
    std::cout << "  locked   " << std::setw(10) << medianOf(lockedAvg)
              << std::setw(11) << medianOf(lockedP50)
              << std::setw(11) << medianOf(lockedP99)
              << std::setw(11) << medianOf(lockedMax) << std::endl;
    std::cout << "  spsc     " << std::setw(10) << medianOf(spscAvg)
              << std::setw(11) << medianOf(spscP50)
              << std::setw(11) << medianOf(spscP99)
              << std::setw(11) << medianOf(spscMax) << std::endl;

    // ---------------- 3) 流水线过载模拟 ----------------
    if (runSim) {
        const double simSeconds = 3.0;
        const int periodMs = 40;      // 25fps 采集节拍
        const size_t frameBytes = 640 * 480 * 2; // YUYV 640x480
        const size_t cap = 8;

        std::cout << "\n=== 3) 流水线过载模拟（IFrameQueue，25fps/40ms 节拍，"
                  << frameBytes << "B/帧，容量 " << cap << "，"
                  << simSeconds << "s/轮）===" << std::endl;
        std::cout << "  场景             队列     采集帧  采集fps  消费帧  输出fps  队列丢帧  背压" << std::endl;

        struct Scenario {
            const char* name;
            int serviceMs;
        };
        const Scenario scenarios[] = {
            {"正常(5ms/帧)  ", 5},
            {"过载(50ms/帧) ", 50}
        };

        for (size_t s = 0; s < sizeof(scenarios) / sizeof(scenarios[0]); ++s) {
            for (int m = 0; m < 2; ++m) {
                const QueueMode mode = (m == 0) ? QueueMode::Locked : QueueMode::Spsc;
                SimResult r = runPipelineSim(mode, cap, periodMs,
                                             scenarios[s].serviceMs,
                                             simSeconds, frameBytes);
                std::cout << "  " << scenarios[s].name << "  "
                          << std::left << std::setw(7) << queueModeName(mode) << std::right
                          << std::setw(7) << r.captured
                          << std::setw(9) << r.captureFps
                          << std::setw(8) << r.consumed
                          << std::setw(9) << r.outputFps
                          << std::setw(10) << r.dropped
                          << "  "
                          << (mode == QueueMode::Locked ? "满则阻塞采集" : "不阻塞采集(丢新帧)")
                          << std::endl;
            }
        }
    }

    if (benchError) {
        std::cerr << "\nWARNING: data validation failed (order mismatch)" << std::endl;
        return 1;
    }
    return 0;
}
