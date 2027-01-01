#ifndef HG_ARM64_UNISTD_H
#define HG_ARM64_UNISTD_H
#include <stddef.h>
#include <sys/types.h>
#define STDIN_FILENO 0
#define STDOUT_FILENO 1
#define STDERR_FILENO 2
#define F_OK 0
#define R_OK 4
#define W_OK 2
#define X_OK 1
ssize_t read(int, void *, size_t);
ssize_t write(int, const void *, size_t);
int close(int);
int pipe(int[2]);
pid_t fork(void);
int dup2(int, int);
int execvp(const char *, char *const[]);
void _exit(int) __attribute__((noreturn));
int access(const char *, int);
int unlink(const char *);
int fsync(int);
pid_t getpid(void);
unsigned sleep(unsigned);
int usleep(unsigned);
#endif
