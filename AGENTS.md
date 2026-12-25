# AGENTS.md — Explorer Browser

## 1. Authority & Freedom
- **Improve freely within scope:** refactor, split large files (e.g. `app/src/browser_window.cpp`), fix root causes, optimize PGO/memory/power/startup, remove dead code, add tests, and update docs without asking first—provided all invariants and verification pass.
- **Ask first before:** `git commit`, `git push`, tags, history/remote/branch edits, discarding uncommitted changes, deleting user data/CEF build workspace (`cef-znver3-build/`), or breaking vault format / CLI / env escape hatches.

## 2. Git & Security
- Never run `git commit`/`git push`/`git reset --hard`/`git clean -fd`/`git restore` without explicit user approval.
- Zero credentials, tokens, PII, or hardcoded personal paths (`/home/<user>`, `/run/media/<user>`) in tracked files.
- Keep build artifacts (`build/`, `shield-brave/target/`, `*.profraw`, `__pycache__/`) gitignored and out of diffs.

## 3. Architecture & Key Files
- Strict module direction: `hal` (zero UI/CEF) → `policy` (pure deterministic) → `engine` (`ITabObserver`, CEF Alloy) → `app` (WebUI chrome).
- Sidecar libs: `shield` + `shield-brave` (Rust `adblock-rust` static lib), `vault` (OpenSSL AES-256-GCM + PAM reveal), `webapp` (FreeDesktop installer).
- Key entrypoints: `CMakeLists.txt`, `app/src/main.cpp`, `app/src/browser_window.cpp`, `engine/src/cef_client.cpp`, `engine/src/cef_flags.cpp`, `shield-brave/src/lib.rs`, `vault/src/password_vault.cpp`, `pgo/train_pgo.py`.
- Keep `pgo/stress_suite.html` (PGO fixture) and `cef-znver3-build/` (local CEF SDK workspace, if present) intact.

## 4. Stability & Safety Invariants
- Every hardware/engine/power optimization MUST remain bypassable via `EXPLORER_DISABLE_TUNING=1`.
- Preserve Optimus dGPU D3cold isolation by default (`EXPLORER_ALLOW_DGPU=1` opt-in).
- Vault: maintain `0600` key permissions, AES-256-GCM unique 96-bit IV + auth tag, origin validation, and PAM reveal gate.
- Privacy: zero browsing history stored; persistent cookies + explicit clear-site-data controls.
- UI: `44px` top bezel, `36x34px` buttons, auto-hiding `38px` tab bar (`tabs > 1`), `1.00` default zoom (`10%` steps), Google default search.
- Install scripts: standalone binaries via `install -p -m 755` (no fragile symlinks).

## 5. Build, Test & Verify
```bash
cargo build --release --manifest-path shield-brave/Cargo.toml
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build -j"$(nproc)"
ctest --test-dir build --output-on-failure
```
- When touching scripts/desktop entries/PGO: `bash -n *.sh`, `desktop-file-validate`, `python3 -B -m py_compile pgo/train_pgo.py`.
- When touching vault without full CEF build: compile/run `vault/tests/test_vault.cpp` with `vault/src/password_vault.cpp` and `-lcrypto`.

## 6. Style & Completion
- Keep diffs focused, zero compiler warnings (`-Wall -Wextra`).
- Report concise summary with `file://` links and exact verification output; show diff summary + proposed Conventional Commit message when requesting commit/push approval.
- Keep docs strictly to `README.md` and `AGENTS.md`.
