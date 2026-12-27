// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef CHROME_BROWSER_MAINTENANCE_CONFIG_H_
#define CHROME_BROWSER_MAINTENANCE_CONFIG_H_

#include <string>

namespace chrome {
namespace maintenance {

// Configuration for the Maintenance server localhost TCP server.
//
// FUTURE SWITCH WIRING (owned by Seppo, applied AFTER the current build
// finishes -- see README.md section "Deferred wiring plan"):
//
//   1. chrome/common/chrome_switches.cc/.h: add
//        extern const base::CommandLine::CharType kMaintenancePort[];
//        extern const base::CommandLine::CharType kMaintenanceToken[];
//      i.e. "--maintenance-port" and "--maintenance-token".
//   2. At startup (suggested: BrowserMainParts::PostProfileInit(), which runs
//      after GlobalFeatures/GlobalBrowserCollection are initialized -- a hard
//      requirement, because MaintenanceController observes
//      chrome::GlobalBrowserCollection::GetInstance()):
//        MaintenanceConfig config;
//        const base::CommandLine& cmd = *base::CommandLine::ForCurrentProcess();
//        if (cmd.HasSwitch(switches::kMaintenancePort))
//          base::StringToInt(cmd.GetSwitchValueASCII(
//                                 switches::kMaintenancePort),
//                            &config.port);
//        if (cmd.HasSwitch(switches::kMaintenanceToken))
//          config.token = cmd.GetSwitchValueASCII(
//              switches::kMaintenanceToken);
//        auto server = std::make_unique<chrome::maintenance::MaintenanceServer>(
//            config);
//        server->Start();  // keep |server| alive for the browser lifetime
//   3. Add "//chrome/browser/maintenance" to the deps of whatever target
//      performs the startup wiring above (README lists the insertion points).
//
// Defaults chosen by the owner: port 9223 on loopback 127.0.0.1 only, token
// "123". The server binds 127.0.0.1 exclusively; there is deliberately no
// option to bind a non-loopback address.
struct MaintenanceConfig {
  // TCP port to listen on. Default 9223 (next to the well-known DevTools
  // port 9222, but this is NOT a DevTools/CDP endpoint).
  int port = 9223;

  // Shared secret every connection must present as its first message:
  //   {"cmd":"auth","token":"<token>"}
  // Plain equality comparison; the listener is loopback-only, so the token is
  // a coarse local-process gate rather than a cryptographic boundary.
  std::string token = "123";
};

}  // namespace maintenance
}  // namespace chrome

#endif  // CHROME_BROWSER_MAINTENANCE_CONFIG_H_