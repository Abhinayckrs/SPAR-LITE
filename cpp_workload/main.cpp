#include <iostream>
#include <thread>
#include <vector>
#include <chrono>
#include <atomic>
#include <fstream>       // FIX #1: Added for real I/O in the I/O phase
#include <string>
#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>
#include <sys/syscall.h> // FIX #2: Added so we can get the real OS TID

// ─── Constants ───────────────────────────────────────────────────────────────
const int   MAX_THREADS = 1024;
const char* SHM_NAME    = "/spar_lite_bench_shm"; // FIX #3: Unique name, no collision with lsm_workload

// ─── Phases (must match Rust daemon's understanding) ─────────────────────────
//   Phase 0 → Compute (P-Core)
//   Phase 1 → I/O    (E-Core)
constexpr uint8_t PHASE_COMPUTE = 0;
constexpr uint8_t PHASE_IO      = 1;

// ─── Globals ─────────────────────────────────────────────────────────────────
std::atomic<bool>      running(true);
std::atomic<long long> total_phases_completed(0);

// FIX #4: Use uint64_t to pack TID + phase — matches lsm_workload.cpp and the Rust daemon
std::atomic<uint64_t>* shared_state = nullptr;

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

    // FIX #5: Close fd after mmap — mapping stays valid, no fd leak
    close(shm_fd);

    shared_state = static_cast<std::atomic<uint64_t>*>(ptr);

    // Zero-initialize so Rust daemon starts from a known state
    for (int i = 0; i < MAX_THREADS; ++i) {
        shared_state[i].store(0, std::memory_order_relaxed);
    }
}

// Pack real OS TID + phase into a 64-bit payload for zero-copy signaling
void notify_scheduler_fast(int local_thread_id, uint8_t phase) {
    pid_t    tid     = static_cast<pid_t>(syscall(SYS_gettid));
    uint64_t payload = (static_cast<uint64_t>(tid) << 32) | phase;
    shared_state[local_thread_id].store(payload, std::memory_order_release);
}

// ─── Worker Thread ────────────────────────────────────────────────────────────
void worker_thread(int local_thread_id) {
    // Unique temp filename per thread so threads don't stomp each other's files
    std::string io_filename = "bench_io_thread_" + std::to_string(local_thread_id) + ".tmp";

    while (running) {
        // ── COMPUTE PHASE ──────────────────────────────────────────────────
        // Signal SPAR-Lite: pin this thread to P-Core
        notify_scheduler_fast(local_thread_id, PHASE_COMPUTE);

        long long sum = 0;
        for (volatile int i = 0; i < 500000; ++i) sum += i;

        // ── I/O PHASE ──────────────────────────────────────────────────────
        // Signal SPAR-Lite: pin this thread to E-Core
        notify_scheduler_fast(local_thread_id, PHASE_IO);

        // FIX #6: Actual disk I/O — previously this was just another CPU loop
        {
            std::ofstream f(io_filename, std::ios::trunc);
            if (f) {
                f << "thread=" << local_thread_id
                  << " sum=" << sum << "\n";
            }
        }
        // Small read-back to simulate real I/O round-trip
        {
            std::ifstream f(io_filename);
            std::string line;
            std::getline(f, line);
            (void)line; // suppress unused warning
        }

        total_phases_completed++;
    }

    // Clean up this thread's temp file
    std::remove(io_filename.c_str());
}

// ─── Main ─────────────────────────────────────────────────────────────────────
int main() {
    const int NUM_THREADS  = 4;
    const int RUN_TIME_SEC = 10;

    std::cout << "Initializing Shared Memory...\n";
    init_shared_memory();

    std::cout << "Starting Benchmark (" << RUN_TIME_SEC << "s)...\n";

    std::vector<std::thread> threads;
    threads.reserve(NUM_THREADS);
    for (int i = 0; i < NUM_THREADS; ++i) {
        threads.emplace_back(worker_thread, i);
    }

    std::this_thread::sleep_for(std::chrono::seconds(RUN_TIME_SEC));
    running = false;

    for (auto& t : threads) t.join();

    std::cout << "------------------------------------------------\n";
    std::cout << "Total Phases Completed: " << total_phases_completed << "\n";
    std::cout << "------------------------------------------------\n";

    shm_unlink(SHM_NAME);
    return 0;
}