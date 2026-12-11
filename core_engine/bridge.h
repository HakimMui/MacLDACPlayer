#ifndef BRIDGE_H
#define BRIDGE_H

#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    LDAC_QUALITY_HQ_990 = 0, // 990 kbps (96/48 kHz) / 909 kbps (88.2/44.1 kHz)
    LDAC_QUALITY_SQ_660 = 1, // 660 kbps (96/48 kHz) / 606 kbps (88.2/44.1 kHz)
    LDAC_QUALITY_MQ_330 = 2, // 330 kbps (96/48 kHz) / 303 kbps (88.2/44.1 kHz)
    LDAC_QUALITY_ABR    = 3  // Adaptive Bitrate (starts HQ, steps down on RF congestion)
} ldac_quality_t;

typedef enum {
    ENGINE_STATE_IDLE = 0,
    ENGINE_STATE_DONGLE_READY,
    ENGINE_STATE_SCANNING,
    ENGINE_STATE_CONNECTING,
    ENGINE_STATE_CONNECTED_READY,
    ENGINE_STATE_STREAMING,
    ENGINE_STATE_ERROR
} engine_state_t;

typedef enum {
    AVRCP_ACTION_PLAY = 0,
    AVRCP_ACTION_PAUSE,
    AVRCP_ACTION_STOP,
    AVRCP_ACTION_NEXT,
    AVRCP_ACTION_PREV,
    AVRCP_ACTION_VOLUME_UP,
    AVRCP_ACTION_VOLUME_DOWN,
    AVRCP_ACTION_TRACK_ENDED
} avrcp_action_t;

typedef struct {
    char     mac_addr[18];
    char     name[128];
    int8_t   rssi;
    bool     is_paired;
    uint32_t class_of_device;
} bt_device_info_t;

typedef struct {
    char     title[256];
    char     artist[256];
    char     album[256];
    char     codec_name[64];
    uint32_t source_sample_rate;
    uint32_t output_sample_rate;
    uint8_t  bit_depth;
    uint8_t  channels;
    uint64_t duration_ms;
} track_metadata_t;

typedef enum {
    CODEC_NONE = 0,
    CODEC_LDAC = 1,
    CODEC_AAC  = 2,
    CODEC_SBC  = 3
} active_codec_t;

// Bitmask of codecs advertised by remote headphone during AVDTP GET_CAPABILITIES
#define REMOTE_CODEC_BIT_SBC   (1u << 0)
#define REMOTE_CODEC_BIT_AAC   (1u << 1)
#define REMOTE_CODEC_BIT_LDAC  (1u << 2)
#define REMOTE_CODEC_BIT_APTX  (1u << 3)

typedef enum {
    ANC_MODE_OFF = 0,
    ANC_MODE_NOISE_CANCELLING = 1,
    ANC_MODE_WIND_REDUCTION = 2,
    ANC_MODE_AMBIENT_SOUND = 3
} sony_anc_mode_t;

typedef struct {
    int8_t clear_bass;   // -10 to +10
    int8_t band_400hz;   // -10 to +10
    int8_t band_1khz;    // -10 to +10
    int8_t band_2_5khz;  // -10 to +10
    int8_t band_6_3khz;  // -10 to +10
    int8_t band_16khz;   // -10 to +10
} sony_eq_t;

typedef struct {
    sony_anc_mode_t mode;
    uint8_t         ambient_level; // 1 to 20
    bool            voice_focus;
} sony_anc_state_t;

typedef struct {
    bool             mdr_connected;
    int8_t           battery_percent; // 0-100, -1 if unknown
    bool             is_charging;
    bool             dsee_enabled;    // DSEE Extreme setting: Auto (true) / Off (false)
    bool             dsee_active;     // Real-time WH-1000XM4 DSP indicator (0x15/0x17): actively upscaling
    char             firmware_version[16]; // WH-1000XM4 ASCII firmware version (0x02 0x02 -> 0x03 0x02)
    sony_eq_t        eq;
    sony_anc_state_t anc;
} sony_dsp_state_t;

typedef struct {
    uint32_t sample_rate;          // Active LDAC sample rate (e.g., 96000)
    uint8_t  bit_depth;            // e.g., 24
    uint32_t active_bitrate;       // e.g., 990000
    uint64_t position_ms;
    uint64_t duration_ms;
    uint32_t buffer_fill_pct;      // RingBuffer health (0-100%)
    uint64_t packets_sent;
    uint64_t packets_dropped;
    uint64_t link_stalls;          // Air-drop / RF stalls (>60ms NOCP gap or >=6 ACL in-flight)
    uint32_t hci_packets_in_flight;
    int32_t  active_eqmid;         // 0=HQ, 1=SQ, 2=MQ (live from ldacBT_get_eqmid)
    bool     is_playing;
    active_codec_t active_codec;   // Confirmed negotiated codec on live A2DP stream
    uint32_t remote_codecs_mask;   // REMOTE_CODEC_BIT_* advertised by headphone
    bool     multipoint_warning;   // True if WH-1000XM4 omits LDAC due to Multipoint ON
    int8_t   battery_percent;      // 0-100, -1 if unknown
    bool     is_charging;
    bool     mdr_connected;        // True if Sony MDR RFCOMM channel is ready
    bool     dsee_enabled;         // True if Sony DSEE Extreme setting is Auto/On
    bool     dsee_active;          // True if Sony WH-1000XM4 DSP reports DSEE actively running
    bool     avrcp_connected;      // True if AVRCP touch control & hardware volume channel is active
    char     firmware_version[16]; // WH-1000XM4 ASCII firmware version
} stream_telemetry_t;

// Callbacks invoked from C engine -> Swift UI / CLI
typedef void (*on_state_changed_cb)(engine_state_t state, const char *message);
typedef void (*on_device_found_cb)(bt_device_info_t device);
typedef void (*on_telemetry_cb)(stream_telemetry_t telemetry);
typedef void (*on_avrcp_action_cb)(avrcp_action_t action);
typedef void (*on_avrcp_volume_cb)(uint8_t volume_0_127);
typedef void (*on_sony_dsp_cb)(sony_dsp_state_t dsp_state);

// Lifecycle & Dongle Control
bool engine_init(const char *fw_dir_path,
                 on_state_changed_cb state_cb,
                 on_device_found_cb dev_cb,
                 on_telemetry_cb tel_cb);
void engine_set_avrcp_callback(on_avrcp_action_cb avrcp_cb);
void engine_set_avrcp_volume_callback(on_avrcp_volume_cb vol_cb);
void engine_set_sony_dsp_callback(on_sony_dsp_cb dsp_cb);
void avrcp_set_absolute_volume(uint8_t volume_0_127);
void engine_shutdown(void);
bool engine_is_dongle_present(char *info_buf, uint32_t info_buf_size);

// Bluetooth GAP / A2DP Control
void bt_start_scan(void);
void bt_stop_scan(void);
void bt_connect_device(const char *mac_addr);
void bt_disconnect_device(void);
void bt_forget_device(const char *mac_addr);

// Sony WH-1000XM4 Hardware DSP Controls (over RFCOMM MDR v1) & 64-bit Engine EQ
void audio_set_eq(sony_eq_t eq);
void sony_mdr_set_eq(sony_eq_t eq);
void sony_mdr_set_anc(sony_anc_state_t anc);
void sony_mdr_set_dsee(bool enable);
void macldac_sony_trigger_nc_optimizer(void);
void sony_mdr_refresh_state(void);

// Audio Playback, Volume & LDAC Quality Control
bool audio_load_file(const char *file_path);
bool audio_probe_file_metadata(const char *file_path, track_metadata_t *out_meta);
bool audio_extract_cover_art(const char *file_path, uint8_t *out_buf, uint32_t out_cap, uint32_t *out_len);
bool audio_get_track_metadata(track_metadata_t *out_meta);
void audio_play(void);
void audio_pause(void);
void audio_seek(uint64_t position_ms);
void audio_set_volume(float volume_0_to_1); // 0.0 = silent, 1.0 = bit-perfect unity gain
void audio_set_muted(bool muted);
void audio_set_ldac_quality(ldac_quality_t quality);
void audio_set_upsample_96k(bool enable);

// Live System Audio Bridge (CoreAudio Process Tap -> SPSC RingBuffer -> LDAC)
bool audio_live_start(uint32_t input_sample_rate, uint8_t input_channels);
void audio_live_push_f32(const float *interleaved_f32, uint32_t num_frames);
void audio_live_stop(void);

// Offline Verification (FFmpeg -> RingBuffer -> libldac 990kbps without USB dongle)
bool engine_offline_ldac_selftest(const char *file_path, ldac_quality_t quality);

#ifdef __cplusplus
}
#endif

#endif // BRIDGE_H
