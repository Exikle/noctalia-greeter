#pragma once

#include "greeter/wifi_service.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>

class Box;
class Button;
class Glyph;
class RectNode;
class InputArea;
class Label;
class Node;
class Renderer;

namespace greeter {
  struct LayoutRect;

  class WifiMenu {
  public:
    WifiMenu(Node& scene, WifiService& service, std::function<void()> relayout, std::function<void()> dismiss);
    ~WifiMenu();
    bool refreshPasswordSelection();
    void open();
    void close();
    void layout(Renderer& renderer, const LayoutRect& anchor, float width, float height);
    bool contains(float x, float y) const;
    bool isOpen() const noexcept { return m_open; }
    InputArea* focusTarget() const;
    InputArea* passwordTarget() const;
    bool needsLoginConfirmation() const;
    void escape();
    void editPassword(std::uint32_t sym, std::uint32_t codepoint, std::uint32_t modifiers);
    bool move(int delta);
    bool scroll(int delta);
    void setPointerHeld(bool held) { m_pointerHeld = held; }
    void activate();

  private:
    void select(const WifiNetworkKey& key);
    void back();
    void join();
    void clearPassword();
    struct Row {
      Button* button;
      Glyph* signal;
      Glyph* lock;
      Glyph* check;
      WifiNetworkKey key;
    };
    WifiService& m_service;
    std::function<void()> m_relayout, m_dismiss;
    Box* m_panel;
    Label* m_title;
    Label* m_message;
    RectNode* m_passwordFrame;
    Label* m_passwordMask;
    InputArea* m_passwordArea;
    std::string m_password;
    bool m_passwordEditing = false;
    Button* m_join;
    Button* m_back;
    std::vector<Row> m_rows;
    std::optional<WifiNetworkKey> m_selected, m_highlighted;
    enum class PersonalSecurity { Any, SaeOnly, Changed };
    PersonalSecurity m_personalSecurity = PersonalSecurity::Any;
    enum class ListControl { Network, Rescan, Close };
    ListControl m_listControl = ListControl::Network;
    bool m_pointerHeld = false;
    std::size_t m_networkCount = 0;
    std::size_t m_index = 0, m_offset = 0, m_visibleRows = 0;
    bool m_open = false, m_showingList = false;
  };
} // namespace greeter
