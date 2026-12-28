# Documentation

This repository is migrating from the legacy `hft-engine` to QuantCore. QuantCore design documents are normative. The `hft-engine` documents describe the legacy code that still builds during migration and are archived in Phase 4.

## QuantCore design

| Document | Contents |
| --- | --- |
| [design/migration.md](../design/migration.md) | Endstate, operator contract, build defaults, legacy cutover map, phase checklists, and finish checklist |
| [design/architecture.md](../design/architecture.md) | Architecture rationale, shared execution pipeline, core ownership, state ownership, failure rules, and rejected alternatives |
| [design/reference.md](../design/reference.md) | Repository layout, module dependency layers, C++23 concept contracts, cache layouts, wire formats, and target SLO budgets |
| [design/requirements.md](../design/requirements.md) | Scope, external interfaces, functional requirements, non-functional requirements, and open protocol items |
| [design/research/README.md](../design/research/README.md) | Supporting research: legacy audit, reference systems, low-latency rules, algorithm notes, and verification gates |

## Legacy `hft-engine` documentation

These documents apply to the current `src/` tree until Phase 4 removes it.

| Document | Contents |
| --- | --- |
| [ARCHITECTURE.md](ARCHITECTURE.md) | Data flow, callbacks, ingestion modes, order book internals, memory layout, strategy and execution model, concurrency, assumptions, and limitations |
| [COMPONENTS.md](COMPONENTS.md) | Module reference for every legacy source directory, ownership, and extension points |
| [BUILD_AND_RUN.md](BUILD_AND_RUN.md) | Prerequisites, legacy CMake targets and presets, helper scripts, CLI reference, and troubleshooting |
| [BENCHMARKS_AND_TESTS.md](BENCHMARKS_AND_TESTS.md) | Legacy test and benchmark inventory, historical results, and measurement caveats |
| [BENCHMARK_LOGS.md](../BENCHMARK_LOGS.md), [benchmarks/OPTIMIZATIONS.md](../benchmarks/OPTIMIZATIONS.md) | Historical benchmark logs and optimization notes |

## Current build

`CMakeLists.txt` still builds the legacy targets while `QCORE_BUILD_LEGACY` is `ON`. QuantCore library targets exist as interface scaffolds. See [design/migration.md](../design/migration.md#phase-1-library-foundation-and-p0-correctness) for Phase 1 work.
