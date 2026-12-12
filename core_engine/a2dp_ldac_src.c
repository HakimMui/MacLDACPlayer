#include "a2dp_ldac_src.h"
#include "audio_decoder.h"
#include "sony_mdr.h"
#include "usb_dongle.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdatomic.h>
#include <mach/mach_time.h>

#include "btstack.h"
#include "btstack_chipset_realtek.h"
#include "classic/a2dp_source.h"
#include "classic/avdtp.h"
#include "classic/avrcp.h"
#include "classic/avrcp_controller.h"
#include "classic/avrcp_target.h"
#include "classic/sdp_server.h"
#include "classic/sdp_util.h"
#include "ldacBT.h"

#define USB_VENDOR_ID_REALTEK 0x0bda
#define LDAC_VENDOR_ID_SONY   0x0000012Du
#define LDAC_CODEC_ID         0x00AAu

// Local LDAC AVDTP Media Codec Capabilities (8 bytes: Vendor[4] + Codec[2] + SF[1] + CM[1])
static const uint8_t g_ldac_codec_capabilities[8] = {
    LDACBT_VENDOR_ID0, LDACBT_VENDOR_ID1, LDACBT_VENDOR_ID2, LDACBT_VENDOR_ID3,
    LDACBT_CODEC_ID0,  LDACBT_CODEC_ID1,
    (uint8_t)(LDACBT_SAMPLING_FREQ_044100 | LDACBT_SAMPLING_FREQ_048000 |
              LDACBT_SAMPLING_FREQ_088200 | LDACBT_SAMPLING_FREQ_096000),
    (uint8_t)(LDACBT_CHANNEL_MODE_MONO | LDACBT_CHANNEL_MODE_DUAL_CHANNEL |
              LDACBT_CHANNEL_MODE_STEREO)
};

static uint8_t g_ldac_codec_config[8] = {
    LDACBT_VENDOR_ID0, LDACBT_VENDOR_ID1, LDACBT_VENDOR_ID2, LDACBT_VENDOR_ID3,
    LDACBT_CODEC_ID0,  LDACBT_CODEC_ID1,
    LDACBT_SAMPLING_FREQ_096000, // 0x04 = 96 kHz
    LDACBT_CHANNEL_MODE_STEREO   // 0x01 = Stereo
};

static uint8_t g_sdp_a2dp_source_record[150];
static uint8_t g_sdp_avrcp_target_record[200];
static uint8_t g_sdp_avrcp_controller_record[200];

static btstack_packet_callback_registration_t g_hci_cb_reg;

// Callbacks to UI / CLI
static on_state_changed_cb g_state_cb = NULL;
static on_device_found_cb  g_dev_cb   = NULL;
static on_telemetry_cb     g_tel_cb   = NULL;
static on_avrcp_action_cb  g_avrcp_cb = NULL;
static on_avrcp_volume_cb  g_avrcp_vol_cb = NULL;

// A2DP & LDAC streaming state
typedef struct {
    uint16_t a2dp_cid;
    uint16_t avrcp_cid;
    uint8_t  local_seid;
    uint8_t  remote_ldac_seid;
    uint8_t  remote_ldac_sf_mask;
    uint8_t  remote_ldac_cm_mask;
    bd_addr_t remote_addr;

    bool     connected;
    bool     stream_established;
    bool     streaming;
    bool     playing;
    bool     scanning;

    int      max_media_payload_size;
    uint32_t active_sample_rate;
    ldac_quality_t requested_quality;
    active_codec_t active_codec;
    uint32_t remote_codecs_mask;
    bool     multipoint_warning;

    // libldac encoder state
    HANDLE_LDAC_BT h_ldac;
    uint8_t  rtp_payload_buf[1 + LDACBT_MAX_NBYTES];
    uint16_t rtp_payload_len;
    uint32_t rtp_timestamp;
    uint32_t samples_in_pending_pkt;
    bool     packet_ready;
    bool     send_requested;

    // Sample-accurate wall-clock pacing & telemetry
    btstack_timer_source_t pacing_timer;
    btstack_timer_source_t telemetry_timer;
    uint64_t stream_start_ns;
    uint64_t total_samples_sent;
    uint64_t last_packet_tx_ns;
    mach_timebase_info_data_t timebase;

    uint64_t packets_sent;
    uint64_t packets_dropped;
    uint64_t link_stalls;
    uint32_t hci_packets_in_flight;
    int32_t  live_eqmid;
    int32_t  live_bitrate_kbps;
    uint64_t last_nocp_ns;
    uint64_t last_stall_ns;
    uint64_t last_abr_step_ns;
} ldac_ctx_t;

static ldac_ctx_t g_ctx;
static _Atomic uint32_t g_locked_stream_rate = 0;
static _Atomic int32_t  g_target_quality = LDAC_QUALITY_HQ_990;
static _Atomic bool     g_quality_dirty = false;

uint32_t a2dp_ldac_get_locked_stream_rate(void) {
    return atomic_load(&g_locked_stream_rate);
}

static inline uint64_t now_ns(void) {
    uint64_t t = mach_absolute_time();
    return (t * g_ctx.timebase.numer) / g_ctx.timebase.denom;
}

static void emit_state(engine_state_t st, const char *msg) {
    if (g_state_cb) {
        g_state_cb(st, msg ? msg : "");
    }
}

static uint8_t sample_rate_to_ldac_bit(uint32_t sr) {
    switch (sr) {
        case 44100: return LDACBT_SAMPLING_FREQ_044100;
        case 48000: return LDACBT_SAMPLING_FREQ_048000;
        case 88200: return LDACBT_SAMPLING_FREQ_088200;
        case 96000: return LDACBT_SAMPLING_FREQ_096000;
        default:    return LDACBT_SAMPLING_FREQ_096000;
    }
}

static uint32_t ldac_bit_to_sample_rate(uint8_t bit) {
    if (bit & LDACBT_SAMPLING_FREQ_096000) return 96000;
    if (bit & LDACBT_SAMPLING_FREQ_088200) return 88200;
    if (bit & LDACBT_SAMPLING_FREQ_048000) return 48000;
    if (bit & LDACBT_SAMPLING_FREQ_044100) return 44100;
    return 96000;
}

static int quality_to_eqmid(ldac_quality_t q) {
    switch (q) {
        case LDAC_QUALITY_HQ_990: return LDACBT_EQMID_HQ;
        case LDAC_QUALITY_SQ_660: return LDACBT_EQMID_SQ;
        case LDAC_QUALITY_MQ_330: return LDACBT_EQMID_MQ;
        case LDAC_QUALITY_ABR:    return LDACBT_EQMID_HQ; // Start HQ, adapt on congestion
        default:                  return LDACBT_EQMID_HQ;
    }
}

static bool init_ldac_encoder(void) {
    if (!g_ctx.h_ldac) {
        g_ctx.h_ldac = ldacBT_get_handle();
        if (!g_ctx.h_ldac) {
            fprintf(stderr, "[a2dp_ldac] ldacBT_get_handle() failed\n");
            return false;
        }
    } else {
        ldacBT_close_handle(g_ctx.h_ldac);
    }

    int enc_mtu = g_ctx.max_media_payload_size + 12;
    if (enc_mtu < 679) enc_mtu = 679;
    if (enc_mtu > 1021) enc_mtu = 1021;

    int eqmid = quality_to_eqmid(g_ctx.requested_quality);
    int rc = ldacBT_init_handle_encode(
        g_ctx.h_ldac,
        enc_mtu,
        eqmid,
        LDACBT_CHANNEL_MODE_STEREO,
        LDACBT_SMPL_FMT_S32,
        (int)g_ctx.active_sample_rate);

    if (rc < 0) {
        fprintf(stderr, "[a2dp_ldac] ldacBT_init_handle_encode failed (err=0x%x, mtu=%d, sr=%u)\n",
                ldacBT_get_error_code(g_ctx.h_ldac), enc_mtu, g_ctx.active_sample_rate);
        return false;
    }

    printf("[a2dp_ldac] libldac initialized: %u Hz, S32 Stereo, MTU=%d, EQMID=%d, Bitrate=%d kbps\n",
           g_ctx.active_sample_rate, enc_mtu, eqmid, ldacBT_get_bitrate(g_ctx.h_ldac));
    g_ctx.live_eqmid = ldacBT_get_eqmid(g_ctx.h_ldac);
    g_ctx.live_bitrate_kbps = ldacBT_get_bitrate(g_ctx.h_ldac);
    g_ctx.packet_ready = false;
    g_ctx.send_requested = false;
    g_ctx.rtp_payload_len = 0;
    g_ctx.samples_in_pending_pkt = 0;
    return true;
}

static void apply_pending_quality_if_needed(void) {
    if (!g_ctx.h_ldac) return;
    if (atomic_exchange(&g_quality_dirty, false)) {
        ldac_quality_t q = (ldac_quality_t)atomic_load(&g_target_quality);
        g_ctx.requested_quality = q;
        int target_eqmid = quality_to_eqmid(q);
        // Step or set directly to target EQMID
        int cur = ldacBT_get_eqmid(g_ctx.h_ldac);
        if (cur != target_eqmid) {
            ldacBT_set_eqmid(g_ctx.h_ldac, target_eqmid);
            int guard = 0;
            while (ldacBT_get_eqmid(g_ctx.h_ldac) != target_eqmid && guard++ < 4) {
                int dir = (ldacBT_get_eqmid(g_ctx.h_ldac) < target_eqmid)
                              ? LDACBT_EQMID_INC_CONNECTION
                              : LDACBT_EQMID_INC_QUALITY;
                if (ldacBT_alter_eqmid_priority(g_ctx.h_ldac, dir) < 0) break;
            }
        }
        g_ctx.live_eqmid = ldacBT_get_eqmid(g_ctx.h_ldac);
        g_ctx.live_bitrate_kbps = ldacBT_get_bitrate(g_ctx.h_ldac);
        printf("[a2dp_ldac] Switched EQMID -> %d (%d kbps)\n",
               g_ctx.live_eqmid, g_ctx.live_bitrate_kbps);
    }
}

static void check_abr_and_stalls(uint64_t now) {
    if (!g_ctx.streaming || !g_ctx.playing || !g_ctx.h_ldac) return;

    bool high_queue = (g_ctx.hci_packets_in_flight >= 10);
    bool nocp_stall = (g_ctx.hci_packets_in_flight > 0 &&
                       g_ctx.last_nocp_ns != 0 &&
                       (now - g_ctx.last_nocp_ns) > 180000000ULL); // > 180ms real RF stall

    if ((high_queue || nocp_stall) && (now - g_ctx.last_stall_ns) > 180000000ULL) {
        g_ctx.link_stalls++;
        g_ctx.last_stall_ns = now;
    }

    if (g_ctx.requested_quality == LDAC_QUALITY_ABR) {
        bool need_step_down = (g_ctx.hci_packets_in_flight >= 9) || nocp_stall;
        if (need_step_down && (now - g_ctx.last_abr_step_ns) > 600000000ULL) {
            if (ldacBT_alter_eqmid_priority(g_ctx.h_ldac, LDACBT_EQMID_INC_CONNECTION) == 0) {
                g_ctx.live_eqmid = ldacBT_get_eqmid(g_ctx.h_ldac);
                g_ctx.live_bitrate_kbps = ldacBT_get_bitrate(g_ctx.h_ldac);
                printf("[a2dp_ldac] ABR step-down -> EQMID=%d (%d kbps) [in_flight=%u, stalls=%llu]\n",
                       g_ctx.live_eqmid, g_ctx.live_bitrate_kbps,
                       g_ctx.hci_packets_in_flight, (unsigned long long)g_ctx.link_stalls);
            }
            g_ctx.last_abr_step_ns = now;
        } else if (!need_step_down &&
                   g_ctx.hci_packets_in_flight <= 4 &&
                   (now - g_ctx.last_stall_ns) > 5000000000ULL &&
                   (now - g_ctx.last_abr_step_ns) > 5000000000ULL) {
            if (ldacBT_alter_eqmid_priority(g_ctx.h_ldac, LDACBT_EQMID_INC_QUALITY) == 0) {
                g_ctx.live_eqmid = ldacBT_get_eqmid(g_ctx.h_ldac);
                g_ctx.live_bitrate_kbps = ldacBT_get_bitrate(g_ctx.h_ldac);
                printf("[a2dp_ldac] ABR step-up -> EQMID=%d (%d kbps)\n",
                       g_ctx.live_eqmid, g_ctx.live_bitrate_kbps);
            }
            g_ctx.last_abr_step_ns = now;
        }
    }
}

static void pacing_timer_handler(btstack_timer_source_t *ts);

static inline uint64_t min_packet_interval_ns(void) {
    // At 96 kHz (512 samples/pkt), nominal interval is 5.333 ms (187.5 pkt/s).
    // Allow 2.0 ms minimum gap during brief RF retry recovery so 5-10 delayed packets
    // smoothly refill the WH-1000XM4 jitter buffer without triggering a wall-clock re-anchor
    // (re-anchoring drops audio time and starves the headphone DAC!).
    if (g_ctx.active_sample_rate >= 88200) return 2000000ULL; // 2.0 ms
    return 2500000ULL;                                        // 2.5 ms
}

static void schedule_next_pacing_tick(void) {
    if (!g_ctx.streaming || !g_ctx.playing || g_ctx.active_sample_rate == 0) return;

    uint64_t now = now_ns();
    if (g_ctx.stream_start_ns == 0) {
        g_ctx.stream_start_ns = now;
        g_ctx.total_samples_sent = 0;
    }

    uint64_t next_due_ns = g_ctx.stream_start_ns +
        ((g_ctx.total_samples_sent * 1000000000ULL) / (uint64_t)g_ctx.active_sample_rate);

    // Enforce minimum spacing from last transmitted packet to prevent burst flooding
    if (g_ctx.last_packet_tx_ns != 0) {
        uint64_t earliest_ns = g_ctx.last_packet_tx_ns + min_packet_interval_ns();
        if (next_due_ns < earliest_ns) {
            next_due_ns = earliest_ns;
        }
    }

    uint32_t delay_ms = 1;
    if (next_due_ns > now) {
        uint64_t diff_ns = next_due_ns - now;
        delay_ms = (uint32_t)(diff_ns / 1000000ULL);
        if (delay_ms < 1) delay_ms = 1;
        if (delay_ms > 20) delay_ms = 20;
    }

    btstack_run_loop_remove_timer(&g_ctx.pacing_timer);
    btstack_run_loop_set_timer_handler(&g_ctx.pacing_timer, pacing_timer_handler);
    btstack_run_loop_set_timer(&g_ctx.pacing_timer, delay_ms);
    btstack_run_loop_add_timer(&g_ctx.pacing_timer);
}

static void encode_until_packet_ready(void) {
    if (!g_ctx.h_ldac || g_ctx.packet_ready) return;

    apply_pending_quality_if_needed();

    int32_t pcm_chunk[LDACBT_ENC_LSU * 2]; // 128 stereo S32 samples
    int guard = 0;
    uint32_t samples_per_ldac_frame = (g_ctx.active_sample_rate >= 88200) ? 256u : 128u;

    while (!g_ctx.packet_ready && guard < 16) {
        guard++;
        if (audio_decoder_available_frames() < LDACBT_ENC_LSU && audio_decoder_is_eof()) {
            // Track finished -> pause cleanly & notify UI to auto-advance queue
            a2dp_ldac_pause();
            if (g_avrcp_cb) g_avrcp_cb(AVRCP_ACTION_TRACK_ENDED);
            return;
        }

        audio_decoder_read_pcm_s32(pcm_chunk, LDACBT_ENC_LSU);

        int pcm_used = 0;
        int stream_sz = 0;
        int frame_num = 0;

        int rc = ldacBT_encode(
            g_ctx.h_ldac,
            pcm_chunk,
            &pcm_used,
            &g_ctx.rtp_payload_buf[1], // Leave byte 0 for LDAC media header
            &stream_sz,
            &frame_num);

        if (rc < 0) {
            fprintf(stderr, "[a2dp_ldac] ldacBT_encode error 0x%x — reinitializing\n",
                    ldacBT_get_error_code(g_ctx.h_ldac));
            init_ldac_encoder();
            return;
        }

        if (stream_sz > 0 && frame_num > 0) {
            g_ctx.rtp_payload_buf[0] = (uint8_t)(frame_num & 0x0F);
            g_ctx.rtp_payload_len = (uint16_t)(1 + stream_sz);
            g_ctx.samples_in_pending_pkt = (uint32_t)frame_num * samples_per_ldac_frame;
            g_ctx.packet_ready = true;
            g_ctx.live_eqmid = ldacBT_get_eqmid(g_ctx.h_ldac);
            g_ctx.live_bitrate_kbps = ldacBT_get_bitrate(g_ctx.h_ldac);
        }
    }
}

static void pacing_timer_handler(btstack_timer_source_t *ts) {
    (void)ts;
    if (!g_ctx.streaming || !g_ctx.playing || g_ctx.active_sample_rate == 0) return;

    uint64_t now = now_ns();
    check_abr_and_stalls(now);
    if (g_ctx.stream_start_ns == 0) {
        g_ctx.stream_start_ns = now;
        g_ctx.total_samples_sent = 0;
    }

    uint64_t elapsed_ns = (now > g_ctx.stream_start_ns) ? (now - g_ctx.stream_start_ns) : 0;
    uint64_t expected_samples = (elapsed_ns * (uint64_t)g_ctx.active_sample_rate) / 1000000000ULL;

    // Only re-anchor wall-clock on a genuine major stall (>250 ms, e.g. OS sleep or severe RF loss).
    // Normal 30-80 ms RF retries are absorbed by the WH-1000XM4 jitter buffer and smoothly caught up!
    uint64_t max_lag_samples = ((uint64_t)g_ctx.active_sample_rate * 250ULL) / 1000ULL;
    if (expected_samples > g_ctx.total_samples_sent + max_lag_samples) {
        g_ctx.stream_start_ns = now;
        g_ctx.total_samples_sent = 0;
        expected_samples = 0;
    }

    bool spacing_ok = (g_ctx.last_packet_tx_ns == 0) ||
                      ((now - g_ctx.last_packet_tx_ns) >= min_packet_interval_ns());

    // Allow a 1.0 ms lookahead window so 1 ms POSIX timer quantization (e.g. waking at 5.0 ms
    // for a 5.333 ms packet) transmits immediately instead of sleeping to 6.0+ ms and drifting
    // below 187.5 pkt/s. Let BTstack's exact hardware ACL credit manager gate HCI slots.
    uint64_t lookahead_samples = g_ctx.active_sample_rate / 1000ULL;

    if (g_ctx.total_samples_sent <= (expected_samples + lookahead_samples) && spacing_ok) {
        if (!g_ctx.packet_ready) {
            encode_until_packet_ready();
        }
        if (g_ctx.packet_ready && !g_ctx.send_requested) {
            g_ctx.send_requested = true;
            a2dp_source_stream_endpoint_request_can_send_now(g_ctx.a2dp_cid, g_ctx.local_seid);
        }
    }

    schedule_next_pacing_tick();
}

static void telemetry_timer_handler(btstack_timer_source_t *ts) {
    if (g_tel_cb) {
        stream_telemetry_t tel;
        memset(&tel, 0, sizeof(tel));
        tel.sample_rate = g_ctx.active_sample_rate ? g_ctx.active_sample_rate : audio_decoder_output_sample_rate();
        tel.bit_depth = audio_decoder_bit_depth();
        tel.active_bitrate = (uint32_t)(g_ctx.live_bitrate_kbps > 0 ? g_ctx.live_bitrate_kbps : 0) * 1000u;
        tel.position_ms = audio_decoder_position_ms();
        tel.duration_ms = audio_decoder_duration_ms();
        tel.buffer_fill_pct = audio_decoder_fill_pct();
        tel.packets_sent = g_ctx.packets_sent;
        tel.packets_dropped = g_ctx.packets_dropped;
        tel.link_stalls = g_ctx.link_stalls;
        tel.hci_packets_in_flight = g_ctx.hci_packets_in_flight;
        tel.active_eqmid = g_ctx.h_ldac ? ldacBT_get_eqmid(g_ctx.h_ldac) : quality_to_eqmid(g_ctx.requested_quality);
        tel.is_playing = g_ctx.playing;
        tel.active_codec = g_ctx.active_codec;
        tel.remote_codecs_mask = g_ctx.remote_codecs_mask;
        tel.multipoint_warning = g_ctx.multipoint_warning;
        sony_mdr_get_status(&tel.battery_percent, &tel.is_charging, &tel.mdr_connected, &tel.dsee_enabled, &tel.dsee_active);
        sony_mdr_get_firmware_version(tel.firmware_version, sizeof(tel.firmware_version));
        tel.avrcp_connected = (g_ctx.avrcp_cid != 0);
        g_tel_cb(tel);
    }

    btstack_run_loop_set_timer(ts, 250);
    btstack_run_loop_add_timer(ts);
}

static void parse_eir_name(const uint8_t *eir, uint8_t eir_len, char *name_out, size_t name_sz) {
    ad_context_t context;
    for (ad_iterator_init(&context, eir_len, eir); ad_iterator_has_more(&context); ad_iterator_next(&context)) {
        uint8_t data_type = ad_iterator_get_data_type(&context);
        uint8_t size = ad_iterator_get_data_len(&context);
        const uint8_t *data = ad_iterator_get_data(&context);
        if (data_type == BLUETOOTH_DATA_TYPE_COMPLETE_LOCAL_NAME ||
            data_type == BLUETOOTH_DATA_TYPE_SHORTENED_LOCAL_NAME) {
            size_t copy_len = (size < name_sz - 1) ? size : (name_sz - 1);
            memcpy(name_out, data, copy_len);
            name_out[copy_len] = '\0';
            if (data_type == BLUETOOTH_DATA_TYPE_COMPLETE_LOCAL_NAME) break;
        }
    }
}

static void hci_packet_handler(uint8_t packet_type, uint16_t channel, uint8_t *packet, uint16_t size) {
    (void)channel;
    (void)size;
    if (packet_type != HCI_EVENT_PACKET) return;

    uint8_t event = hci_event_packet_get_type(packet);
    switch (event) {
        case HCI_EVENT_TRANSPORT_USB_INFO: {
            uint16_t vid = hci_event_transport_usb_info_get_vendor_id(packet);
            uint16_t pid = hci_event_transport_usb_info_get_product_id(packet);
            printf("[a2dp_ldac] HCI USB Transport attached: 0x%04x:0x%04x\n", vid, pid);
            if (vid == USB_VENDOR_ID_REALTEK) {
                btstack_chipset_realtek_set_product_id(pid);
                hci_set_chipset(btstack_chipset_realtek_instance());
                hci_enable_custom_pre_init();
            }
            break;
        }

        case BTSTACK_EVENT_STATE: {
            uint8_t st = btstack_event_state_get_state(packet);
            if (st == HCI_STATE_WORKING) {
                bd_addr_t local_addr;
                gap_local_bd_addr(local_addr);
                usb_dongle_setup_tlv(local_addr);
                char msg[128];
                snprintf(msg, sizeof(msg), "RTL8761B Ready (%s)", bd_addr_to_str(local_addr));
                printf("[a2dp_ldac] %s\n", msg);
                emit_state(ENGINE_STATE_DONGLE_READY, msg);
            } else if (st == HCI_STATE_OFF) {
                usb_dongle_teardown_tlv();
                emit_state(ENGINE_STATE_IDLE, "Bluetooth stack stopped");
            }
            break;
        }

        case GAP_EVENT_INQUIRY_RESULT: {
            bd_addr_t addr;
            gap_event_inquiry_result_get_bd_addr(packet, addr);
            uint32_t cod = gap_event_inquiry_result_get_class_of_device(packet);
            int8_t rssi = gap_event_inquiry_result_get_rssi_available(packet)
                              ? (int8_t)gap_event_inquiry_result_get_rssi(packet)
                              : 0;

            bt_device_info_t dev;
            memset(&dev, 0, sizeof(dev));
            snprintf(dev.mac_addr, sizeof(dev.mac_addr), "%s", bd_addr_to_str(addr));
            snprintf(dev.name, sizeof(dev.name), "Bluetooth Device (%s)", dev.mac_addr);
            dev.rssi = rssi;
            dev.class_of_device = cod;

            if (gap_event_inquiry_result_get_name_available(packet)) {
                uint8_t nlen = gap_event_inquiry_result_get_name_len(packet);
                const uint8_t *name = gap_event_inquiry_result_get_name(packet);
                size_t cp = (nlen < sizeof(dev.name) - 1) ? nlen : sizeof(dev.name) - 1;
                memcpy(dev.name, name, cp);
                dev.name[cp] = '\0';
            }

            if (g_dev_cb) {
                g_dev_cb(dev);
            }
            break;
        }

        case GAP_EVENT_INQUIRY_COMPLETE: {
            g_ctx.scanning = false;
            if (!g_ctx.connected) {
                emit_state(ENGINE_STATE_DONGLE_READY, "Scan complete");
            }
            break;
        }

        case HCI_EVENT_NUMBER_OF_COMPLETED_PACKETS: {
            if (size >= 3) {
                uint8_t num_handles = packet[2];
                uint32_t completed_total = 0;
                uint16_t offset = 3;
                for (uint8_t i = 0; i < num_handles && (offset + 4) <= size; i++) {
                    offset += 2; // skip handle
                    completed_total += little_endian_read_16(packet, offset);
                    offset += 2;
                }
                if (completed_total <= g_ctx.hci_packets_in_flight) {
                    g_ctx.hci_packets_in_flight -= completed_total;
                } else {
                    g_ctx.hci_packets_in_flight = 0;
                }
                uint64_t now = now_ns();
                if (g_ctx.streaming && g_ctx.playing && g_ctx.last_nocp_ns != 0 &&
                    (now - g_ctx.last_nocp_ns) > 180000000ULL &&
                    (now - g_ctx.last_stall_ns) > 180000000ULL) {
                    g_ctx.link_stalls++;
                    g_ctx.last_stall_ns = now;
                }
                g_ctx.last_nocp_ns = now;
            }
            break;
        }

        case HCI_EVENT_PIN_CODE_REQUEST: {
            bd_addr_t addr;
            hci_event_pin_code_request_get_bd_addr(packet, addr);
            gap_pin_code_response(addr, "0000");
            break;
        }

        case HCI_EVENT_USER_CONFIRMATION_REQUEST: {
            bd_addr_t addr;
            hci_event_user_confirmation_request_get_bd_addr(packet, addr);
            printf("[a2dp_ldac] Auto-confirming SSP pairing with %s\n", bd_addr_to_str(addr));
            gap_ssp_confirmation_response(addr);
            break;
        }

        default:
            break;
    }
}

static void a2dp_packet_handler(uint8_t packet_type, uint16_t channel, uint8_t *packet, uint16_t size) {
    (void)channel;
    (void)size;
    if (packet_type != HCI_EVENT_PACKET) return;
    if (hci_event_packet_get_type(packet) != HCI_EVENT_A2DP_META) return;

    uint8_t subevent = hci_event_a2dp_meta_get_subevent_code(packet);
    switch (subevent) {
        case A2DP_SUBEVENT_SIGNALING_CONNECTION_ESTABLISHED: {
            uint8_t status = a2dp_subevent_signaling_connection_established_get_status(packet);
            if (status != ERROR_CODE_SUCCESS) {
                char msg[96];
                snprintf(msg, sizeof(msg), "A2DP signaling failed (status 0x%02x)", status);
                emit_state(ENGINE_STATE_ERROR, msg);
                g_ctx.connected = false;
                break;
            }
            g_ctx.a2dp_cid = a2dp_subevent_signaling_connection_established_get_a2dp_cid(packet);
            g_ctx.connected = true;
            g_ctx.remote_ldac_seid = 0;
            g_ctx.remote_codecs_mask = 0;
            g_ctx.active_codec = CODEC_NONE;
            printf("[a2dp_ldac] Signaling established (cid=0x%04x). Discovering codecs...\n", g_ctx.a2dp_cid);
            emit_state(ENGINE_STATE_CONNECTING, "Checking headphone codecs (LDAC / AAC / SBC)...");
            break;
        }

        case A2DP_SUBEVENT_SIGNALING_MEDIA_CODEC_SBC_CAPABILITY: {
            g_ctx.remote_codecs_mask |= REMOTE_CODEC_BIT_SBC;
            printf("[a2dp_ldac] Remote capability: SBC\n");
            break;
        }

        case A2DP_SUBEVENT_SIGNALING_MEDIA_CODEC_MPEG_AAC_CAPABILITY: {
            g_ctx.remote_codecs_mask |= REMOTE_CODEC_BIT_AAC;
            printf("[a2dp_ldac] Remote capability: AAC\n");
            break;
        }

        case A2DP_SUBEVENT_SIGNALING_MEDIA_CODEC_OTHER_CAPABILITY: {
            uint8_t r_seid = a2dp_subevent_signaling_media_codec_other_capability_get_remote_seid(packet);
            const uint8_t *info = a2dp_subevent_signaling_media_codec_other_capability_get_media_codec_information(packet);
            uint8_t info_len = a2dp_subevent_signaling_media_codec_other_capability_get_media_codec_information_len(packet);
            if (info_len >= 8) {
                uint32_t vendor_id = little_endian_read_32(info, 0);
                uint16_t codec_id  = little_endian_read_16(info, 4);
                if (vendor_id == LDAC_VENDOR_ID_SONY && codec_id == LDAC_CODEC_ID) {
                    g_ctx.remote_codecs_mask |= REMOTE_CODEC_BIT_LDAC;
                    g_ctx.remote_ldac_seid    = r_seid;
                    g_ctx.remote_ldac_sf_mask = info[6];
                    g_ctx.remote_ldac_cm_mask = info[7];
                    printf("[a2dp_ldac] Found Sony LDAC Sink SEP %u (SF=0x%02x, CM=0x%02x)\n",
                           r_seid, info[6], info[7]);
                } else if (vendor_id == 0x0000004Fu || vendor_id == 0x000000D7u) {
                    g_ctx.remote_codecs_mask |= REMOTE_CODEC_BIT_APTX;
                }
            }
            break;
        }

        case A2DP_SUBEVENT_SIGNALING_CAPABILITIES_COMPLETE: {
            if (g_ctx.remote_ldac_seid == 0) {
                g_ctx.active_codec = CODEC_NONE;
                g_ctx.multipoint_warning = true;
                printf("[a2dp_ldac] Remote device did NOT advertise Sony LDAC (mask=0x%x)!\n", g_ctx.remote_codecs_mask);
                emit_state(ENGINE_STATE_ERROR,
                           "LDAC tidak tersedia di headphone (hanya SBC/AAC). Jika pakai WH-1000XM4, matikan Multipoint di Sony Sound Connect!");
                break;
            }
            g_ctx.multipoint_warning = false;

            // Always negotiate LDAC at 96 kHz / 990 kbps HQ so Hi-Res 96 kHz & DSD tracks are never downsampled to 44.1 kHz
            uint32_t desired_sr = 96000;
            uint8_t desired_bit = sample_rate_to_ldac_bit(desired_sr);
            uint8_t chosen_bit  = (g_ctx.remote_ldac_sf_mask & desired_bit)
                                      ? desired_bit
                                      : (g_ctx.remote_ldac_sf_mask & 0x3C);
            if (chosen_bit == 0) chosen_bit = LDACBT_SAMPLING_FREQ_096000;

            g_ctx.active_sample_rate = ldac_bit_to_sample_rate(chosen_bit);
            g_ldac_codec_config[6] = sample_rate_to_ldac_bit(g_ctx.active_sample_rate);
            g_ldac_codec_config[7] = LDACBT_CHANNEL_MODE_STEREO;

            printf("[a2dp_ldac] Configuring LDAC SEP %u -> %u Hz Stereo\n",
                   g_ctx.remote_ldac_seid, g_ctx.active_sample_rate);

            uint8_t status = a2dp_source_set_config_other(
                g_ctx.a2dp_cid,
                g_ctx.local_seid,
                g_ctx.remote_ldac_seid,
                g_ldac_codec_config,
                sizeof(g_ldac_codec_config));
            if (status != ERROR_CODE_SUCCESS) {
                fprintf(stderr, "[a2dp_ldac] a2dp_source_set_config_other failed: 0x%02x\n", status);
            }
            break;
        }

        case A2DP_SUBEVENT_STREAM_ESTABLISHED: {
            uint8_t status = a2dp_subevent_stream_established_get_status(packet);
            if (status != ERROR_CODE_SUCCESS) {
                char msg[96];
                snprintf(msg, sizeof(msg), "LDAC stream open failed (0x%02x)", status);
                emit_state(ENGINE_STATE_ERROR, msg);
                break;
            }
            g_ctx.local_seid = a2dp_subevent_stream_established_get_local_seid(packet);
            g_ctx.stream_established = true;
            g_ctx.max_media_payload_size = a2dp_max_media_payload_size(g_ctx.a2dp_cid, g_ctx.local_seid);
            printf("[a2dp_ldac] LDAC stream established! Max payload=%d bytes\n", g_ctx.max_media_payload_size);
            // Disable background Page Scan while connected so Realtek radio never pauses 990 kbps TX
            gap_connectable_control(0);

            if (!init_ldac_encoder()) {
                emit_state(ENGINE_STATE_ERROR, "Failed to initialize libldac encoder");
                break;
            }

            g_ctx.active_codec = CODEC_LDAC;
            atomic_store(&g_locked_stream_rate, g_ctx.active_sample_rate);
            char msg[128];
            snprintf(msg, sizeof(msg), "Connected • LDAC %u Hz • %d kbps",
                     g_ctx.active_sample_rate, ldacBT_get_bitrate(g_ctx.h_ldac));
            emit_state(ENGINE_STATE_CONNECTED_READY, msg);

            // Open parallel Sony MDR v1 RFCOMM channel for EQ / ANC / Battery / DSEE
            sony_mdr_connect(g_ctx.remote_addr);

            // Open AVRCP connection for headphone touch controls & hardware Absolute Volume sync
            if (g_ctx.avrcp_cid == 0) {
                uint8_t avrcp_st = avrcp_connect(g_ctx.remote_addr, &g_ctx.avrcp_cid);
                printf("[a2dp_ldac] Initiating AVRCP connect (status=0x%02x, cid=0x%04x)\n",
                       avrcp_st, g_ctx.avrcp_cid);
            }

            if (g_ctx.playing) {
                a2dp_source_start_stream(g_ctx.a2dp_cid, g_ctx.local_seid);
            }
            break;
        }

        case A2DP_SUBEVENT_STREAM_STARTED: {
            g_ctx.streaming = true;
            g_ctx.stream_start_ns = now_ns();
            g_ctx.total_samples_sent = 0;
            g_ctx.last_packet_tx_ns = 0;
            g_ctx.hci_packets_in_flight = 0;
            g_ctx.last_nocp_ns = g_ctx.stream_start_ns;
            g_ctx.last_stall_ns = g_ctx.stream_start_ns;
            g_ctx.last_abr_step_ns = g_ctx.stream_start_ns;
            g_ctx.send_requested = false;
            emit_state(ENGINE_STATE_STREAMING, "Streaming LDAC Hi-Res Audio");
            schedule_next_pacing_tick();
            break;
        }

        case A2DP_SUBEVENT_STREAM_SUSPENDED: {
            g_ctx.streaming = false;
            g_ctx.send_requested = false;
            btstack_run_loop_remove_timer(&g_ctx.pacing_timer);
            if (g_ctx.playing && g_ctx.stream_established) {
                // Next track was already queued (auto-next) while SUSPEND was in-flight -> resume immediately!
                a2dp_source_start_stream(g_ctx.a2dp_cid, g_ctx.local_seid);
            } else {
                emit_state(ENGINE_STATE_CONNECTED_READY, "Paused");
            }
            break;
        }

        case A2DP_SUBEVENT_STREAM_RELEASED:
        case A2DP_SUBEVENT_SIGNALING_CONNECTION_RELEASED: {
            g_ctx.streaming = false;
            g_ctx.stream_established = false;
            g_ctx.connected = false;
            g_ctx.playing = false;
            g_ctx.send_requested = false;
            g_ctx.active_codec = CODEC_NONE;
            g_ctx.remote_codecs_mask = 0;
            g_ctx.multipoint_warning = false;
            g_ctx.packets_sent = 0;
            g_ctx.packets_dropped = 0;
            g_ctx.link_stalls = 0;
            g_ctx.hci_packets_in_flight = 0;
            atomic_store(&g_locked_stream_rate, 0);
            if (g_ctx.avrcp_cid != 0) {
                avrcp_disconnect(g_ctx.avrcp_cid);
                g_ctx.avrcp_cid = 0;
            }
            sony_mdr_disconnect();
            btstack_run_loop_remove_timer(&g_ctx.pacing_timer);
            // Re-enable Page Scan when idle so paired headphones can auto-reconnect
            gap_connectable_control(1);
            emit_state(ENGINE_STATE_DONGLE_READY, "Headphone disconnected");
            break;
        }

        case A2DP_SUBEVENT_STREAMING_CAN_SEND_MEDIA_PACKET_NOW: {
            g_ctx.send_requested = false;
            if (!g_ctx.streaming || !g_ctx.packet_ready) break;

            uint8_t status = a2dp_source_stream_send_media_payload_rtp(
                g_ctx.a2dp_cid,
                g_ctx.local_seid,
                0,
                g_ctx.rtp_timestamp,
                g_ctx.rtp_payload_buf,
                g_ctx.rtp_payload_len);

            if (status == ERROR_CODE_SUCCESS) {
                g_ctx.rtp_timestamp += g_ctx.samples_in_pending_pkt;
                g_ctx.total_samples_sent += g_ctx.samples_in_pending_pkt;
                g_ctx.last_packet_tx_ns = now_ns();
                g_ctx.samples_in_pending_pkt = 0;
                g_ctx.packet_ready = false;
                g_ctx.packets_sent++;
                g_ctx.hci_packets_in_flight++;
                schedule_next_pacing_tick();
            } else {
                g_ctx.packets_dropped++;
                check_abr_and_stalls(now_ns());
            }
            break;
        }

        default:
            break;
    }
}

static void avrcp_core_packet_handler(uint8_t packet_type, uint16_t channel, uint8_t *packet, uint16_t size) {
    (void)channel;
    (void)size;
    if (packet_type != HCI_EVENT_PACKET) return;
    if (hci_event_packet_get_type(packet) != HCI_EVENT_AVRCP_META) return;

    uint8_t subevent = hci_event_avrcp_meta_get_subevent_code(packet);
    switch (subevent) {
        case AVRCP_SUBEVENT_CONNECTION_ESTABLISHED: {
            uint8_t status = avrcp_subevent_connection_established_get_status(packet);
            uint16_t cid   = avrcp_subevent_connection_established_get_avrcp_cid(packet);
            if (status == ERROR_CODE_SUCCESS) {
                g_ctx.avrcp_cid = cid;
                printf("[a2dp_ldac] AVRCP connected! cid=0x%04x (enabling Touch Controls & Absolute Volume)\n", cid);
                avrcp_target_support_event(cid, AVRCP_NOTIFICATION_EVENT_PLAYBACK_STATUS_CHANGED);
                avrcp_target_set_playback_status(cid, g_ctx.playing ? AVRCP_PLAYBACK_STATUS_PLAYING : AVRCP_PLAYBACK_STATUS_PAUSED);
                avrcp_controller_enable_notification(cid, AVRCP_NOTIFICATION_EVENT_VOLUME_CHANGED);
            } else {
                printf("[a2dp_ldac] AVRCP connect failed (status=0x%02x)\n", status);
                g_ctx.avrcp_cid = 0;
            }
            break;
        }
        case AVRCP_SUBEVENT_CONNECTION_RELEASED: {
            printf("[a2dp_ldac] AVRCP disconnected\n");
            g_ctx.avrcp_cid = 0;
            break;
        }
        default:
            break;
    }
}

static void avrcp_controller_packet_handler(uint8_t packet_type, uint16_t channel, uint8_t *packet, uint16_t size) {
    (void)channel;
    (void)size;
    if (packet_type != HCI_EVENT_PACKET) return;
    if (hci_event_packet_get_type(packet) != HCI_EVENT_AVRCP_META) return;

    uint8_t subevent = hci_event_avrcp_meta_get_subevent_code(packet);
    switch (subevent) {
        case AVRCP_SUBEVENT_NOTIFICATION_VOLUME_CHANGED: {
            uint8_t vol = avrcp_subevent_notification_volume_changed_get_absolute_volume(packet);
            printf("[a2dp_ldac] WH-1000XM4 Hardware Volume Changed: %u/127 (%u%%)\n",
                   vol, (unsigned)((vol * 100u) / 127u));
            if (g_avrcp_vol_cb) g_avrcp_vol_cb(vol);
            break;
        }
        case AVRCP_SUBEVENT_SET_ABSOLUTE_VOLUME_RESPONSE: {
            uint8_t vol = avrcp_subevent_set_absolute_volume_response_get_absolute_volume(packet);
            printf("[a2dp_ldac] WH-1000XM4 Confirmed Hardware Volume: %u/127\n", vol);
            break;
        }
        default:
            break;
    }
}

static void avrcp_target_packet_handler(uint8_t packet_type, uint16_t channel, uint8_t *packet, uint16_t size) {
    (void)channel;
    (void)size;
    if (packet_type != HCI_EVENT_PACKET) return;
    if (hci_event_packet_get_type(packet) != HCI_EVENT_AVRCP_META) return;

    uint8_t subevent = hci_event_avrcp_meta_get_subevent_code(packet);
    if (subevent == AVRCP_SUBEVENT_PLAY_STATUS_QUERY) {
        if (g_ctx.avrcp_cid != 0) {
            avrcp_target_play_status(
                g_ctx.avrcp_cid,
                (uint32_t)audio_decoder_duration_ms(),
                (uint32_t)audio_decoder_position_ms(),
                g_ctx.playing ? AVRCP_PLAYBACK_STATUS_PLAYING : AVRCP_PLAYBACK_STATUS_PAUSED);
        }
        return;
    }

    if (subevent == AVRCP_SUBEVENT_OPERATION) {
        avrcp_operation_id_t op = (avrcp_operation_id_t)avrcp_subevent_operation_get_operation_id(packet);
        uint8_t button_pressed = avrcp_subevent_operation_get_button_pressed(packet);
        if (!button_pressed) return; // Act on press only

        printf("[a2dp_ldac] WH-1000XM4 Touch Control op=0x%02x\n", (unsigned)op);
        switch (op) {
            case AVRCP_OPERATION_ID_PLAY:
                if (g_avrcp_cb) g_avrcp_cb(AVRCP_ACTION_PLAY);
                break;
            case AVRCP_OPERATION_ID_PAUSE:
                if (g_avrcp_cb) g_avrcp_cb(AVRCP_ACTION_PAUSE);
                break;
            case AVRCP_OPERATION_ID_STOP:
                if (g_avrcp_cb) g_avrcp_cb(AVRCP_ACTION_STOP);
                break;
            case AVRCP_OPERATION_ID_FORWARD:
                if (g_avrcp_cb) g_avrcp_cb(AVRCP_ACTION_NEXT);
                break;
            case AVRCP_OPERATION_ID_BACKWARD:
                if (g_avrcp_cb) g_avrcp_cb(AVRCP_ACTION_PREV);
                break;
            case AVRCP_OPERATION_ID_VOLUME_UP:
                if (g_avrcp_cb) g_avrcp_cb(AVRCP_ACTION_VOLUME_UP);
                break;
            case AVRCP_OPERATION_ID_VOLUME_DOWN:
                if (g_avrcp_cb) g_avrcp_cb(AVRCP_ACTION_VOLUME_DOWN);
                break;
            default:
                break;
        }
    }
}

void a2dp_ldac_init(on_state_changed_cb state_cb,
                    on_device_found_cb dev_cb,
                    on_telemetry_cb tel_cb) {
    memset(&g_ctx, 0, sizeof(g_ctx));
    mach_timebase_info(&g_ctx.timebase);
    g_ctx.requested_quality = LDAC_QUALITY_HQ_990;
    g_ctx.active_sample_rate = 96000;

    g_state_cb = state_cb;
    g_dev_cb   = dev_cb;
    g_tel_cb   = tel_cb;

    // GAP Classic setup (SSP Just Works)
    gap_set_local_name("MacLDACPlayer");
    gap_set_class_of_device(0x200408); // Audio Source / Capturing
    gap_discoverable_control(0); // Hidden from Nearby Devices; still connectable for paired headphones
    // Keep dongle as Bluetooth Central/Master & disable Sniff/Hold/Park power-saving modes for rock-solid 990 kbps
    gap_set_allow_role_switch(false);
    gap_set_default_link_policy_settings(0);
    hci_set_master_slave_policy(0);
    // Keep all EDR packet types enabled (3-DH5 + 2-DH5): live telemetry proved 3-DH5 cuts Realtek
    // RTL8761BU NOCP latency from 35-46 ms down to 24-28 ms (2x more retry headroom for 990 kbps!)
    hci_enable_acl_packet_types(ACL_PACKET_TYPES_ALL);
    gap_ssp_set_io_capability(SSP_IO_CAPABILITY_NO_INPUT_NO_OUTPUT);
    gap_ssp_set_auto_accept(1);
    hci_set_inquiry_mode(INQUIRY_MODE_RSSI_AND_EIR);

    // Register HCI callback
    g_hci_cb_reg.callback = &hci_packet_handler;
    hci_add_event_handler(&g_hci_cb_reg);

    // L2CAP & SDP
    l2cap_init();
    sdp_init();

    // A2DP Source + LDAC Vendor-Specific SEP
    a2dp_source_init();
    a2dp_source_register_packet_handler(&a2dp_packet_handler);

    avdtp_stream_endpoint_t *sep = a2dp_source_create_stream_endpoint(
        AVDTP_AUDIO,
        AVDTP_CODEC_NON_A2DP,
        g_ldac_codec_capabilities,
        sizeof(g_ldac_codec_capabilities),
        g_ldac_codec_config,
        sizeof(g_ldac_codec_config));
    if (sep) {
        g_ctx.local_seid = avdtp_local_seid(sep);
        printf("[a2dp_ldac] Registered Local LDAC Source SEP (SEID=%u)\n", g_ctx.local_seid);
    }

    memset(g_sdp_a2dp_source_record, 0, sizeof(g_sdp_a2dp_source_record));
    a2dp_source_create_sdp_record(g_sdp_a2dp_source_record, sdp_create_service_record_handle(),
                                  1, "MacLDACPlayer Source", "MacLDACPlayer");
    sdp_register_service(g_sdp_a2dp_source_record);

    // AVRCP Core + Controller (Absolute Volume) + Target (Touch Controls: Play/Pause/Next/Prev)
    avrcp_init();
    avrcp_register_packet_handler(&avrcp_core_packet_handler);
    avrcp_controller_init();
    avrcp_controller_register_packet_handler(&avrcp_controller_packet_handler);
    avrcp_target_init();
    avrcp_target_register_packet_handler(&avrcp_target_packet_handler);
    memset(g_sdp_avrcp_target_record, 0, sizeof(g_sdp_avrcp_target_record));
    avrcp_target_create_sdp_record(g_sdp_avrcp_target_record, sdp_create_service_record_handle(),
                                   AVRCP_FEATURE_MASK_CATEGORY_PLAYER_OR_RECORDER,
                                   "MacLDACPlayer AVRCP Target", "MacLDACPlayer");
    sdp_register_service(g_sdp_avrcp_target_record);
    memset(g_sdp_avrcp_controller_record, 0, sizeof(g_sdp_avrcp_controller_record));
    avrcp_controller_create_sdp_record(g_sdp_avrcp_controller_record, sdp_create_service_record_handle(),
                                       AVRCP_FEATURE_MASK_CATEGORY_MONITOR_OR_AMPLIFIER,
                                       "MacLDACPlayer AVRCP Controller", "MacLDACPlayer");
    sdp_register_service(g_sdp_avrcp_controller_record);

    // RFCOMM + Sony MDR v1 DSP Controller
    rfcomm_init();
    sony_mdr_init(NULL);

    // Start 4Hz telemetry timer
    btstack_run_loop_set_timer_handler(&g_ctx.telemetry_timer, telemetry_timer_handler);
    btstack_run_loop_set_timer(&g_ctx.telemetry_timer, 250);
    btstack_run_loop_add_timer(&g_ctx.telemetry_timer);
}

void a2dp_ldac_set_avrcp_cb(on_avrcp_action_cb avrcp_cb) {
    g_avrcp_cb = avrcp_cb;
}

void a2dp_ldac_set_avrcp_volume_cb(on_avrcp_volume_cb vol_cb) {
    g_avrcp_vol_cb = vol_cb;
}

void a2dp_ldac_set_avrcp_volume(uint8_t volume_0_127) {
    if (volume_0_127 > 127) volume_0_127 = 127;
    if (g_ctx.avrcp_cid != 0) {
        avrcp_controller_set_absolute_volume(g_ctx.avrcp_cid, volume_0_127);
    }
}

void a2dp_ldac_start_scan(void) {
    if (g_ctx.scanning) return;
    g_ctx.scanning = true;
    emit_state(ENGINE_STATE_SCANNING, "Scanning for Bluetooth audio devices...");
    gap_inquiry_start(10); // ~12.8 seconds
}

void a2dp_ldac_stop_scan(void) {
    if (!g_ctx.scanning) return;
    g_ctx.scanning = false;
    gap_inquiry_stop();
    if (!g_ctx.connected) {
        emit_state(ENGINE_STATE_DONGLE_READY, "Scan stopped");
    }
}

void a2dp_ldac_connect(const char *mac_addr) {
    if (!mac_addr) return;
    if (g_ctx.scanning) {
        gap_inquiry_stop();
        g_ctx.scanning = false;
    }
    if (!sscanf_bd_addr(mac_addr, g_ctx.remote_addr)) {
        emit_state(ENGINE_STATE_ERROR, "Invalid Bluetooth MAC address format");
        return;
    }
    char msg[96];
    snprintf(msg, sizeof(msg), "Connecting to %s...", mac_addr);
    emit_state(ENGINE_STATE_CONNECTING, msg);

    uint8_t status = a2dp_source_establish_stream(g_ctx.remote_addr, &g_ctx.a2dp_cid);
    if (status != ERROR_CODE_SUCCESS) {
        snprintf(msg, sizeof(msg), "Failed to initiate connection (0x%02x)", status);
        emit_state(ENGINE_STATE_ERROR, msg);
    }
}

void a2dp_ldac_disconnect(void) {
    g_ctx.playing = false;
    g_ctx.streaming = false;
    sony_mdr_disconnect();
    btstack_run_loop_remove_timer(&g_ctx.pacing_timer);
    if (g_ctx.connected && g_ctx.a2dp_cid != 0) {
        a2dp_source_disconnect(g_ctx.a2dp_cid);
    }
}

void a2dp_ldac_forget_device(const char *mac_addr) {
    if (!mac_addr) return;
    bd_addr_t addr;
    if (sscanf_bd_addr(mac_addr, addr)) {
        gap_drop_link_key_for_bd_addr(addr);
        printf("[a2dp_ldac] Dropped link key for %s\n", mac_addr);
    }
}

void a2dp_ldac_play(void) {
    g_ctx.playing = true;
    if (g_ctx.avrcp_cid != 0) {
        avrcp_target_set_playback_status(g_ctx.avrcp_cid, AVRCP_PLAYBACK_STATUS_PLAYING);
    }
    if (g_ctx.stream_established && !g_ctx.streaming) {
        a2dp_source_start_stream(g_ctx.a2dp_cid, g_ctx.local_seid);
    } else if (g_ctx.streaming) {
        schedule_next_pacing_tick();
    }
}

void a2dp_ldac_pause(void) {
    g_ctx.playing = false;
    if (g_ctx.avrcp_cid != 0) {
        avrcp_target_set_playback_status(g_ctx.avrcp_cid, AVRCP_PLAYBACK_STATUS_PAUSED);
    }
    btstack_run_loop_remove_timer(&g_ctx.pacing_timer);
    if (g_ctx.stream_established && g_ctx.streaming) {
        a2dp_source_pause_stream(g_ctx.a2dp_cid, g_ctx.local_seid);
    }
}

void a2dp_ldac_set_quality(ldac_quality_t quality) {
    atomic_store(&g_target_quality, (int32_t)quality);
    atomic_store(&g_quality_dirty, true);
    g_ctx.requested_quality = quality;
    apply_pending_quality_if_needed();
}

void a2dp_ldac_notify_track_loaded(uint32_t sample_rate) {
    if (sample_rate == 0) return;
    if (g_ctx.stream_established) {
        g_ctx.stream_start_ns = now_ns();
        g_ctx.total_samples_sent = 0;
        g_ctx.packet_ready = false;
        printf("[a2dp_ldac] Track loaded at %u Hz (stream locked at %u Hz)\n",
               sample_rate, g_ctx.active_sample_rate);
    } else {
        // Keep A2DP LDAC negotiation at 96 kHz so Hi-Res 96 kHz tracks are never downsampled to 44.1 kHz!
        if (g_ctx.active_sample_rate < 96000) {
            g_ctx.active_sample_rate = 96000;
        }
    }
}

void a2dp_ldac_shutdown(void) {
    a2dp_ldac_disconnect();
    btstack_run_loop_remove_timer(&g_ctx.telemetry_timer);
    if (g_ctx.h_ldac) {
        ldacBT_free_handle(g_ctx.h_ldac);
        g_ctx.h_ldac = NULL;
    }
    hci_power_control(HCI_POWER_OFF);
}
