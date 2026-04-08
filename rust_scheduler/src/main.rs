// main.rs — SPAR-LITE Control Plane Daemon
//
// Monitors shared memory for phase changes from C++ workloads,
// then calls sched_setaffinity to pin threads to the right cores.
//
// i5-12400 core assignment:
//   Core 0 → PHASE_COMPUTE (0) — fastest P-Core, kept clean for hot path
//   Core 5 → PHASE_IO (1) + PHASE_MEMORY (2) — background work isolation
//
// Phase protocol (must match lsm_workload.cpp):
//   Payload = upper 32 bits: OS TID | lower 8 bits: phase
//   0 = COMPUTE, 1 = IO, 2 = MEMORY

use nix::libc;
use nix::sched::{sched_setaffinity, CpuSet};
use nix::unistd::Pid;
use std::sync::atomic::{AtomicU64, Ordering};
use std::{ptr, thread, time::Duration};

// ─── Constants ────────────────────────────────────────────────────────────────
const MAX_THREADS: usize = 1024;
const SHM_NAME: &str     = "/spar_lite_lsm_shm\0";

// Number of worker threads in the monitored workload
// 2 for lsm_workload (writer + compactor)
// 4 for main.cpp bench — change this when switching workloads
const WORKLOAD_THREAD_COUNT: usize = 2;

// ─── Phase Constants ──────────────────────────────────────────────────────────
const PHASE_COMPUTE: u8 = 0;
const PHASE_IO:      u8 = 1;
const PHASE_MEMORY:  u8 = 2;
const PHASE_MAX:     u8 = 2; // Highest valid phase — used for validation

// ─── i5-12400 Core Topology ───────────────────────────────────────────────────
// 6 P-Cores, no E-Cores.
// We carve out two roles manually:
//   HOT_CORE  = Core 0 — exclusive to compute (Phase 0)
//   COLD_CORE = Core 5 — background work (Phase 1 + Phase 2)
//
// Why Core 5 for background?
//   Keeps cores 1-4 free for the OS + other processes.
//   Core 0 stays in its own NUMA-local L2 with no cache pollution from I/O.
const HOT_CORE:  usize = 0; // COMPUTE
const COLD_CORE: usize = 5; // IO + MEMORY

// ─── Core Selection ───────────────────────────────────────────────────────────
fn core_for_phase(phase: u8, num_cpus: usize) -> usize {
    let target = match phase {
        PHASE_COMPUTE => HOT_CORE,
        PHASE_IO      => COLD_CORE,
        PHASE_MEMORY  => COLD_CORE, // Memory-bound → same isolation as I/O
        _             => HOT_CORE,
    };
    // Safety clamp: never request a core that doesn't exist on this machine
    target.min(num_cpus.saturating_sub(1))
}

fn phase_name(phase: u8) -> &'static str {
    match phase {
        PHASE_COMPUTE => "COMPUTE → Core 0 (hot)",
        PHASE_IO      => "IO      → Core 5 (bg)",
        PHASE_MEMORY  => "MEMORY  → Core 5 (bg)",
        _             => "UNKNOWN",
    }
}

// ─── Main ─────────────────────────────────────────────────────────────────────
fn main() {
    // Query available CPUs at runtime — guards against running on a VM/container
    // with fewer cores than the hardcoded topology assumes
    let num_cpus = unsafe { libc::sysconf(libc::_SC_NPROCESSORS_ONLN) } as usize;

    println!("╔══════════════════════════════════════════╗");
    println!("║        SPAR-LITE Control Daemon          ║");
    println!("╚══════════════════════════════════════════╝");
    println!("  SHM target  : {}", SHM_NAME.trim_end_matches('\0'));
    println!("  Watching    : {} thread slot(s)", WORKLOAD_THREAD_COUNT);
    println!("  Online CPUs : {}", num_cpus);
    println!("  Core map    : Phase 0 → Core {}  |  Phase 1,2 → Core {}",
             HOT_CORE, COLD_CORE.min(num_cpus - 1));

    if num_cpus <= COLD_CORE {
        eprintln!(
            "WARNING: Only {} cores available. COLD_CORE ({}) clamped to core {}.",
            num_cpus, COLD_CORE, num_cpus - 1
        );
    }

    unsafe {
        // ── Wait for C++ workload to create shared memory ──────────────────
        let mut shm_fd: i32 = -1;
        while shm_fd < 0 {
            shm_fd = libc::shm_open(
                SHM_NAME.as_ptr() as *const i8,
                libc::O_RDONLY,
                0o666,
            );
            if shm_fd < 0 {
                eprintln!("  Waiting for C++ workload to create shared memory...");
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
            eprintln!("CRITICAL: mmap failed!");
            libc::close(shm_fd);
            return;
        }

        libc::close(shm_fd); // mapping stays valid after fd is closed

        let shared_state: *const AtomicU64 = ptr as *const AtomicU64;
        println!("\n  ✓ Attached to shared memory. Monitoring phases...\n");

        // Initialize to u64::MAX so ANY real first payload triggers an action
        let mut last_known_state = [u64::MAX; MAX_THREADS];

        loop {
            for i in 0..WORKLOAD_THREAD_COUNT {
                let payload = (*shared_state.add(i)).load(Ordering::Acquire);

                // ── Payload validation ─────────────────────────────────────
                // Reject: zero sentinel (slot not yet written by C++)
                //         tid <= 1  (init process — impossible in practice)
                //         phase > PHASE_MAX (garbage / uninitialized memory)
                let tid           = (payload >> 32) as i32;
                let current_phase = (payload & 0xFF) as u8;

                if payload == 0 || tid <= 1 || current_phase > PHASE_MAX {
                    continue;
                }

                // ── Only act on a real phase transition ────────────────────
                if payload != last_known_state[i] {
                    let target_core = core_for_phase(current_phase, num_cpus);

                    println!(
                        "[Thread {:>2}] TID {:>6} → Phase {} ({})",
                        i, tid, current_phase, phase_name(current_phase)
                    );

                    // ── sched_setaffinity — the actual kernel pin ──────────
                    let mut cpuset = CpuSet::new();
                    match cpuset.set(target_core) {
                        Err(e) => {
                            eprintln!("  ✗ CpuSet::set({}) failed: {}", target_core, e);
                            last_known_state[i] = payload;
                            continue;
                        }
                        Ok(_) => {}
                    }

                    match sched_setaffinity(Pid::from_raw(tid), &cpuset) {
                        Ok(_) =>
                            println!("  ✓ Pinned TID {} → Core {}", tid, target_core),
                        Err(e) =>
                            // Not fatal — thread may have exited between signal and pin
                            eprintln!("  ✗ Pin failed for TID {} (may have exited): {}", tid, e),
                    }

                    last_known_state[i] = payload;
                }
            }

            // 10µs poll — fast enough to catch sub-millisecond phase transitions
            // without burning meaningful CPU in the daemon itself
            thread::sleep(Duration::from_micros(10));
        }
    }
}