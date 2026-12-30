# dot1os-linux

Pinned Linux LTS kernel and wireless driver tree for dot1os.

This repository exists so dot1os builds remain reproducible and decoupled from
upstream repository layout changes. It stands on the work of the Linux kernel
community and the OpenWrt project. All credit for the board support, kernel
fixes, backports, and driver patches goes to those upstream projects and their
contributors.

## Upstream credits and licenses

| Component | Version or commit | Upstream link | Original license |
| --- | --- | --- | --- |
| Linux kernel | `6.12.122` | [kernel.org](https://kernel.org/) / [tarball](https://cdn.kernel.org/pub/linux/kernel/v6.x/linux-6.12.122.tar.xz) | `GPL-2.0-only WITH Linux-syscall-note` ([COPYING](COPYING), [GPL-2.0](LICENSES/preferred/GPL-2.0)) |
| OpenWrt | `9b2171e9c493` | [openwrt.org](https://openwrt.org/) / [openwrt/openwrt](https://github.com/openwrt/openwrt/tree/9b2171e9c4934faed2e074f9075c26686b55b505) | `GPL-2.0-only` ([OPENWRT-COPYING](dot1os/LICENSES/OPENWRT-COPYING), [GPL-2.0](dot1os/LICENSES/OPENWRT-GPL-2.0)) |
| OpenWrt backports | `6.18.67` | [openwrt/backports](https://github.com/openwrt/backports/releases/tag/backports-v6.18.67) | `GPL-2.0-only` ([COPYING](dot1os/wifi/backports/COPYING)) |
| OpenWrt mt76 | `39c960c3ada5` | [openwrt/mt76](https://github.com/openwrt/mt76/tree/39c960c3ada558b4c2e7915772483d3731573d09) | `BSD-3-Clause` / `ISC` / `GPL-2.0-only` per file ([LICENSE](dot1os/wifi/mt76/LICENSE)) |

See [NOTICE](NOTICE) for full SHA-256 digests and provenance notes, and
[dot1os/PATCHES.txt](dot1os/PATCHES.txt) for every applied OpenWrt patch file
path relative to `openwrt/openwrt`. Every imported file keeps its original
SPDX tag, copyright notice, and author attribution.

## Branches

- `linux-6.12`: Linux 6.12.122 plus OpenWrt generic 6.12 files and patches, patched OpenWrt `mac80211` backports (`6.18.67`) under `dot1os/wifi/backports/`, patched OpenWrt `mt76` (`39c960c3ada5`) under `dot1os/wifi/mt76/`, and `dot1os/scripts/mkits.sh`.
- `chip/ipq40xx-6.12`: `linux-6.12` plus OpenWrt `ipq40xx` files, patches, and chip config.
- `chip/octeon-6.12`: `linux-6.12` plus OpenWrt `octeon` files, patches, and chip config.
- `chip/virt-6.12`: `linux-6.12` plus OpenWrt `armsr` files, patches, and armv7 chip config.

## Why one branch per chip

This layout is designed for AI coding agents and security auditing rather than manual patch-file maintenance.

- **Real C source in git, not stacked `.patch` files.** Every line of C compiled for a chip lives directly on that chip's branch with normal `git log` and `git blame`. Coding agents and reviewers resolve standard 3-way git merge conflicts instead of hand-editing unified diffs with fragile hunk offsets.
- **No cross-chip bleed.** OpenWrt target patches modify shared kernel files such as `head.S`, `skbuff.h`, and `pcie-qcom.c`. Separate chip branches keep one chip's changes out of every other chip's build.
- **Independent security rollouts with permanent history.** Each chip pins its own commit hash in `dot1os/image/chips/<chip>/chip.conf`. A shared fix lands once on `linux-6.12` and propagates to each `chip/<chip>-6.12` branch via `git merge linux-6.12` (never rebase or force-push on shared branches). Every previously pinned commit stays permanently reachable for reproducible releases and GPL-2.0 source history, and a conflict or pending hardware proof on one chip never blocks a security update on another.

## Upstream pins

- Linux: `6.12.122` (SHA-256 `9996dbb27157f37ead16b49d64fef540a5a49e87165aeb129dd088d1dfc18f3a`)
- OpenWrt: `9b2171e9c4934faed2e074f9075c26686b55b505`
- backports: `6.18.67` (SHA-256 `6c73e62e94ac5c8fcf3c7494a3692744cc4dd3dfe8da2a22539639ef7f39c70e`)
- mt76: `39c960c3ada558b4c2e7915772483d3731573d09`

## Updating from upstream

Run `dot1os/scripts/sync-openwrt.sh` from dot1os to import an updated Linux
LTS release, OpenWrt patch set, `mac80211` backports release, or `mt76`
revision. Keep all upstream copyright notices, license files, and patch
attribution intact.

For the original Linux kernel README, see [README](README).
