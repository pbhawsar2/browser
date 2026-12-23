#pragma once
// SOLID Interface Segregation: Read-only OS Power Observer + Process-Local Timer Slack.
// Strictly NEVER mutates Fedora/GNOME PowerProfiles (tuned-ppd) or ACPI TDP settings!

#include <atomic>
#include <functional>
#include <thread>

namespace explorer::hal {

class IPowerGovernor {
public:
    virtual ~IPowerGovernor() = default;
    virtual bool isOnBatteryBoot() const = 0;
    virtual bool applyTimerSlackNs(unsigned long ns) const = 0;
    /// No-op by design: OS power profiles & TDP belong strictly to Fedora/GNOME/TuneD.
    virtual void setPerformanceHoldAsync(bool /*hold*/) {}
    virtual void startBatteryWatcher(std::function<void(bool)> on_change) = 0;
    virtual void shutdown() = 0;
};

/// Read-only Linux AC/Battery observer (sysfs + UPower D-Bus) and process-local timer slack tuner.
class LinuxPowerGovernor final : public IPowerGovernor {
public:
    LinuxPowerGovernor() = default;
    ~LinuxPowerGovernor() override;

    bool isOnBatteryBoot() const override;
    bool applyTimerSlackNs(unsigned long ns) const override;
    void setPerformanceHoldAsync(bool hold) override;
    void startBatteryWatcher(std::function<void(bool)> on_change) override;
    void shutdown() override;

private:
    std::atomic<bool> stop_watcher_{false};
    int wake_fd_ = -1;
    std::thread watcher_thread_;
};

}  // namespace explorer::hal
