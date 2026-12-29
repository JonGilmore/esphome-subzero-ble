#pragma once

// SubzeroHub — the connection state machine, lifted out of YAML scripts
// and into a testable C++ class. One instance per appliance.
//
// The hub doesn't inherit from ESPHome's component / BLEClientNode
// classes — staying as a plain class keeps the host gtest build clean.
// All side effects go through:
//
//   * BleTransport (ble_transport.h) — every IDF call: write, register
//     for notify, request encryption, GATT db dump, cache management,
//     bond removal. EspIdfTransport adapts to the real Bluedroid stack
//     in production; MockBleTransport records calls for tests.
//   * Scheduler (scheduler.h) — every multi-stage delay chain. ESPHome's
//     Scheduler in production; FakeScheduler in tests.
//   * Status / PIN callbacks — for the `${prefix}_debug` text_sensor
//     and the `${prefix}_pin_input` text input. The hub doesn't depend
//     on ESPHome sensor types directly.
//
// Subclasses (FridgeHub / DishwasherHub / RangeHub) override
// parse_and_dispatch_() to call the right `parse_X(json)` and
// `dispatch_X(state, bus)` from subzero_protocol.

#include "../subzero_protocol/buffer.h"
#include "../subzero_protocol/commands.h"
#include "ble_transport.h"
#include "scheduler.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <vector>

namespace esphome {
namespace subzero_appliance {

class SubzeroHub {
public:
  // Default-constructible so the hub can be declared as an ESPHome
  // global variable. Wire up via set_transport/set_scheduler/set_name
  // in on_boot before any handle_* call lands. Tests construct the hub
  // and immediately call those setters.
  SubzeroHub() = default;

  // Must not touch scheduler_ or transport_: they can be gone already.
  virtual ~SubzeroHub() {
    if (encryption_owner_ == this)
      encryption_owner_ = nullptr;
  }

  // Configuration setters — must be called once at startup before any
  // BLE event is dispatched to the hub. The hub holds non-owning
  // pointers to all three; lifetime is the caller's responsibility.
  void set_transport(BleTransport *t) { transport_ = t; }
  void set_scheduler(Scheduler *s) { scheduler_ = s; }
  void set_name(std::string n) { name_ = std::move(n); }

  // ---- YAML-driven entry points (called from triggers / actions) ----

  // Connection lifecycle (called from ble_client's on_connect /
  // on_disconnect / on_passkey_request triggers).
  void handle_connected();
  // `reason` is the IDF esp_gatt_conn_reason_t, or one of the kReason*
  // values below when the link never came up.
  void handle_disconnected(int reason = kReasonUnknown);
  static constexpr int kReasonUnknown = -1;
  static constexpr int kReasonOpenFailed = -2;
  static constexpr int kReasonSearchFailed = -3;
  // Returns the passkey to reply with, or 0 if no PIN is stored
  // (caller should still call passkey_reply with 0 or skip).
  std::uint32_t handle_passkey_request();
  // ESP_GAP_BLE_AUTH_CMPL_EVT. On failure Status keeps the reason until
  // the link drops; the connection flow itself is unchanged.
  void handle_auth_complete(bool success, int fail_reason, int auth_mode);
  // ESP_GAP_BLE_SEC_REQ_EVT: the appliance asked for security. ESPHome accepts,
  // which can start a pairing that the hub did not request.
  void handle_security_request();
  // ESP_GATTC_DIS_SRVC_CMPL_EVT: a discovery rebuilt the GATT cache.
  void handle_discovery_complete();

  // BLE indication arrivals (called from D5/D6 notify sensor lambdas).
  // D5 is the control channel — heartbeat only, resets zombie counter.
  // D6 is the data channel — accumulates fragments into json_buf_ and
  // triggers parse_and_dispatch_() once a complete message lands.
  void handle_d5_notify(const std::uint8_t *data, std::size_t len);
  void handle_d6_notify(const std::uint8_t *data, std::size_t len);

  // 60s interval tick (called from interval block).
  void do_periodic_poll();

  // ---- Button actions ----

  // "Connect" button — full reset, BLE client takes care of dialing.
  // The actual `ble_client.connect:` action stays in YAML; this method
  // resets the hub state so post_bond runs cleanly on the next connect.
  void press_connect();
  // "Start Pairing" — write display_pin to D5.
  void press_start_pairing();
  // "Submit PIN & Unlock" — write unlock_channel to D5, then 3s later
  // write get_async to D5. (The new D6 polling path is taken on the
  // next periodic_poll cycle.)
  void press_submit_pin();
  // "Poll" button — re-unlock D6 + write get_async to D6.
  void press_poll();
  // "Log Debug Info" — enable debug, force disconnect (auto_connect
  // brings it back with a fresh full poll).
  void press_log_debug_info();
  // "Reset Pairing" — clear bond + handles, full state wipe.
  // The actual ble_client.disconnect / remove_bond actions stay in
  // YAML; this method handles all the in-process cleanup.
  void press_reset_pairing();

  // ---- Property writes (HA -> appliance via `set` on D5) ----
  //
  // All three forward to write_set_property_(); the type-specific
  // overloads exist so callers don't have to JSON-format the value
  // themselves. No-ops when the channel isn't open (d5_handle_ == 0)
  // or PIN isn't confirmed — same guard as write_unlock_channel_.
  void write_set_bool(const std::string &key, bool value);
  void write_set_int(const std::string &key, int value);
  void write_set_string(const std::string &key, const std::string &value);

  // ---- Configuration setters (called once at boot) ----

  // The PIN in the HA text input. on_value writes through this.
  void set_stored_pin(const std::string &pin);
  void set_pin_confirmed(bool v) { pin_confirmed_ = v; }
  void set_debug_mode(bool enabled) { debug_mode_ = enabled; }
  // 0 disables the scheduled session refresh.
  void set_session_refresh_interval_ms(std::uint32_t ms) {
    session_refresh_interval_ms_ = ms;
  }
  // Fires whenever a connection diagnostic below changes.
  void set_metrics_callback(std::function<void()> cb) {
    metrics_cb_ = std::move(cb);
  }

  // Public so tests can advance the fake scheduler to exactly the refresh
  // deadline
  static constexpr std::uint32_t kSessionRefreshIntervalMs = 18 * 60 * 1000;
  // Upper bound on how long progress chatter stays muted for a session
  // refresh. A healthy refresh re-polls within a few seconds; if one
  // takes longer than this, something is wrong and the user should see
  // it rather than a Status frozen at "Connected and polling."
  // Public for the same reason as kSessionRefreshIntervalMs.
  static constexpr std::uint32_t kSessionRefreshQuietMaxMs = 90 * 1000;
  // A connection with no full-state snapshot this long after get_async
  // counts toward sessions_without_snapshot().
  static constexpr std::uint32_t kSnapshotWarnMs = 15 * 1000;
  // Delay before the reconnect that follows an SMP 0x08 pairing failure.
  static constexpr std::uint32_t kPairingRetryDelayMs = 500;
  // Limit for each wait of a fast reconnect that must discover again (for
  // encryption, then for the discovery). It subscribes anyway after that.
  static constexpr std::uint32_t kRediscoverTimeoutMs = 10 * 1000;
  // Bluedroid has one SMP state machine for all links and gives up on a
  // silent peer after 30 s. Any link that closes in that time frees the
  // timer (smp_connect_callback), and SMP then stays busy for every
  // appliance. Past this limit the hub drops its own link to clear it.
  static constexpr std::uint32_t kEncryptTimeoutMs = 35 * 1000;
  // How often a hub looks again while another appliance encrypts.
  static constexpr std::uint32_t kEncryptGateRetryMs = 1000;
  static constexpr std::uint32_t kRefreshPostponeMs = 5 * 1000;
  // Reconnect after a failed pairing if the stack left the link up.
  static constexpr std::uint32_t kPairingFailedReconnectMs = 60 * 1000;
  // An appliance that ignores pairing holds the gate for 30 s per attempt.
  // Wait 1, 2, 4... minutes between attempts so the others get their turn.
  static constexpr std::uint32_t kPairingBackoffMinMs = 60 * 1000;
  static constexpr std::uint32_t kPairingBackoffMaxMs = 16 * 60 * 1000;
  // Poll ticks in a row that found a session up but could not poll.
  static constexpr int kMaxStalledPolls = 5;
  // Status text callback — connected to ${prefix}_debug.publish_state.
  void set_status_callback(std::function<void(const std::string &)> cb) {
    status_cb_ = std::move(cb);
  }
  // PIN-input text callback — connected to
  // ${prefix}_pin_input.publish_state. Fires when an `unlock_channel`
  // response confirms the PIN, so the HA text input reflects the
  // appliance-confirmed value.
  void set_pin_input_callback(std::function<void(const std::string &)> cb) {
    pin_input_cb_ = std::move(cb);
  }
  // Subscribe-stage hook — fires once at the top of the subscribe step
  // (after handles are known, before register_for_notify + CCCD writes).
  // Used by the YAML to inject discovered handles into ESPHome's
  // ble_client::BLEClientSensor objects that wrap D5/D6 notifications.
  // Without this, fast-reconnect (stale GATT cache) leaves the ESPHome
  // sensors with handle=0 and their lambdas stop firing — the manual
  // injection is the workaround the prior YAML's subscribe script had.
  void set_subscribe_callback(std::function<void()> cb) {
    subscribe_cb_ = std::move(cb);
  }

  // ---- State accessors ----

  bool pin_confirmed() const { return pin_confirmed_; }
  bool poll_ok() const { return poll_ok_; }
  int poll_miss() const { return poll_miss_; }
  int fast_retries() const { return fast_retries_; }
  std::uint16_t d5_handle() const { return d5_handle_; }
  std::uint16_t d6_handle() const { return d6_handle_; }
  std::uint16_t d7_handle() const { return d7_handle_; }
  // 0 until found in the GATT db.
  std::uint16_t d5_cccd() const { return d5_cccd_; }
  std::uint16_t d6_cccd() const { return d6_cccd_; }
  int phase() const { return phase_; }
  bool debug_mode() const { return debug_mode_; }
  bool post_bond_running() const { return post_bond_running_; }
  bool subscribe_running() const { return subscribe_running_; }
  bool fast_reconnect_running() const { return fast_reconnect_running_; }
  bool pairing_failed() const { return pairing_failed_; }
  bool ltk_only() const { return ltk_only_; }
  const std::string &stored_pin() const { return stored_pin_; }
  esphome::subzero_protocol::PollVerb poll_verb() const { return poll_verb_; }
  void set_poll_verb(esphome::subzero_protocol::PollVerb v) { poll_verb_ = v; }

  // ---- Connection diagnostics (counts are since boot) ----
  int sessions() const { return sessions_; }
  // Push seq numbers skipped, in a session or across a reconnect.
  int missed_pushes() const { return missed_pushes_; }
  // Doors whose first snapshot after a reconnect disagreed with the value
  // held at the drop: an edge lost while the link was down.
  int gap_door_changes() const { return gap_door_changes_; }
  int sessions_without_snapshot() const { return sessions_without_snapshot_; }
  const std::string &last_disconnect_reason() const {
    return last_disconnect_reason_;
  }
  // Seconds since the last full-state snapshot; -1 before the first.
  int snapshot_age_s() const;
  static const char *disconnect_reason_str(int reason);

protected:
  // Subclass hook — called when a complete JSON message has been
  // assembled in json_buf_. Returns true if the parse succeeded
  // (regardless of whether PIN was confirmed); false on parse failure
  // or status!=0 (in which case the hub also publishes a status).
  //
  // The base class hub provides the surrounding logic (chunked debug
  // log, status-302 detection, set poll_ok / fast_retries on success).
  // The subclass just plugs in the type-specific parse+dispatch.
  virtual bool parse_and_dispatch_(const std::string &msg) = 0;

  // ---- Subclass hooks for PIN confirmation ----
  // Called from parse_and_dispatch_() implementation when the parsed
  // CommonFields contains pin_confirmed. The hub updates stored_pin_
  // and pin_confirmed_, then notifies via pin_input_cb_.
  void on_pin_confirmed_(const std::string &pin);
  // Virtual so host tests can spy on the subclass call contract
  virtual void log_data_keys_(const std::vector<std::string> &keys);
  // Subclasses report every door field they parse, so the hub can compare
  // door state across a disconnect.
  void note_door_(const char *key, bool open);

private:
  // ---- post_bond stages (translated from the 5-stage YAML script) ----
  void start_post_bond_();
  void post_bond_initial_();
  void post_bond_post_encryption_();
  void post_bond_trigger_search_();
  void post_bond_poll_attempt_(int attempt);
  void post_bond_no_d5_();
  void post_bond_giveup_();

  // ---- subscribe stages ----
  void start_subscribe_();
  void subscribe_register_and_cccd_();
  void write_cccds_();
  void subscribe_unlock_();
  void subscribe_initial_get_();

  // ---- encryption gate: one appliance at a time per ESP32 ----
  // False while another hub encrypts; the caller tries again later.
  bool request_encryption_();
  void hold_encryption_();
  void release_encryption_();
  bool other_hub_encrypting_() const {
    return encryption_owner_ != nullptr && encryption_owner_ != this;
  }
  void encryption_timeout_();
  // The appliance did not answer; keeps the link closed for the back-off.
  void back_off_pairing_();
  void end_pairing_backoff_();
  void disconnect_after_failed_pairing_();
  bool pairing_backoff_active_() const;
  void note_stalled_poll_();
  // All hubs run on ESPHome's main loop, so this needs no lock.
  static SubzeroHub *encryption_owner_;

  // ---- fast_reconnect stages ----
  void start_fast_reconnect_();
  void fast_reconnect_encrypt_();
  void fast_reconnect_subscribe_();
  void rediscovery_finished_();

  // Scheduled session refresh - fires once per session ~18 min after unlock
  void disconnect_for_session_refresh_();
  // Watchdog: un-mutes progress reporting if a session refresh never
  // completes, so the Status entity can't get stuck on a stale value.
  void session_refresh_quiet_expired_();

  // ---- connection diagnostics ----
  void start_session_();
  void end_session_(int reason);
  void on_full_snapshot_();
  void track_seq_(int seq);
  void snapshot_watch_expired_();
  void notify_metrics_();

  // ---- helpers ----
  // Publishes a real, user-meaningful state. De-duplicated against the
  // last published value, and always ends any session-refresh quiet
  // window (an error or terminal state must never stay hidden).
  void publish_status_(const std::string &text);
  // Publishes intermediate connect/reconnect chatter. Identical to
  // publish_status_ except it is swallowed while a scheduled session
  // refresh is in flight. Every call site still logs at INFO, so the
  // step-by-step detail stays available in the ESPHome log - it just
  // doesn't turn into a Home Assistant logbook entry every 18 minutes.
  void publish_progress_(const std::string &text);
  void clear_handles_();
  void clear_session_state_();
  void process_message_complete_();
  void log_chunked_debug_(const std::string &msg);
  void write_unlock_channel_(std::uint16_t handle);
  void write_poll_command_(std::uint16_t handle);
  // Writes a command in kCommandChunkBytes pieces; returns the first error.
  BleResult write_command_(std::uint16_t handle, const std::string &cmd);
  bool handle_lacking_properties_(const std::string &msg);
  void write_set_property_(const std::string &key,
                           const std::string &json_value);
  void update_handles_from_db_();
  // True when the cached D5/D6 handles are characteristics in the GATT db.
  bool d5_d6_in_db_();

  // ---- collaborators (non-owning pointers, lifetime owned by caller) ----
  BleTransport *transport_ = nullptr;
  Scheduler *scheduler_ = nullptr;
  std::string name_;
  std::function<void(const std::string &)> status_cb_;
  std::function<void(const std::string &)> pin_input_cb_;
  std::function<void()> subscribe_cb_;

  // ---- state (1:1 with the previous YAML globals) ----
  int phase_ = 0;
  std::uint16_t d5_handle_ = 0;
  std::uint16_t d6_handle_ = 0;
  std::uint16_t d7_handle_ = 0;
  // CCCD descriptor handles. The offset from the value handle depends on
  // firmware (+2 on fw 8.5, +1 on fw 2.27), so read them from the db.
  std::uint16_t d5_cccd_ = 0;
  std::uint16_t d6_cccd_ = 0;
  // Characteristic properties from the db; picks notify vs indicate.
  std::uint8_t d5_props_ = 0;
  std::uint8_t d6_props_ = 0;
  std::string stored_pin_;
  bool pin_confirmed_ = true; // matches YAML's restore_value:true initial
  bool poll_ok_ = false;
  int fast_retries_ = 0;
  int poll_miss_ = 0;
  int stalled_polls_ = 0;
  // Encryption failures with the stored key since the last success.
  int key_rejections_ = 0;
  // 0 = no back-off. Kept across disconnects.
  std::uint32_t pairing_backoff_ms_ = 0;
  std::uint32_t pairing_backoff_start_ms_ = 0;
  bool debug_mode_ = false;
  esphome::subzero_protocol::PollVerb poll_verb_ =
      esphome::subzero_protocol::PollVerb::kGetAsync;

  // Pending-flow flags — match the YAML scripts' `is_running()` checks.
  // periodic_poll consults these to avoid clobbering an in-progress
  // connection setup.
  bool post_bond_running_ = false;
  bool subscribe_running_ = false;
  bool fast_reconnect_running_ = false;

  // Set by disconnect_for_session_refresh_() immediately before the
  // disconnect call, consumed and cleared in handle_disconnected().
  // Marks the next disconnect as "by us, on purpose" so it doesn't
  // count toward stale-bond detection (kStaleHandlesThreshold). Without
  // this, two failed reconnects on top of a session refresh would
  // wrongly wipe the bond.
  bool intentional_disconnect_ = false;

  // Set by a failed pairing; cleared on success or disconnect.
  bool pairing_failed_ = false;
  // Set by a successful AUTH_CMPL; cleared on disconnect.
  bool link_encrypted_ = false;
  // CCCD writes went out before the link was encrypted (and were likely
  // refused); handle_auth_complete() sends them again.
  bool cccd_before_encryption_ = false;
  // A discovery after encryption is running; its end subscribes.
  bool rediscovering_ = false;
  // Pair with LTK-only key distribution. Starts false (full keys); set for
  // good by an SMP 0x08 pairing failure (CONAPPWM fw 5.13).
  bool ltk_only_ = false;

  // Last value handed to status_cb_, used to drop duplicate publishes.
  std::string last_status_;

  // True from the moment a scheduled session refresh starts until it
  // finishes (or errors, or the watchdog fires). While set, progress
  // chatter is suppressed: the refresh is an internal implementation
  // detail, and narrating it wrote ~5 Home Assistant logbook rows every
  // 18 minutes. See publish_progress_().
  bool session_refresh_quiet_ = false;

  // D6 message buffer (D5 is heartbeat-only post-PR-#72).
  esphome::subzero_protocol::MessageBuffer json_buf_;

  // ---- connection diagnostics ----
  std::uint32_t session_refresh_interval_ms_ = kSessionRefreshIntervalMs;
  std::function<void()> metrics_cb_;
  // A session runs from the first handle_connected() after a drop to the
  // next handle_disconnected().
  bool session_active_ = false;
  bool session_snapshot_ = false;
  bool session_no_snapshot_counted_ = false;
  bool session_d5_seen_ = false;
  bool session_d6_seen_ = false;
  std::uint32_t session_start_ms_ = 0;
  int session_pushes_ = 0;
  bool have_drop_ = false;
  std::uint32_t last_drop_ms_ = 0;
  bool have_snapshot_ = false;
  std::uint32_t last_snapshot_ms_ = 0;
  // True while the message being dispatched is a full-state dump.
  bool parsing_snapshot_ = false;
  int last_seq_ = -1;
  bool seq_seen_in_session_ = false;
  int sessions_ = 0;
  int missed_pushes_ = 0;
  int gap_door_changes_ = 0;
  int sessions_without_snapshot_ = 0;
  std::string last_disconnect_reason_;
  // Latest value of every door field, and a copy taken at the last drop.
  // Keys whose value a live push updates are dropped from the copy.
  std::map<std::string, bool> doors_;
  std::map<std::string, bool> doors_at_drop_;

  // ---- tunables ----
  // Brace-matched to the YAML's hard-coded values. If any of these
  // change, on-device verification is required — they encode hard-won
  // Bluedroid timing fixes.
  static constexpr std::uint32_t kPostBondInitialDelayMs = 500;
  static constexpr std::uint32_t kPostEncryptionDelayMs = 1000;
  static constexpr std::uint32_t kSearchPollDelayMs = 500;
  static constexpr std::uint32_t kPostBondPollPeriodMs = 5000;
  static constexpr int kPostBondMaxPolls = 3;
  static constexpr std::uint32_t kPostBondGiveupDisconnectMs = 2000;
  static constexpr std::uint32_t kPostBondGiveupReconnectMs = 1000;
  static constexpr std::uint32_t kFastReconnectEncryptDelayMs = 1500;
  static constexpr std::uint32_t kSubscribeUnlockDelayMs = 500;
  static constexpr std::uint32_t kSubscribeInitialGetDelayMs = 1000;
  static constexpr std::uint32_t kSubmitPinPollDelayMs = 3000;
  static constexpr std::uint32_t kResetPairingDisconnectDelayMs = 1000;
  // Drops in a row before the cached handles are discovered again.
  static constexpr int kStaleHandlesThreshold = 3;
  // Rejected keys in a row before the bond is removed.
  static constexpr int kKeyRejectionLimit = 3;
  static constexpr std::uint32_t kVerbFallbackRetryDelayMs = 1000;
  static constexpr std::size_t kCommandChunkBytes = 20;
};

} // namespace subzero_appliance
} // namespace esphome
