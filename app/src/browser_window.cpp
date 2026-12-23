#include "explorer/app/browser_window.hpp"
#include "explorer/app/chrome_ui.hpp"
#include "explorer/app/start_page.hpp"
#include "explorer/app/theme.hpp"
#include "explorer/policy/navigation_policy.hpp"

#include "include/base/cef_bind.h"
#include "include/base/cef_callback.h"
#include "include/cef_app.h"
#include "include/cef_cookie.h"
#include "include/cef_image.h"
#include "include/cef_parser.h"
#include "include/cef_request_context.h"
#include "include/views/cef_box_layout.h"
#include "include/views/cef_fill_layout.h"
#include "include/views/cef_window_delegate.h"
#include "include/wrapper/cef_closure_task.h"
#include "include/wrapper/cef_helpers.h"

#include <fcntl.h>
#include <malloc.h>
#include <pwd.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

extern char** environ;

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <functional>
#include <sstream>
#include <string_view>
#include <thread>
#include <unordered_set>

namespace explorer::app {

namespace {

constexpr int kAccelNewTab = 101;
constexpr int kAccelCloseTab = 102;
constexpr int kAccelNextTab = 103;
constexpr int kAccelPrevTab = 104;
constexpr int kAccelFocusOmnibar = 105;
constexpr int kAccelFind = 106;
constexpr int kAccelReload = 107;
constexpr int kAccelHardReload = 108;
constexpr int kAccelBack = 109;
constexpr int kAccelForward = 110;
constexpr int kAccelZoomIn = 111;
constexpr int kAccelZoomOut = 112;
constexpr int kAccelZoomReset = 113;
constexpr int kAccelFullscreen = 114;
constexpr int kAccelDevTools = 115;
constexpr int kAccelQuit = 116;
constexpr int kAccelReopenTab = 117;
constexpr int kAccelFindNext = 118;
constexpr int kAccelFindPrev = 119;
constexpr int kAccelHome = 120;
constexpr int kAccelMute = 121;
constexpr int kAccelDownloads = 122;
constexpr int kAccelSiteSettings = 123;
constexpr int kAccelPrint = 124;
constexpr int kAccelTab1 = 131;
constexpr int kAccelTab2 = 132;
constexpr int kAccelTab3 = 133;
constexpr int kAccelTab4 = 134;
constexpr int kAccelTab5 = 135;
constexpr int kAccelTab6 = 136;
constexpr int kAccelTab7 = 137;
constexpr int kAccelTab8 = 138;
constexpr int kAccelTabLast = 139;

/// Appends JSON-escaped string directly into a pre-reserved buffer (zero temporary std::string allocations).
void appendJsonEscaped(std::string& out, std::string_view s) {
    for (size_t i = 0; i < s.size(); ++i) {
        unsigned char c = static_cast<unsigned char>(s[i]);
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", c);
                    out += buf;
                } else if (c == 0xE2 && i + 2 < s.size() &&
                           static_cast<unsigned char>(s[i + 1]) == 0x80 &&
                           (static_cast<unsigned char>(s[i + 2]) == 0xA8 ||
                            static_cast<unsigned char>(s[i + 2]) == 0xA9)) {
                    out += (static_cast<unsigned char>(s[i + 2]) == 0xA8) ? "\\u2028" : "\\u2029";
                    i += 2;
                } else {
                    out.push_back(static_cast<char>(c));
                }
        }
    }
}

std::string jsonEscape(std::string_view s) {
    std::string out;
    out.reserve(s.size() + 8);
    appendJsonEscaped(out, s);
    return out;
}

/// Extracts a string value for `key` from a JSON object using Chromium's RFC 8259 parser (CefParseJSON).
std::string extractJsonField(const std::string& json, const std::string& key) {
    CefRefPtr<CefValue> parsed = CefParseJSON(json, JSON_PARSER_RFC);
    if (!parsed || parsed->GetType() != VTYPE_DICTIONARY) return "";
    CefRefPtr<CefDictionaryValue> dict = parsed->GetDictionary();
    if (!dict || !dict->HasKey(key) || dict->GetType(key) != VTYPE_STRING) return "";
    return dict->GetString(key).ToString();
}

void cleanseSecret(std::string& s) {
    volatile char* p = s.data();
    for (size_t i = 0; i < s.size(); ++i) {
        p[i] = '\0';
    }
    s.clear();
}

class GuardedUiTask : public CefTask {
public:
    GuardedUiTask(std::shared_ptr<std::atomic<bool>> token, std::function<void()> fn)
        : token_(std::move(token)), fn_(std::move(fn)) {}

    void Execute() override {
        if (token_ && token_->load() && fn_) {
            fn_();
        }
    }

private:
    std::shared_ptr<std::atomic<bool>> token_;
    std::function<void()> fn_;
    IMPLEMENT_REFCOUNTING(GuardedUiTask);
};

/// Non-null CefCompletionCallback for CEF 158 ClearHttpCache / ClearHttpAuthCredentials
/// (CEF 158 binds &CefCompletionCallback::OnComplete unconditionally inside its Mojo reply callback).
class NoopCompletionCallback : public CefCompletionCallback {
public:
    void OnComplete() override {}

private:
    IMPLEMENT_REFCOUNTING(NoopCompletionCallback);
};

void spawnDetachedXdgOpen(const std::string& target) {
    if (target.empty()) return;
    // Use posix_spawnp (safe in heavily multi-threaded CEF processes, zero fork() lock hazards).
    char* argv[] = {
        const_cast<char*>("xdg-open"),
        const_cast<char*>(target.c_str()),
        nullptr
    };
    posix_spawn_file_actions_t actions;
    if (::posix_spawn_file_actions_init(&actions) != 0) return;
    ::posix_spawn_file_actions_addopen(&actions, STDOUT_FILENO, "/dev/null", O_WRONLY, 0);
    ::posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, "/dev/null", O_WRONLY, 0);
    posix_spawnattr_t attr;
    if (::posix_spawnattr_init(&attr) == 0) {
#ifdef POSIX_SPAWN_SETSID
        ::posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETSID);
#endif
        pid_t pid = -1;
        (void)::posix_spawnp(&pid, "xdg-open", &actions, &attr, argv, environ);
        ::posix_spawnattr_destroy(&attr);
    }
    ::posix_spawn_file_actions_destroy(&actions);
}

bool pipeTextToClipboardTool(const char* tool, const char* const argv[], const std::string& text) {
    int pipefd[2]{-1, -1};
    if (::pipe2(pipefd, O_CLOEXEC) != 0) return false;

    posix_spawn_file_actions_t actions;
    if (::posix_spawn_file_actions_init(&actions) != 0) {
        ::close(pipefd[0]);
        ::close(pipefd[1]);
        return false;
    }
    ::posix_spawn_file_actions_adddup2(&actions, pipefd[0], STDIN_FILENO);
    ::posix_spawn_file_actions_addclose(&actions, pipefd[0]);
    ::posix_spawn_file_actions_addclose(&actions, pipefd[1]);
    ::posix_spawn_file_actions_addopen(&actions, STDOUT_FILENO, "/dev/null", O_WRONLY, 0);
    ::posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, "/dev/null", O_WRONLY, 0);

    pid_t pid = -1;
    int rc = ::posix_spawnp(&pid, tool, &actions, nullptr, const_cast<char* const*>(argv), environ);
    ::posix_spawn_file_actions_destroy(&actions);
    ::close(pipefd[0]);
    if (rc != 0 || pid <= 0) {
        ::close(pipefd[1]);
        return false;
    }

    size_t off = 0;
    while (off < text.size()) {
        ssize_t n = ::write(pipefd[1], text.data() + off, text.size() - off);
        if (n < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (n == 0) break;
        off += static_cast<size_t>(n);
    }
    ::close(pipefd[1]);

    int status = 0;
    while (::waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR) return false;
    }
    return WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

void copyTextToSystemClipboard(const std::string& text) {
    if (text.empty()) return;
    if (const char* wl = std::getenv("WAYLAND_DISPLAY"); wl && wl[0]) {
        const char* argv_wl[] = {"wl-copy", "--type", "text/plain;charset=utf-8", nullptr};
        if (pipeTextToClipboardTool("wl-copy", argv_wl, text)) return;
    }
    const char* argv_xclip[] = {"xclip", "-selection", "clipboard", nullptr};
    if (pipeTextToClipboardTool("xclip", argv_xclip, text)) return;
    const char* argv_xsel[] = {"xsel", "--clipboard", "--input", nullptr};
    (void)pipeTextToClipboardTool("xsel", argv_xsel, text);
}

bool runPasswordVerifierHelper(const char* helper_path,
                               const char* const argv[],
                               const char* pass_bytes,
                               size_t pass_len,
                               bool append_newline) {
    if (::access(helper_path, X_OK) != 0) return false;
    int pipefd[2]{-1, -1};
    // O_CLOEXEC prevents leaking pipe FDs into concurrent CEF/curl child processes.
    if (::pipe2(pipefd, O_CLOEXEC) != 0) return false;

    posix_spawn_file_actions_t actions;
    if (::posix_spawn_file_actions_init(&actions) != 0) {
        ::close(pipefd[0]);
        ::close(pipefd[1]);
        return false;
    }
    ::posix_spawn_file_actions_adddup2(&actions, pipefd[0], STDIN_FILENO);
    ::posix_spawn_file_actions_addclose(&actions, pipefd[0]);
    ::posix_spawn_file_actions_addclose(&actions, pipefd[1]);
    ::posix_spawn_file_actions_addopen(&actions, STDOUT_FILENO, "/dev/null", O_WRONLY, 0);
    ::posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, "/dev/null", O_WRONLY, 0);

    pid_t pid = -1;
    int rc = ::posix_spawn(&pid, helper_path, &actions, nullptr,
                           const_cast<char* const*>(argv), environ);
    ::posix_spawn_file_actions_destroy(&actions);
    ::close(pipefd[0]);
    if (rc != 0 || pid <= 0) {
        ::close(pipefd[1]);
        return false;
    }

    size_t off = 0;
    while (off < pass_len) {
        ssize_t n = ::write(pipefd[1], pass_bytes + off, pass_len - off);
        if (n < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (n == 0) break;
        off += static_cast<size_t>(n);
    }
    char term = append_newline ? '\n' : '\0';
    while (::write(pipefd[1], &term, 1) < 0 && errno == EINTR) {}
    ::close(pipefd[1]);

    int status = 0;
    while (::waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR) return false;
    }
    return WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

/// Verifies the current Linux user's login/sudo password against PAM (`unix_chkpwd` or `sudo`).
bool verifyLinuxSystemPassword(const std::string& sys_password) {
    if (sys_password.empty()) return false;

    std::string username;
    if (struct passwd* pw = ::getpwuid(::getuid()); pw && pw->pw_name) {
        username = pw->pw_name;
    } else if (const char* env_u = std::getenv("USER"); env_u && env_u[0]) {
        username = env_u;
    }

    const char* chkpwd_bins[] = {"/usr/sbin/unix_chkpwd", "/sbin/unix_chkpwd", "/usr/bin/unix_chkpwd"};
    for (const char* bin : chkpwd_bins) {
        if (::access(bin, X_OK) != 0 || username.empty()) continue;
        const char* argv_user[] = {bin, username.c_str(), "nullok", nullptr};
        return runPasswordVerifierHelper(bin, argv_user, sys_password.data(), sys_password.size(), false);
    }

    if (::access("/usr/bin/sudo", X_OK) == 0) {
        const char* argv_sudo[] = {"/usr/bin/sudo", "-k", "-S", "-p", "", "/usr/bin/true", nullptr};
        return runPasswordVerifierHelper("/usr/bin/sudo", argv_sudo, sys_password.data(), sys_password.size(), true);
    }
    return false;
}

CefRefPtr<CefImage> loadAppIconImage(const std::string& app_id) {
    std::vector<std::filesystem::path> candidates;
    if (const char* home = std::getenv("HOME"); home && home[0]) {
        std::filesystem::path h(home);
        if (!app_id.empty()) {
            candidates.push_back(h / ".local/share/icons/hicolor/256x256/apps" / (app_id + ".png"));
        }
        candidates.push_back(h / ".local/share/icons/hicolor/256x256/apps/io.explorer.Browser.png");
    }
    char exe_buf[4096];
    ssize_t n = ::readlink("/proc/self/exe", exe_buf, sizeof(exe_buf) - 1);
    if (n > 0) {
        exe_buf[n] = '\0';
        candidates.push_back(std::filesystem::path(exe_buf).parent_path() / "explorer-icon.png");
    }

    for (const auto& path : candidates) {
        std::ifstream in(path, std::ios::binary | std::ios::ate);
        if (!in.is_open()) continue;
        auto sz = in.tellg();
        if (sz <= 0 || sz > 4 * 1024 * 1024) continue;
        in.seekg(0, std::ios::beg);
        std::vector<char> bytes(static_cast<size_t>(sz));
        if (!in.read(bytes.data(), sz)) continue;
        auto img = CefImage::CreateImage();
        if (img && img->AddPNG(1.0f, bytes.data(), bytes.size())) return img;
    }
    return nullptr;
}

class FramelessWindowDelegate : public CefWindowDelegate {
public:
    FramelessWindowDelegate(BrowserWindow* owner, bool frameless)
        : owner_(owner), frameless_(frameless) {}

    void OnWindowCreated(CefRefPtr<CefWindow> window) override {
        if (owner_) owner_->handleWindowCreated(window);
    }
    void OnWindowDestroyed(CefRefPtr<CefWindow> /*window*/) override {
        if (owner_) owner_->handleWindowDestroyed();
    }
    bool CanClose(CefRefPtr<CefWindow> /*window*/) override {
        return owner_ ? owner_->handleCanClose() : true;
    }
    bool OnAccelerator(CefRefPtr<CefWindow> /*window*/, int command_id) override {
        return owner_ ? owner_->handleAccelerator(command_id) : false;
    }
    void OnWindowBoundsChanged(CefRefPtr<CefWindow> /*window*/,
                               const CefRect& new_bounds) override {
        if (owner_) owner_->handleWindowBoundsChanged(new_bounds);
    }
    bool IsFrameless(CefRefPtr<CefWindow> /*window*/) override { return frameless_; }
    bool CanResize(CefRefPtr<CefWindow> /*window*/) override { return true; }
    bool CanMaximize(CefRefPtr<CefWindow> /*window*/) override { return true; }
    bool CanMinimize(CefRefPtr<CefWindow> /*window*/) override { return true; }
    CefSize GetPreferredSize(CefRefPtr<CefView> /*view*/) override { return CefSize(1280, 820); }
    cef_runtime_style_t GetWindowRuntimeStyle() override { return CEF_RUNTIME_STYLE_ALLOY; }
    bool GetLinuxWindowProperties(CefRefPtr<CefWindow> /*window*/,
                                  CefLinuxWindowProperties& properties) override {
        std::string app_id = owner_ ? owner_->linuxAppId() : "explorer";
        CefString(&properties.wayland_app_id).FromString(app_id);
        CefString(&properties.wm_class_class).FromString(app_id);
        CefString(&properties.wm_class_name).FromString(app_id);
        return true;
    }

private:
    BrowserWindow* owner_;
    bool frameless_;
    IMPLEMENT_REFCOUNTING(FramelessWindowDelegate);
};

class ContentBrowserViewDelegate : public CefBrowserViewDelegate {
public:
    ContentBrowserViewDelegate(BrowserWindow* owner, std::shared_ptr<std::atomic<bool>> life_token)
        : owner_(owner), life_token_(std::move(life_token)) {}

    cef_runtime_style_t GetBrowserRuntimeStyle() override { return CEF_RUNTIME_STYLE_ALLOY; }

    CefRefPtr<CefBrowserViewDelegate> GetDelegateForPopupBrowserView(
        CefRefPtr<CefBrowserView> /*browser_view*/,
        const CefBrowserSettings& /*settings*/,
        CefRefPtr<CefClient> /*client*/,
        bool is_devtools) override {
        if (is_devtools) return nullptr;
        return new ContentBrowserViewDelegate(owner_, life_token_);
    }

    bool OnPopupBrowserViewCreated(CefRefPtr<CefBrowserView> /*browser_view*/,
                                   CefRefPtr<CefBrowserView> popup_browser_view,
                                   bool is_devtools) override {
        if (is_devtools || !popup_browser_view) return false;
        if (life_token_ && life_token_->load() && owner_) {
            return owner_->adoptPopupBrowserView(popup_browser_view);
        }
        return false;
    }

private:
    BrowserWindow* owner_;
    std::shared_ptr<std::atomic<bool>> life_token_;
    IMPLEMENT_REFCOUNTING(ContentBrowserViewDelegate);
};

class TopChromeViewDelegate : public CefBrowserViewDelegate {
public:
    explicit TopChromeViewDelegate(BrowserWindow* owner) : owner_(owner) {}

    CefSize GetPreferredSize(CefRefPtr<CefView> /*view*/) override {
        int h = owner_ ? owner_->desiredChromeHeight() : theme::kTopBezelHeight;
        return CefSize(1280, h);
    }
    CefSize GetMinimumSize(CefRefPtr<CefView> /*view*/) override {
        int h = owner_ ? owner_->desiredChromeHeight() : theme::kTopBezelHeight;
        return CefSize(320, h);
    }
    cef_runtime_style_t GetBrowserRuntimeStyle() override { return CEF_RUNTIME_STYLE_ALLOY; }

private:
    BrowserWindow* owner_;
    IMPLEMENT_REFCOUNTING(TopChromeViewDelegate);
};

class HudOverlayViewDelegate : public CefBrowserViewDelegate {
public:
    CefSize GetPreferredSize(CefRefPtr<CefView> /*view*/) override { return CefSize(488, 580); }
    CefSize GetMinimumSize(CefRefPtr<CefView> /*view*/) override { return CefSize(488, 580); }
    cef_runtime_style_t GetBrowserRuntimeStyle() override { return CEF_RUNTIME_STYLE_ALLOY; }

private:
    IMPLEMENT_REFCOUNTING(HudOverlayViewDelegate);
};

CefRefPtr<CefDictionaryValue> makeTrustedChromeExtraInfo() {
    auto dict = CefDictionaryValue::Create();
    dict->SetBool("is_explorer_chrome", true);
    return dict;
}

}  // namespace

BrowserWindow::BrowserWindow(WindowLaunchConfig cfg, RuntimeServices services)
    : cfg_(std::move(cfg)),
      services_(std::move(services)),
      power_policy_(services_.hw.on_battery),
      session_store_(cfg_.profile_dir / "session.json"),
      prefs_store_(cfg_.profile_dir / "prefs.json"),
      prefs_(prefs_store_.load()),
      perms_store_(cfg_.profile_dir / "permissions.json") {
    if (services_.shield) {
        services_.shield->setEnabled(prefs_.adblock_enabled);
    }
    if (services_.display_ctrl) {
        system_prefers_dark_ = services_.display_ctrl->prefersDarkTheme();
    }
}

BrowserWindow::~BrowserWindow() {
    life_token_->store(false);
    if (pending_login_) {
        cleanseSecret(pending_login_->password);
        pending_login_.reset();
    }
    if (chrome_client_) chrome_client_->detach();
    if (hud_client_) hud_client_->detach();
    for (auto& t : tabs_) {
        if (t.client) t.client->detachObserver();
    }
    for (auto& p : pending_popups_) {
        if (p.client) p.client->detachObserver();
    }
    pending_popups_.clear();
    for (auto& [id, rt] : retiring_tabs_) {
        if (rt.client) rt.client->detachObserver();
    }
    if (services_.power_gov) services_.power_gov->shutdown();
    if (services_.display_ctrl) {
        services_.display_ctrl->shutdown();
    }
}

void BrowserWindow::show() {
    CEF_REQUIRE_UI_THREAD();
    // Both normal browser and installed WebApps use the unified Frameless Obsidian CSD UI.
    CefWindow::CreateTopLevelWindow(new FramelessWindowDelegate(this, true));
}

void BrowserWindow::openExternalUrls(const std::vector<std::string>& urls) {
    CEF_REQUIRE_UI_THREAD();
    for (size_t i = 0; i < urls.size(); ++i) {
        openNewTab(explorer::policy::normalizeOmnibarInput(urls[i]), i + 1 == urls.size());
    }
    activateWindow();
}

void BrowserWindow::activateWindow() {
    CEF_REQUIRE_UI_THREAD();
    if (window_ && !window_->IsClosed()) {
        if (window_->IsMinimized()) window_->Restore();
        window_->Activate();
        window_->BringToTop();
    }
}

int BrowserWindow::desiredChromeHeight() const {
    if (html_fullscreen_) return 0;
    if (scroll_hidden_ && !hud_visible_ && !find_visible_) return 0;
    int h = theme::kTopBezelHeight;
    if (tabs_.size() > 1) h += theme::kTabBarHeight;
    if (find_visible_) h += theme::kFindBarHeight;
    return h;
}

void BrowserWindow::handleWindowCreated(CefRefPtr<CefWindow> window) {
    CEF_REQUIRE_UI_THREAD();
    window_ = window;
    window_->SetTitle(cfg_.app_mode_url.empty() ? "Explorer" : "Web App");
    window_->SetBackgroundColor(theme::kBgCanvas);

    if (auto icon = loadAppIconImage(cfg_.app_id)) {
        window_->SetWindowIcon(icon);
        window_->SetWindowAppIcon(icon);
    }

    // Global native window accelerators (work regardless of focus & in --app= mode too).
    window_->SetAccelerator(kAccelNewTab, 'T', false, true, false, false);
    window_->SetAccelerator(kAccelNewTab, 'N', false, true, false, false);
    window_->SetAccelerator(kAccelReopenTab, 'T', true, true, false, false);
    window_->SetAccelerator(kAccelCloseTab, 'W', false, true, false, false);
    window_->SetAccelerator(kAccelCloseTab, 0x73, false, true, false, false);
    window_->SetAccelerator(kAccelNextTab, 0x09, false, true, false, false);
    window_->SetAccelerator(kAccelPrevTab, 0x09, true, true, false, false);
    window_->SetAccelerator(kAccelPrevTab, 0x21, false, true, false, false);
    window_->SetAccelerator(kAccelNextTab, 0x22, false, true, false, false);
    window_->SetAccelerator(kAccelTab1, '1', false, true, false, false);
    window_->SetAccelerator(kAccelTab2, '2', false, true, false, false);
    window_->SetAccelerator(kAccelTab3, '3', false, true, false, false);
    window_->SetAccelerator(kAccelTab4, '4', false, true, false, false);
    window_->SetAccelerator(kAccelTab5, '5', false, true, false, false);
    window_->SetAccelerator(kAccelTab6, '6', false, true, false, false);
    window_->SetAccelerator(kAccelTab7, '7', false, true, false, false);
    window_->SetAccelerator(kAccelTab8, '8', false, true, false, false);
    window_->SetAccelerator(kAccelTabLast, '9', false, true, false, false);
    window_->SetAccelerator(kAccelFocusOmnibar, 'L', false, true, false, false);
    window_->SetAccelerator(kAccelFocusOmnibar, 'D', false, false, true, false);
    window_->SetAccelerator(kAccelFocusOmnibar, 0x75, false, false, false, false);
    window_->SetAccelerator(kAccelFind, 'F', false, true, false, false);
    window_->SetAccelerator(kAccelFindNext, 'G', false, true, false, false);
    window_->SetAccelerator(kAccelFindPrev, 'G', true, true, false, false);
    window_->SetAccelerator(kAccelFindNext, 0x72, false, false, false, false);
    window_->SetAccelerator(kAccelFindPrev, 0x72, true, false, false, false);
    window_->SetAccelerator(kAccelReload, 'R', false, true, false, false);
    window_->SetAccelerator(kAccelHardReload, 'R', true, true, false, false);
    window_->SetAccelerator(kAccelReload, 0x74, false, false, false, false);
    window_->SetAccelerator(kAccelHardReload, 0x74, true, false, false, false);
    window_->SetAccelerator(kAccelBack, 0x25, false, false, true, false);
    window_->SetAccelerator(kAccelForward, 0x27, false, false, true, false);
    window_->SetAccelerator(kAccelHome, 0x24, false, false, true, false);
    window_->SetAccelerator(kAccelMute, 'M', false, true, false, false);
    window_->SetAccelerator(kAccelDownloads, 'J', false, true, false, false);
    window_->SetAccelerator(kAccelSiteSettings, 0x2E, true, true, false, false);
    window_->SetAccelerator(kAccelPrint, 'P', false, true, false, false);
    window_->SetAccelerator(kAccelZoomIn, 0xBB, false, true, false, false);
    window_->SetAccelerator(kAccelZoomIn, 0xBB, true, true, false, false);
    window_->SetAccelerator(kAccelZoomIn, 0x6B, false, true, false, false);
    window_->SetAccelerator(kAccelZoomOut, 0xBD, false, true, false, false);
    window_->SetAccelerator(kAccelZoomOut, 0x6D, false, true, false, false);
    window_->SetAccelerator(kAccelZoomReset, '0', false, true, false, false);
    window_->SetAccelerator(kAccelZoomReset, 0x60, false, true, false, false);
    window_->SetAccelerator(kAccelFullscreen, 0x7A, false, false, false, false);
    window_->SetAccelerator(kAccelDevTools, 0x7B, false, false, false, false);
    window_->SetAccelerator(kAccelDevTools, 'I', true, true, false, false);
    window_->SetAccelerator(kAccelQuit, 'Q', false, true, false, false);

    root_panel_ = CefPanel::CreatePanel(nullptr);
    root_panel_->SetBackgroundColor(theme::kBgCanvas);
    CefBoxLayoutSettings root_cfg;
    root_cfg.horizontal = false;
    root_cfg.between_child_spacing = 0;
    auto root_layout = root_panel_->SetToBoxLayout(root_cfg);

    const bool is_app_mode = !cfg_.app_mode_url.empty();

    CefBrowserSettings chrome_settings;
    chrome_settings.background_color = theme::kBgBezel;
    chrome_client_ = new ChromeUiClient(this, false);
    chrome_view_ = CefBrowserView::CreateBrowserView(
        chrome_client_, topChromeHtmlDataUrl(), chrome_settings,
        makeTrustedChromeExtraInfo(), nullptr, new TopChromeViewDelegate(this));
    root_panel_->AddChildView(chrome_view_);

    content_panel_ = CefPanel::CreatePanel(nullptr);
    content_panel_->SetBackgroundColor(theme::kBgCanvas);
    content_panel_->SetToFillLayout();
    root_panel_->AddChildView(content_panel_);
    root_layout->SetFlexForView(content_panel_, 1);

    window_->AddChildView(root_panel_);

    // Apply initial system/user color scheme before opening tabs.
    syncColorScheme();

    // Enforce session-only cookies policy on startup (clears leftovers from any prior crash).
    if (!prefs_.save_cookies) {
        if (auto cm = CefCookieManager::GetGlobalManager(nullptr)) {
            cm->DeleteCookies("", "", nullptr);
        }
    }

    // Control Panel HUD (hud_view_ / hud_overlay_) is created LAZILY on first open:
    // saves 1 Chromium renderer process + ~40-50 MiB RAM + ~40ms cold startup time!

    // Never call sampleLite() synchronously on TID_UI before window_->Show() — slow ACPI/WMI fan/AC
    // sysfs reads can block for 500-1500ms. Seed power source from boot probe and sample async!
    last_snap_.on_battery = services_.hw.on_battery;

    if (is_app_mode) {
        openNewTab(explorer::policy::normalizeOmnibarInput(cfg_.app_mode_url), true);
    } else if (!cfg_.initial_urls.empty()) {
        for (size_t i = 0; i < cfg_.initial_urls.size(); ++i) {
            openNewTab(explorer::policy::normalizeOmnibarInput(cfg_.initial_urls[i]),
                       i + 1 == cfg_.initial_urls.size());
        }
    } else {
        SessionData prev;
        if (!cfg_.disable_session) prev = session_store_.load();
        if (!prev.urls.empty()) {
            for (size_t i = 0; i < prev.urls.size(); ++i) {
                openNewTab(prev.urls[i], i == prev.active_index);
            }
        } else {
            openNewTab(startPageDataUrl(), true);
        }
    }

    window_->Show();

    auto tok = life_token_;
    CefPostDelayedTask(TID_UI, new GuardedUiTask(tok, [this]() { syncSystemPower(); }), 150);
    if (services_.telemetry) {
        CefPostDelayedTask(TID_UI, new GuardedUiTask(tok, [this]() {
            requestTelemetrySampleAsync(false, false);
        }), 80);
    }

    if (services_.power_gov) {
        services_.power_gov->startBatteryWatcher([this, tok](bool on_batt) {
            if (tok->load()) {
                CefPostTask(TID_UI, new GuardedUiTask(tok, [this, on_batt]() {
                    onPowerSourceChangedFromThread(on_batt);
                }));
            }
        });
    }
    if (services_.display_ctrl) {
        services_.display_ctrl->startThemeChangedWatcher([this, tok](bool is_dark) {
            if (tok->load()) {
                CefPostTask(TID_UI, new GuardedUiTask(tok, [this, is_dark]() {
                    onSystemThemeChanged(is_dark);
                }));
            }
        });
    }

    // Non-blocking first-run Brave Shield bootstrap: if only the ~50 built-in rules are present,
    // fetch EasyList + EasyPrivacy + Peter Lowe asynchronously 5s after startup (zero cold-start cost).
    if (services_.shield && services_.shield->isEnabled() &&
        services_.shield->ruleCount() < 1000 &&
        std::getenv("EXPLORER_NO_AUTO_FILTER_UPDATE") == nullptr) {
        CefPostDelayedTask(TID_UI, new GuardedUiTask(tok, [this, tok]() {
            if (!life_token_->load() || !services_.shield || !services_.shield->isEnabled() ||
                services_.shield->ruleCount() >= 1000) {
                return;
            }
            services_.shield->updateFilterListsAsync([this, tok](bool ok, size_t total) {
                if (tok->load()) {
                    CefPostTask(TID_UI, new GuardedUiTask(tok, [this, ok, total]() {
                        onFilterUpdateFinished(ok, total);
                    }));
                }
            });
        }), 5000);
    }

    CefPostDelayedTask(TID_UI, new GuardedUiTask(tok, [this]() { onTelemetryTick(); }), 2000);
}

void BrowserWindow::handleWindowDestroyed() {
    CEF_REQUIRE_UI_THREAD();
    life_token_->store(false);
    if (!session_flushed_on_close_) {
        flushSessionNow();
    }

    if (services_.throttler) {
        for (const auto& t : throttle_planner_.releaseAll()) {
            services_.throttler->setProcessIdleClass(t.pid, false);
        }
    }
    if (services_.power_gov) services_.power_gov->shutdown();
    if (services_.display_ctrl) {
        services_.display_ctrl->shutdown();
    }

    hud_overlay_ = nullptr;
    window_ = nullptr;
    CefQuitMessageLoop();
}

bool BrowserWindow::handleCanClose() {
    CEF_REQUIRE_UI_THREAD();
    if (!session_flushed_on_close_) {
        flushSessionNow();
        session_flushed_on_close_ = true;
        session_dirty_ = false;
        if (!prefs_.save_cookies) {
            if (auto cm = CefCookieManager::GetGlobalManager(nullptr)) {
                cm->DeleteCookies("", "", nullptr);
                cm->FlushStore(nullptr);
            }
        }
    }
    closing_ = true;

    // Snapshot browser handles before calling TryCloseBrowser() so synchronous OnBeforeClose
    // callbacks cannot invalidate tabs_ or retiring_tabs_ iterators.
    std::vector<CefRefPtr<CefBrowser>> browsers;
    browsers.reserve(tabs_.size() + retiring_tabs_.size());
    for (auto& t : tabs_) {
        if (t.view && t.view->GetBrowser()) {
            browsers.push_back(t.view->GetBrowser());
        }
    }
    for (auto& [id, rt] : retiring_tabs_) {
        if (rt.view && rt.view->GetBrowser()) {
            browsers.push_back(rt.view->GetBrowser());
        }
    }

    bool all_ready = true;
    for (auto& b : browsers) {
        if (b && b->GetHost() && !b->GetHost()->TryCloseBrowser()) {
            all_ready = false;
        }
    }

    if (all_ready) {
        if (hud_overlay_) {
            hud_overlay_->Destroy();
            hud_overlay_ = nullptr;
        }
        if (hud_view_) {
            if (auto hb = hud_view_->GetBrowser()) hb->GetHost()->CloseBrowser(true);
            hud_view_ = nullptr;
        }
        if (chrome_view_) {
            if (root_panel_) root_panel_->RemoveChildView(chrome_view_);
            if (auto cb = chrome_view_->GetBrowser()) cb->GetHost()->CloseBrowser(true);
            chrome_view_ = nullptr;
        }
    }
    return all_ready;
}

void BrowserWindow::checkFinishShutdown() {
    CEF_REQUIRE_UI_THREAD();
    if (!closing_) return;
    if (tabs_.empty() && retiring_tabs_.empty() && window_ && !window_->IsClosed()) {
        window_->Close();
    }
}

bool BrowserWindow::handleAccelerator(int command_id) {
    CEF_REQUIRE_UI_THREAD();
    using A = explorer::engine::ShortcutAction;
    switch (command_id) {
        case kAccelNewTab: onTabShortcut(A::NewTab); return true;
        case kAccelCloseTab: onTabShortcut(A::CloseTab); return true;
        case kAccelReopenTab: onTabShortcut(A::ReopenClosedTab); return true;
        case kAccelNextTab: onTabShortcut(A::NextTab); return true;
        case kAccelPrevTab: onTabShortcut(A::PrevTab); return true;
        case kAccelTab1: onTabShortcut(A::SelectTab1); return true;
        case kAccelTab2: onTabShortcut(A::SelectTab2); return true;
        case kAccelTab3: onTabShortcut(A::SelectTab3); return true;
        case kAccelTab4: onTabShortcut(A::SelectTab4); return true;
        case kAccelTab5: onTabShortcut(A::SelectTab5); return true;
        case kAccelTab6: onTabShortcut(A::SelectTab6); return true;
        case kAccelTab7: onTabShortcut(A::SelectTab7); return true;
        case kAccelTab8: onTabShortcut(A::SelectTab8); return true;
        case kAccelTabLast: onTabShortcut(A::SelectLastTab); return true;
        case kAccelFocusOmnibar: onTabShortcut(A::FocusOmnibar); return true;
        case kAccelFind: onTabShortcut(A::FindInPage); return true;
        case kAccelFindNext: onTabShortcut(A::FindNext); return true;
        case kAccelFindPrev: onTabShortcut(A::FindPrev); return true;
        case kAccelReload: onTabShortcut(A::Reload); return true;
        case kAccelHardReload: onTabShortcut(A::HardReload); return true;
        case kAccelBack: onTabShortcut(A::GoBack); return true;
        case kAccelForward: onTabShortcut(A::GoForward); return true;
        case kAccelHome: onTabShortcut(A::GoHome); return true;
        case kAccelMute: onTabShortcut(A::ToggleMute); return true;
        case kAccelDownloads: onTabShortcut(A::OpenDownloads); return true;
        case kAccelSiteSettings: onTabShortcut(A::OpenSiteSettings); return true;
        case kAccelPrint: onTabShortcut(A::Print); return true;
        case kAccelZoomIn: onTabShortcut(A::ZoomIn); return true;
        case kAccelZoomOut: onTabShortcut(A::ZoomOut); return true;
        case kAccelZoomReset: onTabShortcut(A::ZoomReset); return true;
        case kAccelFullscreen: onTabShortcut(A::ToggleFullscreen); return true;
        case kAccelDevTools: onTabShortcut(A::ToggleDevTools); return true;
        case kAccelQuit: onTabShortcut(A::QuitApp); return true;
        default: return false;
    }
}

size_t BrowserWindow::computeTabInsertIndex(uint64_t opener_tab_id) const {
    if (opener_tab_id == 0) return tabs_.size();
    for (size_t i = 0; i < tabs_.size(); ++i) {
        if (tabs_[i].id == opener_tab_id) {
            // Insert right after the opener tab and any consecutive sibling tabs already opened
            // from the same opener, keeping Ctrl+Clicked links in natural left-to-right order!
            size_t pos = i + 1;
            while (pos < tabs_.size() && tabs_[pos].opener_id == opener_tab_id) {
                ++pos;
            }
            return pos;
        }
    }
    return tabs_.size();
}

CefRefPtr<explorer::engine::ExplorerCefClient> BrowserWindow::makeTabClient(uint64_t tab_id) {
    auto tok = life_token_;
    auto popup_factory = [this, tok](uint64_t opener_tab_id,
                                     int popup_id,
                                     const std::string& target_url,
                                     explorer::engine::TabOpenMode mode,
                                     CefBrowserSettings& settings) -> CefRefPtr<CefClient> {
        if (!tok->load()) return nullptr;
        return preparePopupTabClient(opener_tab_id, popup_id, target_url, mode, settings);
    };
    auto popup_aborted = [this, tok](uint64_t opener_tab_id, int popup_id) {
        if (!tok->load()) return;
        abortPendingPopup(opener_tab_id, popup_id);
    };
    return new explorer::engine::ExplorerCefClient(
        tab_id, this, services_.shield, cfg_.default_zoom,
        std::move(popup_factory), std::move(popup_aborted));
}

void BrowserWindow::openNewTab(const std::string& url, bool activate, uint64_t opener_tab_id) {
    CEF_REQUIRE_UI_THREAD();
    uint64_t id = next_tab_id_++;

    CefBrowserSettings bsettings;
    bsettings.background_color = isEffectiveDarkTheme() ? theme::kBgCanvas
                                                        : CefColorSetARGB(255, 248, 250, 252);

    auto client = makeTabClient(id);
    auto bview = CefBrowserView::CreateBrowserView(
        client, url, bsettings, nullptr, nullptr, new ContentBrowserViewDelegate(this, life_token_));

    TabEntry entry;
    entry.id = id;
    entry.opener_id = opener_tab_id;
    entry.url = url;
    entry.title = (url.rfind("data:", 0) == 0) ? "New Tab" : url;
    entry.zoom_factor = cfg_.default_zoom;
    entry.client = client;
    entry.view = bview;

    std::string init_origin = explorer::vault::AesGcmPasswordVault::normalizeOrigin(url);
    if (!init_origin.empty()) {
        syncCefContentSettingsForOrigin(init_origin);
    }

    bview->SetVisible(false);
    content_panel_->AddChildView(bview);
    const size_t insert_idx = computeTabInsertIndex(opener_tab_id);
    tabs_.insert(tabs_.begin() + static_cast<std::ptrdiff_t>(insert_idx), std::move(entry));

    if (activate || active_tab_id_ == 0) {
        activateTab(id);
    } else {
        updateChromeLayout();
        pushChromeState();
    }
    scheduleSessionSave();
}

CefRefPtr<CefClient> BrowserWindow::preparePopupTabClient(uint64_t opener_tab_id,
                                                          int popup_id,
                                                          const std::string& target_url,
                                                          explorer::engine::TabOpenMode mode,
                                                          CefBrowserSettings& settings) {
    CEF_REQUIRE_UI_THREAD();
    if (closing_ || !content_panel_) return nullptr;

    uint64_t id = next_tab_id_++;
    settings.background_color = isEffectiveDarkTheme() ? theme::kBgCanvas
                                                       : CefColorSetARGB(255, 248, 250, 252);

    std::string init_origin = explorer::vault::AesGcmPasswordVault::normalizeOrigin(target_url);
    if (!init_origin.empty()) {
        syncCefContentSettingsForOrigin(init_origin);
    }

    auto client = makeTabClient(id);
    pending_popups_.push_back(PendingPopupTab{id, opener_tab_id, popup_id, target_url, mode, client});
    return client;
}

void BrowserWindow::abortPendingPopup(uint64_t opener_tab_id, int popup_id) {
    CEF_REQUIRE_UI_THREAD();
    auto it = std::find_if(pending_popups_.begin(), pending_popups_.end(),
                           [opener_tab_id, popup_id](const PendingPopupTab& p) {
                               return p.opener_tab_id == opener_tab_id && p.popup_id == popup_id;
                           });
    if (it != pending_popups_.end()) {
        if (it->client) it->client->detachObserver();
        pending_popups_.erase(it);
    }
}

bool BrowserWindow::adoptPopupBrowserView(CefRefPtr<CefBrowserView> popup_view) {
    CEF_REQUIRE_UI_THREAD();
    if (closing_ || !content_panel_ || !popup_view) return false;

    auto browser = popup_view->GetBrowser();
    CefRefPtr<CefClient> raw_client = browser ? browser->GetHost()->GetClient() : nullptr;

    auto it = pending_popups_.end();
    if (raw_client) {
        it = std::find_if(pending_popups_.begin(), pending_popups_.end(),
                          [&raw_client](const PendingPopupTab& p) {
                              return static_cast<CefClient*>(p.client.get()) == raw_client.get();
                          });
    }
    if (it == pending_popups_.end()) {
        return false;
    }

    PendingPopupTab pending = std::move(*it);
    pending_popups_.erase(it);

    std::string live_url = pending.initial_url;
    if (browser && browser->GetMainFrame()) {
        std::string frame_url = browser->GetMainFrame()->GetURL().ToString();
        if (!frame_url.empty()) live_url = std::move(frame_url);
    }

    TabEntry entry;
    entry.id = pending.tab_id;
    entry.opener_id = pending.opener_tab_id;
    entry.url = live_url;
    entry.title = (live_url.empty() || live_url == "about:blank") ? "New Tab" : live_url;
    entry.zoom_factor = cfg_.default_zoom;
    entry.client = pending.client;
    entry.view = popup_view;

    const bool activate = (pending.mode == explorer::engine::TabOpenMode::ForegroundTab);
    popup_view->SetVisible(false);
    content_panel_->AddChildView(popup_view);
    const size_t insert_idx = computeTabInsertIndex(pending.opener_tab_id);
    tabs_.insert(tabs_.begin() + static_cast<std::ptrdiff_t>(insert_idx), std::move(entry));

    if (activate || active_tab_id_ == 0) {
        activateTab(pending.tab_id);
    } else {
        if (browser && browser->GetHost()) {
            browser->GetHost()->WasHidden(true);
        }
        updateChromeLayout();
        pushChromeState();
    }
    scheduleSessionSave();
    return true;
}

void BrowserWindow::activateTab(uint64_t tab_id) {
    CEF_REQUIRE_UI_THREAD();
    bool exited_html_fullscreen = false;
    if (active_tab_id_ != 0 && active_tab_id_ != tab_id) {
        if (find_visible_) {
            if (auto* prev = activeTabEntry(); prev && prev->view && prev->view->GetBrowser()) {
                prev->view->GetBrowser()->GetHost()->StopFinding(true);
            }
        }
        if (html_fullscreen_) {
            html_fullscreen_ = false;
            exited_html_fullscreen = !window_fullscreen_before_html_;
            window_fullscreen_before_html_ = false;
        }
    }
    setHudVisible(false);
    scroll_hidden_ = false;
    active_tab_id_ = tab_id;
    for (auto& t : tabs_) {
        bool is_active = (t.id == tab_id);
        if (t.view) {
            const bool want_hidden = !is_active;
            if (t.is_hidden != want_hidden) {
                t.is_hidden = want_hidden;
                t.view->SetVisible(is_active);
                if (auto b = t.view->GetBrowser(); b && b->GetHost()) {
                    // O(1) visibility transition: notify Chromium ONLY for tabs whose visibility
                    // actually changed instead of spamming WasHidden(true) to all N background tabs!
                    b->GetHost()->WasHidden(want_hidden);
                }
            }
            if (is_active) t.view->RequestFocus();
        }
    }
    if (exited_html_fullscreen) {
        requestWindowFullscreen(false);
    } else {
        updateChromeLayout();
    }
    pushChromeState();
    reconcileRendererPriorities();
    updateModuleSleepState();
    scheduleSessionSave();
}

void BrowserWindow::activateTabByIndex(size_t index) {
    CEF_REQUIRE_UI_THREAD();
    if (tabs_.empty()) return;
    size_t bounded = std::min(index, tabs_.size() - 1);
    activateTab(tabs_[bounded].id);
}

void BrowserWindow::reopenClosedTab() {
    CEF_REQUIRE_UI_THREAD();
    if (closed_tab_urls_.empty()) return;
    std::string url = std::move(closed_tab_urls_.back());
    closed_tab_urls_.pop_back();
    openNewTab(url, true);
}

void BrowserWindow::closeTab(uint64_t tab_id) {
    CEF_REQUIRE_UI_THREAD();
    if (closing_) return;
    auto it = std::find_if(tabs_.begin(), tabs_.end(),
                           [tab_id](const TabEntry& e) { return e.id == tab_id; });
    if (it == tabs_.end()) return;

    if (tabs_.size() == 1) {
        if (window_ && !window_->IsClosed()) window_->Close();
        return;
    }

    if (!it->url.empty() && it->url.rfind("data:", 0) != 0) {
        closed_tab_urls_.push_back(it->url);
        if (closed_tab_urls_.size() > 16) {
            closed_tab_urls_.erase(closed_tab_urls_.begin());
        }
    }

    const size_t idx = static_cast<size_t>(std::distance(tabs_.begin(), it));
    const bool was_active = (it->id == active_tab_id_);

    TabEntry closing_entry = std::move(*it);
    tabs_.erase(it);
    throttle_planner_.unregisterTab(tab_id);

    if (closing_entry.view) {
        closing_entry.view->SetVisible(false);
        if (content_panel_) content_panel_->RemoveChildView(closing_entry.view);
    }

    auto browser = closing_entry.view ? closing_entry.view->GetBrowser() : nullptr;
    retiring_tabs_.emplace(tab_id, std::move(closing_entry));

    if (was_active && !tabs_.empty()) {
        const size_t next_idx = std::min(idx, tabs_.size() - 1);
        activateTab(tabs_[next_idx].id);
    } else {
        updateChromeLayout();
        pushChromeState();
    }
    scheduleSessionSave();

    if (browser && browser->GetHost()) {
        // ExplorerCefClient::DoClose -> onTabDoClose() returns true so CEF never closes
        // our top-level CefWindow when retiring an individual tab!
        browser->GetHost()->CloseBrowser(true);
    } else {
        finishRetireTab(tab_id);
    }
    trimProcessMemoryAsync();
}

void BrowserWindow::finishRetireTab(uint64_t tab_id) {
    CEF_REQUIRE_UI_THREAD();
    if (!life_token_->load()) return;
    auto rit = retiring_tabs_.find(tab_id);
    if (rit == retiring_tabs_.end()) return;
    // Dropping the detached CefBrowserView tears down the child browser cleanly and fires OnBeforeClose.
    rit->second.view = nullptr;
}

void BrowserWindow::cycleTab(int delta) {
    if (tabs_.size() <= 1) return;
    size_t idx = 0;
    for (size_t i = 0; i < tabs_.size(); ++i) {
        if (tabs_[i].id == active_tab_id_) {
            idx = i;
            break;
        }
    }
    size_t next = (idx + tabs_.size() + static_cast<size_t>(delta)) % tabs_.size();
    activateTab(tabs_[next].id);
}

void BrowserWindow::updateChromeLayout(bool force) {
    if (!chrome_view_) return;
    if (!force && pending_fullscreen_layout_) return;
    int h = desiredChromeHeight();
    if (!force && h == last_chrome_height_) return;
    last_chrome_height_ = h;
    chrome_view_->SetVisible(h > 0);
    chrome_view_->InvalidateLayout();
    if (root_panel_) root_panel_->InvalidateLayout();
    if (window_) window_->Layout();
}

void BrowserWindow::requestWindowFullscreen(bool fullscreen) {
    CEF_REQUIRE_UI_THREAD();
    if (!window_ || window_->IsClosed()) {
        pending_fullscreen_layout_ = false;
        fullscreen_bounds_seen_ = false;
        updateChromeLayout();
        return;
    }
    // Idempotent guard: if an async transition to the same target state is already in flight
    // (e.g., Escape key followed 2ms later by YouTube's document.exitFullscreen() callback),
    // do not flush chrome layout early before Wayland's configure + ack_configure completes.
    if (pending_fullscreen_layout_ && pending_fullscreen_target_ == fullscreen) {
        return;
    }
    if (!pending_fullscreen_layout_ && window_->IsFullscreen() == fullscreen) {
        updateChromeLayout();
        return;
    }
    if (fullscreen && !window_->IsFullscreen()) {
        was_maximized_before_fullscreen_ = window_->IsMaximized();
    }
    // On Wayland, SetFullscreen() is asynchronous: Mutter sends xdg_surface.configure with
    // the new geometry. Deferring chrome_view_ visibility/layout until shortly after
    // OnWindowBoundsChanged prevents a stale full-surface repaint or a cold chrome_view_
    // wake-up from delaying ack_configure and deadlocking Mutter/WaylandFrameManager.
    pending_fullscreen_layout_ = true;
    pending_fullscreen_target_ = fullscreen;
    fullscreen_bounds_seen_ = false;
    const uint64_t seq = ++fullscreen_transition_seq_;
    window_->SetFullscreen(fullscreen);
    if (!fullscreen && was_maximized_before_fullscreen_ && !window_->IsMaximized()) {
        window_->Maximize();
    }
    auto tok = life_token_;
    CefPostDelayedTask(
        TID_UI,
        new GuardedUiTask(tok, [this, seq]() { flushPendingFullscreenLayout(seq); }),
        fullscreen ? 120 : 60);
}

void BrowserWindow::handleWindowBoundsChanged(const CefRect& /*new_bounds*/) {
    CEF_REQUIRE_UI_THREAD();
    if (!pending_fullscreen_layout_ || fullscreen_bounds_seen_) return;
    fullscreen_bounds_seen_ = true;
    const uint64_t seq = fullscreen_transition_seq_;
    // Wait briefly after Wayland delivers xdg_surface.configure so Viz can commit and
    // ack_configure the resized frame immediately without stalling on a cold/hidden
    // chrome_view_ renderer waking up from SetVisible(true).
    auto tok = life_token_;
    CefPostDelayedTask(
        TID_UI,
        new GuardedUiTask(tok, [this, seq]() { flushPendingFullscreenLayout(seq); }),
        40);
}

void BrowserWindow::flushPendingFullscreenLayout(uint64_t seq) {
    CEF_REQUIRE_UI_THREAD();
    if (!pending_fullscreen_layout_ || seq != fullscreen_transition_seq_) return;
    pending_fullscreen_layout_ = false;
    fullscreen_bounds_seen_ = false;
    const bool exited_fullscreen = !pending_fullscreen_target_;
    updateChromeLayout(true);
    if (exited_fullscreen && was_maximized_before_fullscreen_) {
        was_maximized_before_fullscreen_ = false;
        if (window_ && !window_->IsClosed() && !window_->IsFullscreen() && !window_->IsMaximized()) {
            window_->Maximize();
        }
    }
}

void BrowserWindow::ensureHudCreated() {
    CEF_REQUIRE_UI_THREAD();
    if (hud_overlay_ || !window_) return;

    CefBrowserSettings hud_settings;
    hud_settings.background_color = CefColorSetARGB(255, 14, 21, 36);
    hud_client_ = new ChromeUiClient(this, true);
    hud_view_ = CefBrowserView::CreateBrowserView(
        hud_client_, powerHudHtmlDataUrl(), hud_settings,
        makeTrustedChromeExtraInfo(), nullptr, new HudOverlayViewDelegate());
    hud_overlay_ = window_->AddOverlayView(hud_view_, CEF_DOCKING_MODE_TOP_RIGHT, true);
    if (hud_overlay_) {
        hud_overlay_->SetInsets(CefInsets(48, 0, 0, 10));
        hud_overlay_->SetVisible(false);
    }
}

void BrowserWindow::setHudVisible(bool visible, const std::string& tab) {
    if (visible) {
        ensureHudCreated();
        if (!hud_overlay_) return;
        scroll_hidden_ = false;
        updateChromeLayout();
    }
    if (!hud_overlay_) return;
    bool changed = (hud_visible_ != visible);
    hud_visible_ = visible;
    hud_overlay_->SetVisible(visible);
    if (visible) {
        if (!tab.empty()) {
            active_hud_tab_ = tab;
            pending_hud_tab_ = tab;
        }
        if (changed) {
            last_hud_sig_.clear();
        }
        pushHudState(last_snap_);
        requestTelemetrySampleAsync(true, false);
        if (!pending_hud_tab_.empty() && hud_ready_ && hud_view_ && hud_view_->GetBrowser()) {
            hud_view_->GetBrowser()->GetMainFrame()->ExecuteJavaScript(
                "window.__selectTab('" + jsonEscape(pending_hud_tab_) + "');", "explorer://hud", 0);
            pending_hud_tab_.clear();
        }
        if (hud_view_) hud_view_->RequestFocus();
    } else if (changed) {
        cached_webapps_.clear();
        cached_webapps_.shrink_to_fit();
        webapps_cache_valid_ = false;
        if (hud_ready_ && hud_view_ && hud_view_->GetBrowser() && hud_view_->GetBrowser()->GetMainFrame()) {
            hud_view_->GetBrowser()->GetMainFrame()->ExecuteJavaScript(
                "if(typeof clearRevealedPasswords==='function')clearRevealedPasswords();"
                "if(typeof cancelVaultAuth==='function')cancelVaultAuth();"
                "window.__lastHudData=null;",
                "explorer://hud", 0);
            hud_view_->GetBrowser()->GetMainFrame()->SendProcessMessage(
                PID_RENDERER, CefProcessMessage::Create("explorer.deep-sleep"));
        }
        if (auto* t = activeTabEntry(); t && t->view) t->view->RequestFocus();
        updateModuleSleepState();
        trimProcessMemoryAsync();
    }
}

void BrowserWindow::setFindBarVisible(bool visible) {
    if (visible) scroll_hidden_ = false;
    if (find_visible_ == visible) {
        if (visible && chrome_view_ && chrome_view_->GetBrowser()) {
            chrome_view_->RequestFocus();
            chrome_view_->GetBrowser()->GetMainFrame()->ExecuteJavaScript("window.__focusFind()", "", 0);
        }
        return;
    }
    find_visible_ = visible;
    updateChromeLayout();
    pushChromeState();
    if (visible && chrome_view_ && chrome_view_->GetBrowser()) {
        chrome_view_->RequestFocus();
        chrome_view_->GetBrowser()->GetMainFrame()->ExecuteJavaScript("window.__focusFind()", "", 0);
    } else if (auto* t = activeTabEntry(); t && t->view && t->view->GetBrowser()) {
        t->view->GetBrowser()->GetHost()->StopFinding(true);
        t->view->RequestFocus();
    }
}

void BrowserWindow::setStatusBanner(const std::string& msg) {
    status_msg_ = msg;
    if (hud_ready_) pushHudState(last_snap_);
}

std::string BrowserWindow::formatChromePillText() const {
    // When HUD is closed on battery, round wattage to whole watts so +-0.1W sensor jitter
    // does not wake the top-chrome WebUI renderer & force Wayland repaints between ticks.
    explorer::hal::TelemetrySnapshot pill_snap = last_snap_;
    if (!hud_visible_ && pill_snap.on_battery) {
        if (pill_snap.batt_watts.has_value()) {
            pill_snap.batt_watts = std::round(*pill_snap.batt_watts);
        }
        if (pill_snap.pkg_watts.has_value()) {
            pill_snap.pkg_watts = std::round(*pill_snap.pkg_watts);
        }
    }
    return power_policy_.formatPillText(pill_snap);
}

size_t BrowserWindow::cachedSiteCredsCount(const std::string& url) {
    if (!services_.vault || url.empty()) return 0;
    if (creds_cache_valid_ && cached_creds_url_ == url) {
        return cached_creds_count_;
    }
    cached_creds_url_ = url;
    cached_creds_count_ = services_.vault->countForOrigin(url);
    creds_cache_valid_ = true;
    return cached_creds_count_;
}

void BrowserWindow::invalidateSiteCredsCache() {
    creds_cache_valid_ = false;
    cached_creds_url_.clear();
    cached_creds_count_ = 0;
}

void BrowserWindow::pushChromeState() {
    if (!chrome_ready_ || !chrome_view_ || !chrome_view_->GetBrowser()) return;
    auto* active = activeTabEntry();
    std::string shown_url;
    bool can_back = false, can_fwd = false, loading = false;
    double progress = 0.0;
    int zoom_pct = static_cast<int>(std::lround(cfg_.default_zoom * 100.0));
    size_t site_creds = 0;

    if (active) {
        shown_url = (active->url.rfind("data:", 0) == 0) ? "" : active->url;
        can_back = active->can_back;
        can_fwd = active->can_fwd;
        loading = active->loading;
        progress = active->progress;
        zoom_pct = static_cast<int>(std::lround(active->zoom_factor * 100.0));
        if (!shown_url.empty()) {
            site_creds = cachedSiteCredsCount(shown_url);
        }
        if (window_) {
            const std::string suffix = " — Explorer";
            std::string win_title = "Explorer";
            if (!active->title.empty()) {
                win_title = (active->title.size() >= suffix.size() &&
                             active->title.compare(active->title.size() - suffix.size(), suffix.size(), suffix) == 0)
                                ? active->title
                                : (active->title + suffix);
            }
            if (win_title != last_window_title_) {
                last_window_title_ = win_title;
                window_->SetTitle(win_title);
            }
        }
    }

    int active_dls = 0;
    for (const auto& d : downloads_) {
        if (d.in_progress) ++active_dls;
    }

    bool adblock_on = services_.shield ? services_.shield->isEnabled() : false;
    uint64_t blocked = services_.shield ? services_.shield->blockedCount() : 0;
    uint32_t blocked_popups = active ? active->blocked_popup_count : 0;
    std::string media_access;
    if (active) {
        if (active->mic_active && active->cam_active) media_access = "Mic · Cam";
        else if (active->mic_active) media_access = "Mic";
        else if (active->cam_active) media_access = "Cam";
    }

    // Single pre-reserved string builder eliminates std::ostringstream + 15 temporary jsonEscape heap allocations!
    std::string payload;
    payload.reserve(512 + tabs_.size() * 160);
    payload += "window.__updateChrome({\"url\":\"";
    appendJsonEscaped(payload, shown_url);
    payload += "\",\"canBack\":";
    payload += (can_back ? "true" : "false");
    payload += ",\"canFwd\":";
    payload += (can_fwd ? "true" : "false");
    payload += ",\"loading\":";
    payload += (loading ? "true" : "false");
    {
        char num_buf[192];
        std::snprintf(num_buf, sizeof(num_buf),
                      ",\"progress\":%.3f,\"zoomPct\":%d,\"darkTheme\":%s,\"mediaAccess\":\"",
                      progress, zoom_pct, isEffectiveDarkTheme() ? "true" : "false");
        payload += num_buf;
    }
    appendJsonEscaped(payload, media_access);
    {
        char num_buf[288];
        std::snprintf(num_buf, sizeof(num_buf),
                      "\",\"adblockOn\":%s,\"blocked\":%llu,\"blockedPopups\":%u,\"siteCreds\":%zu,"
                      "\"hasPendingLogin\":%s,\"activeDownloads\":%d,\"batteryMode\":%s,\"pillText\":\"",
                      adblock_on ? "true" : "false",
                      static_cast<unsigned long long>(blocked),
                      blocked_popups,
                      site_creds,
                      pending_login_.has_value() ? "true" : "false",
                      active_dls,
                      power_policy_.isBatteryMode() ? "true" : "false");
        payload += num_buf;
    }
    appendJsonEscaped(payload, formatChromePillText());
    payload += "\",\"findVisible\":";
    payload += (find_visible_ ? "true" : "false");
    payload += ",\"tabs\":[";
    for (size_t i = 0; i < tabs_.size(); ++i) {
        if (i > 0) payload.push_back(',');
        char id_buf[48];
        std::snprintf(id_buf, sizeof(id_buf), "{\"id\":%llu,\"title\":\"",
                      static_cast<unsigned long long>(tabs_[i].id));
        payload += id_buf;
        appendJsonEscaped(payload, tabs_[i].title);
        payload += "\",\"favicon\":\"";
        appendJsonEscaped(payload, tabs_[i].favicon);
        payload += "\",\"active\":";
        payload += (tabs_[i].id == active_tab_id_ ? "true}" : "false}");
    }
    payload += "]});";
    if (payload == last_chrome_sig_) return;  // Zero redundant Chrome JS IPC when state is unchanged!
    last_chrome_sig_ = std::move(payload);
    chrome_view_->GetBrowser()->GetMainFrame()->ExecuteJavaScript(last_chrome_sig_, "explorer://chrome", 0);
}

void BrowserWindow::pushChromeTelemetry() {
    if (!chrome_ready_ || !chrome_view_ || !chrome_view_->GetBrowser() || desiredChromeHeight() == 0) return;
    bool adblock_on = services_.shield ? services_.shield->isEnabled() : false;
    uint64_t blocked = services_.shield ? services_.shield->blockedCount() : 0;
    std::string pill = formatChromePillText();
    bool batt = power_policy_.isBatteryMode();

    std::string sig = (batt ? "1|" : "0|") + pill + (adblock_on ? "|1|" : "|0|") + std::to_string(blocked);
    if (sig == last_telemetry_sig_) return;  // Zero idle JS IPC when nothing changed!
    last_telemetry_sig_ = std::move(sig);

    std::string js;
    js.reserve(128);
    js += "window.__updateTelemetry(";
    js += (batt ? "true,\"" : "false,\"");
    appendJsonEscaped(js, pill);
    js += (adblock_on ? "\",true," : "\",false,");
    js += std::to_string(blocked);
    js += ");";
    chrome_view_->GetBrowser()->GetMainFrame()->ExecuteJavaScript(js, "explorer://chrome-telemetry", 0);
}

void BrowserWindow::pushChromeProgress(bool loading, double progress) {
    if (!chrome_ready_ || !chrome_view_ || !chrome_view_->GetBrowser() || desiredChromeHeight() == 0) return;
    if (loading && progress > 0.05 && progress < 0.99 &&
        std::abs(progress - last_pushed_progress_) < 0.05) {
        return;
    }
    last_pushed_progress_ = loading ? progress : -1.0;
    char buf[96];
    std::snprintf(buf, sizeof(buf), "window.__updateProgress(%s,%.3f);",
                  loading ? "true" : "false", progress);
    chrome_view_->GetBrowser()->GetMainFrame()->ExecuteJavaScript(buf, "explorer://chrome-progress", 0);
}

void BrowserWindow::pushHudState(const explorer::hal::TelemetrySnapshot& snap) {
    if (!hud_ready_ || !hud_view_ || !hud_view_->GetBrowser()) return;

    char tmp_buf[128];
    std::string cpu_str;
    cpu_str.reserve(48);
    std::snprintf(tmp_buf, sizeof(tmp_buf), "%.0f%%", snap.cpu_percent);
    cpu_str += tmp_buf;
    if (snap.cpu_temp_c) {
        std::snprintf(tmp_buf, sizeof(tmp_buf), " · %.1f°C", *snap.cpu_temp_c);
        cpu_str += tmp_buf;
    }
    if (snap.pkg_watts) {
        std::snprintf(tmp_buf, sizeof(tmp_buf), " · %.1fW", *snap.pkg_watts);
        cpu_str += tmp_buf;
    }

    std::string igpu_str;
    igpu_str.reserve(48);
    if (snap.igpu_busy) {
        std::snprintf(tmp_buf, sizeof(tmp_buf), "%u%%", *snap.igpu_busy);
        igpu_str += tmp_buf;
    }
    if (snap.igpu_mhz) {
        if (!igpu_str.empty()) igpu_str += " · ";
        std::snprintf(tmp_buf, sizeof(tmp_buf), "%u MHz", *snap.igpu_mhz);
        igpu_str += tmp_buf;
    }
    if (snap.igpu_temp_c) {
        if (!igpu_str.empty()) igpu_str += " · ";
        std::snprintf(tmp_buf, sizeof(tmp_buf), "%.1f°C", *snap.igpu_temp_c);
        igpu_str += tmp_buf;
    }

    std::string fan_str;
    if (snap.fan_rpms.size() >= 2) {
        std::snprintf(tmp_buf, sizeof(tmp_buf), "%u / %u RPM", snap.fan_rpms[0], snap.fan_rpms[1]);
        fan_str = tmp_buf;
    } else if (snap.fan_rpm) {
        std::snprintf(tmp_buf, sizeof(tmp_buf), "%u RPM", *snap.fan_rpm);
        fan_str = tmp_buf;
    }

    std::string pwr_str = snap.on_battery ? "Battery" : "AC";
    if (snap.batt_capacity_pct) {
        std::snprintf(tmp_buf, sizeof(tmp_buf), " · %u%%", *snap.batt_capacity_pct);
        pwr_str += tmp_buf;
    }
    if (snap.batt_status_str && !snap.batt_status_str->empty()) {
        pwr_str += " (";
        pwr_str += *snap.batt_status_str;
        if (snap.batt_watts && *snap.batt_watts > 0.05f) {
            std::snprintf(tmp_buf, sizeof(tmp_buf), " · %.1fW", *snap.batt_watts);
            pwr_str += tmp_buf;
        }
        pwr_str += ')';
    } else if (snap.batt_watts && *snap.batt_watts > 0.05f) {
        std::snprintf(tmp_buf, sizeof(tmp_buf), " · %.1fW", *snap.batt_watts);
        pwr_str += tmp_buf;
    }
    if (snap.platform_profile && !snap.platform_profile->empty()) {
        std::string prof = *snap.platform_profile;
        if (!prof.empty()) prof[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(prof[0])));
        pwr_str += " · ";
        pwr_str += prof;
    }

    std::string dgpu_str = snap.dgpu_state.value_or("n/a");
    if (dgpu_str == "suspended") dgpu_str = "suspended (D3cold)";

    auto* active = activeTabEntry();
    std::string cur_origin = active ? explorer::vault::AesGcmPasswordVault::normalizeOrigin(active->url) : "";
    std::string cur_title = (active && active->title != "New Tab") ? active->title : "";
    int zoom_pct = static_cast<int>(std::lround((active ? active->zoom_factor : cfg_.default_zoom) * 100.0));

    bool adblock_on = services_.shield ? services_.shield->isEnabled() : false;
    uint64_t blocked = services_.shield ? services_.shield->blockedCount() : 0;
    size_t rules = services_.shield ? services_.shield->ruleCount() : 0;
    SitePermissions sp = perms_store_.getForOrigin(cur_origin.empty() ? "*" : cur_origin);

    std::string payload;
    payload.reserve(1536 + downloads_.size() * 128);
    payload += "window.__updateHud({\"darkTheme\":";
    payload += (isEffectiveDarkTheme() ? "true" : "false");
    payload += ",\"themeMode\":\"";
    appendJsonEscaped(payload, prefs_.theme_mode);
    payload += "\",\"themeLabel\":\"";
    appendJsonEscaped(payload, formatThemeModeLabel());
    payload += "\",\"saveCookies\":";
    payload += (prefs_.save_cookies ? "true" : "false");
    {
        char perm_buf[352];
        std::snprintf(
            perm_buf, sizeof(perm_buf),
            ",\"sitePerms\":{\"mic\":%s,\"camera\":%s,\"location\":%s,\"notifications\":%s,"
            "\"clipboard\":%s,\"screen\":%s,\"storage\":%s,\"sound\":%s,\"popups\":%s},"
            "\"adblockOn\":%s,\"autohide\":%s,\"batteryMode\":%s,"
            "\"zoomPct\":%d,\"rules\":%zu,\"blocked\":%llu,\"cpu\":\"",
            sp.microphone ? "true" : "false",
            sp.camera ? "true" : "false",
            sp.location ? "true" : "false",
            sp.notifications ? "true" : "false",
            sp.clipboard ? "true" : "false",
            sp.screen_capture ? "true" : "false",
            sp.storage ? "true" : "false",
            sp.sound ? "true" : "false",
            sp.popups ? "true" : "false",
            adblock_on ? "true" : "false",
            prefs_.autohide_topbar ? "true" : "false",
            power_policy_.isBatteryMode() ? "true" : "false",
            zoom_pct,
            rules,
            static_cast<unsigned long long>(blocked));
        payload += perm_buf;
    }
    appendJsonEscaped(payload, cpu_str);
    payload += "\",\"igpu\":\"";
    appendJsonEscaped(payload, igpu_str.empty() ? "Idle" : igpu_str);
    payload += "\",\"va\":\"";
    appendJsonEscaped(payload, services_.hw.va_caps.summary());
    payload += "\",\"dgpu\":\"";
    appendJsonEscaped(payload, dgpu_str);
    payload += "\",\"fan\":\"";
    appendJsonEscaped(payload, fan_str.empty() ? "0 RPM" : fan_str);
    payload += "\",\"power\":\"";
    appendJsonEscaped(payload, pwr_str);
    payload += "\",\"currentOrigin\":\"";
    appendJsonEscaped(payload, cur_origin);
    payload += "\",\"currentTitle\":\"";
    appendJsonEscaped(payload, cur_title);
    payload += "\",\"statusMsg\":\"";
    appendJsonEscaped(payload, status_msg_);
    payload += "\",\"pendingOrigin\":\"";
    appendJsonEscaped(payload, pending_login_ ? pending_login_->origin : "");
    payload += "\",\"pendingUser\":\"";
    appendJsonEscaped(payload, pending_login_ ? pending_login_->username : "");
    payload += "\",\"creds\":[";

    if (services_.vault) {
        auto all = services_.vault->listMetadata();
        for (size_t i = 0; i < all.size(); ++i) {
            if (i > 0) payload.push_back(',');
            // Never copy or send plaintext passwords to the HUD DOM!
            payload += "{\"origin\":\"";
            appendJsonEscaped(payload, all[i].origin);
            payload += "\",\"username\":\"";
            appendJsonEscaped(payload, all[i].username);
            payload += "\"}";
        }
    }
    payload += "],\"downloads\":[";
    for (size_t i = 0; i < downloads_.size(); ++i) {
        if (i > 0) payload.push_back(',');
        std::snprintf(tmp_buf, sizeof(tmp_buf), "{\"id\":%u,\"name\":\"", downloads_[i].id);
        payload += tmp_buf;
        appendJsonEscaped(payload, downloads_[i].filename);
        payload += "\",\"path\":\"";
        appendJsonEscaped(payload, downloads_[i].full_path);
        std::snprintf(tmp_buf, sizeof(tmp_buf), "\",\"percent\":%d,\"inProgress\":%s,\"complete\":%s}",
                      downloads_[i].percent,
                      downloads_[i].in_progress ? "true" : "false",
                      downloads_[i].is_complete ? "true" : "false");
        payload += tmp_buf;
    }
    payload += "],\"webapps\":[";
    if (services_.webapp_installer) {
        if (!webapps_cache_valid_) {
            cached_webapps_ = services_.webapp_installer->listInstalled();
            webapps_cache_valid_ = true;
        }
        for (size_t i = 0; i < cached_webapps_.size(); ++i) {
            if (i > 0) payload.push_back(',');
            payload += "{\"id\":\"";
            appendJsonEscaped(payload, cached_webapps_[i].app_id);
            payload += "\",\"name\":\"";
            appendJsonEscaped(payload, cached_webapps_[i].name);
            payload += "\",\"url\":\"";
            appendJsonEscaped(payload, cached_webapps_[i].url);
            payload += "\"}";
        }
    }
    payload += "]});";
    if (payload == last_hud_sig_) return;  // Zero redundant HUD IPC when state is unchanged!
    last_hud_sig_ = std::move(payload);
    hud_view_->GetBrowser()->GetMainFrame()->ExecuteJavaScript(last_hud_sig_, "explorer://hud", 0);
}

void BrowserWindow::onChromeCommand(const std::string& cmd, const std::string& arg) {
    CEF_REQUIRE_UI_THREAD();
    auto* t = activeTabEntry();
    CefRefPtr<CefBrowser> b = (t && t->view) ? t->view->GetBrowser() : nullptr;

    if (cmd == "back" && b && b->CanGoBack()) {
        setHudVisible(false);
        b->GoBack();
    } else if (cmd == "forward" && b && b->CanGoForward()) {
        setHudVisible(false);
        b->GoForward();
    } else if (cmd == "reload_or_stop" && b) {
        setHudVisible(false);
        if (t->loading) b->StopLoad();
        else b->Reload();
    } else if (cmd == "new_tab") {
        setHudVisible(false);
        scroll_hidden_ = false;
        openNewTab(startPageDataUrl(), true);
        if (chrome_view_ && chrome_view_->GetBrowser()) {
            chrome_view_->RequestFocus();
            chrome_view_->GetBrowser()->GetMainFrame()->ExecuteJavaScript("window.__focusOmnibar()", "", 0);
        }
    } else if (cmd == "navigate" && b) {
        setHudVisible(false);
        scroll_hidden_ = false;
        updateChromeLayout();
        std::string target = explorer::policy::normalizeOmnibarInput(arg);
        if (target == explorer::policy::kHomeUrl) target = startPageDataUrl();
        b->GetMainFrame()->LoadURL(target);
        if (t && t->view) t->view->RequestFocus();
    } else if (cmd == "focus_content") {
        setHudVisible(false);
        if (t && t->view) t->view->RequestFocus();
    } else if (cmd == "activate_tab") {
        try { activateTab(std::stoull(arg)); } catch (...) {}
    } else if (cmd == "close_tab") {
        try { closeTab(std::stoull(arg)); } catch (...) {}
    } else if (cmd == "open_blocked_popup" && t) {
        std::string url = t->last_blocked_popup_url;
        t->blocked_popup_count = 0;
        t->last_blocked_popup_url.clear();
        pushChromeState();
        if (url.rfind("https://", 0) == 0 || url.rfind("http://", 0) == 0) {
            openNewTab(url, true, t->id);
        } else {
            setHudVisible(true, "apps");
        }
    } else if (cmd == "open_panel") {
        status_msg_.clear();
        std::string target_tab = arg.empty() ? "power" : arg;
        if (hud_visible_ && (arg.empty() || active_hud_tab_ == target_tab)) {
            setHudVisible(false);
        } else {
            setHudVisible(true, target_tab);
        }
    } else if (cmd == "hud_tab_select") {
        status_msg_.clear();
        if (!arg.empty()) active_hud_tab_ = arg;
    } else if (cmd == "zoom_in") {
        onTabShortcut(explorer::engine::ShortcutAction::ZoomIn);
        if (!hud_visible_ && t && t->view) t->view->RequestFocus();
    } else if (cmd == "zoom_out") {
        onTabShortcut(explorer::engine::ShortcutAction::ZoomOut);
        if (!hud_visible_ && t && t->view) t->view->RequestFocus();
    } else if (cmd == "zoom_reset") {
        onTabShortcut(explorer::engine::ShortcutAction::ZoomReset);
        if (!hud_visible_ && t && t->view) t->view->RequestFocus();
    } else if (cmd == "close_hud") {
        setHudVisible(false);
    } else if (cmd == "toggle_adblock" && services_.shield) {
        prefs_.adblock_enabled = !services_.shield->isEnabled();
        services_.shield->setEnabled(prefs_.adblock_enabled);
        prefs_store_.save(prefs_);
        pushChromeState();
        setStatusBanner(prefs_.adblock_enabled ? "Brave Shield enabled" : "Brave Shield paused");
    } else if (cmd == "update_filters" && services_.shield) {
        setStatusBanner("Downloading EasyList & EasyPrivacy...");
        auto tok = life_token_;
        services_.shield->updateFilterListsAsync([this, tok](bool ok, size_t total) {
            if (tok->load()) {
                CefPostTask(TID_UI, new GuardedUiTask(tok, [this, ok, total]() {
                    onFilterUpdateFinished(ok, total);
                }));
            }
        });
    } else if (cmd == "toggle_autohide") {
        prefs_.autohide_topbar = !prefs_.autohide_topbar;
        if (!prefs_.autohide_topbar) scroll_hidden_ = false;
        prefs_store_.save(prefs_);
        broadcastAutohideConfig();
        updateChromeLayout();
        setStatusBanner(prefs_.autohide_topbar ? "Auto-hide top bar on scroll enabled"
                                               : "Top bar pinned visible");
    } else if (cmd == "cycle_theme" || cmd == "set_theme") {
        if (cmd == "set_theme" && (arg == "system" || arg == "dark" || arg == "light")) {
            prefs_.theme_mode = arg;
        } else {
            if (prefs_.theme_mode == "system") prefs_.theme_mode = "dark";
            else if (prefs_.theme_mode == "dark") prefs_.theme_mode = "light";
            else prefs_.theme_mode = "system";
        }
        prefs_store_.save(prefs_);
        syncColorScheme();
        pushChromeState();
        setStatusBanner("Theme set to " + formatThemeModeLabel());
    } else if (cmd == "toggle_perm") {
        std::string cur_origin = (t && !t->url.empty())
                                     ? explorer::vault::AesGcmPasswordVault::normalizeOrigin(t->url)
                                     : "";
        std::string target_key = cur_origin.empty() ? "*" : cur_origin;
        bool allowed = perms_store_.togglePermission(target_key, arg);
        synced_cef_perms_.erase(target_key);
        syncCefContentSettingsForOrigin(target_key);
        if (arg == "sound" && b && b->GetHost()) {
            b->GetHost()->SetAudioMuted(!allowed);
        }
        if ((arg == "microphone" || arg == "mic") && !allowed && t) {
            t->mic_active = false;
        }
        if (arg == "camera" && !allowed && t) {
            t->cam_active = false;
        }
        pushChromeState();
        setStatusBanner(std::string(allowed ? "Allowed " : "Blocked ") + arg +
                        " for " + (cur_origin.empty() ? "all sites" : cur_origin));
    } else if (cmd == "reset_site_perms") {
        std::string cur_origin = (t && !t->url.empty())
                                     ? explorer::vault::AesGcmPasswordVault::normalizeOrigin(t->url)
                                     : "";
        std::string target_key = cur_origin.empty() ? "*" : cur_origin;
        perms_store_.resetForOrigin(target_key);
        synced_cef_perms_.erase(target_key);
        syncCefContentSettingsForOrigin(target_key);
        if (b && b->GetHost()) b->GetHost()->SetAudioMuted(false);
        pushChromeState();
        setStatusBanner("Reset permissions to default for " +
                        (cur_origin.empty() ? "all sites" : cur_origin));
    } else if (cmd == "toggle_cookies") {
        prefs_.save_cookies = !prefs_.save_cookies;
        prefs_store_.save(prefs_);
        setStatusBanner(prefs_.save_cookies ? "Persistent cookies & sign-ins enabled"
                                            : "Session-only cookies enabled");
    } else if (cmd == "open_devtools") {
        setHudVisible(false);
        onTabShortcut(explorer::engine::ShortcutAction::ToggleDevTools);
    } else if (cmd == "vault_save" && services_.vault) {
        std::string o = extractJsonField(arg, "origin");
        std::string u = extractJsonField(arg, "username");
        std::string p = extractJsonField(arg, "password");
        bool saved = services_.vault->saveOrUpdate(o, u, p);
        cleanseSecret(p);
        if (saved) {
            invalidateSiteCredsCache();
            pushChromeState();
            setStatusBanner("Encrypted & saved credential for " + u);
        }
    } else if (cmd == "vault_accept_pending" && services_.vault && pending_login_) {
        if (services_.vault->saveOrUpdate(pending_login_->origin,
                                          pending_login_->username,
                                          pending_login_->password)) {
            std::string u = pending_login_->username;
            cleanseSecret(pending_login_->password);
            pending_login_.reset();
            invalidateSiteCredsCache();
            pushChromeState();
            setStatusBanner("Saved encrypted login for " + u);
        }
    } else if (cmd == "vault_dismiss_pending") {
        if (pending_login_) {
            cleanseSecret(pending_login_->password);
            pending_login_.reset();
        }
        pushChromeState();
        pushHudState(last_snap_);
    } else if (cmd == "vault_delete" && services_.vault) {
        std::string o = extractJsonField(arg, "origin");
        std::string u = extractJsonField(arg, "username");
        if (services_.vault->remove(o, u)) {
            invalidateSiteCredsCache();
            pushChromeState();
            setStatusBanner("Deleted saved login for " + u);
        }
    } else if (cmd == "vault_reveal" && services_.vault) {
        std::string o = extractJsonField(arg, "origin");
        std::string u = extractJsonField(arg, "username");
        std::string auth_pw = extractJsonField(arg, "authPassword");
        if (o.empty() || u.empty() || auth_pw.empty()) {
            cleanseSecret(auth_pw);
            return;
        }
        auto tok = life_token_;
        setStatusBanner("Verifying Linux login / root password...");
        CefPostTask(TID_FILE_USER_VISIBLE, new GuardedUiTask(tok, [this, tok, o, u, auth_pw = std::move(auth_pw)]() mutable {
            bool ok = verifyLinuxSystemPassword(auth_pw);
            cleanseSecret(auth_pw);
            if (tok->load()) {
                CefPostTask(TID_UI, new GuardedUiTask(tok, [this, ok, o, u]() {
                    onVaultRevealAuthFinished(ok, o, u);
                }));
            }
        }));
    } else if (cmd == "vault_fill" && services_.vault && b && b->GetMainFrame()) {
        std::string o = extractJsonField(arg, "origin");
        std::string u = extractJsonField(arg, "username");
        // Security: verify the live active frame's origin EXACTLY matches the credential's origin
        // and is HTTPS (or exact localhost/127.0.0.1) to prevent cross-origin credential exfiltration!
        std::string live_url = b->GetMainFrame()->GetURL().ToString();
        std::string live_origin = explorer::vault::AesGcmPasswordVault::normalizeOrigin(live_url);
        std::string req_origin = explorer::vault::AesGcmPasswordVault::normalizeOrigin(o);
        bool secure_origin = explorer::policy::isSecureWebOrigin(live_origin);
        if (!secure_origin || live_origin.empty() || live_origin != req_origin) {
            setStatusBanner("Blocked autofill: origin mismatch or insecure page");
            return;
        }
        for (const auto& c : services_.vault->findForOrigin(live_origin)) {
            if (c.username == u) {
                std::string fill_js =
                    "(() => {"
                    " const pw = document.querySelector('input[type=\"password\"]:not([disabled])');"
                    " const root = (pw && pw.form) ? pw.form : document;"
                    " const usr = root.querySelector('input[autocomplete=\"username\"], input[type=\"email\"], input[type=\"text\"][name*=\"user\" i], input[type=\"text\"][name*=\"login\" i], input[type=\"text\"][name*=\"email\" i], input[type=\"text\"][name*=\"id\" i], input[type=\"text\"][id*=\"user\" i], input[type=\"text\"][id*=\"login\" i], input[type=\"text\"]:not([disabled])');"
                    " const setVal = (el, val) => { if (!el) return; el.focus(); const setter = Object.getOwnPropertyDescriptor(HTMLInputElement.prototype, 'value').set; setter.call(el, val); el.dispatchEvent(new Event('input', {bubbles:true})); el.dispatchEvent(new Event('change', {bubbles:true})); };"
                    " setVal(usr, \"" + jsonEscape(c.username) + "\");"
                    " setVal(pw, \"" + jsonEscape(c.password) + "\");"
                    "})();";
                b->GetMainFrame()->ExecuteJavaScript(fill_js, "explorer://vault-fill", 0);
                setHudVisible(false);
                break;
            }
        }
    } else if (cmd == "dl_cancel") {
        try {
            uint32_t did = static_cast<uint32_t>(std::stoul(arg));
            for (auto& tab : tabs_) {
                if (tab.client) tab.client->cancelDownload(did);
            }
        } catch (...) {}
    } else if (cmd == "dl_open") {
        // Security: only open paths belonging to verified completed downloads from this session.
        for (const auto& d : downloads_) {
            if (d.is_complete && !d.full_path.empty() && d.full_path == arg) {
                spawnDetachedXdgOpen(d.full_path);
                break;
            }
        }
    } else if (cmd == "dl_open_dir") {
        const char* dl = std::getenv("XDG_DOWNLOAD_DIR");
        const char* home = std::getenv("HOME");
        std::string dir = (dl && dl[0]) ? std::string(dl)
                                        : (home ? (std::string(home) + "/Downloads") : "/tmp");
        spawnDetachedXdgOpen(dir);
    } else if (cmd == "dl_clear") {
        downloads_.erase(std::remove_if(downloads_.begin(), downloads_.end(),
                                        [](const auto& d) { return !d.in_progress; }),
                         downloads_.end());
        pushHudState(last_snap_);
    } else if (cmd == "webapp_install" && services_.webapp_installer && t) {
        if (t->url.rfind("http://", 0) == 0 || t->url.rfind("https://", 0) == 0) {
            std::string name = arg.empty() ? t->title : arg;
            std::string url = t->url;
            std::string fav = t->favicon;
            if (fav.empty()) {
                std::string orig = explorer::vault::AesGcmPasswordVault::normalizeOrigin(url);
                if (!orig.empty()) fav = orig + "/favicon.ico";
            }
            auto installer = services_.webapp_installer;
            auto tok = life_token_;
            setStatusBanner("Installing Web App: " + name + "...");
            CefPostTask(TID_FILE_USER_VISIBLE, new GuardedUiTask(tok, [this, tok, installer, name, url, fav]() {
                auto installed = installer->install(name, url, fav);
                bool ok = !installed.app_id.empty();
                std::string final_name = ok ? installed.name : name;
                if (tok->load()) {
                    CefPostTask(TID_UI, new GuardedUiTask(tok, [this, ok, final_name]() {
                        onWebAppInstallFinished(ok, final_name);
                    }));
                }
            }));
        } else {
            setStatusBanner("Open an http/https website first to install as App");
        }
    } else if (cmd == "webapp_launch" && services_.webapp_installer) {
        if (!webapps_cache_valid_) {
            cached_webapps_ = services_.webapp_installer->listInstalled();
            webapps_cache_valid_ = true;
        }
        for (const auto& a : cached_webapps_) {
            if (a.app_id == arg) {
                services_.webapp_installer->launch(a);
                setHudVisible(false);
                break;
            }
        }
    } else if (cmd == "webapp_uninstall" && services_.webapp_installer) {
        if (services_.webapp_installer->uninstall(arg)) {
            webapps_cache_valid_ = false;
            setStatusBanner("Uninstalled Web App");
        }
    } else if (cmd == "clear_site_data" && t && b) {
        if (auto cm = CefCookieManager::GetGlobalManager(nullptr)) {
            cm->DeleteCookies(t->url, "", nullptr);
        }
        b->GetMainFrame()->ExecuteJavaScript(
            "(() => {"
            " try { localStorage.clear(); } catch (e) {}"
            " try { sessionStorage.clear(); } catch (e) {}"
            " try { if (window.indexedDB && indexedDB.databases) { indexedDB.databases().then(dbs => dbs.forEach(d => { if (d && d.name) indexedDB.deleteDatabase(d.name); })); } } catch (e) {}"
            " try { if (window.caches && caches.keys) { caches.keys().then(ks => ks.forEach(k => caches.delete(k))); } } catch (e) {}"
            " try { if (navigator.serviceWorker && navigator.serviceWorker.getRegistrations) { navigator.serviceWorker.getRegistrations().then(rs => rs.forEach(r => r.unregister())); } } catch (e) {}"
            "})();",
            "explorer://clear-site-data", 0);
        setStatusBanner("Cleared cookies, LocalStorage, IndexedDB & CacheStorage for current site");
    } else if (cmd == "clear_http_cache") {
        if (auto ctx = CefRequestContext::GetGlobalContext()) {
            ctx->ClearHttpCache(new NoopCompletionCallback());
        }
        setStatusBanner("Cleared HTTP disk & memory cache");
    } else if (cmd == "clear_all_data") {
        if (auto cm = CefCookieManager::GetGlobalManager(nullptr)) {
            cm->DeleteCookies("", "", nullptr);
        }
        if (auto ctx = CefRequestContext::GetGlobalContext()) {
            ctx->ClearHttpCache(new NoopCompletionCallback());
            ctx->ClearHttpAuthCredentials(new NoopCompletionCallback());
        }
        for (auto& tab : tabs_) {
            if (tab.view && tab.view->GetBrowser() && tab.view->GetBrowser()->GetMainFrame()) {
                tab.view->GetBrowser()->GetMainFrame()->ExecuteJavaScript(
                    "(() => {"
                    " try { localStorage.clear(); } catch (e) {}"
                    " try { sessionStorage.clear(); } catch (e) {}"
                    " try { if (window.indexedDB && indexedDB.databases) { indexedDB.databases().then(dbs => dbs.forEach(d => { if (d && d.name) indexedDB.deleteDatabase(d.name); })); } } catch (e) {}"
                    " try { if (window.caches && caches.keys) { caches.keys().then(ks => ks.forEach(k => caches.delete(k))); } } catch (e) {}"
                    " try { if (navigator.serviceWorker && navigator.serviceWorker.getRegistrations) { navigator.serviceWorker.getRegistrations().then(rs => rs.forEach(r => r.unregister())); } } catch (e) {}"
                    "})();",
                    "explorer://clear-all-data", 0);
            }
        }
        setStatusBanner("Cleared all cookies, HTTP cache & site storage");
    } else if (cmd == "find_input" && b) {
        last_find_query_ = arg;
        if (arg.empty()) b->GetHost()->StopFinding(true);
        else b->GetHost()->Find(arg, true, false, false);
    } else if (cmd == "find_next" && b) {
        if (!arg.empty()) last_find_query_ = arg;
        if (last_find_query_.empty()) b->GetHost()->StopFinding(true);
        else b->GetHost()->Find(last_find_query_, true, false, true);
    } else if (cmd == "find_prev" && b) {
        if (!arg.empty()) last_find_query_ = arg;
        if (!last_find_query_.empty()) b->GetHost()->Find(last_find_query_, false, false, true);
    } else if (cmd == "find_close") {
        setFindBarVisible(false);
    } else if (cmd == "win_min" && window_) {
        window_->Minimize();
    } else if (cmd == "win_max" && window_) {
        if (window_->IsMaximized()) window_->Restore();
        else window_->Maximize();
    } else if (cmd == "win_full" && window_) {
        bool next_full = !window_->IsFullscreen();
        if (!next_full) {
            html_fullscreen_ = false;
            window_fullscreen_before_html_ = false;
        }
        requestWindowFullscreen(next_full);
        updateModuleSleepState();
    } else if (cmd == "win_close" && window_) {
        window_->Close();
    }
}

void BrowserWindow::onFilterUpdateFinished(bool ok, size_t total_rules) {
    CEF_REQUIRE_UI_THREAD();
    if (!life_token_->load()) return;
    setStatusBanner(ok ? ("Updated Brave Shield: " + std::to_string(total_rules) + " rules active")
                       : "Filter update failed (kept existing rules)");
}

void BrowserWindow::onWebAppInstallFinished(bool ok, std::string app_name) {
    CEF_REQUIRE_UI_THREAD();
    if (!life_token_->load()) return;
    if (ok) webapps_cache_valid_ = false;
    setStatusBanner(ok ? ("Installed app: " + app_name) : "Web App install failed");
}

void BrowserWindow::onVaultRevealAuthFinished(bool ok, std::string origin, std::string username) {
    CEF_REQUIRE_UI_THREAD();
    if (!life_token_->load() || !hud_ready_ || !hud_view_ || !hud_view_->GetBrowser()) return;
    std::string norm = explorer::vault::AesGcmPasswordVault::normalizeOrigin(origin);
    std::string found_pw;
    bool found = false;
    if (ok && services_.vault && !norm.empty()) {
        for (const auto& c : services_.vault->findForOrigin(norm)) {
            if (c.username == username) {
                found_pw = c.password;
                found = true;
                break;
            }
        }
    }
    std::string msg = (ok && found)
                          ? ("Verified — password revealed for " + username + " (auto-hides in 30s)")
                          : "Authentication failed: invalid Linux login / root password";
    status_msg_ = msg;
    std::ostringstream js;
    js << "if(typeof window.__onVaultRevealResult==='function')window.__onVaultRevealResult("
       << ((ok && found) ? "true" : "false") << ",\""
       << jsonEscape(norm) << "\",\""
       << jsonEscape(username) << "\",\""
       << jsonEscape(found_pw) << "\",\""
       << jsonEscape(msg) << "\");";
    cleanseSecret(found_pw);
    hud_view_->GetBrowser()->GetMainFrame()->ExecuteJavaScript(js.str(), "explorer://hud-vault-reveal", 0);
}

void BrowserWindow::onChromeDraggableRegionsChanged(const std::vector<CefDraggableRegion>& regions) {
    CEF_REQUIRE_UI_THREAD();
    if (window_) window_->SetDraggableRegions(regions);
}

void BrowserWindow::onChromeReady(bool is_hud) {
    CEF_REQUIRE_UI_THREAD();
    if (is_hud) {
        hud_ready_ = true;
        pushHudState(last_snap_);
        requestTelemetrySampleAsync(true, false);
        if (!pending_hud_tab_.empty() && hud_view_ && hud_view_->GetBrowser()) {
            hud_view_->GetBrowser()->GetMainFrame()->ExecuteJavaScript(
                "window.__selectTab('" + jsonEscape(pending_hud_tab_) + "');", "explorer://hud", 0);
            pending_hud_tab_.clear();
        }
    } else {
        chrome_ready_ = true;
        pushChromeState();
    }
}

void BrowserWindow::onChromeShortcut(explorer::engine::ShortcutAction action) {
    onTabShortcut(action);
}

void BrowserWindow::onChromeBrowserCreated(bool /*is_hud*/) {
    CEF_REQUIRE_UI_THREAD();
}

void BrowserWindow::onChromeBrowserClosed(bool is_hud) {
    CEF_REQUIRE_UI_THREAD();
    if (is_hud) hud_ready_ = false;
    else chrome_ready_ = false;
    checkFinishShutdown();
}

void BrowserWindow::onTabCreated(uint64_t tab_id) {
    CEF_REQUIRE_UI_THREAD();
    if (tab_id != active_tab_id_) {
        if (auto* t = findTab(tab_id); t && t->view && t->view->GetBrowser() && t->view->GetBrowser()->GetHost()) {
            // Immediately mark background tabs (e.g. opened via Ctrl+Click) as hidden so Chromium
            // skips compositor tile rasterization until the user actually switches to them.
            t->view->GetBrowser()->GetHost()->WasHidden(true);
        }
    }
}

uint32_t BrowserWindow::onTabMediaPermissionRequested(uint64_t tab_id,
                                                      const std::string& requesting_origin,
                                                      uint32_t requested_permissions) {
    CEF_REQUIRE_UI_THREAD();
    std::string norm = explorer::vault::AesGcmPasswordVault::normalizeOrigin(requesting_origin);
    SitePermissions perms = perms_store_.getForOrigin(norm.empty() ? "*" : norm);

    const bool want_mic = (requested_permissions & CEF_MEDIA_PERMISSION_DEVICE_AUDIO_CAPTURE) != 0;
    const bool want_cam = (requested_permissions & CEF_MEDIA_PERMISSION_DEVICE_VIDEO_CAPTURE) != 0;
    const bool want_screen = (requested_permissions &
                              (CEF_MEDIA_PERMISSION_DESKTOP_AUDIO_CAPTURE |
                               CEF_MEDIA_PERMISSION_DESKTOP_VIDEO_CAPTURE)) != 0;

    if ((want_mic && !perms.microphone) ||
        (want_cam && !perms.camera) ||
        (want_screen && !perms.screen_capture)) {
        return CEF_MEDIA_PERMISSION_NONE;
    }

    if (auto* t = findTab(tab_id)) {
        if (want_mic) t->mic_active = true;
        if (want_cam) t->cam_active = true;
        if (tab_id == active_tab_id_) pushChromeState();
    }
    return requested_permissions;
}

bool BrowserWindow::onTabPermissionPromptRequested(uint64_t tab_id,
                                                   const std::string& requesting_origin,
                                                   uint32_t requested_permissions) {
    CEF_REQUIRE_UI_THREAD();
    std::string norm = explorer::vault::AesGcmPasswordVault::normalizeOrigin(requesting_origin);
    SitePermissions perms = perms_store_.getForOrigin(norm.empty() ? "*" : norm);

    if ((requested_permissions & CEF_PERMISSION_TYPE_MIC_STREAM) && !perms.microphone) return false;
    if ((requested_permissions & (CEF_PERMISSION_TYPE_CAMERA_STREAM | CEF_PERMISSION_TYPE_CAMERA_PAN_TILT_ZOOM)) &&
        !perms.camera) {
        return false;
    }
    if ((requested_permissions & CEF_PERMISSION_TYPE_GEOLOCATION) && !perms.location) return false;
    if ((requested_permissions & CEF_PERMISSION_TYPE_NOTIFICATIONS) && !perms.notifications) return false;
    if ((requested_permissions & CEF_PERMISSION_TYPE_CLIPBOARD) && !perms.clipboard) return false;
    if ((requested_permissions & (CEF_PERMISSION_TYPE_CAPTURED_SURFACE_CONTROL | CEF_PERMISSION_TYPE_WINDOW_MANAGEMENT)) &&
        !perms.screen_capture) {
        return false;
    }
    if ((requested_permissions & (CEF_PERMISSION_TYPE_STORAGE_ACCESS |
                                  CEF_PERMISSION_TYPE_TOP_LEVEL_STORAGE_ACCESS |
                                  CEF_PERMISSION_TYPE_DISK_QUOTA |
                                  CEF_PERMISSION_TYPE_FILE_SYSTEM_ACCESS)) &&
        !perms.storage) {
        return false;
    }

    if (auto* t = findTab(tab_id)) {
        bool changed = false;
        if ((requested_permissions & CEF_PERMISSION_TYPE_MIC_STREAM) && !t->mic_active) {
            t->mic_active = true;
            changed = true;
        }
        if ((requested_permissions & CEF_PERMISSION_TYPE_CAMERA_STREAM) && !t->cam_active) {
            t->cam_active = true;
            changed = true;
        }
        if (changed && tab_id == active_tab_id_) pushChromeState();
    }
    return true;
}

void BrowserWindow::onTabAddressChanged(uint64_t tab_id, const std::string& url) {
    CEF_REQUIRE_UI_THREAD();
    if (auto* t = findTab(tab_id)) {
        std::string prev_url = t->url;
        std::string prev_origin = explorer::vault::AesGcmPasswordVault::normalizeOrigin(prev_url);
        std::string next_origin = explorer::vault::AesGcmPasswordVault::normalizeOrigin(url);
        const bool origin_changed = (prev_origin != next_origin);
        if (!next_origin.empty()) {
            syncCefContentSettingsForOrigin(next_origin);
            if (origin_changed || prev_url.empty()) {
                SitePermissions sp = perms_store_.getForOrigin(next_origin);
                if (t->view && t->view->GetBrowser() && t->view->GetBrowser()->GetHost()) {
                    t->view->GetBrowser()->GetHost()->SetAudioMuted(!sp.sound);
                }
            }
        }
        if (prev_url == url) return;
        // Detect same-path SPA hash/query updates (e.g. history.replaceState while scrolling)
        // so we do NOT snap an auto-hidden top bar back and resize the viewport mid-scroll!
        auto stripQueryHash = [](std::string_view u) -> std::string_view {
            auto p = u.find_first_of("?#");
            return (p == std::string_view::npos) ? u : u.substr(0, p);
        };
        const bool path_changed = origin_changed || (stripQueryHash(prev_url) != stripQueryHash(url));
        t->url = url;
        if (origin_changed) {
            t->mic_active = false;
            t->cam_active = false;
            t->blocked_popup_count = 0;
            t->last_blocked_popup_url.clear();
        }
        if (tab_id == active_tab_id_) {
            if (path_changed && scroll_hidden_) {
                scroll_hidden_ = false;
                updateChromeLayout();
            }
            pushChromeState();
            if (hud_visible_) pushHudState(last_snap_);
        }
        scheduleSessionSave();
    }
}

void BrowserWindow::onTabTitleChanged(uint64_t tab_id, const std::string& title) {
    CEF_REQUIRE_UI_THREAD();
    if (auto* t = findTab(tab_id)) {
        std::string clean = title.empty() ? "New Tab" : title;
        if (t->title == clean) return;
        t->title = std::move(clean);
        pushChromeState();
        if (hud_visible_ && tab_id == active_tab_id_) pushHudState(last_snap_);
    }
}

void BrowserWindow::onTabFaviconChanged(uint64_t tab_id, const std::string& favicon_url) {
    CEF_REQUIRE_UI_THREAD();
    if (auto* t = findTab(tab_id)) {
        if (t->favicon == favicon_url) return;
        t->favicon = favicon_url;
        if (tabs_.size() > 1) pushChromeState();
    }
}

void BrowserWindow::onTabProgressChanged(uint64_t tab_id, double progress) {
    CEF_REQUIRE_UI_THREAD();
    if (auto* t = findTab(tab_id)) {
        t->progress = progress;
        if (tab_id == active_tab_id_) pushChromeProgress(t->loading, progress);
    }
}

void BrowserWindow::onTabLoadingChanged(uint64_t tab_id, bool is_loading, bool can_back, bool can_fwd) {
    CEF_REQUIRE_UI_THREAD();
    if (auto* t = findTab(tab_id)) {
        t->loading = is_loading;
        t->can_back = can_back;
        t->can_fwd = can_fwd;
        if (!is_loading) {
            t->progress = 1.0;
            if (prefs_.autohide_topbar && t->view && t->view->GetBrowser() &&
                t->view->GetBrowser()->GetMainFrame()) {
                auto msg = CefProcessMessage::Create("explorer.autohide-config");
                msg->GetArgumentList()->SetBool(0, true);
                t->view->GetBrowser()->GetMainFrame()->SendProcessMessage(PID_RENDERER, msg);
            }
        }
        if (tab_id == active_tab_id_) pushChromeState();
    }
}

void BrowserWindow::onTabFullscreenChanged(uint64_t tab_id, bool fullscreen) {
    CEF_REQUIRE_UI_THREAD();
    if (tab_id != active_tab_id_) return;
    if (fullscreen) {
        if (!html_fullscreen_) {
            window_fullscreen_before_html_ = (window_ && window_->IsFullscreen());
        }
        html_fullscreen_ = true;
        setHudVisible(false);
        find_visible_ = false;
        if (window_fullscreen_before_html_) {
            updateChromeLayout();
        } else {
            requestWindowFullscreen(true);
        }
    } else {
        html_fullscreen_ = false;
        if (window_fullscreen_before_html_) {
            window_fullscreen_before_html_ = false;
            updateChromeLayout();
        } else {
            requestWindowFullscreen(false);
        }
    }
    reconcileRendererPriorities();
    updateModuleSleepState();
}

void BrowserWindow::onTabOpenUrlRequested(uint64_t opener_tab_id,
                                          const std::string& url,
                                          explorer::engine::TabOpenMode mode,
                                          bool user_gesture) {
    CEF_REQUIRE_UI_THREAD();
    // Security: block web-initiated new-tab requests to privileged/dangerous schemes.
    if (url.rfind("https://", 0) != 0 && url.rfind("http://", 0) != 0) {
        return;
    }
    if (!user_gesture && !onTabAllowUnsolicitedPopup(opener_tab_id, url)) {
        return;
    }
    const bool activate = (mode == explorer::engine::TabOpenMode::ForegroundTab);
    openNewTab(url, activate, opener_tab_id);
}

bool BrowserWindow::onTabAllowUnsolicitedPopup(uint64_t opener_tab_id,
                                               const std::string& target_url) {
    CEF_REQUIRE_UI_THREAD();
    auto* t = findTab(opener_tab_id);
    if (!t) t = activeTabEntry();
    std::string orig = t ? explorer::vault::AesGcmPasswordVault::normalizeOrigin(t->url) : "";
    SitePermissions sp = perms_store_.getForOrigin(orig.empty() ? "*" : orig);
    if (sp.popups) {
        return true;
    }
    if (t) {
        ++t->blocked_popup_count;
        if (target_url.rfind("https://", 0) == 0 || target_url.rfind("http://", 0) == 0) {
            t->last_blocked_popup_url = target_url;
        }
        if (t->id == active_tab_id_) {
            pushChromeState();
        }
    }
    setStatusBanner("Blocked auto-popup from " + (orig.empty() ? "current site" : orig));
    return false;
}

void BrowserWindow::onTabCopyTextRequested(const std::string& text) {
    CEF_REQUIRE_UI_THREAD();
    if (text.empty()) return;
    auto tok = life_token_;
    CefPostTask(TID_FILE_USER_VISIBLE,
                new GuardedUiTask(tok, [text]() { copyTextToSystemClipboard(text); }));
}

void BrowserWindow::onTabInspectElementRequested(uint64_t tab_id, int x, int y) {
    CEF_REQUIRE_UI_THREAD();
    auto* t = findTab(tab_id);
    if (!t || !t->view || !t->view->GetBrowser() || !t->view->GetBrowser()->GetHost()) return;
    CefWindowInfo wi;
    CefBrowserSettings bs;
    t->view->GetBrowser()->GetHost()->ShowDevTools(wi, nullptr, bs, CefPoint(x, y));
}

void BrowserWindow::onTabRendererPid(uint64_t tab_id, pid_t pid) {
    CEF_REQUIRE_UI_THREAD();
    throttle_planner_.registerTab(tab_id, pid);
    reconcileRendererPriorities();
}

void BrowserWindow::onTabDownloadUpdated(const explorer::engine::DownloadRecord& record) {
    CEF_REQUIRE_UI_THREAD();
    bool found = false;
    bool state_changed = false;
    bool percent_changed = false;
    for (auto& d : downloads_) {
        if (d.id == record.id) {
            state_changed = (d.in_progress != record.in_progress ||
                             d.is_complete != record.is_complete ||
                             d.is_canceled != record.is_canceled);
            percent_changed = (d.percent != record.percent);
            d = record;
            found = true;
            break;
        }
    }
    if (!found) {
        downloads_.insert(downloads_.begin(), record);
        if (downloads_.size() > 30) downloads_.pop_back();
        state_changed = true;
        percent_changed = true;
    }
    if (state_changed) {
        pushChromeState();
    }
    if (hud_visible_ && (state_changed || percent_changed)) {
        pushHudState(last_snap_);
    }
}

void BrowserWindow::onTabScrollRevealTopBar(uint64_t tab_id, bool reveal) {
    CEF_REQUIRE_UI_THREAD();
    if (!prefs_.autohide_topbar || tab_id != active_tab_id_) return;
    if (hud_visible_ || find_visible_) return;
    bool want_hidden = !reveal;
    if (scroll_hidden_ != want_hidden) {
        scroll_hidden_ = want_hidden;
        updateChromeLayout();
        updateModuleSleepState();
    }
}

void BrowserWindow::onTabMediaStateChanged(uint64_t tab_id, bool playing) {
    CEF_REQUIRE_UI_THREAD();
    if (auto* t = findTab(tab_id)) {
        if (t->playing_media == playing) return;
        t->playing_media = playing;
        reconcileRendererPriorities();
        updateModuleSleepState();
    }
}

void BrowserWindow::onTabFindResult(uint64_t tab_id, int count, int active_ordinal, bool /*final_update*/) {
    CEF_REQUIRE_UI_THREAD();
    if (tab_id != active_tab_id_ || !find_visible_ || !chrome_ready_ || !chrome_view_ ||
        !chrome_view_->GetBrowser() || !chrome_view_->GetBrowser()->GetMainFrame()) {
        return;
    }
    char js[96];
    std::snprintf(js, sizeof(js), "window.__updateFindCount(%d,%d);", count, active_ordinal);
    chrome_view_->GetBrowser()->GetMainFrame()->ExecuteJavaScript(js, "explorer://find-count", 0);
}

void BrowserWindow::onTabLoginSubmitted(const std::string& origin,
                                        const std::string& username,
                                        const std::string& password) {
    CEF_REQUIRE_UI_THREAD();
    std::string norm = explorer::vault::AesGcmPasswordVault::normalizeOrigin(origin);
    if (norm.empty() || username.empty() || password.empty()) return;
    if (pending_login_) {
        cleanseSecret(pending_login_->password);
    }
    pending_login_ = explorer::vault::Credential{norm, username, password};
    pushChromeState();
    if (hud_visible_) pushHudState(last_snap_);
}

void BrowserWindow::onTabShortcut(explorer::engine::ShortcutAction action) {
    CEF_REQUIRE_UI_THREAD();
    using A = explorer::engine::ShortcutAction;
    auto* t = activeTabEntry();
    CefRefPtr<CefBrowser> b = (t && t->view) ? t->view->GetBrowser() : nullptr;

    switch (action) {
        case A::NewTab:
            onChromeCommand("new_tab", "");
            break;
        case A::CloseTab:
            if (t) closeTab(t->id);
            break;
        case A::ReopenClosedTab:
            reopenClosedTab();
            break;
        case A::NextTab:
            cycleTab(+1);
            break;
        case A::PrevTab:
            cycleTab(-1);
            break;
        case A::SelectTab1: activateTabByIndex(0); break;
        case A::SelectTab2: activateTabByIndex(1); break;
        case A::SelectTab3: activateTabByIndex(2); break;
        case A::SelectTab4: activateTabByIndex(3); break;
        case A::SelectTab5: activateTabByIndex(4); break;
        case A::SelectTab6: activateTabByIndex(5); break;
        case A::SelectTab7: activateTabByIndex(6); break;
        case A::SelectTab8: activateTabByIndex(7); break;
        case A::SelectLastTab:
            if (!tabs_.empty()) activateTab(tabs_.back().id);
            break;
        case A::FocusOmnibar:
            wakeSleepingModules(true);
            setHudVisible(false);
            if (chrome_view_ && chrome_view_->GetBrowser()) {
                chrome_view_->RequestFocus();
                chrome_view_->GetBrowser()->GetMainFrame()->ExecuteJavaScript("window.__focusOmnibar()", "", 0);
            }
            break;
        case A::FindInPage:
            wakeSleepingModules(true);
            setFindBarVisible(true);
            break;
        case A::FindNext:
            if (!find_visible_) setFindBarVisible(true);
            else if (b && !last_find_query_.empty()) b->GetHost()->Find(last_find_query_, true, false, true);
            break;
        case A::FindPrev:
            if (!find_visible_) setFindBarVisible(true);
            else if (b && !last_find_query_.empty()) b->GetHost()->Find(last_find_query_, false, false, true);
            break;
        case A::Print:
            if (b && b->GetHost()) b->GetHost()->Print();
            break;
        case A::Reload:
            if (b) b->Reload();
            break;
        case A::HardReload:
            if (b) b->ReloadIgnoreCache();
            break;
        case A::GoBack:
            if (b && b->CanGoBack()) b->GoBack();
            break;
        case A::GoForward:
            if (b && b->CanGoForward()) b->GoForward();
            break;
        case A::GoHome:
            if (b && b->GetMainFrame()) {
                setHudVisible(false);
                b->GetMainFrame()->LoadURL(startPageDataUrl());
            }
            break;
        case A::ZoomIn:
            if (t && b && b->GetHost()) {
                t->zoom_factor = std::clamp(std::round((t->zoom_factor + 0.1) * 100.0) / 100.0, 0.3, 3.0);
                double lvl = explorer::policy::zoomFactorToCefLevel(t->zoom_factor);
                if (t->client) t->client->setZoomLevel(lvl);
                b->GetHost()->SetZoomLevel(lvl);
                pushChromeState();
                if (hud_visible_) pushHudState(last_snap_);
            }
            break;
        case A::ZoomOut:
            if (t && b && b->GetHost()) {
                t->zoom_factor = std::clamp(std::round((t->zoom_factor - 0.1) * 100.0) / 100.0, 0.3, 3.0);
                double lvl = explorer::policy::zoomFactorToCefLevel(t->zoom_factor);
                if (t->client) t->client->setZoomLevel(lvl);
                b->GetHost()->SetZoomLevel(lvl);
                pushChromeState();
                if (hud_visible_) pushHudState(last_snap_);
            }
            break;
        case A::ZoomReset:
            if (t && b && b->GetHost()) {
                t->zoom_factor = cfg_.default_zoom;
                double lvl = explorer::policy::zoomFactorToCefLevel(t->zoom_factor);
                if (t->client) t->client->setZoomLevel(lvl);
                b->GetHost()->SetZoomLevel(lvl);
                pushChromeState();
                if (hud_visible_) pushHudState(last_snap_);
            }
            break;
        case A::ToggleMute:
            onChromeCommand("toggle_perm", "sound");
            break;
        case A::OpenDownloads:
            wakeSleepingModules(true);
            onChromeCommand("open_panel", "downloads");
            break;
        case A::OpenSiteSettings:
            wakeSleepingModules(true);
            onChromeCommand("open_panel", "apps");
            break;
        case A::ToggleFullscreen:
            if (window_) {
                bool next_full = !window_->IsFullscreen();
                if (!next_full) {
                    html_fullscreen_ = false;
                    window_fullscreen_before_html_ = false;
                }
                requestWindowFullscreen(next_full);
                updateModuleSleepState();
            }
            break;
        case A::ToggleDevTools:
            if (b && b->GetHost()) {
                if (b->GetHost()->HasDevTools()) {
                    b->GetHost()->CloseDevTools();
                } else {
                    CefWindowInfo wi;
                    CefBrowserSettings bs;
                    b->GetHost()->ShowDevTools(wi, nullptr, bs, CefPoint());
                }
            }
            break;
        case A::QuitApp:
            if (window_) window_->Close();
            break;
        case A::Escape:
            if (hud_visible_) {
                setHudVisible(false);
            }
            if (find_visible_) {
                setFindBarVisible(false);
            }
            if (html_fullscreen_) {
                html_fullscreen_ = false;
                if (window_fullscreen_before_html_) {
                    window_fullscreen_before_html_ = false;
                    updateChromeLayout();
                } else {
                    requestWindowFullscreen(false);
                }
            } else if (window_ && window_->IsFullscreen()) {
                window_fullscreen_before_html_ = false;
                requestWindowFullscreen(false);
            }
            wakeSleepingModules(true);
            if (t && t->loading && b) {
                b->StopLoad();
            }
            break;
    }
}

bool BrowserWindow::onTabDoClose(uint64_t tab_id) {
    CEF_REQUIRE_UI_THREAD();
    // Full window shutdown: allow CEF standard top-level window close flow.
    if (closing_) return false;

    // Retiring individual tab (initiated by closeTab): NEVER close the parent CefWindow!
    if (retiring_tabs_.count(tab_id) != 0) {
        auto tok = life_token_;
        CefPostTask(TID_UI, new GuardedUiTask(tok, [this, tab_id]() { finishRetireTab(tab_id); }));
        return true;
    }

    // Tab-initiated close (e.g., webpage JS `window.close()`): if other tabs remain,
    // retire ONLY this tab cleanly and protect the parent window from closing!
    if (tabs_.size() > 1) {
        auto it = std::find_if(tabs_.begin(), tabs_.end(),
                               [tab_id](const TabEntry& e) { return e.id == tab_id; });
        if (it != tabs_.end()) {
            const size_t idx = static_cast<size_t>(std::distance(tabs_.begin(), it));
            const bool was_active = (it->id == active_tab_id_);
            TabEntry closing_entry = std::move(*it);
            tabs_.erase(it);
            throttle_planner_.unregisterTab(tab_id);
            if (closing_entry.view) {
                closing_entry.view->SetVisible(false);
                if (content_panel_) content_panel_->RemoveChildView(closing_entry.view);
            }
            retiring_tabs_.emplace(tab_id, std::move(closing_entry));
            if (was_active && !tabs_.empty()) {
                activateTab(tabs_[std::min(idx, tabs_.size() - 1)].id);
            } else {
                updateChromeLayout();
                pushChromeState();
            }
            scheduleSessionSave();
            auto tok = life_token_;
            CefPostTask(TID_UI, new GuardedUiTask(tok, [this, tab_id]() { finishRetireTab(tab_id); }));
            return true;
        }
    }

    return false;
}

void BrowserWindow::onTabClosed(uint64_t tab_id) {
    CEF_REQUIRE_UI_THREAD();
    throttle_planner_.unregisterTab(tab_id);

    if (auto pit = std::find_if(pending_popups_.begin(), pending_popups_.end(),
                                [tab_id](const PendingPopupTab& p) { return p.tab_id == tab_id; });
        pit != pending_popups_.end()) {
        if (pit->client) pit->client->detachObserver();
        pending_popups_.erase(pit);
        return;
    }

    if (auto rit = retiring_tabs_.find(tab_id); rit != retiring_tabs_.end()) {
        if (rit->second.client) rit->second.client->detachObserver();
        retiring_tabs_.erase(rit);
        if (closing_) {
            checkFinishShutdown();
        } else {
            // Compact memory AFTER the closed tab's browser/renderer teardown has actually completed.
            auto tok = life_token_;
            CefPostDelayedTask(TID_UI, new GuardedUiTask(tok, [this]() { trimProcessMemoryAsync(); }), 350);
        }
        return;
    }

    auto it = std::find_if(tabs_.begin(), tabs_.end(),
                           [tab_id](const TabEntry& e) { return e.id == tab_id; });
    if (it != tabs_.end()) {
        if (it->view && content_panel_) content_panel_->RemoveChildView(it->view);
        if (it->client) it->client->detachObserver();
        tabs_.erase(it);
    }

    if (closing_) {
        checkFinishShutdown();
        return;
    }

    if (tabs_.empty()) {
        if (window_ && !window_->IsClosed()) window_->Close();
        else CefQuitMessageLoop();
        return;
    }

    if (active_tab_id_ == tab_id) {
        activateTab(tabs_.back().id);
    } else {
        updateChromeLayout();
        pushChromeState();
    }
    scheduleSessionSave();
}

void BrowserWindow::onPowerSourceChangedFromThread(bool on_battery) {
    CEF_REQUIRE_UI_THREAD();
    if (!life_token_->load()) return;
    power_policy_.setPowerSource(on_battery);
    syncSystemPower();
    pushChromeState();
    if (hud_visible_) pushHudState(last_snap_);
}

void BrowserWindow::onSystemThemeChanged(bool is_dark) {
    CEF_REQUIRE_UI_THREAD();
    if (!life_token_->load()) return;
    if (system_prefers_dark_ == is_dark) return;
    system_prefers_dark_ = is_dark;
    syncColorScheme();
    pushChromeState();
    if (hud_visible_) pushHudState(last_snap_);
}

bool BrowserWindow::isEffectiveDarkTheme() const {
    if (prefs_.theme_mode == "dark") return true;
    if (prefs_.theme_mode == "light") return false;
    return system_prefers_dark_;
}

std::string BrowserWindow::formatThemeModeLabel() const {
    if (prefs_.theme_mode == "dark") return "Dark";
    if (prefs_.theme_mode == "light") return "Light";
    return std::string("System (") + (system_prefers_dark_ ? "Dark" : "Light") + ")";
}

void BrowserWindow::syncColorScheme() {
    CEF_REQUIRE_UI_THREAD();
    const bool dark = isEffectiveDarkTheme();
    if (auto ctx = CefRequestContext::GetGlobalContext()) {
        ctx->SetChromeColorScheme(dark ? CEF_COLOR_VARIANT_DARK : CEF_COLOR_VARIANT_LIGHT, 0);
    }
}

void BrowserWindow::syncCefContentSettingsForOrigin(const std::string& origin) {
    CEF_REQUIRE_UI_THREAD();
    if (origin.empty() || origin == "*") return;
    if (origin.rfind("https://", 0) != 0 && origin.rfind("http://", 0) != 0) return;

    SitePermissions p = perms_store_.getForOrigin(origin);
    auto it = synced_cef_perms_.find(origin);
    if (it != synced_cef_perms_.end() && it->second == p) {
        return;  // Already synced for this origin — skip 7 redundant HostContentSettingsMap calls!
    }
    auto ctx = CefRequestContext::GetGlobalContext();
    if (!ctx) return;
    if (synced_cef_perms_.size() >= 256) {
        synced_cef_perms_.clear();
    }
    synced_cef_perms_[origin] = p;

    auto toVal = [](bool allow) {
        return allow ? CEF_CONTENT_SETTING_VALUE_ALLOW : CEF_CONTENT_SETTING_VALUE_BLOCK;
    };

    // Only set ContentSettingsTypes registered in Chromium's ContentSettingsRegistry with a valid GURL.
    ctx->SetContentSetting(origin, origin, CEF_CONTENT_SETTING_TYPE_MEDIASTREAM_MIC, toVal(p.microphone));
    ctx->SetContentSetting(origin, origin, CEF_CONTENT_SETTING_TYPE_MEDIASTREAM_CAMERA, toVal(p.camera));
    ctx->SetContentSetting(origin, origin, CEF_CONTENT_SETTING_TYPE_GEOLOCATION, toVal(p.location));
    ctx->SetContentSetting(origin, origin, CEF_CONTENT_SETTING_TYPE_NOTIFICATIONS, toVal(p.notifications));
    ctx->SetContentSetting(origin, origin, CEF_CONTENT_SETTING_TYPE_CLIPBOARD_READ_WRITE, toVal(p.clipboard));
    ctx->SetContentSetting(origin, origin, CEF_CONTENT_SETTING_TYPE_SOUND, toVal(p.sound));
    // Let popups reach ExplorerCefClient::OnBeforePopup so Alloy mode enforces SitePermissions::popups
    // on unsolicited (!user_gesture) popups AND displays Explorer's clickable URL-bar Popup pill
    // (Chromium's silent Alloy ContentSetting block provides no UI feedback).
    ctx->SetContentSetting(origin, origin, CEF_CONTENT_SETTING_TYPE_POPUPS, CEF_CONTENT_SETTING_VALUE_ALLOW);
}

void BrowserWindow::syncSystemPower() {
    CEF_REQUIRE_UI_THREAD();
    if (!life_token_->load() || services_.hw.tuning_disabled) return;
    // Process-local only: adjusts Explorer's own timer slack & background tab renderer priorities.
    // Strictly NEVER touches Fedora tuned-ppd, ACPI platform_profile, TDP, or display refresh!
    const unsigned long slack_ns = power_policy_.timerSlackNs();
    if (services_.power_gov) {
        services_.power_gov->applyTimerSlackNs(slack_ns);
    }
    // Update env for any newly spawned subprocesses (sandboxed renderers cannot call prctl post-init).
    ::setenv("EXPLORER_TURBO_SLACK", power_policy_.isBatteryMode() ? "0" : "1", 1);
    reconcileRendererPriorities();
}

void BrowserWindow::broadcastAutohideConfig() {
    CEF_REQUIRE_UI_THREAD();
    for (auto& t : tabs_) {
        if (t.view && t.view->GetBrowser() && t.view->GetBrowser()->GetMainFrame()) {
            auto msg = CefProcessMessage::Create("explorer.autohide-config");
            msg->GetArgumentList()->SetBool(0, prefs_.autohide_topbar);
            t.view->GetBrowser()->GetMainFrame()->SendProcessMessage(PID_RENDERER, msg);
        }
    }
}

void BrowserWindow::reconcileRendererPriorities() {
    CEF_REQUIRE_UI_THREAD();
    if (!services_.throttler || services_.hw.tuning_disabled) return;
    std::unordered_set<uint64_t> active;
    if (active_tab_id_ != 0) active.insert(active_tab_id_);
    std::unordered_set<uint64_t> media;
    for (const auto& t : tabs_) {
        if (t.playing_media) media.insert(t.id);
    }
    // Deep-sleep background tab processes on battery OR whenever video/media or fullscreen is active!
    const bool throttle_bg = power_policy_.isBatteryMode() || !media.empty() || html_fullscreen_;
    auto actions = throttle_planner_.reconcile(active, media, throttle_bg);
    for (const auto& act : actions) {
        pending_pid_throttles_[act.pid] = act.throttle;
    }
    drainPendingThrottleActions();
}

bool BrowserWindow::shouldSleepBackgroundModules() const {
    if (hud_visible_) return false;
    if (html_fullscreen_ || (window_ && window_->IsFullscreen())) return true;
    if (window_ && window_->IsMinimized()) return true;
    if (scroll_hidden_ && !find_visible_) return true;
    for (const auto& t : tabs_) {
        if (t.id == active_tab_id_ && t.playing_media) return true;
    }
    return false;
}

void BrowserWindow::updateModuleSleepState() {
    CEF_REQUIRE_UI_THREAD();
    if (!life_token_->load()) return;
    const bool want_sleep = shouldSleepBackgroundModules();
    if (want_sleep && !telemetry_sleeping_) {
        telemetry_sleeping_ = true;
        // Never run malloc_trim(0) mid-scroll (scroll_hidden_); only trim when minimized or fullscreen/media idle!
        if (!scroll_hidden_) {
            trimProcessMemoryAsync();
        }
    } else if (!want_sleep && telemetry_sleeping_) {
        telemetry_sleeping_ = false;
        pushChromeState();
        pushChromeTelemetry();
        auto tok = life_token_;
        CefPostDelayedTask(TID_UI, new GuardedUiTask(tok, [this]() { onTelemetryTick(); }), 250);
    }
}

void BrowserWindow::wakeSleepingModules(bool reveal_topbar) {
    CEF_REQUIRE_UI_THREAD();
    if (!life_token_->load()) return;
    bool layout_changed = false;
    if (reveal_topbar && scroll_hidden_) {
        scroll_hidden_ = false;
        layout_changed = true;
    }
    if (layout_changed) {
        updateChromeLayout();
    }
    if (telemetry_sleeping_) {
        telemetry_sleeping_ = false;
        pushChromeState();
        pushChromeTelemetry();
        auto tok = life_token_;
        CefPostDelayedTask(TID_UI, new GuardedUiTask(tok, [this]() { onTelemetryTick(); }), 200);
    } else if (layout_changed) {
        pushChromeState();
    }
}

void BrowserWindow::trimProcessMemoryAsync() {
    CEF_REQUIRE_UI_THREAD();
    if (mem_trim_in_flight_ || !life_token_->load()) return;
    mem_trim_in_flight_ = true;

    // Notify non-active background tab renderers and closed HUD renderer to compact their heaps too.
    for (auto& t : tabs_) {
        if (t.id != active_tab_id_ && !t.playing_media && t.view && t.view->GetBrowser() &&
            t.view->GetBrowser()->GetMainFrame()) {
            t.view->GetBrowser()->GetMainFrame()->SendProcessMessage(
                PID_RENDERER, CefProcessMessage::Create("explorer.deep-sleep"));
        }
    }
    if (!hud_visible_ && hud_ready_ && hud_view_ && hud_view_->GetBrowser() &&
        hud_view_->GetBrowser()->GetMainFrame()) {
        hud_view_->GetBrowser()->GetMainFrame()->SendProcessMessage(
            PID_RENDERER, CefProcessMessage::Create("explorer.deep-sleep"));
    }

    auto tok = life_token_;
    CefPostTask(TID_FILE_BACKGROUND, new GuardedUiTask(tok, [this, tok]() {
        ::malloc_trim(0);
        if (tok->load()) {
            CefPostTask(TID_UI, new GuardedUiTask(tok, [this]() {
                mem_trim_in_flight_ = false;
            }));
        }
    }));
}

void BrowserWindow::drainPendingThrottleActions() {
    CEF_REQUIRE_UI_THREAD();
    if (throttle_in_flight_ || pending_pid_throttles_.empty() || !services_.throttler) return;
    throttle_in_flight_ = true;
    std::vector<explorer::policy::PidTransition> batch;
    batch.reserve(pending_pid_throttles_.size());
    for (const auto& [pid, throttle] : pending_pid_throttles_) {
        batch.push_back(explorer::policy::PidTransition{pid, throttle});
    }
    pending_pid_throttles_.clear();
    auto throttler = services_.throttler;
    auto tok = life_token_;
    CefPostTask(TID_FILE_BACKGROUND, new GuardedUiTask(tok, [this, tok, throttler, batch = std::move(batch)]() {
        for (const auto& act : batch) {
            throttler->setProcessIdleClass(act.pid, act.throttle);
        }
        if (tok->load()) {
            CefPostTask(TID_UI, new GuardedUiTask(tok, [this]() {
                throttle_in_flight_ = false;
                drainPendingThrottleActions();
            }));
        }
    }));
}

void BrowserWindow::requestTelemetrySampleAsync(bool full, bool from_tick) {
    CEF_REQUIRE_UI_THREAD();
    if (!life_token_->load() || !services_.telemetry) return;
    if (telemetry_in_flight_) {
        if (full) {
            telemetry_pending_full_ = true;
        }
        if (from_tick) {
            int next_ms = power_policy_.telemetryIntervalMs(hud_visible_);
            auto tok = life_token_;
            CefPostDelayedTask(TID_UI, new GuardedUiTask(tok, [this]() { onTelemetryTick(); }), next_ms);
        }
        return;
    }
    telemetry_in_flight_ = true;
    telemetry_pending_full_ = false;
    auto telemetry = services_.telemetry;
    auto tok = life_token_;
    CefPostTask(TID_FILE_BACKGROUND, new GuardedUiTask(tok, [this, tok, telemetry, full, from_tick]() {
        auto snap = full ? telemetry->sample() : telemetry->sampleLite();
        if (tok->load()) {
            CefPostTask(TID_UI, new GuardedUiTask(tok, [this, snap = std::move(snap), from_tick]() mutable {
                onTelemetrySampleReady(std::move(snap), from_tick);
            }));
        }
    }));
}

void BrowserWindow::onTelemetrySampleReady(explorer::hal::TelemetrySnapshot snap, bool from_tick) {
    CEF_REQUIRE_UI_THREAD();
    telemetry_in_flight_ = false;
    if (!life_token_->load()) return;

    last_snap_ = std::move(snap);
    if (last_snap_.on_battery != power_policy_.isOnBatteryRaw()) {
        power_policy_.setPowerSource(last_snap_.on_battery);
        syncSystemPower();
    }
    pushChromeTelemetry();
    if (hud_visible_) pushHudState(last_snap_);

    if (telemetry_pending_full_ && hud_visible_) {
        telemetry_pending_full_ = false;
        requestTelemetrySampleAsync(true, false);
    }

    if (from_tick && !telemetry_sleeping_) {
        int next_ms = power_policy_.telemetryIntervalMs(hud_visible_);
        auto tok = life_token_;
        CefPostDelayedTask(TID_UI, new GuardedUiTask(tok, [this]() { onTelemetryTick(); }), next_ms);
    }
}

void BrowserWindow::onTelemetryTick() {
    CEF_REQUIRE_UI_THREAD();
    if (!life_token_->load()) return;
    // Deep sleep: stop all periodic sysfs/hwmon timer ticks while watching video, fullscreen,
    // auto-hidden top bar, or minimized with HUD closed (0% idle CPU / 0 timer wakeups!).
    if (shouldSleepBackgroundModules()) {
        telemetry_sleeping_ = true;
        return;
    }
    telemetry_sleeping_ = false;
    if (services_.telemetry) {
        requestTelemetrySampleAsync(hud_visible_, true);
    } else {
        int next_ms = power_policy_.telemetryIntervalMs(hud_visible_);
        auto tok = life_token_;
        CefPostDelayedTask(TID_UI, new GuardedUiTask(tok, [this]() { onTelemetryTick(); }), next_ms);
    }
}

void BrowserWindow::scheduleSessionSave() {
    if (cfg_.disable_session || !cfg_.app_mode_url.empty() || session_dirty_ || session_flushed_on_close_) return;
    session_dirty_ = true;
    auto tok = life_token_;
    CefPostDelayedTask(TID_UI, new GuardedUiTask(tok, [this]() { onDebouncedSessionSave(); }), 600);
}

void BrowserWindow::onDebouncedSessionSave() {
    CEF_REQUIRE_UI_THREAD();
    if (!life_token_->load() || !session_dirty_ || session_flushed_on_close_) return;
    session_dirty_ = false;
    flushSessionNow();
}

void BrowserWindow::flushSessionNow() {
    if (cfg_.disable_session || !cfg_.app_mode_url.empty() || session_flushed_on_close_) return;
    SessionData data;
    for (size_t i = 0; i < tabs_.size(); ++i) {
        if (tabs_[i].url.rfind("data:", 0) == 0) continue;
        if (tabs_[i].id == active_tab_id_) data.active_index = data.urls.size();
        data.urls.push_back(tabs_[i].url);
    }
    session_store_.saveAtomic(data);
}

BrowserWindow::TabEntry* BrowserWindow::activeTabEntry() {
    return findTab(active_tab_id_);
}

BrowserWindow::TabEntry* BrowserWindow::findTab(uint64_t tab_id) {
    for (auto& t : tabs_) {
        if (t.id == tab_id) return &t;
    }
    return nullptr;
}

}  // namespace explorer::app
