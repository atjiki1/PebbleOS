/* SPDX-FileCopyrightText: 2026 Core Devices LLC */
/* SPDX-License-Identifier: Apache-2.0 */

#include <string.h>

#include <pbl/analytics/analytics.h>
#include <pbl/bluetooth/adv.h>
#include <pbl/bluetooth/gap.h>
#include <pbl/bluetooth/pps.h>
#include <pbl/kernel/compiler.h>
#include <pbl/logging/logging.h>
#include <pbl/util/math.h>
#include <pbl/util/size.h>
#include <pbl/version.h>

#include <host/ble_gap.h>
#include <host/ble_hs.h>
#include <mfg/mfg_info.h>
#include <mfg/mfg_serials.h>
#include <pebble/services/bluetooth/advertising.h>
#include <pebble/services/bluetooth/local_id.h>
#if defined(CONFIG_BT_MULTI_LINK_EXPERIMENT)
#include <pebble/services/bluetooth/bonding.h>
#include <pebble/services/bluetooth/link.h>
#endif
#include <system/version.h>
#if defined(CONFIG_BT_MULTI_LINK_EXPERIMENT)
#include <syscfg/syscfg.h>
#endif

PBL_LOG_MODULE_DECLARE(service_bluetooth, CONFIG_SERVICE_BLUETOOTH_LOG_LEVEL);

/* As the Accessory Design Guidelines for Apple Devices recommend. */
#define SHORT_INTERVAL_MS 20
#define LONG_INTERVAL_MS  1022

/* Longer than the 30 s recommended: time to install or open the phone app. */
#define DISCOVERY_SHORT_S (5 * 60)
#define RECONNECT_SHORT_S 30

/*
 * A phone that reconnects and drops over and over (e.g. supervision timeouts in bad RF
 * conditions) would keep the watch at the short interval. Past the threshold within a window,
 * reconnection goes to the long interval right away.
 */
#define CHURN_WINDOW_S  60
#define CHURN_THRESHOLD 3

#if defined(CONFIG_BT_MULTI_LINK_EXPERIMENT)
/*
 * iOS lists a generic accessory, and reconnects to one without an app, only when it solicits
 * a system service: ANCS, 7905F431-B5CE-4E99-A40F-4B1E122D00D0.
 */
#define ANCS_SOLICITATION                                                                    \
  0x11, 0x15, 0xD0, 0x00, 0x2D, 0x12, 0x1E, 0x4B, 0x0F, 0xA4, 0x99, 0x4E, 0xCE, 0xB5, 0x31, \
      0xF4, 0x05, 0x79

//! Flags: LE General Discoverable, BR/EDR Not Supported
#define ADV_FLAGS 0x02, 0x01, 0x06

// For a second device to pair: the name goes in the scan response, without the phone's data.
static int prv_set_secondary_pairing_fields(void) {
  static const uint8_t adv[] = {
    ADV_FLAGS,
    0x03,
    0x02,
    (uint8_t)(PBL_BT_PPS_UUID_16BIT & 0xFF),
    (uint8_t)(PBL_BT_PPS_UUID_16BIT >> 8),
    ANCS_SOLICITATION,
  };
  char name[PBL_BT_DEVICE_NAME_BUFFER_SIZE];
  uint8_t rsp[BLE_HS_ADV_MAX_SZ];
  size_t name_len;
  int rc;

  bt_local_id_copy_device_name(name);
  name[sizeof(name) - 1] = '\0';
  name_len = PBL_MIN(strlen(name), sizeof(rsp) - 2U);
  rsp[0] = (uint8_t)(name_len + 1U);
  rsp[1] = (name[name_len] == '\0') ? BLE_HS_ADV_TYPE_COMP_NAME : BLE_HS_ADV_TYPE_INCOMP_NAME;
  memcpy(&rsp[2], name, name_len);

  rc = ble_gap_adv_set_data(adv, sizeof(adv));
  if (rc != 0) {
    return rc;
  }

  return ble_gap_adv_rsp_set_data(rsp, (int)(name_len + 2U));
}
#endif

static int prv_set_discovery_fields(void) {
  struct PBL_PACKED {
    uint16_t company_id;
    uint8_t payload_type;
    char serial_number[MFG_SERIAL_NUMBER_SIZE];
    uint8_t hw_platform;
    uint8_t color;
    uint8_t fw_version[3];
    uint8_t flags;
  } mfg_data = {
    .company_id = CONFIG_SERVICE_BLUETOOTH_VENDOR_ID,
    .hw_platform = TINTIN_METADATA.hw_platform,
    .color = mfg_info_get_watch_color(),
    .fw_version = {PBL_VERSION_MAJOR, PBL_VERSION_MINOR, PBL_VERSION_PATCH},
    .flags = TINTIN_METADATA.is_recovery_firmware ? 0x01 : 0x00,
  };
  char name[PBL_BT_DEVICE_NAME_BUFFER_SIZE];
  static const ble_uuid16_t uuid = BLE_UUID16_INIT(PBL_BT_PPS_UUID_16BIT);
  struct ble_hs_adv_fields fields = {
    /* No BR/EDR, or dual-mode hosts try a classic page, which times out. */
    .flags = BLE_HS_ADV_F_DISC_GEN | BLE_HS_ADV_F_BREDR_UNSUP,
    .uuids16 = &uuid,
    .num_uuids16 = 1,
    .uuids16_is_complete = 1,
    .name = (const uint8_t *)name,
    .tx_pwr_lvl_is_present = 1,
    .tx_pwr_lvl = BLE_HS_ADV_TX_PWR_LVL_AUTO,
  };
  const struct ble_hs_adv_fields rsp_fields = {
    .mfg_data = (const uint8_t *)&mfg_data,
    .mfg_data_len = sizeof(mfg_data),
  };
  size_t name_max;
  int rc;

#if defined(CONFIG_BT_MULTI_LINK_EXPERIMENT)
  if (bt_bonding_is_secondary_pairing()) {
    return prv_set_secondary_pairing_fields();
  }
#endif

  /* What flags, services and TX power leave, less the name's own header. */
  name_max = BLE_HS_ADV_MAX_SZ - 3 - (2 + 2 * fields.num_uuids16) - 3 - 2;
  bt_local_id_copy_device_name(name);
  name[sizeof(name) - 1] = '\0';
  fields.name_len = PBL_MIN(strlen(name), name_max);
  fields.name_is_complete = (name[fields.name_len] == '\0');

  memcpy(mfg_data.serial_number, mfg_get_serial_number(), MFG_SERIAL_NUMBER_SIZE);

  rc = ble_gap_adv_set_fields(&fields);
  if (rc != 0) {
    return rc;
  }

  return ble_gap_adv_rsp_set_fields(&rsp_fields);
}

#ifdef CONFIG_SERVICE_BLUETOOTH_ADV_RECONNECT
#if defined(CONFIG_BT_MULTI_LINK_EXPERIMENT)
//! The second device is away: solicit ANCS, or iOS does not come back on its own.
static bool s_reconnect_solicits;
#endif

static int prv_set_reconnect_fields(void) {
  int rc;

#if defined(CONFIG_BT_MULTI_LINK_EXPERIMENT)
  if (s_reconnect_solicits) {
    static const uint8_t adv[] = {
      ADV_FLAGS,
      ANCS_SOLICITATION,
    };
    rc = ble_gap_adv_set_data(adv, sizeof(adv));
    if (rc != 0) {
      return rc;
    }
    return ble_gap_adv_rsp_set_data(nullptr, 0);
  }
#endif

  /* A bonded phone reconnects to the address alone: an empty payload saves power. */
  rc = ble_gap_adv_set_data(nullptr, 0);
  if (rc != 0) {
    return rc;
  }

  return ble_gap_adv_rsp_set_data(nullptr, 0);
}

static struct pbl_bt_adv s_reconnect = {
  .set_data = prv_set_reconnect_fields,
  .resume_short_secs = RECONNECT_SHORT_S,
};
#endif

static void prv_changed(const struct pbl_bt_adv *adv, bool short_interval) {
  PBL_ANALYTICS_TIMER_STOP(ble_adv_short_intvl_time_ms);
  PBL_ANALYTICS_TIMER_STOP(ble_adv_long_intvl_time_ms);

  if (adv == nullptr) {
    return;
  }

  if (short_interval) {
    PBL_ANALYTICS_TIMER_START(ble_adv_short_intvl_time_ms);
  } else {
    PBL_ANALYTICS_TIMER_START(ble_adv_long_intvl_time_ms);
  }
}

static struct pbl_bt_adv s_discovery = {
  .set_data = prv_set_discovery_fields,
};

/* In order of priority. */
static struct pbl_bt_adv *const s_advs[] = {
  &s_discovery,
#ifdef CONFIG_SERVICE_BLUETOOTH_ADV_RECONNECT
  &s_reconnect,
#endif
};

static const struct pbl_bt_adv_config s_config = {
  .advs = s_advs,
  .num_advs = PBL_ARRAY_SIZE(s_advs),
  .short_interval_ms = SHORT_INTERVAL_MS,
  .long_interval_ms = LONG_INTERVAL_MS,
  .churn_threshold = CHURN_THRESHOLD,
  .churn_window_secs = CHURN_WINDOW_S,
  .gap_event = pbl_bt_gap_event_handler,
  .changed = prv_changed,
#if defined(CONFIG_BT_MULTI_LINK_EXPERIMENT)
  .max_connections = MYNEWT_VAL(BLE_MAX_CONNECTIONS),
#endif
};

#if defined(CONFIG_BT_MULTI_LINK_EXPERIMENT) && defined(CONFIG_SERVICE_BLUETOOTH_ADV_RECONNECT)
//! Asked for by the bonding: some peer is bonded
static bool s_reconnect_wanted;
//! Aired: a bonded peer is also not connected
static bool s_reconnect_on;
#endif

void bt_advertising_init(void) {
#if defined(CONFIG_BT_MULTI_LINK_EXPERIMENT) && defined(CONFIG_SERVICE_BLUETOOTH_ADV_RECONNECT)
  s_reconnect_wanted = false;
  s_reconnect_on = false;
  s_reconnect_solicits = false;
#endif
  pbl_bt_adv_start(&s_config);
}

void bt_advertising_deinit(void) {
  pbl_bt_adv_stop();
}

void bt_advertising_set_discoverable(bool discoverable) {
  if (discoverable) {
    pbl_bt_adv_enable(&s_discovery, DISCOVERY_SHORT_S);
  } else {
    pbl_bt_adv_disable(&s_discovery);
  }
}

#if defined(CONFIG_BT_MULTI_LINK_EXPERIMENT)
// With a link to spare, reconnection airs only while a bonded peer is away.
void bt_advertising_refresh_reconnectable(void) {
#ifdef CONFIG_SERVICE_BLUETOOTH_ADV_RECONNECT
  const bool on = s_reconnect_wanted && bt_link_has_unconnected_bond();
  const bool solicits = on && bt_bonding_has_secondary() && !bt_link_is_secondary_connected();
  if (on == s_reconnect_on && solicits == s_reconnect_solicits) {
    return;
  }
  s_reconnect_on = on;
  s_reconnect_solicits = solicits;
  PBL_LOG_INFO("Reconnection advertising: %s%s", on ? "on" : "off",
               solicits ? ", soliciting ANCS" : "");
  if (on) {
    // Aired again with the payload that fits
    pbl_bt_adv_enable(&s_reconnect, RECONNECT_SHORT_S);
  } else {
    pbl_bt_adv_disable(&s_reconnect);
  }
#endif
}
#endif

void bt_advertising_set_reconnectable(bool reconnectable) {
#if defined(CONFIG_BT_MULTI_LINK_EXPERIMENT) && defined(CONFIG_SERVICE_BLUETOOTH_ADV_RECONNECT)
  s_reconnect_wanted = reconnectable;
  bt_advertising_refresh_reconnectable();
#elif defined(CONFIG_SERVICE_BLUETOOTH_ADV_RECONNECT)
  if (reconnectable) {
    pbl_bt_adv_enable(&s_reconnect, RECONNECT_SHORT_S);
  } else {
    pbl_bt_adv_disable(&s_reconnect);
  }
#endif
}
