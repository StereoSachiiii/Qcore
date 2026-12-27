cmake_minimum_required(VERSION 3.20)
project(quantcore VERSION 2.0.0 LANGUAGES CXX)

# ---- Compiler enforcement (GCC / Clang only) ----
if(NOT CMAKE_CXX_COMPILER_ID MATCHES "^(GNU|Clang|AppleClang)$")
    message(FATAL_ERROR
        "QuantCore v2.0 supports GCC and Clang only. "
        "Detected compiler: ${CMAKE_CXX_COMPILER_ID}")
endif()

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# Default to Release if not specified for single-config generators
if(NOT CMAKE_CONFIGURATION_TYPES AND NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

# ---- Build options ----
option(QCORE_BUILD_LEGACY        "Build legacy hft-engine targets during migration" ON)
option(QCORE_BUILD_TESTS         "Build and register CTest unit tests"            ON)
option(QCORE_BUILD_BENCHMARKS    "Build benchmarks"                               OFF)
option(QCORE_ENABLE_ALLOC_GATE   "Fail CI if hot-path tests allocate memory"      OFF)
option(QCORE_ENABLE_ASAN         "Enable AddressSanitizer"                        OFF)
option(QCORE_ENABLE_UBSAN        "Enable UndefinedBehaviorSanitizer"              OFF)
option(QCORE_ENABLE_TSAN         "Enable ThreadSanitizer"                         OFF)
option(QCORE_ENABLE_WERROR       "Treat compiler warnings as errors"              OFF)
option(QCORE_PGO_GENERATE        "Generate PGO profile data"                      OFF)
option(QCORE_PGO_USE             "Use PGO profile data"                           OFF)
option(QCORE_WITH_AFXDP          "Enable Linux AF_XDP transport (libbpf/libxdp)"  OFF)
option(QCORE_WITH_EFVI           "Enable Solarflare ef_vi transport (libciul)"    OFF)

# ---- Common compiler warnings & hygiene ----
add_library(qcore_build_options INTERFACE)
target_compile_options(qcore_build_options INTERFACE
    -Wall
    -Wextra
    -Wpedantic
    -Wconversion
    -fno-rtti
    -fno-threadsafe-statics
)
if(QCORE_ENABLE_WERROR)
    target_compile_options(qcore_build_options INTERFACE -Werror)
endif()

# Optimization flags strictly gated off Debug (closes DEF-12)
target_compile_options(qcore_build_options INTERFACE
    $<$<CONFIG:Debug>:-O0 -g3 -fno-omit-frame-pointer>
    $<$<CONFIG:RelWithDebInfo>:-O3 -g -march=native -funroll-loops -fno-plt -fdata-sections -ffunction-sections>
    $<$<CONFIG:Release>:-O3 -march=native -funroll-loops -fstrict-aliasing -fomit-frame-pointer -flto -fno-plt -fno-semantic-interposition -fdata-sections -ffunction-sections>
)

target_link_options(qcore_build_options INTERFACE
    $<$<CONFIG:Release>:-flto>
    $<$<AND:$<CONFIG:Release>,$<PLATFORM_ID:Linux>>:-Wl,--gc-sections -Wl,-O3 -Wl,-z,now -Wl,-z,relro>
)

# ---- Sanitizers ----
if(QCORE_ENABLE_TSAN AND (QCORE_ENABLE_ASAN OR QCORE_ENABLE_UBSAN))
    message(FATAL_ERROR
        "QCORE_ENABLE_TSAN cannot be combined with QCORE_ENABLE_ASAN or QCORE_ENABLE_UBSAN.")
endif()
if(QCORE_ENABLE_ASAN)
    target_compile_options(qcore_build_options INTERFACE -fsanitize=address -fno-omit-frame-pointer)
    target_link_options(qcore_build_options INTERFACE -fsanitize=address)
endif()
if(QCORE_ENABLE_UBSAN)
    target_compile_options(qcore_build_options INTERFACE -fsanitize=undefined -fno-omit-frame-pointer)
    target_link_options(qcore_build_options INTERFACE -fsanitize=undefined)
endif()
if(QCORE_ENABLE_TSAN)
    target_compile_options(qcore_build_options INTERFACE -fsanitize=thread -fno-omit-frame-pointer)
    target_link_options(qcore_build_options INTERFACE -fsanitize=thread)
endif()

# ---- Allocation Gate ----
if(QCORE_ENABLE_ALLOC_GATE)
    target_compile_definitions(qcore_build_options INTERFACE QCORE_ALLOC_GATE_ENABLED=1)
endif()

# ---- Optional Kernel-Bypass Transports ----
if(QCORE_WITH_AFXDP)
    if(NOT CMAKE_SYSTEM_NAME STREQUAL "Linux")
        message(FATAL_ERROR "QCORE_WITH_AFXDP is only supported on Linux.")
    endif()
    target_compile_definitions(qcore_build_options INTERFACE QCORE_WITH_AFXDP=1)
endif()
if(QCORE_WITH_EFVI)
    if(NOT CMAKE_SYSTEM_NAME STREQUAL "Linux")
        message(FATAL_ERROR "QCORE_WITH_EFVI is only supported on Linux.")
    endif()
    target_compile_definitions(qcore_build_options INTERFACE QCORE_WITH_EFVI=1)
endif()

# ---- PGO (two-stage opt-in) ----
if(QCORE_PGO_GENERATE AND QCORE_PGO_USE)
    message(FATAL_ERROR "QCORE_PGO_GENERATE and QCORE_PGO_USE are mutually exclusive.")
endif()
if(QCORE_PGO_GENERATE)
    target_compile_options(qcore_build_options INTERFACE -fprofile-generate=${CMAKE_BINARY_DIR}/pgo)
    target_link_options(qcore_build_options INTERFACE -fprofile-generate=${CMAKE_BINARY_DIR}/pgo)
elseif(QCORE_PGO_USE)
    target_compile_options(qcore_build_options INTERFACE -fprofile-use=${CMAKE_BINARY_DIR}/pgo -fprofile-correction)
    target_link_options(qcore_build_options INTERFACE -fprofile-use=${CMAKE_BINARY_DIR}/pgo)
endif()

# ---- CTest ----
if(QCORE_BUILD_TESTS)
    enable_testing()
endif()

# ---- QuantCore v2.0 Library Targets (Acyclic Layering) ----

# Layer 0: Domain types, C++23 concepts, and concurrency/memory primitives
add_library(qcore_core INTERFACE)
add_library(qcore::core ALIAS qcore_core)
target_include_directories(qcore_core INTERFACE ${CMAKE_SOURCE_DIR}/libs/qcore/core/include)
target_link_libraries(qcore_core INTERFACE qcore_build_options)

add_library(qcore_primitives INTERFACE)
add_library(qcore::primitives ALIAS qcore_primitives)
target_include_directories(qcore_primitives INTERFACE ${CMAKE_SOURCE_DIR}/libs/qcore/primitives/include)
target_link_libraries(qcore_primitives INTERFACE qcore::core)

# Layer 1: Protocol codecs (ITCH 5.0, OUCH 5.0, MoldUDP64, SoupBinTCP, SBE)
add_library(qcore_codecs INTERFACE)
add_library(qcore::codecs ALIAS qcore_codecs)
target_include_directories(qcore_codecs INTERFACE ${CMAKE_SOURCE_DIR}/libs/qcore/codecs/include)
target_link_libraries(qcore_codecs INTERFACE qcore::primitives)

# Layer 2: Book, signals, accounting, OMS/risk (pure ISO C++23)
add_library(qcore_book INTERFACE)
add_library(qcore::book ALIAS qcore_book)
target_include_directories(qcore_book INTERFACE ${CMAKE_SOURCE_DIR}/libs/qcore/book/include)
target_link_libraries(qcore_book INTERFACE qcore::primitives qcore::codecs)

add_library(qcore_signals INTERFACE)
add_library(qcore::signals ALIAS qcore_signals)
target_include_directories(qcore_signals INTERFACE ${CMAKE_SOURCE_DIR}/libs/qcore/signals/include)
target_link_libraries(qcore_signals INTERFACE qcore::book)

add_library(qcore_accounting INTERFACE)
add_library(qcore::accounting ALIAS qcore_accounting)
target_include_directories(qcore_accounting INTERFACE ${CMAKE_SOURCE_DIR}/libs/qcore/accounting/include)
target_link_libraries(qcore_accounting INTERFACE qcore::primitives qcore::book)

add_library(qcore_oms_risk INTERFACE)
add_library(qcore::oms_risk ALIAS qcore_oms_risk)
target_include_directories(qcore_oms_risk INTERFACE ${CMAKE_SOURCE_DIR}/libs/qcore/oms_risk/include)
target_link_libraries(qcore_oms_risk INTERFACE qcore::primitives qcore::codecs qcore::book qcore::accounting)

# Layer 3: Simulation core
add_library(qcore_sim INTERFACE)
add_library(qcore::sim ALIAS qcore_sim)
target_include_directories(qcore_sim INTERFACE ${CMAKE_SOURCE_DIR}/libs/qcore/sim/include)
target_link_libraries(qcore_sim INTERFACE qcore::book qcore::oms_risk)

# ---- Legacy hft-engine Targets (side-by-side migration) ----
if(QCORE_BUILD_LEGACY)
    add_library(hft_core INTERFACE)
    target_include_directories(hft_core INTERFACE
        ${CMAKE_SOURCE_DIR}/src
        ${CMAKE_SOURCE_DIR}/src/core
    )
    target_compile_options(hft_core INTERFACE
        -Wall
        -Wextra
        -Wno-unused-parameter
        $<$<CONFIG:Debug>:-O0 -g3 -fno-omit-frame-pointer>
        $<$<CONFIG:RelWithDebInfo>:-O3 -g -march=native>
        $<$<CONFIG:Release>:-O3 -march=native -flto>
    )
    target_link_options(hft_core INTERFACE
        $<$<CONFIG:Release>:-flto>
    )

    if(UNIX)
        find_package(PkgConfig QUIET)
        if(PKG_CONFIG_FOUND)
            pkg_check_modules(LIBBPF libbpf)
            pkg_check_modules(LIBXDP libxdp)
        endif()
        target_link_libraries(hft_core INTERFACE atomic pthread ${LIBBPF_LIBRARIES} ${LIBXDP_LIBRARIES})
        if(LIBBPF_INCLUDE_DIRS)
            target_include_directories(hft_core INTERFACE ${LIBBPF_INCLUDE_DIRS})
        endif()
        if(LIBXDP_INCLUDE_DIRS)
            target_include_directories(hft_core INTERFACE ${LIBXDP_INCLUDE_DIRS})
        endif()
    endif()

    add_executable(hft_engine src/main.cpp)
    target_link_libraries(hft_engine PRIVATE hft_core)

    add_executable(market_feeder src/feeder/market_feeder.cpp)
    target_link_libraries(market_feeder PRIVATE hft_core)

    if(QCORE_BUILD_TESTS)
        function(add_legacy_test name source)
            add_executable(${name} ${source})
            target_link_libraries(${name} PRIVATE hft_core)
            add_test(NAME legacy.${name} COMMAND ${name})
        endfunction()

        add_legacy_test(orderbook_test   tests/orderbook_test.cpp)
        add_legacy_test(bitset_test      tests/bitset_test.cpp)
        add_legacy_test(strategy_test    tests/strategy_test.cpp)
        add_legacy_test(object_pool_test tests/object_pool_test.cpp)
    endif()

    if(QCORE_BUILD_BENCHMARKS)
        function(add_legacy_bench name source)
            add_executable(${name} ${source})
            target_link_libraries(${name} PRIVATE hft_core)
        endfunction()

        add_legacy_bench(full_system_benchmark       benchmarks/full_system_benchmark.cpp)
        add_legacy_bench(realistic_itch_benchmark    benchmarks/realistic_itch_benchmark.cpp)
        add_legacy_bench(queue_benchmark             benchmarks/queue_benchmark.cpp)
        add_legacy_bench(zero_copy_benchmark         benchmarks/zero_copy_benchmark.cpp)
        add_legacy_bench(tick_to_trade_benchmark     benchmarks/tick_to_trade_benchmark.cpp)
        add_legacy_bench(full_tick_to_wire_benchmark benchmarks/full_tick_to_wire_benchmark.cpp)
    endif()
endif()
