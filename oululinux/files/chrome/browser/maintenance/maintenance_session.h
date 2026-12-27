// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef CHROME_BROWSER_MAINTENANCE_SESSION_H_
#define CHROME_BROWSER_MAINTENANCE_SESSION_H_

#include <list>
#include <memory>
#include <string>
#include <vector>

#include "base/memory/raw_ptr.h"
#include "base/memory/weak_ptr.h"
#include "base/values.h"
#include "chrome/browser/maintenance/maintenance_config.h"
#include "net/socket/stream_socket.h"

namespace chrome {
namespace maintenance {

class MaintenanceController;
class MaintenanceServer;

// One client connection: newline-delimited JSON over TCP.
//
// State machine:
//   kAwaitingAuth -> first inbound line must be {"cmd":"auth","token":T};
//                    anything else closes the connection. On success replies
//                    {"req":<echoed or 1>,"ok":true} and moves to kActive.
//   kActive       -> commands are parsed and forwarded to MaintenanceController,
//                    which answers via SendJson()/SendError(). Malformed JSON
//                    or unknown command produces an error reply but keeps the
//                    connection alive (per protocol spec). Unsolicited events
//                    (e.g. html subscriptions) may arrive at any time while
//                    active.
//   kClosed       -> socket disconnected, session removed from the server.
//
// Threading: created, read from and written to exclusively on the UI thread.
// net::StreamSocket instances handed to us by TCPServerSocket::Accept()
// complete their operations on the sequence that created them, so all socket
// callbacks here run on the UI thread; every async hop back into this class
// goes through base::WeakPtr (own WeakPtrFactory + GetWeakPtr(), the pattern
// current trees use -- base::SupportsWeakPtr no longer exists here).
class MaintenanceSession {
 public:
  // Takes ownership of |socket| (already accepted/connected). |server| owns
  // this session and outlives it; |controller| is owned by |server| and is
  // destroyed only after all sessions (see MaintenanceServer member order).
  MaintenanceSession(MaintenanceServer* server,
                MaintenanceController* controller,
                std::unique_ptr<net::StreamSocket> socket,
                MaintenanceConfig config);
  ~MaintenanceSession() override;

  // Serializes |dict| as one JSON line and queues it for sending. Safe to
  // call at any time while the session is active (including from async DOM
  // callbacks). Payloads whose serialized size exceeds the 64 MB outbound cap
  // are dropped with a log message instead of sent.
  void SendJson(base::DictValue dict);

  // Convenience error/success replies: {"req":req,"ok":false,"error":msg} /
  // {"req":req,"ok":true}. No-ops once closed.
  void SendOk(int req);
  void SendError(int req, const std::string& message);

  // True once auth has succeeded and until Close() runs. Useful for
  // diagnostics / phase-2 streams that want to gate pushes on liveness.
  bool is_active() const { return state_ == State::kActive; }

  // Closes the connection and removes this session from the server's list.
  // Idempotent. After this returns the object may be deleted; do not touch
  // members afterwards.
  void Close();

  // Internal: kicks off the first read. Called by MaintenanceServer right after
  // construction.
  void Start();

  // Weak handle for asynchronous callbacks / subscription storage.
  base::WeakPtr<MaintenanceSession> GetWeakPtr() { return weak_factory_.GetWeakPtr(); }

  static constexpr size_t kMaxInboundLineBytes = 1u << 20;  // 1 MiB
  static constexpr size_t kMaxOutboundBytes = 64u * 1024u * 1024u;  // 64 MiB
  static constexpr size_t kMaxSessions = 8u;  // enforced by MaintenanceServer

 private:
  enum class State {
    kAwaitingAuth,
    kActive,
    kClosed,
  };

  void StartRead();
  void OnReadComplete(int result);
  // Message handlers return false ONLY to request a connection close; they
  // never close directly (Close() deletes |this|, so it must run terminally).
  bool HandleLine(const std::string& line);
  bool HandleAuthMessage(const base::DictValue& msg);
  bool HandleCommand(const base::DictValue& msg);
  void FlushWriteQueue();
  void OnWriteComplete(int result);

  // Both are owned by |server_| and outlive this session by construction
  // (MaintenanceServer destroys sessions before its controller; see member order).
  raw_ptr<MaintenanceServer> const server_;
  raw_ptr<MaintenanceController> const controller_;
  const MaintenanceConfig config_;
  std::unique_ptr<net::StreamSocket> socket_;

  State state_ = State::kAwaitingAuth;

  // Inbound accumulation between newlines.
  std::string recv_buffer_;
  std::vector<char> read_buf_;  // IOBuffer backing store, kept valid per Read

  // Outbound: chunks queued as JSON lines. While a Write is pending its
  // buffer is a private copy (write_pending_buf_), so appends to
  // write_queue_ can never invalidate memory the socket is reading from.
  std::list<std::string> write_queue_;
  std::string write_pending_buf_;
  size_t write_pending_offset_ = 0;
  bool write_pending_ = false;

  base::WeakPtrFactory<MaintenanceSession> weak_factory_{this};
};

}  // namespace maintenance
}  // namespace chrome

#endif  // CHROME_BROWSER_MAINTENANCE_SESSION_H_