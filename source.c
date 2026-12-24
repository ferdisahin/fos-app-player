#define _GNU_SOURCE
#include "source.h"
#include <errno.h>
#include <fcntl.h>
#include <linux/cdrom.h>
#include <linux/fs.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>

#define CACHE (1 << 20)

bool source_open(Source *source, int fd, const char *path) {
    struct stat status;
    memset(source, 0, sizeof(*source));
    source->fd = fd;
    snprintf(source->path, sizeof(source->path), "%s", path);
    if (fstat(fd, &status) != 0) return false;
    source->drive = S_ISBLK(status.st_mode);
    if (source->drive) {
        /* An audio CD has no size. */
        if (ioctl(fd, BLKGETSIZE64, &source->size) != 0) source->size = 0;
        ioctl(fd, CDROM_SELECT_SPEED, 0); /* As fast as it can. */
    } else source->size = (uint64_t)status.st_size;
    source->cache = malloc(CACHE);
    return source->cache != NULL;
}

void source_close(Source *source) {
    free(source->cache);
    source->cache = NULL;
}

/* A scratch may be read at the second try. */
static ssize_t read_patiently(int fd, uint8_t *data, size_t size, uint64_t at) {
    for (int attempt = 0; attempt < 4; ++attempt) {
        ssize_t count = pread(fd, data, size, (off_t)at);
        if (count >= 0) return count;
        if (errno != EINTR && errno != EIO) return -1;
        if (attempt) usleep(200000);
    }
    return -1;
}

bool source_read(Source *source, uint64_t at, void *data, size_t size) {
    uint8_t *out = data;
    while (size) {
        if (source->cache_size && at >= source->cache_at && at < source->cache_at + (uint64_t)source->cache_size) {
            size_t skip = (size_t)(at - source->cache_at), count = (size_t)source->cache_size - skip;
            if (count > size) count = size;
            memcpy(out, source->cache + skip, count);
            out += count;
            at += count;
            size -= count;
            continue;
        }
        if (source->size && at >= source->size) return false;
        uint64_t begin = at / SECTOR * SECTOR;
        source->cache_size = 0;
        ssize_t count = read_patiently(source->fd, source->cache, CACHE, begin);
        /* One bad sector must not take a whole megabyte with it. */
        if (count < 0) count = read_patiently(source->fd, source->cache, SECTOR, begin);
        if (count <= 0 || begin + (uint64_t)count <= at) {
            if (count < 0) source->failed = true;
            return false;
        }
        source->cache_at = begin;
        source->cache_size = (int)count;
    }
    return true;
}

bool source_locked(const Source *source) {
    if (!source->drive) return false;
    dvd_struct question = {.type = DVD_STRUCT_COPYRIGHT};
    return ioctl(source->fd, DVD_READ_STRUCT, &question) == 0 && question.copyright.cpst != 0;
}
