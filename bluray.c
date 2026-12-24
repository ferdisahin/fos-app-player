/* Blu-ray, with libbluray and libudfread. */
#include "backend.h"
#include <libbluray/bluray.h>
#include <libbluray/log_control.h>
#include <libbluray/meta_data.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define UNIT 6144 /* 32 packets, which libbluray reads at once. */

typedef struct {
    Reader reader;
    BLURAY *disc;
    BLURAY_TITLE_INFO *title;
    int item;
    uint8_t data[UNIT];
    int size, used;
} BlurayReader;

static int read_blocks(void *context, void *data, int block, int count) {
    Source *source = context;
    if (source_read(source, (uint64_t)block * SECTOR, data, (size_t)count * SECTOR)) return count;
    /* The last blocks may be asked for one after the other. */
    int done = 0;
    while (done < count && source_read(source, (uint64_t)(block + done) * SECTOR, (uint8_t *)data + done * SECTOR, SECTOR)) ++done;
    return done;
}

static BLURAY *bluray_disc(Source *source) {
    if (!getenv("FOS_TEST_VERBOSE")) bd_set_debug_mask(0);
    BLURAY *disc = bd_init();
    if (disc && bd_open_stream(disc, source, read_blocks)) return disc;
    if (disc) bd_close(disc);
    return NULL;
}

static void track_add(Title *title, const BLURAY_STREAM_INFO *stream, enum AVMediaType type) {
    static const struct { int kind; enum AVCodecID codec; } codecs[] = {
        {0x01, AV_CODEC_ID_MPEG1VIDEO}, {0x02, AV_CODEC_ID_MPEG2VIDEO}, {0x1b, AV_CODEC_ID_H264}, {0xea, AV_CODEC_ID_VC1}, {0x24, AV_CODEC_ID_HEVC},
        {0x03, AV_CODEC_ID_MP2}, {0x04, AV_CODEC_ID_MP2}, {0x80, AV_CODEC_ID_PCM_BLURAY}, {0x81, AV_CODEC_ID_AC3}, {0x82, AV_CODEC_ID_DTS},
        {0x83, AV_CODEC_ID_TRUEHD}, {0x84, AV_CODEC_ID_EAC3}, {0x85, AV_CODEC_ID_DTS}, {0x86, AV_CODEC_ID_DTS}, {0x90, AV_CODEC_ID_HDMV_PGS_SUBTITLE},
    };
    static const int sizes[][2] = {{0, 0}, {720, 480}, {720, 576}, {720, 480}, {1920, 1080}, {1280, 720}, {1920, 1080}, {720, 576}, {3840, 2160}};
    Track track = {.type = type, .id = stream->pid, .bits = 24};
    for (size_t i = 0; i < sizeof(codecs) / sizeof(codecs[0]); ++i) if (codecs[i].kind == stream->coding_type) track.codec = codecs[i].codec;
    if (track.codec == AV_CODEC_ID_NONE || title->track_count == TRACK_LIMIT || stream->subpath_id != 0xff) return; /* 0xff is the main file. */
    if (type == AVMEDIA_TYPE_AUDIO) {
        track.channels = stream->format == BLURAY_AUDIO_FORMAT_MONO ? 1 : stream->format == BLURAY_AUDIO_FORMAT_STEREO ? 2 : 6;
        track.rate = stream->rate == BLURAY_AUDIO_RATE_96 || stream->rate == BLURAY_AUDIO_RATE_96_COMBO ? 96000 :
                     stream->rate == BLURAY_AUDIO_RATE_192 || stream->rate == BLURAY_AUDIO_RATE_192_COMBO ? 192000 : 48000;
    } else if (type == AVMEDIA_TYPE_VIDEO && stream->format < sizeof(sizes) / sizeof(sizes[0])) {
        track.width = sizes[stream->format][0];
        track.height = sizes[stream->format][1];
    }
    if (type != AVMEDIA_TYPE_VIDEO && stream->lang[0] >= 'a' && stream->lang[0] <= 'z') memcpy(track.language, stream->lang, 3);
    title->tracks[title->track_count++] = track;
}

static bool bluray_probe(Source *source, Disc *disc) {
    BLURAY *bluray = bluray_disc(source);
    if (!bluray) return false;
    const BLURAY_DISC_INFO *info = bd_get_disc_info(bluray);
    if (!info || !info->bluray_detected) {
        bd_close(bluray);
        return false;
    }
    disc->kind = KIND_BLURAY;
    if (info->bdplus_detected) strcpy(disc->protection, "bdplus");
    if (info->aacs_detected) strcpy(disc->protection, "aacs");
    const META_DL *meta = bd_get_meta(bluray);
    if (meta && meta->di_name && meta->di_name[0]) snprintf(disc->label, sizeof(disc->label), "%s", meta->di_name);
    else if (info->udf_volume_id && info->udf_volume_id[0]) snprintf(disc->label, sizeof(disc->label), "%s", info->udf_volume_id);
    uint32_t count = bd_get_titles(bluray, TITLES_RELEVANT, 0);
    for (uint32_t i = 0; i < count && disc->title_count < TITLE_LIMIT; ++i) {
        BLURAY_TITLE_INFO *from = bd_get_title_info(bluray, i, 0);
        if (!from) continue;
        Title *title = &disc->titles[disc->title_count];
        memset(title, 0, sizeof(*title));
        title->number = (int)from->playlist;
        title->duration = (int64_t)from->duration;
        for (uint32_t c = 0; c < from->clip_count; ++c) title->bytes += (uint64_t)from->clips[c].pkt_count * 188;
        for (uint32_t c = 0; c < from->chapter_count && c < CHAPTER_LIMIT; ++c) title->chapters[title->chapter_count++] = (int64_t)from->chapters[c].start;
        if (from->clip_count) {
            const BLURAY_CLIP_INFO *clip = &from->clips[0];
            for (int s = 0; s < clip->video_stream_count; ++s) track_add(title, &clip->video_streams[s], AVMEDIA_TYPE_VIDEO);
            for (int s = 0; s < clip->audio_stream_count; ++s) track_add(title, &clip->audio_streams[s], AVMEDIA_TYPE_AUDIO);
            for (int s = 0; s < clip->pg_stream_count; ++s) track_add(title, &clip->pg_streams[s], AVMEDIA_TYPE_SUBTITLE);
            title->same = strtoull(clip->clip_id, NULL, 10) + 1;
            ++disc->title_count;
        }
        bd_free_title_info(from);
    }
    bd_close(bluray);
    return true;
}

static int bluray_read(Reader *reader, uint8_t *data, int size) {
    BlurayReader *bluray = (BlurayReader *)reader;
    while (bluray->used == bluray->size) {
        BD_EVENT event;
        int count = bd_read(bluray->disc, bluray->data, UNIT);
        if (count < 0) reader->state = READ_DAMAGED;
        if (count <= 0) return 0;
        while (bd_get_event(bluray->disc, &event)) {
            if (event.event == BD_EVENT_PLAYITEM && event.param < bluray->title->clip_count) bluray->item = (int)event.param;
            if (event.event == BD_EVENT_ENCRYPTED) reader->state = READ_PROTECTED;
            if (event.event == BD_EVENT_READ_ERROR) reader->state = READ_DAMAGED;
        }
        if (reader->state != READ_FINE) return 0;
        /* A unit that is not made of packets is encrypted. */
        for (int at = 4; at < count; at += 192)
            if (bluray->data[at] != 0x47) {
                reader->state = READ_PROTECTED;
                return 0;
            }
        if (bluray->data[0] & 0xc0) {
            reader->state = READ_PROTECTED;
            return 0;
        }
        const BLURAY_CLIP_INFO *clip = &bluray->title->clips[bluray->item];
        int64_t offset = (int64_t)clip->start_time - (int64_t)clip->in_time;
        if ((!reader->mark_count || reader->marks[reader->mark_count - 1].offset != offset || reader->marks[reader->mark_count - 1].to != (int64_t)clip->out_time) &&
            !reader_mark(reader, offset, (int64_t)clip->in_time, (int64_t)clip->out_time)) return 0;
        bluray->size = count;
        bluray->used = 0;
    }
    if (size > bluray->size - bluray->used) size = bluray->size - bluray->used;
    memcpy(data, bluray->data + bluray->used, (size_t)size);
    bluray->used += size;
    return size;
}

static void bluray_close(Reader *reader) {
    BlurayReader *bluray = (BlurayReader *)reader;
    if (bluray->title) bd_free_title_info(bluray->title);
    if (bluray->disc) bd_close(bluray->disc);
    free(reader->marks);
    free(bluray);
}

static Reader *bluray_start(Source *source, const Title *title, int64_t from) {
    BlurayReader *bluray = calloc(1, sizeof(*bluray));
    BD_EVENT event;
    if (!bluray) return NULL;
    bluray->reader = (Reader){.format = "mpegts", .read = bluray_read, .close = bluray_close};
    bluray->disc = bluray_disc(source);
    if (bluray->disc) bluray->title = bd_get_playlist_info(bluray->disc, (uint32_t)title->number, 0);
    if (bluray->disc) bd_get_event(bluray->disc, &event); /* Events are only kept from the first question on. */
    if (!bluray->title || !bluray->title->clip_count || !bd_select_playlist(bluray->disc, (uint32_t)title->number)) {
        bluray_close(&bluray->reader);
        return NULL;
    }
    if (from > 0) bd_seek_time(bluray->disc, (uint64_t)from);
    return &bluray->reader;
}

const Backend bluray_backend = {"bluray", bluray_probe, bluray_start};
