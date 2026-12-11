#include "sony_mdr.h"

#include <stdio.h>
#include <string.h>
#include <stdatomic.h>

#include "classic/rfcomm.h"
#include "classic/sdp_client_rfcomm.h"

// Sony MDR Protocol v1 UUID: 96CC203E-5068-46AD-B32D-E316F5E069BA
static const uint8_t SONY_MDR_V1_UUID128[16] = {
    0x96, 0xCC, 0x20, 0x3E, 0x50, 0x68, 0x46, 0xAD,
    0xB3, 0x2D, 0xE3, 0x16, 0xF5, 0xE0, 0x69, 0xBA
};

#define MDR_START_BYTE   0x3E
#define MDR_END_BYTE     0x3C
#define MDR_ESC_BYTE     0x3D

#define MDR_DATA_TYPE_ACK 0x01
#define MDR_DATA_TYPE_CMD 0x0C

// Sony MDR v1 Command IDs
#define MDR_CMD_INIT_GET          0x00
#define MDR_CMD_INIT_RET          0x01
#define MDR_CMD_CAPABILITY_GET    0x02
#define MDR_CMD_CAPABILITY_RET    0x03
#define MDR_CMD_SUPPORT_FUNC_GET  0x06
#define MDR_CMD_SUPPORT_FUNC_RET  0x07
#define MDR_CMD_BATTERY_GET       0x10
#define MDR_CMD_BATTERY_RET       0x11
#define MDR_CMD_BATTERY_NTFY      0x13
#define MDR_CMD_EQ_GET_STATUS     0x52
#define MDR_CMD_EQ_RET_STATUS     0x53
#define MDR_CMD_EQ_GET_PARAM      0x56
#define MDR_CMD_EQ_RET_PARAM      0x57
#define MDR_CMD_EQ_SET_PARAM      0x58
#define MDR_CMD_EQ_NTFY_PARAM     0x59
#define MDR_CMD_NCASM_GET_STATUS  0x62
#define MDR_CMD_NCASM_RET_STATUS  0x63
#define MDR_CMD_NCASM_GET_PARAM   0x66
#define MDR_CMD_NCASM_RET_PARAM   0x67
#define MDR_CMD_NCASM_SET_PARAM   0x68
#define MDR_CMD_NCASM_NTFY_PARAM  0x69
#define MDR_CMD_NCOPT_RET_PARAM   0x87
#define MDR_CMD_NCOPT_SET_PARAM   0x88
#define MDR_CMD_NCOPT_NTFY_PARAM  0x89
#define MDR_CMD_COMMON_GET_UPSCALING  0x14
#define MDR_CMD_COMMON_RET_UPSCALING  0x15
#define MDR_CMD_COMMON_NTFY_UPSCALING 0x17
#define MDR_CMD_AUDIO_GET_PARAM   0xE6
#define MDR_CMD_AUDIO_RET_PARAM   0xE7
#define MDR_CMD_AUDIO_SET_PARAM   0xE8
#define MDR_CMD_AUDIO_NTFY_PARAM  0xE9

typedef enum {
    MDR_HS_IDLE = 0,
    MDR_HS_WAIT_PROTO_INFO,   // sent 0x00 0x00, waiting for 0x01
    MDR_HS_WAIT_CAPABILITY,   // sent 0x02 0x00, waiting for 0x03
    MDR_HS_WAIT_SUPPORT_FUNC, // sent 0x06 0x00, waiting for 0x07
    MDR_HS_READY              // dsp_ready = true
} mdr_hs_stage_t;

#define MDR_TX_QUEUE_CAP 16
#define MDR_MAX_FRAME    256

typedef struct {
    uint8_t data[MDR_MAX_FRAME];
    uint16_t len;
} mdr_tx_pkt_t;

static struct {
    bd_addr_t remote_addr;
    uint8_t   rfcomm_channel;
    uint16_t  rfcomm_cid;
    bool      sdp_found;
    bool      rfcomm_open;
    bool      dsp_ready;
    mdr_hs_stage_t hs_stage;

    uint8_t   tx_seq;
    uint8_t   sdp_retries;
    uint8_t   eq_preset_id;
    uint8_t   dsee_type;
    btstack_timer_source_t init_retry_timer;
    btstack_timer_source_t sdp_retry_timer;

    // TX ring queue
    mdr_tx_pkt_t tx_q[MDR_TX_QUEUE_CAP];
    uint8_t      tx_head;
    uint8_t      tx_tail;

    // RX frame assembler
    uint8_t  rx_raw[512];
    uint16_t rx_len;
    bool     rx_in_frame;
    bool     rx_escaped;

    // Cached DSP & Battery state
    sony_dsp_state_t state;
    on_sony_dsp_cb   dsp_cb;
} g_mdr;

static _Atomic int8_t g_atomic_battery = -1;
static _Atomic bool   g_atomic_charging = false;
static _Atomic bool   g_atomic_connected = false;
static _Atomic bool   g_atomic_dsee = false;
static _Atomic bool   g_atomic_dsee_active = false;
static char           g_fw_version_cache[16] = {0};
static FILE          *g_mdr_log = NULL;

static void mdr_log_open(void) {
    if (!g_mdr_log) {
        g_mdr_log = fopen("/tmp/macldac_mdr.log", "w");
    }
}

#define MDR_LOG(fmt, ...) do { \
    printf("[sony_mdr] " fmt "\n", ##__VA_ARGS__); \
    mdr_log_open(); \
    if (g_mdr_log) { fprintf(g_mdr_log, "[sony_mdr] " fmt "\n", ##__VA_ARGS__); fflush(g_mdr_log); } \
} while (0)

static void notify_dsp_state(void) {
    atomic_store(&g_atomic_battery, g_mdr.state.battery_percent);
    atomic_store(&g_atomic_charging, g_mdr.state.is_charging);
    atomic_store(&g_atomic_connected, g_mdr.state.mdr_connected);
    atomic_store(&g_atomic_dsee, g_mdr.state.dsee_enabled);
    atomic_store(&g_atomic_dsee_active, g_mdr.state.dsee_active);
    snprintf(g_fw_version_cache, sizeof(g_fw_version_cache), "%s", g_mdr.state.firmware_version);
    if (g_mdr.dsp_cb) {
        g_mdr.dsp_cb(g_mdr.state);
    }
}

static uint16_t append_escaped(uint8_t *dst, uint16_t pos, uint16_t cap, uint8_t b) {
    if (b == MDR_END_BYTE || b == MDR_ESC_BYTE || b == MDR_START_BYTE) {
        if (pos + 2 <= cap) {
            dst[pos++] = MDR_ESC_BYTE;
            dst[pos++] = (uint8_t)(b ^ 0x10u); // 0x3C->0x2C, 0x3D->0x2D, 0x3E->0x2E
        }
    } else {
        if (pos + 1 <= cap) {
            dst[pos++] = b;
        }
    }
    return pos;
}

static void flush_tx_queue(void) {
    if (!g_mdr.rfcomm_open || g_mdr.rfcomm_cid == 0) return;
    if (g_mdr.tx_head == g_mdr.tx_tail) return;

    if (!rfcomm_can_send_packet_now(g_mdr.rfcomm_cid)) {
        rfcomm_request_can_send_now_event(g_mdr.rfcomm_cid);
        return;
    }

    mdr_tx_pkt_t *pkt = &g_mdr.tx_q[g_mdr.tx_head];
    uint8_t st = rfcomm_send(g_mdr.rfcomm_cid, pkt->data, pkt->len);
    if (st == ERROR_CODE_SUCCESS) {
        g_mdr.tx_head = (uint8_t)((g_mdr.tx_head + 1) % MDR_TX_QUEUE_CAP);
        if (g_mdr.tx_head != g_mdr.tx_tail) {
            rfcomm_request_can_send_now_event(g_mdr.rfcomm_cid);
        }
    } else {
        rfcomm_request_can_send_now_event(g_mdr.rfcomm_cid);
    }
}

static void log_hex_bytes(const char *tag, const uint8_t *buf, uint16_t len) {
    printf("[sony_mdr] %s (%u bytes):", tag, len);
    for (uint16_t i = 0; i < len; i++) {
        printf(" %02X", buf[i]);
    }
    printf("\n");
    mdr_log_open();
    if (g_mdr_log) {
        fprintf(g_mdr_log, "[sony_mdr] %s (%u bytes):", tag, len);
        for (uint16_t i = 0; i < len; i++) {
            fprintf(g_mdr_log, " %02X", buf[i]);
        }
        fprintf(g_mdr_log, "\n");
        fflush(g_mdr_log);
    }
}

static void send_mdr_frame(uint8_t data_type, uint8_t seq, const uint8_t *payload, uint32_t payload_len, bool log_tx) {
    if (!g_mdr.rfcomm_open || g_mdr.rfcomm_cid == 0) return;
    uint8_t next_tail = (uint8_t)((g_mdr.tx_tail + 1) % MDR_TX_QUEUE_CAP);
    if (next_tail == g_mdr.tx_head) return; // Queue full

    uint8_t header[6] = {
        data_type,
        seq,
        (uint8_t)((payload_len >> 24) & 0xFF),
        (uint8_t)((payload_len >> 16) & 0xFF),
        (uint8_t)((payload_len >> 8)  & 0xFF),
        (uint8_t)(payload_len & 0xFF)
    };

    uint32_t sum = 0;
    for (int i = 0; i < 6; i++) sum += header[i];
    for (uint32_t i = 0; i < payload_len; i++) sum += payload[i];
    uint8_t checksum = (uint8_t)(sum & 0xFF);

    mdr_tx_pkt_t *pkt = &g_mdr.tx_q[g_mdr.tx_tail];
    uint16_t pos = 0;
    pkt->data[pos++] = MDR_START_BYTE;
    for (int i = 0; i < 6; i++) {
        pos = append_escaped(pkt->data, pos, MDR_MAX_FRAME - 4, header[i]);
    }
    for (uint32_t i = 0; i < payload_len; i++) {
        pos = append_escaped(pkt->data, pos, MDR_MAX_FRAME - 4, payload[i]);
    }
    pos = append_escaped(pkt->data, pos, MDR_MAX_FRAME - 2, checksum);
    pkt->data[pos++] = MDR_END_BYTE;
    pkt->len = pos;

    if (log_tx) {
        log_hex_bytes("TX_FRAME", pkt->data, pkt->len);
    }

    g_mdr.tx_tail = next_tail;
    flush_tx_queue();
}

static void send_mdr_cmd(const uint8_t *payload, uint32_t payload_len, bool log_tx) {
    send_mdr_frame(MDR_DATA_TYPE_CMD, g_mdr.tx_seq, payload, payload_len, log_tx);
    g_mdr.tx_seq ^= 1u;
}

static int8_t clamp_eq_band(int8_t v) {
    if (v < -10) return -10;
    if (v > 10)  return 10;
    return v;
}

static void handle_mdr_payload(const uint8_t *p, uint32_t len) {
    if (len < 1) return;
    uint8_t cmd = p[0];
    log_hex_bytes("RX_PAYLOAD", p, (uint16_t)len);

    switch (cmd) {
        case MDR_CMD_INIT_RET: {
            if (g_mdr.hs_stage == MDR_HS_WAIT_PROTO_INFO) {
                g_mdr.hs_stage = MDR_HS_WAIT_CAPABILITY;
                static const uint8_t cap_cmd[2] = { MDR_CMD_CAPABILITY_GET, 0x00 };
                MDR_LOG("Handshake Step 1 OK (0x01). Sending Step 2 (0x02 0x00)...");
                send_mdr_cmd(cap_cmd, sizeof(cap_cmd), true);
            }
            break;
        }

        case MDR_CMD_CAPABILITY_RET: {
            // [0x03, 0x02 (FW_VERSION), len, ASCII...]
            if (len >= 4 && p[1] == 0x02) {
                uint8_t str_len = p[2];
                uint32_t avail = len - 3;
                uint32_t n = (str_len < avail) ? str_len : avail;
                if (n >= sizeof(g_mdr.state.firmware_version)) {
                    n = (uint32_t)sizeof(g_mdr.state.firmware_version) - 1;
                }
                memcpy(g_mdr.state.firmware_version, &p[3], n);
                g_mdr.state.firmware_version[n] = '\0';
                MDR_LOG("WH-1000XM4 Firmware Version: %s", g_mdr.state.firmware_version);
                notify_dsp_state();
            } else if (g_mdr.hs_stage == MDR_HS_WAIT_CAPABILITY) {
                g_mdr.hs_stage = MDR_HS_WAIT_SUPPORT_FUNC;
                static const uint8_t sf_cmd[2] = { MDR_CMD_SUPPORT_FUNC_GET, 0x00 };
                MDR_LOG("Handshake Step 2 OK (0x03). Sending Step 3 (0x06 0x00)...");
                send_mdr_cmd(sf_cmd, sizeof(sf_cmd), true);
            }
            break;
        }

        case MDR_CMD_SUPPORT_FUNC_RET: {
            if (g_mdr.hs_stage != MDR_HS_READY) {
                g_mdr.hs_stage = MDR_HS_READY;
                g_mdr.dsp_ready = true;
                g_mdr.state.mdr_connected = true;
                btstack_run_loop_remove_timer(&g_mdr.init_retry_timer);
                MDR_LOG("Handshake Step 3 OK (0x07)! dsp_ready=true. Querying Battery, ANC & EQ...");
                notify_dsp_state();
                sony_mdr_cmd_refresh();
            }
            break;
        }

        case MDR_CMD_BATTERY_RET:
        case MDR_CMD_BATTERY_NTFY: {
            if (len >= 4) {
                uint8_t level = p[2];
                bool charging = (p[3] != 0);
                if (level <= 100) {
                    g_mdr.state.battery_percent = (int8_t)level;
                }
                g_mdr.state.is_charging = charging;
                printf("[sony_mdr] Battery: %d%% (%s)\n",
                       g_mdr.state.battery_percent, charging ? "Charging" : "Discharging");
                notify_dsp_state();
            }
            break;
        }

        case MDR_CMD_EQ_RET_PARAM:
        case MDR_CMD_EQ_NTFY_PARAM: {
            // [cmd, eq_type(0x00/0x01), preset_id(0xA0), num_bands(6), clear_bass, 400, 1k, 2.5k, 6.3k, 16k]
            if (len >= 10 && p[3] >= 6) {
                g_mdr.eq_preset_id = p[2];
                g_mdr.state.eq.clear_bass  = clamp_eq_band((int8_t)((int)p[4] - 10));
                g_mdr.state.eq.band_400hz  = clamp_eq_band((int8_t)((int)p[5] - 10));
                g_mdr.state.eq.band_1khz   = clamp_eq_band((int8_t)((int)p[6] - 10));
                g_mdr.state.eq.band_2_5khz = clamp_eq_band((int8_t)((int)p[7] - 10));
                g_mdr.state.eq.band_6_3khz = clamp_eq_band((int8_t)((int)p[8] - 10));
                g_mdr.state.eq.band_16khz  = clamp_eq_band((int8_t)((int)p[9] - 10));
                notify_dsp_state();
            }
            break;
        }

        case MDR_CMD_NCASM_RET_PARAM:
        case MDR_CMD_NCASM_NTFY_PARAM: {
            // 8-byte XM4 format: [cmd, 0x02, effect(0x00/0x01/0x11), 0x02, mode(0x02=NC,0x01=Wind,0x00=ASM), asm_type(0x01/0x02), voice(0/1), level(1..20)]
            if (len >= 8) {
                uint8_t effect_on = p[2];
                uint8_t mode_val  = p[4];
                uint8_t voice     = p[6];
                uint8_t level     = p[7];

                if (effect_on == 0x00) {
                    g_mdr.state.anc.mode = ANC_MODE_OFF;
                } else if (mode_val == 0x02) {
                    g_mdr.state.anc.mode = ANC_MODE_NOISE_CANCELLING;
                } else if (mode_val == 0x01) {
                    g_mdr.state.anc.mode = ANC_MODE_WIND_REDUCTION;
                } else {
                    g_mdr.state.anc.mode = ANC_MODE_AMBIENT_SOUND;
                    g_mdr.state.anc.voice_focus = (voice != 0);
                    if (level >= 1 && level <= 20) {
                        g_mdr.state.anc.ambient_level = level;
                    }
                }
                notify_dsp_state();
            }
            break;
        }

        case MDR_CMD_AUDIO_RET_PARAM:
        case MDR_CMD_AUDIO_NTFY_PARAM: {
            // [cmd, 0x02 (UPSCALING_EFFECT), upscaling_type (e.g. 0x00/0x02), value (0x00=OFF, 0x01=AUTO)]
            if (len >= 4 && p[1] == 0x02) {
                g_mdr.dsee_type = p[2];
                g_mdr.state.dsee_enabled = (p[3] != 0x00);
                if (!g_mdr.state.dsee_enabled) {
                    g_mdr.state.dsee_active = false;
                }
                MDR_LOG("DSEE Extreme Setting (type=0x%02X): %s",
                        g_mdr.dsee_type, g_mdr.state.dsee_enabled ? "AUTO (ON)" : "OFF");
                notify_dsp_state();
            }
            break;
        }

        case MDR_CMD_COMMON_RET_UPSCALING:
        case MDR_CMD_COMMON_NTFY_UPSCALING: {
            // Real-time hardware DSP indicator from WH-1000XM4:
            // [0x15/0x17, type, status (0x00=OFF/STANDBY, 0x01=ACTIVE)]
            if (len >= 3) {
                g_mdr.state.dsee_active = (p[len - 1] != 0x00);
                MDR_LOG("DSEE Hardware DSP Indicator (0x%02X): %s (raw len=%u)",
                        cmd, g_mdr.state.dsee_active ? "ACTIVE" : "OFF/STANDBY", len);
                notify_dsp_state();
            }
            break;
        }

        case MDR_CMD_NCOPT_RET_PARAM:
        case MDR_CMD_NCOPT_NTFY_PARAM: {
            MDR_LOG("NC Optimizer event (0x%02X, len=%u)", cmd, len);
            break;
        }

        default:
            break;
    }
}

static void process_complete_frame(const uint8_t *buf, uint16_t len) {
    if (len < 7) return; // header(6) + checksum(1)
    uint8_t data_type = buf[0];
    uint8_t seq = buf[1];
    uint32_t payload_len = ((uint32_t)buf[2] << 24) |
                           ((uint32_t)buf[3] << 16) |
                           ((uint32_t)buf[4] << 8)  |
                           (uint32_t)buf[5];
    if (6 + payload_len + 1 != len) return;

    uint32_t sum = 0;
    for (uint32_t i = 0; i < 6 + payload_len; i++) sum += buf[i];
    if ((uint8_t)(sum & 0xFF) != buf[6 + payload_len]) return;

    if (data_type == MDR_DATA_TYPE_ACK) {
        g_mdr.tx_seq = (uint8_t)(seq & 1u); // Sync next TX seq to what WH-1000XM4 expects!
        MDR_LOG("RX ACK (seq=%u)", seq);
        return;
    }

    if (data_type == MDR_DATA_TYPE_CMD) {
        // Send ACK back to WH-1000XM4: seq = 1 - rx_seq
        send_mdr_frame(MDR_DATA_TYPE_ACK, (uint8_t)(1u - (seq & 1u)), NULL, 0, false);
        handle_mdr_payload(&buf[6], payload_len);
    }
}

static void feed_rx_bytes(const uint8_t *data, uint16_t size) {
    for (uint16_t i = 0; i < size; i++) {
        uint8_t b = data[i];
        if (b == MDR_START_BYTE) {
            g_mdr.rx_len = 0;
            g_mdr.rx_in_frame = true;
            g_mdr.rx_escaped = false;
            continue;
        }
        if (!g_mdr.rx_in_frame) continue;

        if (b == MDR_END_BYTE) {
            g_mdr.rx_in_frame = false;
            process_complete_frame(g_mdr.rx_raw, g_mdr.rx_len);
            g_mdr.rx_len = 0;
            continue;
        }
        if (b == MDR_ESC_BYTE) {
            g_mdr.rx_escaped = true;
            continue;
        }
        if (g_mdr.rx_escaped) {
            b = (uint8_t)(b ^ 0x10u);
            g_mdr.rx_escaped = false;
        }
        if (g_mdr.rx_len < sizeof(g_mdr.rx_raw)) {
            g_mdr.rx_raw[g_mdr.rx_len++] = b;
        }
    }
}

static void init_retry_timer_handler(btstack_timer_source_t *ts) {
    if (!g_mdr.rfcomm_open || g_mdr.dsp_ready) return;

    // WH-1000XM4 drops the first packet after RFCOMM connect; retry current handshake step every 300ms
    if (g_mdr.hs_stage == MDR_HS_WAIT_PROTO_INFO) {
        static const uint8_t init_cmd[2] = { MDR_CMD_INIT_GET, 0x00 };
        send_mdr_cmd(init_cmd, sizeof(init_cmd), true);
    } else if (g_mdr.hs_stage == MDR_HS_WAIT_CAPABILITY) {
        static const uint8_t cap_cmd[2] = { MDR_CMD_CAPABILITY_GET, 0x00 };
        send_mdr_cmd(cap_cmd, sizeof(cap_cmd), true);
    } else if (g_mdr.hs_stage == MDR_HS_WAIT_SUPPORT_FUNC) {
        static const uint8_t sf_cmd[2] = { MDR_CMD_SUPPORT_FUNC_GET, 0x00 };
        send_mdr_cmd(sf_cmd, sizeof(sf_cmd), true);
    }

    btstack_run_loop_set_timer(ts, 300);
    btstack_run_loop_add_timer(ts);
}

static void rfcomm_packet_handler(uint8_t packet_type, uint16_t channel, uint8_t *packet, uint16_t size) {
    (void)channel;
    if (packet_type == RFCOMM_DATA_PACKET) {
        feed_rx_bytes(packet, size);
        return;
    }
    if (packet_type != HCI_EVENT_PACKET) return;

    switch (hci_event_packet_get_type(packet)) {
        case RFCOMM_EVENT_CHANNEL_OPENED: {
            uint8_t status = rfcomm_event_channel_opened_get_status(packet);
            if (status != ERROR_CODE_SUCCESS) {
                printf("[sony_mdr] RFCOMM open failed (0x%02x)\n", status);
                g_mdr.rfcomm_open = false;
                g_mdr.rfcomm_cid = 0;
                break;
            }
            g_mdr.rfcomm_cid = rfcomm_event_channel_opened_get_rfcomm_cid(packet);
            g_mdr.rfcomm_open = true;
            g_mdr.dsp_ready = false;
            g_mdr.hs_stage = MDR_HS_WAIT_PROTO_INFO;
            g_mdr.tx_seq = 0;
            MDR_LOG("RFCOMM channel opened (cid=0x%04x). Starting 3-step MDR v1 handshake...",
                    g_mdr.rfcomm_cid);

            btstack_run_loop_set_timer_handler(&g_mdr.init_retry_timer, init_retry_timer_handler);
            btstack_run_loop_set_timer(&g_mdr.init_retry_timer, 50);
            btstack_run_loop_add_timer(&g_mdr.init_retry_timer);
            break;
        }

        case RFCOMM_EVENT_CAN_SEND_NOW: {
            flush_tx_queue();
            break;
        }

        case RFCOMM_EVENT_CHANNEL_CLOSED: {
            printf("[sony_mdr] RFCOMM channel closed\n");
            btstack_run_loop_remove_timer(&g_mdr.init_retry_timer);
            btstack_run_loop_remove_timer(&g_mdr.sdp_retry_timer);
            g_mdr.rfcomm_open = false;
            g_mdr.dsp_ready = false;
            g_mdr.hs_stage = MDR_HS_IDLE;
            g_mdr.rfcomm_cid = 0;
            g_mdr.state.mdr_connected = false;
            g_mdr.state.battery_percent = -1;
            g_mdr.state.is_charging = false;
            g_mdr.state.dsee_enabled = false;
            g_mdr.state.dsee_active = false;
            g_mdr.state.firmware_version[0] = '\0';
            notify_dsp_state();
            break;
        }

        default:
            break;
    }
}

static void sdp_query_handler(uint8_t packet_type, uint16_t channel, uint8_t *packet, uint16_t size);

static void sdp_retry_timer_handler(btstack_timer_source_t *ts) {
    (void)ts;
    if (g_mdr.rfcomm_open || g_mdr.sdp_retries >= 12) return;
    g_mdr.sdp_retries++;
    g_mdr.sdp_found = false;
    g_mdr.rfcomm_channel = 0;
    uint8_t st = sdp_client_query_rfcomm_channel_and_name_for_uuid128(
        sdp_query_handler, g_mdr.remote_addr, SONY_MDR_V1_UUID128);
    if (st != ERROR_CODE_SUCCESS) {
        printf("[sony_mdr] SDP query busy/err (0x%02x), retry #%u in 500ms...\n", st, g_mdr.sdp_retries);
        btstack_run_loop_set_timer_handler(&g_mdr.sdp_retry_timer, sdp_retry_timer_handler);
        btstack_run_loop_set_timer(&g_mdr.sdp_retry_timer, 500);
        btstack_run_loop_add_timer(&g_mdr.sdp_retry_timer);
    }
}

static void sdp_query_handler(uint8_t packet_type, uint16_t channel, uint8_t *packet, uint16_t size) {
    (void)channel; (void)size;
    if (packet_type != HCI_EVENT_PACKET) return;

    switch (hci_event_packet_get_type(packet)) {
        case SDP_EVENT_QUERY_RFCOMM_SERVICE: {
            g_mdr.rfcomm_channel = sdp_event_query_rfcomm_service_get_rfcomm_channel(packet);
            g_mdr.sdp_found = true;
            printf("[sony_mdr] Resolved Sony MDR v1 RFCOMM channel: %u (%s)\n",
                   g_mdr.rfcomm_channel, sdp_event_query_rfcomm_service_get_name(packet));
            break;
        }

        case SDP_EVENT_QUERY_COMPLETE: {
            uint8_t status = sdp_event_query_complete_get_status(packet);
            if (g_mdr.sdp_found && g_mdr.rfcomm_channel > 0) {
                uint8_t st = rfcomm_create_channel(rfcomm_packet_handler,
                                                   g_mdr.remote_addr,
                                                   g_mdr.rfcomm_channel,
                                                   &g_mdr.rfcomm_cid);
                if (st != ERROR_CODE_SUCCESS) {
                    printf("[sony_mdr] rfcomm_create_channel failed (0x%02x)\n", st);
                }
            } else {
                printf("[sony_mdr] Sony MDR v1 SDP status=0x%02x (found=%d, ch=%u) — retrying...\n",
                       status, g_mdr.sdp_found, g_mdr.rfcomm_channel);
                btstack_run_loop_set_timer_handler(&g_mdr.sdp_retry_timer, sdp_retry_timer_handler);
                btstack_run_loop_set_timer(&g_mdr.sdp_retry_timer, 600);
                btstack_run_loop_add_timer(&g_mdr.sdp_retry_timer);
            }
            break;
        }

        default:
            break;
    }
}

void sony_mdr_init(on_sony_dsp_cb dsp_cb) {
    memset(&g_mdr, 0, sizeof(g_mdr));
    g_mdr.dsp_cb = dsp_cb;
    g_mdr.hs_stage = MDR_HS_IDLE;
    g_mdr.eq_preset_id = 0xA0;
    g_mdr.state.battery_percent = -1;
    g_mdr.state.anc.mode = ANC_MODE_NOISE_CANCELLING;
    g_mdr.state.anc.ambient_level = 10;
    atomic_store(&g_atomic_battery, -1);
    atomic_store(&g_atomic_charging, false);
    atomic_store(&g_atomic_connected, false);
}

void sony_mdr_set_callback(on_sony_dsp_cb dsp_cb) {
    g_mdr.dsp_cb = dsp_cb;
}

void sony_mdr_connect(const bd_addr_t remote_addr) {
    if (g_mdr.rfcomm_open) return;
    memcpy(g_mdr.remote_addr, remote_addr, 6);
    g_mdr.sdp_found = false;
    g_mdr.rfcomm_channel = 0;
    g_mdr.sdp_retries = 0;
    printf("[sony_mdr] Scheduling SDP query for Sony MDR v1 on %s...\n", bd_addr_to_str(remote_addr));
    // Defer 400ms so A2DP/AVRCP finish their initial SDP transactions cleanly
    btstack_run_loop_remove_timer(&g_mdr.sdp_retry_timer);
    btstack_run_loop_set_timer_handler(&g_mdr.sdp_retry_timer, sdp_retry_timer_handler);
    btstack_run_loop_set_timer(&g_mdr.sdp_retry_timer, 400);
    btstack_run_loop_add_timer(&g_mdr.sdp_retry_timer);
}

void sony_mdr_disconnect(void) {
    btstack_run_loop_remove_timer(&g_mdr.init_retry_timer);
    btstack_run_loop_remove_timer(&g_mdr.sdp_retry_timer);
    if (g_mdr.rfcomm_open && g_mdr.rfcomm_cid != 0) {
        rfcomm_disconnect(g_mdr.rfcomm_cid);
    }
    g_mdr.rfcomm_open = false;
    g_mdr.dsp_ready = false;
    g_mdr.hs_stage = MDR_HS_IDLE;
    g_mdr.rfcomm_cid = 0;
    g_mdr.tx_head = g_mdr.tx_tail = 0;
    g_mdr.state.mdr_connected = false;
    g_mdr.state.battery_percent = -1;
    g_mdr.state.is_charging = false;
    notify_dsp_state();
}

void sony_mdr_cmd_set_eq(sony_eq_t eq) {
    g_mdr.state.eq = eq;
    if (!g_mdr.dsp_ready) return;

    // Sony MDR v1 (WH-1000XM3/XM4) EQ_SET_PARAM for custom bands:
    // Byte 2 MUST be 0xFF (UNSPECIFIED) when sending 6 band steps!
    // (0xA0 / 0xA1 is only used with 0 bands to switch preset slots)
    uint8_t payload[10] = {
        MDR_CMD_EQ_SET_PARAM,
        0x01, // EQ + Clear Bass
        0xFF, // UNSPECIFIED -> modifies active Manual/Custom hardware DSP bands directly!
        0x06, // 6 bands (Clear Bass + 400, 1k, 2.5k, 6.3k, 16k)
        (uint8_t)(clamp_eq_band(eq.clear_bass)  + 10),
        (uint8_t)(clamp_eq_band(eq.band_400hz)  + 10),
        (uint8_t)(clamp_eq_band(eq.band_1khz)   + 10),
        (uint8_t)(clamp_eq_band(eq.band_2_5khz) + 10),
        (uint8_t)(clamp_eq_band(eq.band_6_3khz) + 10),
        (uint8_t)(clamp_eq_band(eq.band_16khz)  + 10)
    };
    send_mdr_cmd(payload, sizeof(payload), true);
}

void sony_mdr_cmd_set_anc(sony_anc_state_t anc) {
    g_mdr.state.anc = anc;
    if (!g_mdr.dsp_ready) return;

    uint8_t payload[8] = { MDR_CMD_NCASM_SET_PARAM, 0x02, 0x11, 0x02, 0x02, 0x01, 0x00, 0x00 };

    switch (anc.mode) {
        case ANC_MODE_NOISE_CANCELLING:
            // {0x68, 0x02, 0x11, 0x02, 0x02, 0x01, 0x00, 0x00}
            break;
        case ANC_MODE_WIND_REDUCTION:
            // {0x68, 0x02, 0x11, 0x02, 0x01, 0x01, 0x00, 0x00}
            payload[4] = 0x01;
            break;
        case ANC_MODE_AMBIENT_SOUND: {
            // {0x68, 0x02, 0x11, 0x02, 0x00, focusVoice ? 0x02 : 0x01, focusVoice ? 0x01 : 0x00, level}
            uint8_t lvl = (anc.ambient_level < 1) ? 1 : (anc.ambient_level > 20 ? 20 : anc.ambient_level);
            payload[4] = 0x00;
            payload[5] = anc.voice_focus ? 0x02 : 0x01;
            payload[6] = anc.voice_focus ? 0x01 : 0x00;
            payload[7] = lvl;
            break;
        }
        case ANC_MODE_OFF:
            // {0x68, 0x02, 0x00, 0x02, 0x02, 0x01, 0x00, 0x00}
            payload[2] = 0x00;
            break;
    }

    send_mdr_cmd(payload, sizeof(payload), true);
}

void sony_mdr_cmd_set_dsee(bool enable) {
    g_mdr.state.dsee_enabled = enable;
    if (!enable) {
        g_mdr.state.dsee_active = false;
    }
    if (!g_mdr.dsp_ready) return;
    // Sony MDR v1 AUDIO_SET_PARAM for UPSCALING_EFFECT (0x02): [0xE8, 0x02, dsee_type, 0x00=OFF | 0x01=AUTO]
    uint8_t payload[4] = { MDR_CMD_AUDIO_SET_PARAM, 0x02, g_mdr.dsee_type, enable ? 0x01 : 0x00 };
    send_mdr_cmd(payload, sizeof(payload), true);
    static const uint8_t dsee_ind_q[2] = { MDR_CMD_COMMON_GET_UPSCALING, 0x00 };
    send_mdr_cmd(dsee_ind_q, sizeof(dsee_ind_q), true);
    notify_dsp_state();
}

void sony_mdr_cmd_trigger_nc_optimizer(void) {
    if (!g_mdr.dsp_ready) return;
    // NC_OPTIMIZER_PERSONAL_BAROMETRIC (0x62): trigger QN1 acoustic & barometric calibration sweep
    static const uint8_t ncopt_cmd[3] = { MDR_CMD_NCOPT_SET_PARAM, 0x02, 0x01 };
    MDR_LOG("Triggering WH-1000XM4 NC Optimizer (0x88 0x02 0x01)...");
    send_mdr_cmd(ncopt_cmd, sizeof(ncopt_cmd), true);
}

void sony_mdr_cmd_refresh(void) {
    if (!g_mdr.dsp_ready) return;
    static const uint8_t fw_q[2]       = { MDR_CMD_CAPABILITY_GET, 0x02 };
    static const uint8_t bat_q[2]      = { MDR_CMD_BATTERY_GET, 0x00 };
    static const uint8_t eq_q1[2]      = { MDR_CMD_EQ_GET_PARAM, 0x01 };
    static const uint8_t eq_q0[2]      = { MDR_CMD_EQ_GET_PARAM, 0x00 };
    static const uint8_t ncasm_q[2]    = { MDR_CMD_NCASM_GET_PARAM, 0x02 };
    static const uint8_t dsee_q[2]     = { MDR_CMD_AUDIO_GET_PARAM, 0x02 };
    static const uint8_t dsee_ind_q[2] = { MDR_CMD_COMMON_GET_UPSCALING, 0x00 };
    send_mdr_cmd(fw_q, sizeof(fw_q), true);
    send_mdr_cmd(bat_q, sizeof(bat_q), false);
    send_mdr_cmd(eq_q1, sizeof(eq_q1), true);
    send_mdr_cmd(eq_q0, sizeof(eq_q0), true);
    send_mdr_cmd(ncasm_q, sizeof(ncasm_q), true);
    send_mdr_cmd(dsee_q, sizeof(dsee_q), true);
    send_mdr_cmd(dsee_ind_q, sizeof(dsee_ind_q), true);
}

void sony_mdr_get_status(int8_t *out_percent, bool *out_charging, bool *out_connected, bool *out_dsee, bool *out_dsee_active) {
    if (out_percent)     *out_percent     = atomic_load(&g_atomic_battery);
    if (out_charging)    *out_charging    = atomic_load(&g_atomic_charging);
    if (out_connected)   *out_connected   = atomic_load(&g_atomic_connected);
    if (out_dsee)        *out_dsee        = atomic_load(&g_atomic_dsee);
    if (out_dsee_active) *out_dsee_active = atomic_load(&g_atomic_dsee_active);
}

void sony_mdr_get_firmware_version(char *out_buf, size_t out_sz) {
    if (!out_buf || out_sz == 0) return;
    snprintf(out_buf, out_sz, "%s", g_fw_version_cache);
}
