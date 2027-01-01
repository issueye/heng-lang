#ifndef HG_ARM64_SETJMP_H
#define HG_ARM64_SETJMP_H
/* glibc aarch64 jmp_buf: 312 bytes */
typedef struct { long __buf[39]; } jmp_buf[1];
int setjmp(jmp_buf);
void longjmp(jmp_buf, int) __attribute__((noreturn));
#endif
