#include "usb_dongle.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <errno.h>

#include <libusb.h>

#include "btstack_chipset_realtek.h"
#include "btstack_tlv.h"
#include "btstack_tlv_posix.h"
#include "classic/btstack_link_key_db_tlv.h"
#include "hci_transport_usb.h"

static const btstack_tlv_t *g_tlv_impl = NULL;
static btstack_tlv_posix_t  g_tlv_ctx;
static bool                 g_tlv_active = false;
static char                 g_fw_dir_storage[1024] = {0};

static bool find_realtek_usb_device(uint16_t *out_vid, uint16_t *out_pid,
                                    uint8_t *out_bus, uint8_t *out_ports, int *out_port_len) {
    libusb_context *ctx = NULL;
    if (libusb_init(&ctx) != 0) {
        return false;
    }

    libusb_device **list = NULL;
    ssize_t cnt = libusb_get_device_list(ctx, &list);
    bool found = false;

    for (ssize_t i = 0; i < cnt; i++) {
        struct libusb_device_descriptor desc;
        if (libusb_get_device_descriptor(list[i], &desc) != 0) continue;

        bool is_exact = (desc.idVendor == REALTEK_VID_ORICO && desc.idProduct == REALTEK_PID_8761BU);
        bool is_rtk_bt = (desc.idVendor == REALTEK_VID_ORICO &&
                          desc.bDeviceClass == 0xE0 &&
                          desc.bDeviceSubClass == 0x01 &&
                          desc.bDeviceProtocol == 0x01);

        if (is_exact || is_rtk_bt) {
            *out_vid = desc.idVendor;
            *out_pid = desc.idProduct;
            *out_bus = libusb_get_bus_number(list[i]);
            int plen = libusb_get_port_numbers(list[i], out_ports, 7);
            *out_port_len = (plen > 0) ? plen : 0;
            found = true;
            if (is_exact) break; // Prefer exact 0x0bda:0x8771
        }
    }

    if (list) libusb_free_device_list(list, 1);
    libusb_exit(ctx);
    return found;
}

bool usb_dongle_probe(char *info_buf, uint32_t info_buf_size) {
    uint16_t vid = 0, pid = 0;
    uint8_t bus = 0, ports[7] = {0};
    int port_len = 0;

    if (!find_realtek_usb_device(&vid, &pid, &bus, ports, &port_len)) {
        if (info_buf && info_buf_size > 0) {
            snprintf(info_buf, info_buf_size, "Realtek RTL8761B (0x0bda:0x8771) not detected");
        }
        return false;
    }

    if (info_buf && info_buf_size > 0) {
        snprintf(info_buf, info_buf_size,
                 "Realtek RTL8761BU detected (VID:0x%04x PID:0x%04x Bus:%u)",
                 vid, pid, bus);
    }
    return true;
}

bool usb_dongle_detect_and_configure(const char *fw_dir_path, char *info_buf, uint32_t info_buf_size) {
    uint16_t vid = 0, pid = 0;
    uint8_t bus = 0, ports[7] = {0};
    int port_len = 0;

    // Register firmware & config directory for Realtek RTL8761BU
    // IMPORTANT: BTstack stores the raw pointer without copying, so we copy into static storage!
    if (fw_dir_path && fw_dir_path[0] != '\0') {
        snprintf(g_fw_dir_storage, sizeof(g_fw_dir_storage), "%s", fw_dir_path);
        btstack_chipset_realtek_set_firmware_folder_path(g_fw_dir_storage);
        btstack_chipset_realtek_set_config_folder_path(g_fw_dir_storage);
        printf("[usb_dongle] Realtek firmware folder: %s\n", g_fw_dir_storage);
    }

    // Ensure 0x0bda:0x8771 is in BTstack's known USB BT controller table
    hci_transport_usb_add_device(REALTEK_VID_ORICO, REALTEK_PID_8761BU);

    if (!find_realtek_usb_device(&vid, &pid, &bus, ports, &port_len)) {
        if (info_buf && info_buf_size > 0) {
            snprintf(info_buf, info_buf_size,
                     "No Realtek RTL8761B USB dongle (0x0bda:0x8771) found");
        }
        return false;
    }

    hci_transport_usb_add_device(vid, pid);
    if (port_len > 0) {
        hci_transport_usb_set_bus_and_path(bus, port_len, ports);
    }

    if (info_buf && info_buf_size > 0) {
        snprintf(info_buf, info_buf_size,
                 "Realtek RTL8761BU (0x%04x:0x%04x) on USB Bus %u",
                 vid, pid, bus);
    }
    printf("[usb_dongle] Configured %s\n", info_buf ? info_buf : "Realtek dongle");
    return true;
}

static void ensure_dir_exists(const char *path) {
    struct stat st = {0};
    if (stat(path, &st) == -1) {
        mkdir(path, 0755);
    }
}

void usb_dongle_setup_tlv(const bd_addr_t local_addr) {
    char db_path[512];
    const char *home = getenv("HOME");

    if (home && home[0] != '\0') {
        char app_support[384];
        snprintf(app_support, sizeof(app_support), "%s/Library/Application Support/MacLDACPlayer", home);
        ensure_dir_exists(app_support);
        snprintf(db_path, sizeof(db_path), "%s/btstack_%s.tlv",
                 app_support, bd_addr_to_str_with_delimiter(local_addr, '-'));
    } else {
        snprintf(db_path, sizeof(db_path), "/tmp/macldac_%s.tlv",
                 bd_addr_to_str_with_delimiter(local_addr, '-'));
    }

    printf("[usb_dongle] Persistent TLV link-key DB: %s\n", db_path);
    g_tlv_impl = btstack_tlv_posix_init_instance(&g_tlv_ctx, db_path);
    btstack_tlv_set_instance(g_tlv_impl, &g_tlv_ctx);
    hci_set_link_key_db(btstack_link_key_db_tlv_get_instance(g_tlv_impl, &g_tlv_ctx));
    g_tlv_active = true;
}

void usb_dongle_teardown_tlv(void) {
    if (g_tlv_active) {
        btstack_tlv_posix_deinit(&g_tlv_ctx);
        g_tlv_active = false;
    }
}
