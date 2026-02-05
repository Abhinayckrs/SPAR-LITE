# SPAR-Lite

SPAR-Lite is a Linux-based project that demonstrates cooperative scheduling between a C++ workload and an external Rust scheduler. The project utilizes Unix Domain Sockets for communication between the C++ threads and the Rust scheduler, allowing for efficient management of compute and I/O phases.

## Project Structure

```
SPAR-Lite
├── cpp_workload
│   ├── main.cpp
│   ├── workload.hpp
│   └── workload.cpp
├── rust_scheduler
│   ├── src
│   │   ├── main.rs
│   │   ├── scheduler.rs
│   │   └── lib.rs
│   └── Cargo.toml
├── build
│   └── Makefile
├── README.md
└── LICENSE
```

## Components

### C++ Workload

- **main.cpp**: The entry point for the C++ workload. It spawns four worker threads that alternate between compute and I/O phases, notifying the Rust scheduler via Unix Domain Sockets.
- **workload.hpp**: Header file declaring the `notify_scheduler` function for socket communication with the Rust scheduler.
- **workload.cpp**: Implementation of the `notify_scheduler` function, handling socket connections and data transmission.

### Rust Scheduler

- **main.rs**: The entry point for the Rust scheduler. It creates and binds a Unix Domain Socket at `/tmp/spar.sock`, listens for incoming connections, and processes received data to manage thread scheduling.
- **scheduler.rs**: Contains logic for handling incoming connections and scheduling policies, including the `sched_setaffinity` function to pin threads to CPU cores.
- **lib.rs**: Library entry point, exporting necessary functions and types for the Rust scheduler.
- **Cargo.toml**: Configuration file for the Rust project, specifying dependencies such as the `nix` crate for system calls.

### Build System

- **Makefile**: Orchestrates the build process for both C++ and Rust components, providing targets for building, cleaning, and running the projects.

## Setup Instructions

1. **Clone the Repository**: 
   ```
   git clone <repository-url>
   cd SPAR-Lite
   ```

2. **Build the C++ Workload**:
   Navigate to the `build` directory and run:
   ```
   make
   ```

3. **Build the Rust Scheduler**:
   Navigate to the `rust_scheduler` directory and run:
   ```
   cargo build
   ```

4. **Run the Rust Scheduler**:
   Execute the Rust scheduler:
   ```
   cargo run
   ```

5. **Run the C++ Workload**:
   Execute the C++ workload:
   ```
   ./cpp_workload
   ```

## License

This project is licensed under the MIT License. See the LICENSE file for more details.