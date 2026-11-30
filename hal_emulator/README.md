# bare-mmap HAL Emulator — dma_kill

面向裸机 mmap 核心算法的宿主机模拟器与契约检查器。使用 C++17 标准库，不使用 Windows 页表、驱动、异常处理等底层接口。不包含 mmap、缓存置换、预读取或 DMA 调度策略。测试程序中的回调仅用于验证 HAL，不是通用 mmap 实现。

## 文件

- `hal.h`：平台无关的 8 个 HAL 函数、回调类型、地址类型及编译期页大小。
- `hal_sim.h`：宿主机专用配置、初始化、访问和统计接口。
- `hal_sim.cpp`：全部 HAL 函数的模拟实现、DMA 工作线程及完成回调派发线程。
- `hal_smoke.cpp`：HAL 契约与数据正确性测试；不要链接到自己的 mmap 工程中。
- `CMakeLists.txt`：独立构建或通过 add_subdirectory 接入。

## Windows 构建

在 Visual Studio Developer Command Prompt 中：

```bat
cl /std:c++17 /EHsc /O2 hal_sim.cpp hal_smoke.cpp /Fe:hal_smoke.exe
hal_smoke.exe
```

或使用 CMake：

```bat
cmake -S . -B build
cmake --build build --config Release
ctest --test-dir build -C Release --output-on-failure
```

自定义页大小：

```bat
cmake -S . -B build16k -DBARE_MMAP_PAGE_SIZE=16384
cmake --build build16k --config Release
ctest --test-dir build16k -C Release --output-on-failure
```

`BARE_MMAP_PAGE_SIZE` 是平台静态参数，默认 4096，要求为 2 的幂。核心与 HAL 必须用同一编译值。直接使用 cl 时可加 `/DBARE_MMAP_PAGE_SIZE=16384`。

MSVC 无通用 GCC-style weak 语义，因此这里提供普通外部函数定义。真实平台实现替换 `hal_sim.cpp`，核心只 include `hal.h`，不依赖模拟器头文件、容器或线程库。

## 接入核心

在测试程序中注册你自己的两个回调：

```cpp
#include "hal_sim.h"

void page_fault(vaddr_t vaddr);
void dma_done(dma_id_t id, DmaStatus status);
vaddr_t mmap(std::size_t offset, std::size_t len);

int main() {
    HalConfig cfg;
    cfg.physical_memory_size = 16 * 1024 * 1024;
    cfg.bandwidth_MBps = 200;
    cfg.startup_us = 30;
    cfg.extent_pattern = {65536, 4096, 131072, 16384};
    const std::size_t source_size = 3ULL * 1024 * 1024 * 1024;
    hal_init_generated(cfg, source_size, page_fault, dma_done);
    auto addr = mmap(0, source_size);
    std::uint8_t buf[4096];
    hal_read(addr, buf, sizeof(buf));
    hal_wait_idle();
    const auto stats = hal_stats();
    hal_shutdown();
}
```

上述例子需要链接自己的 mmap 和回调函数，并根据核心需要初始化自身状态。`hal_read` 是测试程序的 CPU 访问入口，核心仍然接收普通虚拟地址缺页回调。虚拟地址与物理地址均为模拟数值，不能直接解引用或假设为宿主机指针。模拟器不负责分配虚拟地址。

## 数据源与配置

三种初始化方式，均仅绑定一个逻辑数据源：

- `hal_init(cfg, vector, page_fault, dma_done)`：RAM 中的源数据，可 move 传入，模拟内存到内存搬运。
- `hal_init_file(cfg, path, page_fault, dma_done)`：按需读取真实文件，不预先将整个文件载入内存。文件必须在测试期间保持不变。
- `hal_init_generated(cfg, size, page_fault, dma_done)`：根据逻辑偏移生成确定性字节，不为数据源大小分配 RAM。可用 `hal_generated_byte(offset)` 检查搬运结果，适合 GB 级测试。大容量模拟建议使用 64 位宿主程序。

| 配置 | 默认值 | 语义 |
| --- | --- | --- |
| physical_memory_size | 16 MiB | 目标物理 RAM 池容量，必须页对齐 |
| bandwidth_MBps | 100 | 十进制 MB/s |
| startup_us | 20 | DMA 启动延迟，微秒 |
| extent_bytes | 0 | 固定连续区间长度，0 且 pattern 为空时整个源连续 |
| extent_pattern | 空 | 循环使用指定区间长度，不能与非零 extent_bytes 同时配置 |
| extent_gap | 512 | 物理区间之间的地址间隙，0 时合并为连续源 |
| precise_timing | true | true 为 DMA 工作线程忙等待；false 为条件变量定时等待 |

连续区间只通过数学地址转换模拟，不为间隙分配实际内存。布局元数据量取决于 pattern 长度，不随文件大小或区间数量线性增长。

## HAL 契约

- `pmemalloc(size)`：页对齐向上取整的连续物理内存分配；从固定 RAM 池顺序分配。没有 pmemfree；核心必须自行复用物理页。池在 shutdown 时释放。源数据及模拟器内部元数据不占目标物理池。
- `offset2paddr(offset)`：返回合法源地址和从该偏移起的连续长度，不能跨物理间隙或 EOF。源地址与目标 RAM 地址在不相交的模拟地址范围。DMA 源必须来自当前数据源；不提供任意目标 RAM 到目标 RAM 的复制接口。
- `dma_start(src, dst, len)`：启动单引擎异步任务，ID 从 1 开始，每轮初始化重置。调用者应在 lock 与 unlock 之间启动并登记任务。没有隐式排队。引擎已忙时必须先取消当前任务。
- `dma_kill(id)`：同步取消。返回时该任务不再写入目标内存，也不会再派发该 ID 的完成回调。已经复制但尚未确认完成的数据不保证有效；调用者可重新使用目标区间。即使硬件已完成但回调仍等待临界区，也要取消该回调。已经派发的 ID、已取消的 ID 再次 kill 为无操作；未知 ID 抛出异常。取消后重读使用新的 DMA ID。
- `dma_done(id, status)`：未被取消的任务全部数据可见后异步派发一次。模拟器正常传输只派发 OK；不会在 dma_start 内同步调用回调。
- `mmu_map(paddr, vaddr, len)`：页对齐，建立或替换虚拟映射。允许物理页别名。调用完成后映射立即生效。
- `mmu_unmap(paddr, vaddr, len)`：要求整个请求与已有映射完全匹配，验证后解除映射。返回后才能安全复用这些页；如果仍有其他别名，须同时解除。
- `lock/unlock`：递归临界区，延迟 DMA 完成回调但不停止 DMA 工作线程。内层 unlock 不释放外层保护；待派发回调不会丢失，除非对应任务被显式取消。
- `page_fault(vaddr)`：由 hal_read 同步调用，传入原始未映射地址。必须在返回前解决缺页，等待 DMA 时不能持锁。只有返回后才重试读取。

CPU 访问线程为单线程；DMA 工作线程与回调派发线程独立。完成回调在 HAL 临界区内执行，可以嵌套 lock/unlock，但不能等待另一个 DMA 回调或调用 hal_read、hal_wait_idle、hal_shutdown。核心的跨线程共享状态必须用同一锁或原子变量同步。模拟器不模拟多核或嵌套缺页。

验证规则：非法地址、越界、未分配物理 RAM、跨物理区间、重叠的未完成 DMA 目标、向仍有映射的物理页启动 DMA、映射仍在搬运的目标、错误解除映射、无效 ID、未配对 unlock 等均抛出 `std::logic_error`，不受 NDEBUG 影响。这是宿主机契约检查，不是裸机失败分支。为了发现只读分页缓存的错误，尚未完成的 DMA 整个目标区间被保留，即使前缀已经物理复制，也不允许提前映射；当前接口没有 DMA 进度通知。

## 性能模型

一次不被抢占的传输目标时间为 `startup_us + len / bandwidth_MBps` 微秒。取消时按已经经过的时间计算实际复制字节；不保留任务进度，重新启动必须支付完整启动延迟并重新传输当前区间。实际数据在取消或完成时复制，不逐字节实时更新。取消操作本身没有独立的硬件延迟模型。

`hal_stats()` 是线程安全快照：

| 字段 | 语义 |
| --- | --- |
| page_faults | 缺页回调次数 |
| page_fault_wait_ns | 已返回缺页回调的累计实际耗时，含重新获取锁 |
| page_fault_max_ns | 最长一次已返回缺页耗时 |
| dma_starts / dma_completions | 启动次数 / 物理完成次数，后者不等于已派发回调次数 |
| dma_kills / dma_suppressed | 成功取消次数 / 其中已物理完成但尚未派发回调的次数 |
| dma_bytes | 实际已复制的数据字节，含取消时已复制的字节及重新搬运的字节 |
| dma_model_ns | 模型累计服务时间，含已消费的启动及数据传输时间；快照包含当前活动任务至采样时刻的模型时间 |
| dma_busy_ns / dma_idle_ns | 自初始化以来的宿主机实测引擎忙 / 闲时间，含真实复制开销及调度影响，快照包含当前活动任务 |
| physical_memory_used / physical_memory_peak | 已分配的目标物理内存及峰值；因无释放接口，二者相同 |
| mapped_pages / mapped_pages_peak | 当前及峰值虚拟映射页数量，含别名 |

建议同一访问轨迹、同一配置多次测试；用模型时间比较传输策略，用真实缺页时间观察宿主机上的表现。忙等待可能占满一个宿主 CPU 核，Windows 的线程调度、文件缓存、生成数据和 memcpy 均会影响真实时间。模型时间也受取消发生时刻的宿主机调度影响，不是确定性离散事件仿真，更不是实机吞吐率或实时性的保证。

`hal_wait_idle()` 等待物理传输和完成回调全部结束，已取消任务不会阻止空闲等待。全部空闲时 `dma_starts == dma_completions + dma_kills - dma_suppressed`。`hal_shutdown()` 在锁外调用，会等待空闲并释放模拟资源；若出现异步错误，会停止线程、释放资源并重新抛出异常。异步线程异常可通过 hal_stats、hal_wait_idle 或后续多数 HAL 操作传播；用户自己的无限等待循环仍须自行保证终止。每轮初始化重置模拟器状态。

## 验证范围

`hal_smoke.cpp` 检查 RAM 上限、地址范围、缺页到 DMA 回调再到映射的闭环、映射别名、物理页复用、取消后插入任务、重读被取消区间、完成通知竞态、非均匀连续区间、GB 级虚拟源、真实文件源、跨页读取、统计及重复取消后正常空闲退出。测试用回调只实现固定测试场景。

不模拟真实页表的内存占用、权限异常、Cache/TLB、DMA 对齐限制、硬件协议、多 DMA 通道、写回、I/O 失败注入或真实中断优先级。目标是独立于应用和平台的只读 mmap 核心算法测试，不是某款芯片的仿真器。
