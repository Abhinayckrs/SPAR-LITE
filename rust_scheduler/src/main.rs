use std::os::unix::net::{UnixListener, UnixStream};
use std::io::{BufReader, BufRead};
use std::thread;
use std::fs;
use std::path::Path;
use nix::sched::{sched_setaffinity, CpuSet};
use nix::unistd::Pid;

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
