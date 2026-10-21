.intel_syntax noprefix
.text
.global test_all
.global test_fib

# Entry 1: Comprehensive Arithmetic, Bitwise, Flags, and SSE
test_all:
    # Basic math and registers
    mov rax, 10
    mov rbx, 20
    add rax, rbx          # rax = 30
    sub rax, 5            # rax = 25
    imul rax, 2           # rax = 50

    # 32-bit zero extension test (dirty upper 32 bits must be zeroed)
    mov rbx, 0x1111222233334444
    mov ebx, 0x12345678
    mov edx, 0x00000002
    add ebx, edx          # ebx = 0x1234567a (rbx upper 32 bits should be zeroed)

    # Logic operations
    xor r8, r8
    mov r8, 0xFF00
    and r8, 0x0F0F        # r8 = 0x0F00
    or  r8, 0x00A0        # r8 = 0x0FA0

    # Shifts
    mov r9, 0x10
    shl r9, 3             # r9 = 0x80
    shr r9, 2             # r9 = 0x20

    # Special instructions (Haswell / BMI / Bit manipulation)
    mov r10, 0b10110010
    popcnt r11, r10       # r11 = 4 bits set
    lzcnt r12, r10        # r12 = 56 leading zeros
    tzcnt r13, r10        # r13 = 1 trailing zero

    # Loop with conditional jump (sum 1 to 5)
    xor r14, r14          # sum = 0
    mov r15, 1            # i = 1
loop_start:
    add r14, r15
    inc r15
    cmp r15, 6
    jne loop_start        # sum = 1+2+3+4+5 = 15

    # SSE float scalar math
    # xmm0 = 10.5f, xmm1 = 4.5f -> xmm0 = 15.0f
    # Set with integer representation:
    # 10.5f = 0x41280000, 4.5f = 0x40900000
    mov eax, 0x41280000
    mov [rsp - 8], eax
    movss xmm0, dword ptr [rsp - 8]

    mov eax, 0x40900000
    mov [rsp - 8], eax
    movss xmm1, dword ptr [rsp - 8]

    addss xmm0, xmm1

    # Call auxiliary function test_fib
    push rbp
    mov rbp, rsp
    push 6                # fib(6)
    call test_fib
    add rsp, 8
    mov rbp, [rsp]

    ret

# Entry 2: Recursive Fibonacci
# Input: [rsp+8] = n
# Output: rax = fib(n)
test_fib:
    mov rdx, [rsp + 8]
    cmp rdx, 1
    jle fib_base
    # fib(n-1)
    dec rdx
    push rdx
    call test_fib
    add rsp, 8
    push rax              # save fib(n-1)

    # fib(n-2)
    mov rdx, [rsp + 16]   # n was at +8 before push
    sub rdx, 2
    push rdx
    call test_fib
    add rsp, 8

    pop rcx               # fib(n-1)
    add rax, rcx          # rax = fib(n-1) + fib(n-2)
    ret
fib_base:
    mov rax, rdx
    ret
