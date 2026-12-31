#include "greeter/wifi_service.h"

#include <algorithm>
#include <array>
#include <deque>
#include <gio/gio.h>
#include <map>
#include <optional>
#include <set>
#include <tuple>
#include <utility>

namespace greeter {
  namespace {
    constexpr char kName[] = "org.freedesktop.NetworkManager";
    constexpr char kManager[] = "/org/freedesktop/NetworkManager";
    constexpr char kSettingsPath[] = "/org/freedesktop/NetworkManager/Settings";
    constexpr char kProperties[] = "org.freedesktop.DBus.Properties";
    constexpr char kDevice[] = "org.freedesktop.NetworkManager.Device";
    constexpr char kWireless[] = "org.freedesktop.NetworkManager.Device.Wireless";
    constexpr char kActive[] = "org.freedesktop.NetworkManager.Connection.Active";
    constexpr char kAp[] = "org.freedesktop.NetworkManager.AccessPoint";
    constexpr char kSettings[] = "org.freedesktop.NetworkManager.Settings";
    constexpr char kProfile[] = "org.freedesktop.NetworkManager.Settings.Connection";
    constexpr char kWifi[] = "802-11-wireless";
    constexpr char kSecurity[] = "802-11-wireless-security";
    constexpr guint kAttemptMs = 35000;
    constexpr gint kCallMs = 5000;

    std::string bytes(GVariant* dictionary, const char* key) {
      auto* value = g_variant_lookup_value(dictionary, key, G_VARIANT_TYPE("ay"));
      if (!value)
        return {};
      gsize size = 0;
      const auto* data = static_cast<const char*>(g_variant_get_fixed_array(value, &size, 1));
      std::string result = data && size <= 32 ? std::string(data, size) : std::string{};
      g_variant_unref(value);
      return result;
    }

    std::string_view stringValue(GVariant* dictionary, const char* key, const char* format = "&s") {
      const char* value = "";
      g_variant_lookup(dictionary, key, format, &value);
      return value;
    }

    std::vector<std::string> paths(GVariant* array) {
      std::vector<std::string> result;
      GVariantIter values;
      g_variant_iter_init(&values, array);
      const char* path;
      while (result.size() < 256 && g_variant_iter_next(&values, "&o", &path))
        result.emplace_back(path);
      return result;
    }

    constexpr guint kApPsk = 0x100U, kApSae = 0x400U;

    WifiSecurity apSecurity(guint flags) {
      if (flags & (kApPsk | kApSae))
        return WifiSecurity::Personal;
      if (flags & (0x200U | 0x2000U))
        return WifiSecurity::Enterprise;
      return flags ? WifiSecurity::Unsupported : WifiSecurity::Open;
    }

    WifiSecurity profileSecurity(std::string_view method) {
      if (method.empty())
        return WifiSecurity::Open;
      if (method == "wpa-psk" || method == "sae")
        return WifiSecurity::Personal;
      if (method == "wpa-eap" || method == "wpa-eap-suite-b-192")
        return WifiSecurity::Enterprise;
      return WifiSecurity::Unsupported;
    }
  } // namespace

  std::string wifiDisplayName(std::string_view ssid) {
    std::string result;
    while (!ssid.empty()) {
      const auto cp = g_utf8_get_char_validated(ssid.data(), static_cast<gssize>(ssid.size()));
      if (cp == static_cast<gunichar>(-1) || cp == static_cast<gunichar>(-2)) {
        result += "�";
        ssid.remove_prefix(1);
      } else {
        const auto length = static_cast<std::size_t>(g_utf8_next_char(ssid.data()) - ssid.data());
        const auto kind = g_unichar_type(cp);
        if (kind == G_UNICODE_CONTROL
            || kind == G_UNICODE_FORMAT
            || kind == G_UNICODE_LINE_SEPARATOR
            || kind == G_UNICODE_PARAGRAPH_SEPARATOR)
          result += "�";
        else
          result += ssid.substr(0, length);
        ssid.remove_prefix(length);
      }
    }
    return result;
  }

  bool validWifiPassphrase(std::string_view password) {
    if (password.size() == 64)
      return std::ranges::all_of(password, [](unsigned char c) { return g_ascii_isxdigit(c); });
    return password.size() >= 8
        && password.size() <= 63
        && std::ranges::all_of(password, [](unsigned char c) { return c >= 0x20 && c <= 0x7e; });
  }

  void clearWifiPassword(std::string& password) {
    volatile char* data = password.data();
    for (std::size_t i = 0; i < password.size(); ++i)
      data[i] = '\0';
    password.clear();
  }

  struct WifiService::State : std::enable_shared_from_this<State> {
    struct Snapshot {
      std::string device, active;
      bool radio = false, canCreate = false;
      std::vector<WifiNetwork> points;
      std::map<std::pair<std::string, WifiSecurity>, std::string> profiles;
      unsigned pending = 0, inFlight = 0;
      std::deque<std::function<void(State&, const std::shared_ptr<Snapshot>&)>> queued;
    };
    struct Attempt {
      std::string device, ap, active, profile;
      std::uint64_t id = 0;
      bool fresh = false;
      bool replied = false;
      bool deactivated = false;
      bool saving = false;
      bool timedOut = false;
      std::optional<std::pair<guint, guint>> terminal;
      std::map<std::string, std::pair<guint, guint>> earlyStates;
      bool deviceNeedsSecrets = false;
      std::set<std::string> removed;
      std::string failure;
    };
    using Reply = std::function<void(State&, GVariant*)>;
    struct Pending {
      std::weak_ptr<State> state;
      std::uint64_t generation;
      Reply reply;
      std::function<void(State&, GError*)> error;
    };

    Changed changed;
    WifiStatus status;
    GDBusConnection* bus = nullptr;
    GCancellable* calls = nullptr;
    std::string owner;
    guint signals = 0, deadline = 0, scanDeadline = 0, refreshSource = 0;
    std::uint64_t generation = 0, nextAttempt = 0;
    bool refreshing = false, refreshAgain = false;
    Snapshot snapshot;
    std::optional<Attempt> attempt;

    void notify() {
      if (changed)
        changed();
    }
    void detach();
    void refresh();
    void refreshSoon();
    void finishRead(const std::shared_ptr<Snapshot>& read);
    void readWireless(const std::shared_ptr<Snapshot>& read);
    void onSignal(const char* path, const char* iface, const char* signal, GVariant* args);
    void finishScan(std::string message);
    void finishAttempt(std::string message);
    void completeAttempt();
    void deactivate();
    void setAttemptDeadline();

    void call(
        const char* path, const char* iface, const char* method, GVariant* args, const char* type, Reply reply,
        int timeout = kCallMs, std::function<void(State&, GError*)> onError = {}
    ) {
      g_dbus_connection_call(
          bus, owner.c_str(), path, iface, method, args, G_VARIANT_TYPE(type), G_DBUS_CALL_FLAGS_NO_AUTO_START, timeout,
          calls,
          [](GObject* connection, GAsyncResult* result, gpointer data) {
            const std::unique_ptr<Pending> pending(static_cast<Pending*>(data));
            GError* error = nullptr;
            auto* response = g_dbus_connection_call_finish(G_DBUS_CONNECTION(connection), result, &error);
            if (auto state = pending->state.lock(); state && pending->generation == state->generation) {
              if (error && pending->error)
                pending->error(*state, error);
              else
                pending->reply(*state, response);
            }
            g_clear_error(&error);
            g_clear_pointer(&response, g_variant_unref);
          },
          new Pending{weak_from_this(), generation, std::move(reply), std::move(onError)}
      );
    }

    void pumpReads(const std::shared_ptr<Snapshot>& read) {
      while (read->inFlight < 16 && !read->queued.empty()) {
        auto start = std::move(read->queued.front());
        read->queued.pop_front();
        ++read->inFlight;
        start(*this, read);
      }
    }

    void queueRead(
        const std::shared_ptr<Snapshot>& read, std::string path, const char* iface,
        std::function<void(State&, GVariant*, const std::shared_ptr<Snapshot>&)> reply
    ) {
      ++read->pending;
      read->queued.emplace_back([path = std::move(path), iface,
                                 reply = std::move(reply)](State& self, const auto& batch) {
        auto done = [batch, reply](State& state, GVariant* result) {
          reply(state, result, batch);
          --batch->inFlight;
          state.pumpReads(batch);
          state.finishRead(batch);
        };
        if (iface == kProfile)
          self.call(path.c_str(), iface, "GetSettings", nullptr, "(a{sa{sv}})", std::move(done));
        else
          self.all(path.c_str(), iface, std::move(done));
      });
      pumpReads(read);
    }

    void all(const char* path, const char* iface, Reply reply) {
      call(
          path, kProperties, "GetAll", g_variant_new("(s)", iface), "(a{sv})",
          [reply = std::move(reply)](State& self, GVariant* response) {
            auto* values = response ? g_variant_get_child_value(response, 0) : nullptr;
            reply(self, values);
            g_clear_pointer(&values, g_variant_unref);
          }
      );
    }
  };

  void WifiService::State::detach() {
    ++generation;
    for (auto* id : {&deadline, &scanDeadline, &refreshSource})
      if (*id)
        g_source_remove(std::exchange(*id, 0));
    if (calls) {
      g_cancellable_cancel(calls);
      g_clear_object(&calls);
    }
    if (bus) {
      g_dbus_connection_signal_unsubscribe(bus, signals);
      g_clear_object(&bus);
    }
    snapshot = {};
    attempt.reset();
    refreshing = refreshAgain = false;
    status = {};
  }

  void WifiService::State::refreshSoon() {
    if (refreshing) {
      refreshAgain = true;
    } else if (bus && !refreshSource) {
      refreshSource = g_timeout_add(
          100,
          [](gpointer data) -> gboolean {
            auto& self = *static_cast<State*>(data);
            self.refreshSource = 0;
            self.refresh();
            return G_SOURCE_REMOVE;
          },
          this
      );
    }
  }

  void WifiService::State::refresh() {
    refreshing = true;
    const auto read = std::make_shared<Snapshot>();
    read->pending = 3;
    all(kManager, kName, [read](State& self, GVariant* values) {
      gboolean enabled = FALSE, hardware = FALSE;
      if (values) {
        g_variant_lookup(values, "WirelessEnabled", "b", &enabled);
        g_variant_lookup(values, "WirelessHardwareEnabled", "b", &hardware);
      }
      read->radio = enabled && hardware;
      self.finishRead(read);
    });
    call(kManager, kName, "GetPermissions", nullptr, "(a{ss})", [read](State& self, GVariant* response) {
      if (response) {
        auto* values = g_variant_get_child_value(response, 0);
        read->canCreate = stringValue(values, "org.freedesktop.NetworkManager.settings.modify.system") == "yes";
        g_variant_unref(values);
      }
      self.finishRead(read);
    });
    call(kManager, kName, "GetDevices", nullptr, "(ao)", [read](State& self, GVariant* response) {
      if (response) {
        auto* values = g_variant_get_child_value(response, 0);
        for (const auto& path : paths(values)) {
          self.queueRead(
              read, path, kDevice, [path](State& state, GVariant* props, const std::shared_ptr<Snapshot>& batch) {
                guint type = 0;
                gboolean managed = FALSE;
                if (props) {
                  g_variant_lookup(props, "DeviceType", "u", &type);
                  g_variant_lookup(props, "Managed", "b", &managed);
                }
                if (type == 2 && managed && batch->device.empty()) {
                  batch->device = path;
                  state.readWireless(batch);
                }
              }
          );
        }
        g_variant_unref(values);
      }
      self.finishRead(read);
    });
  }

  void WifiService::State::readWireless(const std::shared_ptr<Snapshot>& read) {
    ++read->pending;
    all(read->device.c_str(), kWireless, [read](State& self, GVariant* props) {
      if (props) {
        read->active = stringValue(props, "ActiveAccessPoint", "&o");
        if (auto* aps = g_variant_lookup_value(props, "AccessPoints", G_VARIANT_TYPE("ao"))) {
          for (const auto& path : paths(aps)) {
            self.queueRead(read, path, kAp, [path](State&, GVariant* values, const std::shared_ptr<Snapshot>& batch) {
              if (values) {
                auto ssid = bytes(values, "Ssid");
                guint wpa = 0, rsn = 0, flags = 0;
                g_variant_lookup(values, "Flags", "u", &flags);
                guchar strength = 0;
                g_variant_lookup(values, "WpaFlags", "u", &wpa);
                g_variant_lookup(values, "RsnFlags", "u", &rsn);
                g_variant_lookup(values, "Strength", "y", &strength);
                if (!ssid.empty()) {
                  const guint securityFlags = wpa | rsn;
                  const auto security =
                      securityFlags || !(flags & 1U) ? apSecurity(securityFlags) : WifiSecurity::Unsupported;
                  batch->points.push_back(
                      {path,
                       wifiDisplayName(ssid),
                       {std::move(ssid), security},
                       std::min<guchar>(strength, 100),
                       false,
                       false,
                       (securityFlags & (kApPsk | kApSae)) == kApSae}
                  );
                }
              }
            });
          }
          g_variant_unref(aps);
        }
      }
      self.finishRead(read);
    });
    ++read->pending;
    call(kSettingsPath, kSettings, "ListConnections", nullptr, "(ao)", [read](State& self, GVariant* response) {
      if (response) {
        auto* values = g_variant_get_child_value(response, 0);
        for (const auto& path : paths(values)) {
          self.queueRead(
              read, path, kProfile, [path](State&, GVariant* result, const std::shared_ptr<Snapshot>& batch) {
                if (result) {
                  auto* settings = g_variant_get_child_value(result, 0);
                  auto* wifi = g_variant_lookup_value(settings, kWifi, G_VARIANT_TYPE("a{sv}"));
                  auto* security = g_variant_lookup_value(settings, kSecurity, G_VARIANT_TYPE("a{sv}"));
                  if (wifi && stringValue(wifi, "mode") != "ap" && stringValue(wifi, "mode") != "adhoc") {
                    auto ssid = bytes(wifi, "ssid");
                    const auto kind =
                        security ? profileSecurity(stringValue(security, "key-mgmt")) : WifiSecurity::Open;
                    if (!ssid.empty() && kind != WifiSecurity::Unsupported)
                      batch->profiles.try_emplace(std::pair{std::move(ssid), kind}, path);
                  }
                  g_clear_pointer(&wifi, g_variant_unref);
                  g_clear_pointer(&security, g_variant_unref);
                  g_variant_unref(settings);
                }
              }
          );
        }
        g_variant_unref(values);
      }
      self.finishRead(read);
    });
  }

  void WifiService::State::finishRead(const std::shared_ptr<Snapshot>& read) {
    if (--read->pending)
      return;
    refreshing = false;
    snapshot = std::move(*read);
    status.available = !snapshot.device.empty();
    status.radio = snapshot.radio;
    status.canCreate = snapshot.canCreate;
    status.networks.clear();
    std::map<std::pair<std::string, WifiSecurity>, const WifiNetwork*> best;
    if (status.radio) {
      for (auto& network : snapshot.points) {
        const auto key = std::pair{network.key.ssid, network.key.security};
        network.connected = network.path == snapshot.active;
        network.saved = snapshot.profiles.contains(key);
        auto [it, inserted] = best.try_emplace(key, &network);
        if (!inserted && !it->second->connected && (network.connected || network.strength > it->second->strength))
          it->second = &network;
      }
    }
    for (const auto& [key, network] : best)
      status.networks.push_back(*network);
    std::ranges::sort(status.networks, [](const WifiNetwork& a, const WifiNetwork& b) {
      return std::tuple{!a.connected, -a.strength, a.name, a.path}
      < std::tuple{!b.connected, -b.strength, b.name, b.path};
    });
    if (std::exchange(refreshAgain, false))
      refreshSoon();
    if (attempt && snapshot.device != attempt->device)
      finishAttempt("Wi-Fi device disconnected.");
    else
      notify();
  }

  void WifiService::State::onSignal(const char* path, const char* iface, const char* signal, GVariant* args) {
    const std::string_view interface = iface, member = signal;
    if (interface == kName
        && member == "DeviceRemoved"
        && attempt
        && g_variant_is_of_type(args, G_VARIANT_TYPE("(o)"))) {
      const char* device;
      g_variant_get(args, "(&o)", &device);
      if (attempt->device == device) {
        status.available = false;
        finishAttempt("Wi-Fi device disconnected.");
        return;
      }
    }
    if (interface == kDevice
        && member == "StateChanged"
        && attempt
        && attempt->device == path
        && g_variant_is_of_type(args, G_VARIANT_TYPE("(uuu)"))) {
      guint next = 0, previous = 0, reason = 0;
      g_variant_get(args, "(uuu)", &next, &previous, &reason);
      if (next == 120 && reason == 7)
        attempt->deviceNeedsSecrets = true;
      return;
    }
    if (interface == kActive
        && member == "StateChanged"
        && attempt
        && g_variant_is_of_type(args, G_VARIANT_TYPE("(uu)"))) {
      guint next, reason;
      g_variant_get(args, "(uu)", &next, &reason);
      if (next != 2 && next != 4)
        return;
      if (!attempt->replied) {
        if (attempt->earlyStates.size() < 64)
          attempt->earlyStates.insert_or_assign(path, std::pair{next, reason});
      } else if (attempt->active == path) {
        attempt->terminal = {next, reason};
        completeAttempt();
      }
      return;
    }
    if (interface == kSettings
        && member == "ConnectionRemoved"
        && attempt
        && g_variant_is_of_type(args, G_VARIANT_TYPE("(o)"))) {
      const char* removed;
      g_variant_get(args, "(&o)", &removed);
      attempt->removed.insert(removed);
      if (status.phase == WifiPhase::Cleaning || status.phase == WifiPhase::Cancelling)
        completeAttempt();
    }
    if (interface == kProperties
        && member == "PropertiesChanged"
        && g_variant_is_of_type(args, G_VARIANT_TYPE("(sa{sv}as)"))) {
      auto* name = g_variant_get_child_value(args, 0);
      const std::string_view target = g_variant_get_string(name, nullptr);
      if (target == kWireless && path == snapshot.device && status.phase == WifiPhase::Scanning) {
        auto* props = g_variant_get_child_value(args, 1);
        if (auto* lastScan = g_variant_lookup_value(props, "LastScan", G_VARIANT_TYPE_INT64)) {
          g_variant_unref(lastScan);
          finishScan({});
        }
        g_variant_unref(props);
      }
      const bool relevant = target == kWireless || target == kAp || target == kName || target == kDevice;
      g_variant_unref(name);
      if (relevant)
        refreshSoon();
    } else if (
        (interface == kName && (member == "DeviceAdded" || member == "DeviceRemoved" || member == "CheckPermissions"))
        || (interface == kWireless && (member == "AccessPointAdded" || member == "AccessPointRemoved"))
        || (interface == kSettings && (member == "NewConnection" || member == "ConnectionRemoved"))
        || (interface == kProfile && member == "Updated")
    ) {
      refreshSoon();
    }
  }

  void WifiService::State::finishScan(std::string message) {
    if (scanDeadline)
      g_source_remove(std::exchange(scanDeadline, 0));
    status.phase = WifiPhase::Idle;
    status.message = std::move(message);
    notify();
  }

  void WifiService::State::finishAttempt(std::string message) {
    if (deadline)
      g_source_remove(std::exchange(deadline, 0));
    attempt.reset();
    status.phase = WifiPhase::Idle;
    status.message = std::move(message);
    refreshSoon();
    notify();
  }

  void WifiService::State::setAttemptDeadline() {
    deadline = g_timeout_add(
        kAttemptMs,
        [](gpointer data) -> gboolean {
          auto& self = *static_cast<State*>(data);
          self.deadline = 0;
          if (self.status.phase == WifiPhase::Cleaning || self.status.phase == WifiPhase::Cancelling) {
            self.finishAttempt("Wi-Fi cleanup timed out. Sign in to manage Wi-Fi.");
          } else {
            self.attempt->timedOut = true;
            self.attempt->failure = "Connection timed out.";
            self.status.phase = WifiPhase::Cancelling;
            self.status.message = self.attempt->failure;
            self.setAttemptDeadline();
            self.completeAttempt();
            self.notify();
          }
          return G_SOURCE_REMOVE;
        },
        this
    );
  }

  void WifiService::State::deactivate() {
    if (attempt->deactivated || attempt->active.empty())
      return;
    attempt->deactivated = true;
    const auto path = attempt->active;
    call(
        kManager, kName, "DeactivateConnection", g_variant_new("(o)", path.c_str()), "()",
        [id = attempt->id](State& self, GVariant*) {
          if (self.attempt && self.attempt->id == id && !self.attempt->fresh)
            self.finishAttempt(self.attempt->failure);
        },
        kCallMs,
        [id = attempt->id](State& self, GError* error) {
          if (!self.attempt || self.attempt->id != id)
            return;
          auto* name = g_dbus_error_get_remote_error(error);
          const bool inactive = g_strcmp0(name, "org.freedesktop.NetworkManager.ConnectionNotActive") == 0;
          g_free(name);
          if (inactive)
            self.finishAttempt(self.attempt->failure);
          else {
            self.status.message = "Couldn't cancel the connection. Sign in to manage Wi-Fi.";
            self.notify();
          }
        }
    );
  }

  void WifiService::State::completeAttempt() {
    if (!attempt || !attempt->replied)
      return;
    auto& current = *attempt;
    if (status.phase == WifiPhase::Cancelling || status.phase == WifiPhase::Cleaning) {
      if (current.fresh && current.removed.contains(current.profile)) {
        finishAttempt(current.failure);
      } else if (status.phase == WifiPhase::Cancelling) {
        deactivate();
      }
      return;
    }
    if (!current.terminal || current.saving)
      return;
    const auto [state, reason] = *current.terminal;
    if (state == 4) {
      if (!current.fresh) {
        finishAttempt("Couldn't connect to the saved network. Sign in to fix the network.");
        return;
      }
      current.failure = reason == 9 || current.deviceNeedsSecrets ? "Couldn't connect. Check the password."
                                                                  : "Couldn't connect to the network.";
      status.phase = WifiPhase::Cleaning;
      status.message = current.failure;
      completeAttempt();
      notify();
      return;
    }
    if (!current.fresh) {
      finishAttempt("Connected.");
      return;
    }
    current.saving = true;
    status.phase = WifiPhase::Saving;
    status.message = "Saving network…";
    const auto profile = current.profile;
    call(
        profile.c_str(), kProfile, "Update2",
        g_variant_new(
            "(@a{sa{sv}}u@a{sv})", g_variant_new_array(G_VARIANT_TYPE("{sa{sv}}"), nullptr, 0), 1U,
            g_variant_new_array(G_VARIANT_TYPE("{sv}"), nullptr, 0)
        ),
        "(a{sv})", [id = current.id](State& self, GVariant* reply) {
          if (self.attempt && self.attempt->id == id) {
            if (self.status.phase == WifiPhase::Cancelling) {
              if (reply)
                self.finishAttempt("The network was saved before cancellation.");
              else
                self.completeAttempt();
            } else {
              self.finishAttempt(reply ? "Connected." : "Couldn't save the network. Sign in to manage Wi-Fi.");
            }
          }
        }
    );
    notify();
  }

  WifiService::WifiService(Changed changed) : m_state(std::make_shared<State>()) {
    m_state->changed = std::move(changed);
    m_watcher = g_bus_watch_name(
        G_BUS_TYPE_SYSTEM, kName, G_BUS_NAME_WATCHER_FLAGS_NONE,
        [](GDBusConnection* bus, const char*, const char* owner, gpointer data) {
          auto& state = *static_cast<State*>(data);
          state.bus = G_DBUS_CONNECTION(g_object_ref(bus));
          state.owner = owner;
          state.calls = g_cancellable_new();
          state.signals = g_dbus_connection_signal_subscribe(
              bus, owner, nullptr, nullptr, nullptr, nullptr, G_DBUS_SIGNAL_FLAGS_NONE,
              [](GDBusConnection*, const char*, const char* path, const char* iface, const char* signal, GVariant* args,
                 gpointer signalData) { static_cast<State*>(signalData)->onSignal(path, iface, signal, args); },
              data, nullptr
          );
          state.refresh();
        },
        [](GDBusConnection*, const char*, gpointer data) {
          auto& state = *static_cast<State*>(data);
          state.detach();
          state.notify();
        },
        m_state.get(), nullptr
    );
  }

  WifiService::~WifiService() {
    g_bus_unwatch_name(m_watcher);
    m_state->detach();
  }

  const WifiStatus& WifiService::status() const { return m_state->status; }

  void WifiService::scan() {
    auto& self = *m_state;
    if (!self.status.available || !self.status.radio || self.status.phase != WifiPhase::Idle)
      return;
    self.status.phase = WifiPhase::Scanning;
    self.status.message = "Scanning…";
    self.scanDeadline = g_timeout_add(
        12000,
        [](gpointer data) -> gboolean {
          auto& state = *static_cast<State*>(data);
          state.scanDeadline = 0;
          state.finishScan("No scan results yet. Try again later.");
          return G_SOURCE_REMOVE;
        },
        &self
    );
    self.call(
        self.snapshot.device.c_str(), kWireless, "RequestScan",
        g_variant_new("(@a{sv})", g_variant_new_array(G_VARIANT_TYPE("{sv}"), nullptr, 0)), "()",
        [](State& state, GVariant* reply) {
          if (!reply && state.status.phase == WifiPhase::Scanning)
            state.finishScan("Couldn't scan for networks. Try again later.");
        }
    );
    self.notify();
  }

  void WifiService::connect(const WifiNetworkKey& key, bool allowOpen, std::string& password) {
    struct Clear {
      std::string& password;
      ~Clear() { clearWifiPassword(password); }
    } clear{password};
    auto& self = *m_state;
    if (!self.status.available || !self.status.radio || self.status.phase != WifiPhase::Idle)
      return;
    const auto network = std::ranges::find(self.status.networks, key, &WifiNetwork::key);
    const auto reject = [&](const char* message) {
      self.status.message = message;
      self.notify();
    };
    if (network == self.status.networks.end()) {
      reject("That network is no longer available.");
      return;
    }
    if (network->connected)
      return;
    const auto kind = key.security;
    const auto saved = self.snapshot.profiles.find({key.ssid, kind});
    const bool fresh = saved == self.snapshot.profiles.end();
    if (fresh && (!self.status.canCreate || (kind != WifiSecurity::Open && kind != WifiSecurity::Personal))) {
      reject("Sign in to set up this network.");
      return;
    }
    if (kind == WifiSecurity::Open && !allowOpen)
      return;
    if (fresh && kind == WifiSecurity::Personal && !validWifiPassphrase(password)) {
      reject("Enter 8–63 printable ASCII characters or a 64-digit hexadecimal key.");
      return;
    }
    self.attempt.emplace();
    self.attempt->id = ++self.nextAttempt;
    self.attempt->device = self.snapshot.device;
    self.attempt->ap = network->path;
    self.attempt->fresh = fresh;
    self.status.phase = WifiPhase::Connecting;
    self.status.message = "Connecting…";
    self.setAttemptDeadline();
    const auto reply = [fresh, id = self.attempt->id](State& state, GVariant* result) {
      if (!state.attempt || state.attempt->id != id) {
        if (result) {
          auto* activePath = g_variant_get_child_value(result, fresh ? 1 : 0);
          state.call(
              kManager, kName, "DeactivateConnection", g_variant_new("(o)", g_variant_get_string(activePath, nullptr)),
              "()", [](State&, GVariant*) {}
          );
          g_variant_unref(activePath);
        }
        return;
      }
      if (!result) {
        if (state.attempt->timedOut) {
          state.finishAttempt("NetworkManager did not respond. Sign in to manage Wi-Fi.");
          return;
        }
        state.finishAttempt(
            state.status.phase == WifiPhase::Cancelling ? state.attempt->failure
                : fresh                                 ? "Couldn't start the connection."
                        : "Couldn't connect to the saved network. Sign in to fix the network."
        );
        return;
      }
      auto& current = *state.attempt;
      const char* profile = nullptr;
      const char* active = nullptr;
      if (fresh) {
        GVariant* details;
        g_variant_get(result, "(&o&o@a{sv})", &profile, &active, &details);
        g_variant_unref(details);
        current.profile = profile;
      } else {
        g_variant_get(result, "(&o)", &active);
      }
      current.active = active;
      current.replied = true;
      if (const auto early = current.earlyStates.find(current.active); early != current.earlyStates.end())
        current.terminal = early->second;
      current.earlyStates.clear();
      if (!current.terminal && state.status.phase == WifiPhase::Connecting) {
        state.all(current.active.c_str(), kActive, [id = current.id](State& currentState, GVariant* props) {
          if (!currentState.attempt || currentState.attempt->id != id || currentState.attempt->terminal || !props)
            return;
          guint value = 0;
          if (g_variant_lookup(props, "State", "u", &value) && (value == 2 || value == 4)) {
            currentState.attempt->terminal = {value, 0};
            currentState.completeAttempt();
          }
        });
      }
      state.completeAttempt();
    };
    if (!fresh) {
      self.call(
          kManager, kName, "ActivateConnection",
          g_variant_new("(ooo)", saved->second.c_str(), self.snapshot.device.c_str(), network->path.c_str()), "(o)",
          reply, static_cast<int>(kAttemptMs + kCallMs)
      );
    } else {
      GVariantBuilder settings, connection, wireless, security, options;
      g_variant_builder_init(&settings, G_VARIANT_TYPE("a{sa{sv}}"));
      g_variant_builder_init(&connection, G_VARIANT_TYPE("a{sv}"));
      g_variant_builder_add(&connection, "{sv}", "autoconnect", g_variant_new_boolean(kind != WifiSecurity::Open));
      g_variant_builder_add(&settings, "{s@a{sv}}", "connection", g_variant_builder_end(&connection));
      g_variant_builder_init(&wireless, G_VARIANT_TYPE("a{sv}"));
      g_variant_builder_add(
          &wireless, "{sv}", "ssid", g_variant_new_fixed_array(G_VARIANT_TYPE_BYTE, key.ssid.data(), key.ssid.size(), 1)
      );
      g_variant_builder_add(&settings, "{s@a{sv}}", kWifi, g_variant_builder_end(&wireless));
      if (kind == WifiSecurity::Personal) {
        g_variant_builder_init(&security, G_VARIANT_TYPE("a{sv}"));
        g_variant_builder_add(
            &security, "{sv}", "key-mgmt", g_variant_new_string(network->saeOnly ? "sae" : "wpa-psk")
        );
        g_variant_builder_add(&security, "{sv}", "psk", g_variant_new_string(password.c_str()));
        g_variant_builder_add(&settings, "{s@a{sv}}", kSecurity, g_variant_builder_end(&security));
      }
      g_variant_builder_init(&options, G_VARIANT_TYPE("a{sv}"));
      g_variant_builder_add(&options, "{sv}", "persist", g_variant_new_string("volatile"));
      self.call(
          kManager, kName, "AddAndActivateConnection2",
          g_variant_new(
              "(@a{sa{sv}}oo@a{sv})", g_variant_builder_end(&settings), self.snapshot.device.c_str(),
              network->path.c_str(), g_variant_builder_end(&options)
          ),
          "(ooa{sv})", reply, static_cast<int>(kAttemptMs + kCallMs)
      );
    }
    self.notify();
  }

  void WifiService::cancel() {
    auto& self = *m_state;
    if (!self.attempt || self.status.phase == WifiPhase::Cleaning || self.status.phase == WifiPhase::Cancelling)
      return;
    self.status.phase = WifiPhase::Cancelling;
    self.status.message = "Cancelling…";
    self.attempt->failure = "Connection cancelled.";
    self.completeAttempt();
    self.notify();
  }
} // namespace greeter
