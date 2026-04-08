#include <iostream>
#include <thread>
#include <vector>
#include <chrono>
#include <atomic>
#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>

const int MAX_THREADS = 1024;
const char* SHM_NAME = "/spar_lite_shm";

// Global stop signal and score counter
std::atomic<bool> running(true);
std::atomic<long long> total_phases_completed(0);

// Pointer to our shared memory block
std::atomic<uint8_t>* shared_state = nullptr;

void init_shared_memory() {
    // 1. Ask OS for shared memory block
    int shm_fd = shm_open(SHM_NAME, O_CREAT | O_RDWR, 0666);
    
    // 2. Set the size of the block
    size_t size = MAX_THREADS * sizeof(std::atomic<uint8_t>);
    ftruncate(shm_fd, size);
    
    // 3. Map it directly into our C++ memory space
    void* ptr = mmap(0, size, PROT_WRITE | PROT_READ, MAP_SHARED, shm_fd, 0);
    shared_state = static_cast<std::atomic<uint8_t>*>(ptr);
}

void notify_scheduler_fast(int local_thread_id, uint8_t phase) {
    // ZERO SYSTEM CALLS. ZERO KERNEL INVOLVEMENT.
    // memory_order_release ensures the CPU flushes this write immediately.
    shared_state[local_thread_id].store(phase, std::memory_order_release);
}

// The updated worker thread!
void worker_thread(int local_thread_id) {
    while (running) {
        // --- COMPUTE PHASE ---
        // 0 represents 'compute'
        notify_scheduler_fast(local_thread_id, 0);
        long long sum = 0;
        for (volatile int i = 0; i < 500000; ++i) sum += i; 

        // --- I/O PHASE ---
        // 1 represents 'io'
        notify_scheduler_fast(local_thread_id, 1);
        for (volatile int i = 0; i < 200000; ++i) sum += i; 
        
        // Count this job as "Done"
        total_phases_completed++;
    }
}

int main() {
    const int NUM_THREADS = 4;
    const int RUN_TIME_SEC = 10;

    // 1. CRITICAL: Initialize the shared RAM before any thread starts
    std::cout << "Initializing Shared Memory..." << std::endl;
    init_shared_memory(); 

    std::cout << "Starting Benchmark (" << RUN_TIME_SEC << "s)..." << std::endl;
    
    // 2. Start the workers
    std::vector<std::thread> threads;
    for (int i = 0; i < NUM_THREADS; ++i) {
        // Pass 'i' as the local thread ID so they write to different array slots
        threads.emplace_back(worker_thread, i); 
    }

    // Run for fixed time
    std::this_thread::sleep_for(std::chrono::seconds(RUN_TIME_SEC));
    running = false; // Stop threads

    for (auto& thread : threads) thread.join();

    std::cout << "------------------------------------------------" << std::endl;
    std::cout << "Total Phases Completed: " << total_phases_completed << std::endl;
    std::cout << "------------------------------------------------" << std::endl;

    // 3. Clean up the RAM
    shm_unlink(SHM_NAME);

    return 0;
}