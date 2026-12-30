#ifndef FRAME_QUEUE_H
#define FRAME_QUEUE_H

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <new>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "ring_buffer.h"
#include "spsc_ring_buffer.h"

// 流水线帧队列的统一抽象：同一套 CapturePipeline 可以切换两种队列实现。
//
//   locked : RingBuffer（mutex + 条件变量）。满时生产者阻塞等待（不丢帧）。
//   spsc   : SpscRingBuffer（atomic head/tail，无锁）。非阻塞；满时丢弃新帧，
//            由上层计数，采集线程不会因编码慢而被阻塞。
//
// 注意：SPSC 数据结构本身无锁，但 pop 在队列为空时需要等待：这里采用
// “短暂 yield + 指数退避短睡眠”的等待策略，既保证低延迟，也避免 25fps
// 场景下空转 CPU。需要严格阻塞/零丢帧语义时选 locked。

typedef std::vector<uint8_t> FrameBuffer;

enum class QueueMode {
    Locked,
    Spsc
};

inline const char* queueModeName(QueueMode mode) {
    return mode == QueueMode::Locked ? "locked" : "spsc";
}

inline bool parseQueueMode(const std::string& text, QueueMode& mode) {
    if (text == "locked" || text == "mutex" || text == "ring") {
        mode = QueueMode::Locked;
        return true;
    }
    if (text == "spsc" || text == "lockfree" || text == "lock-free") {
        mode = QueueMode::Spsc;
        return true;
    }
    return false;
}

inline size_t roundUpPowerOfTwo(size_t value) {
    if (value <= 2) {
        return 2;
    }
    size_t p = 2;
    while (p < value) {
        if (p > (static_cast<size_t>(-1) >> 1)) {
            return p; // 再翻倍会溢出，保持当前值
        }
        p <<= 1;
    }
    return p;
}

enum class PushResult {
    Ok,      // 入队成功
    Full,    // 队列已满，本次帧被丢弃（仅 SPSC 会出现）
    Closed   // 队列已关闭（停止流程中）
};

class IFrameQueue {
public:
    virtual ~IFrameQueue() {}
    virtual PushResult push(FrameBuffer&& frame) = 0;
    virtual bool pop(FrameBuffer& out) = 0;
    virtual void close() = 0;
    virtual size_t capacity() const = 0;
    virtual size_t size() const = 0;
    virtual const char* name() const = 0;
};

// 加锁版：满则阻塞，不丢帧；close() 唤醒所有等待者。
class LockedFrameQueue : public IFrameQueue {
public:
    explicit LockedFrameQueue(size_t capacity) : m_ring(capacity) {}

    PushResult push(FrameBuffer&& frame) {
        return m_ring.push(std::move(frame)) ? PushResult::Ok : PushResult::Closed;
    }

    bool pop(FrameBuffer& out) {
        return m_ring.pop(out);
    }

    void close() {
        m_ring.close();
    }

    size_t capacity() const {
        return m_ring.capacity();
    }

    size_t size() const {
        return m_ring.size();
    }

    const char* name() const {
        return "locked";
    }

private:
    RingBuffer<FrameBuffer> m_ring;
};

// 无锁版：容量自动向上取整为 2 的幂；满时立即返回 Full，由调用方决定丢弃或重试。
class SpscFrameQueue : public IFrameQueue {
public:
    // SpscRingBuffer 的 head/tail 有 alignas(64)，C++11 的全局 operator new
    // 不保证 64 字节对齐；这里手工对齐分配，避免伪共享隔离失效或未对齐访问。
    static void* operator new(std::size_t size) {
        const std::size_t alignment = 64;
        void* raw = std::malloc(size + alignment + sizeof(void*));
        if (raw == nullptr) {
            throw std::bad_alloc();
        }
        const std::uintptr_t base =
            reinterpret_cast<std::uintptr_t>(raw) + sizeof(void*);
        const std::uintptr_t aligned =
            (base + alignment - 1) & ~(static_cast<std::uintptr_t>(alignment) - 1);
        reinterpret_cast<void**>(aligned)[-1] = raw;
        return reinterpret_cast<void*>(aligned);
    }

    static void operator delete(void* ptr) noexcept {
        if (ptr == nullptr) {
            return;
        }
        void* raw = reinterpret_cast<void**>(ptr)[-1];
        std::free(raw);
    }

    explicit SpscFrameQueue(size_t capacity)
        : m_ring(roundUpPowerOfTwo(capacity)), m_closed(false) {}

    PushResult push(FrameBuffer&& frame) {
        if (m_closed.load(std::memory_order_acquire)) {
            return PushResult::Closed;
        }
        if (m_ring.push(std::move(frame))) {
            return PushResult::Ok;
        }
        if (m_closed.load(std::memory_order_acquire)) {
            return PushResult::Closed;
        }
        return PushResult::Full;
    }

    bool pop(FrameBuffer& out) {
        int idle = 0;
        for (;;) {
            if (m_ring.pop(out)) {
                return true;
            }
            if (m_closed.load(std::memory_order_acquire)) {
                // 关闭后仍把剩余帧取完，再返回 false
                return m_ring.pop(out);
            }

            if (idle < 32) {
                std::this_thread::yield();
                ++idle;
            } else {
                int shift = idle - 32;
                if (shift > 4) {
                    shift = 4;
                }
                // 25us -> 50 -> 100 -> 200 -> 400us，降低空闲 CPU 占用
                std::this_thread::sleep_for(
                    std::chrono::microseconds(25 << shift));
                if (idle < 1000) {
                    ++idle;
                }
            }
        }
    }

    void close() {
        m_closed.store(true, std::memory_order_release);
    }

    size_t capacity() const {
        return m_ring.capacity();
    }

    size_t size() const {
        return m_ring.size();
    }

    const char* name() const {
        return "spsc";
    }

private:
    SpscRingBuffer<FrameBuffer> m_ring;
    std::atomic<bool> m_closed;
};

inline std::unique_ptr<IFrameQueue> createFrameQueue(QueueMode mode,
                                                      size_t capacity) {
    if (capacity == 0) {
        capacity = 1;
    }
    if (mode == QueueMode::Locked) {
        return std::unique_ptr<IFrameQueue>(new LockedFrameQueue(capacity));
    }
    return std::unique_ptr<IFrameQueue>(new SpscFrameQueue(capacity));
}

#endif // FRAME_QUEUE_H
