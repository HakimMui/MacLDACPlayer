#ifndef USB_DONGLE_H
#define USB_DONGLE_H

#include <stdint.h>
#include <stdbool.h>
#include "btstack.h"

#ifdef __cplusplus
extern "C" {
#endif

#define REALTEK_VID_ORICO   0x0bda
#define REALTEK_PID_8761BU  0x8771

// Scans libusb for Realtek RTL8761BU (0x0bda:0x8771) or any Realtek BT dongle.
// If found, configures BTstack's libusb transport bus/path and populates info_buf.
bool usb_dongle_detect_and_configure(const char *fw_dir_path, char *info_buf, uint32_t info_buf_size);

// Probe without altering BTstack state (safe to call anytime from UI).
bool usb_dongle_probe(char *info_buf, uint32_t info_buf_size);

// Sets up persistent TLV link-key storage at ~/Library/Application Support/MacLDACPlayer/
void usb_dongle_setup_tlv(const bd_addr_t local_addr);
void usb_dongle_teardown_tlv(void);

#ifdef __cplusplus
}
#endif

#endif // USB_DONGLE_H
