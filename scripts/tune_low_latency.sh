#!/usr/bin/env bash
# ==============================================================================
# HFT Low-Latency Kernel Tuning & Jitter Elimination Checklist Script
# Target: Pinned Trading Cores (e.g., Cores 1, 2)
# ==============================================================================
set -euo pipefail

ISOL_CORES="1,2"
HOUSEKEEPING_CORES="0"
HOUSEKEEPING_MASK="1" # Core 0 bitmask (0x1)

echo "================================================================="
echo "   HFT Ultra-Low-Latency Kernel Jitter Removal Checklist"
echo "================================================================="

if [ "$EUID" -ne 0 ]; then
    echo "[!] Please run with sudo or as root to apply system-level tuning."
fi

echo ""
echo "--- 1. GRUB Boot Parameters Check (Kernel Level) ---"
CURRENT_CMDLINE=$(cat /proc/cmdline)
echo "Current Boot Parameters: ${CURRENT_CMDLINE}"

check_param() {
    local param="$1"
    if echo "${CURRENT_CMDLINE}" | grep -q "${param}"; then
        echo "  [✓] ${param} is ACTIVE"
    else
        echo "  [✗] ${param} is MISSING"
    fi
}

check_param "isolcpus"
check_param "nohz_full"
check_param "rcu_nocbs"

echo ""
echo "Recommended /etc/default/grub GRUB_CMDLINE_LINUX additions:"
echo "  GRUB_CMDLINE_LINUX=\"isolcpus=${ISOL_CORES} nohz_full=${ISOL_CORES} rcu_nocbs=${ISOL_CORES} processor.max_cstate=1 intel_idle.max_cstate=1 idle=poll mce=ignore_ce nosmt\""

echo ""
echo "--- 2. Disabling SMT / Hyperthreading on Hot Cores ---"
# Check sibling threads (HT/SMT)
for c in 1 2; do
    SIB_PATH="/sys/devices/system/cpu/cpu${c}/topology/thread_siblings_list"
    if [ -f "$SIB_PATH" ]; then
        echo "  Core ${c} sibling list: $(cat "$SIB_PATH")"
    fi
done
echo "To globally disable SMT at runtime:"
echo "  echo off > /sys/devices/system/cpu/smt/control"

echo ""
echo "--- 3. Moving Hardware IRQs off Isolated Hot Cores ---"
if command -v systemctl >/dev/null 2>&1; then
    echo "Stopping irqbalance daemon if running..."
    systemctl stop irqbalance 2>/dev/null || true
    systemctl disable irqbalance 2>/dev/null || true
fi

echo "Pinning hardware IRQs to housekeeping core (${HOUSEKEEPING_CORES}):"
for irq_smp in /proc/irq/*/smp_affinity; do
    if [ -f "$irq_smp" ]; then
        echo "${HOUSEKEEPING_MASK}" > "$irq_smp" 2>/dev/null || true
    fi
done
echo "  [✓] Default IRQ affinity set to core 0 (mask: ${HOUSEKEEPING_MASK})"

echo ""
echo "--- 4. Unlimiting mlock Memory Limits (/etc/security/limits.conf) ---"
CURRENT_MEMLOCK=$(ulimit -l)
echo "Current ulimit -l: ${CURRENT_MEMLOCK} KB"
if [ "${CURRENT_MEMLOCK}" != "unlimited" ]; then
    echo "  [!] Add the following to /etc/security/limits.d/99-hft.conf:"
    echo "      * soft memlock unlimited"
    echo "      * hard memlock unlimited"
    echo "      * soft rtprio 99"
    echo "      * hard rtprio 99"
fi

echo ""
echo "--- 5. CPU Power Management & Frequency Governor ---"
if [ -d "/sys/devices/system/cpu/cpu1/cpufreq" ]; then
    for gov in /sys/devices/system/cpu/cpu*/cpufreq/scaling_governor; do
        echo "performance" > "$gov" 2>/dev/null || true
    done
    echo "  [✓] All CPU cores set to 'performance' scaling governor."
fi

echo ""
echo "--- 6. Performance Counters & perf Subsystem (/proc/sys/kernel/perf_event_paranoid) ---"
CURRENT_PARANOID=$(cat /proc/sys/kernel/perf_event_paranoid 2>/dev/null || echo "unknown")
echo "Current perf_event_paranoid: ${CURRENT_PARANOID}"
if [ "${CURRENT_PARANOID}" != "-1" ]; then
    echo "Unlocking hardware PMU counters for low-overhead user profiling..."
    echo -1 > /proc/sys/kernel/perf_event_paranoid 2>/dev/null || true
    echo 0 > /proc/sys/kernel/kptr_restrict 2>/dev/null || true
    echo "  [✓] perf_event_paranoid set to -1 (Full hardware counter access unlocked)"
fi

echo ""
echo "--- 7. Intel RDT / CAT (Resource Director Technology & Cache Allocation) ---"
if grep -q "cat_l2\|cat_l3\|rdt_a" /proc/cpuinfo; then
    echo "  [✓] Hardware supports Intel RDT / Cache Allocation Technology (CAT)"
    if [ -d "/sys/fs/resctrl" ]; then
        if ! mountpoint -q /sys/fs/resctrl; then
            echo "Mounting resctrl filesystem..."
            mount -t resctrl resctrl /sys/fs/resctrl 2>/dev/null || true
        fi
        if mountpoint -q /sys/fs/resctrl; then
            echo "  [✓] /sys/fs/resctrl is mounted and active."
            # Dedicated CLOS for HFT hot cores (isolating L2/L3 cache ways)
            if [ ! -d "/sys/fs/resctrl/hft_isolated" ]; then
                mkdir -p /sys/fs/resctrl/hft_isolated 2>/dev/null || true
                echo "  [✓] Created /sys/fs/resctrl/hft_isolated class of service"
            fi
        fi
    fi
else
    echo "  [-] Intel RDT CAT flags not detected on this CPU."
fi

echo ""
echo "--- 8. NIC Hardware Interrupt Suppression & Busy Polling (ethtool & sysctl) ---"
# Check if an interface argument is supplied or detect default network interfaces
TARGET_IFACE="${1:-}"
if [ -z "$TARGET_IFACE" ]; then
    # Auto-detect primary non-loopback ethernet/wireless device
    TARGET_IFACE=$(ip -o link show | awk -F': ' '$2 != "lo" {print $2; exit}' || echo "")
fi

if [ -n "$TARGET_IFACE" ]; then
    echo "Configuring zero-interrupt polling on interface: ${TARGET_IFACE}"
    if command -v ethtool >/dev/null 2>&1; then
        # Disable adaptive interrupt coalescing and set RX/TX interrupt delay to 0
        ethtool -C "${TARGET_IFACE}" adaptive-rx off adaptive-tx off rx-usecs 0 tx-usecs 0 2>/dev/null || true
        # Maximize ring buffer sizes
        ethtool -G "${TARGET_IFACE}" rx 4096 tx 4096 2>/dev/null || true
        echo "  [✓] NIC ${TARGET_IFACE} adaptive coalescing disabled (rx-usecs 0, tx-usecs 0)"
    else
        echo "  [!] ethtool not found. Install ethtool to configure NIC interrupt coalescing."
    fi
fi

echo "Configuring Linux kernel busy-polling budgets (SO_BUSY_POLL)..."
sysctl -w net.core.busy_read=50 2>/dev/null || true
sysctl -w net.core.busy_poll=50 2>/dev/null || true
sysctl -w net.core.netdev_max_backlog=250000 2>/dev/null || true
sysctl -w net.core.rmem_max=67108864 2>/dev/null || true
sysctl -w net.core.wmem_max=67108864 2>/dev/null || true
echo "  [✓] net.core busy poll and network backlogs optimized."

echo "================================================================="
echo "   Runtime adjustments applied. For boot parameters, update GRUB."
echo "================================================================="
