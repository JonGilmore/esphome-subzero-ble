#pragma once

// Production BleTransport — wraps the ESPHome BLEClient and forwards
// every operation to the matching `esp_ble_gattc_*` IDF call. Header-
// only because every method is a 1-liner.
//
// On-device only — pulls in ESP-IDF headers that aren't available in
// the host gtest build. Tests inject MockBleTransport instead.

#ifdef USE_ESP32

#include "ble_transport.h"

#include <cstring>
#include <vector>

#include "esp_bt_defs.h"
#include "esp_gap_ble_api.h"
#include "esp_gattc_api.h"

#include "esphome/components/ble_client/ble_client.h"

namespace esphome {
namespace subzero_appliance {

class EspIdfTransport : public BleTransport {
public:
  void set_client(esphome::ble_client::BLEClient *c) { client_ = c; }

  bool connected() const override {
    return client_ != nullptr && client_->connected();
  }

  void connect() override {
    if (client_ != nullptr)
      client_->connect();
  }

  void disconnect() override {
    if (client_ != nullptr)
      client_->disconnect();
  }

  void set_reconnect_enabled(bool enabled) override {
    // Leaves BLEClient::enabled alone: that one belongs to the user's
    // ble_client switch.
    if (client_ == nullptr || enabled != paused_)
      return;
    paused_ = !enabled;
    client_->set_auto_connect(enabled);
    if (!enabled)
      client_->disconnect();
  }

  void request_mtu() override {
    if (client_ == nullptr)
      return;
    esp_ble_gattc_send_mtu_req(client_->get_gattc_if(), client_->get_conn_id());
  }

  void request_encryption(bool ltk_only) override {
    if (client_ == nullptr)
      return;
    std::uint8_t addr[6];
    std::memcpy(addr, client_->get_remote_bda(), 6);
    // CONAPPWM fw 5.13 fails pairing (reason 85) unless only the LTK is
    // distributed (#106); fw 2.27 modules pair LTK-only but then ignore
    // every command. Global to the BLE stack, so set it on every request.
    std::uint8_t keys =
        ltk_only ? ESP_BLE_ENC_KEY_MASK
                 : (ESP_BLE_ENC_KEY_MASK | ESP_BLE_ID_KEY_MASK |
                    ESP_BLE_CSR_KEY_MASK);
    esp_ble_gap_set_security_param(ESP_BLE_SM_SET_INIT_KEY, &keys,
                                   sizeof(keys));
    esp_ble_gap_set_security_param(ESP_BLE_SM_SET_RSP_KEY, &keys,
                                   sizeof(keys));
    // The appliances report no input and no output, so their keys never have
    // MITM protection. Asking for MITM with a stored key makes Bluedroid pair
    // again on every reconnect; the official app encrypts with that key.
    esp_ble_set_encryption(addr, has_stored_ltk_() ? ESP_BLE_SEC_ENCRYPT
                                                   : ESP_BLE_SEC_ENCRYPT_MITM);
  }

  void remove_bond() override {
    if (client_ == nullptr)
      return;
    esp_bd_addr_t addr;
    std::memcpy(addr, client_->get_remote_bda(), 6);
    esp_ble_remove_bond_device(addr);
  }

  void cache_refresh() override {
    if (client_ == nullptr)
      return;
    esp_bd_addr_t addr;
    std::memcpy(addr, client_->get_remote_bda(), 6);
    esp_ble_gattc_cache_refresh(addr);
  }

  void cache_clean() override {
    if (client_ == nullptr)
      return;
    esp_bd_addr_t addr;
    std::memcpy(addr, client_->get_remote_bda(), 6);
    esp_ble_gattc_cache_clean(addr);
  }

  void search_service() override {
    if (client_ == nullptr)
      return;
    esp_ble_gattc_search_service(client_->get_gattc_if(),
                                 client_->get_conn_id(), nullptr);
  }

  std::vector<GattDbEntry> read_gatt_db() override {
    std::vector<GattDbEntry> out;
    if (client_ == nullptr)
      return out;
    esp_gattc_db_elem_t db[64];
    std::uint16_t count = 64;
    esp_ble_gattc_get_db(client_->get_gattc_if(), client_->get_conn_id(),
                         0x0001, 0xFFFF, db, &count);
    out.reserve(count);
    for (std::uint16_t i = 0; i < count; i++) {
      GattDbEntry e;
      switch (db[i].type) {
      case ESP_GATT_DB_PRIMARY_SERVICE:
      case ESP_GATT_DB_SECONDARY_SERVICE:
        e.type = GattDbEntry::kService;
        break;
      case ESP_GATT_DB_CHARACTERISTIC:
        e.type = GattDbEntry::kCharacteristic;
        break;
      case ESP_GATT_DB_DESCRIPTOR:
        e.type = GattDbEntry::kDescriptor;
        break;
      default:
        e.type = GattDbEntry::kOther;
        break;
      }
      e.uuid_is_128bit = (db[i].uuid.len == ESP_UUID_LEN_128);
      e.uuid_first_byte = e.uuid_is_128bit ? db[i].uuid.uuid.uuid128[0] : 0;
      if (db[i].uuid.len == ESP_UUID_LEN_16)
        e.uuid16 = db[i].uuid.uuid.uuid16;
      if (e.type == GattDbEntry::kCharacteristic)
        e.properties = db[i].properties;
      e.handle = db[i].attribute_handle;
      out.push_back(e);
    }
    return out;
  }

  BleResult register_for_notify(std::uint16_t handle) override {
    if (client_ == nullptr)
      return BleResult::kNotConnected;
    esp_err_t err = esp_ble_gattc_register_for_notify(
        client_->get_gattc_if(), client_->get_remote_bda(), handle);
    return err == ESP_OK ? BleResult::kOk : BleResult::kFailed;
  }

  BleResult write(std::uint16_t handle, const std::uint8_t *data,
                  std::size_t len, bool ack_required = true) override {
    if (client_ == nullptr)
      return BleResult::kNotConnected;
    if (handle == 0)
      return BleResult::kInvalidHandle;
    esp_err_t err = esp_ble_gattc_write_char(
        client_->get_gattc_if(), client_->get_conn_id(), handle,
        static_cast<std::uint16_t>(len), const_cast<std::uint8_t *>(data),
        ack_required ? ESP_GATT_WRITE_TYPE_RSP : ESP_GATT_WRITE_TYPE_NO_RSP,
        ESP_GATT_AUTH_REQ_NONE);
    return err == ESP_OK ? BleResult::kOk : BleResult::kFailed;
  }

private:
  bool has_stored_ltk_() const {
    int count = esp_ble_get_bond_device_num();
    if (count <= 0)
      return false;
    std::vector<esp_ble_bond_dev_t> devices(count);
    if (esp_ble_get_bond_device_list(&count, devices.data()) != ESP_OK)
      return false;
    for (int i = 0; i < count; i++) {
      if (std::memcmp(devices[i].bd_addr, client_->get_remote_bda(), 6) == 0)
        return (devices[i].bond_key.key_mask & ESP_BLE_ENC_KEY_MASK) != 0;
    }
    return false;
  }

  esphome::ble_client::BLEClient *client_ = nullptr;
  bool paused_ = false;
};

} // namespace subzero_appliance
} // namespace esphome

#endif // USE_ESP32
