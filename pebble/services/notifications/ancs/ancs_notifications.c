/* SPDX-FileCopyrightText: 2024 Google LLC */
/* SPDX-License-Identifier: Apache-2.0 */

#include <string.h>

#include <pbl/bluetooth/ancs.h>
#include <pbl/i18n/i18n.h>
#include <pbl/kernel/assert.h>
#include <pbl/kernel/malloc.h>
#include <pbl/kernel/time.h>
#include <pbl/logging/logging.h>
#include <pbl/util/pstring.h>

#include <pebble/services/blob_db/ios_notif_pref_db.h>
#include <pebble/services/blob_db/pin_db.h>
#include <pebble/services/blob_db/reminder_db.h>
#if defined(CONFIG_BT_MULTI_LINK_EXPERIMENT)
#include <pbl/bluetooth/gap.h>
#include <pebble/services/bluetooth/bonding.h>
#include <pebble/services/notifications/ancs/ancs.h>
#include <kernel/event_loop.h>
#endif
#include <pebble/services/notifications/ancs/ancs_filtering.h>
#include <pebble/services/notifications/ancs/ancs_item.h>
#include <pebble/services/notifications/ancs/ancs_notifications.h>
#include <pebble/services/notifications/ancs/ancs_notifications_util.h>
#include <pebble/services/notifications/ancs/ancs_phone_call.h>
#include <pebble/services/notifications/ancs/nexmo.h>
#include <pebble/services/notifications/notification_storage.h>
#include <pebble/services/notifications/notifications.h>
#include <pebble/services/time.h>
#include <pebble/services/timeline/attribute.h>
#include <pebble/services/timeline/timeline.h>
#include <pebble/services/timeline/timeline_resources.h>

PBL_LOG_MODULE_DECLARE(service_notifications, CONFIG_SERVICE_NOTIFICATIONS_LOG_LEVEL);

static const Uuid uuid_reminders_data_source = UUID_REMINDERS_DATA_SOURCE;
static const Uuid uuid_calendar_data_source = UUID_CALENDAR_DATA_SOURCE;

// Recovered notifications posted before the session was lost (minus some slack for ones in
// flight) were already delivered or deliberately dropped.
#define RECOVERED_SESSION_LOST_SLACK_S 60
// Recovered notifications older than this are stored without alerting.
#define RECOVERED_ALERT_MAX_AGE_S (5 * 60)

static time_t s_session_lost_time;

static void prv_dismiss_notification(const TimelineItem *notification) {
  const TimelineItemAction *action = timeline_item_find_dismiss_action(notification);

  if (action) {
    timeline_invoke_action(notification, action, nullptr);
  } else {
    char uuid_buffer[UUID_STRING_BUFFER_LENGTH];
    uuid_to_string(&notification->header.id, uuid_buffer);
    PBL_LOG_ERR("Failed to load action for dismissal from %s", uuid_buffer);
  }
}

static void prv_handle_new_ancs_notif(TimelineItem *notification, bool alert, Uuid *id_out) {
  uuid_generate(&notification->header.id);
  if (id_out) {
    *id_out = notification->header.id;
  }
  if (alert) {
    notifications_add_notification(notification);
  } else {
    notification_storage_store(notification);
  }
  timeline_item_destroy(notification);
}

static void prv_handle_ancs_update(TimelineItem *notification,
                                   CommonTimelineItemHeader *existing_header) {
  if (existing_header->dismissed) {
    // this should be dismissed from iOS. Dismiss it again
    PBL_LOG_DBG("ANCS notification already dismissed, dismissing again: %" PRIu32,
                notification->header.ancs_uid);
    prv_dismiss_notification(notification);
  }

  notification->header.status = existing_header->status;
  notification->header.id = existing_header->id;

  // Replace existing version of the notification
  notification_storage_remove(&notification->header.id);
  notification_storage_store(notification);

  // we won't use this anywhere, free up the memory
  timeline_item_destroy(notification);
}

#if defined(CONFIG_BT_MULTI_LINK_EXPERIMENT)
// -------------------------------------------------------------------------------------------------
// The phone and the second device often post the same notification (iMessage, apps signed in on
// both). One is kept: a later copy from the other device is dropped, and when the second device's
// copy came first, the phone's takes its place so actions go to the phone.

#define DUPLICATE_WINDOW_TICKS (30 * PBL_TICK_HZ)
#define DUPLICATE_CACHE_SIZE (8)
//! Longest device name shown on the second device's notifications, in bytes
#define SECONDARY_LABEL_MAX_LENGTH (24)

typedef struct {
  uint32_t hash;
  uint64_t ticks;
  bool is_secondary;
  bool has_id;
  Uuid id;
} RecentNotification;

static RecentNotification s_recent[DUPLICATE_CACHE_SIZE];
static uint8_t s_recent_next;

static uint32_t prv_hash_attribute(uint32_t hash, const struct pbl_bt_ancs_attr *attr) {
  // FNV-1a
  const uint16_t length = attr ? attr->len : 0;
  for (uint16_t i = 0; i < length; i++) {
    hash = (hash ^ attr->value[i]) * 16777619u;
  }
  return (hash ^ 0xFF) * 16777619u;
}

static uint32_t prv_hash_notification(const struct pbl_bt_ancs_attr *const *notif_attributes) {
  uint32_t hash = 2166136261u;
  hash = prv_hash_attribute(hash, notif_attributes[ANCS_NOTIF_ATTR_APP_ID]);
  hash = prv_hash_attribute(hash, notif_attributes[ANCS_NOTIF_ATTR_TITLE]);
  hash = prv_hash_attribute(hash, notif_attributes[ANCS_NOTIF_ATTR_SUBTITLE]);
  hash = prv_hash_attribute(hash, notif_attributes[ANCS_NOTIF_ATTR_MESSAGE]);
  return hash;
}

//! A recent notification with the same content from the other device.
static RecentNotification *prv_find_recent_from_other_device(uint32_t hash, bool is_secondary) {
  const uint64_t now = pbl_uptime_ticks();
  for (int i = 0; i < DUPLICATE_CACHE_SIZE; i++) {
    RecentNotification *recent = &s_recent[i];
    if (recent->ticks && recent->hash == hash && recent->is_secondary != is_secondary &&
        (now - recent->ticks) < DUPLICATE_WINDOW_TICKS) {
      return recent;
    }
  }
  return nullptr;
}

static void prv_remember_recent(uint32_t hash, bool is_secondary, const Uuid *id) {
  RecentNotification *recent = &s_recent[s_recent_next];
  s_recent_next = (s_recent_next + 1) % DUPLICATE_CACHE_SIZE;
  *recent = (RecentNotification){
    .hash = hash,
    .ticks = pbl_uptime_ticks(),
    .is_secondary = is_secondary,
    .has_id = (id != nullptr),
  };
  if (id) {
    recent->id = *id;
  }
}

//! The longest prefix of @p str within @p max_length bytes that splits no UTF-8 sequence.
static size_t prv_utf8_prefix_length(const char *str, size_t max_length) {
  size_t length = strlen(str);
  if (length <= max_length) {
    return length;
  }
  length = max_length;
  while (length > 0 && (((uint8_t)str[length]) & 0xC0) == 0x80) {
    length--;
  }
  return length;
}

//! A subtitle naming the second device, after the notification's own if it has one; null if
//! the name is unknown.
static struct pbl_bt_ancs_attr *prv_create_secondary_subtitle(
    const struct pbl_bt_ancs_attr *subtitle) {
  ble_addr_t addr;
  char name[PBL_BT_DEVICE_NAME_BUFFER_SIZE] = {};
  if (!bt_bonding_get_secondary(&addr) || !bt_bonding_get_peer_name(&addr, name) ||
      name[0] == '\0') {
    return nullptr;
  }
  name[sizeof(name) - 1] = '\0';
  const size_t name_length = prv_utf8_prefix_length(name, SECONDARY_LABEL_MAX_LENGTH);

  static const char separator[] = " \xc2\xb7 "; // " · "
  const size_t subtitle_length = (subtitle && subtitle->len) ? subtitle->len : 0;
  const size_t separator_length = subtitle_length ? (sizeof(separator) - 1) : 0;
  const size_t length = subtitle_length + separator_length + name_length;

  struct pbl_bt_ancs_attr *attr = pbl_malloc_check(sizeof(*attr) + length);
  attr->id = PBL_BT_ANCS_NOTIF_ATTR_SUBTITLE;
  attr->len = (uint16_t)length;
  uint8_t *cursor = attr->value;
  if (subtitle_length) {
    memcpy(cursor, subtitle->value, subtitle_length);
    cursor += subtitle_length;
    memcpy(cursor, separator, separator_length);
    cursor += separator_length;
  }
  memcpy(cursor, name, name_length);
  return attr;
}
#endif

static time_t prv_get_timestamp_from_ancs_date(const struct pbl_bt_ancs_attr *date,
                                               const struct pbl_bt_ancs_attr *app_id) {
  time_t timestamp = ancs_notifications_util_parse_timestamp(date);
  if (timestamp == 0) {
    // Another ANCS / iOS quirk, some apps (i.e. the Phone app)
    // send an invalid-length string as date...
    // Apple rdar://19639333
    timestamp = pbl_realtime();

    // copy out app ID to a char buffer
    char app_id_buffer[app_id->len + 1];
    ancs_attr_to_cstring(app_id, app_id_buffer);
    PBL_LOG_WRN("No valid date. Offending iOS app: %s", app_id_buffer);
  }

  return timestamp;
}

static bool prv_calendar_reminder_filter(SerializedTimelineItemHeader *hdr, void *context) {
  // Check that the data source is the calendar app
  TimelineItem pin;
  pin_db_read_item_header(&pin, &hdr->common.parent_id);
  if (uuid_equal(&pin.header.parent_id, &uuid_calendar_data_source)) {
    return true;
  }
  return false;
}

static bool prv_should_ignore_because_calendar_reminder(const struct pbl_bt_ancs_attr *app_id,
                                                        time_t timestamp,
                                                        const struct pbl_bt_ancs_attr *title) {
  if (!ancs_attr_equal_cstring(app_id, IOS_CALENDAR_APP_ID)) {
    return false;
  }

  // If reminder database is empty, we can't have any calendar reminders
  if (reminder_db_is_empty()) {
    return false;
  }

  // copy out calendar event title to a char buffer
  char calendar_title_buffer[title->len + 1];
  ancs_attr_to_cstring(title, calendar_title_buffer);

  TimelineItem reminder;

  // Check if we have a matching reminder for this calendar event
  if (reminder_db_find_by_timestamp_title(timestamp, calendar_title_buffer,
                                          prv_calendar_reminder_filter, &reminder)) {
    timeline_item_free_allocated_buffer(&reminder);
    return true;
  }

  return false;
}

static bool prv_reminder_filter(SerializedTimelineItemHeader *hdr, void *context) {
  // Check that the data source is the reminders app
  TimelineItem pin;
  pin_db_read_item_header(&pin, &hdr->common.parent_id);
  if (uuid_equal(&pin.header.parent_id, &uuid_reminders_data_source)) {
    return true;
  }
  return false;
}

static bool prv_should_ignore_because_time_reminder(
    const struct pbl_bt_ancs_attr *app_id, time_t timestamp, const struct pbl_bt_ancs_attr *title,
    uint32_t uid, const struct pbl_bt_ancs_attr *attr_action_neg) {
  if (!ancs_attr_equal_cstring(app_id, IOS_REMINDERS_APP_ID)) {
    return false;
  }

  // copy out reminder title to a char buffer
  char reminder_title_buffer[title->len + 1];
  ancs_attr_to_cstring(title, reminder_title_buffer);

  TimelineItem reminder;

  // If we found an existing reminder, replace its dismiss action with ancs negative action
  if (reminder_db_find_by_timestamp_title(timestamp, reminder_title_buffer, prv_reminder_filter,
                                          &reminder)) {
    ancs_item_update_dismiss_action(&reminder, uid, attr_action_neg);

    // Overwrite the existing item and notify system that reminder was updated
    reminder_db_insert_item(&reminder);
    timeline_item_free_allocated_buffer(&reminder);
    return true;
  }
  return false;
}

static bool prv_find_existing_notification(TimelineItem *notification,
                                           CommonTimelineItemHeader *existing_header_out) {
  // iOS' Calendar app uses the timestamp of the ANCS notification for the time of the event, not
  // the time the notification was sent. If a calendar event has multiple notifications, for
  // example, 15 mins before and 5 minutes before, ANCS will send 2x ANCS notifications. Because our
  // dupe detection is based on the ANCS timestamp field, it filters out any calendar event reminder
  // following the initial one. Therefore, skip dupe filtering for ANCS notifications from the
  // calendar app. Also note that the 1st will be "removed" by ANCS as the 2nd gets sent out.
  // Therefore, we do not need to do anything special to "clean up" any previous reminders for the
  // same event.
  if (notification->header.layout == LayoutIdCalendar) {
    return false;
  }

  // Check if the notification is a duplicate/update
  return notification_storage_find_ancs_notification_by_timestamp(notification,
                                                                  existing_header_out);
}

static bool prv_should_ignore_because_duplicate(TimelineItem *notification,
                                                CommonTimelineItemHeader *existing_header) {
  return (notification->header.ancs_uid == existing_header->ancs_uid);
}

static bool prv_should_ignore_because_apple_mail_dot_app_bug(
    const struct pbl_bt_ancs_attr *app_id, const struct pbl_bt_ancs_attr *message) {
  // Apple's Mail.app sometimes sends a notification with "Loading..." or
  // "This message has no content." when Mail.app is still fetching the body of the email.
  // Obviously this only works around the issue when the language is set to English.
  if (!ancs_attr_equal_cstring(app_id, IOS_MAIL_APP_ID)) {
    return false;
  }
  static const char loading_str[] = "Loading\xe2\x80\xa6";
  if (ancs_attr_equal_cstring(message, loading_str)) {
    return true;
  }
  static const char no_content_str[] = "This message has no content.";
  if (ancs_attr_equal_cstring(message, no_content_str)) {
    return true;
  }
  return false;
}

static bool prv_should_ignore_because_stale(time_t timestamp) {
  static const time_t MAXIMUM_NOTIFY_TIME = 2 * 60 * 60; // 2 hours
  static const time_t INVALID_TIME = ~0;

  const time_t now = pbl_realtime();
  // Ignore notifications older than 2 hours (Mail.app Fetch can be set to hourly). Location based
  // reminders come with an invalid timestamp.
  if (timestamp < (now - MAXIMUM_NOTIFY_TIME) && timestamp != INVALID_TIME) {
    PBL_LOG_DBG("Not presenting stale notif (ts=%ld)", (long)timestamp);
    return true;
  }

  return false;
}

static bool prv_should_ignore_because_not_missed(bool has_valid_date, time_t timestamp) {
  // Without a date the notification can't be placed relative to the disconnection.
  if (!has_valid_date || s_session_lost_time == 0) {
    return true;
  }
  return timestamp < (s_session_lost_time - RECOVERED_SESSION_LOST_SLACK_S);
}

static bool prv_should_ignore_because_muted(const iOSNotifPrefs *app_notif_prefs) {
  return ancs_filtering_is_muted(app_notif_prefs);
}

static bool prv_should_ignore_notification(uint32_t uid, time_t timestamp,
                                           const struct pbl_bt_ancs_attr *const *notif_attributes,
                                           iOSNotifPrefs *app_notif_prefs) {
  const struct pbl_bt_ancs_attr *app_id = notif_attributes[ANCS_NOTIF_ATTR_APP_ID];
  const struct pbl_bt_ancs_attr *message = notif_attributes[ANCS_NOTIF_ATTR_MESSAGE];
  const struct pbl_bt_ancs_attr *title = notif_attributes[ANCS_NOTIF_ATTR_TITLE];
  const struct pbl_bt_ancs_attr *subtitle = notif_attributes[ANCS_NOTIF_ATTR_SUBTITLE];
  const struct pbl_bt_ancs_attr *negative_action =
      notif_attributes[ANCS_NOTIF_ATTR_NEGATIVE_ACTION_LABEL];

  if (prv_should_ignore_because_muted(app_notif_prefs)) {
    char app_id_buffer[app_id->len + 1];
    ancs_attr_to_cstring(app_id, app_id_buffer);

    PBL_LOG_DBG("Ignoring notification from <%s>: Muted", app_id_buffer);
    return true;
  }

  if (ancs_filtering_matches_rules(app_notif_prefs, title, subtitle, message)) {
    char app_id_buffer[app_id->len + 1];
    ancs_attr_to_cstring(app_id, app_id_buffer);

    PBL_LOG_DBG("Ignoring notification from <%s>: Matched filtering rule", app_id_buffer);
    return true;
  }

  // filter out mail buggy mail messages
  if (prv_should_ignore_because_apple_mail_dot_app_bug(app_id, message)) {
    PBL_LOG_ERR("Ignoring ANCS notification because Mail.app bug");
    return true;
  }

  // Calendar and time-based Reminders app reminders are handled through the mobile app and are
  // added to reminder_db, so we filter them out to avoid doubling up. Notifications from other
  // apps and location-based reminder are handled as regular notifications.

  // filter out extraneous calendar messages
  if (prv_should_ignore_because_calendar_reminder(app_id, timestamp, title)) {
    PBL_LOG_DBG("Ignoring ANCS calendar notification because reminders are set");
    return true;
  }

  // filter out time based reminder notifications
  if (prv_should_ignore_because_time_reminder(app_id, timestamp, title, uid, negative_action)) {
    PBL_LOG_DBG(
        "Ignoring ANCS reminders notification because existing "
        "time-based reminder was found in db");
    return true;
  }

  // filter out super-old notifications
  if (prv_should_ignore_because_stale(timestamp)) {
    return true;
  }

  return false;
}

#if defined(CONFIG_BT_MULTI_LINK_EXPERIMENT)
// iOS numbers notifications again after a reconnection, so a removal only matches notifications
// received over the current connection. Kept notifications then never go by a reused number.
#define SESSION_UID_COUNT 128
static uint32_t s_session_uids[SESSION_UID_COUNT];
static uint32_t s_session_uid_used[SESSION_UID_COUNT / 32];
static uint8_t s_session_uid_next;

static bool prv_session_uid_used(unsigned int index) {
  return (s_session_uid_used[index / 32] & (1UL << (index % 32))) != 0;
}

static bool prv_session_has_uid(uint32_t uid) {
  for (unsigned int i = 0; i < SESSION_UID_COUNT; i++) {
    if (prv_session_uid_used(i) && (s_session_uids[i] == uid)) {
      return true;
    }
  }
  return false;
}

static void prv_session_remember_uid(uint32_t uid) {
  if (prv_session_has_uid(uid)) {
    return;
  }
  s_session_uids[s_session_uid_next] = uid;
  s_session_uid_used[s_session_uid_next / 32] |= (1UL << (s_session_uid_next % 32));
  s_session_uid_next = (s_session_uid_next + 1) % SESSION_UID_COUNT;
}

// The phone's and the second device's copy of one notification: the watch keeps one.
#define DUPLICATE_LINK_COUNT 8
typedef struct {
  Uuid id;
  uint32_t other_uid;
  bool used;
} DuplicateLink;
static DuplicateLink s_duplicate_links[DUPLICATE_LINK_COUNT];
static uint8_t s_duplicate_link_next;

static void prv_link_duplicate(const Uuid *id, uint32_t other_uid) {
  s_duplicate_links[s_duplicate_link_next] = (DuplicateLink){
    .id = *id,
    .other_uid = other_uid,
    .used = true,
  };
  s_duplicate_link_next = (s_duplicate_link_next + 1) % DUPLICATE_LINK_COUNT;
}

// Notifications the watch cleared on their device while keeping them: their removal is ignored.
#define SELF_CLEARED_COUNT 32
static uint32_t s_self_cleared[SELF_CLEARED_COUNT];
static uint32_t s_self_cleared_used;
static uint8_t s_self_cleared_next;

static int prv_self_cleared_index(uint32_t uid) {
  for (int i = 0; i < SELF_CLEARED_COUNT; i++) {
    if ((s_self_cleared_used & (1UL << i)) && (s_self_cleared[i] == uid)) {
      return i;
    }
  }
  return -1;
}

static void prv_remember_self_cleared(uint32_t uid) {
  s_self_cleared[s_self_cleared_next] = uid;
  s_self_cleared_used |= (1UL << s_self_cleared_next);
  s_self_cleared_next = (s_self_cleared_next + 1) % SELF_CLEARED_COUNT;
}

static bool prv_take_self_cleared(uint32_t uid) {
  const int index = prv_self_cleared_index(uid);
  if (index < 0) {
    return false;
  }
  s_self_cleared_used &= ~(1UL << index);
  return true;
}

//! Clears a notification of the current connection from its device's notification centre.
//! @param id If not null, the stored notification the UID must still stand for.
static void prv_clear_on_device(uint32_t uid, const Uuid *id, bool keep_on_watch) {
  if (!prv_session_has_uid(uid) || (keep_on_watch && prv_self_cleared_index(uid) >= 0)) {
    return;
  }
  if (id) {
    Uuid found;
    if (!notification_storage_find_ancs_notification_id(uid, &found) || !uuid_equal(&found, id)) {
      return;
    }
  }
  if (keep_on_watch) {
    prv_remember_self_cleared(uid);
  }
  PBL_LOG_DBG("Clearing ANCS notification on its device: %" PRIu32, uid);
  ancs_perform_action(uid, PBL_BT_ANCS_ACTION_NEGATIVE);
}

typedef struct {
  Uuid id;
  uint32_t uid;
  bool keep_on_watch;
} ClearRequest;

static void prv_clear_on_devices_cb(void *data) {
  ClearRequest *request = data;
  prv_clear_on_device(request->uid, &request->id, request->keep_on_watch);
  for (int i = 0; i < DUPLICATE_LINK_COUNT; i++) {
    DuplicateLink *link = &s_duplicate_links[i];
    if (link->used && uuid_equal(&link->id, &request->id)) {
      prv_clear_on_device(link->other_uid, nullptr, request->keep_on_watch);
      link->used = false;
    }
  }
  pbl_free(request);
}

void ancs_notifications_clear_on_devices(const TimelineItem *item, bool keep_on_watch) {
  if (!item || !timeline_item_is_ancs_notif(item) || item->header.dismissed) {
    return;
  }
  ClearRequest *request = pbl_malloc_check(sizeof(*request));
  *request = (ClearRequest){
    .id = item->header.id,
    .uid = item->header.ancs_uid,
    .keep_on_watch = keep_on_watch,
  };
  launcher_task_add_callback(prv_clear_on_devices_cb, request);
}

void ancs_notifications_forget_session(bool is_secondary) {
  for (unsigned int i = 0; i < SESSION_UID_COUNT; i++) {
    if (prv_session_uid_used(i) &&
        (((s_session_uids[i] & ANCS_SECONDARY_UID_FLAG) != 0) == is_secondary)) {
      s_session_uid_used[i / 32] &= ~(1UL << (i % 32));
    }
  }
}
#endif

void ancs_notifications_handle_message(const struct pbl_bt_ancs_notif *notif, bool is_recovered,
                                       const struct pbl_bt_ancs_attr *const *notif_attributes,
                                       const struct pbl_bt_ancs_attr *const *app_attributes) {
  PBL_ASSERTN(notif_attributes && app_attributes);
#if defined(CONFIG_BT_MULTI_LINK_EXPERIMENT)
  // Freed at cleanup, so set before the first jump there
  struct pbl_bt_ancs_attr *secondary_subtitle = nullptr;
#endif

  const uint32_t uid = notif->uid;

  const struct pbl_bt_ancs_attr *app_id = notif_attributes[ANCS_NOTIF_ATTR_APP_ID];
  if (!app_id || app_id->len == 0) {
    PBL_LOG_ERR("Can't handle notifications without an app id");
    return;
  }

  const struct pbl_bt_ancs_attr *title = notif_attributes[ANCS_NOTIF_ATTR_TITLE];
  const struct pbl_bt_ancs_attr *display_name = app_attributes[ANCS_APP_ATTR_DISPLAY_NAME];
  const struct pbl_bt_ancs_attr *date = notif_attributes[ANCS_NOTIF_ATTR_DATE];
  const struct pbl_bt_ancs_attr *message = notif_attributes[ANCS_NOTIF_ATTR_MESSAGE];

  iOSNotifPrefs *app_notif_prefs = ios_notif_pref_db_get_prefs(app_id->value, app_id->len);
  ancs_filtering_record_app(&app_notif_prefs, app_id, display_name, title);

  if (nexmo_is_reauth_sms(app_id, message)) {
    nexmo_handle_reauth_sms(uid, app_id, message, app_notif_prefs);
    goto cleanup;
  }

  const time_t timestamp = prv_get_timestamp_from_ancs_date(date, app_id);

  if (prv_should_ignore_notification(uid, timestamp, notif_attributes, app_notif_prefs)) {
    goto cleanup;
  }

  if (is_recovered) {
    const bool has_valid_date = date && (ancs_notifications_util_parse_timestamp(date) != 0);
    if (prv_should_ignore_because_not_missed(has_valid_date, timestamp)) {
      PBL_LOG_DBG("Ignoring pre-existing ANCS notification: %" PRIu32, uid);
      goto cleanup;
    }
  }

#if defined(CONFIG_BT_MULTI_LINK_EXPERIMENT)
  const bool is_secondary = (uid & ANCS_SECONDARY_UID_FLAG) != 0;
  const uint32_t content_hash = prv_hash_notification(notif_attributes);
  RecentNotification *duplicate = prv_find_recent_from_other_device(content_hash, is_secondary);
  // The phone's copy replaces a stored copy from the second device
  Uuid replace_id = {};
  bool replace_secondary_copy = false;
  if (duplicate) {
    if (is_secondary || !duplicate->has_id) {
      PBL_LOG_DBG("Dropping ANCS notification also posted by the other device: %" PRIu32, uid);
      if (duplicate->has_id) {
        // Cleared on its device with the copy that is kept
        prv_session_remember_uid(uid);
        prv_link_duplicate(&duplicate->id, uid);
      }
      goto cleanup;
    }
    replace_id = duplicate->id;
    replace_secondary_copy = true;
    duplicate->ticks = 0; // Consumed
  }

  // Name the second device on its notifications
  const struct pbl_bt_ancs_attr *labeled_attributes[ANCS_NOTIF_ATTR_COUNT];
  if (is_secondary) {
    secondary_subtitle = prv_create_secondary_subtitle(notif_attributes[ANCS_NOTIF_ATTR_SUBTITLE]);
    if (secondary_subtitle) {
      memcpy(labeled_attributes, notif_attributes, sizeof(labeled_attributes));
      labeled_attributes[ANCS_NOTIF_ATTR_SUBTITLE] = secondary_subtitle;
      notif_attributes = labeled_attributes;
    }
  }
#endif

  // If this is an incoming call, let the phone service handle it
  // It would be nice to handle FaceTime calls with the phone service but it doesn't look like we
  // can.
  const bool is_notification_from_phone_app = ancs_notifications_util_is_phone(app_id);
  const bool has_incoming_call_property = (notif->category == PBL_BT_ANCS_CATEGORY_INCOMING_CALL);
  const bool has_missed_call_property = (notif->category == PBL_BT_ANCS_CATEGORY_MISSED_CALL);
  if (is_notification_from_phone_app) {
    if (has_incoming_call_property) {
      ancs_phone_call_handle_incoming(uid, notif_attributes);
      goto cleanup;
    }

    // When declining a phone call from the Phone UI we still get a missed call notification
    // with a different UID. We don't want to show a missed call notification / pin in this case.
    if (has_missed_call_property && ancs_phone_call_should_ignore_missed_calls()) {
      PBL_LOG_DBG("Ignoring missed call");
      goto cleanup;
    }
  }

  // add a notification
  const ANCSAppMetadata *app_metadata = ancs_notifications_util_get_app_metadata(app_id);
  TimelineItem *notification = ancs_item_create_and_populate(
      notif_attributes, app_attributes, app_metadata, app_notif_prefs, timestamp, notif);
  if (!notification) {
    goto cleanup;
  }
  notification->header.ancs_uid = uid;
  notification->header.type = TimelineItemTypeNotification;
  notification->header.layout = LayoutIdNotification;
  notification->header.ancs_notif = true;
  notification->header.silent = ((notif->flags & PBL_BT_ANCS_FLAG_SILENT) != 0);

#if defined(CONFIG_BT_MULTI_LINK_EXPERIMENT)
  prv_session_remember_uid(uid);
#endif
  notification_storage_lock();
#if defined(CONFIG_BT_MULTI_LINK_EXPERIMENT)
  Uuid stored_id = {};
  bool has_stored_id = false;
  if (replace_secondary_copy) {
    TimelineItem existing = {};
    if (notification_storage_get(&replace_id, &existing)) {
      CommonTimelineItemHeader secondary_header = existing.header;
      prv_link_duplicate(&replace_id, existing.header.ancs_uid);
      timeline_item_free_allocated_buffer(&existing);
      PBL_LOG_DBG("Phone's copy replaces the second device's: %" PRIu32, uid);
      prv_handle_ancs_update(notification, &secondary_header);
      notification_storage_unlock();
      goto cleanup;
    }
  }
#endif
  // filter out duplicate notifications
  CommonTimelineItemHeader existing_header;
  if (prv_find_existing_notification(notification, &existing_header)) {
    if (prv_should_ignore_because_duplicate(notification, &existing_header)) {
      PBL_LOG_DBG("Duplicate ANCS notification: %" PRIu32, uid);
      timeline_item_destroy(notification);
      notification_storage_unlock();
      goto cleanup;
    }
    PBL_LOG_DBG("Updating ANCS notification: %" PRIu32, uid);
#if defined(CONFIG_BT_MULTI_LINK_EXPERIMENT)
    stored_id = existing_header.id;
    has_stored_id = true;
#endif
    prv_handle_ancs_update(notification, &existing_header);
  } else {
    const bool alert = !is_recovered || (timestamp >= (pbl_realtime() - RECOVERED_ALERT_MAX_AGE_S));
    PBL_LOG_DBG("New ANCS notification: %" PRIu32 " (recovered=%d, alert=%d)", uid, is_recovered,
                alert);
#if defined(CONFIG_BT_MULTI_LINK_EXPERIMENT)
    prv_handle_new_ancs_notif(notification, alert, &stored_id);
    has_stored_id = true;
#else
    prv_handle_new_ancs_notif(notification, alert, nullptr);
#endif
  }

  notification_storage_unlock();

#if defined(CONFIG_BT_MULTI_LINK_EXPERIMENT)
  prv_remember_recent(content_hash, is_secondary, has_stored_id ? &stored_id : nullptr);
#endif

  // if missed call, also add a pin
  if (is_notification_from_phone_app && has_missed_call_property) {
    TimelineItem *missed_call_pin = ancs_item_create_and_populate(
        notif_attributes, app_attributes, app_metadata, app_notif_prefs, timestamp, notif);
    if (missed_call_pin == nullptr) {
      goto cleanup;
    }
    timeline_add_missed_call_pin(missed_call_pin, uid);
    timeline_item_destroy(missed_call_pin);
  }

cleanup:
#if defined(CONFIG_BT_MULTI_LINK_EXPERIMENT)
  pbl_free(secondary_subtitle);
#endif
  ios_notif_pref_db_free_prefs(app_notif_prefs);
}

void ancs_notifications_handle_session_lost(void) {
  s_session_lost_time = pbl_realtime();
}

void ancs_notifications_handle_notification_removed(const struct pbl_bt_ancs_notif *notif) {
  const uint32_t ancs_uid = notif->uid;

#if defined(CONFIG_BT_MULTI_LINK_EXPERIMENT)
  if (!prv_session_has_uid(ancs_uid)) {
    PBL_LOG_DBG("Removal of a notification from an earlier connection: %" PRIu32, ancs_uid);
    if (notif->category == PBL_BT_ANCS_CATEGORY_INCOMING_CALL) {
      ancs_phone_call_handle_removed(ancs_uid);
    }
    return;
  }
  if (prv_take_self_cleared(ancs_uid)) {
    PBL_LOG_DBG("Removal after clearing on the device, kept: %" PRIu32, ancs_uid);
    return;
  }
#endif

  Uuid *notification_id = pbl_malloc_check(sizeof(Uuid));

  if (notification_storage_find_ancs_notification_id(ancs_uid, notification_id)) {
    PBL_LOG_DBG("Notification removed from notification centre: (UID: %" PRIu32 ")", ancs_uid);
    notification_storage_set_status(notification_id, TimelineItemStatusDismissed);

    notifications_handle_notification_acted_upon(notification_id);
  } else {
    // notification_id is passed into an event if a matching notification was found, so it will
    // be freed by the system later
    pbl_free(notification_id);
  }

  if (notif->category == PBL_BT_ANCS_CATEGORY_INCOMING_CALL) {
    ancs_phone_call_handle_removed(ancs_uid);
  }
}

void ancs_notifications_handle_access_denied(void) {
  AttributeList attr_list = {};
  attribute_list_add_cstring(&attr_list, AttributeIdTitle,
                             pbl_i18n_get("iPhone Notifications Blocked", &attr_list));
  attribute_list_add_cstring(
      &attr_list, AttributeIdBody,
      pbl_i18n_get("Your iPhone is not sharing notifications with this watch. On your iPhone, open "
                   "Settings > Bluetooth, tap the (i) next to your Pebble and turn on Share System "
                   "Notifications.",
                   &attr_list));
  attribute_list_add_uint32(&attr_list, AttributeIdIconTiny, TIMELINE_RESOURCE_GENERIC_WARNING);
  attribute_list_add_uint8(&attr_list, AttributeIdBgColor, GColorOrangeARGB8);

  TimelineItem *item = timeline_item_create_with_attributes(
      pbl_realtime(), 0, TimelineItemTypeNotification, LayoutIdNotification, &attr_list, nullptr);
  pbl_i18n_free_all(&attr_list);
  attribute_list_destroy_list(&attr_list);
  if (!item) {
    return;
  }
  notifications_add_notification(item);
  timeline_item_destroy(item);
}
