// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "chrome/browser/maintenance/maintenance_input.h"

#include <string>

#include "base/strings/utf_string_conversions.h"
#include "base/time/time.h"
#include "components/input/native_web_keyboard_event.h"
#include "content/public/browser/render_widget_host_view.h"
#include "content/public/browser/web_contents.h"
#include "third_party/blink/public/common/input/web_keyboard_event.h"
#include "third_party/blink/public/common/input/web_mouse_event.h"
#include "ui/events/keycodes/dom/dom_code.h"
#include "ui/events/keycodes/dom/dom_key.h"
#include "ui/gfx/geometry/point_f.h"

namespace chrome {
namespace maintenance {
namespace {

using blink::WebInputEvent;
using blink::WebKeyboardEvent;
using blink::WebMouseEvent;
using blink::WebPointerProperties;

// Platform-neutral key synthesis: events carry DOM-level identity only
// (dom_code / dom_key / text). Those fields drive the renderer's DOM
// KeyboardEvent construction on every platform. The native-code fields
// (windows_key_code / native_key_code) stay at their default zero: neither
// an X11 keysym nor a Windows VK corresponds to a synthetic event, and no
// consumer outside Windows-specific IME heuristics reads them.
// Builds and forwards one keyboard event. |text| (when non-null) populates
// the Char-event text field (max 4 UTF-16 units per WebKeyboardEvent).
void SendKeyboardEvent(content::RenderWidgetHost* host,
                       WebInputEvent::Type type,
                       ui::DomCode dom_code,
                       const ui::DomKey* dom_key,
                       const std::u16string* text) {
  input::NativeWebKeyboardEvent event(type,
                                      /*modifiers=*/WebInputEvent::kNoModifiers,
                                      base::TimeTicks::Now());
  event.dom_code = static_cast<int>(dom_code);
  if (dom_key)
    event.dom_key = *dom_key;  // DomKey converts to its uint32 encoding
  if (text) {
    // WebKeyboardEvent::text is std::array<char16_t, kTextLengthCap(4)>.
    for (size_t i = 0; i < text->size() && i < WebKeyboardEvent::kTextLengthCap;
         ++i) {
      event.text[i] = (*text)[i];
    }
  }
  event.os_event = nullptr;
  event.skip_if_unhandled = false;
  host->ForwardKeyboardEvent(event);
}

// One button-down event with modifier bits matching the pressed button.
void SendDown(content::RenderWidgetHost* host,
              float x,
              float y,
              WebPointerProperties::Button button,
              int click_count) {
  const gfx::PointF pos(x, y);
  WebMouseEvent down(WebInputEvent::Type::kMouseDown,
                     pos,
                     pos,
                     button,
                     click_count,
                     WebInputEvent::kNoModifiers,
                     base::TimeTicks::Now());
  down.UpdateEventModifiersToMatchButton();
  host->ForwardMouseEvent(down);
}

// One button-up event with modifier bits cleared for that button.
void SendUp(content::RenderWidgetHost* host,
            float x,
            float y,
            int click_count) {
  const gfx::PointF pos(x, y);
  WebMouseEvent up(WebInputEvent::Type::kMouseUp,
                   pos,
                   pos,
                   WebPointerProperties::Button::kNoButton,
                   click_count,
                   WebInputEvent::kNoModifiers,
                   base::TimeTicks::Now());
  up.UpdateEventModifiersToMatchButton();
  host->ForwardMouseEvent(up);
}

// Down + up pair for one click generation.
void SendMouseDownUp(content::RenderWidgetHost* host,
                     float x,
                     float y,
                     WebPointerProperties::Button button,
                     int click_count) {
  SendDown(host, x, y, button, click_count);
  SendUp(host, x, y, click_count);
}

WebPointerProperties::Button ToBlinkButton(MouseButton button) {
  switch (button) {
    case MouseButton::kLeft:
      return WebPointerProperties::Button::kLeft;
    case MouseButton::kMiddle:
      return WebPointerProperties::Button::kMiddle;
    case MouseButton::kRight:
      return WebPointerProperties::Button::kRight;
  }
  return WebPointerProperties::Button::kNoButton;
}

struct SpecialKeyInfo {
  const char* name;
  ui::DomCode dom_code;
  ui::DomKey dom_key;
};

// Protocol key names -> DOM code + DOM key. All enum members
// verified against ui/events/keycodes/dom/dom_code_data.inc and
// dom_key_data.inc in this tree.
const SpecialKeyInfo kSpecialKeys[] = {
    {"enter", ui::DomCode::ENTER, ui::DomKey::ENTER},
    {"tab", ui::DomCode::TAB, ui::DomKey::TAB},
    {"escape", ui::DomCode::ESCAPE, ui::DomKey::ESCAPE},
    {"backspace", ui::DomCode::BACKSPACE, ui::DomKey::BACKSPACE},
    {"delete", ui::DomCode::DEL, ui::DomKey::DEL},
    {"arrowup", ui::DomCode::ARROW_UP, ui::DomKey::ARROW_UP},
    {"arrowdown", ui::DomCode::ARROW_DOWN, ui::DomKey::ARROW_DOWN},
    {"arrowleft", ui::DomCode::ARROW_LEFT, ui::DomKey::ARROW_LEFT},
    {"arrowright", ui::DomCode::ARROW_RIGHT, ui::DomKey::ARROW_RIGHT},
    {"home", ui::DomCode::HOME, ui::DomKey::HOME},
    {"end", ui::DomCode::END, ui::DomKey::END},
    {"pageup", ui::DomCode::PAGE_UP, ui::DomKey::PAGE_UP},
    {"pagedown", ui::DomCode::PAGE_DOWN, ui::DomKey::PAGE_DOWN},
};

}  // namespace

// static
content::RenderWidgetHost* MaintenanceInput::GetTopLevelWidgetHost(
    content::WebContents* web_contents) {
  if (!web_contents)
    return nullptr;
  // GetTopLevelRenderWidgetHostView(): content/public/browser/web_contents.h
  // L649. GetRenderWidgetHost(): content/public/browser/
  // render_widget_host_view.h L92. Either may be null while the contents has
  // never been shown or after a renderer crash; callers must handle null.
  content::RenderWidgetHostView* view =
      web_contents->GetTopLevelRenderWidgetHostView();
  return view ? view->GetRenderWidgetHost() : nullptr;
}

// static
bool MaintenanceInput::ParseMouseButton(const std::string& name, MouseButton* out) {
  if (name == "left") {
    *out = MouseButton::kLeft;
    return true;
  }
  if (name == "middle") {
    *out = MouseButton::kMiddle;
    return true;
  }
  if (name == "right") {
    *out = MouseButton::kRight;
    return true;
  }
  return false;
}

// static
bool MaintenanceInput::ParseMouseAction(const std::string& name, MouseAction* out) {
  if (name == "move") {
    *out = MouseAction::kMove;
    return true;
  }
  if (name == "down") {
    *out = MouseAction::kDown;
    return true;
  }
  if (name == "up") {
    *out = MouseAction::kUp;
    return true;
  }
  if (name == "dblclick") {
    *out = MouseAction::kDoubleClick;
    return true;
  }
  return false;
}

// static
void MaintenanceInput::SendMouseMove(content::RenderWidgetHost* host, float x, float y) {
  const gfx::PointF pos(x, y);
  WebMouseEvent move(WebInputEvent::Type::kMouseMove,
                     pos,
                     pos,
                     WebPointerProperties::Button::kNoButton,
                     /*click_count=*/0,
                     WebInputEvent::kNoModifiers,
                     base::TimeTicks::Now());
  host->ForwardMouseEvent(move);
}

// static
void MaintenanceInput::SendMouseClick(content::RenderWidgetHost* host,
                                 float x,
                                 float y,
                                 MouseButton button,
                                 int click_count) {
  if (!host)
    return;
  SendMouseMove(host, x, y);
  SendMouseDownUp(host, x, y, ToBlinkButton(button), click_count);
}

// static
void MaintenanceInput::SendMouseButtonDown(content::RenderWidgetHost* host,
                                      float x,
                                      float y,
                                      MouseButton button,
                                      int click_count) {
  if (!host)
    return;
  SendDown(host, x, y, ToBlinkButton(button), click_count);
}

// static
void MaintenanceInput::SendMouseButtonUp(content::RenderWidgetHost* host,
                                    float x,
                                    float y,
                                    MouseButton button,
                                    int click_count) {
  if (!host)
    return;
  // A button-up event carries no pressed button (DOM 'button' == -1); the
  // |button| argument exists only for protocol symmetry.
  SendUp(host, x, y, click_count);
}

// static
void MaintenanceInput::SendMouseDoubleClick(content::RenderWidgetHost* host,
                                       float x,
                                       float y,
                                       MouseButton button) {
  if (!host)
    return;
  SendMouseMove(host, x, y);
  SendMouseDownUp(host, x, y, ToBlinkButton(button), /*click_count=*/1);
  // Second generation carries detail==2, which is what makes pages treat the
  // pair as a double click (DOM 'detail' on the second click event).
  SendMouseDownUp(host, x, y, ToBlinkButton(button), /*click_count=*/2);
}

// static
void MaintenanceInput::TypeText(content::RenderWidgetHost* host,
                           const std::string& text_utf8) {
  if (!host || text_utf8.empty())
    return;
  const std::u16string text = base::UTF8ToUTF16(text_utf8);
  for (const char16_t ch : text) {
    const std::u16string single(1, ch);
    // RawKeyDown first (sites gate on keydown), then Char carrying the text
    // (this is what actually inserts characters into focused fields), then
    // KeyUp -- the triplet a hardware keyboard produces.
    SendKeyboardEvent(host, WebInputEvent::Type::kRawKeyDown,
                      ui::DomCode::NONE, nullptr, nullptr);
    SendKeyboardEvent(host, WebInputEvent::Type::kChar, ui::DomCode::NONE,
                      &ui::DomKey::FromCharacter(static_cast<uint32_t>(ch)),
                      &single);
    SendKeyboardEvent(host, WebInputEvent::Type::kKeyUp, ui::DomCode::NONE,
                      nullptr, nullptr);
  }
}

// static
bool MaintenanceInput::PressKey(content::RenderWidgetHost* host,
                           const std::string& key_name) {
  if (!host)
    return false;
  std::string name = key_name;
  for (char& c : name) {
    if (c >= 'a' && c <= 'z')
      c = static_cast<char>(c - ('a' - 'A'));
  }
  // Tolerate a few common spellings.
  if (name == "ESC")
    name = "ESCAPE";
  else if (name == "DEL")
    name = "DELETE";
  else if (name == "PGUP")
    name = "PAGEUP";
  else if (name == "PGDN")
    name = "PAGEDOWN";
  else if (name == "RETURN")
    name = "ENTER";

  for (const SpecialKeyInfo& info : kSpecialKeys) {
    if (name == info.name) {
      SendKeyboardEvent(host, WebInputEvent::Type::kRawKeyDown,
                        info.dom_code, &info.dom_key,
                        nullptr);
      SendKeyboardEvent(host, WebInputEvent::Type::kKeyUp,
                        info.dom_code, &info.dom_key,
                        nullptr);
      return true;
    }
  }
  return false;
}

}  // namespace maintenance
}  // namespace chrome