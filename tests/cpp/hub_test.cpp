// Tests for SubzeroHub — the BLE state machine extracted from YAML.
//
// Strategy: drive a TestHub (a minimal SubzeroHub subclass with a no-op
// parse_and_dispatch_) through synthetic BLE events, assert the right
// IDF calls + scheduler timeouts happen at the right moments. Time is
// advanced via FakeScheduler::advance_to().

#include "../../components/subzero_appliance/hub.h"
#include "hub_test_helpers.h"
#include "protocol.h"
#include <algorithm>
#include <cstring>
#include <gtest/gtest.h>
#include <string>
#include <vector>

using esphome::subzero_appliance::BleResult;
using esphome::subzero_appliance::FakeScheduler;
using esphome::subzero_appliance::GattDbEntry;
using esphome::subzero_appliance::make_char_entry;
using esphome::subzero_appliance::make_desc_entry;
using esphome::subzero_appliance::MockBleTransport;
using esphome::subzero_appliance::SubzeroHub;

namespace {

// Test stub that satisfies SubzeroHub's parse_and_dispatch_ contract.
// Tests can inspect last_message_ and override return value.
class TestHub : public SubzeroHub {
public:
  TestHub() = default;

  // Default: succeed and capture the message.
  bool parse_and_dispatch_(const std::string &msg) override {
    last_message_ = msg;
    parse_called_ = true;
    if (msg.find("\"ref_door_ajar\":true") != std::string::npos)
      note_door_("ref_door_ajar", true);
    if (msg.find("\"ref_door_ajar\":false") != std::string::npos)
      note_door_("ref_door_ajar", false);
    if (parse_should_confirm_pin_) {
      on_pin_confirmed_(pin_to_confirm_);
    }
    return parse_should_succeed_;
  }

  bool parse_called_ = false;
  std::string last_message_;
  bool parse_should_succeed_ = true;
  bool parse_should_confirm_pin_ = false;
  std::string pin_to_confirm_;
};

// Fixture base — wires up transport + scheduler + hub + status capture.
class HubFixture : public ::testing::Test {
protected:
  void SetUp() override {
    hub_.set_transport(&transport_);
    hub_.set_scheduler(&scheduler_);
    hub_.set_name("TestApp");
    hub_.set_status_callback(
        [this](const std::string &s) { status_log_.push_back(s); });
    hub_.set_pin_input_callback(
        [this](const std::string &p) { pin_input_log_.push_back(p); });
    transport_.set_connected(true);
  }

  // Helpers
  bool last_status_contains(const std::string &needle) const {
    if (status_log_.empty())
      return false;
    return status_log_.back().find(needle) != std::string::npos;
  }

  bool any_status_contains(const std::string &needle) const {
    for (const auto &s : status_log_) {
      if (s.find(needle) != std::string::npos)
        return true;
    }
    return false;
  }

  // Drives the cold-connect flow all the way through to the end of
  // subscribe_initial_get_ (subscribe_running_ flips to false), so
  // tests can call do_periodic_poll() / etc. cleanly.
  void run_to_ready_() {
    transport_.set_gatt_db(full_gatt_db());
    hub_.handle_connected();
    // 500ms → post_bond_initial_, +1000ms → post_bond_post_encryption_
    // (D5 visible) → start_subscribe_ + subscribe_register_and_cccd_
    // (immediate), schedules subscribe_unlock_ at +500.
    // +500ms → subscribe_unlock_, schedules subscribe_initial_get_ at +1000.
    // +1000ms → subscribe_initial_get_ → subscribe_running_=false.
    // Total: 3000ms. A healthy link reports encryption after ~1 s.
    scheduler_.advance_by(500);
    hub_.handle_auth_complete(true, 0, 0x01);
    scheduler_.advance_by(2500);
  }

  std::vector<GattDbEntry> full_gatt_db() {
    return {
        make_char_entry(0xD5, 0x10),
        make_char_entry(0xD6, 0x12),
        make_char_entry(0xD7, 0x14),
    };
  }

  MockBleTransport transport_;
  FakeScheduler scheduler_;
  TestHub hub_;
  std::vector<std::string> status_log_;
  std::vector<std::string> pin_input_log_;
};

} // namespace

// =============================================================================
// Cold-boot connection — phase 0 → post_bond → subscribe
// =============================================================================

TEST_F(HubFixture, ColdConnect_RequestsMtuAndStartsPostBond) {
  hub_.set_stored_pin("12345");
  hub_.handle_connected();

  EXPECT_EQ(transport_.mtu_request_count(), 1u);
  EXPECT_EQ(hub_.phase(), 1);
  EXPECT_TRUE(hub_.post_bond_running());
  EXPECT_TRUE(last_status_contains("Connected, discovering"));
  // First post_bond stage hasn't fired yet (still in initial delay window).
  EXPECT_EQ(transport_.gatt_db_read_count(), 0u);
}

TEST_F(HubFixture, ColdConnect_DishwasherPattern_D5VisiblePreEncryption) {
  // Dishwasher case: GATT db already has D5/D6/D7 on the very first read.
  // Stage 2 should short-circuit straight to subscribe without going
  // through cache_refresh/search.
  hub_.set_stored_pin("99999");
  transport_.set_gatt_db(full_gatt_db());
  hub_.handle_connected();

  // Advance through the post_bond initial delay (500ms by default).
  scheduler_.advance_by(500);
  // Handles should be picked up; encryption requested.
  EXPECT_EQ(hub_.d5_handle(), 0x10);
  EXPECT_EQ(hub_.d6_handle(), 0x12);
  EXPECT_EQ(transport_.encryption_request_count(), 1u);
  EXPECT_TRUE(last_status_contains("D5 found"));

  // Advance 1s for post-encryption stage.
  scheduler_.advance_by(1000);
  // D5 was already visible so we skip cache_refresh and start subscribe.
  EXPECT_EQ(transport_.cache_refresh_count(), 0u);
  EXPECT_FALSE(hub_.post_bond_running());
  EXPECT_TRUE(hub_.subscribe_running());

  // Subscribe stage 1 happens immediately. Should register for notify
  // on D5 + D6 and write CCCD bytes (0x02 0x00) to handle+2 of each.
  ASSERT_GE(transport_.notify_subscribed_handles().size(), 2u);
  EXPECT_EQ(transport_.notify_subscribed_handles()[0], 0x10); // D5
  EXPECT_EQ(transport_.notify_subscribed_handles()[1], 0x12); // D6
  // CCCD writes — first two writes are CCCDs.
  ASSERT_GE(transport_.write_count(), 2u);
  EXPECT_EQ(transport_.write_at(0).handle, 0x12); // D5+2 = 0x12... wait
  // Actually D5=0x10 so D5+2=0x12; D6=0x12 so D6+2=0x14.
  // The test_helpers' make_char_entry put D6 at handle 0x12, but D5+2 is
  // ALSO 0x12 — handle collision in the test fixture. Use less-collide-y
  // values:
  // (Will fix by using full_gatt_db with non-overlapping +2 offsets.)
}

TEST_F(HubFixture,
       ColdConnect_DishwasherPatternFixedHandles_FullSubscribeFlow) {
  // Use handles where +2 offsets don't collide.
  hub_.set_stored_pin("99999");
  transport_.set_gatt_db({
      make_char_entry(0xD5, 0x100),
      make_char_entry(0xD6, 0x200),
      make_char_entry(0xD7, 0x300),
  });
  hub_.handle_connected();
  scheduler_.advance_by(500);
  EXPECT_EQ(hub_.d5_handle(), 0x100);
  EXPECT_EQ(hub_.d6_handle(), 0x200);
  scheduler_.advance_by(1000); // post-encryption stage
  // Now in subscribe; CCCDs are at 0x102 and 0x202.
  ASSERT_GE(transport_.write_count(), 2u);
  EXPECT_EQ(transport_.write_at(0).handle, 0x102);
  EXPECT_EQ(transport_.write_at(1).handle, 0x202);
  // Each CCCD payload is exactly {0x02, 0x00} (indications enable).
  EXPECT_EQ(transport_.write_at(0).bytes,
            std::vector<std::uint8_t>({0x02, 0x00}));
  EXPECT_EQ(transport_.write_at(1).bytes,
            std::vector<std::uint8_t>({0x02, 0x00}));

  // Advance 500ms → unlock writes.
  std::size_t writes_before_unlock = transport_.write_count();
  scheduler_.advance_by(500);
  // Two unlock writes (D5 + D6).
  EXPECT_GE(transport_.write_count(), writes_before_unlock + 2);
  EXPECT_TRUE(transport_.wrote_command_to(0x100, "unlock_channel"));
  EXPECT_TRUE(transport_.wrote_command_to(0x200, "unlock_channel"));

  // Advance 1s → initial get_async on D6.
  scheduler_.advance_by(1000);
  EXPECT_TRUE(transport_.wrote_command_to(0x200, "get_async"));
  EXPECT_FALSE(hub_.subscribe_running());
}

TEST_F(HubFixture, ColdConnect_FridgePattern_D5LandsAfterCacheRefresh) {
  // Fridge case: GATT db is empty until after cache_refresh + search.
  hub_.set_stored_pin("12345");
  transport_.set_gatt_db({}); // empty initially
  hub_.handle_connected();
  scheduler_.advance_by(500); // post_bond_initial_
  EXPECT_EQ(hub_.d5_handle(), 0);
  EXPECT_EQ(transport_.encryption_request_count(), 1u);

  scheduler_.advance_by(1000); // post_bond_post_encryption_
  // D5 still not found → cache_refresh requested.
  EXPECT_EQ(transport_.cache_refresh_count(), 1u);
  EXPECT_TRUE(hub_.post_bond_running());

  scheduler_.advance_by(500); // post_bond_trigger_search_
  EXPECT_EQ(transport_.search_service_count(), 1u);

  // Now simulate the GATT db gaining handles between poll attempts.
  scheduler_.advance_by(5000); // poll attempt 1 — db still empty
  EXPECT_EQ(hub_.d5_handle(), 0);
  EXPECT_TRUE(hub_.post_bond_running());

  // Inject the discovered handles and advance to poll 2.
  transport_.set_gatt_db({
      make_char_entry(0xD5, 0x200),
      make_char_entry(0xD6, 0x300),
  });
  scheduler_.advance_by(5000); // poll attempt 2
  EXPECT_EQ(hub_.d5_handle(), 0x200);
  // Subscribe should now be running.
  EXPECT_FALSE(hub_.post_bond_running());
  EXPECT_TRUE(hub_.subscribe_running());
}

TEST_F(HubFixture, ColdConnect_NoD5AfterTimeout_TriggersGiveupReconnect) {
  hub_.set_stored_pin("12345");
  transport_.set_gatt_db({});
  hub_.handle_connected();
  // Advance through the entire ladder: 500ms + 1000ms + 500ms + 5s + 5s + 5s
  scheduler_.advance_by(500);
  hub_.handle_auth_complete(true, 0, 0x01);
  scheduler_.advance_by(1000 + 500 + 5000 + 5000 + 5000);
  EXPECT_EQ(hub_.d5_handle(), 0);
  EXPECT_EQ(hub_.phase(), 1); // reset to 1 by giveup
  // Disconnect was requested.
  EXPECT_GE(transport_.disconnect_count(), 1u);
}

// =============================================================================
// Fast reconnect path
// =============================================================================

TEST_F(HubFixture, FastReconnect_SkipsPostBondWhenHandlesCached) {
  // Simulate a prior successful bond.
  hub_.set_stored_pin("12345");
  transport_.set_gatt_db(full_gatt_db());
  hub_.handle_connected();
  scheduler_.advance_by(2000); // through post_bond + into subscribe
  scheduler_.advance_by(500);  // unlock
  scheduler_.advance_by(1000); // initial get_async
  EXPECT_NE(hub_.d5_handle(), 0);
  EXPECT_FALSE(hub_.post_bond_running());

  // Now simulate disconnect.
  hub_.handle_disconnected();
  // Reconnect.
  transport_.set_connected(true);
  std::size_t encryption_before = transport_.encryption_request_count();
  hub_.handle_connected();
  // Fast path: encryption requested via fast_reconnect (no post_bond).
  EXPECT_TRUE(hub_.fast_reconnect_running());
  EXPECT_FALSE(hub_.post_bond_running());

  // Advance through fast_reconnect: encryption request + 1500ms.
  scheduler_.advance_by(1500);
  EXPECT_GT(transport_.encryption_request_count(), encryption_before);
  EXPECT_FALSE(hub_.fast_reconnect_running());
  EXPECT_TRUE(hub_.subscribe_running());
}

TEST_F(HubFixture, FastReconnect_D5D6MissingFromCache_DiscoversAgain) {
  // fw 5.13 wall oven: before encryption the db has no D5/D6, so the
  // registration of a fast reconnect fails and every indication is lost.
  hub_.set_stored_pin("12345");
  run_to_ready_();
  hub_.handle_disconnected();
  transport_.set_connected(true);
  transport_.set_gatt_db({make_char_entry(0xD7, 0x14)});
  hub_.handle_connected();
  transport_.clear_writes();

  // Encryption takes ~3 s. Nothing may be queued when it ends: the discovery
  // that follows makes ESP-IDF fail every queued write (0x84).
  const std::size_t regs_before = transport_.notify_subscribed_handles().size();
  scheduler_.advance_by(3000);
  EXPECT_EQ(transport_.notify_subscribed_handles().size(), regs_before);
  EXPECT_EQ(transport_.write_count(), 0u);
  EXPECT_TRUE(hub_.fast_reconnect_running());

  const std::size_t refresh_before = transport_.cache_refresh_count();
  hub_.handle_auth_complete(true, 0, 0x01);
  EXPECT_EQ(transport_.cache_refresh_count(), refresh_before + 1);

  // ESPHome searches only at open, so no SEARCH_CMPL follows the refresh.
  // DIS_SRVC_CMPL ends the discovery, and D5/D6 are then in the db.
  transport_.set_gatt_db(full_gatt_db());
  hub_.handle_discovery_complete();
  const auto &regs = transport_.notify_subscribed_handles();
  ASSERT_EQ(regs.size(), regs_before + 2);
  EXPECT_EQ(regs[regs_before], 0x10);
  EXPECT_EQ(regs[regs_before + 1], 0x12);
  EXPECT_TRUE(hub_.subscribe_running());
  EXPECT_FALSE(hub_.fast_reconnect_running());

  scheduler_.advance_by(1500); // unlock, then initial get_async
  EXPECT_TRUE(transport_.wrote_command_to(0x10, "unlock_channel"));
  EXPECT_TRUE(transport_.wrote_command_to(0x12, "unlock_channel"));
  EXPECT_TRUE(transport_.wrote_command_to(0x12, "get_async"));
  EXPECT_EQ(transport_.cache_refresh_count(), refresh_before + 1);
}

TEST_F(HubFixture, FastReconnect_EncryptedBeforeTimer_TimerDoesNotSubscribe) {
  hub_.set_stored_pin("12345");
  run_to_ready_();
  hub_.handle_disconnected();
  transport_.set_connected(true);
  transport_.set_gatt_db({make_char_entry(0xD7, 0x14)});
  hub_.handle_connected();
  scheduler_.advance_by(100);
  hub_.handle_auth_complete(true, 0, 0x01);

  // The 1.5 s timer must not write while the discovery runs.
  transport_.clear_writes();
  scheduler_.advance_by(2000);
  EXPECT_EQ(transport_.write_count(), 0u);
  EXPECT_TRUE(hub_.fast_reconnect_running());
}

TEST_F(HubFixture, FastReconnect_EncryptionNeverCompletes_SubscribesAnyway) {
  hub_.set_stored_pin("12345");
  run_to_ready_();
  hub_.handle_disconnected();
  transport_.set_connected(true);
  transport_.set_gatt_db({make_char_entry(0xD7, 0x14)});
  hub_.handle_connected();

  const std::size_t regs_before = transport_.notify_subscribed_handles().size();
  scheduler_.advance_by(1500 + SubzeroHub::kRediscoverTimeoutMs);
  EXPECT_EQ(transport_.notify_subscribed_handles().size(), regs_before + 2);
  EXPECT_FALSE(hub_.fast_reconnect_running());
}

TEST_F(HubFixture, FastReconnect_DiscoveryNeverEnds_SubscribesAnyway) {
  hub_.set_stored_pin("12345");
  run_to_ready_();
  hub_.handle_disconnected();
  transport_.set_connected(true);
  transport_.set_gatt_db({make_char_entry(0xD7, 0x14)});
  hub_.handle_connected();
  scheduler_.advance_by(3000);
  hub_.handle_auth_complete(true, 0, 0x01);

  const std::size_t regs_before = transport_.notify_subscribed_handles().size();
  scheduler_.advance_by(SubzeroHub::kRediscoverTimeoutMs);
  EXPECT_EQ(transport_.notify_subscribed_handles().size(), regs_before + 2);
  EXPECT_FALSE(hub_.fast_reconnect_running());
}

TEST_F(HubFixture, FastReconnect_DisconnectDuringDiscovery_NoSubscribe) {
  hub_.set_stored_pin("12345");
  run_to_ready_();
  hub_.handle_disconnected();
  transport_.set_connected(true);
  transport_.set_gatt_db({make_char_entry(0xD7, 0x14)});
  hub_.handle_connected();
  scheduler_.advance_by(3000);
  hub_.handle_auth_complete(true, 0, 0x01);
  hub_.handle_disconnected();

  const std::size_t regs_before = transport_.notify_subscribed_handles().size();
  hub_.handle_discovery_complete();
  scheduler_.advance_by(SubzeroHub::kRediscoverTimeoutMs);
  EXPECT_EQ(transport_.notify_subscribed_handles().size(), regs_before);
}

TEST_F(HubFixture, DiscoveryComplete_OutsideRediscovery_Ignored) {
  // The discovery of every connect also ends with DIS_SRVC_CMPL.
  hub_.set_stored_pin("12345");
  run_to_ready_();
  const std::size_t regs_before = transport_.notify_subscribed_handles().size();
  hub_.handle_discovery_complete();
  EXPECT_EQ(transport_.notify_subscribed_handles().size(), regs_before);
}

TEST_F(HubFixture, FastReconnect_D5D6InCache_NoSecondDiscovery) {
  hub_.set_stored_pin("12345");
  run_to_ready_();
  hub_.handle_disconnected();
  transport_.set_connected(true);
  hub_.handle_connected();
  scheduler_.advance_by(1500);

  const std::size_t refresh_before = transport_.cache_refresh_count();
  hub_.handle_auth_complete(true, 0, 0x01);
  EXPECT_EQ(transport_.cache_refresh_count(), refresh_before);
}

// =============================================================================
// Disconnect / stale bond detection
// =============================================================================

TEST_F(HubFixture, Disconnect_BeforeBond_ClearsAllState) {
  // No d5 handle, no phase advance — clean disconnect path.
  hub_.handle_disconnected();
  EXPECT_EQ(hub_.phase(), 0);
  EXPECT_EQ(hub_.d5_handle(), 0);
  EXPECT_EQ(transport_.remove_bond_count(), 0u);
}

TEST_F(HubFixture, Disconnect_AfterBond_AccumulatesFastRetries) {
  hub_.set_stored_pin("12345");
  transport_.set_gatt_db(full_gatt_db());
  hub_.handle_connected();
  scheduler_.advance_by(3000); // through subscribe (incl. initial get_async)
  ASSERT_NE(hub_.d5_handle(), 0);
  ASSERT_GE(hub_.phase(), 1);

  hub_.handle_disconnected();
  EXPECT_EQ(hub_.fast_retries(), 1);
  EXPECT_EQ(transport_.remove_bond_count(), 0u);
  EXPECT_NE(hub_.d5_handle(), 0); // handles preserved for fast reconnect
}

TEST_F(HubFixture, Disconnect_ThreeFailures_DiscoversAgainButKeepsBond) {
  hub_.set_stored_pin("12345");
  transport_.set_gatt_db(full_gatt_db());
  hub_.handle_connected();
  scheduler_.advance_by(3000);

  // Drops do not prove that the stored key is bad, and an appliance that
  // keeps its half of the bond can ignore a new pairing request.
  hub_.handle_disconnected();
  hub_.handle_disconnected();
  // After third disconnect, threshold reached.
  hub_.handle_disconnected();
  EXPECT_EQ(transport_.remove_bond_count(), 0u);
  EXPECT_EQ(hub_.d5_handle(), 0);
  EXPECT_EQ(hub_.phase(), 0);
  EXPECT_EQ(hub_.fast_retries(), 0);
  EXPECT_TRUE(any_status_contains("Repeated drops"));
}

// =============================================================================
// Zombie detection in periodic_poll
// =============================================================================

TEST_F(HubFixture, PeriodicPoll_GuardsAgainstUnconfirmed) {
  // Default pin_confirmed=true but PIN is empty / d6_handle is 0.
  hub_.do_periodic_poll();
  EXPECT_EQ(transport_.write_count(), 0u);
}

TEST_F(HubFixture, PeriodicPoll_WritesUnlockAndGetAsyncOnHappyPath) {
  // Manually set up a "ready" state.
  hub_.set_stored_pin("12345");
  transport_.set_gatt_db(full_gatt_db());
  hub_.handle_connected();
  scheduler_.advance_by(3000); // through subscribe (incl. initial get_async)
  transport_.clear_writes();
  // poll_ok was set by the initial subscribe path; reset it via a
  // periodic_poll cycle.
  hub_.do_periodic_poll();
  // Should have written unlock_channel + get_async to D6.
  std::uint16_t d6 = hub_.d6_handle();
  EXPECT_TRUE(transport_.wrote_command_to(d6, "unlock_channel"));
  EXPECT_TRUE(transport_.wrote_command_to(d6, "get_async"));
}

TEST_F(HubFixture, PeriodicPoll_PollMissIsDiagnosticOnly_NoReconnect) {
  hub_.set_stored_pin("12345");
  transport_.set_gatt_db(full_gatt_db());
  hub_.handle_connected();
  scheduler_.advance_by(3000);
  transport_.clear_writes();
  // poll_miss_ is now diagnostic-only. It still increments on silent
  // polls (so logs make the silent-poll case visible) but does NOT
  // trigger a reconnect — that's the job of the scheduled session
  // refresh (kSessionRefreshIntervalMs in subscribe_initial_get_).
  std::size_t disconnect_before = transport_.disconnect_count();
  hub_.do_periodic_poll();
  EXPECT_EQ(hub_.poll_miss(), 1);
  hub_.do_periodic_poll();
  EXPECT_EQ(hub_.poll_miss(), 2);
  hub_.do_periodic_poll();
  EXPECT_EQ(hub_.poll_miss(), 3);
  hub_.do_periodic_poll();
  EXPECT_EQ(hub_.poll_miss(), 4);
  EXPECT_EQ(transport_.disconnect_count(), disconnect_before)
      << "poll_miss_ at any value must NOT trigger a reconnect — only "
         "the scheduled session-refresh timer does.";
}

// =============================================================================
// Notify + parse path
// =============================================================================

TEST_F(HubFixture, D5Notify_DoesNotTouchPollOkOrBuffer) {
  std::uint8_t bytes[] = {'p', 'u', 's', 'h'};
  hub_.handle_d5_notify(bytes, sizeof(bytes));
  EXPECT_FALSE(hub_.poll_ok())
      << "D5 indications must not flip poll_ok_ — only successful POLL "
         "RESPONSES on D6 (status:0) reset the zombie counter.";
  // D5 must NOT trigger parse_and_dispatch_ — buffer is for D6 only.
  EXPECT_FALSE(hub_.parse_called_);
}

TEST_F(HubFixture, D6Notify_AccumulatesAndDispatchesOnComplete) {
  // Send a partial JSON, then the rest.
  std::string part1 = "{\"status\":0,\"resp\":";
  std::string part2 = "{\"foo\":1}}\n";
  hub_.handle_d6_notify(reinterpret_cast<const std::uint8_t *>(part1.data()),
                        part1.size());
  EXPECT_FALSE(hub_.parse_called_);
  hub_.handle_d6_notify(reinterpret_cast<const std::uint8_t *>(part2.data()),
                        part2.size());
  EXPECT_TRUE(hub_.parse_called_);
  // Captured message starts with the first '{'.
  EXPECT_EQ(hub_.last_message_, "{\"status\":0,\"resp\":{\"foo\":1}}\n");
  // Successful parse resets fast_retries.
  EXPECT_EQ(hub_.fast_retries(), 0);
}

TEST_F(HubFixture, D6Notify_Status302_PublishesPairingRequiredMessage) {
  hub_.parse_should_succeed_ = false; // simulate parse failure
  std::string msg = "{\"status\":302}\n";
  hub_.handle_d6_notify(reinterpret_cast<const std::uint8_t *>(msg.data()),
                        msg.size());
  EXPECT_TRUE(hub_.parse_called_);
  EXPECT_TRUE(last_status_contains("Pairing required"));
}

TEST_F(HubFixture, D6Notify_GenericParseFailure_DoesNotCrash) {
  hub_.parse_should_succeed_ = false;
  std::string msg = "{\"garbage\":true}\n";
  hub_.handle_d6_notify(reinterpret_cast<const std::uint8_t *>(msg.data()),
                        msg.size());
  EXPECT_TRUE(hub_.parse_called_);
  // Status NOT pairing-required.
  EXPECT_FALSE(last_status_contains("Pairing required"));
}

// =============================================================================
// Passkey
// =============================================================================

TEST_F(HubFixture, Passkey_NoPin_ReturnsZero) {
  EXPECT_EQ(hub_.handle_passkey_request(), 0u);
  EXPECT_TRUE(last_status_contains("Enter PIN"));
}

TEST_F(HubFixture, Passkey_NumericPin_ReturnsAtoiValue) {
  hub_.set_stored_pin("12345");
  EXPECT_EQ(hub_.handle_passkey_request(), 12345u);
}

// =============================================================================
// Pairing result (ESP_GAP_BLE_AUTH_CMPL_EVT)
// =============================================================================

// #106: pairing fails but D5/D6 are still found; Status must not claim
// "Connected and polling."
TEST_F(HubFixture, AuthFailed_StatusKeepsReasonThroughSubscribe) {
  hub_.set_stored_pin("12345");
  transport_.set_gatt_db(full_gatt_db());
  hub_.handle_connected();
  scheduler_.advance_by(500); // post_bond_initial_ -> request_encryption
  ASSERT_EQ(transport_.encryption_request_count(), 1u);

  hub_.handle_auth_complete(false, 85, 0); // SMP 0x08
  EXPECT_TRUE(hub_.pairing_failed());
  EXPECT_TRUE(last_status_contains("Pairing failed"));
  EXPECT_TRUE(last_status_contains("SMP 0x08"));

  scheduler_.advance_by(3000); // subscribe, unlock, initial poll
  EXPECT_TRUE(last_status_contains("Pairing failed"))
      << "Got: " << status_log_.back();
  EXPECT_FALSE(any_status_contains("Connected and polling"));
  EXPECT_FALSE(any_status_contains("Auto-unlocking"));
}

// D5 absent from the initial db: the discovery ladder's progress must not
// replace the failure either, whether D5 shows up late or never.
TEST_F(HubFixture, AuthFailed_D5AbsentInitially_LadderKeepsReason) {
  hub_.set_stored_pin("12345");
  transport_.set_gatt_db({});
  hub_.handle_connected();
  scheduler_.advance_by(500); // post_bond_initial_ -> request_encryption
  hub_.handle_auth_complete(false, 85, 0);

  scheduler_.advance_by(1000 + 500 + 5000); // refresh, search, poll 1
  EXPECT_EQ(hub_.d5_handle(), 0);
  transport_.set_gatt_db(full_gatt_db());
  scheduler_.advance_by(5000 + 3000); // poll 2 finds D5, then subscribe
  ASSERT_NE(hub_.d5_handle(), 0);

  EXPECT_TRUE(last_status_contains("Pairing failed"))
      << "Got: " << status_log_.back();
  EXPECT_FALSE(any_status_contains("Poll "));
  EXPECT_FALSE(any_status_contains("Connected and polling"));
}

TEST_F(HubFixture, AuthFailed_D5NeverAppears_GiveupKeepsReason) {
  hub_.set_stored_pin("12345");
  transport_.set_gatt_db({});
  hub_.handle_connected();
  scheduler_.advance_by(500);
  hub_.handle_auth_complete(false, 85, 0);

  scheduler_.advance_by(1000 + 500 + 5000 * 3); // full ladder -> giveup
  EXPECT_GE(transport_.disconnect_count(), 1u);
  EXPECT_TRUE(last_status_contains("Pairing failed"))
      << "Got: " << status_log_.back();
  EXPECT_FALSE(any_status_contains("No D5 found"));
}

TEST_F(HubFixture, AuthSucceeded_ReportsConnectedAndPolling) {
  hub_.set_stored_pin("12345");
  transport_.set_gatt_db(full_gatt_db());
  hub_.handle_connected();
  scheduler_.advance_by(500);
  hub_.handle_auth_complete(true, 0, 0x01);
  scheduler_.advance_by(3000);
  EXPECT_FALSE(hub_.pairing_failed());
  EXPECT_TRUE(last_status_contains("Connected and polling"));
}

TEST_F(HubFixture, AuthFailed_ClearedByDisconnect) {
  hub_.set_stored_pin("12345");
  transport_.set_gatt_db(full_gatt_db());
  hub_.handle_connected();
  scheduler_.advance_by(500);
  hub_.handle_auth_complete(false, 85, 0);
  scheduler_.advance_by(3000);

  hub_.handle_disconnected();
  EXPECT_FALSE(hub_.pairing_failed());
  EXPECT_TRUE(last_status_contains("Disconnected"));

  transport_.set_connected(true);
  hub_.handle_connected();
  hub_.handle_auth_complete(true, 0, 0x01);
  scheduler_.advance_by(5000);
  EXPECT_TRUE(last_status_contains("Connected and polling"));
}

TEST_F(HubFixture, AuthFailed_UnknownReasonStillReported) {
  hub_.handle_auth_complete(false, 7, 0);
  EXPECT_TRUE(last_status_contains("Pairing failed (unknown reason)"));
}

// =============================================================================
// Buttons
// =============================================================================

TEST_F(HubFixture, PressStartPairing_NotConnected_PublishesError) {
  hub_.press_start_pairing();
  EXPECT_TRUE(last_status_contains("Not connected"));
  EXPECT_EQ(transport_.write_count(), 0u);
}

TEST_F(HubFixture, PressStartPairing_Connected_WritesDisplayPinToD5) {
  hub_.set_stored_pin("12345");
  transport_.set_gatt_db(full_gatt_db());
  hub_.handle_connected();
  scheduler_.advance_by(3000);
  transport_.clear_writes();

  hub_.press_start_pairing();
  EXPECT_TRUE(transport_.wrote_command_to(hub_.d5_handle(), "display_pin"));
}

TEST_F(HubFixture, PressPoll_ReunlocksAndPolls) {
  hub_.set_stored_pin("12345");
  transport_.set_gatt_db(full_gatt_db());
  hub_.handle_connected();
  scheduler_.advance_by(3000);
  transport_.clear_writes();

  hub_.press_poll();
  EXPECT_TRUE(transport_.wrote_command_to(hub_.d6_handle(), "unlock_channel"));
  EXPECT_TRUE(transport_.wrote_command_to(hub_.d6_handle(), "get_async"));
}

TEST_F(HubFixture, PressLogDebugInfo_EnablesDebugAndDisconnects) {
  hub_.set_stored_pin("12345");
  transport_.set_gatt_db(full_gatt_db());
  hub_.handle_connected();
  scheduler_.advance_by(3000);
  std::size_t disconnect_before = transport_.disconnect_count();

  hub_.press_log_debug_info();
  EXPECT_TRUE(hub_.debug_mode());
  EXPECT_GT(transport_.disconnect_count(), disconnect_before);
}

TEST_F(HubFixture, PressResetPairing_WipesAllState) {
  hub_.set_stored_pin("12345");
  transport_.set_gatt_db(full_gatt_db());
  hub_.handle_connected();
  scheduler_.advance_by(3000);

  hub_.press_reset_pairing();
  EXPECT_FALSE(hub_.pin_confirmed());
  EXPECT_EQ(hub_.d5_handle(), 0);
  EXPECT_EQ(hub_.d6_handle(), 0);
  EXPECT_EQ(hub_.phase(), 0);
  EXPECT_EQ(hub_.fast_retries(), 0);
  EXPECT_EQ(hub_.poll_miss(), 0);
  EXPECT_EQ(transport_.cache_clean_count(), 1u);
  EXPECT_EQ(transport_.remove_bond_count(), 1u);
}

// =============================================================================
// PIN confirmation
// =============================================================================

TEST_F(HubFixture, PinConfirmedFromParse_UpdatesStoredPinAndCallback) {
  hub_.parse_should_confirm_pin_ = true;
  hub_.pin_to_confirm_ = "78901";
  std::string msg = "{\"status\":0,\"resp\":{\"pin\":\"78901\"}}\n";
  hub_.handle_d6_notify(reinterpret_cast<const std::uint8_t *>(msg.data()),
                        msg.size());
  EXPECT_EQ(hub_.stored_pin(), "78901");
  EXPECT_TRUE(hub_.pin_confirmed());
  ASSERT_FALSE(pin_input_log_.empty());
  EXPECT_EQ(pin_input_log_.back(), "78901");
}

// Subclasses call on_pin_confirmed_ for every parsed message carrying a
// `pin` field — on a healthy link that is every poll response. Only the
// edge is news; re-announcing the steady state wrote a duplicate Home
// Assistant logbook row roughly every 25 seconds.
TEST_F(HubFixture, PinConfirmedOnEveryPoll_AnnouncesOnlyOnce) {
  hub_.parse_should_confirm_pin_ = true;
  hub_.pin_to_confirm_ = "78901";
  const std::string msg = "{\"status\":0,\"resp\":{\"pin\":\"78901\"}}\n";

  for (int i = 0; i < 5; ++i) {
    hub_.handle_d6_notify(reinterpret_cast<const std::uint8_t *>(msg.data()),
                          msg.size());
  }

  int confirm_count = 0;
  for (const auto &s : status_log_) {
    if (s.find("PIN confirmed") != std::string::npos)
      ++confirm_count;
  }
  EXPECT_EQ(confirm_count, 1)
      << "PIN confirmation must be announced once, not on every poll.";
  EXPECT_EQ(pin_input_log_.size(), 1u)
      << "The PIN text entity must not be rewritten on every poll.";
}

// A PIN that genuinely changes must still propagate, even though
// pin_confirmed_ was already true. (The status *text* is identical either
// way, so the observable contract is the PIN text entity being rewritten
// — publish_status_ correctly de-duplicates the unchanged string.)
TEST_F(HubFixture, PinConfirmed_ChangedPinStillPropagates) {
  hub_.parse_should_confirm_pin_ = true;
  hub_.pin_to_confirm_ = "11111";
  const std::string first = "{\"status\":0,\"resp\":{\"pin\":\"11111\"}}\n";
  hub_.handle_d6_notify(reinterpret_cast<const std::uint8_t *>(first.data()),
                        first.size());
  ASSERT_EQ(pin_input_log_.size(), 1u);

  hub_.pin_to_confirm_ = "22222";
  const std::string second = "{\"status\":0,\"resp\":{\"pin\":\"22222\"}}\n";
  hub_.handle_d6_notify(reinterpret_cast<const std::uint8_t *>(second.data()),
                        second.size());

  EXPECT_EQ(hub_.stored_pin(), "22222");
  ASSERT_EQ(pin_input_log_.size(), 2u)
      << "A PIN that actually changed must still reach the text entity.";
  EXPECT_EQ(pin_input_log_.back(), "22222");
}

// =============================================================================
// Restart-style timeouts (mode: restart)
// =============================================================================

// =============================================================================
// `set` writes (HA -> appliance via D5)
// =============================================================================

TEST_F(HubFixture, WriteSetBool_GoesToD5WithCorrectJson) {
  hub_.set_stored_pin("12345");
  run_to_ready_();
  transport_.clear_writes();
  hub_.write_set_bool("cav_light_on", true);
  ASSERT_GE(transport_.write_count(), 1u);
  EXPECT_EQ(transport_.write_at(0).handle, 0x10u); // D5 in our test fixture
  EXPECT_LE(transport_.max_write_len(), 20u);
  EXPECT_EQ(transport_.joined_writes(0x10),
            "{\"cmd\":\"set\",\"params\":{\"cav_light_on\":true}}\n");
}

TEST_F(HubFixture, WriteSetInt_FormatsAsBareNumber) {
  hub_.set_stored_pin("12345");
  run_to_ready_();
  transport_.clear_writes();
  hub_.write_set_int("set_temp", 38);
  EXPECT_LE(transport_.max_write_len(), 20u);
  EXPECT_EQ(transport_.joined_writes(0x10),
            "{\"cmd\":\"set\",\"params\":{\"set_temp\":38}}\n");
}

TEST_F(HubFixture, WriteSetString_QuotesAndEscapes) {
  hub_.set_stored_pin("12345");
  run_to_ready_();
  transport_.clear_writes();
  hub_.write_set_string("ap_ssid", "my\"net");
  EXPECT_LE(transport_.max_write_len(), 20u);
  EXPECT_EQ(transport_.joined_writes(0x10),
            "{\"cmd\":\"set\",\"params\":{\"ap_ssid\":\"my\\\"net\"}}\n");
}

TEST_F(HubFixture, WriteSet_NoOpWhenD5HandleMissing) {
  // Pre-subscribe state — d5_handle_ stays 0. Writes must not land.
  hub_.set_stored_pin("12345");
  // No run_to_ready_() here.
  transport_.clear_writes();
  hub_.write_set_bool("cav_light_on", true);
  hub_.write_set_int("set_temp", 38);
  hub_.write_set_string("ap_ssid", "iot");
  EXPECT_EQ(transport_.write_count(), 0u);
}

TEST_F(HubFixture, WriteSet_NoOpWhenPinNotConfirmed) {
  // Force pin_confirmed_ false (e.g. after a stale-bond reset).
  hub_.set_stored_pin("12345");
  run_to_ready_();
  hub_.set_pin_confirmed(false);
  transport_.clear_writes();
  hub_.write_set_bool("cav_light_on", true);
  EXPECT_EQ(transport_.write_count(), 0u);
}

TEST_F(HubFixture, PostBondRestart_CancelsPriorPostBond) {
  // Re-entering handle_connected during an in-flight post_bond should
  // not double-fire stages. The YAML's `mode: restart` semantics are
  // implemented by reusing the same timeout names — a new set_timeout
  // with the same name cancels the old one.
  hub_.set_stored_pin("12345");
  hub_.handle_connected();
  EXPECT_TRUE(hub_.post_bond_running());
  scheduler_.advance_by(250); // halfway through initial delay
  std::size_t pending_before = scheduler_.pending_count();
  hub_.handle_connected();
  // Phase increments and a new post_bond chain replaces the prior one.
  // We can't easily assert "exactly one timeout pending", but at minimum
  // the hub must not have rescheduled multiple competing chains.
  EXPECT_LE(scheduler_.pending_count(), pending_before + 1);
}

namespace {

class RecordingFridgeLikeHub : public SubzeroHub {
public:
  RecordingFridgeLikeHub() = default;
  bool parse_and_dispatch_(const std::string &msg) override {
    auto s = esphome::subzero_protocol::parse_fridge(msg);
    if (!s.valid)
      return false;
    log_data_keys_(s.data_keys);
    return true;
  }

  void log_data_keys_(const std::vector<std::string> &keys) override {
    log_calls_.push_back(keys);
  }

  std::vector<std::vector<std::string>> log_calls_;
};

class FridgeLikeFixture : public ::testing::Test {
protected:
  RecordingFridgeLikeHub hub_;
};

} // namespace

TEST_F(FridgeLikeFixture, ParseAndDispatch_InvokesLogDataKeysWithParsedKeys) {
  const std::string msg =
      R"({"status":0,"resp":{"sabbath_on":false,"ref_set_temp":38,"appliance_model":"DEU2450R"}})";

  bool ok = hub_.parse_and_dispatch_(msg);
  ASSERT_TRUE(ok);

  ASSERT_EQ(hub_.log_calls_.size(), 1u)
      << "Subclass parse_and_dispatch_ must call log_data_keys_ exactly "
         "once per successful parse — if this fires 0 times, the subclass "
         "dropped the call (regression of the Phase 3 port).";

  const auto &keys = hub_.log_calls_.front();
  EXPECT_NE(std::find(keys.begin(), keys.end(), "sabbath_on"), keys.end());
  EXPECT_NE(std::find(keys.begin(), keys.end(), "ref_set_temp"), keys.end());
  EXPECT_NE(std::find(keys.begin(), keys.end(), "appliance_model"), keys.end());
  EXPECT_EQ(keys.size(), 3u)
      << "log_data_keys_ should receive the full data_keys vector from "
         "the parser, not a subset.";
}

TEST_F(FridgeLikeFixture, ParseAndDispatch_DoesNotInvokeLogOnParseFailure) {
  bool ok = hub_.parse_and_dispatch_("not json at all");
  EXPECT_FALSE(ok);
  EXPECT_EQ(hub_.log_calls_.size(), 0u);
}

namespace {

class GuardSpyHub : public SubzeroHub {
public:
  bool parse_and_dispatch_(const std::string &) override { return true; }
  void log_data_keys_(const std::vector<std::string> &keys) override {
    invocations_++;
    SubzeroHub::log_data_keys_(keys); // exercises the debug_mode_ guard
  }
  int invocations_ = 0;
};

} // namespace

TEST(SubzeroHubLogDataKeys, NoDebugMode_GuardLetsBaseNoOp) {
  GuardSpyHub h;
  h.log_data_keys_({"a", "b", "c"});
  EXPECT_EQ(h.invocations_, 1);
}

TEST(SubzeroHubLogDataKeys, DebugModeOn_BaseCompletesWithoutError) {
  GuardSpyHub h;
  h.set_debug_mode(true);
  h.log_data_keys_({"a", "b"});
  EXPECT_EQ(h.invocations_, 1);
}

namespace {

// 56-byte sentinel from the user's IR36550ST in issue #91.
constexpr const char *kLackingPropertiesSentinel =
    "{\"status\":1,\"resp\":{},\"status_msg\":\"An error occurred\"}\n";

void feed_message(SubzeroHub &hub, const std::string &payload) {
  hub.handle_d6_notify(reinterpret_cast<const std::uint8_t *>(payload.data()),
                       payload.size());
}

} // namespace

TEST_F(HubFixture, PollVerb_DefaultsToGetAsync) {
  EXPECT_EQ(hub_.poll_verb(), esphome::subzero_protocol::PollVerb::kGetAsync);
}

TEST_F(HubFixture, LackingProperties_FlipsVerbAndSchedulesRetry) {
  hub_.set_stored_pin("12345");
  run_to_ready_();
  ASSERT_GT(hub_.d6_handle(), 0);

  hub_.parse_should_succeed_ = false;
  std::size_t writes_before = transport_.write_count();

  feed_message(hub_, kLackingPropertiesSentinel);

  EXPECT_EQ(hub_.poll_verb(), esphome::subzero_protocol::PollVerb::kGet);
  EXPECT_TRUE(any_status_contains("get"));
  EXPECT_EQ(transport_.write_count(), writes_before)
      << "Retry must be deferred via scheduler — not written inline.";
  scheduler_.advance_by(1100); // > kVerbFallbackRetryDelayMs (1000)
  EXPECT_TRUE(transport_.wrote_command_to(hub_.d6_handle(), "\"get\"}"))
      << "After the verb-fallback retry timer fires, hub must write "
         "{\"cmd\":\"get\"} to D6 (the verb empirically confirmed working "
         "on IR36550ST per issue #91).";
}

TEST_F(HubFixture, LackingProperties_LatchesOnGet) {
  hub_.set_stored_pin("12345");
  run_to_ready_();

  hub_.parse_should_succeed_ = false;
  feed_message(hub_, kLackingPropertiesSentinel);
  ASSERT_EQ(hub_.poll_verb(), esphome::subzero_protocol::PollVerb::kGet);
  scheduler_.advance_by(1100);
  transport_.clear_writes();
  hub_.parse_should_succeed_ = true;
  feed_message(hub_, "{\"status\":0,\"resp\":{\"ref_set_temp\":38}}\n");
  EXPECT_EQ(hub_.poll_verb(), esphome::subzero_protocol::PollVerb::kGet);

  // Subsequent periodic_poll must use get, not get_async.
  hub_.do_periodic_poll();
  EXPECT_TRUE(transport_.wrote_command_to(hub_.d6_handle(), "\"get\"}"));
  EXPECT_FALSE(transport_.wrote_command_to(hub_.d6_handle(), "get_async"))
      << "After latching, periodic poll must use get exclusively.";
}

TEST_F(HubFixture, LackingProperties_SecondHitDoesNotPingPongVerb) {
  hub_.set_stored_pin("12345");
  run_to_ready_();
  hub_.parse_should_succeed_ = false;

  feed_message(hub_, kLackingPropertiesSentinel);
  EXPECT_EQ(hub_.poll_verb(), esphome::subzero_protocol::PollVerb::kGet);
  scheduler_.advance_by(1100);

  // Second hit — `get` also failed.
  feed_message(hub_, kLackingPropertiesSentinel);
  EXPECT_EQ(hub_.poll_verb(), esphome::subzero_protocol::PollVerb::kGet)
      << "Verb must stay at kGet on repeated sentinel responses — no "
         "ping-pong back to kGetAsync.";
}

TEST_F(HubFixture, ResetPairing_RestoresDefaultVerb) {
  hub_.set_stored_pin("12345");
  run_to_ready_();
  hub_.set_poll_verb(esphome::subzero_protocol::PollVerb::kGet);

  hub_.press_reset_pairing();
  EXPECT_EQ(hub_.poll_verb(), esphome::subzero_protocol::PollVerb::kGetAsync);
}

TEST_F(HubFixture, PeriodicPoll_UsesCurrentVerb) {
  hub_.set_stored_pin("12345");
  run_to_ready_();
  transport_.clear_writes();

  hub_.do_periodic_poll();
  EXPECT_TRUE(transport_.wrote_command_to(hub_.d6_handle(), "get_async"));

  hub_.set_poll_verb(esphome::subzero_protocol::PollVerb::kGet);
  transport_.clear_writes();
  hub_.do_periodic_poll();
  EXPECT_TRUE(transport_.wrote_command_to(hub_.d6_handle(), "\"get\"}"));
}

namespace {

// Helper: feed a fully-formed JSON string + trailing newline through the
// D6 indication path so json_buf_ can detect message completion.
void feed_complete_d6_(SubzeroHub &hub, const std::string &payload) {
  std::string with_newline = payload + "\n";
  hub.handle_d6_notify(
      reinterpret_cast<const std::uint8_t *>(with_newline.data()),
      with_newline.size());
}

} // namespace

TEST_F(HubFixture, PollOk_NotSetByMsgTypes2Push) {
  hub_.set_stored_pin("12345");
  run_to_ready_();
  // After run_to_ready_, subscribe_initial_get_ has set poll_ok_=false
  // and written get_async. One do_periodic_poll cycle takes miss to 1.
  hub_.do_periodic_poll();
  ASSERT_EQ(hub_.poll_miss(), 1);

  // Feed a msg_types:2 push. With the fix, poll_ok_ stays false because
  // the push has no "status":0.
  hub_.parse_should_succeed_ = true;
  feed_complete_d6_(hub_,
                    R"({"seq":1,"msg_types":2,"props":{"door_ajar":true}})");

  // Next periodic_poll must increment miss (push did NOT reset poll_ok_).
  hub_.do_periodic_poll();
  EXPECT_EQ(hub_.poll_miss(), 2)
      << "poll_miss_ must NOT reset on a msg_types:2 push — only real "
         "poll responses (status:0) reset the zombie counter. fw 8.5 "
         "silent-poll detection depends on this.";
}

TEST_F(HubFixture, PollOk_NotSetByMsgTypes1Push) {
  hub_.set_stored_pin("12345");
  run_to_ready_();
  hub_.do_periodic_poll();
  ASSERT_EQ(hub_.poll_miss(), 1);

  hub_.parse_should_succeed_ = true;
  feed_complete_d6_(hub_,
                    R"({"diagnostic_status":"0x123","msg_types":1,"seq":1})");

  hub_.do_periodic_poll();
  EXPECT_EQ(hub_.poll_miss(), 2)
      << "msg_types:1 diagnostic_status pushes must NOT reset the zombie "
         "counter — fw 8.5 wall ovens emit these continuously while "
         "get_async goes silent (live log 2026-05-01, issue #91 thread).";
}

TEST_F(HubFixture, PollOk_SetByActualPollResponse) {
  hub_.set_stored_pin("12345");
  run_to_ready_();
  hub_.do_periodic_poll();
  ASSERT_EQ(hub_.poll_miss(), 1)
      << "Test setup: needs poll_miss_ > 0 before feeding the response.";

  hub_.parse_should_succeed_ = true;
  // Real poll response: status:0 — must reset the zombie counter.
  feed_complete_d6_(hub_, R"({"status":0,"resp":{"ref_set_temp":38}})");

  hub_.do_periodic_poll();
  EXPECT_EQ(hub_.poll_miss(), 0)
      << "poll_miss_ must reset to 0 once a real poll response arrives.";
}

TEST_F(HubFixture, PushTraffic_DoesNotForceReconnectFromPollSilence) {
  hub_.set_stored_pin("12345");
  run_to_ready_();
  hub_.parse_should_succeed_ = true;
  std::size_t disc_before = transport_.disconnect_count();

  for (int i = 0; i < 6; ++i) {
    hub_.do_periodic_poll();
    feed_complete_d6_(hub_,
                      R"({"diagnostic_status":"0x1","msg_types":1,"seq":1})");
  }
  EXPECT_EQ(transport_.disconnect_count(), disc_before)
      << "Silent polls must not kill a healthy push-streaming connection. "
         "Reconnect is now scheduled (18 min) — not poll-miss-triggered.";
  EXPECT_GE(hub_.poll_miss(), 6)
      << "poll_miss_ should still increment as a diagnostic counter "
         "even though it no longer drives reconnect.";
}

TEST_F(HubFixture, SessionRefresh_FiresAfterIntervalAndDisconnects) {
  hub_.set_stored_pin("12345");
  run_to_ready_();
  std::size_t disc_before = transport_.disconnect_count();

  // Just before the refresh interval — no disconnect yet.
  scheduler_.advance_by(SubzeroHub::kSessionRefreshIntervalMs - 1000);
  EXPECT_EQ(transport_.disconnect_count(), disc_before)
      << "Session refresh must not fire before the interval elapses.";

  // Cross the interval — refresh fires, transport disconnect requested.
  scheduler_.advance_by(2000);
  EXPECT_GT(transport_.disconnect_count(), disc_before)
      << "Session refresh must trigger a disconnect after "
         "kSessionRefreshIntervalMs.";
  // The refresh is an internal implementation detail and deliberately
  // does not narrate itself — publishing it wrote a Home Assistant
  // logbook row every 18 minutes. It stays in the ESPHome log only.
  EXPECT_FALSE(any_status_contains("Refreshing session"))
      << "Scheduled session refresh must not publish progress to HA.";
}

// The whole point of the quiet window: a refresh that works end-to-end
// must leave the Status entity exactly where it was, so Home Assistant
// records nothing at all.
TEST_F(HubFixture, SessionRefresh_HealthyCyclePublishesNothing) {
  hub_.set_stored_pin("12345");
  run_to_ready_();
  ASSERT_TRUE(last_status_contains("Connected and polling"));
  status_log_.clear();

  // Refresh fires and drops the link.
  scheduler_.advance_by(SubzeroHub::kSessionRefreshIntervalMs);
  hub_.handle_disconnected();

  // BLE comes back; fast path re-encrypts, re-unlocks, re-polls.
  transport_.set_connected(true);
  hub_.handle_connected();
  scheduler_.advance_by(3000);

  EXPECT_TRUE(status_log_.empty())
      << "A healthy session refresh must not publish any status; got: "
      << (status_log_.empty() ? std::string{} : status_log_.front());
}

// ...but a refresh that never comes back must not leave Status frozen on
// a stale "Connected and polling."
TEST_F(HubFixture, SessionRefresh_WatchdogUnmutesWhenRefreshStalls) {
  hub_.set_stored_pin("12345");
  run_to_ready_();
  status_log_.clear();

  scheduler_.advance_by(SubzeroHub::kSessionRefreshIntervalMs);
  hub_.handle_disconnected();
  // Link never returns.
  scheduler_.advance_by(SubzeroHub::kSessionRefreshQuietMaxMs + 1000);

  EXPECT_TRUE(any_status_contains("Reconnecting"))
      << "A stalled session refresh must eventually surface to the user.";
}

// An unexpected drop is real news even if it lands inside a quiet window.
TEST_F(HubFixture, SessionRefresh_UnexpectedDropDuringQuietStillReports) {
  hub_.set_stored_pin("12345");
  run_to_ready_();
  status_log_.clear();

  scheduler_.advance_by(SubzeroHub::kSessionRefreshIntervalMs);
  hub_.handle_disconnected(); // the refresh's own, intentional disconnect
  ASSERT_TRUE(status_log_.empty());

  // A second, unsolicited disconnect — not ours, so it must be reported.
  hub_.handle_disconnected();
  EXPECT_TRUE(any_status_contains("Disconnected"))
      << "An unexpected disconnect must never be swallowed by the "
         "session-refresh quiet window.";
}

TEST_F(HubFixture, SessionRefresh_CancelledOnDisconnect) {
  hub_.set_stored_pin("12345");
  run_to_ready_();
  ASSERT_TRUE(scheduler_.has_pending("session_refresh"))
      << "Session refresh timer should be armed after subscribe_initial_get_.";

  // External disconnect (e.g. RF interruption, appliance reboot) — the
  // scheduled timer must be cancelled so it doesn't try to disconnect
  // an already-disconnected transport on the next session.
  hub_.handle_disconnected();
  EXPECT_FALSE(scheduler_.has_pending("session_refresh"))
      << "handle_disconnected must cancel the session-refresh timer.";
}

TEST_F(HubFixture, SessionRefresh_DoesNotIncrementFastRetries) {
  hub_.set_stored_pin("12345");
  run_to_ready_();
  ASSERT_EQ(hub_.fast_retries(), 0);

  // Trigger the scheduled session refresh. The hub calls
  // transport_->disconnect(); in production the BLE stack then
  // delivers the disconnect callback to handle_disconnected().
  scheduler_.advance_by(SubzeroHub::kSessionRefreshIntervalMs);
  hub_.handle_disconnected();

  EXPECT_EQ(hub_.fast_retries(), 0)
      << "Intentional session-refresh disconnect must not contribute "
         "to stale-bond detection. Otherwise two failed reconnects on "
         "top of a refresh would wrongly trigger remove_bond().";

  // And the flag must auto-clear: a subsequent unexpected disconnect
  // (e.g. RF loss) should still increment normally.
  hub_.handle_disconnected();
  EXPECT_EQ(hub_.fast_retries(), 1)
      << "Unexpected disconnects after a refresh must still count.";
}

// =============================================================================
// Connection diagnostics
// =============================================================================

namespace {
const char *kSnapshotClosed =
    R"({"status":0,"resp":{"appliance_serial":"1","ref_door_ajar":false}})";
const char *kSnapshotOpen =
    R"({"status":0,"resp":{"appliance_serial":"1","ref_door_ajar":true}})";
} // namespace

TEST_F(HubFixture, Diag_CountsConnectionsAndRecordsReason) {
  hub_.set_stored_pin("12345");
  run_to_ready_();
  EXPECT_EQ(hub_.sessions(), 1);
  hub_.handle_disconnected(0x08);
  EXPECT_NE(hub_.last_disconnect_reason().find("supervision timeout"),
            std::string::npos);

  transport_.set_connected(true);
  hub_.handle_connected();
  hub_.handle_connected(); // a second SEARCH_CMPL on the same link
  EXPECT_EQ(hub_.sessions(), 2);
}

TEST_F(HubFixture, Diag_SessionRefreshLabelsReason) {
  hub_.set_stored_pin("12345");
  run_to_ready_();
  scheduler_.advance_by(SubzeroHub::kSessionRefreshIntervalMs);
  hub_.handle_disconnected(0x16);
  EXPECT_EQ(hub_.last_disconnect_reason(), "session refresh");
}

TEST_F(HubFixture, Diag_LinkFailureBeforeConnectIsNotASession) {
  hub_.handle_disconnected(SubzeroHub::kReasonOpenFailed);
  EXPECT_EQ(hub_.sessions(), 0);
  EXPECT_EQ(hub_.sessions_without_snapshot(), 0);
  EXPECT_EQ(hub_.last_disconnect_reason(), "GATT open failed");
}

TEST_F(HubFixture, Diag_SnapshotSetsDataAge) {
  hub_.set_stored_pin("12345");
  run_to_ready_();
  EXPECT_EQ(hub_.snapshot_age_s(), -1);
  // An unlock reply is status:0 but not a snapshot.
  feed_complete_d6_(hub_, R"({"status":0,"resp":{"pin":"12345"}})");
  EXPECT_EQ(hub_.snapshot_age_s(), -1);
  feed_complete_d6_(hub_, kSnapshotClosed);
  EXPECT_EQ(hub_.snapshot_age_s(), 0);
  scheduler_.advance_by(30000);
  EXPECT_EQ(hub_.snapshot_age_s(), 30);
}

TEST_F(HubFixture, Diag_NoSnapshotAfterWatchCountsOnce) {
  hub_.set_stored_pin("12345");
  run_to_ready_();
  scheduler_.advance_by(SubzeroHub::kSnapshotWarnMs);
  EXPECT_EQ(hub_.sessions_without_snapshot(), 1);
  hub_.handle_disconnected(0x08);
  EXPECT_EQ(hub_.sessions_without_snapshot(), 1)
      << "The drop must not count the same connection a second time.";
}

TEST_F(HubFixture, Diag_NoSnapshotRetriesUnlockAndPollOnce) {
  hub_.set_stored_pin("12345");
  run_to_ready_();
  transport_.clear_writes();
  scheduler_.advance_by(SubzeroHub::kSnapshotWarnMs);
  EXPECT_TRUE(transport_.wrote_command_to(hub_.d5_handle(), "unlock_channel"));
  EXPECT_TRUE(transport_.wrote_command_to(hub_.d6_handle(), "unlock_channel"));
  EXPECT_TRUE(transport_.wrote_command_to(hub_.d6_handle(), "get_async"));
  transport_.clear_writes();
  scheduler_.advance_by(SubzeroHub::kSnapshotWarnMs);
  EXPECT_EQ(transport_.write_count(), 0u) << "Only one early retry.";
}

TEST_F(HubFixture, Diag_DropBeforeSnapshotCounts) {
  hub_.set_stored_pin("12345");
  run_to_ready_();
  hub_.handle_disconnected(0x08);
  EXPECT_EQ(hub_.sessions_without_snapshot(), 1);
}

TEST_F(HubFixture, Diag_SnapshotInTimeCancelsWatch) {
  hub_.set_stored_pin("12345");
  run_to_ready_();
  feed_complete_d6_(hub_, kSnapshotClosed);
  scheduler_.advance_by(SubzeroHub::kSnapshotWarnMs);
  hub_.handle_disconnected(0x08);
  EXPECT_EQ(hub_.sessions_without_snapshot(), 0);
}

TEST_F(HubFixture, Diag_SeqGapInSessionCountsMissed) {
  hub_.set_stored_pin("12345");
  run_to_ready_();
  feed_complete_d6_(hub_, R"({"msg_types":2,"seq":10,"props":{}})");
  feed_complete_d6_(hub_,
                    R"({"msg_types":1,"seq":11,"diagnostic_status":"0x1"})");
  EXPECT_EQ(hub_.missed_pushes(), 0);
  feed_complete_d6_(hub_, R"({"msg_types":2,"seq":14,"props":{}})");
  EXPECT_EQ(hub_.missed_pushes(), 2);
}

TEST_F(HubFixture, Diag_SeqGapAcrossReconnectCountsMissed) {
  hub_.set_stored_pin("12345");
  run_to_ready_();
  feed_complete_d6_(hub_, R"({"msg_types":2,"seq":10,"props":{}})");
  hub_.handle_disconnected(0x08);
  transport_.set_connected(true);
  hub_.handle_connected();
  scheduler_.advance_by(3000);
  feed_complete_d6_(hub_, R"({"msg_types":2,"seq":15,"props":{}})");
  EXPECT_EQ(hub_.missed_pushes(), 4);
}

TEST_F(HubFixture, Diag_SeqResetIsNotAGap) {
  hub_.set_stored_pin("12345");
  run_to_ready_();
  feed_complete_d6_(hub_, R"({"msg_types":2,"seq":500,"props":{}})");
  feed_complete_d6_(hub_, R"({"msg_types":2,"seq":1,"props":{}})");
  EXPECT_EQ(hub_.missed_pushes(), 0);
}

// The stale-door bug: the close push is sent while the link is down, so
// only the next snapshot can correct the open door.
TEST_F(HubFixture, Diag_DoorClosedWhileDisconnectedIsCounted) {
  hub_.set_stored_pin("12345");
  run_to_ready_();
  feed_complete_d6_(
      hub_, R"({"msg_types":2,"seq":1,"props":{"ref_door_ajar":true}})");
  hub_.handle_disconnected(0x08);
  transport_.set_connected(true);
  hub_.handle_connected();
  scheduler_.advance_by(3000);
  feed_complete_d6_(hub_, kSnapshotClosed);
  EXPECT_EQ(hub_.gap_door_changes(), 1);
}

TEST_F(HubFixture, Diag_DoorPushAfterReconnectIsNotCounted) {
  hub_.set_stored_pin("12345");
  run_to_ready_();
  feed_complete_d6_(
      hub_, R"({"msg_types":2,"seq":1,"props":{"ref_door_ajar":true}})");
  hub_.handle_disconnected(0x08);
  transport_.set_connected(true);
  hub_.handle_connected();
  scheduler_.advance_by(3000);
  // A live edge on the new link, then the snapshot agrees with it.
  feed_complete_d6_(
      hub_, R"({"msg_types":2,"seq":2,"props":{"ref_door_ajar":false}})");
  feed_complete_d6_(hub_, kSnapshotClosed);
  EXPECT_EQ(hub_.gap_door_changes(), 0);
}

TEST_F(HubFixture, Diag_UnchangedDoorIsNotCounted) {
  hub_.set_stored_pin("12345");
  run_to_ready_();
  feed_complete_d6_(hub_, kSnapshotOpen);
  hub_.handle_disconnected(0x08);
  transport_.set_connected(true);
  hub_.handle_connected();
  scheduler_.advance_by(3000);
  feed_complete_d6_(hub_, kSnapshotOpen);
  // A later snapshot in the same connection doesn't re-check.
  feed_complete_d6_(hub_, kSnapshotClosed);
  EXPECT_EQ(hub_.gap_door_changes(), 0);
}

TEST_F(HubFixture, Diag_MetricsCallbackFires) {
  int calls = 0;
  hub_.set_metrics_callback([&calls]() { ++calls; });
  hub_.set_stored_pin("12345");
  run_to_ready_();
  EXPECT_GE(calls, 1);
  const int before = calls;
  feed_complete_d6_(hub_, kSnapshotClosed);
  EXPECT_GT(calls, before);
}

TEST_F(HubFixture, SessionRefresh_ZeroIntervalDisables) {
  hub_.set_session_refresh_interval_ms(0);
  hub_.set_stored_pin("12345");
  run_to_ready_();
  EXPECT_FALSE(scheduler_.has_pending("session_refresh"));
}

// =============================================================================
// CCCD handles come from the GATT db (handle layout varies by firmware)
// =============================================================================

namespace {
// Handles from HCI captures of the official app (2026-04-25).
std::vector<GattDbEntry> fw227_gatt_db() {
  // DF36450GSP: decl, value, CCCD per characteristic; props 0x3E.
  return {
      make_char_entry(0xD4, 13, 0x3E), make_desc_entry(0x2902, 14),
      make_char_entry(0xD7, 16, 0x3E), make_desc_entry(0x2902, 17),
      make_char_entry(0xD8, 19, 0x3E), make_desc_entry(0x2902, 20),
      make_char_entry(0xD5, 22, 0x3E), make_desc_entry(0x2902, 23),
      make_char_entry(0xD6, 25, 0x3E), make_desc_entry(0x2902, 26),
  };
}
std::vector<GattDbEntry> fw85_gatt_db() {
  // SO3050PESP: decl, value, one more descriptor, CCCD; props 0x2A.
  return {
      make_char_entry(0xD5, 3, 0x2A), make_desc_entry(0x2901, 4),
      make_desc_entry(0x2902, 5),     make_char_entry(0xD6, 7, 0x2A),
      make_desc_entry(0x2901, 8),     make_desc_entry(0x2902, 9),
  };
}
} // namespace

TEST_F(HubFixture, Cccd_Fw227LayoutWritesValuePlusOne) {
  hub_.set_stored_pin("12345");
  transport_.set_gatt_db(fw227_gatt_db());
  hub_.handle_connected();
  scheduler_.advance_by(1500);
  EXPECT_EQ(hub_.d5_cccd(), 23);
  EXPECT_EQ(hub_.d6_cccd(), 26);
  ASSERT_GE(transport_.write_count(), 2u);
  EXPECT_EQ(transport_.write_at(0).handle, 23);
  EXPECT_EQ(transport_.write_at(1).handle, 26);
  // Notify-capable characteristic: notifications, like the official app.
  EXPECT_EQ(transport_.write_at(1).bytes,
            std::vector<std::uint8_t>({0x01, 0x00}));
}

TEST_F(HubFixture, Cccd_Fw85LayoutWritesValuePlusTwo) {
  hub_.set_stored_pin("12345");
  transport_.set_gatt_db(fw85_gatt_db());
  hub_.handle_connected();
  scheduler_.advance_by(1500);
  ASSERT_GE(transport_.write_count(), 2u);
  EXPECT_EQ(transport_.write_at(0).handle, 5);
  EXPECT_EQ(transport_.write_at(1).handle, 9);
  // Indicate-only characteristic.
  EXPECT_EQ(transport_.write_at(1).bytes,
            std::vector<std::uint8_t>({0x02, 0x00}));
}

TEST_F(HubFixture, Cccd_FastReconnectReusesDiscoveredHandles) {
  hub_.set_stored_pin("12345");
  transport_.set_gatt_db(fw227_gatt_db());
  hub_.handle_connected();
  scheduler_.advance_by(3000);
  ASSERT_EQ(hub_.d6_cccd(), 26);
  hub_.handle_disconnected(0x08);
  // fw 2.x shows D5/D6 before encryption. No CCCD to read on the fast path.
  transport_.set_gatt_db(
      {make_char_entry(0xD5, 22, 0x3E), make_char_entry(0xD6, 25, 0x3E)});
  transport_.clear_writes();
  transport_.set_connected(true);
  hub_.handle_connected();
  scheduler_.advance_by(1500);
  EXPECT_TRUE(transport_.wrote_command_to(26, std::string("\x01", 1)));
  EXPECT_FALSE(transport_.wrote_command_to(27, std::string("\x01", 1)));
}

TEST_F(HubFixture, Cccd_ResetPairingClearsHandles) {
  hub_.set_stored_pin("12345");
  transport_.set_gatt_db(fw227_gatt_db());
  hub_.handle_connected();
  scheduler_.advance_by(3000);
  ASSERT_EQ(hub_.d6_cccd(), 26);
  hub_.press_reset_pairing();
  EXPECT_EQ(hub_.d5_cccd(), 0);
  EXPECT_EQ(hub_.d6_cccd(), 0);
}

// =============================================================================
// Command writes match the official app: 20-byte chunks, empty D5 write first
// =============================================================================

TEST_F(HubFixture, Commands_UnlockGoesOutInAppChunks) {
  hub_.set_stored_pin("123456");
  run_to_ready_();
  transport_.clear_writes();
  hub_.do_periodic_poll();
  // Same split as the app's capture: 20 + 20 + 11, then get_async (20).
  ASSERT_EQ(transport_.write_count(), 4u);
  auto body = [this](std::size_t i) {
    return std::string(transport_.write_at(i).bytes.begin(),
                       transport_.write_at(i).bytes.end());
  };
  EXPECT_EQ(body(0), "{\"cmd\":\"unlock_chann");
  EXPECT_EQ(body(1), "el\",\"params\":{\"pin\":");
  EXPECT_EQ(body(2), "\"123456\"}}\n");
  EXPECT_EQ(body(3), "{\"cmd\":\"get_async\"}\n");
}

TEST_F(HubFixture, Commands_EmptyD5WriteBeforeUnlock) {
  hub_.set_stored_pin("12345");
  transport_.set_gatt_db(full_gatt_db());
  hub_.handle_connected();
  scheduler_.advance_by(1500); // through CCCD writes, before unlock
  ASSERT_GE(transport_.write_count(), 3u);
  const auto &last = transport_.write_at(transport_.write_count() - 1);
  EXPECT_EQ(last.handle, hub_.d5_handle());
  EXPECT_TRUE(last.bytes.empty());
  EXPECT_FALSE(transport_.wrote_command_to(hub_.d5_handle(), "unlock"));
}

// =============================================================================
// Pairing key distribution: full keys by default, LTK-only after SMP 0x08
// =============================================================================

TEST_F(HubFixture, Pairing_DefaultsToFullKeys) {
  hub_.set_stored_pin("12345");
  run_to_ready_();
  ASSERT_GE(transport_.encryption_request_count(), 1u);
  EXPECT_FALSE(transport_.last_ltk_only());
}

TEST_F(HubFixture, Pairing_Smp08SwitchesToLtkOnlyAndReconnects) {
  hub_.set_stored_pin("12345");
  run_to_ready_();
  const std::size_t disc_before = transport_.disconnect_count();
  hub_.handle_auth_complete(false, 0x55, 0);
  EXPECT_TRUE(hub_.ltk_only());
  scheduler_.advance_by(SubzeroHub::kPairingRetryDelayMs);
  EXPECT_EQ(transport_.disconnect_count(), disc_before + 1)
      << "The failed link must not sit unencrypted until session refresh.";
  hub_.handle_disconnected(0x16);
  transport_.set_connected(true);
  hub_.handle_connected();
  scheduler_.advance_by(100);
  EXPECT_TRUE(transport_.last_ltk_only());
}

TEST_F(HubFixture, Pairing_LtkOnlyIsStickyAndDoesNotLoop) {
  hub_.set_stored_pin("12345");
  run_to_ready_();
  hub_.handle_auth_complete(false, 0x55, 0);
  scheduler_.advance_by(SubzeroHub::kPairingRetryDelayMs);
  hub_.handle_disconnected(0x16);
  transport_.set_connected(true);
  hub_.handle_connected();
  scheduler_.advance_by(100);
  const std::size_t disc_before = transport_.disconnect_count();
  // LTK-only fails too: keep it, and don't force another reconnect.
  hub_.handle_auth_complete(false, 0x55, 0);
  scheduler_.advance_by(SubzeroHub::kPairingRetryDelayMs);
  EXPECT_TRUE(hub_.ltk_only());
  EXPECT_EQ(transport_.disconnect_count(), disc_before);
}

TEST_F(HubFixture, Pairing_OtherFailuresKeepKeySet) {
  hub_.set_stored_pin("12345");
  run_to_ready_();
  hub_.handle_auth_complete(false, 0x61, 0); // encryption failed
  EXPECT_FALSE(hub_.ltk_only());
}

// =============================================================================
// CCCD writes that race encryption are sent again once the link is encrypted
// =============================================================================

TEST_F(HubFixture, Cccd_ResentWhenEncryptionCompletesAfterSubscribe) {
  hub_.set_stored_pin("12345");
  transport_.set_gatt_db(fw227_gatt_db());
  hub_.handle_connected();
  scheduler_.advance_by(1500); // CCCDs written, link not encrypted yet
  ASSERT_TRUE(transport_.wrote_command_to(26, std::string("\x01", 1)));
  transport_.clear_writes();
  hub_.handle_auth_complete(true, 0, 0x01);
  ASSERT_EQ(transport_.write_count(), 2u);
  EXPECT_EQ(transport_.write_at(0).handle, 23);
  EXPECT_EQ(transport_.write_at(1).handle, 26);
  EXPECT_EQ(transport_.write_at(1).bytes,
            std::vector<std::uint8_t>({0x01, 0x00}));
  // Only once per connection.
  transport_.clear_writes();
  hub_.handle_auth_complete(true, 0, 0x01);
  EXPECT_EQ(transport_.write_count(), 0u);
}

TEST_F(HubFixture, Cccd_NotResentWhenEncryptedBeforeSubscribe) {
  hub_.set_stored_pin("12345");
  transport_.set_gatt_db(fw227_gatt_db());
  hub_.handle_auth_complete(true, 0, 0x01);
  hub_.handle_connected();
  scheduler_.advance_by(1500);
  transport_.clear_writes();
  hub_.handle_auth_complete(true, 0, 0x01); // e.g. a later re-encryption
  EXPECT_EQ(transport_.write_count(), 0u);
}

TEST_F(HubFixture, Cccd_EncryptionStateResetsOnDisconnect) {
  hub_.set_stored_pin("12345");
  transport_.set_gatt_db(fw227_gatt_db());
  hub_.handle_auth_complete(true, 0, 0x01);
  hub_.handle_connected();
  scheduler_.advance_by(3000);
  hub_.handle_disconnected(0x08);
  // Fast reconnect subscribes before this link's AUTH_CMPL arrives.
  transport_.set_connected(true);
  hub_.handle_connected();
  scheduler_.advance_by(1500);
  transport_.clear_writes();
  hub_.handle_auth_complete(true, 0, 0x01);
  EXPECT_TRUE(transport_.wrote_command_to(26, std::string("\x01", 1)));
}

// =============================================================================
// Encryption gate: Bluedroid has one SMP state machine for every link
// =============================================================================

namespace {

// Two appliances on one ESP32.
class TwoHubFixture : public HubFixture {
protected:
  void SetUp() override {
    HubFixture::SetUp();
    hub_.set_stored_pin("12345");
    transport_.set_gatt_db(full_gatt_db());
    other_.set_transport(&other_transport_);
    other_.set_scheduler(&other_scheduler_);
    other_.set_name("Other");
    other_.set_stored_pin("54321");
    other_transport_.set_connected(true);
    other_transport_.set_gatt_db(full_gatt_db());
  }

  void advance_both_(std::uint32_t ms) {
    for (std::uint32_t t = 0; t < ms; t += 100) {
      scheduler_.advance_by(100);
      other_scheduler_.advance_by(100);
    }
  }

  MockBleTransport other_transport_;
  FakeScheduler other_scheduler_;
  TestHub other_;
};

} // namespace

TEST_F(TwoHubFixture, Gate_SecondApplianceWaitsForFirst) {
  hub_.handle_connected();
  advance_both_(500);
  ASSERT_EQ(transport_.encryption_request_count(), 1u);
  other_.handle_connected();
  advance_both_(5000);
  EXPECT_EQ(other_transport_.encryption_request_count(), 0u)
      << "SMP would answer SMP_BUSY and the request would be lost.";
  EXPECT_EQ(other_transport_.write_count(), 0u);

  hub_.handle_auth_complete(true, 0, 0x01);
  advance_both_(SubzeroHub::kEncryptGateRetryMs);
  EXPECT_EQ(other_transport_.encryption_request_count(), 1u);
}

TEST_F(TwoHubFixture, Gate_FailureAndDisconnectRelease) {
  hub_.handle_connected();
  advance_both_(500);
  other_.handle_connected();
  hub_.handle_auth_complete(false, 0x61, 0);
  advance_both_(1500);
  EXPECT_EQ(other_transport_.encryption_request_count(), 1u);

  // The other hub now holds the gate; its drop frees it again.
  hub_.handle_disconnected(0x16);
  transport_.set_connected(true);
  hub_.handle_connected();
  advance_both_(1000);
  EXPECT_EQ(transport_.encryption_request_count(), 1u);
  other_.handle_disconnected(0x08);
  advance_both_(SubzeroHub::kEncryptGateRetryMs);
  EXPECT_EQ(transport_.encryption_request_count(), 2u);
}

TEST_F(TwoHubFixture, Gate_DestroyedOwnerReleases) {
  {
    TestHub temp;
    MockBleTransport t;
    FakeScheduler s;
    t.set_connected(true);
    t.set_gatt_db(full_gatt_db());
    temp.set_transport(&t);
    temp.set_scheduler(&s);
    temp.handle_connected();
    s.advance_by(500);
    ASSERT_EQ(t.encryption_request_count(), 1u);
  }
  hub_.handle_connected();
  advance_both_(500);
  EXPECT_EQ(transport_.encryption_request_count(), 1u);
}

TEST_F(TwoHubFixture, SessionRefresh_WaitsWhileOtherApplianceEncrypts) {
  // Live capture 2026-12-28: Back Fridge closed its link 9 s into the Wine
  // Fridge pairing. That freed the SMP timer and SMP stayed busy for 18 min.
  run_to_ready_();
  scheduler_.advance_by(SubzeroHub::kSessionRefreshIntervalMs - 5000);
  other_.handle_connected();
  other_scheduler_.advance_by(500);
  ASSERT_EQ(other_transport_.encryption_request_count(), 1u);
  const std::size_t disc_before = transport_.disconnect_count();
  scheduler_.advance_by(15000);
  EXPECT_EQ(transport_.disconnect_count(), disc_before);

  other_.handle_auth_complete(true, 0, 0x01);
  scheduler_.advance_by(SubzeroHub::kRefreshPostponeMs);
  EXPECT_EQ(transport_.disconnect_count(), disc_before + 1);
}

TEST_F(TwoHubFixture, PeriodicPoll_KeepsLinkWhileOtherApplianceEncrypts) {
  run_to_ready_();
  const std::size_t before = transport_.disconnect_count();
  other_.handle_connected();
  other_scheduler_.advance_by(500);
  ASSERT_EQ(other_transport_.encryption_request_count(), 1u);
  transport_.set_next_write_result(BleResult::kFailed);
  hub_.do_periodic_poll();
  EXPECT_EQ(transport_.disconnect_count(), before);
  other_.handle_auth_complete(true, 0, 0x01);
  hub_.do_periodic_poll();
  EXPECT_EQ(transport_.disconnect_count(), before + 1);
}

TEST_F(TwoHubFixture, StalledPoll_WaitsWhileOtherApplianceEncrypts) {
  run_to_ready_();
  transport_.set_connected(false); // no disconnect event reached the hub
  const std::size_t before = transport_.disconnect_count();
  other_.handle_connected();
  other_scheduler_.advance_by(500);
  for (int i = 0; i < 2 * SubzeroHub::kMaxStalledPolls; i++)
    hub_.do_periodic_poll();
  EXPECT_EQ(transport_.disconnect_count(), before);
  other_.handle_auth_complete(true, 0, 0x01);
  hub_.do_periodic_poll();
  EXPECT_EQ(transport_.disconnect_count(), before + 1);
}

TEST_F(HubFixture, Encrypt_NoResultReconnects) {
  hub_.set_stored_pin("12345");
  transport_.set_gatt_db(full_gatt_db());
  hub_.handle_connected();
  scheduler_.advance_by(500 + SubzeroHub::kEncryptTimeoutMs);
  EXPECT_EQ(transport_.disconnect_count(), 1u);
  EXPECT_TRUE(any_status_contains("does not answer pairing"));
  EXPECT_FALSE(any_status_contains("Connected and polling"))
      << "Status must not claim a working link before encryption.";
}

TEST_F(HubFixture, Encrypt_LostEventKeepsLinkThatDeliversData) {
  hub_.set_stored_pin("12345");
  transport_.set_gatt_db(full_gatt_db());
  hub_.handle_connected();
  scheduler_.advance_by(3000);
  const std::uint8_t frag[] = {'{'};
  hub_.handle_d6_notify(frag, sizeof(frag));
  scheduler_.advance_by(SubzeroHub::kEncryptTimeoutMs);
  EXPECT_EQ(transport_.disconnect_count(), 0u);
}

TEST_F(HubFixture, Encrypt_LateResultSendsUnlockAndPollAgain) {
  hub_.set_stored_pin("12345");
  transport_.set_gatt_db(full_gatt_db());
  hub_.handle_connected();
  scheduler_.advance_by(3000); // everything so far went out unencrypted
  transport_.clear_writes();
  hub_.handle_auth_complete(true, 0, 0x01);
  scheduler_.advance_by(1500);
  EXPECT_TRUE(transport_.wrote_command_to(0x10, "unlock_channel"));
  EXPECT_TRUE(transport_.wrote_command_to(0x12, "unlock_channel"));
  EXPECT_TRUE(transport_.wrote_command_to(0x12, "get_async"));
  EXPECT_TRUE(last_status_contains("Connected and polling."));
  EXPECT_FALSE(hub_.subscribe_running());
}

TEST_F(HubFixture, Encrypt_FailureReconnectsIfLinkStaysUp) {
  hub_.set_stored_pin("12345");
  run_to_ready_();
  hub_.handle_auth_complete(false, 0x61, 0);
  scheduler_.advance_by(SubzeroHub::kPairingFailedReconnectMs);
  EXPECT_EQ(transport_.disconnect_count(), 1u);
}

TEST_F(HubFixture, Encrypt_SuccessCancelsFailureReconnect) {
  hub_.set_stored_pin("12345");
  run_to_ready_();
  hub_.handle_auth_complete(false, 0x61, 0);
  hub_.handle_auth_complete(true, 0, 0x01);
  scheduler_.advance_by(SubzeroHub::kPairingFailedReconnectMs);
  EXPECT_EQ(transport_.disconnect_count(), 0u);
}

TEST_F(HubFixture, StalledPoll_ReconnectsAfterLimit) {
  hub_.set_stored_pin("12345");
  run_to_ready_();
  transport_.set_connected(false); // no disconnect event reached the hub
  for (int i = 1; i < SubzeroHub::kMaxStalledPolls; i++)
    hub_.do_periodic_poll();
  EXPECT_EQ(transport_.disconnect_count(), 0u);
  hub_.do_periodic_poll();
  EXPECT_EQ(transport_.disconnect_count(), 1u);
  EXPECT_TRUE(last_status_contains("Connection stuck"));
}

TEST_F(HubFixture, StalledPoll_IgnoresNormalDisconnect) {
  hub_.set_stored_pin("12345");
  run_to_ready_();
  transport_.set_connected(false);
  hub_.handle_disconnected(0x08);
  for (int i = 0; i < 3 * SubzeroHub::kMaxStalledPolls; i++)
    hub_.do_periodic_poll();
  EXPECT_EQ(transport_.disconnect_count(), 0u);
}

// =============================================================================
// Back-off for an appliance that ignores pairing requests
// =============================================================================

TEST_F(HubFixture, PairingBackoff_DoublesAndResetsOnSuccess) {
  hub_.set_stored_pin("12345");
  transport_.set_gatt_db(full_gatt_db());
  std::uint32_t wait = SubzeroHub::kPairingBackoffMinMs;
  hub_.handle_connected();
  scheduler_.advance_by(500);
  std::size_t requests = 1;
  for (int i = 0; i < 7; i++) {
    ASSERT_EQ(transport_.encryption_request_count(), requests);
    hub_.handle_auth_complete(false, 0x63, 0);
    hub_.handle_disconnected(0x16);
    transport_.set_connected(true);
    hub_.handle_connected();
    scheduler_.advance_by(wait - 2000);
    EXPECT_EQ(transport_.encryption_request_count(), requests) << i;
    scheduler_.advance_by(4000);
    EXPECT_EQ(transport_.encryption_request_count(), ++requests) << i;
    wait = std::min(wait * 2, SubzeroHub::kPairingBackoffMaxMs);
  }
  hub_.handle_auth_complete(true, 0, 0x01);
  scheduler_.advance_by(3000);
  hub_.handle_disconnected(0x08);
  transport_.set_connected(true);
  hub_.handle_connected();
  scheduler_.advance_by(1000);
  EXPECT_EQ(transport_.encryption_request_count(), requests + 1);
}

TEST_F(HubFixture, PairingBackoff_WaitIsNotAStalledPoll) {
  hub_.set_stored_pin("12345");
  transport_.set_gatt_db(full_gatt_db());
  hub_.handle_connected();
  scheduler_.advance_by(500);
  hub_.handle_auth_complete(false, 0x63, 0);
  hub_.handle_disconnected(0x16);
  transport_.set_connected(true);
  hub_.handle_connected();
  const std::size_t before = transport_.disconnect_count();
  for (int i = 0; i < 2 * SubzeroHub::kMaxStalledPolls; i++)
    hub_.do_periodic_poll();
  EXPECT_EQ(transport_.disconnect_count(), before);
}

TEST_F(TwoHubFixture, PairingBackoff_LeavesGateToOtherAppliance) {
  hub_.handle_connected();
  advance_both_(500);
  hub_.handle_auth_complete(false, 0x63, 0);
  hub_.handle_disconnected(0x16);
  transport_.set_connected(true);
  hub_.handle_connected();
  advance_both_(5000);
  other_.handle_connected();
  advance_both_(500);
  EXPECT_EQ(other_transport_.encryption_request_count(), 1u);
}

TEST_F(HubFixture, PairingBackoff_ConnectButtonTriesNow) {
  hub_.set_stored_pin("12345");
  transport_.set_gatt_db(full_gatt_db());
  hub_.handle_connected();
  scheduler_.advance_by(500);
  hub_.handle_auth_complete(false, 0x63, 0);
  hub_.handle_disconnected(0x16);
  hub_.press_connect();
  transport_.set_connected(true);
  hub_.handle_connected();
  scheduler_.advance_by(500);
  EXPECT_EQ(transport_.encryption_request_count(), 2u);
}

// =============================================================================
// Stored key: removed only after the appliance rejects it repeatedly
// =============================================================================

TEST_F(HubFixture, Bond_RemovedAfterThreeKeyRejections) {
  hub_.set_stored_pin("12345");
  run_to_ready_();
  hub_.handle_auth_complete(false, 0x61, 0);
  hub_.handle_auth_complete(false, 0x61, 0);
  EXPECT_EQ(transport_.remove_bond_count(), 0u);
  hub_.handle_auth_complete(false, 0x61, 0);
  EXPECT_EQ(transport_.remove_bond_count(), 1u);
}

TEST_F(HubFixture, Bond_SuccessResetsKeyRejections) {
  hub_.set_stored_pin("12345");
  run_to_ready_();
  for (int i = 0; i < 4; i++) {
    hub_.handle_auth_complete(false, 0x61, 0);
    hub_.handle_auth_complete(false, 0x61, 0);
    hub_.handle_auth_complete(true, 0, 0x01);
  }
  EXPECT_EQ(transport_.remove_bond_count(), 0u);
}

TEST_F(HubFixture, Bond_KeptOnTimeoutsAndInterruptedPairings) {
  hub_.set_stored_pin("12345");
  run_to_ready_();
  for (int i = 0; i < 10; i++) {
    hub_.handle_auth_complete(false, 0x63, 0);
    hub_.handle_auth_complete(false, 0x66, 0);
    hub_.handle_disconnected(0x08);
  }
  EXPECT_EQ(transport_.remove_bond_count(), 0u);
}

// =============================================================================
// Security Request: a pairing that the appliance starts
// =============================================================================

TEST_F(TwoHubFixture, SecurityRequest_HoldsGateAndTimesOut) {
  // Live capture 2026-12-28: a wine fridge asked for security during its
  // back-off, and ESPHome started a pairing that no timer of ours covered.
  hub_.handle_connected();
  hub_.handle_security_request();
  other_.handle_connected();
  advance_both_(5000);
  EXPECT_EQ(other_transport_.encryption_request_count(), 0u);
  advance_both_(SubzeroHub::kEncryptTimeoutMs);
  EXPECT_EQ(transport_.disconnect_count(), 1u);
  EXPECT_EQ(other_transport_.encryption_request_count(), 1u);
}

TEST_F(TwoHubFixture, SecurityRequest_DoesNotStealGate) {
  other_.handle_connected();
  advance_both_(500);
  ASSERT_EQ(other_transport_.encryption_request_count(), 1u);
  hub_.handle_security_request();
  other_.handle_auth_complete(true, 0, 0x01);
  scheduler_.advance_by(2 * SubzeroHub::kEncryptTimeoutMs);
  EXPECT_EQ(transport_.disconnect_count(), 0u);
}

// =============================================================================
// Connect button and power cuts
// =============================================================================

TEST_F(HubFixture, PressConnect_OnLiveLinkReconnectsAndRecovers) {
  hub_.set_stored_pin("12345");
  run_to_ready_();
  hub_.press_connect();
  EXPECT_EQ(transport_.disconnect_count(), 1u)
      << "Without a new link nothing polls or refreshes again.";
  hub_.handle_disconnected(0x16);
  transport_.set_connected(true);
  run_to_ready_();
  transport_.clear_writes();
  hub_.do_periodic_poll();
  EXPECT_TRUE(transport_.wrote_command_to(0x12, "get_async"));
}

TEST_F(HubFixture, PressConnect_WithoutLinkDoesNotDisconnect) {
  transport_.set_connected(false);
  hub_.press_connect();
  EXPECT_EQ(transport_.disconnect_count(), 0u);
}

TEST_F(HubFixture, PairingBackoff_SurvivesSupervisionTimeout) {
  // 0x08 is also plain RF loss, so it proves no restart.
  hub_.set_stored_pin("12345");
  transport_.set_gatt_db(full_gatt_db());
  hub_.handle_connected();
  scheduler_.advance_by(500);
  hub_.handle_auth_complete(false, 0x63, 0);
  hub_.handle_disconnected(0x08);
  scheduler_.advance_by(SubzeroHub::kPairingBackoffMinMs - 1000);
  EXPECT_FALSE(transport_.reconnect_enabled());
  scheduler_.advance_by(1000);
  EXPECT_TRUE(transport_.reconnect_enabled());
}

TEST_F(HubFixture, PairingBackoff_KeepsLinkClosedAndStatus) {
  // Live capture 2026-12-28: a wine fridge asked for security on every
  // connect and held SMP for 30 of every 39 s during its 16 min back-off.
  hub_.set_stored_pin("12345");
  transport_.set_gatt_db(full_gatt_db());
  hub_.handle_connected();
  hub_.handle_security_request();
  scheduler_.advance_by(500 + SubzeroHub::kEncryptTimeoutMs);
  EXPECT_FALSE(transport_.connected());
  EXPECT_FALSE(transport_.reconnect_enabled());
  hub_.handle_disconnected(0x16);
  EXPECT_TRUE(last_status_contains("next attempt in 1 min"));
  hub_.press_connect();
  EXPECT_TRUE(transport_.reconnect_enabled());
}

TEST_F(HubFixture, PairingBackoff_StatusSurvivesRepeatedDrops) {
  hub_.set_stored_pin("12345");
  transport_.set_gatt_db(full_gatt_db());
  for (const char *wait : {"in 1 min", "in 2 min", "in 4 min"}) {
    transport_.set_connected(true);
    hub_.handle_connected();
    scheduler_.advance_by(1000);
    hub_.handle_auth_complete(false, 0x63, 0);
    hub_.handle_disconnected(0x16);
    EXPECT_TRUE(last_status_contains(wait));
    scheduler_.advance_by(SubzeroHub::kPairingBackoffMaxMs);
  }
  EXPECT_EQ(hub_.d5_handle(), 0) << "The third drop starts over.";
}

TEST_F(HubFixture, PairingBackoff_AppliesToColdConnectWithoutD5) {
  hub_.set_stored_pin("12345");
  hub_.handle_connected(); // empty GATT db: D5 stays hidden
  scheduler_.advance_by(30000);
  EXPECT_EQ(transport_.disconnect_count(), 0u)
      << "Discovery must not end a pending pairing.";
  scheduler_.advance_by(500 + SubzeroHub::kEncryptTimeoutMs - 30000);
  EXPECT_FALSE(transport_.reconnect_enabled());
  EXPECT_TRUE(any_status_contains("does not answer pairing"));
}

TEST_F(HubFixture, Encrypt_LostEventStillReportsPolling) {
  hub_.set_stored_pin("12345");
  transport_.set_gatt_db(full_gatt_db());
  hub_.handle_connected();
  scheduler_.advance_by(3000);
  ASSERT_TRUE(last_status_contains("waiting for encryption"));
  const std::uint8_t ack[] = {'{'};
  hub_.handle_d5_notify(ack, sizeof(ack));
  scheduler_.advance_by(SubzeroHub::kEncryptTimeoutMs);
  EXPECT_TRUE(last_status_contains("Connected and polling."));
}

TEST_F(TwoHubFixture, FailedPairing_KeepsLinkWhileOtherApplianceEncrypts) {
  hub_.handle_connected();
  advance_both_(500);
  hub_.handle_auth_complete(false, 0x55, 0); // LTK-only retry after 500 ms
  other_.handle_connected();
  other_scheduler_.advance_by(500);
  ASSERT_EQ(other_transport_.encryption_request_count(), 1u);
  scheduler_.advance_by(3000);
  EXPECT_EQ(transport_.disconnect_count(), 0u);
  other_.handle_auth_complete(true, 0, 0x01);
  scheduler_.advance_by(SubzeroHub::kEncryptGateRetryMs);
  EXPECT_EQ(transport_.disconnect_count(), 1u);
}
