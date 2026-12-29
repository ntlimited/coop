# coop

`coop` is a C++20 cooperative multitasking runtime with an `io_uring`-first IO layer.
It is designed for low-latency services that want synchronous-looking code without OS-thread-per-task overhead.

## Quick Start

Prerequisites:
- CMake 3.16+
- C++20 compiler
- `liburing`
- OpenSSL 3.x

Build and run tests (debug):

```bash
cmake -S . -B build/debug -DCMAKE_BUILD_TYPE=Debug
cmake --build build/debug -j
./build/debug/bin/coop_tests
```

Build and run tests (release):

```bash
cmake -S . -B build/release -DCMAKE_BUILD_TYPE=Release
cmake --build build/release -j
./build/release/bin/coop_tests
```

Run a focused test set:

```bash
./build/debug/bin/coop_tests --gtest_filter='IoTest.*:ShutdownTest.*'
```

## Bazel

On Linux x86_64 or aarch64, install [Bazelisk](https://github.com/bazelbuild/bazelisk),
then run:

```bash
bazelisk build //...
bazelisk test //... --runs_per_test=3
```

The pinned Bazel 8 build fetches its dependencies from the public Bazel Central Registry.
The [hermetic LLVM toolchain](https://registry.bazel.build/modules/llvm/0.6.1) supplies
LLVM 21, libc++, Linux headers, and glibc ABI stubs, so no system compiler or development
packages are required. When this checkout is the root module, its checked-in patch to
the pinned LLVM release makes the x86_64 glibc build select shared x86 ABI headers
before generic fallbacks; no local toolchain override is needed. Bazel ignores a
dependency's `single_version_override`: roots depending on coop must apply the patch
as described below. The aarch64 include order is unchanged.
A normal Linux userspace with Bash, coreutils, tar, and network
access to the public archives is needed. Tests require a kernel and syscall policy that
permit `io_uring`, loopback networking, and executable-memory patching for perf mode 2.
No tests are excluded by default. Docker's default seccomp policy may block `io_uring`;
use a container policy that permits its setup, enter, and register syscalls.
Both builds enable support for Ubuntu 6.8 kernels with the inverted provided-buffer
reserved-field check by default. Disable discovery with
`--//bazel:workaround_ubuntu_pbuf_reserved_check=false` (CMake:
`-DCOOP_WORKAROUND_UBUNTU_PBUF_RESERVED_CHECK=OFF`). The option permits a
nonzero-reserved retry only after valid ordinary `-EINVAL`,
with a `6.8.0-` release prefix and `-Ubuntu` in the version string. Successful discovery is
cached per process without individual release lists or receive-path overhead. Cached nonzero
`-EINVAL` permits one ordinary attempt to recover a restored standard ABI. See
[registration compatibility](docs/buffer_ring_multishot_01.md#ubuntu-registration-compatibility)
for errors, cleanup and live-fix limits.

| CMake CI lane | Bazel options |
| --- | --- |
| Debug (x86_64 / aarch64) | `--config=debug` (also the default) |
| AddressSanitizer | `--config=asan` (CMake: `-DCOOP_ASAN=ON`) |
| Release with LTO (x86_64 / aarch64) | `--config=lto` |
| Release without LTO | `--config=release` |
| Plain `-O2` without LTO | `--config=o2` |

Native architecture selection is automatic. Remote execution endpoints, execution platforms,
credentials, and cache settings belong in your own Bazel rc or the gitignored `user.bazelrc`.
The toolchain carries its inputs to the executor rather than reading the client's `/usr`.
The native platform targets glibc 2.31 or later with Linux 5.7 headers; a sufficiently
recent running kernel is still needed for the tested io_uring features.
`--config=aarch64` selects an ARM target for cross-compilation (it does not emulate tests).

`//:coop` contains the complete runtime, including chan, IO, HTTP, WebSocket, TLS, DNS,
perf, and work. `//:chan` is also a separate library. Every CMake example and benchmark
has a matching root target, such as `//:echo_server` or `//:coop_benchmarks`.
The main suite is `//:coop_tests`; the six assembly/parser/config suites are separate tests.

TLS examples and benchmarks read `cert.pem` and `key.pem` from the working directory.
`//:test_certs` generates development certificates using the fetched OpenSSL tool.
After building, run these binaries from `bazel-bin`, for example
`(cd bazel-bin && ./echo_server)`. The dashboard assets are available there in `static/`.

### Consuming coop from Bazel

Treat a vendored checkout as a module. Bazel globs in a parent package stop at the checkout's
BUILD boundary; compiling its sources again from a parent glob also loses its build contract.
In the consumer's `MODULE.bazel`:

```starlark
bazel_dep(name = "coop", version = "0.1.0")
local_path_override(module_name = "coop", path = "extern/coop")
# Alternatively use git_override(module_name = "coop", remote = <public git URL>,
#                              commit = <pinned commit>).
```

Depend on `@coop//:coop`, or `@coop//:chan` together with `@coop//:coop` when naming the
channel component explicitly. Test consumers can reuse `@coop//:test_helpers`,
`@coop//:test_ws`, and `@coop//:test_introspect` (the latter preserves caller frames).
The helper target supports both `"test_helpers.h"` and `"tests/test_helpers.h"` includes.
`@coop//:test_cases` exports the complete main suite, including its native completion
dispatch object and linker wrapping; link it with a gtest main to embed the suite.
`@coop//:http_static` exports the dashboard files.

Bazel applies `single_version_override` only from the root module, and its patch
labels must name files in the root module. Coop's own override therefore does not
repair the fetched LLVM toolchain when coop is a dependency. Copy
`extern/coop/bazel/patches/llvm-glibc-x86-includes.patch` into the root project's
`third_party/patches/llvm-glibc-x86-includes.patch` (adjust the source path for a
non-vendored dependency). In `third_party/patches/BUILD.bazel`, export that file:

```starlark
exports_files(["llvm-glibc-x86-includes.patch"])
```

Add the following to the root's `MODULE.bazel`. Keep LLVM at `0.6.1` while using
this patch; an incompatible version's changed hunk should fail rather than silently
omit the correction. The extension declarations mirror coop's native Linux targets;
if the root already declares this extension, merge the tags instead of duplicating them.

```starlark
bazel_dep(name = "llvm", version = "0.6.1")
single_version_override(
    module_name = "llvm",
    version = "0.6.1",
    patch_strip = 1,
    patches = ["//third_party/patches:llvm-glibc-x86-includes.patch"],
)
toolchain = use_extension("@llvm//extensions:toolchain.bzl", "toolchain")
toolchain.exec(arch = "x86_64", os = "linux")
toolchain.exec(arch = "aarch64", os = "linux")
toolchain.target(arch = "x86_64", os = "linux")
toolchain.target(arch = "aarch64", os = "linux")
use_repo(toolchain, "llvm_toolchains")
register_toolchains("@llvm_toolchains//:all")
```

Toolchain registration through coop remains transitive; the root override patches
the same fetched module used by that registration. A root supplying its own compatible
Linux C++20 toolchain can register that toolchain instead, without copying the patch;
verify that its toolchain is selected for coop as well as application targets.

The root owns compilation mode, C++20 options and toolchain selection; dependency rc
files are not imported by Bazel. Set layout-affecting options in the root's rc so
coop and all consumers agree:

```text
build --platforms=@coop//bazel:linux
build --@coop//bazel:default_stack_size=262144
build --@coop//bazel:perf_mode=2
build --@coop//bazel:spdlog_active_level=3
build --@coop//bazel:perf_user_defs=//perf:coop_defs
build --@coop//bazel:perf_user_counters=perf/counters.def
build --@coop//bazel:perf_user_families=perf/families.def
```

`//perf:coop_defs` should be a public `cc_library` with the two `.def` files in
`textual_hdrs` and `strip_include_prefix = "/"` (or equivalent exported include paths).
It must not depend on coop. The label flag makes these declared compiler inputs in coop
and every consumer; the two string flags become quoted include-path definitions.
Alternatively, put the `COOP_PERF_USER_COUNTERS` / `COOP_PERF_USER_FAMILIES` definitions
on that library's `defines` and leave the string flags empty. See
[perf extensions](coop/perf/CLAUDE.md#extension-mechanism-for-coop-consumers) for file syntax.

The default-stack flag is 0 (automatic): 16384 bytes normally, or 65536 with
`--config=asan`. The config selects the fetched LLVM toolchain's
`--@llvm//config:asan=true` setting (instrumentation and declared compiler-rt
runtime inputs) together with `--//bazel:address_sanitizer=true` for the larger
stack budget. Raw `-fsanitize=address` flags alone do not declare those runtime
inputs in this toolchain. Dependency rc files are not imported: a root module
using the fetched toolchain must set both `--@llvm//config:asan=true` and
`--@coop//bazel:address_sanitizer=true`, or choose a positive explicit stack
default in place of the latter. A different toolchain must supply its own
instrumentation/runtime configuration as well as the matching stack setting.
The effective numeric value propagates to every C++ consumer, independent of
whether a particular translation unit is instrumented. CMake likewise computes
one public definition; `-DCOOP_DEFAULT_STACK_SIZE=0` selects its automatic default.
Explicit `SpawnConfiguration::stackSize` values remain unchanged.

Other defaults are perf mode 1 (always on), logging level 2 (info), empty
perf paths, and an empty perf-defs library. The standalone release configs select mode 2
(patched counters, zero when off) and logging level 3 (warn). Mode 0 disables counters.
These definitions propagate through `CcInfo`, including to consumer translation units.

`bazel test //...` includes `//bazel/tests:consumer_settings_test`, a fictional consumer
configured through a transition. It exercises nondefault stack/perf/log settings, its own
`.def` headers, dynamic family toggles, and the stack size of runtime-created contexts.

## Repository Map

- `coop/`: runtime implementation (scheduler, context lifecycle, IO, HTTP, perf)
- `tests/`: gtest coverage
- `benchmarks/`: benchmark suite
- `examples/`: sample applications
- `DESIGN_IDIOMS.md`: design and API principles
- `CLAUDE.md`: detailed architecture guide
- `AGENTS.md`: fast Codex-focused operating guide

## Core Concepts

- `Cooperator`: per-thread scheduler for `Context` instances.
- `Context`: stackful execution unit with parent/child lifecycle.
- `Coordinator`: synchronization primitive used for blocking/unblocking contexts.
- `io::Uring`: `io_uring` wrapper used by cooperative IO operations.
- `io::Handle`: operation handle used by async IO entry points.

## Reading Order

For non-trivial changes, this order keeps ramp-up fast:

1. `AGENTS.md`
2. `CLAUDE.md`
3. `coop/CLAUDE.md`
4. component docs (`coop/io/CLAUDE.md`, `coop/http/CLAUDE.md`, `coop/perf/CLAUDE.md`, `tests/CLAUDE.md`)
5. `DESIGN_IDIOMS.md`

## Troubleshooting

### `uring init failed ...`

`coop` now fails fast when `io_uring` initialization fails. Common causes:
- kernel too old for requested flags
- sandbox/seccomp restrictions
- missing privileges for specific modes (for example SQPOLL)

When this happens, run on a host or container with `io_uring` enabled and less restrictive syscall policy.

### Test selection while iterating

Use targeted `--gtest_filter` runs for fast loops, then run the full suite before merging.

## Standalone vs Subdirectory

When `coop` is used as a standalone project (`cmake -S . -B ...`), tests, benchmarks, and examples are built.
When included as a subdirectory, only the `coop` library target is built by default.

## Native HTTP client

For the matching server contracts, see [HTTP server parsing and policy](docs/http_server.md)
and [WebSocket framing and borrowed payloads](docs/websocket.md).

The native client is a streaming HTTP/1.x connection toolkit with borrowed views and
explicit completion/reuse. See [the client contract](docs/http_client.md) for construction,
lifetimes, framing, and caller-owned policy.

The parser regression suite runs without initializing io_uring:

```bash
./build/debug/bin/coop_http_parser_tests
```

`bench_http_parser` isolates parser CPU cost from the network in Release builds.

For explicit TLS trust, identity verification, and SNI setup, see
[the TLS client guide](docs/tls_client.md). The native streaming example is:

```bash
./build/debug/bin/http_fetch example.com 443 / --tls
./build/debug/bin/http_fetch 127.0.0.1 8080 /
./build/debug/bin/coop_tls_config_tests
```

The example uses the existing IPv4/DNS Connect helper and leaves redirects, retries,
and total transaction deadlines to application policy.

## DNS resolution

The [resolver guide](docs/dns_resolver.md) covers explicit configuration, borrowed
nameserver/hosts storage, lookup policy, and the system-configuration convenience API.
`coop_dns_parser_tests` exercises packet and configuration parsing without io_uring.

## CPU placement

Automatic cooperator pinning can trade physical-core capacity for sibling locality.
`COOP_CPU_POLICY` selects the repeating placement cycle:

| Value | Order |
| --- | --- |
| `cpu-order` (default) | Allowed logical CPU IDs in ascending order, including across NUMA nodes. |
| `cores-first` | One allowed thread per physical core before using further siblings, within each NUMA node. |
| `siblings-first` | All allowed SMT siblings of a core before the next core, within each NUMA node. |
| `no-smt` | One allowed thread per physical core; additional cooperators reuse these threads rather than selecting a second sibling. |

For example, on one node with allowed CPUs `0,1,8,9` and sibling pairs
`0,8` and `1,9`, `cores-first` produces `0,1,8,9`, `siblings-first` produces
`0,8,1,9`, and `no-smt` cycles over `0,1`. With adjacent sibling numbering
`0,1` and `2,3`, `cores-first` instead produces `0,2,1,3`. Set, for example,
`COOP_CPU_POLICY=siblings-first` before launching the runtime; `COOP_CPUS`
can further limit which siblings are eligible.

Topology-aware modes finish each NUMA node before moving to the next, with nodes
ordered by node ID, cores by their lowest system sibling ID, and siblings by CPU
ID. They support any number of siblings. `cpu-order` preserves numeric ordering
for compatibility; it does not promise NUMA locality. The default retains that
portable compatibility behavior because the best placement depends on the
machine, affinity mask and workload.

Discovery intersects `sched_getaffinity` with the online CPUs when available,
then applies `COOP_CPUS` (a CPU list such as `0-3,8`) and `COOP_NUMA_NODE` (one node
ID) by intersection. Siblings outside that set identify the core but are never
selected. Physical-core identity comes from Linux sysfs `thread_siblings_list`.
If these files are missing, unreadable, malformed or inconsistent for any
selected CPU, all policies fall back to ascending allowed CPU IDs. In that
fallback, `no-smt` cannot guarantee physical-core separation. CPU lists are
bounded by `CPU_SETSIZE`; unsupported sysfs lists also trigger this fallback.
The environment filters preserve their permissive syntax: `COOP_CPUS` splits
at commas or newlines, accepts signed numeric prefixes and ranges via `sscanf`,
ignores unrecognized tokens and consumes at most 4095 bytes. For example,
`COOP_CPUS="0, 2"` selects CPUs 0 and 2, and `COOP_CPUS="junk,2tail"` selects CPU 2.
`COOP_NUMA_NODE` accepts a signed numeric prefix; a value with no numeric prefix
prints a diagnostic and leaves the NUMA filter unapplied. A parsed node that does
not exist selects no CPUs. These environment rules do not relax strict sysfs
validation. An empty allowed set after environment filtering prints a diagnostic
and produces no automatic pinning; it never broadens the requested selection.

Every process begins the cycle at its first position, so processes sharing a
machine, such as tests run in parallel, all pin their first cooperator to the
same CPU. `COOP_CPU_START` moves where the cycle begins without changing its
order: `random` draws a position per process, and a non-negative decimal number
picks a repeatable one, taken modulo the cycle length. Anything else, including an
empty value, prints a diagnostic and aborts at the first automatic assignment. Under
a cgroup cpuset or `COOP_CPUS`, the cycle and therefore the start cover only the
allowed CPUs. A random start spreads processes but cannot see load: for work that
shares a machine with unrelated processes, `COOP_NO_PIN=1` lets the kernel move
threads to idle CPUs.

Topology and placement configuration are sampled once at first use; set variables
before starting cooperators. An unrecognized or empty `COOP_CPU_POLICY` prints a
diagnostic and aborts at the first automatic assignment. Explicit
`CooperatorConfiguration::cpuAffinity` takes precedence over automatic placement
and its filters. `COOP_NO_PIN=1` disables both explicit and automatic pinning,
without consulting the placement policy. Assignment cycles are process-wide;
startup order determines which cooperator receives each CPU. Oversubscribing a
cycle reuses CPUs and does not reserve cores exclusively for a cooperator.
