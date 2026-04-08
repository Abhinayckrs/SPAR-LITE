use nix::libc;
use nix::sched::{sched_setaffinity, CpuSet};
use nix::unistd::Pid;
use std::sync::atomic::{AtomicU64, Ordering};
use std::{ptr, thread, time::Duration};

// ─── Constants ────────────────────────────────────────────────────────────────
const MAX_THREADS: usize = 1024;

// The daemon can monitor either workload — just change this constant:
//   "/spar_lite_lsm_shm\0"   → lsm_workload  (2 threads)
//   "/spar_lite_bench_shm\0" → main.cpp bench (4 threads)
const SHM_NAME: &str = "/spar_lite_lsm_shm\0";

// FIX #1: Named constant instead of magic number so it's easy to change
//   and matches the workload being monitored
const WORKLOAD_THREAD_COUNT: usize = 2; // 2 for LSM, 4 for bench

// Phase values — must match the C++ side
const PHASE_COMPUTE: u8 = 0; // → P-Core
const PHASE_IO: u8      = 1; // → E-Core

// FIX #2: Max valid phase — used to validate incoming payloads
const PHASE_MAX: u8 = 1;

fn main() {
    // ── Detect CPU topology ────────────────────────────────────────────────
    // FIX #3: Query the number of online CPUs at runtime instead of hardcoding
    let num_cpus = unsafe { libc::sysconf(libc::_SC_NPROCESSORS_ONLN) } as usize;
    if num_cpus < 2 {
        eprintln!(
            "WARNING: Only {} CPU core(s) detected. \
             Both phases will be pinned to core 0.",
            num_cpus
        );
    }

    // Determine which cores to use based on what's available.
    // On a hybrid CPU (P+E cores), these should ideally be a P-Core and E-Core.
    // Here we use core 0 for compute and core 1 (if available) for I/O.
    // For production use, replace with proper hybrid topology detection
    // via /sys/devices/system/cpu/cpu*/topology/core_type or similar.
    let core_for_phase = |phase: u8| -> usize {
        match phase {
            PHASE_COMPUTE => 0,
            PHASE_IO      => if num_cpus > 1 { 1 } else { 0 },
            _             => 0,
        }
    };

    println!("SPAR-Lite Rust Daemon starting...");
    println!("  Monitoring: {}", SHM_NAME.trim_end_matches('\0'));
    println!("  Watching {} thread slot(s)", WORKLOAD_THREAD_COUNT);
    println!("  Available CPU cores: {}", num_cpus);

    unsafe {
        // ── Attach to shared memory ────────────────────────────────────────
        let mut shm_fd: i32 = -1;
        while shm_fd < 0 {
            shm_fd = libc::shm_open(
                SHM_NAME.as_ptr() as *const i8,
                libc::O_RDONLY,
                0o666,
            );
            if shm_fd < 0 {
                eprintln!("Waiting for C++ workload to create shared memory...");
                thread::sleep(Duration::from_millis(500));
            }
        }

        let size = MAX_THREADS * std::mem::size_of::<AtomicU64>();
        let ptr = libc::mmap(
            ptr::null_mut(),
            size,
            libc::PROT_READ,
            libc::MAP_SHARED,
            shm_fd,
            0,
        );

        if ptr == libc::MAP_FAILED {
            eprintln!("CRITICAL ERROR: Failed to map shared memory!");
            libc::close(shm_fd);
            return;
        }

        // fd can be closed after mmap — mapping stays valid
        libc::close(shm_fd);

        let shared_state: *const AtomicU64 = ptr as *const AtomicU64;
        println!("Attached to shared memory. Monitoring phases...\n");

        // FIX #4: Use u64 for last_known_state to match payload type
        // Initialize to u64::MAX so any real phase (0 or 1) triggers on first read
        let mut last_known_state = [u64::MAX; MAX_THREADS];

        loop {
            for i in 0..WORKLOAD_THREAD_COUNT {  // FIX #5: Use named constant, not magic 2
                let payload = (*shared_state.add(i)).load(Ordering::Acquire);

                // Unpack: upper 32 bits = OS TID, lower 8 bits = phase
                let tid           = (payload >> 32) as i32;
                let current_phase = (payload & 0xFF) as u8;

                // FIX #6: Validate payload before acting on it
                //   - tid must be a plausible kernel TID (> 1, since 1 is init)
                //   - phase must be within the known range
                //   - payload must not be the zero sentinel (uninitialized slot)
                if payload == 0 || tid <= 1 || current_phase > PHASE_MAX {
                    continue;
                }

                if payload != last_known_state[i] {
                    println!(
                        "Thread slot {} (TID: {}) → Phase {} ({})",
                        i,
                        tid,
                        current_phase,
                        if current_phase == PHASE_COMPUTE { "COMPUTE → P-Core" } else { "I/O → E-Core" }
                    );

                    // ── Pin the thread to the appropriate CPU core ─────────
                    let target_core = core_for_phase(current_phase); // FIX #7: Runtime-safe

                    let mut cpuset = CpuSet::new();
                    if let Err(e) = cpuset.set(target_core) {
                        eprintln!("  → Could not build CpuSet for core {}: {}", target_core, e);
                        last_known_state[i] = payload;
                        continue;
                    }

                    match sched_setaffinity(Pid::from_raw(tid), &cpuset) {
                        Ok(_) => println!(
                            "  → Pinned TID {} to CPU core {}",
                            tid, target_core
                        ),
                        Err(e) => eprintln!(
                            "  → Failed to pin TID {} to core {}: {} \
                             (thread may have already exited)",
                            tid, target_core, e
                        ),
                    }

                    last_known_state[i] = payload;
                }
            }

            // Poll every 10µs — fast enough to catch phase transitions
            thread::sleep(Duration::from_micros(10));
        }

        // (unreachable in this daemon, but good practice)
        // libc::munmap(ptr, size);
    }
}