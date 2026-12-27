// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "chrome/browser/maintenance/maintenance_session.h"

#include <string>

#include "base/check.h"
#include "base/functional/bind.h"
#include "base/json/json_reader.h"
#include "base/json/json_writer.h"
#include "base/logging.h"
#include "chrome/browser/maintenance/maintenance_controller.h"
#include "chrome/browser/maintenance/maintenance_input.h"
#include "chrome/browser/maintenance/maintenance_server.h"
#include "net/traffic_annotation/network_traffic_annotation.h"

namespace chrome {
namespace maintenance {
namespace {

// Traffic annotation for the loopback control channel. Everything this
// socket carries stays on 127.0.0.1; see docs/network_traffic_annotations.md
// for the schema (this follows the 2023+ field set used elsewhere in-tree).
constexpr net::NetworkTrafficAnnotationTag kTrafficAnnotation =
    net::DefineNetworkTrafficAnnotation("maintenance_loopback", R"(
      semantics {
        sender: "Maintenance server"
        description:
          "Loopback-only TCP control channel that lets the browser owner's "
          "own local tooling inspect rendered page HTML and drive simple "
          "automation (navigate, click, mouse, keyboard) in their browser."
        trigger:
          "Only when a local client process connects to the 127.0.0.1 "
          "listener configured by the owner."
        data:
          "URLs, titles and rendered DOM HTML of the owner's own open tabs, "
          "plus synthetic input events generated on the owner's behalf."
        destination: OTHER
        destination_other:
          "A local client running on the same machine as the browser."
        user_data {
          type: USER_CONTENT
        }
        last_reviewed: "2026-12-27"
      }
      policy {
        cookies_allowed: NO
        setting:
          "Maintenance server listens on localhost in this private fork by "
          "default; the port and auth token can be overridden with the "
          "--maintenance-port and --maintenance-token command-line "
          "switches (wired by the fork owner)."
      })");

constexpr int kReadBufferSize = 8192;

// --- small JSON access helpers -------------------------------------------

const std::string* FindString(const base::DictValue& dict, const char* key) {
  return dict.FindString(key);
}

std::optional<int> FindInt(const base::DictValue& dict, const char* key) {
  return dict.FindInt(key);
}

std::optional<double> FindDouble(const base::DictValue& dict, const char* key) {
  return dict.FindDouble(key);
}

}  // namespace

MaintenanceSession::MaintenanceSession(MaintenanceServer* server,
                             MaintenanceController* controller,
                             std::unique_ptr<net::StreamSocket> socket,
                             MaintenanceConfig config)
    : server_(server),
      controller_(controller),
      config_(std::move(config)),
      socket_(std::move(socket)) {
  DCHECK(socket_);
  read_buf_.resize(kReadBufferSize);
}

MaintenanceSession::~MaintenanceSession() = default;

void MaintenanceSession::Start() {
  StartRead();
}

void MaintenanceSession::StartRead() {
  if (state_ == State::kClosed)
    return;
  socket_->Read(read_buf_.data(), static_cast<int>(read_buf_.size()),
                base::BindOnce(&MaintenanceSession::OnReadComplete,
                               weak_factory_.GetWeakPtr()));
  // CompletionOnceCallback semantics guarantee the callback runs exactly
  // once (even on immediate failure), so the return value is intentionally
  // ignored beyond diagnostics.
}

void MaintenanceSession::OnReadComplete(int result) {
  if (state_ == State::kClosed)
    return;
  if (result <= 0) {
    // 0 = clean EOF, <0 = error (includes ERR_NETWORK_IO_SUSPENDED etc.).
    Close();  // terminal: deletes this; nothing may run afterwards
    return;
  }

  recv_buffer_.append(read_buf_.data(), static_cast<size_t>(result));

  // Split complete lines out of the buffer. Handlers only ever REQUEST a
  // close (by returning false); the actual Close() -- which deletes this
  // object -- runs once at the very end, so no member is touched after it.
  bool keep_going = true;
  size_t consumed = 0;
  size_t newline_pos;
  while ((newline_pos = recv_buffer_.find('\n', consumed)) !=
         std::string::npos) {
    std::string line = recv_buffer_.substr(consumed, newline_pos - consumed);
    consumed = newline_pos + 1;
    if (!line.empty() && line.back() == '\r')
      line.pop_back();
    if (!line.empty())
      keep_going = HandleLine(line);
    if (!keep_going)
      break;
  }
  if (consumed > 0)
    recv_buffer_.erase(0, consumed);

  // A buffered fragment larger than the cap without a newline is a protocol
  // violation.
  if (keep_going && recv_buffer_.size() > kMaxInboundLineBytes) {
    VLOG(1) << "Maintenance: inbound line exceeds " << kMaxInboundLineBytes
            << " bytes; closing connection";
    keep_going = false;
  }

  if (!keep_going) {
    Close();  // terminal: deletes this
    return;
  }

  StartRead();
}

bool MaintenanceSession::HandleLine(const std::string& line) {
  std::optional<base::Value> value =
      base::JSONReader::Read(line, base::JSON_PARSE_RFC);
  if (!value.has_value() || !value->is_dict()) {
    // Malformed JSON: error reply, keep the connection alive.
    SendError(/*req=*/0, "malformed JSON (expected an object per line)");
    return true;
  }
  const base::DictValue& msg = value->GetDict();

  if (state_ == State::kAwaitingAuth)
    return HandleAuthMessage(msg);
  return HandleCommand(msg);
}

bool MaintenanceSession::HandleAuthMessage(const base::DictValue& msg) {
  const std::string* cmd = FindString(msg, "cmd");
  const std::string* token = FindString(msg, "token");
  if (!cmd || *cmd != "auth" || !token || *token != config_.token) {
    VLOG(1) << "Maintenance: bad auth first message; closing";
    return false;
  }
  state_ = State::kActive;
  // Echo the client's req id when present; the spec's canonical auth reply
  // uses req 1.
  SendOk(FindInt(msg, "req").value_or(1));
  return true;
}

bool MaintenanceSession::HandleCommand(const base::DictValue& msg) {
  const std::string* cmd = FindString(msg, "cmd");
  const int req = FindInt(msg, "req").value_or(0);

  if (!cmd) {
    SendError(req, "missing 'cmd'");
    return true;
  }

  const std::string name = *cmd;
  base::WeakPtr<MaintenanceSession> self = GetWeakPtr();

  if (name == "list_tabs") {
    controller_->ListTabs(self, req);
    return true;
  }
  if (name == "read_html") {
    std::optional<int> tab = FindInt(msg, "tab");
    if (!tab) {
      SendError(req, "read_html requires 'tab'");
      return true;
    }
    controller_->ReadHtml(self, req, *tab);
    return true;
  }
  if (name == "navigate") {
    std::optional<int> tab = FindInt(msg, "tab");
    const std::string* url = FindString(msg, "url");
    if (!tab || !url) {
      SendError(req, "navigate requires 'tab' and 'url'");
      return true;
    }
    controller_->Navigate(self, req, *tab, *url);
    return true;
  }
  if (name == "click_selector") {
    std::optional<int> tab = FindInt(msg, "tab");
    const std::string* selector = FindString(msg, "selector");
    if (!tab || !selector) {
      SendError(req, "click_selector requires 'tab' and 'selector'");
      return true;
    }
    controller_->ClickSelector(self, req, *tab, *selector);
    return true;
  }
  if (name == "click_at") {
    std::optional<int> tab = FindInt(msg, "tab");
    std::optional<double> x = FindDouble(msg, "x");
    std::optional<double> y = FindDouble(msg, "y");
    if (!tab || !x || !y) {
      SendError(req, "click_at requires 'tab', 'x' and 'y'");
      return true;
    }
    MouseButton button = MouseButton::kLeft;
    if (const std::string* b = FindString(msg, "button")) {
      if (!MaintenanceInput::ParseMouseButton(*b, &button)) {
        SendError(req, "invalid button '" + *b + "'");
        return true;
      }
    }
    const int click_count = FindInt(msg, "click_count").value_or(1);
    controller_->ClickAt(self, req, *tab, *x, *y, button, click_count);
    return true;
  }
  if (name == "mouse") {
    std::optional<int> tab = FindInt(msg, "tab");
    std::optional<double> x = FindDouble(msg, "x");
    std::optional<double> y = FindDouble(msg, "y");
    const std::string* type = FindString(msg, "type");
    if (!tab || !x || !y || !type) {
      SendError(req, "mouse requires 'tab', 'x', 'y' and 'type'");
      return true;
    }
    MouseAction action;
    if (!MaintenanceInput::ParseMouseAction(*type, &action)) {
      SendError(req, "invalid mouse type '" + *type + "'");
      return true;
    }
    MouseButton button = MouseButton::kLeft;
    if (const std::string* b = FindString(msg, "button")) {
      if (!MaintenanceInput::ParseMouseButton(*b, &button)) {
        SendError(req, "invalid button '" + *b + "'");
        return true;
      }
    }
    const int click_count = FindInt(msg, "click_count").value_or(1);
    controller_->Mouse(self, req, *tab, *x, *y, action, button, click_count);
    return true;
  }
  if (name == "type_text") {
    std::optional<int> tab = FindInt(msg, "tab");
    const std::string* text = FindString(msg, "text");
    if (!tab || !text) {
      SendError(req, "type_text requires 'tab' and 'text'");
      return true;
    }
    controller_->TypeText(self, req, *tab, *text);
    return true;
  }
  if (name == "press_key") {
    std::optional<int> tab = FindInt(msg, "tab");
    const std::string* key = FindString(msg, "name");
    if (!tab || !key) {
      SendError(req, "press_key requires 'tab' and 'name'");
      return true;
    }
    controller_->PressKey(self, req, *tab, *key);
    return true;
  }
  if (name == "subscribe_html") {
    std::optional<int> tab = FindInt(msg, "tab");
    if (!tab) {
      SendError(req, "subscribe_html requires 'tab'");
      return true;
    }
    const int interval_ms = FindInt(msg, "interval_ms").value_or(750);
    controller_->SubscribeHtml(self, req, *tab, interval_ms);
    return true;
  }
  if (name == "unsubscribe_html") {
    std::optional<int> tab = FindInt(msg, "tab");
    if (!tab) {
      SendError(req, "unsubscribe_html requires 'tab'");
      return true;
    }
    controller_->UnsubscribeHtml(self, req, *tab);
    return true;
  }

  SendError(req, "unknown command '" + name + "'");
  return true;
}

void MaintenanceSession::SendJson(base::DictValue dict) {
  if (state_ == State::kClosed)
    return;
  std::optional<std::string> json = base::WriteJson(std::move(dict));
  if (!json.has_value()) {
    LOG(ERROR) << "Maintenance: failed to serialize outbound message";
    return;
  }
  if (json->size() > kMaxOutboundBytes) {
    // E.g. a gigantic page's outerHTML. Drop rather than blow up memory;
    // the client can retry with a more targeted query.
    LOG(WARNING) << "Maintenance: outbound payload of " << json->size()
                 << " bytes exceeds the 64 MiB cap; dropping";
    return;
  }
  json->push_back('\n');
  write_queue_.push_back(std::move(*json));
  FlushWriteQueue();
}

void MaintenanceSession::SendOk(int req) {
  base::DictValue dict;
  dict.Set("req", req);
  dict.Set("ok", true);
  SendJson(std::move(dict));
}

void MaintenanceSession::SendError(int req, const std::string& message) {
  base::DictValue dict;
  dict.Set("req", req);
  dict.Set("ok", false);
  dict.Set("error", message);
  SendJson(std::move(dict));
}

void MaintenanceSession::FlushWriteQueue() {
  if (write_pending_ || write_queue_.empty() || state_ == State::kClosed)
    return;
  // Move the head chunk into the dedicated pending buffer: appends to
  // write_queue_ create new list nodes and can therefore never invalidate
  // the memory the socket is currently reading from.
  write_pending_buf_ = std::move(write_queue_.front());
  write_queue_.pop_front();
  write_pending_offset_ = 0;
  write_pending_ = true;
  socket_->Write(write_pending_buf_.data(),
                 static_cast<int>(write_pending_buf_.size()),
                 base::BindOnce(&MaintenanceSession::OnWriteComplete,
                                weak_factory_.GetWeakPtr()),
                 kTrafficAnnotation);
}

void MaintenanceSession::OnWriteComplete(int result) {
  if (state_ == State::kClosed)
    return;
  if (result <= 0) {
    Close();  // terminal: deletes this
    return;
  }
  write_pending_offset_ += static_cast<size_t>(result);
  if (write_pending_offset_ >= write_pending_buf_.size()) {
    write_pending_ = false;
    write_pending_buf_.clear();
    write_pending_offset_ = 0;
  }
  if (write_pending_) {
    // Partial write of the current chunk: continue from the offset.
    socket_->Write(write_pending_buf_.data() + write_pending_offset_,
                   static_cast<int>(write_pending_buf_.size() -
                                    write_pending_offset_),
                   base::BindOnce(&MaintenanceSession::OnWriteComplete,
                                  weak_factory_.GetWeakPtr()),
                   kTrafficAnnotation);
  } else {
    FlushWriteQueue();
  }
}

void MaintenanceSession::Close() {
  if (state_ == State::kClosed)
    return;
  state_ = State::kClosed;
  write_pending_ = false;
  write_queue_.clear();
  // Removing ourselves from the server deletes this object (its destructor
  // closes the socket, cancelling any pending net callbacks -- they are
  // bound to our WeakPtrFactory and will simply never fire). Therefore this
  // call must be the last thing any method does; callers must not touch
  // members afterwards.
  server_->SessionClosed(this);
}

}  // namespace maintenance
}  // namespace chrome