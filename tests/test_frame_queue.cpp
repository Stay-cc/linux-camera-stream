#include <atomic>
#include <cstdint>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

#include "frame_queue.h"

namespace {

int g_checks = 0;
int g_failures = 0;

#define CHECK(cond)                                                          \
    do {                                                                     \
        ++g_checks;                                                          \
        if (!(cond)) {                                                       \
            std::cerr << __FILE__ << ":" << __LINE__                         \
                      << ": CHECK failed: " #cond << std::endl;             \
            ++g_failures;                                                    \
        }                                                                    \
    } while (0)

FrameBuffer makeFrame(uint8_t value) {
    FrameBuffer frame(16, value);
    return frame;
}

void testFactoryAndCapacity() {
    std::unique_ptr<IFrameQueue> locked = createFrameQueue(QueueMode::Locked, 5);
    CHECK(locked->capacity() == 5);
    CHECK(std::string(locked->name()) == "locked");

    std::unique_ptr<IFrameQueue> spsc = createFrameQueue(QueueMode::Spsc, 5);
    CHECK(spsc->capacity() == 8); // 向上取整为 2 的幂
    CHECK(std::string(spsc->name()) == "spsc");

    std::unique_ptr<IFrameQueue> tiny = createFrameQueue(QueueMode::Spsc, 1);
    CHECK(tiny->capacity() == 2);

    QueueMode mode = QueueMode::Spsc;
    CHECK(parseQueueMode("locked", mode) && mode == QueueMode::Locked);
    CHECK(parseQueueMode("spsc", mode) && mode == QueueMode::Spsc);
    CHECK(!parseQueueMode("fifo", mode));
}

void testSpscFullAndDrain() {
    SpscFrameQueue q(4);
    CHECK(q.push(makeFrame(1)) == PushResult::Ok);
    CHECK(q.push(makeFrame(2)) == PushResult::Ok);
    CHECK(q.push(makeFrame(3)) == PushResult::Ok);
    CHECK(q.push(makeFrame(4)) == PushResult::Ok);
    CHECK(q.size() == 4);

    // 满时非阻塞返回 Full，帧不会被破坏或覆盖
    FrameBuffer extra = makeFrame(5);
    CHECK(q.push(std::move(extra)) == PushResult::Full);
    CHECK(q.size() == 4);

    q.close();
    FrameBuffer out;
    CHECK(q.pop(out) && out.size() == 16 && out[0] == 1);
    CHECK(q.pop(out) && out[0] == 2);
    CHECK(q.push(makeFrame(6)) == PushResult::Closed);
    CHECK(q.pop(out) && out[0] == 3);
    CHECK(q.pop(out) && out[0] == 4);
    CHECK(!q.pop(out)); // 关闭且已排空
}

void testLockedCloseUnblocksPop() {
    LockedFrameQueue q(2);
    std::atomic<bool> started(false);
    std::atomic<bool> result(true);

    std::thread consumer([&q, &started, &result] {
        started.store(true);
        FrameBuffer out;
        result.store(q.pop(out));
    });

    while (!started.load()) {
        std::this_thread::yield();
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    q.close();
    consumer.join();
    CHECK(!result.load());
}

void testLockedPushPop() {
    LockedFrameQueue q(2);
    CHECK(q.push(makeFrame(7)) == PushResult::Ok);
    CHECK(q.push(makeFrame(8)) == PushResult::Ok);
    FrameBuffer out;
    CHECK(q.pop(out) && out[0] == 7);
    CHECK(q.pop(out) && out[0] == 8);
    q.close();
    CHECK(q.push(makeFrame(9)) == PushResult::Closed);
    CHECK(!q.pop(out));
}

void testSpscThreadedThroughAdapter() {
    const uint64_t total = 100000;
    SpscFrameQueue q(1024);
    std::atomic<bool> failed(false);

    std::thread producer([&q, total, &failed] {
        for (uint64_t i = 0; i < total; ++i) {
            FrameBuffer frame(8);
            for (int j = 0; j < 8; ++j) {
                frame[j] = static_cast<uint8_t>(i + static_cast<uint64_t>(j));
            }
            while (q.push(std::move(frame)) == PushResult::Full) {
                if (failed.load()) {
                    return;
                }
                std::this_thread::yield();
            }
        }
        q.close();
    });

    uint64_t expected = 0;
    FrameBuffer out;
    while (q.pop(out)) {
        if (out.size() != 8) {
            failed.store(true);
            continue;
        }
        for (int j = 0; j < 8; ++j) {
            if (out[j] != static_cast<uint8_t>(expected + static_cast<uint64_t>(j))) {
                failed.store(true);
            }
        }
        ++expected;
    }

    producer.join();
    CHECK(!failed.load());
    CHECK(expected == total);
}

} // namespace

int main() {
    testFactoryAndCapacity();
    testSpscFullAndDrain();
    testLockedCloseUnblocksPop();
    testLockedPushPop();
    testSpscThreadedThroughAdapter();

    std::cout << "frame queue tests: " << (g_checks - g_failures)
              << "/" << g_checks << " checks passed" << std::endl;
    if (g_failures != 0) {
        std::cerr << g_failures << " check(s) failed" << std::endl;
        return 1;
    }
    return 0;
}
