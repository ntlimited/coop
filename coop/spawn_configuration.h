#pragma once

#include <cstddef>

#include "detail/asan_fiber.h"

// CMake and Bazel propagate one build-level value to the library and its consumers.
// An unmanaged build defaults to 16 KiB; define this macro consistently in every
// translation unit (65536 is the sanitizer default supplied by both build systems).
//
#ifndef COOP_DEFAULT_STACK_SIZE
#define COOP_DEFAULT_STACK_SIZE 16384
#endif

// Compact 4 KiB microstack budget for leaf tasks and dense fan-out that perform bounded local
// work without deep third-party call chains. Expands automatically to at least 64 KiB under
// AddressSanitizer or ThreadSanitizer (whether configured by the build system or detected directly
// by the compiler) or whenever COOP_DEFAULT_STACK_SIZE exceeds 16 KiB.
//
#ifndef COOP_MICRO_STACK_SIZE
#if COOP_HAVE_ASAN || COOP_HAVE_TSAN || defined(COOP_ASAN_CONFIGURED) || \
    defined(COOP_TSAN_CONFIGURED) || (COOP_DEFAULT_STACK_SIZE > 16384)
#define COOP_MICRO_STACK_SIZE \
    ((COOP_DEFAULT_STACK_SIZE) >= 65536 ? (COOP_DEFAULT_STACK_SIZE) : 65536)
#else
#define COOP_MICRO_STACK_SIZE 4096
#endif
#endif

namespace coop
{

struct SpawnConfiguration
{
    int priority;
    size_t stackSize;

    // A daemon context (Grid stealer, background poller) is alive but does NOT count as
    // "real work" — Cooperator::NonDaemonContexts() excludes it, so a drain that waits
    // for outstanding work to finish is not held open by background helpers. Default
    // false; only daemon spawns touch the count, so non-daemon spawns pay nothing.
    //
    bool daemon = false;

    // Defer first entry: initialize the context's stack frame and queue it on the cooperator's
    // runnable list (YIELDED) instead of switching into it immediately. Safe inside a
    // run-to-completion ThunkScope (Erg, Continuation, Notification) where suspending the caller
    // is forbidden.
    //
    bool defer = false;

    // Start as a root context (m_parent == nullptr) rather than attaching to m_scheduled's child
    // tree, so an independent worker spawned from a transient caller or stealer daemon is neither
    // cancelled by caller exit nor linked onto the daemon's child list.
    //
    bool detached = false;
};

static const SpawnConfiguration s_defaultConfiguration = {
    .priority = 0,
    .stackSize = COOP_DEFAULT_STACK_SIZE,
    .daemon = false,
    .defer = false,
    .detached = false,
};

static const SpawnConfiguration s_microConfiguration = {
    .priority = 0,
    .stackSize = COOP_MICRO_STACK_SIZE,
    .daemon = false,
    .defer = false,
    .detached = false,
};

} // end namespace coop
