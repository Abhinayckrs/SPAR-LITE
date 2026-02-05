CC = g++
CFLAGS = -std=c++17 -pthread
CPP_SRC = cpp_workload/main.cpp
RUST_DIR = rust_scheduler
RUST_BIN = $(RUST_DIR)/target/debug/rust_scheduler

.PHONY: all clean run

all: cpp rust

cpp:
	$(CC) $(CFLAGS) -o workload_exec $(CPP_SRC)

rust:
	cd $(RUST_DIR) && cargo build

clean:
	rm -f workload_exec
	cd $(RUST_DIR) && cargo clean

run: all
	@echo "Starting Rust Scheduler..."
	@$(RUST_BIN) & PID=$$!; \
	sleep 1; \
	echo "Starting C++ Workload..."; \
	./workload_exec; \
	kill $$PID
