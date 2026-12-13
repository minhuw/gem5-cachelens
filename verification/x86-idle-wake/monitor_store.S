/*
 * Two-thread SE MONITOR/MWAIT cases (see test_idle_wake.py).
 *
 * The waiter MONITORs `line` and sets `armed`; the writer thread (clone,
 * on the second CPU) waits for it. STORE: the writer stores to `line`
 * between MONITOR and MWAIT, then sets `stored`; the waiter waits for
 * `stored` and executes MWAIT, which must not halt (the SDM's triggered
 * monitor; Linux mwait_idle's need_resched store after its check). WAKE:
 * the writer stores to `line` after the waiter halted in MWAIT, which must
 * wake it. NOSTORE: only `stored` is written, so MWAIT halts. REARM: as
 * STORE, but the waiter executes MONITOR again before MWAIT, which clears
 * the trigger, so MWAIT halts. SE has no interrupts: a halted waiter
 * never wakes. The waiter exits with m5_exit(0) after MWAIT.
 */

#include <gem5/asm/generic/m5ops.h>

#define SYS_clone 56
/* CLONE_VM | CLONE_FS | CLONE_FILES | CLONE_SIGHAND | CLONE_THREAD */
#define CLONE_FLAGS 0x10f00

.global _start
.section .text
_start:
    mov $SYS_clone, %eax
    mov $CLONE_FLAGS, %edi
    lea writer_stack_top(%rip), %rsi
    xor %edx, %edx
    xor %r10d, %r10d
    xor %r8d, %r8d
    syscall
    test %rax, %rax
    jz writer
    js .                            # clone failed: never exits

waiter:
    lea line(%rip), %rax
    xor %ecx, %ecx
    xor %edx, %edx
    monitor
    movl $1, armed(%rip)
#if !defined(WAKE)
1:  cmpl $1, stored(%rip)
    jne 1b
#endif
#if defined(REARM)
    lea line(%rip), %rax
    monitor
#endif
    xor %eax, %eax
    xor %ecx, %ecx
    mwait

    # m5_exit(0)
    xor %edi, %edi
    .byte 0x0f, 0x04
    .word M5OP_EXIT
1:  jmp 1b

writer:
1:  cmpl $1, armed(%rip)
    jne 1b
#if defined(WAKE)
    mov $10000, %ecx                # the waiter halts long before this
2:  dec %ecx
    jnz 2b
#endif
#if !defined(NOSTORE)
    movl $1, line(%rip)
#endif
    movl $1, stored(%rip)
1:  pause
    jmp 1b

.section .data
.balign 64
armed:
    .long 0
.balign 64
stored:
    .long 0
.balign 64
line:
    .zero 64
.balign 4096
    .zero 4096
writer_stack_top:

.section .note.GNU-stack,"",@progbits
