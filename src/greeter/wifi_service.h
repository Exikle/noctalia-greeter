#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace greeter {
  enum class WifiSecurity { Open, Personal, Enterprise, Unsupported };
  struct WifiNetworkKey {
    std::string ssid;
    WifiSecurity security = WifiSecurity::Unsupported;
    bool operator==(const WifiNetworkKey&) const = default;
  };
  struct WifiNetwork {
    std::string path;
    std::string name;
    WifiNetworkKey key;
    std::uint8_t strength;
    bool connected;
    bool saved;
    bool saeOnly;
  };
  enum class WifiPhase { Idle, Scanning, Connecting, Saving, Cancelling, Cleaning };
  struct WifiStatus {
    bool available = false;
    bool radio = false;
    bool canCreate = false;
    WifiPhase phase = WifiPhase::Idle;
    std::string message;
    std::vector<WifiNetwork> networks;
  };

  std::string wifiDisplayName(std::string_view ssid);
  bool validWifiPassphrase(std::string_view password);
  void clearWifiPassword(std::string& password);

  class WifiService {
  public:
    using Changed = std::function<void()>;
    explicit WifiService(Changed changed);
    ~WifiService();
    WifiService(const WifiService&) = delete;
    WifiService& operator=(const WifiService&) = delete;

    const WifiStatus& status() const;
    void scan();
    void connect(const WifiNetworkKey& key, bool allowOpen, std::string& password);
    void cancel();

  private:
    struct State;
    std::shared_ptr<State> m_state;
    unsigned m_watcher = 0;
  };
} // namespace greeter
