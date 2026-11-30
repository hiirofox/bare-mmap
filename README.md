# bare-mmap

本项目的全部工作，包括方案设计、代码实现、模拟器、测试验证和文档编写，均由 ChatGPT 完成。仓库提交使用维护者的 GitHub 个人账号。

## 项目简介

bare-mmap 是一个面向裸机环境、独立于硬件平台的只读内存映射库，旨在解决物理内存有限而数据源容量较大的问题。

它将文件或其他存储数据源映射到连续的虚拟地址空间，使应用程序能够像访问普通内存一样，通过指针直接访问数据。底层按需加载页面，在有限的物理内存中建立缓存，并在必要时淘汰旧页面。异步预读机制可以利用 CPU 执行应用代码的时间提前搬运数据，减少阻塞式缺页等待。

核心算法采用 freestanding C11 实现，不依赖操作系统、RTOS、线程库、文件系统、堆分配器或特定 CPU 架构。与硬件相关的操作通过少量 HAL 接口实现。

### 适用场景

- 访问远大于可用 RAM 的只读资源，例如大型查找表、模型权重、地图、多媒体资源和其他数据集。
- 将原本依赖连续内存和指针访问的算法移植到内存受限的嵌入式平台。
- 存在访问局部性、顺序访问或多路交错读取特征，能够利用异步预读的应用。
- 具有 MMU 和有限 RAM，并通过 SD 卡、eMMC 或其他存储控制器访问大容量数据的裸机系统。

数据源不必是文件，也可以是裸分区或其他稳定的逻辑字节流。物理存储布局不要求连续，文件系统的簇链或其他离散存储区间由平台驱动负责解析。

## 核心算法

核心将固定容量的物理缓存划分为若干窗口，每个窗口包含 1–64 个页面。缓存元数据只跟踪驻留窗口，不需要为数据源的每个逻辑页面分配元数据。缓存淘汰依据最近缺页时间，而非能够观察每次访问的严格 LRU。

支持三种加载策略：

| 策略 | 行为 |
| --- | --- |
| `BAREMMAP_DEMAND` | 仅加载发生缺页的页面。 |
| `BAREMMAP_FORWARD` | 优先加载缺页页面，再异步预读当前窗口内后续页面。 |
| `BAREMMAP_ADAPTIVE` | 观察到同一窗口内相邻递增的缺页后，才启动向前预读。 |

当新的缺页与后台预读发生冲突时，核心可以取消当前后台 DMA，优先处理紧急缺页，随后重新发起被取消的传输。此前已确认完成的数据和页面映射保持有效，仅重读未确认完成的当前区间。因此硬件不需要具备保存 DMA 现场及恢复传输的能力。

每次 DMA 请求均受数据源物理连续区间限制。只有完整有效的数据到达物理内存后，核心才建立相应的页面映射。

当前版本是只读、单核、单 DMA 引擎、单数据源及单映射原型，不支持写回、多映射、解除整个映射、嵌套缺页或可恢复的 I/O 错误处理。缺页处理需要等待数据就绪，不提供硬实时保证。

## 硬件平台要求

bare-mmap 不需要完整的操作系统式虚拟内存子系统，但硬件及 HAL 必须具备以下能力：

| 资源 | 最低要求 |
| --- | --- |
| MMU | 支持页粒度的虚拟地址到物理地址映射及解除映射；普通数据访存能够触发缺页异常，异常处理后可以重试原指令；能够维护 TLB 和只读页面权限。 |
| 物理内存 | 提供一块页对齐的连续物理缓存池，并为页表、核心元数据、DMA 描述符和应用程序预留空间。 |
| 存储及 DMA | 具备一个可异步启动、报告完成或错误、能够安全取消的存储到 RAM 传输引擎。可以使用存储控制器内置 DMA，不要求通用 DMAC。 |
| 异常及同步 | 能够串行化核心状态更新与 DMA 完成回调；缺页等待期间释放锁后，DMA 完成事件必须能够得到处理。 |
| Cache 一致性 | 能够通过 Cache 维护及内存屏障保证 DMA 写入的数据在映射建立前对 CPU 可见，并保证旧映射和旧传输不会影响复用后的物理页。 |
| 存储地址转换 | 能够将逻辑字节偏移转换为存储源地址及其剩余连续长度，例如利用文件系统的 extent 表或簇链映射表。 |

平台不必已经提供完整的 MMU HAL 或异步存储 HAL，只要硬件寄存器和异常机制足以实现上述契约，就可以编写对应的驱动。

仅具有 MPU、而不具备等效地址重映射与可恢复缺页能力的 MCU，无法直接实现本项目所提供的透明指针访问。仅有阻塞式存储读取接口，也不足以直接满足当前的异步 DMA 契约。

## 如何对接

### HAL 接口

移植时实现 [mmap_driver_emu.h](bare-mmap/mmap_driver_emu.h) 中声明的八个底层接口：

```c
void driver_lock(void);
void driver_unlock(void);
mmap_paddr_t driver_pmemalloc(size_t size);
void driver_mmu_map(mmap_paddr_t paddr, mmap_vaddr_t vaddr, size_t len);
void driver_mmu_unmap(mmap_paddr_t paddr, mmap_vaddr_t vaddr, size_t len);
mmap_dma_id_t driver_dma_start(mmap_paddr_t src, mmap_paddr_t dst, size_t len);
void driver_dma_kill(mmap_dma_id_t id);
mmap_extent_t driver_offset2paddr(size_t offset);
```

核心提供两个回调，由平台的缺页异常处理及 DMA 完成路径调用：

```c
void page_fault(mmap_vaddr_t vaddr);
void dma_done(mmap_dma_id_t id, mmap_dma_status_t status);
```

主要接口约定：

- `driver_lock/unlock`：支持嵌套临界区，保护核心状态并延迟完成回调，但不能阻止硬件 DMA 搬运。
- `driver_pmemalloc`：分配连续物理缓存池，由核心自行管理缓存页的复用。
- `driver_mmu_map/unmap`：按页建立或解除映射，返回前保证映射及 TLB 状态生效。
- `driver_offset2paddr`：返回逻辑偏移对应的存储源地址及连续长度，不跨越物理间隙或数据源末尾。源地址可以是驱动定义的存储地址或不透明标识，不必是 CPU 可直接访问的总线地址。
- `driver_dma_start`：异步启动传输，返回非零任务 ID；不能在函数内部同步派发完成回调。
- `driver_dma_kill`：同步取消传输，返回后旧任务不得继续写入目标内存，也不得再派发对应 ID 的完成回调，包括尚未派发的完成事件。
- `dma_done`：报告传输状态，成功时须保证目标数据已经对 CPU 可见。失败数据不得映射为有效页面。
- `page_fault`：处理映射区域内的读缺页，建立有效映射后重试原访存指令；其他异常仍由平台处理。

完整约定见 [HAL Emulator 文档](hal_emulator/README.md) 和 [核心算法文档](bare-mmap/README.md)。

### 应用层接入

1. 初始化存储设备，绑定只读数据源，准备逻辑偏移到存储连续区间的转换机制。
2. 预留物理缓存池和一段尚未建立映射的虚拟地址空间，虚拟区间需要覆盖请求范围并按页对齐。
3. 编译 `bare-mmap/baremmap.c`，链接目标平台的驱动实现，而不是模拟器驱动。根据硬件页大小设置 `BARE_MMAP_PAGE_SIZE`，根据缓存窗口数量和元数据预算设置 `BAREMMAP_MAX_SLOTS`。
4. 调用 `baremmap_init` 初始化核心，再调用 `baremmap_mmap` 创建逻辑映射。确保地址转换和缺页处理机制已启用后，再访问返回的指针。

以下为完成平台初始化后的应用层示例：

```c
#define BAREMMAP_NO_SHORT_NAMES
#include "baremmap.h"

const uint8_t *map_source(mmap_vaddr_t base, size_t virtual_size,
                          size_t length, size_t cache_bytes)
{
    baremmap_config_t cfg = {
        .virtual_base = base,
        .virtual_size = virtual_size,
        .cache_bytes = cache_bytes,
        .window_pages = 16,
        .policy = BAREMMAP_ADAPTIVE
    };

    if (!baremmap_init(&cfg)) return NULL;
    return (const uint8_t *)baremmap_mmap(0, length);
}
```

其中 `virtual_size` 为已预留的页对齐虚拟区间长度，`length` 为实际映射的数据长度，物理缓存至少应容纳两个窗口。数据源及其物理存储布局在整个映射生命周期内必须保持稳定。映射容量仍受目标平台的虚拟地址空间和地址类型限制。

仓库包含一个 [全志 F101S3/C907 驱动实现](bare-mmap/README_F101.md)，采用 Sv32、MPRV、FatFs 簇链映射和 SDMMC IDMAC。该实现已通过基于 SDK 声明桩的 RV32 编译及部分链接检查，尚未通过完整 SDK 构建及实机验证。

## HAL Emulator 与测试

[HAL Emulator](hal_emulator/) 使用 C++17 实现，可在宿主机上模拟页面映射、缺页异常、有限物理内存、离散存储区间、异步 DMA 和传输取消。

模拟器支持内存数据源、确定性生成数据源及真实文件数据源，并对 HAL 接口契约进行检查。它不依赖目标硬件，也不模拟具体 CPU 指令或 SoC；模拟地址必须通过模拟器提供的读取接口访问，不能作为宿主机指针直接解引用。

测试覆盖数据逐字节校验、离散区间读取、非对齐映射、跨页访问、缓存淘汰、文件末尾不完整页面、DMA 取消与完成事件的竞态、已完成区间保留、过期回调及错误传输处理。已有多种页面大小、重复运行及 ASan/UBSan 验证记录。

### 构建与运行

在仓库根目录执行，需安装 CMake 和支持 C11/C++17 的编译工具链：

```sh
cmake -S bare-mmap -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --config Release
ctest --test-dir build -C Release --output-on-failure
```

在 Linux 单配置构建环境下，可运行 `build/mmap_test` 进行带节拍的负载测试，附加 `--unpaced` 进行连续访问测试，或附加 `--check` 仅进行正确性测试。

测试程序会创建一个逻辑大小为 3 GiB 的文件。在已测试的 Linux 文件系统中使用稀疏文件，不支持稀疏文件的环境可能需要完整的磁盘空间。

### 测试结果及意义

记录的基准测试使用 3 GiB 数据源、16 MiB 模拟物理 RAM、12 MiB 数据缓存、4 KiB 页面、非均匀离散存储区间和 32 路交错读取。三种策略均执行相同的 52,689 次页面访问。DMA 模型带宽为 200 MB/s，单次启动延迟为 30 µs。

带节拍负载的实测记录：

| 策略 | 缺页次数 | 页面命中率 | DMA 启动 | DMA 取消 | 搬运量 (MiB) | 模型服务时间 (ms) | P95 读取块耗时 (µs) |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| Demand | 3,323 | 93.69% | 3,323 | 0 | 12.980 | 167.745 | 678.068 |
| Forward | 256 | 99.51% | 792 | 161 | 16.307 | 107.440 | 132.639 |
| Adaptive | 512 | 99.03% | 997 | 110 | 16.294 | 114.875 | 269.103 |

这些结果验证了核心能够在有限缓存中正确访问远大于物理内存的逻辑数据源。在具有访问局部性、且相邻读取之间存在可供后台 DMA 利用的时间时，预读可以显著减少缺页次数与读取等待时间。三种策略在此次测试中采用不同的窗口配置，因此结果也包含缓存组织方式的影响。

预读并不总是有利。在无节拍的连续访问测试中，Demand、Forward、Adaptive 的模型服务时间分别为 167.745 ms、238.245 ms 和 244.199 ms。频繁取消及重新搬运会消耗额外带宽，因此应结合实际负载和存储特性选择加载策略。

以上是宿主机模拟结果，不是目标硬件性能测量。模拟物理 RAM 未计入核心元数据和真实页表开销；传输模型未计入真实存储协议的取消延迟、Cache/TLB 开销及应用计算负载，实际耗时也受宿主机调度影响。这些结果用于验证算法正确性、分析不同策略的权衡，而不是预测某款芯片的吞吐率或保证最坏情况下的实时性能。

原始记录：[带节拍测试](bare-mmap/benchmark_paced.txt)、[连续访问测试](bare-mmap/benchmark_unpaced.txt)。其他验证脚本和日志见 [validation/](validation/)。

## 仓库结构

| 目录 | 内容 |
| --- | --- |
| [bare-mmap/](bare-mmap/) | 平台无关 C 核心、模拟器驱动、F101S3 驱动及基准测试。 |
| [hal_emulator/](hal_emulator/) | 宿主机 HAL 模拟器及独立契约测试。 |
| [validation/](validation/) | 确定性核心测试及 RV32 声明桩编译检查。 |
