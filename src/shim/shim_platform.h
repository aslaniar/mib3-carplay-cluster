/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ============================================================================
 * shim_platform.h
 *
 * Single portability boundary for the modular shim.
 *
 * On the head unit (default build, aarch64 -nostdlib), no C library headers are
 * included because the unit runs glibc 2.23; only the exact libc symbols on the
 * link allowlist are declared by hand (never setenv).
 *
 * When SHIM_HOST_TEST is defined (host unit tests on macOS or Linux), real
 * platform headers are included so the exact shipping modules compile and run
 * natively against real OS sockets and files.
 * ==========================================================================*/
#ifndef MIB3_SHIM_PLATFORM_H
#define MIB3_SHIM_PLATFORM_H

#include "../mib3_shared.h"

/* ---- four exported AirPlay seams ----------------------------------------- */
int   AirPlayInfoArrayAddScreenDisplay(void **displayList,
                                       const void *displayIdentifier,
                                       int features,
                                       int primaryInputDevice,
                                       int maximumFramesPerSecond,
                                       int widthInPixels,
                                       int heightInPixels,
                                       int widthInMillimetres,
                                       int heightInMillimetres);
void *AirPlayCopyServerInfo(void *server, void *unusedSecondArgument, void *errorOut);
int   AirPlayReceiverSessionSetup(void *session,
                                  void *requestDictionary,
                                  void **responseDictionaryOut,
                                  int fourthArgument);
void  AirPlayReceiverSessionSetDelegate(void *session, void *delegateTable);
int   AirPlayReceiverSessionSetNightMode(void *session, int night,
                                         void *completion, void *context);

/* ---- base scalar types --------------------------------------------------- */
typedef unsigned char  byte;
typedef unsigned int   word32;
typedef unsigned long  word64;
typedef long           signedWord;
typedef unsigned long  frameSequence;

#if defined(SHIM_HOST_TEST)

#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#define ERROR_NUMBER         errno
#define FCNTL_GETFL          F_GETFL
#define FCNTL_SETFL          F_SETFL
#define FLAG_WRITE_ONLY      O_WRONLY
#define FLAG_CREATE          O_CREAT
#define FLAG_TRUNCATE        O_TRUNC
#define FLAG_APPEND          O_APPEND
#define FLAG_NONBLOCKING     O_NONBLOCK
#define LOOKUP_NEXT_OBJECT   ((void *)-1L)
#define LOOKUP_ANY_OBJECT    ((void *)0)
#define SOCKET_DOMAIN_UNIX   AF_UNIX
#define SOCKET_DOMAIN_INET   AF_INET
#define SOCKET_DOMAIN_INET6  AF_INET6
#define SOCKET_STREAM        SOCK_STREAM
#define SOCKET_DATAGRAM      SOCK_DGRAM
#define SOCKET_LEVEL_BASE    SOL_SOCKET
#define SOCKET_LEVEL_IPV6    IPPROTO_IPV6
#define SOCKET_OPTION_REUSE_ADDRESS SO_REUSEADDR
#define SOCKET_OPTION_SEND_BUFFER   SO_SNDBUF
#define SOCKET_OPTION_IPV6_ONLY_V6  IPV6_V6ONLY
#define POLL_READABLE        POLLIN
#define POLL_WRITABLE        POLLOUT
#define POLL_ERROR           POLLERR
#define POLL_HANGUP          POLLHUP
#define POLL_INVALID         POLLNVAL
#define ERROR_INTERRUPTED    EINTR
#define ERROR_WOULD_BLOCK    EAGAIN
#ifdef MSG_NOSIGNAL
#define SEND_FLAG_NO_SIGNAL  MSG_NOSIGNAL
#else
#define SEND_FLAG_NO_SIGNAL  0
#endif
#define SEND_FLAG_DO_NOT_WAIT MSG_DONTWAIT
#define ADDRESS_FAMILY_UNIX  AF_UNIX
#define ADDRESS_FAMILY_INET  AF_INET
#define ADDRESS_FAMILY_INET6 AF_INET6
#define SHIM_SOCKADDR(p)     ((struct sockaddr *)(void *)(p))
#define SHIM_CSOCKADDR(p)    ((const struct sockaddr *)(const void *)(p))
#define SHIM_POLLFD(p)       ((struct pollfd *)(void *)(p))

#else /* freestanding aarch64-linux-gnu unit build */

extern void *dlsym(void *libraryHandle, const char *symbolName);
extern char *getenv(const char *variableName);
extern unsigned long strlen(const char *text);
extern int   open(const char *path, int flags, ...);
extern long  write(int filedescriptor, const void *buffer, unsigned long byteCount);
extern long  read(int filedescriptor, void *buffer, unsigned long byteCount);
extern int   close(int filedescriptor);
extern void *memset(void *destination, int fillByte, unsigned long byteCount);
extern void *memcpy(void *destination, const void *source, unsigned long byteCount);
extern int   strcmp(const char *first, const char *second);
extern long  time(long *secondsOut);
extern int   getpid(void);
extern void *malloc(unsigned long byteCount);
extern void  free(void *memory);
extern int   access(const char *path, int mode);
extern int   socket(int domain, int type, int protocol);
extern int   connect(int filedescriptor, const void *address, unsigned int addressLength);
extern int   bind(int filedescriptor, const void *address, unsigned int addressLength);
extern int   listen(int filedescriptor, int backlog);
extern int   accept(int filedescriptor, void *addressOut, unsigned int *addressLengthOut);
extern int   setsockopt(int filedescriptor, int level, int option,
                        const void *value, unsigned int valueLength);
extern int   getsockopt(int filedescriptor, int level, int option,
                        void *valueOut, unsigned int *valueLengthInOut);
extern int   getsockname(int filedescriptor, void *addressOut, unsigned int *addressLengthInOut);
extern long  send(int filedescriptor, const void *buffer, unsigned long byteCount, int flags);
extern long  sendto(int filedescriptor, const void *buffer, unsigned long byteCount,
                    int flags, const void *address, unsigned int addressLength);
extern long  recvfrom(int filedescriptor, void *buffer, unsigned long byteCount,
                      int flags, void *addressOut, unsigned int *addressLengthInOut);
extern int   poll(void *pollDescriptorArray, unsigned long count, int timeoutMilliseconds);
extern int   unlink(const char *path);
extern int   rename(const char *oldPath, const char *newPath);
extern int   fcntl(int filedescriptor, int cmd, ...);
extern int  *__errno_location(void);

#define ERROR_NUMBER         (*__errno_location())
#define FCNTL_GETFL          3
#define FCNTL_SETFL          4
#define FLAG_WRITE_ONLY      1
#define FLAG_CREATE          0100
#define FLAG_TRUNCATE        01000
#define FLAG_APPEND          02000
#define FLAG_NONBLOCKING     04000
#define LOOKUP_NEXT_OBJECT   ((void *)-1L)
#define LOOKUP_ANY_OBJECT    ((void *)0)
#define SOCKET_DOMAIN_UNIX   1
#define SOCKET_DOMAIN_INET   2
#define SOCKET_DOMAIN_INET6  10
#define SOCKET_STREAM        1
#define SOCKET_DATAGRAM      2
#define SOCKET_LEVEL_BASE    1
#define SOCKET_LEVEL_IPV6    41
#define SOCKET_OPTION_REUSE_ADDRESS 2
#define SOCKET_OPTION_SEND_BUFFER   7
#define SOCKET_OPTION_IPV6_ONLY_V6  26
#define POLL_READABLE        1
#define POLL_WRITABLE        4
#define POLL_ERROR           8
#define POLL_HANGUP          16
#define POLL_INVALID         32
#define ERROR_INTERRUPTED    4
#define ERROR_WOULD_BLOCK    11
#define SEND_FLAG_NO_SIGNAL  0x4000
#define SEND_FLAG_DO_NOT_WAIT 0x40
#define ADDRESS_FAMILY_UNIX  1
#define ADDRESS_FAMILY_INET  2
#define ADDRESS_FAMILY_INET6 10
#define SHIM_SOCKADDR(p)     ((void *)(p))
#define SHIM_CSOCKADDR(p)    ((const void *)(p))
#define SHIM_POLLFD(p)       ((void *)(p))

#endif /* SHIM_HOST_TEST */

/* ---- errno helpers ------------------------------------------------------- */
static inline int error_is_interrupted(void)
{
    return ERROR_NUMBER == ERROR_INTERRUPTED;
}

static inline int error_would_block(void)
{
#if defined(SHIM_HOST_TEST) && defined(EWOULDBLOCK) && (EWOULDBLOCK != EAGAIN)
    return ERROR_NUMBER == ERROR_WOULD_BLOCK || ERROR_NUMBER == EWOULDBLOCK;
#else
    return ERROR_NUMBER == ERROR_WOULD_BLOCK;
#endif
}

/* ---- lightweight ARM64-safe atomics & spinlock --------------------------- */
static inline void shim_spin_lock(volatile int *lock)
{
    while (__atomic_test_and_set(lock, __ATOMIC_ACQUIRE)) {
        /* brief spin: every critical section here is tiny in-memory work */
    }
}

static inline void shim_spin_unlock(volatile int *lock)
{
    __atomic_clear(lock, __ATOMIC_RELEASE);
}

#endif /* MIB3_SHIM_PLATFORM_H */
