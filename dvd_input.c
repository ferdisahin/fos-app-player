/*
 * How libdvdread reads. Its own way takes streams only together with libdvdcss, which removes the protection of
 * DVDs. These functions take its place when the program is linked, so Player reads the bytes as they are on the disc
 * and never looks for such a library. The names and the meaning are those of dvd_input.h in libdvdread 6.1 and 7.0.
 */
#include <dvdread/dvd_reader.h>
#include <dvdread/version.h>
#include <stdlib.h>
#include "source.h"

typedef struct dvd_input_s {
    dvd_reader_stream_cb *calls;
    void *context;
    uint64_t block;
} *dvd_input_t;

static dvd_input_t input_open(void *context, dvd_logger_cb *log, const char *path, dvd_reader_stream_cb *calls) {
    (void)log;
    dvd_input_t input = !path && calls ? calloc(1, sizeof(*input)) : NULL;
    if (input) *input = (struct dvd_input_s){calls, context, 0};
    return input;
}

static int input_close(dvd_input_t input) {
    free(input);
    return 0;
}

static int input_seek(dvd_input_t input, int block) {
    input->block = (uint64_t)block;
    return block;
}

static int input_title(dvd_input_t input, int block) {
    (void)input; (void)block;
    return -1; /* There are no keys. */
}

static int input_read(dvd_input_t input, void *data, int blocks, int flags) {
    (void)flags;
    if (input->calls->pf_seek(input->context, input->block * SECTOR) != 0 || input->calls->pf_read(input->context, data, blocks * SECTOR) < 0) return -1;
    input->block += (uint64_t)blocks;
    return blocks;
}

dvd_input_t (*dvdinput_open)(void *, dvd_logger_cb *, const char *, dvd_reader_stream_cb *);
int (*dvdinput_close)(dvd_input_t);
int (*dvdinput_seek)(dvd_input_t, int);
int (*dvdinput_title)(dvd_input_t, int);
int (*dvdinput_read)(dvd_input_t, void *, int, int);
#if DVDREAD_VERSION >= DVDREAD_VERSION_CODE(7, 0, 0)
int (*dvdinput_init)(dvd_input_t, uint8_t *); /* For the keys of DVD-Audio, so it stays empty. It is only called when there is CSS support. */
#define MORE , int type /* An enum that the library keeps to itself. */
#define MORE_UNUSED (void)type;
#else
#define MORE
#define MORE_UNUSED
#endif
int dvdinput_setup(void *context, dvd_logger_cb *log MORE);

/* 0 means that there is no CSS support. */
int dvdinput_setup(void *context, dvd_logger_cb *log MORE) {
    (void)context; (void)log; MORE_UNUSED
    dvdinput_open = input_open;
    dvdinput_close = input_close;
    dvdinput_seek = input_seek;
    dvdinput_title = input_title;
    dvdinput_read = input_read;
    return 0;
}
