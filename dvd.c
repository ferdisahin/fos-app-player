/* DVD-Video, with libdvdread. */
#include "backend.h"
#include <dvdread/ifo_read.h>
#include <dvdread/nav_read.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define VOBU_LIMIT 1024 /* Sectors of one unit of pictures and sound. */
#define CELL_LIMIT 512

typedef struct {
    uint32_t first, last;
    int64_t begin, length; /* On the timeline of the title. */
} Cell;

typedef struct {
    Cell cells[CELL_LIMIT];
    int count;
    int64_t duration;
} Path;

typedef struct {
    Reader reader;
    dvd_reader_t *dvd;
    ifo_handle_t *vts;
    dvd_file_t *file;
    Path path;
    int cell;
    uint32_t sector;
    int64_t clock;       /* Where the timeline is after the last unit. */
    int64_t ended;       /* The time stamp at which it ended, or -1. */
    int64_t offset;
    uint8_t *data;
    int size, used;
} DvdReader;

static int seek_source(void *context, uint64_t place);
static int read_source(void *context, void *data, int size);

/* What libdvdread reads from. */
typedef struct {
    Source *source;
    uint64_t at;
} Stream;

static Stream stream;

static int seek_source(void *context, uint64_t place) {
    ((Stream *)context)->at = place;
    return 0;
}

static int read_source(void *context, void *data, int size) {
    Stream *from = context;
    if (!source_read(from->source, from->at, data, (size_t)size)) return -1;
    from->at += (uint64_t)size;
    return size;
}

static void quiet(void *context, dvd_logger_level_t level, const char *format, va_list values) {
    (void)context;
    if (!getenv("FOS_TEST_VERBOSE") || level > DVD_LOGGER_LEVEL_WARN) return;
    vfprintf(stderr, format, values);
    fputc('\n', stderr);
}

static dvd_reader_t *dvd_open(Source *source) {
    static dvd_reader_stream_cb calls = {seek_source, read_source, NULL};
    static const dvd_logger_cb log = {quiet};
    stream = (Stream){source, 0};
    return DVDOpenStream2(&stream, &log, &calls);
}

static int64_t dvd_ticks(const dvd_time_t *time) {
#define BCD(value) (((value) >> 4) * 10 + ((value) & 15))
    int64_t seconds = BCD(time->hour) * 3600 + BCD(time->minute) * 60 + BCD(time->second);
    int frames = BCD(time->frame_u & 0x3f);
#undef BCD
    return time->frame_u >> 6 == 3 ? seconds * TICKS * 1001 / 1000 + frames * 3003 : seconds * TICKS + frames * 3600;
}

/* The cells of a title in the order in which they play, and its chapters. Of several angles the first is taken. */
static bool path_read(const ifo_handle_t *vts, int number, Path *path, Title *title) {
    if (!vts->vts_ptt_srpt || !vts->vts_pgcit || number < 1 || number > vts->vts_ptt_srpt->nr_of_srpts) return false;
    const ttu_t *parts = &vts->vts_ptt_srpt->title[number - 1];
    memset(path, 0, sizeof(*path));
    if (title) title->chapter_count = 0;
    for (int part = 0; part < parts->nr_of_ptts;) {
        int chain = parts->ptt[part].pgcn;
        if (chain < 1 || chain > vts->vts_pgcit->nr_of_pgci_srp) return false;
        const pgc_t *pgc = vts->vts_pgcit->pgci_srp[chain - 1].pgc;
        if (!pgc || !pgc->cell_playback || !pgc->program_map) return false;
        for (int i = 0; i < pgc->nr_of_cells && path->count < CELL_LIMIT; ++i) {
            const cell_playback_t *cell = &pgc->cell_playback[i];
            for (int p = part; title && p < parts->nr_of_ptts && parts->ptt[p].pgcn == chain; ++p) {
                int program = parts->ptt[p].pgn;
                if (program >= 1 && program <= pgc->nr_of_programs && pgc->program_map[program - 1] == i + 1 && title->chapter_count < CHAPTER_LIMIT)
                    title->chapters[title->chapter_count++] = path->duration;
            }
            if (cell->block_type == BLOCK_TYPE_ANGLE_BLOCK && cell->block_mode != BLOCK_MODE_FIRST_CELL) continue;
            if (cell->last_sector < cell->first_sector) continue;
            Cell *next = &path->cells[path->count++];
            *next = (Cell){cell->first_sector, cell->last_sector, path->duration, dvd_ticks(&cell->playback_time)};
            path->duration += next->length;
        }
        while (part < parts->nr_of_ptts && parts->ptt[part].pgcn == chain) ++part;
    }
    return path->count > 0;
}

static uint32_t palette_rgb(uint32_t value) {
    double y = 1.164 * ((double)(value >> 16 & 255) - 16), cr = (double)(value >> 8 & 255) - 128, cb = (double)(value & 255) - 128;
    double parts[] = {y + 1.596 * cr, y - 0.813 * cr - 0.391 * cb, y + 2.018 * cb};
    uint32_t result = 0;
    for (int i = 0; i < 3; ++i) result = result << 8 | (uint32_t)(parts[i] < 0 ? 0 : parts[i] > 255 ? 255 : parts[i] + 0.5);
    return result;
}

static void track_add(Title *title, const Track *track) {
    for (int i = 0; i < title->track_count; ++i) if (title->tracks[i].id == track->id) return;
    if (title->track_count < TRACK_LIMIT) title->tracks[title->track_count++] = *track;
}

static void tracks_read(const ifo_handle_t *vts, int number, Title *title) {
    const vtsi_mat_t *facts = vts->vtsi_mat;
    const pgc_t *pgc = vts->vts_pgcit->pgci_srp[vts->vts_ptt_srpt->title[number - 1].ptt[0].pgcn - 1].pgc;
    const video_attr_t *video = &facts->vts_video_attr;
    static const int widths[] = {720, 704, 352, 352};
    bool pal = video->video_format == 1, wide = video->display_aspect_ratio == 3;
    Track picture = {.type = AVMEDIA_TYPE_VIDEO, .codec = video->mpeg_version ? AV_CODEC_ID_MPEG2VIDEO : AV_CODEC_ID_MPEG1VIDEO, .id = 0x1e0,
                     .width = widths[video->picture_size], .height = (pal ? 576 : 480) / (video->picture_size == 3 ? 2 : 1)};
    track_add(title, &picture);
    for (int i = 0; i < 8; ++i) {
        const audio_attr_t *audio = &facts->vts_audio_attr[i];
        if (i >= facts->nr_of_vts_audio_streams || !(pgc->audio_control[i] & 0x8000)) continue;
        int place = pgc->audio_control[i] >> 8 & 7;
        Track sound = {.type = AVMEDIA_TYPE_AUDIO, .channels = audio->channels + 1, .rate = audio->sample_frequency ? 96000 : 48000, .bits = 16};
        switch (audio->audio_format) {
            case 0: sound.codec = AV_CODEC_ID_AC3; sound.id = 0x80 + place; break;
            case 2: case 3: sound.codec = AV_CODEC_ID_MP2; sound.id = 0x1c0 + place; break;
            case 4: sound.codec = AV_CODEC_ID_PCM_DVD; sound.id = 0xa0 + place; sound.bits = audio->quantization ? 24 : 16; break;
            case 6: sound.codec = AV_CODEC_ID_DTS; sound.id = 0x88 + place; break;
            default: continue;
        }
        if (audio->lang_type == 1) language_long((char[]){(char)(audio->lang_code >> 8), (char)(audio->lang_code & 255), 0}, sound.language);
        track_add(title, &sound);
    }
    for (int i = 0; i < 32; ++i) {
        const subp_attr_t *words = &facts->vts_subp_attr[i];
        if (i >= facts->nr_of_vts_subp_streams || !(pgc->subp_control[i] & 0x80000000u)) continue;
        Track track = {.type = AVMEDIA_TYPE_SUBTITLE, .codec = AV_CODEC_ID_DVD_SUBTITLE, .id = 0x20 + (int)(pgc->subp_control[i] >> (wide ? 16 : 24) & 31),
                       .width = 720, .height = pal ? 576 : 480};
        for (int c = 0; c < 16; ++c) track.palette[c] = palette_rgb(pgc->palette[c]);
        if (words->type == 1) language_long((char[]){(char)(words->lang_code >> 8), (char)(words->lang_code & 255), 0}, track.language);
        track_add(title, &track);
    }
}

/* Whether the content of a sector is scrambled. The flag itself is never scrambled. */
static bool scrambled(const uint8_t *sector) {
    if (sector[0] || sector[1] || sector[2] != 1 || sector[3] != 0xba) return false;
    int at = 14 + (sector[13] & 7);
    if (at + 7 > SECTOR || sector[at] || sector[at + 1] || sector[at + 2] != 1) return false;
    int id = sector[at + 3];
    return (id == 0xbd || (id >= 0xc0 && id <= 0xef)) && (sector[at + 6] & 0xc0) == 0x80 && (sector[at + 6] & 0x30);
}

/* Look at a few places of a title. */
static bool title_scrambled(dvd_reader_t *dvd, int set, const Path *path) {
    uint8_t *data = malloc(256 * SECTOR);
    dvd_file_t *file = data ? DVDOpenFile(dvd, set, DVD_READ_TITLE_VOBS) : NULL;
    bool found = false;
    for (int i = 0; file && i < 4 && !found; ++i) {
        const Cell *cell = &path->cells[path->count * i / 4];
        uint32_t length = cell->last - cell->first + 1;
        ssize_t count = DVDReadBlocks(file, (int)(cell->first + (length > 512 ? length / 2 : 0)), length > 256 ? 256 : length, data);
        for (ssize_t s = 0; s < count && !found; ++s) found = scrambled(data + s * SECTOR);
    }
    if (file) DVDCloseFile(file);
    free(data);
    return found;
}

static bool dvd_probe(Source *source, Disc *disc) {
    static Path path;
    dvd_reader_t *dvd = dvd_open(source);
    if (!dvd) return false;
    ifo_handle_t *vmg = ifoOpen(dvd, 0);
    if (!vmg || !vmg->tt_srpt) {
        if (vmg) ifoClose(vmg);
        DVDClose(dvd);
        return false;
    }
    disc->kind = KIND_DVD;
    bool locked = source_locked(source);
    for (int i = 0; i < vmg->tt_srpt->nr_of_srpts && disc->title_count < TITLE_LIMIT; ++i) {
        const title_info_t *entry = &vmg->tt_srpt->title[i];
        ifo_handle_t *vts = ifoOpen(dvd, entry->title_set_nr);
        Title *title = &disc->titles[disc->title_count];
        memset(title, 0, sizeof(*title));
        if (vts && path_read(vts, entry->vts_ttn, &path, title)) {
            title->number = i + 1;
            title->duration = path.duration;
            title->same = (uint64_t)entry->title_set_nr << 32 | path.cells[0].first;
            for (int c = 0; c < path.count; ++c) title->bytes += (uint64_t)(path.cells[c].last - path.cells[c].first + 1) * SECTOR;
            tracks_read(vts, entry->vts_ttn, title);
            locked = locked || title_scrambled(dvd, entry->title_set_nr, &path);
            ++disc->title_count;
        }
        if (vts) ifoClose(vts);
    }
    if (locked) strcpy(disc->protection, "css");
    ifoClose(vmg);
    DVDClose(dvd);
    return true;
}

/* The next unit, from its first sector. */
static bool unit_read(DvdReader *dvd, uint32_t sector, pci_t *pci, dsi_t *dsi) {
    if (DVDReadBlocks(dvd->file, (int)sector, 1, dvd->data) != 1) return false;
    const uint8_t *data = dvd->data;
    if (data[0x26] || data[0x27] || data[0x28] != 1 || data[0x29] != 0xbf || data[0x400] || data[0x401] || data[0x402] != 1 || data[0x403] != 0xbf) return false;
    navRead_PCI(pci, dvd->data + 0x2d);
    navRead_DSI(dsi, dvd->data + 0x407);
    return true;
}

static int dvd_read(Reader *reader, uint8_t *data, int size) {
    DvdReader *dvd = (DvdReader *)reader;
    while (dvd->used == dvd->size) {
        pci_t pci;
        dsi_t dsi;
        if (dvd->cell < dvd->path.count && dvd->sector > dvd->path.cells[dvd->cell].last) {
            if (++dvd->cell < dvd->path.count) dvd->sector = dvd->path.cells[dvd->cell].first;
        }
        if (dvd->cell >= dvd->path.count) return 0;
        dvd->used = dvd->size = 0;
        if (!unit_read(dvd, dvd->sector, &pci, &dsi)) {
            reader->state = READ_DAMAGED;
            return 0;
        }
        uint32_t length = dsi.dsi_gi.vobu_ea + 1, next = dsi.vobu_sri.next_vobu;
        if (length > VOBU_LIMIT || (length > 1 && DVDReadBlocks(dvd->file, (int)dvd->sector + 1, length - 1, dvd->data + SECTOR) != (ssize_t)length - 1)) {
            reader->state = READ_DAMAGED;
            return 0;
        }
        for (uint32_t s = 1; s < length; ++s)
            if (scrambled(dvd->data + s * SECTOR)) {
                reader->state = READ_PROTECTED;
                return 0;
            }
        int64_t begin = pci.pci_gi.vobu_s_ptm, end = pci.pci_gi.vobu_e_ptm;
        /* The clock of the disc may start anew at a cell, and the timeline must not. */
        if (dvd->ended < 0 || llabs(begin - dvd->ended) > 10) {
            dvd->offset = dvd->clock - begin;
            if (!reader_mark(reader, dvd->offset, INT64_MIN, INT64_MAX)) return 0;
        }
        dvd->ended = end;
        dvd->clock = end + dvd->offset;
        dvd->size = (int)length * SECTOR;
        /* With several angles the next unit of this one is further on. */
        dvd->sector += next != SRI_END_OF_CELL && (next & 0x3fffffff) >= length ? next & 0x3fffffff : length;
    }
    if (size > dvd->size - dvd->used) size = dvd->size - dvd->used;
    memcpy(data, dvd->data + dvd->used, (size_t)size);
    dvd->used += size;
    return size;
}

static void dvd_close(Reader *reader) {
    DvdReader *dvd = (DvdReader *)reader;
    if (dvd->file) DVDCloseFile(dvd->file);
    if (dvd->vts) ifoClose(dvd->vts);
    if (dvd->dvd) DVDClose(dvd->dvd);
    free(dvd->data);
    free(reader->marks);
    free(dvd);
}

/* Go to the last unit that begins at `from` or before. */
static void dvd_seek(DvdReader *dvd, int64_t from) {
    pci_t pci;
    dsi_t dsi;
    while (dvd->cell + 1 < dvd->path.count && dvd->path.cells[dvd->cell + 1].begin <= from) ++dvd->cell;
    const Cell *cell = &dvd->path.cells[dvd->cell];
    dvd->sector = cell->first;
    dvd->clock = cell->begin;
    if (from <= cell->begin || !ifoRead_VOBU_ADMAP(dvd->vts) || !dvd->vts->vts_vobu_admap || !unit_read(dvd, cell->first, &pci, &dsi)) return;
    const vobu_admap_t *map = dvd->vts->vts_vobu_admap;
    int64_t base = pci.pci_gi.vobu_s_ptm;
    int count = (int)((map->last_byte + 1 - VOBU_ADMAP_SIZE) / 4), low = 0, high = count - 1;
    while (low < count && map->vobu_start_sectors[low] < cell->first) ++low;
    while (high > low && map->vobu_start_sectors[high] > cell->last) --high;
    while (low < high) {
        int middle = (low + high + 1) / 2;
        if (!unit_read(dvd, map->vobu_start_sectors[middle], &pci, &dsi)) return;
        int64_t moment = cell->begin + pci.pci_gi.vobu_s_ptm - base;
        if (pci.pci_gi.vobu_s_ptm >= base && moment <= from) {
            low = middle;
            dvd->sector = map->vobu_start_sectors[middle];
            dvd->clock = moment;
        } else high = middle - 1;
    }
}

static Reader *dvd_start(Source *source, const Title *title, int64_t from) {
    DvdReader *dvd = calloc(1, sizeof(*dvd));
    if (!dvd) return NULL;
    dvd->reader = (Reader){.format = "mpeg", .read = dvd_read, .close = dvd_close};
    dvd->ended = -1;
    dvd->data = malloc(VOBU_LIMIT * SECTOR);
    dvd->dvd = dvd->data ? dvd_open(source) : NULL;
    ifo_handle_t *vmg = dvd->dvd ? ifoOpen(dvd->dvd, 0) : NULL;
    bool ok = false;
    if (vmg && vmg->tt_srpt && title->number >= 1 && title->number <= vmg->tt_srpt->nr_of_srpts) {
        const title_info_t *entry = &vmg->tt_srpt->title[title->number - 1];
        dvd->vts = ifoOpen(dvd->dvd, entry->title_set_nr);
        dvd->file = DVDOpenFile(dvd->dvd, entry->title_set_nr, DVD_READ_TITLE_VOBS);
        ok = dvd->vts && dvd->file && path_read(dvd->vts, entry->vts_ttn, &dvd->path, NULL);
    }
    if (vmg) ifoClose(vmg);
    if (!ok) {
        dvd_close(&dvd->reader);
        return NULL;
    }
    dvd_seek(dvd, from);
    return &dvd->reader;
}

const Backend dvd_backend = {"dvd", dvd_probe, dvd_start};
