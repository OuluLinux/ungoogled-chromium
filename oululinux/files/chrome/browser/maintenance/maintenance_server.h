// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef CHROME_BROWSER_MAINTENANCE_SERVER_H_
#define CHROME_BROWSER_MAINTENANCE_SERVER_H_

#include <list>
#include <memory>

#include "base/memory/weak_ptr.h"
#include "chrome/browser/maintenance/maintenance_config.h"
#include "net/socket/tcp_server_socket.h"

namespace net {
class StreamSocket;
}

namespace chrome {
namespace maintenance {

class MaintenanceController;
class MaintenanceSession;

// The Maintenance server localhost TCP server.
//
// Socket layer choice (verified against this tree): base has no
// TCPEndPointServerSocket here (no base/socket/tcp_endpoint_server_socket.h),
// so the listener is built on net::TCPServerSocket + net::StreamSocket
// (net/socket/tcp_server_socket.h), which complete their operations on the
// sequence that created them. The server is therefore created, accepted from
// and serviced entirely on the UI thread -- exactly the single-sequence
// ownership model TCPServerSocket requires. No raw WinSock fallback was
// needed.
//
// One listener, multiplexed by integer tab ids (per owner decision); each
// accepted connection becomes a MaintenanceSession with its own auth state and
// JSON-lines protocol. Max kMaxSessions concurrent sessions; excess
// connections are accepted only to be closed immediately.
//
// Loopback-only: binds 127.0.0.1 explicitly (never INADDR_ANY), so the
// server is unreachable from the network by construction.
class MaintenanceServer {
 public:
  explicit MaintenanceServer(MaintenanceConfig config);
  ~MaintenanceServer();

  MaintenanceServer(const MaintenanceServer&) = delete;
  MaintenanceServer& operator=(const MaintenanceServer&) = delete;

  // Binds the loopback listener and starts accepting. Returns false (and
  // logs) if the port cannot be bound -- e.g. another process owns it; the
  // object remains usable for Shutdown() but will not listen. Must be called
  // on the UI thread after Chrome startup has completed (the controller
  // observes GlobalBrowserCollection, a startup-initialized global feature).
  bool Start();

  // Stops listening and closes all sessions. Safe to call multiple times.
  void Shutdown();

  // Called by a session when it closes; removes and deletes it. Must be
  // called on the UI thread. NOTE: this deletes |session| synchronously, so
  // callers must treat it as terminal (see MaintenanceSession::Close()).
  void SessionClosed(MaintenanceSession* session);

  const MaintenanceConfig& config() const { return config_; }

 private:
  void OnAcceptCompleted(int result);
  void RestartAcceptLoop();
  void CreateSession(std::unique_ptr<net::StreamSocket> socket);

  const MaintenanceConfig config_;

  // Member order matters: |controller_| is declared BEFORE |sessions_| so
  // that (reverse-declaration destruction order) sessions are destroyed
  // first and never outlive the controller they reference.
  std::unique_ptr<MaintenanceController> controller_;
  std::unique_ptr<net::TCPServerSocket> server_socket_;

  // Storage slot handed to TCPServerSocket::Accept(); filled before the
  // completion callback runs.
  std::unique_ptr<net::StreamSocket> accepted_socket_;

  std::list<std::unique_ptr<MaintenanceSession>> sessions_;
  bool shutting_down_ = false;

  base::WeakPtrFactory<MaintenanceServer> weak_factory_{this};
};

}  // namespace maintenance
}  // namespace chrome

#endif  // CHROME_BROWSER_MAINTENANCE_SERVER_H_