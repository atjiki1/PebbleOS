# PebbleOS multi-link (personal build)

[한국어](README.md) · **English**

This is a personal firmware built from the official
[coredevices/PebbleOS](https://github.com/coredevices/PebbleOS) releases with a set of patches on top.
It lets a Pebble Time 2 (obelix) or Pebble Round 2 (getafix) stay connected to **an iPhone and an
iPad at the same time**, groups notifications by sender, and gathers installed apps in an
"Apps" folder.

- Firmware: `v<version>-multilink` under [Releases](https://github.com/atjiki1/PebbleOS/releases)
- Korean language pack: `v<version>-ko` under [atjiki1/PebbleOS-Korean](https://github.com/atjiki1/PebbleOS-Korean/releases)

Everything that differs from the official firmware is listed below. Everything else behaves
exactly like the official firmware.

## 1. A second device (iPhone + iPad)

| | Official firmware | This firmware |
|---|---|---|
| Connections | One phone | One phone + one second device (two BLE links) |
| Notifications from the second device | None | Notifications from a second iOS device such as an iPad (ANCS) |
| Reconnecting | Phone only | Both reconnect automatically; the second device appears under iOS Settings → Bluetooth → "Other Devices" |

**Adding a second device**
1. On the watch, open Settings → Bluetooth and keep that menu open. While only the phone is
   paired, the watch can be paired from another device.
2. On the iPad, open Settings → Bluetooth and tap the watch under "Other Devices" to pair.
3. The iPad shows as connected in the watch's Bluetooth menu, with its name. It reconnects
   automatically after that.

- Only one second device is supported. To replace it, forget the current one in the watch's
  Bluetooth menu, then pair the new one.
- The watch's Bluetooth menu lists the phone first, then the second device.
- The Pebble app runs on the phone (the first device) only. The second device only sends
  notifications.
- If both devices post the same notification within 30 seconds, only the phone's copy is kept.
- Notifications from the second device end their subtitle with `· <device name>`.

## 2. Notifications by sender

Two settings under Settings → Notifications. Both take Never / 1 Day / 1 Week / All.

**Group by Sender**: this setting also exists in the official firmware.
- The official firmware groups Android notifications only. This firmware also groups
  **iPhone and iPad notifications**.
- Notifications are grouped by app and notification title. The same name in two different apps
  makes two groups.
- While this setting is on:
  - Opening a group lets you scroll through that sender's messages only.
  - Opening a single row shows just that notification. Back returns to the list.
  - A group shows the sender's name large at the top. The Clear Group row below it clears that
    sender's notifications from the watch, after a confirmation.

**Deleting a stored notification**: open it and press Select; the menu has Delete.
- It leaves the watch, and the notification centre of the iPhone or iPad that posted it if it
  came over the current connection.
- The message itself (SMS, chat, mail) stays in its app. Only the notification goes.

**Clear on Phone**: a new setting in this firmware, After Viewing (default) or Off.
- A notification seen on the watch is cleared from the iPhone's or iPad's notification centre.
  It stays on the watch.
- Seen means a button was pressed in its popup, or it was opened from the stored notifications.
  A popup that closes by itself untouched clears nothing.
- When the iPhone and the iPad both posted it, both copies are cleared.
- Only notifications received over the current connection can be cleared.

**Popup by Sender**: a new setting in this firmware.
- The popup for a new message also shows that sender's earlier messages with their times, up to
  10 messages.
- More messages from the same sender join the same card instead of adding cards.
- Dismissing that card also dismisses the earlier messages it shows, on the iPhone and iPad as
  well. Closing it with Back dismisses nothing.

As in the official firmware, notifications are stored one by one, and the oldest are removed
first when storage is full.

**Notifications survive a restart**: the official firmware clears the stored notifications every
time the watch starts. This firmware keeps them when the watch is switched off and on, restarts
after an error, or starts again after the battery ran out.
- Installing new firmware still clears them. The build ID of the firmware that stored them is
  recorded and compared.
- Stored notifications that look corrupt are cleared.
- iOS numbers its notifications again after a reconnection, so a notification removed on the
  iPhone or iPad only removes notifications received over the current connection. A kept
  notification is never dismissed by mistake because of a reused number.

## 3. The "Apps" folder in the launcher

- The watch's app list gets an **"Apps" row right after Settings**.
  - If you move Settings in the Pebble app, "Apps" follows it.
- "Apps" opens the **apps installed through the Pebble app, sorted by name**.
  - Sorting ignores case; Korean names come after English ones.
- The main list keeps only the built-in apps (Settings, Notifications, Music, Alarms, Weather, ...).
  - Their order can still be changed in the Pebble app.
- The "Apps" row is hidden while no app is installed.
- Closing an app launched from the folder returns to the folder.
- The "Apps" row exists on the watch only. The list in the iPhone Pebble app does not change.

## 4. Version shown on the watch

- Settings → System → Information shows the official version (e.g. `v4.48.0`). This keeps the
  Pebble app from offering an update.
- The downloaded files have `-multilink` in their names. You can tell that this build is installed
  by the second-device hint in the watch's Bluetooth menu.
- **Do not install the official update if the Pebble app offers one.** It removes all of these
  features. When a new official version comes out, this repository builds the multi-link version
  automatically.

## 5. Automatic builds

`.github/workflows/multilink-release.yml`
- Checks the official repository every day for a new release tag (`vX.Y.Z`).
- For a new tag, applies the patches in `.multilink/patches/` in order to the official source.
- Builds four boards (obelix pvt/dvt, getafix dvt/dvt2) with `CONFIG_BT_MULTI_LINK_EXPERIMENT=y`.
- Publishes the files as the `<tag>-multilink` release, together with `pebbleos.pot`, the list
  of strings in that firmware.
- Builds in the same container as the official firmware build of that tag.
- Reports success or failure through Bark.
- If the official code changes too much for the patches to apply, the build fails and the patches
  have to be updated for the new version. While they are being ported, the tag is listed in
  `.multilink/HOLD` so the daily check does not fail and notify every day.

Ports are tested on a branch first (`ml-v448` for v4.48.0) by
`.github/workflows/build-multilink.yml`: each push builds the firmware, replaces the files of
the [`multilink-test`](https://github.com/atjiki1/PebbleOS/releases/tag/multilink-test)
pre-release and notifies through Bark. Once tested on the watch, the patches are regenerated,
the tag is removed from `.multilink/HOLD` and the release is built.

## 6. Patches

| Patch | Change |
|---|---|
| 0001 | Kconfig option `CONFIG_BT_MULTI_LINK_EXPERIMENT` that gates all of the changes below |
| 0002 | Gather installed apps in an "Apps" folder after Settings, sorted by name |
| 0003 | Group iOS notifications by sender; how groups and single rows open |
| 0004 | Show a sender's earlier messages in the popup (Popup by Sender) |
| 0005 | Keep notifications over a restart (cleared on firmware install) |
| 0006 | Apply removals from iOS to this connection's notifications only |
| 0007 | Keep advertising while a link is free, so a second device can connect next to the phone |
| 0008 | Let a bonding stay out of the PRF store (which keeps the phone's) |
| 0009 | Keep a second device's bonding next to the phone's; two links, three bondings |
| 0010 | Track the second device's link next to the phone's; reconnection adverts only while a bonded device is away |
| 0011 | Solicit ANCS in the reconnection and pairing adverts, so iOS reconnects and lists the watch |
| 0012 | Pair the second device from the Bluetooth menu; the watch asks for security on its link |
| 0013 | A second ANCS (notification) client for the second device; its notification IDs carry a flag |
| 0014 | Keep one copy of a notification posted by both devices; name the second device |
| 0015 | Read the second device's name |
| 0016 | List the phone above the second device in the Bluetooth menu |
| 0017 | Keep the Bluetooth menu's pairing hint within the screen |
| 0018 | Store the second device's name next to its bonding |
| 0019 | Look for the Pebble app's service again while it is missing, e.g. after the phone's Bluetooth restarts |
| 0020 | Log when reconnection advertising turns on or off, and whether it solicits ANCS |
| 0021 | Larger sender name in a group, and a Clear Group row that clears that sender's notifications from the watch |
| 0022 | Clear a notification of the current connection on the iPhone or iPad that posted it (and the other device's copy) |
| 0023 | Setting Clear on Phone (After Viewing by default) |
| 0024 | Delete in a stored notification's menu; clear notifications seen on the watch from the phone |
| 0025 | Fix long Korean sender names cut mid-character and not shown in the group list |
| 0026 | Fix the title of an opened stored notification not shown when a long name was cut mid-character |
| 0027 | Keep stored notification titles up to 128 bytes so long names scroll in full |
| 0028 | Show the new message first in the sender popup, earlier ones newest to oldest |

The code lives in the `ml-v448` branch: these patches on top of v4.48.3, plus the test build
workflow. The branches `multi-link-experiment` and `ml-grouping` hold the patches for v4.47
and earlier, from before the Bluetooth stack was rewritten.

To regenerate the patches (leaving out the CI commits):

    git format-patch v4.48.3..ml-v448 -o .multilink/patches  # then drop the "ci:" patches

## 7. Known limitations

- The second device must be an iOS device (ANCS).
- The second device only provides notifications and notification actions such as Dismiss. Apps,
  settings sync and voice replies work through the phone only.
- A sleeping iPad can take a few minutes to reconnect. Opening Settings → Bluetooth on the iPad
  connects it right away.
- Installing firmware clears all stored notifications.
- After a firmware update the iPad may not reconnect on its own: tap the watch in the iPad's
  Settings → Bluetooth once. During the update the watch briefly runs its recovery firmware,
  which only knows the phone's bonding and turns the iPad away; iOS then stops reconnecting.
  Restarts and airplane mode do not have this problem.
- v4.48.0 stores bondings differently: after updating from v4.47 or earlier, pair the second
  device again (forget the watch on the iPad first).
- Notifications received before the watch restarted stay on the watch even when removed on the
  iPhone or iPad.

This is a personal build and is not officially supported.
