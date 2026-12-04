/* SPDX-FileCopyrightText: 2026 Core Devices LLC */
/* SPDX-License-Identifier: Apache-2.0 */

#include <string.h>

#include <pbl/analytics/analytics.h>
#include <pbl/bluetooth/bond.h>
#include <pbl/bluetooth/clients/gap.h>
#include <pbl/bluetooth/gap.h>
#include <pbl/kernel/mutex.h>
#include <pbl/kernel/work.h>
#include <pbl/logging/logging.h>

#include <host/ble_gap.h>
#include <host/ble_hs.h>
#include <kernel/events.h>
#include <pebble/services/bluetooth/advertising.h>
#include <pebble/services/bluetooth/bonding.h>
#include <pebble/services/bluetooth/gateway.h>
#include <pebble/services/bluetooth/link.h>

PBL_LOG_MODULE_DECLARE(service_bluetooth, CONFIG_SERVICE_BLUETOOTH_LOG_LEVEL);

static PBL_MUTEX_DEFINE(s_lock);
static struct ble_gap_event_listener s_listener;
static uint16_t s_conn_handle = BLE_HS_CONN_HANDLE_NONE;
static bool s_is_gateway;
static char s_peer_name[PBL_BT_DEVICE_NAME_BUFFER_SIZE];

#if defined(CONFIG_BT_MULTI_LINK_EXPERIMENT)
//! The second device's link, next to the phone's in s_conn_handle.
static uint16_t s_secondary_conn_handle = BLE_HS_CONN_HANDLE_NONE;
//! Its notifications have been started.
static bool s_is_secondary_up;
//! The second device's name, read like the phone's, kept with its bonding
static char s_secondary_name[PBL_BT_DEVICE_NAME_BUFFER_SIZE];

static void prv_classify_links(void);
static void prv_update_reconnect(void);
#endif

/* Only used by the Settings and recovery UIs, to refresh. */
static void prv_put_connection_event(bool connected) {
  PebbleEvent event = {
    .type = PEBBLE_BT_CONNECTION_EVENT,
    .bluetooth = {
      .connection = {
        .state = connected ? PebbleBluetoothConnectionEventStateConnected
                           : PebbleBluetoothConnectionEventStateDisconnected,
      },
    },
  };

  event_put(&event);
}

static void prv_stop_interval_timers(void) {
  PBL_ANALYTICS_TIMER_STOP(ble_conn_itvl_min_time_ms);
  PBL_ANALYTICS_TIMER_STOP(ble_conn_itvl_mid_time_ms);
  PBL_ANALYTICS_TIMER_STOP(ble_conn_itvl_other_time_ms);
  PBL_ANALYTICS_TIMER_STOP(ble_conn_slave_lat0_time_ms);
}

/* How long the link spends at the intervals of the fast and of the slow response times. */
static void prv_start_interval_timers(const struct ble_gap_conn_desc *desc) {
  prv_stop_interval_timers();

  if (desc->conn_itvl == BLE_GAP_CONN_ITVL_MS(CONFIG_BT_RESPONSE_TIME_MIN_INTERVAL_MS)) {
    PBL_ANALYTICS_TIMER_START(ble_conn_itvl_min_time_ms);
  } else if (desc->conn_itvl >= BLE_GAP_CONN_ITVL_MS(CONFIG_BT_RESPONSE_TIME_MAX_INTERVAL_MIN_MS) &&
             desc->conn_itvl <= BLE_GAP_CONN_ITVL_MS(CONFIG_BT_RESPONSE_TIME_MAX_INTERVAL_MAX_MS)) {
    PBL_ANALYTICS_TIMER_START(ble_conn_itvl_mid_time_ms);
  } else {
    PBL_ANALYTICS_TIMER_START(ble_conn_itvl_other_time_ms);
  }

  /* The intervals do not tell a link that never got its latency: several times the duty. */
  if (desc->conn_latency == 0) {
    PBL_ANALYTICS_TIMER_START(ble_conn_slave_lat0_time_ms);
  }
}

static void prv_count_disconnect(uint8_t reason) {
  switch (reason) {
    case BLE_ERR_CONN_SPVN_TMO:
      PBL_ANALYTICS_ADD(ble_disconnect_conn_spvn_tmo_count, 1);
      break;
    case BLE_ERR_REM_USER_CONN_TERM:
      PBL_ANALYTICS_ADD(ble_disconnect_rem_user_term_count, 1);
      break;
    case BLE_ERR_CONN_TERM_LOCAL:
      PBL_ANALYTICS_ADD(ble_disconnect_conn_term_local_count, 1);
      break;
    case BLE_ERR_LMP_LL_RSP_TMO:
      PBL_ANALYTICS_ADD(ble_disconnect_lmp_ll_rsp_tmo_count, 1);
      break;
    case BLE_ERR_CONN_ESTABLISHMENT:
      PBL_ANALYTICS_ADD(ble_disconnect_conn_establishment_count, 1);
      break;
    default:
      PBL_ANALYTICS_ADD(ble_disconnect_other_count, 1);
      break;
  }
}

static bool prv_is_bonded(const struct ble_gap_conn_desc *desc) {
  return pbl_bt_bond_get(&desc->peer_id_addr, nullptr) == 0;
}

/* s_lock must be held. */
static void prv_update_gateway(void) {
  struct ble_gap_conn_desc desc;

  if (s_is_gateway || ble_gap_conn_find(s_conn_handle, &desc) != 0 || !desc.sec_state.encrypted ||
      !prv_is_bonded(&desc)) {
    return;
  }
#if defined(CONFIG_BT_MULTI_LINK_EXPERIMENT)
  if (bt_bonding_is_secondary(&desc.peer_id_addr)) {
    return;
  }
#endif

  s_is_gateway = true;
  bt_gateway_connected(s_conn_handle);
}

static void prv_handle_connect(const struct ble_gap_event *event) {
  struct ble_gap_conn_desc desc;

  if (event->connect.status != 0 || ble_gap_conn_find(event->connect.conn_handle, &desc) != 0) {
    return;
  }

  PBL_LOG_INFO("Connected: handle %u, interval %u, latency %u, timeout %u", desc.conn_handle,
               desc.conn_itvl, desc.conn_latency, desc.supervision_timeout);

  pbl_mutex_lock(&s_lock, PBL_FOREVER);
#if defined(CONFIG_BT_MULTI_LINK_EXPERIMENT)
  // Which link is whose is known once it is encrypted
  if (s_conn_handle != BLE_HS_CONN_HANDLE_NONE) {
    s_secondary_conn_handle = desc.conn_handle;
    s_is_secondary_up = false;
    s_secondary_name[0] = '\0';
    pbl_mutex_unlock(&s_lock);
    prv_put_connection_event(true);
    // No app asks for security on the second device: a bonded one or one that may pair
    if (bt_bonding_is_secondary_pairing() || prv_is_bonded(&desc)) {
      const int rc = ble_gap_security_initiate(desc.conn_handle);
      if (rc != 0 && rc != BLE_HS_EALREADY) {
        PBL_LOG_WRN("Second device security request failed: %d", rc);
      }
    }
    return;
  }
#endif
  s_conn_handle = desc.conn_handle;
  s_is_gateway = false;
  s_peer_name[0] = '\0';
  pbl_mutex_unlock(&s_lock);

  prv_start_interval_timers(&desc);
  prv_put_connection_event(true);
}

static void prv_handle_disconnect(const struct ble_gap_event *event) {
  /* What is left of the host's reason is HCI's. */
  const uint8_t reason = (uint8_t)event->disconnect.reason;
  bool was_gateway;

  pbl_mutex_lock(&s_lock, PBL_FOREVER);
#if defined(CONFIG_BT_MULTI_LINK_EXPERIMENT)
  if (event->disconnect.conn.conn_handle == s_secondary_conn_handle) {
    const bool was_up = s_is_secondary_up;
    s_secondary_conn_handle = BLE_HS_CONN_HANDLE_NONE;
    s_is_secondary_up = false;
    pbl_mutex_unlock(&s_lock);
    PBL_LOG_INFO("Second device disconnected: handle %u, reason 0x%02x",
                 event->disconnect.conn.conn_handle, reason);
    prv_put_connection_event(false);
    if (was_up) {
      bt_gateway_secondary_disconnected();
    }
    prv_update_reconnect();
    return;
  }
#endif
  if (event->disconnect.conn.conn_handle != s_conn_handle) {
    pbl_mutex_unlock(&s_lock);
    return;
  }
  was_gateway = s_is_gateway;
  s_conn_handle = BLE_HS_CONN_HANDLE_NONE;
  s_is_gateway = false;
  s_peer_name[0] = '\0';
  pbl_mutex_unlock(&s_lock);

  PBL_LOG_INFO("Disconnected: handle %u, reason 0x%02x", event->disconnect.conn.conn_handle,
               reason);

  prv_stop_interval_timers();
  prv_count_disconnect(reason);
  prv_put_connection_event(false);
  if (was_gateway) {
    bt_gateway_disconnected();
  }
#if defined(CONFIG_BT_MULTI_LINK_EXPERIMENT)
  prv_update_reconnect();
#endif
}

static void prv_handle_enc_change(const struct ble_gap_event *event) {
  if (event->enc_change.status != 0) {
    PBL_LOG_ERR("Encryption failed (0x%04x)", (uint16_t)event->enc_change.status);
    return;
  }

#if defined(CONFIG_BT_MULTI_LINK_EXPERIMENT)
  prv_classify_links();
#else
  pbl_mutex_lock(&s_lock, PBL_FOREVER);
  if (event->enc_change.conn_handle == s_conn_handle) {
    prv_update_gateway();
  }
  pbl_mutex_unlock(&s_lock);
#endif
}

static void prv_handle_conn_update(const struct ble_gap_event *event) {
  struct ble_gap_conn_desc desc;

  if (event->conn_update.status != 0) {
    PBL_LOG_ERR("Connection parameters update failed (0x%04x)",
                (uint16_t)event->conn_update.status);
    return;
  }

  if (ble_gap_conn_find(event->conn_update.conn_handle, &desc) != 0) {
    return;
  }

  PBL_LOG_INFO("Connection parameters: interval %u, latency %u, timeout %u", desc.conn_itvl,
               desc.conn_latency, desc.supervision_timeout);
  prv_start_interval_timers(&desc);
  PBL_ANALYTICS_ADD(ble_conn_param_update_count, 1);
}

static int prv_gap_event(struct ble_gap_event *event, void *arg) {
  switch (event->type) {
    case BLE_GAP_EVENT_CONNECT:
      prv_handle_connect(event);
      break;
    case BLE_GAP_EVENT_DISCONNECT:
      prv_handle_disconnect(event);
      break;
    case BLE_GAP_EVENT_ENC_CHANGE:
      prv_handle_enc_change(event);
      break;
    case BLE_GAP_EVENT_CONN_UPDATE:
      prv_handle_conn_update(event);
      break;
    default:
      break;
  }

  return 0;
}

void bt_link_init(void) {
  pbl_mutex_lock(&s_lock, PBL_FOREVER);
  s_conn_handle = BLE_HS_CONN_HANDLE_NONE;
  s_is_gateway = false;
  s_peer_name[0] = '\0';
#if defined(CONFIG_BT_MULTI_LINK_EXPERIMENT)
  s_secondary_conn_handle = BLE_HS_CONN_HANDLE_NONE;
  s_is_secondary_up = false;
#endif
  pbl_mutex_unlock(&s_lock);

  /* Listeners outlive the stack: a second registration is refused. */
  (void)ble_gap_event_listener_register(&s_listener, prv_gap_event, nullptr);
}

void bt_link_deinit(void) {
  uint16_t conn_handle;
  bool was_gateway;

  pbl_mutex_lock(&s_lock, PBL_FOREVER);
  conn_handle = s_conn_handle;
  was_gateway = s_is_gateway;
  s_is_gateway = false;
#if defined(CONFIG_BT_MULTI_LINK_EXPERIMENT)
  const uint16_t secondary = s_secondary_conn_handle;
  const bool was_secondary_up = s_is_secondary_up;
  s_is_secondary_up = false;
#endif
  pbl_mutex_unlock(&s_lock);

  /* The disconnection may not be reported once the stack stops. */
  prv_put_connection_event(false);
  if (was_gateway) {
    bt_gateway_disconnected();
  }
#if defined(CONFIG_BT_MULTI_LINK_EXPERIMENT)
  if (was_secondary_up) {
    bt_gateway_secondary_disconnected();
  }
  if (secondary != BLE_HS_CONN_HANDLE_NONE) {
    (void)ble_gap_terminate(secondary, BLE_ERR_REM_USER_CONN_TERM);
  }
#endif

  if (conn_handle != BLE_HS_CONN_HANDLE_NONE) {
    (void)ble_gap_terminate(conn_handle, BLE_ERR_REM_USER_CONN_TERM);
  }
}

uint16_t bt_link_get_conn_handle(void) {
  uint16_t conn_handle;

  pbl_mutex_lock(&s_lock, PBL_FOREVER);
  conn_handle = s_conn_handle;
  pbl_mutex_unlock(&s_lock);

  return conn_handle;
}

bool bt_link_is_connected(void) {
  return bt_link_get_conn_handle() != BLE_HS_CONN_HANDLE_NONE;
}

bool bt_link_is_connected_to(const ble_addr_t *identity) {
  struct ble_gap_conn_desc desc;

#if defined(CONFIG_BT_MULTI_LINK_EXPERIMENT)
  pbl_mutex_lock(&s_lock, PBL_FOREVER);
  const uint16_t secondary = s_secondary_conn_handle;
  pbl_mutex_unlock(&s_lock);
  if (ble_gap_conn_find(secondary, &desc) == 0 && ble_addr_cmp(&desc.peer_id_addr, identity) == 0) {
    return true;
  }
#endif
  return ble_gap_conn_find(bt_link_get_conn_handle(), &desc) == 0 &&
         ble_addr_cmp(&desc.peer_id_addr, identity) == 0;
}

static void prv_peer_name_changed_cb(void *data) {
  char name[PBL_BT_DEVICE_NAME_BUFFER_SIZE];
  struct ble_gap_conn_desc desc;
  PebbleEvent event = {
    .type = PEBBLE_BLE_DEVICE_NAME_UPDATED_EVENT,
  };

  if (ble_gap_conn_find(bt_link_get_conn_handle(), &desc) != 0 || !prv_is_bonded(&desc)) {
    return;
  }

  bt_link_copy_peer_name(name, sizeof(name));
  bt_bonding_set_peer_name(&desc.peer_id_addr, name);
  event_put(&event);
}

static void prv_peer_name_cb(uint16_t conn_handle, const char *name) {
  bool changed = false;

  pbl_mutex_lock(&s_lock, PBL_FOREVER);
  if (conn_handle == s_conn_handle && strcmp(s_peer_name, name) != 0) {
    strncpy(s_peer_name, name, sizeof(s_peer_name) - 1);
    s_peer_name[sizeof(s_peer_name) - 1] = '\0';
    changed = true;
  }
  pbl_mutex_unlock(&s_lock);

  /* The name goes to flash, not from the host task. */
  if (changed) {
    (void)pbl_sys_work_call(prv_peer_name_changed_cb, nullptr);
  }
}

#if defined(CONFIG_BT_MULTI_LINK_EXPERIMENT)
static void prv_secondary_name_changed_cb(void *data) {
  char name[PBL_BT_DEVICE_NAME_BUFFER_SIZE];
  struct ble_gap_conn_desc desc;
  PebbleEvent event = {
    .type = PEBBLE_BLE_DEVICE_NAME_UPDATED_EVENT,
  };

  pbl_mutex_lock(&s_lock, PBL_FOREVER);
  const uint16_t conn_handle = s_secondary_conn_handle;
  strncpy(name, s_secondary_name, sizeof(name));
  name[sizeof(name) - 1] = '\0';
  pbl_mutex_unlock(&s_lock);

  if (ble_gap_conn_find(conn_handle, &desc) != 0 || !prv_is_bonded(&desc)) {
    return;
  }
  bt_bonding_set_peer_name(&desc.peer_id_addr, name);
  event_put(&event);
}

static void prv_secondary_name_cb(uint16_t conn_handle, const char *name) {
  bool changed = false;

  pbl_mutex_lock(&s_lock, PBL_FOREVER);
  if (conn_handle == s_secondary_conn_handle && name[0] != '\0' &&
      strcmp(s_secondary_name, name) != 0) {
    strncpy(s_secondary_name, name, sizeof(s_secondary_name) - 1);
    s_secondary_name[sizeof(s_secondary_name) - 1] = '\0';
    changed = true;
  }
  pbl_mutex_unlock(&s_lock);

  if (changed) {
    (void)pbl_sys_work_call(prv_secondary_name_changed_cb, nullptr);
  }
}

static void prv_read_secondary_name(void) {
  pbl_mutex_lock(&s_lock, PBL_FOREVER);
  const uint16_t conn_handle = s_is_secondary_up ? s_secondary_conn_handle
                                                 : BLE_HS_CONN_HANDLE_NONE;
  pbl_mutex_unlock(&s_lock);

  if (conn_handle != BLE_HS_CONN_HANDLE_NONE) {
    pbl_bt_gapc_read_name(conn_handle, prv_secondary_name_cb);
  }
}
#endif

void bt_link_read_peer_name(void) {
  const uint16_t conn_handle = bt_link_get_conn_handle();

  if (conn_handle != BLE_HS_CONN_HANDLE_NONE) {
    pbl_bt_gapc_read_name(conn_handle, prv_peer_name_cb);
  }
#if defined(CONFIG_BT_MULTI_LINK_EXPERIMENT)
  prv_read_secondary_name();
#endif
}

void bt_link_copy_peer_name(char *name, size_t size) {
  pbl_mutex_lock(&s_lock, PBL_FOREVER);
  strncpy(name, s_peer_name, size);
  name[size - 1] = '\0';
  pbl_mutex_unlock(&s_lock);
}

void bt_link_handle_bond_added(void) {
#if defined(CONFIG_BT_MULTI_LINK_EXPERIMENT)
  prv_classify_links();
#else
  pbl_mutex_lock(&s_lock, PBL_FOREVER);
  prv_update_gateway();
  pbl_mutex_unlock(&s_lock);
#endif

  bt_link_read_peer_name();
}

void bt_link_handle_bond_deleted(void) {
  uint16_t conn_handle = BLE_HS_CONN_HANDLE_NONE;
  struct ble_gap_conn_desc desc;

  pbl_mutex_lock(&s_lock, PBL_FOREVER);
  if (s_is_gateway && ble_gap_conn_find(s_conn_handle, &desc) == 0 && !prv_is_bonded(&desc)) {
    /* The disconnection that follows is no longer the gateway's. */
    conn_handle = s_conn_handle;
    s_is_gateway = false;
    bt_gateway_disconnected();
  }
  pbl_mutex_unlock(&s_lock);

  if (conn_handle != BLE_HS_CONN_HANDLE_NONE) {
    (void)ble_gap_terminate(conn_handle, BLE_ERR_REM_USER_CONN_TERM);
  }

#if defined(CONFIG_BT_MULTI_LINK_EXPERIMENT)
  // A forgotten second device goes too
  uint16_t secondary = BLE_HS_CONN_HANDLE_NONE;
  bool was_secondary_up = false;
  pbl_mutex_lock(&s_lock, PBL_FOREVER);
  if (s_secondary_conn_handle != BLE_HS_CONN_HANDLE_NONE &&
      ble_gap_conn_find(s_secondary_conn_handle, &desc) == 0 && desc.sec_state.encrypted &&
      !prv_is_bonded(&desc)) {
    secondary = s_secondary_conn_handle;
    was_secondary_up = s_is_secondary_up;
    s_is_secondary_up = false;
  }
  pbl_mutex_unlock(&s_lock);
  if (was_secondary_up) {
    bt_gateway_secondary_disconnected();
  }
  if (secondary != BLE_HS_CONN_HANDLE_NONE) {
    (void)ble_gap_terminate(secondary, BLE_ERR_REM_USER_CONN_TERM);
  }
  prv_update_reconnect();
#endif
}

#if defined(CONFIG_BT_MULTI_LINK_EXPERIMENT)
static bool prv_is_secondary_link(uint16_t conn_handle) {
  struct ble_gap_conn_desc desc;
  return ble_gap_conn_find(conn_handle, &desc) == 0 && desc.sec_state.encrypted &&
         bt_bonding_is_secondary(&desc.peer_id_addr);
}

//! Puts the second device's link in s_secondary_conn_handle and the phone's in s_conn_handle.
static void prv_classify_links(void) {
  uint16_t secondary_up = BLE_HS_CONN_HANDLE_NONE;
  struct ble_gap_conn_desc desc;

  pbl_mutex_lock(&s_lock, PBL_FOREVER);
  if (s_conn_handle != BLE_HS_CONN_HANDLE_NONE && !s_is_gateway &&
      prv_is_secondary_link(s_conn_handle)) {
    // The second device connected first
    const uint16_t other = s_secondary_conn_handle;
    s_secondary_conn_handle = s_conn_handle;
    s_is_secondary_up = false;
    s_conn_handle = other;
    s_peer_name[0] = '\0';
  } else if (s_secondary_conn_handle != BLE_HS_CONN_HANDLE_NONE && !s_is_secondary_up &&
             !s_is_gateway && ble_gap_conn_find(s_secondary_conn_handle, &desc) == 0 &&
             desc.sec_state.encrypted && prv_is_bonded(&desc) &&
             !bt_bonding_is_secondary(&desc.peer_id_addr)) {
    // The phone came second, next to a link that is not the phone's
    const uint16_t other = s_conn_handle;
    s_conn_handle = s_secondary_conn_handle;
    s_secondary_conn_handle = other;
    s_peer_name[0] = '\0';
  }

  prv_update_gateway();

  if (!s_is_secondary_up && s_secondary_conn_handle != BLE_HS_CONN_HANDLE_NONE &&
      prv_is_secondary_link(s_secondary_conn_handle)) {
    s_is_secondary_up = true;
    secondary_up = s_secondary_conn_handle;
  }
  pbl_mutex_unlock(&s_lock);

  if (secondary_up != BLE_HS_CONN_HANDLE_NONE) {
    PBL_LOG_INFO("Second device connected: handle %u", secondary_up);
    bt_gateway_secondary_connected(secondary_up);
    prv_read_secondary_name();
  }
  prv_update_reconnect();
}

struct unconnected_bonds {
  uint16_t handles[2];
  bool found;
};

static void prv_find_unconnected_bond_cb(const struct pbl_bt_bond_info *info, void *user_data) {
  struct unconnected_bonds *bonds = user_data;
  for (size_t i = 0; i < PBL_ARRAY_SIZE(bonds->handles); i++) {
    struct ble_gap_conn_desc desc;
    if (ble_gap_conn_find(bonds->handles[i], &desc) == 0 &&
        ble_addr_cmp(&desc.peer_id_addr, &info->addr) == 0) {
      return;
    }
  }
  bonds->found = true;
}

bool bt_link_has_unconnected_bond(void) {
  struct unconnected_bonds bonds = {};
  pbl_mutex_lock(&s_lock, PBL_FOREVER);
  bonds.handles[0] = s_conn_handle;
  bonds.handles[1] = s_secondary_conn_handle;
  pbl_mutex_unlock(&s_lock);
  pbl_bt_foreach_bond(prv_find_unconnected_bond_cb, &bonds);
  return bonds.found;
}

bool bt_link_is_secondary_connected(void) {
  pbl_mutex_lock(&s_lock, PBL_FOREVER);
  const bool up = s_is_secondary_up;
  pbl_mutex_unlock(&s_lock);
  return up;
}

static void prv_update_reconnect(void) {
  bt_advertising_refresh_reconnectable();
}
#endif
