#include "greeter/ui/greeter_components.h"

#include "render/core/renderer.h"
#include "render/scene/image_node.h"
#include "render/scene/input_area.h"
#include "render/scene/node.h"
#include "render/scene/rect_node.h"
#include "ui/controls/box.h"
#include "ui/controls/button.h"
#include "ui/controls/glyph.h"
#include "ui/controls/input.h"
#include "ui/controls/label.h"
#include "ui/palette.h"
#include "ui/style.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <memory>
#include <optional>
#include <unistd.h>
#include <vector>

namespace {
  template <class T> T* create(Node& scene, int z = 6) {
    auto node = std::make_unique<T>();
    auto* ptr = node.get();
    ptr->setZIndex(z);
    scene.addChild(std::move(node));
    return ptr;
  }
  void label(
      Label* node, Renderer& renderer, std::string_view value, float x, float y, float size, Color color,
      float width = 0, FontWeight weight = FontWeight::Normal, int lines = 1
  ) {
    node->setText(value);
    node->setFontSize(size);
    node->setColor(color);
    node->setFontWeight(weight);
    node->setMaxWidth(width);
    node->setMaxLines(lines);
    node->measure(renderer);
    node->setPosition(x, y);
    node->setVisible(true);
  }
  void rect(
      RectNode* node, float x, float y, float w, float h, Color fill, float radius, Color border = {},
      float borderWidth = 0
  ) {
    node->setVisible(true);
    node->setPosition(x, y);
    node->setSize(w, h);
    node->setStyle(
        {.fill = fill,
         .border = border,
         .radius = radius * Style::cornerRadiusScale(),
         .borderWidth = borderWidth,
         .shadowExclusionRadius = {}}
    );
  }
} // namespace
void greeter::applyComponentTransform(Node& node, const LayoutRect& bounds, const ComponentTransform& transform) {
  const float cx = bounds.x + bounds.width / 2, cy = bounds.y + bounds.height / 2;
  const float nx = node.x() + node.width() / 2, ny = node.y() + node.height() / 2;
  const float sx = transform.scale * (transform.flipX ? -1.0F : 1.0F);
  const float sy = transform.scale * (transform.flipY ? -1.0F : 1.0F);
  const float dx = (nx - cx) * sx, dy = (ny - cy) * sy;
  const float cosine = std::cos(transform.rotation), sine = std::sin(transform.rotation);
  node.setRotation(transform.rotation);
  node.setScale(sx, sy);
  node.setTranslate(cx + cosine * dx - sine * dy - nx, cy + sine * dx + cosine * dy - ny);
}

void GreeterLoginPanel::applyTransform(
    const greeter::LayoutRect& bounds, const greeter::ComponentTransform& transform
) {
  for (Node* node : std::array<Node*, 13>{
           m_nodes.background, m_nodes.input, m_nodes.submit, m_nodes.feedback, m_nodes.name, m_title, m_subtitle,
           m_prompt, m_hostGlyph, m_avatar, m_capsLockLabel, m_capsLockGlyph, m_inputFrame
       })
    greeter::applyComponentTransform(*node, bounds, transform);
}

std::array<const Node*, 2> GreeterChrome::keyboardNodes() const { return {m_keyboard, m_keyboardGlyph}; }

void GreeterChrome::applyKeyboardTransform(
    const greeter::LayoutRect& bounds, const greeter::ComponentTransform& transform
) {
  greeter::applyComponentTransform(*m_keyboard, bounds, transform);
  greeter::applyComponentTransform(*m_keyboardGlyph, bounds, transform);
}

GreeterLoginPanel::GreeterLoginPanel(Node& scene, LoginPanelNodes nodes) : m_nodes(nodes) {
  m_inputFrame = create<RectNode>(scene, 5);
  m_inputFrame->setHitTestVisible(false);
  m_inputFrame->setVisible(false);
  m_nodes.input->setOnFocusGain([this] { updateInputFrame(); });
  m_nodes.input->setOnFocusLoss([this] { updateInputFrame(); });
  m_title = create<Label>(scene);
  m_subtitle = create<Label>(scene);
  m_prompt = create<Label>(scene);
  m_capsLockLabel = create<Label>(scene);
  m_capsLockGlyph = create<Glyph>(scene);
  m_capsLockGlyph->setGlyph("arrow-big-up-line");
  m_capsLockGlyph->setGlyphSize(12);
  m_capsLockGlyph->setHitTestVisible(false);
  m_hostGlyph = create<Glyph>(scene);
  m_hostGlyph->setHitTestVisible(false);
  std::array<char, 256> hostname{};
  if (gethostname(hostname.data(), hostname.size() - 1) == 0)
    m_hostname = hostname.data();
  m_avatar = create<RectNode>(scene, 6);
  m_avatar->setHitTestVisible(false);
  m_nodes.background->setZIndex(4);
}
GreeterLoginPanel::~GreeterLoginPanel() {
  m_nodes.input->setOnFocusGain({});
  m_nodes.input->setOnFocusLoss({});
}

void GreeterLoginPanel::updateInputFrame() {
  const bool focused = m_nodes.input->inputArea()->focused();
  auto fill = colorForRole(ColorRole::OnSurface);
  fill.a *= .28F;
  m_inputFrame->setStyle(
      {.fill = fill,
       .border = colorForRole(
           m_inputError  ? ColorRole::Error
               : focused ? ColorRole::Secondary
                         : ColorRole::OutlineVariant
       ),
       .radius = m_inputFrame->height() / 2,
       .borderWidth = focused             ? Style::focusRingWidth
           : Style::inputBordersEnabled() ? Style::borderWidth
                                          : 0,
       .shadowExclusionRadius = {}}
  );
}

float GreeterLoginPanel::measure(Renderer& renderer, float width, float availableHeight, const LoginPanelView& view) {
  m_nodes.feedback->setTextAlign(view.stacked ? TextAlign::Center : TextAlign::Start);
  if (view.stacked) {
    label(
        m_prompt, renderer, view.prompt, 0, 0, 13, colorForRole(ColorRole::OnSurface), width - 24, FontWeight::Medium, 2
    );
    label(
        m_nodes.feedback, renderer, view.feedback, 0, 0, 12,
        colorForRole(view.error ? ColorRole::Error : ColorRole::OnSurfaceVariant), width - 24, FontWeight::Medium, 3
    );
    // Wrapped feedback extends below the form; keep the approved idle geometry.
    if (!view.passwordStep)
      return 144;
    const auto idle = renderer.measureText(stackedPasswordHint, 12, m_nodes.feedback->font(), width - 24, 3);
    const float idleHeight = std::max(idle.bottom - idle.top, idle.inkBottom - idle.inkTop);
    return 126 + std::max(18.0F, std::round(idleHeight));
  }
  m_dense = availableHeight < 600;
  m_padding = view.minimal || m_dense ? 24 : 32;
  const float contentW = std::max(1.0F, width - 2 * m_padding);
  label(
      m_prompt, renderer, view.prompt, 0, 0, 13, colorForRole(ColorRole::OnSurface), contentW, FontWeight::Medium,
      m_dense ? 2 : 3
  );
  const float extra = std::max(0.0F, m_prompt->height() - 18);
  label(
      m_nodes.feedback, renderer, view.feedback, 0, 0, 12,
      colorForRole(view.error ? ColorRole::Error : ColorRole::OnSurfaceVariant), contentW, FontWeight::Normal,
      m_dense ? 2 : 4
  );
  const float feedbackH = view.feedback.empty() ? 0 : m_nodes.feedback->height();
  m_inputH = m_dense ? 40 : (view.minimal ? 44 : 48);
  m_buttonH = m_dense ? 40 : 48;
  if (view.minimal) {
    m_identityY = 24;
    m_identityH = 48;
    m_promptY = m_dense ? 82 : 102;
    m_inputY = m_promptY + 24 + extra;
    m_feedbackY = m_inputY + m_inputH + 12;
    m_buttonY = m_inputY + m_inputH + (feedbackH ? 12 + feedbackH + 32 : 28);
    m_sessionY = 0;
  } else {
    m_identityY = m_dense ? 64 : 112;
    m_identityH = m_dense ? 48 : 64;
    m_promptY = m_identityY + m_identityH + 24;
    m_inputY = m_promptY + 25 + extra;
    m_feedbackY = m_inputY + m_inputH + 12;
    // Account search replaces the identity row without collapsing the form.
    // Keep the card and its controls anchored while switching accounts.
    m_sessionY = std::max(m_dense ? 244.0F : 332.0F, m_feedbackY + feedbackH + 16);
    m_buttonY = m_sessionY + (m_dense ? 46 : 56);
  }
  return m_buttonY + m_buttonH + m_padding;
}
void GreeterLoginPanel::placeStackedNotices(float width, float height, std::initializer_list<const Node*> controls) {
  using greeter::LayoutRect;
  constexpr float gap = 4;
  const auto rect = [](const Node& node) {
    float left, top, right, bottom;
    Node::transformedBounds(&node, left, top, right, bottom);
    return LayoutRect{left, top, right - left, bottom - top, node.visible()};
  };
  std::vector<LayoutRect> occupied;
  for (const auto* node : controls)
    if (node && node->visible())
      occupied.push_back(rect(*node));
  const auto fits = [&](const LayoutRect& row, const std::vector<LayoutRect>& obstacles) {
    return row.x >= 0
        && row.x + row.width <= width
        && row.y >= 0
        && row.y + row.height <= height
        && std::ranges::none_of(obstacles, [&](const auto& obstacle) {
             return greeter::rectanglesOverlap(row, obstacle, gap);
           });
  };
  const auto place = [&](LayoutRect row, const std::vector<LayoutRect>& obstacles) -> std::optional<float> {
    if (fits(row, obstacles))
      return row.y;
    const float preferred = row.y;
    const auto fitsAt = [&](float y) {
      row.y = y;
      return fits(row, obstacles);
    };
    std::optional<float> best;
    for (const auto& obstacle : obstacles) {
      for (const float y : {obstacle.y - gap - row.height, obstacle.y + obstacle.height + gap})
        if (fitsAt(y) && (!best || std::abs(y - preferred) < std::abs(*best - preferred)))
          best = y;
    }
    for (const float y : {0.0F, height - row.height})
      if (fitsAt(y) && (!best || std::abs(y - preferred) < std::abs(*best - preferred)))
        best = y;
    return best;
  };
  const auto move = [](Node& node, float dy, float dx = 0) {
    float x0, y0, x1, y1;
    Node::mapFromScene(node.parent(), 0, 0, x0, y0);
    Node::mapFromScene(node.parent(), dx, dy, x1, y1);
    node.setTranslate(node.translateX() + x1 - x0, node.translateY() + y1 - y0);
  };
  const auto field = rect(*m_nodes.input);
  occupied.push_back(rect(*m_avatar));
  occupied.push_back(rect(*m_nodes.name));
  occupied.push_back(field);
  occupied.push_back(rect(*m_nodes.submit));
  std::vector<LayoutRect> critical{field};
  const auto placeText = [&](Node& node) {
    if (!node.visible())
      return;
    auto row = rect(node);
    const float scale = std::min({1.0F, width / std::max(1.0F, row.width), height / std::max(1.0F, row.height)});
    if (scale < 1) {
      node.setScale(node.scaleX() * scale, node.scaleY() * scale);
      row = rect(node);
    }
    auto target = row;
    target.x = std::clamp(row.x, 0.0F, std::max(0.0F, width - row.width));
    auto y = place(target, occupied);
    // Taller messages may sit farther away before a nearby overlap is preferred.
    const float reach = 128 + 4 * row.height;
    if (!y || std::max(*y - field.y - field.height, field.y - *y - row.height) > reach) {
      // Errors and prompts are never hidden: cover other controls, but not the field if possible.
      target.y = std::clamp(row.y, 0.0F, std::max(0.0F, height - row.height));
      y = place(target, critical).value_or(target.y);
      node.setZIndex(11);
    }
    move(node, *y - row.y, target.x - row.x);
    occupied.push_back(rect(node));
    critical.push_back(occupied.back());
  };
  placeText(*m_prompt);
  placeText(*m_nodes.feedback);
  if (m_capsLockLabel->visible()) {
    const auto label = rect(*m_capsLockLabel), glyph = rect(*m_capsLockGlyph);
    const float x = std::min(label.x, glyph.x), y = std::min(label.y, glyph.y);
    const LayoutRect row{
        x, y, std::max(label.x + label.width, glyph.x + glyph.width) - x,
        std::max(label.y + label.height, glyph.y + glyph.height) - y, true
    };
    if (const auto top = place(row, occupied)) {
      move(*m_capsLockLabel, *top - y);
      move(*m_capsLockGlyph, *top - y);
    } else {
      m_capsLockLabel->setVisible(false);
      m_capsLockGlyph->setVisible(false);
    }
  }
}

LoginPanelGeometry
GreeterLoginPanel::layout(Renderer& renderer, const greeter::LayoutRect& bounds, const LoginPanelView& view) {
  const auto placeCapsLock = [&](float x, float y, float width, bool centre) {
    const bool visible = view.capsLock && !view.identitySearch;
    m_capsLockGlyph->setVisible(visible);
    m_capsLockLabel->setVisible(visible);
    if (!visible)
      return;
    const auto colour = colorForRole(ColorRole::Primary);
    m_capsLockGlyph->setColor(colour);
    m_capsLockGlyph->measure(renderer);
    const float icon = m_capsLockGlyph->width() + 5;
    label(m_capsLockLabel, renderer, "Caps Lock is on", 0, y, 12, colour, width - icon);
    const float left = x + (centre ? (width - icon - m_capsLockLabel->width()) / 2 : 0);
    m_capsLockGlyph->setPosition(left, y + (m_capsLockLabel->height() - m_capsLockGlyph->height()) / 2);
    m_capsLockLabel->setPosition(left + icon, y);
  };
  m_prompt->setZIndex(6);
  m_nodes.feedback->setZIndex(6);
  if (view.stacked) {
    const auto geometry = greeter::placeStackedLogin(bounds, view.showSubmit);
    const auto& [avatar, name, input, submit] = geometry;
    const float centre = name.x + name.width / 2;
    for (Node* n : std::array<Node*, 4>{m_nodes.background, m_title, m_subtitle, m_hostGlyph})
      n->setVisible(false);
    label(
        m_nodes.name, renderer, view.name, 0, 0, 16, colorForRole(ColorRole::OnSurface), name.width, FontWeight::Bold
    );
    m_nodes.name->setPosition(centre - m_nodes.name->width() / 2, name.y + (name.height - m_nodes.name->height()) / 2);
    m_nodes.name->setVisible(!view.identitySearch);
    auto prompt = std::string_view(view.prompt);
    const auto last = prompt.find_last_not_of(" \t\r\n");
    prompt = last == std::string_view::npos ? std::string_view{} : prompt.substr(0, last + 1);
    const bool showPrompt = view.passwordStep && !prompt.empty() && prompt != "Password" && prompt != "Password:";
    m_prompt->setVisible(showPrompt && !view.identitySearch);
    m_prompt->setPosition(centre - m_prompt->width() / 2, avatar.y - m_prompt->height() - 5);
    m_nodes.input->setVisible(view.passwordStep && !view.identitySearch);
    m_nodes.input->setControlHeight(input.height);
    m_nodes.input->setFontSize(14);
    m_nodes.input->setHorizontalPadding(9);
    m_nodes.input->setFrameVisible(false);
    m_inputFrame->setVisible(m_nodes.input->visible());
    m_inputFrame->setPosition(input.x, input.y);
    m_inputFrame->setSize(input.width, input.height);
    m_inputError = view.error;
    updateInputFrame();
    m_nodes.input->setPosition(input.x, input.y);
    m_nodes.input->setSize(input.width, input.height);
    m_nodes.input->layout(renderer);
    m_nodes.input->setInvalid(view.error);
    m_nodes.feedback->setVisible(!view.feedback.empty() && !view.identitySearch);
    const float aboveForm = avatar.y - (m_prompt->visible() ? m_prompt->height() + 5 : 0);
    placeCapsLock(name.x, 0, name.width, true);
    if (m_capsLockLabel->visible()) {
      const float top = aboveForm - 8 - std::max(m_capsLockLabel->height(), m_capsLockGlyph->height());
      const float mid = top + std::max(m_capsLockLabel->height(), m_capsLockGlyph->height()) / 2;
      m_capsLockGlyph->setPosition(m_capsLockGlyph->x(), mid - m_capsLockGlyph->height() / 2);
      m_capsLockLabel->setPosition(m_capsLockLabel->x(), mid - m_capsLockLabel->height() / 2);
    }
    m_nodes.feedback->setPosition(centre - m_nodes.feedback->width() / 2, bounds.y + 126);
    m_nodes.submit->setVisible(submit.visible && !view.identitySearch);
    m_nodes.submit->setText("");
    m_nodes.submit->setGlyph("arrow-right");
    m_nodes.submit->setGlyphSize(16);
    m_nodes.submit->setTooltip("Sign in");
    m_nodes.submit->setVariant(ButtonVariant::Outline);
    auto submitPalette = Button::defaultPalette(ButtonVariant::Outline);
    submitPalette.normal.bg = clearColorSpec();
    submitPalette.normal.border = colorSpecFromRole(ColorRole::OnSurface);
    submitPalette.hover.border = submitPalette.normal.border;
    m_nodes.submit->setCustomPalette(submitPalette);
    m_nodes.submit->setPadding(0);
    m_nodes.submit->setControlHeight(submit.height);
    m_nodes.submit->setRadius(submit.height / 2);
    m_nodes.submit->setPosition(submit.x, submit.y);
    m_nodes.submit->setSize(submit.width, submit.height);
    m_nodes.submit->layout(renderer);
    rect(
        m_avatar, avatar.x, avatar.y, avatar.width, avatar.height, colorForRole(ColorRole::Secondary, .14F),
        avatar.width / 2 / Style::cornerRadiusScale()
    );
    m_avatar->setVisible(!view.identitySearch);
    return {name, {}, avatar.x, avatar.y, avatar.width};
  }
  const float x = bounds.x + m_padding, y = bounds.y, cw = bounds.width - 2 * m_padding;
  m_nodes.background->setVisible(true);
  m_nodes.background->setPosition(bounds.x, y);
  m_nodes.background->setSize(bounds.width, bounds.height);
  m_nodes.background->setStyle(
      {.fill = colorForRole(ColorRole::SurfaceContainer),
       .border = colorForRole(ColorRole::OutlineVariant),
       .radius = 24 * Style::cornerRadiusScale(),
       .borderWidth = 1,
       .shadowExclusionRadius = {}}
  );
  if (view.minimal) {
    m_title->setVisible(false);
    m_nodes.name->setVisible(true);
    label(
        m_nodes.name, renderer, view.name, x + 54, y + 25, 18, colorForRole(ColorRole::OnSurface), cw - 54,
        FontWeight::Medium
    );
    const bool hasHostname = !m_hostname.empty();
    m_hostGlyph->setVisible(hasHostname);
    if (hasHostname) {
      m_hostGlyph->setGlyph("device-desktop");
      m_hostGlyph->setGlyphSize(12);
      m_hostGlyph->setColor(colorForRole(ColorRole::OnSurfaceVariant));
      m_hostGlyph->measure(renderer);
      m_hostGlyph->setPosition(x + 54, y + 56);
    }
    const float subtitleX = x + 54 + (hasHostname ? 18 : 0);
    label(
        m_subtitle, renderer, hasHostname ? m_hostname : "Welcome back", subtitleX, y + 54, 12,
        colorForRole(ColorRole::OnSurfaceVariant), x + cw - subtitleX
    );
  } else {
    m_hostGlyph->setVisible(false);
    label(
        m_title, renderer, "Welcome back", x, y + (m_dense ? 20 : 31), m_dense ? 24 : 28,
        colorForRole(ColorRole::OnSurface), cw, FontWeight::Medium
    );
    label(
        m_subtitle, renderer, m_hostname.empty() ? "Sign in to your desktop" : "Sign in to " + m_hostname, x,
        y + (m_dense ? 46 : 76), m_dense ? 11 : 14, colorForRole(ColorRole::OnSurfaceVariant), cw
    );
    m_nodes.name->setVisible(false);
  }
  m_prompt->setVisible(view.passwordStep || !view.minimal);
  m_prompt->setPosition(x, y + m_promptY);
  m_nodes.input->setVisible(view.passwordStep || !view.minimal);
  m_nodes.input->setControlHeight(m_inputH);
  m_nodes.input->setFontSize(15);
  m_inputFrame->setVisible(false);
  m_nodes.input->setFrameVisible(true);
  m_nodes.input->setFrameRadius(12 * Style::cornerRadiusScale());
  m_nodes.input->setPosition(x, y + m_inputY);
  m_nodes.input->setSize(cw, m_inputH);
  m_nodes.input->layout(renderer);
  m_nodes.input->setInvalid(view.error);
  m_nodes.feedback->setVisible(!view.feedback.empty());
  m_nodes.feedback->setPosition(x, y + m_feedbackY);
  m_nodes.submit->setVisible(true);
  m_nodes.submit->setText(view.passwordStep ? (view.busy ? "Signing in…" : "Sign in") : "Continue");
  m_nodes.submit->setVariant(ButtonVariant::Primary);
  m_nodes.submit->setFontSize(14);
  m_nodes.submit->setControlHeight(m_buttonH);
  m_nodes.submit->setRadius(12 * Style::cornerRadiusScale());
  m_nodes.submit->setPosition(x, y + m_buttonY);
  m_nodes.submit->setSize(cw, m_buttonH);
  m_nodes.submit->layout(renderer);
  placeCapsLock(x, y + m_buttonY + m_buttonH + 4, cw, false);
  const float avatarSize = view.minimal ? 40 : (m_dense ? 32 : 38);
  const float avatarX = x + (view.minimal ? 0 : 13), avatarY = y + m_identityY + (m_identityH - avatarSize) / 2;
  rect(m_avatar, avatarX, avatarY, avatarSize, avatarSize, colorForRole(ColorRole::Secondary, 0.14F), avatarSize / 2);
  m_avatar->setVisible(!view.identitySearch);
  return {
      {x, y + m_identityY, cw, m_identityH, !view.minimal},
      {x, y + m_sessionY, cw, m_dense ? 36.0F : 40.0F, !view.minimal},
      avatarX,
      avatarY,
      avatarSize
  };
}

GreeterChrome::GreeterChrome(Node& scene) {
  m_keyboard = create<Label>(scene);
  m_keyboardGlyph = create<Glyph>(scene);
  m_keyboardGlyph->setHitTestVisible(false);
  m_orbit1 = create<RectNode>(scene, 2);
  m_orbit2 = create<RectNode>(scene, 2);
  m_orbit1->setHitTestVisible(false);
  m_orbit2->setHitTestVisible(false);
}
void GreeterChrome::layout(
    Renderer& renderer, const greeter::GreeterLayout& layout, ImageNode& logo, bool hasLogo,
    std::string_view keyboardName, float width, float height, bool wallpaper
) {
  using Id = greeter::GreeterComponent;
  const auto placeGlyph = [&](Glyph* glyph, std::string_view name, float x, float y, float size) {
    glyph->setVisible(true);
    glyph->setGlyph(name);
    glyph->setGlyphSize(size);
    glyph->setColor(colorForRole(ColorRole::OnSurfaceVariant));
    glyph->measure(renderer);
    glyph->setPosition(x, y);
  };
  for (auto* orbit : {m_orbit1, m_orbit2})
    orbit->setVisible(!wallpaper && !layout.narrow);
  if (!wallpaper && !layout.narrow) {
    rect(
        m_orbit1, -width * .28F, height * .13F, width * .83F, width * .83F, clearColor(), width,
        colorForRole(ColorRole::Secondary, .045F), 1
    );
    rect(
        m_orbit2, -width * .27F, height * .16F, width * .78F, width * .78F, clearColor(), width,
        colorForRole(ColorRole::Secondary, .035F), 1
    );
  }
  const auto& brand = layout[Id::Branding];
  logo.setVisible(brand.visible && hasLogo);
  if (brand.visible && hasLogo) {
    logo.setPosition(brand.x, brand.y);
    logo.setSize(28, 28);
  }
  const auto& keyboard = layout[Id::Keyboard];
  m_keyboard->setVisible(keyboard.visible && !keyboardName.empty());
  m_keyboardGlyph->setVisible(m_keyboard->visible());
  if (m_keyboard->visible()) {
    label(
        m_keyboard, renderer, keyboardName, keyboard.x + 36, keyboard.y, 13, colorForRole(ColorRole::OnSurfaceVariant),
        std::max(1.0F, keyboard.width - 48)
    );
    m_keyboard->setBaselineMode(LabelBaselineMode::InkCentered);
    m_keyboard->measure(renderer);
    placeGlyph(m_keyboardGlyph, "keyboard", keyboard.x, keyboard.y, 16);
    const float groupWidth = m_keyboardGlyph->width() + 8 + m_keyboard->width();
    const float left = keyboard.x + (keyboard.width - groupWidth) / 2;
    m_keyboard->setPosition(
        left + m_keyboardGlyph->width() + 8, keyboard.y + (keyboard.height - m_keyboard->height()) / 2
    );
    m_keyboardGlyph->setPosition(left, keyboard.y + (keyboard.height - m_keyboardGlyph->height()) / 2);
  }
}
