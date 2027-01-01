#ifndef HG_ARM64_POLL_H
#define HG_ARM64_POLL_H
struct pollfd { int fd; short events; short revents; };
#define POLLIN 0x1
#define POLLOUT 0x4
#define POLLERR 0x8
#define POLLHUP 0x10
int poll(struct pollfd *, unsigned long, int);
#endif
