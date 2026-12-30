#!/usr/bin/env bash
# Imports a pinned Linux LTS release, OpenWrt generic and chip patches,
# OpenWrt mac80211 backports, and OpenWrt mt76 into a dot1os-linux git repo.
#
#   scripts/sync-openwrt.sh [dest-repo]
#
# Defaults to ../dot1os-linux relative to this repository root.
set -euo pipefail

LINUX_VER="${LINUX_VER:-6.12.122}"
LINUX_SHA256="${LINUX_SHA256:-9996dbb27157f37ead16b49d64fef540a5a49e87165aeb129dd088d1dfc18f3a}"
OPENWRT_REV="${OPENWRT_REV:-9b2171e9c4934faed2e074f9075c26686b55b505}"
BACKPORTS_VER="${BACKPORTS_VER:-6.18.67}"
BACKPORTS_SHA256="${BACKPORTS_SHA256:-6c73e62e94ac5c8fcf3c7494a3692744cc4dd3dfe8da2a22539639ef7f39c70e}"
MT76_REV="${MT76_REV:-39c960c3ada558b4c2e7915772483d3731573d09}"
PATCH_SERIES="${PATCH_SERIES:-6.12}"
TAG_SUFFIX="${TAG_SUFFIX:-1}"

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
DEST="${1:-$(cd "$ROOT/.." && pwd)/dot1os-linux}"
WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT

echo "Downloading Linux ${LINUX_VER}..."
curl -fsSL "https://cdn.kernel.org/pub/linux/kernel/v6.x/linux-${LINUX_VER}.tar.xz" -o "$WORK/linux.tar.xz"
echo "${LINUX_SHA256}  $WORK/linux.tar.xz" | sha256sum -c -
tar -xJf "$WORK/linux.tar.xz" -C "$WORK"

echo "Downloading OpenWrt backports ${BACKPORTS_VER}..."
curl -fsSL "https://github.com/openwrt/backports/releases/download/backports-v${BACKPORTS_VER}/backports-${BACKPORTS_VER}.tar.zst" -o "$WORK/backports.tar.zst"
echo "${BACKPORTS_SHA256}  $WORK/backports.tar.zst" | sha256sum -c -
tar --zstd -xf "$WORK/backports.tar.zst" -C "$WORK"

echo "Fetching OpenWrt ${OPENWRT_REV}..."
git init -q "$WORK/openwrt"
git -C "$WORK/openwrt" remote add origin https://github.com/openwrt/openwrt.git
git -C "$WORK/openwrt" sparse-checkout set \
    LICENSES \
    target/linux/generic \
    target/linux/ipq40xx \
    target/linux/octeon \
    target/linux/armsr \
    package/kernel/mac80211 \
    package/kernel/mt76 \
    scripts
git -C "$WORK/openwrt" fetch -q --depth 1 --filter=blob:none origin "$OPENWRT_REV"
git -C "$WORK/openwrt" checkout -q FETCH_HEAD

echo "Fetching OpenWrt mt76 ${MT76_REV}..."
git init -q "$WORK/mt76"
git -C "$WORK/mt76" remote add origin https://github.com/openwrt/mt76.git
git -C "$WORK/mt76" fetch -q --depth 1 origin "$MT76_REV"
git -C "$WORK/mt76" checkout -q FETCH_HEAD

# Track every applied OpenWrt patch relative to the openwrt/openwrt root.
BACKPORTS_PATCH_LIST="$WORK/patches-backports.txt"
MT76_PATCH_LIST="$WORK/patches-mt76.txt"
: > "$BACKPORTS_PATCH_LIST"
: > "$MT76_PATCH_LIST"

# Prepare patched OpenWrt mac80211 backports tree.
echo "Patching backports-${BACKPORTS_VER}..."
BP="$WORK/backports-${BACKPORTS_VER}"
OW="$WORK/openwrt"
for dir in build subsys ath ath5k ath9k ath10k ath11k ath12k rt2x00 mt7601u mwl brcm rtl; do
    pdir="$OW/package/kernel/mac80211/patches/$dir"
    [ -d "$pdir" ] || continue
    for patch in "$pdir"/*.patch; do
        [ -e "$patch" ] || continue
        (cd "$BP" && patch -s -p1 --no-backup-if-mismatch < "$patch") || {
            echo "failed applying backports patch: $patch" >&2
            exit 1
        }
        printf '%s\n' "${patch#"$OW/"}" >> "$BACKPORTS_PATCH_LIST"
    done
done
rm -rf "$BP/include/linux/ssb" "$BP/include/linux/bcma" "$BP/include/net/bluetooth"
rm -f \
    "$BP/include/linux/cordic.h" \
    "$BP/include/linux/crc8.h" \
    "$BP/include/linux/eeprom_93cx6.h" \
    "$BP/include/linux/wl12xx.h" \
    "$BP/include/linux/mhi.h" \
    "$BP/include/net/ieee80211.h" \
    "$BP/backport-include/linux/bcm47xx_nvram.h"
printf 'compat-wireless-%s-1-%s\n' "$BACKPORTS_VER" "${OPENWRT_REV:0:12}" > "$BP/compat_version"

# Prepare patched OpenWrt mt76 tree.
echo "Patching mt76..."
rm -rf "$WORK/mt76/.git"
if [ -d "$OW/package/kernel/mt76/patches" ]; then
    for patch in "$OW/package/kernel/mt76/patches"/*.patch; do
        [ -e "$patch" ] || continue
        (cd "$WORK/mt76" && patch -s -p1 --no-backup-if-mismatch < "$patch") || {
            echo "failed applying mt76 patch: $patch" >&2
            exit 1
        }
        printf '%s\n' "${patch#"$OW/"}" >> "$MT76_PATCH_LIST"
    done
fi

# Initialize destination repository.
mkdir -p "$DEST"
if [ ! -d "$DEST/.git" ]; then
    git -C "$DEST" init -q -b "linux-${PATCH_SERIES}"
fi
git -C "$DEST" config user.name "dot1os"
git -C "$DEST" config user.email "engineering@ispx.co"
git -C "$DEST" config core.autocrlf false
git -C "$DEST" config core.filemode true

# Ensure origin points to ispx-limited/dot1os-linux if unset.
if ! git -C "$DEST" remote get-url origin >/dev/null 2>&1; then
    git -C "$DEST" remote add origin https://github.com/ispx-limited/dot1os-linux.git
fi

clean_tree() {
    find "$DEST" -mindepth 1 -maxdepth 1 ! -name .git -exec rm -rf {} +
}

apply_openwrt_patches() {
    local target="$1"
    local patch_log="${2:-}"
    local src="$OW/target/linux"
    for files in "$src/$target/files" "$src/$target/files-${PATCH_SERIES}"; do
        [ ! -d "$files" ] || cp -a "$files/." "$DEST/"
    done
    local dirs
    if [ "$target" = generic ]; then
        dirs="generic/backport-${PATCH_SERIES} generic/pending-${PATCH_SERIES} generic/hack-${PATCH_SERIES}"
    else
        dirs="$target/patches-${PATCH_SERIES}"
    fi
    for folder in $dirs; do
        [ -d "$src/$folder" ] || continue
        for patch in "$src/$folder"/*.patch; do
            [ -e "$patch" ] || continue
            case "$patch" in
                */204-module_strip.patch|*/205-backtrace_module_info.patch|*/402-mtd-blktrans-call-add-disks*) continue ;;
            esac
            (cd "$DEST" && patch -s -p1 --no-backup-if-mismatch < "$patch") || {
                echo "failed applying kernel patch: $patch" >&2
                exit 1
            }
            if [ -n "$patch_log" ]; then
                printf '%s\n' "${patch#"$OW/"}" >> "$patch_log"
            fi
        done
    done
}

# Build base branch linux-6.12.
echo "Building base branch linux-${PATCH_SERIES}..."
git -C "$DEST" checkout -q --orphan "tmp-base-${PATCH_SERIES}" 2>/dev/null || git -C "$DEST" checkout -q "tmp-base-${PATCH_SERIES}"
clean_tree
cp -a "$WORK/linux-${LINUX_VER}/." "$DEST/"
git -C "$DEST" add -A
git -C "$DEST" commit -q -m "linux: import vanilla Linux ${LINUX_VER}" \
    -m "Upstream: https://cdn.kernel.org/pub/linux/kernel/v6.x/linux-${LINUX_VER}.tar.xz
SHA-256: ${LINUX_SHA256}
License: GPL-2.0-only WITH Linux-syscall-note (see COPYING and LICENSES/preferred/GPL-2.0)"

GENERIC_PATCH_LIST="$WORK/patches-generic.txt"
: > "$GENERIC_PATCH_LIST"
apply_openwrt_patches generic "$GENERIC_PATCH_LIST"
printf '\nccflags-y += -O2\n' >> "$DEST/lib/zstd/Makefile"
git -C "$DEST" add -A
git -C "$DEST" commit -q -m "openwrt: apply generic ${PATCH_SERIES} files and patches (${OPENWRT_REV:0:12})" \
    -m "Credit: OpenWrt (https://openwrt.org/)
Upstream: https://github.com/openwrt/openwrt/tree/${OPENWRT_REV}
License: GPL-2.0-only (original OpenWrt license in dot1os/LICENSES/OPENWRT-COPYING)
Applied patch list: dot1os/PATCHES.txt"

mkdir -p "$DEST/dot1os/wifi" "$DEST/dot1os/config" "$DEST/dot1os/scripts" "$DEST/dot1os/LICENSES"
cp -a "$BP" "$DEST/dot1os/wifi/backports"
cp -a "$WORK/mt76" "$DEST/dot1os/wifi/mt76"
cp "$OW/COPYING" "$DEST/dot1os/LICENSES/OPENWRT-COPYING"
cp "$OW/LICENSES/GPL-2.0" "$DEST/dot1os/LICENSES/OPENWRT-GPL-2.0"
cp "$OW/target/linux/generic/config-${PATCH_SERIES}" "$DEST/dot1os/config/generic.config"
cp "$OW/scripts/mkits.sh" "$DEST/dot1os/scripts/mkits.sh"
chmod +x "$DEST/dot1os/scripts/mkits.sh"
cp "$0" "$DEST/dot1os/scripts/sync-openwrt.sh"
chmod +x "$DEST/dot1os/scripts/sync-openwrt.sh"

{
    printf '# OpenWrt patches applied by dot1os/scripts/sync-openwrt.sh\n'
    printf '# Upstream: https://github.com/openwrt/openwrt/tree/%s\n' "$OPENWRT_REV"
    printf '# License: GPL-2.0-only (see dot1os/LICENSES/OPENWRT-COPYING)\n'
    printf '\n[generic]\n'
    cat "$GENERIC_PATCH_LIST"
    printf '\n[backports]\n'
    cat "$BACKPORTS_PATCH_LIST"
    printf '\n[mt76]\n'
    cat "$MT76_PATCH_LIST"
} > "$DEST/dot1os/PATCHES.txt"

cat > "$DEST/NOTICE" <<EOF
NOTICE

dot1os-linux combines source code and patches from the upstream open source
projects listed below. Every imported file retains its original copyright
notices, author attribution, and SPDX license identifiers.

1. Linux kernel ${LINUX_VER}
   Project: https://kernel.org/
   Source: https://cdn.kernel.org/pub/linux/kernel/v6.x/linux-${LINUX_VER}.tar.xz
   SHA-256: ${LINUX_SHA256}
   License: GPL-2.0-only WITH Linux-syscall-note
   License text: COPYING and LICENSES/preferred/GPL-2.0

2. OpenWrt (${OPENWRT_REV})
   Project: https://openwrt.org/
   Source: https://github.com/openwrt/openwrt/tree/${OPENWRT_REV}
   Included work: generic and per-chip Linux ${PATCH_SERIES} files, patches, and
   configs, wireless driver patches for mac80211 backports and mt76, and
   scripts/mkits.sh.
   License: GPL-2.0-only
   License text: dot1os/LICENSES/OPENWRT-COPYING and dot1os/LICENSES/OPENWRT-GPL-2.0
   Applied patch list: dot1os/PATCHES.txt

3. OpenWrt mac80211 backports (${BACKPORTS_VER})
   Project: https://github.com/openwrt/backports
   Source: https://github.com/openwrt/backports/releases/tag/backports-v${BACKPORTS_VER}
   SHA-256: ${BACKPORTS_SHA256}
   Location: dot1os/wifi/backports/
   License: GPL-2.0-only
   License text: dot1os/wifi/backports/COPYING

4. OpenWrt mt76 (${MT76_REV})
   Project: https://github.com/openwrt/mt76
   Source: https://github.com/openwrt/mt76/tree/${MT76_REV}
   Location: dot1os/wifi/mt76/
   License: BSD-3-Clause, ISC, and GPL-2.0-only per original file headers
   License text: dot1os/wifi/mt76/LICENSE

This repository is maintained by ispx (https://github.com/ispx-limited) as the
pinned kernel and wireless driver tree for dot1os. Full credit for the board
support, kernel fixes, and wireless driver backports goes to the Linux kernel
and OpenWrt maintainers and contributors.
EOF

cat > "$DEST/README.md" <<EOF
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
| Linux kernel | \`${LINUX_VER}\` | [kernel.org](https://kernel.org/) / [tarball](https://cdn.kernel.org/pub/linux/kernel/v6.x/linux-${LINUX_VER}.tar.xz) | \`GPL-2.0-only WITH Linux-syscall-note\` ([COPYING](COPYING), [GPL-2.0](LICENSES/preferred/GPL-2.0)) |
| OpenWrt | \`${OPENWRT_REV:0:12}\` | [openwrt.org](https://openwrt.org/) / [openwrt/openwrt](https://github.com/openwrt/openwrt/tree/${OPENWRT_REV}) | \`GPL-2.0-only\` ([OPENWRT-COPYING](dot1os/LICENSES/OPENWRT-COPYING), [GPL-2.0](dot1os/LICENSES/OPENWRT-GPL-2.0)) |
| OpenWrt backports | \`${BACKPORTS_VER}\` | [openwrt/backports](https://github.com/openwrt/backports/releases/tag/backports-v${BACKPORTS_VER}) | \`GPL-2.0-only\` ([COPYING](dot1os/wifi/backports/COPYING)) |
| OpenWrt mt76 | \`${MT76_REV:0:12}\` | [openwrt/mt76](https://github.com/openwrt/mt76/tree/${MT76_REV}) | \`BSD-3-Clause\` / \`ISC\` / \`GPL-2.0-only\` per file ([LICENSE](dot1os/wifi/mt76/LICENSE)) |

See [NOTICE](NOTICE) for full SHA-256 digests and provenance notes, and
[dot1os/PATCHES.txt](dot1os/PATCHES.txt) for every applied OpenWrt patch file
path relative to \`openwrt/openwrt\`. Every imported file keeps its original
SPDX tag, copyright notice, and author attribution.

## Branches

- \`linux-${PATCH_SERIES}\`: Linux ${LINUX_VER} plus OpenWrt generic ${PATCH_SERIES} files and patches, patched OpenWrt \`mac80211\` backports (\`${BACKPORTS_VER}\`) under \`dot1os/wifi/backports/\`, patched OpenWrt \`mt76\` (\`${MT76_REV:0:12}\`) under \`dot1os/wifi/mt76/\`, and \`dot1os/scripts/mkits.sh\`.
- \`chip/ipq40xx-${PATCH_SERIES}\`: \`linux-${PATCH_SERIES}\` plus OpenWrt \`ipq40xx\` files, patches, and chip config.
- \`chip/octeon-${PATCH_SERIES}\`: \`linux-${PATCH_SERIES}\` plus OpenWrt \`octeon\` files, patches, and chip config.
- \`chip/virt-${PATCH_SERIES}\`: \`linux-${PATCH_SERIES}\` plus OpenWrt \`armsr\` files, patches, and armv7 chip config.

## Why one branch per chip

This layout is designed for AI coding agents and security auditing rather than manual patch-file maintenance.

- **Real C source in git, not stacked \`.patch\` files.** Every line of C compiled for a chip lives directly on that chip's branch with normal \`git log\` and \`git blame\`. Coding agents and reviewers resolve standard 3-way git merge conflicts instead of hand-editing unified diffs with fragile hunk offsets.
- **No cross-chip bleed.** OpenWrt target patches modify shared kernel files such as \`head.S\`, \`skbuff.h\`, and \`pcie-qcom.c\`. Separate chip branches keep one chip's changes out of every other chip's build.
- **Independent security rollouts with permanent history.** Each chip pins its own commit hash in \`dot1os/image/chips/<chip>/chip.conf\`. A shared fix lands once on \`linux-${PATCH_SERIES}\` and propagates to each \`chip/<chip>-${PATCH_SERIES}\` branch via \`git merge linux-${PATCH_SERIES}\` (never rebase or force-push on shared branches). Every previously pinned commit stays permanently reachable for reproducible releases and GPL-2.0 source history, and a conflict or pending hardware proof on one chip never blocks a security update on another.

## Upstream pins

- Linux: \`${LINUX_VER}\` (SHA-256 \`${LINUX_SHA256}\`)
- OpenWrt: \`${OPENWRT_REV}\`
- backports: \`${BACKPORTS_VER}\` (SHA-256 \`${BACKPORTS_SHA256}\`)
- mt76: \`${MT76_REV}\`

## Updating from upstream

Run \`dot1os/scripts/sync-openwrt.sh\` from dot1os to import an updated Linux
LTS release, OpenWrt patch set, \`mac80211\` backports release, or \`mt76\`
revision. Keep all upstream copyright notices, license files, and patch
attribution intact.

For the original Linux kernel README, see [README](README).
EOF

cat > "$DEST/dot1os/README.md" <<EOF
# dot1os metadata

See the top-level [README.md](../README.md) and [NOTICE](../NOTICE) for full
upstream credits, links, and original licenses for Linux, OpenWrt,
\`openwrt/backports\`, and \`openwrt/mt76\`.

Files in this directory:

- \`VERSIONS\`: pinned upstream versions and commit hashes.
- \`PATCHES.txt\`: exact list of OpenWrt patches applied to this branch.
- \`LICENSES/OPENWRT-COPYING\` and \`LICENSES/OPENWRT-GPL-2.0\`: OpenWrt's original license files.
- \`config/\`: OpenWrt generic and per-chip kernel configs.
- \`wifi/backports/\`: patched OpenWrt \`mac80211\` backports (${BACKPORTS_VER}).
- \`wifi/mt76/\`: patched OpenWrt \`mt76\` (${MT76_REV:0:12}).
- \`scripts/mkits.sh\`: OpenWrt FIT image helper script.
- \`scripts/sync-openwrt.sh\`: script that imported this tree from upstream.
EOF
cat > "$DEST/dot1os/VERSIONS" <<EOF
LINUX=${LINUX_VER}
OPENWRT=${OPENWRT_REV}
BACKPORTS=${BACKPORTS_VER}
MT76=${MT76_REV}
EOF
git -C "$DEST" add -A
git -C "$DEST" commit -q -m "dot1os: add patched backports ${BACKPORTS_VER}, mt76, and attribution" \
    -m "Credit: OpenWrt (https://openwrt.org/)
Backports: https://github.com/openwrt/backports/releases/tag/backports-v${BACKPORTS_VER} (GPL-2.0-only)
Backports patches: https://github.com/openwrt/openwrt/tree/${OPENWRT_REV}/package/kernel/mac80211/patches (GPL-2.0-only)
mt76: https://github.com/openwrt/mt76/tree/${MT76_REV} (BSD-3-Clause, ISC, GPL-2.0-only)
mt76 patches: https://github.com/openwrt/openwrt/tree/${OPENWRT_REV}/package/kernel/mt76/patches (GPL-2.0-only)
mkits.sh: https://github.com/openwrt/openwrt/blob/${OPENWRT_REV}/scripts/mkits.sh (GPL-2.0-only)
See README.md, NOTICE, dot1os/LICENSES/OPENWRT-COPYING, and dot1os/PATCHES.txt."
git -C "$DEST" branch -f "linux-${PATCH_SERIES}" HEAD
git -C "$DEST" checkout -q "linux-${PATCH_SERIES}"
git -C "$DEST" branch -D "tmp-base-${PATCH_SERIES}" >/dev/null

# Build per-chip branches on top of linux-6.12.
build_chip() {
    local chip="$1"
    local ow_target="$2"
    shift 2
    echo "Building chip branch chip/${chip}-${PATCH_SERIES}..."
    git -C "$DEST" checkout -q -B "chip/${chip}-${PATCH_SERIES}" "linux-${PATCH_SERIES}"
    local chip_patch_list="$WORK/patches-${chip}.txt"
    : > "$chip_patch_list"
    apply_openwrt_patches "$ow_target" "$chip_patch_list"
    if [ -s "$chip_patch_list" ]; then
        printf '\n[%s]\n' "$ow_target" >> "$DEST/dot1os/PATCHES.txt"
        cat "$chip_patch_list" >> "$DEST/dot1os/PATCHES.txt"
    fi
    : > "$DEST/dot1os/config/chip.config"
    for cfg in "$@"; do
        [ ! -e "$OW/target/linux/$cfg" ] || cat "$OW/target/linux/$cfg" >> "$DEST/dot1os/config/chip.config"
    done
    git -C "$DEST" add -A
    git -C "$DEST" commit -q --allow-empty -m "openwrt(${chip}): apply ${ow_target} ${PATCH_SERIES} files, patches, and config" \
        -m "Credit: OpenWrt (https://openwrt.org/)
Upstream: https://github.com/openwrt/openwrt/tree/${OPENWRT_REV}/target/linux/${ow_target}
License: GPL-2.0-only (original OpenWrt license in dot1os/LICENSES/OPENWRT-COPYING)
Applied patch list: dot1os/PATCHES.txt"
    git -C "$DEST" tag -f "${chip}-${LINUX_VER}-${TAG_SUFFIX}" HEAD
}

build_chip ipq40xx ipq40xx "ipq40xx/config-${PATCH_SERIES}"
build_chip octeon octeon "octeon/config-${PATCH_SERIES}"
build_chip virt armsr "armsr/config-${PATCH_SERIES}" "armsr/armv7/config-${PATCH_SERIES}"

git -C "$DEST" checkout -q "linux-${PATCH_SERIES}"

echo "=== RESULT ==="
for b in "linux-${PATCH_SERIES}" "chip/ipq40xx-${PATCH_SERIES}" "chip/octeon-${PATCH_SERIES}" "chip/virt-${PATCH_SERIES}"; do
    printf '%s %s\n' "$b" "$(git -C "$DEST" rev-parse "$b")"
done
