# OuluLinux additive patches

Additive-only changes carried by the OuluLinux fork of ungoogled-chromium.
They stack on top of the upstream patch collection without editing any
upstream file semantics, and are activated by the `maintenance` USE flag in
the `www-client/ungoogled-chromium` ebuild of the OuluLinux gentoo overlay.

## Contents

- `files/chrome/browser/maintenance/` — complete source of the maintenance
  server component. With the flag enabled the ebuild copies this directory
  verbatim into the Chromium source tree at the same path and builds the GN
  target `//chrome/browser/maintenance`. Full protocol reference,
  architecture notes and the security model live in
  `files/chrome/browser/maintenance/README.md`.
- `patches/wire-maintenance.patch` — context diff against the pinned
  Chromium snapshot (160.0.8195.44) performing the minimal startup wiring:
  the `--maintenance-port` / `--maintenance-token` command-line switches and
  starting the server from `ChromeBrowserMainParts::PostProfileInit()`.

## Activation (two independent gates)

1. **Build time**: `USE=maintenance emerge www-client/ungoogled-chromium`.
   Without the flag none of the above is applied and the result is
   behaviorally identical to stock ungoogled-chromium.
2. **Runtime**: even when built in, the server only listens if the browser
   is started with `--maintenance-port=<port>` (and optionally
   `--maintenance-token=<secret>`). Defaults: port 9223 bound to 127.0.0.1
   only, token `123`. There is deliberately no option to bind anything
   other than loopback.

## Provenance

- Base: upstream commit `d6f1cdeae87a` ("Update to Chromium 160.0.8195.44").
  That commit belongs to no upstream branch (an orphaned pin); basing this
  branch on it keeps the exact snapshot durable inside the OuluLinux fork.
  It matches the `UGC_COMMIT_ID` used by the PF4Public ebuild series that
  the OuluLinux overlay vendors.
- The maintenance server originated as a private Windows-side component
  ("Private Bridge") and was ported to Linux for this fork; see the
  component README section "Linux port notes".