/*
 * The engine of Player. FOS TV starts it without rights, with the disc or the image as descriptor 3:
 *
 *     app probe PATH              what is on the disc, as JSON
 *     app play NUMBER MS PATH     a title from a moment on, as Matroska on the standard output. "start SECONDS" on 4
 *     app copy NUMBER NAME PATH   a title into the file with descriptor 4
 *     app image PATH              the whole disc into the file with descriptor 4
 *
 * PATH is only opened for audio CDs. While it copies it prints "P 0.1234" lines, and at the end "OK" or
 * "E damaged", "E protected", "E full" or "E failed".
 */
#define _GNU_SOURCE
#include "backend.h"
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define DISC_FD 3
#define OUT_FD 4
#define TITLE_LEAST ((int64_t)(getenv("FOS_TEST_SHORT") ? 1 : 20) * TICKS)
#define EPISODE_LEAST ((int64_t)(getenv("FOS_TEST_SHORT") ? 1 : 480) * TICKS)
#define EPISODE_MOST ((int64_t)75 * 60 * TICKS)
#define KEPT "disc" /* What the last disc has, so that a jump does not have to look again. */

static const Backend *const backends[] = {&audio_backend, &dvd_backend, &bluray_backend};
static const char *const kinds[] = {"none", "dvd", "bluray", "audio", "data"};
#define BACKENDS (sizeof(backends) / sizeof(backends[0]))

void language_long(const char *two, char out[4]) {
    static const char list[] =
        "afaframamhararaazazebebelbgbulbnbenbotibbsboscacatcsczecyweldadandegerelgreenengeoepoesspaetesteubaqfaperfifinfofaofrfregaglegdglaglglgheheb"
        "hihinhrhrvhuhunhyarmidindinindisiceititaiwhebjajpnkageokkkazkmkhmkokorkukurlalatlolaoltlitlvlavmkmacmnmonmrmarmsmaymtmltmyburnenepnldutnonor"
        "plpolpspusptporrorumrurussksloslslvsqalbsrsrpsvsweswswatatamtetelththatktuktrturukukrururduzuzbviviexhxhozhchizuzul";
    /* The table is groups of five letters: two, then three. */
    out[0] = '\0';
    for (const char *at = list; strlen(at) >= 5; at += 5)
        if (at[0] == two[0] && at[1] == two[1]) {
            memcpy(out, at + 2, 3);
            out[3] = '\0';
            return;
        }
}

static void put(const char *text) {
    putchar('"');
    for (; *text; ++text) {
        unsigned char c = (unsigned char)*text;
        if (c < 32 || c == '"' || c == '\\') printf("\\u%04x", c);
        else putchar(c);
    }
    putchar('"');
}

/* The name in the first volume descriptor. */
static void label_read(Source *source, Disc *disc) {
    char data[96];
    if (disc->label[0] || !source_read(source, 16 * SECTOR, data, sizeof(data)) || memcmp(data + 1, "CD001", 5) != 0) return;
    int length = 32;
    while (length && (data[39 + length] == ' ' || !data[39 + length])) --length;
    snprintf(disc->label, sizeof(disc->label), "%.*s", length, data + 40);
}

static bool volume_known(Source *source) {
    char data[8];
    for (int i = 16; i < 24; ++i)
        if (source_read(source, (uint64_t)i * SECTOR, data, sizeof(data)) && (memcmp(data + 1, "CD001", 5) == 0 || memcmp(data + 1, "BEA01", 5) == 0 || memcmp(data + 1, "NSR0", 4) == 0)) return true;
    return false;
}

static bool twin(const Title *a, const Title *b) {
    return a->same && a->same == b->same && llabs(a->duration - b->duration) < TICKS;
}

static int by_length(const void *left, const void *right) {
    int64_t a = *(const int64_t *)left, b = *(const int64_t *)right;
    return a < b ? -1 : a > b;
}

/* Leave out doubles and what is too short, and find the film or the episodes. */
static void choose(Disc *disc) {
    int count = 0;
    if (disc->kind == KIND_AUDIO || !disc->title_count) return;
    int64_t longest = 0;
    for (int i = 0; i < disc->title_count; ++i) if (disc->titles[i].duration > longest) longest = disc->titles[i].duration;
    for (int i = 0; i < disc->title_count; ++i) {
        bool keep = disc->titles[i].duration >= TITLE_LEAST || disc->titles[i].duration == longest;
        for (int j = 0; j < count && keep; ++j) keep = !twin(&disc->titles[i], &disc->titles[j]);
        if (keep) disc->titles[count++] = disc->titles[i];
    }
    disc->title_count = count;
    for (int i = 0; i < count; ++i) if (disc->titles[i].duration > disc->titles[disc->main].duration) disc->main = i;
    /* Episodes: at least two titles of about the same length, between 8 and 75 minutes. */
    int64_t lengths[TITLE_LIMIT], sum = 0;
    int fitting = 0, chosen = 0;
    for (int i = 0; i < count; ++i) if (disc->titles[i].duration >= EPISODE_LEAST && disc->titles[i].duration <= EPISODE_MOST) lengths[fitting++] = disc->titles[i].duration;
    if (fitting >= 2) {
        qsort(lengths, (size_t)fitting, sizeof(lengths[0]), by_length);
        int64_t middle = lengths[fitting / 2];
        for (int i = 0; i < count; ++i) {
            Title *title = &disc->titles[i];
            title->chosen = title->duration >= EPISODE_LEAST && llabs(title->duration - middle) * 4 <= middle;
            if (title->chosen) ++chosen, sum += title->duration;
        }
        /* A longer title is a film with extras, unless it is all episodes in one. */
        int64_t most = disc->titles[disc->main].duration;
        disc->series = chosen >= 2 && (disc->titles[disc->main].chosen || (chosen >= 3 && most <= sum * 11 / 10 && most >= sum * 9 / 10) || (chosen == 2 && llabs(most - sum) < 60 * TICKS));
    }
    if (!disc->series) for (int i = 0; i < count; ++i) disc->titles[i].chosen = i == disc->main;
}

static bool probe(Source *source, Disc *disc) {
    memset(disc, 0, sizeof(*disc));
    for (size_t i = 0; i < BACKENDS && disc->kind == KIND_NONE; ++i) if (!backends[i]->probe(source, disc)) memset(disc, 0, sizeof(*disc));
    if (disc->kind == KIND_NONE && volume_known(source)) disc->kind = KIND_DATA;
    if (disc->kind != KIND_AUDIO && disc->kind != KIND_NONE) label_read(source, disc);
    choose(disc);
    return disc->kind != KIND_NONE;
}

/* Tells this disc from the one before it. */
static uint64_t disc_mark(Source *source) {
    uint8_t data[SECTOR];
    uint64_t hash = 14695981039346656037u ^ source->size ^ sizeof(Disc);
    static const int places[] = {16, 32, 256, 257, 260, 288};
    for (size_t i = 0; i < sizeof(places) / sizeof(places[0]); ++i) {
        if (!source_read(source, (uint64_t)places[i] * SECTOR, data, sizeof(data))) continue;
        for (size_t b = 0; b < sizeof(data); ++b) hash = (hash ^ data[b]) * 1099511628211u;
    }
    source->failed = false;
    return hash;
}

/* Only a jump while playing trusts what was kept: an open copy of a locked disc has the same mark. */
static bool disc_known(Source *source, Disc *disc, bool trust) {
    uint64_t mark = source->size ? disc_mark(source) : 0, kept = 0;
    FILE *file = mark && trust ? fopen(KEPT, "rb") : NULL;
    bool ok = file && fread(&kept, sizeof(kept), 1, file) == 1 && kept == mark && fread(disc, sizeof(*disc), 1, file) == 1;
    if (file) fclose(file);
    if (ok) return true;
    if (!probe(source, disc)) return false;
    file = mark ? fopen(KEPT ".new", "wb") : NULL;
    if (!file) return true;
    ok = fwrite(&mark, sizeof(mark), 1, file) == 1 && fwrite(disc, sizeof(*disc), 1, file) == 1;
    if (fclose(file) != 0 || !ok || rename(KEPT ".new", KEPT) != 0) unlink(KEPT ".new");
    return true;
}

static void languages(const Title *title, enum AVMediaType type, const char *name) {
    bool first = true;
    printf(",\"%s\":[", name);
    for (int i = 0; i < title->track_count; ++i) {
        if (title->tracks[i].type != type) continue;
        if (!first) putchar(',');
        put(title->tracks[i].language);
        first = false;
    }
    putchar(']');
}

static int probe_print(Source *source) {
    static Disc disc;
    if (!disc_known(source, &disc, false)) {
        printf("{\"kind\":\"none\",\"damaged\":%s}\n", source->failed ? "true" : "false");
        return 0;
    }
    printf("{\"kind\":\"%s\",\"label\":", kinds[disc.kind]);
    put(disc.label);
    printf(",\"protected\":\"%s\",\"megabytes\":%llu,\"mark\":\"%016llx\",\"series\":%s,\"main\":%d,\"titles\":[", disc.protection, (unsigned long long)(source->size >> 20),
           (unsigned long long)(source->size ? disc_mark(source) : (uint64_t)disc.titles[0].duration * 31 + (uint64_t)disc.title_count), disc.series ? "true" : "false", disc.main);
    for (int i = 0; i < disc.title_count; ++i) {
        const Title *title = &disc.titles[i];
        printf("%s{\"number\":%d,\"name\":", i ? "," : "", title->number);
        put(title->name);
        printf(",\"seconds\":%lld,\"megabytes\":%llu,\"chapters\":%d,\"chosen\":%s", (long long)(title->duration / TICKS), (unsigned long long)(title->bytes >> 20) + 1, title->chapter_count, title->chosen ? "true" : "false");
        if (title->track_count && title->tracks[0].type == AVMEDIA_TYPE_VIDEO) printf(",\"width\":%d,\"height\":%d", title->tracks[0].width, title->tracks[0].height);
        languages(title, AVMEDIA_TYPE_AUDIO, "sounds");
        languages(title, AVMEDIA_TYPE_SUBTITLE, "subtitles");
        putchar('}');
    }
    printf("]}\n");
    return 0;
}

static void progress(double part) {
    if (getenv("FOS_TEST_SLOW")) usleep((useconds_t)atoi(getenv("FOS_TEST_SLOW"))); /* As from a slow drive. */
    static struct timespec last;
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    if (now.tv_sec - last.tv_sec + (now.tv_nsec - last.tv_nsec) / 1e9 < 0.5) return;
    last = now;
    printf("P %.4f\n", part < 0 ? 0 : part > 1 ? 1 : part);
    fflush(stdout);
}

static int finish(CopyResult result) {
    static const char *const words[] = {"OK", "E damaged", "E protected", "E full", "E failed"};
    printf("%s\n", words[result]);
    fflush(stdout);
    return result == COPY_DONE ? 0 : 1;
}

static CopyResult image_copy(Source *source, int output) {
    static uint8_t data[1 << 20];
    for (uint64_t at = 0; at < source->size;) {
        size_t size = source->size - at < sizeof(data) ? (size_t)(source->size - at) : sizeof(data);
        if (!source_read(source, at, data, size)) return COPY_DAMAGED;
        for (size_t done = 0; done < size;) {
            ssize_t count = write(output, data + done, size - done);
            if (count < 0 && errno == EINTR) continue;
            if (count <= 0) return errno == ENOSPC || errno == EFBIG || errno == EDQUOT ? COPY_FULL : COPY_FAILED;
            done += (size_t)count;
        }
        at += size;
        progress((double)at / (double)source->size);
    }
    return source->size ? COPY_DONE : COPY_FAILED;
}

static CopyResult title_run(Source *source, int number, int64_t from, bool stream, const char *name) {
    static Disc disc;
    if (!disc_known(source, &disc, stream)) return COPY_DAMAGED;
    if (disc.protection[0]) return COPY_PROTECTED;
    const Title *title = NULL;
    for (int i = 0; i < disc.title_count; ++i) if (disc.titles[i].number == number) title = &disc.titles[i];
    const Backend *backend = disc.kind == KIND_DVD ? &dvd_backend : disc.kind == KIND_BLURAY ? &bluray_backend : disc.kind == KIND_AUDIO ? &audio_backend : NULL;
    if (!title || !backend) return COPY_FAILED;
    if (from >= title->duration) from = title->duration > TICKS ? title->duration - TICKS : 0;
    Reader *reader = backend->open(source, title, from);
    if (!reader) return COPY_DAMAGED;
    CopyResult result = remux(reader, title, stream ? STDOUT_FILENO : OUT_FD, stream, from, stream ? OUT_FD : -1, name, stream ? NULL : progress);
    reader->close(reader);
    return result;
}

#ifndef PLAYER_NO_MAIN
int main(int argc, char **argv) {
    static Source source;
    const char *order = argc > 1 ? argv[1] : "";
    bool play = strcmp(order, "play") == 0 && argc == 5, copy = strcmp(order, "copy") == 0 && argc == 5;
    if (!play && !copy && !((strcmp(order, "probe") == 0 || strcmp(order, "image") == 0) && argc == 3)) return 2;
    if (!source_open(&source, DISC_FD, argv[argc - 1])) return 3;
    int status;
    if (strcmp(order, "probe") == 0) status = probe_print(&source);
    else if (play) {
        CopyResult result = title_run(&source, atoi(argv[2]), atoll(argv[3]) * (TICKS / 1000), true, "");
        /* Nobody reads any longer when the viewer has stopped. */
        if (result == COPY_DAMAGED || result == COPY_PROTECTED) dprintf(OUT_FD, "%s\n", result == COPY_DAMAGED ? "damaged" : "protected");
        status = result == COPY_DONE ? 0 : 1;
    } else if (copy) status = finish(title_run(&source, atoi(argv[2]), 0, false, argv[3]));
    else {
        static Disc disc;
        bool known = disc_known(&source, &disc, false);
        status = finish(!known ? COPY_DAMAGED : disc.protection[0] ? COPY_PROTECTED : disc.kind == KIND_AUDIO ? COPY_FAILED : image_copy(&source, OUT_FD));
    }
    source_close(&source);
    return status;
}
#endif
