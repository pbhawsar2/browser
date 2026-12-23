#pragma once
// SOLID Interface Segregation: Read-only XDG Desktop Portal system dark/light theme observer.
// Strictly NEVER mutates GNOME Mutter DisplayConfig or OS display refresh rate (always keeps native Hz)!

#include <atomic>
#include <functional>
#include <mutex>
#include <thread>

namespace explorer::hal {

class IDisplayRefreshCtrl {
public:
    virtual ~IDisplayRefreshCtrl() = default;
    /// No-op by design: display refresh rate & modes belong strictly to Fedora/GNOME Display Settings.
    virtual void setEdpRefreshRateAsync(double /*target_hz*/) {}
    virtual void restoreOriginalRefreshSync() {}
    virtual void invalidateCache() {}
    virtual void startMonitorsChangedWatcher(std::function<void()> /*on_changed*/) {}
    virtual bool prefersDarkTheme() const { return true; }
    virtual void startThemeChangedWatcher(std::function<void(bool)> /*on_theme_changed*/) {}
    virtual void shutdown() = 0;
};

/// Read-only XDG Desktop Portal color-scheme observer via sd-bus (zero OS display mutations, 0 idle wakeups/sec).
class MutterDisplayRefreshCtrl final : public IDisplayRefreshCtrl {
public:
    MutterDisplayRefreshCtrl() = default;
    ~MutterDisplayRefreshCtrl() override;

    void setEdpRefreshRateAsync(double target_hz) override;
    void restoreOriginalRefreshSync() override;
    void invalidateCache() override;
    void startMonitorsChangedWatcher(std::function<void()> on_changed) override;
    bool prefersDarkTheme() const override;
    void startThemeChangedWatcher(std::function<void(bool)> on_theme_changed) override;
    void shutdown() override;

private:
    void ensureWatcherThreadLocked();

    std::mutex mu_;
    std::function<void(bool)> theme_cb_;
    mutable std::atomic<int> cached_prefers_dark_{-1};
    std::atomic<bool> stop_watcher_{false};
    int wake_fd_ = -1;
    std::thread watcher_thread_;
};

}  // namespace explorer::hal
