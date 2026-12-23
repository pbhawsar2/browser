#include "explorer/engine/cef_flags.hpp"

#include <cstdlib>
#include <filesystem>
#include <string>
#include <vector>

namespace explorer::engine {

namespace {

std::string joinCsv(const std::vector<std::string>& items) {
    std::string out;
    for (size_t i = 0; i < items.size(); ++i) {
        if (i > 0) out += ',';
        out += items[i];
    }
    return out;
}

}  // namespace

void applyHardwareEngineFlags(CefRefPtr<CefCommandLine> cmd,
                              const explorer::hal::HardwareProfile& hw,
                              const explorer::policy::MediaCodecPolicy& media_policy,
                              const std::string& wm_class) {
    // Always keep browser clean of first-run prompts / default checks and set Wayland AppID.
    cmd->AppendSwitch("no-first-run");
    cmd->AppendSwitch("no-default-browser-check");
    cmd->AppendSwitchWithValue("class", wm_class.empty() ? "explorer" : wm_class);

    if (hw.tuning_disabled) {
        return;
    }

    // 1. Native Wayland + AMD Cezanne hardware graphics backend (default: zero-copy ANGLE GL;
    //    optional EXPLORER_GPU_BACKEND=vulkan|graphite for RADV Vulkan/Skia Graphite A/B testing).
    std::string gpu_backend = "angle";
    if (const char* gb = std::getenv("EXPLORER_GPU_BACKEND"); gb && gb[0]) {
        gpu_backend = gb;
    }
    std::vector<std::string> enable_features = {
        // Hardware AMD VCN 2.0 VA-API zero-copy decode & encode
        "AcceleratedVideoDecodeLinuxGL",
        "AcceleratedVideoDecodeLinuxZeroCopyGL",
        "AcceleratedVideoEncoder",
        "VaapiIgnoreDriverChecks",
        // Network & Page-Load Acceleration (binary-verified in Chromium/CEF 158.0.6)
        "AsyncDns",
        "UseDnsHttpsSvcb",
        "HappyEyeballsV3",
        "HttpCacheNoVarySearch",
        "Prerender2",
        "BackForwardCache",
        "ParallelDownloading",
        // Multi-core Zen 3 HTML/JS/WASM & LCP Render Acceleration (binary-verified in CEF 158.0.6)
        "ThreadedPreloadScanner",
        "BoostRenderProcessForLoading",
        "PrecompileInlineScripts",
        "LocalCompileHints",
        "LCPCriticalPathPredictor",
        "LCPPAutoPreconnectLcpOrigin",
        "WebAssemblyTiering",
        "WebAssemblyDynamicTiering",
        // Native Wayland GNOME 51 UX
        "WaylandTextInputV3",
        "OverlayScrollbars",
    };

    const bool is_igpu_node = !hw.igpu_render_node.empty() &&
                              (hw.igpu_vendor == "0x1002" || hw.igpu_vendor == "0x8086");

    if (std::getenv("EXPLORER_SW_RENDER") != nullptr) {
        cmd->AppendSwitch("disable-gpu");
    } else if (gpu_backend == "vulkan" || gpu_backend == "graphite") {
        cmd->AppendSwitchWithValue("ozone-platform-hint", "auto");
        cmd->AppendSwitchWithValue("use-gl", "angle");
        cmd->AppendSwitchWithValue("use-angle", "vulkan");
        if (!hw.allow_dgpu && is_igpu_node) {
            cmd->AppendSwitchWithValue("render-node-override", hw.igpu_render_node);
        }
        cmd->AppendSwitch("enable-gpu-rasterization");
        cmd->AppendSwitch("enable-zero-copy");
        cmd->AppendSwitch("ignore-gpu-blocklist");
        cmd->AppendSwitch("enable-smooth-scrolling");
        enable_features.push_back("Vulkan");
        enable_features.push_back("DefaultANGLEVulkan");
        enable_features.push_back("VulkanFromANGLE");
        if (gpu_backend == "graphite") {
            enable_features.push_back("SkiaGraphite");
        }
    } else {
        cmd->AppendSwitchWithValue("ozone-platform-hint", "auto");
        cmd->AppendSwitchWithValue("use-gl", "angle");
        cmd->AppendSwitchWithValue("use-angle", "gl");
        if (!hw.allow_dgpu && is_igpu_node) {
            cmd->AppendSwitchWithValue("render-node-override", hw.igpu_render_node);
        }
        cmd->AppendSwitch("disable-vulkan");  // Avoid Wayland Ozone Vulkan init warning/overhead
        cmd->AppendSwitch("enable-gpu-rasterization");
        cmd->AppendSwitch("enable-zero-copy");
        cmd->AppendSwitch("ignore-gpu-blocklist");
        cmd->AppendSwitch("enable-smooth-scrolling");
    }

    // 2. Strip Chrome background bloat / telemetry / sync / updater / crash-reporter / ad-tracking APIs.
    cmd->AppendSwitch("disable-background-networking");
    cmd->AppendSwitch("disable-component-update");
    cmd->AppendSwitch("disable-sync");
    cmd->AppendSwitch("disable-domain-reliability");
    cmd->AppendSwitch("disable-breakpad");
    cmd->AppendSwitch("metrics-recording-only");
    cmd->AppendSwitch("no-pings");
    // Generous 512 MiB NVMe HTTP cache keeps hot JS/CSS/font/image assets warm across sessions.
    cmd->AppendSwitchWithValue("disk-cache-size", "536870912");
    // Prevent WebRTC from leaking local private LAN IPs while keeping video calls working.
    cmd->AppendSwitchWithValue("webrtc-ip-handling-policy", "default_public_interface_only");

    // 3. Hardware VA-API VCN decode + Wayland fractional scaling + crisp typography + BFCache + HTTP/3 + V8/WASM tiering.
    cmd->AppendSwitch("enable-quic");
    cmd->AppendSwitch("enable-font-antialiasing");
    cmd->AppendSwitchWithValue("font-render-hinting", "medium");
    cmd->AppendSwitchWithValue("autoplay-policy", "no-user-gesture-required");
    // Allow sufficient process isolation so closing tabs releases renderer processes cleanly
    // rather than packing closed-tab V8/PartitionAlloc heaps into a surviving tab's renderer.
    cmd->AppendSwitchWithValue("renderer-process-limit", "16");
    // Use 4 raster threads on both AC and battery so 144 Hz scrolling finishes raster work
    // faster (race-to-sleep) without tile-starvation jank on image-heavy feeds.
    cmd->AppendSwitchWithValue("num-raster-threads", "4");

    bool turbo = !hw.on_battery || (std::getenv("EXPLORER_TURBO") != nullptr);
    // Always throttle background-tab timers so foreground tabs get peak CPU/L3 headroom on AC AND battery.
    enable_features.push_back("IntensiveWakeUpThrottling");
    if (turbo) {
        // On AC / Turbo, prioritize concurrent V8 Maglev/Sparkplug JIT + marking threads and 16 MiB
        // scavenger nursery capacity across Zen 3's 16 threads (Empirically verified on Speedometer 3.1).
        enable_features.push_back("V8ConcurrentMaglevHighPriorityThreads");
        enable_features.push_back("V8ConcurrentSparkplugHighPriorityThreads");
        enable_features.push_back("V8ConcurrentMarkingHighPriorityThreads");
        enable_features.push_back("V8ScavengerHigherCapacity");
    } else {
        // Freeze idle background tabs on battery WITHOUT aligning active foreground timers
        // (BatterySaverModeAlignWakeUps causes 16-32ms stutter on foreground infinite-scroll feeds).
        enable_features.push_back("ToggleFreezingOnBatterySaverMode");
    }

    // 4. Disable bloat, Google ad-tracking Privacy Sandbox APIs, and software AV1 on Cezanne.
    std::vector<std::string> disable_features = {
        "OptimizationHints",
        "OptimizationTargetPrediction",
        "MediaRouter",
        "Translate",
        "AutofillServerCommunication",
        "InterestFeedContentSuggestions",
        "PrivacySandboxAdsAPIsOverride",
        "BrowsingTopics",
        "Fledge",
        "AttributionReportingCrossAppWeb",
    };
    if (media_policy.shouldDisableSoftwareAv1()) {
        disable_features.push_back("AV1Decoder");
    }
    if (gpu_backend != "vulkan" && gpu_backend != "graphite") {
        // Also disable the Chromium Vulkan feature flag (not just --disable-vulkan) so
        // Ozone Wayland does not log a GPU-process Vulkan incompatibility error on startup.
        disable_features.push_back("Vulkan");
    }

    // 5. V8 GC/JIT tuning: honor explicit EXPLORER_V8_FLAGS override when provided;
    //    otherwise let Chromium 158 V8's adaptive young-gen sizing manage nursery RSS & L3 locality.
    const char* v8_override = std::getenv("EXPLORER_V8_FLAGS");
    if (v8_override && v8_override[0]) {
        cmd->AppendSwitchWithValue("js-flags", v8_override);
    }

    // 6. Optional Widevine CDM auto-discovery for DRM streaming (Netflix/Prime/Hotstar).
    std::error_code ec;
    const std::filesystem::path wv_candidates[] = {
        "/opt/google/chrome/WidevineCdm",
        "/usr/lib64/chromium-browser/WidevineCdm",
        "/usr/lib/chromium/WidevineCdm",
        "/usr/lib/chromium-browser/WidevineCdm",
    };
    for (const auto& wv_dir : wv_candidates) {
        if (std::filesystem::exists(wv_dir / "manifest.json", ec)) {
            cmd->AppendSwitch("enable-widevine");
            cmd->AppendSwitchWithValue("widevine-cdm-path", wv_dir.string());
            break;
        }
    }

    cmd->AppendSwitchWithValue("enable-features", joinCsv(enable_features));
    cmd->AppendSwitchWithValue("disable-features", joinCsv(disable_features));
}

}  // namespace explorer::engine
