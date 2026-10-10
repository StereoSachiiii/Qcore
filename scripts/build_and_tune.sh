#!/usr/bin/env bash
# ==============================================================================
# HFT Automated Build & Low-Latency Environment Setup
# Builds binaries with PGO, LTO, and triggers system/NIC tuning
# ==============================================================================
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT_DIR="$(cd "${SCRIPT_DIR}/.." && pwd)"
BUILD_DIR="${ROOT_DIR}/build"

echo "================================================================="
echo "   HFT Production Low-Latency Build & Setup Pipeline"
echo "================================================================="

# 1. Check & Apply System/NIC Interrupt Tuning
if [ -f "${SCRIPT_DIR}/tune_low_latency.sh" ]; then
    echo "[+] Running system & NIC low-latency tuning checks..."
    if [ "$EUID" -eq 0 ]; then
        bash "${SCRIPT_DIR}/tune_low_latency.sh" "${1:-}"
    else
        echo "[i] Non-root build detected. Attempting sudo for NIC/system tuning..."
        if sudo -n true 2>/dev/null; then
            sudo bash "${SCRIPT_DIR}/tune_low_latency.sh" "${1:-}"
        else
            echo "[!] Sudo password required for kernel/NIC tuning."
            echo "    Run: sudo ./scripts/tune_low_latency.sh to lock down IRQs & busy polling."
        fi
    fi
fi

echo ""
echo "[+] Configuring CMake Release build with PGO & LTO..."
cmake -B "${BUILD_DIR}" \
      -DCMAKE_BUILD_TYPE=Release \
      -DPGO_USE=ON \
      "${ROOT_DIR}"

echo ""
echo "[+] Compiling all targets with $(nproc) parallel jobs..."
cmake --build "${BUILD_DIR}" -j"$(nproc)"

echo ""
echo "================================================================="
echo "   Build complete! Binaries ready in ${BUILD_DIR}/"
echo "================================================================="
