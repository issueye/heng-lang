#ifndef HG_ARM64_ERRNO_H
#define HG_ARM64_ERRNO_H
int *__errno_location(void);
#define errno (*__errno_location())
#define EINTR 4
#define EAGAIN 11
#define ENOMEM 12
#define EINVAL 22
#endif
