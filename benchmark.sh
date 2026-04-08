#!/usr/bin/env bash
# =============================================================================
# SPAR-LITE Benchmarking Harness
# =============================================================================
# Runs three baselines × N repetitions and produces:
#   results/results.csv        — raw data, one row per run
#   results/summary.txt        — mean ± std-dev per baseline
#
# Baselines:
#   A — No pinning (raw Linux CFS scheduler)
#   B — Static pinning via taskset (same cores, but no phase awareness)
#   C — SPAR-LITE daemon active (dynamic, phase-aware pinning)
#
# Usage:
#   chmod +x benchmark.sh
#   ./benchmark.sh
#
# Requirements:
#   - lsm_workload compiled as ./lsm_exec
#   - SPAR-LITE Rust daemon compiled as ./spar_daemon
#   - taskset, bc, awk available (standard on Ubuntu)
#
# i5-12400 core layout used here:
#   Core 0 = COMPUTE (hot P-Core)
#   Core 5 = IO + MEMORY (background P-Core)
# =============================================================================

set -euo pipefail

# ─── Configuration ────────────────────────────────────────────────────────────
RUNS=5
BENCH_BINARY="./lsm_exec"
DAEMON_BINARY="./spar_daemon"
RESULTS_DIR="./results"
CSV_FILE="$RESULTS_DIR/results.csv"
SUMMARY_FILE="$RESULTS_DIR/summary.txt"
RUN_TIME_SEC=10          # Must match the value in lsm_workload.cpp

# i5-12400: Core 0 = hot compute, Core 5 = background
COMPUTE_CORE=0
BACKGROUND_CORE=5

# ─── Colours ─────────────────────────────────────────────────────────────────
RED='\033[0;31m'; GREEN='\033[0;32m'; YELLOW='\033[1;33m'
CYAN='\033[0;36m'; BOLD='\033[1m'; RESET='\033[0m'

# ─── Sanity Checks ────────────────────────────────────────────────────────────
check_dependencies() {
    echo -e "${CYAN}[*] Checking dependencies...${RESET}"

    if [[ ! -x "$BENCH_BINARY" ]]; then
        echo -e "${RED}[✗] Benchmark binary not found: $BENCH_BINARY${RESET}"
        echo "    Compile with: g++ -O2 -std=c++20 -o lsm_exec lsm_workload.cpp -lpthread -lrt"
        exit 1
    fi

    if [[ ! -x "$DAEMON_BINARY" ]]; then
        echo -e "${RED}[✗] Daemon binary not found: $DAEMON_BINARY${RESET}"
        echo "    Compile with: cargo build --release && cp target/release/spar_lite_daemon ./spar_daemon"
        exit 1
    fi

    for cmd in taskset bc awk; do
        if ! command -v "$cmd" &>/dev/null; then
            echo -e "${RED}[✗] Required command not found: $cmd${RESET}"
            exit 1
        fi
    done

    # Verify cores exist on this machine
    local max_core
    max_core=$(nproc --all)
    if [[ $BACKGROUND_CORE -ge $max_core ]]; then
        echo -e "${YELLOW}[!] WARNING: Core $BACKGROUND_CORE not available (only $max_core cores).${RESET}"
        echo -e "${YELLOW}    Adjusting BACKGROUND_CORE to $((max_core - 1))${RESET}"
        BACKGROUND_CORE=$((max_core - 1))
    fi

    echo -e "${GREEN}[✓] All checks passed.${RESET}"
    echo
}

# ─── Cleanup Helper ───────────────────────────────────────────────────────────
kill_daemon() {
    if [[ -n "${DAEMON_PID:-}" ]]; then
        kill "$DAEMON_PID" 2>/dev/null || true
        wait "$DAEMON_PID" 2>/dev/null || true
        DAEMON_PID=""
    fi
}

cleanup_shm() {
    # Remove shared memory segment if it exists from a crashed previous run
    rm -f /dev/shm/spar_lite_lsm_shm 2>/dev/null || true
}

cleanup_sstables() {
    rm -f sstable_*.dat 2>/dev/null || true
}

# ─── Extract Throughput from Binary Output ────────────────────────────────────
# Parses:  "Total Memtable Inserts (Throughput): 24950000"
extract_inserts() {
    local output="$1"
    echo "$output" | grep -oP 'Total Memtable Inserts \(Throughput\): \K[0-9]+'
}

# ─── Single Run Helper ────────────────────────────────────────────────────────
run_once() {
    local label="$1"     # A / B / C
    local run_num="$2"   # 1 .. RUNS

    echo -e "  ${YELLOW}Run $run_num/$RUNS${RESET}..."

    cleanup_shm
    cleanup_sstables

    local output
    case "$label" in
        A)
            # Baseline A: pure CFS, no pinning
            output=$("$BENCH_BINARY" 2>&1)
            ;;
        B)
            # Baseline B: static taskset pinning, no daemon
            # Writer (thread 0) → Core 0, Compactor (thread 1) → Core 5
            # taskset on the whole process; individual thread affinity
            # is then set by taskset at process level and both threads
            # share the allowed set. We split them per-thread using
            # a wrapper that the binary itself honours via $TASKSET_CORES.
            # Since we can't split taskset per-thread externally without
            # modifying the binary, we pin the whole process to both cores
            # so the OS can schedule freely within {0,5} — this is the
            # fairest static comparison: same cores, no phase awareness.
            output=$(taskset -c ${COMPUTE_CORE},${BACKGROUND_CORE} "$BENCH_BINARY" 2>&1)
            ;;
        C)
            # Baseline C: SPAR-LITE daemon active
            "$DAEMON_BINARY" > /tmp/spar_daemon_run_${run_num}.log 2>&1 &
            DAEMON_PID=$!
            sleep 0.3  # Give daemon time to attach to shm

            output=$("$BENCH_BINARY" 2>&1)
            kill_daemon
            ;;
    esac

    local inserts
    inserts=$(extract_inserts "$output")

    if [[ -z "$inserts" ]]; then
        echo -e "  ${RED}[✗] Could not parse output for baseline $label run $run_num${RESET}"
        echo "  Raw output: $output"
        inserts=0
    fi

    echo -e "  ${GREEN}→ $inserts inserts${RESET}"

    # Append to CSV
    echo "$label,$run_num,$inserts" >> "$CSV_FILE"
}

# ─── Statistics (awk — no python/R dependency) ────────────────────────────────
compute_stats() {
    local label="$1"
    awk -F',' -v lbl="$label" '
        $1 == lbl {
            sum += $3; count++; vals[count] = $3
        }
        END {
            if (count == 0) { print "N/A"; exit }
            mean = sum / count
            var  = 0
            for (i = 1; i <= count; i++)
                var += (vals[i] - mean)^2
            var /= count
            sd = sqrt(var)
            printf "mean=%.0f  sd=%.0f  min=%d  max=%d\n", mean, sd,
                   (function(a,n,  m,i) {m=a[1]; for(i=2;i<=n;i++) if(a[i]<m) m=a[i]; return m})(vals, count),
                   (function(a,n,  m,i) {m=a[1]; for(i=2;i<=n;i++) if(a[i]>m) m=a[i]; return m})(vals, count)
        }
    ' "$CSV_FILE"
}

# ─── Simpler stats via two awk passes ─────────────────────────────────────────
compute_mean() {
    awk -F',' -v lbl="$1" '$1==lbl{sum+=$3;n++} END{if(n>0) printf "%.0f",sum/n; else print "0"}' "$CSV_FILE"
}

compute_sd() {
    local mean
    mean=$(compute_mean "$1")
    awk -F',' -v lbl="$1" -v m="$mean" \
        '$1==lbl{v+=($3-m)^2; n++} END{if(n>0) printf "%.0f",sqrt(v/n); else print "0"}' "$CSV_FILE"
}

compute_min() {
    awk -F',' -v lbl="$1" 'BEGIN{m=999999999999} $1==lbl && $3+0<m{m=$3+0} END{print m+0}' "$CSV_FILE"
}

compute_max() {
    awk -F',' -v lbl="$1" 'BEGIN{m=0} $1==lbl && $3+0>m{m=$3+0} END{print m+0}' "$CSV_FILE"
}

# ─── Main ─────────────────────────────────────────────────────────────────────
main() {
    echo -e "${BOLD}${CYAN}"
    echo "╔══════════════════════════════════════════════════════════════╗"
    echo "║              SPAR-LITE Benchmarking Harness                 ║"
    echo "╚══════════════════════════════════════════════════════════════╝"
    echo -e "${RESET}"
    echo -e "  Runs per baseline : ${BOLD}$RUNS${RESET}"
    echo -e "  Run duration      : ${BOLD}${RUN_TIME_SEC}s${RESET}"
    echo -e "  CPU               : $(grep -m1 'model name' /proc/cpuinfo | cut -d: -f2 | xargs)"
    echo -e "  Cores             : $(nproc --all) total | Compute→Core $COMPUTE_CORE | Background→Core $BACKGROUND_CORE"
    echo

    check_dependencies
    mkdir -p "$RESULTS_DIR"
    cleanup_shm

    # Write CSV header
    echo "baseline,run,inserts" > "$CSV_FILE"

    DAEMON_PID=""
    trap 'kill_daemon; cleanup_shm; cleanup_sstables' EXIT INT TERM

    # ── Baseline A: Raw CFS ──────────────────────────────────────────────────
    echo -e "${BOLD}[Baseline A] No pinning — raw Linux CFS scheduler${RESET}"
    for i in $(seq 1 $RUNS); do
        run_once "A" "$i"
        sleep 1  # Cool-down between runs
    done
    echo

    # ── Baseline B: Static taskset ───────────────────────────────────────────
    echo -e "${BOLD}[Baseline B] Static taskset (Cores $COMPUTE_CORE+$BACKGROUND_CORE, no phase awareness)${RESET}"
    for i in $(seq 1 $RUNS); do
        run_once "B" "$i"
        sleep 1
    done
    echo

    # ── Baseline C: SPAR-LITE ────────────────────────────────────────────────
    echo -e "${BOLD}[Baseline C] SPAR-LITE daemon — dynamic phase-aware pinning${RESET}"
    for i in $(seq 1 $RUNS); do
        run_once "C" "$i"
        sleep 1
    done
    echo

    # ── Summary ──────────────────────────────────────────────────────────────
    local mean_a mean_b mean_c sd_a sd_b sd_c min_a max_a min_b max_b min_c max_c
    mean_a=$(compute_mean "A"); sd_a=$(compute_sd "A")
    min_a=$(compute_min "A");   max_a=$(compute_max "A")
    mean_b=$(compute_mean "B"); sd_b=$(compute_sd "B")
    min_b=$(compute_min "B");   max_b=$(compute_max "B")
    mean_c=$(compute_mean "C"); sd_c=$(compute_sd "C")
    min_c=$(compute_min "C");   max_c=$(compute_max "C")

    # Speedup ratios (× over baseline A)
    speedup_b=$(awk "BEGIN{if($mean_a>0) printf \"%.2f\", $mean_b/$mean_a; else print \"N/A\"}")
    speedup_c=$(awk "BEGIN{if($mean_a>0) printf \"%.2f\", $mean_c/$mean_a; else print \"N/A\"}")
    # SPAR-LITE vs static pinning (isolates phase-awareness contribution)
    speedup_c_vs_b=$(awk "BEGIN{if($mean_b>0) printf \"%.2f\", $mean_c/$mean_b; else print \"N/A\"}")

    {
        echo "========================================================"
        echo "  SPAR-LITE Benchmark Results — $(date)"
        echo "  CPU  : $(grep -m1 'model name' /proc/cpuinfo | cut -d: -f2 | xargs)"
        echo "  Cores: $(nproc) | Compute→Core $COMPUTE_CORE | BG→Core $BACKGROUND_CORE"
        echo "========================================================"
        echo ""
        echo "  Metric: Memtable Inserts in ${RUN_TIME_SEC}s (higher = better)"
        echo ""
        printf "  %-12s %14s %12s %12s %12s\n" "Baseline" "Mean (inserts)" "Std Dev" "Min" "Max"
        printf "  %-12s %14s %12s %12s %12s\n" "--------" "--------------" "-------" "---" "---"
        printf "  %-12s %14s %12s %12s %12s\n" "A (raw CFS)"    "$mean_a" "±$sd_a" "$min_a" "$max_a"
        printf "  %-12s %14s %12s %12s %12s\n" "B (taskset)"    "$mean_b" "±$sd_b" "$min_b" "$max_b"
        printf "  %-12s %14s %12s %12s %12s\n" "C (SPAR-LITE)"  "$mean_c" "±$sd_c" "$min_c" "$max_c"
        echo ""
        echo "  Speedup ratios:"
        echo "    B vs A (isolation gain only)         : ${speedup_b}×"
        echo "    C vs A (full SPAR-LITE gain)          : ${speedup_c}×"
        echo "    C vs B (phase-awareness contribution) : ${speedup_c_vs_b}×"
        echo ""
        echo "  Thesis interpretation:"
        echo "    If C > B: phase-awareness matters beyond mere isolation."
        echo "    If C ≈ B: gain is from core isolation, not dynamic pinning."
        echo "========================================================"
    } | tee "$SUMMARY_FILE"

    echo
    echo -e "${GREEN}${BOLD}[✓] Raw data  : $CSV_FILE${RESET}"
    echo -e "${GREEN}${BOLD}[✓] Summary   : $SUMMARY_FILE${RESET}"
    echo -e "${GREEN}${BOLD}[✓] Daemon logs: /tmp/spar_daemon_run_*.log${RESET}"
}

main "$@"
