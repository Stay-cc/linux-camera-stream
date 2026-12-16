#ifndef RING_BUFFER_H
#define RING_BUFFER_H

#include <mutex>
#include <condition_variable>
#include <vector>
#include <cstddef>

// 线程安全的环形缓冲区（方案 A：互斥锁 + 条件变量）
//
// 用途：作为采集线程（生产者）和处理线程（消费者）之间的数据桥梁，
//       解耦两端的处理速度差异。
//
// 设计要点（面试重点）：
// 1. 环形结构：读写下标循环使用固定大小的数组，避免反复分配/释放内存。
// 2. 满/空判断：通过"已用元素个数 m_count"来区分满和空，
//    避免 head==tail 时"满"与"空"二义性。
// 3. 同步：生产者满时等待、消费者空时等待，用条件变量唤醒，避免忙等（空转 CPU）。
template <typename T>
class RingBuffer {
public:
    explicit RingBuffer(size_t capacity) : m_buf(capacity), m_capacity(capacity) {}

    // 生产者：放入一个元素。缓冲区满时阻塞等待，直到有空位。
    void push(const T& item) {
        std::unique_lock<std::mutex> lock(m_mtx);
        // 满了就等，直到消费者拿走数据腾出空位
        m_notFull.wait(lock, [this] { return m_count < m_capacity; });
        m_buf[m_tail] = item;
        m_tail = (m_tail + 1) % m_capacity;
        ++m_count;
        // 通知等待中的消费者："有数据了"
        m_notEmpty.notify_one();
    }

    // 生产者：放入一个元素（移动语义）。
    void push(T&& item) {
        std::unique_lock<std::mutex> lock(m_mtx);
        m_notFull.wait(lock, [this] { return m_count < m_capacity; });
        m_buf[m_tail] = std::move(item);
        m_tail = (m_tail + 1) % m_capacity;
        ++m_count;
        m_notEmpty.notify_one();
    }

    // 消费者：取出一个元素。缓冲区空时阻塞等待，直到有数据。
    T pop() {
        std::unique_lock<std::mutex> lock(m_mtx);
        // 空了就等，直到生产者放入数据
        m_notEmpty.wait(lock, [this] { return m_count > 0; });
        T item = std::move(m_buf[m_head]);
        m_head = (m_head + 1) % m_capacity;
        --m_count;
        // 通知等待中的生产者："有空位了"
        m_notFull.notify_one();
        return item;
    }

    // 当前已用元素个数（调试/统计用）
    size_t size() const {
        std::lock_guard<std::mutex> lock(m_mtx);
        return m_count;
    }

    // 容量
    size_t capacity() const { return m_capacity; }

private:
    std::vector<T> m_buf;              // 底层存储（固定大小数组）
    size_t m_capacity;                 // 容量
    size_t m_head = 0;                 // 读下标（消费者）
    size_t m_tail = 0;                 // 写下标（生产者）
    size_t m_count = 0;                // 当前已用元素个数（满/空的判据）

    mutable std::mutex m_mtx;          // 保护上述状态
    std::condition_variable m_notFull; // "不满"条件（生产者等待用）
    std::condition_variable m_notEmpty;// "不空"条件（消费者等待用）
};

#endif // RING_BUFFER_H
