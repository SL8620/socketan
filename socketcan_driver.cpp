// socketcan_driver.cpp
#include "socketcan_driver.hpp"
#include <cstring>
#include <iostream>
#include <errno.h>
#include <poll.h>  // 用于 poll 保证精度与非阻塞行为
#include <fcntl.h>  // 用于 fcntl: F_GETFL, F_SETFL, O_NONBLOCK
#include <chrono>

SocketCanDriver::SocketCanDriver(const std::string& interface_name, CanFrameCallback recv_callback)
    : interface_name_(interface_name), recv_callback_(recv_callback) {}

SocketCanDriver::~SocketCanDriver() {
    stop();
    if (socket_fd_ != -1) {
        close(socket_fd_);
    }
}

bool SocketCanDriver::start() {
    if (running_) {
        return true;
    }

    // 创建 socket
    socket_fd_ = socket(PF_CAN, SOCK_RAW, CAN_RAW);
    if (socket_fd_ < 0) {
        std::cerr << "Error creating socket: " << strerror(errno) << std::endl;
        return false;
    }

    // 查找接口索引
    struct ifreq ifr;
    memset(&ifr, 0, sizeof(ifr));
    strncpy(ifr.ifr_name, interface_name_.c_str(), IFNAMSIZ - 1);
    ifr.ifr_name[IFNAMSIZ - 1] = '\0';
    if (ioctl(socket_fd_, SIOCGIFINDEX, &ifr) < 0) {
        std::cerr << "Error getting interface index: " << strerror(errno) << std::endl;
        close(socket_fd_);
        socket_fd_ = -1;
        return false;
    }

    // 绑定 socket 到指定接口
    struct sockaddr_can addr;
    addr.can_family = AF_CAN;
    addr.can_ifindex = ifr.ifr_ifindex;
    if (bind(socket_fd_, (struct sockaddr*)&addr, sizeof(addr)) < 0) {
        std::cerr << "Error binding socket: " << strerror(errno) << std::endl;
        close(socket_fd_);
        socket_fd_ = -1;
        return false;
    }

    // 尝试增大 socket 缓冲区以支持高频吞吐（尽力而为）
    {
        int buf = 4 << 20; // 4 MiB
        if (setsockopt(socket_fd_, SOL_SOCKET, SO_RCVBUF, &buf, sizeof(buf)) < 0) {
            std::cerr << "Warning: setsockopt SO_RCVBUF failed: " << strerror(errno) << std::endl;
        }
        if (setsockopt(socket_fd_, SOL_SOCKET, SO_SNDBUF, &buf, sizeof(buf)) < 0) {
            std::cerr << "Warning: setsockopt SO_SNDBUF failed: " << strerror(errno) << std::endl;
        }
    }

    // 将 socket 设置为非阻塞以便高频处理和 EAGAIN 语义
    int flags = fcntl(socket_fd_, F_GETFL, 0);
    if (flags == -1 || fcntl(socket_fd_, F_SETFL, flags | O_NONBLOCK) == -1) {
        std::cerr << "Error setting non-blocking: " << strerror(errno) << std::endl;
        close(socket_fd_);
        socket_fd_ = -1;
        return false;
    }

    // 在 socket 完全配置好后启动线程
    running_ = true;
    recv_thread_ = std::thread(&SocketCanDriver::recvThread, this);
    send_thread_ = std::thread(&SocketCanDriver::sendThread, this);

    return true;
}

void SocketCanDriver::stop() {
    running_ = false;
    send_cv_.notify_all();
    if (recv_thread_.joinable()) {
        recv_thread_.join();
    }
    if (send_thread_.joinable()) {
        send_thread_.join();
    }
}

bool SocketCanDriver::send(const struct can_frame& frame) {
    std::unique_lock<std::mutex> lock(send_mutex_);
    if (!running_ || send_queue_.size() >= MAX_QUEUE_SIZE) {
        return false;
    }
    send_queue_.push_back(frame);
    send_cv_.notify_one();
    return true;
}

void SocketCanDriver::recvThread() {
    struct pollfd pfd;
    pfd.fd = socket_fd_;
    pfd.events = POLLIN;

    while (running_) {
        int ret = poll(&pfd, 1, 10);  // 10ms timeout for precision
        if (ret > 0 && (pfd.revents & POLLIN)) {
                    // 在 poll 可读后循环读取，尽量一次性清空内核缓冲以减少系统调用开销并应对突发流量。
                    // 由于 socket 为非阻塞模式，我们循环直到收到 EAGAIN/EWOULDBLOCK 表示无新的数据。
            while (running_) {
                struct can_frame frame;
                ssize_t nbytes = read(socket_fd_, &frame, sizeof(frame));
                if (nbytes == sizeof(frame)) {
                    if (recv_callback_) {
                        try {
                            recv_callback_(frame);
                        } catch (const std::exception& e) {
                            std::cerr << "Exception in CAN receive callback: " << e.what() << std::endl;
                        } catch (...) {
                            std::cerr << "Unknown exception in CAN receive callback" << std::endl;
                        }
                    }
                    // 继续尝试清空更多帧
                    continue;
                } else if (nbytes < 0) {
                    if (errno == EAGAIN || errno == EWOULDBLOCK) {
                        // 没有更多数据，退出清空循环
                        break;
                    } else {
                        std::cerr << "读取 CAN 帧出错: " << strerror(errno) << std::endl;
                        break;
                    }
                } else {
                    // 出现部分读取，属于异常情况
                    std::cerr << "从 CAN socket 读取到部分数据: " << nbytes << std::endl;
                    break;
                }
            }
        } else if (ret < 0) {
            std::cerr << "Poll error: " << strerror(errno) << std::endl;
        }
    }
}

void SocketCanDriver::sendThread() {
    while (running_) {
        std::unique_lock<std::mutex> lock(send_mutex_);
        send_cv_.wait(lock, [this] { return !send_queue_.empty() || !running_; });

        while (!send_queue_.empty() && running_) {
            struct can_frame frame;
            // pop the next frame into local variable (no extra allocation)
            if (!send_queue_.pop_front(frame)) {
                break; // should not happen, but guard against races
            }
            lock.unlock();

            ssize_t nbytes = write(socket_fd_, &frame, sizeof(frame));
            if (nbytes != sizeof(frame)) {
                if (nbytes < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                    // 内核发送缓冲已满：等待 socket 可写后再重试，避免 busy-wait

                    struct pollfd pfd;
                    pfd.fd = socket_fd_;
                    pfd.events = POLLOUT;
                    // 等待较短时间，允许其他线程/系统清理缓冲
                    int pret = poll(&pfd, 1, 10); // 10 ms

                    // 重新获得锁并将帧放回队首以保证顺序
                    std::unique_lock<std::mutex> relock(send_mutex_);
                    if (send_queue_.size() < MAX_QUEUE_SIZE) {
                        send_queue_.push_front(frame);
                    } else {
                        // 队列已满，丢弃
                    }
                    // 将锁状态恢复到外层循环使用的 lock
                    lock.swap(relock);

                    // 如果 poll 表示可写，立即继续尝试发送（外层循环会处理）
                    continue;
                } else {
                    std::cerr << "发送 CAN 帧失败: " << strerror(errno) << std::endl;
                }
            }

            lock.lock();
        }
    }
}