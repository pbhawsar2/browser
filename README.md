# Explorer Browser

Hardware-tuned **C++20 + Rust** desktop browser on **CEF 158 (Blink/V8/Skia, Alloy mode)** for Linux Wayland (AMD Ryzen/Radeon iGPU + NVIDIA Optimus dGPU laptops). Features 2-stage Clang PGO + ThinLTO, native Brave `adblock-rust` filtering, AES-256-GCM password vault (PAM-gated reveal), and standalone chromeless WebApps.

## Architecture

| Target | Path | Role |
| :--- | :--- | :--- |
| `explorer_hal` | `hal/` | iGPU discovery (`0x1002`), Optimus dGPU D3cold isolation (`0x10de`), RADV ICD pinning, direct `O_RDWR` `libva` probe, `sd-bus` PPD hold, UPower/Mutter 60↔144 Hz refresh, reversible per-TID `SCHED_BATCH` + `IOPRIO_IDLE`, sysfs/hwmon telemetry (zero UI/CEF coupling) |
| `explorer_policy` | `policy/` | Pure deterministic state machines: `PowerPolicyEngine` (Zero-Fan ↔ AC Turbo), `MediaCodecPolicy` (VA-API VP9/H.264/HEVC vs SW AV1), `PidThrottlePlanner`, `navigation_policy` (Google default search, secure-origin checks, `1.00` zoom) |
| `explorer_shield` | `shield/`, `shield-brave/` | Brave `adblock-rust` static lib (`libexplorer_shield_brave.a`) with atomic On/Off, resource-type mapping, `@@` exceptions, async `posix_spawnp` list updater |
| `explorer_vault` | `vault/` | OpenSSL `libcrypto` AES-256-GCM (`0600` key, 96-bit IV, 128-bit tag), origin-scoped autofill, PAM (`unix_chkpwd`/`sudo`) reveal gate |
| `explorer_webapp` | `webapp/` | FreeDesktop `--app=<url> --app-id=<id>` installer, magic-byte validated `256/128/64/48px` hicolor icons, isolated profiles |
| `explorer_engine` | `engine/` | `ITabObserver`, hardware-driven Chromium/V8/VA-API/Wayland flag builder, `ExplorerCefClient` (DoClose multi-tab isolation, Shield IO hook, GPC/DNT, downloads, per-tab zoom, renderer PID & media IPC) |
| `explorer` | `app/` | Frameless Obsidian WebUI chrome (`44px` bezel, auto-hiding `38px` tab bar when `tabs > 1`, `38px` Find bar, 5-tab overlay: Power/Shield/Vault/Downloads/Apps), zero history, persistent cookies, atomic session restore |
| PGO / Engine | `pgo/`, `engine-builder/` | `train_pgo.py`, `stress_suite.html`, `explorer.profdata`; custom CEF `znver3` builder (`args.gn`, `build-znver3-cef.sh`) |

## Prerequisites

- **Fedora**: `sudo dnf install -y clang llvm cmake ninja-build rust cargo pkgconf-pkg-config systemd-devel openssl-devel ImageMagick desktop-file-utils curl tar bzip2 python3`
- **Ubuntu/Debian**: `sudo apt install -y clang llvm cmake ninja-build rustc cargo pkg-config libsystemd-dev libssl-dev imagemagick desktop-file-utils curl tar bzip2 python3`
- **Arch**: `sudo pacman -S --needed clang llvm cmake ninja rust pkgconf systemd openssl imagemagick desktop-file-utils curl tar bzip2 python`

## Build, Test, Install & Update

```bash
./install.sh                              # Clang PGO + ThinLTO build, 6 CTest suites, install
./install.sh --train-pgo                  # Stage-1 live PGO workload + Stage-2 PGO build
./update.sh                               # Upgrade CEF/Chromium runtime
./update.sh --tarball /path/to/cef.tbz2   # Install custom znver3 libcef.so tarball
./update.sh --rollback                    # Rollback CEF runtime
./uninstall.sh [--keep-data|--purge-all]  # Remove binaries/WebApps/data (or cached CEF SDK)
```

Manual build/test:

```bash
cargo build --release --manifest-path shield-brave/Cargo.toml
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build -j"$(nproc)"
ctest --test-dir build --output-on-failure
```

CTest suites: `explorer_hal_tests`, `explorer_policy_tests`, `explorer_shield_tests`, `explorer_vault_tests`, `explorer_webapp_tests`, `explorer_app_stores_tests`.

## Runtime Env Vars

| Var | Effect |
| :--- | :--- |
| `EXPLORER_DISABLE_TUNING=1` | Bypass all hardware, power, VA-API, and V8 tuning |
| `EXPLORER_ALLOW_DGPU=1` | Disable Optimus D3cold isolation |
| `EXPLORER_GPU_BACKEND=angle\|vulkan\|graphite` | Select graphics backend (default `angle`) |
| `EXPLORER_CEF_DIR=/path` | Override CEF SDK dir (default `~/.local/share/explorer-cef`, fallback `/opt/explorer-cef`) |

## CMake Options

`EXPLORER_NATIVE_ARCH=ON|OFF`, `EXPLORER_PGO_GENERATE=ON|OFF`, `EXPLORER_PGO_USE=<profdata>`, `CEF_ROOT=<dir>`.
