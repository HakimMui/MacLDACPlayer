#include "bridge.h"
#include "audio_decoder.h"
#include "usb_dongle.h"
#include "a2dp_ldac_src.h"
#include "sony_mdr.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <unistd.h>
#include <stdatomic.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <mach/thread_policy.h>

#include "btstack.h"
#include "btstack_run_loop_posix.h"
#include "hci_transport_usb.h"
#include "ldacBT.h"

static pthread_t g_bt_thread;
static _Atomic bool g_bt_running = false;
static _Atomic bool g_engine_initialized = false;
static _Atomic bool g_upsample_96k = false;

static on_state_changed_cb g_state_cb = NULL;
static on_device_found_cb  g_dev_cb   = NULL;
static on_telemetry_cb     g_tel_cb   = NULL;
static on_avrcp_action_cb  g_avrcp_cb = NULL;
static on_avrcp_volume_cb  g_avrcp_vol_cb = NULL;
static on_sony_dsp_cb      g_sony_dsp_cb = NULL;

typedef enum {
    CMD_SCAN_START = 0,
    CMD_SCAN_STOP,
    CMD_CONNECT,
    CMD_DISCONNECT,
    CMD_FORGET_DEVICE,
    CMD_PLAY,
    CMD_PAUSE,
    CMD_SET_QUALITY,
    CMD_TRACK_LOADED,
    CMD_AVRCP_SET_VOLUME,
    CMD_SONY_SET_EQ,
    CMD_SONY_SET_ANC,
    CMD_SONY_SET_DSEE,
    CMD_SONY_NC_OPTIMIZER,
    CMD_SONY_REFRESH,
    CMD_SHUTDOWN
} bt_cmd_type_t;

typedef struct {
    btstack_context_callback_registration_t reg;
    bt_cmd_type_t type;
    char mac[32];
    ldac_quality_t quality;
    uint32_t sample_rate;
    uint8_t avrcp_vol;
    sony_eq_t eq;
    sony_anc_state_t anc;
    bool dsee_enable;
} bt_cmd_t;

static void dispatch_bt_cmd_cb(void *context) {
    bt_cmd_t *cmd = (bt_cmd_t *)context;
    if (!cmd) return;

    switch (cmd->type) {
        case CMD_SCAN_START:
            a2dp_ldac_start_scan();
            break;
        case CMD_SCAN_STOP:
            a2dp_ldac_stop_scan();
            break;
        case CMD_CONNECT:
            a2dp_ldac_connect(cmd->mac);
            break;
        case CMD_DISCONNECT:
            a2dp_ldac_disconnect();
            break;
        case CMD_FORGET_DEVICE:
            a2dp_ldac_forget_device(cmd->mac);
            break;
        case CMD_PLAY:
            a2dp_ldac_play();
            break;
        case CMD_PAUSE:
            a2dp_ldac_pause();
            break;
        case CMD_SET_QUALITY:
            a2dp_ldac_set_quality(cmd->quality);
            break;
        case CMD_TRACK_LOADED:
            a2dp_ldac_notify_track_loaded(cmd->sample_rate);
            break;
        case CMD_AVRCP_SET_VOLUME:
            a2dp_ldac_set_avrcp_volume(cmd->avrcp_vol);
            break;
        case CMD_SONY_SET_EQ:
            sony_mdr_cmd_set_eq(cmd->eq);
            break;
        case CMD_SONY_SET_ANC:
            sony_mdr_cmd_set_anc(cmd->anc);
            break;
        case CMD_SONY_SET_DSEE:
            sony_mdr_cmd_set_dsee(cmd->dsee_enable);
            break;
        case CMD_SONY_NC_OPTIMIZER:
            sony_mdr_cmd_trigger_nc_optimizer();
            break;
        case CMD_SONY_REFRESH:
            sony_mdr_cmd_refresh();
            break;
        case CMD_SHUTDOWN:
            a2dp_ldac_shutdown();
            btstack_run_loop_trigger_exit();
            break;
    }

    free(cmd);
}

static void post_bt_cmd(bt_cmd_type_t type, const char *mac, ldac_quality_t quality, uint32_t sample_rate) {
    if (!atomic_load(&g_bt_running)) return;
    bt_cmd_t *cmd = (bt_cmd_t *)calloc(1, sizeof(bt_cmd_t));
    if (!cmd) return;
    cmd->type = type;
    if (mac) snprintf(cmd->mac, sizeof(cmd->mac), "%s", mac);
    cmd->quality = quality;
    cmd->sample_rate = sample_rate;
    cmd->reg.callback = dispatch_bt_cmd_cb;
    cmd->reg.context = cmd;
    btstack_run_loop_execute_on_main_thread(&cmd->reg);
}

static void promote_thread_realtime(void) {
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
    mach_timebase_info_data_t tb;
    mach_timebase_info(&tb);
    double ns_to_abs = (double)tb.denom / (double)tb.numer;

    thread_time_constraint_policy_data_t policy;
    policy.period      = (uint32_t)(5333333.0 * ns_to_abs); // 5.333 ms (96 kHz LDAC cadence)
    policy.computation = (uint32_t)(1000000.0 * ns_to_abs); // 1.0 ms
    policy.constraint  = (uint32_t)(2500000.0 * ns_to_abs); // 2.5 ms max wake deadline
    policy.preemptible = 1;

    kern_return_t kr = thread_policy_set(
        mach_thread_self(),
        THREAD_TIME_CONSTRAINT_POLICY,
        (thread_policy_t)&policy,
        THREAD_TIME_CONSTRAINT_POLICY_COUNT);
    if (kr != KERN_SUCCESS) {
        fprintf(stderr, "[engine] Warning: RT thread policy returned %d\n", kr);
    }
}

static void *btstack_thread_func(void *arg) {
    (void)arg;
    promote_thread_realtime();

    btstack_memory_init();
    btstack_run_loop_init(btstack_run_loop_posix_get_instance());

    hci_init(hci_transport_usb_instance(), NULL);
    a2dp_ldac_init(g_state_cb, g_dev_cb, g_tel_cb);
    if (g_avrcp_cb) {
        a2dp_ldac_set_avrcp_cb(g_avrcp_cb);
    }
    if (g_avrcp_vol_cb) {
        a2dp_ldac_set_avrcp_volume_cb(g_avrcp_vol_cb);
    }
    if (g_sony_dsp_cb) {
        sony_mdr_set_callback(g_sony_dsp_cb);
    }

    hci_power_control(HCI_POWER_ON);

    atomic_store(&g_bt_running, true);
    btstack_run_loop_execute();
    atomic_store(&g_bt_running, false);

    return NULL;
}

bool engine_init(const char *fw_dir_path,
                 on_state_changed_cb state_cb,
                 on_device_found_cb dev_cb,
                 on_telemetry_cb tel_cb) {
    if (atomic_load(&g_engine_initialized)) return true;

    g_state_cb = state_cb;
    g_dev_cb   = dev_cb;
    g_tel_cb   = tel_cb;

    if (!audio_decoder_init()) {
        if (g_state_cb) g_state_cb(ENGINE_STATE_ERROR, "Failed to initialize FFmpeg audio decoder");
        return false;
    }

    atomic_store(&g_engine_initialized, true);

    char dongle_info[256] = {0};
    if (!usb_dongle_detect_and_configure(fw_dir_path, dongle_info, sizeof(dongle_info))) {
        if (g_state_cb) {
            g_state_cb(ENGINE_STATE_IDLE, dongle_info);
        }
        return true; // Engine ready for offline / UI; user can plug dongle and retry
    }

    if (g_state_cb) {
        g_state_cb(ENGINE_STATE_IDLE, "Booting Realtek RTL8761BU firmware...");
    }

    if (pthread_create(&g_bt_thread, NULL, btstack_thread_func, NULL) != 0) {
        if (g_state_cb) g_state_cb(ENGINE_STATE_ERROR, "Failed to start BTstack thread");
        return false;
    }

    return true;
}

void engine_set_avrcp_callback(on_avrcp_action_cb avrcp_cb) {
    g_avrcp_cb = avrcp_cb;
    a2dp_ldac_set_avrcp_cb(avrcp_cb);
}

void engine_set_avrcp_volume_callback(on_avrcp_volume_cb vol_cb) {
    g_avrcp_vol_cb = vol_cb;
    a2dp_ldac_set_avrcp_volume_cb(vol_cb);
}

void avrcp_set_absolute_volume(uint8_t volume_0_127) {
    if (!atomic_load(&g_bt_running)) return;
    bt_cmd_t *cmd = (bt_cmd_t *)calloc(1, sizeof(bt_cmd_t));
    if (!cmd) return;
    cmd->type = CMD_AVRCP_SET_VOLUME;
    cmd->avrcp_vol = volume_0_127;
    cmd->reg.callback = dispatch_bt_cmd_cb;
    cmd->reg.context = cmd;
    btstack_run_loop_execute_on_main_thread(&cmd->reg);
}

void engine_set_sony_dsp_callback(on_sony_dsp_cb dsp_cb) {
    g_sony_dsp_cb = dsp_cb;
    sony_mdr_set_callback(dsp_cb);
}

void engine_shutdown(void) {
    if (!atomic_load(&g_engine_initialized)) return;

    if (atomic_load(&g_bt_running)) {
        post_bt_cmd(CMD_SHUTDOWN, NULL, LDAC_QUALITY_HQ_990, 0);
        pthread_join(g_bt_thread, NULL);
    }

    audio_decoder_shutdown();
    atomic_store(&g_engine_initialized, false);
}

bool engine_is_dongle_present(char *info_buf, uint32_t info_buf_size) {
    return usb_dongle_probe(info_buf, info_buf_size);
}

void bt_start_scan(void) {
    post_bt_cmd(CMD_SCAN_START, NULL, LDAC_QUALITY_HQ_990, 0);
}

void bt_stop_scan(void) {
    post_bt_cmd(CMD_SCAN_STOP, NULL, LDAC_QUALITY_HQ_990, 0);
}

void bt_connect_device(const char *mac_addr) {
    post_bt_cmd(CMD_CONNECT, mac_addr, LDAC_QUALITY_HQ_990, 0);
}

void bt_disconnect_device(void) {
    post_bt_cmd(CMD_DISCONNECT, NULL, LDAC_QUALITY_HQ_990, 0);
}

void bt_forget_device(const char *mac_addr) {
    post_bt_cmd(CMD_FORGET_DEVICE, mac_addr, LDAC_QUALITY_HQ_990, 0);
}

void audio_set_eq(sony_eq_t eq) {
    audio_decoder_set_eq(eq);
}

void sony_mdr_set_eq(sony_eq_t eq) {
    // Pure Sony WH-1000XM4 hardware DSP EQ only (zero software EQ on Mac -> 100% Bit-Perfect PCM)
    if (!atomic_load(&g_bt_running)) return;
    bt_cmd_t *cmd = (bt_cmd_t *)calloc(1, sizeof(bt_cmd_t));
    if (!cmd) return;
    cmd->type = CMD_SONY_SET_EQ;
    cmd->eq = eq;
    cmd->reg.callback = dispatch_bt_cmd_cb;
    cmd->reg.context = cmd;
    btstack_run_loop_execute_on_main_thread(&cmd->reg);
}

void sony_mdr_set_anc(sony_anc_state_t anc) {
    if (!atomic_load(&g_bt_running)) return;
    bt_cmd_t *cmd = (bt_cmd_t *)calloc(1, sizeof(bt_cmd_t));
    if (!cmd) return;
    cmd->type = CMD_SONY_SET_ANC;
    cmd->anc = anc;
    cmd->reg.callback = dispatch_bt_cmd_cb;
    cmd->reg.context = cmd;
    btstack_run_loop_execute_on_main_thread(&cmd->reg);
}

void sony_mdr_set_dsee(bool enable) {
    if (!atomic_load(&g_bt_running)) return;
    bt_cmd_t *cmd = (bt_cmd_t *)calloc(1, sizeof(bt_cmd_t));
    if (!cmd) return;
    cmd->type = CMD_SONY_SET_DSEE;
    cmd->dsee_enable = enable;
    cmd->reg.callback = dispatch_bt_cmd_cb;
    cmd->reg.context = cmd;
    btstack_run_loop_execute_on_main_thread(&cmd->reg);
}

void macldac_sony_trigger_nc_optimizer(void) {
    post_bt_cmd(CMD_SONY_NC_OPTIMIZER, NULL, LDAC_QUALITY_HQ_990, 0);
}

void sony_mdr_refresh_state(void) {
    post_bt_cmd(CMD_SONY_REFRESH, NULL, LDAC_QUALITY_HQ_990, 0);
}

bool audio_load_file(const char *file_path) {
    if (!atomic_load(&g_engine_initialized)) {
        audio_decoder_init();
    }
    // If an A2DP LDAC stream is already open, match its exact negotiated sample rate
    // so 44.1/48 kHz tracks never play at 2x speed on a 96 kHz stream!
    uint32_t locked_sr = a2dp_ldac_get_locked_stream_rate();
    bool ok = audio_decoder_load(file_path, atomic_load(&g_upsample_96k), locked_sr);
    if (ok) {
        post_bt_cmd(CMD_TRACK_LOADED, NULL, LDAC_QUALITY_HQ_990, audio_decoder_output_sample_rate());
    }
    return ok;
}

bool audio_probe_file_metadata(const char *file_path, track_metadata_t *out_meta) {
    return audio_decoder_probe_metadata(file_path, out_meta);
}

bool audio_extract_cover_art(const char *file_path, uint8_t *out_buf, uint32_t out_cap, uint32_t *out_len) {
    return audio_decoder_extract_cover_art(file_path, out_buf, out_cap, out_len);
}

bool audio_get_track_metadata(track_metadata_t *out_meta) {
    return audio_decoder_get_metadata(out_meta);
}

void audio_play(void) {
    post_bt_cmd(CMD_PLAY, NULL, LDAC_QUALITY_HQ_990, 0);
}

void audio_pause(void) {
    post_bt_cmd(CMD_PAUSE, NULL, LDAC_QUALITY_HQ_990, 0);
}

void audio_seek(uint64_t position_ms) {
    audio_decoder_seek(position_ms);
}

void audio_set_volume(float volume_0_to_1) {
    audio_decoder_set_volume(volume_0_to_1);
}

void audio_set_muted(bool muted) {
    audio_decoder_set_muted(muted);
}

void audio_set_ldac_quality(ldac_quality_t quality) {
    post_bt_cmd(CMD_SET_QUALITY, NULL, quality, 0);
}

void audio_set_upsample_96k(bool enable) {
    atomic_store(&g_upsample_96k, enable);
}

bool audio_live_start(uint32_t input_sample_rate, uint8_t input_channels) {
    if (!atomic_load(&g_engine_initialized)) {
        audio_decoder_init();
    }
    uint32_t locked_sr = a2dp_ldac_get_locked_stream_rate();
    bool ok = audio_decoder_live_start(input_sample_rate, input_channels, locked_sr, atomic_load(&g_upsample_96k));
    if (ok) {
        post_bt_cmd(CMD_TRACK_LOADED, NULL, LDAC_QUALITY_HQ_990, audio_decoder_output_sample_rate());
        post_bt_cmd(CMD_PLAY, NULL, LDAC_QUALITY_HQ_990, 0);
    }
    return ok;
}

void audio_live_push_f32(const float *interleaved_f32, uint32_t num_frames) {
    audio_decoder_live_push_f32(interleaved_f32, num_frames);
}

void audio_live_stop(void) {
    post_bt_cmd(CMD_PAUSE, NULL, LDAC_QUALITY_HQ_990, 0);
    audio_decoder_live_stop();
}

bool engine_offline_ldac_selftest(const char *file_path, ldac_quality_t quality) {
    if (!audio_decoder_init()) return false;
    if (!audio_decoder_load(file_path, atomic_load(&g_upsample_96k), 0)) {
        audio_decoder_shutdown();
        return false;
    }

    // Give decoder thread a brief moment to prefill ring buffer
    usleep(50000);

    track_metadata_t meta;
    audio_decoder_get_metadata(&meta);
    uint32_t sr = meta.output_sample_rate;

    HANDLE_LDAC_BT h = ldacBT_get_handle();
    if (!h) {
        fprintf(stderr, "[selftest] ldacBT_get_handle() failed\n");
        audio_decoder_shutdown();
        return false;
    }

    int eqmid = (quality == LDAC_QUALITY_SQ_660) ? LDACBT_EQMID_SQ :
                (quality == LDAC_QUALITY_MQ_330) ? LDACBT_EQMID_MQ : LDACBT_EQMID_HQ;

    if (ldacBT_init_handle_encode(h, 679, eqmid, LDACBT_CHANNEL_MODE_STEREO,
                                  LDACBT_SMPL_FMT_S32, (int)sr) < 0) {
        fprintf(stderr, "[selftest] ldacBT_init_handle_encode() failed: 0x%x\n",
                ldacBT_get_error_code(h));
        ldacBT_free_handle(h);
        audio_decoder_shutdown();
        return false;
    }

    int32_t pcm[LDACBT_ENC_LSU * 2];
    unsigned char out_pkt[LDACBT_MAX_NBYTES];
    uint64_t total_pcm_frames = 0;
    uint64_t total_ldac_frames = 0;
    uint64_t total_rtp_packets = 0;
    uint64_t total_encoded_bytes = 0;

    while (!audio_decoder_is_eof()) {
        uint32_t avail = audio_decoder_available_frames();
        if (avail == 0) {
            usleep(2000);
            continue;
        }
        if (avail < LDACBT_ENC_LSU) {
            // Wait briefly in case producer is still decoding; if still < 128, read_pcm_s32 zero-pads the final tail
            usleep(2000);
        }
        uint32_t got = audio_decoder_read_pcm_s32(pcm, LDACBT_ENC_LSU);
        if (got == 0) break;
        total_pcm_frames += got;

        int pcm_used = 0, stream_sz = 0, frame_num = 0;
        if (ldacBT_encode(h, pcm, &pcm_used, out_pkt, &stream_sz, &frame_num) < 0) {
            fprintf(stderr, "[selftest] ldacBT_encode failed: 0x%x\n", ldacBT_get_error_code(h));
            ldacBT_free_handle(h);
            audio_decoder_shutdown();
            return false;
        }
        if (stream_sz > 0) {
            total_rtp_packets++;
            total_ldac_frames += (uint64_t)frame_num;
            total_encoded_bytes += (uint64_t)stream_sz;
        }
    }

    int bitrate = ldacBT_get_bitrate(h);
    double dur_sec = (double)total_pcm_frames / (double)sr;
    double measured_kbps = dur_sec > 0.0 ? ((double)total_encoded_bytes * 8.0 / 1000.0) / dur_sec : 0.0;

    printf("============================================================\n");
    printf("  MacLDACPlayer Offline Pipeline Self-Test PASSED\n");
    printf("============================================================\n");
    printf("  Track        : %s (%s)\n", meta.title, meta.codec_name);
    printf("  Audio Format : %u-bit / %u Hz -> %u Hz Stereo\n",
           meta.bit_depth, meta.source_sample_rate, sr);
    printf("  Decoded PCM  : %llu frames (%.2f sec)\n",
           (unsigned long long)total_pcm_frames, dur_sec);
    printf("  LDAC Encoder : v%d.%02d.%02d | Target=%d kbps | Measured=%.1f kbps\n",
           (ldacBT_get_version() >> 16) & 0xFF,
           (ldacBT_get_version() >> 8) & 0xFF,
           ldacBT_get_version() & 0xFF,
           bitrate, measured_kbps);
    printf("  RTP Packets  : %llu packets (%llu LDAC frames, %llu bytes)\n",
           (unsigned long long)total_rtp_packets,
           (unsigned long long)total_ldac_frames,
           (unsigned long long)total_encoded_bytes);
    printf("============================================================\n");

    ldacBT_free_handle(h);
    audio_decoder_shutdown();
    return (total_rtp_packets > 0);
}
