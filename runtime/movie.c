// Bink cinematic playback for the recompiled Diablo II.
//
// D2 opens its movies as a Win32 file handle positioned inside d2video.mpq / d2xvideo.mpq and hands
// that handle to BinkOpen. The real binkw32.dll is not recompiled, so this module reads the in-place
// BIK bytes from that handle, decodes them with FFmpeg (Bink 1), presents frames through glide's GL
// context and plays the soundtrack through the existing DirectSound SDL mixer. Playback is
// synchronous in BinkOpen: the guest video loop then drains our no-op Bink API without delay.
#include "native.h"
#include "win.h"
#include <SDL.h>
#include <unistd.h>
#include <libavformat/avformat.h>
#include <libavcodec/avcodec.h>
#include <libavutil/imgutils.h>
#include <libswscale/swscale.h>
#include <libswresample/swresample.h>

extern u32 host_handle_fd(u32 h);  // k32.c: the OS handle under a Win32 file handle
extern void glide_video_present(const u8* rgb, int w, int h);
extern void movie_audio_open(void);  // dsound.c: open the shared SDL mixer before D2 creates a buffer

#define MOV_MAX_AUDIO (128u * 1024 * 1024)  // ~12 min of 44.1 kHz stereo s16

static s16* g_pcm;          // decoded soundtrack, 44100 Hz stereo s16
static u32 g_pcm_frames, g_pcm_pos;
static volatile int g_playing;

// The DirectSound mixer pulls the soundtrack from here so video/audio share one clock and one SDL
// device. Returns the number of frames actually mixed at the current playback position.
u32 movie_mix(float* acc, u32 frames) {
    if (!g_playing || !g_pcm) return 0;
    u32 n = g_pcm_frames - g_pcm_pos;
    if (n > frames) n = frames;
    for (u32 i = 0; i < n; ++i) {
        acc[2 * i] += g_pcm[2 * (g_pcm_pos + i)] / 32768.f;
        acc[2 * i + 1] += g_pcm[2 * (g_pcm_pos + i) + 1] / 32768.f;
    }
    g_pcm_pos += n;
    return n;
}

// Memory-backed AVIO so FFmpeg reads the BIK straight out of a guest/handle buffer.
typedef struct { const u8* p; size_t pos, size; } MemIO;
static int mem_read(void* o, u8* b, int n) {
    MemIO* m = o;
    size_t left = m->size - m->pos;
    if ((size_t)n > left) n = (int)left;
    memcpy(b, m->p + m->pos, n);
    m->pos += n;
    return n ? n : AVERROR_EOF;
}
static int64_t mem_seek(void* o, int64_t off, int whence) {
    MemIO* m = o;
    if (whence == AVSEEK_SIZE) return m->size;
    if (whence == SEEK_SET) m->pos = (size_t)off;
    else if (whence == SEEK_CUR) m->pos = (size_t)((int64_t)m->pos + off);
    else m->pos = (size_t)((int64_t)m->size + off);
    return m->pos;
}

typedef struct { AVIOContext* pb; MemIO* io; } MemFmt;
static void mem_fmt_close(AVFormatContext** fmt);

// FFmpeg does not own a custom AVIOContext, so keep it in fmt->opaque and release it explicitly.
static AVFormatContext* mem_fmt_open(const u8* data, size_t size) {
    MemIO* io = calloc(1, sizeof *io);
    io->p = data; io->size = size;
    AVIOContext* pb = avio_alloc_context(av_malloc(32768), 32768, 0, io, mem_read, NULL, mem_seek);
    AVFormatContext* fmt = avformat_alloc_context();
    MemFmt* mf = calloc(1, sizeof *mf);
    mf->pb = pb; mf->io = io;
    fmt->pb = pb; fmt->flags |= AVFMT_FLAG_CUSTOM_IO; fmt->opaque = mf;
    if (avformat_open_input(&fmt, NULL, NULL, NULL) < 0) { mem_fmt_close(&fmt); return NULL; }
    avformat_find_stream_info(fmt, NULL);
    return fmt;
}

static void mem_fmt_close(AVFormatContext** fmt) {
    if (!*fmt) return;
    MemFmt* mf = (*fmt)->opaque;
    AVIOContext* pb = mf ? mf->pb : NULL;
    MemIO* io = mf ? mf->io : NULL;
    avformat_close_input(fmt);
    if (pb) avio_context_free(&pb);
    free(io); free(mf);
}

typedef struct {
    AVFormatContext* fmt;
    AVCodecContext* dec;
    AVFrame* frame;
    int vs;
    int finished;
} Vid;

static void vid_open(Vid* v, const u8* data, size_t size) {
    memset(v, 0, sizeof *v);
    AVFormatContext* fmt = mem_fmt_open(data, size);
    if (!fmt) return;
    for (unsigned i = 0; i < fmt->nb_streams; ++i)
        if (fmt->streams[i]->codecpar->codec_type == AVMEDIA_TYPE_VIDEO) { v->vs = i; break; }
    if (v->vs < 0) { mem_fmt_close(&fmt); return; }
    AVCodecParameters* par = fmt->streams[v->vs]->codecpar;
    const AVCodec* codec = avcodec_find_decoder(par->codec_id);
    if (!codec || !(v->dec = avcodec_alloc_context3(codec)) ||
        avcodec_parameters_to_context(v->dec, par) < 0 || avcodec_open2(v->dec, codec, NULL) < 0) {
        mem_fmt_close(&fmt); v->fmt = NULL; return;
    }
    v->frame = av_frame_alloc();
    v->fmt = fmt;
}

static int vid_next(Vid* v, u8** rgb, int* w, int* h, int* need) {
    *need = 0;
    if (v->finished) return 0;
    AVPacket* pkt = av_packet_alloc();
    while (av_read_frame(v->fmt, pkt) >= 0) {
        if (pkt->stream_index == v->vs) {
            avcodec_send_packet(v->dec, pkt);
            av_packet_free(&pkt);
            int r = avcodec_receive_frame(v->dec, v->frame);
            if (r == AVERROR(EAGAIN)) *need = 1;
            if (r == 0) {
                static struct SwsContext* sws;
                int ow = v->frame->width, oh = v->frame->height;
                sws = sws_getCachedContext(sws, ow, oh, v->frame->format, ow, oh, AV_PIX_FMT_RGB24, SWS_BILINEAR, NULL, NULL, NULL);
                int sz = av_image_get_buffer_size(AV_PIX_FMT_RGB24, ow, oh, 1);
                *rgb = realloc(*rgb, sz);
                u8* dst[4] = {*rgb}; int ds[4] = {ow * 3};
                sws_scale(sws, (const u8* const*)v->frame->data, v->frame->linesize, 0, oh, dst, ds);
                *w = ow; *h = oh;
                av_frame_unref(v->frame);
                return 1;
            }
            if (r < 0 && r != AVERROR(EAGAIN)) { v->finished = 1; return 0; }
        }
        av_packet_unref(pkt);
    }
    v->finished = 1;
    av_packet_free(&pkt);
    return 0;
}

// Decode the whole soundtrack to 44100 Hz stereo s16; the Bink demuxer keeps audio in one stream.
static int audio_open_stream(const u8* data, size_t size, AVFormatContext** fmt, AVCodecContext** dec, int* as) {
    *as = -1;
    *fmt = mem_fmt_open(data, size);
    if (!*fmt) return 0;
    for (unsigned i = 0; i < (*fmt)->nb_streams; ++i)
        if ((*fmt)->streams[i]->codecpar->codec_type == AVMEDIA_TYPE_AUDIO) { *as = i; break; }
    if (*as < 0) { mem_fmt_close(fmt); return 0; }
    AVCodecParameters* par = (*fmt)->streams[*as]->codecpar;
    const AVCodec* codec = avcodec_find_decoder(par->codec_id);
    if (!codec) { mem_fmt_close(fmt); return 0; }
    *dec = avcodec_alloc_context3(codec);
    if (!*dec || avcodec_parameters_to_context(*dec, par) < 0 || avcodec_open2(*dec, codec, NULL) < 0) {
        mem_fmt_close(fmt); return 0;
    }
    return 1;
}

static void decode_audio(const u8* data, size_t size) {
    free(g_pcm); g_pcm = NULL; g_pcm_frames = g_pcm_pos = 0;
    AVFormatContext* fmt = NULL; AVCodecContext* dec = NULL; int as = -1;
    if (!audio_open_stream(data, size, &fmt, &dec, &as)) {
        LOG("movie: no audio stream");
        goto out;
    }
#if LIBSWRESAMPLE_VERSION_MAJOR >= 4
    int ch = dec->ch_layout.nb_channels;
#else
    int ch = dec->channels;
#endif
    if (ch <= 0) ch = 2;  // Bink audio is mono/stereo; the decoder normally fills this in
    LOG("movie: audio codec=%s rate=%d ch=%d fmt=%d", avcodec_get_name(dec->codec_id), dec->sample_rate, ch, dec->sample_fmt);
    SwrContext* swr = NULL;
#if LIBSWRESAMPLE_VERSION_MAJOR >= 4
    AVChannelLayout out_layout = AV_CHANNEL_LAYOUT_STEREO, in_layout;
    av_channel_layout_default(&in_layout, ch);
    swr_alloc_set_opts2(&swr, &out_layout, AV_SAMPLE_FMT_S16, 44100,
        &in_layout, dec->sample_fmt, dec->sample_rate, 0, NULL);
#else
    swr = swr_alloc_set_opts(NULL, AV_CH_LAYOUT_STEREO, AV_SAMPLE_FMT_S16, 44100,
        av_get_default_channel_layout(ch), dec->sample_fmt, dec->sample_rate, 0, NULL);
#endif
    int swr_ok = swr ? swr_init(swr) : -1;
    if (swr_ok < 0) { LOG("movie: resampler failed (swr=%p init=%d)", swr, swr_ok); goto out; }
    AVPacket* pkt = av_packet_alloc(); AVFrame* fr = av_frame_alloc();
    u32 cap = 0;
    while (av_read_frame(fmt, pkt) >= 0) {
        if (pkt->stream_index != as) { av_packet_unref(pkt); continue; }
        avcodec_send_packet(dec, pkt);
        av_packet_unref(pkt);
        for (;;) {
            int r = avcodec_receive_frame(dec, fr);
            if (r == AVERROR(EAGAIN) || r == AVERROR_EOF) break;
            if (r < 0) goto done;
            int n = swr_get_out_samples(swr, fr->nb_samples);
            u32 room = MOV_MAX_AUDIO / 4 - g_pcm_frames;
            if ((u32)n > room) n = (int)room;
            if (n <= 0) break;
            if (g_pcm_frames + (u32)n > cap) {
                u32 nc = cap ? cap * 2 : 1 << 18;
                while (nc < g_pcm_frames + (u32)n) nc *= 2;
                if (nc > MOV_MAX_AUDIO / 4) nc = MOV_MAX_AUDIO / 4;
                u8* grown = realloc(g_pcm, (size_t)nc * 4);
                if (!grown) break;
                g_pcm = (s16*)grown;
                cap = nc;
            }
            u8* out[1] = {(u8*)(g_pcm + (size_t)g_pcm_frames * 2)};
            int got = swr_convert(swr, out, n, (const u8* const*)fr->data, fr->nb_samples);
            if (got > 0) g_pcm_frames += got;
            av_frame_unref(fr);
        }
    }
done:
    av_frame_free(&fr); av_packet_free(&pkt); swr_free(&swr);
out:
    if (dec) avcodec_free_context(&dec);
    mem_fmt_close(&fmt);
    if (!g_pcm) { free(g_pcm); g_pcm = NULL; g_pcm_frames = 0; }
}

static int skip_pending(void) {
    SDL_Event e;
    SDL_PumpEvents();
    int n = SDL_PeepEvents(&e, 1, SDL_GETEVENT, SDL_FIRSTEVENT, SDL_LASTEVENT);
    while (n > 0) {
        if (e.type == SDL_QUIT || e.type == SDL_KEYDOWN || e.type == SDL_MOUSEBUTTONDOWN ||
            e.type == SDL_FINGERDOWN || e.type == SDL_CONTROLLERBUTTONDOWN) return 1;
        n = SDL_PeepEvents(&e, 1, SDL_GETEVENT, SDL_FIRSTEVENT, SDL_LASTEVENT);
    }
    return 0;
}

static u32 le32(const u8* p) { return p[0] | p[1] << 8 | p[2] << 16 | (u32)p[3] << 24; }

// Read the BIK from a Win32 handle: the file object's fd is positioned at the file's start inside
// the MPQ; the BIK header carries its own length, so read the header first, then the whole file.
static u8* read_bik(u32 h, size_t* out_size, u32* w, u32* hh, u32* frames) {
    int fd = (int)host_handle_fd(h);
    if (fd < 0) return NULL;
    u8 hdr[44];
    if (read(fd, hdr, sizeof hdr) != sizeof hdr || memcmp(hdr, "BIK", 3)) return NULL;
    size_t size = (size_t)le32(hdr + 4) + 8;
    if (size < sizeof hdr || size > 512u * 1024 * 1024) return NULL;
    *frames = le32(hdr + 8); *w = le32(hdr + 20); *hh = le32(hdr + 24);
    u8* buf = malloc(size);
    memcpy(buf, hdr, sizeof hdr);
    size_t got = sizeof hdr;
    while (got < size) {
        ssize_t r = read(fd, buf + got, size - got);
        if (r <= 0) break;
        got += r;
    }
    *out_size = got;
    return buf;
}

// BinkOpen returns a guest BINK-like struct; D2Glide reads +0 width, +4 height, +8 frames and
// +0xc current frame. Set current == frames so the game's drain loop exits after one turn.
u32 movie_play_handle(u32 h) {
    size_t size = 0;
    u32 w = 0, hh = 0, frames = 0;
    u8* data = read_bik(h, &size, &w, &hh, &frames);
    if (!data) { LOG("movie: cannot read BIK from handle %u", h); return 0; }
    movie_audio_open();  // the intro can run before D2's first DirectSound buffer exists
    decode_audio(data, size);
    LOG("movie: decoded %u audio frames (%.1fs)", g_pcm_frames, g_pcm_frames / 44100.0);
    Vid v;
    vid_open(&v, data, size);
    if (!v.fmt) { LOG("movie: cannot open video stream"); free(data); free(g_pcm); g_pcm = NULL; return 0; }
    AVRational fr = v.fmt->streams[v.vs]->avg_frame_rate;
    double fps = fr.den ? (double)fr.num / fr.den : 24.0;
    if (fps <= 0 || fps >= 1000) fps = 24.0;
    double frame_ms = 1000.0 / fps;
    double frame_dur = 44100.0 / fps;
    u32 max_ms = (u32)(frames * frame_ms) + 2000;
    g_pcm_pos = 0;
    g_playing = g_pcm_frames ? 1 : 0;
    u32 start = SDL_GetTicks();
    u8* rgb = NULL; int vw = 0, vh = 0, need = 0;
    int shown = -1;
    for (;;) {
        u32 elapsed = SDL_GetTicks() - start;
        int target = (int)(elapsed / frame_ms);
        while (shown < target) {
            u8* next = NULL; int nw = 0, nh = 0;
            if (!vid_next(&v, &next, &nw, &nh, &need)) break;
            free(rgb); rgb = next; vw = nw; vh = nh;
            ++shown;
        }
        if (rgb && shown >= 0) glide_video_present(rgb, vw, vh);
        if (skip_pending() || shown + 1 >= (int)frames || elapsed > max_ms) break;
        SDL_Delay(10);
    }
    g_playing = 0;
    LOG("movie: ended at frame %d/%u", shown + 1, frames);
    free(rgb);
    if (v.dec) avcodec_free_context(&v.dec);
    if (v.frame) av_frame_free(&v.frame);
    mem_fmt_close(&v.fmt);
    free(data);
    free(g_pcm); g_pcm = NULL; g_pcm_frames = g_pcm_pos = 0;
    u32 obj = gcalloc(64);
    wr32(obj, w); wr32(obj + 4, hh); wr32(obj + 8, frames); wr32(obj + 12, frames);
    LOG("movie: BIK %ux%u, %u frames", w, hh, frames);
    return obj;
}
