// movie:: (nnMedia) implemented with FFmpeg: an Android MediaExtractor/MediaCodec-style API.
// The game owns the objects (vtable at +0); we keep host state at +8.
//
// Extractor slots: 4 GetTrackCount(int*), 5 GetTrackConfiguration(int, MediaData*), 6 SelectTrack(int),
//   9 GetSampleTrackIndex(size_t*), 10 Read(Buffer*), 11 Advance(), 12 GetSampleTime(int64*),
//   15 SetDataSource(DataSource*, const char* path).
// Decoder slots: 2 Configure(MediaData*), 3 RegisterClientEvents(EventType*[4]), 4 GetOutputFormat(MediaData*),
//   6 Start, 9 AcquireInputBufferIndex(int*, int*), 10 GetInputBuffer(int, Buffer*),
//   11 SendInputBufferForDecode(int, int off, int size, int64 time, uint32 flags),
//   12 AcquireOutputBufferIndex(int*, int64*, uint32*, int*), 13 GetOutputBuffer(int, Buffer*),
//   15 ReleaseOutputBufferIndex(int), 18 GetOutputBufferFormat(int, MediaData*).
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/time.h>
#include <libavutil/imgutils.h>
#include <libswscale/swscale.h>
#include <pthread.h>
#include <SDL3/SDL.h>
#include <stdlib.h>
#include <math.h>
#include <stdint.h>
#include <string.h>

#include "../hle.h"
#include "../kernel.h"
#include "../settings.h"

#define MOVIE_EOS 4u

// ------------------------------------------------------------------ MediaData (8-byte handle)
typedef struct { char *key; char *sval; int64_t ival; bool is_str; } MdEntry;
typedef struct { MdEntry e[32]; int n; void *codecpar; } MediaData;

static MediaData *md(uint64_t guest) {
    MediaData **p = (MediaData **)(uintptr_t)guest;
    if (!*p) *p = calloc(1, sizeof(MediaData));
    return *p;
}
static void md_clear(MediaData *m) {
    for (int i = 0; i < m->n; i++) { free(m->e[i].key); free(m->e[i].sval); }
    m->n = 0;
    m->codecpar = NULL;
}
static MdEntry *md_slot(MediaData *m, const char *k) {
    for (int i = 0; i < m->n; i++) if (!strcmp(m->e[i].key, k)) return &m->e[i];
    if (m->n == 32) return NULL;
    MdEntry *e = &m->e[m->n++];
    memset(e, 0, sizeof *e);
    e->key = strdup(k);
    return e;
}
static void md_set_int(MediaData *m, const char *k, int64_t v) { MdEntry *e = md_slot(m, k); if (e) { e->ival = v; e->is_str = false; } }
static void md_set_str(MediaData *m, const char *k, const char *v) {
    MdEntry *e = md_slot(m, k);
    if (e) { free(e->sval); e->sval = strdup(v); e->is_str = true; }
}

HLE_FUNC("_ZN5movie9MediaDataC1Ev", md_ctor) { *(uint64_t *)(uintptr_t)c->x[0] = (uint64_t)(uintptr_t)calloc(1, sizeof(MediaData)); }
HLE_FUNC("_ZN5movie9MediaDataC1ERKS0_", md_copy) {
    MediaData *src = md(c->x[1]), *dst = calloc(1, sizeof(MediaData));
    for (int i = 0; i < src->n; i++) {
        dst->e[i].key = strdup(src->e[i].key);
        dst->e[i].sval = src->e[i].sval ? strdup(src->e[i].sval) : NULL;
        dst->e[i].ival = src->e[i].ival;
        dst->e[i].is_str = src->e[i].is_str;
    }
    dst->n = src->n;
    dst->codecpar = src->codecpar;
    *(uint64_t *)(uintptr_t)c->x[0] = (uint64_t)(uintptr_t)dst;
}
HLE_FUNC("_ZN5movie9MediaDataD1Ev", md_dtor) {
    MediaData *m = *(MediaData **)(uintptr_t)c->x[0];
    if (m) { md_clear(m); free(m); }
    *(uint64_t *)(uintptr_t)c->x[0] = 0;
}
HLE_FUNC("_ZN5movie9MediaData5ClearEv", md_clear_hle) { md_clear(md(c->x[0])); }
HLE_FUNC("_ZNK5movie9MediaData9FindInt32EPKcPi", md_find_int32) {
    MediaData *m = md(c->x[0]);
    const char *k = (const char *)(uintptr_t)c->x[1];
    for (int i = 0; i < m->n; i++)
        if (!m->e[i].is_str && !strcmp(m->e[i].key, k)) { *(int32_t *)(uintptr_t)c->x[2] = (int32_t)m->e[i].ival; c->x[0] = 1; return; }
    c->x[0] = 0;
}
// MP4-04F: Metroid Prime 4 reads 64-bit keys (durationUs...) with FindInt64; unreplaced, subsdk0's real one read this
// host MediaData as Android's own object.
HLE_FUNC("_ZNK5movie9MediaData9FindInt64EPKcPl", md_find_int64) {
    MediaData *m = md(c->x[0]);
    const char *k = (const char *)(uintptr_t)c->x[1];
    for (int i = 0; i < m->n; i++)
        if (!m->e[i].is_str && !strcmp(m->e[i].key, k)) { *(int64_t *)(uintptr_t)c->x[2] = m->e[i].ival; c->x[0] = 1; return; }
    c->x[0] = 0;
}
HLE_FUNC("_ZNK5movie9MediaData10FindStringEPKcPS2_", md_find_string) {
    MediaData *m = md(c->x[0]);
    const char *k = (const char *)(uintptr_t)c->x[1];
    for (int i = 0; i < m->n; i++)
        if (m->e[i].is_str && !strcmp(m->e[i].key, k)) { *(uint64_t *)(uintptr_t)c->x[2] = (uint64_t)(uintptr_t)m->e[i].sval; c->x[0] = 1; return; }
    c->x[0] = 0;
}

// ------------------------------------------------------------------ Buffer (opaque, <= 0x40 bytes)
typedef struct {
    uint64_t base, capacity;
    int32_t offset, size;
    int64_t i64;
    uint32_t u32;
    int32_t i32;
} MBuffer;
_Static_assert(sizeof(MBuffer) <= 0x40, "movie::Buffer size");
#define BUF(x) ((MBuffer *)(uintptr_t)(x))

HLE_FUNC("_ZN5movie6BufferC1Ev", buf_ctor) { memset(BUF(c->x[0]), 0, sizeof(MBuffer)); }
HLE_FUNC("_ZN5movie6BufferC1EPvm", buf_ctor_ext) {
    MBuffer *b = BUF(c->x[0]);
    memset(b, 0, sizeof *b);
    b->base = c->x[1];
    b->capacity = c->x[2];
    b->size = (int32_t)c->x[2];
}
HLE_FUNC("_ZN5movie6BufferC1Em", buf_ctor_alloc) {
    MBuffer *b = BUF(c->x[0]);
    memset(b, 0, sizeof *b);
    b->base = (uint64_t)(uintptr_t)calloc(1, c->x[1] + 64);
    static int seen;  // (AUD01-016, deferred: a host address above the guest window; logged in case a game uses it)
    if (!seen++) LOG("[movie] Buffer(size %llu) allocated on the host heap\n", (unsigned long long)c->x[1]);
    b->capacity = c->x[1];
    b->size = (int32_t)c->x[1];
}
HLE_FUNC("_ZN5movie6BufferC1ERKS0_", buf_copy) { *BUF(c->x[0]) = *BUF(c->x[1]); }
HLE_FUNC("_ZN5movie6BufferaSERKS0_", buf_assign) { *BUF(c->x[0]) = *BUF(c->x[1]); }
HLE_FUNC("_ZN5movie6BufferD1Ev", buf_dtor) { (void)c; }
HLE_FUNC("_ZNK5movie6Buffer4BaseEv", buf_base) { c->x[0] = BUF(c->x[0])->base; }
HLE_FUNC("_ZNK5movie6Buffer4SizeEv", buf_size) { c->x[0] = (uint32_t)BUF(c->x[0])->size; }
HLE_FUNC("_ZNK5movie6Buffer6OffsetEv", buf_offset) { c->x[0] = (uint32_t)BUF(c->x[0])->offset; }
HLE_FUNC("_ZNK5movie6Buffer8CapacityEv", buf_capacity) { c->x[0] = BUF(c->x[0])->capacity; }
HLE_FUNC("_ZN5movie6Buffer8SetRangeEii", buf_set_range) { BUF(c->x[0])->offset = (int32_t)c->x[1]; BUF(c->x[0])->size = (int32_t)c->x[2]; }
HLE_FUNC("_ZN5movie6Buffer18SetDataAndCapacityEPvm", buf_set_data) {
    MBuffer *b = BUF(c->x[0]);
    b->base = c->x[1];
    b->capacity = c->x[2];
}
HLE_FUNC("_ZN5movie6Buffer12SetInt64DataEl", buf_set_i64) { BUF(c->x[0])->i64 = (int64_t)c->x[1]; }
HLE_FUNC("_ZNK5movie6Buffer12GetInt64DataEv", buf_get_i64) { c->x[0] = (uint64_t)BUF(c->x[0])->i64; }
HLE_FUNC("_ZN5movie6Buffer13SetUint32DataEj", buf_set_u32) { BUF(c->x[0])->u32 = (uint32_t)c->x[1]; }
HLE_FUNC("_ZNK5movie6Buffer13GetUint32DataEv", buf_get_u32) { c->x[0] = BUF(c->x[0])->u32; }
HLE_FUNC("_ZN5movie6Buffer12SetInt32DataEi", buf_set_i32) { BUF(c->x[0])->i32 = (int32_t)c->x[1]; }

HLE_FUNC("_ZN5movie12SetAllocatorEPFPvmmS0_EPFvS0_S0_EPFS0_S0_mS0_ES0_", movie_set_allocator) { (void)c; }
// MP4-04F (Metroid Prime 4): the real SetNvnDev stores the pointer at +0x30 (past MBuffer's fields, inside the 0x40
// object) - same here, explicitly; SetCoreMask: the host decoder picks its own threads.
HLE_FUNC("_ZN5movie6Buffer9SetNvnDevEPv", buf_set_nvn_dev) { ((uint64_t *)(uintptr_t)c->x[0])[6] = c->x[1]; }
HLE_FUNC("_ZN5movie11SetCoreMaskEm", movie_set_core_mask) { (void)c; }
HLE_FUNC("_ZN5movie17SetThreadPriorityEi", movie_set_thread_priority) { (void)c; }
HLE_FUNC("_ZN5movie17GetThreadPriorityEv", movie_get_thread_priority) { c->x[0] = 16; }

// ------------------------------------------------------------------ helpers
static uint64_t make_vtable(HostFn *fns, int n, const char *prefix) {
    uint64_t *t = hle_alloc(64 * 8);
    char name[96];
    for (int i = 0; i < 64; i++) {
        snprintf(name, sizeof name, "<%s slot %d>", prefix, i);
        t[i] = hle_register(name, i < n ? fns[i] : NULL);
    }
    return (uint64_t)(uintptr_t)t;
}

// The game reads the audio and video tracks from different threads; FFmpeg's demuxer is not thread-safe.
static pthread_mutex_t ex_lock = PTHREAD_MUTEX_INITIALIZER;

static void *self_state(Cpu *c) { return (void *)(uintptr_t)((uint64_t *)(uintptr_t)c->x[0])[1]; }

static void signal_guest_event(Cpu *c, uint64_t event) {
    if (!event) return;
    uint64_t saved[8];
    memcpy(saved, c->x, sizeof saved);
    c->x[0] = event;
    guest_call(c, guest_sym("_ZN2nn2os11SignalEventEPNS0_9EventTypeE"));
    memcpy(c->x, saved, sizeof saved);
}

static void ok(Cpu *c) { c->x[0] = 0; }

// ------------------------------------------------------------------ Extractor
typedef struct {
    AVFormatContext *fmt;
    int map[16], ntracks;  // exposed track -> stream
    uint64_t selected;  // bitmask of streams
    AVPacket *pkt;
    bool have_pkt, eof;
    bool skippable;  // the launch opening (forced on the first launch, no save yet): A / B / + ends it
} Extractor;

static bool g_skip_held;           // ex_fill: A / B held at the last look
static double g_skip_pressed_at;    // when they were pressed (0 = not yet)

static void ex_fill(Extractor *e) {
    if (!e->fmt || !e->pkt) { e->eof = true; return; }
    if (e->skippable && !e->eof) {
        // the game skips the opening with Plus (once a save exists); A and B do too (we press Plus for it)
        extern uint64_t input_buttons_now(void);
        extern volatile int g_inject_plus;
        bool held = g_skip_held;
        double pressed_at = g_skip_pressed_at;
        uint64_t b = input_buttons_now();
        bool now = (b & ((1u << 0) | (1u << 1) | (1u << 10))) != 0;  // A / B / Plus
        if (now && !held) {
            LOG("[movie] opening: A/B/+ -> Plus (skip)\n");
            if (b & 3) g_inject_plus = 1;
            if (!pressed_at) pressed_at = av_gettime_relative() / 1e6;
        }
        held = now;
        // With no save file yet the game ignores Plus (first viewing can't be skipped): if the movie still plays
        // half a second after the press, jump to its last half second so it ends the normal way (ending the
        // stream outright makes the game restart it).
        if (pressed_at && av_gettime_relative() / 1e6 - pressed_at > 0.5 && e->fmt->duration > 1000000) {
            pressed_at = 0;
            int64_t to = e->fmt->duration - 500000;
            if (av_seek_frame(e->fmt, -1, to, AVSEEK_FLAG_BACKWARD) >= 0) {
                if (e->have_pkt) { av_packet_unref(e->pkt); e->have_pkt = false; }
                LOG("[movie] opening: still playing -> seek to the end\n");
            }
            e->skippable = false;  // (done: later presses on the title / file select are the menus' own)
        }
        g_skip_held = held, g_skip_pressed_at = pressed_at;
    }
    while (!e->have_pkt && !e->eof) {
        if (av_read_frame(e->fmt, e->pkt) < 0) { e->eof = true; break; }
        if (e->selected & (1ull << e->pkt->stream_index)) e->have_pkt = true;
        else av_packet_unref(e->pkt);
    }
}

// MP4-04F: a movie the game streams itself - Extractor::SetDataSource(movie::ClientStreamReader *, "") (Metroid
// Prime 4: no path, the game's reader knows the file). The reader's virtual slots, as subsdk0's
// android::FileSource uses them: +0x10 Open(path, void **handle) -> bool, +0x18 ReadAt(handle, int64 offset, void *buf,
// size_t size) -> bytes read, +0x20 Close(handle), +0x28 GetSize(handle, int64 *size). FFmpeg reads it through a
// custom AVIOContext whose callbacks call those slots on the calling guest thread (always inside an extractor HLE call).
// Every pointer handed to the game's reader is inside the guest window: MP4's file code keeps only the low 39 bits of an
// address (a Switch address space), so FFmpeg's own buffers (Windows heap, above 2^39) became wild pointers - reads
// failed with error 998 and the H.264 decoder got garbage. One bounce buffer in the HLE heap; the extractor's calls are
// serialized by ex_lock, so one is enough.
#define MSTREAM_BOUNCE (1u << 20)
static uint8_t *g_ms_bounce;   // MSTREAM_BOUNCE bytes + 64 for the out-parameters
typedef struct { uint64_t reader, handle; int64_t pos, size; } MStream;
static uint64_t mstream_vcall(uint64_t obj, unsigned off, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4) {
    Cpu *c = kernel_current_cpu();
    if (!c || !obj) return 0;
    uint64_t saved[31];
    memcpy(saved, c->x, sizeof saved);
    uint64_t fn = *(uint64_t *)(uintptr_t)(*(uint64_t *)(uintptr_t)obj + off);
    c->x[0] = obj, c->x[1] = a1, c->x[2] = a2, c->x[3] = a3, c->x[4] = a4;
    guest_call(c, fn);
    uint64_t r = c->x[0];
    memcpy(c->x, saved, sizeof saved);
    return r;
}
static int mstream_read(void *opaque, uint8_t *buf, int size) {
    MStream *s = opaque;
    if (s->size >= 0 && s->pos >= s->size) return AVERROR_EOF;
    if (size > (int)MSTREAM_BOUNCE) size = (int)MSTREAM_BOUNCE;
    int64_t n = (int64_t)mstream_vcall(s->reader, 0x18, s->handle, (uint64_t)s->pos, (uint64_t)(uintptr_t)g_ms_bounce,
                                       (uint64_t)size);
    if (n <= 0 || n > size) return AVERROR_EOF;
    memcpy(buf, g_ms_bounce, (size_t)n);
    s->pos += n;
    return (int)n;
}
static int64_t mstream_seek(void *opaque, int64_t off, int whence) {
    MStream *s = opaque;
    if (whence & AVSEEK_SIZE) return s->size;
    whence &= ~AVSEEK_FORCE;
    if (whence == SEEK_SET) s->pos = off;
    else if (whence == SEEK_CUR) s->pos += off;
    else if (whence == SEEK_END && s->size >= 0) s->pos = s->size + off;
    else return -1;
    return s->pos;
}
static AVFormatContext *mstream_open(uint64_t reader, const char *path) {
    if (!g_ms_bounce) g_ms_bounce = hle_alloc(MSTREAM_BOUNCE + 64);
    uint64_t *out = (uint64_t *)(uintptr_t)(g_ms_bounce + MSTREAM_BOUNCE);  // (guest-window out-parameters)
    out[0] = 0;
    if (!(mstream_vcall(reader, 0x10, (uint64_t)(uintptr_t)(path ? path : ""), (uint64_t)(uintptr_t)&out[0], 0, 0) & 1)) {
        LOG("[movie] stream reader: Open failed\n");
        return NULL;
    }
    uint64_t handle = out[0];
    out[1] = (uint64_t)-1;
    mstream_vcall(reader, 0x28, handle, (uint64_t)(uintptr_t)&out[1], 0, 0);
    int64_t size = (int64_t)out[1];
    // AUD01-016: every failure below gives back what was made (the custom I/O context is ours to free, FFmpeg never
    // does) and closes the game's stream handle
    MStream *s = calloc(1, sizeof *s);
    unsigned char *iobuf = s ? av_malloc(1 << 16) : NULL;
    AVIOContext *io = iobuf ? avio_alloc_context(iobuf, 1 << 16, 0, s, mstream_read, NULL, mstream_seek) : NULL;
    AVFormatContext *fmt = io ? avformat_alloc_context() : NULL;
    if (s) s->reader = reader, s->handle = handle, s->size = size;
    if (!fmt) {
        LOG("[movie] stream reader: out of memory\n");
    } else {
        fmt->pb = io;
        fmt->flags |= AVFMT_FLAG_CUSTOM_IO;
        if (avformat_open_input(&fmt, "", NULL, NULL) < 0) fmt = NULL;  // (freed by FFmpeg)
        else if (avformat_find_stream_info(fmt, NULL) < 0) avformat_close_input(&fmt);
        if (!fmt) LOG("[movie] stream reader: %lld bytes, not a format FFmpeg reads\n", (long long)size);
    }
    if (!fmt) {
        if (io) av_freep(&io->buffer), avio_context_free(&io);
        else av_free(iobuf);
        free(s);
        mstream_vcall(reader, 0x20, handle, 0, 0, 0);  // ClientStreamReader::Close
        return NULL;
    }
    LOG("[movie] stream reader: %lld bytes, %s, %u streams, %.1f s\n", (long long)size, fmt->iformat->name,
        fmt->nb_streams, fmt->duration > 0 ? fmt->duration / 1e6 : 0.0);
    return fmt;
}

// guest: on a game thread inside an extractor call, so the game's stream can be closed (AUD01-016: its handles leaked
// at every movie). Not at a reboot: no guest code runs then, and the game's memory goes anyway.
static void ex_close_fmt(Extractor *e, bool guest) {
    if (!e || !e->fmt) return;
    AVIOContext *pb = (e->fmt->flags & AVFMT_FLAG_CUSTOM_IO) ? e->fmt->pb : NULL;
    MStream *ms = pb ? (MStream *)pb->opaque : NULL;
    avformat_close_input(&e->fmt);
    if (pb) {
        av_freep(&pb->buffer);
        avio_context_free(&pb);
    }
    if (ms && guest && ms->reader) mstream_vcall(ms->reader, 0x20, ms->handle, 0, 0, 0);  // ClientStreamReader::Close
    free(ms);
}

static void ex_set_data_source(Cpu *c) {
    Extractor *e = self_state(c);
    const char *path = (const char *)(uintptr_t)c->x[2];
    uint64_t stream_reader = c->x[1];
    // Replacing a source also drops its last packet and track selection, including after a failed open.
    if (e->pkt) av_packet_free(&e->pkt);
    ex_close_fmt(e, true);
    e->selected = 0;
    e->ntracks = 0;
    e->have_pkt = e->eof = e->skippable = false;
    if (!path || !*path) {
        if (!stream_reader || !(e->fmt = mstream_open(stream_reader, path))) { c->x[0] = 1; return; }
        e->pkt = av_packet_alloc();
        if (!e->pkt) { ex_close_fmt(e, true); c->x[0] = 1; return; }  // (AUD01-016: with its stream)
        for (unsigned i = 0; i < e->fmt->nb_streams && e->ntracks < 16; i++)
            if (e->fmt->streams[i]->codecpar->codec_type == AVMEDIA_TYPE_VIDEO ||
                (e->fmt->streams[i]->codecpar->codec_type == AVMEDIA_TYPE_AUDIO && g_settings.movie_audio && !getenv("LARECOMP_NO_MOVIE_AUDIO")))
                e->map[e->ntracks++] = (int)i;
        c->x[0] = 0;
        return;
    }
    // "rom:/region_common/movie/title.webm" -> extracted/romfs/region_common/movie/title.webm
    const char *rel = path && strstr(path, ":/") ? strstr(path, ":/") + 2 : path;
    char host[1024];
    snprintf(host, sizeof host, "%s/%s", g_romfs_dir, rel ? rel : "");
    LOG("[movie] open %s -> %s\n", path ? path : "(null)", host);
    { extern void pace_hitch(const char *why);  // nvn/pace.c
      pace_hitch("a movie"); }
    if (avformat_open_input(&e->fmt, host, NULL, NULL) < 0 || avformat_find_stream_info(e->fmt, NULL) < 0) {
        LOG("[movie] cannot open %s\n", host);
        if (e->fmt) avformat_close_input(&e->fmt);
        c->x[0] = 1;
        return;
    }
    e->pkt = av_packet_alloc();
    if (!e->pkt) { avformat_close_input(&e->fmt); c->x[0] = 1; return; }
    // the opening at launch can always be skipped, vanilla and randomizer (with no save yet the game forces it)
    e->skippable = rel && strstr(rel, "movie/opening.webm");
    if (e->skippable) g_skip_pressed_at = 0;  // (a press that ended the title's attract replay isn't for this one)
    if (rel && strstr(rel, "movie/ending.webm")) { extern void run_timer_ending_movie(void); run_timer_ending_movie(); }  // (the run's end)
    if (rel && strstr(rel, "movie/title.webm")) { extern void run_timer_title(void); run_timer_title(); }  // (a new attempt next)
    for (unsigned i = 0; i < e->fmt->nb_streams && e->ntracks < 16; i++)
        if (e->fmt->streams[i]->codecpar->codec_type == AVMEDIA_TYPE_VIDEO ||
            (e->fmt->streams[i]->codecpar->codec_type == AVMEDIA_TYPE_AUDIO && g_settings.movie_audio && !getenv("LARECOMP_NO_MOVIE_AUDIO")))
            e->map[e->ntracks++] = (int)i;
    c->x[0] = 0;
}

static void ex_get_track_count(Cpu *c) {
    Extractor *e = self_state(c);
    *(int32_t *)(uintptr_t)c->x[1] = e->fmt ? e->ntracks : 0;
    c->x[0] = 0;
}

static void ex_get_track_config(Cpu *c) {
    Extractor *e = self_state(c);
    int i = (int)c->x[1];
    MediaData *m = md(c->x[2]);
    md_clear(m);
    if (!e->fmt || i < 0 || i >= e->ntracks) { c->x[0] = 1; return; }  // (AUD01-016: i < 0)
    AVStream *s = e->fmt->streams[e->map[i]];
    AVCodecParameters *p = s->codecpar;
    m->codecpar = p;
    if (p->codec_type == AVMEDIA_TYPE_VIDEO) {
        md_set_str(m, "mime", p->codec_id == AV_CODEC_ID_VP9 ? "video/x-vnd.on2.vp9" :
                              p->codec_id == AV_CODEC_ID_VP8 ? "video/x-vnd.on2.vp8" : "video/avc");
        md_set_int(m, "width", p->width);
        md_set_int(m, "height", p->height);
        int fps = s->avg_frame_rate.den ? s->avg_frame_rate.num / s->avg_frame_rate.den : 30;
        md_set_int(m, "frame-rate", fps ? fps : 30);
    } else {
        md_set_str(m, "mime", p->codec_id == AV_CODEC_ID_VORBIS ? "audio/vorbis" : "audio/mp4a-latm");
        md_set_int(m, "sample-rate", p->sample_rate);
        md_set_int(m, "channel-count", p->ch_layout.nb_channels);
    }
    if (e->fmt->duration > 0) md_set_int(m, "durationUs", e->fmt->duration);
    c->x[0] = 0;
}

// MP4-04F: the movie library's end-of-stream result (Nintendo's HLSExtractor::ReadSampleData returns it). MP4's reader
// thread (f_7000e6c6c0) compares Read / GetSampleTime against exactly 0x2000 to end a movie; anything else and it went
// on with track index -1 (GetSampleTrackIndex left its out value at -1) and indexed its track table with 0xffffffff -
// the crash as the opening finished (access 0x7b0718d658).
#define MOVIE_END_OF_STREAM 0x2000

static void ex_select_track(Cpu *c) {
    Extractor *e = self_state(c);
    int i = (int)c->x[1];
    if (i >= 0 && i < e->ntracks) e->selected |= 1ull << e->map[i];
    c->x[0] = 0;
}

static void ex_get_sample_track(Cpu *c) {
    Extractor *e = self_state(c);
    ex_fill(e);
    if (!e->have_pkt) { c->x[0] = MOVIE_END_OF_STREAM; return; }
    uint64_t t = 0;
    for (int i = 0; i < e->ntracks; i++) if (e->map[i] == e->pkt->stream_index) t = (uint64_t)i;
    *(uint64_t *)(uintptr_t)c->x[1] = t;
    c->x[0] = 0;
}

static void ex_read(Cpu *c) {
    Extractor *e = self_state(c);
    MBuffer *b = BUF(c->x[1]);
    ex_fill(e);
    if (!e->have_pkt) { c->x[0] = MOVIE_END_OF_STREAM; return; }
    uint32_t n = (uint32_t)e->pkt->size;
    if (n > b->capacity) { LOG("[movie] packet %u > buffer %llu\n", n, b->capacity); n = (uint32_t)b->capacity; }
    memcpy((void *)(uintptr_t)b->base, e->pkt->data, n);
    b->offset = 0;
    b->size = (int32_t)n;
    c->x[0] = 0;
}

static void ex_advance(Cpu *c) {
    Extractor *e = self_state(c);
    if (e->have_pkt) { av_packet_unref(e->pkt); e->have_pkt = false; }
    c->x[0] = 0;
}

static void ex_get_sample_time(Cpu *c) {
    Extractor *e = self_state(c);
    ex_fill(e);
    if (!e->have_pkt) { c->x[0] = MOVIE_END_OF_STREAM; return; }
    AVStream *s = e->fmt->streams[e->pkt->stream_index];
    int64_t ts = e->pkt->pts != AV_NOPTS_VALUE ? e->pkt->pts : e->pkt->dts;
    *(int64_t *)(uintptr_t)c->x[1] = av_rescale_q(ts, s->time_base, (AVRational){1, 1000000});
    c->x[0] = 0;
}

// slot 8: SeekTo(int64 timeUs)
static void ex_seek(Cpu *c) {
    Extractor *e = self_state(c);
    if (!e->fmt) { c->x[0] = 1; return; }
    if (e->have_pkt) { av_packet_unref(e->pkt); e->have_pkt = false; }
    e->eof = false;
    av_seek_frame(e->fmt, -1, (int64_t)c->x[1], AVSEEK_FLAG_BACKWARD);
    c->x[0] = 0;
}

// slot 14: GetCachedDuration(out1, int64* durationUs) -- local files are fully cached
static void ex_cached_duration(Cpu *c) {
    Extractor *e = self_state(c);
    int64_t dur = e->fmt && e->fmt->duration > 0 ? e->fmt->duration : INT64_MAX / 4;
    if (c->x[1]) *(int64_t *)(uintptr_t)c->x[1] = 1;
    if (c->x[2]) *(int64_t *)(uintptr_t)c->x[2] = dur;
    c->x[0] = 0;
}

// Movie objects of this boot (host side; a reboot mid-movie closes them): vtables live in the HLE heap.
static uint64_t g_ex_vt, g_dec_vt;
#define MAX_MOVIE_OBJS 32
static void *g_movie_objs[2][MAX_MOVIE_OBJS];  // [0] Extractor, [1] Decoder
static pthread_mutex_t g_movie_lock = PTHREAD_MUTEX_INITIALIZER;
static void movie_track(int kind, void *p, bool add) {
    pthread_mutex_lock(&g_movie_lock);
    for (int i = 0; i < MAX_MOVIE_OBJS; i++)
        if (g_movie_objs[kind][i] == (add ? NULL : p)) { g_movie_objs[kind][i] = add ? p : NULL; break; }
    pthread_mutex_unlock(&g_movie_lock);
}

static void ex_dtor(Cpu *c) {
    Extractor *e = self_state(c);
    if (e && e->pkt) av_packet_free(&e->pkt);
    ex_close_fmt(e, true);
    if (e) movie_track(0, e, false);
    c->x[0] = 0;
}

static void movie_log_slot(Cpu *c) {
    static int n;
    if (n++ < 20) LOG("[movie] unimplemented virtual (lr=%llx)\n", c->x[30]);
    c->x[0] = 0;
}

// MP4-04F: MP4_TRACE_MOVIE=1 - every Extractor / Decoder virtual call (first 6000): object, slot, x1..x5, result, and
// the first int written through x1 (the index Acquire* hands back), with the guest thread.
static int g_movie_trace = -1;
static HostFn g_ex_real[16], g_dec_real[19];
static void movie_trace(const char *kind, int slot, const uint64_t *a, Cpu *c) {
    static int n;
    if (n >= 6000 || __atomic_fetch_add(&n, 1, __ATOMIC_RELAXED) >= 6000) return;
    KThread *kt = kernel_current_thread();
    bool out_ptr = kind[0] == 'd' ? slot == 9 || slot == 12 : slot == 4;  // (only where x1 is an int *)
    int32_t o1 = out_ptr && a[1] ? *(int32_t *)(uintptr_t)a[1] : 0;
    LOG("[mtr] %s %llx slot %d (%llx %llx %llx %llx %llx) -> %llx [x1]=%d h%x\n", kind, (unsigned long long)a[0], slot,
        (unsigned long long)a[1], (unsigned long long)a[2], (unsigned long long)a[3], (unsigned long long)a[4],
        (unsigned long long)a[5], (unsigned long long)c->x[0], o1, kt ? (unsigned)kt->handle : 0u);
}
#define MT_WRAP(kind, n) \
    static void kind##_tr_##n(Cpu *c) { uint64_t a[6]; memcpy(a, c->x, sizeof a); g_##kind##_real[n](c); movie_trace(#kind, n, a, c); }
MT_WRAP(ex, 0) MT_WRAP(ex, 1) MT_WRAP(ex, 2) MT_WRAP(ex, 3) MT_WRAP(ex, 4) MT_WRAP(ex, 5) MT_WRAP(ex, 6) MT_WRAP(ex, 7)
MT_WRAP(ex, 8) MT_WRAP(ex, 9) MT_WRAP(ex, 10) MT_WRAP(ex, 11) MT_WRAP(ex, 12) MT_WRAP(ex, 13) MT_WRAP(ex, 14) MT_WRAP(ex, 15)
MT_WRAP(dec, 0) MT_WRAP(dec, 1) MT_WRAP(dec, 2) MT_WRAP(dec, 3) MT_WRAP(dec, 4) MT_WRAP(dec, 5) MT_WRAP(dec, 6)
MT_WRAP(dec, 7) MT_WRAP(dec, 8) MT_WRAP(dec, 9) MT_WRAP(dec, 10) MT_WRAP(dec, 11) MT_WRAP(dec, 12) MT_WRAP(dec, 13)
MT_WRAP(dec, 14) MT_WRAP(dec, 15) MT_WRAP(dec, 16) MT_WRAP(dec, 17) MT_WRAP(dec, 18)
static HostFn g_ex_tr[16] = {ex_tr_0, ex_tr_1, ex_tr_2, ex_tr_3, ex_tr_4, ex_tr_5, ex_tr_6, ex_tr_7,
                             ex_tr_8, ex_tr_9, ex_tr_10, ex_tr_11, ex_tr_12, ex_tr_13, ex_tr_14, ex_tr_15};
static HostFn g_dec_tr[19] = {dec_tr_0, dec_tr_1, dec_tr_2, dec_tr_3, dec_tr_4, dec_tr_5, dec_tr_6, dec_tr_7,
                              dec_tr_8, dec_tr_9, dec_tr_10, dec_tr_11, dec_tr_12, dec_tr_13, dec_tr_14, dec_tr_15,
                              dec_tr_16, dec_tr_17, dec_tr_18};
// The vtable's functions: the real ones, or (MP4_TRACE_MOVIE) the tracing wrappers around them.
static HostFn *movie_slots(HostFn *real, HostFn *saved, HostFn *tr, int n) {
    if (g_movie_trace < 0) g_movie_trace = getenv("MP4_TRACE_MOVIE") != NULL;
    memcpy(saved, real, n * sizeof *real);
    return g_movie_trace ? tr : real;
}

#define EX_LOCKED(fn) \
    static void fn##_l(Cpu *c) { pthread_mutex_lock(&ex_lock); fn(c); pthread_mutex_unlock(&ex_lock); }
EX_LOCKED(ex_dtor)
EX_LOCKED(ex_get_track_count)
EX_LOCKED(ex_get_track_config)
EX_LOCKED(ex_select_track)
EX_LOCKED(ex_seek)
EX_LOCKED(ex_get_sample_track)
EX_LOCKED(ex_read)
EX_LOCKED(ex_advance)
EX_LOCKED(ex_get_sample_time)
EX_LOCKED(ex_cached_duration)
EX_LOCKED(ex_set_data_source)

HLE_FUNC("_ZN5movie9ExtractorC1ENS_13ContainerTypeE", movie_extractor_ctor) {
    uint64_t vt = g_ex_vt;
    if (!vt) {
        HostFn f[16] = {ex_dtor_l, ex_dtor_l, movie_log_slot, movie_log_slot, ex_get_track_count_l,
                        ex_get_track_config_l, ex_select_track_l, movie_log_slot, ex_seek_l, ex_get_sample_track_l,
                        ex_read_l, ex_advance_l, ex_get_sample_time_l, movie_log_slot, ex_cached_duration_l,
                        ex_set_data_source_l};
        vt = g_ex_vt = make_vtable(movie_slots(f, g_ex_real, g_ex_tr, 16), 16, "Extractor");
    }
    uint64_t *self = (uint64_t *)(uintptr_t)c->x[0];
    self[0] = vt;
    Extractor *e = calloc(1, sizeof(Extractor));
    self[1] = (uint64_t)(uintptr_t)e;
    movie_track(0, e, true);
}
// MP4-04F: Metroid Prime 4 builds its extractors with this overload (main imports it from subsdk0). Unreplaced, the
// SDK's own Android extractor ran half translated, half on these host Buffers / allocator, and its first read
// (NuCachedSource2::readAt) waited forever: the black screen after the loading icon. Here the extractor is ours;
// MP4 then calls SetDataSource(ClientStreamReader*, "") - see mstream_open: FFmpeg reads the game's own stream.
HLE_FUNC("_ZN5movie9ExtractorC1ENS_13ContainerTypeENS_9CacheSizeE", movie_extractor_ctor_cache) {
    LOG("[movie] Extractor(container %u, cache size %u): host extractor\n",
        (unsigned)c->x[1], (unsigned)c->x[2]);
    movie_extractor_ctor(c);
}

// ------------------------------------------------------------------ Decoder
#define NIN 4
#define NOUT 6
#define NPENDING 16
#define NHAND 32

typedef struct {
    int idx;
    int64_t time;
    uint32_t flags;
} OutReady;

typedef struct {
    AVCodecContext *ctx;
    AVFrame *frame;
    AVPacket *pkt;
    bool video;
    uint64_t events[4];  // input available, output available, format changed, error
    uint8_t *in_mem[NIN];
    uint32_t in_cap;
    bool in_busy[NIN];
    uint8_t *out_mem[NOUT];
    uint32_t out_cap, out_size[NOUT];
    bool out_busy[NOUT];
    OutReady ready[NOUT];
    int nready;
    int width, height, stride, sample_rate, channels;
    struct SwsContext *sws;
    uint8_t *rgba;
    AVFrame *pending[NPENDING];
    int64_t pending_time[NPENDING];
    int npending;
    bool eos_pending;
    int64_t eos_time;
    bool stopped;  // Stop / destroyed: no more events (see dec_stop)
    int last_slot;  // (the output slot used last)
    uint8_t *hand;  // audio: NHAND copies handed to the game by GetOutputBuffer (AUDIO-QA-01, see there)
    uint32_t hand_pos;
    int mode;      // the constructor's DecoderMode (MP4-04F: 2 = the frame goes to the game's texture, see below)
    pthread_mutex_t lock;
} Decoder;

// Input / output buffers live in the HLE heap, which only a reboot frees: buffers of destroyed decoders are kept
// for the next movie (the title's attract loop replays the opening, ~37 MB of buffers per showing).
static struct { uint8_t *mem; uint32_t size; } g_buf_pool[64];
static int g_nbuf_pool;
static pthread_mutex_t g_pool_lock = PTHREAD_MUTEX_INITIALIZER;
static uint8_t *buf_get(uint32_t size) {
    pthread_mutex_lock(&g_pool_lock);
    for (int i = 0; i < g_nbuf_pool; i++)
        if (g_buf_pool[i].size == size) {
            uint8_t *m = g_buf_pool[i].mem;
            g_buf_pool[i] = g_buf_pool[--g_nbuf_pool];
            pthread_mutex_unlock(&g_pool_lock);
            return m;
        }
    pthread_mutex_unlock(&g_pool_lock);
    return hle_alloc(size);
}
static void buf_put(uint8_t *m, uint32_t size) {
    if (!m) return;
    pthread_mutex_lock(&g_pool_lock);
    if (g_nbuf_pool < 64) g_buf_pool[g_nbuf_pool++].mem = m, g_buf_pool[g_nbuf_pool - 1].size = size;
    pthread_mutex_unlock(&g_pool_lock);
}

// Signal one of the game's decoder events unless the decoder was stopped. Under the lock so a Stop on another
// thread can't slip between the check and the signal.
static void dec_signal(Cpu *c, Decoder *d, int i) {
    pthread_mutex_lock(&d->lock);
    if (!d->stopped) signal_guest_event(c, d->events[i]);
    pthread_mutex_unlock(&d->lock);
}

typedef struct NvnTexture NvnTexture;
void renderer_upload_rgba(NvnTexture *t, const void *rgba, uint32_t w, uint32_t h, uint32_t stride);
bool renderer_upload_nv12(NvnTexture *t, const void *nv12, uint32_t w, uint32_t h, uint32_t stride, uint32_t uv_off);

static void dec_configure(Cpu *c) {
    Decoder *d = self_state(c);
    MediaData *m = md(c->x[1]);
    AVCodecParameters *p = m->codecpar;
    if (!p) { LOG("[movie] Configure without codec parameters\n"); c->x[0] = 1; return; }
    const AVCodec *codec = avcodec_find_decoder(p->codec_id);
    d->ctx = avcodec_alloc_context3(codec);
    avcodec_parameters_to_context(d->ctx, p);
    d->ctx->thread_count = 4;
    if (avcodec_open2(d->ctx, codec, NULL) < 0) { LOG("[movie] cannot open decoder\n"); c->x[0] = 1; return; }
    d->frame = av_frame_alloc();
    d->pkt = av_packet_alloc();
    d->video = p->codec_type == AVMEDIA_TYPE_VIDEO;
    d->width = p->width;
    d->height = p->height;
    d->stride = (p->width + 255) & ~255;
    d->sample_rate = p->sample_rate;
    d->channels = p->ch_layout.nb_channels;
    d->in_cap = d->video ? 4 << 20 : 256 << 10;
    d->out_cap = d->video ? (uint32_t)(d->stride * ((d->height + 15) & ~15) * 3 / 2) : 64 << 10;
    for (int i = 0; i < NIN; i++) d->in_mem[i] = buf_get(d->in_cap + AV_INPUT_BUFFER_PADDING_SIZE);  // (AUD01-016)
    for (int i = 0; i < NOUT; i++) d->out_mem[i] = buf_get(d->out_cap);
    LOG("[movie] decoder %s configured: %dx%d %d Hz %d ch\n", codec->name, d->width, d->height, d->sample_rate, d->channels);
    c->x[0] = 0;
}

static void dec_register_events(Cpu *c) {
    Decoder *d = self_state(c);
    memcpy(d->events, (void *)(uintptr_t)c->x[1], sizeof d->events);
    c->x[0] = 0;
}

static void dec_output_format(Decoder *d, MediaData *m) {
    md_clear(m);
    if (d->video) {
        md_set_str(m, "mime", "video/raw");
        md_set_int(m, "width", d->width);
        md_set_int(m, "height", d->height);
        md_set_int(m, "nv12-y-stride", d->stride);
        md_set_int(m, "nv12-y-offset", 0);
        md_set_int(m, "nv12-uv-offset", d->stride * ((d->height + 15) & ~15));
        md_set_int(m, "nv12-colorspace", 0);
    } else {
        md_set_str(m, "mime", "audio/raw");
        md_set_int(m, "sample-rate", d->sample_rate);
        md_set_int(m, "channel-count", d->channels);
    }
}

static void dec_get_output_format(Cpu *c) { dec_output_format(self_state(c), md(c->x[1])); c->x[0] = 0; }
static void dec_get_output_buffer_format(Cpu *c) { dec_output_format(self_state(c), md(c->x[2])); c->x[0] = 0; }

static void dec_start(Cpu *c) {
    Decoder *d = self_state(c);
    pthread_mutex_lock(&d->lock);
    d->stopped = false;
    pthread_mutex_unlock(&d->lock);
    dec_signal(c, d, 0);  // all input buffers are free
    c->x[0] = 0;
}

// slot 6: Stop. The game's player (0x7000912640) stops both decoders, stops its renderer threads, deletes the
// decoders and nulls its pointers to them, and only then tells its decoder thread (0x70009114b0) to exit: an event
// of ours still set by then wakes that thread into a virtual call through the null decoder (signal 11 after the
// title's attract movie, when the thread was slow to run). A stopped hardware decoder signals nothing, so stop
// signalling here and clear what is still set.
static void dec_stop(Cpu *c) {
    Decoder *d = self_state(c);
    static uint64_t clear_event;
    if (!clear_event) clear_event = guest_sym("_ZN2nn2os10ClearEventEPNS0_9EventTypeE");
    pthread_mutex_lock(&d->lock);
    if (!d->stopped) {
        d->stopped = true;
        LOG("[movie] decoder %s stopped\n", d->video ? "video" : "audio");
        uint64_t saved[8];
        memcpy(saved, c->x, sizeof saved);
        for (int i = 0; i < 4; i++)
            if (d->events[i]) { c->x[0] = d->events[i]; guest_call(c, clear_event); }
        memcpy(c->x, saved, sizeof saved);
    }
    pthread_mutex_unlock(&d->lock);
    c->x[0] = 0;
}

static uint64_t n_acq_in, n_send, n_acq_out, n_get_out, n_rel_out, n_frames;
static void movie_stats(void) {
    static uint64_t last;
    uint64_t now = n_acq_in + n_send + n_acq_out + n_rel_out;
    if (now / 200 != last / 200)
        LOG("[movie] acq_in %llu send %llu frames %llu acq_out %llu get_out %llu rel_out %llu\n", n_acq_in, n_send,
            n_frames, n_acq_out, n_get_out, n_rel_out);
    last = now;
}

static void dec_acquire_input(Cpu *c) {
    Decoder *d = self_state(c);
    n_acq_in++;
    movie_stats();
    pthread_mutex_lock(&d->lock);
    int out_free = 0;
    for (int i = 0; i < NOUT; i++) if (!d->out_busy[i]) out_free++;
    if (out_free < 2 || d->npending) { pthread_mutex_unlock(&d->lock); c->x[0] = 1; return; }  // backpressure
    int idx = -1, free_n = 0;
    for (int i = 0; i < NIN; i++)
        if (!d->in_busy[i]) { if (idx < 0) idx = i; else free_n++; }
    if (idx >= 0) d->in_busy[idx] = true;
    pthread_mutex_unlock(&d->lock);
    if (idx < 0) { c->x[0] = 1; return; }
    *(int32_t *)(uintptr_t)c->x[1] = idx;
    if (c->x[2]) *(int32_t *)(uintptr_t)c->x[2] = free_n;
    c->x[0] = 0;
}

static void dec_get_input_buffer(Cpu *c) {
    Decoder *d = self_state(c);
    int i = (int)c->x[1];
    MBuffer *b = BUF(c->x[2]);
    if (i < 0 || i >= NIN) { c->x[0] = 1; return; }
    memset(b, 0, sizeof *b);
    b->base = (uint64_t)(uintptr_t)d->in_mem[i];
    b->capacity = d->in_cap;
    c->x[0] = 0;
}

// Copy a decoded frame into an output slot; caller holds the lock.
static bool emit_frame(Decoder *d, AVFrame *f, int64_t time, uint32_t flags) {
    int slot = -1;
    // AUDIO-QA-01: audio takes the slots in turn, not the first free one. MP4's audio thread releases a slot right
    // after GetOutputBuffer and copies the samples out later; with first-free the next decoded frame landed in that
    // same slot before the copy, so ~6 in 10 movie-audio chunks were skipped or played twice (the crackle in the
    // opening dogfight and the cutscenes: Run 245, 819 edge jumps in 3000 chunks; in turn, Run 246: 0). Taken in
    // turn, a released slot is rewritten only five frames (~107 ms) later. MP4_MOVIE_SLOT_RR=0: first free, as before.
    static int rr = -1;
    if (rr < 0) rr = !(getenv("MP4_MOVIE_SLOT_RR") && !strcmp(getenv("MP4_MOVIE_SLOT_RR"), "0"));
    for (int j = 0; j < NOUT; j++) {
        int i = rr && !d->video ? (d->last_slot + 1 + j) % NOUT : j;
        if (!d->out_busy[i]) { slot = i; break; }
    }
    if (slot < 0) return false;
    d->last_slot = slot;
    uint8_t *o = d->out_mem[slot];
    uint32_t size = 0;
    if (flags & MOVIE_EOS) {
        size = 0;
    } else if (d->video) {
        int h = d->height, w = d->width, uv_off = d->stride * ((h + 15) & ~15);
        // AUD01-016: the copy below assumes planar 4:2:0 at least the configured size
        if (!f || (f->format != AV_PIX_FMT_YUV420P && f->format != AV_PIX_FMT_YUVJ420P) || f->width < w || f->height < h ||
            !f->data[0] || !f->data[1] || !f->data[2]) {
            static int bad;
            if (bad++ < 5) LOG("[movie] video frame dropped: format %d %dx%d (configured %dx%d 4:2:0)\n", f ? f->format : -1,
                               f ? f->width : 0, f ? f->height : 0, w, h);
            return true;  // (consumed: no slot used)
        }
        for (int y = 0; y < h; y++) memcpy(o + y * d->stride, f->data[0] + y * f->linesize[0], w);
        for (int y = 0; y < h / 2; y++) {  // interleave U and V into NV12
            uint8_t *uv = o + uv_off + y * d->stride;
            const uint8_t *u = f->data[1] + y * f->linesize[1], *v = f->data[2] + y * f->linesize[2];
            for (int x = 0; x < w / 2; x++) { uv[2 * x] = u[x]; uv[2 * x + 1] = v[x]; }
        }
        size = (uint32_t)(uv_off + d->stride * (h / 2));
    } else {
        // planar float -> interleaved s16
        int ch = f ? f->ch_layout.nb_channels : 0, n = f ? f->nb_samples : 0;
        if (ch <= 0 || ch > AV_NUM_DATA_POINTERS || n < 0) {  // (AUD01-016: planes beyond data[] / a bad frame)
            static int bad;
            if (bad++ < 5) LOG("[movie] audio frame dropped: %d channels, %d samples\n", ch, n);
            return true;
        }
        int16_t *out = (int16_t *)o;
        if ((uint32_t)(n * ch * 2) > d->out_cap) n = (int)(d->out_cap / (ch * 2));
        static int qa = -1;  // AUDIO-QA-01 (test-only, MP4_AUDIO_QA=1): frame sizes, time steps, overs, frame-edge jumps
        if (qa < 0) qa = getenv("MP4_AUDIO_QA") && strcmp(getenv("MP4_AUDIO_QA"), "0") ? 1 : 0;
        if (qa && f->format == AV_SAMPLE_FMT_FLTP && ch <= 8) {
            static float last[8];
            static int64_t prev_time = INT64_MIN, prev_n;
            static long frames, overs, edges, logged;
            int over = 0;
            float edge = 0;
            for (int k = 0; k < ch; k++) {
                const float *pl = (const float *)f->data[k];
                for (int i = 0; i < n; i++) over += pl[i] > 1.0f || pl[i] < -1.0f;
                if (frames && n > 0 && fabsf(pl[0] - last[k]) > edge) edge = fabsf(pl[0] - last[k]);
                if (n > 0) last[k] = pl[n - 1];
            }
            frames++, overs += over, edges += edge > 0.25f;
            if (logged < 40 && (frames <= 4 || over || edge > 0.25f || f->nb_samples != 1024 ||
                                (prev_time != INT64_MIN && time - prev_time != prev_n * 1000000 / 48000))) {
                logged++;
                LOG("[audqa] movie audio frame %ld: %d samples (kept %d), time %lld (step %lld), %d over full scale, edge jump %.3f\n",
                    frames, f->nb_samples, n, (long long)time, prev_time == INT64_MIN ? 0LL : (long long)(time - prev_time), over, edge);
            }
            if (frames % 1000 == 0) LOG("[audqa] movie audio: %ld frames, %ld samples over full scale, %ld frame edges jumping\n", frames, overs, edges);
            prev_time = time, prev_n = n;
        }
        // FFmpeg reorders Vorbis 5.1 to FL FR FC LFE BL BR; the game expects Vorbis order (FL FC FR BL BR LFE)
        // and reorders itself.
        static const int vorbis51[6] = {0, 2, 1, 4, 5, 3};
        bool native = ch == 6 && d->ctx->codec_id == AV_CODEC_ID_VORBIS;
        for (int i = 0; i < n; i++)
            for (int k = 0; k < ch; k++) {
                int src = native ? vorbis51[k] : k;
                float s = f->format == AV_SAMPLE_FMT_FLTP ? ((const float *)f->data[src])[i] : 0.0f;
                if (s > 1.0f) s = 1.0f;
                if (s < -1.0f) s = -1.0f;
                out[i * ch + k] = (int16_t)(s * 32767.0f);
            }
        size = (uint32_t)(n * ch * 2);
        if (qa && ch == 6 && n > 0) {  // (AUDIO-QA-01: fingerprint of the frame's first sample, for audio.c's meter)
            // (shared through an SDL property, not a global: the exe exports every global, and the import library
            // must stay byte-identical)
            static uint64_t *ring;  // [0] = count, then 256 fingerprints
            if (!ring && (ring = calloc(257, 8))) SDL_SetPointerProperty(SDL_GetGlobalProperties(), "mp4.aq.movie_fp", ring);
            if (ring) {
                uint64_t fp;
                memcpy(&fp, out, 8);
                ring[1 + ring[0] % 256] = fp;
                __atomic_store_n(&ring[0], ring[0] + 1, __ATOMIC_RELEASE);
            }
        }
    }
    d->out_busy[slot] = true;
    d->out_size[slot] = size;
    d->ready[d->nready++] = (OutReady){slot, time, flags};
    return true;
}

// Emit queued frames (and a pending end-of-stream marker) into free output slots.
static bool flush_pending(Decoder *d) {
    bool any = false;
    while (d->npending && emit_frame(d, d->pending[0], d->pending_time[0], 0)) {
        av_frame_free(&d->pending[0]);
        memmove(d->pending, d->pending + 1, (d->npending - 1) * sizeof d->pending[0]);
        memmove(d->pending_time, d->pending_time + 1, (d->npending - 1) * sizeof d->pending_time[0]);
        d->npending--;
        any = true;
    }
    if (!d->npending && d->eos_pending && emit_frame(d, NULL, d->eos_time, MOVIE_EOS)) {
        d->eos_pending = false;
        any = true;
    }
    return any;
}

static void dec_send_input(Cpu *c) {
    Decoder *d = self_state(c);
    n_send++;
    int idx = (int)c->x[1], off = (int)c->x[2], size = (int)c->x[3];
    int64_t time = (int64_t)c->x[4];
    uint32_t flags = (uint32_t)c->x[5];
    pthread_mutex_lock(&d->lock);
    if (!d->ctx || !d->pkt || !d->frame) {  // (not configured, or destroyed)
        if (idx >= 0 && idx < NIN) d->in_busy[idx] = false;
        pthread_mutex_unlock(&d->lock);
        c->x[0] = 1;
        return;
    }
    // AUD01-016: the packet has to lie inside its input buffer (FFmpeg copies an unreferenced packet into its own
    // padded buffer, so nothing is written after it here: the game may keep data there)
    if (size > 0 && idx >= 0 && idx < NIN && d->in_mem[idx] && off >= 0 && (uint64_t)off + (uint64_t)size <= d->in_cap) {
        av_packet_unref(d->pkt);
        d->pkt->data = d->in_mem[idx] + off;
        d->pkt->size = size;
        d->pkt->pts = time;
        int err = avcodec_send_packet(d->ctx, d->pkt);
        static int nerr;
        if (err < 0 && err != AVERROR(EAGAIN) && nerr++ < 5) LOG("[movie] decoder rejected a packet (%d)\n", err);
    } else if (size > 0) {
        static int nbad;
        if (nbad++ < 5) LOG("[movie] input %d: packet at %d, %d bytes, outside its %u-byte buffer: dropped\n", idx, off, size, d->in_cap);
    }
    if (flags & MOVIE_EOS) avcodec_send_packet(d->ctx, NULL);
    bool produced = false;
    while (avcodec_receive_frame(d->ctx, d->frame) == 0) {
        int64_t t = d->frame->pts != AV_NOPTS_VALUE ? d->frame->pts : time;
        // keep order: queue behind anything already pending
        if (d->npending || !emit_frame(d, d->frame, t, 0)) {
            AVFrame *copy = d->npending < NPENDING ? av_frame_clone(d->frame) : NULL;
            if (copy) {
                d->pending[d->npending] = copy;
                d->pending_time[d->npending++] = t;
            } else {
                LOG("[movie] output queue full, dropping frame\n");
            }
        }
        n_frames++;
        produced = true;
    }
    if (flags & MOVIE_EOS) { d->eos_pending = true; d->eos_time = time; }
    produced |= flush_pending(d);
    if (idx >= 0 && idx < NIN) d->in_busy[idx] = false;
    pthread_mutex_unlock(&d->lock);
    dec_signal(c, d, 0);
    if (produced) dec_signal(c, d, 1);
    c->x[0] = 0;
}

static void dec_acquire_output(Cpu *c) {
    Decoder *d = self_state(c);
    n_acq_out++;
    pthread_mutex_lock(&d->lock);
    if (!d->nready) { pthread_mutex_unlock(&d->lock); c->x[0] = 1; return; }
    OutReady r = d->ready[0];
    memmove(d->ready, d->ready + 1, --d->nready * sizeof *d->ready);
    int remaining = d->nready;
    pthread_mutex_unlock(&d->lock);
    *(int32_t *)(uintptr_t)c->x[1] = r.idx;
    if (c->x[2]) *(int64_t *)(uintptr_t)c->x[2] = r.time;
    if (c->x[3]) *(uint32_t *)(uintptr_t)c->x[3] = r.flags;
    if (c->x[4]) *(int32_t *)(uintptr_t)c->x[4] = remaining;
    c->x[0] = 0;
}

// Give an output slot back: decode may go on (input event), and a queued frame may take the slot (output event).
// AUD01-001: the slot is freed (and queued frames moved into it) BEFORE the input event: signalled first, the game's
// input thread could run AcquireInput while the slot was still busy, get "no room" and wait on that event for good
// (the hang during the opening movie, Run 183).
static void dec_release_index(Cpu *c, Decoder *d, int i) {
    static int qa = -1, nlog;  // (AUDIO-QA-01 test meter: the release order)
    if (qa < 0) qa = getenv("MP4_AUDIO_QA") && strcmp(getenv("MP4_AUDIO_QA"), "0") ? 1 : 0;
    if (qa && !d->video && nlog < 24 && ++nlog) LOG("[audqa] movie audio release %d\n", i);
    pthread_mutex_lock(&d->lock);
    if (i >= 0 && i < NOUT) d->out_busy[i] = false;
    bool produced = flush_pending(d);
    pthread_mutex_unlock(&d->lock);
    dec_signal(c, d, 0);  // input may be accepted again
    if (produced) dec_signal(c, d, 1);
}

// MP4-04F: DecoderMode 2 (Metroid Prime 4): GetOutputBuffer renders the frame into the game's texture and that is the
// end of it - the game never calls ReleaseOutputBufferIndex (its output thread f_7000e71438 skips the release when the
// player's mode == 2). Zelda used another mode and released each frame. Without this, six frames were taken, every
// output slot stayed busy, decode stopped (AcquireInput -> 1) and the opening froze on its first frames.
static void dec_texture_done(Cpu *c, Decoder *d, int i) {
    if (d->mode == 2) dec_release_index(c, d, i);
}

static void dec_get_output_buffer(Cpu *c) {
    Decoder *d = self_state(c);
    n_get_out++;
    int i = (int)c->x[1];
    MBuffer *b = BUF(c->x[2]);
    if (i < 0 || i >= NOUT) { c->x[0] = 1; return; }
    // AUD01-016: what destruction changes (the slot pointer, the converter, the RGBA buffer) is read under the
    // decoder's lock. The uploads themselves run without it: with the render thread on they can wait for the render
    // queue, and nothing may wait on the queue while holding the lock the game's decoder threads signal through
    // (Run 202: the opening movie stopped). The slot memory is pooled HLE memory, never freed before a reboot.
    pthread_mutex_lock(&d->lock);
    uint8_t *mem = d->out_mem[i];
    int w = d->width, h = d->height, stride = d->stride;
    pthread_mutex_unlock(&d->lock);
    if (!mem) { c->x[0] = 1; return; }  // (destroyed)
    if (d->video && b->base && b->capacity == 8) {
        // texture output mode: the buffer points at the game's NVNtexture; write RGBA into it
        NvnTexture *t = *(NvnTexture **)(uintptr_t)b->base;
        if (!t) { dec_texture_done(c, d, i); c->x[0] = 0; return; }
        // the GPU converts it (renderer_upload_nv12); LARECOMP_MOVIE_CPU_CONVERT=1: swscale + an RGBA upload, as before
        static int gpu = -1;
        if (gpu < 0) gpu = !getenv("LARECOMP_MOVIE_CPU_CONVERT");
        bool done = gpu && renderer_upload_nv12(t, mem, (uint32_t)w, (uint32_t)h, (uint32_t)stride,
                                                (uint32_t)(stride * ((h + 15) & ~15)));
        if (!done) {
            uint8_t *copy = NULL;
            pthread_mutex_lock(&d->lock);
            if (!d->sws)
                d->sws = sws_getContext(w, h, AV_PIX_FMT_NV12, w, h, AV_PIX_FMT_RGBA, SWS_BILINEAR, NULL, NULL, NULL);
            if (!d->rgba) d->rgba = malloc((size_t)w * h * 4);
            if (d->sws && d->rgba) {
                const uint8_t *src[2] = {mem, mem + stride * ((h + 15) & ~15)};
                int src_stride[2] = {stride, stride};
                uint8_t *dst[1] = {d->rgba};
                int dst_stride[1] = {w * 4};
                sws_scale(d->sws, src, src_stride, 0, h, dst, dst_stride);
                if ((copy = malloc((size_t)w * h * 4))) memcpy(copy, d->rgba, (size_t)w * h * 4);
            }
            pthread_mutex_unlock(&d->lock);
            if (copy) renderer_upload_rgba(t, copy, (uint32_t)w, (uint32_t)h, (uint32_t)w * 4), free(copy);
        }
        dec_texture_done(c, d, i);
        c->x[0] = 0;
        return;
    }
    static int qa = -1, nlog;  // (AUDIO-QA-01 test meter: what the game's buffer held before we filled it in)
    if (qa < 0) qa = getenv("MP4_AUDIO_QA") && strcmp(getenv("MP4_AUDIO_QA"), "0") ? 1 : 0;
    if (qa && !d->video && nlog < 24 && ++nlog)
        LOG("[audqa] movie audio GetOutputBuffer(%d, %#llx): base %#llx capacity %llu offset %d size %d; slot %#llx\n", i,
            (unsigned long long)c->x[2], (unsigned long long)b->base, (unsigned long long)b->capacity, b->offset, b->size,
            (unsigned long long)(uintptr_t)mem);
    // AUDIO-QA-01: audio frames are handed out as a copy from a ring of NHAND (~680 ms), not as the slot itself. MP4
    // releases the slot right after this call and copies the samples out later; slots taken in turn (emit_frame) cover
    // a lag of 5 frames, but after an audio-device underrun the game's decode ran up to 12 frames ahead (owner
    // listening session: 215 splices, the mech's shot in the dogfight). MP4_MOVIE_AUDIO_COPY=0: hand out the slot.
    static int copy = -1;
    if (copy < 0) copy = !(getenv("MP4_MOVIE_AUDIO_COPY") && !strcmp(getenv("MP4_MOVIE_AUDIO_COPY"), "0"));
    uint32_t size = d->out_size[i];
    if (copy && !d->video && size <= d->out_cap) {
        pthread_mutex_lock(&d->lock);
        if (!d->hand) d->hand = buf_get(d->out_cap * NHAND);  // (one block: one entry in the buffer pool)
        uint8_t *h = d->hand ? d->hand + (size_t)(d->hand_pos++ % NHAND) * d->out_cap : NULL;
        pthread_mutex_unlock(&d->lock);
        if (h) memcpy(h, mem, size), mem = h;  // (the slot is the game's until it releases it: no lock needed)
    }
    memset(b, 0, sizeof *b);
    b->base = (uint64_t)(uintptr_t)mem;
    b->capacity = d->out_cap;
    b->size = (int32_t)d->out_size[i];
    c->x[0] = 0;
}

static void dec_release_output(Cpu *c) {
    Decoder *d = self_state(c);
    n_rel_out++;
    dec_release_index(c, d, (int)c->x[1]);
    c->x[0] = 0;
}

// Both destruction and a reboot release the host allocations. The HLE input/output buffers are separate:
// destruction returns them to the pool; a reboot discards the whole HLE heap after guest threads have stopped.
static void dec_free(Decoder *d) {
    if (d->ctx) avcodec_free_context(&d->ctx);
    for (int i = 0; i < d->npending; i++) av_frame_free(&d->pending[i]);
    d->npending = d->nready = 0;
    av_frame_free(&d->frame);
    av_packet_free(&d->pkt);
    if (d->sws) sws_freeContext(d->sws), d->sws = NULL;
    free(d->rgba), d->rgba = NULL;
}

static void dec_dtor(Cpu *c) {
    Decoder *d = self_state(c);
    if (!d) { c->x[0] = 0; return; }
    dec_stop(c);
    pthread_mutex_lock(&d->lock);
    dec_free(d);
    for (int i = 0; i < NIN; i++) buf_put(d->in_mem[i], d->in_cap + AV_INPUT_BUFFER_PADDING_SIZE), d->in_mem[i] = NULL;
    for (int i = 0; i < NOUT; i++) buf_put(d->out_mem[i], d->out_cap), d->out_mem[i] = NULL;
    buf_put(d->hand, d->out_cap * NHAND), d->hand = NULL;
    pthread_mutex_unlock(&d->lock);
    movie_track(1, d, false);  // (d itself stays: the game's object may still point at it)
    c->x[0] = 0;
}

// Reboot: close what a movie left open (decoder threads, the file), new vtables in the next boot's HLE heap.
RT_ON_RESET(movie_reset) {
    for (int i = 0; i < MAX_MOVIE_OBJS; i++) {
        Extractor *e = g_movie_objs[0][i];
        if (e && e->pkt) av_packet_free(&e->pkt);
        ex_close_fmt(e, false);
        Decoder *d = g_movie_objs[1][i];
        if (d) dec_free(d);
        g_movie_objs[0][i] = g_movie_objs[1][i] = NULL;
    }
    g_ex_vt = g_dec_vt = 0;
    g_ms_bounce = NULL;  // (lived in the previous boot's HLE heap; must reallocate on next boot)
    g_nbuf_pool = 0;     // (the HLE heap starts over)
    g_skip_held = false, g_skip_pressed_at = 0;
}

static void dec_get_counts(Cpu *c) {  // slot 14: (int*, int64*) queried after Configure
    if (c->x[1]) *(int32_t *)(uintptr_t)c->x[1] = 0;
    if (c->x[2]) *(int64_t *)(uintptr_t)c->x[2] = 0;
    c->x[0] = 0;
}

HLE_FUNC("_ZN5movie7DecoderC1ENS_11DecoderTypeENS_19DecoderOutputFormatENS_11DecoderModeEi", movie_decoder_ctor) {
    uint64_t vt = g_dec_vt;
    if (!vt) {
        HostFn f[19] = {dec_dtor, dec_dtor, dec_configure, dec_register_events, dec_get_output_format,
                        dec_start, dec_stop, ok, ok, dec_acquire_input, dec_get_input_buffer, dec_send_input,
                        dec_acquire_output, dec_get_output_buffer, dec_get_counts, dec_release_output, ok,
                        movie_log_slot, dec_get_output_buffer_format};
        vt = g_dec_vt = make_vtable(movie_slots(f, g_dec_real, g_dec_tr, 19), 19, "Decoder");
    }
    uint64_t *self = (uint64_t *)(uintptr_t)c->x[0];
    Decoder *d = calloc(1, sizeof *d);
    d->mode = (int)c->x[3];
    LOG("[movie] Decoder(type %u, output format %u, mode %u)\n", (unsigned)c->x[1], (unsigned)c->x[2], (unsigned)c->x[3]);
    movie_track(1, d, true);
    pthread_mutex_init(&d->lock, NULL);
    self[0] = vt;
    self[1] = (uint64_t)(uintptr_t)d;
}
