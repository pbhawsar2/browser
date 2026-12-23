#!/usr/bin/env bash
# Explorer Zero-Issue Regular Engine Updater (with automatic rollback protection).
# Usage:
#   ./update.sh                              # Check & install latest stable CEF/Chromium
#   ./update.sh --tarball /path/to/cef.tbz2  # Install custom znver3 PGO+ThinLTO+BOLT libcef
#   ./update.sh --rollback                   # Instant rollback to previous CEF runtime
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
CEF_DIR="${EXPLORER_CEF_DIR:-$HOME/.local/share/explorer-cef}"
BACKUP_DIR="${CEF_DIR}.prev"
TARBALL=""
ROLLBACK=0

while [[ $# -gt 0 ]]; do
    case "$1" in
        --rollback) ROLLBACK=1; shift ;;
        --tarball=*) TARBALL="${1#*=}"; shift ;;
        --tarball) TARBALL="${2:-}"; shift 2 ;;
        *) shift ;;
    esac
done

if [[ "$ROLLBACK" -eq 1 ]]; then
    if [[ ! -d "$BACKUP_DIR" ]]; then
        echo "No previous CEF backup found at $BACKUP_DIR" >&2
        exit 1
    fi
    pkill -x "explorer" 2>/dev/null || true
    sleep 0.3
    rm -rf "$CEF_DIR"
    mv "$BACKUP_DIR" "$CEF_DIR"
    bash "$SCRIPT_DIR/install.sh"
    echo "Rolled back cleanly to previous CEF runtime."
    exit 0
fi

STAGE="$(mktemp -d /tmp/explorer-cef-update.XXXXXX)"
trap 'rm -rf "$STAGE"' EXIT

if [[ -n "$TARBALL" ]]; then
    if [[ ! -f "$TARBALL" ]]; then
        echo "Custom CEF tarball not found: $TARBALL" >&2
        exit 1
    fi
    if [[ -f "${TARBALL}.sha256" ]]; then
        echo "Verifying SHA-256 checksum (${TARBALL}.sha256)..."
        (cd "$(dirname "$TARBALL")" && sha256sum -c "$(basename "${TARBALL}.sha256")")
    fi
    echo "Staging custom CEF tarball: $TARBALL"
    tar -xf "$TARBALL" -C "$STAGE"
    NEW_VER="custom-$(basename "$TARBALL")"
else
    echo "Checking latest stable Chromium/CEF Linux x64 release..."
    read -r NEW_VER DL_NAME DL_SHA1 < <(python3 -c '
import json, re, urllib.request

def ver_key(vstr: str):
    m = re.match(r"^(\d+)\.(\d+)\.(\d+).*chromium-(\d+)\.(\d+)\.(\d+)\.(\d+)", vstr)
    if m:
        return tuple(int(x) for x in m.groups())
    nums = [int(x) for x in re.findall(r"\d+", vstr)[:6]]
    return tuple(nums + [0] * (7 - len(nums)))

data = json.loads(urllib.request.urlopen("https://cef-builds.spotifycdn.com/index.json", timeout=15).read())
best = None
for v in data["linux64"]["versions"]:
    if v.get("channel") != "stable":
        continue
    min_file = next((f for f in v.get("files", []) if f.get("type") == "minimal"), None)
    if not min_file:
        continue
    key = ver_key(v["cef_version"])
    if best is None or key > best[0]:
        best = (key, v["cef_version"], min_file["name"], min_file.get("sha1", ""))

if not best:
    raise SystemExit(1)
print(best[1], best[2], best[3])
')
    CUR_VER="$(cat "$CEF_DIR/CEF_VERSION" 2>/dev/null || true)"
    if [[ -z "$CUR_VER" && -f "$CEF_DIR/include/cef_version.h" ]]; then
        CUR_VER="$(sed -n 's/^#define CEF_VERSION "\(.*\)"/\1/p' "$CEF_DIR/include/cef_version.h" | head -n 1)"
    fi
    CUR_VER="${CUR_VER:-none}"
    echo "Installed: $CUR_VER"
    echo "Latest:    $NEW_VER"
    if [[ "$CUR_VER" == "$NEW_VER" ]]; then
        echo "Already up to date!"
        exit 0
    fi
    if [[ "$CUR_VER" != "none" ]]; then
        IS_NEWER="$(python3 -c '
import re, sys
def vk(s):
    m = re.match(r"^(\d+)\.(\d+)\.(\d+).*chromium-(\d+)\.(\d+)\.(\d+)\.(\d+)", s)
    if m: return tuple(int(x) for x in m.groups())
    return tuple(int(x) for x in re.findall(r"\d+", s)[:7])
print("1" if vk(sys.argv[2]) > vk(sys.argv[1]) else "0")
' "$CUR_VER" "$NEW_VER")"
        if [[ "$IS_NEWER" != "1" ]]; then
            echo "Installed CEF ($CUR_VER) is already newer than or equal to $NEW_VER — refusing downgrade."
            exit 0
        fi
    fi
    ENC_NAME="$(python3 -c 'import sys, urllib.parse; print(urllib.parse.quote(sys.argv[1]))' "$DL_NAME")"
    echo "Downloading $DL_NAME..."
    curl -fL "https://cef-builds.spotifycdn.com/${ENC_NAME}" -o "$STAGE/cef.tar.bz2"
    if [[ -n "${DL_SHA1:-}" ]]; then
        echo "${DL_SHA1}  $STAGE/cef.tar.bz2" | sha1sum -c -
    fi
    tar -xjf "$STAGE/cef.tar.bz2" -C "$STAGE"
fi

SRC="$(find "$STAGE" -maxdepth 1 -type d -name 'cef_binary_*' | head -n 1)"
if [[ -z "$SRC" || ! -f "$SRC/Release/libcef.so" ]]; then
    echo "Invalid CEF archive (libcef.so missing)" >&2
    exit 1
fi

if command -v llvm-strip >/dev/null 2>&1; then
    # Shared lib runtime keeps .dynsym/.dynstr; llvm-strip cleanly removes Chromium .crel.text + .symtab
    llvm-strip --strip-all "$SRC/Release/libcef.so" 2>/dev/null || true
else
    strip --strip-unneeded "$SRC/Release/libcef.so" 2>/dev/null || true
fi
cp -a "$SRC/Resources/"* "$SRC/Release/"
mkdir -p "$STAGE/final"
cp -a "$SRC/cmake" "$SRC/include" "$SRC/libcef_dll" "$SRC/Release" "$SRC/Resources" "$STAGE/final/"
echo "$NEW_VER" > "$STAGE/final/CEF_VERSION"

# Atomic swap preserving user profile, encrypted vault, cookies, and installed WebApps
pkill -x "explorer" 2>/dev/null || true
sleep 0.4
rm -rf "$BACKUP_DIR"
if [[ -d "$CEF_DIR" ]]; then
    mv "$CEF_DIR" "$BACKUP_DIR"
fi
mv "$STAGE/final" "$CEF_DIR"

echo "Rebuilding & testing Explorer against $NEW_VER..."
INSTALL_ARGS=()
if [[ -n "$TARBALL" ]]; then
    # Retrain Clang PGO against the newly installed custom znver3/BOLT libcef.so
    INSTALL_ARGS+=(--train-pgo)
fi
if ! bash "$SCRIPT_DIR/install.sh" "${INSTALL_ARGS[@]}"; then
    echo "Build/test failed — automatically rolling back to previous CEF runtime!" >&2
    rm -rf "$CEF_DIR"
    [[ -d "$BACKUP_DIR" ]] && mv "$BACKUP_DIR" "$CEF_DIR"
    exit 1
fi

echo "Updated Explorer cleanly to CEF $NEW_VER (rollback available via ./update.sh --rollback)."
