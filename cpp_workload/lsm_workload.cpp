// lsm_workload.cpp
// SPAR-LITE Data Plane — Mini-LSM Tree Database Workload
//
// Phases:
//   0 = COMPUTE → Core 0 (hot P-Core)  — memtable insertions, tree rebalancing
//   1 = IO      → Core 5 (bg P-Core)   — SSTable flush to disk
//   2 = MEMORY  → Core 5 (bg P-Core)   — Bloom filter rebuild, index scan
//
// i5-12400 topology: 6 P-Cores only (no E-Cores)
//   Core 0 = dedicated to hot compute path
//   Core 5 = dedicated to all background work (I/O + memory-bound)

#include <iostream>
#include <thread>
#include <vector>
#include <chrono>
#include <atomic>
#include <map>
#include <fstream>
#include <string>
#include <mutex>
#include <filesystem>
#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>
#include <sys/syscall.h>

// ─── Constants ────────────────────────────────────────────────────────────────
const int   MAX_THREADS    = 1024;
const char* SHM_NAME       = "/spar_lite_lsm_shm";
const int   FLUSH_INTERVAL = 50000;

// ─── Phase Declarations ───────────────────────────────────────────────────────
// MUST stay in sync with main.rs PHASE_* constants
constexpr uint8_t PHASE_COMPUTE = 0; // CPU-heavy   → Core 0
constexpr uint8_t PHASE_IO      = 1; // Disk I/O    → Core 5
constexpr uint8_t PHASE_MEMORY  = 2; // Memory-bound→ Core 5

// ─── Bloom Filter Simulation Parameters ──────────────────────────────────────
// i5-12400: L2 = 256KB/core, L3 = 18MB shared
// 4M × 8 bytes = 32MB → spills well past L3, guaranteed memory-bus pressure
// Stride of 64 bytes = one cache line → maximises cache misses per access
constexpr size_t BLOOM_ARRAY_SIZE  = 4 * 1024 * 1024; // 4M uint64_t entries = 32MB
constexpr size_t BLOOM_CACHE_STRIDE = 8;               // 8 × 8B = 64B = 1 cache line

// ─── Globals ──────────────────────────────────────────────────────────────────
std::atomic<bool>      running(true);
std::atomic<uint64_t>* shared_state = nullptr;

// ─── LSM State ────────────────────────────────────────────────────────────────
std::map<int, std::string> memtable;
std::mutex                 memtable_mutex;
std::atomic<bool>          time_to_flush(false);
std::atomic<long long>     total_inserts(0);

// Bloom filter — allocated once, reused every compaction cycle.
// Lives in RAM, sized to thrash the L3 cache on every rebuild pass.
std::vector<uint64_t> bloom_filter(BLOOM_ARRAY_SIZE, 0);

// ─── Shared Memory Init ───────────────────────────────────────────────────────
void init_shared_memory() {
    int shm_fd = shm_open(SHM_NAME, O_CREAT | O_RDWR, 0666);
    if (shm_fd < 0) { perror("shm_open"); std::exit(1); }

    size_t size = MAX_THREADS * sizeof(std::atomic<uint64_t>);
    ftruncate(shm_fd, size);

    void* ptr = mmap(0, size, PROT_WRITE | PROT_READ, MAP_SHARED, shm_fd, 0);
    if (ptr == MAP_FAILED) { perror("mmap"); std::exit(1); }

    close(shm_fd); // fd can be closed after mmap; mapping stays valid

    shared_state = static_cast<std::atomic<uint64_t>*>(ptr);
    for (int i = 0; i < MAX_THREADS; ++i)
        shared_state[i].store(0, std::memory_order_relaxed);
}

// ─── Zero-Copy Phase Signal ───────────────────────────────────────────────────
// Packs real OS TID + phase into a single 64-bit atomic write.
// Rust daemon picks this up in ~1ns with no syscall on our side.
void notify_scheduler(int local_thread_id, uint8_t phase) {
    pid_t    tid     = static_cast<pid_t>(syscall(SYS_gettid));
    uint64_t payload = (static_cast<uint64_t>(tid) << 32) | phase;
    shared_state[local_thread_id].store(payload, std::memory_order_release);
}

// ─── Phase 2: Bloom Filter Rebuild (Memory-Bound) ────────────────────────────
// Called by the compaction thread after every SSTable flush.
// Models what RocksDB / LevelDB do after compaction: rebuild the Bloom filter
// for the new SSTable so future point lookups can skip disk reads.
//
// Why this is genuinely memory-bound (not compute):
//   - Working set = 32MB, far exceeds L3 (18MB on i5-12400)
//   - Strided access = one cache miss per iteration
//   - ALU ops per iteration = 2 (multiply + XOR) — IPC stays very low
//   - Memory bandwidth saturates; CPU stalls waiting for DRAM
void rebuild_bloom_filter(int local_thread_id) {
    notify_scheduler(local_thread_id, PHASE_MEMORY);

    uint64_t checksum = 0;

    // Forward pass — populate filter (simulates inserting new SSTable keys)
    for (size_t i = 0; i < BLOOM_ARRAY_SIZE; i += BLOOM_CACHE_STRIDE)
        bloom_filter[i] = static_cast<uint64_t>(i) * 6364136223846793005ULL;

    // Reverse pass — validation scan (simulates a compaction-time key scan)
    for (size_t i = BLOOM_ARRAY_SIZE; i >= BLOOM_CACHE_STRIDE; i -= BLOOM_CACHE_STRIDE)
        checksum ^= bloom_filter[i - BLOOM_CACHE_STRIDE];

    (void)checksum; // prevent dead-code elimination
}

// ─── Thread 0: Memtable Writer ────────────────────────────────────────────────
// Phase 0 (COMPUTE) → pinned to Core 0 by SPAR-LITE
// Hot path: std::map insertions = O(log n) tree rebalancing = high IPC, L1/L2 bound
void memtable_writer_thread(int local_thread_id) {
    notify_scheduler(local_thread_id, PHASE_COMPUTE);

    int key = 0;
    while (running) {
        if (!time_to_flush) {
            {
                std::lock_guard<std::mutex> lock(memtable_mutex);
                memtable[key] = "Database_Value_Payload_String";
            }
            key++;
            total_inserts++;

            if (key % FLUSH_INTERVAL == 0) {
                // Briefly become I/O phase while blocked waiting for compactor
                notify_scheduler(local_thread_id, PHASE_IO);
                time_to_flush.store(true, std::memory_order_release);

                // Spin-wait with backoff — don't burn a P-Core for nothing
                while (time_to_flush.load(std::memory_order_acquire) && running)
                    std::this_thread::sleep_for(std::chrono::microseconds(100));

                notify_scheduler(local_thread_id, PHASE_COMPUTE);
            }
        } else {
            std::this_thread::sleep_for(std::chrono::microseconds(100));
        }
    }
}

// ─── Thread 1: Compactor ─────────────────────────────────────────────────────
// Phase 1 (IO) + Phase 2 (MEMORY) → both pinned to Core 5 by SPAR-LITE
// Sequence per flush cycle:
//   1. Snapshot + clear memtable  (fast, under mutex)
//   2. Write SSTable to disk      (Phase 1 — I/O bound)
//   3. Rebuild Bloom filter       (Phase 2 — memory bound)
//   4. Signal writer to resume
void compaction_thread(int local_thread_id) {
    notify_scheduler(local_thread_id, PHASE_IO);

    int flush_count = 0;
    while (running) {
        if (time_to_flush.load(std::memory_order_acquire)) {

            // Step 1: Snapshot memtable quickly under the lock
            std::map<int, std::string> snapshot;
            {
                std::lock_guard<std::mutex> lock(memtable_mutex);
                snapshot = std::move(memtable);
                memtable.clear();
            }

            // Step 2: Disk flush — I/O bound (Phase 1)
            notify_scheduler(local_thread_id, PHASE_IO);
            {
                std::string filename = "sstable_" + std::to_string(flush_count++) + ".dat";
                std::ofstream disk_file(filename);
                if (disk_file) {
                    for (const auto& [k, v] : snapshot)
                        disk_file << k << ":" << v << "\n";
                }
            } // file closed here via RAII

            // Step 3: Bloom filter rebuild — memory bound (Phase 2)
            rebuild_bloom_filter(local_thread_id);

            // Step 4: Back to idle I/O phase, unblock writer
            notify_scheduler(local_thread_id, PHASE_IO);
            time_to_flush.store(false, std::memory_order_release);

        } else {
            std::this_thread::sleep_for(std::chrono::microseconds(500));
        }
    }
}

// ─── Main ─────────────────────────────────────────────────────────────────────
int main() {
    std::cout << "Initializing Shared Memory for LSM Workload...\n";
    init_shared_memory();

    const int RUN_TIME_SEC = 10;
    std::cout << "Starting Mini-LSM Benchmark (" << RUN_TIME_SEC << "s)...\n";
    std::cout << "Phase map: 0=COMPUTE→Core0  1=IO→Core5  2=MEMORY→Core5\n\n";

    std::thread writer   (memtable_writer_thread, 0);
    std::thread compactor(compaction_thread,      1);

    std::this_thread::sleep_for(std::chrono::seconds(RUN_TIME_SEC));
    running = false;

    writer.join();
    compactor.join();

    std::cout << "\n------------------------------------------------\n";
    std::cout << "Total Memtable Inserts (Throughput): " << total_inserts << "\n";
    std::cout << "------------------------------------------------\n";

    shm_unlink(SHM_NAME);
    for (const auto& entry : std::filesystem::directory_iterator(".")) {
        const auto& p = entry.path();
        if (p.extension() == ".dat" && p.filename().string().rfind("sstable_", 0) == 0)
            std::filesystem::remove(p);
    }

    return 0;
}