/* Copy the streams of a title into Matroska as they are. Only PCM is put into another order of bytes, and that of audio CDs into FLAC. */
#include "backend.h"
#include <errno.h>
#include <libavcodec/bsf.h>
#include <libavformat/avformat.h>
#include <libavutil/audio_fifo.h>
#include <libavutil/channel_layout.h>
#include <libavutil/opt.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define BUFFER (128 << 10)

typedef struct {
    const Track *track;
    AVStream *in, *out;
    AVCodecContext *decoder, *encoder;
    AVAudioFifo *samples;
    AVFrame *frame;
    AVBSFContext *filter;
    int64_t last; /* The newest decoding time. */
    int64_t place; /* In the stream, of the newest packet that says so. */
    int64_t next; /* Of the encoder, in samples. */
} Out;

typedef struct {
    Reader *reader;
    int output;
    bool full;
    AVFormatContext *from, *to;
    Out outs[TRACK_LIMIT];
    int count;
} Remux;

bool reader_mark(Reader *reader, int64_t offset, int64_t from, int64_t to) {
    if (reader->mark_count == reader->mark_room) {
        int room = reader->mark_room * 2 + 16;
        Mark *grown = realloc(reader->marks, (size_t)room * sizeof(Mark));
        if (!grown) return false;
        reader->marks = grown;
        reader->mark_room = room;
    }
    reader->marks[reader->mark_count++] = (Mark){reader->sent, offset, from, to};
    return true;
}

const Mark *reader_place(const Reader *reader, int64_t at) {
    int low = 0, high = reader->mark_count - 1;
    if (high < 0) return NULL;
    while (low < high) {
        int middle = (low + high + 1) / 2;
        if (reader->marks[middle].at <= at) low = middle;
        else high = middle - 1;
    }
    return &reader->marks[low];
}

static int take(void *context, uint8_t *data, int size) {
    Reader *reader = ((Remux *)context)->reader;
    int count = reader->read(reader, data, size);
    if (count <= 0) return AVERROR_EOF;
    reader->sent += count;
    return count;
}

/* FFmpeg 7 promises not to change the data. */
#if LIBAVFORMAT_VERSION_MAJOR >= 61
#define WRITTEN const
#else
#define WRITTEN
#endif
static int give(void *context, WRITTEN uint8_t *data, int size) {
    Remux *remux = context;
    for (int done = 0; done < size;) {
        ssize_t count = write(remux->output, data + done, (size_t)(size - done));
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) {
            remux->full = errno == ENOSPC || errno == EFBIG || errno == EDQUOT;
            return AVERROR(EIO);
        }
        done += (int)count;
    }
    return size;
}

static int64_t go(void *context, int64_t place, int from) {
    return from == AVSEEK_SIZE ? AVERROR(ENOSYS) : lseek(((Remux *)context)->output, place, from & ~AVSEEK_FORCE);
}

static AVStream *stream_find(const AVFormatContext *from, const Track *track) {
    if (from->nb_streams == 1 && !track->id) return from->streams[0];
    for (unsigned i = 0; i < from->nb_streams; ++i) {
        AVStream *stream = from->streams[i];
        /* Dolby TrueHD brings another sound with the same number. */
        if (stream->id == track->id && stream->codecpar->codec_type == track->type &&
            (track->codec != AV_CODEC_ID_TRUEHD || stream->codecpar->codec_id == track->codec)) return stream;
    }
    return NULL;
}

static bool palette_write(AVCodecParameters *facts, const Track *track) {
    char text[256];
    int used = snprintf(text, sizeof(text), "size: %dx%d\npalette: ", track->width, track->height);
    for (int i = 0; i < 16; ++i) used += snprintf(text + used, sizeof(text) - (size_t)used, "%s%06x", i ? ", " : "", track->palette[i]);
    used += snprintf(text + used, sizeof(text) - (size_t)used, "\n");
    av_freep(&facts->extradata);
    facts->extradata = av_mallocz((size_t)used + AV_INPUT_BUFFER_PADDING_SIZE);
    if (!facts->extradata) return false;
    memcpy(facts->extradata, text, (size_t)used);
    facts->extradata_size = used;
    return true;
}

static bool pcm(enum AVCodecID codec) {
    return codec == AV_CODEC_ID_PCM_DVD || codec == AV_CODEC_ID_PCM_BLURAY || codec == AV_CODEC_ID_PCM_S16LE;
}

static bool pcm_open(Out *out, enum AVCodecID kind) {
    const Track *track = out->track;
    const AVCodec *decoder = avcodec_find_decoder(track->codec), *encoder = avcodec_find_encoder(kind);
    out->decoder = decoder ? avcodec_alloc_context3(decoder) : NULL;
    out->encoder = encoder ? avcodec_alloc_context3(encoder) : NULL;
    out->frame = av_frame_alloc();
    if (!out->decoder || !out->encoder || !out->frame) return false;
    if (out->in && avcodec_parameters_to_context(out->decoder, out->in->codecpar) < 0) return false;
    if (!out->decoder->ch_layout.nb_channels) av_channel_layout_default(&out->decoder->ch_layout, track->channels);
    if (!out->decoder->sample_rate) out->decoder->sample_rate = track->rate;
    if (avcodec_open2(out->decoder, decoder, NULL) < 0) return false;
    out->encoder->sample_rate = out->decoder->sample_rate;
    out->encoder->sample_fmt = kind == AV_CODEC_ID_PCM_S24LE ? AV_SAMPLE_FMT_S32 : AV_SAMPLE_FMT_S16;
    out->encoder->time_base = (AVRational){1, out->encoder->sample_rate};
    if (av_channel_layout_copy(&out->encoder->ch_layout, &out->decoder->ch_layout) < 0 || avcodec_open2(out->encoder, encoder, NULL) < 0) return false;
    out->samples = av_audio_fifo_alloc(out->encoder->sample_fmt, out->encoder->ch_layout.nb_channels, 8192);
    out->next = AV_NOPTS_VALUE;
    return out->samples && avcodec_parameters_from_context(out->out->codecpar, out->encoder) >= 0;
}

static bool out_add(Remux *remux, const Track *track, bool stream) {
    Out *out = &remux->outs[remux->count];
    memset(out, 0, sizeof(*out));
    out->track = track;
    out->last = AV_NOPTS_VALUE;
    out->in = stream_find(remux->from, track);
    if (!out->in && track->type == AVMEDIA_TYPE_VIDEO) return false;
    out->out = avformat_new_stream(remux->to, NULL);
    if (!out->out) return false;
    AVCodecParameters *facts = out->out->codecpar;
    out->out->time_base = (AVRational){1, TICKS};
    if (pcm(track->codec)) {
        bool lossless = track->codec == AV_CODEC_ID_PCM_S16LE && !stream;
        /* The stream knows better than the lists of the disc. */
        bool wide = out->in && out->in->codecpar->format >= 0 ? out->in->codecpar->format == AV_SAMPLE_FMT_S32 : track->bits > 16;
        if (!pcm_open(out, lossless ? AV_CODEC_ID_FLAC : wide ? AV_CODEC_ID_PCM_S24LE : AV_CODEC_ID_PCM_S16LE)) return false;
    } else {
        if (out->in && avcodec_parameters_copy(facts, out->in->codecpar) < 0) return false;
        facts->codec_type = track->type;
        if (!out->in) facts->codec_id = track->codec;
        facts->codec_tag = 0;
        if (track->type == AVMEDIA_TYPE_AUDIO) {
            if (!facts->sample_rate) facts->sample_rate = track->rate;
            if (!facts->ch_layout.nb_channels) av_channel_layout_default(&facts->ch_layout, track->channels);
        } else if (!facts->width) {
            facts->width = track->width;
            facts->height = track->height;
        }
        if (track->codec == AV_CODEC_ID_DVD_SUBTITLE && !palette_write(facts, track)) return false;
    }
    if (track->codec == AV_CODEC_ID_HDMV_PGS_SUBTITLE) {
        /* The parts of one picture arrive one by one. */
        const AVBitStreamFilter *merge = av_bsf_get_by_name("pgs_frame_merge");
        if (merge) {
            if (av_bsf_alloc(merge, &out->filter) < 0 || avcodec_parameters_copy(out->filter->par_in, facts) < 0) return false;
            out->filter->time_base_in = out->out->time_base;
            if (av_bsf_init(out->filter) < 0) return false;
        }
    }
    if (out->in) {
        out->out->sample_aspect_ratio = out->in->sample_aspect_ratio;
        out->out->avg_frame_rate = out->in->avg_frame_rate;
    }
    if (track->language[0]) av_dict_set(&out->out->metadata, "language", track->language, 0);
    bool first = true;
    for (int i = 0; i < remux->count; ++i) if (remux->outs[i].track->type == track->type) first = false;
    if (first && track->type != AVMEDIA_TYPE_SUBTITLE) out->out->disposition = AV_DISPOSITION_DEFAULT;
    ++remux->count;
    return true;
}

static bool chapters_add(AVFormatContext *to, const Title *title) {
    if (title->chapter_count < 2) return true;
    to->chapters = av_calloc((size_t)title->chapter_count, sizeof(*to->chapters));
    if (!to->chapters) return false;
    for (int i = 0; i < title->chapter_count; ++i) {
        AVChapter *chapter = av_mallocz(sizeof(*chapter));
        char name[24];
        if (!chapter) return false;
        snprintf(name, sizeof(name), "%02d", i + 1);
        chapter->id = i + 1;
        chapter->time_base = (AVRational){1, TICKS};
        chapter->start = title->chapters[i];
        chapter->end = i + 1 < title->chapter_count ? title->chapters[i + 1] : title->duration;
        if (chapter->end < chapter->start) chapter->end = chapter->start;
        av_dict_set(&chapter->metadata, "title", name, 0);
        to->chapters[to->nb_chapters++] = chapter;
    }
    return true;
}

static int packet_write(Remux *remux, Out *out, AVPacket *packet, AVRational base) {
    av_packet_rescale_ts(packet, base, out->out->time_base);
    packet->stream_index = out->out->index;
    packet->pos = -1;
    return av_interleaved_write_frame(remux->to, packet);
}

static int pcm_encode(Remux *remux, Out *out, bool rest) {
    AVPacket *packet = av_packet_alloc();
    int size = out->encoder->frame_size, result = packet ? 0 : AVERROR(ENOMEM);
    while (result >= 0) {
        int ready = av_audio_fifo_size(out->samples), count = !size || (rest && ready < size) ? ready : size;
        if (!count || (ready < count)) break;
        AVFrame *frame = av_frame_alloc();
        if (!frame) result = AVERROR(ENOMEM);
        else {
            frame->nb_samples = count;
            frame->format = out->encoder->sample_fmt;
            frame->sample_rate = out->encoder->sample_rate;
            frame->pts = out->next;
            out->next += count;
            result = av_channel_layout_copy(&frame->ch_layout, &out->encoder->ch_layout);
            if (result >= 0) result = av_frame_get_buffer(frame, 0);
            if (result >= 0) result = av_audio_fifo_read(out->samples, (void **)frame->data, count);
            if (result >= 0) result = avcodec_send_frame(out->encoder, frame);
        }
        av_frame_free(&frame);
        while (result >= 0 && avcodec_receive_packet(out->encoder, packet) >= 0) result = packet_write(remux, out, packet, out->encoder->time_base);
    }
    if (rest && result >= 0) {
        avcodec_send_frame(out->encoder, NULL);
        while (result >= 0 && avcodec_receive_packet(out->encoder, packet) >= 0) result = packet_write(remux, out, packet, out->encoder->time_base);
    }
    av_packet_free(&packet);
    return result;
}

/* A stream that was found late may turn out to have shorter samples than expected. */
static int widen(AVFrame *frame) {
    AVFrame *wide = av_frame_alloc();
    if (!wide) return AVERROR(ENOMEM);
    wide->nb_samples = frame->nb_samples;
    wide->format = AV_SAMPLE_FMT_S32;
    wide->sample_rate = frame->sample_rate;
    int result = av_channel_layout_copy(&wide->ch_layout, &frame->ch_layout);
    if (result >= 0) result = av_frame_get_buffer(wide, 0);
    if (result >= 0) {
        const int16_t *from = (const int16_t *)frame->data[0];
        int32_t *to = (int32_t *)wide->data[0];
        for (int i = 0, count = frame->nb_samples * frame->ch_layout.nb_channels; i < count; ++i) to[i] = from[i] * 65536;
        av_frame_unref(frame);
        av_frame_move_ref(frame, wide);
    }
    av_frame_free(&wide);
    return result;
}

static int pcm_write(Remux *remux, Out *out, const AVPacket *packet) {
    /* A damaged packet is left out. */
    if (avcodec_send_packet(out->decoder, packet) < 0) return 0;
    while (avcodec_receive_frame(out->decoder, out->frame) >= 0) {
        AVFrame *frame = out->frame;
        if (frame->format == AV_SAMPLE_FMT_S16 && out->encoder->sample_fmt == AV_SAMPLE_FMT_S32) {
            int result = widen(frame);
            if (result < 0) return result;
        }
        if (frame->format != out->encoder->sample_fmt || frame->ch_layout.nb_channels != out->encoder->ch_layout.nb_channels) return AVERROR(EINVAL);
        int64_t begin = av_rescale(packet->pts, out->encoder->sample_rate, TICKS), due = out->next == AV_NOPTS_VALUE ? begin : out->next + av_audio_fifo_size(out->samples);
        /* Follow the clock of the disc only when they are far apart, so that rounding makes no gaps. */
        if (out->next == AV_NOPTS_VALUE) out->next = begin;
        else if (begin - due > out->encoder->sample_rate / 10) out->next += begin - due;
        if (av_audio_fifo_write(out->samples, (void **)frame->data, frame->nb_samples) < 0) return AVERROR(ENOMEM);
        int result = pcm_encode(remux, out, false);
        if (result < 0) return result;
    }
    return 0;
}

static int copy_write(Remux *remux, Out *out, AVPacket *packet) {
    if (!out->filter) return packet_write(remux, out, packet, (AVRational){1, TICKS});
    int result = av_bsf_send_packet(out->filter, packet);
    if (result < 0) return 0;
    while (av_bsf_receive_packet(out->filter, packet) >= 0)
        if ((result = packet_write(remux, out, packet, (AVRational){1, TICKS})) < 0) return result;
    return 0;
}

static bool begin(Remux *remux, const Title *title, bool stream, const char *name) {
    AVDictionary *options = NULL;
    const AVInputFormat *format = av_find_input_format(remux->reader->format);
    uint8_t *in = av_malloc(BUFFER), *out = av_malloc(BUFFER);
    bool audio = title->tracks[0].type == AVMEDIA_TYPE_AUDIO;
    remux->from = avformat_alloc_context();
    if (!format || !in || !out || !remux->from) return false;
    remux->from->pb = avio_alloc_context(in, BUFFER, 0, remux, take, NULL, NULL);
    if (!remux->from->pb) return false;
    remux->from->flags |= AVFMT_FLAG_GENPTS;
    remux->from->correct_ts_overflow = 0;
    remux->from->probesize = stream ? 12 << 20 : 60 << 20;
    remux->from->max_analyze_duration = (stream ? 2 : 10) * AV_TIME_BASE;
    if (audio) {
        av_dict_set_int(&options, "sample_rate", title->tracks[0].rate, 0);
        av_dict_set(&options, "ch_layout", "stereo", 0);
    }
    int result = avformat_open_input(&remux->from, NULL, format, &options);
    av_dict_free(&options);
    if (result < 0) return false;
    if (!audio && avformat_find_stream_info(remux->from, NULL) < 0) return false;
    if (avformat_alloc_output_context2(&remux->to, NULL, audio && !stream ? "flac" : "matroska", NULL) < 0) return false;
    remux->to->pb = avio_alloc_context(out, BUFFER, 1, remux, NULL, give, stream ? NULL : go);
    if (!remux->to->pb) return false;
    for (int i = 0; i < title->track_count; ++i) if (!out_add(remux, &title->tracks[i], stream)) return false;
    if (name[0]) av_dict_set(&remux->to->metadata, "title", name, 0);
    if (audio) av_dict_set_int(&remux->to->metadata, "track", title->number, 0);
    if (!stream && !chapters_add(remux->to, title)) return false;
    if (stream) {
        remux->to->flags |= AVFMT_FLAG_FLUSH_PACKETS;
        /* Do not wait long for subtitles, of which there may be none. */
        remux->to->max_interleave_delta = AV_TIME_BASE / 2;
        av_dict_set(&options, "live", "1", 0);
        av_dict_set(&options, "cluster_time_limit", "400", 0);
    } else if (!audio) av_dict_set(&options, "cues_to_front", "0", 0);
    result = avformat_write_header(remux->to, &options);
    av_dict_free(&options);
    return result >= 0;
}

static void end(Remux *remux) {
    for (int i = 0; i < remux->count; ++i) {
        Out *out = &remux->outs[i];
        avcodec_free_context(&out->decoder);
        avcodec_free_context(&out->encoder);
        av_frame_free(&out->frame);
        av_bsf_free(&out->filter);
        if (out->samples) av_audio_fifo_free(out->samples);
    }
    if (remux->from) {
        AVIOContext *input = remux->from->pb;
        avformat_close_input(&remux->from);
        if (input) av_freep(&input->buffer);
        avio_context_free(&input);
    }
    if (remux->to) {
        if (remux->to->pb) av_freep(&remux->to->pb->buffer);
        avio_context_free(&remux->to->pb);
        avformat_free_context(remux->to);
    }
}

CopyResult remux(Reader *reader, const Title *title, int output, bool stream, int64_t from, int notes, const char *name, Progress progress) {
    static Remux remux;
    remux = (Remux){.reader = reader, .output = output};
    av_log_set_level(getenv("FOS_TEST_VERBOSE") ? AV_LOG_INFO : AV_LOG_QUIET);
    int64_t base = 0, reached = 0;
    bool started = from <= 0, wrote = false;
    int result = 0;
    AVPacket *packet = av_packet_alloc();
    if (!packet || !title->track_count || !begin(&remux, title, stream, name)) {
        end(&remux);
        av_packet_free(&packet);
        return reader->state == READ_PROTECTED ? COPY_PROTECTED : reader->state == READ_DAMAGED ? COPY_DAMAGED : remux.full ? COPY_FULL : COPY_FAILED;
    }
    bool pictures = title->tracks[0].type == AVMEDIA_TYPE_VIDEO;
    if (started && notes >= 0) dprintf(notes, "start 0\n");
    while (result >= 0 && av_read_frame(remux.from, packet) >= 0) {
        AVStream *in = remux.from->streams[packet->stream_index];
        Out *out = NULL;
        for (int i = 0; i < remux.count && !out; ++i) {
            /* Some streams only show up later. */
            if (!remux.outs[i].in && remux.outs[i].track->id == in->id) remux.outs[i].in = stream_find(remux.from, remux.outs[i].track);
            if (remux.outs[i].in == in) out = &remux.outs[i];
        }
        /* Only the first of several packets that came together says where they were. */
        if (out && packet->pos >= 0) out->place = packet->pos;
        const Mark *mark = out ? reader_place(reader, out->place) : NULL;
        if (mark) {
            bool picture = out->track->type == AVMEDIA_TYPE_VIDEO;
            av_packet_rescale_ts(packet, in->time_base, (AVRational){1, TICKS});
            if (packet->pts == AV_NOPTS_VALUE) packet->pts = packet->dts;
            if (packet->pts == AV_NOPTS_VALUE && out->last != AV_NOPTS_VALUE) packet->pts = out->last + base - mark->offset + 1;
            bool wanted = packet->pts != AV_NOPTS_VALUE && packet->pts >= mark->from && packet->pts < mark->to;
            if (wanted) {
                if (packet->dts == AV_NOPTS_VALUE || packet->dts > packet->pts) packet->dts = packet->pts;
                packet->pts += mark->offset;
                packet->dts += mark->offset;
                if (!started && (!pictures || (picture && packet->flags & AV_PKT_FLAG_KEY))) {
                    base = packet->pts;
                    started = true;
                    if (notes >= 0) dprintf(notes, "start %.3f\n", (double)base / TICKS);
                }
                wanted = started && packet->pts >= base;
            }
            if (wanted) {
                packet->pts -= base;
                packet->dts -= base;
                if (out->last != AV_NOPTS_VALUE && packet->dts <= out->last) {
                    /* A small step back is rounding. A large one is a part that was there already. */
                    if (out->last - packet->dts > 2 * TICKS) wanted = false;
                    packet->dts = out->last + 1;
                    if (packet->pts < packet->dts) packet->pts = packet->dts;
                }
            }
            if (wanted) {
                out->last = packet->dts;
                if (packet->pts > reached) reached = packet->pts;
                result = out->encoder ? pcm_write(&remux, out, packet) : copy_write(&remux, out, packet);
                wrote = true;
                if (progress && title->duration > 0) progress((double)(reached + base) / (double)title->duration);
            }
        }
        av_packet_unref(packet);
    }
    av_packet_free(&packet);
    for (int i = 0; i < remux.count && result >= 0; ++i) if (remux.outs[i].encoder) result = pcm_encode(&remux, &remux.outs[i], true);
    if (result >= 0) result = av_write_trailer(remux.to);
    if (remux.to->pb && remux.to->pb->error < 0) result = remux.to->pb->error;
    end(&remux);
    if (reader->state == READ_PROTECTED) return COPY_PROTECTED;
    if (reader->state == READ_DAMAGED) return COPY_DAMAGED;
    return remux.full ? COPY_FULL : result < 0 || !wrote ? COPY_FAILED : COPY_DONE;
}
