#pragma once

#include <cstdint>
#include <functional>
#include <gio/gio.h>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

namespace greeter {

  enum class BatteryState : std::uint32_t {
    Unknown,
    Charging,
    Discharging,
    Empty,
    FullyCharged,
    PendingCharge,
    PendingDischarge,
  };

  struct BatteryStatus {
    double percentage;
    BatteryState state;
    bool operator==(const BatteryStatus&) const = default;
  };

  std::string_view batteryGlyph(BatteryStatus status);
  std::string_view batteryStateLabel(BatteryState state);

  class BatteryMonitor {
  public:
    using Callback = std::function<void(std::optional<BatteryStatus>)>;

    explicit BatteryMonitor(Callback callback);
    ~BatteryMonitor();
    BatteryMonitor(const BatteryMonitor&) = delete;
    BatteryMonitor& operator=(const BatteryMonitor&) = delete;

  private:
    void clearOwner();
    void refresh();
    void publish(std::optional<BatteryStatus> status);

    Callback m_callback;
    std::optional<BatteryStatus> m_status;
    std::shared_ptr<int> m_lifetime = std::make_shared<int>(0);
    std::string m_owner;
    GDBusConnection* m_connection = nullptr;
    GCancellable* m_request = nullptr;
    bool m_refreshPending = false;
    guint m_watch = 0;
    guint m_subscription = 0;
  };

} // namespace greeter
