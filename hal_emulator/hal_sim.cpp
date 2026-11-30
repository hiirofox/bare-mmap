#include "hal_sim.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <exception>
#include <fstream>
#include <limits>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <unordered_map>
#include <utility>

namespace {
using Clock = std::chrono::steady_clock;
using Seconds = std::chrono::duration<double>;
constexpr auto LIMIT = std::numeric_limits<std::uintptr_t>::max();
thread_local unsigned lock_depth = 0;
thread_local bool in_done = false;

void require(bool ok, const char* message) {
    if (!ok) throw std::logic_error(message);
}

std::uintptr_t add(std::uintptr_t a, std::uintptr_t b) {
    require(b <= LIMIT - a, "address overflow");
    return a + b;
}

std::uintptr_t mul(std::uintptr_t a, std::uintptr_t b) {
    require(!a || b <= LIMIT / a, "address overflow");
    return a * b;
}

std::uint64_t ns(Clock::duration d) {
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(d).count());
}

bool overlap(paddr_t a, std::size_t n, paddr_t b, std::size_t m) {
    return a < b ? b - a < n : a - b < m;
}

struct Source {
    enum class Kind { RAM, File, Generated };
    Kind kind = Kind::Generated;
    std::size_t size = 0;
    std::vector<std::uint8_t> ram;
    std::ifstream file;

    void read(std::size_t offset, std::uint8_t* dst, std::size_t len) {
        require(offset <= size && len <= size - offset, "source read out of range");
        if (kind == Kind::RAM) {
            std::memcpy(dst, ram.data() + offset, len);
        } else if (kind == Kind::Generated) {
            for (std::size_t i = 0; i < len; ++i) dst[i] = hal_generated_byte(offset + i);
        } else {
            require(len <= static_cast<std::size_t>(std::numeric_limits<std::streamsize>::max()), "file read too large");
            file.seekg(static_cast<std::streamoff>(offset));
            file.read(reinterpret_cast<char*>(dst), static_cast<std::streamsize>(len));
            require(static_cast<bool>(file), "host file read failed");
        }
    }
};

struct Layout {
    std::size_t size, gap;
    paddr_t base;
    std::vector<std::uintptr_t> logical{0}, physical{0};

    Layout(std::size_t n, paddr_t start, const HalConfig& cfg) : size(n), gap(cfg.extent_gap), base(start) {
        require(size != 0, "empty source");
        require(cfg.extent_pattern.empty() || cfg.extent_bytes == 0, "choose extent_bytes or extent_pattern");
        auto pattern = cfg.extent_pattern;
        if (pattern.empty()) pattern.push_back(cfg.extent_bytes ? cfg.extent_bytes : size);
        if (cfg.extent_pattern.empty() && !cfg.extent_bytes) gap = 0;
        for (auto len : pattern) require(len != 0, "zero extent length");
        if (!gap) pattern = {size};
        for (auto len : pattern) {
            logical.push_back(add(logical.back(), len));
            physical.push_back(add(physical.back(), add(len, gap)));
        }
        const auto last = locate(size - 1);
        add(last.paddr, 1);
    }

    PhysicalExtent locate(std::size_t offset) const {
        require(offset < size, "source offset out of range");
        const auto cycle = offset / logical.back();
        const auto local = offset % logical.back();
        const auto i = static_cast<std::size_t>(std::upper_bound(logical.begin(), logical.end(), local) - logical.begin() - 1);
        const auto within = local - logical[i];
        auto addr = add(base, add(mul(cycle, physical.back()), add(physical[i], within)));
        return {addr, std::min(size - offset, static_cast<std::size_t>(logical[i + 1] - local))};
    }

    std::size_t resolve(paddr_t addr, std::size_t len) const {
        require(addr >= base && len, "invalid DMA source");
        const auto raw = addr - base;
        const auto cycle = raw / physical.back();
        const auto local = raw % physical.back();
        const auto i = static_cast<std::size_t>(std::upper_bound(physical.begin(), physical.end(), local) - physical.begin() - 1);
        const auto within = local - physical[i];
        const auto extent = logical[i + 1] - logical[i];
        require(within < extent && len <= extent - within, "DMA crosses physical extent or gap");
        const auto offset = add(mul(cycle, logical.back()), add(logical[i], within));
        require(offset < size && len <= size - offset, "DMA source out of range");
        return offset;
    }
};

struct Job {
    dma_id_t id;
    std::size_t source_offset;
    paddr_t dst;
    std::size_t len;
    std::size_t copied = 0;
    double progress = 0;
    double delay = 0;
    double segment_seconds = 0;
    Clock::time_point started{}, deadline{};
};

struct Simulator {
    HalConfig config;
    PageFaultCallback page_fault;
    DmaDoneCallback dma_done;
    const paddr_t ram_base = HAL_PAGE_SIZE;
    Source source;
    Layout layout;
    std::vector<std::uint8_t> ram;
    std::size_t used = 0;
    std::recursive_mutex gate;
    std::mutex mutex;
    std::condition_variable cv;
    std::atomic<std::uint64_t> epoch{0};
    bool stopping = false;
    std::exception_ptr error;
    std::thread worker, dispatcher;
    std::unordered_map<vaddr_t, paddr_t> mappings;
    std::unordered_map<paddr_t, std::size_t> reverse;
    std::unordered_map<dma_id_t, Job> jobs;
    std::deque<dma_id_t> completions;
    dma_id_t active = 0, next_id = 1;
    std::size_t callbacks_inflight = 0;
    HalStats stats;
    Clock::time_point born = Clock::now();
    double model_seconds = 0;

    Simulator(HalConfig cfg, Source src, PageFaultCallback pf, DmaDoneCallback done)
        : config(std::move(cfg)), page_fault(pf), dma_done(done), source(std::move(src)),
          layout(source.size, add(add(ram_base, config.physical_memory_size), HAL_PAGE_SIZE), config) {
        require(pf && done, "callbacks must be registered");
        require(config.physical_memory_size && config.physical_memory_size % HAL_PAGE_SIZE == 0, "RAM size must be page aligned");
        require(std::isfinite(config.bandwidth_MBps) && config.bandwidth_MBps > 0 && std::isfinite(bandwidth()), "invalid bandwidth");
        require(std::isfinite(config.startup_us) && config.startup_us >= 0 && std::isfinite(config.resume_us) && config.resume_us >= 0, "invalid delay");
        ram.resize(config.physical_memory_size);
        born = Clock::now();
    }

    void start() {
        worker = std::thread([this] { run_dma(); });
        try { dispatcher = std::thread([this] { run_callbacks(); }); }
        catch (...) { stop(); throw; }
    }
    ~Simulator() { stop(); }

    void changed() {
        epoch.fetch_add(1, std::memory_order_release);
        cv.notify_all();
    }
    void stop() {
        {
            std::lock_guard<std::mutex> guard(mutex);
            stopping = true;
            changed();
        }
        if (worker.joinable()) worker.join();
        if (dispatcher.joinable()) dispatcher.join();
    }
    void check_error() const {
        if (error) std::rethrow_exception(error);
        require(!stopping, "HAL stopping");
    }
    void fail() {
        error = std::current_exception();
        stopping = true;
        changed();
    }
    double bandwidth() const { return config.bandwidth_MBps * 1000000.0; }

    void check_ram(paddr_t addr, std::size_t len) const {
        require(addr >= ram_base && len, "invalid physical RAM range");
        const auto off = addr - ram_base;
        require(off < used && len <= used - off, "physical RAM range is not allocated");
    }
    void check_no_dma(paddr_t addr, std::size_t len) const {
        for (const auto& item : jobs) {
            const auto& j = item.second;
            require(!overlap(addr, len, j.dst, j.len), "physical range belongs to unfinished DMA");
        }
    }
    void check_unmapped(paddr_t addr, std::size_t len) const {
        auto page = addr - addr % HAL_PAGE_SIZE;
        const auto last = addr + len - 1;
        for (;;) {
            require(reverse.find(page) == reverse.end(), "DMA destination is still mapped");
            if (last - page < HAL_PAGE_SIZE) break;
            page += HAL_PAGE_SIZE;
        }
    }
    void arm(Job& j) {
        j.segment_seconds = j.delay + (static_cast<double>(j.len) - j.progress) / bandwidth();
        j.started = Clock::now();
        const auto max_seconds = Seconds(Clock::time_point::max() - j.started).count();
        require(std::isfinite(j.segment_seconds) && j.segment_seconds >= 0 && j.segment_seconds < max_seconds / 2, "DMA duration too large");
        j.deadline = j.started + std::chrono::ceil<Clock::duration>(Seconds(j.segment_seconds));
        active = j.id;
        changed();
    }
    void copy_to(Job& j, std::size_t end) {
        if (end > j.copied) {
            const auto n = end - j.copied;
            source.read(j.source_offset + j.copied, ram.data() + (j.dst - ram_base) + j.copied, n);
            j.copied = end;
            stats.dma_bytes += n;
        }
    }
    void finish() {
        auto& j = jobs.at(active);
        copy_to(j, j.len);
        model_seconds += j.segment_seconds;
        stats.dma_busy_ns += ns(Clock::now() - j.started);
        completions.push_back(j.id);
        ++stats.dma_completions;
        jobs.erase(active);
        active = 0;
        changed();
    }
    void settle() {
        if (active && Clock::now() >= jobs.at(active).deadline) finish();
    }
    void pause(dma_id_t id) {
        settle();
        if (active != id || !id) return;
        auto& j = jobs.at(id);
        const auto now = Clock::now();
        if (now >= j.deadline) { finish(); return; }
        auto elapsed = std::min(j.segment_seconds, Seconds(now - j.started).count());
        model_seconds += elapsed;
        const auto used_delay = std::min(j.delay, elapsed);
        j.delay -= used_delay;
        elapsed -= used_delay;
        j.progress = std::min(static_cast<double>(j.len), j.progress + elapsed * bandwidth());
        copy_to(j, static_cast<std::size_t>(j.progress));
        stats.dma_busy_ns += ns(Clock::now() - j.started);
        active = 0;
        ++stats.dma_pauses;
        changed();
    }
    void run_dma() {
        std::unique_lock<std::mutex> guard(mutex);
        try {
            while (!stopping) {
                cv.wait(guard, [&] { return stopping || active != 0; });
                if (stopping) break;
                const auto id = active;
                const auto deadline = jobs.at(id).deadline;
                const auto version = epoch.load(std::memory_order_acquire);
                if (config.precise_timing) {
                    guard.unlock();
                    while (epoch.load(std::memory_order_acquire) == version && Clock::now() < deadline) {}
                    guard.lock();
                } else {
                    cv.wait_until(guard, deadline, [&] { return stopping || epoch.load(std::memory_order_acquire) != version; });
                }
                if (!stopping && active == id && epoch.load(std::memory_order_acquire) == version && Clock::now() >= deadline) finish();
            }
        } catch (...) { fail(); }
    }
    void run_callbacks() {
        std::unique_lock<std::mutex> guard(mutex);
        for (;;) {
            cv.wait(guard, [&] { return stopping || !completions.empty(); });
            if (stopping) return;
            const auto id = completions.front();
            completions.pop_front();
            ++callbacks_inflight;
            guard.unlock();
            try {
                std::lock_guard<std::recursive_mutex> irq(gate);
                {
                    std::lock_guard<std::mutex> state(mutex);
                    check_error();
                }
                in_done = true;
                try {
                    dma_done(id, DmaStatus::OK);
                    require(lock_depth == 0, "DMA callback returned with lock held");
                } catch (...) {
                    while (lock_depth) { --lock_depth; gate.unlock(); }
                    in_done = false;
                    throw;
                }
                in_done = false;
            } catch (...) {
                guard.lock();
                --callbacks_inflight;
                fail();
                return;
            }
            guard.lock();
            --callbacks_inflight;
            cv.notify_all();
        }
    }
};

std::unique_ptr<Simulator> instance;
Simulator& sim() {
    require(instance != nullptr, "HAL is not initialized");
    return *instance;
}
void init(HalConfig config, Source source, PageFaultCallback pf, DmaDoneCallback done) {
    require(!instance, "HAL already initialized");
    instance = std::make_unique<Simulator>(std::move(config), std::move(source), pf, done);
    try { instance->start(); }
    catch (...) { instance.reset(); throw; }
}
void check_map_range(paddr_t paddr, vaddr_t vaddr, std::size_t len) {
    require(len && paddr % HAL_PAGE_SIZE == 0 && vaddr % HAL_PAGE_SIZE == 0 && len % HAL_PAGE_SIZE == 0, "MMU range must be page aligned");
    add(paddr, len - 1);
    add(vaddr, len - 1);
}
void check_cpu_context() {
    require(lock_depth == 0 && !in_done, "operation must run outside lock and DMA callback");
}
}

std::uint8_t hal_generated_byte(std::size_t offset) {
    std::uint64_t x = static_cast<std::uint64_t>(offset);
    x ^= x >> 33;
    x *= UINT64_C(0xff51afd7ed558ccd);
    x ^= x >> 33;
    return static_cast<std::uint8_t>(x ^ (x >> 8) ^ (x >> 16));
}
void hal_init(HalConfig config, std::vector<std::uint8_t> source, PageFaultCallback pf, DmaDoneCallback done) {
    Source s;
    s.kind = Source::Kind::RAM;
    s.size = source.size();
    s.ram = std::move(source);
    init(std::move(config), std::move(s), pf, done);
}
void hal_init_file(HalConfig config, const std::string& path, PageFaultCallback pf, DmaDoneCallback done) {
    Source s;
    s.kind = Source::Kind::File;
    s.file.open(path, std::ios::binary | std::ios::ate);
    require(static_cast<bool>(s.file), "cannot open source file");
    const auto n = static_cast<std::streamoff>(s.file.tellg());
    require(n > 0 && static_cast<std::uintmax_t>(n) <= LIMIT, "invalid file size");
    s.size = static_cast<std::size_t>(n);
    init(std::move(config), std::move(s), pf, done);
}
void hal_init_generated(HalConfig config, std::size_t size, PageFaultCallback pf, DmaDoneCallback done) {
    Source s;
    s.size = size;
    init(std::move(config), std::move(s), pf, done);
}
void hal_shutdown() {
    if (!instance) return;
    check_cpu_context();
    try { hal_wait_idle(); }
    catch (...) { instance->stop(); instance.reset(); throw; }
    instance->stop();
    instance.reset();
}
void lock() { sim().gate.lock(); ++lock_depth; }
void unlock() {
    require(lock_depth != 0, "unlock without lock");
    --lock_depth;
    sim().gate.unlock();
}
paddr_t pmemalloc(std::size_t size) {
    auto& s = sim();
    std::lock_guard<std::mutex> state(s.mutex);
    s.check_error();
    require(size, "zero allocation");
    size = add(size, HAL_PAGE_SIZE - 1) & ~(HAL_PAGE_SIZE - 1);
    require(size <= s.ram.size() - s.used, "physical RAM exhausted");
    const auto addr = s.ram_base + s.used;
    s.used += size;
    s.stats.physical_memory_used = s.used;
    s.stats.physical_memory_peak = std::max(s.stats.physical_memory_peak, s.stats.physical_memory_used);
    return addr;
}
void mmu_map(paddr_t paddr, vaddr_t vaddr, std::size_t len) {
    check_map_range(paddr, vaddr, len);
    auto& s = sim();
    std::lock_guard<std::recursive_mutex> guard(s.gate);
    std::lock_guard<std::mutex> state(s.mutex);
    s.check_error();
    s.check_ram(paddr, len);
    s.check_no_dma(paddr, len);
    for (std::size_t i = 0; i < len; i += HAL_PAGE_SIZE) {
        auto it = s.mappings.find(vaddr + i);
        if (it != s.mappings.end()) {
            auto old = s.reverse.find(it->second);
            if (!--old->second) s.reverse.erase(old);
            it->second = paddr + i;
        } else s.mappings.emplace(vaddr + i, paddr + i);
        ++s.reverse[paddr + i];
    }
    s.stats.mapped_pages = s.mappings.size();
    s.stats.mapped_pages_peak = std::max(s.stats.mapped_pages_peak, s.stats.mapped_pages);
}
void mmu_unmap(paddr_t paddr, vaddr_t vaddr, std::size_t len) {
    check_map_range(paddr, vaddr, len);
    auto& s = sim();
    std::lock_guard<std::recursive_mutex> guard(s.gate);
    std::lock_guard<std::mutex> state(s.mutex);
    s.check_error();
    s.check_ram(paddr, len);
    for (std::size_t i = 0; i < len; i += HAL_PAGE_SIZE) {
        auto it = s.mappings.find(vaddr + i);
        require(it != s.mappings.end() && it->second == paddr + i, "unmap does not match existing mapping");
    }
    for (std::size_t i = 0; i < len; i += HAL_PAGE_SIZE) {
        auto old = s.reverse.find(paddr + i);
        if (!--old->second) s.reverse.erase(old);
        s.mappings.erase(vaddr + i);
    }
    s.stats.mapped_pages = s.mappings.size();
}
PhysicalExtent offset2paddr(std::size_t offset) { return sim().layout.locate(offset); }
dma_id_t dma_start(paddr_t src, paddr_t dst, std::size_t len) {
    auto& s = sim();
    std::lock_guard<std::mutex> state(s.mutex);
    s.check_error();
    s.settle();
    require(!s.active, "DMA engine busy; pause active task first");
    const auto offset = s.layout.resolve(src, len);
    s.check_ram(dst, len);
    s.check_no_dma(dst, len);
    s.check_unmapped(dst, len);
    require(s.next_id != 0, "DMA ID exhausted");
    const auto id = s.next_id++;
    auto& j = s.jobs.emplace(id, Job{id, offset, dst, len}).first->second;
    j.delay = s.config.startup_us / 1000000.0;
    try { s.arm(j); }
    catch (...) { s.jobs.erase(id); throw; }
    ++s.stats.dma_starts;
    return id;
}
void dma_pause(dma_id_t id) {
    auto& s = sim();
    std::lock_guard<std::mutex> state(s.mutex);
    s.check_error();
    require(id && id < s.next_id, "unknown DMA ID");
    s.pause(id);
}
void dma_restart(dma_id_t id) {
    auto& s = sim();
    std::lock_guard<std::mutex> state(s.mutex);
    s.check_error();
    require(id && id < s.next_id, "unknown DMA ID");
    s.settle();
    auto it = s.jobs.find(id);
    if (it == s.jobs.end() || s.active == id) return;
    require(!s.active, "DMA engine busy; pause active task first");
    it->second.delay += s.config.resume_us / 1000000.0;
    s.arm(it->second);
    ++s.stats.dma_restarts;
}
void hal_read(vaddr_t vaddr, void* dst, std::size_t len) {
    check_cpu_context();
    auto& s = sim();
    require(dst || !len, "null read destination");
    if (len) add(vaddr, len - 1);
    auto* out = static_cast<std::uint8_t*>(dst);
    while (len) {
        const auto page = vaddr - vaddr % HAL_PAGE_SIZE;
        const auto offset = vaddr - page;
        const auto n = std::min(len, HAL_PAGE_SIZE - offset);
        std::unique_lock<std::recursive_mutex> guard(s.gate);
        auto it = s.mappings.find(page);
        if (it == s.mappings.end()) {
            const auto start = Clock::now();
            {
                std::lock_guard<std::mutex> state(s.mutex);
                s.check_error();
                ++s.stats.page_faults;
            }
            guard.unlock();
            try {
                s.page_fault(vaddr);
                require(lock_depth == 0, "page_fault returned with lock held");
            } catch (...) {
                while (lock_depth) unlock();
                throw;
            }
            guard.lock();
            const auto elapsed = ns(Clock::now() - start);
            {
                std::lock_guard<std::mutex> state(s.mutex);
                s.check_error();
                s.stats.page_fault_wait_ns += elapsed;
                s.stats.page_fault_max_ns = std::max(s.stats.page_fault_max_ns, elapsed);
            }
            it = s.mappings.find(page);
            require(it != s.mappings.end(), "page_fault returned before mapping was installed");
        }
        {
            std::lock_guard<std::mutex> state(s.mutex);
            s.check_error();
            std::memcpy(out, s.ram.data() + (it->second - s.ram_base) + offset, n);
        }
        len -= n;
        if (len) { vaddr += n; out += n; }
    }
}
void hal_wait_idle() {
    check_cpu_context();
    auto& s = sim();
    std::unique_lock<std::mutex> state(s.mutex);
    s.cv.wait(state, [&] { return s.stopping || (!s.active && s.completions.empty() && s.callbacks_inflight == 0); });
    s.check_error();
    require(s.jobs.empty(), "DMA idle with stranded paused tasks");
}
HalStats hal_stats() {
    auto& s = sim();
    std::lock_guard<std::mutex> state(s.mutex);
    s.check_error();
    auto result = s.stats;
    const auto now = Clock::now();
    auto modeled = s.model_seconds;
    if (s.active) {
        const auto& j = s.jobs.at(s.active);
        result.dma_busy_ns += ns(now - j.started);
        modeled += std::min(j.segment_seconds, Seconds(now - j.started).count());
    }
    result.dma_model_ns = static_cast<std::uint64_t>(modeled * 1e9);
    result.dma_idle_ns = ns(now - s.born) - result.dma_busy_ns;
    return result;
}
