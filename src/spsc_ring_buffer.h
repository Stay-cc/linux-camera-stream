#ifndef SPSC_RING_BUFFER_H
#define SPSC_RING_BUFFER_H

#include <atomic>
#include <cstddef>
#include <memory>
#include <stdexcept>
#include <utility>

// 无锁 SPSC 环形队列（Single Producer, Single Consumer）
//
// 约束：只允许一个生产者线程调用 push，一个消费者线程调用 pop；
//       容量必须是 2 的幂（用位与代替取模）；T 需默认构造且可移动赋值。
//
// 正确性要点（面试可以讲）：
// 1. 单调递增的 head/tail 游标：tail - head 即已用数量，天然区分满/空，
//    不会像 head==tail 那样二义；内存下标用 & (capacity - 1) 回绕。
// 2. 生产者只写 tail，消费者只写 head，各自独占一个原子变量，不需要 CAS。
// 3. 内存序：
//    - 生产者在写数据后以 release 发布 tail；
//    - 消费者以 acquire 读取 tail 后再读数据 -> 保证看到完整数据；
//    - 消费者读完数据后以 release 发布 head；
//    - 生产者以 acquire 读取 head 后再覆盖槽位 -> 保证不会覆盖正在读的数据。
// 4. 缓存行对齐：head/tail 分属不同 cache line，避免伪共享（false sharing）。
//
// 该队列不阻塞：满时 push 返回 false，空时 pop 返回 false；
// 由上层决定重试、让出或丢弃策略（例如丢最旧帧）。
template <typename T>
class SpscRingBuffer {
public:
    // 容量必须是 >=2 的 2 的幂
    explicit SpscRingBuffer(size_t capacity)
        : m_head(0), m_tail(0), m_capacity(0), m_mask(0) {
        if (capacity < 2 || (capacity & (capacity - 1)) != 0) {
            throw std::invalid_argument("SpscRingBuffer capacity must be a power of two >= 2");
        }
        m_capacity = capacity;
        m_mask = capacity - 1;
        m_buf.reset(new T[capacity]);
    }

    // 禁用拷贝/移动，避免多线程下意外复制出两个队列
    SpscRingBuffer(const SpscRingBuffer&) = delete;
    SpscRingBuffer& operator=(const SpscRingBuffer&) = delete;

    // 生产者调用。队列满返回 false。
    bool push(const T& value) {
        const size_t tail = m_tail.load(std::memory_order_relaxed);
        const size_t head = m_head.load(std::memory_order_acquire);
        if (tail - head >= m_capacity) {
            return false;
        }
        m_buf[tail & m_mask] = value;
        m_tail.store(tail + 1, std::memory_order_release);
        return true;
    }

    // 生产者调用（移动）。队列满返回 false。
    bool push(T&& value) {
        const size_t tail = m_tail.load(std::memory_order_relaxed);
        const size_t head = m_head.load(std::memory_order_acquire);
        if (tail - head >= m_capacity) {
            return false;
        }
        m_buf[tail & m_mask] = std::move(value);
        m_tail.store(tail + 1, std::memory_order_release);
        return true;
    }

    // 消费者调用。队列空返回 false。
    bool pop(T& out) {
        const size_t head = m_head.load(std::memory_order_relaxed);
        const size_t tail = m_tail.load(std::memory_order_acquire);
        if (head == tail) {
            return false;
        }
        out = std::move(m_buf[head & m_mask]);
        m_head.store(head + 1, std::memory_order_release);
        return true;
    }

    bool empty() const {
        return size() == 0;
    }

    bool full() const {
        return size() >= m_capacity;
    }

    // 近似值：并发下返回的是某一瞬间附近的快照（用于统计/调试估值）
    size_t size() const {
        const size_t head = m_head.load(std::memory_order_acquire);
        const size_t tail = m_tail.load(std::memory_order_acquire);
        return (tail >= head) ? (tail - head) : 0;
    }

    size_t capacity() const { return m_capacity; }

    static bool isPowerOfTwo(size_t value) {
        return value >= 2 && (value & (value - 1)) == 0;
    }

private:
    static const size_t kCacheLineSize = 64;

    // 生产者只写 tail，消费者只写 head；分开缓存行避免伪共享
    alignas(kCacheLineSize) std::atomic<size_t> m_head;
    alignas(kCacheLineSize) std::atomic<size_t> m_tail;

    size_t m_capacity;
    size_t m_mask;
    std::unique_ptr<T[]> m_buf;
};

#endif // SPSC_RING_BUFFER_H
