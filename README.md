# SocketCAN Driver 示例与测试

项目包含一个基于 Linux SocketCAN 的简易驱动封装（`socketcan_driver.hpp` / `socketcan_driver.cpp`）以及一个多接口发送/接收测试程序 `test_socketcan.cpp`。

本文档说明：构建步骤、如何使用虚拟 CAN（vcan）进行测试、常见问题与优化建议（包括实时、性能调优与故障排查）。

---

**目录结构（主要文件）**
- `socketcan_driver.hpp` / `socketcan_driver.cpp`：驱动实现，包含发送队列、接收/发送线程、RingBuffer 实现。
- `test_socketcan.cpp`：测试程序，能同时为 `can0..can3` 启动驱动并进行并发发送/接收统计。
- `CMakeLists.txt`：构建配置。
- `build/`：CMake 生成的构建目录（应被 `.gitignore` 忽略）。

---

## 快速开始（构建）

依赖：Linux（含 SocketCAN 支持），CMake，g++（支持 C++17），root 权限用于创建虚拟 CAN 或运行原始 socket。示例基于 Debian/Ubuntu。 

1. 生成构建目录并构建：

```bash
mkdir -p build
cd build
cmake ..
make -j
```

生成的可执行：`build/test_socketcan`

---

## 在没有真实 CAN 硬件上测试（推荐） — 使用虚拟 CAN (`vcan`)

虚拟 CAN 易于测试并不需要物理设备：

```bash
sudo modprobe vcan
sudo ip link add dev vcan0 type vcan
sudo ip link add dev vcan1 type vcan
sudo ip link add dev vcan2 type vcan
sudo ip link add dev vcan3 type vcan
sudo ip link set up vcan0
sudo ip link set up vcan1
sudo ip link set up vcan2
sudo ip link set up vcan3
```

注意：`vcan` 接口彼此**默认不互通**。如果你希望模拟 can0<->can1、can2<->can3 互通，请使用工具将帧转发或在测试程序中仅使用一对接口。可用 `can-utils` 包中的 `cansend`/`candump` 辅助测试：

```bash
sudo apt install can-utils
# 在一个终端监听 vcan0
candump vcan0
# 在另一个终端发送
cansend vcan1 123#11223344
```

或使用简单的用户态桥接脚本把 vcan0 与 vcan1 互联（需要另写小工具/脚本）。

---

## 运行 `test_socketcan`

程序会启动 `can0..can3` 四个驱动线程，并为每个接口启动发送线程、统计线程。直接运行：

```bash
./build/test_socketcan
```

输出会每秒打印各接口的统计信息：TX 总数、TX 速率、RX 总数、RX 速率、发送尝试与失败次数。

注意：打开原始 CAN socket 可能需要 `CAP_NET_RAW` 或 root 权限；若没有权限，程序会提示并无法打开 socket。

### 修改发送频率
在 `test_socketcan.cpp` 中有一个常量 `hz`（默认为 3000.0）。修改并重新编译以改变发送频率，或我可以为你添加命令行参数支持。

---

## 提升实时性与稳定性（建议顺序）

1. 使用 `sleep_until`（已在程序中实现）来减少累积定时漂移。
2. 在测试期间使用 CPU 亲和（已在发送线程尝试设置）和实时调度（SCHED_FIFO）以减少被抢占：

   临时以实时优先级运行：

   ```bash
   sudo chrt -f 50 ./build/test_socketcan
   # 或绑定到某个核并提升优先级
   sudo taskset -c 2 chrt -f 50 ./build/test_socketcan
   ```

   注意：`pthread_setschedparam` / `chrt` 需要 root 或 `CAP_SYS_NICE`。

3. 调整内核 socket 缓冲上限（若观察到 EAGAIN 或缓冲压力）：

```bash
sudo sysctl -w net.core.wmem_max=8388608
sudo sysctl -w net.core.wmem_default=8388608
sudo sysctl -w net.core.rmem_max=8388608
sudo sysctl -w net.core.rmem_default=8388608
```

4. 如需更严格的实时保证，考虑使用 PREEMPT_RT 内核并做 CPU 隔离（isolcpus）。这是系统级改动，需评估风险与兼容性。

---

## 常见问题与排查建议

- 问：出现 `Resource temporarily unavailable`（EAGAIN）？
  - 答：说明内核发送缓冲已满；我们在代码里对 EAGAIN 做了 poll(POLLOUT) 等待并重试，同时扩大了 SO_SNDBUF。仍可通过 sysctl 增大 `wmem_max` 或降低发送速率来缓解。

- 问：发送速率无法稳定到 3kHz？
  - 答：短周期（333µs）在普通 Linux 内核中受调度抖动限制。建议先使用 `sleep_until` + CPU affinity + `chrt` 实验；若仍不满足，再考虑 PREEMPT_RT。

- 问：程序崩溃或出现异常？
  - 答：请用 `gdb` 获取 backtrace：
    ```bash
    gdb --args ./build/test_socketcan
    run
    bt full
    ```

---

## 调试/监测工具建议
- `candump`, `cansend`（来自 `can-utils`）用于观察 CAN 帧。
- `cyclictest`（来自 `rt-tests`）用于测量系统延迟分布，判断是否需要 RT 内核：

```bash
sudo apt install rt-tests
sudo cyclictest -p 80 -n -t4 -i 100 -l 10000
```

- `perf`, `htop`, `top`：用于检查系统负载和调度影响。

---

## 代码说明与扩展建议
- `socketcan_driver` 中实现了：非阻塞 socket、recv/send 线程、RingBuffer 作为固定容量队列，并对 EAGAIN 做了合理处理。
- 可扩展点：
  - 支持命令行参数（速率、接口列表、是否实时等）；
  - 将发送队列替换为无锁 SPSC 队列以进一步降低锁开销；
  - 如果需要 CAN-FD 支持：增加 `CAN_RAW_FD_FRAMES` setsockopt 并使用 `struct canfd_frame`。

---
