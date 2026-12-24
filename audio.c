/* Audio CDs, with libcdio. */
#include "backend.h"
#include <cdio/cdio.h>
#include <cdio/cdtext.h>
#include <cdio/audio.h>
#include <cdio/logging.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define FRAME CDIO_CD_FRAMESIZE_RAW /* 1/75 s */
#define FRAMES 16

typedef struct {
    Reader reader;
    CdIo_t *disc;
    lsn_t at, end;
    uint8_t data[FRAME * FRAMES];
    int size, used;
} AudioReader;

static void quiet(cdio_log_level_t level, const char *message) {
    if (getenv("FOS_TEST_VERBOSE")) fprintf(stderr, "cdio %d %s\n", (int)level, message);
}

static CdIo_t *audio_disc(const Source *source) {
    cdio_log_set_handler(quiet);
    return source->path[0] ? cdio_open(source->path, source->drive ? DRIVER_DEVICE : DRIVER_BINCUE) : NULL;
}

static const char *word(const cdtext_t *text, cdtext_field_t field, track_t track) {
    const char *value = text ? cdtext_get_const(text, field, track) : NULL;
    return value ? value : "";
}

static bool audio_probe(Source *source, Disc *disc) {
    CdIo_t *cd = audio_disc(source);
    if (!cd) return false;
    track_t first = cdio_get_first_track_num(cd), count = cdio_get_num_tracks(cd);
    const cdtext_t *text = first != CDIO_INVALID_TRACK ? cdio_get_cdtext(cd) : NULL;
    for (int i = 0; first != CDIO_INVALID_TRACK && count != CDIO_INVALID_TRACK && i < count && disc->title_count < TITLE_LIMIT; ++i) {
        track_t track = (track_t)(first + i);
        if (cdio_get_track_format(cd, track) != TRACK_FORMAT_AUDIO) continue;
        lsn_t begin = cdio_get_track_lsn(cd, track), end = cdio_get_track_last_lsn(cd, track);
        if (begin == CDIO_INVALID_LSN || end == CDIO_INVALID_LSN || end < begin) continue;
        Title *title = &disc->titles[disc->title_count++];
        memset(title, 0, sizeof(*title));
        title->number = track;
        title->duration = (int64_t)(end - begin + 1) * TICKS / 75;
        title->bytes = (uint64_t)(end - begin + 1) * FRAME;
        title->chosen = true;
        title->tracks[title->track_count++] = (Track){.type = AVMEDIA_TYPE_AUDIO, .codec = AV_CODEC_ID_PCM_S16LE, .channels = 2, .rate = 44100, .bits = 16};
        snprintf(title->name, sizeof(title->name), "%s", word(text, CDTEXT_FIELD_TITLE, track));
    }
    if (disc->title_count) {
        const char *artist = word(text, CDTEXT_FIELD_PERFORMER, 0), *album = word(text, CDTEXT_FIELD_TITLE, 0);
        disc->kind = KIND_AUDIO;
        snprintf(disc->label, sizeof(disc->label), "%s%s%s", artist, *artist && *album ? " - " : "", album);
    }
    cdio_destroy(cd);
    return disc->title_count > 0;
}

static int audio_read(Reader *reader, uint8_t *data, int size) {
    AudioReader *audio = (AudioReader *)reader;
    if (audio->used == audio->size) {
        int count = audio->end - audio->at + 1 < FRAMES ? audio->end - audio->at + 1 : FRAMES;
        if (count <= 0) return 0;
        int attempt = 0;
        while (cdio_read_audio_sectors(audio->disc, audio->data, audio->at, (uint32_t)count) != DRIVER_OP_SUCCESS)
            if (++attempt == 4) {
                reader->state = READ_DAMAGED;
                return 0;
            }
        audio->at += count;
        audio->size = count * FRAME;
        audio->used = 0;
    }
    if (size > audio->size - audio->used) size = audio->size - audio->used;
    memcpy(data, audio->data + audio->used, (size_t)size);
    audio->used += size;
    return size;
}

static void audio_close(Reader *reader) {
    AudioReader *audio = (AudioReader *)reader;
    if (audio->disc) cdio_destroy(audio->disc);
    free(reader->marks);
    free(audio);
}

static Reader *audio_start(Source *source, const Title *title, int64_t from) {
    AudioReader *audio = calloc(1, sizeof(*audio));
    if (!audio) return NULL;
    audio->reader = (Reader){.format = "s16le", .read = audio_read, .close = audio_close};
    audio->disc = audio_disc(source);
    if (audio->disc) {
        lsn_t begin = cdio_get_track_lsn(audio->disc, (track_t)title->number);
        audio->end = cdio_get_track_last_lsn(audio->disc, (track_t)title->number);
        audio->at = begin + (lsn_t)(from * 75 / TICKS);
        if (begin != CDIO_INVALID_LSN && audio->end != CDIO_INVALID_LSN && reader_mark(&audio->reader, from * 75 / TICKS * TICKS / 75, INT64_MIN, INT64_MAX)) return &audio->reader;
    }
    audio_close(&audio->reader);
    return NULL;
}

const Backend audio_backend = {"audio", audio_probe, audio_start};
