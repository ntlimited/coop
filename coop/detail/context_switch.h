#pragma once

#include <cstddef>

namespace coop
{

struct Context;

} // end namespace coop

// Assembly-level context switch core. Saves the callee-saved register state on the current
// stack, stores the stack pointer to *from_sp, loads to_sp as the new stack pointer, restores
// the target's state, and returns `result` to the resumed call site.
//
// x86-64:  saves %rbp, %rbx, %r12-%r15; swaps RSP.
// aarch64: saves x19-x28, fp, lr, d8-d15 (low 64 bits); swaps SP.
// Caller-saved vector data is preserved by the compiler when live across the ordinary call.
//
// FP controls and status are shared by all contexts on the OS thread: MXCSR and the x87
// control/status words on x86-64, FPCR/FPSR on aarch64. They are not saved or restored here.
// Temporary FP mode changes (rounding, denormals, exception masks) must be restored before
// any yield, block, spawn, or context exit that can switch contexts. Caller-saved exception flags
// are shared too; a context cannot rely on those flags surviving a switch.
//
extern "C" int _coop_switch_context(void** from_sp, void* to_sp, int result);

// Compiler-visible caller-saved switch convention (Clang 19+ preserve_none on x86-64 and
// aarch64). Unlike inline-asm clobber delegation (which hides the call from red-zone and whole-
// program analysis; see docs/context_switch_core_01.md), preserve_none is a real compiler-modeled
// calling convention in which GPRs (except frame/stack/base pointers) and SIMD registers
// (including aarch64 d8-d15) are caller-saved across the call boundary. Callers spill only values
// actually live across YieldFast(), while _coop_switch_context_fast saves and restores only the
// frame link and base pointer (rbp, rbx + ret on x86-64; x29, x30, x19 on aarch64) at the exact
// same 56-byte / 160-byte stack offsets decoded by detail/stack_walk.h and tools/coop_gdb.py.
// Non-Clang toolchains dispatch to a distinct standard-ABI fallback symbol so mixed-toolchain
// builds remain link- and ABI-safe.
//
#if defined(__clang__) && (__clang_major__ >= 19) && \
    (defined(__x86_64__) || defined(__aarch64__)) && \
    __has_cpp_attribute(clang::preserve_none)
#  define COOP_HAVE_PRESERVE_NONE 1
#  define COOP_PRESERVE_NONE [[clang::preserve_none]]
#else
#  define COOP_HAVE_PRESERVE_NONE 0
#  define COOP_PRESERVE_NONE
#endif

#if COOP_HAVE_PRESERVE_NONE
extern "C" int _coop_switch_context_to_fast(void** from_sp, void* to_sp, int result);
extern "C" COOP_PRESERVE_NONE int _coop_switch_context_fast(
    void** from_sp, void* to_sp, int result, int target_fast);
extern "C" COOP_PRESERVE_NONE int _coop_yield_fast_entry(coop::Context* ctx, int force);
#endif

// ContextSwitch — the call-site wrapper around _coop_switch_context.
//
// This is a plain, compiler-visible function call on every architecture, and that is a
// load-bearing design decision. The core saves callee-saved register data, while FP controls
// follow the shared-thread contract above. The compiler models the switch like any other call:
// it never spills live values into the red zone across it, LTO's whole-program codegen sees a
// real control transfer instead of an opaque asm block, and call-modeling toolchain features
// (sanitizers, CET, PGO) observe a well-formed call.
//
// The tempting alternative — hide the call inside inline asm and delegate the callee-saved
// registers to its clobber list, so the compiler spills only the ones live across a given
// switch — measures perf-neutral on this codebase and is unsafe precisely because it hides
// the call. See docs/context_switch_core_01.md before reintroducing it.
//
#if defined(__has_feature)
#  if __has_feature(thread_sanitizer)
#    define COOP_SWITCH_WRAPPER_ATTR __attribute__((no_sanitize("thread"), always_inline))
#  endif
#endif
#if !defined(COOP_SWITCH_WRAPPER_ATTR) && defined(__SANITIZE_THREAD__)
#  define COOP_SWITCH_WRAPPER_ATTR __attribute__((no_sanitize("thread"), always_inline))
#endif
#if !defined(COOP_SWITCH_WRAPPER_ATTR)
#  define COOP_SWITCH_WRAPPER_ATTR
#endif

static inline COOP_SWITCH_WRAPPER_ATTR int ContextSwitch(void** from_sp, void* to_sp, int result)
{
    return _coop_switch_context(from_sp, to_sp, result);
}

static inline COOP_SWITCH_WRAPPER_ATTR int ContextSwitchTo(
    void** from_sp, void* to_sp, int result, bool targetFast)
{
#if COOP_HAVE_PRESERVE_NONE
    if (targetFast)
    {
        return _coop_switch_context_to_fast(from_sp, to_sp, result);
    }
#else
    (void)targetFast;
#endif
    return _coop_switch_context(from_sp, to_sp, result);
}

COOP_PRESERVE_NONE static inline COOP_SWITCH_WRAPPER_ATTR int ContextSwitchFast(
    void** from_sp, void* to_sp, int result, int targetFast)
{
#if COOP_HAVE_PRESERVE_NONE
    return _coop_switch_context_fast(from_sp, to_sp, result, targetFast);
#else
    (void)targetFast;
    return _coop_switch_context(from_sp, to_sp, result);
#endif
}

// Assembly trampoline — first code a new context executes after the core restores its initial
// frame. Reads Context* from a register set up by ContextInit (x86-64: %rbp, aarch64: x19) and
// tail-calls CoopContextEntry.
//
extern "C" void _context_trampoline();

// C++ wrapper called by _context_trampoline. Invokes the context's entry function and handles
// exit back to the cooperator.
//
extern "C" void CoopContextEntry(coop::Context* ctx);

// Prepares a stack for first entry via ContextSwitch. Returns the initial stack pointer that
// ContextSwitch should switch to. FP controls/status remain shared with the OS thread.
//
void* ContextInit(void* stack_top, coop::Context* ctx);
