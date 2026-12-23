#pragma once
// SOLID Dependency Inversion: Engine-agnostic interfaces separating UI from CEF/Blink/V8.

#include <sys/types.h>
#include <cstdint>
#include <optional>
#include <string>

namespace explorer::engine {

enum class ShortcutAction {
    NewTab,
    CloseTab,
    ReopenClosedTab,
    NextTab,
    PrevTab,
    SelectTab1,
    SelectTab2,
    SelectTab3,
    SelectTab4,
    SelectTab5,
    SelectTab6,
    SelectTab7,
    SelectTab8,
    SelectLastTab,
    FocusOmnibar,
    FindInPage,
    FindNext,
    FindPrev,
    Print,
    Reload,
    HardReload,
    GoBack,
    GoForward,
    GoHome,
    ZoomIn,
    ZoomOut,
    ZoomReset,
    ToggleMute,
    OpenDownloads,
    OpenSiteSettings,
    ToggleFullscreen,
    ToggleDevTools,
    QuitApp,
    Escape,
};

/// Single source of truth for browser keyboard shortcuts (shared by content tabs & trusted WebUI chrome).
inline std::optional<ShortcutAction> mapKeyEventToShortcut(int vk,
                                                           bool ctrl,
                                                           bool shift,
                                                           bool alt,
                                                           bool allow_f6 = true,
                                                           bool allow_escape = true) {
    if (ctrl && !alt) {
        if (vk == 'T') return shift ? ShortcutAction::ReopenClosedTab : ShortcutAction::NewTab;
        if (vk == 'N' && !shift) return ShortcutAction::NewTab;
        if (vk == 'W' || vk == 0x73) return ShortcutAction::CloseTab;
        if (vk == 'L') return ShortcutAction::FocusOmnibar;
        if (vk == 'F' && !shift) return ShortcutAction::FindInPage;
        if (vk == 'G') return shift ? ShortcutAction::FindPrev : ShortcutAction::FindNext;
        if (vk == 'P' && !shift) return ShortcutAction::Print;
        if (vk == 'J' && !shift) return ShortcutAction::OpenDownloads;
        if (vk == 'M' && !shift) return ShortcutAction::ToggleMute;
        if ((vk == 0x2E || vk == 0x08) && shift) return ShortcutAction::OpenSiteSettings;
        if (vk == 'Q') return ShortcutAction::QuitApp;
        if (vk == 'R' || vk == 0x74) return shift ? ShortcutAction::HardReload : ShortcutAction::Reload;
        if (vk == 'I' && shift) return ShortcutAction::ToggleDevTools;
        if (vk == 0x09) return shift ? ShortcutAction::PrevTab : ShortcutAction::NextTab;
        if (vk == 0x21) return ShortcutAction::PrevTab;
        if (vk == 0x22) return ShortcutAction::NextTab;
        if (vk == 0xBB || vk == 0x6B) return ShortcutAction::ZoomIn;
        if (vk == 0xBD || vk == 0x6D) return ShortcutAction::ZoomOut;
        if (vk == '0' || vk == 0x60) return ShortcutAction::ZoomReset;
        if (!shift) {
            if (vk == '1' || vk == 0x61) return ShortcutAction::SelectTab1;
            if (vk == '2' || vk == 0x62) return ShortcutAction::SelectTab2;
            if (vk == '3' || vk == 0x63) return ShortcutAction::SelectTab3;
            if (vk == '4' || vk == 0x64) return ShortcutAction::SelectTab4;
            if (vk == '5' || vk == 0x65) return ShortcutAction::SelectTab5;
            if (vk == '6' || vk == 0x66) return ShortcutAction::SelectTab6;
            if (vk == '7' || vk == 0x67) return ShortcutAction::SelectTab7;
            if (vk == '8' || vk == 0x68) return ShortcutAction::SelectTab8;
            if (vk == '9' || vk == 0x69) return ShortcutAction::SelectLastTab;
        }
    }
    if (alt && !ctrl) {
        if (vk == 'D') return ShortcutAction::FocusOmnibar;
        if (vk == 0x25) return ShortcutAction::GoBack;
        if (vk == 0x27) return ShortcutAction::GoForward;
        if (vk == 0x24) return ShortcutAction::GoHome;
    }
    if (!ctrl && !alt) {
        if (vk == 0x72) return shift ? ShortcutAction::FindPrev : ShortcutAction::FindNext;
        if (vk == 0x74) return shift ? ShortcutAction::HardReload : ShortcutAction::Reload;
        if (allow_f6 && vk == 0x75) return ShortcutAction::FocusOmnibar;
        if (vk == 0x7A) return ShortcutAction::ToggleFullscreen;
        if (vk == 0x7B) return ShortcutAction::ToggleDevTools;
        if (allow_escape && vk == 0x1B) return ShortcutAction::Escape;
    }
    return std::nullopt;
}

enum class TabOpenMode {
    ForegroundTab,
    BackgroundTab,
};

struct DownloadRecord {
    uint32_t id = 0;
    std::string filename;
    std::string full_path;
    int64_t received_bytes = 0;
    int64_t total_bytes = 0;
    int percent = 0;
    bool in_progress = false;
    bool is_complete = false;
    bool is_canceled = false;
};

/// Observer interface implemented by the UI shell (depends on abstraction, not CEF internals).
class ITabObserver {
public:
    virtual ~ITabObserver() = default;
    virtual void onTabAddressChanged(uint64_t tab_id, const std::string& url) = 0;
    virtual void onTabTitleChanged(uint64_t tab_id, const std::string& title) = 0;
    virtual void onTabFaviconChanged(uint64_t tab_id, const std::string& favicon_url) = 0;
    virtual void onTabProgressChanged(uint64_t tab_id, double progress) = 0;
    virtual void onTabLoadingChanged(uint64_t tab_id, bool is_loading, bool can_back, bool can_fwd) = 0;
    virtual void onTabFullscreenChanged(uint64_t tab_id, bool fullscreen) = 0;
    /// Called when a link or script requests opening a URL in a new tab (Ctrl+Click, Middle-Click,
    /// Shift+Click, `<a target="_blank">`, or context menu).
    virtual void onTabOpenUrlRequested(uint64_t opener_tab_id,
                                       const std::string& url,
                                       TabOpenMode mode,
                                       bool user_gesture) = 0;
    /// Called when a page attempts an unsolicited popup (`user_gesture == false`).
    /// Returns true if allowed by the site's popup permission, false if blocked.
    virtual bool onTabAllowUnsolicitedPopup(uint64_t opener_tab_id,
                                            const std::string& target_url) = 0;
    virtual void onTabCopyTextRequested(const std::string& /*text*/) {}
    virtual void onTabInspectElementRequested(uint64_t /*tab_id*/, int /*x*/, int /*y*/) {}
    virtual void onTabRendererPid(uint64_t tab_id, pid_t pid) = 0;
    virtual void onTabShortcut(ShortcutAction action) = 0;
    virtual void onTabDownloadUpdated(const DownloadRecord& record) = 0;
    virtual void onTabScrollRevealTopBar(uint64_t tab_id, bool reveal) = 0;
    virtual void onTabMediaStateChanged(uint64_t /*tab_id*/, bool /*playing*/) {}
    virtual void onTabFindResult(uint64_t /*tab_id*/, int /*count*/, int /*active_ordinal*/, bool /*final_update*/) {}
    virtual void onTabLoginSubmitted(const std::string& origin,
                                     const std::string& username,
                                     const std::string& password) = 0;
    virtual void onTabCreated(uint64_t tab_id) = 0;
    /// Called by CefPermissionHandler::OnRequestMediaAccessPermission on UI thread.
    /// Returns the bitmask of allowed cef_media_access_permission_types_t (0 to deny).
    virtual uint32_t onTabMediaPermissionRequested(uint64_t /*tab_id*/,
                                                   const std::string& /*requesting_origin*/,
                                                   uint32_t requested_permissions) {
        return requested_permissions;
    }
    /// Called by CefPermissionHandler::OnShowPermissionPrompt on UI thread.
    /// Returns true to ACCEPT, false to DENY.
    virtual bool onTabPermissionPromptRequested(uint64_t /*tab_id*/,
                                                const std::string& /*requesting_origin*/,
                                                uint32_t /*requested_permissions*/) {
        return true;
    }
    /// Called by CefLifeSpanHandler::DoClose. Return true to suppress top-level window close
    /// when closing a single tab cleanly inside a multi-tab window.
    virtual bool onTabDoClose(uint64_t tab_id) = 0;
    virtual void onTabClosed(uint64_t tab_id) = 0;
};

}  // namespace explorer::engine
