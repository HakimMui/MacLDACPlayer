#include "audio_decoder.h"

#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <math.h>
#include <pthread.h>
#include <unistd.h>

#include <libavformat/avformat.h>
#include <libavcodec/avcodec.h>
#include <libavutil/opt.h>
#include <libavutil/channel_layout.h>
#include <libavutil/dict.h>
#include <libswresample/swresample.h>

#define BYTES_PER_STEREO_S32_FRAME 8u // 2 channels * 4 bytes (int32_t)
#define RINGBUF_MASK (AUDIO_RINGBUF_CAPACITY - 1u)

typedef struct {
    uint8_t *buf;
    _Atomic uint32_t write_pos;
    _Atomic uint32_t read_pos;
} spsc_ringbuf_t;

static spsc_ringbuf_t g_rb = {0};

static pthread_mutex_t g_ctrl_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_ctrl_cond  = PTHREAD_COND_INITIALIZER;
static pthread_t       g_decode_thread;
static bool            g_thread_running = false;
static bool            g_initialized    = false;

static AVFormatContext *g_fmt_ctx   = NULL;
static AVCodecContext  *g_codec_ctx = NULL;
static SwrContext      *g_swr_ctx   = NULL;
static int              g_audio_stream_idx = -1;

static track_metadata_t g_meta = {0};
static _Atomic bool     g_eof  = false;
static _Atomic bool     g_file_loaded = false;
static _Atomic bool     g_seek_requested = false;
static _Atomic uint64_t g_seek_target_ms = 0;
static _Atomic uint64_t g_frames_consumed = 0;
static _Atomic uint32_t g_output_sample_rate = 96000;
static _Atomic uint8_t  g_bit_depth = 24;

// Instant consumer-side volume, mute & 6-band biquad EQ (unity/flat = bit-perfect bypass)
static _Atomic float    g_volume_gain = 1.0f;
static _Atomic bool     g_muted = false;

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

typedef struct {
    double b0, b1, b2, a1, a2;
    double z1[2], z2[2]; // stereo state
    bool   active;
} biquad_band_t;

static biquad_band_t   g_eq_bands[6];
static sony_eq_t       g_eq_params = {0};
static uint32_t        g_eq_sr = 0;
static _Atomic bool    g_eq_any_active = false;
static pthread_mutex_t g_eq_mutex = PTHREAD_MUTEX_INITIALIZER;

static void biquad_calc_peaking(biquad_band_t *b, double fs, double f0, double q, double gain_db) {
    if (fabs(gain_db) < 0.05 || fs <= 0.0 || f0 >= fs * 0.48) {
        b->active = false;
        return;
    }
    double A = pow(10.0, gain_db / 40.0);
    double w0 = 2.0 * M_PI * f0 / fs;
    double sn = sin(w0), cs = cos(w0);
    double alpha = sn / (2.0 * q);
    double a0 = 1.0 + alpha / A;
    b->b0 = (1.0 + alpha * A) / a0;
    b->b1 = (-2.0 * cs) / a0;
    b->b2 = (1.0 - alpha * A) / a0;
    b->a1 = (-2.0 * cs) / a0;
    b->a2 = (1.0 - alpha / A) / a0;
    b->active = true;
}

static void biquad_calc_lowshelf(biquad_band_t *b, double fs, double f0, double q, double gain_db) {
    if (fabs(gain_db) < 0.05 || fs <= 0.0) {
        b->active = false;
        return;
    }
    double A = pow(10.0, gain_db / 40.0);
    double w0 = 2.0 * M_PI * f0 / fs;
    double sn = sin(w0), cs = cos(w0);
    double alpha = sn / (2.0 * q);
    double two_sqrtA_alpha = 2.0 * sqrt(A) * alpha;
    double a0 = (A + 1.0) + (A - 1.0) * cs + two_sqrtA_alpha;
    b->b0 = (A * ((A + 1.0) - (A - 1.0) * cs + two_sqrtA_alpha)) / a0;
    b->b1 = (2.0 * A * ((A - 1.0) - (A + 1.0) * cs)) / a0;
    b->b2 = (A * ((A + 1.0) - (A - 1.0) * cs - two_sqrtA_alpha)) / a0;
    b->a1 = (-2.0 * ((A - 1.0) + (A + 1.0) * cs)) / a0;
    b->a2 = ((A + 1.0) + (A - 1.0) * cs - two_sqrtA_alpha) / a0;
    b->active = true;
}

static void biquad_calc_highshelf(biquad_band_t *b, double fs, double f0, double q, double gain_db) {
    if (fabs(gain_db) < 0.05 || fs <= 0.0 || f0 >= fs * 0.48) {
        b->active = false;
        return;
    }
    double A = pow(10.0, gain_db / 40.0);
    double w0 = 2.0 * M_PI * f0 / fs;
    double sn = sin(w0), cs = cos(w0);
    double alpha = sn / (2.0 * q);
    double two_sqrtA_alpha = 2.0 * sqrt(A) * alpha;
    double a0 = (A + 1.0) - (A - 1.0) * cs + two_sqrtA_alpha;
    b->b0 = (A * ((A + 1.0) + (A - 1.0) * cs + two_sqrtA_alpha)) / a0;
    b->b1 = (-2.0 * A * ((A - 1.0) + (A + 1.0) * cs)) / a0;
    b->b2 = (A * ((A + 1.0) + (A - 1.0) * cs - two_sqrtA_alpha)) / a0;
    b->a1 = (2.0 * ((A - 1.0) - (A + 1.0) * cs)) / a0;
    b->a2 = ((A + 1.0) - (A - 1.0) * cs - two_sqrtA_alpha) / a0;
    b->active = true;
}

static void rebuild_eq_filters_locked(uint32_t fs) {
    double sr = (double)(fs > 0 ? fs : 96000u);
    biquad_calc_lowshelf(&g_eq_bands[0],  sr, 75.0,    0.707, (double)g_eq_params.clear_bass);
    biquad_calc_peaking(&g_eq_bands[1],   sr, 400.0,   1.0,   (double)g_eq_params.band_400hz);
    biquad_calc_peaking(&g_eq_bands[2],   sr, 1000.0,  1.0,   (double)g_eq_params.band_1khz);
    biquad_calc_peaking(&g_eq_bands[3],   sr, 2500.0,  1.0,   (double)g_eq_params.band_2_5khz);
    biquad_calc_peaking(&g_eq_bands[4],   sr, 6300.0,  1.0,   (double)g_eq_params.band_6_3khz);
    biquad_calc_highshelf(&g_eq_bands[5], sr, 14000.0, 0.707, (double)g_eq_params.band_16khz);
    g_eq_sr = fs;

    bool any = false;
    for (int i = 0; i < 6; i++) {
        if (g_eq_bands[i].active) { any = true; break; }
    }
    atomic_store_explicit(&g_eq_any_active, any, memory_order_release);
}

// Live System Audio (CoreAudio Process Tap / Virtual Driver) state
static _Atomic bool     g_live_mode = false;
static _Atomic bool     g_live_priming = false;
static _Atomic bool     g_live_direct_passthrough = false;
static SwrContext      *g_live_swr_ctx = NULL;
static uint8_t         *g_live_out_buf = NULL;
static uint32_t         g_live_out_buf_cap = 0;
static uint32_t         g_live_in_sr = 48000;
static pthread_mutex_t  g_live_mutex = PTHREAD_MUTEX_INITIALIZER;

static inline uint32_t rb_used_bytes(void) {
    uint32_t w = atomic_load_explicit(&g_rb.write_pos, memory_order_acquire);
    uint32_t r = atomic_load_explicit(&g_rb.read_pos, memory_order_acquire);
    return w - r;
}

static inline uint32_t rb_free_bytes(void) {
    return AUDIO_RINGBUF_CAPACITY - rb_used_bytes();
}

static void rb_reset(void) {
    atomic_store_explicit(&g_rb.write_pos, 0, memory_order_release);
    atomic_store_explicit(&g_rb.read_pos, 0, memory_order_release);
}

static uint32_t rb_write(const uint8_t *src, uint32_t len) {
    uint32_t free_b = rb_free_bytes();
    if (len > free_b) len = free_b;
    if (len == 0) return 0;

    uint32_t w = atomic_load_explicit(&g_rb.write_pos, memory_order_relaxed);
    uint32_t idx = w & RINGBUF_MASK;
    uint32_t first = AUDIO_RINGBUF_CAPACITY - idx;
    if (first > len) first = len;

    memcpy(g_rb.buf + idx, src, first);
    if (len > first) {
        memcpy(g_rb.buf, src + first, len - first);
    }
    atomic_store_explicit(&g_rb.write_pos, w + len, memory_order_release);
    return len;
}

static uint32_t rb_read(uint8_t *dst, uint32_t len) {
    uint32_t used = rb_used_bytes();
    if (len > used) len = used;
    if (len == 0) return 0;

    uint32_t r = atomic_load_explicit(&g_rb.read_pos, memory_order_relaxed);
    uint32_t idx = r & RINGBUF_MASK;
    uint32_t first = AUDIO_RINGBUF_CAPACITY - idx;
    if (first > len) first = len;

    memcpy(dst, g_rb.buf + idx, first);
    if (len > first) {
        memcpy(dst + first, g_rb.buf, len - first);
    }
    atomic_store_explicit(&g_rb.read_pos, r + len, memory_order_release);
    return len;
}

static uint32_t choose_ldac_sample_rate(uint32_t src_rate, bool force_96k) {
    if (force_96k) return 96000;
    switch (src_rate) {
        case 44100:
        case 48000:
        case 88200:
        case 96000:
            return src_rate;
        case 176400:
        case 352800:  // DSD64 (2.8224 MHz / 8)
        case 705600:  // DSD128 (5.6448 MHz / 8)
        case 1411200: // DSD256 (11.2896 MHz / 8)
            return 88200;
        case 192000:
        case 384000:
        case 768000:
            return 96000;
        default:
            return (src_rate % 11025 == 0) ? 44100 : 48000;
    }
}

static void close_ffmpeg_locked(void) {
    if (g_swr_ctx) {
        swr_free(&g_swr_ctx);
        g_swr_ctx = NULL;
    }
    if (g_codec_ctx) {
        avcodec_free_context(&g_codec_ctx);
        g_codec_ctx = NULL;
    }
    if (g_fmt_ctx) {
        avformat_close_input(&g_fmt_ctx);
        g_fmt_ctx = NULL;
    }
    g_audio_stream_idx = -1;
    atomic_store(&g_file_loaded, false);
}

static void *decoder_thread_func(void *arg) {
    (void)arg;
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INITIATED, 0);
    AVPacket *pkt = av_packet_alloc();
    AVFrame  *frame = av_frame_alloc();
    uint8_t  *out_buf = NULL;
    int       out_buf_cap = 0;

    while (true) {
        pthread_mutex_lock(&g_ctrl_mutex);
        while (g_thread_running && (!atomic_load(&g_file_loaded) || atomic_load(&g_eof))) {
            if (atomic_load(&g_seek_requested)) break;
            pthread_cond_wait(&g_ctrl_cond, &g_ctrl_mutex);
        }
        if (!g_thread_running) {
            pthread_mutex_unlock(&g_ctrl_mutex);
            break;
        }

        // Handle pending seek
        if (atomic_exchange(&g_seek_requested, false) && g_fmt_ctx && g_audio_stream_idx >= 0) {
            uint64_t target_ms = atomic_load(&g_seek_target_ms);
            AVStream *st = g_fmt_ctx->streams[g_audio_stream_idx];
            int64_t ts = av_rescale_q((int64_t)target_ms, (AVRational){1, 1000}, st->time_base);
            av_seek_frame(g_fmt_ctx, g_audio_stream_idx, ts, AVSEEK_FLAG_BACKWARD);
            avcodec_flush_buffers(g_codec_ctx);
            rb_reset();
            uint32_t sr = atomic_load(&g_output_sample_rate);
            atomic_store(&g_frames_consumed, (target_ms * sr) / 1000);
            atomic_store(&g_eof, false);
        }

        // Throttle producer if ringbuffer is >85% full
        if (rb_free_bytes() < (AUDIO_RINGBUF_CAPACITY / 8)) {
            pthread_mutex_unlock(&g_ctrl_mutex);
            usleep(5000); // 5ms
            continue;
        }

        if (!g_fmt_ctx || !g_codec_ctx || !g_swr_ctx) {
            pthread_mutex_unlock(&g_ctrl_mutex);
            usleep(5000);
            continue;
        }

        int ret = av_read_frame(g_fmt_ctx, pkt);
        if (ret < 0) {
            if (ret != AVERROR(EAGAIN)) {
                // Drain remaining frames from decoder on EOF or stream end
                avcodec_send_packet(g_codec_ctx, NULL);
                uint32_t out_sr_eof = atomic_load(&g_output_sample_rate);
                while (avcodec_receive_frame(g_codec_ctx, frame) >= 0) {
                    int max_out = (int)av_rescale_rnd(
                        swr_get_delay(g_swr_ctx, g_codec_ctx->sample_rate) + frame->nb_samples,
                        out_sr_eof, g_codec_ctx->sample_rate, AV_ROUND_UP);
                    int needed = max_out * (int)BYTES_PER_STEREO_S32_FRAME;
                    if (needed > out_buf_cap) {
                        uint8_t *nb = realloc(out_buf, (size_t)needed);
                        if (nb) { out_buf = nb; out_buf_cap = needed; }
                    }
                    if (out_buf) {
                        uint8_t *out_p[1] = { out_buf };
                        int conv = swr_convert(g_swr_ctx, out_p, max_out,
                                               (const uint8_t **)frame->extended_data, frame->nb_samples);
                        if (conv > 0) {
                            rb_write(out_buf, (uint32_t)conv * BYTES_PER_STEREO_S32_FRAME);
                        }
                    }
                    av_frame_unref(frame);
                }
                atomic_store(&g_eof, true);
            }
            pthread_mutex_unlock(&g_ctrl_mutex);
            continue;
        }

        if (pkt->stream_index != g_audio_stream_idx) {
            av_packet_unref(pkt);
            pthread_mutex_unlock(&g_ctrl_mutex);
            continue;
        }

        ret = avcodec_send_packet(g_codec_ctx, pkt);
        av_packet_unref(pkt);
        if (ret < 0) {
            pthread_mutex_unlock(&g_ctrl_mutex);
            continue;
        }

        uint32_t out_sr = atomic_load(&g_output_sample_rate);
        while (ret >= 0) {
            ret = avcodec_receive_frame(g_codec_ctx, frame);
            if (ret == AVERROR(EAGAIN) || ret == AVERROR_EOF) {
                break;
            }
            if (ret < 0) break;

            int max_out_samples = (int)av_rescale_rnd(
                swr_get_delay(g_swr_ctx, g_codec_ctx->sample_rate) + frame->nb_samples,
                out_sr, g_codec_ctx->sample_rate, AV_ROUND_UP);

            int needed_bytes = max_out_samples * (int)BYTES_PER_STEREO_S32_FRAME;
            if (needed_bytes > out_buf_cap) {
                uint8_t *new_buf = realloc(out_buf, (size_t)needed_bytes);
                if (!new_buf) break;
                out_buf = new_buf;
                out_buf_cap = needed_bytes;
            }

            uint8_t *out_planes[1] = { out_buf };
            int converted = swr_convert(g_swr_ctx, out_planes, max_out_samples,
                                        (const uint8_t **)frame->extended_data, frame->nb_samples);
            if (converted > 0) {
                uint32_t bytes_to_write = (uint32_t)converted * BYTES_PER_STEREO_S32_FRAME;
                uint32_t written_total = 0;
                while (written_total < bytes_to_write && g_thread_running && !atomic_load(&g_seek_requested)) {
                    uint32_t w = rb_write(out_buf + written_total, bytes_to_write - written_total);
                    written_total += w;
                    if (written_total < bytes_to_write) {
                        pthread_mutex_unlock(&g_ctrl_mutex);
                        usleep(2000);
                        pthread_mutex_lock(&g_ctrl_mutex);
                        if (!atomic_load(&g_file_loaded)) break;
                    }
                }
            }
            av_frame_unref(frame);
        }

        pthread_mutex_unlock(&g_ctrl_mutex);
    }

    free(out_buf);
    av_frame_free(&frame);
    av_packet_free(&pkt);
    return NULL;
}

bool audio_decoder_init(void) {
    if (g_initialized) return true;

    g_rb.buf = (uint8_t *)calloc(1, AUDIO_RINGBUF_CAPACITY);
    if (!g_rb.buf) return false;
    rb_reset();

    g_thread_running = true;
    if (pthread_create(&g_decode_thread, NULL, decoder_thread_func, NULL) != 0) {
        free(g_rb.buf);
        g_rb.buf = NULL;
        g_thread_running = false;
        return false;
    }

    g_initialized = true;
    return true;
}

void audio_decoder_shutdown(void) {
    if (!g_initialized) return;

    pthread_mutex_lock(&g_ctrl_mutex);
    g_thread_running = false;
    close_ffmpeg_locked();
    pthread_cond_broadcast(&g_ctrl_cond);
    pthread_mutex_unlock(&g_ctrl_mutex);

    pthread_join(g_decode_thread, NULL);
    if (g_live_swr_ctx) {
        swr_free(&g_live_swr_ctx);
        g_live_swr_ctx = NULL;
    }
    free(g_live_out_buf);
    g_live_out_buf = NULL;
    g_live_out_buf_cap = 0;
    atomic_store(&g_live_mode, false);

    free(g_rb.buf);
    g_rb.buf = NULL;
    g_initialized = false;
}

static void extract_tag(AVDictionary *dict, const char *key, char *dst, size_t dst_sz) {
    AVDictionaryEntry *tag = av_dict_get(dict, key, NULL, 0);
    if (tag && tag->value) {
        snprintf(dst, dst_sz, "%s", tag->value);
    }
}

bool audio_decoder_load(const char *file_path, bool force_96k, uint32_t target_sample_rate) {
    if (!g_initialized || !file_path) return false;

    // Exit live mode if active
    audio_decoder_live_stop();

    pthread_mutex_lock(&g_ctrl_mutex);
    close_ffmpeg_locked();
    rb_reset();
    atomic_store(&g_eof, false);
    atomic_store(&g_seek_requested, false);
    atomic_store(&g_frames_consumed, 0);
    memset(&g_meta, 0, sizeof(g_meta));

    if (avformat_open_input(&g_fmt_ctx, file_path, NULL, NULL) < 0) {
        fprintf(stderr, "[audio_decoder] Failed to open: %s\n", file_path);
        pthread_mutex_unlock(&g_ctrl_mutex);
        return false;
    }

    if (avformat_find_stream_info(g_fmt_ctx, NULL) < 0) {
        fprintf(stderr, "[audio_decoder] Failed to read stream info: %s\n", file_path);
        close_ffmpeg_locked();
        pthread_mutex_unlock(&g_ctrl_mutex);
        return false;
    }

    const AVCodec *codec = NULL;
    g_audio_stream_idx = av_find_best_stream(g_fmt_ctx, AVMEDIA_TYPE_AUDIO, -1, -1, &codec, 0);
    if (g_audio_stream_idx < 0 || !codec) {
        fprintf(stderr, "[audio_decoder] No audio stream found in: %s\n", file_path);
        close_ffmpeg_locked();
        pthread_mutex_unlock(&g_ctrl_mutex);
        return false;
    }

    AVStream *st = g_fmt_ctx->streams[g_audio_stream_idx];
    g_codec_ctx = avcodec_alloc_context3(codec);
    if (!g_codec_ctx || avcodec_parameters_to_context(g_codec_ctx, st->codecpar) < 0 ||
        avcodec_open2(g_codec_ctx, codec, NULL) < 0) {
        fprintf(stderr, "[audio_decoder] Failed to open codec: %s\n", codec->name);
        close_ffmpeg_locked();
        pthread_mutex_unlock(&g_ctrl_mutex);
        return false;
    }

    uint32_t src_sr = (uint32_t)g_codec_ctx->sample_rate;
    uint32_t out_sr = (target_sample_rate > 0)
                          ? target_sample_rate
                          : choose_ldac_sample_rate(src_sr, force_96k);
    atomic_store(&g_output_sample_rate, out_sr);

    int bits = g_codec_ctx->bits_per_raw_sample;
    bool is_dsd = (codec->id == AV_CODEC_ID_DSD_LSBF ||
                   codec->id == AV_CODEC_ID_DSD_MSBF ||
                   codec->id == AV_CODEC_ID_DSD_LSBF_PLANAR ||
                   codec->id == AV_CODEC_ID_DSD_MSBF_PLANAR ||
                   codec->id == AV_CODEC_ID_DST);
    bool is_lossy = (codec->id == AV_CODEC_ID_MP3 ||
                     codec->id == AV_CODEC_ID_AAC ||
                     codec->id == AV_CODEC_ID_OPUS ||
                     codec->id == AV_CODEC_ID_VORBIS ||
                     codec->id == AV_CODEC_ID_AC3 ||
                     codec->id == AV_CODEC_ID_EAC3);
    if (is_dsd) {
        bits = 24; // Decoded DSD -> 24-bit Hi-Res PCM for LDAC
    } else if (is_lossy) {
        bits = 16; // Lossy codecs decode to FLTP (32-bit float); report true 16-bit equivalent
    } else {
        if (bits <= 0) bits = av_get_bytes_per_sample(g_codec_ctx->sample_fmt) * 8;
        if (bits > 24) bits = 24;
        if (bits <= 0) bits = 16;
    }
    atomic_store(&g_bit_depth, (uint8_t)bits);

    AVChannelLayout out_ch_layout = AV_CHANNEL_LAYOUT_STEREO;
    AVChannelLayout in_ch_layout = g_codec_ctx->ch_layout;
    if (in_ch_layout.nb_channels == 0) {
        av_channel_layout_default(&in_ch_layout, 2);
    }

    int swr_rc = swr_alloc_set_opts2(
        &g_swr_ctx,
        &out_ch_layout, AV_SAMPLE_FMT_S32, (int)out_sr,
        &in_ch_layout, g_codec_ctx->sample_fmt, g_codec_ctx->sample_rate,
        0, NULL);
    if (swr_rc < 0 || !g_swr_ctx || swr_init(g_swr_ctx) < 0) {
        fprintf(stderr, "[audio_decoder] Failed to initialize libswresample\n");
        close_ffmpeg_locked();
        pthread_mutex_unlock(&g_ctrl_mutex);
        return false;
    }

    // Populate metadata
    const char *base = strrchr(file_path, '/');
    snprintf(g_meta.title, sizeof(g_meta.title), "%s", base ? base + 1 : file_path);
    snprintf(g_meta.artist, sizeof(g_meta.artist), "Unknown Artist");
    snprintf(g_meta.album, sizeof(g_meta.album), "Unknown Album");
    extract_tag(g_fmt_ctx->metadata, "title", g_meta.title, sizeof(g_meta.title));
    extract_tag(g_fmt_ctx->metadata, "artist", g_meta.artist, sizeof(g_meta.artist));
    extract_tag(g_fmt_ctx->metadata, "album", g_meta.album, sizeof(g_meta.album));
    if (is_dsd) {
        if (src_sr >= 1411200) snprintf(g_meta.codec_name, sizeof(g_meta.codec_name), "DSD256");
        else if (src_sr >= 705600) snprintf(g_meta.codec_name, sizeof(g_meta.codec_name), "DSD128");
        else snprintf(g_meta.codec_name, sizeof(g_meta.codec_name), "DSD64");
    } else if (codec->id == AV_CODEC_ID_MP3) {
        snprintf(g_meta.codec_name, sizeof(g_meta.codec_name), "MP3");
    } else if (codec->id == AV_CODEC_ID_AAC) {
        snprintf(g_meta.codec_name, sizeof(g_meta.codec_name), "AAC");
    } else if (codec->id == AV_CODEC_ID_OPUS) {
        snprintf(g_meta.codec_name, sizeof(g_meta.codec_name), "OPUS");
    } else if (codec->id == AV_CODEC_ID_VORBIS) {
        snprintf(g_meta.codec_name, sizeof(g_meta.codec_name), "OGG");
    } else {
        snprintf(g_meta.codec_name, sizeof(g_meta.codec_name), "%s", codec->name ? codec->name : "pcm");
    }
    g_meta.source_sample_rate = src_sr;
    g_meta.output_sample_rate = out_sr;
    g_meta.bit_depth = (uint8_t)bits;
    g_meta.channels = (uint8_t)g_codec_ctx->ch_layout.nb_channels;
    if (g_fmt_ctx->duration != AV_NOPTS_VALUE && g_fmt_ctx->duration > 0) {
        g_meta.duration_ms = (uint64_t)(g_fmt_ctx->duration / (AV_TIME_BASE / 1000));
    } else if (st->duration != AV_NOPTS_VALUE && st->duration > 0) {
        g_meta.duration_ms = (uint64_t)av_rescale_q(st->duration, st->time_base, (AVRational){1, 1000});
    }

    atomic_store(&g_file_loaded, true);
    pthread_cond_broadcast(&g_ctrl_cond);
    pthread_mutex_unlock(&g_ctrl_mutex);

    printf("[audio_decoder] Loaded '%s' (%s, %u-bit, %u Hz -> %u Hz, %llu ms)\n",
           g_meta.title, g_meta.codec_name, g_meta.bit_depth,
           g_meta.source_sample_rate, g_meta.output_sample_rate,
           (unsigned long long)g_meta.duration_ms);
    return true;
}

bool audio_decoder_probe_metadata(const char *file_path, track_metadata_t *out_meta) {
    if (!file_path || !out_meta) return false;
    memset(out_meta, 0, sizeof(*out_meta));

    AVFormatContext *fmt = NULL;
    if (avformat_open_input(&fmt, file_path, NULL, NULL) < 0) {
        return false;
    }
    if (avformat_find_stream_info(fmt, NULL) < 0) {
        avformat_close_input(&fmt);
        return false;
    }

    const AVCodec *codec = NULL;
    int stream_idx = av_find_best_stream(fmt, AVMEDIA_TYPE_AUDIO, -1, -1, &codec, 0);
    if (stream_idx < 0 || !codec) {
        avformat_close_input(&fmt);
        return false;
    }

    AVStream *st = fmt->streams[stream_idx];
    AVCodecParameters *par = st->codecpar;
    uint32_t src_sr = (uint32_t)par->sample_rate;

    bool is_dsd = (codec->id == AV_CODEC_ID_DSD_LSBF ||
                   codec->id == AV_CODEC_ID_DSD_MSBF ||
                   codec->id == AV_CODEC_ID_DSD_LSBF_PLANAR ||
                   codec->id == AV_CODEC_ID_DSD_MSBF_PLANAR ||
                   codec->id == AV_CODEC_ID_DST);
    bool is_lossy = (codec->id == AV_CODEC_ID_MP3 ||
                     codec->id == AV_CODEC_ID_AAC ||
                     codec->id == AV_CODEC_ID_OPUS ||
                     codec->id == AV_CODEC_ID_VORBIS ||
                     codec->id == AV_CODEC_ID_AC3 ||
                     codec->id == AV_CODEC_ID_EAC3);

    int bits = par->bits_per_raw_sample;
    if (is_dsd) {
        bits = 24;
    } else if (is_lossy) {
        bits = 16;
    } else {
        if (bits <= 0) bits = par->bits_per_coded_sample;
        if (bits <= 0) bits = av_get_bytes_per_sample((enum AVSampleFormat)par->format) * 8;
        if (bits > 24) bits = 24;
        if (bits <= 0) bits = 16;
    }

    const char *base = strrchr(file_path, '/');
    snprintf(out_meta->title, sizeof(out_meta->title), "%s", base ? base + 1 : file_path);
    snprintf(out_meta->artist, sizeof(out_meta->artist), "Unknown Artist");
    snprintf(out_meta->album, sizeof(out_meta->album), "Unknown Album");
    extract_tag(fmt->metadata, "title", out_meta->title, sizeof(out_meta->title));
    extract_tag(fmt->metadata, "artist", out_meta->artist, sizeof(out_meta->artist));
    extract_tag(fmt->metadata, "album", out_meta->album, sizeof(out_meta->album));

    if (is_dsd) {
        if (src_sr >= 1411200) snprintf(out_meta->codec_name, sizeof(out_meta->codec_name), "DSD256");
        else if (src_sr >= 705600) snprintf(out_meta->codec_name, sizeof(out_meta->codec_name), "DSD128");
        else snprintf(out_meta->codec_name, sizeof(out_meta->codec_name), "DSD64");
    } else if (codec->id == AV_CODEC_ID_MP3) {
        snprintf(out_meta->codec_name, sizeof(out_meta->codec_name), "MP3");
    } else if (codec->id == AV_CODEC_ID_AAC) {
        snprintf(out_meta->codec_name, sizeof(out_meta->codec_name), "AAC");
    } else if (codec->id == AV_CODEC_ID_OPUS) {
        snprintf(out_meta->codec_name, sizeof(out_meta->codec_name), "OPUS");
    } else if (codec->id == AV_CODEC_ID_VORBIS) {
        snprintf(out_meta->codec_name, sizeof(out_meta->codec_name), "OGG");
    } else {
        snprintf(out_meta->codec_name, sizeof(out_meta->codec_name), "%s", codec->name ? codec->name : "pcm");
    }

    out_meta->source_sample_rate = src_sr;
    out_meta->output_sample_rate = src_sr;
    out_meta->bit_depth = (uint8_t)bits;
    out_meta->channels = (uint8_t)par->ch_layout.nb_channels;
    if (fmt->duration != AV_NOPTS_VALUE && fmt->duration > 0) {
        out_meta->duration_ms = (uint64_t)(fmt->duration / (AV_TIME_BASE / 1000));
    } else if (st->duration != AV_NOPTS_VALUE && st->duration > 0) {
        out_meta->duration_ms = (uint64_t)av_rescale_q(st->duration, st->time_base, (AVRational){1, 1000});
    }

    avformat_close_input(&fmt);
    return true;
}

bool audio_decoder_extract_cover_art(const char *file_path, uint8_t *out_buf, uint32_t out_cap, uint32_t *out_len) {
    if (!file_path || !out_buf || out_cap == 0 || !out_len) return false;
    *out_len = 0;

    AVFormatContext *fmt = NULL;
    if (avformat_open_input(&fmt, file_path, NULL, NULL) < 0) {
        return false;
    }

    bool found = false;
    for (unsigned i = 0; i < fmt->nb_streams; i++) {
        AVStream *st = fmt->streams[i];
        if ((st->disposition & AV_DISPOSITION_ATTACHED_PIC) && st->attached_pic.data && st->attached_pic.size > 0) {
            uint32_t sz = (uint32_t)st->attached_pic.size;
            if (sz <= out_cap) {
                memcpy(out_buf, st->attached_pic.data, sz);
                *out_len = sz;
                found = true;
            }
            break;
        }
    }

    avformat_close_input(&fmt);
    return found;
}

bool audio_decoder_get_metadata(track_metadata_t *out_meta) {
    if (!out_meta) return false;
    pthread_mutex_lock(&g_ctrl_mutex);
    bool loaded = atomic_load(&g_file_loaded);
    if (loaded) {
        *out_meta = g_meta;
    }
    pthread_mutex_unlock(&g_ctrl_mutex);
    return loaded;
}

void audio_decoder_seek(uint64_t position_ms) {
    pthread_mutex_lock(&g_ctrl_mutex);
    if (atomic_load(&g_file_loaded)) {
        atomic_store(&g_seek_target_ms, position_ms);
        atomic_store(&g_seek_requested, true);
        pthread_cond_broadcast(&g_ctrl_cond);
    }
    pthread_mutex_unlock(&g_ctrl_mutex);
}

void audio_decoder_stop(void) {
    pthread_mutex_lock(&g_ctrl_mutex);
    close_ffmpeg_locked();
    rb_reset();
    atomic_store(&g_eof, false);
    atomic_store(&g_frames_consumed, 0);
    pthread_mutex_unlock(&g_ctrl_mutex);
}

uint32_t audio_decoder_read_pcm_s32(int32_t *dst_interleaved, uint32_t num_frames) {
    uint32_t req_bytes = num_frames * BYTES_PER_STEREO_S32_FRAME;
    if (atomic_load_explicit(&g_live_mode, memory_order_relaxed)) {
        uint32_t sr = atomic_load_explicit(&g_output_sample_rate, memory_order_relaxed);
        uint32_t prefill_bytes = ((sr > 0 ? sr : 96000u) / 20u) * BYTES_PER_STEREO_S32_FRAME; // 50 ms cushion
        if (atomic_load_explicit(&g_live_priming, memory_order_relaxed)) {
            if (rb_used_bytes() < prefill_bytes) {
                memset(dst_interleaved, 0, req_bytes);
                return 0;
            }
            atomic_store_explicit(&g_live_priming, false, memory_order_relaxed);
        } else if (rb_used_bytes() < req_bytes) {
            // Re-prime cleanly instead of emitting rapid 5 ms silence clicks on every packet
            atomic_store_explicit(&g_live_priming, true, memory_order_relaxed);
            memset(dst_interleaved, 0, req_bytes);
            return 0;
        }
    }

    uint32_t got_bytes = rb_read((uint8_t *)dst_interleaved, req_bytes);
    uint32_t got_frames = got_bytes / BYTES_PER_STEREO_S32_FRAME;

    if (got_bytes < req_bytes) {
        memset(((uint8_t *)dst_interleaved) + got_bytes, 0, req_bytes - got_bytes);
    }

    // Apply instant consumer-side volume/mute & 6-band biquad EQ; skip at unity/flat for bit-perfect path
    bool muted = atomic_load_explicit(&g_muted, memory_order_relaxed);
    float gain = atomic_load_explicit(&g_volume_gain, memory_order_relaxed);
    if (muted || gain <= 0.0001f) {
        memset(dst_interleaved, 0, req_bytes);
    } else {
        bool eq_active = atomic_load_explicit(&g_eq_any_active, memory_order_acquire);
        if (eq_active && got_frames > 0 && pthread_mutex_trylock(&g_eq_mutex) == 0) {
            uint32_t cur_sr = atomic_load_explicit(&g_output_sample_rate, memory_order_relaxed);
            if (cur_sr != g_eq_sr) {
                rebuild_eq_filters_locked(cur_sr);
            }
            for (uint32_t f = 0; f < got_frames; f++) {
                for (int ch = 0; ch < 2; ch++) {
                    double x = (double)dst_interleaved[f * 2u + (uint32_t)ch] / 2147483648.0;
                    for (int b = 0; b < 6; b++) {
                        biquad_band_t *flt = &g_eq_bands[b];
                        if (!flt->active) continue;
                        double y = flt->b0 * x + flt->z1[ch];
                        flt->z1[ch] = flt->b1 * x - flt->a1 * y + flt->z2[ch];
                        flt->z2[ch] = flt->b2 * x - flt->a2 * y;
                        x = y;
                    }
                    double scaled = x * (double)gain * 2147483648.0;
                    if (scaled > 2147483647.0) scaled = 2147483647.0;
                    else if (scaled < -2147483648.0) scaled = -2147483648.0;
                    dst_interleaved[f * 2u + (uint32_t)ch] = (int32_t)scaled;
                }
            }
            pthread_mutex_unlock(&g_eq_mutex);
        } else if (gain < 0.9999f) {
            uint32_t total_samples = got_frames * 2u;
            double g = (double)gain;
            for (uint32_t i = 0; i < total_samples; i++) {
                double scaled = (double)dst_interleaved[i] * g;
                if (scaled > 2147483647.0) scaled = 2147483647.0;
                else if (scaled < -2147483648.0) scaled = -2147483648.0;
                dst_interleaved[i] = (int32_t)scaled;
            }
        }
    }

    if (!atomic_load_explicit(&g_live_mode, memory_order_relaxed)) {
        atomic_fetch_add(&g_frames_consumed, got_frames);
    }
    return got_frames;
}

void audio_decoder_set_volume(float volume_0_to_1) {
    if (volume_0_to_1 <= 0.001f) {
        atomic_store_explicit(&g_volume_gain, 0.0f, memory_order_relaxed);
    } else if (volume_0_to_1 >= 0.999f) {
        atomic_store_explicit(&g_volume_gain, 1.0f, memory_order_relaxed);
    } else {
        // Smooth perceptual audio taper (exponent 2.2)
        float curved = powf(volume_0_to_1, 2.2f);
        atomic_store_explicit(&g_volume_gain, curved, memory_order_relaxed);
    }
}

void audio_decoder_set_muted(bool muted) {
    atomic_store_explicit(&g_muted, muted, memory_order_relaxed);
}

void audio_decoder_set_eq(sony_eq_t eq) {
    pthread_mutex_lock(&g_eq_mutex);
    g_eq_params = eq;
    uint32_t cur_sr = atomic_load_explicit(&g_output_sample_rate, memory_order_relaxed);
    rebuild_eq_filters_locked(cur_sr);
    pthread_mutex_unlock(&g_eq_mutex);
}

bool audio_decoder_live_start(uint32_t input_sample_rate, uint8_t input_channels, uint32_t target_sample_rate, bool force_96k) {
    if (!g_initialized) audio_decoder_init();
    if (input_sample_rate == 0) input_sample_rate = 48000;
    if (input_channels == 0) input_channels = 2;

    // Stop any file decoding cleanly
    audio_decoder_stop();

    pthread_mutex_lock(&g_live_mutex);
    if (g_live_swr_ctx) {
        swr_free(&g_live_swr_ctx);
        g_live_swr_ctx = NULL;
    }

    uint32_t out_sr = (target_sample_rate > 0)
                          ? target_sample_rate
                          : choose_ldac_sample_rate(input_sample_rate, force_96k);

    AVChannelLayout out_ch = AV_CHANNEL_LAYOUT_STEREO;
    AVChannelLayout in_ch;
    av_channel_layout_default(&in_ch, input_channels);

    int rc = swr_alloc_set_opts2(
        &g_live_swr_ctx,
        &out_ch, AV_SAMPLE_FMT_S32, (int)out_sr,
        &in_ch, AV_SAMPLE_FMT_FLT, (int)input_sample_rate,
        0, NULL);

    if (rc < 0 || !g_live_swr_ctx || swr_init(g_live_swr_ctx) < 0) {
        fprintf(stderr, "[audio_decoder] Failed to init live SwrContext (%u Hz -> %u Hz)\n",
                input_sample_rate, out_sr);
        if (g_live_swr_ctx) { swr_free(&g_live_swr_ctx); g_live_swr_ctx = NULL; }
        pthread_mutex_unlock(&g_live_mutex);
        return false;
    }

    // Pre-allocate scratch output buffer (holds up to 16384 output stereo S32 frames)
    uint32_t cap = 16384u * BYTES_PER_STEREO_S32_FRAME;
    if (g_live_out_buf_cap < cap) {
        uint8_t *nb = (uint8_t *)realloc(g_live_out_buf, cap);
        if (nb) {
            g_live_out_buf = nb;
            g_live_out_buf_cap = cap;
        }
    }

    g_live_in_sr = input_sample_rate;
    atomic_store(&g_output_sample_rate, out_sr);
    atomic_store(&g_bit_depth, 24);
    atomic_store(&g_eof, false);
    rb_reset();
    atomic_store_explicit(&g_live_direct_passthrough, (input_sample_rate == out_sr && input_channels == 2), memory_order_release);
    atomic_store_explicit(&g_live_priming, true, memory_order_release);
    atomic_store(&g_live_mode, true);
    pthread_mutex_unlock(&g_live_mutex);

    printf("[audio_decoder] Live System Audio Bridge started: %u Hz (%uch FLT) -> %u Hz S32 (direct=%d)\n",
           input_sample_rate, input_channels, out_sr,
           (input_sample_rate == out_sr && input_channels == 2) ? 1 : 0);
    return true;
}

void audio_decoder_live_push_f32(const float *interleaved_f32, uint32_t num_frames) {
    if (!interleaved_f32 || num_frames == 0) return;
    if (!atomic_load_explicit(&g_live_mode, memory_order_acquire)) return;

    uint32_t out_sr = atomic_load_explicit(&g_output_sample_rate, memory_order_relaxed);

    // 200 ms live buffer ceiling: absorbs brief 2.4 GHz RF hiccups without hard-dropping chunks
    uint32_t max_live_bytes = ((out_sr > 0 ? out_sr : 96000u) / 5u) * BYTES_PER_STEREO_S32_FRAME;
    if (rb_used_bytes() > max_live_bytes) {
        return;
    }

    // Lock-free direct Float32 -> S32 fast path when input_sr == output_sr (96 kHz Virtual Driver)
    // Zero mutex contention, zero swr_convert overhead on CoreAudio's real-time IOProc thread!
    if (atomic_load_explicit(&g_live_direct_passthrough, memory_order_acquire)) {
        int32_t tmp[512 * 2]; // 512 stereo frames per stack chunk
        uint32_t offset = 0;
        while (offset < num_frames) {
            uint32_t chunk = num_frames - offset;
            if (chunk > 512u) chunk = 512u;
            const float *src = interleaved_f32 + (offset * 2u);
            uint32_t n_samples = chunk * 2u;
            for (uint32_t i = 0; i < n_samples; i++) {
                float s = src[i];
                if (s >= 1.0f) {
                    tmp[i] = 2147483647;
                } else if (s <= -1.0f) {
                    tmp[i] = (-2147483647 - 1);
                } else {
                    tmp[i] = (int32_t)(s * 2147483648.0f);
                }
            }
            rb_write((const uint8_t *)tmp, chunk * BYTES_PER_STEREO_S32_FRAME);
            offset += chunk;
        }
        return;
    }

    if (pthread_mutex_trylock(&g_live_mutex) != 0) {
        return; // Avoid blocking CoreAudio real-time IOProc
    }

    if (!g_live_swr_ctx || !g_live_out_buf) {
        pthread_mutex_unlock(&g_live_mutex);
        return;
    }

    int max_out_frames = (int)(g_live_out_buf_cap / BYTES_PER_STEREO_S32_FRAME);
    const uint8_t *in_planes[1] = { (const uint8_t *)interleaved_f32 };
    uint8_t *out_planes[1] = { g_live_out_buf };

    int converted = swr_convert(g_live_swr_ctx, out_planes, max_out_frames, in_planes, (int)num_frames);
    if (converted > 0) {
        rb_write(g_live_out_buf, (uint32_t)converted * BYTES_PER_STEREO_S32_FRAME);
    }

    pthread_mutex_unlock(&g_live_mutex);
}

void audio_decoder_live_stop(void) {
    if (!atomic_exchange(&g_live_mode, false)) return;
    atomic_store_explicit(&g_live_direct_passthrough, false, memory_order_release);
    atomic_store_explicit(&g_live_priming, false, memory_order_release);
    pthread_mutex_lock(&g_live_mutex);
    if (g_live_swr_ctx) {
        swr_free(&g_live_swr_ctx);
        g_live_swr_ctx = NULL;
    }
    rb_reset();
    pthread_mutex_unlock(&g_live_mutex);
    printf("[audio_decoder] Live System Audio Bridge stopped\n");
}

bool audio_decoder_is_live_mode(void) {
    return atomic_load_explicit(&g_live_mode, memory_order_relaxed);
}

uint32_t audio_decoder_available_frames(void) {
    return rb_used_bytes() / BYTES_PER_STEREO_S32_FRAME;
}

uint32_t audio_decoder_fill_pct(void) {
    uint32_t used = rb_used_bytes();
    if (atomic_load_explicit(&g_live_mode, memory_order_relaxed)) {
        // In Live System Audio mode, buffer is capped to 200ms
        uint32_t out_sr = atomic_load_explicit(&g_output_sample_rate, memory_order_relaxed);
        uint32_t live_cap = ((out_sr > 0 ? out_sr : 96000u) / 5u) * BYTES_PER_STEREO_S32_FRAME;
        uint32_t pct = (uint32_t)((used * 100ULL) / (live_cap > 0 ? live_cap : 1u));
        return pct > 100u ? 100u : pct;
    }
    return (uint32_t)((used * 100ULL) / AUDIO_RINGBUF_CAPACITY);
}

uint64_t audio_decoder_position_ms(void) {
    uint32_t sr = atomic_load(&g_output_sample_rate);
    if (sr == 0) return 0;
    return (atomic_load(&g_frames_consumed) * 1000ULL) / sr;
}

uint64_t audio_decoder_duration_ms(void) {
    return g_meta.duration_ms;
}

uint32_t audio_decoder_output_sample_rate(void) {
    return atomic_load(&g_output_sample_rate);
}

uint8_t audio_decoder_bit_depth(void) {
    return atomic_load(&g_bit_depth);
}

bool audio_decoder_is_eof(void) {
    if (atomic_load_explicit(&g_live_mode, memory_order_relaxed)) return false;
    return atomic_load(&g_eof) && (rb_used_bytes() == 0);
}
