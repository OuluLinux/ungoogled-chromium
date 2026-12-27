// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "chrome/browser/maintenance/maintenance_controller.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <memory>
#include <string>
#include <utility>

#include "base/functional/bind.h"
#include "base/json/json_writer.h"
#include "base/location.h"
#include "base/logging.h"
#include "base/strings/utf_string_conversions.h"
#include "base/time/time.h"
#include "chrome/browser/maintenance/maintenance_dom_agent.h"
#include "chrome/browser/maintenance/maintenance_input.h"
#include "chrome/browser/maintenance/maintenance_session.h"
#include "chrome/browser/ui/browser_window/public/browser_collection.h"
#include "chrome/browser/ui/browser_window/public/browser_window_interface.h"
#include "chrome/browser/ui/browser_window/public/global_browser_collection.h"
#include "chrome/browser/ui/tabs/tab_strip_model.h"
#include "content/public/browser/navigation_controller.h"
#include "content/public/browser/render_frame_host.h"
#include "content/public/browser/web_contents.h"
#include "url/gurl.h"

namespace chrome {
namespace maintenance {
namespace {

constexpr size_t kMaxSelectorBytes = 4096;
constexpr size_t kMaxTypedTextBytes = 8192;
constexpr int kMinIntervalMs = 100;
constexpr int kMaxIntervalMs = 60000;

// Builds {"req":req,"ok":true} plus optional payload fields.
base::DictValue MakeOk(int req) {
  base::DictValue dict;
  dict.Set("req", req);
  dict.Set("ok", true);
  return dict;
}

// Pulls a finite double out of a DOM-result Value dict, with fallback.
// (No positivity filtering: coordinates may legitimately be <= 0.)
double GetDoubleOr(const base::Value& value,
                   const char* key,
                   double fallback) {
  if (!value.is_dict())
    return fallback;
  const base::DictValue* dict = value.GetIfDict();
  if (!dict)
    return fallback;
  const std::optional<double> d = dict->FindDouble(key);
  if (!d.has_value() || !std::isfinite(*d))
    return fallback;
  return *d;
}

std::u16string TitleAsUtf16(content::WebContents* wc) {
  return wc ? wc->GetTitle() : std::u16string();
}

}  // namespace

MaintenanceController::MaintenanceController() {
  // GlobalBrowserCollection is initialized during Chrome startup; observe it
  // so browser create/close events immediately refresh the registry. This
  // constructor therefore must run after startup features are live (see
  // maintenance_config.h / README wiring plan).
  collection_observation_.Observe(GlobalBrowserCollection::GetInstance());
}

MaintenanceController::~MaintenanceController() = default;

void MaintenanceController::OnBrowserCreated(BrowserWindowInterface* browser) {
  SyncRegistry();
}

void MaintenanceController::OnBrowserClosed(BrowserWindowInterface* browser) {
  SyncRegistry();
}

int MaintenanceController::RegisterWebContents(content::WebContents* wc) {
  const int id = next_tab_id_++;
  tabs_.emplace(id, wc->GetWeakPtr());
  reverse_tabs_.emplace(wc, id);
  return id;
}

void MaintenanceController::SyncRegistry() {
  // Pass 1: drop registry entries whose WebContents died (WeakPtr nulled) or
  // whose bookkeeping went inconsistent. Doing this BEFORE the scan means a
  // recycled address for a freed WebContents can never alias a stale id.
  for (auto it = reverse_tabs_.begin(); it != reverse_tabs_.end();) {
    const content::WebContents* wc = it->first;
    auto tab_it = tabs_.find(it->second);
    const bool consistent = tab_it != tabs_.end() && tab_it->second.get() == wc;
    if (!consistent) {
      if (tab_it != tabs_.end())
        tabs_.erase(tab_it);
      it = reverse_tabs_.erase(it);
    } else {
      ++it;
    }
  }

  // Pass 2: scan every browser window's tab strip and register anything new.
  // BrowserWindowInterface::GetTabStripModel() --
  // chrome/browser/ui/browser_window/public/browser_window_interface.h L244;
  // TabStripModel::count()/GetWebContentsAt(int) --
  // chrome/browser/ui/tabs/tab_strip_model.h L464/L475 region.
  std::map<const content::WebContents*, int> seen;
  GlobalBrowserCollection::GetInstance()->ForEach(
      [this, &seen](BrowserWindowInterface* browser) {
        TabStripModel* tab_strip = browser->GetTabStripModel();
        if (!tab_strip)
          return true;
        for (int i = 0; i < tab_strip->count(); ++i) {
          content::WebContents* wc = tab_strip->GetWebContentsAt(i);
          if (!wc)
            continue;
          auto existing = reverse_tabs_.find(wc);
          if (existing != reverse_tabs_.end()) {
            seen.emplace(wc, existing->second);
          } else {
            seen.emplace(wc, RegisterWebContents(wc));
          }
        }
        return true;
      },
      BrowserCollection::Order::kCreation);

  // Pass 3: retire ids for tabs that left every strip (detached/closed).
  for (auto it = reverse_tabs_.begin(); it != reverse_tabs_.end();) {
    if (seen.find(it->first) == seen.end()) {
      tabs_.erase(it->second);
      it = reverse_tabs_.erase(it);
    } else {
      ++it;
    }
  }
}

content::WebContents* MaintenanceController::ResolveTab(int tab_id, bool sync) {
  if (sync)
    SyncRegistry();
  auto it = tabs_.find(tab_id);
  if (it == tabs_.end())
    return nullptr;
  return it->second.get();
}

// --- commands --------------------------------------------------------------

void MaintenanceController::ListTabs(const SessionPtr& session, int req) {
  if (!session)
    return;
  SyncRegistry();
  base::ListValue tabs;
  for (const auto& [id, wc_ptr] : tabs_) {
    content::WebContents* wc = wc_ptr.get();
    if (!wc)
      continue;
    base::DictValue entry;
    entry.Set("id", id);
    entry.Set("url", wc->GetVisibleURL().spec());
    entry.Set("title", base::UTF16ToUTF8(wc->GetTitle()));
    tabs.Append(std::move(entry));
  }
  base::DictValue reply = MakeOk(req);
  reply.Set("tabs", std::move(tabs));
  session->SendJson(std::move(reply));
}

void MaintenanceController::ReadHtml(const SessionPtr& session, int req, int tab_id) {
  if (!session)
    return;
  content::WebContents* wc = ResolveTab(tab_id, /*sync=*/true);
  if (!wc) {
    session->SendError(req, "unknown tab id");
    return;
  }
  content::RenderFrameHost* frame = wc->GetPrimaryMainFrame();
  if (!MaintenanceDomAgent::Evaluate(
          frame, MaintenanceDomAgent::HtmlExpression(),
          base::BindOnce(&MaintenanceController::OnReadHtmlResult,
                         weak_factory_.GetWeakPtr(), session, req,
                         wc->GetWeakPtr()))) {
    session->SendError(req, "frame not ready");
    return;
  }
}

void MaintenanceController::OnReadHtmlResult(const SessionPtr& session,
                                        int req,
                                        base::WeakPtr<content::WebContents> wc,
                                        base::Value result) {
  if (!session)
    return;
  content::WebContents* contents = wc.get();
  if (!contents) {
    session->SendError(req, "tab closed");
    return;
  }
  std::string html;
  if (result.is_dict()) {
    if (const std::string* h = result.GetDict().FindString("html"))
      html = *h;
  } else if (result.is_string()) {
    html = result.GetString();
  }
  if (html.empty()) {
    session->SendError(req, "dom agent returned no html");
    return;
  }
  base::DictValue reply = MakeOk(req);
  reply.Set("url", contents->GetVisibleURL().spec());
  reply.Set("title", base::UTF16ToUTF8(contents->GetTitle()));
  reply.Set("html", std::move(html));
  session->SendJson(std::move(reply));
}

void MaintenanceController::Navigate(const SessionPtr& session,
                                int req,
                                int tab_id,
                                const std::string& url) {
  if (!session)
    return;
  content::WebContents* wc = ResolveTab(tab_id, /*sync=*/true);
  if (!wc) {
    session->SendError(req, "unknown tab id");
    return;
  }
  const GURL gurl(url);
  if (!gurl.is_valid()) {
    session->SendError(req, "invalid url");
    return;
  }
  // LoadURLParams defaults transition_type to ui::PAGE_TRANSITION_LINK
  // (navigation_controller.h L288 region) -- the normal user-ish link
  // transition; nothing renderer-initiated is set, so the navigation looks
  // like an ordinary link click to the page.
  content::NavigationController::LoadURLParams params(gurl);
  const base::WeakPtr<content::NavigationHandle> handle =
      wc->GetController().LoadURLWithParams(params);
  if (!handle) {
    session->SendError(req, "navigation blocked");
    return;
  }
  session->SendOk(req);
}

void MaintenanceController::ClickSelector(const SessionPtr& session,
                                     int req,
                                     int tab_id,
                                     const std::string& selector) {
  if (!session)
    return;
  content::WebContents* wc = ResolveTab(tab_id, /*sync=*/true);
  if (!wc) {
    session->SendError(req, "unknown tab id");
    return;
  }
  if (selector.size() > kMaxSelectorBytes) {
    session->SendError(req, "selector too long");
    return;
  }
  // JSON-encode the selector so injecting it into the script below cannot
  // break out of the string literal.
  std::optional<std::string> selector_json =
      base::WriteJson(base::Value(selector));
  if (!selector_json.has_value()) {
    session->SendError(req, "cannot encode selector");
    return;
  }
  content::RenderFrameHost* frame = wc->GetPrimaryMainFrame();
  if (!MaintenanceDomAgent::Evaluate(
          frame, MaintenanceDomAgent::SelectorRectExpression(*selector_json),
          base::BindOnce(&MaintenanceController::OnClickSelectorResult,
                         weak_factory_.GetWeakPtr(), session, req,
                         wc->GetWeakPtr()))) {
    session->SendError(req, "frame not ready");
  }
}

void MaintenanceController::OnClickSelectorResult(const SessionPtr& session,
                                             int req,
                                             base::WeakPtr<content::WebContents> wc,
                                             base::Value result) {
  if (!session)
    return;
  content::WebContents* contents = wc.get();
  if (!contents) {
    session->SendError(req, "tab closed");
    return;
  }
  const bool found =
      result.is_dict() && result.GetDict().FindBool("found").value_or(false);
  if (!found) {
    session->SendError(req, "selector not found");
    return;
  }
  // visualViewport.scale is >= 1 in practice; clamp defensively so a bogus
  // DOM result can never invert or zero out coordinates.
  const double scale = std::max(0.01, GetDoubleOr(result, "scale", 1.0));
  const double css_x = GetDoubleOr(result, "x", 0.0);
  const double css_y = GetDoubleOr(result, "y", 0.0);
  content::RenderWidgetHost* host =
      MaintenanceInput::GetTopLevelWidgetHost(contents);
  if (!host) {
    session->SendError(req, "tab has no live widget");
    return;
  }
  // Viewport CSS pixels -> widget space: multiply by the visual-viewport
  // scale (the CDP-equivalent conversion; see maintenance_input.h comments).
  const float wx = static_cast<float>(css_x * scale);
  const float wy = static_cast<float>(css_y * scale);
  MaintenanceInput::SendMouseClick(host, wx, wy, MouseButton::kLeft,
                              /*click_count=*/1);
  base::DictValue reply = MakeOk(req);
  reply.Set("x", wx);
  reply.Set("y", wy);
  session->SendJson(std::move(reply));
}

void MaintenanceController::ClickAt(const SessionPtr& session,
                               int req,
                               int tab_id,
                               double x,
                               double y,
                               MouseButton button,
                               int click_count) {
  if (!session)
    return;
  content::WebContents* wc = ResolveTab(tab_id, /*sync=*/true);
  if (!wc) {
    session->SendError(req, "unknown tab id");
    return;
  }
  DispatchScaledPoint(session, req, wc->GetWeakPtr(), x, y, PointAction::kClick,
                      button, std::max(1, click_count));
}

void MaintenanceController::Mouse(const SessionPtr& session,
                             int req,
                             int tab_id,
                             double x,
                             double y,
                             MouseAction action,
                             MouseButton button,
                             int click_count) {
  if (!session)
    return;
  content::WebContents* wc = ResolveTab(tab_id, /*sync=*/true);
  if (!wc) {
    session->SendError(req, "unknown tab id");
    return;
  }
  PointAction mapped;
  switch (action) {
    case MouseAction::kMove:
      mapped = PointAction::kMove;
      break;
    case MouseAction::kDown:
      mapped = PointAction::kDown;
      break;
    case MouseAction::kUp:
      mapped = PointAction::kUp;
      break;
    case MouseAction::kDoubleClick:
      mapped = PointAction::kDoubleClick;
      break;
  }
  DispatchScaledPoint(session, req, wc->GetWeakPtr(), x, y, mapped, button,
                      std::max(1, click_count));
}

void MaintenanceController::DispatchScaledPoint(
    const SessionPtr& session,
    int req,
    base::WeakPtr<content::WebContents> wc,
    double css_x,
    double css_y,
    PointAction action,
    MouseButton button,
    int click_count) {
  content::WebContents* contents = wc.get();
  if (!contents) {
    if (session)
      session->SendError(req, "tab closed");
    return;
  }
  content::RenderFrameHost* frame = contents->GetPrimaryMainFrame();
  if (!MaintenanceDomAgent::Evaluate(
          frame, MaintenanceDomAgent::ScaleExpression(),
          base::BindOnce(&MaintenanceController::OnScaleAndDispatch,
                         weak_factory_.GetWeakPtr(), session, req,
                         std::move(wc), css_x, css_y, action, button,
                         click_count))) {
    if (session)
      session->SendError(req, "frame not ready");
  }
}

void MaintenanceController::OnScaleAndDispatch(
    const SessionPtr& session,
    int req,
    base::WeakPtr<content::WebContents> wc,
    double css_x,
    double css_y,
    PointAction action,
    MouseButton button,
    int click_count,
    base::Value result) {
  if (!session)
    return;
  content::WebContents* contents = wc.get();
  if (!contents) {
    session->SendError(req, "tab closed");
    return;
  }
  content::RenderWidgetHost* host =
      MaintenanceInput::GetTopLevelWidgetHost(contents);
  if (!host) {
    session->SendError(req, "tab has no live widget");
    return;
  }
  // visualViewport.scale is >= 1 in practice; clamp defensively so a bogus
  // DOM result can never invert or zero out coordinates.
  const double scale = std::max(0.01, GetDoubleOr(result, "scale", 1.0));
  const float wx = static_cast<float>(css_x * scale);
  const float wy = static_cast<float>(css_y * scale);
  switch (action) {
    case PointAction::kClick:
      MaintenanceInput::SendMouseClick(host, wx, wy, button, click_count);
      break;
    case PointAction::kMove:
      MaintenanceInput::SendMouseMove(host, wx, wy);
      break;
    case PointAction::kDown:
      MaintenanceInput::SendMouseButtonDown(host, wx, wy, button, click_count);
      break;
    case PointAction::kUp:
      MaintenanceInput::SendMouseButtonUp(host, wx, wy, button, click_count);
      break;
    case PointAction::kDoubleClick:
      MaintenanceInput::SendMouseDoubleClick(host, wx, wy, button);
      break;
  }
  session->SendOk(req);
}

void MaintenanceController::TypeText(const SessionPtr& session,
                                int req,
                                int tab_id,
                                const std::string& text_utf8) {
  if (!session)
    return;
  content::WebContents* wc = ResolveTab(tab_id, /*sync=*/true);
  if (!wc) {
    session->SendError(req, "unknown tab id");
    return;
  }
  if (text_utf8.size() > kMaxTypedTextBytes) {
    session->SendError(req, "text too long");
    return;
  }
  content::RenderWidgetHost* host =
      MaintenanceInput::GetTopLevelWidgetHost(wc);
  if (!host) {
    session->SendError(req, "tab has no live widget");
    return;
  }
  MaintenanceInput::TypeText(host, text_utf8);
  session->SendOk(req);
}

void MaintenanceController::PressKey(const SessionPtr& session,
                                int req,
                                int tab_id,
                                const std::string& key_name) {
  if (!session)
    return;
  content::WebContents* wc = ResolveTab(tab_id, /*sync=*/true);
  if (!wc) {
    session->SendError(req, "unknown tab id");
    return;
  }
  content::RenderWidgetHost* host =
      MaintenanceInput::GetTopLevelWidgetHost(wc);
  if (!host) {
    session->SendError(req, "tab has no live widget");
    return;
  }
  if (!MaintenanceInput::PressKey(host, key_name)) {
    session->SendError(req,
                       "unsupported key name '" + key_name + "' (supported: "
                       "enter, tab, escape, backspace, delete, arrowup, "
                       "arrowdown, arrowleft, arrowright, home, end, pageup, "
                       "pagedown)");
    return;
  }
  session->SendOk(req);
}

// --- html change subscriptions ---------------------------------------------

void MaintenanceController::SubscribeHtml(const SessionPtr& session,
                                     int req,
                                     int tab_id,
                                     int interval_ms) {
  if (!session)
    return;
  content::WebContents* wc = ResolveTab(tab_id, /*sync=*/true);
  if (!wc) {
    session->SendError(req, "unknown tab id");
    return;
  }
  int interval = interval_ms;
  if (interval < kMinIntervalMs)
    interval = kMinIntervalMs;
  if (interval > kMaxIntervalMs)
    interval = kMaxIntervalMs;

  auto sub = std::make_unique<Subscription>();
  sub->tab_id = tab_id;
  sub->generation = next_generation_++;
  sub->session = session;
  sub->interval = base::Milliseconds(interval);
  const uint64_t generation = sub->generation;
  // Replacing any existing subscription for this tab: the old Subscription
  // (and its timer) is destroyed, and any already-queued tick callback for
  // it is neutralized by the generation check.
  subscriptions_[tab_id] = std::move(sub);
  Subscription& stored = *subscriptions_[tab_id];
  // Fire immediately once so the client receives the current snapshot, then
  // every |interval| afterwards.
  stored.timer.Start(
      FROM_HERE, base::TimeDelta::Zero(),
      base::BindOnce(&MaintenanceController::OnSubscriptionTick,
                     weak_factory_.GetWeakPtr(), tab_id, generation));
  session->SendOk(req);
}

void MaintenanceController::UnsubscribeHtml(const SessionPtr& session,
                                       int req,
                                       int tab_id) {
  if (!session)
    return;
  subscriptions_.erase(tab_id);  // idempotent
  session->SendOk(req);
}

void MaintenanceController::OnSubscriptionTick(int tab_id, uint64_t generation) {
  auto it = subscriptions_.find(tab_id);
  if (it == subscriptions_.end() ||
      it->second->generation != generation)
    return;  // unsubscribed / replaced
  if (!it->second->session) {
    subscriptions_.erase(it);  // client went away
    return;
  }
  content::WebContents* wc = ResolveTab(tab_id, /*sync=*/false);
  if (!wc) {
    // Tab id currently unresolvable (e.g. mid-sync retirement): retry rather
    // than silently kill the subscription.
    it->second->timer.Start(
        FROM_HERE, base::Seconds(1),
        base::BindOnce(&MaintenanceController::OnSubscriptionTick,
                       weak_factory_.GetWeakPtr(), tab_id, generation));
    return;
  }
  content::RenderFrameHost* frame = wc->GetPrimaryMainFrame();
  const SessionPtr session_at_fire = it->second->session;
  if (!MaintenanceDomAgent::Evaluate(
          frame, MaintenanceDomAgent::HtmlExpression(),
          base::BindOnce(&MaintenanceController::OnSubscriptionHtml,
                         weak_factory_.GetWeakPtr(), tab_id, generation,
                         session_at_fire))) {
    it->second->timer.Start(
        FROM_HERE, base::Seconds(1),
        base::BindOnce(&MaintenanceController::OnSubscriptionTick,
                       weak_factory_.GetWeakPtr(), tab_id, generation));
  }
}

void MaintenanceController::OnSubscriptionHtml(int tab_id,
                                          uint64_t generation,
                                          SessionPtr session,
                                          base::Value result) {
  auto it = subscriptions_.find(tab_id);
  if (it == subscriptions_.end() || it->second->generation != generation ||
      !session)
    return;
  Subscription& sub = *it->second;

  std::string html;
  if (result.is_dict()) {
    if (const std::string* h = result.GetDict().FindString("html"))
      html = *h;
  } else if (result.is_string()) {
    html = result.GetString();
  }

  if (!html.empty() && html != sub.last_html) {
    sub.last_html = html;
    content::WebContents* wc = ResolveTab(tab_id, /*sync=*/false);
    base::DictValue event;
    event.Set("ev", "html");
    event.Set("tab", tab_id);
    event.Set("url", wc ? wc->GetVisibleURL().spec() : std::string());
    event.Set("title", wc ? base::UTF16ToUTF8(TitleAsUtf16(wc)) : std::string());
    event.Set("html", std::move(html));
    session->SendJson(std::move(event));
  }

  sub.timer.Start(
      FROM_HERE, sub.interval,
      base::BindOnce(&MaintenanceController::OnSubscriptionTick,
                     weak_factory_.GetWeakPtr(), tab_id, generation));
}

}  // namespace maintenance
}  // namespace chrome