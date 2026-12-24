#ifndef PLAYER_BACKEND_H
#define PLAYER_BACKEND_H

/*
 * A backend knows one kind of medium. It finds the titles and hands over the bytes of one of them, in a container that
 * FFmpeg reads, together with where these bytes belong on the timeline. Everything else (choosing streams, writing
 * Matroska, seeking, progress) is the same for all of them and is in remux.c.
 *
 * To support another medium, write a Backend and add it to the list in main.c. No backend removes a protection:
 * what is encrypted is reported in `Disc.protection`, and `open` is never called for it.
 */

#include <libavcodec/avcodec.h>
#include <stdbool.h>
#include <stdint.h>
#include "source.h"

#define TITLE_LIMIT 99
#define TRACK_LIMIT 48
#define CHAPTER_LIMIT 200
#define TICKS 90000 /* All times are in ticks of 1/90000 s. */

typedef struct {
    enum AVMediaType type;
    enum AVCodecID codec;
    int id;          /* As AVStream.id has it. */
    char language[4]; /* ISO 639-2, or empty. */
    int channels, rate, bits;
    int width, height; /* Video, and the canvas of subtitles. */
    uint32_t palette[16]; /* RGB, for the subtitles of DVDs. */
} Track;

typedef struct {
    int number; /* The name of the title for `open`. */
    char name[160];
    int64_t duration;
    uint64_t bytes; /* About what a copy needs. */
    Track tracks[TRACK_LIMIT];
    int track_count;
    int64_t chapters[CHAPTER_LIMIT];
    int chapter_count;
    uint64_t same; /* Titles with the same number here have the same content. 0 when unknown. */
    bool chosen;   /* Part of what most viewers want from this disc. */
} Title;

typedef enum { KIND_NONE, KIND_DVD, KIND_BLURAY, KIND_AUDIO, KIND_DATA } DiscKind;

typedef struct {
    DiscKind kind;
    char label[160];
    char protection[16]; /* css, aacs, bdplus or empty. */
    Title titles[TITLE_LIMIT];
    int title_count;
    int main; /* Index of the longest or main title. */
    bool series;
} Disc;

/* From the byte `at` of the stream on, `offset` has to be added to the times. Packets outside of from-to are left out. */
typedef struct {
    int64_t at, offset, from, to;
} Mark;

typedef enum { READ_FINE, READ_DAMAGED, READ_PROTECTED } ReadState;

typedef struct Reader Reader;
struct Reader {
    const char *format; /* Of FFmpeg: mpeg, mpegts or s16le. */
    /* Bytes read, or 0 at the end and after a fault, which `state` tells. */
    int (*read)(Reader *reader, uint8_t *data, int size);
    void (*close)(Reader *reader);
    ReadState state;
    int64_t sent;
    Mark *marks;
    int mark_count, mark_room;
};

typedef struct {
    const char *name;
    /* False when this is not a medium for this backend. */
    bool (*probe)(Source *source, Disc *disc);
    /* Begin at about `from` ticks, at a place where pictures can be decoded. */
    Reader *(*open)(Source *source, const Title *title, int64_t from);
} Backend;

extern const Backend dvd_backend, bluray_backend, audio_backend;

/* The bytes that come next belong here. */
bool reader_mark(Reader *reader, int64_t offset, int64_t from, int64_t to);
const Mark *reader_place(const Reader *reader, int64_t at);

/* Two letters of a DVD to the three of Matroska. */
void language_long(const char *two, char out[4]);

/* remux.c */
typedef enum { COPY_DONE, COPY_DAMAGED, COPY_PROTECTED, COPY_FULL, COPY_FAILED } CopyResult;
typedef void (*Progress)(double part);
CopyResult remux(Reader *reader, const Title *title, int output, bool stream, int64_t from, int notes, const char *name, Progress progress);

#endif
