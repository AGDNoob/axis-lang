/*
 * axis_rt.h – Machine code of the runtime helpers that read input.
 *
 * Position-independent functions, embedded by the PE and ELF writers.  They
 * use the internal calling convention: arguments in RCX and RDX, everything
 * but RAX, RCX, RDX and R8-R11 is preserved.
 */
#ifndef AXIS_RT_H
#define AXIS_RT_H

#include <stdint.h>

/*
 * Parse a decimal integer: RCX = text -> RAX = value, EDX = 1 on failure.
 * Allows blanks around the number and a sign; anything else, no digits at all
 * or a value outside of i64 is a failure (and yields 0).
 */
static const uint8_t RT_PARSE_I64[] = {
    0x31, 0xC0,                                /*      xor eax,eax                  */
    0x45, 0x31, 0xC0,                          /*      xor r8d,r8d                  */
    0x45, 0x31, 0xC9,                          /*      xor r9d,r9d                  */
    0x0F, 0xB6, 0x11,                          /* L1:  movzx edx,byte [rcx]         */
    0x80, 0xFA, 0x20,                          /*      cmp dl,32                    */
    0x74, 0x05,                                /*      je L2                        */
    0x80, 0xFA, 0x09,                          /*      cmp dl,9                     */
    0x75, 0x05,                                /*      jne L3                       */
    0x48, 0xFF, 0xC1,                          /* L2:  inc rcx                      */
    0xEB, 0xEE,                                /*      jmp L1                       */
    0x80, 0xFA, 0x2D,                          /* L3:  cmp dl,45                    */
    0x75, 0x05,                                /*      jne L4                       */
    0x41, 0xFF, 0xC0,                          /*      inc r8d                      */
    0xEB, 0x05,                                /*      jmp L5                       */
    0x80, 0xFA, 0x2B,                          /* L4:  cmp dl,43                    */
    0x75, 0x03,                                /*      jne L6                       */
    0x48, 0xFF, 0xC1,                          /* L5:  inc rcx                      */
    0x0F, 0xB6, 0x11,                          /* L6:  movzx edx,byte [rcx]         */
    0x83, 0xEA, 0x30,                          /*      sub edx,48                   */
    0x83, 0xFA, 0x09,                          /*      cmp edx,9                    */
    0x77, 0x16,                                /*      ja L7                        */
    0x48, 0x6B, 0xC0, 0x0A,                    /*      imul rax,rax,10              */
    0x70, 0x38,                                /*      jo L12                       */
    0x48, 0x29, 0xD0,                          /*      sub rax,rdx                  */
    0x70, 0x33,                                /*      jo L12                       */
    0x41, 0xB9, 0x01, 0x00, 0x00, 0x00,        /*      mov r9d,1                    */
    0x48, 0xFF, 0xC1,                          /*      inc rcx                      */
    0xEB, 0xDF,                                /*      jmp L6                       */
    0x45, 0x85, 0xC9,                          /* L7:  test r9d,r9d                 */
    0x74, 0x23,                                /*      je L12                       */
    0x0F, 0xB6, 0x11,                          /* L8:  movzx edx,byte [rcx]         */
    0x84, 0xD2,                                /*      test dl,dl                   */
    0x74, 0x0F,                                /*      je L10                       */
    0x80, 0xFA, 0x20,                          /*      cmp dl,32                    */
    0x74, 0x05,                                /*      je L9                        */
    0x80, 0xFA, 0x09,                          /*      cmp dl,9                     */
    0x75, 0x12,                                /*      jne L12                      */
    0x48, 0xFF, 0xC1,                          /* L9:  inc rcx                      */
    0xEB, 0xEA,                                /*      jmp L8                       */
    0x45, 0x85, 0xC0,                          /* L10: test r8d,r8d                 */
    0x75, 0x05,                                /*      jne L11                      */
    0x48, 0xF7, 0xD8,                          /*      neg rax                      */
    0x70, 0x03,                                /*      jo L12                       */
    0x31, 0xD2,                                /* L11: xor edx,edx                  */
    0xC3,                                      /*      ret                          */
    0x31, 0xC0,                                /* L12: xor eax,eax                  */
    0xBA, 0x01, 0x00, 0x00, 0x00,              /*      mov edx,1                    */
    0xC3,                                      /*      ret                          */
};

/*
 * Read one line from stdin with system calls -> RAX = text without the line
 * end, in memory of its own (from brk), EDX = 1 if the input had already ended.
 * Reads byte by byte, so that the following lines stay in the pipe.
 */
static const uint8_t RT_LINUX_READ_LINE[] = {
    0x53,                                      /*      push rbx                     */
    0x56,                                      /*      push rsi                     */
    0x57,                                      /*      push rdi                     */
    0x41, 0x54,                                /*      push r12                     */
    0x41, 0x55,                                /*      push r13                     */
    0x41, 0x56,                                /*      push r14                     */
    0x31, 0xFF,                                /*      xor edi,edi                  */
    0xB8, 0x0C, 0x00, 0x00, 0x00,              /*      mov eax,12                   */
    0x0F, 0x05,                                /*      syscall                      */
    0x48, 0x89, 0xC3,                          /*      mov rbx,rax                  */
    0x49, 0x89, 0xC4,                          /*      mov r12,rax                  */
    0x49, 0x89, 0xC5,                          /*      mov r13,rax                  */
    0x49, 0x8D, 0x44, 0x24, 0x01,              /* L1:  lea rax,[r12+1]              */
    0x4C, 0x39, 0xE8,                          /*      cmp rax,r13                  */
    0x72, 0x11,                                /*      jb L2                        */
    0x49, 0x81, 0xC5, 0x00, 0x10, 0x00, 0x00,  /*      add r13,4096                 */
    0x4C, 0x89, 0xEF,                          /*      mov rdi,r13                  */
    0xB8, 0x0C, 0x00, 0x00, 0x00,              /*      mov eax,12                   */
    0x0F, 0x05,                                /*      syscall                      */
    0x31, 0xC0,                                /* L2:  xor eax,eax                  */
    0x31, 0xFF,                                /*      xor edi,edi                  */
    0x4C, 0x89, 0xE6,                          /*      mov rsi,r12                  */
    0xBA, 0x01, 0x00, 0x00, 0x00,              /*      mov edx,1                    */
    0x0F, 0x05,                                /*      syscall                      */
    0x45, 0x31, 0xF6,                          /*      xor r14d,r14d                */
    0x48, 0x83, 0xF8, 0x01,                    /*      cmp rax,1                    */
    0x75, 0x0C,                                /*      jne L3                       */
    0x41, 0x80, 0x3C, 0x24, 0x0A,              /*      cmp byte [r12],10            */
    0x74, 0x0C,                                /*      je L4                        */
    0x49, 0xFF, 0xC4,                          /*      inc r12                      */
    0xEB, 0xC2,                                /*      jmp L1                       */
    0x49, 0x39, 0xDC,                          /* L3:  cmp r12,rbx                  */
    0x41, 0x0F, 0x94, 0xC6,                    /*      sete r14b                    */
    0x49, 0x39, 0xDC,                          /* L4:  cmp r12,rbx                  */
    0x74, 0x0B,                                /*      je L5                        */
    0x41, 0x80, 0x7C, 0x24, 0xFF, 0x0D,        /*      cmp byte [r12-1],13          */
    0x75, 0x03,                                /*      jne L5                       */
    0x49, 0xFF, 0xCC,                          /*      dec r12                      */
    0x41, 0xC6, 0x04, 0x24, 0x00,              /* L5:  mov byte [r12],0             */
    0x49, 0x8D, 0x7C, 0x24, 0x01,              /*      lea rdi,[r12+1]              */
    0xB8, 0x0C, 0x00, 0x00, 0x00,              /*      mov eax,12                   */
    0x0F, 0x05,                                /*      syscall                      */
    0x48, 0x89, 0xD8,                          /*      mov rax,rbx                  */
    0x44, 0x89, 0xF2,                          /*      mov edx,r14d                 */
    0x41, 0x5E,                                /*      pop r14                      */
    0x41, 0x5D,                                /*      pop r13                      */
    0x41, 0x5C,                                /*      pop r12                      */
    0x5F,                                      /*      pop rdi                      */
    0x5E,                                      /*      pop rsi                      */
    0x5B,                                      /*      pop rbx                      */
    0xC3,                                      /*      ret                          */
};

/*
 * The same for Windows: RCX = getchar, RDX = realloc (both from msvcrt).
 */
static const uint8_t RT_WIN_READ_LINE[] = {
    0x53,                                      /*      push rbx                     */
    0x56,                                      /*      push rsi                     */
    0x57,                                      /*      push rdi                     */
    0x55,                                      /*      push rbp                     */
    0x41, 0x54,                                /*      push r12                     */
    0x41, 0x55,                                /*      push r13                     */
    0x48, 0x83, 0xEC, 0x28,                    /*      sub rsp,40                   */
    0x48, 0x89, 0xCE,                          /*      mov rsi,rcx                  */
    0x48, 0x89, 0xD7,                          /*      mov rdi,rdx                  */
    0x31, 0xDB,                                /*      xor ebx,ebx                  */
    0x31, 0xED,                                /*      xor ebp,ebp                  */
    0x45, 0x31, 0xE4,                          /*      xor r12d,r12d                */
    0x48, 0x8D, 0x45, 0x02,                    /* L1:  lea rax,[rbp+2]              */
    0x4C, 0x39, 0xE0,                          /*      cmp rax,r12                  */
    0x76, 0x10,                                /*      jbe L2                       */
    0x4F, 0x8D, 0x64, 0x24, 0x40,              /*      lea r12,[r12+r12*1+64]       */
    0x48, 0x89, 0xD9,                          /*      mov rcx,rbx                  */
    0x4C, 0x89, 0xE2,                          /*      mov rdx,r12                  */
    0xFF, 0xD7,                                /*      call rdi                     */
    0x48, 0x89, 0xC3,                          /*      mov rbx,rax                  */
    0xFF, 0xD6,                                /* L2:  call rsi                     */
    0x45, 0x31, 0xED,                          /*      xor r13d,r13d                */
    0x83, 0xF8, 0xFF,                          /*      cmp eax,0xffffffff           */
    0x74, 0x0D,                                /*      je L3                        */
    0x83, 0xF8, 0x0A,                          /*      cmp eax,10                   */
    0x74, 0x0F,                                /*      je L4                        */
    0x88, 0x04, 0x2B,                          /*      mov byte [rbx+rbp*1],al      */
    0x48, 0xFF, 0xC5,                          /*      inc rbp                      */
    0xEB, 0xD0,                                /*      jmp L1                       */
    0x48, 0x85, 0xED,                          /* L3:  test rbp,rbp                 */
    0x41, 0x0F, 0x94, 0xC5,                    /*      sete r13b                    */
    0x48, 0x85, 0xED,                          /* L4:  test rbp,rbp                 */
    0x74, 0x0A,                                /*      je L5                        */
    0x80, 0x7C, 0x2B, 0xFF, 0x0D,              /*      cmp byte [rbx+rbp*1-1],13    */
    0x75, 0x03,                                /*      jne L5                       */
    0x48, 0xFF, 0xCD,                          /*      dec rbp                      */
    0xC6, 0x04, 0x2B, 0x00,                    /* L5:  mov byte [rbx+rbp*1],0       */
    0x48, 0x89, 0xD8,                          /*      mov rax,rbx                  */
    0x44, 0x89, 0xEA,                          /*      mov edx,r13d                 */
    0x48, 0x83, 0xC4, 0x28,                    /*      add rsp,40                   */
    0x41, 0x5D,                                /*      pop r13                      */
    0x41, 0x5C,                                /*      pop r12                      */
    0x5D,                                      /*      pop rbp                      */
    0x5F,                                      /*      pop rdi                      */
    0x5E,                                      /*      pop rsi                      */
    0x5B,                                      /*      pop rbx                      */
    0xC3,                                      /*      ret                          */
};

#endif /* AXIS_RT_H */
