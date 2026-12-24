#ifndef PLAYER_SOURCE_H
#define PLAYER_SOURCE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define SECTOR 2048

/* The disc in a drive, or an image of one. */
typedef struct {
    int fd;
    char path[256]; /* The drive, or a cue sheet. Only for audio CDs. */
    bool drive;
    uint64_t size;
    bool failed; /* Something could not be read. */
    uint8_t *cache;
    uint64_t cache_at;
    int cache_size;
} Source;

bool source_open(Source *source, int fd, const char *path);
/* All of it, or false. */
bool source_read(Source *source, uint64_t at, void *data, size_t size);
void source_close(Source *source);
/* The drive says that the disc uses CSS or CPRM. */
bool source_locked(const Source *source);

#endif
