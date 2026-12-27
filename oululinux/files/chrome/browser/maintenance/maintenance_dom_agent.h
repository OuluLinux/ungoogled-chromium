// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef CHROME_BROWSER_MAINTENANCE_DOM_AGENT_H_
#define CHROME_BROWSER_MAINTENANCE_DOM_AGENT_H_

#include <string>

#include "base/functional/callback.h"
#include "base/values.h"
#include "content/public/browser/render_frame_host.h"

namespace chrome {
namespace maintenance {

// MaintenanceDomAgent is the JavaScript-evaluation mechanism used to read the live
// rendered DOM (not the fetched source) and to locate elements for clicking.
//
// Mechanism (verified against this tree):
//   content::RenderFrameHost::ExecuteJavaScriptInIsolatedWorld(
//       const std::u16string& javascript,
//       JavaScriptResultCallback callback,   // = base::OnceCallback<void(
//                                            //     base::Value)>
//       int32_t world_id)                    // see render_frame_host.h ~L653
//
// Why this option (option 1 in the design brief) and not browser-side V8:
//   - It is a public content API, works on any committed frame regardless of
//     scheme (unlike ExecuteJavaScript(), which CHECKs CanExecuteJavaScript()
//     and is restricted to chrome:// / devtools:// URLs -- see
//     content/browser/renderer_host/render_frame_host_impl.cc L3946-3955).
//   - Results come back asynchronously as base::Value on the UI thread; no
//     v8::Persistent handles are stored in the browser process, nothing is
//     attached to |window|, and the isolated world keeps our globals invisible
//     to page scripts (page scripts cannot enumerate another world's globals).
//   - No console output is produced by this path.
//
// World id: we run in a dedicated isolated world so that even transient state
// (compiled functions, temporaries) never touches the main world. The id must
// satisfy 0 < world_id <= ISOLATED_WORLD_ID_MAX
// (CHECK in RenderFrameHostImpl::ExecuteJavaScriptInIsolatedWorld,
// render_frame_host_impl.cc L3957-3969). We use the first embedder-usable id.
// If Seppo later runs other embedder features through isolated worlds, move
// this constant to a free slot below ISOLATED_WORLD_ID_CONTENT_END..MAX.
class MaintenanceDomAgent {
 public:
  // Evaluates |script_utf8| in |frame|'s main-world-visible DOM through the
  // maintenance isolated world. |callback| runs on the UI thread with the
  // JSON-serialized result as a base::Value (dict/string/double/... depending
  // on what the script returned).
  //
  // Returns false (callback NOT invoked) when |frame| is null or not active
  // (speculative / pending-commit frames would trip
  // RenderFrameHostImpl::AssertFrameWasCommitted()); callers must report an
  // error in that case. Callers must also ensure the frame is committed and
  // that this runs on the UI thread.
  static bool Evaluate(content::RenderFrameHost* frame,
                       const std::string& script_utf8,
                       base::OnceCallback<void(base::Value)> callback);

  // Expression returning {"html": <doctype + documentElement.outerHTML>,
  // "scale": <visualViewport.scale or 1>}. Pure: leaves no persistent state.
  static std::string HtmlExpression();

  // Expression returning {"found":bool,"x":double,"y":double,
  // "scale":double} for the element matching |selector_json| (a JSON-encoded
  // string literal, e.g. the output of base::WriteJson on a std::string).
  // Scrolls the element into view (block:center) before measuring, then
  // returns its bounding-rect center in viewport CSS pixels plus the current
  // visual-viewport scale factor.
  static std::string SelectorRectExpression(const std::string& selector_json);

  // Expression returning {"scale": <visualViewport.scale or 1>} used to
  // convert client-supplied CSS-pixel coordinates into widget space.
  static std::string ScaleExpression();
};

}  // namespace maintenance
}  // namespace chrome

#endif  // CHROME_BROWSER_MAINTENANCE_DOM_AGENT_H_