/*
 * Preloaded, this has QEMU find the host's name servers in $NAMES_FILE, which
 * takes a second where it is not in the host's memory: where nobody has looked
 * at it for 0.8 s. A name server is asked at port $NAMES_PORT, as 53 takes
 * root.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#define _GNU_SOURCE
#include <dlfcn.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define REAL(name) ((__typeof__(name) *)dlsym(RTLD_NEXT, #name))

static double now(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec / 1e9;
}

static const char *find(const char *path)
{
    static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    static double last;

    if (strcmp(path, "/etc/resolv.conf")) {
        return path;
    }
    pthread_mutex_lock(&lock);
    if (now() - last > 0.8) {
        fprintf(stderr, "names: a look from the disk\n");
        sleep(1);
    }
    last = now();
    pthread_mutex_unlock(&lock);
    return getenv("NAMES_FILE");
}

int stat(const char *path, struct stat *st)
{
    return REAL(stat)(find(path), st);
}

int stat64(const char *path, struct stat64 *st)
{
    return REAL(stat64)(find(path), st);
}

FILE *fopen(const char *path, const char *mode)
{
    return REAL(fopen)(find(path), mode);
}

FILE *fopen64(const char *path, const char *mode)
{
    return REAL(fopen64)(find(path), mode);
}

int open(const char *path, int flags, ...)
{
    va_list more;
    int mode;

    va_start(more, flags);
    mode = flags & (O_CREAT | __O_TMPFILE) ? va_arg(more, int) : 0;
    va_end(more);
    return REAL(open)(find(path), flags, mode);
}

int open64(const char *path, int flags, ...)
{
    va_list more;
    int mode;

    va_start(more, flags);
    mode = flags & (O_CREAT | __O_TMPFILE) ? va_arg(more, int) : 0;
    va_end(more);
    return REAL(open64)(find(path), flags, mode);
}

ssize_t sendto(int fd, const void *buf, size_t len, int flags,
               const struct sockaddr *to, socklen_t size)
{
    struct sockaddr_in in;

    if (to && to->sa_family == AF_INET) {
        memcpy(&in, to, sizeof(in));
        if (in.sin_port == htons(53)) {
            in.sin_port = htons(atoi(getenv("NAMES_PORT")));
        }
        to = (struct sockaddr *)&in;
    }
    return REAL(sendto)(fd, buf, len, flags, to, size);
}

ssize_t recvfrom(int fd, void *buf, size_t len, int flags,
                 struct sockaddr *from, socklen_t *size)
{
    ssize_t ret = REAL(recvfrom)(fd, buf, len, flags, from, size);
    struct sockaddr_in *in = (struct sockaddr_in *)from;

    if (ret >= 0 && from && from->sa_family == AF_INET &&
        in->sin_port == htons(atoi(getenv("NAMES_PORT")))) {
        in->sin_port = htons(53);
    }
    return ret;
}
