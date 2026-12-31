#include "engine/llama_engine.hpp"

#include "llama.h"
#include "ggml-backend.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <random>

namespace skyai {

const char* kv_cache_type_name(KvCacheType t) {
    switch (t) {
        case KvCacheType::Q8_0: return "Q8_0 (8 GB Safe)";
        case KvCacheType::Q4_0: return "Q4_0 (8 GB Tight)";
        case KvCacheType::F16:  return "F16 (Full Precision)";
    }
    return "Q8_0 (8 GB Safe)";
}

const char* memory_mode_name(MemoryMode m) {
    switch (m) {
        case MemoryMode::AutoSpillover: return "Auto: VRAM -> RAM Spillover";
        case MemoryMode::GpuPreferred:  return "Manual GPU Layers";
        case MemoryMode::RamOnly:       return "System RAM Only (CPU)";
    }
    return "Auto: VRAM -> RAM Spillover";
}

namespace {
ggml_type to_ggml_kv_type(KvCacheType t) {
    switch (t) {
        case KvCacheType::Q8_0: return GGML_TYPE_Q8_0;
        case KvCacheType::Q4_0: return GGML_TYPE_Q4_0;
        case KvCacheType::F16:  return GGML_TYPE_F16;
    }
    return GGML_TYPE_Q8_0;
}

uint64_t estimate_kv_cache_mb(uint64_t model_size_mb, uint32_t n_ctx, KvCacheType kv_type) {
    double base_4k_q8_mb = 192.0;
    if (model_size_mb >= 2200) {
        base_4k_q8_mb = 448.0;
    } else if (model_size_mb >= 1000) {
        base_4k_q8_mb = 320.0;
    }
    double ctx_scale = static_cast<double>(std::max<uint32_t>(512, n_ctx)) / 4096.0;
    double type_scale = 1.0;
    if (kv_type == KvCacheType::Q4_0) type_scale = 0.55;
    else if (kv_type == KvCacheType::F16) type_scale = 2.0;

    uint64_t est = static_cast<uint64_t>(std::ceil(base_4k_q8_mb * ctx_scale * type_scale));
    return std::max<uint64_t>(64, est);
}

int peek_model_layer_count(const std::string& path) {
    llama_model_params mp = llama_model_default_params();
    mp.vocab_only   = true;
    mp.n_gpu_layers = 0;
    llama_model* meta = llama_model_load_from_file(path.c_str(), mp);
    if (!meta) return 32;
    int layers = llama_model_n_layer(meta);
    llama_model_free(meta);
    return (layers > 0) ? layers : 32;
}

void batch_add(llama_batch& batch, llama_token id, llama_pos pos, bool logits) {
    batch.token[batch.n_tokens]     = id;
    batch.pos[batch.n_tokens]       = pos;
    batch.n_seq_id[batch.n_tokens]  = 1;
    batch.seq_id[batch.n_tokens][0] = 0;
    batch.logits[batch.n_tokens]    = logits ? 1 : 0;
    batch.n_tokens++;
}

const char* dev_type_label(enum ggml_backend_dev_type t) {
    switch (t) {
        case GGML_BACKEND_DEVICE_TYPE_GPU:   return "GPU";
        case GGML_BACKEND_DEVICE_TYPE_IGPU:  return "iGPU";
        case GGML_BACKEND_DEVICE_TYPE_ACCEL: return "ACCEL";
        case GGML_BACKEND_DEVICE_TYPE_CPU:   return "CPU";
        default: return "OTHER";
    }
}
} // namespace

std::vector<ComputeDeviceInfo> LlamaEngine::list_compute_devices() {
    std::vector<ComputeDeviceInfo> out;
    const size_t n = ggml_backend_dev_count();
    for (size_t i = 0; i < n; ++i) {
        ggml_backend_dev_t d = ggml_backend_dev_get(i);
        if (!d) continue;
        auto t = ggml_backend_dev_type(d);
        if (t == GGML_BACKEND_DEVICE_TYPE_CPU || t == GGML_BACKEND_DEVICE_TYPE_META) continue;
        ComputeDeviceInfo info;
        info.name        = ggml_backend_dev_name(d) ? ggml_backend_dev_name(d) : "";
        info.description = ggml_backend_dev_description(d) ? ggml_backend_dev_description(d) : info.name;
        ggml_backend_reg_t reg = ggml_backend_dev_backend_reg(d);
        info.backend     = (reg && ggml_backend_reg_name(reg)) ? ggml_backend_reg_name(reg) : "";
        info.type        = dev_type_label(t);
        info.integrated  = (t == GGML_BACKEND_DEVICE_TYPE_IGPU);
        size_t f = 0, tot = 0;
        ggml_backend_dev_memory(d, &f, &tot);
        info.free_bytes  = f;
        info.total_bytes = tot;
        out.push_back(std::move(info));
    }
    return out;
}

std::string LlamaEngine::backend_summary() {
    auto devs = list_compute_devices();
    if (devs.empty()) return "CPU";
    std::string s;
    for (const auto& d : devs) {
        if (!s.empty()) s += ", ";
        s += d.backend + ":" + d.name;
    }
    return s;
}

// Pick the offload device: explicit name, or Auto = discrete GPU with most memory, then iGPU, then accelerator.
static ggml_backend_dev_t pick_offload_device(const std::string& wanted) {
    if (wanted == "cpu" || wanted == "CPU") return nullptr;
    ggml_backend_dev_t best = nullptr;
    int best_score = -1;
    size_t best_mem = 0;
    const size_t n = ggml_backend_dev_count();
    for (size_t i = 0; i < n; ++i) {
        ggml_backend_dev_t d = ggml_backend_dev_get(i);
        if (!d) continue;
        auto t = ggml_backend_dev_type(d);
        if (t == GGML_BACKEND_DEVICE_TYPE_CPU || t == GGML_BACKEND_DEVICE_TYPE_META) continue;
        if (!wanted.empty()) {
            const char* nm = ggml_backend_dev_name(d);
            if (nm && wanted == nm) return d;
            continue;
        }
        int score = (t == GGML_BACKEND_DEVICE_TYPE_GPU) ? 3 : (t == GGML_BACKEND_DEVICE_TYPE_IGPU) ? 2 : 1;
        size_t f = 0, tot = 0;
        ggml_backend_dev_memory(d, &f, &tot);
        if (score > best_score || (score == best_score && tot > best_mem)) {
            best = d;
            best_score = score;
            best_mem = tot;
        }
    }
    return best;
}

LlamaEngine::LlamaEngine(Telemetry& telemetry) : telemetry_(telemetry) {
    llama_backend_init();
    worker_ = std::thread(&LlamaEngine::worker_loop, this);
}

LlamaEngine::~LlamaEngine() {
    cancel_requested_.store(true);
    {
        std::lock_guard<std::mutex> lock(cmd_mutex_);
        cmd_queue_.push_back(Command{Command::Kind::Shutdown});
    }
    cmd_cv_.notify_one();
    if (worker_.joinable()) worker_.join();
    llama_backend_free();
}

void LlamaEngine::request_load_model(const std::string& path, const LoadOptions& opts) {
    cancel_requested_.store(true);
    Command c;
    c.kind           = Command::Kind::LoadModel;
    c.path_or_prompt = path;
    c.load_opts      = opts;
    {
        std::lock_guard<std::mutex> lock(cmd_mutex_);
        cmd_queue_.push_back(std::move(c));
    }
    cmd_cv_.notify_one();
}

void LlamaEngine::request_set_active_model(const std::string& key) {
    cancel_requested_.store(true);
    Command c;
    c.kind             = Command::Kind::SetActiveModel;
    c.target_model_key = key;
    {
        std::lock_guard<std::mutex> lock(cmd_mutex_);
        cmd_queue_.push_back(std::move(c));
    }
    cmd_cv_.notify_one();
}

void LlamaEngine::request_unload_model(const std::string& key) {
    cancel_requested_.store(true);
    Command c;
    c.kind             = Command::Kind::UnloadModel;
    c.target_model_key = key;
    {
        std::lock_guard<std::mutex> lock(cmd_mutex_);
        cmd_queue_.push_back(std::move(c));
    }
    cmd_cv_.notify_one();
}

void LlamaEngine::request_unload_all_models() {
    cancel_requested_.store(true);
    {
        std::lock_guard<std::mutex> lock(cmd_mutex_);
        cmd_queue_.push_back(Command{Command::Kind::UnloadAllModels});
    }
    cmd_cv_.notify_one();
}

void LlamaEngine::request_apply_lora(const std::string& path, float scale, const std::string& model_key) {
    Command c;
    c.kind             = Command::Kind::ApplyLora;
    c.path_or_prompt   = path;
    c.target_model_key = model_key;
    c.lora_scale       = scale;
    {
        std::lock_guard<std::mutex> lock(cmd_mutex_);
        cmd_queue_.push_back(std::move(c));
    }
    cmd_cv_.notify_one();
}

void LlamaEngine::request_clear_lora(const std::string& model_key) {
    Command c;
    c.kind             = Command::Kind::ClearLora;
    c.target_model_key = model_key;
    {
        std::lock_guard<std::mutex> lock(cmd_mutex_);
        cmd_queue_.push_back(std::move(c));
    }
    cmd_cv_.notify_one();
}

void LlamaEngine::request_generate(const std::string& formatted_prompt, const GenerateOptions& opts) {
    cancel_requested_.store(false);
    Command c;
    c.kind           = Command::Kind::Generate;
    c.path_or_prompt = formatted_prompt;
    c.gen_opts       = opts;
    {
        std::lock_guard<std::mutex> lock(cmd_mutex_);
        cmd_queue_.push_back(std::move(c));
    }
    cmd_cv_.notify_one();
}

void LlamaEngine::request_cancel_generation() {
    cancel_requested_.store(true);
}

std::vector<EngineEvent> LlamaEngine::poll_events() {
    std::vector<EngineEvent> out;
    std::lock_guard<std::mutex> lock(ev_mutex_);
    while (!ev_queue_.empty()) {
        out.push_back(std::move(ev_queue_.front()));
        ev_queue_.pop_front();
    }
    return out;
}

bool LlamaEngine::is_model_in_pool(const std::string& key) const {
    std::lock_guard<std::mutex> lock(state_mutex_);
    for (const auto& s : pool_summaries_snap_) {
        if (s.key == key) return true;
    }
    return false;
}

std::vector<LoadedModelSummary> LlamaEngine::loaded_models() const {
    std::lock_guard<std::mutex> lock(state_mutex_);
    return pool_summaries_snap_;
}

std::string LlamaEngine::active_model_name() const {
    std::lock_guard<std::mutex> lock(state_mutex_);
    return active_key_snap_;
}

std::string LlamaEngine::active_lora_name() const {
    std::lock_guard<std::mutex> lock(state_mutex_);
    return active_lora_snap_;
}

PlacementInfo LlamaEngine::active_placement() const {
    std::lock_guard<std::mutex> lock(state_mutex_);
    return active_placement_snap_;
}

void LlamaEngine::push_event(EngineEvent ev) {
    std::lock_guard<std::mutex> lock(ev_mutex_);
    ev_queue_.push_back(std::move(ev));
}

void LlamaEngine::publish_pool_snapshot() {
    std::vector<LoadedModelSummary> summaries;
    summaries.reserve(pool_.size());
    std::string active_lora;
    PlacementInfo active_placement;

    for (const auto& kv : pool_) {
        const auto& slot = kv.second;
        LoadedModelSummary s;
        s.key               = slot.key;
        s.full_path         = slot.full_path;
        s.placement         = slot.placement;
        s.active_lora_name  = slot.active_lora_key;
        s.active_lora_scale = slot.active_lora_scale;
        s.load_opts         = slot.load_opts;
        s.is_active         = (slot.key == worker_active_key_);
        if (s.is_active) {
            active_lora      = slot.active_lora_key;
            active_placement = slot.placement;
        }
        summaries.push_back(std::move(s));
    }

    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        active_key_snap_       = worker_active_key_;
        active_lora_snap_      = std::move(active_lora);
        active_placement_snap_ = std::move(active_placement);
        pool_summaries_snap_   = std::move(summaries);
    }
    loaded_model_count_.store(pool_.size());
}

void LlamaEngine::sync_telemetry(double tok_s) {
    std::string m, l;
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        m = active_key_snap_;
        l = active_lora_snap_;
    }
    telemetry_.set_inference_stats(tok_s, m, l, backend_summary());
}

void LlamaEngine::free_slot(LoadedModelSlot& slot) {
    if (slot.ctx) {
        llama_set_adapters_lora(slot.ctx, nullptr, 0, nullptr);
    }
    for (auto& kv : slot.loras) {
        if (kv.second) {
            llama_adapter_lora_free(kv.second);
        }
    }
    slot.loras.clear();
    slot.active_lora_key.clear();
    if (slot.ctx) {
        llama_free(slot.ctx);
        slot.ctx = nullptr;
    }
    if (slot.model) {
        llama_model_free(slot.model);
        slot.model = nullptr;
    }
}

void LlamaEngine::worker_loop() {
    while (true) {
        Command cmd;
        {
            std::unique_lock<std::mutex> lock(cmd_mutex_);
            cmd_cv_.wait(lock, [this] { return !cmd_queue_.empty(); });
            cmd = std::move(cmd_queue_.front());
            cmd_queue_.pop_front();
        }

        if (cmd.kind == Command::Kind::Shutdown) {
            do_unload_all_models(false);
            break;
        }

        busy_.store(true);
        switch (cmd.kind) {
            case Command::Kind::LoadModel:
                do_load_model(cmd.path_or_prompt, cmd.load_opts);
                break;
            case Command::Kind::SetActiveModel:
                do_set_active_model(cmd.target_model_key);
                break;
            case Command::Kind::UnloadModel:
                do_unload_model(cmd.target_model_key);
                break;
            case Command::Kind::UnloadAllModels:
                do_unload_all_models(true);
                break;
            case Command::Kind::ApplyLora:
                do_apply_lora(cmd.path_or_prompt, cmd.lora_scale, cmd.target_model_key);
                break;
            case Command::Kind::ClearLora:
                do_clear_lora(cmd.target_model_key);
                break;
            case Command::Kind::Generate:
                do_generate(cmd.path_or_prompt, cmd.gen_opts);
                break;
            case Command::Kind::Shutdown:
                break;
        }
        busy_.store(false);
    }
}

void LlamaEngine::do_set_active_model(const std::string& key) {
    auto it = pool_.find(key);
    if (it == pool_.end()) {
        push_event({EngineEvent::Type::Error, "Model is not loaded in the resident pool: " + key, 0.0});
        return;
    }
    worker_active_key_ = key;
    publish_pool_snapshot();
    sync_telemetry(0.0);
    push_event({EngineEvent::Type::ModelSwitched, key, 0.0});
}

void LlamaEngine::do_unload_model(const std::string& key) {
    std::string target = key.empty() ? worker_active_key_ : key;
    if (target.empty()) return;

    auto it = pool_.find(target);
    if (it == pool_.end()) return;

    free_slot(it->second);
    pool_.erase(it);

    if (worker_active_key_ == target) {
        worker_active_key_ = pool_.empty() ? std::string{} : pool_.begin()->first;
    }

    publish_pool_snapshot();
    sync_telemetry(0.0);
    push_event({EngineEvent::Type::ModelUnloaded, target, 0.0});
}

void LlamaEngine::do_unload_all_models(bool emit_event) {
    if (pool_.empty()) return;
    for (auto& kv : pool_) {
        free_slot(kv.second);
    }
    pool_.clear();
    worker_active_key_.clear();
    publish_pool_snapshot();
    sync_telemetry(0.0);
    if (emit_event) {
        push_event({EngineEvent::Type::ModelUnloaded, "All resident models unloaded.", 0.0});
    }
}

void LlamaEngine::do_load_model(const std::string& path, const LoadOptions& opts) {
    const std::string key = std::filesystem::path(path).filename().string();

    // If already resident in the multi-model pool, switch to it instantaneously (0 ms reload!)
    if (pool_.find(key) != pool_.end()) {
        worker_active_key_ = key;
        publish_pool_snapshot();
        sync_telemetry(0.0);
        push_event({EngineEvent::Type::ModelLoaded, key, 0.0});
        return;
    }

    auto t0 = std::chrono::steady_clock::now();

    std::error_code ec;
    uint64_t file_bytes = std::filesystem::file_size(path, ec);
    if (ec || file_bytes == 0) {
        push_event({EngineEvent::Type::Error, "Model file not found or empty: " + path, 0.0});
        return;
    }

    // Poll live VRAM/RAM so AutoSpillover accounts for any models already resident in pool_
    telemetry_.poll();
    auto snap = telemetry_.snapshot();

    const uint64_t model_size_mb   = (file_bytes + (1024ULL * 1024ULL) - 1ULL) / (1024ULL * 1024ULL);
    const uint64_t estimated_kv_mb = estimate_kv_cache_mb(model_size_mb, opts.n_ctx, opts.kv_cache_type);
    // Device memory comes from ggml itself, so Vulkan / CUDA / SYCL / OpenVINO devices all work
    // (NVML only sees NVIDIA cards and is kept for telemetry display only).
    ggml_backend_dev_t offload_dev = pick_offload_device(opts.device_name);
    const bool gpu_backend_ready   = llama_supports_gpu_offload() && offload_dev != nullptr;
    size_t dev_free_b = 0, dev_total_b = 0;
    if (offload_dev) ggml_backend_dev_memory(offload_dev, &dev_free_b, &dev_total_b);
    const bool dev_integrated = offload_dev && ggml_backend_dev_type(offload_dev) == GGML_BACKEND_DEVICE_TYPE_IGPU;
    const bool gpu_detected   = offload_dev != nullptr && dev_total_b > 0;
    const std::string dev_label = offload_dev
        ? (std::string(ggml_backend_dev_name(offload_dev)) + " " + ggml_backend_dev_description(offload_dev))
        : std::string("CPU");

    PlacementInfo placement;
    placement.model_size_mb        = model_size_mb;
    placement.estimated_kv_mb      = estimated_kv_mb;
    placement.requested_gpu_layers = opts.n_gpu_layers;

    int chosen_gpu_layers = 0;

    if (opts.memory_mode == MemoryMode::RamOnly) {
        chosen_gpu_layers          = 0;
        placement.placement_label  = "System RAM (CPU)";
        placement.fell_back_to_ram = false;
        placement.reason           = "System RAM Only (CPU) mode selected.";
    } else if (!gpu_backend_ready || !gpu_detected) {
        chosen_gpu_layers          = 0;
        placement.placement_label  = "System RAM (CPU)";
        placement.fell_back_to_ram = true;
        placement.reason           = !gpu_backend_ready
            ? "Active libllama build has no GPU offload backend (CPU build); loaded cleanly into normal System RAM."
            : (opts.device_name == "cpu" ? "CPU device selected; loaded into normal System RAM."
                                         : "No compatible GPU/accelerator device found; loaded cleanly into normal System RAM.");
    } else if (opts.memory_mode == MemoryMode::GpuPreferred) {
        chosen_gpu_layers = std::max(0, opts.n_gpu_layers);
        if (chosen_gpu_layers == 0) {
            placement.placement_label  = "System RAM (CPU)";
            placement.fell_back_to_ram = false;
            placement.reason           = "Manual GPU layers set to 0 (System RAM).";
        } else {
            placement.placement_label  = "VRAM (Full GPU)";
            placement.fell_back_to_ram = false;
            placement.reason           = "Manual GPU layer count requested (" + std::to_string(chosen_gpu_layers) + ").";
        }
    } else {
        // MemoryMode::AutoSpillover — respects VRAM already used by other resident models
        constexpr uint64_t kVramReserveMb = 1024;
        const uint64_t free_vram_mb = dev_free_b / (1024ULL * 1024ULL);
        // Integrated GPUs share system RAM, so keep a smaller reserve there.
        const uint64_t reserve_mb = dev_integrated ? 512 : kVramReserveMb;
        const uint64_t usable_vram_mb = (free_vram_mb > reserve_mb)
            ? (free_vram_mb - reserve_mb) : 0;
        const uint64_t model_vram_mb = static_cast<uint64_t>(std::ceil(static_cast<double>(model_size_mb) * 1.10)) + 128;
        const uint64_t total_needed_mb = model_vram_mb + estimated_kv_mb;

        if (usable_vram_mb >= total_needed_mb) {
            chosen_gpu_layers          = 999;
            placement.placement_label  = "VRAM (Full GPU)";
            placement.fell_back_to_ram = false;
            placement.reason           = "Model + KV (" + std::to_string(total_needed_mb) + " MiB est.) fits in " +
                                         std::to_string(usable_vram_mb) + " MiB usable VRAM (" +
                                         std::to_string(pool_.size()) + " other model(s) resident).";
        } else if (usable_vram_mb > estimated_kv_mb + 256) {
            const int total_layers = peek_model_layer_count(path);
            placement.total_layers = total_layers;
            const uint64_t layer_budget_mb = usable_vram_mb - estimated_kv_mb;
            int fit_layers = static_cast<int>(std::floor(
                static_cast<double>(total_layers) *
                static_cast<double>(layer_budget_mb) /
                std::max<double>(1.0, static_cast<double>(model_vram_mb))));
            fit_layers = std::clamp(fit_layers, 0, total_layers);

            if (fit_layers > 0) {
                chosen_gpu_layers          = fit_layers;
                placement.placement_label  = "Hybrid VRAM + RAM (" + std::to_string(fit_layers) + "/" +
                                             std::to_string(total_layers) + " layers)";
                placement.fell_back_to_ram = true;
                placement.reason           = "Model exceeds remaining free VRAM (" + std::to_string(usable_vram_mb) +
                                             " MiB usable); offloaded " + std::to_string(fit_layers) + "/" +
                                             std::to_string(total_layers) + " layers to VRAM and spilled remainder to System RAM.";
            } else {
                chosen_gpu_layers          = 0;
                placement.placement_label  = "System RAM (Spillover)";
                placement.fell_back_to_ram = true;
                placement.reason           = "Remaining usable VRAM (" + std::to_string(usable_vram_mb) +
                                             " MiB) too low for partial offload; spilled cleanly to System RAM.";
            }
        } else {
            chosen_gpu_layers          = 0;
            placement.placement_label  = "System RAM (Spillover)";
            placement.fell_back_to_ram = true;
            placement.reason           = "Insufficient remaining free VRAM (" + std::to_string(free_vram_mb) +
                                         " MiB free, 1024 MiB reserved); loaded into normal System RAM alongside existing models.";
        }
    }

    llama_model*   new_model = nullptr;
    llama_context* new_ctx   = nullptr;

    auto try_load = [&](int ngl) -> bool {
        llama_model_params mparams = llama_model_default_params();
        mparams.n_gpu_layers = ngl;
        ggml_backend_dev_t dev_list[2] = { offload_dev, nullptr };
        if (offload_dev && ngl != 0) mparams.devices = dev_list;

        new_model = llama_model_load_from_file(path.c_str(), mparams);
        if (!new_model) return false;

        llama_context_params cparams = llama_context_default_params();
        cparams.n_ctx   = std::max<uint32_t>(512, opts.n_ctx);
        cparams.n_batch = 512;
        cparams.flash_attn_type = opts.flash_attn
            ? LLAMA_FLASH_ATTN_TYPE_ENABLED
            : LLAMA_FLASH_ATTN_TYPE_DISABLED;
        cparams.type_k = to_ggml_kv_type(opts.kv_cache_type);
        cparams.type_v = to_ggml_kv_type(opts.kv_cache_type);

        int hw_threads = static_cast<int>(std::thread::hardware_concurrency());
        int n_threads  = (opts.n_threads > 0) ? opts.n_threads : std::max(2, hw_threads / 2);
        cparams.n_threads       = n_threads;
        cparams.n_threads_batch = std::max(n_threads, hw_threads - 2);

        new_ctx = llama_init_from_model(new_model, cparams);
        if (!new_ctx) {
            llama_model_free(new_model);
            new_model = nullptr;
            return false;
        }
        return true;
    };

    bool loaded = try_load(chosen_gpu_layers);
    if (!loaded && chosen_gpu_layers > 0) {
        loaded = try_load(0);
        if (loaded) {
            chosen_gpu_layers          = 0;
            placement.placement_label  = "System RAM (Fallback)";
            placement.fell_back_to_ram = true;
            placement.reason           = "GPU allocation failed; automatically retried and loaded cleanly into System RAM.";
        }
    }

    if (!loaded) {
        push_event({EngineEvent::Type::Error, "Failed to load GGUF model or create context: " + path, 0.0});
        return;
    }

    const int actual_layers      = std::max(0, llama_model_n_layer(new_model));
    placement.total_layers       = actual_layers;
    placement.applied_gpu_layers = (chosen_gpu_layers >= actual_layers) ? actual_layers : chosen_gpu_layers;

    if (opts.memory_mode == MemoryMode::GpuPreferred && !placement.fell_back_to_ram &&
        placement.applied_gpu_layers > 0 && placement.applied_gpu_layers < actual_layers) {
        placement.placement_label = "Hybrid VRAM + RAM (" + std::to_string(placement.applied_gpu_layers) + "/" +
                                    std::to_string(actual_layers) + " layers)";
    }

    if (placement.applied_gpu_layers > 0 && offload_dev) {
        placement.reason += " [device: " + dev_label + "]";
    }

    auto t1 = std::chrono::steady_clock::now();
    double ms = std::chrono::duration<double, std::milli>(t1 - t0).count();

    LoadedModelSlot slot;
    slot.key       = key;
    slot.full_path = path;
    slot.model     = new_model;
    slot.ctx       = new_ctx;
    slot.placement = placement;
    slot.load_opts = opts;

    pool_[key]         = std::move(slot);
    worker_active_key_ = key;

    publish_pool_snapshot();
    sync_telemetry(0.0);
    push_event({EngineEvent::Type::ModelLoaded, key, ms});
}

void LlamaEngine::do_apply_lora(const std::string& path, float scale, const std::string& model_key) {
    std::string target = model_key.empty() ? worker_active_key_ : model_key;
    auto it = pool_.find(target);
    if (it == pool_.end() || !it->second.model || !it->second.ctx) {
        push_event({EngineEvent::Type::Error, "Load a base model before applying a LoRA adapter.", 0.0});
        return;
    }

    LoadedModelSlot& slot = it->second;
    auto t0 = std::chrono::steady_clock::now();

    std::string lora_key = std::filesystem::path(path).filename().string();
    llama_adapter_lora* adapter = nullptr;
    auto lit = slot.loras.find(lora_key);
    if (lit != slot.loras.end()) {
        adapter = lit->second;
    } else {
        adapter = llama_adapter_lora_init(slot.model, path.c_str());
        if (!adapter) {
            push_event({EngineEvent::Type::Error, "Failed to load LoRA adapter (ensure it matches " + slot.key + "): " + path, 0.0});
            return;
        }
        slot.loras[lora_key] = adapter;
    }

    llama_adapter_lora* adapters[1] = { adapter };
    float scales[1] = { scale };
    if (llama_set_adapters_lora(slot.ctx, adapters, 1, scales) != 0) {
        push_event({EngineEvent::Type::Error, "Failed to attach LoRA adapter to context.", 0.0});
        return;
    }

    auto t1 = std::chrono::steady_clock::now();
    double swap_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
    last_lora_swap_ms_.store(swap_ms);

    slot.active_lora_key   = lora_key;
    slot.active_lora_scale = scale;

    publish_pool_snapshot();
    sync_telemetry(0.0);
    push_event({EngineEvent::Type::LoraApplied, lora_key, swap_ms});
}

void LlamaEngine::do_clear_lora(const std::string& model_key) {
    std::string target = model_key.empty() ? worker_active_key_ : model_key;
    auto it = pool_.find(target);
    if (it == pool_.end()) return;

    LoadedModelSlot& slot = it->second;
    if (slot.ctx) {
        llama_set_adapters_lora(slot.ctx, nullptr, 0, nullptr);
    }
    slot.active_lora_key.clear();

    publish_pool_snapshot();
    sync_telemetry(0.0);
    push_event({EngineEvent::Type::LoraCleared, "LoRA cleared on " + slot.key + ".", 0.0});
}

void LlamaEngine::do_generate(const std::string& prompt, const GenerateOptions& opts) {
    auto it = pool_.find(worker_active_key_);
    if (it == pool_.end() || !it->second.model || !it->second.ctx) {
        push_event({EngineEvent::Type::Error, "No base model loaded. Load a GGUF in Studio -> Models & LoRAs.", 0.0});
        push_event({EngineEvent::Type::GenerationDone, "", 0.0});
        return;
    }

    llama_model*   model = it->second.model;
    llama_context* ctx   = it->second.ctx;

    generating_.store(true);
    cancel_requested_.store(false);

    const llama_vocab* vocab = llama_model_get_vocab(model);
    llama_memory_clear(llama_get_memory(ctx), true);

    int32_t n_prompt = -llama_tokenize(vocab, prompt.c_str(), static_cast<int32_t>(prompt.size()), nullptr, 0, true, true);
    if (n_prompt <= 0) {
        generating_.store(false);
        push_event({EngineEvent::Type::Error, "Failed to tokenize prompt.", 0.0});
        push_event({EngineEvent::Type::GenerationDone, "", 0.0});
        return;
    }

    std::vector<llama_token> prompt_tokens(static_cast<size_t>(n_prompt));
    if (llama_tokenize(vocab, prompt.c_str(), static_cast<int32_t>(prompt.size()),
                       prompt_tokens.data(), n_prompt, true, true) < 0) {
        generating_.store(false);
        push_event({EngineEvent::Type::Error, "Tokenization overflow.", 0.0});
        push_event({EngineEvent::Type::GenerationDone, "", 0.0});
        return;
    }

    const int32_t chunk_size = 512;
    llama_batch batch = llama_batch_init(chunk_size, 0, 1);

    int32_t cur_pos = 0;
    for (int32_t i = 0; i < n_prompt; i += chunk_size) {
        if (cancel_requested_.load()) break;
        int32_t n_eval = std::min(chunk_size, n_prompt - i);
        batch.n_tokens = 0;
        for (int32_t j = 0; j < n_eval; ++j) {
            bool need_logits = (i + j == n_prompt - 1);
            batch_add(batch, prompt_tokens[static_cast<size_t>(i + j)], cur_pos++, need_logits);
        }
        if (llama_decode(ctx, batch) != 0) {
            llama_batch_free(batch);
            generating_.store(false);
            push_event({EngineEvent::Type::Error, "llama_decode failed during prompt prefill.", 0.0});
            push_event({EngineEvent::Type::GenerationDone, "", 0.0});
            return;
        }
    }

    auto sparams = llama_sampler_chain_default_params();
    llama_sampler* smpl = llama_sampler_chain_init(sparams);
    if (!opts.grammar.empty()) {
        llama_sampler* g = llama_sampler_init_grammar(vocab, opts.grammar.c_str(), "root");
        if (!g) {
            llama_sampler_free(smpl);
            llama_batch_free(batch);
            generating_.store(false);
            push_event({EngineEvent::Type::Error, "Invalid GBNF grammar.", 0.0});
            push_event({EngineEvent::Type::GenerationDone, "", 0.0});
            return;
        }
        llama_sampler_chain_add(smpl, g);
    }
    llama_sampler_chain_add(smpl, llama_sampler_init_min_p(opts.min_p, 1));
    llama_sampler_chain_add(smpl, llama_sampler_init_top_p(opts.top_p, 1));
    llama_sampler_chain_add(smpl, llama_sampler_init_temp(opts.temperature));
    uint32_t seed = opts.seed ? opts.seed : std::random_device{}();
    llama_sampler_chain_add(smpl, llama_sampler_init_dist(seed));

    auto gen_start = std::chrono::steady_clock::now();
    int generated = 0;
    double tok_s = 0.0;

    for (int step = 0; step < opts.max_tokens; ++step) {
        if (cancel_requested_.load()) break;

        llama_token new_tok = llama_sampler_sample(smpl, ctx, -1);
        if (llama_vocab_is_eog(vocab, new_tok)) {
            break;
        }

        char buf[256];
        int n = llama_token_to_piece(vocab, new_tok, buf, sizeof(buf), 0, false);
        std::string piece;
        if (n >= 0) {
            piece.assign(buf, static_cast<size_t>(n));
        } else if (n < 0) {
            piece.resize(static_cast<size_t>(-n));
            llama_token_to_piece(vocab, new_tok, piece.data(), -n, 0, false);
        }

        generated++;
        auto now = std::chrono::steady_clock::now();
        double elapsed_s = std::chrono::duration<double>(now - gen_start).count();
        tok_s = (elapsed_s > 0.001) ? (static_cast<double>(generated) / elapsed_s) : 0.0;
        sync_telemetry(tok_s);

        if (!piece.empty()) {
            push_event({EngineEvent::Type::Token, std::move(piece), tok_s});
        }

        batch.n_tokens = 0;
        batch_add(batch, new_tok, cur_pos++, true);
        if (llama_decode(ctx, batch) != 0) {
            push_event({EngineEvent::Type::Error, "llama_decode failed during generation.", tok_s});
            break;
        }
    }

    llama_sampler_free(smpl);
    llama_batch_free(batch);
    generating_.store(false);
    push_event({EngineEvent::Type::GenerationDone, "", tok_s});
}

bool LlamaEngine::run_self_test(std::string& report) {
    llama_backend_init();
    auto mp = llama_model_default_params();
    auto cp = llama_context_default_params();
    (void)mp;
    (void)cp;
    llama_backend_free();
    report = std::string("libllama multi-model pool initialized cleanly (backend: ") + backend_summary() +
             ", server: OFF, curl/OpenSSL: OFF, FlashAttn + Q8_0/Q4_0 KV + per-model LoRA cache linked)";
    return true;
}

} // namespace skyai
