/* LD_PRELOAD library for tests/integration/storage_hang.py: while the file $HANG_STORAGE exists, file
   calls on paths with the text in it block, as on a network storage that does not answer. */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/statvfs.h>
#include <unistd.h>

#define REAL(name) ((__typeof__(&name))dlsym(RTLD_NEXT, #name))

static void wait_path(char const* path)
{
    char const* flag = getenv("HANG_STORAGE");
    FILE* file;
    while (flag != NULL && (file = fopen(flag, "r")) != NULL)
    {
        char text[64] = "";
        int const found = fgets(text, sizeof(text), file) != NULL && strstr(path, text) != NULL;
        fclose(file);
        if (!found)
        {
            return;
        }
        usleep(20000);
    }
}

static void wait_fd(int fd)
{
    char link[64];
    char path[512];
    snprintf(link, sizeof(link), "/proc/self/fd/%d", fd);
    ssize_t const n = readlink(link, path, sizeof(path) - 1);
    if (n > 0)
    {
        path[n] = 0;
        wait_path(path);
    }
}

ssize_t write(int fd, void const* data, size_t size)
{
    wait_fd(fd);
    return REAL(write)(fd, data, size);
}

ssize_t pread(int fd, void* data, size_t size, off_t offset)
{
    wait_fd(fd);
    return REAL(pread)(fd, data, size, offset);
}

int open(char const* path, int flags, ...)
{
    va_list args;
    va_start(args, flags);
    int const mode = va_arg(args, int);
    va_end(args);
    wait_path(path);
    return REAL(open)(path, flags, mode);
}

int statvfs(char const* path, struct statvfs* out)
{
    wait_path(path);
    return REAL(statvfs)(path, out);
}

/* The names of the calls in a program built with 64-bit file offsets (the same types on 64-bit Linux). */
ssize_t pread64(int fd, void* data, size_t size, off_t offset)
{
    return pread(fd, data, size, offset);
}

int open64(char const* path, int flags, ...)
{
    va_list args;
    va_start(args, flags);
    int const mode = va_arg(args, int);
    va_end(args);
    return open(path, flags, mode);
}

int statvfs64(char const* path, struct statvfs64* out)
{
    return statvfs(path, (struct statvfs*)out);
}
