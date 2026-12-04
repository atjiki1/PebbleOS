/* SPDX-FileCopyrightText: 2026 Core Devices LLC */
/* SPDX-License-Identifier: Apache-2.0 */

#pragma once

#include <stdbool.h>

#include <pbl/bluetooth/gap.h>
#include <pbl/bluetooth/prf_store.h>

#include <nimble/ble.h>

/**
 * @defgroup services_bluetooth_bonding Bonding
 * @ingroup services_bluetooth
 * @brief What the firmware does with the bonds the Bluetooth stack keeps.
 *
 * Only one bond is kept, the phone's: bonding with a new peer deletes the others. The stack's
 * store shares it with the PRF store, which the recovery firmware uses. The PRF store also has
 * the phone's name and the root keys.
 * @{
 */

/**
 * @brief Leave the stack one bond, before it starts: the one the PRF store has, if any.
 */
void bt_bonding_init(void);

/**
 * @brief Get the root keys, generating them the first time.
 *
 * @param[out] keys Array of @c PBL_BT_PRF_STORE_ROOT_KEY_NUM keys, indexed by key type.
 * @retval 0 on success.
 * @retval -EIO if they could not be generated.
 */
int bt_bonding_get_root_keys(uint8_t keys[][PBL_BT_PRF_STORE_KEY_SIZE]);

/**
 * @brief Get the name of a bonded peer.
 *
 * @param addr Identity address of the peer.
 * @param[out] name Buffer of @c PBL_BT_DEVICE_NAME_BUFFER_SIZE bytes.
 * @return True if a name is stored for the peer.
 */
bool bt_bonding_get_peer_name(const ble_addr_t *addr, char *name);

/**
 * @brief Store the name of a bonded peer.
 *
 * @param addr Identity address of the peer.
 * @param name The name.
 */
void bt_bonding_set_peer_name(const ble_addr_t *addr, const char *name);

/** @} */

#if defined(CONFIG_BT_MULTI_LINK_EXPERIMENT)
/**
 * Whether @p addr is the second device: bonded next to the phone, whose bonding is the one in
 * the PRF store.
 */
bool bt_bonding_is_secondary(const ble_addr_t *addr);

/** Whether a second device is bonded next to the phone. */
bool bt_bonding_has_secondary(void);

/** The second device's identity address, if one is bonded. @p addr may be null. */
bool bt_bonding_get_secondary(ble_addr_t *addr);

/** While on, a new bonding next to the phone's is the second device's. */
void bt_bonding_set_secondary_pairing(bool enabled);

bool bt_bonding_is_secondary_pairing(void);
#endif
