#include "greeter/greeter_config_store.h"
#include "greeter/greeter_preferences.h"
#include "greeter/greeter_surface.h"
#include "greeter/greeter_window.h"
#include "greeter/library_runtime.h"
#include "greeter/resources.h"
#include "greeter/ui/greeter_components.h"
#include "render/gl_shared_context.h"
#include "render/render_context.h"
#include "render/scene/glyph_node.h"
#include "render/scene/input_area.h"
#include "render/text/glyph_registry.h"
#include "ui/controls/box.h"
#include "ui/controls/button.h"
#include "ui/controls/context_menu.h"
#include "ui/controls/glyph.h"
#include "ui/controls/input.h"
#include "ui/controls/label.h"
#include "ui/controls/scrollbar.h"
#include "wayland/wayland_client.h"

#include <EGL/egl.h>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <fcntl.h>
#include <fstream>
#include <functional>
#include <linux/input-event-codes.h>
#include <poll.h>
#include <stdexcept>
#include <vector>
#include <wayland-client.h>
#include <xkbcommon/xkbcommon-keysyms.h>

namespace {

  using namespace std::chrono_literals;

  std::size_t swaps = 0;
  bool frameCallbackPending = false;
  bool swappedWithoutCallback = false;

  class ConfigurableGreeterWindow : public GreeterWindow {
  public:
    using GreeterWindow::GreeterWindow;
    using Surface::onConfigure;
  };

  // Observe the real window callback without replacing its frame handling.
  const wl_callback_listener kFrameListener = {
      .done = [](void* data, wl_callback* callback, std::uint32_t time) {
        frameCallbackPending = false;
        GreeterWindow::handleFrameDone(data, callback, time);
      },
  };

  void require(bool condition, const char* message) {
    if (!condition) {
      throw std::runtime_error(message);
    }
  }

  bool dispatchUntil(WaylandClient& client, std::chrono::milliseconds timeout, const std::function<bool()>& done) {
    wl_display* display = client.display();
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (true) {
      drainGreeterUiWork();
      require(wl_display_dispatch_pending(display) >= 0, "dispatch_pending failed");
      drainGreeterUiWork();
      require(!swappedWithoutCallback, "a frame callback was requested after the EGL swap/commit");
      if (done()) {
        return true;
      }
      const auto remaining = std::chrono::ceil<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now());
      if (remaining <= 0ms) {
        return false;
      }
      if (wl_display_prepare_read(display) != 0) {
        continue;
      }
      if (client.flush() < 0) {
        wl_display_cancel_read(display);
        throw std::runtime_error("Wayland flush failed");
      }
      pollfd fd{.fd = wl_display_get_fd(display), .events = POLLIN, .revents = 0};
      const int uiTimeout = greeterUiPollTimeoutMs();
      const int timeoutMs = uiTimeout < 0 ? static_cast<int>(remaining.count())
                                          : std::min(static_cast<int>(remaining.count()), uiTimeout);
      const int result = poll(&fd, 1, timeoutMs);
      if (result > 0 && (fd.revents & POLLIN) != 0) {
        require(wl_display_read_events(display) >= 0, "Wayland read failed");
      } else {
        wl_display_cancel_read(display);
        require(result >= 0 || errno == EINTR, "Wayland poll failed");
        require((fd.revents & (POLLERR | POLLHUP | POLLNVAL)) == 0, "Wayland connection closed");
      }
    }
  }

  void dispatchFor(WaylandClient& client, std::chrono::milliseconds duration) {
    (void)dispatchUntil(client, duration, []() { return false; });
  }

  void requireIdle(WaylandClient& client, GreeterWindow& window) {
    // Drain the callback for the last painted frame before checking for idle.
    dispatchFor(client, 100ms);
    const auto before = swaps;
    window.renderNow();
    dispatchFor(client, 100ms);
    require(swaps == before, "an idle window kept swapping buffers");
  }

  void testAccountSwitchLayout(GreeterWindow& window, GreeterSurface& surface, GreeterModel& model) {
    window.requestLayout();
    Input* password = nullptr;
    Button* submit = nullptr;
    Box* panel = nullptr;
    for (const auto& child : surface.sceneRoot()->children()) {
      if (!child->visible())
        continue;
      if (auto* input = dynamic_cast<Input*>(child.get()))
        password = input;
      if (auto* button = dynamic_cast<Button*>(child.get()); button && button->label()->text() == "Sign in")
        submit = button;
      if (auto* box = dynamic_cast<Box*>(child.get()); box && (!panel || box->height() > panel->height()))
        panel = box;
    }
    require(password && submit && panel, "account switch controls missing");
    const auto geometry = [&] {
      return std::array<float, 12>{panel->x(),    panel->y(),    panel->width(),    panel->height(),
                                   password->x(), password->y(), password->width(), password->height(),
                                   submit->x(),   submit->y(),   submit->width(),   submit->height()};
    };
    const auto original = geometry();
    const auto username = model.state().username;
    surface.onKeyEvent(XKB_KEY_Escape, 0, 0, true, false);
    require(!model.state().passwordVisible, "escape did not open account selection");
    require(geometry() == original, "card moved or resized when entering account selection");
    require(
        password->visible() && !password->enabled(), "account selection did not reserve a disabled credential field"
    );
    surface.onKeyEvent(XKB_KEY_Down, 0, 0, true, false);
    require(geometry() == original, "opening account search moved the card");
    surface.onKeyEvent(XKB_KEY_Down, 0, 0, true, false);
    surface.onKeyEvent(XKB_KEY_Return, 0, 0, true, false);
    require(
        model.state().passwordVisible && model.state().username != username, "search did not switch to another account"
    );
    require(geometry() == original, "selecting another account moved or resized the card");
    require(
        password->enabled() && password->value().empty(), "switched account did not restore a clean credential field"
    );
    const auto selected = model.state().username;
    password->setValue("dismiss-test");
    InputArea* account = nullptr;
    for (const auto& child : surface.sceneRoot()->children())
      if (auto* area = dynamic_cast<InputArea*>(child.get()); area
          && area->visible()
          && area->width() == password->width()
          && area->height() > 40
          && area->y() < password->y())
        account = area;
    require(account, "account dropdown anchor missing");
    const auto open = [&] {
      const float x = account->x() + 8, y = account->y() + 8;
      surface.onPointerMotion(x, y);
      surface.onPointerEvent(x, y, BTN_LEFT, true);
      surface.onPointerEvent(x, y, BTN_LEFT, false);
      require(
          model.state().passwordVisible && model.state().username == selected,
          "opening dropdown changed the selected account"
      );
    };
    open();
    surface.onPointerMotion(12, 12);
    surface.onPointerEvent(12, 12, BTN_LEFT, true);
    surface.onPointerEvent(12, 12, BTN_LEFT, false);
    require(
        model.state().passwordVisible && model.state().username == selected && password->value() == "dismiss-test",
        "outside dismissal reset the selected login"
    );
    require(password->inputArea()->focused(), "outside dismissal did not restore credential focus");
    const auto repeatedBlankClicks = [&](InputArea* expected) {
      for (unsigned click = 0; click < 5; click++) {
        // Match Greeter::setupInputCallbacks: every pointer event updates the active view.
        surface.setKeyboardOwner(true);
        surface.onPointerMotion(12, 12);
        require(expected->focused(), "background motion changed keyboard focus");
        surface.setKeyboardOwner(true);
        surface.onPointerEvent(12, 12, BTN_LEFT, true);
        require(expected->focused(), "background press cleared keyboard focus");
        surface.setKeyboardOwner(true);
        surface.onPointerEvent(12, 12, BTN_LEFT, false);
        require(expected->focused(), "background release changed keyboard focus");
      }
    };
    repeatedBlankClicks(password->inputArea());
    open();
    surface.onKeyEvent(XKB_KEY_Escape, 0, 0, true, false);
    require(
        model.state().passwordVisible
            && model.state().username == selected
            && password->value() == "dismiss-test"
            && password->inputArea()->focused(),
        "escape dismissal reset the selected login or focus"
    );
    // Also cover dismissal before a password step, where the account row owns focus.
    surface.onKeyEvent(XKB_KEY_Escape, 0, 0, true, false);
    require(!model.state().passwordVisible && account->focused(), "account picker did not receive keyboard focus");
    const float ax = account->x() + 8, ay = account->y() + 8;
    surface.onPointerMotion(ax, ay);
    surface.onPointerEvent(ax, ay, BTN_LEFT, true);
    surface.onPointerEvent(ax, ay, BTN_LEFT, false);
    surface.onPointerMotion(12, 12);
    surface.onPointerEvent(12, 12, BTN_LEFT, true);
    surface.onPointerEvent(12, 12, BTN_LEFT, false);
    require(account->focused(), "picker dismissal did not restore account-row focus");
    repeatedBlankClicks(account);
    surface.onKeyEvent(XKB_KEY_Return, 0, 0, true, false);
    require(
        model.state().passwordVisible && password->inputArea()->focused(),
        "account selection did not restore credential focus"
    );
    password->setValue("");
    std::puts("layout: account selection/search/switch preserve card and credential positions");
  }

  void testPowerButtonClicks(WaylandClient& client, GreeterWindow& window, GreeterSurface& surface) {
    window.requestLayout();
    Input* password = nullptr;
    Button* power = nullptr;
    for (const auto& child : surface.sceneRoot()->children()) {
      if (auto* input = dynamic_cast<Input*>(child.get()); input && input->visible())
        password = input;
      if (auto* button = dynamic_cast<Button*>(child.get());
          button && button->visible() && button->label()->text() == "Power")
        power = button;
    }
    require(password && power, "password and power entry were not visible");
    surface.onPointerEvent(password->x() + 8, password->y() + 8, BTN_LEFT, true);
    surface.onPointerEvent(password->x() + 8, password->y() + 8, BTN_LEFT, false);
    dispatchFor(client, 100ms);
    const float x = power->x() + power->width() / 2, y = power->y() + power->height() / 2;
    surface.onPointerMotion(x, y);
    dispatchFor(client, 100ms);
    const auto before = swaps;
    surface.onPointerEvent(x, y, BTN_LEFT, true);
    require(dispatchUntil(client, 5s, [&] { return swaps > before; }), "password blur did not paint before release");
    surface.onPointerEvent(x, y, BTN_LEFT, false);
    dispatchFor(client, 100ms);
    Button* restart = nullptr;
    for (const auto& child : surface.sceneRoot()->children())
      if (auto* b = dynamic_cast<Button*>(child.get()); b && b->visible() && b->label()->text() == "Restart")
        restart = b;
    require(restart, "first power click after password focus did not open the menu");
    surface.onKeyEvent(XKB_KEY_a, 'a', 0, true, false);
    require(password->value().empty(), "power menu leaked typing into the credential field");
    const float rx = restart->x() + restart->width() / 2, ry = restart->y() + restart->height() / 2;
    surface.onPointerMotion(rx, ry);
    surface.onPointerEvent(rx, ry, BTN_LEFT, true);
    surface.onPointerEvent(rx, ry, BTN_LEFT, false);
    dispatchFor(client, 100ms);
    const char* powerLog = std::getenv("NOCTALIA_GREETER_TEST_POWER_LOG");
    require(powerLog, "safe power-command fixture missing");
    std::ifstream marker(powerLog);
    std::string command;
    std::getline(marker, command);
    require(command == "reboot", "power selection did not execute its command directly");
    std::getline(marker, command);
    require(command.empty(), "power selection executed more than once");
    require(!restart->visible(), "power popup did not close after action selection");
    require(password->inputArea()->focused(), "power action did not restore credential focus");
    surface.onPointerMotion(x, y);
    surface.onPointerEvent(x, y, BTN_LEFT, true);
    surface.onPointerEvent(x, y, BTN_LEFT, false);
    surface.onKeyEvent(XKB_KEY_Escape, 0, 0, true, false);
    // The same menu must be reachable without a pointer, with a deliberate return target.
    require(power->inputArea()->focused(), "closing power menu did not restore entry focus");
    surface.onKeyEvent(XKB_KEY_Return, 0, 0, true, false);
    require(restart->visible(), "keyboard activation did not reopen power menu");
    for (const auto& child : surface.sceneRoot()->children())
      if (auto* b = dynamic_cast<Button*>(child.get()); b && b->label()->text() == "Cancel")
        require(!b->visible(), "main power menu still contains Cancel");
    surface.onKeyEvent(XKB_KEY_Escape, 0, 0, true, false);
    // Pointer dismissal returns to credentials and must not leave the footer active.
    surface.onKeyEvent(XKB_KEY_Return, 0, 0, true, false);
    surface.onPointerEvent(10, 10, BTN_LEFT, true);
    surface.onPointerEvent(10, 10, BTN_LEFT, false);
    require(!restart->visible(), "outside click did not dismiss power menu");
    require(!power->inputArea()->focused() && !power->hovered(), "outside click left Power highlighted");
    require(password->inputArea()->focused(), "outside click did not restore credential focus");
    std::puts("pointer: power opens on first click, executes once directly and clears highlight on dismissal");
  }

  void testPowerMenuResize(WaylandClient& client, ConfigurableGreeterWindow& window, GreeterSurface& surface) {
    // Open with the pointer after the prior test returned to the password field.
    for (const auto& child : surface.sceneRoot()->children())
      if (auto* button = dynamic_cast<Button*>(child.get());
          button && button->visible() && button->label()->text() == "Power") {
        const float x = button->x() + button->width() / 2, y = button->y() + button->height() / 2;
        surface.onPointerEvent(x, y, BTN_LEFT, true);
        surface.onPointerEvent(x, y, BTN_LEFT, false);
      }
    const auto check = [&](float width, float height) {
      Box* panel = nullptr;
      for (const auto& child : surface.sceneRoot()->children())
        if (auto* box = dynamic_cast<Box*>(child.get()); box && box->visible() && box->zIndex() == 100)
          panel = box;
      require(panel, "power menu disappeared during resize");
      float l, t, r, b;
      Node::transformedBounds(surface.sceneRoot(), l, t, r, b);
      require(
          std::abs(l) < 1 && std::abs(t) < 1 && std::abs(r - width) < 1 && std::abs(b - height) < 1,
          "configure resized the buffer without relaying out the scene"
      );
      Node::transformedBounds(panel, l, t, r, b);
      require(l >= 0 && t >= 0 && r <= width + 1 && b <= height + 1, "resized power menu escaped the window");
      if (width >= 1000 && height >= 600) {
        for (const auto& child : surface.sceneRoot()->children()) {
          auto* trigger = dynamic_cast<Button*>(child.get());
          if (!trigger || !trigger->visible() || trigger->label()->text() != "Power")
            continue;
          float tl, tt, tr, tb;
          Node::transformedBounds(trigger, tl, tt, tr, tb);
          require(std::abs(r - tr) < 1 && std::abs(b - (tt - 10)) < 1, "power popup is not attached above its trigger");
        }
      }
      for (const auto& child : surface.sceneRoot()->children()) {
        auto* button = dynamic_cast<Button*>(child.get());
        if (!button || !button->visible() || button->zIndex() != 102)
          continue;
        float bl, bt, br, bb;
        Node::transformedBounds(button, bl, bt, br, bb);
        require(bl >= l && bt >= t && br <= r + 1 && bb <= b + 1, "resized power action escaped its panel");
      }
      return panel->height();
    };
    for (auto [width, height] : {std::pair{640U, 360U}, {320U, 480U}, {344U, 285U}, {1280U, 720U}}) {
      const auto before = swaps;
      // Exercise the production configure path; no manual requestLayout can mask a missing callback.
      window.onConfigure(width, height);
      require(dispatchUntil(client, 5s, [&] { return swaps > before; }), "resize did not paint");
      check(static_cast<float>(width), static_cast<float>(height));
    }
    check(1280, 720);
    Button* restart = nullptr;
    for (const auto& child : surface.sceneRoot()->children())
      if (auto* button = dynamic_cast<Button*>(child.get());
          button && button->visible() && button->label()->text() == "Restart")
        restart = button;
    require(restart, "restart entry missing after resize");
    surface.onKeyEvent(XKB_KEY_Escape, 0, 0, true, false);
    surface.onKeyEvent(XKB_KEY_Return, 0, 0, true, false);
    surface.onKeyEvent(XKB_KEY_Down, 0, 0, true, false);
    require(restart->inputArea()->focused(), "power menu keyboard navigation did not focus restart");
    surface.onKeyEvent(XKB_KEY_Escape, 0, 0, true, false);
    std::puts("resize: power menu follows window configure bounds");
  }

  void testPointerRemoval() {
    Node root;
    root.setSize(100.0f, 100.0f);
    auto menu = std::make_unique<Node>();
    menu->setSize(50.0f, 50.0f);
    auto row = std::make_unique<InputArea>();
    row->setSize(50.0f, 50.0f);
    unsigned leaves = 0;
    unsigned clicks = 0;
    row->setOnLeave([&]() { ++leaves; });
    row->setOnClick([&](const InputArea::PointerData&) { ++clicks; });
    auto* area = static_cast<InputArea*>(menu->addChild(std::move(row)));
    Node* subtree = root.addChild(std::move(menu));
    InputDispatcher dispatcher;
    dispatcher.setSceneRoot(&root);
    dispatcher.pointerEnter(10.0f, 10.0f, 0);
    dispatcher.pointerButton(10.0f, 10.0f, BTN_LEFT, true, 0, 0, false);

    require(area->pressed() && area->hovered(), "unrelated cleanup cleared pointer state");
    auto detached = root.removeChild(subtree);
    dispatcher.pointerMotion(10.0f, 10.0f, 0);
    require(!area->pressed() && !area->hovered(), "removed subtree retained hover or capture");
    require(leaves == 1, "removed hovered area did not receive exactly one leave event");
    detached.reset();
    dispatcher.pointerMotion(10.0f, 10.0f, 0);
    dispatcher.pointerButton(10.0f, 10.0f, BTN_LEFT, false, 0, 0, false);
    require(clicks == 0, "release activated a removed menu row");
  }

  void testMenuScrollbar(WaylandClient& client, GreeterSurface& surface, GreeterModel& model) {
    surface.onKeyEvent(XKB_KEY_F7, 0, 0, true, false);
    dispatchFor(client, 100ms);
    Box* panel = nullptr;
    Button* anchor = nullptr;
    for (const auto& child : surface.sceneRoot()->children()) {
      if (auto* box = dynamic_cast<Box*>(child.get()); box && box->visible() && box->zIndex() == 60)
        panel = box;
      if (auto* button = dynamic_cast<Button*>(child.get());
          button && button->visible() && button->label()->text() == "Appearance")
        anchor = button;
    }
    require(panel && anchor, "appearance popup or trigger missing");
    require(
        std::abs(panel->x() + panel->width() - anchor->x() - anchor->width()) < 1
            && std::abs(panel->y() + panel->height() - (anchor->y() - 10)) < 1,
        "appearance popup is not attached above its trigger"
    );
    Scrollbar* scrollbar = nullptr;
    for (const auto& child : surface.sceneRoot()->children()) {
      if (auto* bar = dynamic_cast<Scrollbar*>(child.get()); bar != nullptr && bar->visible()) {
        scrollbar = bar;
      }
    }
    require(scrollbar != nullptr, "scheme menu did not have a scrollbar");
    InputArea* thumb = nullptr;
    for (const auto& child : scrollbar->children()) {
      if (auto* area = dynamic_cast<InputArea*>(child.get()); area != nullptr && area->height() < scrollbar->height()) {
        thumb = area;
      }
    }
    require(thumb != nullptr, "scheme scrollbar thumb was not found");
    float left, top, right, bottom;
    Node::transformedBounds(thumb, left, top, right, bottom);
    const float x = (left + right) * 0.5f;
    const float y = (top + bottom) * 0.5f;
    surface.onPointerMotion(x, y);
    dispatchFor(client, 100ms);
    surface.onPointerEvent(x, y, BTN_LEFT, true);
    surface.onPointerMotion(x, y + 40.0f);
    dispatchFor(client, 100ms);
    require(thumb->pressed(), "menu row rebuild dropped scrollbar capture");
    float movedLeft, movedTop, movedRight, movedBottom;
    Node::transformedBounds(thumb, movedLeft, movedTop, movedRight, movedBottom);
    require(movedTop > top, "dragging the scheme scrollbar did not scroll the menu");
    surface.onPointerMotion(x, y + 60.0f);
    dispatchFor(client, 100ms);
    require(thumb->pressed(), "continued scrollbar drag lost capture");

    // Close the menu while its thumb is captured, then dispatch more input.
    // The scrollbar and its input areas have been destroyed at this point.
    surface.onKeyEvent(XKB_KEY_Escape, 0, 0, true, false);
    surface.onPointerMotion(x, y);
    surface.onPointerEvent(x, y, BTN_LEFT, false);

    // Activate a shared menu row with the pointer. Selection must finish after
    // dispatch, safely close the row's owning control, and return input focus.
    surface.onKeyEvent(XKB_KEY_F7, 0, 0, true, false);
    dispatchFor(client, 100ms);
    ContextMenuControl* menu = nullptr;
    for (const auto& child : surface.sceneRoot()->children()) {
      auto* popup = dynamic_cast<Box*>(child.get());
      if (!popup || !popup->visible() || popup->zIndex() != 60)
        continue;
      for (const auto& content : popup->children())
        if (auto* control = dynamic_cast<ContextMenuControl*>(content.get()))
          menu = control;
    }
    require(menu && menu->entryCount() > 1, "shared appearance menu missing rows");
    const auto current = menu->highlightedIndex(), next = (current + 1) % menu->entryCount();
    const auto expected = model.state().selectedScheme - current + next;
    float ml, mt, mr, mb;
    Node::transformedBounds(menu, ml, mt, mr, mb);
    const float rowX = (ml + mr) / 2;
    const float rowY = mt + (menu->rowTop(next) + menu->rowBottom(next)) / 2;
    surface.onPointerMotion(rowX, rowY);
    surface.onPointerEvent(rowX, rowY, BTN_LEFT, true);
    surface.onPointerEvent(rowX, rowY, BTN_LEFT, false);
    dispatchFor(client, 100ms);
    require(model.state().selectedScheme == expected, "pointer activation selected the wrong appearance");
    for (const auto& child : surface.sceneRoot()->children()) {
      if (auto* popup = dynamic_cast<Box*>(child.get()); popup && popup->zIndex() == 60)
        require(!popup->visible(), "appearance menu did not close after pointer activation");
      if (auto* input = dynamic_cast<Input*>(child.get()); input && input->visible())
        require(input->inputArea()->focused(), "appearance selection did not return credential focus");
    }
    std::puts("pointer: removed rows release capture and menu scrollbar dragging survives relayout");
  }

  void testStackedFeedback(RenderContext& context, GreeterWindow& window) {
    std::ofstream(greeter::greeterConfPath()) << "[appearance]\nhide_logo=true\n[clock]\nenabled=false\n"
                                                 "[layout]\nlogin_mode='stacked'\npower_mode='buttons'\n";
    GreeterModel model;
    model.initialize();
    GreetdClient greetd;
    GreeterAuthController auth(model, greetd);
    GreeterSurface view(model, auth, 5);
    view.initialize(&context);
    view.setWindow(&window);
    view.setKeyboardLayoutName("English (US)");
    constexpr std::array errors{
        "Authentication failure", "Too many failed attempts.\nYour account is temporarily locked.",
        "Too many failed attempts.\nYour account is temporarily locked.\nWait before trying to sign in again."
    };
    const auto bounds = [](const Node& node) {
      float l, t, r, b;
      Node::transformedBounds(&node, l, t, r, b);
      return greeter::LayoutRect{l, t, r - l, b - t, true};
    };
    for (const auto& [w, h] : {std::pair{640U, 480U}, {800U, 600U}, {1280U, 800U}}) {
      view.setCapsLockActive(false);
      auth.setUnavailable("");
      view.prepareFrame(w, h, true);
      const Input* field = nullptr;
      for (const auto& node : view.sceneRoot()->children())
        if (node->visible() && dynamic_cast<const Input*>(node.get()))
          field = static_cast<const Input*>(node.get());
      require(field, "missing stacked credential field");
      const auto idle = bounds(*field);
      view.setCapsLockActive(true);
      view.prepareFrame(w, h, true);
      const auto caps = [&]() -> const Node* {
        for (const auto& node : view.sceneRoot()->children())
          if (const auto* label = dynamic_cast<const Label*>(node.get());
              label && label->visible() && label->text() == "Caps Lock is on")
            return label;
        return nullptr;
      };
      require(caps(), "missing Caps Lock hint");
      for (std::size_t index = 0; index < errors.size(); ++index) {
        const auto* error = errors[index];
        auth.setUnavailable(error);
        view.prepareFrame(w, h, true);
        const Label* feedback = nullptr;
        std::vector<const Node*> footer;
        for (const auto& node : view.sceneRoot()->children()) {
          if (!node->visible())
            continue;
          if (const auto* label = dynamic_cast<const Label*>(node.get())) {
            if (label->text() == error)
              feedback = label;
            if (label->text() == "English (US)")
              footer.push_back(label);
          }
          if (const auto* button = dynamic_cast<const Button*>(node.get()); button
              && ((button->label() && button->label()->text() == "Appearance")
                  || (button->zIndex() == 8 && button->width() == 36)))
            footer.push_back(button);
        }
        require(feedback, "missing wrapped feedback");
        const auto& font = feedback->font();
        const auto metrics = window.renderTarget().renderer().measureText(error, 12, font, 256, 3);
        require(metrics.lineCount == static_cast<int>(index + 1), "feedback did not wrap to the expected lines");
        require(caps(), "missing Caps Lock hint with feedback");
        require(!footer.empty(), "missing footer controls");
        for (const Node* node : std::array<const Node*, 3>{feedback, caps(), field}) {
          const auto r = bounds(*node);
          require(
              r.x >= 0 && r.y >= 0 && r.x + r.width <= float(w) && r.y + r.height <= float(h),
              "stacked feedback or credential was clipped"
          );
          for (const Node* control : footer)
            require(!greeter::rectanglesOverlap(r, bounds(*control), 0), "stacked feedback overlapped the bottom row");
        }
        require(
            !greeter::rectanglesOverlap(bounds(*feedback), bounds(*caps()), 0)
                && !greeter::rectanglesOverlap(bounds(*feedback), bounds(*field), 0)
                && !greeter::rectanglesOverlap(bounds(*caps()), bounds(*field), 0),
            "stacked feedback, Caps Lock or the field overlapped"
        );
        // The one-line message fits below the field; wrapped messages depend on font metrics.
        if (index == 0)
          require(bounds(*feedback).y > idle.y + idle.height, "stacked feedback did not stay below the field");
        require(feedback->textAlign() == TextAlign::Center, "stacked feedback lines were not centred");
        require(bounds(*field).x == idle.x && bounds(*field).y == idle.y, "stacked feedback moved the field");
        const auto capBounds = bounds(*caps());
        const Glyph* capsGlyph = nullptr;
        for (const auto& node : view.sceneRoot()->children())
          if (const auto* glyph = dynamic_cast<const Glyph*>(node.get()); glyph && glyph->visible())
            for (const auto& child : glyph->children())
              if (const auto* content = dynamic_cast<const GlyphNode*>(child.get());
                  content && content->codepoint() == GlyphRegistry::lookup("arrow-big-up-line"))
                capsGlyph = glyph;
        require(capsGlyph, "missing Caps Lock icon");
        const auto icon = bounds(*capsGlyph);
        require(
            std::abs((icon.y + icon.height / 2) - (capBounds.y + capBounds.height / 2)) < 1,
            "Caps Lock icon was not centred against its label"
        );
      }
      auth.setUnavailable("");
      view.prepareFrame(w, h, true);
      require(bounds(*field).x == idle.x && bounds(*field).y == idle.y, "clearing stacked feedback moved the field");
    }
  }

  void testStackedNoticeObstacles(RenderContext& context, GreeterWindow& window) {
    struct Scenario {
      const char* settings;
      unsigned width, height;
      bool banner = false, menu = false, session = false;
    };
    constexpr auto error =
        "Too many failed attempts.\nYour account is temporarily locked.\nWait before trying to sign in again.";
    const auto bounds = [](const Node& node) {
      float l, t, r, b;
      Node::transformedBounds(&node, l, t, r, b);
      return greeter::LayoutRect{l, t, r - l, b - t, node.visible()};
    };
    for (const auto& scenario : std::array{
             Scenario{"[clock]\nposition='above-panel'\n", 1280, 800},
             Scenario{"[clock]\nposition='above-panel'\n", 800, 600},
             Scenario{"[clock]\nposition='above-panel'\n", 640, 480},
             Scenario{"[layout.login]\nscale=1.4\n", 640, 480},
             Scenario{"[layout.login]\nanchor='top-center'\n", 800, 600},
             Scenario{"[layout.login]\nanchor='invalid-anchor'\n", 640, 480, true},
             Scenario{
                 "[layout.power]\nanchor='top-center'\ny=230\n[layout.login]\nanchor='center'\n", 1280, 800, false, true
             },
             Scenario{"[layout.login]\nanchor='bottom-left'\n", 1280, 800, false, false, true},
         }) {
      greeter::config::clearConfigDiagnostics();
      std::ofstream(greeter::greeterConfPath())
          << "[appearance]\nhide_logo=true\n[layout]\nlogin_mode='stacked'\n"
          << "power_mode='"
          << (scenario.menu ? "menu" : "buttons")
          << "'\n"
          << scenario.settings;
      GreeterModel model;
      model.initialize();
      GreetdClient greetd;
      GreeterAuthController auth(model, greetd);
      GreeterSurface view(model, auth, 6);
      view.initialize(&context);
      view.setWindow(&window);
      view.setKeyboardLayoutName("English (US)");
      view.prepareFrame(scenario.width, scenario.height, true);
      const auto label = [&](std::string_view text) -> const Label* {
        for (const auto& node : view.sceneRoot()->children())
          if (const auto* item = dynamic_cast<const Label*>(node.get());
              item && item->visible() && item->text() == text)
            return item;
        return nullptr;
      };
      const Input* field = nullptr;
      for (const auto& node : view.sceneRoot()->children())
        if (node->visible() && dynamic_cast<const Input*>(node.get()))
          field = static_cast<const Input*>(node.get());
      require(field, "missing obstacle fixture field");
      const auto idle = bounds(*field);
      auth.setUnavailable(error);
      // The experiment controls presentation only; there is no greetd connection.
      auto& state = const_cast<GreeterState&>(model.state());
      state.prompt = "Enter the verification code from your authenticator application:";
      view.setCapsLockActive(true);
      view.prepareFrame(scenario.width, scenario.height, true);
      const auto* feedback = label(error);
      const auto* caps = label("Caps Lock is on");
      const auto* prompt = label(state.prompt);
      require(feedback && caps && prompt, "stacked obstacle fixture lost a notice");
      if (scenario.banner)
        require(label("Configuration errors"), "configuration error banner missing");
      std::vector<const Node*> obstacles;
      const auto collect = [&](const auto& self, const Node& node) -> void {
        if (!node.visible())
          return;
        if (const auto* item = dynamic_cast<const Label*>(&node); item
            && item != feedback
            && item != caps
            && item != prompt
            && (item->text().find(':') != std::string::npos
                || item->text().find(',') != std::string::npos
                || item->text() == "Configuration errors"
                || item->text() == "English (US)"))
          obstacles.push_back(item);
        for (const auto& child : node.children())
          self(self, *child);
      };
      collect(collect, *view.sceneRoot());
      require(!obstacles.empty(), "clock or footer not rendered in obstacle fixture");
      for (const auto* item : {feedback, caps, prompt}) {
        const auto r = bounds(*item);
        if (r.x < 0 || r.y < 0 || r.x + r.width > float(scenario.width) || r.y + r.height > float(scenario.height)) {
          std::fprintf(
              stderr, "clipped %s at %ux%u: %s\n", item->text().c_str(), scenario.width, scenario.height,
              scenario.settings
          );
          throw std::runtime_error("stacked notice escaped the viewport");
        }
        for (const auto* obstacle : obstacles)
          if (greeter::rectanglesOverlap(r, bounds(*obstacle), 0)) {
            std::fprintf(
                stderr, "%s hit %s at %ux%u: %s\n", item->text().c_str(),
                static_cast<const Label*>(obstacle)->text().c_str(), scenario.width, scenario.height, scenario.settings
            );
            throw std::runtime_error("stacked notice overlapped a clock, banner or footer");
          }
      }
      require(
          !greeter::rectanglesOverlap(bounds(*feedback), bounds(*caps), 0)
              && !greeter::rectanglesOverlap(bounds(*feedback), bounds(*prompt), 0)
              && !greeter::rectanglesOverlap(bounds(*caps), bounds(*prompt), 0),
          "stacked notices overlapped each other"
      );
      require(bounds(*field).x == idle.x && bounds(*field).y == idle.y, "prompt or notice moved the credential field");
      if (scenario.session)
        require(bounds(*feedback).y < idle.y, "stacked feedback ignored the session picker");
      if (scenario.menu) {
        const Button* power = nullptr;
        for (const auto& node : view.sceneRoot()->children())
          if (const auto* button = dynamic_cast<const Button*>(node.get());
              button && button->visible() && button->label() && button->label()->text() == "Power")
            power = button;
        require(power, "missing Power trigger");
        const auto trigger = bounds(*power);
        const auto before = bounds(*feedback);
        view.onPointerEvent(trigger.x + trigger.width / 2, trigger.y + trigger.height / 2, BTN_LEFT, true);
        view.onPointerEvent(trigger.x + trigger.width / 2, trigger.y + trigger.height / 2, BTN_LEFT, false);
        view.prepareFrame(scenario.width, scenario.height, true);
        const bool open = std::ranges::any_of(view.sceneRoot()->children(), [](const auto& node) {
          return node->visible() && node->zIndex() == 102;
        });
        require(open, "power menu fixture did not open");
        const bool actionOverFeedback = std::ranges::any_of(view.sceneRoot()->children(), [&](const auto& node) {
          return node->visible() && node->zIndex() == 102 && greeter::rectanglesOverlap(before, bounds(*node), 4);
        });
        if (!actionOverFeedback) {
          std::fprintf(
              stderr, "feedback %g %g %g %g; trigger %g %g\n", before.x, before.y, before.width, before.height,
              trigger.x, trigger.y
          );
          for (const auto& node : view.sceneRoot()->children())
            if (node->visible() && node->zIndex() == 102) {
              const auto r = bounds(*node);
              std::fprintf(stderr, "action %g %g %g %g\n", r.x, r.y, r.width, r.height);
            }
          throw std::runtime_error("power popup fixture did not cross the feedback position");
        }
        require(bounds(*feedback).y == before.y, "power popup moved stacked feedback");
      }
      auth.setUnavailable("");
      view.setCapsLockActive(false);
      view.prepareFrame(scenario.width, scenario.height, true);
      require(bounds(*field).x == idle.x && bounds(*field).y == idle.y, "clearing notices moved the credential field");
    }
    greeter::config::clearConfigDiagnostics();
  }

  void testStackedNoticeCrowding(RenderContext& context, GreeterWindow& window) {
    struct Case {
      const char* settings;
      unsigned width, height;
      bool crowded = false, battery = false, nearby = false, widget = false;
    };
    constexpr std::string_view widget = R"(
[layout.power]
anchor='bottom-center'
y=0
[widgets]
widget_order=['power-button']
[widgets.widget.power-button]
type='button'
placement='anchor'
anchor='top-left'
[widgets.widget.power-button.settings]
label='Widget Power'
action='power'
)";
    // A hidden footer with the popup opened from a widget directly over the message.
    std::string hiddenFooter(widget);
    const auto replace = [&](std::string_view from, std::string_view to) {
      hiddenFooter.replace(hiddenFooter.find(from), from.size(), to);
    };
    replace("y=0\n", "y=0\nvisible=false\n");
    replace("anchor='top-left'\n", "anchor='top-left'\nx=560\ny=220\n");
    hiddenFooter += "[layout.login]\nanchor='center'\n";
    const auto bounds = [](const Node& node) {
      float l, t, r, b;
      Node::transformedBounds(&node, l, t, r, b);
      return greeter::LayoutRect{l, t, r - l, b - t, node.visible()};
    };
    const auto same = [&](const Node& node, const greeter::LayoutRect& before) {
      const auto after = bounds(node);
      return before.x == after.x && before.y == after.y && before.width == after.width && before.height == after.height;
    };
    for (const auto& scenario : std::array{
             Case{"[layout.login]\nscale=2\n", 640, 480, true},
             Case{"[layout.login]\nanchor='top-right'\nx=44\ny=20\n", 1280, 800, false, true},
             Case{
                 "[clock]\nposition='above-panel'\n[layout.login]\nanchor='bottom-left'\n", 1280, 800, false, false,
                 true
             },
             Case{widget.data(), 1280, 800, false, false, false, true},
             Case{hiddenFooter.c_str(), 1280, 800, false, false, false, true},
         }) {
      std::ofstream(greeter::greeterConfPath())
          << "[appearance]\nhide_logo=true\n[layout]\nlogin_mode='stacked'\npower_mode='buttons'\nshow_battery="
          << (scenario.battery ? "true" : "false")
          << '\n'
          << scenario.settings;
      GreeterModel model;
      model.initialize();
      GreetdClient greetd;
      GreeterAuthController auth(model, greetd);
      GreeterSurface view(model, auth, 7);
      view.initialize(&context);
      view.setWindow(&window);
      view.setWidgetsActive(true);
      if (scenario.battery)
        view.setBatteryStatus(greeter::BatteryStatus{68, greeter::BatteryState::Discharging});
      const auto layout = [&] { view.prepareFrame(scenario.width, scenario.height, true); };
      layout();
      const Input* field = nullptr;
      for (const auto& node : view.sceneRoot()->children())
        if (node->visible() && dynamic_cast<const Input*>(node.get()))
          field = static_cast<const Input*>(node.get());
      require(field, "missing crowded fixture field");
      const auto idle = bounds(*field);
      auto& state = const_cast<GreeterState&>(model.state());
      const auto* error = scenario.crowded || scenario.battery
          ? "Too many failed attempts.\nYour account is temporarily locked.\nWait before trying to sign in again."
          : "Incorrect password";
      auth.setUnavailable(error);
      if (scenario.crowded || scenario.battery)
        state.prompt = "Enter the verification code from your authenticator application:\nVerification code:";
      layout();
      const auto findLabel = [&](const auto& self, const Node& node, std::string_view text) -> const Label* {
        if (!node.visible())
          return nullptr;
        if (const auto* label = dynamic_cast<const Label*>(&node); label && label->text() == text)
          return label;
        for (const auto& child : node.children())
          if (const auto* label = self(self, *child, text))
            return label;
        return nullptr;
      };
      const auto* feedback = findLabel(findLabel, *view.sceneRoot(), error);
      const auto* prompt = state.prompt.empty() ? nullptr : findLabel(findLabel, *view.sceneRoot(), state.prompt);
      const auto onScreen = [&](const Node& node) {
        const auto r = bounds(node);
        return r.x >= -.01F
            && r.y >= -.01F
            && r.x + r.width <= static_cast<float>(scenario.width) + .01F
            && r.y + r.height <= static_cast<float>(scenario.height) + .01F;
      };
      if (scenario.crowded) {
        const auto onTop = [&](const Node* node) {
          return node
              && onScreen(*node)
              && node->zIndex() > field->zIndex()
              && !greeter::rectanglesOverlap(bounds(*node), idle, 0);
        };
        require(onTop(feedback), "crowded login lost or clipped the lockout message");
        require(onTop(prompt), "crowded login lost or clipped the PAM prompt");
        require(
            !greeter::rectanglesOverlap(bounds(*feedback), bounds(*prompt), 0), "critical login notices overlapped"
        );
      }
      require(feedback, "missing crowding fixture feedback");
      if (scenario.battery) {
        const Node* status = nullptr;
        for (const auto& node : view.sceneRoot()->children())
          if (node->visible() && node->zIndex() == 8 && node->width() == 48 && node->height() == 36)
            status = node.get();
        require(status && prompt, "missing battery or prompt in status obstacle fixture");
        require(
            !greeter::rectanglesOverlap(bounds(*prompt), bounds(*status), 0)
                && !greeter::rectanglesOverlap(bounds(*feedback), bounds(*status), 0),
            "stacked notices overlapped the status icons"
        );
      }
      const auto before = bounds(*feedback);
      if (scenario.nearby)
        require(before.y > idle.y && before.y - idle.y - idle.height <= 64, "feedback landed far from the field");
      if (scenario.widget) {
        const auto* trigger = findLabel(findLabel, *view.sceneRoot(), "Widget Power");
        require(trigger, "missing desktop Power widget");
        const auto spot = bounds(*trigger);
        view.onPointerEvent(spot.x + spot.width / 2, spot.y + spot.height / 2, BTN_LEFT, true);
        view.onPointerEvent(spot.x + spot.width / 2, spot.y + spot.height / 2, BTN_LEFT, false);
        layout();
        require(
            std::ranges::any_of(
                view.sceneRoot()->children(), [](const auto& node) { return node->zIndex() == 100 && node->visible(); }
            ),
            "desktop Power widget did not open the popup"
        );
        require(same(*feedback, before), "desktop Power popup moved stacked feedback");
      }
      const auto promptBefore = prompt ? bounds(*prompt) : greeter::LayoutRect{};
      for (int i = 0; i < 3; ++i) {
        layout();
        require(same(*feedback, before) && (!prompt || same(*prompt, promptBefore)), "stacked notices drifted");
        require(same(*field, idle), "stacked notices moved the credential field");
      }
      auth.setUnavailable("");
      state.prompt.clear();
      layout();
      require(same(*field, idle), "clearing crowded notices moved the field");
    }
  }

  void testFrameLoop() {
    initializeGreeterLibrary();
    WaylandClient client;
    require(client.connect(), "could not connect to the headless compositor");
    require(
        dispatchUntil(client, 5s, [&]() { return !client.readyOutputsSorted().empty(); }),
        "headless output was not announced"
    );
    GlSharedContext gl;
    gl.initialize(client.display());
    initializeGreeterAssets();
    RenderContext context;
    context.initialize(gl);
    greeter::setCliDefaultUser("pointer-test");
    GreeterModel model;
    model.initialize();
    GreetdClient greetd;
    GreeterAuthController auth(model, greetd);
    GreeterSurface surface(model, auth, 1);
    model.setOnChanged([&](GreeterViewId source, bool selection) { surface.syncModel(selection && source != 1); });
    surface.initialize(&context);
    surface.setKeyboardOwner(true);
    ConfigurableGreeterWindow window(client, gl, context, surface);
    surface.setWindow(&window);
    const auto outputs = client.readyOutputsSorted();
    window.bindOutput(outputs.front()->output);
    require(window.createSurface(), "could not create the test window");

    auto* animations = surface.sceneRoot()->animationManager();
    require(animations != nullptr, "scene has no animation manager");
    int owner = 0;
    unsigned updates = 0;
    // Deliberately leave the scene clean in onUpdate: active animations alone
    // must keep prepareFrame() and the callback/commit cycle running.
    animations->animate(0.0f, 1.0f, 60000.0f, Easing::Linear, [&](float) { ++updates; }, nullptr, &owner);
    window.setSceneReady(true);
    require(
        dispatchUntil(client, 5s, [&]() { return updates >= 4; }),
        "animation stalled without input or an unrelated commit"
    );
    animations->cancelForOwner(&owner);
    require(!surface.animating(), "cancelled animation is still active");
    const auto beforeBlink = swaps;
    require(
        dispatchUntil(client, 5s, [&] { return swaps > beforeBlink; }), "focused input blink timer did not repaint"
    );
    // A focused shared Input intentionally repaints its blinking cursor. Check
    // idle scheduling with focus removed, so the scene has no periodic work.
    surface.setKeyboardOwner(false);
    requireIdle(client, window);

    auto before = swaps;
    window.requestRedraw();
    require(swaps == before + 1, "explicit redraw did not paint");
    requireIdle(client, window);

    before = swaps;
    window.requestLayout();
    require(swaps == before + 1, "explicit layout did not paint");
    requireIdle(client, window);

    before = swaps;
    surface.sceneRoot()->markPaintDirty();
    window.renderNow();
    require(swaps == before + 1, "dirty scene paint did not paint");
    requireIdle(client, window);

    before = swaps;
    surface.sceneRoot()->markLayoutDirty();
    window.renderNow();
    require(swaps == before + 1, "dirty scene layout did not paint");
    requireIdle(client, window);

    // Wake from idle, finish naturally, and stop committing again.
    window.requestRedraw();
    updates = 0;
    animations->animate(0.0f, 1.0f, 200.0f, Easing::Linear, [&](float) { ++updates; }, nullptr, &owner);
    window.requestRedraw();
    require(dispatchUntil(client, 5s, [&]() { return !surface.animating(); }), "restarted animation did not finish");
    require(updates >= 2, "restarted animation did not advance over multiple frames");
    requireIdle(client, window);
    testPointerRemoval();
    surface.setKeyboardOwner(true);
    for (auto [width, height] : {std::pair{320U, 480U}, {640U, 360U}, {720U, 1280U}}) {
      surface.prepareFrame(width, height, true);
      for (const auto& child : surface.sceneRoot()->children()) {
        const bool credential = dynamic_cast<Input*>(child.get()) != nullptr;
        auto* button = dynamic_cast<Button*>(child.get());
        if (!child->visible() || (!credential && !(button && button->label()->text() == "Sign in")))
          continue;
        float left, top, right, bottom;
        Node::transformedBounds(child.get(), left, top, right, bottom);
        require(
            left >= 0 && top >= 0 && right <= static_cast<float>(width) + 1 && bottom <= static_cast<float>(height) + 1,
            "responsive view clipped a credential control"
        );
      }
    }
    window.requestLayout();
    testAccountSwitchLayout(window, surface, model);
    testPowerButtonClicks(client, window, surface);
    testPowerMenuResize(client, window, surface);
    testMenuScrollbar(client, surface, model);
    if (!model.sessions().empty()) {
      greeter::setCliDefaultSession(model.sessions().front().name);
      GreeterModel compactModel;
      compactModel.initialize();
      require(compactModel.hasConfiguredDefaults(), "test defaults did not resolve");
      GreetdClient compactGreetd;
      GreeterAuthController compactAuth(compactModel, compactGreetd);
      GreeterSurface compact(compactModel, compactAuth, 2);
      compact.initialize(&context);
      compact.setWindow(&window);
      compact.prepareFrame(1280, 720, true);
      unsigned visibleInputs = 0;
      for (const auto& child : compact.sceneRoot()->children()) {
        if (!child->visible())
          continue;
        if (dynamic_cast<Input*>(child.get()))
          ++visibleInputs;
        if (auto* label = dynamic_cast<Label*>(child.get()))
          require(label->text() != "Session", "configured-default card retained session picker");
      }
      require(visibleInputs == 1, "compact card lost its credential field");
      require(compactAuth.showUserPicker(2), "compact card could not return to account selection");
      require(!compactModel.state().passwordVisible, "compact account escape did not leave the password step");
      greeter::setCliDefaultSession(std::nullopt);
    }
    std::ofstream(greeter::greeterConfPath(), std::ios::app) << "\n[layout]\nshow_battery=true\n";
    GreeterSurface battery(model, auth, 3);
    battery.initialize(&context);
    battery.setWindow(&window);
    battery.setBatteryStatus(greeter::BatteryStatus{68, greeter::BatteryState::Discharging});
    battery.prepareFrame(1280, 800, true);
    battery.onPointerMotion(1234, 18);
    battery.onPointerEvent(1234, 18, BTN_LEFT, true);
    battery.onPointerEvent(1234, 18, BTN_LEFT, false);
    battery.prepareFrame(1280, 800, true);
    const auto popupVisible = [&] {
      for (const auto& node : battery.sceneRoot()->children()) {
        if (!node->visible())
          continue;
        for (const auto& content : node->children()) {
          if (const auto* label = dynamic_cast<const Label*>(content.get());
              label && label->text() == "68% · On battery")
            return true;
        }
      }
      return false;
    };
    require(popupVisible(), "click did not open battery details");
    Input* credential = nullptr;
    for (const auto& node : battery.sceneRoot()->children())
      if (auto* input = dynamic_cast<Input*>(node.get()); input && input->visible())
        credential = input;
    require(credential, "battery fixture has no credential field");
    battery.setKeyboardOwner(true);
    battery.onKeyEvent(XKB_KEY_Escape, 0, 0, true, false);
    require(!popupVisible() && credential->inputArea()->focused(), "battery Escape did not restore credential focus");
    battery.onKeyEvent(XKB_KEY_z, 'z', 0, true, false);
    require(credential->value() == "z", "typing after battery Escape missed the credential field");
    battery.onPointerEvent(1234, 18, BTN_LEFT, true);
    battery.onPointerEvent(1234, 18, BTN_LEFT, false);
    battery.prepareFrame(1280, 800, true);
    require(popupVisible(), "battery popup did not reopen");
    battery.setBatteryStatus(std::nullopt);
    battery.prepareFrame(1280, 800, true);
    require(!popupVisible(), "disappearing battery left the popup open");

    Node promptScene;
    Box background;
    Input input;
    Button submit;
    Label feedback, name;
    GreeterLoginPanel panel(promptScene, {&background, &input, &submit, &feedback, &name});
    LoginPanelView view;
    view.stacked = true;
    auto& renderer = window.renderTarget().renderer();
    for (const auto* prompt : {"Password: ", "Verification code: "}) {
      view.prompt = prompt;
      const auto height = panel.measure(renderer, 280, 520, view);
      panel.layout(renderer, {0, 0, 280, height, true}, view);
      bool visible = false;
      for (const auto& node : promptScene.children())
        if (const auto* label = dynamic_cast<const Label*>(node.get()); label && label->text() == prompt)
          visible = label->visible();
      require(
          visible == (view.prompt != "Password: "),
          "stacked prompt visibility did not distinguish PAM password from other prompts"
      );
    }
    view.prompt = "Password:";
    view.feedback = stackedPasswordHint;
    const auto idleHeight = panel.measure(renderer, 280, 520, view);
    view.error = true;
    view.feedback =
        "Too many failed attempts. Your account is temporarily locked. Wait before trying to sign in again.";
    require(panel.measure(renderer, 280, 520, view) == idleHeight, "stacked PAM feedback moved the login controls");
    view.capsLock = true;
    require(panel.measure(renderer, 280, 520, view) == idleHeight, "Caps Lock moved the login controls");
    std::ofstream(greeter::greeterConfPath(), std::ios::app) << "power_mode='buttons'\n";
    GreeterSurface direct(model, auth, 4);
    direct.initialize(&context);
    direct.setWindow(&window);
    direct.setKeyboardOwner(true);
    direct.prepareFrame(1280, 800, true);
    const auto* logPath = std::getenv("NOCTALIA_GREETER_TEST_POWER_LOG");
    const auto* efivar = std::getenv("NOCTALIA_GREETER_TEST_EFIVAR");
    require(logPath && efivar, "direct-power stubs missing");
    const auto readActions = [&] {
      std::ifstream log(logPath);
      std::vector<std::string> actions;
      for (std::string action; std::getline(log, action);)
        actions.push_back(action);
      return actions;
    };
    const auto findButton = [](GreeterSurface& powerView, const char* glyph) -> Button* {
      for (const auto& node : powerView.sceneRoot()->children()) {
        auto* button = dynamic_cast<Button*>(node.get());
        if (!button || !button->visible())
          continue;
        if (const auto* icon = button->glyph())
          for (const auto& content : icon->children())
            if (const auto* drawable = dynamic_cast<const GlyphNode*>(content.get());
                drawable && drawable->codepoint() == GlyphRegistry::lookup(glyph))
              return button;
      }
      return nullptr;
    };
    require(findButton(direct, "cpu"), "firmware button missing with bit 0 set");
    {
      std::fstream fixture(efivar, std::ios::binary | std::ios::in | std::ios::out);
      fixture.seekp(4);
      fixture.put(2);
      fixture.close();
      require(fixture.good(), "could not clear bit 0 in the EFI fixture");
      GreeterSurface unsupported(model, auth, 5);
      unsupported.initialize(&context);
      unsupported.setWindow(&window);
      unsupported.prepareFrame(1280, 800, true);
      require(!findButton(unsupported, "cpu"), "firmware button rendered with bit 0 clear");
      fixture.open(efivar, std::ios::binary | std::ios::in | std::ios::out);
      fixture.seekp(4);
      fixture.put(1);
      fixture.close();
      require(fixture.good(), "could not restore bit 0 in the EFI fixture");
    }
    for (const auto& [glyph, action] : std::array{
             std::pair{"power", "poweroff"}, std::pair{"reload", "reboot"}, std::pair{"cpu", "reboot --firmware-setup"}
         }) {
      Button* selected = findButton(direct, glyph);
      require(selected, "direct power button was not rendered");
      std::ofstream(logPath, std::ios::trunc).close();
      const float x = selected->x() + selected->width() / 2, y = selected->y() + selected->height() / 2;
      direct.onPointerMotion(x, y);
      direct.onPointerEvent(x, y, BTN_LEFT, true);
      direct.onPointerEvent(x, y, BTN_LEFT, false);
      require(
          readActions() == std::vector<std::string>{action}, "direct power button ran the wrong action or ran twice"
      );
    }
    testStackedFeedback(context, window);
    testStackedNoticeObstacles(context, window);
    testStackedNoticeCrowding(context, window);
    std::puts("frame loop: startup, animation, redraw/layout, idle, and restart passed");
  }

} // namespace

// Linker wrappers observe production requests and swaps, forwarding both to
// libwayland/EGL. In particular, these catch ordering regressions in either
// renderNow() or handleFrameDone(), even if a later configure masks the stall.
extern "C" int __real_wl_proxy_add_listener(wl_proxy* proxy, void (**implementation)(void), void* data);
extern "C" int __wrap_wl_proxy_add_listener(wl_proxy* proxy, void (**implementation)(void), void* data) {
  if (std::strcmp(wl_proxy_get_class(proxy), "wl_callback") == 0) {
    const auto* listener = reinterpret_cast<const wl_callback_listener*>(implementation);
    if (listener->done == &GreeterWindow::handleFrameDone) {
      frameCallbackPending = true;
      return wl_callback_add_listener(reinterpret_cast<wl_callback*>(proxy), &kFrameListener, data);
    }
  }
  return __real_wl_proxy_add_listener(proxy, implementation, data);
}

extern "C" EGLBoolean __real_eglSwapBuffers(EGLDisplay display, EGLSurface surface);
extern "C" EGLBoolean __wrap_eglSwapBuffers(EGLDisplay display, EGLSurface surface) {
  swappedWithoutCallback = swappedWithoutCallback || !frameCallbackPending;
  ++swaps;
  return __real_eglSwapBuffers(display, surface);
}

namespace {
  int openFixture(int (*realOpen)(const char*, int, ...), const char* path, int flags, va_list args) {
    if (std::string_view(path).starts_with("/sys/firmware/efi/efivars/OsIndicationsSupported-")) {
      if (const auto* fixture = std::getenv("NOCTALIA_GREETER_TEST_EFIVAR"))
        return realOpen(fixture, flags);
      errno = ENOENT;
      return -1;
    }
    if ((flags & O_CREAT) || (flags & O_TMPFILE) == O_TMPFILE)
      return realOpen(path, flags, va_arg(args, int));
    return realOpen(path, flags);
  }
} // namespace

extern "C" int __real_open(const char*, int, ...);
extern "C" int __wrap_open(const char* path, int flags, ...) {
  va_list args;
  va_start(args, flags);
  const int fd = openFixture(__real_open, path, flags, args);
  va_end(args);
  return fd;
}

#ifdef __GLIBC__
extern "C" int __real_open64(const char*, int, ...);
extern "C" int __wrap_open64(const char* path, int flags, ...) {
  va_list args;
  va_start(args, flags);
  const int fd = openFixture(__real_open64, path, flags, args);
  va_end(args);
  return fd;
}
#endif

int main() {
  try {
    testFrameLoop();
    return 0;
  } catch (const std::exception& error) {
    std::fprintf(stderr, "frame loop: %s\n", error.what());
    return 1;
  }
}
