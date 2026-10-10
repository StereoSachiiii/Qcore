#!/usr/bin/env bash
# ==============================================================================
# HFT Build & Run Script
# Automates building the binaries (PGO/LTO) and running the engine with pinned
# market feeder in zero-copy shared DMA mode or AF_XDP NIC live mode.
# ==============================================================================
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT_DIR="$(cd "${SCRIPT_DIR}/.." && pwd)"
BUILD_DIR="${ROOT_DIR}/build"

ENGINE_CORE=1
FEEDER_CORE=2
RUN_MODE="benchmark" # benchmark, shm, or af_xdp
INTERFACE=""
COUNT=1000000

print_usage() {
    echo "Usage: $0 [mode] [options]"
    echo ""
    echo "Modes:"
    echo "  benchmark           (default) Build and run the ultra-low latency benchmark suite"
    echo "  shm                 Build and launch HFT Engine + Pinned Market Feeder over Shared DMA"
    echo "  af_xdp <interface>  Build and launch HFT Engine directly on physical AF_XDP NIC"
    echo ""
    echo "Options:"
    echo "  --count <N>         Number of messages to feed in SHM mode (default: 1,000,000)"
    echo "  --engine-core <C>   CPU core to pin HFT Engine (default: 1)"
    echo "  --feeder-core <C>   CPU core to pin Market Feeder (default: 2)"
    echo "  -h, --help          Show this help message"
    echo ""
}

# Parse positional mode
if [ $# -gt 0 ] && [[ "$1" != -* ]]; then
    RUN_MODE="$1"
    shift
    if [ "$RUN_MODE" = "af_xdp" ] && [ $# -gt 0 ] && [[ "$1" != -* ]]; then
        INTERFACE="$1"
        shift
    fi
fi

# Parse remaining flags
while [ $# -gt 0 ]; do
    case "$1" in
        --count)
            COUNT="$2"
            shift 2
            ;;
        --engine-core)
            ENGINE_CORE="$2"
            shift 2
            ;;
        --feeder-core)
            FEEDER_CORE="$2"
            shift 2
            ;;
        -h|--help)
            print_usage
            exit 0
            ;;
        *)
            echo "Unknown option: $1"
            print_usage
            exit 1
            ;;
    esac
done

echo "================================================================="
echo "   1. Compiling & Tuning HFT Binaries"
echo "================================================================="
bash "${SCRIPT_DIR}/build_and_tune.sh" "${INTERFACE}"

echo ""
echo "================================================================="
echo "   2. Executing Target: ${RUN_MODE}"
echo "================================================================="

case "${RUN_MODE}" in
    benchmark)
        echo "[+] Running Full System Benchmark (Parser + OrderBook)..."
        taskset -c "${ENGINE_CORE}" "${BUILD_DIR}/full_system_benchmark"
        echo ""
        echo "[+] Running Wire-to-OrderBook & Tick-to-Trade Benchmark..."
        taskset -c "${ENGINE_CORE}" "${BUILD_DIR}/tick_to_trade_benchmark"
        echo ""
        echo "[+] Running Full Tick-to-Wire Egress Benchmark..."
        taskset -c "${ENGINE_CORE}" "${BUILD_DIR}/full_tick_to_wire_benchmark"
        ;;

    shm)
        echo "[+] Starting HFT Engine pinned to Core ${ENGINE_CORE} in Shared DMA mode..."
        "${BUILD_DIR}/hft_engine" --shm -c "${ENGINE_CORE}" &
        ENGINE_PID=$!

        cleanup() {
            echo ""
            echo "[+] Stopping engine (PID ${ENGINE_PID})..."
            kill -INT "${ENGINE_PID}" 2>/dev/null || true
            wait "${ENGINE_PID}" 2>/dev/null || true
        }
        trap cleanup EXIT INT TERM

        # Give the engine 300ms to map hugepages and signal engine_ready
        sleep 0.3

        echo "[+] Starting Market Feeder pinned to Core ${FEEDER_CORE} (Streaming ${COUNT} synthetic ticks)..."
        "${BUILD_DIR}/market_feeder" --shm --synthetic --count "${COUNT}" -c "${FEEDER_CORE}"

        echo "[+] Feeder finished. Allowing engine to drain descriptors..."
        sleep 0.5
        ;;

    af_xdp)
        if [ -z "${INTERFACE}" ]; then
            echo "[-] Error: Interface required for AF_XDP mode. E.g. $0 af_xdp eth0"
            exit 1
        fi
        echo "[+] Launching HFT Engine on ${INTERFACE} (Zero-Copy AF_XDP, Core ${ENGINE_CORE})..."
        exec "${BUILD_DIR}/hft_engine" --iface "${INTERFACE}" -c "${ENGINE_CORE}"
        ;;

    *)
        echo "[-] Unknown run mode: ${RUN_MODE}"
        print_usage
        exit 1
        ;;
esac

echo ""
echo "================================================================="
echo "   Execution completed successfully!"
echo "================================================================="
