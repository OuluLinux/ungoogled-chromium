// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef CHROME_BROWSER_MAINTENANCE_INPUT_H_
#define CHROME_BROWSER_MAINTENANCE_INPUT_H_

#include <string>

#include "content/public/browser/render_widget_host.h"

namespace content {
class WebContents;
}

namespace chrome {
namespace maintenance {

// Mouse buttons accepted by the maintenance protocol ("left"|"middle"|"right").
enum class MouseButton {
  kLeft,
  kMiddle,
  kRight,
};

// Mouse action types accepted by the protocol's "mouse" command
// ("move"|"down"|"up"|"dblclick").
enum class MouseAction {
  kMove,
  kDown,
  kUp,
  kDoubleClick,
};

// MaintenanceInput synthesizes REAL user input by building blink::WebMouseEvent /
// input::NativeWebKeyboardEvent objects and injecting them through
// content::RenderWidgetHost::ForwardMouseEvent() / ForwardKeyboardEvent()
// (content/public/browser/render_widget_host.h L193-198, public virtuals
// implemented by RenderWidgetHostImpl). That is exactly the entry point the
// platform view layer uses when the OS delivers hardware events, so the
// renderer sees ordinary trusted input flowing through the full
// InputRouter/disposition pipeline -- no DevTools, no injected page globals,
// no special event flags.
//
// Coordinate space: positions are in widget coordinate space scaled by the
// page's zoom factors, i.e. exactly what CDP computes in
// InputHandler::CreateWebMouseEvent()/ScaleFactor()
// (content/browser/devtools/protocol/input_handler.cc L94-96, L552,
// L1673-1699): widget_pos = viewport_css_px * visualViewport_scale_factor.
// Browser-level page zoom (Ctrl+=) is NOT accounted for because this tree
// exposes no public accessor for it (see README "Known limitations").
class MaintenanceInput {
 public:
  // Returns the RenderWidgetHost of |web_contents|' top-level view, or nullptr
  // if the web contents has no live top-level render widget host view (e.g.
  // it was never shown).
  static content::RenderWidgetHost* GetTopLevelWidgetHost(
      content::WebContents* web_contents);

  // Parses a protocol button name; returns false for unknown names.
  static bool ParseMouseButton(const std::string& name, MouseButton* out);

  // Parses a protocol mouse-action name; returns false for unknown names.
  static bool ParseMouseAction(const std::string& name, MouseAction* out);

  // Moves the (virtual) cursor to (x, y) in widget space.
  static void SendMouseMove(content::RenderWidgetHost* host, float x, float y);

  // Full click sequence at (x, y): move, button down, button up.
  // |click_count| is passed through as the DOM detail/click count.
  static void SendMouseClick(content::RenderWidgetHost* host,
                             float x,
                             float y,
                             MouseButton button,
                             int click_count);

  // Single button-down / button-up events (protocol "mouse" command types
  // "down"/"up"). Modifier bits are set/reset to match the button state via
  // UpdateEventModifiersToMatchButton(), exactly like hardware events.
  static void SendMouseButtonDown(content::RenderWidgetHost* host,
                                  float x,
                                  float y,
                                  MouseButton button,
                                  int click_count);
  static void SendMouseButtonUp(content::RenderWidgetHost* host,
                                float x,
                                float y,
                                MouseButton button,
                                int click_count);

  // Double-click sequence: move, then two down/up pairs where the second
  // pair carries click_count == 2 (what browsers generate for a real double
  // click).
  static void SendMouseDoubleClick(content::RenderWidgetHost* host,
                                   float x,
                                   float y,
                                   MouseButton button);

  // Types |text_utf8| character by character as RawKeyDown + Char + KeyUp
  // triplets carrying the text, like a hardware keyboard would. Characters
  // beyond what a simple VK map covers still produce Char events with the
  // correct text, so insertion works even where the VK code is approximated.
  static void TypeText(content::RenderWidgetHost* host,
                       const std::string& text_utf8);

  // Presses and releases a single special key by protocol name (enter, tab,
  // escape, backspace, delete, arrowup, arrowdown, arrowleft, arrowright,
  // home, end, pageup, pagedown). Returns false for unknown names. Sends no
  // Char event (these keys produce no text).
  static bool PressKey(content::RenderWidgetHost* host,
                       const std::string& key_name);
};

}  // namespace maintenance
}  // namespace chrome

#endif  // CHROME_BROWSER_MAINTENANCE_INPUT_H_