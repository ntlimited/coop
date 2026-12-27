cmake_minimum_required(VERSION 3.16)
project(coop LANGUAGES CXX ASM)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)

# Detect whether coop is the top-level project or included as a subdirectory
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    set(COOP_STANDALONE TRUE)
else()
    set(COOP_STANDALONE FALSE)
endif()

if(COOP_STANDALONE)
    find_package(Python3 COMPONENTS Interpreter QUIET)
    if(Python3_Interpreter_FOUND)
        add_custom_target(coop_cross_toolchain_contract
            COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_cross_toolchain_contract.py
                --cmake ${CMAKE_COMMAND}
                --generator ${CMAKE_GENERATOR}
                --toolchain
                ${CMAKE_CURRENT_SOURCE_DIR}/cmake/toolchains/aarch64-clang-x86_64-al2023.cmake
            COMMENT "Calibrating the aarch64-to-x86 cross-toolchain contract"
            VERBATIM)
    else()
        add_custom_target(coop_cross_toolchain_contract
            COMMAND ${CMAKE_COMMAND} -E echo
                "coop_cross_toolchain_contract requires a Python 3 interpreter."
            COMMAND ${CMAKE_COMMAND} -E false
            COMMENT "Cross-toolchain contract calibration is unavailable"
            VERBATIM)
    endif()
endif()

# Code coverage instrumentation (use with build/coverage)
option(COOP_COVERAGE "Build with gcov coverage instrumentation" OFF)
if(COOP_COVERAGE)
    add_compile_options(--coverage -fno-inline)
    add_link_options(--coverage)
endif()

option(COOP_WORKAROUND_UBUNTU_PBUF_RESERVED_CHECK
    "Discover and support the inverted Ubuntu 6.8 provided-buffer-ring ABI" ON)

# AddressSanitizer. Worth a switch of its own because a cooperative runtime is not something ASan
# can follow unaided: it tracks one stack per thread, and coop moves between many. The annotations
# in coop/detail/asan_fiber.h keep its shadow pointed at whichever fiber is live, and they compile
# to nothing unless this is on.
#
option(COOP_ASAN "Build with AddressSanitizer" OFF)
if(COOP_ASAN)
    add_compile_options(-fsanitize=address -fno-omit-frame-pointer)
    add_link_options(-fsanitize=address)
endif()

# Choose the public stack budget once per build, including uninstrumented consumers.
# Zero selects the normal or sanitizer default; positive values are explicit overrides.
#
set(COOP_DEFAULT_STACK_SIZE 0 CACHE STRING "Default context stack bytes (0 = automatic)")
if(NOT COOP_DEFAULT_STACK_SIZE MATCHES "^[0-9]+$")
    message(FATAL_ERROR "COOP_DEFAULT_STACK_SIZE must be a nonnegative integer")
endif()
set(COOP_CONFIGURED_STACK_SIZE "${COOP_DEFAULT_STACK_SIZE}")
if(COOP_CONFIGURED_STACK_SIZE EQUAL 0)
    if(COOP_ASAN)
        set(COOP_CONFIGURED_STACK_SIZE 65536)
    else()
        set(COOP_CONFIGURED_STACK_SIZE 16384)
    endif()
endif()
add_compile_definitions(COOP_DEFAULT_STACK_SIZE=${COOP_CONFIGURED_STACK_SIZE})

# Link-time optimization, default-on for standalone release builds. Whole-program codegen is a
# measured win on the hottest dispatch paths (continuation fire ~-25%, text ~-6%) and is safe
# because the context switch is an ordinary out-of-line call the optimizer can model (see
# docs/context_switch_core_01.md). Scoped to standalone builds: when coop is a subdirectory the
# parent project owns its own IPO policy.
#
option(COOP_LTO "Link-time optimization for standalone release builds" ON)
if(COOP_STANDALONE AND COOP_LTO AND CMAKE_BUILD_TYPE MATCHES "Release|RelWithDebInfo")
    include(CheckIPOSupported)
    check_ipo_supported(RESULT coopIpoSupported OUTPUT coopIpoMsg)
    if(coopIpoSupported)
        set(CMAKE_INTERPROCEDURAL_OPTIMIZATION ON)
    else()
        message(STATUS "coop: LTO not supported by this toolchain, building without: ${coopIpoMsg}")
    endif()
endif()

# spdlog — header-only structured logging
include(FetchContent)
FetchContent_Declare(
    spdlog
    GIT_REPOSITORY https://github.com/gabime/spdlog.git
    GIT_TAG        v1.15.0
)
# spdlog's bundled fmt fails clang's stricter consteval format-string checking on newer clang
# (clang-21+), which ship std::format — so use std::format there. Older clang (e.g. 15) has no
# <format> but compiles the bundled fmt fine, so it keeps the bundle. GCC keeps the bundle (GCC 11
# has no <format>). The choice is driven by ACTUAL <format> availability, not a version guess, so it
# is correct across the whole clang range. coop's log call sites use only std::format-compatible
# specifiers ({}, {:x}, {:p} on void*).
#
if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    include(CheckCXXSourceCompiles)
    include(CMakePushCheckState)
    unset(COOP_HAVE_STD_FORMAT)
    unset(COOP_HAVE_STD_FORMAT CACHE)
    cmake_push_check_state(RESET)
    set(CMAKE_REQUIRED_FLAGS "-std=c++20")
    check_cxx_source_compiles(
        "#include <format>\nint main(){ return (int)std::format(\"{}\", 1).size(); }"
        COOP_HAVE_STD_FORMAT)
    cmake_pop_check_state()
else()
    set(COOP_HAVE_STD_FORMAT OFF)
endif()
set(SPDLOG_USE_STD_FORMAT ${COOP_HAVE_STD_FORMAT} CACHE BOOL
    "Use std::format only when the active compiler and standard library provide it" FORCE)
FetchContent_MakeAvailable(spdlog)

# coop/chan — channel toolkit (compiled separately, folded into libcoop.a)
#
# Keeping chan as its own CMake target gives clean module boundaries and dependency
# tracking as the toolkit grows. The OBJECT library approach folds the compiled objects
# directly into the final libcoop.a so consumers see a single library.
#
file(GLOB COOP_CHAN_SOURCES CONFIGURE_DEPENDS coop/chan/*.cpp)
add_library(coop_chan OBJECT ${COOP_CHAN_SOURCES})
target_include_directories(coop_chan PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_options(coop_chan PRIVATE -Wcpp -fno-omit-frame-pointer)

# Collect remaining library sources (exclude coop/chan/ — handled by coop_chan above)
#
file(GLOB_RECURSE COOP_SOURCES CONFIGURE_DEPENDS
    coop/*.cpp
    coop/*.S
    coop/network/*.cpp
    coop/time/*.cpp
    coop/io/*.cpp
    coop/http/*.cpp
)
list(FILTER COOP_SOURCES EXCLUDE REGEX ".*/coop/chan/.*")

add_library(coop STATIC ${COOP_SOURCES} $<TARGET_OBJECTS:coop_chan>)
target_include_directories(coop PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_definitions(coop PUBLIC
    COOP_DEFAULT_STACK_SIZE=${COOP_CONFIGURED_STACK_SIZE})
if(COOP_WORKAROUND_UBUNTU_PBUF_RESERVED_CHECK)
    target_compile_definitions(coop PRIVATE COOP_WORKAROUND_UBUNTU_PBUF_RESERVED_CHECK=1)
endif()
if(COOP_ASAN)
    # Consumers must use the same sanitizer-dependent public layout and link its runtime,
    # including when coop is embedded with add_subdirectory.
    #
    target_compile_definitions(coop PUBLIC COOP_ASAN_CONFIGURED=1)
    target_compile_options(coop PUBLIC -fsanitize=address -fno-omit-frame-pointer)
    target_link_options(coop PUBLIC -fsanitize=address)
endif()
if(CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|amd64|AMD64")
    target_compile_options(coop PRIVATE -Wcpp -fno-omit-frame-pointer -msse4.2)
elseif(CMAKE_SYSTEM_PROCESSOR MATCHES "aarch64|ARM64")
    target_compile_options(coop PRIVATE -Wcpp -fno-omit-frame-pointer -march=armv8.2-a+crc)
else()
    target_compile_options(coop PRIVATE -Wcpp -fno-omit-frame-pointer)
endif()

# Compile out trace/debug logging in release builds — eliminates ~1% overhead from runtime
# level checks in the IO hot path (spdlog::trace calls on every Submit/Complete/Poll).
#
if(CMAKE_BUILD_TYPE STREQUAL "Release" OR CMAKE_BUILD_TYPE STREQUAL "RelWithDebInfo")
    target_compile_definitions(coop PRIVATE SPDLOG_ACTIVE_LEVEL=SPDLOG_LEVEL_WARN)
endif()

# Performance counter mode: 0=disabled, 1=always-on, 2=dynamic (NOP/JMP patching)
# Default: always-on in debug (useful diagnostics, negligible cost), dynamic in release
# (zero overhead when off, togglable at runtime for observability). Both GCC and clang
# support all modes (see the compiler-conditional probe asm in coop/perf/probe.h).
#
if(CMAKE_BUILD_TYPE STREQUAL "Debug")
    set(COOP_PERF_MODE "1" CACHE STRING "Performance counter mode: 0=disabled, 1=always-on, 2=dynamic")
else()
    set(COOP_PERF_MODE "2" CACHE STRING "Performance counter mode: 0=disabled, 1=always-on, 2=dynamic")
endif()
target_compile_definitions(coop PUBLIC COOP_PERF_MODE=${COOP_PERF_MODE})

# External libraries
find_library(URING_LIB uring REQUIRED)
find_package(OpenSSL 3.0 REQUIRED)
target_link_libraries(coop PUBLIC ${URING_LIB} OpenSSL::SSL OpenSSL::Crypto spdlog::spdlog dl)

# ---------------------------------------------------------------------------
# Everything below is only built when coop is the top-level project
# ---------------------------------------------------------------------------
if(COOP_STANDALONE)

# Executables
add_executable(echo_server examples/echo_server.cpp)
target_link_libraries(echo_server PRIVATE coop)
target_link_options(echo_server PRIVATE -rdynamic)

add_executable(echo_client examples/echo_client.cpp)
target_link_libraries(echo_client PRIVATE coop)

add_executable(chat_server examples/chat_server.cpp)
target_link_libraries(chat_server PRIVATE coop)

add_executable(tcp_proxy examples/tcp_proxy.cpp)
target_link_libraries(tcp_proxy PRIVATE coop)

add_executable(pipeline examples/pipeline.cpp)
target_link_libraries(pipeline PRIVATE coop)

add_executable(context_dump examples/context_dump.cpp)
target_link_libraries(context_dump PRIVATE coop)
target_link_options(context_dump PRIVATE -rdynamic)   # symbol names in the dump

# curl-multi-under-coop example + benchmark (optional: only if libcurl is present)
find_package(CURL)
if(CURL_FOUND)
    add_executable(curl_fetch examples/curl_fetch.cpp)
    target_link_libraries(curl_fetch PRIVATE coop CURL::libcurl)
    target_link_options(curl_fetch PRIVATE -rdynamic)

    add_executable(bench_curl benchmarks/bench_curl.cpp)
    target_link_libraries(bench_curl PRIVATE coop CURL::libcurl)
    target_link_options(bench_curl PRIVATE -rdynamic)
else()
    message(STATUS "coop: libcurl not found — skipping curl_fetch / bench_curl")
endif()

# Generate a self-signed TLS certificate for testing if one doesn't already exist
add_custom_command(
    OUTPUT ${CMAKE_BINARY_DIR}/bin/cert.pem ${CMAKE_BINARY_DIR}/bin/key.pem
    COMMAND openssl req -x509 -newkey rsa:2048
        -keyout ${CMAKE_BINARY_DIR}/bin/key.pem
        -out ${CMAKE_BINARY_DIR}/bin/cert.pem
        -days 365 -nodes -subj "/CN=localhost"
    COMMENT "Generating self-signed TLS certificate for testing"
)
add_custom_target(test-certs DEPENDS
    ${CMAKE_BINARY_DIR}/bin/cert.pem
    ${CMAKE_BINARY_DIR}/bin/key.pem
)
add_dependencies(echo_server test-certs)

# Copy static files to build output so they sit next to executables at runtime
file(GLOB_RECURSE STATIC_FILES coop/http/static/*)
add_custom_target(static-files ALL
    COMMAND ${CMAKE_COMMAND} -E make_directory ${CMAKE_BINARY_DIR}/bin/static
    COMMAND ${CMAKE_COMMAND} -E copy_directory
        ${CMAKE_CURRENT_SOURCE_DIR}/coop/http/static
        ${CMAKE_BINARY_DIR}/bin/static
    DEPENDS ${STATIC_FILES}
    COMMENT "Copying static files to build output"
)

# Google Test
FetchContent_Declare(
    googletest
    GIT_REPOSITORY https://github.com/google/googletest.git
    GIT_TAG        v1.15.0
)
FetchContent_MakeAvailable(googletest)

# Google Benchmark
FetchContent_Declare(
    googlebenchmark
    GIT_REPOSITORY https://github.com/google/benchmark.git
    GIT_TAG        v1.9.1
)
set(BENCHMARK_ENABLE_TESTING OFF CACHE BOOL "" FORCE)
FetchContent_MakeAvailable(googlebenchmark)

enable_testing()

add_executable(coop_tests
    tests/test_coordinator.cpp
    tests/test_fiber_sanitizer.cpp
    tests/test_signal_stack.cpp
    tests/test_continuation.cpp
    tests/test_registered.cpp
    tests/test_semaphore.cpp
    tests/test_coalescer.cpp
    tests/test_deadline.cpp
    tests/test_group.cpp
    tests/test_virtual_time.cpp
    tests/test_stall_detector.cpp
    tests/test_reactor.cpp
    tests/test_introspect.cpp
    tests/test_stack_walk.cpp
    tests/test_prng.cpp
    tests/test_drain.cpp
    tests/test_direct_yield.cpp
    tests/test_scheduling.cpp
    tests/test_timer.cpp
    tests/test_work_deque.cpp
    tests/test_work_pool.cpp
    tests/test_grid.cpp
    tests/test_assist.cpp
    tests/test_ask_blocking.cpp
    tests/test_countdown_latch.cpp
    tests/test_cooperate.cpp
    tests/test_dispatch.cpp
    tests/test_wake.cpp
    tests/test_spawn.cpp
    tests/test_signal.cpp
    tests/test_channel.cpp
    tests/test_guarded_passage.cpp
    tests/test_shutdown.cpp
    tests/test_uring_lifecycle.cpp
    tests/test_uring_overflow.cpp
    tests/test_io.cpp
    tests/test_io_batch.cpp
    tests/test_tls_receive.cpp
    tests/test_tls_send.cpp
    tests/completion_observer.cpp
    tests/test_handle_completion.cpp
    tests/test_handle_completion_callbacks.cpp
    tests/test_dns_runtime.cpp
    tests/test_armed_handle.cpp
    tests/test_buffer_ring.cpp
    tests/test_stress.cpp
    tests/test_http.cpp
    tests/test_http_send_policy.cpp
    tests/test_perf.cpp
    tests/test_alloc.cpp
    tests/test_stack_pool.cpp
    tests/test_topology.cpp
    tests/test_epoch.cpp
    tests/test_burst_rcu.cpp
    tests/test_coop_var.cpp
    tests/test_watch_singleflight.cpp
    tests/send_test_helpers.cpp
    tests/test_ws.cpp
)
# Completion and timeout-cleanup observers wrap Handle::Callback and the Handle destructor.
# LTO can inline those calls before wrapping, so tests use native Uring and Handle objects
# with the same runtime compile settings. They resolve those symbols before the archive;
# production libcoop retains its LTO objects. Release tests cover ordinary CQE dispatch and
# teardown without cross-TU optimization of these two implementations.
#
add_library(coop_test_completion_dispatch OBJECT coop/io/uring.cpp coop/io/handle.cpp)
set_property(TARGET coop_test_completion_dispatch PROPERTY INTERPROCEDURAL_OPTIMIZATION FALSE)
target_link_libraries(coop_test_completion_dispatch PRIVATE coop)
target_compile_options(coop_test_completion_dispatch PRIVATE
    "$<TARGET_PROPERTY:coop,COMPILE_OPTIONS>")
target_compile_definitions(coop_test_completion_dispatch PRIVATE
    "$<TARGET_PROPERTY:coop,COMPILE_DEFINITIONS>")
target_sources(coop_tests PRIVATE $<TARGET_OBJECTS:coop_test_completion_dispatch>)
target_link_libraries(coop_tests PRIVATE coop GTest::gtest_main)
if(COOP_WORKAROUND_UBUNTU_PBUF_RESERVED_CHECK)
    target_compile_definitions(coop_tests PRIVATE COOP_WORKAROUND_UBUNTU_PBUF_RESERVED_CHECK=1)
endif()

# The Timeout wrap depends on the standard library's chrono ABI. The test source selects
# the spelling matching the library it compiles against; wrapping the other spelling is
# harmless because nothing references it.
set(timeout_symbols "${CMAKE_CURRENT_SOURCE_DIR}/bazel/timeout_wrap.bzl")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${timeout_symbols}")
foreach(timeout_abi TIMEOUT_LIBCXX TIMEOUT_LIBSTDCXX)
    file(STRINGS "${timeout_symbols}" timeout_assignment REGEX "^${timeout_abi} = \"_Z[A-Za-z0-9_]+\"$")
    if(NOT timeout_assignment)
        message(FATAL_ERROR "Missing ${timeout_abi} in ${timeout_symbols}")
    endif()
    string(REGEX REPLACE "^.*\"(_Z[A-Za-z0-9_]+)\"$" "\\1" ${timeout_abi}_SYMBOL "${timeout_assignment}")
    unset(timeout_assignment)
endforeach()
target_compile_definitions(coop_tests PRIVATE
    COOP_TEST_TIMEOUT_SYMBOL_LIBCXX=${TIMEOUT_LIBCXX_SYMBOL}
    COOP_TEST_TIMEOUT_SYMBOL_LIBSTDCXX=${TIMEOUT_LIBSTDCXX_SYMBOL})
target_link_options(coop_tests PRIVATE -rdynamic
    -Wl,--wrap=_ZN4coop2io6Handle8CallbackEP12io_uring_cqe
    -Wl,--wrap=${TIMEOUT_LIBCXX_SYMBOL}
    -Wl,--wrap=${TIMEOUT_LIBSTDCXX_SYMBOL}
    -Wl,--wrap=io_uring_setup_buf_ring
    -Wl,--wrap=io_uring_free_buf_ring
    -Wl,--wrap=io_uring_register_buf_ring
    -Wl,--wrap=io_uring_unregister_buf_ring
    -Wl,--wrap=io_uring_register
    -Wl,--wrap=io_uring_register_probe
    -Wl,--wrap=_ZN4coop2io6HandleD1Ev
    -Wl,--wrap=_Znwm
    -Wl,--wrap=_ZnwmRKSt9nothrow_t
    -Wl,--wrap=malloc
    -Wl,--wrap=aligned_alloc
    -Wl,--wrap=posix_memalign
    -Wl,--wrap=_Znam
    -Wl,--wrap=_ZnamRKSt9nothrow_t
    -Wl,--wrap=_ZnwmSt11align_val_t
    -Wl,--wrap=_ZnamSt11align_val_t
    -Wl,--wrap=_ZnwmSt11align_val_tRKSt9nothrow_t
    -Wl,--wrap=_ZnamSt11align_val_tRKSt9nothrow_t
    -Wl,--wrap=uname
    -Wl,--wrap=mmap
    -Wl,--wrap=munmap
    -Wl,--wrap=sendfile)
# The introspection fixture asserts that its named caller remains on the blocked stack.
# noinline alone still permits a tail call, and coop's frame-pointer flags are PRIVATE.
# Preserve the fixture's frames without changing codegen for the runtime or other tests.
#
set_source_files_properties(tests/test_introspect.cpp PROPERTIES
    COMPILE_OPTIONS "-fno-omit-frame-pointer;-fno-optimize-sibling-calls")
include(GoogleTest)

# ABI preservation tests use the production switch directly, without scheduler or io_uring setup.
#
add_executable(coop_context_switch_tests
    tests/test_context_switch.cpp
    tests/context_switch_registers.S
    coop/detail/context_switch.cpp
    coop/detail/context_switch.S)
target_compile_options(coop_context_switch_tests PRIVATE
    -fno-omit-frame-pointer
    -fno-optimize-sibling-calls)
target_include_directories(coop_context_switch_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(coop_context_switch_tests PRIVATE GTest::gtest_main)
gtest_discover_tests(coop_context_switch_tests DISCOVERY_MODE PRE_TEST)

if(CMAKE_CROSSCOMPILING)
    # The test executable targets x86. Discover it on the target host when
    # ctest runs, never on the aarch64 build host while the binary is linked.
    gtest_discover_tests(coop_tests DISCOVERY_MODE PRE_TEST)
else()
    gtest_discover_tests(coop_tests)
endif()

# The HTTP parser runs against a static scripted transport: receive boundaries and
# failures are deterministic, and these regressions do not require a kernel ring.
#
add_executable(coop_http_parser_tests tests/test_http_client_parser.cpp)
target_link_libraries(coop_http_parser_tests PRIVATE coop GTest::gtest_main)
gtest_discover_tests(coop_http_parser_tests)

add_executable(bench_http_parser benchmarks/bench_http_parser.cpp)
target_link_libraries(bench_http_parser PRIVATE coop benchmark::benchmark)

add_executable(bench_ws benchmarks/bench_ws.cpp)
target_link_libraries(bench_ws PRIVATE coop benchmark::benchmark)

add_executable(coop_tls_config_tests tests/test_tls_client_config.cpp)
target_link_libraries(coop_tls_config_tests PRIVATE coop GTest::gtest_main)
gtest_discover_tests(coop_tls_config_tests)

add_executable(coop_http_server_parser_tests tests/test_http_server_parser.cpp)
target_link_libraries(coop_http_server_parser_tests PRIVATE coop GTest::gtest_main)
gtest_discover_tests(coop_http_server_parser_tests)

add_executable(coop_ws_parser_tests tests/test_ws_parser.cpp)
target_link_libraries(coop_ws_parser_tests PRIVATE coop GTest::gtest_main)
target_link_options(coop_ws_parser_tests PRIVATE -Wl,--wrap=clock_gettime)
gtest_discover_tests(coop_ws_parser_tests)

add_executable(http_fetch examples/http_fetch.cpp)
target_link_libraries(http_fetch PRIVATE coop)

# Packet/config parsing uses the production implementation without a kernel ring.
add_executable(coop_dns_parser_tests tests/test_dns_parser.cpp)
target_link_libraries(coop_dns_parser_tests PRIVATE coop GTest::gtest_main)
gtest_discover_tests(coop_dns_parser_tests)

# Developer debugger smoke fixture; --bare also runs without io_uring.
add_executable(coop_gdb_fixture tests/gdb_fixture.cpp)
target_link_libraries(coop_gdb_fixture PRIVATE coop)
target_compile_options(coop_gdb_fixture PRIVATE
    -g -fno-omit-frame-pointer -fno-optimize-sibling-calls -fno-inline)

# Benchmarks
add_executable(coop_benchmarks
    benchmarks/bench_embedded_list.cpp
    benchmarks/bench_channel.cpp
    benchmarks/bench_coordinator.cpp
    benchmarks/bench_coalescer.cpp
    benchmarks/bench_continuation.cpp
    benchmarks/bench_fanout.cpp
    benchmarks/bench_fanout_pool.cpp
    benchmarks/bench_grid.cpp
    benchmarks/bench_io.cpp
    benchmarks/bench_io_batch.cpp
    benchmarks/bench_pthread.cpp
    benchmarks/bench_io_baseline.cpp
    benchmarks/bench_scheduler.cpp
    benchmarks/bench_uring_config.cpp
    benchmarks/bench_ssl.cpp
    benchmarks/bench_http.cpp
    benchmarks/bench_perf.cpp
    benchmarks/bench_epoch.cpp
    benchmarks/bench_burst_rcu.cpp
    benchmarks/bench_watch_singleflight.cpp
)
target_link_libraries(coop_benchmarks PRIVATE coop benchmark::benchmark_main)

add_executable(bench_burst_rcu benchmarks/bench_burst_rcu.cpp)
target_link_libraries(bench_burst_rcu PRIVATE coop benchmark::benchmark_main)

add_executable(bench_watch_singleflight benchmarks/bench_watch_singleflight.cpp)
target_link_libraries(bench_watch_singleflight PRIVATE coop benchmark::benchmark_main)

add_executable(bench_buffer_ring_throughput benchmarks/bench_buffer_ring_throughput.cpp)
target_link_libraries(bench_buffer_ring_throughput PRIVATE coop)

add_executable(bench_disk_path benchmarks/bench_disk_path.cpp)
target_link_libraries(bench_disk_path PRIVATE coop)

add_executable(bench_pbuf_http benchmarks/bench_pbuf_http.cpp)
target_link_libraries(bench_pbuf_http PRIVATE coop)

add_executable(bench_timer_fanout benchmarks/bench_timer_fanout.cpp)
target_link_libraries(bench_timer_fanout PRIVATE coop)
target_link_options(bench_timer_fanout PRIVATE -rdynamic)

add_executable(bench_work_yield benchmarks/bench_work_yield.cpp)
target_link_libraries(bench_work_yield PRIVATE coop)

add_executable(bench_yield_latency benchmarks/bench_yield_latency.cpp)
target_link_libraries(bench_yield_latency PRIVATE coop)

add_executable(bench_server benchmarks/bench_server.cpp)
target_link_libraries(bench_server PRIVATE coop)
target_link_options(bench_server PRIVATE -rdynamic)

add_executable(bench_client benchmarks/bench_client.cpp)
target_link_libraries(bench_client PRIVATE coop)
target_link_options(bench_client PRIVATE -rdynamic)

add_executable(bench_http_file benchmarks/bench_http_file.cpp)
target_link_libraries(bench_http_file PRIVATE coop)
add_dependencies(bench_http_file test-certs)

add_executable(diag_ktls benchmarks/diag_ktls.cpp)
target_link_libraries(diag_ktls PRIVATE coop)
add_dependencies(diag_ktls test-certs)

add_executable(bench_wake benchmarks/bench_wake.cpp)
target_link_libraries(bench_wake PRIVATE coop)

add_executable(bench_coalescer benchmarks/bench_coalescer.cpp)
target_link_libraries(bench_coalescer PRIVATE coop benchmark::benchmark_main)

add_executable(bench_io_batch benchmarks/bench_io_batch.cpp)
target_link_libraries(bench_io_batch PRIVATE coop benchmark::benchmark_main)

endif() # COOP_STANDALONE
