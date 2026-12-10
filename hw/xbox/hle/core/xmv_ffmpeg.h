/*
 * Native XMV/WMV2 decoder interface.
 *
 * Input is a complete, contiguous XMV file held by the caller for the
 * decoder's lifetime. Frames are returned as packed YUY2 for the existing
 * hakuX movie surface path. FFmpeg's XMV demuxer handles the container's
 * packet layout and WMV2 bitstream; no Xbox x86 decoder code is involved.
 */
#ifndef HW_XBOX_HLE_CORE_XMV_FFMPEG_H
#define HW_XBOX_HLE_CORE_XMV_FFMPEG_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct HleXmvFfmpeg HleXmvFfmpeg;

typedef struct HleXmvFfmpegInfo {
    uint32_t width;
    uint32_t height;
    uint32_t frame_rate_num;
    uint32_t frame_rate_den;
    int64_t duration_ms;
} HleXmvFfmpegInfo;

/* Returns 0 on success, or a negative AVERROR value. The caller retains
 * data unchanged and alive until hle_xmv_ffmpeg_close(). */
int hle_xmv_ffmpeg_open(const uint8_t *data, size_t size, HleXmvFfmpeg **out,
                        HleXmvFfmpegInfo *info);

/* Decodes the next frame to packed YUY2. Returns 1 for a frame, 0 at EOF,
 * or a negative AVERROR value. dst_pitch must be at least width * 2 and
 * dst_size must cover dst_pitch * height. pts_ms may be NULL. */
int hle_xmv_ffmpeg_next_yuy2(HleXmvFfmpeg *decoder, uint8_t *dst,
                             size_t dst_size, uint32_t dst_pitch,
                             int64_t *pts_ms);

void hle_xmv_ffmpeg_close(HleXmvFfmpeg *decoder);

/* KOTOR playback bridge. Takes ownership of owned_data on every return path.
 * The active player is selected by the XMV file opened by the title. */
int hle_xmv_ffmpeg_player_open(const char *path, uint8_t *owned_data, size_t size);
bool hle_xmv_ffmpeg_player_is_open(const char *path, size_t size);
void hle_xmv_ffmpeg_player_close(void);
int hle_xmv_ffmpeg_player_next_yuy2(uint32_t width, uint32_t height,
                                     uint8_t *dst, size_t dst_size,
                                     uint32_t dst_pitch, int64_t *pts_ms);
/* Queue one video-frame decode. Returns 1 when native playback is active,
 * 0 if no native frame could be produced yet. Decode runs on a worker thread. */
int hle_xmv_ffmpeg_player_decode_next(void);
/* Copy the latest native YUY2 frame for the display thread. */
bool hle_xmv_ffmpeg_player_copy_latest(uint8_t *dst, size_t dst_size,
                                        uint32_t *width, uint32_t *height,
                                        uint32_t *pitch);

#endif
