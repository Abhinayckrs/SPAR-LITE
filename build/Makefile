CC = g++
CFLAGS = -std=c++17 -pthread
CPP_SRC = cpp_workload/main.cpp 
# Note: I removed workload.cpp from source list since we merged it

RUST_DIR = rust_scheduler
RUST_BIN = $(RUST_DIR)/target/debug/rust_scheduler

.PHONY: all clean run

all: cpp rust

cpp:
	$(CC) $(CFLAGS) -o cpp_workload $(CPP_SRC)

rust:
	cd $(RUST_DIR) && cargo build

clean:
	rm -f cpp_workload
	cd $(RUST_DIR) && cargo clean

# The magic run command
run: all
	@echo "Starting Rust Scheduler..."
	@$(RUST_BIN) & PID=$$!; \
	sleep 1; \
	echo "Starting C++ Workload..."; \
	./cpp_workload; \
	kill $$PID