#ifndef SONY_MDR_H
#define SONY_MDR_H

#include <stdint.h>
#include <stdbool.h>
#include "btstack.h"
#include "bridge.h"

#ifdef __cplusplus
extern "C" {
#endif

void sony_mdr_init(on_sony_dsp_cb dsp_cb);
void sony_mdr_set_callback(on_sony_dsp_cb dsp_cb);

// Called on BTstack run loop thread when A2DP/ACL connects or disconnects
void sony_mdr_connect(const bd_addr_t remote_addr);
void sony_mdr_disconnect(void);

// DSP Control commands (called on BTstack run loop thread)
void sony_mdr_cmd_set_eq(sony_eq_t eq);
void sony_mdr_cmd_set_anc(sony_anc_state_t anc);
void sony_mdr_cmd_set_dsee(bool enable);
void sony_mdr_cmd_trigger_nc_optimizer(void);
void sony_mdr_cmd_refresh(void);

// Thread-safe state snapshot for telemetry
void sony_mdr_get_status(int8_t *out_percent, bool *out_charging, bool *out_connected, bool *out_dsee, bool *out_dsee_active);
void sony_mdr_get_firmware_version(char *out_buf, size_t out_sz);

#ifdef __cplusplus
}
#endif

#endif // SONY_MDR_H
