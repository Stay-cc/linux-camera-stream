#include <atomic>
#include <chrono>
#include <cstdint>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <thread>

#include "spsc_ring_buffer.h"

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

void testConstructorValidation() {
    CHECK(SpscRingBuffer<int>::isPowerOfTwo(2));
    CHECK(SpscRingBuffer<int>::isPowerOfTwo(1024));
    CHECK(!SpscRingBuffer<int>::isPowerOfTwo(0));
    CHECK(!SpscRingBuffer<int>::isPowerOfTwo(1));
    CHECK(!SpscRingBuffer<int>::isPowerOfTwo(3));
    CHECK(!SpscRingBuffer<int>::isPowerOfTwo(1000));

    bool threw = false;
    try {
        SpscRingBuffer<int> bad(0);
    } catch (const std::invalid_argument&) {
        threw = true;
    }
    CHECK(threw);

    threw = false;
    try {
        SpscRingBuffer<int> bad(3);
    } catch (const std::invalid_argument&) {
        threw = true;
    }
    CHECK(threw);

    SpscRingBuffer<int> ok(4);
    CHECK(ok.capacity() == 4);
    CHECK(ok.empty());
    CHECK(!ok.full());
}

void testBasicOrderAndFullEmpty() {
    SpscRingBuffer<int> rb(4);
    CHECK(rb.push(1));
    CHECK(rb.push(2));
    CHECK(rb.push(3));
    CHECK(rb.push(4));
    CHECK(rb.full());
    CHECK(rb.size() == 4);
    CHECK(!rb.push(5)); // 满

    int v = 0;
    CHECK(rb.pop(v) && v == 1);
    CHECK(rb.pop(v) && v == 2);
    CHECK(rb.pop(v) && v == 3);
    CHECK(rb.pop(v) && v == 4);
    CHECK(rb.empty());
    CHECK(!rb.pop(v)); // 空
}

void testWrapAround() {
    SpscRingBuffer<int> rb(4);
    int nextPush = 0;
    int nextPop = 0;

    for (int i = 0; i < 1000; ++i) {
        int v = 0;
        while (!rb.push(nextPush)) {
            CHECK(rb.pop(v));
            CHECK(v == nextPop);
            ++nextPop;
        }
        ++nextPush;
        if ((i % 3) == 0) {
            if (rb.pop(v)) {
                CHECK(v == nextPop);
                ++nextPop;
            }
        }
    }
    int v = 0;
    while (rb.pop(v)) {
        CHECK(v == nextPop);
        ++nextPop;
    }
    CHECK(nextPop == nextPush);
}

void testMoveOnlyType() {
    SpscRingBuffer<std::unique_ptr<int> > rb(2);
    std::unique_ptr<int> in(new int(42));
    CHECK(rb.push(std::move(in)));
    CHECK(!in); // 所有权已移入队列

    std::unique_ptr<int> out;
    CHECK(rb.pop(out));
    CHECK(out && *out == 42);
    CHECK(rb.empty());
}

void testThreadedSpsc() {
    const int total = 200000;
    SpscRingBuffer<int> rb(1024);
    std::atomic<bool> failed(false);
    std::atomic<int> consumed(0);

    std::thread producer([&rb, total, &failed] {
        for (int i = 0; i < total; ++i) {
            while (!rb.push(i)) {
                if (failed.load()) {
                    return;
                }
                std::this_thread::yield();
            }
        }
    });

    std::thread consumer([&rb, total, &failed, &consumed] {
        int expected = 0;
        while (expected < total) {
            int value = 0;
            if (rb.pop(value)) {
                if (value != expected) {
                    failed.store(true);
                }
                ++expected;
                ++consumed;
            } else {
                std::this_thread::yield();
            }
        }
    });

    producer.join();
    consumer.join();

    CHECK(!failed.load());
    CHECK(consumed.load() == total);
    CHECK(rb.empty());
}

} // namespace

int main() {
    testConstructorValidation();
    testBasicOrderAndFullEmpty();
    testWrapAround();
    testMoveOnlyType();
    testThreadedSpsc();

    std::cout << "spsc ring buffer tests: " << (g_checks - g_failures)
              << "/" << g_checks << " checks passed" << std::endl;
    if (g_failures != 0) {
        std::cerr << g_failures << " check(s) failed" << std::endl;
        return 1;
    }
    return 0;
}
