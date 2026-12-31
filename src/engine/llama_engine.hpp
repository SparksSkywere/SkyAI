#pragma once

#include "telemetry/telemetry.hpp"

#include <atomic>
#include <condition_variable>
#include <deque>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

struct llama_model;
struct llama_context;
struct llama_adapter_lora;

namespace skyai {

enum class KvCacheType {
    Q8_0 = 0, // 8 GB Turing Safe default
    Q4_0 = 1, // 8 GB Tight (extra context headroom)
    F16  = 2  // Unquantised KV
};

const char* kv_cache_type_name(KvCacheType t);

enum class MemoryMode {
    AutoSpillover = 0, // Default: fit in VRAM with headroom, spill overflow / GPU-less to System RAM
    GpuPreferred  = 1, // Manual GPU layer count (still retries in System RAM on OOM)
    RamOnly       = 2  // Force 100% System RAM (CPU)
};

const char* memory_mode_name(MemoryMode m);

struct PlacementInfo {
    std::string placement_label      = "Unloaded";
    int         requested_gpu_layers = 0;
    int         applied_gpu_layers   = 0;
    int         total_layers         = 0;
    uint64_t    model_size_mb        = 0;
    uint64_t    estimated_kv_mb      = 0;
    bool        fell_back_to_ram     = false;
    std::string reason;
};

struct LoadOptions {
    MemoryMode  memory_mode   = MemoryMode::AutoSpillover;
    int         n_gpu_layers  = 99;
    uint32_t    n_ctx         = 4096;
    bool        flash_attn    = true;
    KvCacheType kv_cache_type = KvCacheType::Q8_0;
    int         n_threads     = 0; // 0 = auto
    std::string device_name;       // empty = Auto (best GPU/accelerator), "cpu" = CPU only, else ggml device name
};

// Compute devices exposed by the compiled ggml backends (Vulkan, CUDA, OpenVINO, Hexagon, ...).
struct ComputeDeviceInfo {
    std::string name;         // ggml device name, e.g. "Vulkan0"
    std::string description;  // e.g. "NVIDIA GeForce RTX 2060 SUPER"
    std::string backend;      // e.g. "Vulkan"
    std::string type;         // "GPU", "iGPU", "ACCEL", "CPU"
    uint64_t    free_bytes  = 0;
    uint64_t    total_bytes = 0;
    bool        integrated  = false;
};

struct LoadedModelSummary {
    std::string   key;              // filename (e.g. "Qwen3-0.6B-Q8_0.gguf")
    std::string   full_path;
    PlacementInfo placement;
    std::string   active_lora_name;
    float         active_lora_scale = 1.0f;
    LoadOptions   load_opts;
    bool          is_active         = false;
};

struct GenerateOptions {
    float    temperature = 0.7f;
    float    top_p       = 0.9f;
    float    min_p       = 0.05f;
    int      max_tokens  = 512;
    uint32_t seed        = 0; // 0 = random
    std::string grammar;      // optional GBNF grammar (root symbol "root")
};

struct EngineEvent {
    enum class Type {
        Info,
        Error,
        ModelLoaded,
        ModelSwitched,
        ModelUnloaded,
        LoraApplied,
        LoraCleared,
        Token,
        GenerationDone
    };
    Type        type = Type::Info;
    std::string text;
    double      metric_ms_or_tps = 0.0;
};

class LlamaEngine {
public:
    explicit LlamaEngine(Telemetry& telemetry);
    ~LlamaEngine();

    LlamaEngine(const LlamaEngine&) = delete;
    LlamaEngine& operator=(const LlamaEngine&) = delete;

    // Async commands (never block UI thread)
    // Adds model to resident pool without unloading existing models (or switches to it if already loaded).
    void request_load_model(const std::string& path, const LoadOptions& opts);
    // Instant 0 ms switch to an already-loaded model in the resident pool.
    void request_set_active_model(const std::string& key);
    // Unload a specific model key (or active model when key is empty).
    void request_unload_model(const std::string& key = "");
    // Unload all resident models in the pool.
    void request_unload_all_models();

    void request_apply_lora(const std::string& path, float scale, const std::string& model_key = "");
    void request_clear_lora(const std::string& model_key = "");
    void request_generate(const std::string& formatted_prompt, const GenerateOptions& opts);
    void request_cancel_generation();

    // Drain events from UI thread each frame
    std::vector<EngineEvent> poll_events();

    bool   is_model_loaded() const    { return loaded_model_count_.load() > 0; }
    size_t loaded_model_count() const { return loaded_model_count_.load(); }
    bool   is_generating() const      { return generating_.load(); }
    bool   is_busy() const            { return busy_.load(); }

    bool                            is_model_in_pool(const std::string& key) const;
    std::vector<LoadedModelSummary> loaded_models() const;
    std::string                     active_model_name() const;
    std::string                     active_lora_name() const;
    PlacementInfo                   active_placement() const;

    // Non-CPU devices (GPUs, iGPUs, NPUs) available in this build.
    static std::vector<ComputeDeviceInfo> list_compute_devices();
    static std::string                    backend_summary();
    double                          last_lora_swap_ms() const { return last_lora_swap_ms_.load(); }

    // Headless self-test for --self-test
    static bool run_self_test(std::string& report);

private:
    struct LoadedModelSlot {
        std::string                               key;
        std::string                               full_path;
        llama_model*                              model = nullptr;
        llama_context*                            ctx   = nullptr;
        std::map<std::string, llama_adapter_lora*> loras;
        std::string                               active_lora_key;
        float                                     active_lora_scale = 1.0f;
        PlacementInfo                             placement;
        LoadOptions                               load_opts;
    };

    struct Command {
        enum class Kind {
            LoadModel,
            SetActiveModel,
            UnloadModel,
            UnloadAllModels,
            ApplyLora,
            ClearLora,
            Generate,
            Shutdown
        };
        Kind            kind = Kind::Shutdown;
        std::string     path_or_prompt;
        std::string     target_model_key;
        LoadOptions     load_opts;
        GenerateOptions gen_opts;
        float           lora_scale = 1.0f;
    };

    void worker_loop();
    void do_load_model(const std::string& path, const LoadOptions& opts);
    void do_set_active_model(const std::string& key);
    void do_unload_model(const std::string& key);
    void do_unload_all_models(bool emit_event);
    void do_apply_lora(const std::string& path, float scale, const std::string& model_key);
    void do_clear_lora(const std::string& model_key);
    void do_generate(const std::string& prompt, const GenerateOptions& opts);
    void free_slot(LoadedModelSlot& slot);
    void publish_pool_snapshot();
    void push_event(EngineEvent ev);
    void sync_telemetry(double tok_s);

    Telemetry& telemetry_;

    // Worker-thread owned multi-model resident pool
    std::map<std::string, LoadedModelSlot> pool_;
    std::string                            worker_active_key_;

    // Thread-safe snapshot for UI reads
    mutable std::mutex              state_mutex_;
    std::string                     active_key_snap_;
    std::string                     active_lora_snap_;
    PlacementInfo                   active_placement_snap_;
    std::vector<LoadedModelSummary> pool_summaries_snap_;

    std::atomic<size_t> loaded_model_count_{0};
    std::atomic<bool>   generating_{false};
    std::atomic<bool>   busy_{false};
    std::atomic<bool>   cancel_requested_{false};
    std::atomic<double> last_lora_swap_ms_{0.0};

    std::mutex              cmd_mutex_;
    std::condition_variable cmd_cv_;
    std::deque<Command>     cmd_queue_;

    std::mutex              ev_mutex_;
    std::deque<EngineEvent> ev_queue_;

    std::thread worker_;
};

} // namespace skyai
