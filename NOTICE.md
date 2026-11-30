# Vendored sources &amp; licenses

`nextbsd-userland` vendors the Darwin system-layer sources we use, each **under
its own upstream license** (preserved in-tree — see each component's `LICENSE`
files and source headers, which are authoritative). This NOTICE summarizes
provenance; it does not relicense anything.

> The top-level **`LICENSE` (BSD 2-Clause)** covers the build harness we author —
> `build-userland.sh`, `cmake/`, `.github/workflows/`, this `NOTICE.md`. The
> vendored `src/` components keep their own upstream licenses (below), which are
> authoritative for those files.

## Per-component (Tier 0–2)

| Component | Upstream | License |
|-----------|----------|---------|
| `bootstrap_cmds` (migcom/mig) | apple-oss-distributions/bootstrap_cmds | APSL-2.0 |
| `libmach` → libsystem_kernel | Apple Mach userland | APSL-2.0 |
| `libdispatch` | apple/swift-corelibs-libdispatch | Apache-2.0 |
| `libxpc` | ravynOS `lib/libxpc` | BSD-2-Clause *(confirm in review)* |
| `launchd` (+ liblaunch, launchctl) | apple-oss-distributions/launchd | Apache-2.0 |
| `swift-foundation-icu` | apple/swift-foundation-icu (ICU) | Apache-2.0 (Unicode-ICU) |
| `libCoreFoundation` | apple/swift-corelibs-foundation (CF) | Apache-2.0 |
| `configd` | apple-oss-distributions/configd | APSL-2.0 |
| `libSystemConfiguration` | apple-oss-distributions/configd | APSL-2.0 |
| `libIOKit` | apple-oss-distributions/IOKitUser | APSL-2.0 |
| `kext_tools` | apple-oss-distributions/kext_tools | APSL-2.0 |
| `Libnotify` (+ notifyd) | apple-oss-distributions/Libnotify | APSL-2.0 |
| `syslog` (asl/syslogd) | apple-oss-distributions/syslog | APSL-2.0 |
| `IPConfiguration` | apple-oss-distributions/IPConfiguration (bootp) | APSL-2.0 |
| `mDNSResponder` (+ libdns_sd) | apple-oss-distributions/mDNSResponder | Apache-2.0 |
| `DiskArbitration` | apple-oss-distributions/DiskArbitration | APSL-2.0 |
| `libDiskArbitration` | apple-oss-distributions/DiskArbitration (`DiskArbitration-535.120.1.0.1`, the framework) | APSL-2.0 |
| `hostnamed` | NextBSD (Apple-shape) | APSL-2.0 *(component header)* |
| `scutil` | apple-oss-distributions/configd (`scutil.tproj`) | APSL-2.0 |
| `caffeinate` | apple-oss-distributions/PowerManagement | APSL-2.0 |
| `reboot` (+ halt) | apple-oss-distributions/system_cmds (`system_cmds-1042.120.1`, `reboot/`); NextBSD changes listed in `reboot.c` | BSD-3-Clause *(per file header)* |
| `shutdown` (+ poweroff) | apple-oss-distributions/system_cmds (`system_cmds-1042.120.1`, `shutdown/`); NextBSD changes listed in `shutdown.c` | BSD-3-Clause *(per file header)* |
| `PowerManagement` (pmconfigd) | apple-oss-distributions/PowerManagement (`PowerManagement-1846.120.8.0.1`); `powermanagement.defs` from apple-oss-distributions/IOKitUser (`IOKitUser-100231.120.3`). See `src/PowerManagement/VENDORED.md` | APSL-2.0 |
| `pam_launchd` | apple-oss-distributions/pam_modules (`pam_modules-126`) | APSL-2.0 |
| `libffi` | apple-oss-distributions/libffi (`libffi-40`, libffi 3.4.0-rc2) | MIT |
| `libxml2` (+ xmllint, xmlcatalog) | apple-oss-distributions/libxml2 (`libxml2-39.10`, libxml2 2.9.13) | MIT (`src/libxml2/Copyright`) |
| `libxslt` (+ libexslt, xsltproc) | apple-oss-distributions/libxslt (`libxslt-21.13`, libxslt 1.1.35) | MIT (`src/libxslt/Copyright`) |
| `curl` (+ libcurl) | apple-oss-distributions/curl (`curl-166.0.0.0.1`, curl 8.7.1); NextBSD security patches in `src/curl/patches` | curl (MIT-style), `src/curl/dist/COPYING` |
| `nss_directory_services` | Joseph Maloney; adapted from his Gershwin DirectoryServices NSS module (gershwin-desktop/gershwin-components) for NextBSD | BSD-2-Clause |
| `nss_mdns` | NextBSD; lookup flow modelled on Libinfo's `mdns_module.c` (apple-oss-distributions/Libinfo), no code copied | BSD-2-Clause |
| `swapd` | NextBSD; modelled on dynamic_pager (apple-oss-distributions/system_cmds `system_cmds-597.1.1`), no code copied. `default_pager_alerts.defs` vendored from apple-oss-distributions/xnu `xnu-2422.1.72` | BSD-2-Clause (`swapd.c`, `swapd.8`); APSL-2.0 (`default_pager_alerts.defs`) |
| `accounts/createhomedir` | NextBSD | BSD-2-Clause |
| `accounts/autologin-user` | NextBSD | BSD-2-Clause |
| `accounts/adduser`, `passwd`, `rmuser` | NextBSD | BSD-2-Clause |
| `accounts/pw/bsd` | freebsd/freebsd-src `usr.sbin/pw` (releng/15.0) | BSD-2-Clause *(per file header)* |
| `accounts/chpass/bsd` | freebsd/freebsd-src `usr.bin/chpass` + `lib/libc/gen/pw_scan.[ch]` (releng/15.0) | BSD-4-Clause and BSD-3-Clause *(per file header)* |
| `camerad`, `CameraClient` (+ libCameraClient, camerad-test) | NextBSD | BSD-2-Clause |
| `libuvc` (compiled into camerad) | libuvc/libuvc (`v0.0.9`), unmodified; see `src/libuvc/VENDORED.md` | BSD-3-Clause (`src/libuvc/dist/LICENSE.txt`) |

The two `accounts/*/bsd` directories are the exception to "Darwin sources": they
are FreeBSD's own `pw` and `chpass`, vendored so that a system account is
managed by the code that has always managed it rather than by a reimplementation
of it. Each directory's `README` records the upstream revision and how to
re-sync; the file headers are authoritative for their license.

The license mix is not uniform, so it is stated here rather than left to be
discovered. `pw/bsd` is BSD-2-Clause throughout, except `pw_utils.c` and
`strtounum.c`, which carry equivalent two-condition terms in full with no SPDX
tag. `chpass/bsd` is older Berkeley code: `bsd_main.c`, `edit.c`, `field.c` and
`chpass.h` are **BSD-4-Clause**, whose third clause is the advertising
requirement, while `table.c` and the two `pw_scan` files are BSD-3-Clause.

Two license families dominate the rest: **APSL-2.0** (classic Apple open source)
and **Apache-2.0** (the swift.org-era projects + mDNSResponder). Both are permissive
and OSI-recognized. Where a component carries its own `LICENSE`/headers, those
control over this table.
