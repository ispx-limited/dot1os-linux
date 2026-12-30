# Guide for AI tools in dot1os-linux

This repository holds the pinned Linux LTS kernel and wireless driver tree for
dot1os. It combines Linux, OpenWrt generic and per-chip patches, OpenWrt
`mac80211` backports, and OpenWrt `mt76`. See [README.md](README.md) and
[NOTICE](NOTICE) for upstream credits, links, and original licenses.

## Branch model (do not violate)

- `linux-6.12` is the shared base branch (Linux 6.12.122, OpenWrt generic patches,
  `dot1os/wifi/backports/`, `dot1os/wifi/mt76/`, and `dot1os/scripts/`).
- Each chip family has its own branch: `chip/<chip>-6.12`.
- **Shared fixes land on `linux-6.12` first.** Propagate them to every chip branch
  with `git merge linux-6.12` (use `scripts/merge-linux-to-chips.sh` from dot1os).
- **Never rebase or force-push shared branches.** Every previously pinned
  `KERNEL_COMMIT` in `dot1os/image/chips/<chip>/chip.conf` must stay permanently
  reachable for reproducible releases and GPL-2.0 source history.
- **Keep chip branches isolated.** Chip-specific fixes belong only on that chip's
  branch so they cannot break other chips.
- If a chip hits a conflict or waits on hardware proof, resolve the conflict in
  real C on that branch (or record `KERNEL_HOLD_REASON="..."` in that chip's
  `chip.conf` inside `dot1os`) without blocking security updates on other chips.

## Attribution rules

- Keep every upstream SPDX tag, copyright notice, author attribution, and license
  file intact (`COPYING`, `LICENSES/`, `dot1os/LICENSES/`, `dot1os/wifi/backports/COPYING`,
  `dot1os/wifi/mt76/LICENSE`).
- Credit OpenWrt with upstream URLs and original license references in commit
  messages when importing upstream patches.
- Update `dot1os/PATCHES.txt` whenever new OpenWrt patches are imported.

## Checks

After merging `linux-6.12` into chip branches, push without `--force`, update
`KERNEL_COMMIT` in `dot1os/image/chips/<chip>/chip.conf`, and run
`scripts/check-kernel.sh --require` in `dot1os`.
