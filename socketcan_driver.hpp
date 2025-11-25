// socketcan_driver.hpp
#ifndef SOCKETCAN_DRIVER_HPP
#define SOCKETCAN_DRIVER_HPP

#include <string>
#include <thread>
#include <atomic>
#include <deque>
#include <mutex>
#include <condition_variable>
#include <functional>
#include <vector>
#include <linux/can.h>
#include <linux/can/raw.h>
#include <net/if.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>

// 接收 CAN 帧的回调类型
using CanFrameCallback = std::function<void(const struct can_frame&)>;

/*
 * SocketCanDriver
 *
 * 基于 Linux SocketCAN 的精简低延迟 CAN 驱动封装。
 *
 * 设计说明 / 保证：
 * - 每个实例对应一个 socket，用于单个 CAN 接口（如 "can0"）。若需多个接口，请创建多个实例。
 * - 发送队列使用固定容量的环形缓冲（避免每帧堆分配），由 `send_mutex_` 保护，以降低高频发送时的分配压力。
 * - RingBuffer 本身不做内部同步；外层类在操作时必须持有 `send_mutex_`，以保持热路径开销小（避免双重加锁）。
 * - 禁止拷贝与移动：该类管理线程、原子变量和 socket 文件描述符等不可拷贝资源。
 *
 * 性能建议：
 * - 对于单生产者单消费者的实时场景，可使用无锁 SPSC 队列以去除互斥开销。对于多线程生产者，保持互斥或为每个生产者分配独立队列。
 */
class SocketCanDriver 
{
public:
    /**
     * 构造函数。
     * @param interface_name CAN 接口名称，例如 "can0"。
     * @param recv_callback 接收到帧时的回调函数。
     */
    SocketCanDriver(const std::string& interface_name, CanFrameCallback recv_callback);

    /**
     * 析构函数：停止线程并关闭 socket。
     */
    ~SocketCanDriver();

    // Disable copy and move to avoid copying non-copyable resources (threads, atomics)
    SocketCanDriver(const SocketCanDriver&) = delete;
    SocketCanDriver& operator=(const SocketCanDriver&) = delete;
    SocketCanDriver(SocketCanDriver&&) = delete;
    SocketCanDriver& operator=(SocketCanDriver&&) = delete;

    /**
     * 启动驱动线程并打开 socket。
     * @return 成功返回 true，失败返回 false。
     */
    bool start();

    /**
     * 停止驱动线程。
     */
    void stop();

    /**
     * 发送一帧 CAN 数据（入队列）。
     * @param frame 要发送的 CAN 帧。
     * @return 成功入队返回 true；队列已满或驱动停止返回 false。
     */
    bool send(const struct can_frame& frame);

private:
    // Internal methods
    void recvThread();
    void sendThread();

    // Member variables
    std::string interface_name_;
    CanFrameCallback recv_callback_;
    int socket_fd_ = -1;
    std::atomic<bool> running_{false};
    static constexpr size_t MAX_QUEUE_SIZE = 10000;  // Adjust based on needs

    std::mutex send_mutex_;
    std::condition_variable send_cv_;

    // Lightweight ring buffer (non-thread-safe) used as the send queue.
    // We implement a small ring buffer here to avoid dynamic allocations
    // per frame (which `std::deque`/`std::queue` may cause) and to
    // provide O(1) push_front/push_back/pop_front operations with a
    // fixed capacity. The buffer is *not* internally synchronized; the
    // enclosing class must protect it with `send_mutex_`.
    class RingBuffer 
    {
    public:
        RingBuffer(size_t capacity = MAX_QUEUE_SIZE)
            : buf_(capacity), cap_(capacity), head_(0), tail_(0), size_(0) {}

        bool push_back(const struct can_frame& f) 
        {
            if (size_ >= cap_) return false;
            buf_[tail_] = f;
            tail_ = (tail_ + 1) % cap_;
            ++size_;
            return true;
        }

        bool push_front(const struct can_frame& f) 
        {
            if (size_ >= cap_) return false;
            head_ = (head_ + cap_ - 1) % cap_;
            buf_[head_] = f;
            ++size_;
            return true;
        }

        bool pop_front(struct can_frame& out) 
        {
            if (size_ == 0) return false;
            out = buf_[head_];
            head_ = (head_ + 1) % cap_;
            --size_;
            return true;
        }

        // Convenience API to match older usage: push/pop/front
        bool push(const struct can_frame& f) { return push_back(f); }
        void pop() { if (size_ > 0) { head_ = (head_ + 1) % cap_; --size_; } }
        struct can_frame& front() { return buf_[head_]; }

        const struct can_frame& front() const { return buf_[head_]; }
        bool empty() const { return size_ == 0; }
        size_t size() const { return size_; }
        size_t capacity() const { return cap_; }

    private:
        std::vector<struct can_frame> buf_;
        size_t cap_;
        size_t head_;
        size_t tail_;
        size_t size_;
    } send_queue_{MAX_QUEUE_SIZE};

    // Threads
    std::thread recv_thread_;
    std::thread send_thread_;
};

#endif  // SOCKETCAN_DRIVER_HPP