# kvstore

简体中文 | [English](README.md)

一个单机的 KV Store：热数据在内存里，冷数据在磁盘上。它把 Mooncake Store 在集群上使用的各层抽象——segment 与副本描述符、传输引擎、放置策略、分片对象表、租约与驱逐、磁盘存储后端——在单进程内各做了一个实现，层与层之间的接口按分布式实现的需要来定义。换成分布式时替换的是接口后面的实现，而不是上层的调用路径。

- **零依赖**：只要求 C++23 的编译器和 CMake 3.20，不需要 RDMA 硬件或第三方库。
- **接口**：C++ 库、命令行 benchmark，以及一个带网页控制台的 HTTP 服务。
- **数据面**：值放在预先映射的内存里，由 buddy 分配器切分；读取可以零拷贝（`GetView`），也可以拷进调用方的缓冲区（`GetInto`）。
- **冷热分层**：可选的磁盘层。每个对象在后台写一份到磁盘上的桶文件里，内存紧张时直接淘汰；读到只在磁盘上的 key 时再拷回内存。进程重启后，磁盘上的数据还在。
- **可靠性手段**：多副本、租约、硬钉、LRU 与频率两种驱逐策略、可选的 CRC-32C 校验。
- **可观测**：Prometheus 文本格式的指标，以及一个显示内存与磁盘占用、segment、对象和操作的控制台页面。

## 目录结构

```
kvstore/
├── CMakeLists.txt
├── .clang-format / .clang-tidy
├── include/kvstore/          库的公开头文件，每个组件一个
│   ├── store.h               Store：Put / Get / Batch / Remove / Query / Read
│   ├── segment.h             Segment、ReplicaDescriptor、SegmentRegistry
│   ├── allocator.h           BuddyAllocator
│   ├── transfer_engine.h     TransferEngine 接口与 LocalTransferEngine
│   ├── placement.h           PlacementPolicy 与 ReplicaAllocator
│   ├── object_table.h        分片对象表，每个分片带 LRU 链表
│   ├── object_meta.h         ObjectMeta、Lease
│   ├── evictor.h             Evictor：水位驱逐与 EvictBytes
│   ├── storage_backend.h     StorageBackend：磁盘层，桶文件的追加、读回与整桶淘汰
│   ├── eviction_policy.h     EvictionPolicy：LRU、Frequency
│   ├── count_min_sketch.h    Frequency 策略用的 Count-Min Sketch
│   ├── metrics.h             计数器、仪表、直方图与注册表
│   ├── expected.h / error.h  Expected<T, E> 与 ErrorCode
│   ├── http_server.h / json.h  HTTP 服务端与 JSON 读写
│   └── hash.h / slice.h / sync.h / thread_pool.h / time.h / crc32c.h
├── src/                      上述组件的实现
├── apps/
│   ├── kvstore_server.cpp    HTTP 服务与控制台
│   └── kvstore_bench.cpp     基准测试程序
├── web/                      控制台页面（index.html、app.js、style.css）
├── scripts/bench.sh          运行基准矩阵并输出 Markdown 表格
└── tests/                    单元测试
```

项目不依赖 Mooncake 的任何源文件，可以单独拷走编译。

## 构建

需要支持 C++23 的编译器（GCC 12 及以上或 Clang 17 及以上）。

```bash
cmake -S kvstore -B kvstore/build -G Ninja -DCMAKE_BUILD_TYPE=Release
ninja -C kvstore/build
./kvstore/build/bin/kvstore_tests
```

`KVSTORE_BUILD_TESTS`、`KVSTORE_BUILD_BENCH`、`KVSTORE_BUILD_SERVER` 三个选项默认都是 `ON`，关掉任意一个可以缩短编译时间。构建会生成 `build/compile_commands.json`，供 clang-tidy 使用。

## 快速上手

启动服务，内存 1 GiB，打开 <http://localhost:8080/>：

```bash
./kvstore/build/bin/kvstore_server --port 8080 --capacity 1GiB
```

```bash
curl -X PUT --data-binary 'hello world' localhost:8080/api/kv/greeting
curl localhost:8080/api/kv/greeting            # hello world
curl localhost:8080/api/stats                  # 配置、占用和指标
curl -X POST --data 1048576 localhost:8080/api/evict
curl -X DELETE localhost:8080/api/kv/greeting
curl localhost:8080/metrics                    # Prometheus 格式
```

加上 `--disk-path` 开启磁盘层，对象会同时写到这个目录里，服务重启后可以读回：

```bash
./kvstore/build/bin/kvstore_server --port 8080 --capacity 1GiB --disk-path /tmp/kvstore-data
curl -X PUT --data-binary 'hello world' localhost:8080/api/kv/greeting
# 停掉服务，再用同样的参数启动，然后：
curl localhost:8080/api/kv/greeting            # hello world，这次是从磁盘读回来的
```

从 C++ 使用：

```cpp
#include "kvstore/store.h"

kvstore::StoreOptions options;
options.capacity = size_t{1} << 30;
options.segment_count = 2;
options.disk_path = "/tmp/kvstore-data";  // 留空则只用内存
auto store = kvstore::Store::Create(options);
if (!store) {
    // store.error() 说明内存为什么没有申请成功
}

kvstore::PutOptions put;
put.replica_count = 2;  // 需要至少两个 segment
store.value()->Put("key", std::string(4096, 'x'), put);

// 零拷贝：视图在 keep_alive 释放前一直有效，即使对象被覆盖或驱逐。
auto view = store.value()->GetView("key");
std::string_view value(static_cast<const char*>(view->value.data),
                       view->value.size);

// 读的两半：先查副本位置，再从选中的副本读出。
auto where = store.value()->Query("key");
std::string buffer(where->meta->size, '\0');
std::array<kvstore::MutableSlice, 1> into{kvstore::MutableSlice(
    reinterpret_cast<uint8_t*>(buffer.data()), buffer.size())};
store.value()->Read(where->replicas[0], into);
```

所有可能失败的操作返回 `kvstore::Expected<T, kvstore::ErrorCode>`；`Store::Create` 返回的错误类型是 `std::string`，说明内存为什么没有申请成功。库不抛异常。

## 架构

### 一次 Put 和一次 Get

```
Put(key, value)
  ObjectTable      找到旧对象（如有），准备在替换后释放它的副本
  ReplicaAllocator 放置策略给 segment 排序，在每个选中的 segment 里分配一块
  TransferEngine   Write：把值拷进每个副本
  ObjectTable      发布新的元数据（大小、校验和、租约、LRU 位置），旧的副本随之释放
  StorageBackend   磁盘线程在后台把值追加到桶文件，Put 不等它

Get(key)
  ObjectTable      查到元数据，刷新 LRU 位置和租约，计入命中或未命中
  TransferEngine   Read：从第一个副本拷出（GetInto），或直接返回指向副本的视图（GetView）
  StorageBackend   内存里没有而磁盘上有时：读出记录，拷回内存并发布，再按上面的路径返回
```

### 与 Mooncake Store 的对应关系

| Mooncake Store | kvstore | 分布式时要替换的部分 |
|---|---|---|
| Segment、`ReplicaDescriptor`（mountpoint、segment id、offset、size） | 同名的 `Segment`、`ReplicaDescriptor` | `Segment` 背后改为远端注册的内存区域 |
| Transfer Engine 的批量读写 | `TransferEngine` 接口，本地实现为进程内拷贝 | 用 RDMA 或 TCP 实现同一接口，`segment_id` 查出对端地址 |
| 放置策略（随机、优先空闲率、优先本机） | `PlacementPolicy` 的三种实现 | `SegmentState` 的 `host_id` 改为真实的机器标识 |
| 分片对象表 + 每分片 LRU | `ObjectTable`，默认 1024 个分片 | 元数据服务或分片所有者 |
| 租约、硬钉、高/低水位驱逐 | `Lease`、`Evictor` | 同一套接口，由各节点分别执行 |
| 本地盘上的存储后端：追加写的桶文件，按整桶淘汰 | `StorageBackend`，桶文件在本地目录下 | 桶文件放到本地 SSD、共享文件系统或对象存储上，接口不变 |
| 分级存储：内存里的对象写到磁盘，被淘汰后从磁盘读回 | 对象表里的冷条目、磁盘线程、读时提升 | 每个节点管理自己的磁盘，回源由持有该 key 分片的节点执行 |
| `EvictionPolicy::Decide` 返回要释放的副本下标 | 同名接口，LRU 与频率两种策略 | 无需改动 |

## 关键设计

### Segment 与副本描述符

一个 `Segment` 是一段连续的、在本进程里映射好的内存，由一个 buddy 分配器管理。`ReplicaDescriptor{segment_id, offset, size}` 说明一个副本在哪里。`Store` 上层只传递描述符，不传递指向 segment 内存的指针，这是替换传输方式的前提。

每个对象的各个副本放在不同的 `Segment` 里。`segment_count` 大于 1 时，总容量平均分配给它们；`replica_count` 超过 `segment_count` 的 Put 返回 `kNotEnoughSegments`。

### 分区的 buddy 分配器

`BuddyAllocator` 把每个 segment 切成大小约为 `zone_bytes` 的**分区（zone）**，每个分区是一棵独立的 buddy 树，带自己的自旋锁，线程之间只有在碰到同一个分区时才互相等待。

- **线程亲和**：线程第一次分配时领到一个固定的起始分区，之后每次都从那里开始找，满了再轮到下一个分区。同一个线程的写入因此集中在少数分区上，减少了锁争用，也让 buddy 合并更加局部。
- **元数据放在空闲块里**：每一层的空闲块用侵入式双向链表串起来，链表指针就写在空闲块自身的头 8 个字节里；每个树节点只用一个位记录是否空闲。一个 64 MiB、最小块 64 字节的分区因此需要 256 KiB 的元数据，约为分区大小的 1/256，放在堆上而不是 segment 里。
- **合并后立即可用的最大块**：每个分区用位掩码记录哪些层还有空闲块，分配时取能够满足要求的最小一块，释放时沿 buddy 树向上合并。
- **对象上限是一个分区**：分区之间不合并，所以**单个对象不能大于一个分区**（默认 64 MiB，见 `--zone-bytes`），超过时返回 `kObjectTooLarge`。每个 segment 的上限在 `StoreStats::segments[i].max_object_size` 和控制台里都能看到。
- **取整**：值的大小向上取整到最小块（默认 64 字节）的 2 的幂倍数，所以 3000 字节的对象占用 4096 字节，`used_bytes` 统计的是取整后的占用。

分区的数量最多是 64 个。最后一个分区取剩余的全部空间，所以容量不是 `zone_bytes` 的整数倍时也不会有浪费。

### 无锁的 segment 列表与放置策略

segment 列表在运行期间不变。`SegmentRegistry` 用一个原子指针发布当前的列表快照，读取方不加锁；添加 segment 时新建一个列表并发布，旧列表留到最后一起释放。

放置策略通过 `Rank(segments, request, rng, order)` 把 segment 的编号按优先级写进调用方提供的数组，不分配内存。排序用的 `SegmentState` 是 segment 状态的一个只读视图，只包含策略需要的字段（编号、`host_id`、容量、已用、单对象上限），由注册表一次性填入线程局部的缓冲区。

| 策略 | 顺序 |
|---|---|
| `random` | 随机打乱 |
| `free-ratio-first`（默认） | 空闲比例高的在前，相同时编号小的在前 |
| `local-first` | `host_id` 等于本机的在前，组内按空闲比例排序 |

### 分片对象表

`ObjectTable` 是按 key 的哈希分片的哈希表，默认 1024 个分片，每个分片一把自旋锁，并维护自己那些对象的 LRU 链表。一次 Put 或 Get 只锁一个分片。LRU 顺序是每个分片内部的顺序，所以全局的驱逐顺序在各分片之间是近似的；测试里把分片数设为 1 来得到确定的全局顺序。

元数据 `ObjectMeta` 持有每个副本的 `BufferHandle`，对象被覆盖或驱逐时释放句柄，内存随之回到分配器。正在被读取的值由 `ObjectView::keep_alive` 保活：它持有句柄的一个引用，对象从表里移除以后，这块内存在最后一个引用消失之前不会被重新分配。

### 租约、硬钉与驱逐

- **硬钉**（`PutOptions::hard_pin`、`SetHardPin`）：对象永远不会被驱逐，`Remove` 返回 `kObjectPinned`，直到解除钉住。
- **租约**（`lease_ttl_ms`，默认 0 即关闭）：每次 Put 和每次读都把对象的租期延长到"现在 + TTL"。租期未到的对象不会被驱逐。
- **后台驱逐**：每 100 ms 检查一次，Put 因内存不足而失败时也会立即唤醒它；已用内存超过高水位（默认 90%）时开始释放，降到低水位（默认 80%）为止。
- **写入时同步驱逐**：segment 已满时，Put 先同步驱逐至少能放下这个对象的空间，再重试一次分配；仍然不够则返回 `kNoMemory`，同时唤醒后台驱逐。
- **`EvictBytes(n)`**：立即尝试释放 n 字节，返回释放了多少、跳过了多少租约未到或被钉住的对象。已有一次驱逐在进行时返回空的报告。

驱逐时 `Evictor` 从 LRU 一端逐个取出对象，先跳过钉住和租约未到的，再问 `EvictionPolicy::Decide` 释放哪些副本：

- **LRU**：释放对象的全部副本。
- **Frequency**：用 Count-Min Sketch（4 行，每行 2^18 个计数器，计数会周期性减半以适应访问模式的变化）记录读取次数。被读过至少 4 次的 key 在第一轮被推迟，只有在第一轮释放不够时才在第二轮释放。

### 磁盘层（冷热分层）

设置了 `disk_path` 之后，每个对象在 Put 之后由一个后台线程写一份到磁盘上，内存里的副本被淘汰时，磁盘上的那份留着。一个 key 因此有三种状态：只在内存里，内存和磁盘上各有一份，只在磁盘上。

```
Put ──► 内存里的副本 ──► 环形队列 ──► 磁盘线程 ──► 桶文件（追加写）
            │ 内存不足，被淘汰
            ▼
       只剩磁盘上的副本 ──Get──► 读回内存（提升），磁盘副本保留
```

内存是热的一端，磁盘是冷的一端，调用方不需要指定对象放在哪一层。

**写入路径**

- **Put 不做 I/O**。Put 只把对象放进一个固定大小的环形队列（65536 项，开启磁盘层时一次分配好），记录由磁盘线程写入。Put 的延迟里因此没有磁盘，只有一次入队。
- **入队之前先预留内存，不加锁**。等待写盘的值必须留在内存里，所以它们的字节数用一个原子计数器预留，上限是内存容量的 25%。超过上限的对象不排队，计入 `kvstore_offload_dropped_total`，它在被淘汰后就没有磁盘副本。这样 Put 永远不会因为磁盘慢而等待，也不会让等待写盘的值占满内存；代价是写入持续快于磁盘时，一部分对象没有磁盘副本。
- **作废记录也交给磁盘线程**。覆盖或删除一个 key 时，它旧的磁盘记录必须作废，否则重启后旧值会回来。作废只是把记录头部的魔数改写 4 个字节，这件事和写记录走同一个队列，并且排在新记录之前。只有队列已满时，才由调用线程同步写。
- **正常关闭时写完队列**。`Store` 析构时，磁盘线程把队列里剩下的记录全部写完才退出。进程被强行杀死时，队列里还没写的对象没有磁盘副本，它们若已从内存淘汰，重启后就是未命中。

**读取路径**

- 读到只在磁盘上的 key 时，调用线程读出记录并校验 CRC，在内存里分配副本、拷入，然后把它作为内存对象发布，这一步称为**提升**。磁盘副本不删，下次再被淘汰时不必重写。
- 提升之后的读与普通读完全相同。读到的值与内存中的值一致，不会出现一半新一半旧的情况。

**一致性**

- 对象表的每个分片里有一个冷索引（key 到磁盘位置的映射），与该分片的对象共用一把锁。
- 覆盖或删除一个 key 时，它的冷条目立即删除。新值写到磁盘之前，这个 key 只存在于内存中；如果它在这段时间被淘汰，读是未命中，而不会读到旧值。
- 一个对象在写盘的过程中被覆盖或删除，磁盘线程写完后发现它已经不是当前的对象，就把刚写的记录作废。只是被淘汰的对象不受影响，仍然得到它的磁盘副本。

**重启恢复**

- 启动时扫描目录下的全部桶文件，重建冷索引。同一个 key 有多条记录时，后写的生效：记录按照 Put 的顺序经过同一个队列到达磁盘，所以文件里的先后顺序就是写入顺序。
- 写到一半的记录（进程在写入时崩溃）被截掉，带作废标记的记录被跳过。
- 只有磁盘上的数据能保留下来，内存里还没有写盘的对象会丢失。

**磁盘空间**

- 记录追加到桶文件里，一个桶写满后封口。记录的格式是 `[头部 20 字节][值][key]`，头部包含魔数、key 和值的长度、CRC-32C 和副本数。磁盘上的每条记录都带 CRC，与 `enable_checksum` 无关，读出时校验。
- 磁盘用量超过高水位（默认 90%）时，按写入顺序淘汰最老的整桶，直到降到低水位（默认 80%）。正在写入的桶不会被淘汰。
- 一条记录被作废后，它占用的空间要到整个桶被淘汰时才回收。因此作废和覆盖频繁时，磁盘层保存的有效数据会少于 `disk_used_bytes`。
- 存储后端本身不保存 key 的索引，只负责按位置读写记录和按桶回收空间；key 的索引在对象表里。这是与 Mooncake Store 的 bucket storage backend 相同的划分方式。

### 传输引擎

`TransferEngine` 只有四个操作：`Write`、`Read`、`WriteBatch`、`ReadBatch`，参数是副本描述符和 `Slice` 列表，值可以是分散在多段内存里的。`LocalTransferEngine` 在进程内拷贝；批量操作的总字节数达到 8 MiB 且配置了多个传输线程时，由线程池并行拷贝。

### 指标

指标在构造时向注册表登记，`/metrics` 输出 Prometheus 文本格式，`/api/stats` 的 `metrics` 字段输出同样的内容（JSON）。包括：Put/Get 的次数与耗时分布（直方图）、命中与未命中、读写的字节数、Remove 的次数、驱逐的次数、扫描和驱逐的对象数与字节数、校验失败数、各类错误的计数、当前的对象数、容量与占用字节数，以及服务端的 HTTP 请求总数。

磁盘层的指标：`kvstore_offload_total` 和 `kvstore_offload_bytes_total`（写到磁盘的对象数和值字节数）、`kvstore_offload_dropped_total`（没有写盘的对象数）、`kvstore_offload_superseded_total`（写盘前已被覆盖而作废的记录数）、`kvstore_offload_pending_objects`（等待写盘的对象数）、`kvstore_get_disk_hits_total`（从磁盘读回的次数）、`kvstore_disk_evicted_objects_total` 和 `kvstore_disk_evicted_bytes_total`（随桶淘汰而丢失的对象数和字节数）、`kvstore_disk_errors_total`（读写失败的次数），以及 `kvstore_disk_objects`、`kvstore_disk_used_bytes`、`kvstore_disk_capacity_bytes` 三个仪表。

## 配置

### `kvstore_server` 的选项

| 选项 | 默认值 | 说明 |
|---|---|---|
| `--port N` | 8080 | HTTP 端口 |
| `--capacity SIZE` | 1GiB | 总内存，平均分给各个 segment |
| `--segments N` | 1 | segment 数量，每个副本各占一个 |
| `--zone-bytes SIZE` | 64MiB | 分配器分区的大小；单个对象不能超过它 |
| `--min-block SIZE` | 64 | 最小分配块；值的大小向上取整到它的 2 的幂倍数 |
| `--lease-ttl-ms N` | 0 | 读操作赋予的租期，0 表示不使用租约 |
| `--eviction-policy NAME` | lru | `lru` 或 `frequency` |
| `--placement NAME` | free-ratio-first | `random`、`free-ratio-first`、`local-first` |
| `--high-watermark R` | 0.9 | 开始驱逐的占用比例 |
| `--low-watermark R` | 0.8 | 停止驱逐的占用比例 |
| `--transfer-threads N` | 4 | 大批量拷贝使用的线程数，1 表示不用线程池 |
| `--checksum` | 关闭 | 写入时记录 CRC-32C，读取时校验 |
| `--no-huge-pages` | 关闭 | 不申请 2 MiB 大页；申请不到时自动退回普通页 |
| `--disk-path DIR` | 关闭 | 磁盘层的目录，不存在时创建。设置后每个对象在后台写一份到磁盘 |
| `--disk-capacity SIZE` | 16GiB | 磁盘层可用的字节数，超过高水位后按桶淘汰 |
| `--bucket-bytes SIZE` | 64MiB | 一个桶文件的大小。越大则打开的文件越少，淘汰越粗 |
| `--disk-high-watermark RATIO` | 0.9 | 磁盘层开始淘汰的占用比例 |
| `--disk-low-watermark RATIO` | 0.8 | 磁盘层停止淘汰的占用比例 |

`SIZE` 可以写字节数，也可以带 `K`、`M`、`G`、`T` 后缀（`KiB`、`MiB` 等都可以），按 2 的幂计算。

通过 C++ 使用时，这些选项是 `kvstore::StoreOptions` 的字段，含义相同。另外有两个只在 `StoreOptions` 里提供的字段：`table_shard_count`（对象表分片数，默认 1024，须为 2 的幂且不为 0）和 `eviction_interval`（后台检查间隔，默认 100 ms）。

**创建时的检查**：容量为 0、低水位不低于高水位、分片数为 0，或者单个 segment 的容量小于 16 字节时，`Store::Create` 失败并说明原因。低水位必须严格低于高水位，否则后台驱逐无法判断何时停止。设置了 `disk_path` 时，磁盘容量和桶大小必须大于 0，磁盘水位必须满足 0 < 低 < 高 ≤ 1，目录必须能创建或本来就是目录，否则同样创建失败。

## HTTP 接口

| 方法与路径 | 说明 |
|---|---|
| `GET /` | 控制台页面 |
| `GET /api/stats` | 配置、占用、命中率和指标 |
| `GET /api/objects?prefix=&limit=` | 对象列表，按 key 排序，默认最多 200 个 |
| `PUT /api/kv/<key>` | 写入，请求体是值 |
| `GET /api/kv/<key>` | 读取，响应体是值 |
| `DELETE /api/kv/<key>` | 删除 |
| `POST /api/evict` | 请求体是要释放的字节数，返回释放的结果 |
| `GET /metrics` | Prometheus 文本格式 |

错误码：键不存在 404，对象被钉住 409，内存不足 507，参数错误或 segment 不够 400，对象大于分区或缓冲区太小 413，校验和不符或磁盘读写失败 500。

`/api/stats` 里的磁盘层字段：`disk_objects`（磁盘上有副本的 key 数）、`disk_used_bytes`、`disk_capacity_bytes`、`disk_hits`（从磁盘读回的次数）、`disk_evicted_objects`（随桶淘汰而丢失的对象数）和 `offload_pending`（等待写盘的对象数）。磁盘层关闭时，前四项为 0。

## C++ 接口

| 操作 | 说明 |
|---|---|
| `Put(key, value, options)` | 覆盖已有的值 |
| `BatchPut(requests)` | 逐个写入，结果按请求顺序返回，一个失败不影响其余的 |
| `Get(key)` | 返回值的一份拷贝 |
| `GetInto(key, buffer)` | 拷进调用方的缓冲区，没有中间拷贝；缓冲区太小时返回 `kBufferTooSmall` |
| `GetView(key)` | 返回指向存储内值的视图，不拷贝 |
| `BatchGet(requests)` | 批量读取到各自的缓冲区 |
| `Remove` / `RemoveByPrefix` / `RemoveAll` | 删除；被钉住的对象不会被删除 |
| `Touch(key)` | 刷新 LRU 位置和租约，不读值 |
| `SetHardPin(key, pinned)` | 钉住或解除钉住 |
| `Query(key)` / `Read(replica, slices)` | 读的两半：查询副本位置，再从指定的副本读 |
| `List(prefix, limit)` | 按 key 排序的对象信息列表；`ObjectInfo::in_memory` 和 `on_disk` 说明对象在哪一层 |
| `Stats()` / `metrics()` | 统计快照与指标注册表 |
| `EvictBytes(bytes)` | 立即驱逐 |

值的上限是一个分区的大小（默认 64 MiB），同时不能超过 4 GiB。空 key 返回 `kInvalidArgument`。开启磁盘层后，磁盘读写失败返回 `kIoError`；这类失败不会被忽略，也不会让进程崩溃。

## 控制台

`GET /` 返回一个单页控制台，每两秒刷新一次：

- **概览**：容量、已用内存、对象数、命中率、驱逐数量。
- **磁盘层**：已用容量、磁盘上的对象数、磁盘命中次数；未开启时显示"关闭"。
- **操作表格**：按键写入、读取、删除。
- **对象表**：key、大小、副本数、存活时间、距上次访问的时间、是否被钉住，以及对象在内存、磁盘还是两处都有。
- **Segment 表**：每个 segment 的容量、已用、最大可用块、单对象上限、是否使用大页。
- **配置**：当前生效的全部参数。

页面由服务端直接提供（`/`、`/app.js`、`/style.css`），不需要额外的静态文件服务。

## 性能测试

### 方法

`scripts/bench.sh` 运行下表的全部场景，每个场景先由全部线程把工作集写入，再运行 3 秒，读写各占一半，key 在工作集内均匀随机选取：

```bash
scripts/bench.sh build 3
```

`kvstore_bench` 也可以单独运行，加 `--json` 输出一行 JSON，`scripts/bench_report.py` 把它转成表格的一行。与磁盘层有关的参数是 `--disk-path DIR`（开启磁盘层，写到 DIR 下）、`--disk-capacity SIZE` 和 `--cold-reads`（每个 key 先写盘，清空内存后各读一次）。例如：

```bash
./build/bin/kvstore_bench --threads 4 --value-size 1024 --keys 500000 --seconds 3 \
    --disk-path /tmp/kvstore-bench
```

**测试环境**：AMD EPYC 9754（KVM 虚拟机），GCC 12.3，`-O3`。容器有 64 个逻辑 CPU，但 cgroup 限额为 16 个 CPU，所以线程数最多测到 16。存储为 1 GiB，工作集约 600 MB，全部命中，没有发生驱逐和错误。磁盘层写的是本机的临时目录。默认配置：1 个 segment、单副本、LRU、`free-ratio-first`。延迟是单次操作的 p50 和 p99，批量场景的延迟是每次批量调用的延迟。

### 结果

| 场景 | 说明 |
|---|---|
| `value` | 128 B 到 256 KiB 四种值大小，1 到 16 个线程 |
| `put-only` / `get-only` | 只写或只读 |
| `batch` | 每次 `BatchPut` / `BatchGet` 调用包含 16 或 64 个 key |
| `checksum` | 开启 CRC-32C |
| `replicas=2x` | 每个对象两个副本，两个 segment |
| `segments` | 4 个 segment |
| `frequency` | 频率驱逐策略 |

| 场景 | 值 | 线程 | 总 ops/s | put ops/s | put MB/s | put p50/p99 µs | get ops/s | get MB/s | get p50/p99 µs | 命中率 | 驱逐 | 错误 |
|---|---|---:|---:|---:|---:|---|---:|---:|---|---:|---:|---:|
| value | 128 B | 1 | 485,065 | 242,737 | 30 | 1.9 / 2.9 | 242,328 | 30 | 1.4 / 2.2 | 100.0% | 0 | 0 |
| value | 128 B | 4 | 1,290,273 | 644,295 | 79 | 3.3 / 4.8 | 645,978 | 79 | 2.0 / 3.0 | 100.0% | 0 | 0 |
| value | 128 B | 8 | 2,186,949 | 1,093,060 | 133 | 4.1 / 6.0 | 1,093,889 | 134 | 2.3 / 3.4 | 100.0% | 0 | 0 |
| value | 128 B | 16 | 3,599,168 | 1,799,926 | 220 | 5.3 / 7.7 | 1,799,241 | 220 | 2.7 / 4.0 | 100.0% | 0 | 0 |
| value | 1 KiB | 1 | 444,855 | 222,707 | 218 | 2.1 / 3.0 | 222,148 | 217 | 1.6 / 2.3 | 100.0% | 0 | 0 |
| value | 1 KiB | 4 | 1,098,799 | 548,699 | 536 | 4.1 / 6.2 | 550,101 | 537 | 2.3 / 3.2 | 100.0% | 0 | 0 |
| value | 1 KiB | 8 | 2,081,781 | 1,040,668 | 1,016 | 4.4 / 6.4 | 1,041,114 | 1,017 | 2.4 / 3.5 | 100.0% | 0 | 0 |
| value | 1 KiB | 16 | 3,425,360 | 1,713,048 | 1,673 | 5.6 / 8.1 | 1,712,313 | 1,672 | 2.8 / 4.1 | 100.0% | 0 | 0 |
| value | 16 KiB | 1 | 300,725 | 150,615 | 2,353 | 3.2 / 4.3 | 150,111 | 2,346 | 2.6 / 3.5 | 100.0% | 0 | 0 |
| value | 16 KiB | 4 | 821,094 | 410,102 | 6,408 | 5.3 / 11.7 | 410,992 | 6,422 | 3.3 / 4.5 | 100.0% | 0 | 0 |
| value | 16 KiB | 8 | 1,567,898 | 783,776 | 12,246 | 5.7 / 12.4 | 784,122 | 12,252 | 3.5 / 4.7 | 100.0% | 0 | 0 |
| value | 16 KiB | 16 | 2,800,591 | 1,400,680 | 21,886 | 6.6 / 13.4 | 1,399,911 | 21,874 | 3.8 / 5.3 | 100.0% | 0 | 0 |
| value | 256 KiB | 1 | 42,190 | 21,134 | 5,284 | 29.1 / 41.5 | 21,056 | 5,264 | 17.2 / 28.4 | 100.0% | 0 | 0 |
| value | 256 KiB | 4 | 164,884 | 82,423 | 20,606 | 22.3 / 123.8 | 82,461 | 20,615 | 18.2 / 30.5 | 100.0% | 0 | 0 |
| value | 256 KiB | 8 | 307,314 | 153,971 | 38,493 | 24.6 / 132.8 | 153,342 | 38,336 | 19.6 / 37.2 | 100.0% | 0 | 0 |
| value | 256 KiB | 16 | 496,603 | 248,655 | 62,164 | 31.1 / 148.2 | 247,948 | 61,987 | 24.4 / 47.8 | 100.0% | 0 | 0 |
| put-only | 1 KiB | 16 | 2,276,280 | 2,276,280 | 2,223 | 6.5 / 9.4 | 0 | 0 | 0.0 / 0.0 | 0.0% | 0 | 0 |
| get-only | 1 KiB | 16 | 5,894,544 | 0 | 0 | 0.0 / 0.0 | 5,894,544 | 5,756 | 2.3 / 3.3 | 100.0% | 0 | 0 |
| batch=16 | 1 KiB | 16 | 3,648,301 | 1,826,177 | 1,783 | 91.2 / 111.1 | 1,822,124 | 1,779 | 45.5 / 58.4 | 100.0% | 0 | 0 |
| batch=64 | 1 KiB | 16 | 3,705,152 | 1,862,101 | 1,818 | 357.6 / 420.2 | 1,843,051 | 1,800 | 182.7 / 204.6 | 100.0% | 0 | 0 |
| checksum | 16 KiB | 16 | 2,174,121 | 1,087,403 | 16,991 | 8.0 / 15.1 | 1,086,718 | 16,980 | 5.6 / 7.1 | 100.0% | 0 | 0 |
| replicas=2x | 1 KiB | 16 | 3,096,171 | 1,548,358 | 1,512 | 6.7 / 10.7 | 1,547,813 | 1,512 | 2.7 / 3.9 | 100.0% | 0 | 0 |
| segments | 1 KiB | 16 | 3,288,730 | 1,644,681 | 1,606 | 6.0 / 8.9 | 1,644,049 | 1,606 | 2.8 / 4.1 | 100.0% | 0 | 0 |
| frequency | 1 KiB | 16 | 3,215,927 | 1,608,212 | 1,570 | 5.6 / 8.1 | 1,607,715 | 1,570 | 3.5 / 5.0 | 100.0% | 0 | 0 |

磁盘层（与上表中 1 KiB 的 `value` 行参数相同，另外用 `--disk-path` 开启磁盘层）：

| 场景 | 值 | 线程 | 总 ops/s | put p50/p99 µs | get p50/p99 µs | 命中率 | 写入磁盘 | 未写磁盘 | 磁盘读 | 磁盘驱逐 | 错误 |
|---|---|---:|---:|---|---|---:|---:|---:|---:|---:|---:|
| disk | 1 KiB | 1 | 331,908 | 3.2 / 12.3 | 1.6 / 2.4 | 100.0% | 371,858 | 64,501 | 0 | 0 | 0 |
| disk | 1 KiB | 4 | 972,784 | 4.6 / 15.6 | 2.1 / 3.1 | 100.0% | 337,571 | 961,165 | 0 | 0 | 0 |
| disk | 1 KiB | 16 | 2,384,357 | 7.6 / 34.9 | 2.6 / 3.9 | 100.0% | 257,911 | 2,997,616 | 0 | 0 | 0 |
| cold-read | 1 KiB | 1 | 410,217 | 0.0 / 0.0 | 2.3 / 3.8 | 100.0% | 0 | 0 | 400,000 | 0 | 0 |
| cold-read | 1 KiB | 4 | 695,428 | 0.0 / 0.0 | 5.2 / 9.6 | 100.0% | 0 | 0 | 400,000 | 0 | 0 |
| cold-read | 1 KiB | 16 | 2,002,715 | 0.0 / 0.0 | 7.2 / 14.5 | 100.0% | 0 | 0 | 400,000 | 0 | 0 |

`disk` 场景中每个对象在后台写一份到磁盘。"写入磁盘"是测量期间写完的记录数，"未写磁盘"是没有排进队列的 put 数，见下面"磁盘层的开销"。`cold-read` 场景先把 40 万个 key 逐个写到磁盘并清空内存，再把每个 key 读一次，所以 40 万次读全部由磁盘读回；它不以 3 秒为时长，而是读完即止。

### 解读

- **吞吐随线程数增长**：1 KiB 的值从单线程的 44 万 ops/s 增长到 16 线程的 343 万 ops/s，p99 延迟保持在 8.1 µs 以内。
- **读取比写入便宜**：只读时 16 线程达到 589 万 ops/s，约为只写时（228 万）的 2.6 倍。读取是查表加一次拷贝；写入还要分配内存、把值拷进副本、发布新的元数据。
- **大值受内存带宽限制**：256 KiB 的值在 16 线程时读写合计约 124 GB/s，从 8 个线程到 16 个线程总吞吐只提高了约 60%。
- **批量的收益有限**：每次调用包含 16 个 key 时总吞吐比单个操作高约 6%，包含 64 个时高约 8%，均摊到每个操作的延迟与单个操作相近。单个操作本身的开销已经很小，批量省下的只是调用层面的开销。
- **校验和有成本**：开启 CRC-32C 后，16 KiB 值的吞吐比不开启时低约 22%，因为每次写入和读取都要把整个值再计算一遍。
- **副本有成本，多个 segment 没有**：两个副本时每个值要分配两次、拷贝两次，总吞吐下降约 10%；4 个 segment 与默认的单 segment 相差约 4%，在下面给出的噪声范围之内。
- **频率策略与 LRU 相近**：频率策略在读路径上多一次 Count-Min Sketch 更新，总吞吐低约 6%。

噪声水平：加入磁盘层之后，在同一台机器上把完整矩阵连续运行了两遍，各场景吞吐差异的中位数为 1.4%，90% 的场景在 4.3% 以内，最大为 9.6%（256 KiB、4 个线程）。上表取第一遍的结果，比较配置之间的差异时应以这个幅度为噪声下限。相隔较久的两次测量之间的差异更大：此前一次测量得到的 1 KiB、16 线程为 404 万 ops/s，比这次高 18%，而两次测量之间 Put 路径的改动，在关闭磁盘层时只是几个不成立的判断。

### 磁盘层的开销

`disk` 与 1 KiB 的 `value` 行相比：

| 线程 | 关闭磁盘层 ops/s | 开启磁盘层 ops/s | 总吞吐变化 | put p50 / p99 µs（关闭 → 开启） | get p50 / p99 µs（关闭 → 开启） | 磁盘线程每秒写入的记录 | 没有磁盘副本的 put |
|---:|---:|---:|---:|---|---|---:|---:|
| 1 | 444,855 | 331,908 | −25% | 2.1 / 3.0 → 3.2 / 12.3 | 1.6 / 2.3 → 1.6 / 2.4 | 124,000 | 15% |
| 4 | 1,098,799 | 972,784 | −12% | 4.1 / 6.2 → 4.6 / 15.6 | 2.3 / 3.2 → 2.1 / 3.1 | 113,000 | 74% |
| 16 | 3,425,360 | 2,384,357 | −30% | 5.6 / 8.1 → 7.6 / 34.9 | 2.8 / 4.1 → 2.6 / 3.9 | 86,000 | 92% |

- **Put 不等磁盘，读的延迟不受影响。** 用 `strace` 跟踪一个开启磁盘层的运行（40 万次 put），写盘的 `pwrite` 全部来自磁盘线程，客户端线程一次都没有。读的 p50 和 p99 与关闭磁盘层时相差不到 0.3 µs。
- **代价在 Put 上。** Put 的 p50 增加约 1 到 2 µs，来自入队和为等待写盘的值预留内存。p99 上升到 12 到 35 µs，这部分开销没有再往下拆分到具体的原因。
- **磁盘线程是瓶颈，跟不上时丢弃。** 这台机器上磁盘线程每秒写 86,000 到 124,000 条记录，每条约 1 KiB；每条记录要写三次（头部、值、key）并计算 CRC。Put 的速度是它的 1.8 到 20 倍，多出的 put 没有磁盘副本：单线程时约 15%，16 线程时约 92%。这样的对象被淘汰后读不回来。写入速度持续高于磁盘时，需要降低 put 的并发，或者接受只有一部分对象有磁盘副本。
- **从磁盘读回。** `cold-read` 场景中，单线程每秒读回 410,000 个对象，p50 为 2.3 µs，p99 为 3.8 µs；16 线程每秒 200 万个，p50 为 7.2 µs。一次读回包括一次 `pread`、CRC 校验、在内存中分配副本和一次拷贝。
- **这些数字不代表物理磁盘。** 记录写入后不久就被读回，数据在操作系统的页缓存里，没有测到磁盘的寻道时间。写盘没有调用 `fsync`，所以写的是页缓存。
- **多线程读回时的分配器开销。** 被读回的对象都是新插入的，堆随之增长。用 `strace` 跟踪两个线程的 `cold-read` 运行（40 万个 key），读取阶段其中一个线程调用了 22,569 次 `mprotect`，另一个一次也没有：glibc 为非主线程的分配区按页增长，每次增长都要 `mprotect`，它独占进程的 mmap 锁。所以 2 个线程读回的吞吐（39 万 ops/s）与 1 个线程（41 万）相近，线程更多以后才继续上升。这是 glibc 在堆持续增长时的行为，与磁盘层无关；上表的混合读写场景里对象被反复覆盖，堆不增长，没有出现这个现象。

### 分区分配器带来的变化

只写、1 KiB 的值、500,000 个 key、1 GiB 的单个 segment，对比引入分区和线程亲和前后的 Put 吞吐：

| 线程 | 改前 put ops/s | 改后 put ops/s |
|---:|---:|---:|
| 1 | 426,000 | 411,000 |
| 4 | — | 928,000 |
| 8 | 630,000 | 1,794,000 |
| 16 | — | 2,276,000 |

改前整个 segment 只有一把分配器锁，所有线程的写入都排在它上面，吞吐从 1 个线程到 8 个线程只提高了约 50%。改后每个线程有自己的起始分区，8 个线程时提高到了单线程的 4.4 倍。

改后的数字来自最终的代码：1、4、8 个线程各运行 3 次取中位数，16 个线程取自上面的 `put-only` 行。改前的数字是开发过程中用同样的参数做的单次测量，当时还没有把 Put 的统计单独拿出来，因此只用于说明趋势。单线程比改前略慢，是因为每次分配多了一层分区查找。

## 扩展为分布式

把 kvstore 扩展到多台机器时，每一层都有一个明确的替换点：

1. **`Segment`**：每个节点的 segment 注册到一个全局的目录里，`SegmentRegistry` 从目录读取所有节点的 segment，`SegmentState::host_id` 填真实的机器标识。上层的放置、分配和查询代码不变。
2. **`TransferEngine`**：用 RDMA 或 TCP 实现 `Write`、`Read` 以及批量操作，`ReplicaDescriptor` 里的 `segment_id` 用来查出对端的地址，`offset` 是对端的偏移。`Query` 和 `Read` 已经分开，客户端可以自己完成 `Read`，不必经过服务端。
3. **`ObjectTable`**：按 key 分片到各个节点，或者交给一个元数据服务。接口上的操作是按 key 的查找、插入、删除和按前缀的列举。
4. **`Evictor`**：每个节点对自己的 segment 运行同一套逻辑。释放远端节点上的副本时，通过 `ReplicaDescriptor` 向该节点发起释放请求。
5. **`Store`**：对外接口不变。`PutOptions::replica_count` 的语义也已经是"写到多少个不同的 segment"。
6. **`StorageBackend`**：接口是追加一条记录、按位置读出、作废一条记录和按容量回收，桶文件放在本地目录。把桶文件放到共享文件系统、远端节点或对象存储上时，上层的冷索引、磁盘线程和提升逻辑都不用改。

## 测试与代码规范

```bash
./build/bin/kvstore_tests
```

66 个单元测试，覆盖分配器（取整、分裂、合并、分区隔离、多线程）、三种放置策略、对象表、租约与驱逐的顺序、钉住、校验和、批量的顺序、多线程读写、HTTP 服务端、磁盘后端（记录格式、整桶淘汰、重启恢复、损坏检测），以及冷热分层（淘汰后从磁盘读回、覆盖和删除后不返回旧值、磁盘写满、重启恢复、并发读写一致性、关闭时写完队列）。测试里等待状态变化一律用带超时的轮询，没有固定时长的休眠。

代码使用 `.clang-format`（基于 Google 风格）和 `.clang-tidy` 检查，编译时开启 `-Wall -Wextra -Wpedantic -Wshadow`。`.clang-tidy` 的注释里说明了被关掉的检查和原因。

## 已知限制

- 单个对象不能大于一个分区（默认 64 MiB）。更大的对象需要调大 `--zone-bytes`，分区越大，线程之间争用同一把锁的机会越多。
- 内存里的数据不持久：没有写前日志，也没有 `fsync`。进程正常关闭时，队列里等待写盘的对象会被写完；被强行杀死时，它们还没有磁盘副本，若已从内存淘汰，重启后就是未命中。
- 磁盘层不保证每个对象都有磁盘副本。Put 的速度快于磁盘线程、等待写盘的字节数超过内存容量的 25%、或者队列里已有 65536 项时，这个对象不写盘，只计入 `kvstore_offload_dropped_total`。
- 作废一条记录不会回收它的空间，空间要到整个桶被淘汰时才回收。磁盘层按桶淘汰，与 key 的冷热无关：磁盘写满时，最老的桶里即使有后来被读过的数据也会丢失。
- 正在写入的桶不会被淘汰，所以磁盘用量可以超过 `disk_capacity`，最多超出一桶（默认 64 MiB）。打开的文件描述符数约为磁盘容量除以桶大小，默认是 256 个。
- 作废标记由磁盘线程异步写入。进程在标记写入之前崩溃，重启后可能读到已经被覆盖或删除的旧值。受影响的只有崩溃时队列里还没处理到的 key；正常的关闭会先写完队列。
- `Touch` 和 `SetHardPin` 只作用于内存里的对象，对只在磁盘上的 key 返回 false。
- 内存不足时没有写入排队：Put 同步驱逐一次并重试，仍没有可释放的对象时返回 `kNoMemory`。
- 没有加密和访问控制，HTTP 服务端应只在可信的网络里使用。
- 控制台和 benchmark 的结果依赖机器和配置，上面的数字是在 16 个 CPU 的限额下测得的。控制台的磁盘层显示只核对过 `/api/stats` 返回的字段，没有在浏览器里验证过。
