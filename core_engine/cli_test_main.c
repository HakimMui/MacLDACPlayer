#include "bridge.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <unistd.h>
#include <stdatomic.h>

static _Atomic bool g_keep_running = true;
static _Atomic bool g_dongle_ready = false;
static _Atomic bool g_connected    = false;

static const char *g_target_mac  = NULL;
static const char *g_audio_file  = NULL;
static bool        g_scan_only   = false;

static void handle_sigint(int sig) {
    (void)sig;
    atomic_store(&g_keep_running, false);
}

static void on_state(engine_state_t state, const char *message) {
    printf("[STATE %d] %s\n", (int)state, message ? message : "");
    if (state == ENGINE_STATE_DONGLE_READY && !atomic_exchange(&g_dongle_ready, true)) {
        if (g_scan_only) {
            bt_start_scan();
        } else if (g_target_mac) {
            bt_connect_device(g_target_mac);
        }
    } else if (state == ENGINE_STATE_CONNECTED_READY && !atomic_exchange(&g_connected, true)) {
        if (g_audio_file) {
            printf("[CLI] Starting LDAC playback...\n");
            audio_play();
        }
    }
}

static void on_device(bt_device_info_t dev) {
    printf("  [FOUND] %s | RSSI: %4d dBm | CoD: 0x%06x | %s\n",
           dev.mac_addr, dev.rssi, dev.class_of_device, dev.name);
}

static void on_telemetry(stream_telemetry_t tel) {
    static int tick = 0;
    if (++tick % 4 == 0 && tel.is_playing) {
        printf("\r[LDAC] %u-bit / %.1f kHz | %u kbps | Buf: %u%% | Pos: %llu/%llu ms | Pkts: %llu (drop %llu)   ",
               tel.bit_depth,
               (double)tel.sample_rate / 1000.0,
               tel.active_bitrate / 1000u,
               tel.buffer_fill_pct,
               (unsigned long long)tel.position_ms,
               (unsigned long long)tel.duration_ms,
               (unsigned long long)tel.packets_sent,
               (unsigned long long)tel.packets_dropped);
        fflush(stdout);
    }
}

static void print_usage(const char *prog) {
    printf("MacLDACPlayer Headless CLI Verification Tool\n");
    printf("Usage:\n");
    printf("  %s --probe                         Check for Realtek RTL8761B (0x0bda:0x8771)\n", prog);
    printf("  %s --selftest <audio_file>         Offline FFmpeg -> RingBuffer -> libldac 990kbps test\n", prog);
    printf("  %s --scan [--fw <dir>]             Boot RTL8761B & scan nearby Bluetooth devices\n", prog);
    printf("  %s --connect <MAC> <audio_file> [--fw <dir>] [--96k]  Stream LDAC to headphone\n", prog);
}

int main(int argc, char **argv) {
    if (argc < 2) {
        print_usage(argv[0]);
        return 1;
    }

    const char *fw_dir = "./third_party/realtek_fw";

    if (strcmp(argv[1], "--probe") == 0) {
        char info[256];
        bool ok = engine_is_dongle_present(info, sizeof(info));
        printf("%s\n", info);
        return ok ? 0 : 1;
    }

    if (strcmp(argv[1], "--selftest") == 0 && argc >= 3) {
        for (int i = 3; i < argc; i++) {
            if (strcmp(argv[i], "--96k") == 0) audio_set_upsample_96k(true);
        }
        bool ok = engine_offline_ldac_selftest(argv[2], LDAC_QUALITY_HQ_990);
        return ok ? 0 : 1;
    }

    if (strcmp(argv[1], "--scan") == 0) {
        g_scan_only = true;
        for (int i = 2; i < argc; i++) {
            if (strcmp(argv[i], "--fw") == 0 && i + 1 < argc) fw_dir = argv[++i];
        }
    } else if (strcmp(argv[1], "--connect") == 0 && argc >= 4) {
        g_target_mac = argv[2];
        g_audio_file = argv[3];
        for (int i = 4; i < argc; i++) {
            if (strcmp(argv[i], "--fw") == 0 && i + 1 < argc) fw_dir = argv[++i];
            if (strcmp(argv[i], "--96k") == 0) audio_set_upsample_96k(true);
        }
    } else {
        print_usage(argv[0]);
        return 1;
    }

    signal(SIGINT, handle_sigint);
    signal(SIGTERM, handle_sigint);

    if (!engine_init(fw_dir, on_state, on_device, on_telemetry)) {
        fprintf(stderr, "Engine initialization failed.\n");
        return 1;
    }

    if (g_audio_file) {
        if (!audio_load_file(g_audio_file)) {
            fprintf(stderr, "Failed to load audio file: %s\n", g_audio_file);
            engine_shutdown();
            return 1;
        }
    }

    while (atomic_load(&g_keep_running)) {
        usleep(100000);
    }

    printf("\nShutting down...\n");
    engine_shutdown();
    return 0;
}
