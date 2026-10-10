#include "core/engine.hpp"
#include "core/strategy/market_maker.hpp"
#include "core/network/shared_dma_channel.hpp"
#include <iostream>
#include <iomanip>
#include <chrono>
#include <vector>
#include <csignal>

static Strategy* g_strategy = nullptr;
static void handle_signal(int) {
    if (g_strategy) {
        std::cout << "\n[Main] Shutdown signal received, terminating engine loop...\n";
        g_strategy->request_stop();
    }
}

int main(int argc, char* argv[]) {
#if defined(__linux__)
    // 1. Pin all memory pages into physical RAM at startup (code, data, bss, stack, heap)
    if (mlockall(MCL_CURRENT | MCL_FUTURE) != 0) {
        std::cerr << "[Memory] Notice: mlockall failed or restricted by ulimit -l\n";
    }

    // 2. Prefault 2MB of stack space to ensure physical pages are mapped
    constexpr size_t STACK_PREFAULT_BYTES = 2 * 1024 * 1024;
    volatile char stack_prefault_buffer[STACK_PREFAULT_BYTES];
    for (size_t i = 0; i < STACK_PREFAULT_BYTES; i += 4096) {
        stack_prefault_buffer[i] = 0;
    }
#endif
    std::string target;
    uint32_t queue_id = 0;
    bool force_zero_copy = true;
    int cpu_core = -1;

    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if ((arg == "--iface" || arg == "-i") && i + 1 < argc) {
            target = argv[++i];
        } else if (arg == "--shm" || arg == "--dma") {
            target = "shm";
        } else if ((arg == "--cpu" || arg == "-c") && i + 1 < argc) {
            cpu_core = std::stoi(argv[++i]);
        } else if ((arg == "--queue" || arg == "-q") && i + 1 < argc) {
            queue_id = static_cast<uint32_t>(std::stoul(argv[++i]));
        } else if (arg == "--no-zero-copy" || arg == "--copy") {
            force_zero_copy = false;
        } else if (arg == "--help" || arg == "-h") {
            std::cout << "Usage:\n"
                      << "  Shared DMA Mode:   hft_engine --shm [--cpu <core_id>]\n"
                      << "  AF_XDP NIC Mode:   hft_engine --iface <interface_name> [--queue <queue_id>] [--cpu <core_id>]\n\n"
                      << "Options:\n"
                      << "  --shm, --dma      Direct zero-copy inter-process DMA channel over shared memory\n"
                      << "  --iface, -i       NIC network interface (e.g. eth0, veth_engine)\n"
                      << "  --cpu, -c         Pin engine process to dedicated CPU core (e.g. 1)\n"
                      << "  --queue, -q       Hardware RX queue ID for AF_XDP (default: 0)\n"
                      << "  --no-zero-copy    Use AF_XDP copy mode instead of hardware zero-copy\n";
            return 0;
        } else if (target.empty() && arg[0] != '-') {
            target = arg;
        }
    }

    if (target.empty()) {
        std::cerr << "Error: Specify either --shm (Shared DMA Mode) or --iface <interface> (AF_XDP Mode).\n"
                  << "Run './build/hft_engine --help' for details.\n";
        return 1;
    }

    if (cpu_core >= 0) {
        if (pin_thread_to_cpu(cpu_core)) {
            std::cout << "[CorePin] Engine successfully pinned to dedicated CPU Core " << cpu_core << "\n";
        }
    }

    std::vector<std::string> tickers = {
        "SPY",  "AAPL", "MSFT", "AMZN", "GOOGL", "GOOG", "META", "BRK.B",
        "JNJ",  "V",    "PG",   "UNH",  "HD",    "MA",   "DIS",  "NVDA",
        "PYPL", "BAC",  "VZ",   "ADBE", "CMCSA", "NFLX", "KO",   "NKE",
        "MRK",  "PEP",  "T",    "PFE",  "INTC",  "WMT",  "CSCO", "XOM",
        "ABT",  "CRM",  "CVX",  "ABBV", "ACN",   "AVGO", "MDT",  "COST",
        "TMO",  "MCD",  "LLY",  "DHR",  "TXN",   "NEE",  "BMY",  "AMGN",
        "LIN",  "PM",   "UNP",  "HON",  "IBM",   "QCOM", "LOW",  "ORCL",
        "RTX",  "SBUX", "GS",   "BLK",  "CAT",   "INTU", "ISRG", "GE",
        "AMD",  "NOW",  "BKNG", "GILD", "MMM",   "AXP",  "MDLZ", "CHTR",
        "TGT",  "MO",   "CVS",  "LRCX", "SYK",   "CI",   "ZTS",  "TMUS",
        "SPGI", "FIS",  "USB",  "BDX",  "TJX",   "ANTM", "CB",   "CME",
        "SO",   "D",    "CL",   "BSX",  "APD",   "ATVI", "REGN", "DE",
        "QQQ",  "IWM",  "EEM",  "XLF",  "TSLA",  "BA",   "JPM",  "WFC"
    };

    SimpleMarketMaker strategy(tickers);
    g_strategy = &strategy;
    std::signal(SIGINT, handle_signal);
    std::signal(SIGTERM, handle_signal);

    HFTEngine<SimpleMarketMaker> engine(strategy);

    for (const auto& t : tickers)
        engine.get_manager().add_to_whitelist(t);

    if (target == "shm" || target == "--shm") {
        printf("[Main] Tracking %zu symbols | Mode: ZERO-COPY SHARED MEMORY NIC DMA\n", tickers.size());
    } else {
        printf("[Main] Tracking %zu symbols | Mode: LIVE BARE-METAL AF_XDP (NIC: %s, Queue: %u, ZeroCopy: %s)\n", 
               tickers.size(), target.c_str(), queue_id, force_zero_copy ? "ENABLED" : "DISABLED");
    }

    auto start = std::chrono::steady_clock::now();
    try {
        engine.run(target, queue_id, force_zero_copy);
    } catch (const std::exception& e) {
        fprintf(stderr, "[Main] Exception: %s\n", e.what());
    }
    auto end = std::chrono::steady_clock::now();
    auto duration = std::chrono::duration_cast<std::chrono::milliseconds>(end - start).count();

    auto pnl = strategy.get_pnl(engine.get_manager());
    std::cout << "\n--- Engine Statistics ---\n"
              << "Execution time: " << duration << " ms\n"
              << std::fixed << std::setprecision(2)
              << "Realized PnL:   $" << pnl.realized << "\n"
              << "Unrealized PnL: $" << pnl.unrealized << "\n"
              << "Total PnL:      $" << pnl.total << "\n"
              << "Symbols Active: " << tickers.size() << "\n"
              << "----------------------------------------\n";

    return 0;
}
