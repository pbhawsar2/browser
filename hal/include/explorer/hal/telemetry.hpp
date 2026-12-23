#pragma once
// SOLID Interface Segregation: Pre-discovered sysfs/hwmon/proc hardware telemetry sampler.

#include "explorer/hal/types.hpp"
#include <chrono>
#include <filesystem>
#include <mutex>
#include <optional>
#include <vector>

namespace explorer::hal {

class ITelemetryMonitor {
public:
    virtual ~ITelemetryMonitor() = default;
    virtual TelemetrySnapshot sample() = 0;
    /// Ultra-lightweight sample for the closed-HUD top bezel pill (ac/battery + fan RPM only).
    virtual TelemetrySnapshot sampleLite() { return sample(); }
};

class LinuxTelemetryMonitor final : public ITelemetryMonitor {
public:
    LinuxTelemetryMonitor();
    TelemetrySnapshot sample() override;
    TelemetrySnapshot sampleLite() override;

private:
    std::optional<std::filesystem::path> ac_online_;
    std::optional<std::filesystem::path> batt_status_;
    std::optional<std::filesystem::path> batt_capacity_;
    std::optional<std::filesystem::path> batt_power_uw_;
    std::optional<std::filesystem::path> batt_volt_uv_;
    std::optional<std::filesystem::path> batt_curr_ua_;
    std::optional<std::filesystem::path> rapl_energy_uj_;
    std::optional<std::filesystem::path> cpu_temp_mc_;
    std::optional<std::filesystem::path> igpu_busy_;
    std::optional<std::filesystem::path> igpu_freq_hz_;
    std::optional<std::filesystem::path> igpu_temp_mc_;
    std::optional<std::filesystem::path> igpu_power_uw_;
    std::vector<std::filesystem::path> fan_inputs_;
    std::optional<std::filesystem::path> dgpu_runtime_status_;
    std::optional<std::filesystem::path> platform_profile_path_;

    std::mutex sample_mu_;
    std::optional<std::pair<uint64_t, std::chrono::steady_clock::time_point>> prev_rapl_;
    std::optional<std::pair<uint64_t, uint64_t>> prev_stat_;
    std::vector<uint32_t> cached_fan_rpms_;
    std::chrono::steady_clock::time_point last_fan_read_{};
    bool has_fan_cache_ = false;
    bool slow_fan_sensors_ = false;

    std::optional<float> sampleRaplWatts();
    std::optional<float> sampleBattWatts() const;
    std::optional<float> sampleCpuPercent();
    void sampleFansAdaptive(TelemetrySnapshot& out, std::chrono::milliseconds slow_ttl);
};

}  // namespace explorer::hal
