// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "chrome/browser/maintenance/maintenance_dom_agent.h"

#include "base/functional/bind.h"
#include "base/strings/utf_string_conversions.h"
#include "content/public/common/isolated_world_ids.h"

namespace chrome {
namespace maintenance {
namespace {

// Dedicated isolated world for the Maintenance server. Valid range enforced by
// RenderFrameHostImpl::ExecuteJavaScriptInIsolatedWorld() is
// (ISOLATED_WORLD_ID_GLOBAL, ISOLATED_WORLD_ID_MAX]; see
// content/public/common/isolated_world_ids.h. ISOLATED_WORLD_ID_CONTENT_END
// is the first embedder-usable id (= 1 in this tree).
constexpr int kMaintenanceWorldId =
    static_cast<int>(content::ISOLATED_WORLD_ID_CONTENT_END);

}  // namespace

// static
bool MaintenanceDomAgent::Evaluate(content::RenderFrameHost* frame,
                              const std::string& script_utf8,
                              base::OnceCallback<void(base::Value)> callback) {
  if (!frame || !frame->IsActive()) {
    // IsActive() is false for speculative / pending-commit frames; calling
    // ExecuteJavaScriptInIsolatedWorld() on such frames would hit
    // AssertFrameWasCommitted()'s NOTREACHED() (render_frame_host_impl.cc).
    return false;
  }
  // ExecuteJavaScriptInIsolatedWorld() CHECKs CURRENTLY_ON(BrowserThread::UI);
  // every call site in this component runs on the UI thread by design.
  frame->ExecuteJavaScriptInIsolatedWorld(
      base::UTF8ToUTF16(script_utf8), std::move(callback), kMaintenanceWorldId);
  return true;
}

// static
std::string MaintenanceDomAgent::HtmlExpression() {
  // Serializes the LIVE DOM: doctype (when present) + the full current
  // documentElement.outerHTML, which includes all script-driven mutations.
  // Also reports visualViewport.scale so the browser can map viewport CSS
  // pixels into widget coordinate space (mirrors the conversion CDP performs:
  // content/browser/devtools/protocol/input_handler.cc ScaleFactor()).
  // Pure expression: defines no globals, logs nothing.
  return "(function(){var h=(document.doctype?'<!DOCTYPE '+document.doctype.name+'>':'')" +
         "+(document.documentElement?document.documentElement.outerHTML:'');"
         "var s=(window.visualViewport&&window.visualViewport.scale)" +
         "?window.visualViewport.scale:1;"
         "return {html:h,scale:s};})()";
}

// static
std::string MaintenanceDomAgent::SelectorRectExpression(
    const std::string& selector_json) {
  // |selector_json| is a JSON string literal (quotes + escapes included), so
  // injecting it into the script below cannot break out of the string.
  return "(function(){var el=document.querySelector(" + selector_json +
         ");if(!el)return {found:false};"
         "try{el.scrollIntoView({block:'center',inline:'nearest'});}catch(e){}"
         "var r=el.getBoundingClientRect();"
         "var s=(window.visualViewport&&window.visualViewport.scale)" +
         "?window.visualViewport.scale:1;"
         "return {found:true,x:r.left+r.width/2,y:r.top+r.height/2,scale:s};})()";
}

// static
std::string MaintenanceDomAgent::ScaleExpression() {
  return "(function(){var s=(window.visualViewport&&window.visualViewport.scale)" +
         "?window.visualViewport.scale:1;return {scale:s};})()";
}

}  // namespace maintenance
}  // namespace chrome