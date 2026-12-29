#include "telemetry/telemetry.hpp"

#include <cstring>

#ifdef _WIN32
#include <windows.h>
#include <psapi.h>
#else
#include <dlfcn.h>
#include <fstream>
#include <sstream>
#endif

namespace skyai {

namespace {
using nvmlReturn_t = int;
using nvmlDevice_t = void*;
constexpr nvmlReturn_t NVML_SUCCESS = 0;

struct nvmlMemory_t {
    unsigned long long total;
    unsigned long long free;
    unsigned long long used;
};

struct nvmlUtilization_t {
    unsigned int gpu;
    unsigned int memory;
};

using fn_nvmlInit_v2                 = nvmlReturn_t (*)();
using fn_nvmlShutdown                = nvmlReturn_t (*)();
using fn_nvmlDeviceGetHandleByIndex  = nvmlReturn_t (*)(unsigned int, nvmlDevice_t*);
using fn_nvmlDeviceGetName           = nvmlReturn_t (*)(nvmlDevice_t, char*, unsigned int);
using fn_nvmlDeviceGetMemoryInfo     = nvmlReturn_t (*)(nvmlDevice_t, nvmlMemory_t*);
using fn_nvmlDeviceGetUtilization    = nvmlReturn_t (*)(nvmlDevice_t, nvmlUtilization_t*);
using fn_nvmlDeviceGetTemperature    = nvmlReturn_t (*)(nvmlDevice_t, unsigned int, unsigned int*);

void* load_sym(void* lib, const char* name) {
#ifdef _WIN32
    return reinterpret_cast<void*>(GetProcAddress(static_cast<HMODULE>(lib), name));
#else
    return dlsym(lib, name);
#endif
}
} // namespace

Telemetry::Telemetry() {
#if SKYAI_HAS_CUDA
    snap_.backend_name = "CUDA (SM 7.5)";
#else
    snap_.backend_name = "CPU";
#endif
    init_nvml();
    poll();
}

Telemetry::~Telemetry() {
    shutdown_nvml();
}

void Telemetry::init_nvml() {
#ifdef _WIN32
    nvml_lib_ = static_cast<void*>(LoadLibraryA("nvml.dll"));
    if (!nvml_lib_) {
        nvml_lib_ = static_cast<void*>(LoadLibraryA("C:\\Windows\\System32\\nvml.dll"));
    }
#else
    nvml_lib_ = dlopen("libnvidia-ml.so.1", RTLD_LAZY);
    if (!nvml_lib_) {
        nvml_lib_ = dlopen("libnvidia-ml.so", RTLD_LAZY);
    }
#endif
    if (!nvml_lib_) return;

    auto init_fn  = reinterpret_cast<fn_nvmlInit_v2>(load_sym(nvml_lib_, "nvmlInit_v2"));
    auto get_dev  = reinterpret_cast<fn_nvmlDeviceGetHandleByIndex>(load_sym(nvml_lib_, "nvmlDeviceGetHandleByIndex_v2"));
    auto get_name = reinterpret_cast<fn_nvmlDeviceGetName>(load_sym(nvml_lib_, "nvmlDeviceGetName"));

    if (!init_fn || !get_dev) return;
    if (init_fn() != NVML_SUCCESS) return;

    nvmlDevice_t dev = nullptr;
    if (get_dev(0, &dev) != NVML_SUCCESS || !dev) return;

    nvml_device_ = dev;
    nvml_ready_ = true;

    if (get_name) {
        char buf[128] = {};
        if (get_name(dev, buf, sizeof(buf)) == NVML_SUCCESS) {
            std::lock_guard<std::mutex> lock(mutex_);
            snap_.gpu_name = buf;
            snap_.nvml_available = true;
        }
    }
}

void Telemetry::shutdown_nvml() {
    if (nvml_ready_ && nvml_lib_) {
        auto shut_fn = reinterpret_cast<fn_nvmlShutdown>(load_sym(nvml_lib_, "nvmlShutdown"));
        if (shut_fn) shut_fn();
    }
    if (nvml_lib_) {
#ifdef _WIN32
        FreeLibrary(static_cast<HMODULE>(nvml_lib_));
#else
        dlclose(nvml_lib_);
#endif
        nvml_lib_ = nullptr;
    }
    nvml_device_ = nullptr;
    nvml_ready_ = false;
}

void Telemetry::poll_nvml(TelemetrySnapshot& out) {
    if (!nvml_ready_ || !nvml_lib_ || !nvml_device_) return;

    auto get_mem  = reinterpret_cast<fn_nvmlDeviceGetMemoryInfo>(load_sym(nvml_lib_, "nvmlDeviceGetMemoryInfo"));
    auto get_util = reinterpret_cast<fn_nvmlDeviceGetUtilization>(load_sym(nvml_lib_, "nvmlDeviceGetUtilizationRates"));
    auto get_temp = reinterpret_cast<fn_nvmlDeviceGetTemperature>(load_sym(nvml_lib_, "nvmlDeviceGetTemperature"));

    if (get_mem) {
        nvmlMemory_t mem{};
        if (get_mem(nvml_device_, &mem) == NVML_SUCCESS) {
            out.nvml_available = true;
            out.vram_used_mb   = mem.used / (1024ULL * 1024ULL);
            out.vram_total_mb  = mem.total / (1024ULL * 1024ULL);
        }
    }
    if (get_util) {
        nvmlUtilization_t util{};
        if (get_util(nvml_device_, &util) == NVML_SUCCESS) {
            out.gpu_util_pct = util.gpu;
        }
    }
    if (get_temp) {
        unsigned int temp = 0;
        if (get_temp(nvml_device_, 0, &temp) == NVML_SUCCESS) {
            out.gpu_temp_c = temp;
        }
    }
}

void Telemetry::poll_system_ram(TelemetrySnapshot& out) {
#ifdef _WIN32
    MEMORYSTATUSEX ms{};
    ms.dwLength = sizeof(ms);
    if (GlobalMemoryStatusEx(&ms)) {
        out.ram_total_mb = ms.ullTotalPhys / (1024ULL * 1024ULL);
        out.ram_used_mb  = (ms.ullTotalPhys - ms.ullAvailPhys) / (1024ULL * 1024ULL);
    }
    PROCESS_MEMORY_COUNTERS pmc{};
    if (GetProcessMemoryInfo(GetCurrentProcess(), &pmc, sizeof(pmc))) {
        out.app_ram_mb = pmc.WorkingSetSize / (1024ULL * 1024ULL);
    }
#else
    std::ifstream meminfo("/proc/meminfo");
    std::string key;
    uint64_t val_kb = 0;
    std::string unit;
    uint64_t total_kb = 0, avail_kb = 0;
    while (meminfo >> key >> val_kb >> unit) {
        if (key == "MemTotal:") total_kb = val_kb;
        else if (key == "MemAvailable:") avail_kb = val_kb;
    }
    if (total_kb > 0) {
        out.ram_total_mb = total_kb / 1024ULL;
        out.ram_used_mb  = (total_kb - avail_kb) / 1024ULL;
    }
    std::ifstream status("/proc/self/status");
    std::string line;
    while (std::getline(status, line)) {
        if (line.rfind("VmRSS:", 0) == 0) {
            std::istringstream iss(line.substr(6));
            uint64_t rss_kb = 0;
            iss >> rss_kb;
            out.app_ram_mb = rss_kb / 1024ULL;
            break;
        }
    }
#endif
}

void Telemetry::poll() {
    TelemetrySnapshot fresh;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        fresh = snap_;
    }
    poll_nvml(fresh);
    poll_system_ram(fresh);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        snap_.nvml_available = fresh.nvml_available;
        snap_.gpu_name       = fresh.gpu_name;
        snap_.vram_used_mb   = fresh.vram_used_mb;
        snap_.vram_total_mb  = fresh.vram_total_mb;
        snap_.gpu_util_pct   = fresh.gpu_util_pct;
        snap_.gpu_temp_c     = fresh.gpu_temp_c;
        snap_.ram_used_mb    = fresh.ram_used_mb;
        snap_.ram_total_mb   = fresh.ram_total_mb;
        snap_.app_ram_mb     = fresh.app_ram_mb;
    }
}

void Telemetry::set_inference_stats(double tok_s,
                                    const std::string& model_name,
                                    const std::string& lora_name,
                                    const std::string& backend_name) {
    std::lock_guard<std::mutex> lock(mutex_);
    snap_.tokens_per_sec = tok_s;
    snap_.active_model   = model_name.empty() ? "None" : model_name;
    snap_.active_lora    = lora_name.empty() ? "None" : lora_name;
    if (!backend_name.empty()) snap_.backend_name = backend_name;
}

TelemetrySnapshot Telemetry::snapshot() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return snap_;
}

} // namespace skyai
