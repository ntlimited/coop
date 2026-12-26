// Assembly entry wrapper for YieldFast under Clang's preserve_none calling convention.
//
// Callers combining over-aligned stack variables (e.g. alignas(64)) with dynamic stack allocation
// (alloca / VLA) reserve a dedicated base pointer register (%rbx on x86-64, x19 on AArch64) and
// expect callees to preserve it even across preserve_none calls, whereas a C++ callee compiled
// with preserve_none treats %rbx / x19 as scratch when it has no dynamic stack realignment of its
// own. Saving %rbx / x19 here on the calling fiber's stack before entering the C++ body guarantees
// base-pointer preservation across both switch and elided-return paths while keeping a valid frame
// pointer link for stack_walk.h and coop_gdb.py.
//
#if defined(__clang__) && (__clang_major__ >= 19)

#if defined(__x86_64__)

.text
.globl _coop_yield_fast_entry
.type _coop_yield_fast_entry, @function
.align 16
_coop_yield_fast_entry:
    pushq %rbp
    movq  %rsp, %rbp
    pushq %rbx
    subq  $8, %rsp
    call  _coop_yield_fast_body
    addq  $8, %rsp
    popq  %rbx
    popq  %rbp
    ret
.size _coop_yield_fast_entry, .-_coop_yield_fast_entry

#elif defined(__aarch64__)

.text
.globl _coop_yield_fast_entry
.type _coop_yield_fast_entry, @function
.align 4
_coop_yield_fast_entry:
    stp x29, x30, [sp, #-32]!
    mov x29, sp
    str x19, [sp, #16]
    bl  _coop_yield_fast_body
    ldr x19, [sp, #16]
    ldp x29, x30, [sp], #32
    ret
.size _coop_yield_fast_entry, .-_coop_yield_fast_entry

#endif

#endif

.section .note.GNU-stack,"",@progbits
