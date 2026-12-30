# dot1os metadata

See the top-level [README.md](../README.md) and [NOTICE](../NOTICE) for full
upstream credits, links, and original licenses for Linux, OpenWrt,
`openwrt/backports`, and `openwrt/mt76`.

Files in this directory:

- `VERSIONS`: pinned upstream versions and commit hashes.
- `PATCHES.txt`: exact list of OpenWrt patches applied to this branch.
- `LICENSES/OPENWRT-COPYING` and `LICENSES/OPENWRT-GPL-2.0`: OpenWrt's original license files.
- `config/`: OpenWrt generic and per-chip kernel configs.
- `wifi/backports/`: patched OpenWrt `mac80211` backports (6.18.67).
- `wifi/mt76/`: patched OpenWrt `mt76` (39c960c3ada5).
- `scripts/mkits.sh`: OpenWrt FIT image helper script.
- `scripts/sync-openwrt.sh`: script that imported this tree from upstream.
