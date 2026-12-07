; RUN: llvm-mc -triple=tms9900 -filetype=obj %s -o - | llvm-objdump -s -j .rodata - | FileCheck %s
; Verify GNU-dialect .ascii/.asciz strings honor backslash escapes (\" and \\)
; and preserve internal spaces/semicolons (needed for Rust LTO .llvmbc blobs).

        .section .rodata,"a",@progbits
        .ascii "A\"B  C;D\\"
        .byte 0

; CHECK: Contents of section .rodata:
; CHECK-NEXT: 0000 41224220 20433b44 5c00
