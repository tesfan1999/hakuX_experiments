/*
 * hakuX HLE — native XMV demux and WMV2 decode (FFmpeg).
 *
 * The kernel's ordinary file-open path supplies a complete in-memory XMV.
 * KOTOR's guarded LA-003 video-packet hook advances this decoder once per
 * video frame, then the HLE overlay consumes the packed YUY2 output. The
 * guest keeps XMV packet timing, file reads and audio decoding.
 *
 * FFmpeg components required: libavformat (xmv demuxer), libavcodec (wmv2
 * decoder), and libavutil. No filesystem or network protocol is needed:
 * FFmpeg reads the immutable in-memory copy through custom AVIO.
 */
#include "hw/xbox/hle/core/xmv_ffmpeg.h"

#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>

#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/avutil.h>
#include <libavutil/error.h>
#include <libavutil/mathematics.h>
#include <libavutil/imgutils.h>
#include <libavutil/mem.h>
#include <libavutil/pixfmt.h>

typedef struct XmvMemoryInput {
    const uint8_t *data;
    size_t size;
    size_t pos;
    bool eof;
} XmvMemoryInput;

struct HleXmvFfmpeg {
    XmvMemoryInput input;
    AVIOContext *io;
    AVFormatContext *format;
    AVCodecContext *codec;
    AVPacket *packet;
    AVFrame *frame;
    int video_stream;
    bool packet_pending;
    bool demux_eof;
    bool flush_sent;
};

static int xmv_memory_read(void *opaque, uint8_t *dst, int dst_size)
{
    XmvMemoryInput *in = opaque;
    if (!in || !dst || dst_size <= 0) {
        return AVERROR(EINVAL);
    }
    if (in->pos >= in->size) {
        in->eof = true;
        return AVERROR_EOF;
    }

    const size_t left = in->size - in->pos;
    const size_t n = left < (size_t)dst_size ? left : (size_t)dst_size;
    memcpy(dst, in->data + in->pos, n);
    in->pos += n;
    return (int)n;
}

static int64_t xmv_memory_seek(void *opaque, int64_t offset, int whence)
{
    XmvMemoryInput *in = opaque;
    if (!in) {
        return AVERROR(EINVAL);
    }
    if (whence & AVSEEK_SIZE) {
        return in->size > INT64_MAX ? AVERROR(EOVERFLOW) : (int64_t)in->size;
    }
    whence &= ~AVSEEK_FORCE;

    int64_t base;
    switch (whence) {
    case SEEK_SET:
        base = 0;
        break;
    case SEEK_CUR:
        base = in->pos > INT64_MAX ? INT64_MAX : (int64_t)in->pos;
        break;
    case SEEK_END:
        base = in->size > INT64_MAX ? INT64_MAX : (int64_t)in->size;
        break;
    default:
        return AVERROR(EINVAL);
    }

    if ((offset > 0 && base > INT64_MAX - offset) ||
        (offset < 0 && base < INT64_MIN - offset)) {
        return AVERROR(EINVAL);
    }
    const int64_t next = base + offset;
    if (next < 0 || (uint64_t)next > in->size) {
        return AVERROR(EINVAL);
    }
    in->pos = (size_t)next;
    in->eof = false;
    return next;
}

static void xmv_decoder_free(HleXmvFfmpeg *d)
{
    if (!d) {
        return;
    }
    av_packet_free(&d->packet);
    av_frame_free(&d->frame);
    avcodec_free_context(&d->codec);
    if (d->format) {
        avformat_close_input(&d->format);
    }
    if (d->io) {
        avio_context_free(&d->io);
    }
    free(d);
}

int hle_xmv_ffmpeg_open(const uint8_t *data, size_t size, HleXmvFfmpeg **out,
                        HleXmvFfmpegInfo *info)
{
    if (!out) {
        return AVERROR(EINVAL);
    }
    *out = NULL;
    if (!data || size < 48 || size > INT64_MAX) {
        return AVERROR(EINVAL);
    }

    HleXmvFfmpeg *d = calloc(1, sizeof(*d));
    if (!d) {
        return AVERROR(ENOMEM);
    }
    d->input.data = data;
    d->input.size = size;
    d->video_stream = -1;

    const AVInputFormat *xmv = av_find_input_format("xmv");
    if (!xmv) {
        xmv_decoder_free(d);
        return AVERROR_DEMUXER_NOT_FOUND;
    }

    const int io_buffer_size = 64 * 1024;
    uint8_t *io_buffer = av_malloc(io_buffer_size);
    if (!io_buffer) {
        xmv_decoder_free(d);
        return AVERROR(ENOMEM);
    }
    d->io = avio_alloc_context(io_buffer, io_buffer_size, 0, &d->input,
                               xmv_memory_read, NULL, xmv_memory_seek);
    if (!d->io) {
        av_free(io_buffer);
        xmv_decoder_free(d);
        return AVERROR(ENOMEM);
    }
    d->io->seekable = AVIO_SEEKABLE_NORMAL;

    d->format = avformat_alloc_context();
    if (!d->format) {
        xmv_decoder_free(d);
        return AVERROR(ENOMEM);
    }
    d->format->pb = d->io;
    d->format->flags |= AVFMT_FLAG_CUSTOM_IO;

    int ret = avformat_open_input(&d->format, NULL, xmv, NULL);
    if (ret < 0) {
        xmv_decoder_free(d);
        return ret;
    }

    d->packet = av_packet_alloc();
    d->frame = av_frame_alloc();
    if (!d->packet || !d->frame) {
        xmv_decoder_free(d);
        return AVERROR(ENOMEM);
    }

    /* The XMV demuxer creates its stream descriptions from the first packet
     * header, so read and retain the first video packet before opening WMV2. */
    for (;;) {
        ret = av_read_frame(d->format, d->packet);
        if (ret < 0) {
            xmv_decoder_free(d);
            return ret;
        }
        if (d->packet->stream_index >= 0 &&
            (unsigned)d->packet->stream_index < d->format->nb_streams &&
            d->format->streams[d->packet->stream_index]->codecpar->codec_type == AVMEDIA_TYPE_VIDEO) {
            d->video_stream = d->packet->stream_index;
            d->packet_pending = true;
            break;
        }
        av_packet_unref(d->packet);
    }

    AVStream *stream = d->format->streams[d->video_stream];
    const AVCodec *decoder = avcodec_find_decoder(stream->codecpar->codec_id);
    if (!decoder || stream->codecpar->codec_id != AV_CODEC_ID_WMV2) {
        xmv_decoder_free(d);
        return AVERROR_DECODER_NOT_FOUND;
    }

    d->codec = avcodec_alloc_context3(decoder);
    if (!d->codec) {
        xmv_decoder_free(d);
        return AVERROR(ENOMEM);
    }
    ret = avcodec_parameters_to_context(d->codec, stream->codecpar);
    if (ret < 0) {
        xmv_decoder_free(d);
        return ret;
    }
    d->codec->pkt_timebase = stream->time_base;
    d->codec->thread_count = 1;
    ret = avcodec_open2(d->codec, decoder, NULL);
    if (ret < 0) {
        xmv_decoder_free(d);
        return ret;
    }

    if (info) {
        memset(info, 0, sizeof(*info));
        info->width = (uint32_t)stream->codecpar->width;
        info->height = (uint32_t)stream->codecpar->height;
        AVRational rate = av_guess_frame_rate(d->format, stream, NULL);
        if (rate.num > 0 && rate.den > 0) {
            info->frame_rate_num = (uint32_t)rate.num;
            info->frame_rate_den = (uint32_t)rate.den;
        }
        if (stream->duration != AV_NOPTS_VALUE) {
            info->duration_ms = av_rescale_q(stream->duration, stream->time_base,
                                             (AVRational){1, 1000});
        }
    }

    *out = d;
    return 0;
}

static int xmv_copy_yuv420p_to_yuy2(const AVFrame *frame, uint8_t *dst,
                                    uint32_t pitch, size_t dst_size,
                                    int64_t *pts_ms, AVRational time_base)
{
    const uint32_t w = (uint32_t)frame->width;
    const uint32_t h = (uint32_t)frame->height;
    if (!w || !h || (w & 1u) || pitch < w * 2u ||
        (size_t)pitch > SIZE_MAX / h || dst_size < (size_t)pitch * h) {
        return AVERROR(EINVAL);
    }
    if (frame->format != AV_PIX_FMT_YUV420P &&
        frame->format != AV_PIX_FMT_YUVJ420P) {
        return AVERROR(ENOSYS);
    }
    if (!frame->data[0] || !frame->data[1] || !frame->data[2]) {
        return AVERROR_INVALIDDATA;
    }

    for (uint32_t y = 0; y < h; y++) {
        const uint8_t *src_y = frame->data[0] + (ptrdiff_t)y * frame->linesize[0];
        const uint8_t *src_u = frame->data[1] + (ptrdiff_t)(y >> 1) * frame->linesize[1];
        const uint8_t *src_v = frame->data[2] + (ptrdiff_t)(y >> 1) * frame->linesize[2];
        uint8_t *out = dst + (size_t)y * pitch;
        for (uint32_t x = 0; x < w; x += 2) {
            const uint32_t cx = x >> 1;
            out[x * 2u + 0] = src_y[x + 0];
            out[x * 2u + 1] = src_u[cx];
            out[x * 2u + 2] = src_y[x + 1];
            out[x * 2u + 3] = src_v[cx];
        }
    }

    if (pts_ms) {
        int64_t pts = frame->best_effort_timestamp;
        if (pts == AV_NOPTS_VALUE) {
            pts = frame->pts;
        }
        *pts_ms = pts == AV_NOPTS_VALUE
                      ? AV_NOPTS_VALUE
                      : av_rescale_q(pts, time_base, (AVRational){1, 1000});
    }
    return 0;
}

int hle_xmv_ffmpeg_next_yuy2(HleXmvFfmpeg *d, uint8_t *dst,
                             size_t dst_size, uint32_t dst_pitch,
                             int64_t *pts_ms)
{
    if (!d || !dst) {
        return AVERROR(EINVAL);
    }
    AVStream *stream = d->format->streams[d->video_stream];

    for (;;) {
        int ret = avcodec_receive_frame(d->codec, d->frame);
        if (ret == 0) {
            ret = xmv_copy_yuv420p_to_yuy2(d->frame, dst, dst_pitch, dst_size,
                                          pts_ms, stream->time_base);
            av_frame_unref(d->frame);
            return ret < 0 ? ret : 1;
        }
        if (ret == AVERROR_EOF) {
            return 0;
        }
        if (ret != AVERROR(EAGAIN)) {
            return ret;
        }

        if (d->demux_eof) {
            if (!d->flush_sent) {
                d->flush_sent = true;
                ret = avcodec_send_packet(d->codec, NULL);
                if (ret < 0 && ret != AVERROR_EOF) {
                    return ret;
                }
                continue;
            }
            return 0;
        }

        if (!d->packet_pending) {
            for (;;) {
                ret = av_read_frame(d->format, d->packet);
                if (ret >= 0) {
                    if (d->packet->stream_index == d->video_stream) {
                        d->packet_pending = true;
                        break;
                    }
                    av_packet_unref(d->packet); /* game audio remains on its existing path */
                    continue;
                }
                if (ret == AVERROR_EOF || (ret == AVERROR(EIO) && d->input.eof)) {
                    d->demux_eof = true;
                    break;
                }
                return ret;
            }
            if (d->demux_eof) {
                continue;
            }
        }

        ret = avcodec_send_packet(d->codec, d->packet);
        av_packet_unref(d->packet);
        d->packet_pending = false;
        if (ret < 0 && ret != AVERROR(EAGAIN)) {
            return ret;
        }
    }
}

void hle_xmv_ffmpeg_close(HleXmvFfmpeg *decoder)
{
    xmv_decoder_free(decoder);
}

/* One KOTOR movie is active at a time. The decoder has its own worker:
 * the vCPU only queues a frame request, and the render thread never waits for
 * WMV2 decode to finish. */
static pthread_mutex_t g_xmv_player_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_xmv_player_cond = PTHREAD_COND_INITIALIZER;
static pthread_mutex_t g_xmv_player_frame_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_t g_xmv_player_thread;
static bool g_xmv_player_thread_started;
static bool g_xmv_player_worker_stop;
static bool g_xmv_player_decode_requested;
static bool g_xmv_player_native_active;
static HleXmvFfmpeg *g_xmv_player;
static uint8_t *g_xmv_player_data;
static size_t g_xmv_player_size;
static char g_xmv_player_path[256];
static HleXmvFfmpegInfo g_xmv_player_info;
static uint64_t g_xmv_player_frames;
static bool g_xmv_player_eof;
static bool g_xmv_player_failed;

/* Worker-only decode target; display_frame is published under frame_mutex. */
static uint8_t *g_xmv_player_decode_frame;
static uint8_t *g_xmv_player_display_frame;
static size_t g_xmv_player_frame_size;
static uint32_t g_xmv_player_frame_pitch;
static bool g_xmv_player_frame_ready;

static void *xmv_player_worker(void *opaque)
{
    (void)opaque;
    for (;;) {
        pthread_mutex_lock(&g_xmv_player_mutex);
        while (!g_xmv_player_worker_stop && !g_xmv_player_decode_requested) {
            pthread_cond_wait(&g_xmv_player_cond, &g_xmv_player_mutex);
        }
        if (g_xmv_player_worker_stop) {
            pthread_mutex_unlock(&g_xmv_player_mutex);
            break;
        }

        /* A boolean pending request deliberately coalesces bursts: if the
         * decoder falls behind, it decodes the newest requested frame rather
         * than building an unbounded queue and increasing movie latency. */
        g_xmv_player_decode_requested = false;
        HleXmvFfmpeg *decoder = g_xmv_player;
        uint8_t *decode_frame = g_xmv_player_decode_frame;
        const size_t frame_size = g_xmv_player_frame_size;
        const uint32_t pitch = g_xmv_player_frame_pitch;
        pthread_mutex_unlock(&g_xmv_player_mutex);

        const int ret = decoder
                            ? hle_xmv_ffmpeg_next_yuy2(decoder, decode_frame, frame_size,
                                                       pitch, NULL)
                            : AVERROR(EINVAL);

        pthread_mutex_lock(&g_xmv_player_mutex);
        if (!g_xmv_player_worker_stop) {
            if (ret == 1) {
                pthread_mutex_lock(&g_xmv_player_frame_mutex);
                memcpy(g_xmv_player_display_frame, decode_frame, frame_size);
                g_xmv_player_frame_ready = true;
                pthread_mutex_unlock(&g_xmv_player_frame_mutex);
                g_xmv_player_frames++;
                g_xmv_player_native_active = true;
            } else if (ret == 0) {
                g_xmv_player_eof = true;
            } else {
                g_xmv_player_failed = true;
            }
        }
        pthread_cond_broadcast(&g_xmv_player_cond);
        const bool stop = g_xmv_player_worker_stop;
        pthread_mutex_unlock(&g_xmv_player_mutex);
        if (stop) {
            break;
        }
    }
    return NULL;
}

static void xmv_player_worker_stop(void)
{
    pthread_mutex_lock(&g_xmv_player_mutex);
    const bool join = g_xmv_player_thread_started;
    if (join) {
        g_xmv_player_worker_stop = true;
        pthread_cond_broadcast(&g_xmv_player_cond);
    }
    const pthread_t thread = g_xmv_player_thread;
    pthread_mutex_unlock(&g_xmv_player_mutex);

    if (join) {
        pthread_join(thread, NULL);
        pthread_mutex_lock(&g_xmv_player_mutex);
        g_xmv_player_thread_started = false;
        pthread_mutex_unlock(&g_xmv_player_mutex);
    }
}

void hle_xmv_ffmpeg_player_close(void)
{
    xmv_player_worker_stop();

    pthread_mutex_lock(&g_xmv_player_mutex);
    hle_xmv_ffmpeg_close(g_xmv_player);
    g_xmv_player = NULL;
    free(g_xmv_player_data);
    g_xmv_player_data = NULL;
    free(g_xmv_player_decode_frame);
    g_xmv_player_decode_frame = NULL;
    pthread_mutex_lock(&g_xmv_player_frame_mutex);
    free(g_xmv_player_display_frame);
    g_xmv_player_display_frame = NULL;
    g_xmv_player_frame_ready = false;
    pthread_mutex_unlock(&g_xmv_player_frame_mutex);

    g_xmv_player_size = 0;
    g_xmv_player_path[0] = '\0';
    memset(&g_xmv_player_info, 0, sizeof(g_xmv_player_info));
    g_xmv_player_frames = 0;
    g_xmv_player_eof = false;
    g_xmv_player_failed = false;
    g_xmv_player_native_active = false;
    g_xmv_player_worker_stop = false;
    g_xmv_player_decode_requested = false;
    g_xmv_player_frame_size = 0;
    g_xmv_player_frame_pitch = 0;
    pthread_mutex_unlock(&g_xmv_player_mutex);
}

bool hle_xmv_ffmpeg_player_is_open(const char *path, size_t size)
{
    if (!path || !path[0]) {
        return false;
    }
    pthread_mutex_lock(&g_xmv_player_mutex);
    const bool open = g_xmv_player && !g_xmv_player_eof && !g_xmv_player_failed &&
                      g_xmv_player_size == size && !strcmp(g_xmv_player_path, path);
    pthread_mutex_unlock(&g_xmv_player_mutex);
    return open;
}

int hle_xmv_ffmpeg_player_open(const char *path, uint8_t *owned_data, size_t size)
{
    if (!owned_data || !size || !path || !path[0]) {
        free(owned_data);
        return AVERROR(EINVAL);
    }

    pthread_mutex_lock(&g_xmv_player_mutex);
    const bool duplicate = g_xmv_player && !g_xmv_player_eof && !g_xmv_player_failed &&
                           g_xmv_player_size == size && !strcmp(g_xmv_player_path, path);
    pthread_mutex_unlock(&g_xmv_player_mutex);
    if (duplicate) {
        free(owned_data);
        return 0;
    }

    hle_xmv_ffmpeg_player_close();

    HleXmvFfmpeg *decoder = NULL;
    HleXmvFfmpegInfo info;
    memset(&info, 0, sizeof(info));
    const int ret = hle_xmv_ffmpeg_open(owned_data, size, &decoder, &info);
    if (ret < 0) {
        free(owned_data);
        return ret;
    }

    const uint64_t pitch64 = (uint64_t)info.width * 2u;
    const uint64_t frame_bytes64 = pitch64 * info.height;
    if (!info.width || !info.height || (info.width & 1u) ||
        pitch64 > UINT32_MAX || frame_bytes64 > SIZE_MAX || frame_bytes64 > (64u << 20)) {
        hle_xmv_ffmpeg_close(decoder);
        free(owned_data);
        return AVERROR(EINVAL);
    }

    uint8_t *decode_frame = malloc((size_t)frame_bytes64);
    uint8_t *display_frame = malloc((size_t)frame_bytes64);
    if (!decode_frame || !display_frame) {
        free(decode_frame);
        free(display_frame);
        hle_xmv_ffmpeg_close(decoder);
        free(owned_data);
        return AVERROR(ENOMEM);
    }

    pthread_mutex_lock(&g_xmv_player_mutex);
    g_xmv_player = decoder;
    g_xmv_player_data = owned_data;
    g_xmv_player_size = size;
    snprintf(g_xmv_player_path, sizeof(g_xmv_player_path), "%s", path);
    g_xmv_player_info = info;
    g_xmv_player_decode_frame = decode_frame;
    g_xmv_player_frame_size = (size_t)frame_bytes64;
    g_xmv_player_frame_pitch = (uint32_t)pitch64;
    g_xmv_player_frames = 0;
    g_xmv_player_eof = false;
    g_xmv_player_failed = false;
    g_xmv_player_native_active = false;
    g_xmv_player_worker_stop = false;
    g_xmv_player_decode_requested = false;

    pthread_mutex_lock(&g_xmv_player_frame_mutex);
    g_xmv_player_display_frame = display_frame;
    g_xmv_player_frame_ready = false;
    pthread_mutex_unlock(&g_xmv_player_frame_mutex);

    const int thread_ret = pthread_create(&g_xmv_player_thread, NULL, xmv_player_worker, NULL);
    if (thread_ret != 0) {
        g_xmv_player = NULL;
        g_xmv_player_data = NULL;
        g_xmv_player_decode_frame = NULL;
        g_xmv_player_frame_size = 0;
        g_xmv_player_frame_pitch = 0;
        pthread_mutex_lock(&g_xmv_player_frame_mutex);
        g_xmv_player_display_frame = NULL;
        pthread_mutex_unlock(&g_xmv_player_frame_mutex);
        pthread_mutex_unlock(&g_xmv_player_mutex);
        free(decode_frame);
        free(display_frame);
        hle_xmv_ffmpeg_close(decoder);
        free(owned_data);
        return AVERROR(ENOMEM);
    }
    g_xmv_player_thread_started = true;
    pthread_mutex_unlock(&g_xmv_player_mutex);
    return 0;
}

/* Queue a decode request without doing WMV2 work on the vCPU. The first call
 * waits only for the first frame, so the renderer never substitutes an
 * uninitialized native buffer. Later calls are nonblocking; if decoding
 * falls behind, the most recently completed frame remains on screen. */
int hle_xmv_ffmpeg_player_decode_next(void)
{
    pthread_mutex_lock(&g_xmv_player_mutex);
    if (!g_xmv_player || !g_xmv_player_thread_started) {
        pthread_mutex_unlock(&g_xmv_player_mutex);
        return 0;
    }

    if (!g_xmv_player_eof && !g_xmv_player_failed) {
        g_xmv_player_decode_requested = true;
        pthread_cond_signal(&g_xmv_player_cond);
    }

    while (!g_xmv_player_native_active && !g_xmv_player_failed &&
           !g_xmv_player_eof && !g_xmv_player_worker_stop) {
        pthread_cond_wait(&g_xmv_player_cond, &g_xmv_player_mutex);
    }

    const bool active = g_xmv_player_native_active;
    pthread_mutex_unlock(&g_xmv_player_mutex);
    return active ? 1 : 0;
}

/* Copy a published frame under a short lock. This lock is never held by the
 * decoder while it is parsing packets or reconstructing macroblocks. */
bool hle_xmv_ffmpeg_player_copy_latest(uint8_t *dst, size_t dst_size,
                                        uint32_t *width, uint32_t *height,
                                        uint32_t *pitch)
{
    if (!dst || !width || !height || !pitch) {
        return false;
    }

    pthread_mutex_lock(&g_xmv_player_frame_mutex);
    const bool ready = g_xmv_player_frame_ready && g_xmv_player_display_frame &&
                       g_xmv_player_frame_size <= dst_size;
    if (ready) {
        memcpy(dst, g_xmv_player_display_frame, g_xmv_player_frame_size);
        *width = g_xmv_player_info.width;
        *height = g_xmv_player_info.height;
        *pitch = g_xmv_player_frame_pitch;
    }
    pthread_mutex_unlock(&g_xmv_player_frame_mutex);
    return ready;
}
