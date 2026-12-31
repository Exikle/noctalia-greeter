#include "greeter/ui/wifi_menu.h"

#include "core/input/key_modifiers.h"
#include "core/input/key_symbols.h"
#include "greeter/greeter_layout.h"
#include "render/scene/input_area.h"
#include "render/scene/node.h"
#include "render/scene/rect_node.h"
#include "ui/controls/box.h"
#include "ui/controls/button.h"
#include "ui/controls/glyph.h"
#include "ui/controls/label.h"
#include "ui/palette.h"

#include <algorithm>
#include <array>
#include <glib.h>
#include <utility>

namespace greeter {
  namespace {
    constexpr float rowHeight = 34;
    constexpr std::size_t maxRows = 8;
    template <class T> T* add(Node& parent) {
      auto child = std::make_unique<T>();
      auto* ptr = child.get();
      parent.addChild(std::move(child));
      return ptr;
    }
    const WifiNetwork* networkFor(const WifiStatus& status, const WifiNetworkKey& key) {
      const auto it = std::ranges::find(status.networks, key, &WifiNetwork::key);
      return it == status.networks.end() ? nullptr : &*it;
    }
    bool canJoin(const WifiStatus& status, const WifiNetwork& network) {
      return !network.connected
          && (network.saved
              || (status.canCreate
                  && (network.key.security == WifiSecurity::Open || network.key.security == WifiSecurity::Personal)));
    }
    const char* signalGlyph(unsigned strength) {
      constexpr std::array icons{"wifi-0", "wifi-1", "wifi-2", "wifi"};
      return icons[std::min<std::size_t>(3, strength / 25)];
    }
  } // namespace

  WifiMenu::WifiMenu(Node& scene, WifiService& service, std::function<void()> relayout, std::function<void()> dismiss)
      : m_service(service), m_relayout(std::move(relayout)), m_dismiss(std::move(dismiss)), m_panel(add<Box>(scene)) {
    m_panel->setZIndex(80);
    m_panel->setVisible(false);
    m_title = add<Label>(*m_panel);
    m_title->setFontSize(16);
    m_title->setFontWeight(FontWeight::Bold);
    m_message = add<Label>(*m_panel);
    m_message->setFontSize(13);
    m_message->setMaxLines(3);
    m_password.reserve(64);
    m_passwordFrame = add<RectNode>(*m_panel);
    m_passwordFrame->setHitTestVisible(false);
    m_passwordMask = add<Label>(*m_panel);
    m_passwordMask->setFontSize(14);
    m_passwordMask->setHitTestVisible(false);
    m_passwordArea = add<InputArea>(*m_panel);
    m_passwordArea->setVisible(false);
    m_passwordArea->setFocusable(true);
    m_passwordArea->setOnClick([this](const InputArea::PointerData&) {
      m_index = 0;
      m_passwordEditing = true;
      m_relayout();
    });
    m_join = add<Button>(*m_panel);
    m_join->setVariant(ButtonVariant::Primary);
    m_join->setOnClick([this] { join(); });
    m_back = add<Button>(*m_panel);
    m_back->setVariant(ButtonVariant::Ghost);
    m_back->setOnClick([this] { back(); });
    for (std::size_t i = 0; i < maxRows; ++i) {
      auto* button = add<Button>(*m_panel);
      button->setVariant(ButtonVariant::Ghost);
      button->setContentAlign(ButtonContentAlign::Start);
      button->setOnClick([this, i] { select(m_rows[i].key); });
      Row row{button, add<Glyph>(*m_panel), add<Glyph>(*m_panel), add<Glyph>(*m_panel), {}};
      row.lock->setGlyph("lock");
      row.check->setGlyph("check");
      for (auto* glyph : {row.signal, row.lock, row.check}) {
        glyph->setGlyphSize(15);
        glyph->setHitTestVisible(false);
      }
      m_rows.push_back(row);
    }
  }

  WifiMenu::~WifiMenu() { clearPassword(); }

  void WifiMenu::clearPassword() { clearWifiPassword(m_password); }

  bool WifiMenu::needsLoginConfirmation() const {
    return m_open && m_selected && m_selected->security == WifiSecurity::Personal;
  }

  bool WifiMenu::refreshPasswordSelection() {
    if (!needsLoginConfirmation())
      return false;
    const auto& status = m_service.status();
    const auto* network = networkFor(status, *m_selected);
    if (status.available && status.radio && network && canJoin(status, *network)) {
      if (m_personalSecurity == PersonalSecurity::SaeOnly && (!network->saeOnly || network->saved)) {
        m_personalSecurity = PersonalSecurity::Changed;
        m_passwordEditing = false;
        m_index = 1;
        clearPassword();
      }
      return false;
    }
    m_dismiss();
    return true;
  }

  void WifiMenu::editPassword(std::uint32_t sym, std::uint32_t cp, std::uint32_t modifiers) {
    if (!passwordTarget() || (modifiers & (KeyMod::Ctrl | KeyMod::Alt | KeyMod::Super)))
      return;
    if (KeySymbol::isBackspace(sym) && !m_password.empty()) {
      const auto* start = g_utf8_find_prev_char(m_password.data(), m_password.data() + m_password.size());
      if (start) {
        const auto count = static_cast<std::size_t>(start - m_password.data());
        volatile char* data = m_password.data();
        for (std::size_t i = count; i < m_password.size(); ++i)
          data[i] = '\0';
        m_password.resize(count);
      }
    } else if (g_unichar_validate(cp) && g_unichar_isprint(cp)) {
      char utf8[6];
      const auto count = static_cast<std::size_t>(g_unichar_to_utf8(cp, utf8));
      if (m_password.size() + count <= 64)
        m_password.append(utf8, count);
      volatile char* data = utf8;
      for (std::size_t i = 0; i < count; ++i)
        data[i] = '\0';
    }
    m_relayout();
  }

  void WifiMenu::open() {
    clearPassword();
    m_open = true;
    m_highlighted.reset();
    m_listControl = ListControl::Network;
    m_index = m_offset = 0;
  }

  void WifiMenu::close() {
    clearPassword();
    m_selected.reset();
    m_passwordEditing = false;
    m_personalSecurity = PersonalSecurity::Any;
    m_open = false;
    m_pointerHeld = false;
    m_visibleRows = 0;
    m_showingList = false;
    m_panel->setVisible(false);
  }

  bool WifiMenu::contains(float x, float y) const { return m_open && m_panel->containsScenePoint(x, y); }

  InputArea* WifiMenu::passwordTarget() const {
    return m_open && m_selected && m_passwordArea->visible() && m_passwordEditing ? m_passwordArea : nullptr;
  }

  void WifiMenu::escape() {
    if (m_selected)
      back();
    else
      m_dismiss();
  }

  InputArea* WifiMenu::focusTarget() const {
    if (!m_open)
      return nullptr;
    if (auto* target = passwordTarget())
      return target;
    if (m_join->visible() && m_index == 0 && m_selected)
      return m_join->inputArea();
    const auto count = m_networkCount;
    if (m_listControl == ListControl::Network
        && m_visibleRows
        && m_index < count
        && m_index >= m_offset
        && m_index < m_offset + m_visibleRows)
      return m_rows[m_index - m_offset].button->inputArea();
    if (m_join->visible() && m_listControl == ListControl::Rescan)
      return m_join->inputArea();
    return m_back->visible() ? m_back->inputArea() : nullptr;
  }

  void WifiMenu::select(const WifiNetworkKey& key) {
    const auto& status = m_service.status();
    const auto* network = networkFor(status, key);
    if (!network || !canJoin(status, *network))
      return;
    clearPassword();
    m_passwordEditing = false;
    m_listControl = ListControl::Network;
    m_highlighted = key;
    m_personalSecurity = network->saeOnly ? PersonalSecurity::SaeOnly : PersonalSecurity::Any;
    if (network->saved && network->key.security != WifiSecurity::Open) {
      std::string password;
      m_service.connect(key, false, password);
    } else {
      m_passwordEditing = network->key.security == WifiSecurity::Personal;
      m_selected = key;
      m_index = 0;
      m_relayout();
    }
  }

  void WifiMenu::join() {
    if (!m_selected) {
      if (!m_pointerHeld || m_showingList)
        m_service.scan();
      return;
    }
    const auto& status = m_service.status();
    const auto* network = networkFor(status, *m_selected);
    if (refreshPasswordSelection())
      return;
    if (!network || !canJoin(status, *network)) {
      back();
      return;
    }
    if (m_personalSecurity == PersonalSecurity::Changed)
      return;
    const auto key = *std::exchange(m_selected, {});
    m_index = 0;
    m_service.connect(key, network->key.security == WifiSecurity::Open, m_password);
    m_passwordEditing = false;
    m_relayout();
  }

  void WifiMenu::back() {
    clearPassword();
    if (m_selected) {
      m_selected.reset();
      m_passwordEditing = false;
      m_personalSecurity = PersonalSecurity::Any;
      m_index = 0;
    } else if (m_service.status().phase == WifiPhase::Connecting || m_service.status().phase == WifiPhase::Saving) {
      m_service.cancel();
    } else {
      m_dismiss();
      return;
    }
    m_relayout();
  }

  bool WifiMenu::move(int delta) {
    if (m_pointerHeld || m_personalSecurity == PersonalSecurity::Changed)
      return false;
    if (m_passwordArea->visible()) {
      if (m_passwordEditing) {
        m_passwordEditing = false;
        m_index = delta < 0 ? 1 : 0;
      } else if ((delta < 0 && m_index == 0) || (delta > 0 && m_index == 1)) {
        m_passwordEditing = true;
        m_index = 0;
      } else {
        m_index = 1 - m_index;
      }
      m_relayout();
      return true;
    }
    const auto count = m_networkCount;
    const auto last = m_selected ? std::size_t{1} : m_showingList ? count + 1 : 0;
    if (delta < 0)
      m_index = m_index == 0 ? last : m_index - 1;
    else
      m_index = m_index >= last ? 0 : m_index + 1;
    const auto& networks = m_service.status().networks;
    if (!m_selected) {
      m_listControl = !m_showingList || m_index > count ? ListControl::Close
          : m_index == count                            ? ListControl::Rescan
                                                        : ListControl::Network;
      m_highlighted = m_listControl == ListControl::Network && m_index < networks.size()
          ? std::optional{networks[m_index].key}
          : std::nullopt;
    }
    if (m_visibleRows && m_index < count) {
      if (m_index < m_offset)
        m_offset = m_index;
      if (m_index >= m_offset + m_visibleRows)
        m_offset = m_index - m_visibleRows + 1;
    }
    m_relayout();
    return true;
  }

  bool WifiMenu::scroll(int delta) {
    if (!m_visibleRows || m_pointerHeld)
      return false;
    const auto count = m_networkCount;
    const auto last = static_cast<std::ptrdiff_t>(count - std::min(count, m_visibleRows));
    m_offset =
        static_cast<std::size_t>(std::clamp(static_cast<std::ptrdiff_t>(m_offset) + delta, std::ptrdiff_t{0}, last));
    m_index = m_offset;
    m_listControl = ListControl::Network;
    const auto& networks = m_service.status().networks;
    m_highlighted = m_index < networks.size() ? std::optional{networks[m_index].key} : std::nullopt;
    m_relayout();
    return true;
  }

  void WifiMenu::activate() {
    if (m_pointerHeld)
      return;
    if (m_selected) {
      if (m_personalSecurity == PersonalSecurity::Changed)
        return;
      if (m_passwordEditing || m_index == 0)
        join();
      else
        back();
    } else if (m_showingList && m_listControl == ListControl::Network && m_highlighted) {
      const auto key = *m_highlighted;
      select(key);
    } else if (m_showingList && m_listControl == ListControl::Rescan) {
      join();
    } else {
      back();
    }
  }

  void WifiMenu::layout(Renderer& renderer, const LayoutRect& anchor, float width, float height) {
    if (!m_open)
      return;
    if (refreshPasswordSelection())
      return;
    const auto& status = m_service.status();
    const auto* selected = m_selected ? networkFor(status, *m_selected) : nullptr;
    if (m_selected && (!selected || !canJoin(status, *selected))) {
      m_selected.reset();
      clearPassword();
      m_passwordEditing = false;
      selected = nullptr;
    }
    if (m_pointerHeld)
      return;
    const bool password =
        selected && selected->key.security == WifiSecurity::Personal && m_personalSecurity != PersonalSecurity::Changed;
    const bool list = !selected && status.phase == WifiPhase::Idle && status.radio;
    const auto count = status.networks.size();
    if (list) {
      if (m_listControl == ListControl::Network) {
        if (!m_highlighted && !status.networks.empty())
          m_highlighted = status.networks.front().key;
        const auto match = m_highlighted ? std::ranges::find(status.networks, *m_highlighted, &WifiNetwork::key)
                                         : status.networks.end();
        m_index = static_cast<std::size_t>(match - status.networks.begin());
        if (match == status.networks.end()) {
          m_highlighted.reset();
          m_listControl = ListControl::Rescan;
        }
      } else {
        m_index = count + (m_listControl == ListControl::Close ? 1 : 0);
      }
    } else if (!selected) {
      m_index = 0;
    }
    m_showingList = list;
    m_networkCount = count;
    const auto rowLimit = static_cast<std::size_t>(std::max(1.0F, (height - 180) / rowHeight));
    m_visibleRows = list ? std::min({count, maxRows, rowLimit}) : 0;
    m_offset = std::min(m_offset, count - m_visibleRows);
    if (m_visibleRows && m_index < count) {
      if (m_index < m_offset)
        m_offset = m_index;
      if (m_index >= m_offset + m_visibleRows)
        m_offset = m_index - m_visibleRows + 1;
    }
    const float w = std::min(340.0F, width - 24);
    const std::string title = selected ? selected->name : "Wi-Fi";
    const std::string message = m_personalSecurity == PersonalSecurity::Changed
        ? "WPA3 is no longer available for this selection. Choose the network again."
        : selected                ? (password ? "Enter the password for this network."
                                              : "This network is not encrypted. Continue only if you trust it.")
        : !status.radio           ? "Wi-Fi is off."
        : !status.message.empty() ? status.message
        : !status.canCreate       ? "Only saved networks are available. Sign in to add a network."
        : count == 0              ? "No networks found."
                                  : "Choose a network.";
    m_title->setText(title);
    m_title->setColor(colorForRole(ColorRole::OnSurface));
    m_title->setMaxWidth(w - 28);
    m_title->setMaxLines(1);
    m_title->measure(renderer);
    m_message->setText(message);
    m_message->setColor(colorForRole(ColorRole::OnSurfaceVariant));
    m_message->setMaxWidth(w - 28);
    m_message->measure(renderer);
    const float contentY = 48 + m_message->height();
    const float controlsY = contentY + static_cast<float>(m_visibleRows) * rowHeight + (password ? 48.0F : 0.0F);
    const float h = controlsY + 52;
    const auto bounds = placeGreeterPopup(anchor, w, h, width, height, false);
    m_panel->setVisible(true);
    m_panel->setPosition(bounds.x, bounds.y);
    m_panel->setSize(bounds.width, bounds.height);
    m_panel->setCardStyle(1, 1, true);
    auto style = m_panel->style();
    style.fill.a = 1;
    m_panel->setStyle(style);
    m_title->setPosition(14, 12);
    m_message->setPosition(14, 37);
    m_passwordArea->setVisible(password);
    m_passwordFrame->setVisible(password);
    m_passwordMask->setVisible(password);
    if (password) {
      for (auto* node : std::array<Node*, 2>{m_passwordFrame, m_passwordArea}) {
        node->setPosition(14, contentY);
        node->setSize(w - 28, 36);
      }
      m_passwordFrame->setStyle(
          {.fill = colorForRole(ColorRole::Surface),
           .border = colorForRole(m_passwordEditing ? ColorRole::Primary : ColorRole::OutlineVariant),
           .radius = 10,
           .borderWidth = 1,
           .shadowExclusionRadius = {}}
      );
      std::string mask;
      for (auto bullets = std::min<glong>(24, g_utf8_strlen(m_password.c_str(), -1)); bullets > 0; --bullets)
        mask += "•";
      m_passwordMask->setText(mask.empty() ? "Wi-Fi password" : mask);
      m_passwordMask->setColor(colorForRole(mask.empty() ? ColorRole::OnSurfaceVariant : ColorRole::OnSurface));
      m_passwordMask->setMaxWidth(w - 48);
      m_passwordMask->setMaxLines(1);
      m_passwordMask->measure(renderer);
      m_passwordMask->setPosition(24, contentY + (36 - m_passwordMask->height()) / 2);
    }
    for (std::size_t i = 0; i < m_rows.size(); ++i) {
      auto& row = m_rows[i];
      const bool visible = i < m_visibleRows;
      row.button->setVisible(visible);
      row.signal->setVisible(visible);
      row.lock->setVisible(false);
      row.check->setVisible(false);
      if (!visible)
        continue;
      const auto& current = status.networks[m_offset + i];
      row.key = current.key;
      const float y = contentY + rowHeight * static_cast<float>(i);
      const bool supported =
          current.saved || current.key.security == WifiSecurity::Open || current.key.security == WifiSecurity::Personal;
      row.button->setText(current.name + (supported ? "" : " — Unsupported"));
      row.button->setSelected(m_index == m_offset + i);
      row.button->setPosition(10, y);
      row.button->setSize(w - 20, rowHeight);
      row.button->setControlHeight(rowHeight);
      row.button->setPadding(0, 82, 0, 10);
      row.button->setMaxWidth(w - 20);
      row.button->layout(renderer);
      row.signal->setGlyph(signalGlyph(current.strength));
      row.lock->setVisible(current.key.security != WifiSecurity::Open);
      row.check->setVisible(current.connected);
      float x = w - 34;
      for (auto* glyph : {row.signal, row.lock, row.check}) {
        if (glyph->visible()) {
          glyph->setColor(colorForRole(m_index == m_offset + i ? ColorRole::OnPrimary : ColorRole::OnSurface));
          glyph->measure(renderer);
          glyph->setPosition(x, y + (rowHeight - glyph->height()) / 2);
          x -= 22;
        }
      }
    }
    const bool running = status.phase == WifiPhase::Connecting || status.phase == WifiPhase::Saving;
    m_join->setVisible((selected && m_personalSecurity != PersonalSecurity::Changed) || list);
    m_join->setText(selected ? "Join" : "Rescan");
    m_back->setVisible(true);
    m_back->setText(selected ? "Back" : running ? "Cancel" : "Close");
    for (auto [button, x] : {std::pair{m_join, w - 107}, std::pair{m_back, 12.0F}}) {
      button->setPosition(x, controlsY + 8);
      button->setSize(95, 34);
      button->setControlHeight(34);
      button->layout(renderer);
    }
  }
} // namespace greeter
