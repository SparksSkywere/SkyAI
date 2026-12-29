#pragma once

#include <cstdint>
#include <mutex>
#include <string>

namespace skyai {

struct TelemetrySnapshot {
    bool        nvml_available = false;
    std::string gpu_name       = "No NVIDIA GPU detected";
    uint64_t    vram_used_mb   = 0;
    uint64_t    vram_total_mb  = 0;
    uint32_t    gpu_util_pct   = 0;
    uint32_t    gpu_temp_c     = 0;

    uint64_t    ram_used_mb    = 0;
    uint64_t    ram_total_mb   = 0;
    uint64_t    app_ram_mb     = 0;

    double      tokens_per_sec = 0.0;
    std::string active_model   = "None";
    std::string active_lora    = "None";
    std::string backend_name   = "CPU";
};

class Telemetry {
public:
    Telemetry();
    ~Telemetry();

    Telemetry(const Telemetry&) = delete;
    Telemetry& operator=(const Telemetry&) = delete;

    void poll();

    void set_inference_stats(double tok_s,
                             const std::string& model_name,
                             const std::string& lora_name,
                             const std::string& backend_name);

    TelemetrySnapshot snapshot() const;

private:
    void init_nvml();
    void shutdown_nvml();
    void poll_nvml(TelemetrySnapshot& out);
    void poll_system_ram(TelemetrySnapshot& out);

    mutable std::mutex mutex_;
    TelemetrySnapshot  snap_;

    void* nvml_lib_    = nullptr;
    void* nvml_device_ = nullptr;
    bool  nvml_ready_  = false;
};

} // namespace skyai
