#ifndef AUDIO_DECODER_H
#define AUDIO_DECODER_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include "bridge.h"

#ifdef __cplusplus
extern "C" {
#endif

// Lock-free SPSC ring buffer holds interleaved S32 stereo PCM (8 bytes per stereo frame)
// 2,097,152 bytes = 262,144 stereo frames (~2.73 sec @ 96kHz)
#define AUDIO_RINGBUF_CAPACITY (2 * 1024 * 1024)

bool     audio_decoder_init(void);
void     audio_decoder_shutdown(void);

// If target_sample_rate > 0, forces decoder output to that exact sample rate
// (required when an A2DP LDAC stream is already negotiated at a fixed rate).
// Otherwise uses track's native LDAC-compatible rate (or 96kHz if force_96k is true).
bool     audio_decoder_load(const char *file_path, bool force_96k, uint32_t target_sample_rate);
bool     audio_decoder_probe_metadata(const char *file_path, track_metadata_t *out_meta);
bool     audio_decoder_extract_cover_art(const char *file_path, uint8_t *out_buf, uint32_t out_cap, uint32_t *out_len);
bool     audio_decoder_get_metadata(track_metadata_t *out_meta);
void     audio_decoder_seek(uint64_t position_ms);
void     audio_decoder_stop(void);

// Volume, Mute & 6-Band 64-bit Biquad EQ (applied at consumer side; unity/flat = bit-perfect bypass)
void     audio_decoder_set_volume(float volume_0_to_1);
void     audio_decoder_set_muted(bool muted);
void     audio_decoder_set_eq(sony_eq_t eq);

// Live System Audio input mode (replaces file producer with real-time CoreAudio Tap)
bool     audio_decoder_live_start(uint32_t input_sample_rate, uint8_t input_channels, uint32_t target_sample_rate, bool force_96k);
void     audio_decoder_live_push_f32(const float *interleaved_f32, uint32_t num_frames);
void     audio_decoder_live_stop(void);
bool     audio_decoder_is_live_mode(void);

// Consumer API (called from BTstack audio pacing timer - lock-free!)
// Reads `num_frames` stereo S32 frames (`num_frames * 8` bytes).
// Returns number of stereo frames actually read; zero-pads remainder if underrun.
uint32_t audio_decoder_read_pcm_s32(int32_t *dst_interleaved, uint32_t num_frames);
uint32_t audio_decoder_available_frames(void);
uint32_t audio_decoder_fill_pct(void);
uint64_t audio_decoder_position_ms(void);
uint64_t audio_decoder_duration_ms(void);
uint32_t audio_decoder_output_sample_rate(void);
uint8_t  audio_decoder_bit_depth(void);
bool     audio_decoder_is_eof(void);

#ifdef __cplusplus
}
#endif

#endif // AUDIO_DECODER_H
