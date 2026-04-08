//use std::os::unix::net::{UnixListener, UnixStream};
//use std::io::{BufReader, BufRead};
//use std::thread;
//use std::fs;
//use std::path::Path;
//use nix::sched::{sched_setaffinity, CpuSet};
use nix::unistd::Pid;
use nix::libc;

/*

Old Rust Daemon where we were using UDS socket streams to test the count of the I-O Phase 
const SOCKET_PATH: &str = "/tmp/spar.sock";

fn main() {
    if Path::new(SOCKET_PATH).exists() {
        let _ = fs::remove_file(SOCKET_PATH);
    }

    let listener = UnixListener::bind(SOCKET_PATH).expect("Failed to bind socket");
    println!("Rust scheduler listening on {}", SOCKET_PATH);

    for stream in listener.incoming() {
        match stream {
            Ok(stream) => { thread::spawn(|| handle_connection(stream)); }
            Err(e) => eprintln!("Connection failed: {}", e),
        }
    }
}

fn handle_connection(stream: UnixStream) {
    let mut reader = BufReader::new(stream);
    let mut buffer = String::new();

    if let Ok(_) = reader.read_line(&mut buffer) {
        let parts: Vec<&str> = buffer.trim().split(',').collect();
        if parts.len() == 2 {
            if let Ok(tid) = parts[0].parse::<i32>() {
                let phase = parts[1];
                let target_core = match phase {
                    "compute" => 0,
                    "io"      => 1,
                    _         => return,
                };

                let mut cpu_set = CpuSet::new();
                if let Ok(_) = cpu_set.set(target_core) {
                    let pid = Pid::from_raw(tid);
                    match sched_setaffinity(pid, &cpu_set) {
                        Ok(_) => println!("Moved Thread {} to Core {} ({})", tid, target_core, phase),
                        Err(e) => eprintln!("Failed to move Thread {}: {}", tid, e),
                    }
                }
            }
        }
    }
}
    */

use std::sync::atomic::{AtomicU64, Ordering}; // Changed to AtomicU64
use std::{ptr, thread, time::Duration};
use nix::sched::{sched_setaffinity, CpuSet};
//use nix::unistd::Pid;

const MAX_THREADS: usize = 1024;
const SHM_NAME: &str = "/spar_lite_shm\0";

fn main() {
    println!("SPAR-Lite Rust Daemon waiting for LSM Workload...");

    unsafe {
        let mut shm_fd = -1;
        while shm_fd < 0 {
            shm_fd = libc::shm_open(SHM_NAME.as_ptr() as *const i8, libc::O_RDONLY, 0666);
            if shm_fd < 0 {
                thread::sleep(Duration::from_millis(500));
            }
        }

        let size = MAX_THREADS * std::mem::size_of::<AtomicU64>(); // 64-bit
        let ptr = libc::mmap(ptr::null_mut(), size, libc::PROT_READ, libc::MAP_SHARED, shm_fd, 0);

        if ptr == libc::MAP_FAILED {
            eprintln!("CRITICAL ERROR: Failed to map shared memory!");
            return;
        }

        let shared_state: *const AtomicU64 = ptr as *const AtomicU64;
        println!("Attached to Shared Memory successfully! Monitoring Phases...");

        // Start at 255 so Phase '0' registers as a change!
        let mut last_known_state = [255u8; MAX_THREADS];

        loop {
            for i in 0..2 { // We have 2 threads in our LSM workload
                let payload = (*shared_state.add(i)).load(Ordering::Acquire);
                
                // Unpack the 64-bit integer back into TID and Phase
                let tid = (payload >> 32) as i32;
                let current_phase = (payload & 0xFF) as u8;
                
                if current_phase != last_known_state[i] && tid > 0 {
                    println!("Workload Thread {} (TID: {}) entering Phase {}", i, tid, current_phase);
                    
                    // --- THE ACTUAL KERNEL PINNING ---
                    let mut cpuset = CpuSet::new();
                    let target_core = if current_phase == 0 { 0 } else { 1 };
                    cpuset.set(target_core).unwrap();

                    match sched_setaffinity(Pid::from_raw(tid), &cpuset) {
                        Ok(_) => println!("  -> Successfully pinned TID {} to CPU Core {}", tid, target_core),
                        Err(e) => eprintln!("  -> Failed to pin TID {}: {}", tid, e),
                    }
                    
                    last_known_state[i] = current_phase;
                }
            }
            thread::sleep(Duration::from_micros(10)); 
        }
    }
}