/* SPDX-FileCopyrightText: 2024 Google LLC */
/* SPDX-License-Identifier: Apache-2.0 */

#include <errno.h>
#include <string.h>

#include <pbl/bluetooth/bond.h>
#include <pbl/bluetooth/gap.h>
#include <pbl/bluetooth/prf_store.h>
#include <pbl/drivers/rng.h>
#include <pbl/logging/logging.h>
#include <pbl/util/size.h>

#include <pebble/services/bluetooth/advertising.h>
#include <pebble/services/bluetooth/bluetooth_ctl.h>
#include <pebble/services/bluetooth/bonding.h>
#include <pebble/services/bluetooth/link.h>
#include <pebble/services/bluetooth/pairability.h>
#include <syscfg/syscfg.h>

#if defined(CONFIG_BT_MULTI_LINK_EXPERIMENT)
#include <host/ble_hs.h>
#include <pbl/fs/fs.h>
#endif

PBL_LOG_MODULE_DECLARE(service_bluetooth, CONFIG_SERVICE_BLUETOOTH_LOG_LEVEL);

static bool prv_get_prf_pairing(struct pbl_bt_bond_keys *keys, char *name) {
  memset(keys, 0, sizeof(*keys));

  return pbl_bt_prf_store_get_pairing(&keys->peer, &keys->our, name);
}

struct others {
  const ble_addr_t *keep;
#if defined(CONFIG_BT_MULTI_LINK_EXPERIMENT)
  //! Also kept, e.g. the phone's next to the second device's
  const ble_addr_t *also_keep;
#endif
  ble_addr_t addrs[MYNEWT_VAL(BLE_STORE_MAX_BONDS)];
  size_t count;
};

static void prv_collect_others_cb(const struct pbl_bt_bond_info *info, void *user_data) {
  struct others *others = user_data;

#if defined(CONFIG_BT_MULTI_LINK_EXPERIMENT)
  if (others->also_keep && ble_addr_cmp(&info->addr, others->also_keep) == 0) {
    return;
  }
#endif
  if (others->count < PBL_ARRAY_SIZE(others->addrs) &&
      ble_addr_cmp(&info->addr, others->keep) != 0) {
    others->addrs[others->count++] = info->addr;
  }
}

static void prv_delete_others(const ble_addr_t *keep) {
  struct others others = {
    .keep = keep,
  };

  pbl_bt_foreach_bond(prv_collect_others_cb, &others);

  for (size_t i = 0U; i < others.count; i++) {
    (void)pbl_bt_unpair(&others.addrs[i]);
  }
}

struct first_bond {
  ble_addr_t addr;
  bool found;
};

static void prv_first_bond_cb(const struct pbl_bt_bond_info *info, void *user_data) {
  struct first_bond *first = user_data;

  if (!first->found) {
    first->addr = info->addr;
    first->found = true;
  }
}

#if defined(CONFIG_BT_MULTI_LINK_EXPERIMENT)
static bool s_secondary_pairing;

//! The phone's bonding: the one in the PRF store, while the stack has it too.
static bool prv_get_phone(ble_addr_t *addr) {
  struct pbl_bt_bond_keys keys;
  if (!prv_get_prf_pairing(&keys, nullptr) || pbl_bt_bond_get(&keys.peer.peer_addr, nullptr) != 0) {
    return false;
  }
  *addr = keys.peer.peer_addr;
  return true;
}

struct second_bond {
  const ble_addr_t *phone;
  ble_addr_t addr;
  bool found;
};

static void prv_second_bond_cb(const struct pbl_bt_bond_info *info, void *user_data) {
  struct second_bond *second = user_data;
  if (!second->found && ble_addr_cmp(&info->addr, second->phone) != 0) {
    second->addr = info->addr;
    second->found = true;
  }
}

bool bt_bonding_is_secondary(const ble_addr_t *addr) {
  ble_addr_t phone;
  return prv_get_phone(&phone) && ble_addr_cmp(addr, &phone) != 0 &&
         pbl_bt_bond_get(addr, nullptr) == 0;
}

bool bt_bonding_get_secondary(ble_addr_t *addr) {
  ble_addr_t phone;
  if (!prv_get_phone(&phone)) {
    return false;
  }
  struct second_bond second = {
    .phone = &phone,
  };
  pbl_bt_foreach_bond(prv_second_bond_cb, &second);
  if (second.found && addr != nullptr) {
    *addr = second.addr;
  }
  return second.found;
}

bool bt_bonding_has_secondary(void) {
  return bt_bonding_get_secondary(nullptr);
}

void bt_bonding_set_secondary_pairing(bool enabled) {
  s_secondary_pairing = enabled;
}

bool bt_bonding_is_secondary_pairing(void) {
  return s_secondary_pairing;
}

// While the phone stays bonded, the PRF store keeps its keys: any other device is the second.
bool nimble_store__prf_sync_skips(const ble_addr_t *addr, bool is_new) {
  ble_addr_t phone;
  (void)is_new;
  return prv_get_phone(&phone) && ble_addr_cmp(addr, &phone) != 0;
}

//! Keeps the phone's bonding and one more.
static void prv_keep_phone_and_secondary(const ble_addr_t *phone, const ble_addr_t *secondary) {
  struct others others = {
    .keep = phone,
    .also_keep = secondary,
  };
  pbl_bt_foreach_bond(prv_collect_others_cb, &others);
  for (size_t i = 0U; i < others.count; i++) {
    (void)pbl_bt_unpair(&others.addrs[i]);
  }
}
#endif

// The stack's store shares its bond with the PRF store: that is the one kept.
void bt_bonding_init(void) {
  struct first_bond first = {};
  struct pbl_bt_bond_keys keys;

  if (prv_get_prf_pairing(&keys, nullptr) && pbl_bt_bond_get(&keys.peer.peer_addr, nullptr) == 0) {
#if defined(CONFIG_BT_MULTI_LINK_EXPERIMENT)
    struct second_bond second = {
      .phone = &keys.peer.peer_addr,
    };
    pbl_bt_foreach_bond(prv_second_bond_cb, &second);
    prv_keep_phone_and_secondary(&keys.peer.peer_addr, second.found ? &second.addr : nullptr);
#else
    prv_delete_others(&keys.peer.peer_addr);
#endif
    return;
  }

  pbl_bt_foreach_bond(prv_first_bond_cb, &first);
  if (first.found) {
    prv_delete_others(&first.addr);
  }
}

int bt_bonding_get_root_keys(uint8_t keys[][PBL_BT_PRF_STORE_KEY_SIZE]) {
  if (pbl_bt_prf_store_get_root_key(PBL_BT_PRF_STORE_ROOT_KEY_ER,
                                    keys[PBL_BT_PRF_STORE_ROOT_KEY_ER]) &&
      pbl_bt_prf_store_get_root_key(PBL_BT_PRF_STORE_ROOT_KEY_IR,
                                    keys[PBL_BT_PRF_STORE_ROOT_KEY_IR])) {
    return 0;
  }

  for (size_t i = 0U; i < PBL_BT_PRF_STORE_ROOT_KEY_NUM; i++) {
    if (pbl_rng_read(RNG, keys[i], sizeof(keys[i])) != 0) {
      return -EIO;
    }
  }

  // They still serve until the next boot.
  if (pbl_bt_prf_store_set_root_keys(keys) != 0) {
    PBL_LOG_ERR("Could not store the root keys");
  }

  return 0;
}

#if defined(CONFIG_BT_MULTI_LINK_EXPERIMENT)
// The PRF store keeps the phone's name only: the second device's is in a file of its own.
#define SECONDARY_NAME_FILENAME "/btname2"

struct secondary_name {
  ble_addr_t addr;
  char name[PBL_BT_DEVICE_NAME_BUFFER_SIZE];
};

static bool prv_read_secondary_name(struct secondary_name *stored) {
  struct pbl_fs_file file;
  bool ok = false;

  if (pbl_fs_open(&file, SECONDARY_NAME_FILENAME, PBL_FS_O_READ) == 0) {
    ok = pbl_fs_read(&file, stored, sizeof(*stored)) == (int)sizeof(*stored);
    pbl_fs_close(&file);
  }
  if (ok) {
    stored->name[sizeof(stored->name) - 1] = '\0';
  }
  return ok;
}

static bool prv_get_secondary_name(const ble_addr_t *addr, char *name) {
  struct secondary_name stored;

  if (!prv_read_secondary_name(&stored) || ble_addr_cmp(&stored.addr, addr) != 0 ||
      stored.name[0] == '\0') {
    return false;
  }
  memcpy(name, stored.name, sizeof(stored.name));
  return true;
}

static void prv_set_secondary_name(const ble_addr_t *addr, const char *name) {
  struct secondary_name stored;
  struct pbl_fs_file file;

  if (!bt_bonding_is_secondary(addr)) {
    return;
  }
  if (prv_read_secondary_name(&stored) && ble_addr_cmp(&stored.addr, addr) == 0 &&
      strncmp(stored.name, name, sizeof(stored.name)) == 0) {
    return;
  }

  stored = (struct secondary_name){
    .addr = *addr,
  };
  strncpy(stored.name, name, sizeof(stored.name) - 1);
  if (pbl_fs_open(&file, SECONDARY_NAME_FILENAME,
                  PBL_FS_O_WRITE | PBL_FS_O_CREATE | PBL_FS_O_REPLACE) == 0) {
    if (pbl_fs_truncate(&file, sizeof(stored)) == 0) {
      (void)pbl_fs_write(&file, &stored, sizeof(stored));
    }
    pbl_fs_close(&file);
  }
}
#endif

bool bt_bonding_get_peer_name(const ble_addr_t *addr, char *name) {
  struct pbl_bt_bond_keys stored;

  if (prv_get_prf_pairing(&stored, name) && ble_addr_cmp(&stored.peer.peer_addr, addr) == 0 &&
      name[0] != '\0') {
    return true;
  }
#if defined(CONFIG_BT_MULTI_LINK_EXPERIMENT)
  return prv_get_secondary_name(addr, name);
#else
  return false;
#endif
}

void bt_bonding_set_peer_name(const ble_addr_t *addr, const char *name) {
  char stored_name[PBL_BT_DEVICE_NAME_BUFFER_SIZE];
  struct pbl_bt_bond_keys stored;

  if (!prv_get_prf_pairing(&stored, stored_name) ||
      ble_addr_cmp(&stored.peer.peer_addr, addr) != 0) {
#if defined(CONFIG_BT_MULTI_LINK_EXPERIMENT)
    prv_set_secondary_name(addr, name);
#endif
    return;
  }
  if (strncmp(stored_name, name, sizeof(stored_name)) == 0) {
    return;
  }

  (void)pbl_bt_prf_store_set_pairing_name(name);
}

static void prv_bond_added(const struct pbl_bt_bond_info *info) {
#if defined(CONFIG_BT_MULTI_LINK_EXPERIMENT)
  ble_addr_t phone;
  if (prv_get_phone(&phone) && ble_addr_cmp(&phone, &info->addr) != 0) {
    // A second device: it replaces the one before, the phone stays
    PBL_LOG_INFO("Bonded with a second device");
    prv_keep_phone_and_secondary(&phone, &info->addr);
  } else {
    prv_delete_others(&info->addr);
  }
#else
  prv_delete_others(&info->addr);
#endif

  if (!bt_ctl_is_bluetooth_running()) {
    return;
  }

  bt_link_handle_bond_added();
  bt_advertising_set_reconnectable(true);
  bt_pairability_update_due_to_bonding_change();
}

static void prv_bond_deleted(const ble_addr_t *addr) {
  // The peer paired again since.
  if (pbl_bt_bond_get(addr, nullptr) == 0) {
    return;
  }

  if (!bt_ctl_is_bluetooth_running()) {
    return;
  }

  bt_link_handle_bond_deleted();
  bt_advertising_set_reconnectable(pbl_bt_bond_count() > 0);
  bt_pairability_update_due_to_bonding_change();
}

PBL_BT_BOND_LISTENER_DEFINE(bonding, .added = prv_bond_added, .deleted = prv_bond_deleted);
