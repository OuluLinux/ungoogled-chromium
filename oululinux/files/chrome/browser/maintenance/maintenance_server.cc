// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "chrome/browser/maintenance/maintenance_server.h"

#include <memory>
#include <utility>

#include "base/functional/bind.h"
#include "base/logging.h"
#include "chrome/browser/maintenance/maintenance_controller.h"
#include "chrome/browser/maintenance/maintenance_session.h"
#include "net/base/ip_address.h"
#include "net/base/ip_endpoint.h"
#include "net/base/net_errors.h"
#include "net/log/net_log_source.h"
#include "net/socket/stream_socket.h"

namespace chrome {
namespace maintenance {
namespace {

// Loopback-only binding target (owner decision: 127.0.0.1 exclusively).
constexpr int kListenBacklog = 16;

}  // namespace

MaintenanceServer::MaintenanceServer(MaintenanceConfig config)
    : config_(std::move(config)), controller_(std::make_unique<MaintenanceController>()) {}

MaintenanceServer::~MaintenanceServer() {
  Shutdown();
}

bool MaintenanceServer::Start() {
  if (shutting_down_)
    return false;

  server_socket_ = std::make_unique<net::TCPServerSocket>(
      /*net_log=*/nullptr, net::NetLogSource());

  const net::IPEndPoint listen_addr(net::IPAddress(127, 0, 0, 1),
                                    static_cast<uint16_t>(config_.port));
  const int rv =
      server_socket_->Listen(listen_addr, kListenBacklog, /*ipv6_only=*/std::nullopt);
  if (rv != net::OK) {
    LOG(ERROR) << "Maintenance: failed to listen on " << listen_addr.DebugString()
               << " (net error " << rv << "); maintenance server inactive";
    server_socket_.reset();
    return false;
  }

  VLOG(1) << "Maintenance: listening on " << listen_addr.DebugString()
          << " (token-protected, loopback only)";
  RestartAcceptLoop();
  return true;
}

void MaintenanceServer::Shutdown() {
  shutting_down_ = true;
  sessions_.clear();
  accepted_socket_.reset();
  server_socket_.reset();
}

void MaintenanceServer::SessionClosed(MaintenanceSession* session) {
  for (auto it = sessions_.begin(); it != sessions_.end(); ++it) {
    if (it->get() == session) {
      sessions_.erase(it);  // deletes |session| -- terminal for the caller
      return;
    }
  }
  // Not found: session was already removed (should not happen).
  LOG(ERROR) << "Maintenance: SessionClosed for unknown session";
}

void MaintenanceServer::RestartAcceptLoop() {
  if (shutting_down_ || !server_socket_)
    return;
  // Accept() fills |accepted_socket_| and then invokes the completion
  // callback exactly once (net CompletionOnceCallback semantics); when no
  // connection is pending the callback simply stays queued inside the socket.
  const int rv = server_socket_->Accept(
      &accepted_socket_,
      base::BindOnce(&MaintenanceServer::OnAcceptCompleted,
                     weak_factory_.GetWeakPtr()));
  if (rv != net::OK && rv != net::ERR_IO_PENDING) {
    LOG(WARNING) << "Maintenance: Accept() failed immediately (net error "
                 << rv << ")";
  }
}

void MaintenanceServer::OnAcceptCompleted(int result) {
  if (shutting_down_)
    return;
  if (result == net::OK && accepted_socket_) {
    CreateSession(std::move(*accepted_socket_));
    accepted_socket_.reset();
  } else if (accepted_socket_) {
    // Unexpected: discard whatever came through.
    accepted_socket_.reset();
  }
  RestartAcceptLoop();
}

void MaintenanceServer::CreateSession(std::unique_ptr<net::StreamSocket> socket) {
  if (sessions_.size() >= MaintenanceSession::kMaxSessions) {
    VLOG(1) << "Maintenance: session cap (" << MaintenanceSession::kMaxSessions
            << ") reached; refusing connection";
    socket->Disconnect();
    return;
  }
  auto session = std::make_unique<MaintenanceSession>(this, controller_.get(),
                                                 std::move(socket), config_);
  MaintenanceSession* session_ptr = session.get();
  sessions_.push_back(std::move(session));
  session_ptr->Start();
}

}  // namespace maintenance
}  // namespace chrome