# Gemini Agent Rules

All development by Gemini / Antigravity agents in this repository must strictly adhere to the guidelines set forth in [AGENTS.md](file:///home/piyush/Documents/linux-apps/browser/AGENTS.md):

1. **Mandatory User Confirmation for Commits**: Always present changes and receive explicit user approval before running `git commit`.
2. **Mandatory User Confirmation for Pushes**: Always receive explicit user authorization before running `git push`.
3. **100% Stability & Verification**: Only propose changes that are thoroughly tested and verified (`cargo build --release --manifest-path shield-brave/Cargo.toml`, `cmake --build build`, `ctest --test-dir build --output-on-failure`, `desktop-file-validate`).
