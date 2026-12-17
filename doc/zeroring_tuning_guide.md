# `ulog` 使用 `zeroring` 高性能实践与参数取舍指南

`ulog` 的异步日志通道（如 `ulog::file::SinkAsyncWrapper`、管道工具 `logroller`）底层由无锁环形队列库 `zeroring` 驱动。本文记录在 `ulog` 中集成和调优 `zeroring` 的实战经验，便于后续回顾如何压榨吞吐量以及权衡各项参数。

---

## 1. 队列类型选型

`SinkAsyncWrapper<Queue>` 默认使用 `zeroring::MpscRing<std::byte>`，也可按并发模型替换为其他 `zeroring` 队列：

| 队列类型 | 适用模型 | 内存模型 | 优势 | 局限 / 取舍 |
| --- | --- | --- | --- | --- |
| `zeroring::SpscRing<std::byte>` | 严格单生产者单消费者（如 `logroller` 管道读 -> 落盘） | 固定单块 arena | 零 CAS、两段连续零拷贝批量读、延迟最低 | 仅限 1 个写线程 |
| `zeroring::MpscRing<std::byte>`（默认） | 多线程并发写日志 -> 单后台落盘线程 | 固定单块 arena（与线程数无关） | 内存可控、支持变长帧零拷贝、线性一致 `Flush()` | 4+ 线程高频写同个 arena 时，所有生产者竞争同一个 `write_pos_` 缓存行 |
| `zeroring::ShardedMpscRing<std::byte>` | 多核极高吞吐日志（4P1C+ 且内存充裕） | 每个分片独立 SPSC 环（`fifo_size` 作为 `shard_capacity`，默认按 `MaxProducers` 预分配全部分片） | 生产者之间 **0 CAS 争用**，4P1C 吞吐可达单 arena 的 ~6–7× | 总内存 ≈ `fifo_size × 分片数`，请使用较小的 `fifo_size`；不保证跨线程全局 FIFO 顺序（按分片轮询消费） |
| `zeroring::MpmcRing<std::byte>` | 多写多读 / 多订阅者广播 | 固定单块 arena | 支持多消费者竞争与 Pub/Sub 广播 | 异步文件日志通常只有 1 个落盘线程，不需要 MPMC 的额外开销 |

**选型建议**：
- 绝大多数业务日志：**默认 `MpscRing<std::byte>`**（内存固定、有序、实现简单、配合下文调优已足够跑满磁盘 I/O）。
- 明确只有 1 个写线程（例如单线程事件循环、`logroller`）：用 **`SpscRing<std::byte>`**。
- 业务线程多（4~16+ 核）、单条日志极短且写日志已成 CPU 瓶颈、可接受多占用几 MB 内存：切换到 **`ShardedMpscRing<std::byte>`**。

---

## 2. 核心参数与取舍

### 2.1 `fifo_size`（`capacity_bytes` / `capacity` / `shard_capacity`）

- `SinkAsyncWrapper` 按队列类型把 `fifo_size` 映射为 `capacity_bytes`（`MpscRing`/`MpmcRing`）、按 `std::byte` 计数的 `capacity`（`SpscRing`），或每个分片的 `shard_capacity`（`ShardedMpscRing`）。
- 底层会自动向上取整到 **2 的幂**（例如传 `100 KB` 实际分配 `128 KB`）。
- **取舍**：
  - **过小**（如 `< 16 KB`）：磁盘 `fsync` 或系统抖动时队列迅速写满，生产者退化为阻塞等待（背压反压业务线程）。
  - **过大**（如几十 MB）：占用常驻内存，且消费者缓存局部性变差（工作集超出 L2/L3 Cache）。
- **建议**：
  - 嵌入式 / 轻量服务：`64 KB ~ 256 KB`。
  - 服务端高并发日志：`512 KB ~ 4 MB`。

### 2.2 `notify_watermark_bytes`（消费者批量唤醒水位）

`SinkAsyncWrapper` 提供可选构造重载，直接透传给 `zeroring::CommonOptions::notify_watermark_bytes`（默认 `0`）。`SinkAsyncWrapper` 构造时会通过 `zeroring::RingNotifyBinding` 绑定阻塞等待钩子（`set_notify_hooks()`），因此空闲时消费者真正休眠，而不是自旋轮询：

```cpp
// 默认：notify_watermark_bytes = 0（每次写入都尝试唤醒消费者）
auto sink = std::make_unique<ulog::file::SinkAsyncWrapper<>>(
    256 * 1024, std::chrono::milliseconds(1000), std::move(file_sink));

// 批量唤醒：每累积跨越 16 KB 边界才唤醒一次消费者
auto sink_batched = std::make_unique<ulog::file::SinkAsyncWrapper<>>(
    256 * 1024, std::chrono::milliseconds(1000), /*notify_watermark_bytes=*/16 * 1024, std::move(file_sink));
```

- **实现机制**：`zeroring` 将该值向下取整到 2 的幂并钳位至 `capacity / 2`，提交时只需 1 条位运算 `((next_pos & mask) != (prev_pos & mask))` 判断是否跨界，无需每生产者状态，天然支持多线程与短生命周期 `Producer`。
- **不会死锁的兜底保证**：即使总写入量未达到水位，以下情况都会**无条件立即唤醒**消费者：
  1. 队列写满发生背压时；
  2. 调用 `SinkAsyncWrapper::Flush()` 或 `ring.flush()`；
  3. 队列关闭（`SinkAsyncWrapper` 析构调用 `close()`）；
  4. 消费者 `pop_batch_for(max_flush_period, ...)` 超时返回。
- **取舍**：
  - **`0`（默认）**：写入后立刻唤醒消费者，单条日志落盘延迟最低（适合低频、实时排查、告警日志）。
  - **`4 KB ~ 64 KB`（或 `fifo_size / 8 ~ fifo_size / 4`）**：显著减少高并发下的 futex/cv 唤醒与上下文切换次数，同时让消费者每次醒来都能批量刷盘（适合高频后台文件日志）。
  - **注意**：低频日志场景若设了较大水位，日志最多会等待 `max_flush_period`（或显式 `Flush()`）才落盘。

### 2.3 `MpscOptions::enable_shrink_on_commit`（提交收缩开关）

- **`true`（`zeroring` 默认）**：
  - 适用于**“先按最大上界零拷贝预留，再按实际长度提交”**的投机写入（如 `reserve(4096)` -> `snprintf` / `read(fd)` 写入 `50 B` -> `commit(50)` 或 `cancel()`）。
  - 无并发争用时会把尾部未用的 `4046 B` 清零并直接回退 `write_pos_`，不产生 `SKIP` 空洞，有效空间利用率接近 100%。
  - 代价：为了与回退清零建立同步，生产者 `claim_frame()` 上的 CAS 需要 `std::memory_order_acquire`。
- **`false`（`SinkAsyncWrapper` 已自动启用）**：
  - 适用于**写入前已知确切长度**的场景（如 `SinkAsyncWrapper::SinkIt()` 直接调 `try_write_bytes(data, len)`，几乎不会发生 partial commit / cancel）。
  - 禁用回退后，`claim_frame()` 的 CAS 可安全降级为纯 **`std::memory_order_relaxed`**（在 ARM64 上从带 acquire 语义的原子指令降为轻量 `cas`/`ldxr`），在高争用 4P1C 场景下显著降低争用开销；万一偶发 partial commit / cancel，也会自动回退为尾随 `SKIP` 帧由消费者安全跳过。

### 2.4 `wait_strategy`（`zeroring` 仅提供 `kPark` 与 `kSpinThenPark`）

| 策略 | 特点 | 适用场景 |
| --- | --- | --- |
| `WaitStrategy::kPark`（默认） | 无自旋，立即进入阻塞等待（依赖已绑定的 notify hooks），空闲时几乎不占 CPU | 绝大多数异步日志场景（推荐） |
| `WaitStrategy::kSpinThenPark` | 先短自旋再休眠（`Waiter::wait_for` 已在取时钟前先尝试快路径） | 极低延迟、有突发短间隔消息且 CPU 充裕的场景 |

### 2.5 `max_flush_period` 与 `Flush()`

- `max_flush_period` 控制后台线程在有新写入后，最迟多久调用一次下游 `SinkBase::Flush()`（例如 `fflush` / 刷写文件缓冲）。
- `SinkAsyncWrapper::Flush()` 具备**线性一致性**：先唤醒后台线程并等待其将队列中已有数据全部 `SinkAll()` 且执行 `FlushAllSink()` 后才返回，确保关键日志（如崩溃前、进程退出前）完整落盘。

---

## 3. 热路径编码与编译期调优经验

### 3.1 不要在每次 `SinkIt()` 里拷贝 `std::shared_ptr`

- `zeroring` 同时提供 `Producer(const std::shared_ptr<Ring>&)` 和非拥有构造 `Producer(Ring&)`。
- **坑**：如果在每次 `SinkIt()` 里临时构造 `Producer(umq_)`（传入 `shared_ptr`），每次写日志都会触发 `shared_ptr` 控制块引用计数的原子 `+1/-1`，在多线程下会制造严重缓存行乒乓，吞吐直接腰斩。
- **正确做法**：
  - 短生命周期临时对象使用非拥有构造 **`Producer(*umq_)`**（`SinkAsyncWrapper::SinkIt()` 已采用）；
  - 若业务侧自己直接使用 `zeroring` 且线程固定，优先让每个写线程**长期复用同一个 `Producer` 实例**，这样可以复用其内部缓存的消费位置（如 `SpscRing::Producer` 的 `cached_out_`），避免每次写入都跨核读取消费游标。

### 3.2 编译期宏调优

在 `CMakeLists.txt` 或编译参数中可按目标硬件微调（定义位于 `zeroring/core/config.h`）：

| 宏 | 默认行为 | 说明与收益 |
| --- | --- | --- |
| `ZERORING_CACHELINE_SIZE` | `aarch64` 默认 `128`，`x86_64` 默认 `64`，单核 MCU 默认 `4` | 消除 `write_pos_` / `read_pos_` 伪共享。Apple Silicon / 部分 ARM64 服务器为 128 B 缓存行，实测从 64 B 改为 128 B 可让 4P1C 吞吐提升 **+50% 以上**；在 64 B 硬件上多隔 64 B 几乎无代价（每个 Ring 控制块仅多几百字节）。 |
| `ZERORING_MIN_FRAME_ALIGN` | 64 位宿主机默认 `8`，32 位 / 单核 / Cortex-M 默认 `4` | 保证 64 位 `memcpy`/清零与 POD 视图天然 8 B 对齐，避免非对齐访问惩罚。 |
| `ZERORING_ENABLE_TELEMETRY` | 默认 `0`（`core/config.h`）；运行时由 `CommonOptions::telemetry`（`TelemetryLevel::kOff/kBasic/kDetailed`）控制 | 需要队列统计时编译期设为 `1` 并在 Options 中开启；默认关闭即零开销。 |

### 3.3 配合下游缓冲写，避开“大消息全清零”陷阱

- **下游缓冲**：`SinkAsyncWrapper` 后台线程每次 `pop_batch_for` 会连续取出多帧数据并逐帧调用 `SinkAll()`，下游文件 Sink 使用带用户态缓冲的写（如 `FILE*` / 大 buffer 聚合后再 `write()`）可大幅降低系统调用次数。
- **大消息考量**：变长帧 `MpscRing` 在释放批次时必须把已消费区域的 payload 一并清零（Aeron zero-arena 不变量，防止下一圈新帧头误读上一圈残留 payload）。对于几十到几百字节的常规文本日志，大块 SIMD `memset` 开销极低；如果未来需要异步传输 **KB~MB 级二进制块 / 图像帧**，应改用 `zeroring::ChunkPool`（只传句柄，零拷贝且免清 payload）。

---

## 4. 实测性能基线参考

测试环境：Linux ARM64 VM（Apple Silicon 宿主机，GCC `-O3 -DNDEBUG -std=c++20`），64 B / 63 B 消息，对比 `ulog` 原内置队列（`e731712`）与当时引入的 `zeroring v0.1.1`（当前仓库已升级至 `v0.1.3`）：

| 场景 | 旧内置队列 (`e731712`) | 当前 `ulog + zeroring` | 提升 |
| --- | ---: | ---: | ---: |
| Raw `MPSC` 1P1C | 94.69 M/s (5779.7 MiB/s) | **142.25 M/s** (8682.5 MiB/s) | **+50.2%** |
| Raw `MPSC` 4P1C（单 arena） | 9.91 M/s (604.7 MiB/s) | **10.11 M/s** (617.4 MiB/s) | **+2.0%** |
| `SinkAsyncWrapper<MPSC>` 1P1C（NoopSink） | 98.70 M/s (6024.4 MiB/s) | **120.85 M/s** (7375.9 MiB/s) | **+22.4%** |
| `SinkAsyncWrapper<MPSC>` 4P1C（NoopSink） | 12.06 M/s (735.8 MiB/s) | **12.97 M/s** (791.9 MiB/s) | **+7.5%** |
| **真实缓冲文件 I/O `SinkAsyncWrapper` 4P1C**（400k × 63 B） | 9.52 M/s (42.0 ms) | **12.32 M/s** (32.5 ms) | **+29.4%** |
| *（可选）* `ShardedMpscRing` 4P1C | — | **70.70 M/s** (4315.0 MiB/s) | **7.1×** |

---

## 5. 典型场景配置速查

1. **通用异步文件日志（默认推荐）**
   - 队列：`zeroring::MpscRing<std::byte>`（`SinkAsyncWrapper` 默认）
   - `fifo_size`：`256 KB ~ 1 MB`
   - `notify_watermark_bytes`：`0`（实时唤醒）或 `16 KB ~ 32 KB`（高吞吐批刷）
   - `max_flush_period`：`1000 ms`
2. **单写者管道 / 日志轮转（如 `logroller`）**
   - 队列：`zeroring::SpscRing<std::byte>`
   - `fifo_size`：`128 KB ~ 512 KB`
   - `notify_watermark_bytes`：`0` 或 `16 KB`
3. **多核极高吞吐业务日志（CPU 敏感、内存充裕）**
   - 队列：`zeroring::ShardedMpscRing<std::byte>`
   - `notify_watermark_bytes`：`32 KB ~ 64 KB`
   - 下游使用缓冲文件 Sink
4. **资源受限嵌入式 / 单核 MCU**
   - 编译宏：`-DZERORING_SINGLE_CORE=1 -DZERORING_ENABLE_TELEMETRY=0`（自动启用 4 B 缓存行与 4 B 帧对齐，最大化节省 SRAM）
   - `fifo_size`：`4 KB ~ 32 KB`
