#include "greeter/greeter_config_store.h"
#include "greeter/greeter_layout.h"
#include "greeter/greeter_model.h"
#include "greeter/greeter_preferences.h"
#include "greeter/power_actions.h"
#include "greeter/ui/greeter_components.h"
#include "render/scene/input_area.h"
#include "render/scene/input_dispatcher.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <memory>
#include <numbers>
#include <stdexcept>

namespace {
  void require(bool condition, const char* message) {
    if (!condition)
      throw std::runtime_error(message);
  }
  void check(const greeter::GreeterLayout& layout, float w, float h, bool allowOverlap = false) {
    require(layout.components[0].visible, "login disappeared");
    for (unsigned i = 0; i < 6; i++) {
      const auto r = layout.bounds(static_cast<greeter::GreeterComponent>(i));
      if (!r.visible)
        continue;
      require(std::isfinite(r.x) && std::isfinite(r.y), "non-finite geometry");
      require(
          r.x >= 0 && r.y >= 0 && r.x + r.width <= w + 1 && r.y + r.height <= h + 1, "component escaped the output"
      );
      for (unsigned j = 0; !allowOverlap && j < i; j++)
        require(
            !greeter::rectanglesOverlap(r, layout.bounds(static_cast<greeter::GreeterComponent>(j))),
            "visible components overlap"
        );
    }
  }
  void checkExplicitPlacements() {
    using Id = greeter::GreeterComponent;
    greeter::GreeterLayoutConfig config;
    auto& keyboard = config.components[static_cast<unsigned>(Id::Keyboard)];
    keyboard.anchor = "bottom-right";
    keyboard.width = 148;
    keyboard.x = -208;
    keyboard.y = 18.3515625F;
    auto& appearance = config.components[static_cast<unsigned>(Id::Appearance)];
    appearance.x = 2;
    appearance.y = keyboard.y;
    auto& power = config.components[static_cast<unsigned>(Id::Power)];
    power.x = 16.55078125F;
    power.y = 18;
    for (const auto [w, h] : {std::pair{2560.0F, 1440.0F}, std::pair{1920.0F, 1080.0F}, std::pair{864.0F, 1536.0F}}) {
      const auto layout = greeter::resolveGreeterLayout(config, w, h, 468, false, "DP-1", "monitor-id");
      check(layout, w, h, true);
      const auto& rect = layout[Id::Keyboard];
      const float margin = layout.narrow ? 24 : 48;
      require(rect.visible, "explicitly placed keyboard disappeared");
      require(
          rect.x == std::round(w - margin - 148 - 208) && rect.y == std::round(h - margin - 36 + *keyboard.y),
          "explicit keyboard moved away from its saved anchor and offsets"
      );
      require(
          greeter::rectanglesOverlap(rect, layout[Id::Appearance]),
          "footer fixture no longer exercises overlapping control boxes"
      );
    }
    for (unsigned i = 1; i < 6; i++) {
      config.components[i].anchor = "center";
      config.components[i].x = 0;
      config.components[i].y = 0;
    }
    const auto centered = greeter::resolveGreeterLayout(config, 2560, 1440, 468, false, "DP-1", "monitor-id");
    for (unsigned i = 1; i < 6; i++) {
      const auto& rect = centered.components[i];
      require(
          rect.visible && rect.x + rect.width / 2 == 1280 && rect.y + rect.height / 2 == 720,
          "explicitly overlapping components moved or disappeared"
      );
    }
  }
  void checkFirmwareSupport(const std::filesystem::path& directory) {
    const auto path = directory / "efivar";
    require(!power::firmwareSetupSupported(path.c_str()), "missing EFI variable exposed firmware setup");
    unsigned char contents[12]{};
    contents[0] = 1;
    contents[5] = 1;
    const auto write = [&](std::streamsize size) {
      std::ofstream(path, std::ios::binary).write(reinterpret_cast<const char*>(contents), size);
    };
    write(sizeof(contents));
    require(!power::firmwareSetupSupported(path.c_str()), "wrong EFI bit exposed firmware setup");
    contents[4] = 1;
    write(5);
    require(!power::firmwareSetupSupported(path.c_str()), "short EFI variable exposed firmware setup");
    write(sizeof(contents));
    require(power::firmwareSetupSupported(path.c_str()), "EFI firmware setup support was missed");
  }
  void checkStackedLayout() {
    using namespace greeter;
    GreeterLayoutConfig config;
    config.loginPresentation = LoginPresentation::Stacked;
    config.powerPresentation = PowerPresentation::Buttons;
    config.components[1].anchor = "top-center";
    for (const auto [w, h] : {std::pair{1280.0F, 800.0F}, std::pair{320.0F, 520.0F}}) {
      const auto layout = resolveGreeterLayout(config, w, h, 144, false, "", "", 140);
      const auto panel = layout[GreeterComponent::Login];
      const auto power = layout[GreeterComponent::Power];
      require(power.x + power.width == w - 16 && power.y == h - 52, "power and picker footer margins differ");
      require(layout[GreeterComponent::Appearance].y == power.y, "appearance did not align to power");
      if (w == 320)
        require(panel.y + panel.height < power.y, "stacked feedback overlaps the narrow footer");
      for (bool showSubmit : {true, false}) {
        const auto parts = placeStackedLogin(panel, showSubmit);
        require(
            parts.input.x + parts.input.width / 2 == parts.name.x + parts.name.width / 2,
            "the arrow shifted the input away from the name centre"
        );
        require(
            parts.submit.visible == showSubmit && parts.submit.x + parts.submit.width <= w,
            "submit geometry does not fit the output"
        );
        require(
            parts.avatar.y > h / 2 && parts.input.y + parts.input.height < h - 52,
            "stacked login did not fit above the footer"
        );
      }
      const auto group = layout[GreeterComponent::Clock];
      const auto date = placeClockLine(group, 80, 24, 92, true, ClockArrangement::DateFirst);
      const auto time = placeClockLine(group, 200, 92, 24, false, ClockArrangement::DateFirst);
      require(
          time.y - date.y - date.height == 20 && time.x + time.width / 2 == date.x + date.width / 2,
          "date-first clock did not centre and separate the lines"
      );
      require(group.y + time.y + time.height <= panel.y, "clock overlapped the login");
    }
    const auto defaults = resolveGreeterLayout({}, 1280, 800, 468, false, "", "");
    require(
        defaults[GreeterComponent::Login].x == 783 && defaults[GreeterComponent::Power].width == 88,
        "default card or power menu geometry changed"
    );
  }
  void checkTransforms() {
    using Id = greeter::GreeterComponent;
    for (const auto [w, h] :
         {std::pair{2560.0F, 1440.0F}, std::pair{1280.0F, 720.0F}, std::pair{320.0F, 520.0F},
          std::pair{720.0F, 1280.0F}}) {
      for (const auto angle : {0.0, 0.3, std::numbers::pi / 2, -std::numbers::pi}) {
        for (const auto scale : {0.5, 1.0, 4.0}) {
          for (const bool flipX : {false, true}) {
            for (const bool flipY : {false, true}) {
              greeter::GreeterLayoutConfig config;
              for (auto& part : config.components) {
                part.rotation = angle;
                part.scale = scale;
                part.flipX = flipX;
                part.flipY = flipY;
              }
              const auto layout = greeter::resolveGreeterLayout(config, w, h, 468, false, "DP-1", "monitor-id");
              check(layout, w, h);
              const auto& rect = layout[Id::Login];
              const auto& transform = layout.transforms[0];
              Node root;
              Node& reference = *root.addChild(std::make_unique<Node>());
              reference.setPosition(rect.x, rect.y);
              reference.setSize(rect.width, rect.height);
              reference.setRotation(transform.rotation);
              reference.setScale(transform.scale * (flipX ? -1.0F : 1.0F), transform.scale * (flipY ? -1.0F : 1.0F));
              float left, top, right, bottom;
              Node::transformedBounds(&reference, left, top, right, bottom);
              const auto bounds = layout.bounds(Id::Login);
              require(
                  std::abs(left - bounds.x) < 0.01F
                      && std::abs(top - bounds.y) < 0.01F
                      && std::abs(right - bounds.x - bounds.width) < 0.01F
                      && std::abs(bottom - bounds.y - bounds.height) < 0.01F,
                  "collision bounds differ from scene transform"
              );
              auto local = std::make_unique<Node>();
              local->setPosition(24, 90);
              local->setSize(rect.width - 48, 40);
              auto* expected = reference.addChild(std::move(local));
              // Match the small-view root scale used by the surface.
              root.setScale(0.5F);
              auto actual = std::make_unique<InputArea>();
              actual->setFocusable(true);
              actual->setPosition(rect.x + 24, rect.y + 90);
              actual->setSize(rect.width - 48, 40);
              auto* area = actual.get();
              greeter::applyComponentTransform(*area, rect, transform);
              root.addChild(std::move(actual));
              // Compare against a real parent/child transform at several control points.
              for (const auto [px, py] :
                   {std::pair{0.0F, 0.0F}, std::pair{area->width(), area->height()},
                    std::pair{area->width() / 2, area->height() / 2}}) {
                float ex, ey, ax, ay;
                Node::mapToScene(expected, px, py, ex, ey);
                Node::mapToScene(area, px, py, ax, ay);
                require(
                    std::abs(ex - ax) < 0.01F && std::abs(ey - ay) < 0.01F,
                    "component children do not share a transform center"
                );
              }
              InputDispatcher input;
              input.setSceneRoot(&root);
              float x, y;
              Node::mapToScene(area, area->width() / 2, area->height() / 2, x, y);
              require(input.inputAreaAt(x, y) == area, "transformed control missed pointer input");
              require(
                  input.cycleTabFocus(false) && input.focusedArea() == area, "transformed control lost keyboard focus"
              );
              greeter::applyComponentTransform(*area, rect, {});
              require(
                  area->scaleX() == 1
                      && area->scaleY() == 1
                      && area->rotation() == 0
                      && std::abs(area->translateX()) < 0.001F
                      && std::abs(area->translateY()) < 0.001F,
                  "removing transform retained scene state"
              );
            }
          }
        }
      }
    }
  }
} // namespace
int main() {
  std::filesystem::path directory;
  try {
    checkTransforms();
    checkStackedLayout();
    checkExplicitPlacements();
    greeter::GreeterLayoutConfig defaults;
    const greeter::LayoutRect bottomTrigger{1150, 650, 88, 36, true};
    auto popup = greeter::placeGreeterPopup(bottomTrigger, 280, 260, 1280, 720, true);
    require(
        popup.x + popup.width == bottomTrigger.x + bottomTrigger.width, "popup detached horizontally from its trigger"
    );
    require(popup.y + popup.height == bottomTrigger.y - 10, "footer popup did not open above trigger");
    const greeter::LayoutRect topTrigger{1150, 30, 88, 36, true};
    popup = greeter::placeGreeterPopup(topTrigger, 280, 260, 1280, 720, true);
    require(popup.y == topTrigger.y + topTrigger.height + 10, "popup did not flip below top trigger");
    popup = greeter::placeGreeterPopup({0, 0, 88, 36, true}, 5000, 5000, 320, 520, false);
    require(
        popup.x >= 12 && popup.y >= 12 && popup.x + popup.width <= 308 && popup.y + popup.height <= 508,
        "oversized popup escaped viewport padding"
    );
    for (auto [w, h] : {std::pair{1706.F, 960.F}, {1280.F, 720.F}, {720.F, 1280.F}, {640.F, 520.F}, {320.F, 520.F}}) {
      for (bool minimal : {false, true}) {
        auto layout = greeter::resolveGreeterLayout(defaults, w, h, minimal ? 270 : 468, minimal, "DP-1", "monitor-id");
        check(layout, w, h);
        if (w > 1000)
          require(layout.components[0].x > w / 2, "wide card lost its right anchor");
      }
    }
    auto settings = defaults;
    settings.components[0].visible = false;
    settings.components[0].output = "missing";
    settings.components[0].x = 8192;
    settings.components[0].y = -8192;
    settings.components[0].width = 1600;
    for (unsigned i = 1; i < 6; i++) {
      settings.components[i].anchor = "center";
      settings.components[i].width = 1600;
    }
    auto overlap = greeter::resolveGreeterLayout(settings, 1280, 720, 468, false, "DP-1", "monitor-id");
    check(overlap, 1280, 720, true);
    settings = defaults;
    settings.components[1].output = "missing";
    require(
        !greeter::resolveGreeterLayout(settings, 1706, 960, 468, false, "DP-1", "monitor-id").components[1].visible,
        "missing output matched clock"
    );
    settings.components[1].output = "monitor-id";
    require(
        greeter::resolveGreeterLayout(settings, 1706, 960, 468, false, "DP-1", "monitor-id").components[1].visible,
        "stable output identity did not match"
    );
    greeter::GreeterPreferences legacy;
    legacy.hideLogo = true;
    legacy.clockPosition = "top-right";
    legacy.powerButtonsPosition = "hidden";
    legacy.schemeSelectorPosition = "top-left";
    auto effective = greeter::effectiveGreeterLayout(legacy);
    require(
        effective.components[1].anchor == "top-right"
            && effective.components[2].visible == false
            && effective.components[3].visible == false
            && effective.components[4].anchor == "top-left",
        "legacy mapping changed"
    );
    legacy.layout.components[1].anchor = "bottom-left";
    legacy.layout.components[2].visible = true;
    legacy.layout.components[3].visible = true;
    effective = greeter::effectiveGreeterLayout(legacy);
    require(
        effective.components[1].anchor == "bottom-left"
            && effective.components[2].visible == true
            && effective.components[3].visible == true,
        "explicit fields lost to legacy settings"
    );
    char pattern[] = "/tmp/noctalia-layout-XXXXXX";
    const char* created = ::mkdtemp(pattern);
    require(created, "mkdtemp failed");
    directory = created;
    checkFirmwareSupport(directory);
    const auto path = directory / "greeter.toml";
    std::ofstream(path) << R"([layout]
login_mode = "full"
[layout.login]
visible = false
output = "missing"
anchor = "center-left"
x = 9000
width = nan
[layout.clock]
anchor = "invalid"
y = -32
visible = false
[layout.unknown]
visible = true
)";
    greeter::config::clearConfigDiagnostics();
    auto config = greeter::config::loadConfig(path);
    require(config.layout->loginPresentation == greeter::LoginPresentation::Full, "login mode was lost");
    require(
        !config.layout->components[0].visible
            && !config.layout->components[0].output
            && !config.layout->components[0].x
            && !config.layout->components[0].width,
        "invalid login settings survived validation"
    );
    require(config.layout->components[0].anchor == "center-left", "valid sibling setting lost");
    require(
        config.layout->components[1].visible == false
            && config.layout->components[1].y == -32
            && !config.layout->components[1].anchor,
        "partial component fallback failed"
    );
    require(greeter::config::configDiagnostics().size() == 6, "layout diagnostics missing");
    const auto invalidSize = std::filesystem::file_size(path);
    require(!greeter::config::writeConfig(path, config), "writer replaced invalid layout source");
    require(std::filesystem::file_size(path) == invalidSize, "refused write changed invalid file");
    std::filesystem::remove(path);
    require(!greeter::config::writeConfig(path, config), "writer accepted stale invalid layout");
    config.layoutValid = true; // Explicitly retain valid siblings in a new, repaired fixture.
    require(greeter::config::writeConfig(path, config), "round trip write failed");
    auto restored = greeter::config::loadConfig(path);
    require(
        restored.layout->components[1].visible == false
            && restored.layout->components[0].anchor == "center-left"
            && restored.layout->loginPresentation == greeter::LoginPresentation::Full,
        "layout round trip changed settings"
    );
    ::setenv("NOCTALIA_GREETER_STATE_DIR", directory.c_str(), 1);
    std::ofstream(directory / "sync.toml") << "[layout.clock]\nvisible=true\n[appearance]\nscheme='Noctalia'\n";
    auto prefs = greeter::loadGreeterPreferences();
    require(prefs.layout.components[1].visible == false, "mutable layout overrode administrator setting");
    const auto before = std::filesystem::file_size(path);
    require(greeter::saveGreeterPreferences(prefs), "preference save failed");
    require(
        std::filesystem::file_size(path) == before
            && greeter::config::loadConfig(path).layout->components[1].visible == false,
        "UI preference save rewrote administrator layout"
    );
    std::filesystem::create_directories(directory / "data/wayland-sessions");
    std::ofstream(directory / "data/wayland-sessions/sample.desktop")
        << "[Desktop Entry]\nName=Layout Test Session\nExec=/bin/true\nType=Application\n"
           "[Desktop Action Other]\nName=Other\nExec=/bin/false\nHidden=true\nNoDisplay=true\n";
    ::setenv("XDG_DATA_DIRS", (directory / "data").c_str(), 1);
    std::ofstream(path) << "[user]\ndefault='layout-test-account'\n";
    std::ofstream(directory / "sync.toml") << "[session]\nlast='Layout Test Session'\n";
    GreeterModel remembered;
    remembered.initialize();
    require(!remembered.hasConfiguredDefaults(), "remembered session incorrectly enabled minimal login");
    std::ofstream(path) << "[user]\ndefault='layout-test-account'\n[session]\ndefault='Layout Test Session'\n";
    GreeterModel configured;
    configured.initialize();
    require(configured.hasConfiguredDefaults(), "resolved defaults did not enable minimal login");
    require(
        configured.sessions()[configured.state().selectedSession].command == "/bin/true",
        "action group changed configured session command"
    );
    std::ofstream(path) << "[user]\ndefault='layout-test-account'\n[session]\ndefault='sample'\n";
    GreeterModel desktopId;
    desktopId.initialize();
    require(desktopId.hasConfiguredDefaults(), "desktop ID default did not enable minimal login");
    greeter::setCliDefaultSession("sample");
    std::ofstream(path) << "[user]\ndefault='layout-test-account'\n[session]\ndefault='Missing Session'\n";
    GreeterModel cli;
    cli.initialize();
    require(cli.hasConfiguredDefaults(), "CLI session default did not override missing configured session");
    greeter::setCliDefaultSession(std::nullopt);
    std::ofstream(path) << "[user]\ndefault='layout-test-account'\n[session]\ndefault='Missing Session'\n";
    GreeterModel missing;
    missing.initialize();
    require(!missing.hasConfiguredDefaults(), "missing default session did not restore full login");
    std::ofstream(path) << "[layout.login]\nwidth=500\n[layout.outputs.DP-2.login]\ny=12\n";
    std::ofstream(directory / "sync.toml") << "[layout.login]\nanchor='center'\nx=10\n[layout.outputs.DP-1.login]\nx="
                                              "99\nwidth=400\n[layout.outputs.DP-2]\nlogin_mode='minimal'\n";
    greeter::GreeterPreferences clockPrefs;
    greeter::WidgetInstance scopedClock;
    scopedClock.id = "greeter-default-clock-0123456789abcdef0123456789abcdef";
    scopedClock.type = "clock";
    scopedClock.output = "DP-1";
    clockPrefs.widgets = greeter::WidgetCollection{std::vector{scopedClock}};
    clockPrefs.defaultClockOverrides.emplace();
    clockPrefs.defaultClockOverrides->placement.visible = true;
    const auto localClocks = greeter::resolveGreeterWidgetProfile(clockPrefs, "DP-1");
    require(
        localClocks.instances.size() == 2 && localClocks.instances[0].id == greeter::kDefaultTimeWidget,
        "output clock lost its default identity or duplicated the administrator-required clock"
    );
    const auto scopedPrefs = greeter::loadGreeterPreferences();
    const auto firstOutput = greeter::effectiveGreeterLayout(scopedPrefs, "DP-1");
    const auto secondOutput = greeter::effectiveGreeterLayout(scopedPrefs, "DP-2");
    require(
        firstOutput.components[0].x == 99 && firstOutput.components[0].width == 500,
        "scoped Sync/admin precedence failed"
    );
    require(
        secondOutput.components[0].x == 10 && secondOutput.components[0].y == 12,
        "output layouts leaked between monitors"
    );
    require(secondOutput.loginPresentation == greeter::LoginPresentation::Minimal, "per-output login mode lost");
    const auto disconnected = greeter::effectiveGreeterLayout(scopedPrefs, "other");
    require(disconnected.components[0].x == 10, "unmatched output inherited another monitor's layout");
    auto scopedFile = greeter::config::loadConfig(path);
    require(greeter::config::writeConfig(path, scopedFile), "scoped layout round trip failed");
    require(
        greeter::config::loadConfig(path).layout->outputs.at("DP-2").components[0].y == 12,
        "scoped layout lost on write"
    );
    using namespace greeter;
    std::ofstream(path) << "[layout]\nlogin_mode='stacked'\nclock_order='date-first'\npower_mode='buttons'\nshow_"
                           "battery=true\nshow_wifi=true\n";
    auto modesFile = config::loadConfig(path);
    require(modesFile.layoutValid && modesFile.layout.has_value(), "presentation keys did not parse");
    require(config::writeConfig(path, modesFile), "presentation write failed");
    auto modes = config::loadConfig(path).layout;
    require(
        modes
            && modes->loginPresentation == LoginPresentation::Stacked
            && modes->clockArrangement == ClockArrangement::DateFirst
            && modes->powerPresentation == PowerPresentation::Buttons
            && modes->showBattery == true
            && modes->showWifi == true,
        "layout presentation keys lost on write"
    );
    auto syncPath = directory / "sync.toml";
    std::filesystem::copy_file(path, syncPath, std::filesystem::copy_options::overwrite_existing);
    std::ofstream(path) << "[layout]\npower_mode='menu'\nshow_wifi=false\n";
    auto modesPrefs = loadGreeterPreferences();
    require(
        modesPrefs.layout.powerPresentation == PowerPresentation::Menu
            && modesPrefs.layout.clockArrangement == ClockArrangement::DateFirst
            && modesPrefs.layout.showWifi == false
            && saveGreeterPreferences(modesPrefs),
        "layout presentation precedence or preference save failed"
    );
    require(
        config::loadSync(syncPath).layout->powerPresentation == PowerPresentation::Buttons,
        "preference save removed synced power presentation"
    );
    std::ofstream(path) << "[layout]\nlogin_mode='invalid'\nclock_order=true\npower_mode=1\nshow_battery='true'\n";
    const auto invalid = config::loadConfig(path);
    require(
        !invalid.layoutValid
            && !invalid.layout->loginPresentation
            && !invalid.layout->clockArrangement
            && !invalid.layout->powerPresentation
            && !invalid.layout->showBattery,
        "invalid layout presentation keys were accepted"
    );
    std::filesystem::remove_all(directory);
    std::puts("layout: bounds, overlap, output matching, invalid-field fallback, round trip and precedence passed");
    return 0;
  } catch (const std::exception& error) {
    std::fprintf(stderr, "layout: %s\n", error.what());
    if (!directory.empty())
      std::filesystem::remove_all(directory);
    return 1;
  }
}
