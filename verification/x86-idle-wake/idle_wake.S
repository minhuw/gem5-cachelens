/*
 * Bare-metal x86 HLT/MWAIT wakeup cases (see test_idle_wake.py).
 *
 * The local APIC timer posts vector 0x40. PENDING cases let it post while
 * IF = 0 (polling IRR), then idle with STI; HLT or STI; MWAIT, as Linux's
 * default_idle/mwait_idle do: the core must take the interrupt instead of
 * halting. SLEEP cases idle first and let the timer wake the core. MASKED
 * halts with IF = 0 and the interrupt pending: HLT must halt (and nothing
 * wakes it). ACCEPTED (O3): a self-IPI posts VECTOR while IF = 1 and the CLI
 * behind it masks it before commit takes it; O3 then squashes after the STI
 * that unmasks it. The STI shadow defers it past MWAIT, which does not halt.
 * Without the shadow commit accepted it at once (IRR to ISR), and the MWAIT
 * halted: a speculative one, refetched before the trap squash, with VECTOR
 * in service; a non-speculative one on the interrupt's return.
 * Each case exits once the handler has run.
 */

#include <gem5/asm/generic/m5ops.h>

#define APIC 0xfee00000
#define VECTOR 0x40
#define IDT_GATE 0x400                /* VECTOR * 16 */
#define IRR_REG 0x220                 /* IRR word holding VECTOR */
#define IRR_BIT 0x1

.global _start
.section .text
_start:
    lea stack_top(%rip), %rsp

    # 64-bit interrupt gate for VECTOR: selector 0x08 (the workload's CS).
    lea handler(%rip), %rax
    lea idt + IDT_GATE(%rip), %rdi
    mov %ax, (%rdi)
    movw $0x08, 2(%rdi)
    movw $0x8e00, 4(%rdi)
    shr $16, %rax
    mov %ax, 6(%rdi)
    shr $16, %rax
    mov %eax, 8(%rdi)
    lidt idtr(%rip)

    mov $APIC, %ebx
    movl $0x1ff, 0xf0(%rbx)         # SVR: enabled, spurious vector 0xff
    movl $0xb, 0x3e0(%rbx)          # timer divide by 1
    movl $VECTOR, 0x320(%rbx)       # LVT timer: one-shot, unmasked

#if defined(ACCEPTED)
#elif defined(SLEEP)
    movl $4000, 0x380(%rbx)         # fires after the core has halted
#else
    movl $1, 0x380(%rbx)
1:  testl $IRR_BIT, IRR_REG(%rbx)
    jz 1b                           # IRR: posted while IF = 0
#endif

#if defined(MASKED)
    hlt
#elif defined(ACCEPTED)
    mov monitored_line(%rip), %edx  # MWAIT's load hits in L1
    sti
    movl $(VECTOR | (1 << 18)), 0x300(%rbx)  # self-IPI while IF = 1
    cli                             # executes after the ICR write lands
    jmp 2f
    # STI; MWAIT end a 64-byte fetch block: fetch has moved on to the wait
    # loop when commit squashes after STI, so refetching MWAIT takes an
    # I-cache access, and commit accepts the interrupt meanwhile.
.balign 64
2:  .fill 42, 1, 0x90
    lea monitored_line(%rip), %rax  # 7 bytes
    xor %ecx, %ecx
    xor %edx, %edx
    monitor
    xor %eax, %eax
    xor %ecx, %ecx
    sti
    mwait
#elif defined(HLT)
    sti
    hlt
#elif defined(MWAIT)
    lea monitored_line(%rip), %rax
    xor %ecx, %ecx
    xor %edx, %edx
    monitor
    xor %eax, %eax
    xor %ecx, %ecx
    sti
    mwait
#else
#error Unknown idle case
#endif
    # O3 may still commit younger instructions before it takes the
    # interrupt, so wait for the handler with IF unchanged.
1:  cmpl $1, taken(%rip)
    jne 1b

    # m5_exit(0)
    xor %edi, %edi
    .byte 0x0f, 0x04
    .word M5OP_EXIT
1:  jmp 1b

handler:
    movl $1, taken(%rip)
    push %rbx
    mov $APIC, %ebx
    movl $0, 0xb0(%rbx)             # EOI
    pop %rbx
    iretq

.section .data
.balign 16
idtr:
    .word 0xfff
    .quad idt
.balign 64
taken:
    .long 0
.balign 64
monitored_line:
    .zero 64
.balign 4096
idt:
    .zero 0x1000
.balign 16
    .zero 4096
stack_top:

.section .note.GNU-stack,"",@progbits
