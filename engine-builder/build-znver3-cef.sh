#!/usr/bin/env bash
# ==============================================================================
# Explorer Cloud / Workstation Engine Builder
# Compiles a custom AMD Zen 3 (-march=znver3 -mtune=znver3) + Official PGO +
# ThinLTO + optional LLVM BOLT drop-in `libcef.so` for Explorer Browser.
#
# Hardware Recommendations:
#   - Recommended: 32+ GB RAM, 160+ GB SSD (GitHub Larger Runner / cloud VM)
#   - Low-RAM host (16 GB RAM + 16+ GB swap): set LOW_RAM_MODE=1 (auto-detected)
#
# Usage:
#   CEF_BRANCH=8127 bash engine-builder/build-znver3-cef.sh
#   CEF_BRANCH=8127 ENABLE_BOLT=1 bash engine-builder/build-znver3-cef.sh
#   # Then install the resulting tarball onto your laptop with ZERO code changes:
#   ./update.sh --tarball cef_binary_*_minimal.tar.bz2
# ==============================================================================
set -euo pipefail

CEF_BRANCH="${CEF_BRANCH:-8127}"
WORK_DIR="${WORK_DIR:-$PWD/cef-znver3-build}"
TARGET_ARCH="${TARGET_ARCH:-znver3}"
PGO_PROFILE="${PGO_PROFILE:-}"
# Default 0: Chromium 158 enables -Wa,--crel (.crel.text) which causes llvm-bolt/perf2bolt
# --strict to reject unclaimed PC-relative relocs and peaks >31 GiB VM in profile-free passes.
ENABLE_BOLT="${ENABLE_BOLT:-0}"
BOLT_PROFILE="${BOLT_PROFILE:-}"
LOW_RAM_MODE="${LOW_RAM_MODE:-auto}"
CHECKOUT_ONLY="${CHECKOUT_ONLY:-0}"
SKIP_CHECKOUT="${SKIP_CHECKOUT:-0}"
GN_ONLY="${GN_ONLY:-0}"
DISTRIB_ONLY="${DISTRIB_ONLY:-0}"
FORCE_BOLT="${FORCE_BOLT:-0}"
BOLT_THREADS="${BOLT_THREADS:-}"
NO_CHROMIUM_HISTORY="${NO_CHROMIUM_HISTORY:-1}"

if [[ "$LOW_RAM_MODE" == "auto" && -r /proc/meminfo ]]; then
    MEM_KB="$(awk '/^MemTotal:/ {print $2}' /proc/meminfo)"
    if [[ -n "$MEM_KB" && "$MEM_KB" -lt 25165824 ]]; then
        LOW_RAM_MODE=1
    else
        LOW_RAM_MODE=0
    fi
fi

# Work around distro /etc/uv/uv.toml keys (e.g. Fedora 45 system-certs = true) that
# Chromium depot_tools' older pinned vpython3/uv_bootstrap.py rejects: keep depot_tools
# at main (which sets UV_NO_CONFIG=true internally) and export UV_NO_CONFIG=1.
export UV_NO_CONFIG="${UV_NO_CONFIG:-1}"
export UV_NATIVE_TLS="${UV_NATIVE_TLS:-true}"
export GCLIENT_JOBS="${GCLIENT_JOBS:-$(nproc)}"
KEEP_DEPOT_MAIN=0
if grep -q 'system-certs' /etc/uv/uv.toml 2>/dev/null; then
    KEEP_DEPOT_MAIN=1
fi

echo "=== Explorer Engine Builder (${TARGET_ARCH} + Official PGO + ThinLTO + BOLT=${ENABLE_BOLT}) ==="
echo "Branch: ${CEF_BRANCH} | Workspace: ${WORK_DIR} | Low-RAM mode: ${LOW_RAM_MODE}"
mkdir -p "$WORK_DIR"

# Auto-bootstrap full (non-shallow) depot_tools locally because automate-git.py
# checks out the pinned commit in cef/CHROMIUM_BUILD_COMPATIBILITY.txt.
if command -v gclient >/dev/null 2>&1; then
    DEPOT_DIR="$(dirname "$(command -v gclient)")"
else
    DEPOT_DIR="$WORK_DIR/depot_tools"
    if [[ ! -d "$DEPOT_DIR" ]]; then
        echo "Cloning Chromium depot_tools into $DEPOT_DIR..."
        git clone https://chromium.googlesource.com/chromium/tools/depot_tools.git "$DEPOT_DIR"
    fi
    export PATH="$DEPOT_DIR:$PATH"
fi
if [[ -d "$DEPOT_DIR/.git" ]] && [[ "$(git -C "$DEPOT_DIR" rev-parse --is-shallow-repository 2>/dev/null || echo false)" == "true" ]]; then
    echo "Unshallowing depot_tools so automate-git.py can checkout pinned compatibility revision..."
    git -C "$DEPOT_DIR" fetch --unshallow
fi

if ! command -v gclient >/dev/null 2>&1 || ! command -v autoninja >/dev/null 2>&1; then
    echo "ERROR: depot_tools (gclient/autoninja) failed to initialize in PATH." >&2
    exit 1
fi

# Resolve LLVM BOLT binary cleanly (note: OS package 'bolt' is Thunderbolt boltd, NOT llvm-bolt!)
LLVM_BOLT_BIN="${LLVM_BOLT_BIN:-}"
if [[ -z "$LLVM_BOLT_BIN" && "$ENABLE_BOLT" == "1" ]]; then
    for cand in llvm-bolt llvm-bolt-23 llvm-bolt-21 llvm-bolt-20 llvm-bolt-19 llvm-bolt-18; do
        if command -v "$cand" >/dev/null 2>&1; then
            LLVM_BOLT_BIN="$(command -v "$cand")"
            break
        fi
    done
    if [[ -z "$LLVM_BOLT_BIN" ]]; then
        echo "NOTE: llvm-bolt not found (install Fedora 'llvm-bolt' or Ubuntu LLVM BOLT package); proceeding with PGO+ThinLTO+${TARGET_ARCH} only." >&2
    else
        echo "Using LLVM BOLT binary: $LLVM_BOLT_BIN"
    fi
fi

# Upstream automate-git.py invokes `autoninja` directly and ignores NINJA_JOBS.
# In Low-RAM mode (<24 GiB RAM), bound `-j` cleanly by total RAM+Swap so we still saturate all cores
# when sufficient swap/ZRAM is present (`concurrent_links=1` keeps ThinLTO links single-file).
if [[ "$LOW_RAM_MODE" == "1" ]]; then
    TOTAL_VM_KB="$(awk '/^(MemTotal|SwapTotal):/ {s+=$2} END {print s+0}' /proc/meminfo 2>/dev/null || echo 0)"
    DEFAULT_JOBS="$(nproc)"
    if [[ "$TOTAL_VM_KB" -lt 25165824 && "$DEFAULT_JOBS" -gt 8 ]]; then
        DEFAULT_JOBS=8
    fi
    export NINJA_JOBS="${NINJA_JOBS:-$DEFAULT_JOBS}"
    LOWRAM_BIN="$WORK_DIR/.lowram-bin"
    CLEAN_PATH="$(printf '%s' "$PATH" | tr ':' '\n' | grep -Fxv "$LOWRAM_BIN" | paste -sd: -)"
    REAL_AUTONINJA="$(PATH="$CLEAN_PATH" command -v autoninja)"
    mkdir -p "$LOWRAM_BIN"
    cat > "$LOWRAM_BIN/autoninja" <<EOF
#!/usr/bin/env bash
for a in "\$@"; do
    case "\$a" in
        -j|-j*) exec "$REAL_AUTONINJA" "\$@" ;;
    esac
done
exec "$REAL_AUTONINJA" -j "$NINJA_JOBS" "\$@"
EOF
    chmod 755 "$LOWRAM_BIN/autoninja"
    export PATH="$LOWRAM_BIN:$CLEAN_PATH"
    echo "Low-RAM autoninja active: -j ${NINJA_JOBS} + concurrent_links=1 (Total Mem+Swap: $((TOTAL_VM_KB / 1024)) MiB)"
fi

AUTOMATE="$WORK_DIR/automate-git.py"
if [[ ! -f "$AUTOMATE" ]]; then
    curl -fsSL "https://bitbucket.org/chromiumembedded/cef/raw/master/tools/automate/automate-git.py" -o "$AUTOMATE"
fi

CHROMIUM_SRC="$WORK_DIR/chromium/src"
COMPILER_GN="$CHROMIUM_SRC/build/config/compiler/BUILD.gn"
export GN_OUT_CONFIGS="${GN_OUT_CONFIGS:-Release_GN_x64}"
export CEF_ARCHIVE_FORMAT=tar.bz2

if [[ "$DISTRIB_ONLY" != "1" ]]; then
# 1. Checkout Chromium + CEF sources + PGO profiles (skip initial build so we inject znver3/BOLT flags first)
if [[ "$SKIP_CHECKOUT" != "1" ]]; then
    if [[ "$KEEP_DEPOT_MAIN" == "1" && -d "$DEPOT_DIR/.git" ]]; then
        git -C "$DEPOT_DIR" checkout main >/dev/null 2>&1 || true
    fi
    CHECKOUT_ARGS=(
        --download-dir="$WORK_DIR"
        --branch="$CEF_BRANCH"
        --depot-tools-dir="$DEPOT_DIR"
        --x64-build
        --with-pgo-profiles
        --no-debug-build
        --no-build
        --no-distrib
    )
    if [[ "$KEEP_DEPOT_MAIN" == "1" ]]; then
        CHECKOUT_ARGS+=(--no-depot-tools-update)
    fi
    if [[ "$NO_CHROMIUM_HISTORY" == "1" ]]; then
        CHECKOUT_ARGS+=(--no-chromium-history)
    fi
    python3 "$AUTOMATE" "${CHECKOUT_ARGS[@]}"
fi

# 2. Ensure Chromium Linux PGO profile is present when chrome_pgo_phase=2 is requested
USE_PGO_PHASE=2
if [[ -n "$PGO_PROFILE" ]]; then
    if [[ ! -f "$PGO_PROFILE" ]]; then
        echo "ERROR: Custom PGO_PROFILE does not exist: $PGO_PROFILE" >&2
        exit 1
    fi
    echo "Using custom PGO profile: $PGO_PROFILE"
else
    PGO_SCRIPT="$CHROMIUM_SRC/tools/update_pgo_profiles.py"
    if [[ -f "$PGO_SCRIPT" ]]; then
        echo "Fetching official Chromium Linux PGO profile for branch ${CEF_BRANCH}..."
        (
            cd "$CHROMIUM_SRC"
            python3 tools/update_pgo_profiles.py \
                --target=linux update \
                --gs-url-base=chromium-optimization-profiles/pgo_profiles || true
        )
    fi
    FOUND_PGO="$(find "$CHROMIUM_SRC/chrome/build/pgo_profiles" -maxdepth 1 -name 'chrome-linux-*.profdata' 2>/dev/null | head -n 1 || true)"
    if [[ -n "$FOUND_PGO" ]]; then
        echo "Verified official Chromium Linux PGO profile: $FOUND_PGO"
    else
        echo "WARNING: Official Chromium Linux PGO .profdata not found; falling back to chrome_pgo_phase=0 (ThinLTO + ${TARGET_ARCH} still active)." >&2
        USE_PGO_PHASE=0
    fi
fi

if [[ "$CHECKOUT_ONLY" == "1" ]]; then
    echo "=== CHECKOUT_ONLY=1 complete (chromium/src + CEF ${CEF_BRANCH} + PGO ready; skipping compile) ==="
    exit 0
fi

# 3. Inject AMD Zen 3 (-march=znver3 -mtune=znver3) for C/C++/Rust/LLD-ThinLTO,
#    upgrade ThinLTO max level to --lto-O3, and wire libcef.so to thinlto_optimize_max + scoped --emit-relocs.
EMIT_BOLT_RELOCS=0
if [[ "$ENABLE_BOLT" == "1" ]]; then
    EMIT_BOLT_RELOCS=1
fi
CPU_ABI_GN="$CHROMIUM_SRC/build/config/compiler_cpu_abi.gn"
CEF_BUILD_GN="$CHROMIUM_SRC/cef/BUILD.gn"
python3 - "$CPU_ABI_GN" "$COMPILER_GN" "$CEF_BUILD_GN" "$TARGET_ARCH" "$EMIT_BOLT_RELOCS" <<'PY'
import pathlib, re, sys

cpu_abi_p = pathlib.Path(sys.argv[1])
comp_p = pathlib.Path(sys.argv[2])
cef_p = pathlib.Path(sys.argv[3])
arch = sys.argv[4]
emit_bolt = sys.argv[5] == "1"

# 3a. Target Chromium 158's x64 block inside build/config/compiler_cpu_abi.gn (C/C++/LLD-ThinLTO)
abi_txt = cpu_abi_p.read_text()
m_abi = "# EXPLORER_ZNVER3_OPT"
if m_abi not in abi_txt:
    needle = '    cpu_abi_cflags += [ "-msse3" ]'
    if abi_txt.count(needle) != 1:
        raise SystemExit(f"ERROR: Unexpected count for {needle!r} in {cpu_abi_p}")
    inject = (
        f'{needle}\n'
        f'    {m_abi}\n'
        f'    if (is_linux && !is_android && !is_fuchsia && !is_chromeos_device) {{\n'
        f'      cpu_abi_cflags += [ "-march={arch}", "-mtune={arch}" ]\n'
        f'      cpu_abi_ldflags += [ "-march={arch}", "-mtune={arch}", "-Wl,-mllvm,-mcpu={arch}" ]\n'
        f'    }}'
    )
    cpu_abi_p.write_text(abi_txt.replace(needle, inject, 1))
    print(f"Patched {cpu_abi_p}: C/C++/ThinLTO -> -march={arch} -mtune={arch}")

# 3b. Target Chromium Rust crates (-Ctarget-cpu=znver3) & upgrade thinlto_optimize_max to --lto-O3
comp_txt = comp_p.read_text()
m_rust = "# EXPLORER_ZNVER3_RUST"
if m_rust not in comp_txt:
    r_needle = '"-Cdefault-linker-libraries",'
    if comp_txt.count(r_needle) != 1:
        raise SystemExit(f"ERROR: Unexpected count for {r_needle!r} in {comp_p}")
    # Insert clean platform-gated rustflags block right after rustflags += [ "-Cdefault-linker-libraries", ]
    r_pat = r'(rustflags\s*\+=\s*\[\s*[^\]]*"-Cdefault-linker-libraries",\s*\])'
    r_rep = (
        f'\\1\n'
        f'  {m_rust}\n'
        f'  if (is_linux && current_cpu == "x64") {{\n'
        f'    rustflags += [ "-Ctarget-cpu={arch}" ]\n'
        f'  }}'
    )
    comp_txt, cnt = re.subn(r_pat, r_rep, comp_txt, count=1, flags=re.S)
    if cnt != 1:
        raise SystemExit(f"ERROR: Could not patch rustflags in {comp_p}")
    print(f"Patched {comp_p}: Rust -> -Ctarget-cpu={arch}")

m_lto = "# EXPLORER_LTO_O3"
if m_lto not in comp_txt:
    lto_needle = '    if (thin_lto_enable_optimizations) {\n      lto_opt_level = 2'
    if comp_txt.count(lto_needle) != 1:
        raise SystemExit(f"ERROR: Unexpected count for thinlto_optimize_max in {comp_p}")
    comp_txt = comp_txt.replace(
        lto_needle,
        f'    if (thin_lto_enable_optimizations) {{\n      {m_lto}\n      lto_opt_level = 3',
        1,
    )
    print(f"Patched {comp_p}: thinlto_optimize_max -> --lto-O3")
comp_p.write_text(comp_txt)

# 3c. Wire CEF's shared_library("libcef") to thinlto_optimize_max (matches chrome/BUILD.gn) + scoped BOLT relocs
cef_txt = cef_p.read_text()
m_cef = "# EXPLORER_LIBCEF_OPT"
if m_cef not in cef_txt:
    cef_needle = '    if (is_linux) {\n      # Disable \'duplicate symbol\' linker errors.\n      ldflags = [ "-Wl,--allow-multiple-definition" ]'
    if cef_txt.count(cef_needle) != 1:
        raise SystemExit(f"ERROR: Unexpected count for Linux libcef block in {cef_p}")
    bolt_line = '\n      ldflags += [ "-Wl,--emit-relocs" ]' if emit_bolt else ''
    cef_rep = (
        f'    if (is_linux) {{\n'
        f'      {m_cef}\n'
        f'      configs -= [ "//build/config/compiler:thinlto_optimize_default" ]\n'
        f'      configs += [ "//build/config/compiler:thinlto_optimize_max" ]\n'
        f'      # Disable \'duplicate symbol\' linker errors.\n'
        f'      ldflags = [ "-Wl,--allow-multiple-definition" ]{bolt_line}'
    )
    cef_p.write_text(cef_txt.replace(cef_needle, cef_rep, 1))
    print(f"Patched {cef_p}: shared_library(libcef) -> thinlto_optimize_max" + (" + --emit-relocs" if emit_bolt else ""))
PY

# 4. Compose Official + ThinLTO + PGO GN defines
GN_OPTS=(
    "is_official_build=true"
    "is_debug=false"
    "symbol_level=0"
    "blink_symbol_level=0"
    "v8_symbol_level=0"
    "use_thin_lto=true"
    "thin_lto_enable_optimizations=true"
    "chrome_pgo_phase=${USE_PGO_PHASE}"
    "v8_enable_maglev=true"
    "v8_enable_turbofan=true"
    "proprietary_codecs=true"
    "ffmpeg_branding=\"Chrome\""
    "enable_widevine=true"
    "use_vaapi=true"
    "use_ozone=true"
    "ozone_platform_wayland=true"
    "ozone_platform_x11=true"
    "use_sysroot=true"
    "enable_reporting=false"
    "enable_background_mode=false"
    "enable_remoting=false"
    "enable_print_preview=true"
    "use_official_google_api_keys=false"
)
if [[ -n "$PGO_PROFILE" ]]; then
    GN_OPTS+=("pgo_data_path=\"$PGO_PROFILE\"")
fi
if [[ "$LOW_RAM_MODE" == "1" ]]; then
    GN_OPTS+=("use_debug_fission=false")
fi

export GN_OUT_CONFIGS="${GN_OUT_CONFIGS:-Release_GN_x64}"
export GN_DEFINES="${GN_OPTS[*]}"
export CEF_ARCHIVE_FORMAT=tar.bz2

if [[ "$GN_ONLY" == "1" ]]; then
    echo "=== Running GN generation verification (GN_ONLY=1) ==="
    python3 "$CHROMIUM_SRC/cef/tools/gclient_hook.py"
    exit 0
fi

# 5. Compile libcef.so + cefsimple + chrome_sandbox (without packaging yet so we can apply LLVM BOLT first)
python3 "$AUTOMATE" \
    --download-dir="$WORK_DIR" \
    --branch="$CEF_BRANCH" \
    --depot-tools-dir="$DEPOT_DIR" \
    --x64-build \
    --build-target=cefsimple \
    --no-update \
    --no-debug-build \
    --no-distrib \
    --force-build
fi

# 6. Optional Post-Link LLVM BOLT pass on libcef.so (validated before replacing; safe fallback)
OUT_LIBCEF="$CHROMIUM_SRC/out/Release_GN_x64/libcef.so"
if [[ "$ENABLE_BOLT" == "1" && -f "$OUT_LIBCEF" ]]; then
    TOTAL_VM_KB="$(awk '/^(MemTotal|SwapTotal):/ {s+=$2} END {print s+0}' /proc/meminfo 2>/dev/null || echo 0)"
    if [[ "$FORCE_BOLT" != "1" && "$TOTAL_VM_KB" -lt 46137344 ]]; then
        echo "NOTE: Total Mem+Swap is $((TOTAL_VM_KB / 1024)) MiB (< 44 GiB) — skipping llvm-bolt to avoid OOM; keeping verified PGO+ThinLTO+${TARGET_ARCH} libcef.so (override with FORCE_BOLT=1)." >&2
    elif [[ -n "${LLVM_BOLT_BIN:-}" && -x "$LLVM_BOLT_BIN" ]]; then
        echo "=== Running LLVM BOLT Post-Link Optimization on libcef.so (${LLVM_BOLT_BIN}) ==="
        BOLT_OUT="${OUT_LIBCEF}.bolt"
        BOLT_ARGS=(
            "$OUT_LIBCEF"
            -o "$BOLT_OUT"
            --icf=all
            --peepholes=all
            --use-gnu-stack
            --dyno-stats
        )
        if [[ -n "$BOLT_THREADS" ]]; then
            BOLT_ARGS+=(--threads="$BOLT_THREADS")
        fi
        if [[ -n "$BOLT_PROFILE" && -f "$BOLT_PROFILE" ]]; then
            echo "Applying BOLT profile: $BOLT_PROFILE"
            BOLT_ARGS+=(
                -data="$BOLT_PROFILE"
                --reorder-blocks=ext-tsp
                --reorder-functions=cdsort
                --split-functions
                --split-all-cold
                --split-eh
                --plt=hot
            )
        else
            echo "No BOLT_PROFILE supplied — saving .prebolt backup & running safe profile-free BOLT ICF + peephole pass."
            cp -f "$OUT_LIBCEF" "${OUT_LIBCEF}.prebolt"
        fi
        if "$LLVM_BOLT_BIN" "${BOLT_ARGS[@]}" && readelf -h "$BOLT_OUT" >/dev/null 2>&1; then
            mv -f "$BOLT_OUT" "$OUT_LIBCEF"
            echo "BOLT optimization succeeded and verified on libcef.so!"
        else
            rm -f "$BOLT_OUT"
            echo "WARNING: llvm-bolt pass skipped/failed — keeping verified PGO+ThinLTO+${TARGET_ARCH} libcef.so." >&2
        fi
    else
        echo "NOTE: llvm-bolt not installed — keeping PGO+ThinLTO+${TARGET_ARCH} libcef.so."
    fi
fi

# 7. Package minimal drop-in CEF binary distribution tarball
python3 "$AUTOMATE" \
    --download-dir="$WORK_DIR" \
    --branch="$CEF_BRANCH" \
    --depot-tools-dir="$DEPOT_DIR" \
    --x64-build \
    --no-update \
    --no-debug-build \
    --no-build \
    --minimal-distrib-only \
    --force-distrib

DISTRIB_DIR="$CHROMIUM_SRC/cef/binary_distrib"
TARBALL="$(find "$DISTRIB_DIR" -maxdepth 1 -name 'cef_binary_*_minimal.tar.bz2' | head -n 1)"
if [[ -z "$TARBALL" ]]; then
    echo "ERROR: Expected minimal tarball not found in $DISTRIB_DIR" >&2
    exit 1
fi

sha256sum "$TARBALL" > "${TARBALL}.sha256"
echo "=== Build Complete ==="
ls -lh "$TARBALL" "${TARBALL}.sha256"
echo "Install on your laptop with:"
echo "  ./update.sh --tarball \"$TARBALL\""
