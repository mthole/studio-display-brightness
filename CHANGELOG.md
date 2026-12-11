# Changelog

## 0.5.0

### Relay

- Per-user Global objects support status and shutdown across sessions. Added
  passive `status --json`, `stop --wait`, `version` and strict argument checks.
- Fixed headless shutdown and tray restart. Added Explorer retries, a live slider,
  Copy diagnostics, a recent-I/O indicator and periodic log rotation.
- Bounded HID operations, reconciled brightness after resume and reconnect,
  and matched plan changes by level and time to preserve rapid key reversals.

### Driver

- 0.5.0.0 tracks attachment generations, checks bridge clients and requests,
  and retries control-device creation with backoff. Bridge protocol stays at 1.

### Installers

- Added verified removal, reboot handling, rollback and certificate tracking.
- Added `-Upgrade` and `-NoStart`, checked shell packaging and desktop session,
  and fixed the light sensor switch's Boolean result.

### CI and tests

- Added native relay tests, mocked Pester tests and a hardware acceptance checklist.
- Pinned CI actions and added a package manifest and SHA-256 checksum file.

### Upgrading from 0.4.0

For a relay-only upgrade, build the relay or extract the new zip. From an
unpackaged desktop PowerShell in that folder, run `.\scripts\install-relay.ps1 -Upgrade`.
The 0.4 relay uses Local objects, so the new relay cannot signal it directly.
The script identifies the old process by owner and installed path and stops it
using the installed copy. It keeps the previous executable and login policy.
