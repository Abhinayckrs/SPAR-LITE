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

// ─── Constants ───────────────────────────────────────────────────────────────
const int    MAX_THREADS    = 1024;
const char*  SHM_NAME       = "/spar_lite_lsm_shm"; // Unique name, avoids collision with main.cpp
const int    FLUSH_INTERVAL = 50000;                 // Flush memtable every N inserts

// ─── Phases (must match Rust daemon's understanding) ─────────────────────────
//   Phase 0 → Compute (P-Core)   — CPU-heavy tree insertions
//   Phase 1 → I/O    (E-Core)    — Disk writes / compaction
constexpr uint8_t PHASE_COMPUTE = 0;
constexpr uint8_t PHASE_IO      = 1;

// ─── Globals ─────────────────────────────────────────────────────────────────
std::atomic<bool>     running(true);
std::atomic<uint64_t>* shared_state = nullptr;  // Shared memory: one slot per thread

// ─── LSM State ───────────────────────────────────────────────────────────────
std::map<int, std::string> memtable;
std::mutex                 memtable_mutex;        // FIX #1: Guards all memtable accesses
std::atomic<bool>          time_to_flush(false);
std::atomic<long long>     total_inserts(0);

// ─── Shared Memory ───────────────────────────────────────────────────────────
void init_shared_memory() {
    int shm_fd = shm_open(SHM_NAME, O_CREAT | O_RDWR, 0666);
    if (shm_fd < 0) {
        perror("shm_open failed");
        std::exit(1);
    }

    size_t size = MAX_THREADS * sizeof(std::atomic<uint64_t>);
    ftruncate(shm_fd, size);

    void* ptr = mmap(0, size, PROT_WRITE | PROT_READ, MAP_SHARED, shm_fd, 0);
    if (ptr == MAP_FAILED) {
        perror("mmap failed");
        std::exit(1);
    }

    // FIX #2: Close the fd after mmap — the mapping stays valid, fd is no longer needed
    close(shm_fd);

    shared_state = static_cast<std::atomic<uint64_t>*>(ptr);

    // Zero-initialize all slots so Rust sees a clean state on startup
    for (int i = 0; i < MAX_THREADS; ++i) {
        shared_state[i].store(0, std::memory_order_relaxed);
    }
}

// Pack OS TID + phase into a single 64-bit value for zero-copy signaling
void notify_scheduler_fast(int local_thread_id, uint8_t phase) {
    pid_t tid = static_cast<pid_t>(syscall(SYS_gettid));
    uint64_t payload = (static_cast<uint64_t>(tid) << 32) | phase;
    shared_state[local_thread_id].store(payload, std::memory_order_release);
}

// ─── Thread 0: Memtable Writer (Foreground / Compute → P-Core) ───────────────
void memtable_writer_thread(int local_thread_id) {
    // Signal SPAR-Lite: this thread is compute-heavy → pin to P-Core
    notify_scheduler_fast(local_thread_id, PHASE_COMPUTE);

    int key = 0;
    while (running) {
        if (!time_to_flush) {
            // CPU-heavy: red-black tree insertions (std::map)
            {
                std::lock_guard<std::mutex> lock(memtable_mutex); // FIX #3: Proper locking
                memtable[key] = "Database_Value_Payload_String";
            }
            key++;
            total_inserts++;

            if (key % FLUSH_INTERVAL == 0) {
                // Signal flush needed and switch our own phase to I/O
                // (we'll block on the compactor, so no point burning P-Core)
                notify_scheduler_fast(local_thread_id, PHASE_IO);
                time_to_flush.store(true, std::memory_order_release);

                // FIX #4: Wait properly for compactor to finish instead of a fixed 50µs sleep
                // Use a proper spin-wait with backoff so we don't race
                while (time_to_flush.load(std::memory_order_acquire) && running) {
                    std::this_thread::sleep_for(std::chrono::microseconds(100));
                }

                // Back to compute phase once flush is done
                notify_scheduler_fast(local_thread_id, PHASE_COMPUTE);
            }
        } else {
            std::this_thread::sleep_for(std::chrono::microseconds(100));
        }
    }
}

// ─── Thread 1: Compactor (Background / I/O → E-Core) ────────────────────────
void compaction_thread(int local_thread_id) {
    // Signal SPAR-Lite: this thread is I/O-heavy → pin to E-Core
    notify_scheduler_fast(local_thread_id, PHASE_IO);

    int flush_count = 0;
    while (running) {
        if (time_to_flush.load(std::memory_order_acquire)) {
            std::string filename = "sstable_" + std::to_string(flush_count++) + ".dat";

            // Take a snapshot of the memtable and release the lock quickly
            // so the writer can resume as soon as we're done copying
            std::map<int, std::string> snapshot;
            {
                std::lock_guard<std::mutex> lock(memtable_mutex); // FIX #5: Lock during snapshot
                snapshot = memtable;
                memtable.clear();
            }

            // Actual disk I/O happens outside the lock
            {
                std::ofstream disk_file(filename);
                if (!disk_file) {
                    std::cerr << "Warning: could not open " << filename << " for writing\n";
                } else {
                    for (const auto& [k, v] : snapshot) {
                        disk_file << k << ":" << v << "\n";
                    }
                }
            } // disk_file closed here via RAII

            // Signal writer to resume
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
    std::cout << "Starting Mini-LSM Database Benchmark (" << RUN_TIME_SEC << "s)...\n";

    std::thread writer(memtable_writer_thread, 0);
    std::thread compactor(compaction_thread, 1);

    std::this_thread::sleep_for(std::chrono::seconds(RUN_TIME_SEC));
    running = false;

    writer.join();
    compactor.join();

    std::cout << "------------------------------------------------\n";
    std::cout << "Total Memtable Inserts (Throughput): " << total_inserts << "\n";
    std::cout << "------------------------------------------------\n";

    // FIX #6: Use std::filesystem instead of system() for cleanup
    shm_unlink(SHM_NAME);
    for (const auto& entry : std::filesystem::directory_iterator(".")) {
        const auto& path = entry.path();
        if (path.extension() == ".dat" &&
            path.filename().string().rfind("sstable_", 0) == 0) {
            std::filesystem::remove(path);
        }
    }

    return 0;
}