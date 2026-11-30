# F101/C907 驱动：初步硬件适配

本驱动基于 SDK 仓库 `hiirofox/F101S3-Synth-SyterKit` 的提交 `98bc10386e368f128da2fa14b304121a57f8e3cd` 开发，是面向实际硬件的初步实现，尚未通过开发板验证。开发过程中未修改 SDK 文件或 SDK 远程仓库。由于 DNS/网络访问限制，未能完整克隆 SDK，相关接口通过 GitHub 源码审查获得。驱动已通过基于声明桩的 RV32 语法、代码生成及部分链接检查，并非完整 SDK 构建。未使用实际 F101 开发板或 SD 卡进行测试。

## 接入方法

- 编译 `baremmap.c` 和 `mmap_driver_aw_f101.c`（不编译 `mmap_driver_emu.cpp`），链接 SDK 的 SDMMC、FatFs、PLIC、Cache、定时器及异常处理实现。使用 RV32 ILP32、4 KiB 页面及 freestanding C，启用 `CONFIG_ARCH_EXCEPTION` 和 `CONFIG_DRIVER_PLIC`，保留 SDK 原有的 M-mode 启动流程。直接调用链接器时使用 `--wrap=riscv_handle_exception` 包装异常入口；通过编译器驱动链接时使用 `-Wl,--wrap=riscv_handle_exception`。
- 使用现有 SDK 初始化 SMHC0 的 SD 卡，启动 PLIC（若尚未初始化，调用 `sunxi_plic_startup()`），挂载 FatFs 并以只读方式打开文件。`FIL` 必须对应传入的已初始化 SD 卡。驱动工作期间禁止其他模块使用 SMHC0，包括 FatFs I/O 和存储写入；文件的物理分配布局不得改变。传入的 SD 卡对象以及连续区间和配置所用存储必须在整个映射生命周期内有效。当前仅支持单映射、单卡、单 hart，不支持拆除映射或重新挂载。
- `aw_f101_prepare(&hw, &file, &card)` 通过 `f_lseek(CREATE_LINKMAP)` 建立 CLMT（簇链映射表），将连续簇区间转换为 64 位 LBA 区间，并准备 Sv32 页表。调用者需提供容量足够的 CLMT 与连续区间数组，返回 0 表示初始化失败。随后调用 `baremmap_init(&cfg)`（物理缓存及虚拟窗口必须与预留区域一致）、`baremmap_mmap(0, file_size)` 和 `aw_f101_enable()`。启用后可以直接访问返回的地址，正常异步读取不需要应用层轮询。
- 在应用程序、堆、栈及 SMHC 描述符占用区域之外，预留互不重叠且页对齐的 PSRAM 缓存池和页表池。驱动复用 SDK 已初始化的描述符区域。SDK 的 DTS 描述了 32 MiB PSRAM，并在 `0x41f00000` 预留描述符；不要假定该地址在 16 MiB 开发板上也有效。调用 SDK 的 SD 卡初始化前，应根据实际 RAM 容量正确预留描述符。应用程序需提供互不重叠的 4 MiB 对齐恒等映射区间，覆盖全部驻留数据、堆、栈、SDK 对象及必要的普通 MMIO；虚拟文件映射区不得与任何恒等映射区重叠。L0 页表数量必须能够覆盖同时驻留页面分布的最大 4 MiB 区域数，而不是简单使用缓存字节数除以 4 MiB（离散页面可能分别需要独立页表）。页表分配耗尽时停止运行。
- `max_dma_bytes` 为可配置的单次硬件传输长度上限，要求满足扇区及页对齐（4 KiB 的整数倍，最大 1 MiB）。`timeout_us` 限制单项控制器或 SD 卡等待操作的时长，不代表整个 kill 或完成回调的总耗时上限。32 KiB 和 1000000 µs 等初始参数仅供硬件调试使用，并非针对低延迟或实时数据读取负载的推荐配置。驱动使用 SDK 的 4 KiB DMA 描述符分段，执行直接对齐传输；不足一个扇区的末尾数据通过 512 字节临时缓冲区中转，避免覆盖请求范围以外的字节。核心请求从扇区边界开始，本驱动不是支持任意非对齐原始扇区读取的通用接口。

## DMA 接口契约

平台驱动直接使用 SMHC0 内置 IDMAC，不使用通用 DMAC，也不在正常映射运行期间调用阻塞式 `sdmmc_blk_read()`。SDK 初始化和 CLMT 创建阶段仍可使用 SDK 原有的同步读取接口。

`driver_offset2paddr` 返回现有接口类型可容纳的 32 位不透明源地址标识（文件偏移），以及可使用的连续长度。`driver_dma_start` 通过连续区间表将该标识转换为 64 位 LBA，从而在不修改核心地址类型的情况下避免 RV32 上 SD 字节地址被截断。当前 SDK 的 SD 卡块接口及 LBA 上限仍采用 32 位扇区地址。驱动也会检查 SDSC 的字节地址参数。

`driver_dma_start` 建立硬件描述符、清除旧状态、配置块大小和块数量以及 CMD17/CMD18，并启动 DMA，而不等待数据传输结束。SMHC0 的 IRQ 40 通过 SDK PLIC 注册，累积原始命令/数据状态以及 IDMAC 接收和错误事件。成功完成后，停止或复位引擎、确认 SD 卡就绪、失效 DMA 写入区域对应的 Cache 行、复制不足一个扇区的末尾数据，然后派发 `dma_done`。缺页处理期间，核心释放锁的循环通过轮询硬件状态推进任务，不开启嵌套异常。除少量末尾数据复制外，数据搬运仍由 IDMAC 完成，而不是 CPU 软件复制。该设计允许 CPU 在缺页和 DMA 完成事件之间继续执行应用代码。

`driver_dma_kill` 同步屏蔽中断、禁用并复位 IDMAC、复位 FIFO、确认 IDMAC 空闲；若尚未观察到数据传输或自动停止完成，则发送 CMD12，并通过 CMD13 确认 SD 卡就绪且处于 TRAN 状态。释放任务 ID 前清除待处理状态并失效原目标区域的 Cache。被取消的 ID 不会触发 `dma_done`。若 PLIC 中仍存在过期的待处理中断，其处理路径只读取当前硬件状态。

如果无法确认引擎和 SD 卡已处于安全状态，驱动将停止运行，而不是返回并允许可能仍在进行的 DMA 覆盖已复用的页面。准确的复位及停止顺序、待处理中断竞态、CMD12 行为仍需在 F101 开发板和目标 SD 卡上验证。后台超时在处理中断、后续缺页或 kill 时检测，没有独立的超时定时器。CMD13 与复位等待均采用有时间限制的轮询，包括完成中断处理函数内部的等待。当前尚未通过实时性验证。

## MMU 接口契约

使用 M-mode + MPRV，使数据访存采用有效 U-mode 权限，无需将应用迁移至 S-mode。驱动通过 `satp` 安装 Sv32 页表，设置宽松的 PMP0 NAPOT 权限项（仅适用于可信裸机环境，与已有的保护策略可能不兼容），为恒等映射叶子页表项设置 U/A/D，为只读缓存页设置 U/A/R。修改页表时执行物理地址 Cache 维护与 `sfence.vma`。L0 页表按需分配，在清空后回收。

异常包装函数仅处理源自 M-mode、位于预留映射窗口内的读缺页异常。其他异常转交原 SDK 处理函数，缺页处理返回时保持 `mepc` 不变以重试原指令。SDK 的机器模式异常入口保存整数寄存器状态；核心和驱动应采用仅生成整数指令的编译配置，并确保所有异常处理期间调用的辅助函数（包括 SDK PLIC、Cache、定时器及编译器生成的 `memcpy`、`memset`）不会修改仍在使用的 FPU/RVV 寄存器。否则，在运行使用浮点或向量运算的应用前，必须扩展 SDK 的异常现场保存与恢复机制。

不允许在 ISR 中访问 mmap 数据或触发嵌套缺页。PLIC/CLINT 可能要求使用 M-mode 物理 MMIO 访问，驱动锁在相关操作期间关闭 MPRV。SDK 在异常处理之外访问这些 MMIO 地址时，也必须绕过 MPRV，或在适当的物理访问临界区内执行。依赖其他外设之前，应在实际 SoC 上验证 MMIO 的 Cache 属性。

## 验证状态

从仓库根目录运行 `validation/check_f101.sh`，可复现 Clang RV32 编译及 `ld.lld -r` 部分链接检查。其 `validation/sdk_stub/` 下的头文件仅为声明级测试桩，不是 SDK 的替代头文件。剩余未解析符号为预期的 SDK 接口及 freestanding C 的 `memcpy`、`memset`。该检查不能证明 SDK ABI 兼容性，也没有测试实际 MMIO 硬件行为。

开发时参考的 SDK 源码和板级配置：

- `arch/riscv/cpu/c907/cache.c`
- `arch/riscv/include/asm/trap.h`
- `arch/riscv/exception.c`
- `drivers/mmc/sdhci.c`
- `include/drivers/mmc/reg.h`
- `include/drivers/mmc/sdhci.h`
- `drivers/intc/plic.c`
- `lib/fatfs/ff.c`
- `boards/yuzukineko/board.dts`

F101 SMHC 中断及寄存器行为参考：[Linux MMC 驱动资料](https://yuzukihd.github.io/YuzukiNeko/dev/linux/drivers/mmc/)、[Zephyr SDHC 驱动资料](https://yuzukihd.github.io/YuzukiNeko/dev/zephyr/drivers/sdhc/)。MPRV 移植案例：[RISC-V MMU 与请求调页](https://gloomyghost.com/live/2026-10-04-riscv-mmu-16m-rom.aspx)。

投入实际使用前需完成以下板级验证：

- MMU 物理页别名映射、缺页异常及指令重试。
- 对齐读取与不足整扇区的末尾读取，逐字节比较结果。
- 验证 SD 卡搬运与 CPU 执行能够并行。
- 分别在命令完成前、IDMAC 传输期间及完成事件待处理时取消任务。
- 取消后立即复用原目标内存并启动新读取，确认旧任务没有后续写入或完成回调。
- 在碎片化存储区间上重复快速取消及重新读取。
- 记录 kill 和完成延迟，验证 Cache 一致性、中断及 FPU/RVV 上下文保存。

上述板级验证目前均未执行。
