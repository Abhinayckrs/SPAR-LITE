#include <iostream>
#include <thread>
#include <vector>
#include <chrono>
#include <atomic>
#include <map>
#include <fstream>
#include <string>
#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>
#include <sys/syscall.h>

const int MAX_THREADS = 1024;
const char* SHM_NAME = "/spar_lite_shm";

// Global stop signal
std::atomic<bool> running(true);

// Shared memory pointer for SPAR-Lite
std::atomic<uint64_t>* shared_state = nullptr;

// --- Mini-LSM Database State ---
std::map<int, std::string> memtable;
std::atomic<bool> time_to_flush(false);
std::atomic<long long> total_inserts(0);

// Initialize zero-copy shared memory
void init_shared_memory() {
    int shm_fd = shm_open(SHM_NAME, O_CREAT | O_RDWR, 0666);
    size_t size = MAX_THREADS * sizeof(std::atomic<uint64_t>); // Updated to 64-bit
    ftruncate(shm_fd, size);
    void* ptr = mmap(0, size, PROT_WRITE | PROT_READ, MAP_SHARED, shm_fd, 0);
    shared_state = static_cast<std::atomic<uint64_t>*>(ptr);
}

void notify_scheduler_fast(int local_thread_id, uint8_t phase) {
    // Get the actual OS Thread ID
    pid_t tid = syscall(SYS_gettid); 
    
    // Pack the TID and the phase into a single 64-bit integer
    uint64_t payload = ((uint64_t)tid << 32) | phase;
    
    // Send it to Rust in 1 nanosecond
    shared_state[local_thread_id].store(payload, std::memory_order_release);
}

// THREAD 1: The Client Handler (Foreground / Compute)
void memtable_writer_thread(int local_thread_id) {
    // 1. Tell SPAR-Lite to pin this to the P-Core (Phase 0)
    notify_scheduler_fast(local_thread_id, 0); 
    
    int key = 0;
    while (running) {
        if (!time_to_flush) {
            // Simulate CPU-heavy Tree balancing / inserting
            memtable[key] = "Database_Value_Payload_String"; 
            key++;
            total_inserts++;
            
            // Trigger background flush every 50,000 inserts
            if (key % 50000 == 0) {
                time_to_flush = true;
                // Yield briefly so we don't spin-lock the CPU while waiting
                std::this_thread::sleep_for(std::chrono::microseconds(50));
            }
        } else {
            // Wait for compactor to finish
            std::this_thread::sleep_for(std::chrono::microseconds(50));
        }
    }
}

// THREAD 2: The Compactor (Background / I/O)
void compaction_thread(int local_thread_id) {
    // 1. Tell SPAR-Lite to pin this to the E-Core (Phase 1)
    notify_scheduler_fast(local_thread_id, 1);
    
    int flush_count = 0;
    while (running) {
        if (time_to_flush) {
            // 2. Simulate Heavy Disk I/O 
            std::string filename = "sstable_" + std::to_string(flush_count++) + ".dat";
            std::ofstream disk_file(filename);
            
            // Write the memory to "disk"
            for(const auto& pair : memtable) {
                disk_file << pair.first << ":" << pair.second << "\n";
            }
            disk_file.close();
            
            // 3. Clear memory and tell writer to resume
            memtable.clear();
            time_to_flush = false; 
        } else {
            // Sleep while waiting for memtable to fill up
            std::this_thread::sleep_for(std::chrono::microseconds(500));
        }
    }
}

int main() {
    // 1. Initialize the shared RAM before threads start
    std::cout << "Initializing Shared Memory for LSM Workload..." << std::endl;
    init_shared_memory(); 

    const int RUN_TIME_SEC = 10;
    std::cout << "Starting Mini-LSM Database Benchmark (" << RUN_TIME_SEC << "s)..." << std::endl;
    
    // 2. Start the specialized workers
    // Thread 0 is the Writer, Thread 1 is the Compactor
    std::thread writer(memtable_writer_thread, 0);
    std::thread compactor(compaction_thread, 1);

    // 3. Run for fixed time
    std::this_thread::sleep_for(std::chrono::seconds(RUN_TIME_SEC));
    running = false; // Stop threads

    writer.join();
    compactor.join();

    std::cout << "------------------------------------------------" << std::endl;
    std::cout << "Total Memtable Inserts (Throughput): " << total_inserts << std::endl;
    std::cout << "------------------------------------------------" << std::endl;

    // 4. Clean up the RAM and generated files
    shm_unlink(SHM_NAME);
    system("rm -f sstable_*.dat"); // Cleans up the dummy disk files

    return 0;
}