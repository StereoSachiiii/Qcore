#!/usr/bin/env bash
set -e

# Setup high-performance low-latency veth pair for AF_XDP HFT testing
# veth_engine: where hft_engine listens via AF_XDP
# veth_market: where market_feeder injects wire packets

ENGINE_IFACE="veth_engine"
MARKET_IFACE="veth_market"

echo "[+] Creating virtual NIC pair: ${ENGINE_IFACE} <---> ${MARKET_IFACE}..."

# Remove existing interfaces if present
ip link delete ${ENGINE_IFACE} 2>/dev/null || true

# Create veth pair
ip link add ${ENGINE_IFACE} type veth peer name ${MARKET_IFACE}

# Assign MTU 9000 (Jumbo frames) for HFT line-rate efficiency
ip link set ${ENGINE_IFACE} mtu 9000
ip link set ${MARKET_IFACE} mtu 9000

# Configure IP addresses
ip addr add 192.168.100.1/24 dev ${ENGINE_IFACE}
ip addr add 192.168.100.2/24 dev ${MARKET_IFACE}

# Bring up interfaces
ip link set ${ENGINE_IFACE} up
ip link set ${MARKET_IFACE} up

# Disable kernel hardware offloads that cause packet buffering / latency jitter
if command -v ethtool >/dev/null 2>&1; then
    echo "[+] Tuning interfaces for minimum latency (disabling GRO, GSO, TSO)..."
    ethtool -K ${ENGINE_IFACE} rx off tx off tso off gso off gro off lro off 2>/dev/null || true
    ethtool -K ${MARKET_IFACE} rx off tx off tso off gso off gro off lro off 2>/dev/null || true
fi

echo "[✓] Virtual NIC wire pair ready!"
echo "    Engine interface: ${ENGINE_IFACE} (192.168.100.1)"
echo "    Market feeder:    ${MARKET_IFACE} (192.168.100.2)"
