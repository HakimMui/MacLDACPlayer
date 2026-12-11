#ifndef A2DP_LDAC_SRC_H
#define A2DP_LDAC_SRC_H

#include <stdint.h>
#include <stdbool.h>
#include "bridge.h"

#ifdef __cplusplus
extern "C" {
#endif

void a2dp_ldac_init(on_state_changed_cb state_cb,
                    on_device_found_cb dev_cb,
                    on_telemetry_cb tel_cb);
void a2dp_ldac_set_avrcp_cb(on_avrcp_action_cb avrcp_cb);
void a2dp_ldac_set_avrcp_volume_cb(on_avrcp_volume_cb vol_cb);
void a2dp_ldac_set_avrcp_volume(uint8_t volume_0_127);

// Must be called from BTstack run loop thread
void a2dp_ldac_start_scan(void);
void a2dp_ldac_stop_scan(void);
void a2dp_ldac_connect(const char *mac_addr);
void a2dp_ldac_disconnect(void);
void a2dp_ldac_forget_device(const char *mac_addr);
void a2dp_ldac_play(void);
void a2dp_ldac_pause(void);
void a2dp_ldac_set_quality(ldac_quality_t quality);
void a2dp_ldac_notify_track_loaded(uint32_t sample_rate);
uint32_t a2dp_ldac_get_locked_stream_rate(void);
void a2dp_ldac_shutdown(void);

#ifdef __cplusplus
}
#endif

#endif // A2DP_LDAC_SRC_H
