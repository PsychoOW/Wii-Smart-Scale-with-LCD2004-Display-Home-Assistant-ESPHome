#include "bluetooth.h"
#include "esphome/core/log.h"

#include <esp_bt.h>
#include <esp_bt_main.h>

#include <unordered_map>
#include <unordered_set>

#include "log.h"
#include "lowlevel_bt.h"
#include "ring_buffer.h"
#include <esp_mac.h>

#define CHECK_RESULT(x) \
  if (!x) { \
    ESP_LOGE(TAG, #x " failed!"); \
  }

static const char *TAG = "bluetooth";

static_assert(CONFIG_BT_ENABLED && CONFIG_BLUEDROID_ENABLED,
              "Bluetooth is not enabled! Please run `make menuconfig` to and enable it");
static_assert(CONFIG_CLASSIC_BT_ENABLED, "Board does not support Bluetooth BR/EDR");

namespace esphome::wii_balance_board::detail {

static uint8_t g_identifier = 1;

struct L2CapConnection {
  uint16_t handle;
  uint16_t localCid;
  uint16_t psm;
  uint16_t remoteCid;
  uint16_t mtu;

  bool localConfigured;
  bool remoteConfigured;
};

class ConnectionStore {
  std::vector<L2CapConnection> l2CapConnections;

 public:
  ConnectionStore() {}
  ConnectionStore(const ConnectionStore &) = delete;
  ConnectionStore &operator=(const ConnectionStore &) = delete;

  L2CapConnection *findLocal(uint16_t handle, uint16_t localCid) {
    auto itr = std::find_if(l2CapConnections.begin(), l2CapConnections.end(),
                            [handle, localCid](const L2CapConnection &connection) {
                              return connection.handle == handle && connection.localCid == localCid;
                            });
    if (itr == l2CapConnections.end()) return nullptr;
    return &*itr;
  }

  L2CapConnection *findPsm(uint16_t handle, uint16_t psm) {
    auto itr = std::find_if(l2CapConnections.begin(), l2CapConnections.end(),
                            [handle, psm](const L2CapConnection &connection) {
                              return connection.handle == handle && connection.psm == psm;
                            });
    if (itr == l2CapConnections.end()) return nullptr;
    return &*itr;
  }

  uint16_t nextCid(uint16_t handle) {
    uint16_t nextCid = 0x0040;
    for (const auto &connection : l2CapConnections) {
      if (handle == connection.handle) {
        nextCid = std::max(nextCid, static_cast<uint16_t>(connection.localCid + 1));
      }
    }
    return nextCid;
  }

  bool remove(L2CapConnection &connection) {
    auto itr = std::remove_if(l2CapConnections.begin(), l2CapConnections.end(),
                              [&connection](const L2CapConnection &e) { return &e == &connection; });
    if (itr == l2CapConnections.end()) {
      return false;
    }
    l2CapConnections.erase(itr, l2CapConnections.end());
    return true;
  }

  bool remove(uint16_t handle) {
    auto cnt = std::erase_if(l2CapConnections, [handle](const L2CapConnection &e) { return e.handle == handle; });
    return cnt > 0;
  }

  void emplace(L2CapConnection connection) { l2CapConnections.emplace_back(std::move(connection)); }
};

// Reads a 6 byte Bluetooth address without an unaligned 8 byte access (HCI payloads are not aligned).
static uint64_t readBdaddr(const uint8_t *p) {
  uint64_t addr = 0;
  memcpy(&addr, p, 6);
  return addr;
}

struct Bluetooth::Impl {
  Bluetooth *bluetooth;
  std::array<uint8_t, 6> macAddress;
  std::function<void(Bluetooth *)> readyListener;
  std::function<void(Bluetooth *, const HCIEvent &)> hciListener;
  std::function<bool(Bluetooth *, const HCIConnectionRequest &)> connectionRequestListener = [](auto...) {
    return false;
  };

  std::function<bool(Bluetooth *, const ACLConnectionRequest &)> aclConnectionRequestListener = [](auto...) {
    return false;
  };

  std::function<void(Bluetooth *, const ACLEvent &)> aclListener;

  RingBuffer rxBuffer;
  RingBuffer txBuffer;
  ConnectionStore connections;
  bool initialized{false};
  std::unordered_set<uint64_t> discovered;
  std::unordered_set<uint64_t> connectRequests;
  std::unordered_map<uint64_t, HCIInquiryResult> nameRequests;

  Impl(Bluetooth *bluetooth) : bluetooth(bluetooth), rxBuffer(1024), txBuffer(1024) {
    esp_read_mac(macAddress.data(), ESP_MAC_BT);
  }

  void step() {
    while (esp_vhci_host_check_send_available()) {
      if (auto txData = txBuffer.read(0)) {
        esp_vhci_host_send_packet(txData.data(), txData.size());
      } else {
        break;
      }
    }

    // The board sends reports far faster than one packet per loop() could keep up with, so work off a batch.
    // Otherwise old packets pile up in the buffer and arrive after the board was already closed.
    for (int i = 0; i < 16; ++i) {
      auto rxData = rxBuffer.read(0);
      if (!rxData) {
        break;
      }
      handlePacket(rxData.data(), rxData.size());
    }
  }

  void handlePacket(uint8_t *packet, size_t size) {
    if (size < 1) {
      return;
    }
    switch (packet[0]) {
      case 0x04:
        if (size < 3 || size < static_cast<size_t>(3 + packet[2])) {
          ESP_LOGW(TAG, "Dropping truncated HCI event");
          break;
        }
        handleHCIEvent(packet[1], packet + 3, packet[2]);
        break;
      case 0x02: {
        if (size < 9) {
          ESP_LOGW(TAG, "Dropping truncated ACL packet");
          break;
        }
        uint16_t handle = ((packet[2] & 0x0F) << 8) | packet[1];
        uint8_t packetBoundaryFlag = (packet[2] & 0x30) >> 4;
        uint8_t broadcastFlag = (packet[2] & 0xC0) >> 6;

        if (packetBoundaryFlag != 0b10) {
          ESP_LOGE(TAG, "unsupported packet_boundary_flag = 0b%02X", packetBoundaryFlag);
          break;
        }

        if (broadcastFlag != 0b00) {
          ESP_LOGE(TAG, "unsupported broadcast_flag 0b%02X", broadcastFlag);
          break;
        }

        uint16_t len = (packet[6] << 8) | packet[5];
        uint16_t channelId = (packet[8] << 8) | packet[7];
        if (len < 1 || size < static_cast<size_t>(9) + len) {
          ESP_LOGW(TAG, "Dropping ACL packet with inconsistent length");
          break;
        }
        handleACLEvent(packet[9], handle, channelId, packet + 9, len);
      } break;
      default:
        break;
    }
  }

  // HCI
  void handleHCICommandComplete(uint8_t *data, size_t len) {
    if (data[1] == 0x03 && data[2] == 0x0C) {
      if (data[3] == 0x00) {
        CHECK_RESULT(enqueue_cmd_read_bd_addr(txBuffer));
      } else {
        ESP_LOGE(TAG, "Reset failed");
      }
    } else if (data[1] == 0x09 && data[2] == 0x10) {
      if (data[3] == 0x00) {
        char name[] = "ESP32-BT-WIIP";
        CHECK_RESULT(enqueue_cmd_write_local_name(txBuffer, (uint8_t *) name, sizeof(name)));
      } else {
        ESP_LOGE(TAG, "read_bd_addr failed.");
      }
    } else if (data[1] == 0x13 && data[2] == 0x0C) {
      if (data[3] == 0x00) {
        uint8_t cod[3] = {0x04, 0x05, 0x00};
        CHECK_RESULT(enqueue_cmd_write_class_of_device(txBuffer, cod));
      } else {
        ESP_LOGE(TAG, "write_local_name failed.");
      }
    } else if (data[1] == 0x24 && data[2] == 0x0C) {
      if (data[3] == 0x00) {
        CHECK_RESULT(enqueue_cmd_write_scan_enable(txBuffer, 3));
      } else {
        ESP_LOGE(TAG, "write_class_of_device failed.");
      }
    } else if (data[1] == 0x1A && data[2] == 0x0C) {
      if (data[3] == 0x00) {
        initialized = true;
        readyListener(bluetooth);
      } else {
        ESP_LOGE(TAG, "write_scan_enable failed.");
      }
    }
  }

  void handleHCICommandStatusEvent(uint8_t *data, size_t len) {
    if (data[2] == 0x01 && data[3] == 0x04) {
      if (data[0] == 0x00) {
        hciListener(bluetooth, HCIInquiryStarted{});
      } else {
        ESP_LOGE(TAG, "Failed to start inquiry, error=%02X", data[0]);
      }
    }
  }

  void handleHCIInqueryResult(uint8_t *data, size_t len) {
    uint8_t num = data[0];
    if (len < 1 + static_cast<size_t>(14) * num) {
      return;
    }
    for (uint8_t i = 0; i < num; ++i) {
      int pos = 1 + (6 + 1 + 2 + 3 + 2) * i;
      uint64_t bdaddr = readBdaddr(data + pos);
      uint32_t cod = (data[pos + 9] << 16) | (data[pos + 10] << 8) | data[pos + 11];
      if (discovered.emplace(bdaddr).second) {
        HCIInquiryResult res{
            .bdaddr = bdaddr,
            .psrm = data[pos + 6],
            .classOfDevice = cod,
            .clkOffset = static_cast<uint16_t>(((0x80 | data[pos + 12]) << 8) | (data[pos + 13])),
        };
        hciListener(bluetooth, res);
      }
    }
  }

  void handleHCIInqueryComplete(uint8_t *data, size_t len) {
    hciListener(bluetooth, HCIInquiryComplete{});
    discovered.clear();
  }

  void handleHCIDisconnect(uint8_t *data, size_t len) {
    uint8_t status = data[0];
    uint16_t handle = data[2] << 8 | data[1];
    if (status == 0x00) {
      hciListener(bluetooth, HCIDisconnected{.handle = handle, .reason = data[3]});
      connections.remove(handle);
    }
  }

  void handleHCIRemoteNameRequestComplete(uint8_t *data, size_t len) {
    data[len - 1] = 0;  // make sure the name is terminated
    char *name = (char *) (data + 7);
    uint64_t bdaddr = readBdaddr(data + 1);
    auto it = nameRequests.find(bdaddr);
    if (it == nameRequests.end()) {
      return;  // not requested by us
    }
    const HCIInquiryResult inquiry = it->second;
    hciListener(bluetooth, HCIRemoteName{.inquiry =
                                             HCIInquiryResult{
                                                 .bdaddr = inquiry.bdaddr,
                                                 .psrm = inquiry.psrm,
                                                 .classOfDevice = inquiry.classOfDevice,
                                                 .clkOffset = inquiry.clkOffset,
                                             },
                                         .remoteName = {name}});
    nameRequests.erase(bdaddr);
  }

  void handleHCIConnectionComplete(uint8_t *data, size_t len) {
    uint8_t status = data[0];
    uint16_t handle = data[2] << 8 | data[1];
    uint64_t bdaddr = readBdaddr(data + 3);
    if (status == 0x00) {
      hciListener(bluetooth, HCIConnectionEstablished{
                                 .bdaddr = bdaddr, .handle = handle, .accepted = !connectRequests.contains(bdaddr)});
    } else {
      hciListener(
          bluetooth,
          HCIConnectionFailed{
              .bdaddr = bdaddr, .handle = handle, .reason = status, .accepted = !connectRequests.contains(bdaddr)});
    }
    connectRequests.erase(bdaddr);
  }

  void handleHCIConnectionRequest(uint8_t *data, size_t len) {
    uint64_t bdaddr = readBdaddr(data);
    uint32_t cod = (data[6] << 16) | (data[7] << 8) | data[8];

    if (connectionRequestListener(bluetooth, HCIConnectionRequest{.bdaddr = bdaddr, .classOfDevice = cod})) {
      CHECK_RESULT(enqueue_cmd_accept_connection(txBuffer, bdaddr));
    } else {
      CHECK_RESULT(enqueue_cmd_reject_connection(txBuffer, bdaddr, 0x0F));
    }
  }

  void handleHCIPINRequest(uint8_t *data, size_t len) {
    uint64_t bdaddr = readBdaddr(data);
    hciListener(bluetooth, HCIPINRequest{.bdaddr = bdaddr});
  }

  void handleHCILinkKeyRequest(uint8_t *data, size_t len) {
    uint64_t bdaddr = readBdaddr(data);
    // The link key request event only carries the address; key data is not present, so none is passed on.
    hciListener(bluetooth, HCILinkKeyRequest{
                               .bdaddr = bdaddr,
                               .keyType = 0,
                               .linkKeyData = nullptr,
                               .size = 0,
                           });
  }

  static size_t hciEventMinLength(uint8_t eventCode) {
    switch (eventCode) {
      case 0x0F: return 4;
      case 0x0E: return 4;
      case 0x02: return 1;
      case 0x01: return 1;
      case 0x05: return 4;
      case 0x07: return 8;
      case 0x03: return 11;
      case 0x04: return 9;
      case 0x17: return 6;
      case 0x16: return 6;
      default: return 0;
    }
  }

  void handleHCIEvent(uint8_t eventCode, uint8_t *data, size_t len) {
    if (len < hciEventMinLength(eventCode)) {
      ESP_LOGW(TAG, "Dropping short HCI event %02X (%u bytes)", eventCode, (unsigned) len);
      return;
    }
    switch (eventCode) {
      case 0x0F: handleHCICommandStatusEvent(data, len); break;
      case 0x0E: handleHCICommandComplete(data, len); break;
      case 0x02: handleHCIInqueryResult(data, len); break;
      case 0x01: handleHCIInqueryComplete(data, len); break;
      case 0x05: handleHCIDisconnect(data, len); break;
      case 0x07: handleHCIRemoteNameRequestComplete(data, len); break;
      case 0x03: handleHCIConnectionComplete(data, len); break;
      case 0x04: handleHCIConnectionRequest(data, len); break;
      case 0x17: handleHCILinkKeyRequest(data, len); break;
      case 0x16: handleHCIPINRequest(data, len); break;
    }
  }

  void sendHCIReset() { CHECK_RESULT(enqueue_cmd_reset(txBuffer)); }
  void sendHCIDisconnect(uint16_t handle) { CHECK_RESULT(enqueue_cmd_disconnect(txBuffer, handle)); }

  void sendHCIScan() {
    if (!initialized) { ESP_LOGE(TAG, "Cannot sync, bluetooth not initialized"); return; }
    CHECK_RESULT(enqueue_cmd_inquiry(txBuffer, 0x9E8B33, 0x10, 0x00));
  }

  void sendHCIScanCancel() {
    if (!initialized) { ESP_LOGE(TAG, "Cannot sync, bluetooth not initialized"); return; }
    CHECK_RESULT(enqueue_cmd_inquiry_cancel(txBuffer));
  }

  void sendHCIRequestRemoteName(const HCIInquiryResult &result) {
    nameRequests.emplace(result.bdaddr, result);
    CHECK_RESULT(enqueue_cmd_remote_name_request(txBuffer, result.bdaddr, result.psrm, result.clkOffset));
  }

  void sendHCIConnect(const HCIInquiryResult &result) {
    connectRequests.emplace(result.bdaddr);
    CHECK_RESULT(enqueue_cmd_create_connection(txBuffer, result.bdaddr, 0x0008, result.psrm, result.clkOffset, 0x00));
  }

  void sendHCINegativeReply(uint64_t bdaddr) { CHECK_RESULT(enqueue_cmd_negative_reply(txBuffer, bdaddr)); }

  void sendHCIPINReply(uint64_t bdaddr, uint8_t *pinData, size_t len) {
    if (len > 16) { ESP_LOGE(TAG, "PIN too long, max 16 characters"); return; }
    CHECK_RESULT(enqueue_cmd_pin_reply(txBuffer, bdaddr, pinData, len));
  }

  void sendHCIAuth(uint16_t handle) { CHECK_RESULT(enqueue_cmd_auth_request(txBuffer, handle)); }

  // ACL
  void handleL2ConfigurationRequest(uint16_t handle, uint8_t *data) {
    uint8_t identifier = data[1];
    uint16_t len = (data[3] << 8) | data[2];
    uint16_t destinationCid = (data[5] << 8) | data[4];
    uint16_t flags = (data[7] << 8) | data[6];

    if (flags != 0x0000) { ESP_LOGE(TAG, "Unsupported flags %04X", flags); return; }
    if (len != 0x08) { ESP_LOGE(TAG, "Unexpected configuration length %04X", len); return; }

    L2CapConnection *connection = connections.findLocal(handle, destinationCid);
    if (connection == nullptr) { ESP_LOGW(TAG, "Unexpected configuration request"); return; }

    if (data[8] == 0x01 && data[9] == 0x02) {
      uint16_t mtu = (data[11] << 8) | data[10];
      connection->mtu = mtu;
      uint16_t sourceCid = connection->remoteCid;
      uint8_t response[] = {
          0x05, identifier, 0x0A, 0x00,
          (uint8_t)(sourceCid & 0xFF), (uint8_t)(sourceCid >> 8),
          0x00, 0x00, 0x00, 0x00,
          0x01, 0x02, (uint8_t)(mtu & 0xFF), (uint8_t)(mtu >> 8)
      };
      sendL2DataChannel(handle, 0x0001, response, 14);
      connection->remoteConfigured = true;
      if (connection->remoteConfigured && connection->localConfigured) {
        aclListener(bluetooth, ACLConnectionEstablished{
                                   .handle = handle, .sourceCid = sourceCid, .psm = connection->psm});
      }
    }
  }

  void handleL2DisconnectRequest(uint16_t handle, uint8_t *data) {
    uint8_t identifier = data[1];
    uint16_t destinationCid = (data[5] << 8) | data[4];
    uint16_t sourceCid = (data[7] << 8) | data[6];

    L2CapConnection *connection = connections.findLocal(handle, destinationCid);
    if (connection == nullptr) return;

    if (connection->remoteCid == sourceCid) {
      uint8_t response[] = {
          0x07, identifier, 0x04, 0x00,
          (uint8_t)(connection->localCid & 0xFF), (uint8_t)(connection->localCid >> 8),
          (uint8_t)(connection->remoteCid & 0xFF), (uint8_t)(connection->remoteCid >> 8),
      };
      sendL2DataChannel(handle, 0x0001, response, 8);
      // Report it like a disconnect we requested ourselves, otherwise the Wii layer keeps a stale board.
      aclListener(bluetooth, ACLDisconnected{.handle = handle, .psm = connection->psm});
      connections.remove(*connection);
    }
  }

  void handleL2ConnectionResponse(uint16_t handle, uint8_t *data) {
    uint16_t destinationCid = (data[5] << 8) | data[4];
    uint16_t sourceCid = (data[7] << 8) | data[6];
    uint16_t result = (data[9] << 8) | data[8];

    auto *connection = connections.findLocal(handle, sourceCid);
    if (connection == nullptr) { ESP_LOGW(TAG, "Received unexpected L2Cap Connection response, ignoring"); return; }

    if (result == 0x0000) {
      connection->remoteCid = destinationCid;
      sendL2Configure(handle, destinationCid, connection->mtu);
    } else if (result >= 0x0002) {
      aclListener(bluetooth, ACLConnectionFailed{.handle = handle, .sourceCid = sourceCid, .psm = connection->psm});
      connections.remove(*connection);
    }
  }

  void handleL2ConfigurationResponse(uint16_t handle, uint8_t *data) {
    uint16_t sourceCid = (data[5] << 8) | data[4];
    auto *connection = connections.findLocal(handle, sourceCid);
    if (connection) {
      connection->localConfigured = true;
      if (connection->localConfigured && connection->remoteConfigured) {
        aclListener(bluetooth, ACLConnectionEstablished{
                                   .handle = handle, .sourceCid = sourceCid, .psm = connection->psm});
      }
    }
  }

  void handleL2DisconnectResponse(uint16_t handle, uint8_t *data) {
    uint16_t sourceCid = (data[7] << 8) | data[6];
    auto *connection = connections.findLocal(handle, sourceCid);
    if (connection) {
      aclListener(bluetooth, ACLDisconnected{.handle = handle, .psm = connection->psm});
      connections.remove(*connection);
    }
  }

  void handleL2ConnectionRequest(uint16_t handle, uint8_t *data) {
    uint16_t sourceCid = (data[7] << 8) | data[6];
    uint16_t psm = (data[5] << 8) | data[4];
    bool accepted = aclConnectionRequestListener(
        bluetooth, ACLConnectionRequest{.handle = handle, .sourceCid = sourceCid, .psm = psm});
    auto localCid = connections.nextCid(handle);
    if (accepted) {
      connections.emplace(L2CapConnection{
          .handle = handle, .localCid = localCid, .psm = psm,
          .remoteCid = sourceCid, .mtu = 0x00B9,
          .localConfigured = false, .remoteConfigured = false,
      });
    }
    uint16_t result = accepted ? 0x00 : 0x04;
    uint8_t response[] = {
        0x03, data[1], 0x08, 0x00,
        (uint8_t)(localCid & 0xFF), (uint8_t)(localCid >> 8),
        (uint8_t)(sourceCid & 0xFF), (uint8_t)(sourceCid >> 8),
        (uint8_t)(result & 0xFF), (uint8_t)(result >> 8),
        0x00, 0x00,
    };
    sendL2DataChannel(handle, 0x0001, response, 12);
    if (accepted) {
      sendL2Configure(handle, sourceCid, 0x00B9);
    }
  }

  // Minimal payload size (incl. the 4 byte signalling header) of the L2CAP signalling commands we parse.
  static size_t signallingMinLength(uint8_t code) {
    switch (code) {
      case 0x02: return 8;
      case 0x03: return 12;
      case 0x04: return 8;
      case 0x05: return 10;
      case 0x06: return 8;
      case 0x07: return 8;
      default: return 0;
    }
  }

  void handleACLEvent(uint8_t event, uint16_t handle, uint16_t channelId, uint8_t *data, size_t len) {
    // Only channel 0x0001 carries signalling. HID data on other channels is never a signalling command,
    // even if its first byte happens to look like one.
    if (channelId != 0x0001) {
      aclListener(bluetooth, ACLData{.handle = handle, .channelId = channelId, .data = data, .len = len});
      return;
    }
    if (signallingMinLength(event) == 0) {
      return;  // unknown signalling command, ignore
    }
    if (len < signallingMinLength(event)) {
      ESP_LOGW(TAG, "Dropping short L2CAP signalling command %02X", event);
      return;
    }
    switch (event) {
      case 0x02: handleL2ConnectionRequest(handle, data); break;
      case 0x03: handleL2ConnectionResponse(handle, data); break;
      case 0x04: handleL2ConfigurationRequest(handle, data); break;
      case 0x05: handleL2ConfigurationResponse(handle, data); break;
      case 0x06: handleL2DisconnectRequest(handle, data); break;
      case 0x07: handleL2DisconnectResponse(handle, data); break;
      default: break;
    }
  }

  void sendL2Configure(uint16_t handle, uint16_t destinationCid, uint16_t mtu) {
    uint8_t data[] = {
        0x04, g_identifier++, 0x08, 0x00,
        (uint8_t)(destinationCid & 0xFF), (uint8_t)(destinationCid >> 8),
        0x00, 0x00,
        0x01, 0x02, (uint8_t)(mtu & 0xFF), (uint8_t)(mtu >> 8)
    };
    sendL2DataChannel(handle, 0x0001, data, 12);
  }

  void sendL2Connect(uint16_t connection_handle, uint16_t psm, uint16_t mtu) {
    uint16_t localCid = connections.nextCid(connection_handle);
    uint8_t data[] = {
        0x02, g_identifier, 0x04, 0x00,
        (uint8_t)(psm & 0xFF), (uint8_t)(psm >> 8),
        (uint8_t)(localCid & 0xFF), (uint8_t)(localCid >> 8)
    };
    sendL2DataChannel(connection_handle, 0x0001, data, 8);
    connections.emplace(L2CapConnection{
        .handle = connection_handle, .localCid = localCid, .psm = psm,
        .remoteCid = 0, .mtu = mtu,
        .localConfigured = false, .remoteConfigured = false,
    });
    g_identifier++;
  }

  void sendL2Data(uint16_t handle, uint16_t psm, uint8_t *data, size_t len) {
    auto *connection = connections.findPsm(handle, psm);
    if (connection == nullptr) { ESP_LOGE(TAG, "Cannot send L2 data, handle/psm connection not found"); return; }
    sendL2DataChannel(handle, connection->remoteCid, data, len);
  }

  void sendL2Disconnect(uint16_t handle, uint16_t psm) {
    auto *connection = connections.findPsm(handle, psm);
    if (connection) {
      uint8_t data[] = {
          0x06, g_identifier++, 0x04, 0x00,
          (uint8_t)(connection->remoteCid & 0xFF), (uint8_t)(connection->remoteCid >> 8),
          (uint8_t)(connection->localCid & 0xFF), (uint8_t)(connection->localCid >> 8),
      };
      sendL2DataChannel(handle, 0x0001, data, 8);
    }
  }

  void sendL2DataChannel(uint16_t handle, uint16_t channelId, uint8_t *data, size_t len) {
    CHECK_RESULT(enqueue_acl_l2cap_single_packet(txBuffer, handle, 0b10, 0b00, channelId, data, len));
  }
};

std::function<int(uint8_t *data, size_t len)> gListener;
static bool gBtActive = false;

static void sendReady() {}
static int recv(uint8_t *data, uint16_t len) {
  if (gBtActive && gListener) return gListener(data, len);
  return (int)ESP_OK;
}
static const esp_vhci_host_callback_t callback = {sendReady, recv};

Bluetooth::Bluetooth() : m_impl(std::make_unique<Bluetooth::Impl>(this)) {
  // ESP-IDF Bluetooth Classic init (replaces Arduino btStart())
  esp_bt_controller_config_t bt_cfg = BT_CONTROLLER_INIT_CONFIG_DEFAULT();
  bt_cfg.mode = ESP_BT_MODE_CLASSIC_BT;

  esp_err_t ret = esp_bt_controller_init(&bt_cfg);
  if (ret != ESP_OK) {
    ESP_LOGE(TAG, "Failed to init BT controller: %s", esp_err_to_name(ret));
    return;
  }

  ret = esp_bt_controller_enable(ESP_BT_MODE_CLASSIC_BT);
  if (ret != ESP_OK) {
    ESP_LOGE(TAG, "Failed to enable BT controller: %s", esp_err_to_name(ret));
    return;
  }

  auto *impl = m_impl.get();
  gListener = [impl](uint8_t *data, size_t len) {
    if (auto buffer = impl->rxBuffer.allocate(len, pdMS_TO_TICKS(20))) {
      memcpy(buffer.data(), data, len);
      return (int)ESP_OK;
    }
    ESP_LOGW(TAG, "Buffer error, dropping packets.");
    return (int)ESP_OK;
  };

  gBtActive = true;
  esp_vhci_host_register_callback(&callback);
  m_impl->sendHCIReset();
}

Bluetooth::~Bluetooth() {
  gBtActive = false;
  gListener = nullptr;
  ESP_LOGD(TAG, "Shut down");
}

void Bluetooth::onReady(const std::function<void(Bluetooth *)> &listener) { m_impl->readyListener = listener; }
void Bluetooth::process() { m_impl->step(); }

void Bluetooth::onHCIEvent(const std::function<void(Bluetooth *, const HCIEvent &)> &listener) {
  m_impl->hciListener = listener;
}

void Bluetooth::onHCIConnectionRequest(const std::function<bool(Bluetooth *, const HCIConnectionRequest &)> &listener) {
  m_impl->connectionRequestListener = listener;
}

void Bluetooth::requestRemoteName(const HCIInquiryResult &result) { m_impl->sendHCIRequestRemoteName(result); }
void Bluetooth::connect(const HCIInquiryResult &result) { m_impl->sendHCIConnect(result); }

void Bluetooth::scan(bool enable) {
  if (enable) { m_impl->sendHCIScan(); } else { m_impl->sendHCIScanCancel(); }
}

void Bluetooth::disconnect(uint16_t handle) { m_impl->sendHCIDisconnect(handle); }
void Bluetooth::l2cap_connect(uint16_t handle, uint16_t psm, uint16_t mtu) { m_impl->sendL2Connect(handle, psm, mtu); }

void Bluetooth::onACLEvent(const std::function<void(Bluetooth *, const ACLEvent &)> &listener) {
  m_impl->aclListener = listener;
}

void Bluetooth::auth(uint16_t handle) { m_impl->sendHCIAuth(handle); }
void Bluetooth::negativeReply(uint64_t bdaddr) { m_impl->sendHCINegativeReply(bdaddr); }

void Bluetooth::sendPinReply(uint64_t bdaddr, uint8_t *pinData, size_t len) {
  m_impl->sendHCIPINReply(bdaddr, pinData, len);
}

void Bluetooth::onACLConnectionRequest(const std::function<bool(Bluetooth *, const ACLConnectionRequest &)> &listener) {
  m_impl->aclConnectionRequestListener = listener;
}

void Bluetooth::l2cap_disconnect(uint16_t handle, uint16_t psm) { m_impl->sendL2Disconnect(handle, psm); }
void Bluetooth::l2send_data(uint16_t handle, uint16_t psm, uint8_t *data, size_t len) {
  m_impl->sendL2Data(handle, psm, data, len);
}

std::span<uint8_t, 6> Bluetooth::macAddress() { return m_impl->macAddress; }

}  // namespace esphome::wii_balance_board::detail