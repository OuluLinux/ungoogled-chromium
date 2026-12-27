// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef CHROME_BROWSER_MAINTENANCE_CONTROLLER_H_
#define CHROME_BROWSER_MAINTENANCE_CONTROLLER_H_

#include <cstdint>
#include <map>
#include <memory>
#include <string>

#include "base/memory/weak_ptr.h"
#include "base/scoped_observation.h"
#include "base/time/time.h"
#include "base/timer/timer.h"
#include "base/values.h"
#include "chrome/browser/ui/browser_window/public/browser_collection_observer.h"

namespace content {
class WebContents;
}

class BrowserWindowInterface;
class GlobalBrowserCollection;
class TabStripModel;

namespace chrome {
namespace maintenance {

class MaintenanceSession;

// Defined in maintenance_input.h; forward-declared here (same namespace) to keep
// this header light.
enum class MouseButton;
enum class MouseAction;

using SessionPtr = base::WeakPtr<MaintenanceSession>;

// MaintenanceController owns the tab registry and executes every maintenance command.
//
// Tab tracking design (adapted to this tree): the classic
// chrome::BrowserList / components::TabStripModel observers no longer exist
// here. Browser windows are enumerated through GlobalBrowserCollection (the
// GlobalFeature replacement for BrowserList -- see
// chrome/browser/ui/browser_window/public/global_browser_collection.h), and
// its tabs through the global-namespace TabStripModel (now living under
// chrome/browser/ui/tabs/) via BrowserWindowInterface::GetTabStripModel()
// (chrome/browser/ui/browser_window/public/browser_window_interface.h L244).
// Instead of subscribing to per-strip change notifications, the controller
// re-scans every browser's tab strip lazily ("SyncRegistry") at the start of
// each command and whenever a browser window is created or closed. Each live
// WebContents gets a monotonic integer id; ids whose WebContents died or left
// every tab strip are dropped. This keeps the registry trivially correct
// against the heavy UI-class churn in current trees, at the cost of an O(tabs)
// scan per command -- negligible for desktop tab counts.
//
// Everything runs on the UI thread. Async DOM results come back through
// base::WeakPtr-guarded callbacks only; no raw WebContents* /
// RenderWidgetHost* is stored across posts.
class MaintenanceController : public BrowserCollectionObserver {
 public:
  // Requires that Chrome startup has completed (GlobalBrowserCollection is a
  // global feature whose GetInstance() CHECK-fails before initialization);
  // the README's deferred-wiring plan starts the maintenance server from
  // BrowserMainParts::PostProfileInit() for exactly this reason.
  MaintenanceController();
  ~MaintenanceController() override;

  // --- Command entry points (called by MaintenanceSession) ---------------------
  // Each replies to |session| with {"req":req,"ok":true,...} or
  // {"req":req,"ok":false,"error":"..."} exactly once, except where noted.
  void ListTabs(const SessionPtr& session, int req);
  void ReadHtml(const SessionPtr& session, int req, int tab_id);
  void Navigate(const SessionPtr& session, int req, int tab_id,
                const std::string& url);
  void ClickSelector(const SessionPtr& session, int req, int tab_id,
                     const std::string& selector);
  void ClickAt(const SessionPtr& session, int req, int tab_id, double x,
               double y, MouseButton button, int click_count);
  void Mouse(const SessionPtr& session, int req, int tab_id, double x,
             double y, MouseAction action, MouseButton button,
             int click_count);
  void TypeText(const SessionPtr& session, int req, int tab_id,
                const std::string& text_utf8);
  void PressKey(const SessionPtr& session, int req, int tab_id,
                const std::string& key_name);
  void SubscribeHtml(const SessionPtr& session, int req, int tab_id,
                     int interval_ms);
  void UnsubscribeHtml(const SessionPtr& session, int req, int tab_id);

  // Test/inspection helper: number of currently registered tab ids.
  size_t registered_tab_count() const { return tabs_.size(); }

 private:
  // What a point-based command should do once coordinates are scaled.
  enum class PointAction {
    kClick,
    kMove,
    kDown,
    kUp,
    kDoubleClick,
  };

  struct Subscription {
    int tab_id = 0;
    uint64_t generation = 0;
    SessionPtr session;       // may die at any time
    std::string last_html;    // previous serialized DOM snapshot (UTF-8)
    base::TimeDelta interval = base::Milliseconds(750);
    base::OneShotTimer timer;  // fires OnSubscriptionTick
  };

  // BrowserCollectionObserver (fires on browser window create/close):
  void OnBrowserCreated(BrowserWindowInterface* browser) override;
  void OnBrowserClosed(BrowserWindowInterface* browser) override;

  // Rebuilds the id registry from the live browser/window/tab structure.
  void SyncRegistry();

  // Resolves a protocol tab id to a live WebContents (syncs first when
  // |sync| is true; subscription ticks use sync=false for cheapness).
  content::WebContents* ResolveTab(int tab_id, bool sync);

  // Evaluates MaintenanceDomAgent::ScaleExpression() then performs the mouse
  // action at (css_x * scale, css_y * scale). Replies when done.
  void DispatchScaledPoint(const SessionPtr& session,
                           int req,
                           base::WeakPtr<content::WebContents> wc,
                           double css_x,
                           double css_y,
                           PointAction action,
                           MouseButton button,
                           int click_count);
  void OnScaleAndDispatch(const SessionPtr& session,
                          int req,
                          base::WeakPtr<content::WebContents> wc,
                          double css_x,
                          double css_y,
                          PointAction action,
                          MouseButton button,
                          int click_count,
                          base::Value result);

  void OnReadHtmlResult(const SessionPtr& session,
                        int req,
                        base::WeakPtr<content::WebContents> wc,
                        base::Value result);
  void OnClickSelectorResult(const SessionPtr& session,
                             int req,
                             base::WeakPtr<content::WebContents> wc,
                             base::Value result);

  void OnSubscriptionTick(int tab_id, uint64_t generation);
  void OnSubscriptionHtml(int tab_id,
                          uint64_t generation,
                          SessionPtr session,
                          base::Value result);

  // Registers |wc| under a fresh id if unknown; returns its id.
  int RegisterWebContents(content::WebContents* wc);

  std::map<int, base::WeakPtr<content::WebContents>> tabs_;
  std::map<const content::WebContents*, int> reverse_tabs_;
  int next_tab_id_ = 1;

  // Heap-allocated so a Subscription (and its embedded OneShotTimer, which
  // is not safely movable in this tree) keeps a stable address for the life
  // of the subscription. Keyed by tab id: one subscription per tab.
  std::map<int, std::unique_ptr<Subscription>> subscriptions_;
  uint64_t next_generation_ = 1;

  base::ScopedObservation<GlobalBrowserCollection, BrowserCollectionObserver>
      collection_observation_{this};

  base::WeakPtrFactory<MaintenanceController> weak_factory_{this};
};

}  // namespace maintenance
}  // namespace chrome

#endif  // CHROME_BROWSER_MAINTENANCE_CONTROLLER_H_