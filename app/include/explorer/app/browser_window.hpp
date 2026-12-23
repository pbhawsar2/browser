#pragma once
// Explorer v2 — Frameless Obsidian CSD Browser Window + Chromeless WebApp Mode
// Wires SOLID modules: HAL + Policy + Brave Shield + AES-256-GCM Vault + Downloads + WebApp Installer
// + Auto-Hide Top Bar on Scroll.

#include "explorer/app/chrome_bridge.hpp"
#include "explorer/app/prefs_store.hpp"
#include "explorer/app/session_store.hpp"
#include "explorer/engine/cef_client.hpp"
#include "explorer/engine/engine_interfaces.hpp"
#include "explorer/hal/display_refresh.hpp"
#include "explorer/hal/power_governor.hpp"
#include "explorer/hal/process_throttler.hpp"
#include "explorer/hal/telemetry.hpp"
#include "explorer/policy/power_policy.hpp"
#include "explorer/policy/throttle_planner.hpp"
#include "explorer/shield/content_shield.hpp"
#include "explorer/vault/password_vault.hpp"
#include "explorer/webapp/webapp_installer.hpp"

#include "include/views/cef_browser_view.h"
#include "include/views/cef_overlay_controller.h"
#include "include/views/cef_panel.h"
#include "include/views/cef_window.h"

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace explorer::app {

struct WindowLaunchConfig {
    std::vector<std::string> initial_urls;
    std::string app_mode_url;
    std::string app_id;
    std::filesystem::path profile_dir;
    double default_zoom = 1.00;
    bool disable_session = false;
};

struct RuntimeServices {
    explorer::hal::HardwareProfile hw;
    std::shared_ptr<explorer::hal::IPowerGovernor> power_gov;
    std::shared_ptr<explorer::hal::IDisplayRefreshCtrl> display_ctrl;
    std::shared_ptr<explorer::hal::IProcessThrottler> throttler;
    std::shared_ptr<explorer::hal::ITelemetryMonitor> telemetry;
    std::shared_ptr<explorer::shield::IContentShield> shield;
    std::shared_ptr<explorer::vault::IPasswordVault> vault;
    std::shared_ptr<explorer::webapp::IWebAppInstaller> webapp_installer;
};

class BrowserWindow final : public explorer::engine::ITabObserver,
                            public IChromeCommandSink {
public:
    BrowserWindow(WindowLaunchConfig cfg, RuntimeServices services);
    ~BrowserWindow() override;

    void show();
    void openExternalUrls(const std::vector<std::string>& urls);
    void activateWindow();

    // ITabObserver (from web content tabs)
    void onTabAddressChanged(uint64_t tab_id, const std::string& url) override;
    void onTabTitleChanged(uint64_t tab_id, const std::string& title) override;
    void onTabFaviconChanged(uint64_t tab_id, const std::string& favicon_url) override;
    void onTabProgressChanged(uint64_t tab_id, double progress) override;
    void onTabLoadingChanged(uint64_t tab_id, bool is_loading, bool can_back, bool can_fwd) override;
    void onTabFullscreenChanged(uint64_t tab_id, bool fullscreen) override;
    void onTabOpenUrlRequested(uint64_t opener_tab_id,
                               const std::string& url,
                               explorer::engine::TabOpenMode mode,
                               bool user_gesture) override;
    bool onTabAllowUnsolicitedPopup(uint64_t opener_tab_id,
                                    const std::string& target_url) override;
    void onTabCopyTextRequested(const std::string& text) override;
    void onTabInspectElementRequested(uint64_t tab_id, int x, int y) override;
    void onTabRendererPid(uint64_t tab_id, pid_t pid) override;
    void onTabShortcut(explorer::engine::ShortcutAction action) override;
    void onTabDownloadUpdated(const explorer::engine::DownloadRecord& record) override;
    void onTabScrollRevealTopBar(uint64_t tab_id, bool reveal) override;
    void onTabMediaStateChanged(uint64_t tab_id, bool playing) override;
    void onTabFindResult(uint64_t tab_id, int count, int active_ordinal, bool final_update) override;
    void onTabLoginSubmitted(const std::string& origin,
                             const std::string& username,
                             const std::string& password) override;
    void onTabCreated(uint64_t tab_id) override;
    uint32_t onTabMediaPermissionRequested(uint64_t tab_id,
                                           const std::string& requesting_origin,
                                           uint32_t requested_permissions) override;
    bool onTabPermissionPromptRequested(uint64_t tab_id,
                                        const std::string& requesting_origin,
                                        uint32_t requested_permissions) override;
    bool onTabDoClose(uint64_t tab_id) override;
    void onTabClosed(uint64_t tab_id) override;

    // IChromeCommandSink (from trusted WebUI top bar & Control Overlay)
    void onChromeCommand(const std::string& cmd, const std::string& arg) override;
    void onChromeDraggableRegionsChanged(const std::vector<CefDraggableRegion>& regions) override;
    void onChromeReady(bool is_hud) override;
    void onChromeShortcut(explorer::engine::ShortcutAction action) override;
    void onChromeBrowserCreated(bool is_hud) override;
    void onChromeBrowserClosed(bool is_hud) override;

    // CefWindowDelegate callbacks
    void handleWindowCreated(CefRefPtr<CefWindow> window);
    void handleWindowDestroyed();
    bool handleCanClose();
    bool handleAccelerator(int command_id);
    void handleWindowBoundsChanged(const CefRect& new_bounds);
    int desiredChromeHeight() const;
    std::string linuxAppId() const { return cfg_.app_id.empty() ? "explorer" : cfg_.app_id; }

    void onPowerSourceChangedFromThread(bool on_battery);
    void onSystemThemeChanged(bool is_dark);
    void onFilterUpdateFinished(bool ok, size_t total_rules);
    void onWebAppInstallFinished(bool ok, std::string app_name);
    void onVaultRevealAuthFinished(bool ok, std::string origin, std::string username);
    void onTelemetryTick();
    void onTelemetrySampleReady(explorer::hal::TelemetrySnapshot snap, bool from_tick);
    void onDebouncedSessionSave();
    void finishRetireTab(uint64_t tab_id);

    // CEF native popup tab adoption (preserves window.opener for OAuth / payment / about:blank script popups)
    CefRefPtr<CefClient> preparePopupTabClient(uint64_t opener_tab_id,
                                               int popup_id,
                                               const std::string& target_url,
                                               explorer::engine::TabOpenMode mode,
                                               CefBrowserSettings& settings);
    void abortPendingPopup(uint64_t opener_tab_id, int popup_id);
    bool adoptPopupBrowserView(CefRefPtr<CefBrowserView> popup_view);

private:
    struct TabEntry {
        uint64_t id = 0;
        uint64_t opener_id = 0;
        std::string url;
        std::string title = "New Tab";
        std::string favicon;
        std::string last_blocked_popup_url;
        uint32_t blocked_popup_count = 0;
        double progress = 0.0;
        double zoom_factor = 1.00;
        bool loading = false;
        bool can_back = false;
        bool can_fwd = false;
        bool playing_media = false;
        bool mic_active = false;
        bool cam_active = false;
        bool is_hidden = true;
        CefRefPtr<explorer::engine::ExplorerCefClient> client;
        CefRefPtr<CefBrowserView> view;
    };

    struct PendingPopupTab {
        uint64_t tab_id = 0;
        uint64_t opener_tab_id = 0;
        int popup_id = 0;
        std::string initial_url;
        explorer::engine::TabOpenMode mode = explorer::engine::TabOpenMode::ForegroundTab;
        CefRefPtr<explorer::engine::ExplorerCefClient> client;
    };

    void openNewTab(const std::string& url, bool activate, uint64_t opener_tab_id = 0);
    size_t computeTabInsertIndex(uint64_t opener_tab_id) const;
    CefRefPtr<explorer::engine::ExplorerCefClient> makeTabClient(uint64_t tab_id);
    void activateTab(uint64_t tab_id);
    void activateTabByIndex(size_t index);
    void closeTab(uint64_t tab_id);
    void reopenClosedTab();
    void cycleTab(int delta);
    void pushChromeState();
    void pushChromeTelemetry();
    void pushChromeProgress(bool loading, double progress);
    void pushHudState(const explorer::hal::TelemetrySnapshot& snap);
    std::string formatChromePillText() const;
    size_t cachedSiteCredsCount(const std::string& url);
    void invalidateSiteCredsCache();
    void updateChromeLayout(bool force = false);
    void requestWindowFullscreen(bool fullscreen);
    void flushPendingFullscreenLayout(uint64_t seq);
    void ensureHudCreated();
    void setHudVisible(bool visible, const std::string& tab = "");
    void setFindBarVisible(bool visible);
    void setStatusBanner(const std::string& msg);
    void syncSystemPower();
    bool isEffectiveDarkTheme() const;
    std::string formatThemeModeLabel() const;
    void syncColorScheme();
    void syncCefContentSettingsForOrigin(const std::string& origin);
    bool shouldSleepBackgroundModules() const;
    void updateModuleSleepState();
    void wakeSleepingModules(bool reveal_topbar = false);
    void trimProcessMemoryAsync();
    void broadcastAutohideConfig();
    void requestTelemetrySampleAsync(bool full, bool from_tick);
    void reconcileRendererPriorities();
    void drainPendingThrottleActions();
    void scheduleSessionSave();
    void flushSessionNow();
    void checkFinishShutdown();
    TabEntry* activeTabEntry();
    TabEntry* findTab(uint64_t tab_id);

    WindowLaunchConfig cfg_;
    RuntimeServices services_;
    explorer::policy::PowerPolicyEngine power_policy_;
    explorer::policy::PidThrottlePlanner throttle_planner_;
    SessionStore session_store_;
    PrefsStore prefs_store_;
    UserPrefs prefs_;
    SitePermissionsStore perms_store_;
    std::unordered_map<std::string, SitePermissions> synced_cef_perms_;
    bool system_prefers_dark_ = true;
    explorer::hal::TelemetrySnapshot last_snap_;

    CefRefPtr<CefWindow> window_;
    CefRefPtr<CefPanel> root_panel_;
    CefRefPtr<CefPanel> content_panel_;

    CefRefPtr<ChromeUiClient> chrome_client_;
    CefRefPtr<CefBrowserView> chrome_view_;
    CefRefPtr<ChromeUiClient> hud_client_;
    CefRefPtr<CefBrowserView> hud_view_;
    CefRefPtr<CefOverlayController> hud_overlay_;

    std::vector<TabEntry> tabs_;
    std::vector<PendingPopupTab> pending_popups_;
    std::vector<std::string> closed_tab_urls_;
    std::unordered_map<uint64_t, TabEntry> retiring_tabs_;
    std::unordered_map<pid_t, bool> pending_pid_throttles_;
    std::vector<explorer::engine::DownloadRecord> downloads_;
    std::vector<explorer::webapp::InstalledWebApp> cached_webapps_;
    bool webapps_cache_valid_ = false;
    std::optional<explorer::vault::Credential> pending_login_;
    std::string status_msg_;
    std::string last_find_query_;
    std::string pending_hud_tab_;
    std::string active_hud_tab_ = "power";
    std::string last_chrome_sig_;
    std::string last_telemetry_sig_;
    std::string last_hud_sig_;
    std::string last_window_title_;
    std::string cached_creds_url_;
    size_t cached_creds_count_ = 0;
    bool creds_cache_valid_ = false;

    uint64_t active_tab_id_ = 0;
    uint64_t next_tab_id_ = 1;
    int last_chrome_height_ = -1;
    double last_pushed_progress_ = -1.0;
    bool chrome_ready_ = false;
    bool hud_ready_ = false;
    bool hud_visible_ = false;
    bool find_visible_ = false;
    bool scroll_hidden_ = false;
    bool html_fullscreen_ = false;
    bool window_fullscreen_before_html_ = false;
    bool pending_fullscreen_layout_ = false;
    bool pending_fullscreen_target_ = false;
    bool fullscreen_bounds_seen_ = false;
    bool was_maximized_before_fullscreen_ = false;
    uint64_t fullscreen_transition_seq_ = 0;
    bool closing_ = false;
    bool telemetry_in_flight_ = false;
    bool telemetry_pending_full_ = false;
    bool telemetry_sleeping_ = false;
    bool mem_trim_in_flight_ = false;
    bool throttle_in_flight_ = false;
    bool session_dirty_ = false;
    bool session_flushed_on_close_ = false;
    std::shared_ptr<std::atomic<bool>> life_token_ = std::make_shared<std::atomic<bool>>(true);
};

}  // namespace explorer::app
