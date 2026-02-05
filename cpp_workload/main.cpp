#include <iostream>
#include <thread>
#include <vector>
#include <chrono>
#include <string>
#include <cstring>
#include <atomic>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include <sys/syscall.h>

// Global stop signal and score counter
std::atomic<bool> running(true);
std::atomic<long long> total_phases_completed(0);

pid_t get_thread_id() { return syscall(SYS_gettid); }

void notify_scheduler(pid_t tid, const std::string& phase) {
    const char* socket_path = "/tmp/spar.sock";
    int sock = socket(AF_UNIX, SOCK_STREAM, 0);
    if (sock < 0) return;

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    strncpy(addr.sun_path, socket_path, sizeof(addr.sun_path) - 1);

    // If we can't connect, we just return (Standard Linux Scheduling)
    if (connect(sock, (struct sockaddr*)&addr, sizeof(addr)) == 0) {
        std::string message = std::to_string(tid) + "," + phase + "\n";
        send(sock, message.c_str(), message.size(), 0);
    }
    close(sock);
}

// Emulate mixed workload: Matrix Math (Compute) vs Memory Copy (I/O-ish)
void worker_thread() {
    pid_t tid = get_thread_id();
    while (running) {
        // --- COMPUTE PHASE ---
        notify_scheduler(tid, "compute");
        long long sum = 0;
        // Heavy Math (Fibonacci-ish)
        for (volatile int i = 0; i < 500000; ++i) sum += i; 

        // --- I/O PHASE ---
        notify_scheduler(tid, "io");
        // Memory Bound / Latency Simulation
        for (volatile int i = 0; i < 200000; ++i) sum += i; 
        
        // Count this job as "Done"
        total_phases_completed++;
    }
}

int main() {
    const int NUM_THREADS = 4;
    const int RUN_TIME_SEC = 10;

    std::cout << "Starting Benchmark (" << RUN_TIME_SEC << "s)..." << std::endl;
    
    std::vector<std::thread> threads;
    for (int i = 0; i < NUM_THREADS; ++i) threads.emplace_back(worker_thread);

    // Run for fixed time
    std::this_thread::sleep_for(std::chrono::seconds(RUN_TIME_SEC));
    running = false; // Stop threads

    for (auto& thread : threads) thread.join();

    std::cout << "------------------------------------------------" << std::endl;
    std::cout << "Total Phases Completed: " << total_phases_completed << std::endl;
    std::cout << "------------------------------------------------" << std::endl;

    return 0;
}