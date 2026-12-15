.section .text
.global _start
_start:
  mov %rsp, %rdi
  lea main(%rip), %rsi
  call __mlibc_entry
#ifdef ZANDEX_NATIVE
/* The native ABI's note: the kernel runs this program as native
 * (plans/native-toolchain.md). */
.pushsection .note.zandex.abi,"a",@note
.balign 4
.long 7
.long 4
.long 1
.asciz "Zandex"
.balign 4
.long 1
.popsection
#endif
.section .note.GNU-stack,"",%progbits
