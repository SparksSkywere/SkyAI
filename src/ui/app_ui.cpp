#include "ui/app_ui.hpp"

#include "imgui.h"
#include <nlohmann/json.hpp>
#include <fstream>

#include <algorithm>
#include <cfloat>
#include <cstdio>
#include <cstring>
#include <filesystem>

namespace fs = std::filesystem;

namespace skyai {

namespace {

std::string format_bytes(uint64_t bytes) {
    char buf[64];
    if (bytes >= 1024ULL * 1024ULL * 1024ULL) {
        std::snprintf(buf, sizeof(buf), "%.2f GB", static_cast<double>(bytes) / (1024.0 * 1024.0 * 1024.0));
    } else if (bytes >= 1024ULL * 1024ULL) {
        std::snprintf(buf, sizeof(buf), "%.1f MB", static_cast<double>(bytes) / (1024.0 * 1024.0));
    } else {
        std::snprintf(buf, sizeof(buf), "%llu KB", static_cast<unsigned long long>(bytes / 1024ULL));
    }
    return buf;
}

std::string short_timestamp(const std::string& iso) {
    if (iso.size() >= 16) {
        std::string out = iso.substr(0, 16);
        if (out[10] == 'T') out[10] = ' ';
        return out;
    }
    return iso;
}

std::string short_model_badge(const std::string& filename) {
    if (filename.empty()) return "No model";
    std::string s = filename;
    if (s.size() > 5 && s.substr(s.size() - 5) == ".gguf") {
        s.resize(s.size() - 5);
    }
    if (s.size() > 22) {
        s = s.substr(0, 20) + "..";
    }
    return s;
}

// Pixel-accurate ellipsis truncation so sidebar/header labels never collide with adjacent buttons
std::string fit_label_to_width(const std::string& text, float max_px) {
    if (max_px <= 16.0f || text.empty()) return "";
    if (ImGui::CalcTextSize(text.c_str()).x <= max_px) return text;
    const char* ell = "...";
    float ell_w = ImGui::CalcTextSize(ell).x;
    if (ell_w >= max_px) return ell;

    size_t lo = 0;
    size_t hi = text.size();
    while (lo < hi) {
        size_t mid = (lo + hi + 1) / 2;
        std::string sub = text.substr(0, mid);
        if (ImGui::CalcTextSize(sub.c_str()).x + ell_w <= max_px) {
            lo = mid;
        } else {
            hi = mid - 1;
        }
    }
    // Avoid splitting a multi-byte UTF-8 sequence in the middle
    while (lo > 0 && (static_cast<unsigned char>(text[lo]) & 0xC0) == 0x80) {
        --lo;
    }
    return text.substr(0, lo) + ell;
}

int std_string_resize_callback(ImGuiInputTextCallbackData* data) {
    if (data->EventFlag == ImGuiInputTextFlags_CallbackResize) {
        auto* str = static_cast<std::string*>(data->UserData);
        str->resize(static_cast<size_t>(data->BufTextLen));
        data->Buf = str->data();
    }
    return 0;
}

bool input_text_str(const char* label, std::string& str, ImGuiInputTextFlags flags = 0) {
    flags |= ImGuiInputTextFlags_CallbackResize;
    return ImGui::InputText(label, str.data(), str.capacity() + 1, flags, std_string_resize_callback, &str);
}

bool input_text_multiline_str(const char* label, std::string& str, const ImVec2& size, ImGuiInputTextFlags flags = 0) {
    flags |= ImGuiInputTextFlags_CallbackResize;
    return ImGui::InputTextMultiline(label, str.data(), str.capacity() + 1, size, flags, std_string_resize_callback, &str);
}

ImVec4 placement_badge_color(const std::string& label) {
    if (label.find("Full GPU") != std::string::npos) {
        return ImVec4(0.14f, 0.52f, 0.28f, 1.0f);
    }
    if (label.find("Hybrid") != std::string::npos) {
        return ImVec4(0.68f, 0.46f, 0.14f, 1.0f);
    }
    return ImVec4(0.18f, 0.45f, 0.68f, 1.0f);
}

} // namespace

AppUI::AppUI(const std::string& workspace_root, Telemetry& telemetry, LlamaEngine& engine)
    : workspace_root_(workspace_root),
      telemetry_(telemetry),
      engine_(engine),
      store_(workspace_root),
      project_store_(workspace_root),
      downloader_(workspace_root),
      flow_runner_(engine, store_, workspace_root),
      trainer_(workspace_root),
      last_telemetry_poll_(std::chrono::steady_clock::now()) {
    store_.ensure_directories();
    project_store_.ensure_directories();
    store_.seed_defaults_if_empty();
    rescan_models();
    reload_store();
    reload_projects();

    // Restore last bot & conversation from state.json
    AppState st = store_.load_state();
    mcp_enabled_ = st.mcp_enabled;
    std::string initial_bot = st.last_bot_id;
    bool found_bot = std::any_of(bots_.begin(), bots_.end(), [&](const BotProfile& b) { return b.id == initial_bot; });
    if (!found_bot && !bots_.empty()) {
        initial_bot = bots_.front().id;
    }

    if (!initial_bot.empty()) {
        active_bot_id_ = initial_bot;
        current_chats_ = store_.list_chats(active_bot_id_);

        bool restored_chat = false;
        if (!st.last_chat_id.empty()) {
            bool found_chat = std::any_of(current_chats_.begin(), current_chats_.end(),
                                          [&](const SavedChat& c) { return c.id == st.last_chat_id; });
            if (found_chat) {
                open_chat(st.last_chat_id);
                restored_chat = true;
            }
        }
        if (!restored_chat) {
            auto it = std::find_if(current_chats_.begin(), current_chats_.end(),
                                   [](const SavedChat& c) { return !c.archived; });
            if (it != current_chats_.end()) {
                open_chat(it->id);
            } else {
                start_new_chat();
            }
        }
    }

    if (!skills_.empty()) {
        selected_skill_slug_ = skills_.front().slug;
        editor_skill_        = skills_.front();
    }
}

AppUI::~AppUI() {
    if (tool_worker_.joinable()) {
        tool_worker_.join();
    }
    if (learn_worker_.joinable()) {
        learn_worker_.join();
    }
}

void AppUI::on_shutdown() {
    if (tool_worker_.joinable()) {
        tool_worker_.join();
    }
    if (learn_worker_.joinable()) {
        learn_worker_.join();
    }
    if (active_chat_has_id_ && !active_bot_id_.empty()) {
        std::string err;
        store_.save_chat(active_chat_, &err);
    }
    persist_state();
}

void AppUI::apply_theme() {
    ImGui::StyleColorsDark();
    ImGuiStyle& style = ImGui::GetStyle();
    style.WindowRounding    = 6.0f;
    style.ChildRounding     = 6.0f;
    style.FrameRounding     = 5.0f;
    style.GrabRounding      = 4.0f;
    style.TabRounding       = 5.0f;
    style.WindowPadding     = ImVec2(12.0f, 10.0f);
    style.FramePadding      = ImVec2(8.0f, 5.0f);
    style.ItemSpacing       = ImVec2(8.0f, 7.0f);

    ImVec4* c = style.Colors;
    c[ImGuiCol_WindowBg]         = ImVec4(0.08f, 0.09f, 0.11f, 1.00f);
    c[ImGuiCol_ChildBg]          = ImVec4(0.11f, 0.12f, 0.15f, 1.00f);
    c[ImGuiCol_FrameBg]          = ImVec4(0.15f, 0.17f, 0.21f, 1.00f);
    c[ImGuiCol_FrameBgHovered]   = ImVec4(0.20f, 0.24f, 0.30f, 1.00f);
    c[ImGuiCol_Button]           = ImVec4(0.16f, 0.42f, 0.62f, 1.00f);
    c[ImGuiCol_ButtonHovered]    = ImVec4(0.22f, 0.52f, 0.75f, 1.00f);
    c[ImGuiCol_ButtonActive]     = ImVec4(0.12f, 0.35f, 0.54f, 1.00f);
    c[ImGuiCol_Tab]              = ImVec4(0.13f, 0.15f, 0.19f, 1.00f);
    c[ImGuiCol_TabHovered]       = ImVec4(0.22f, 0.52f, 0.75f, 0.85f);
    c[ImGuiCol_TabSelected]      = ImVec4(0.16f, 0.42f, 0.62f, 1.00f);
    c[ImGuiCol_Header]           = ImVec4(0.16f, 0.42f, 0.62f, 0.65f);
    c[ImGuiCol_PlotHistogram]    = ImVec4(0.22f, 0.68f, 0.82f, 1.00f);
}

void AppUI::rescan_models() {
    auto scan_dir = [](const fs::path& dir, bool is_lora) {
        std::vector<LocalModelEntry> list;
        std::error_code ec;
        if (!fs::exists(dir, ec)) return list;
        for (const auto& entry : fs::directory_iterator(dir, ec)) {
            if (!entry.is_regular_file(ec)) continue;
            auto ext = entry.path().extension().string();
            std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
            if (ext != ".gguf") continue;

            LocalModelEntry item;
            item.filename   = entry.path().filename().string();
            item.full_path  = entry.path().string();
            item.size_bytes = entry.file_size(ec);
            item.is_lora    = is_lora;
            item.inspection = GgufInspector::inspect_file(item.full_path, false);
            list.push_back(std::move(item));
        }
        std::sort(list.begin(), list.end(), [](const LocalModelEntry& a, const LocalModelEntry& b) {
            return a.filename < b.filename;
        });
        return list;
    };

    base_models_   = scan_dir(fs::path(workspace_root_) / "models" / "base", false);
    lora_adapters_ = scan_dir(fs::path(workspace_root_) / "models" / "loras", true);
    embedding_models_ = scan_dir(fs::path(workspace_root_) / "models" / "embeddings", false);
}

void AppUI::reload_store() {
    bots_   = store_.list_bots();
    skills_ = store_.list_skills();
    if (!active_bot_id_.empty()) {
        current_chats_ = store_.list_chats(active_bot_id_);
    } else {
        current_chats_.clear();
    }
}

void AppUI::reload_projects() {
    projects_ = project_store_.list_projects();
    if (!selected_project_id_.empty()) {
        auto it = std::find_if(projects_.begin(), projects_.end(),
                               [&](const ProjectProfile& p) { return p.id == selected_project_id_; });
        if (it != projects_.end()) {
            editor_project_               = *it;
            editor_project_knowledge_     = project_store_.load_knowledge(it->id);
            selected_project_checkpoints_ = project_store_.list_checkpoints(it->id);
        } else {
            selected_project_id_.clear();
            editor_project_knowledge_.clear();
            selected_project_checkpoints_.clear();
        }
    } else if (!projects_.empty() && !editing_new_project_) {
        selected_project_id_          = projects_.front().id;
        editor_project_               = projects_.front();
        editor_project_knowledge_     = project_store_.load_knowledge(selected_project_id_);
        selected_project_checkpoints_ = project_store_.list_checkpoints(selected_project_id_);
    }
}

const ProjectProfile* AppUI::active_project() const {
    if (active_chat_.project_id.empty()) return nullptr;
    for (const auto& p : projects_) {
        if (p.id == active_chat_.project_id) return &p;
    }
    return nullptr;
}

std::string AppUI::build_effective_system_prompt(const BotProfile& bot) const {
    const ProjectProfile* proj = active_project();
    std::string proj_excerpt;
    std::string proj_root;
    if (proj) {
        proj_excerpt = project_store_.knowledge_excerpt(proj->id, 2400);
        proj_root    = proj->root_path;
    }
    return BotStore::compose_effective_system_prompt(
        bot, skills_, global_web_armed_, proj_excerpt, proj_root);
}

void AppUI::launch_learn_project_async(const std::string& project_id) {
    if (project_id.empty() || learn_running_.load()) return;
    if (learn_worker_.joinable()) {
        learn_worker_.join();
    }
    std::string ws_root = workspace_root_;
    learning_project_id_ = project_id;
    learn_running_.store(true);
    status_banner_  = "Learning workspace '" + project_id + "'...";
    project_status_ = "Scanning codebase natively (0 tokens)...";

    learn_worker_ = std::thread([this, ws_root, project_id]() {
        ProjectStore local_ps(ws_root);
        std::string md;
        std::string err;
        bool ok = local_ps.learn_workspace(project_id, md, &err);
        {
            std::lock_guard<std::mutex> lk(learn_res_mutex_);
            learn_res_ready_      = true;
            learn_res_ok_         = ok;
            learn_res_project_id_ = project_id;
            learn_res_msg_        = ok ? "Workspace knowledge.md updated." : ("Learn failed: " + err);
        }
        learn_running_.store(false);
    });
}

void AppUI::poll_learn_results() {
    bool ready = false;
    bool ok = false;
    std::string pid;
    std::string msg;
    {
        std::lock_guard<std::mutex> lk(learn_res_mutex_);
        if (!learn_res_ready_) return;
        ready = true;
        ok    = learn_res_ok_;
        pid   = learn_res_project_id_;
        msg   = learn_res_msg_;
        learn_res_ready_ = false;
    }
    if (ready) {
        reload_projects();
        project_status_ = msg;
        status_banner_  = ok ? ("Learned project '" + pid + "'.") : msg;
    }
}

void AppUI::save_named_checkpoint(const std::string& name, const std::string& summary) {
    ChatCheckpoint cp;
    cp.id                = BotStore::make_unique_id("cp");
    cp.name              = name.empty() ? "Checkpoint" : name;
    cp.timestamp         = BotStore::now_iso8601_utc();
    cp.summary           = summary;
    cp.messages_snapshot = active_chat_.messages;
    cp.message_count     = cp.messages_snapshot.size();
    cp.compacted_summary = active_chat_.compacted_summary;
    cp.compacted_up_to   = active_chat_.compacted_up_to;

    active_chat_.checkpoints.push_back(cp);
    save_active_chat();

    if (!active_chat_.project_id.empty()) {
        ProjectCheckpoint pcp;
        pcp.id                = cp.id;
        pcp.name              = cp.name;
        pcp.chat_id           = active_chat_.id;
        pcp.bot_id            = active_chat_.bot_id;
        pcp.timestamp         = cp.timestamp;
        pcp.summary           = cp.summary;
        pcp.messages_snapshot = cp.messages_snapshot;
        pcp.message_count     = cp.message_count;
        pcp.compacted_summary = cp.compacted_summary;
        pcp.compacted_up_to   = cp.compacted_up_to;
        std::string err;
        project_store_.save_checkpoint(active_chat_.project_id, pcp, &err);
        reload_projects();
    }
    status_banner_ = "Saved checkpoint '" + cp.name + "'.";
}

void AppUI::restore_checkpoint(const ChatCheckpoint& cp) {
    if (engine_.is_generating() || tool_running_.load()) return;
    clear_pending_tools();
    web_tainted_turn_              = false;
    active_chat_.messages          = cp.messages_snapshot;
    active_chat_.compacted_summary = cp.compacted_summary;
    active_chat_.compacted_up_to   = std::min(cp.compacted_up_to, active_chat_.messages.size());
    save_active_chat();
    scroll_to_bottom_ = true;
    status_banner_    = "Restored checkpoint '" + cp.name + "' (" + std::to_string(active_chat_.messages.size()) + " msgs).";
}

const BotProfile* AppUI::active_bot() const {
    for (const auto& b : bots_) {
        if (b.id == active_bot_id_) return &b;
    }
    return nullptr;
}

BotProfile* AppUI::active_bot_mut() {
    for (auto& b : bots_) {
        if (b.id == active_bot_id_) return &b;
    }
    return nullptr;
}

std::string AppUI::find_model_path(const std::string& filename, bool is_lora) const {
    if (filename.empty()) return {};
    const auto& list = is_lora ? lora_adapters_ : base_models_;
    for (const auto& item : list) {
        if (item.filename == filename) return item.full_path;
    }
    fs::path fallback = fs::path(workspace_root_) / "models" / (is_lora ? "loras" : "base") / filename;
    std::error_code ec;
    if (fs::exists(fallback, ec)) return fallback.string();
    return {};
}

void AppUI::persist_state() {
    AppState st;
    st.last_bot_id  = active_bot_id_;
    st.last_chat_id = active_chat_has_id_ ? active_chat_.id : std::string{};
    st.mcp_enabled  = mcp_enabled_;
    std::string err;
    if (!store_.save_state(st, &err) && !err.empty()) {
        status_banner_ = "Save error (state.json): " + err;
    }
}

void AppUI::sync_lora_for_bot(const BotProfile& bot) {
    if (bot.model_file.empty() || !engine_.is_model_in_pool(bot.model_file)) return;
    if (!bot.lora_file.empty()) {
        std::string lpath = find_model_path(bot.lora_file, true);
        if (!lpath.empty()) {
            engine_.request_apply_lora(lpath, bot.lora_scale, bot.model_file);
        }
    } else {
        engine_.request_clear_lora(bot.model_file);
    }
}

void AppUI::select_bot(const std::string& bot_id, bool auto_sync_model) {
    if (engine_.is_generating() || tool_running_.load()) return;
    clear_pending_tools();
    active_bot_id_ = bot_id;
    current_chats_ = store_.list_chats(bot_id);

    auto active_it = std::find_if(current_chats_.begin(), current_chats_.end(),
                                  [](const SavedChat& c) { return !c.archived; });
    if (active_it != current_chats_.end()) {
        open_chat(active_it->id);
    } else {
        start_new_chat();
    }

    // Instant 0 ms model switch when the bot's model is already resident in the multi-model pool
    if (auto_sync_model) {
        if (const BotProfile* bot = active_bot()) {
            if (!bot->model_file.empty() && engine_.is_model_in_pool(bot->model_file)) {
                if (engine_.active_model_name() != bot->model_file) {
                    engine_.request_set_active_model(bot->model_file);
                }
                sync_lora_for_bot(*bot);
            }
        }
    }

    persist_state();
}

void AppUI::start_new_chat() {
    if (engine_.is_generating() || tool_running_.load() || active_bot_id_.empty()) return;
    clear_pending_tools();
    web_tainted_turn_ = false;
    active_chat_          = SavedChat{};
    active_chat_.id       = BotStore::make_unique_id("chat");
    active_chat_.bot_id   = active_bot_id_;
    active_chat_.title    = "New Chat";
    active_chat_.archived = false;
    active_chat_has_id_   = true;
    // Persist immediately to disk so the new conversation is saved right away
    save_active_chat();
}

void AppUI::open_chat(const std::string& chat_id) {
    if (engine_.is_generating() || tool_running_.load()) return;
    clear_pending_tools();
    web_tainted_turn_ = false;
    SavedChat loaded;
    if (store_.load_chat(active_bot_id_, chat_id, loaded)) {
        active_chat_        = std::move(loaded);
        active_chat_has_id_ = true;
        scroll_to_bottom_   = true;
        persist_state();
    }
}

void AppUI::save_active_chat() {
    if (active_bot_id_.empty()) return;
    active_chat_.bot_id = active_bot_id_;
    if (!active_chat_has_id_ || active_chat_.id.empty()) {
        active_chat_.id     = BotStore::make_unique_id("chat");
        active_chat_has_id_ = true;
    }
    std::string err;
    if (store_.save_chat(active_chat_, &err)) {
        current_chats_ = store_.list_chats(active_bot_id_);
        persist_state();
    } else if (!err.empty()) {
        status_banner_ = "Save error: " + err;
    }
}

void AppUI::load_model_for_bot(const BotProfile& bot) {
    if (bot.model_file.empty() || engine_.is_busy()) return;

    // Already resident in pool? Switch instantaneously!
    if (engine_.is_model_in_pool(bot.model_file)) {
        engine_.request_set_active_model(bot.model_file);
        sync_lora_for_bot(bot);
        return;
    }

    std::string full_path = find_model_path(bot.model_file, false);
    if (full_path.empty()) {
        status_banner_ = "Model not found in models/base/: " + bot.model_file;
        return;
    }

    LoadOptions opts = load_opts_;
    opts.memory_mode  = BotStore::memory_mode_from_string(bot.memory_mode);
    opts.n_gpu_layers = bot.n_gpu_layers;
    opts.n_ctx        = static_cast<uint32_t>(std::max(512, bot.ctx_size));

    pending_lora_model_ = bot.model_file;
    pending_lora_file_  = bot.lora_file;
    pending_lora_scale_ = bot.lora_scale;
    pending_lora_clear_ = bot.lora_file.empty();

    engine_.request_load_model(full_path, opts);
}

void AppUI::clear_pending_tools() {
    pending_tool_queue_.clear();
    waiting_tool_approval_  = false;
    need_followup_generate_ = false;
    consecutive_tool_steps_ = 0;
}

void AppUI::start_generation_for_active_chat() {
    const BotProfile* bot = active_bot();
    if (!bot || !engine_.is_model_loaded() || engine_.is_generating()) return;

    std::string effective_sys = build_effective_system_prompt(*bot);
    PromptWindow win = ContextManager::build_prompt_window(
        effective_sys, active_chat_, bot->ctx_size, bot->max_tokens, false);
    if (win.stats.was_auto_compacted) {
        save_active_chat();
        status_banner_ = "Auto-compacted context (" + std::to_string(win.stats.compacted_count) + " older msgs).";
    }

    std::string formatted = format_with_builtin_template(
        static_cast<BuiltinTemplate>(bot->template_preset), effective_sys, win.messages);

    SavedMessage asst_msg;
    asst_msg.role       = "assistant";
    asst_msg.timestamp  = BotStore::now_iso8601_utc();
    asst_msg.model_used = engine_.active_model_name();
    active_chat_.messages.push_back(std::move(asst_msg));
    scroll_to_bottom_ = true;

    GenerateOptions gopts;
    gopts.temperature = bot->temperature;
    gopts.max_tokens  = bot->max_tokens;
    engine_.request_generate(formatted, gopts);
}

void AppUI::launch_tool_async(const ToolCall& call) {
    const BotProfile* bot = active_bot();
    if (!bot) return;
    if (tool_worker_.joinable()) {
        tool_worker_.join();
    }
    BotProfile bot_copy = *bot;
    ToolExecutionContext ctx;
    ctx.workspace_root   = workspace_root_;
    ctx.active_chat_id   = active_chat_.id;
    ctx.global_web_armed = global_web_armed_;
    if (const ProjectProfile* proj = active_project()) {
        ctx.active_project_id   = proj->id;
        ctx.active_project_root = proj->root_path;
    }

    running_tool_name_ = call.tool;
    tool_running_.store(true);
    status_banner_ = "Running " + call.tool + "...";

    tool_worker_ = std::thread([this, call, bot_copy, ctx]() mutable {
        BotStore local_store(ctx.workspace_root);
        ToolResult res = ToolEngine::execute_tool(call, local_store, bot_copy, ctx);
        {
            std::lock_guard<std::mutex> lk(tool_res_mutex_);
            completed_tool_results_.push_back(std::move(res));
        }
        tool_running_.store(false);
    });
}

void AppUI::dispatch_next_pending_tool() {
    if (tool_running_.load() || waiting_tool_approval_) return;
    const BotProfile* bot = active_bot();
    if (!bot) {
        clear_pending_tools();
        return;
    }

    const bool has_project = (active_project() != nullptr);

    while (!pending_tool_queue_.empty()) {
        const ToolCall& next = pending_tool_queue_.front();
        if (!ToolEngine::is_tool_allowed(*bot, next.tool, global_web_armed_, has_project)) {
            if (ToolEngine::is_web_tool(next.tool)) {
                ToolEngine::log_web_audit(workspace_root_, bot->id, next.tool,
                                          ToolEngine::describe_tool_target(next), "blocked");
            }
            SavedMessage tm;
            tm.role      = "tool";
            tm.timestamp = BotStore::now_iso8601_utc();
            tm.content   = "[" + next.tool + "] Blocked — enable required permission (Bot Settings / Web Armed / Project).";
            active_chat_.messages.push_back(std::move(tm));
            save_active_chat();
            scroll_to_bottom_ = true;
            pending_tool_queue_.pop_front();
            need_followup_generate_ = true;
            continue;
        }

        bool force_manual = ToolEngine::is_web_tool(next.tool) ||
                            (web_tainted_turn_ && ToolEngine::is_sensitive_after_web_taint(next.tool));

        bool auto_run = !force_manual &&
                        (bot->auto_approve_tools || ToolEngine::is_read_only_tool(next.tool));
        if (auto_run) {
            ToolCall call = pending_tool_queue_.front();
            pending_tool_queue_.pop_front();
            launch_tool_async(call);
            return;
        } else {
            waiting_tool_approval_ = true;
            scroll_to_bottom_      = true;
            status_banner_         = "Approve tool: " + next.tool;
            return;
        }
    }

    // Queue empty: trigger follow-up assistant turn if tools ran and we're under step cap
    if (need_followup_generate_) {
        need_followup_generate_ = false;
        if (consecutive_tool_steps_ < 6 && engine_.is_model_loaded() && !engine_.is_generating()) {
            ++consecutive_tool_steps_;
            start_generation_for_active_chat();
        } else if (consecutive_tool_steps_ >= 6) {
            status_banner_ = "Stopped after 6 tool steps.";
        }
    }
}

void AppUI::poll_tool_results() {
    std::deque<ToolResult> done;
    {
        std::lock_guard<std::mutex> lk(tool_res_mutex_);
        if (completed_tool_results_.empty()) return;
        done.swap(completed_tool_results_);
    }

    bool any_config_changed  = false;
    bool any_project_changed = false;
    for (const auto& r : done) {
        SavedMessage tm;
        tm.role      = "tool";
        tm.timestamp = BotStore::now_iso8601_utc();
        tm.content   = "[" + r.tool + (r.ok ? " — OK" : " — ERROR") + "]\n" + r.output;
        active_chat_.messages.push_back(std::move(tm));
        if (r.config_changed)  any_config_changed  = true;
        if (r.project_changed) any_project_changed = true;
        if (r.is_web_content)  web_tainted_turn_   = true;
        if (r.checkpoint_requested && r.ok) {
            save_named_checkpoint(r.checkpoint_name, r.checkpoint_summary);
        }
        status_banner_ = r.tool + (r.ok ? " done." : " failed.");
    }
    save_active_chat();
    scroll_to_bottom_ = true;

    if (any_project_changed) {
        reload_projects();
    }

    if (any_config_changed) {
        reload_store();
        if (!selected_skill_slug_.empty()) {
            auto it = std::find_if(skills_.begin(), skills_.end(),
                                   [&](const SkillDef& s) { return s.slug == selected_skill_slug_; });
            if (it != skills_.end()) editor_skill_ = *it;
        }
    }

    need_followup_generate_ = true;
    dispatch_next_pending_tool();
}

void AppUI::process_engine_events() {
    auto events = engine_.poll_events();
    for (const auto& ev : events) {
        switch (ev.type) {
            case EngineEvent::Type::Info:
                status_banner_ = ev.text;
                break;
            case EngineEvent::Type::Error:
                status_banner_ = "Error: " + ev.text;
                break;
            case EngineEvent::Type::ModelLoaded: {
                auto p = engine_.active_placement();
                char buf[256];
                if (ev.metric_ms_or_tps <= 0.1) {
                    std::snprintf(buf, sizeof(buf), "Active: %s", ev.text.c_str());
                } else {
                    std::snprintf(buf, sizeof(buf), "Loaded %s (%.0f ms)", ev.text.c_str(), ev.metric_ms_or_tps);
                }
                status_banner_ = buf;

                // Apply any pending bot LoRA once its base model finishes loading
                if (!pending_lora_model_.empty() && pending_lora_model_ == ev.text) {
                    if (!pending_lora_file_.empty()) {
                        std::string lpath = find_model_path(pending_lora_file_, true);
                        if (!lpath.empty()) {
                            engine_.request_apply_lora(lpath, pending_lora_scale_, ev.text);
                        }
                    } else if (pending_lora_clear_) {
                        engine_.request_clear_lora(ev.text);
                    }
                    pending_lora_model_.clear();
                    pending_lora_file_.clear();
                    pending_lora_clear_ = false;
                }
                break;
            }
            case EngineEvent::Type::ModelSwitched: {
                auto p = engine_.active_placement();
                char buf[220];
                std::snprintf(buf, sizeof(buf), "Active: %s", ev.text.c_str());
                status_banner_ = buf;
                break;
            }
            case EngineEvent::Type::ModelUnloaded: {
                char buf[200];
                std::snprintf(buf, sizeof(buf), "Unloaded %s", ev.text.c_str());
                status_banner_ = buf;
                break;
            }
            case EngineEvent::Type::LoraApplied: {
                char buf[192];
                std::snprintf(buf, sizeof(buf), "LoRA: %s (%.1f ms)", ev.text.c_str(), ev.metric_ms_or_tps);
                status_banner_ = buf;
                break;
            }
            case EngineEvent::Type::LoraCleared:
                status_banner_ = ev.text;
                break;
            case EngineEvent::Type::Token:
                if (!active_chat_.messages.empty() && active_chat_.messages.back().role == "assistant") {
                    active_chat_.messages.back().content += ev.text;
                    if (ev.metric_ms_or_tps > 0.0) {
                        active_chat_.messages.back().tok_per_sec = ev.metric_ms_or_tps;
                    }
                    scroll_to_bottom_ = true;
                }
                break;
            case EngineEvent::Type::GenerationDone: {
                std::string finished_text;
                if (!active_chat_.messages.empty() && active_chat_.messages.back().role == "assistant") {
                    if (ev.metric_ms_or_tps > 0.0) {
                        active_chat_.messages.back().tok_per_sec = ev.metric_ms_or_tps;
                    }
                    if (active_chat_.messages.back().model_used.empty()) {
                        active_chat_.messages.back().model_used = engine_.active_model_name();
                    }
                    finished_text = active_chat_.messages.back().content;
                    save_active_chat();
                }
                if (ev.metric_ms_or_tps > 0.0) {
                    char buf[128];
                    std::snprintf(buf, sizeof(buf), "Done (%.1f tok/s)", ev.metric_ms_or_tps);
                    status_banner_ = buf;
                }
                // Check for <tool_call> blocks in the finished assistant reply
                if (const BotProfile* bot = active_bot(); bot && (bot->allow_self_config || bot->allow_pc_control)) {
                    auto calls = ToolEngine::parse_tool_calls(finished_text);
                    if (!calls.empty()) {
                        for (auto& tc : calls) {
                            pending_tool_queue_.push_back(std::move(tc));
                        }
                        dispatch_next_pending_tool();
                    }
                }
                break;
            }
        }
    }
}

void AppUI::render() {
    auto now = std::chrono::steady_clock::now();
    if (std::chrono::duration_cast<std::chrono::milliseconds>(now - last_telemetry_poll_).count() >= 400) {
        telemetry_.poll();
        last_telemetry_poll_ = now;
    }

    if (!flow_runner_.running()) process_engine_events();
    poll_flow_run();
    poll_tool_results();
    poll_learn_results();

    const ImGuiViewport* vp = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(vp->WorkPos);
    ImGui::SetNextWindowSize(vp->WorkSize);
    ImGuiWindowFlags root_flags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
                                  ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoBringToFrontOnFocus;

    ImGui::Begin("SkyAI_Root", nullptr, root_flags);

    render_top_bar();
    ImGui::Separator();

    if (ImGui::BeginTabBar("SkyAI_MainTabs")) {
        if (ImGui::BeginTabItem("Chat")) {
            render_chat_tab();
            ImGui::EndTabItem();
        }
        if (ImGui::BeginTabItem("Studio")) {
            render_studio_tab();
            ImGui::EndTabItem();
        }
        ImGui::EndTabBar();
    }

    render_bot_editor_modal();
    render_rename_chat_modal();
    render_delete_chat_modal();
    render_checkpoints_modal();
    render_template_inspector_modal();

    ImGui::End();
}

void AppUI::render_top_bar() {
    auto s = telemetry_.snapshot();
    const float avail_w = ImGui::GetContentRegionAvail().x;
    const float bar_w   = std::clamp((avail_w - 430.0f) * 0.45f, 130.0f, 220.0f);

    // --- ROW 1: Brand + Offline Lock + Backend + VRAM & RAM bars ---
    ImGui::TextColored(ImVec4(0.35f, 0.85f, 1.0f, 1.0f), "SkyAI");
    ImGui::SameLine(0.0f, 6.0f);
    ImGui::TextDisabled("v" SKYAI_VERSION);
    ImGui::SameLine(0.0f, 10.0f);

    if (global_web_armed_) {
        ImGui::PushStyleColor(ImGuiCol_Button,        ImVec4(0.76f, 0.48f, 0.10f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.86f, 0.56f, 0.14f, 1.0f));
        if (ImGui::SmallButton("Web Armed")) {
            global_web_armed_ = false;
            status_banner_    = "Web access disarmed (Offline).";
        }
        ImGui::PopStyleColor(2);
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("Web Armed (isolated web_helper.py).\nClick to return to strict Offline mode.\nAlways resets to Offline on relaunch; bots also need Allow Web + Approve card.");
        }
    } else {
        ImGui::PushStyleColor(ImGuiCol_Button,        ImVec4(0.11f, 0.45f, 0.24f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.14f, 0.54f, 0.30f, 1.0f));
        if (ImGui::SmallButton("Offline")) {
            global_web_armed_ = true;
            status_banner_    = "Web Armed — bots with Allow Web can request approved searches.";
        }
        ImGui::PopStyleColor(2);
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("Offline (SkyAI.exe links ZERO network DLLs).\nClick to arm isolated opt-in web search/fetch for this session.");
        }
    }

    ImGui::SameLine(0.0f, 10.0f);
    if (mcp_enabled_) {
        ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.16f, 0.42f, 0.62f, 1.0f));
        if (ImGui::SmallButton("MCP On")) ImGui::OpenPopup("MCP");
        ImGui::PopStyleColor();
    } else {
        if (ImGui::SmallButton("MCP Off")) ImGui::OpenPopup("MCP");
    }
    if (ImGui::IsItemHovered()) ImGui::SetTooltip("Local MCP server for IDEs (stdio). Off by default.");
    if (ImGui::BeginPopup("MCP")) {
        if (ImGui::Checkbox("Enable local MCP", &mcp_enabled_)) {
            persist_state();
            status_banner_ = mcp_enabled_ ? "MCP enabled." : "MCP disabled.";
        }
        ImGui::TextDisabled("Clients launch SkyAI.exe --mcp over stdio.");
        std::string exe = (fs::path(workspace_root_) / "bin" / "SkyAI.exe").string();
        std::string cfg = "{\n  \"mcpServers\": {\n    \"skyai\": {\n      \"command\": \"" + exe + "\",\n      \"args\": [\"--mcp\"]\n    }\n  }\n}";
        std::string cfg_show = cfg;
        for (auto& ch : cfg_show) if (ch == '\\') ch = '/';
        ImGui::BeginChild("McpCfg", ImVec2(460.0f, 110.0f), ImGuiChildFlags_Borders);
        ImGui::TextUnformatted(cfg_show.c_str());
        ImGui::EndChild();
        if (ImGui::Button("Copy Config")) ImGui::SetClipboardText(cfg_show.c_str());
        ImGui::EndPopup();
    }

    ImGui::SameLine(0.0f, 10.0f);
    ImGui::TextDisabled("%s", s.backend_name.c_str());

    ImGui::SameLine(0.0f, 12.0f);
    if (s.nvml_available && s.vram_total_mb > 0) {
        float frac = static_cast<float>(s.vram_used_mb) / static_cast<float>(s.vram_total_mb);
        ImVec4 bar_col = (frac > 0.88f) ? ImVec4(0.85f, 0.25f, 0.25f, 1.0f)
                       : (frac > 0.72f) ? ImVec4(0.88f, 0.65f, 0.18f, 1.0f)
                                        : ImVec4(0.20f, 0.72f, 0.45f, 1.0f);
        char vram_lbl[96];
        std::snprintf(vram_lbl, sizeof(vram_lbl), "VRAM %llu/%llu MB",
                      static_cast<unsigned long long>(s.vram_used_mb),
                      static_cast<unsigned long long>(s.vram_total_mb));
        ImGui::PushStyleColor(ImGuiCol_PlotHistogram, bar_col);
        ImGui::ProgressBar(frac, ImVec2(bar_w, 18.0f), vram_lbl);
        ImGui::PopStyleColor();
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("%s | GPU Util: %u%% | Temp: %u C", s.gpu_name.c_str(), s.gpu_util_pct, s.gpu_temp_c);
        }
    } else {
        ImGui::TextDisabled("VRAM: N/A");
    }

    if (s.ram_total_mb > 0) {
        ImGui::SameLine(0.0f, 10.0f);
        float rfrac = static_cast<float>(s.ram_used_mb) / static_cast<float>(s.ram_total_mb);
        char ram_lbl[96];
        std::snprintf(ram_lbl, sizeof(ram_lbl), "RAM %.1f/%.0f GB",
                      static_cast<double>(s.ram_used_mb) / 1024.0,
                      static_cast<double>(s.ram_total_mb) / 1024.0);
        ImGui::ProgressBar(rfrac, ImVec2(bar_w, 18.0f), ram_lbl);
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("System RAM: %.1f / %.1f GB\nSkyAI Process RSS: %llu MiB",
                              static_cast<double>(s.ram_used_mb) / 1024.0,
                              static_cast<double>(s.ram_total_mb) / 1024.0,
                              static_cast<unsigned long long>(s.app_ram_mb));
        }
    }

    // --- ROW 2: Multi-Model Pool Pill + Active Model + Placement + Speed + Status ---
    auto resident = engine_.loaded_models();
    char pool_pill[64];
    std::snprintf(pool_pill, sizeof(pool_pill), "Pool: %zu", resident.size());
    ImVec4 pool_col = resident.empty() ? ImVec4(0.24f, 0.26f, 0.30f, 1.0f)
                                       : ImVec4(0.16f, 0.42f, 0.62f, 1.0f);
    ImGui::PushStyleColor(ImGuiCol_Button, pool_col);
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, pool_col);
    ImGui::SmallButton(pool_pill);
    ImGui::PopStyleColor(2);
    if (ImGui::IsItemHovered()) {
        if (resident.empty()) {
            ImGui::SetTooltip("No models loaded. Open Studio > Models to load.");
        } else {
            std::string tip = "Resident Model Pool:\n";
            for (const auto& rm : resident) {
                tip += (rm.is_active ? " * " : "   ") + rm.key + " [" + rm.placement.placement_label + "]";
                if (!rm.active_lora_name.empty()) tip += " + LoRA: " + rm.active_lora_name;
                tip += "\n";
            }
            ImGui::SetTooltip("%s", tip.c_str());
        }
    }

    ImGui::SameLine(0.0f, 10.0f);
    std::string active_name = engine_.is_model_loaded() ? short_model_badge(s.active_model) : "None";
    ImGui::TextColored(engine_.is_model_loaded() ? ImVec4(0.4f, 0.9f, 0.55f, 1.0f) : ImVec4(0.65f, 0.65f, 0.7f, 1.0f),
                       "%s", active_name.c_str());
    if (engine_.is_model_loaded() && ImGui::IsItemHovered()) {
        ImGui::SetTooltip("Active model: %s\nLoRA: %s", s.active_model.c_str(), s.active_lora.c_str());
    }

    if (engine_.is_model_loaded()) {
        auto p = engine_.active_placement();
        ImVec4 badge_col = placement_badge_color(p.placement_label);
        ImGui::SameLine(0.0f, 8.0f);
        ImGui::PushStyleColor(ImGuiCol_Button, badge_col);
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, badge_col);
        ImGui::SmallButton(p.placement_label.c_str());
        ImGui::PopStyleColor(2);
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("GPU Layers: %d / %d | Model: %llu MiB | Est. KV: %llu MiB\n%s",
                              p.applied_gpu_layers, p.total_layers,
                              static_cast<unsigned long long>(p.model_size_mb),
                              static_cast<unsigned long long>(p.estimated_kv_mb),
                              p.reason.c_str());
        }
    }

    if (s.tokens_per_sec > 0.0) {
        ImGui::SameLine(0.0f, 10.0f);
        ImGui::Text("%.1f tok/s", s.tokens_per_sec);
    }

    // Remaining space for status banner — clipped cleanly with full tooltip on hover
    float status_avail = ImGui::GetContentRegionAvail().x;
    if (status_avail > 80.0f && !status_banner_.empty()) {
        ImGui::SameLine(0.0f, 12.0f);
        float max_status_px = std::max(40.0f, ImGui::GetContentRegionAvail().x - 4.0f);
        std::string fitted = fit_label_to_width("| " + status_banner_, max_status_px);
        bool is_err = (status_banner_.rfind("Save error", 0) == 0 || status_banner_.rfind("Error:", 0) == 0);
        if (is_err) {
            ImGui::TextColored(ImVec4(0.96f, 0.36f, 0.36f, 1.0f), "%s", fitted.c_str());
        } else {
            ImGui::TextDisabled("%s", fitted.c_str());
        }
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("%s", status_banner_.c_str());
        }
    }
}

void AppUI::render_chat_tab() {
    if (sidebar_visible_) {
        render_chat_sidebar();
        ImGui::SameLine(0.0f, 4.0f);

        // Resizable vertical splitter
        ImGui::InvisibleButton("##SidebarSplitter", ImVec2(6.0f, -1.0f));
        if (ImGui::IsItemHovered() || ImGui::IsItemActive()) {
            ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeEW);
        }
        if (ImGui::IsItemActive()) {
            sidebar_width_ = std::clamp(sidebar_width_ + ImGui::GetIO().MouseDelta.x, 210.0f, 440.0f);
        }
        ImGui::SameLine(0.0f, 4.0f);
    }

    render_chat_pane();
}

void AppUI::render_chat_row(const SavedChat& c, int id_salt, std::string& archive_toggle_id, bool& archive_target_val) {
    bool selected = (active_chat_has_id_ && active_chat_.id == c.id);
    ImGui::PushID(id_salt);

    const float row_start_x = ImGui::GetCursorPosX();
    const float row_avail_w = ImGui::GetContentRegionAvail().x;
    const float menu_btn_w  = 26.0f;
    const float label_max_w = std::max(40.0f, row_avail_w - menu_btn_w - 8.0f);

    std::string raw_title     = c.title.empty() ? "Untitled Chat" : c.title;
    std::string display_title = fit_label_to_width(raw_title, label_max_w - 6.0f);

    if (ImGui::Selectable((display_title + "##chat").c_str(), selected,
                          ImGuiSelectableFlags_AllowOverlap, ImVec2(label_max_w, 0.0f))) {
        if (!selected && !engine_.is_generating()) {
            open_chat(c.id);
        }
    }
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("%s\n%s (%zu msg%s)%s",
                          raw_title.c_str(),
                          short_timestamp(c.updated_at).c_str(),
                          c.messages.size(), c.messages.size() == 1 ? "" : "s",
                          c.archived ? "\n[Archived]" : "");
    }

    // Right-click context menu on the conversation row
    if (ImGui::BeginPopupContextItem("ChatRowCtx")) {
        if (ImGui::MenuItem("Rename")) {
            rename_chat_id_         = c.id;
            rename_chat_title_      = c.title;
            open_rename_chat_popup_ = true;
        }
        if (ImGui::MenuItem(c.archived ? "Unarchive" : "Archive")) {
            archive_toggle_id  = c.id;
            archive_target_val = !c.archived;
        }
        ImGui::Separator();
        if (ImGui::MenuItem("Delete", nullptr, false, !engine_.is_generating())) {
            delete_chat_id_         = c.id;
            delete_chat_title_      = raw_title;
            open_delete_chat_popup_ = true;
        }
        ImGui::EndPopup();
    }

    // Clean right-aligned "..." action button
    ImGui::SameLine(row_start_x + row_avail_w - menu_btn_w);
    if (ImGui::SmallButton("...##act")) {
        ImGui::OpenPopup("ChatBtnMenu");
    }
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("Conversation actions (Rename, Archive, Delete)");
    }
    if (ImGui::BeginPopup("ChatBtnMenu")) {
        if (ImGui::MenuItem("Rename")) {
            rename_chat_id_         = c.id;
            rename_chat_title_      = c.title;
            open_rename_chat_popup_ = true;
        }
        if (ImGui::MenuItem(c.archived ? "Unarchive" : "Archive")) {
            archive_toggle_id  = c.id;
            archive_target_val = !c.archived;
        }
        ImGui::Separator();
        if (ImGui::MenuItem("Delete", nullptr, false, !engine_.is_generating())) {
            delete_chat_id_         = c.id;
            delete_chat_title_      = raw_title;
            open_delete_chat_popup_ = true;
        }
        ImGui::EndPopup();
    }

    std::string meta = short_timestamp(c.updated_at) + " (" + std::to_string(c.messages.size()) + ")";
    ImGui::TextDisabled("  %s", fit_label_to_width(meta, std::max(40.0f, row_avail_w - 14.0f)).c_str());

    ImGui::PopID();
}

void AppUI::render_chat_sidebar() {
    ImGui::BeginChild("ChatSidebar", ImVec2(sidebar_width_, 0.0f), ImGuiChildFlags_Borders);

    // --- BOTS SECTION ---
    {
        float right_edge = ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x;
        ImGui::TextColored(ImVec4(0.55f, 0.85f, 1.0f, 1.0f), "Bots");
        const float plus_w = 24.0f;
        ImGui::SameLine(std::max(ImGui::GetCursorPosX() + 6.0f, right_edge - plus_w));
        if (ImGui::SmallButton("+##NewBot")) {
            editing_new_bot_         = true;
            editor_bot_              = BotProfile{};
            editor_bot_.name         = "New Specialist";
            editor_bot_.title        = "Local Specialist";
            editor_bot_.instructions = "You are a helpful local specialist running privately inside SkyAI.";
            if (!base_models_.empty()) {
                editor_bot_.model_file = base_models_.front().filename;
            }
            editor_error_.clear();
            open_bot_editor_popup_ = true;
        }
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("New bot");
    }

    float bots_height = std::clamp(ImGui::GetContentRegionAvail().y * 0.36f, 95.0f, 220.0f);
    ImGui::BeginChild("BotsList", ImVec2(0.0f, bots_height), ImGuiChildFlags_None);
    for (size_t i = 0; i < bots_.size(); ++i) {
        const auto& b = bots_[i];
        bool selected = (b.id == active_bot_id_);
        ImGui::PushID(static_cast<int>(i));

        float row_start_x = ImGui::GetCursorPosX();
        float row_avail_w = ImGui::GetContentRegionAvail().x;
        float edit_btn_w  = 38.0f;

        // Colour dot
        ImVec2 pos = ImGui::GetCursorScreenPos();
        ImU32 dot_col = ImGui::ColorConvertFloat4ToU32(
            ImVec4(b.accent_color[0], b.accent_color[1], b.accent_color[2], 1.0f));
        ImGui::GetWindowDrawList()->AddCircleFilled(ImVec2(pos.x + 7.0f, pos.y + 10.0f), 5.0f, dot_col);
        ImGui::SetCursorPosX(row_start_x + 18.0f);

        float label_w = std::max(40.0f, row_avail_w - 18.0f - edit_btn_w - 6.0f);
        std::string fitted_name = fit_label_to_width(b.name, label_w - 6.0f);
        if (ImGui::Selectable((fitted_name + "##botrow").c_str(), selected,
                              ImGuiSelectableFlags_AllowOverlap, ImVec2(label_w, 0.0f))) {
            if (!selected) {
                select_bot(b.id, true);
            }
        }
        if (ImGui::IsItemHovered()) {
            bool in_pool = !b.model_file.empty() && engine_.is_model_in_pool(b.model_file);
            ImGui::SetTooltip("%s\n%s\nModel: %s%s\nSkills: %zu",
                              b.name.c_str(),
                              b.title.empty() ? "" : b.title.c_str(),
                              b.model_file.empty() ? "(none)" : b.model_file.c_str(),
                              in_pool ? " (Loaded in pool)" : "",
                              b.enabled_skills.size());
        }

        ImGui::SameLine(row_start_x + row_avail_w - edit_btn_w);
        if (ImGui::SmallButton("Edit")) {
            editing_new_bot_       = false;
            editor_bot_            = b;
            editor_error_.clear();
            open_bot_editor_popup_ = true;
        }

        ImGui::SetCursorPosX(row_start_x + 18.0f);
        bool in_pool = !b.model_file.empty() && engine_.is_model_in_pool(b.model_file);
        std::string sub = fit_label_to_width(short_model_badge(b.model_file) + (in_pool ? " [Ready]" : ""),
                                             std::max(40.0f, row_avail_w - 22.0f));
        if (in_pool) {
            ImGui::TextColored(ImVec4(0.38f, 0.86f, 0.55f, 1.0f), "%s", sub.c_str());
        } else {
            ImGui::TextDisabled("%s", sub.c_str());
        }

        ImGui::PopID();
    }
    ImGui::EndChild();

    ImGui::Separator();
    ImGui::Spacing();

    // --- CONVERSATIONS SECTION (with clean matching "+" button) ---
    {
        float right_edge = ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x;
        ImGui::TextColored(ImVec4(0.55f, 0.85f, 1.0f, 1.0f), "Chats");
        const float plus_w = 24.0f;
        ImGui::SameLine(std::max(ImGui::GetCursorPosX() + 6.0f, right_edge - plus_w));
        ImGui::BeginDisabled(engine_.is_generating() || active_bot_id_.empty());
        if (ImGui::SmallButton("+##NewChat")) {
            start_new_chat();
        }
        ImGui::EndDisabled();
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("New chat");
    }

    ImGui::BeginChild("ChatsList", ImVec2(0.0f, 0.0f), ImGuiChildFlags_None);

    std::vector<const SavedChat*> active_list;
    std::vector<const SavedChat*> archived_list;
    for (const auto& c : current_chats_) {
        if (c.archived) archived_list.push_back(&c);
        else            active_list.push_back(&c);
    }

    std::string archive_toggle_id;
    bool archive_target_val = false;

    if (active_list.empty()) {
        ImGui::TextDisabled("No chats yet.");
    } else {
        for (size_t i = 0; i < active_list.size(); ++i) {
            render_chat_row(*active_list[i], static_cast<int>(10000 + i), archive_toggle_id, archive_target_val);
        }
    }

    if (!archived_list.empty()) {
        ImGui::Spacing();
        char arch_hdr[64];
        std::snprintf(arch_hdr, sizeof(arch_hdr), "Archived (%zu)##ArchHdr", archived_list.size());
        if (ImGui::CollapsingHeader(arch_hdr)) {
            for (size_t i = 0; i < archived_list.size(); ++i) {
                render_chat_row(*archived_list[i], static_cast<int>(20000 + i), archive_toggle_id, archive_target_val);
            }
        }
    }

    if (!archive_toggle_id.empty()) {
        std::string err;
        if (store_.set_chat_archived(active_bot_id_, archive_toggle_id, archive_target_val, &err)) {
            if (active_chat_has_id_ && active_chat_.id == archive_toggle_id) {
                active_chat_.archived = archive_target_val;
            }
            current_chats_ = store_.list_chats(active_bot_id_);
            status_banner_ = archive_target_val ? "Archived." : "Restored.";
            // If we just archived the active chat, switch to the newest active chat (or start a fresh one)
            if (archive_target_val && active_chat_has_id_ && active_chat_.id == archive_toggle_id) {
                auto next_it = std::find_if(current_chats_.begin(), current_chats_.end(),
                                            [](const SavedChat& c) { return !c.archived; });
                if (next_it != current_chats_.end()) {
                    open_chat(next_it->id);
                } else {
                    start_new_chat();
                }
            }
        } else {
            status_banner_ = "Save error: " + err;
        }
    }

    ImGui::EndChild();
    ImGui::EndChild();
}

void AppUI::render_chat_pane() {
    // NoScrollbar: the chat pane lays out its own footer, so it must never grow an outer scrollbar.
    ImGui::BeginChild("ChatMainPane", ImVec2(0.0f, 0.0f), ImGuiChildFlags_None,
                      ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);

    const BotProfile* bot = active_bot();

    // --- ROW 1: Sidebar toggle + Bot identity + right-aligned Bot Settings ---
    {
        float right_edge = ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x;
        if (ImGui::SmallButton(sidebar_visible_ ? "<<" : ">>")) {
            sidebar_visible_ = !sidebar_visible_;
        }
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip(sidebar_visible_ ? "Collapse sidebar" : "Expand sidebar");
        }

        if (bot) {
            ImGui::SameLine(0.0f, 10.0f);
            ImVec2 pos = ImGui::GetCursorScreenPos();
            ImU32 dot_col = ImGui::ColorConvertFloat4ToU32(
                ImVec4(bot->accent_color[0], bot->accent_color[1], bot->accent_color[2], 1.0f));
            ImGui::GetWindowDrawList()->AddCircleFilled(ImVec2(pos.x + 6.0f, pos.y + 10.0f), 6.0f, dot_col);
            ImGui::SetCursorPosX(ImGui::GetCursorPosX() + 18.0f);

            const float settings_w = 72.0f;
            float name_avail = std::max(60.0f, right_edge - ImGui::GetCursorPosX() - settings_w - 14.0f);
            std::string header_txt = bot->name;
            if (!bot->title.empty()) header_txt += " — " + bot->title;
            ImGui::TextColored(ImVec4(bot->accent_color[0], bot->accent_color[1], bot->accent_color[2], 1.0f),
                               "%s", fit_label_to_width(header_txt, name_avail).c_str());
            if (ImGui::IsItemHovered() && !bot->title.empty()) {
                ImGui::SetTooltip("%s — %s", bot->name.c_str(), bot->title.c_str());
            }

            ImGui::SameLine(std::max(ImGui::GetCursorPosX() + 8.0f, right_edge - settings_w));
            if (ImGui::SmallButton("Settings")) {
                editing_new_bot_       = false;
                editor_bot_            = *bot;
                editor_error_.clear();
                open_bot_editor_popup_ = true;
            }
        } else {
            ImGui::SameLine();
            ImGui::TextDisabled("Select or create a bot (+).");
        }
    }

    // --- ROW 2: Active Model Switcher (Multi-Model Pool) + Load Bot Model + Skills/Memory pills ---
    if (bot) {
        auto resident = engine_.loaded_models();
        std::string cur_active = engine_.active_model_name();
        const char* preview = resident.empty() ? "(No models loaded)"
                                               : (cur_active.empty() ? "(Select model)" : cur_active.c_str());

        float combo_w = std::clamp(ImGui::GetContentRegionAvail().x * 0.34f, 160.0f, 270.0f);
        ImGui::SetNextItemWidth(combo_w);
        ImGui::BeginDisabled(engine_.is_generating());
        if (ImGui::BeginCombo("##ActiveModelCombo", preview)) {
            if (resident.empty()) {
                ImGui::TextDisabled("Load models in Studio > Models");
            } else {
                for (const auto& rm : resident) {
                    std::string item = rm.key + " [" + rm.placement.placement_label + "]";
                    if (ImGui::Selectable(item.c_str(), rm.is_active)) {
                        if (!rm.is_active) {
                            engine_.request_set_active_model(rm.key);
                        }
                    }
                }
            }
            ImGui::EndCombo();
        }
        ImGui::EndDisabled();
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("Switch active model from loaded pool");
        }

        // One-click Load (+Pool) button when this bot's assigned model isn't in the pool yet
        bool bot_model_in_pool = !bot->model_file.empty() && engine_.is_model_in_pool(bot->model_file);
        if (!bot->model_file.empty() && !bot_model_in_pool) {
            ImGui::SameLine(0.0f, 8.0f);
            ImGui::BeginDisabled(engine_.is_busy());
            ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.15f, 0.52f, 0.34f, 1.0f));
            ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.19f, 0.62f, 0.40f, 1.0f));
            std::string load_lbl = "Load " + short_model_badge(bot->model_file);
            if (ImGui::SmallButton(load_lbl.c_str())) {
                load_model_for_bot(*bot);
            }
            ImGui::PopStyleColor(2);
            ImGui::EndDisabled();
            if (ImGui::IsItemHovered()) {
                ImGui::SetTooltip("Load '%s' into pool (%s)", bot->model_file.c_str(), bot->memory_mode.c_str());
            }
        }

        // Skills count pill
        ImGui::SameLine(0.0f, 8.0f);
        char sk_pill[48];
        std::snprintf(sk_pill, sizeof(sk_pill), "%zu Skill%s",
                      bot->enabled_skills.size(), bot->enabled_skills.size() == 1 ? "" : "s");
        ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.20f, 0.28f, 0.42f, 1.0f));
        ImGui::SmallButton(sk_pill);
        ImGui::PopStyleColor();
        if (ImGui::IsItemHovered()) {
            if (bot->enabled_skills.empty()) {
                ImGui::SetTooltip("No skills enabled for this bot.");
            } else {
                std::string tip = "Enabled skills:\n";
                for (const auto& slug : bot->enabled_skills) tip += "  - " + slug + "\n";
                ImGui::SetTooltip("%s", tip.c_str());
            }
        }

        if (!bot->memory.empty()) {
            ImGui::SameLine(0.0f, 6.0f);
            ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.32f, 0.24f, 0.44f, 1.0f));
            ImGui::SmallButton("Memory");
            ImGui::PopStyleColor();
            if (ImGui::IsItemHovered()) {
                ImGui::SetTooltip("memory.md active");
            }
        }

        if (bot->allow_pc_control) {
            ImGui::SameLine(0.0f, 6.0f);
            ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.18f, 0.44f, 0.36f, 1.0f));
            ImGui::SmallButton("PC");
            ImGui::PopStyleColor();
            if (ImGui::IsItemHovered()) {
                ImGui::SetTooltip("PC Control enabled (files & shell)%s",
                                  bot->auto_approve_tools ? " — Auto-Approve ON" : " — Approval required");
            }
        }

        if (global_web_armed_ && bot->allow_web) {
            ImGui::SameLine(0.0f, 6.0f);
            ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.72f, 0.46f, 0.12f, 1.0f));
            ImGui::SmallButton("Web");
            ImGui::PopStyleColor();
            if (ImGui::IsItemHovered()) {
                ImGui::SetTooltip("Isolated web_search / web_fetch enabled (every call requires Approve).");
            }
        }

        if (web_tainted_turn_) {
            ImGui::SameLine(0.0f, 6.0f);
            ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.68f, 0.28f, 0.14f, 1.0f));
            ImGui::SmallButton("Web-Tainted");
            ImGui::PopStyleColor();
            if (ImGui::IsItemHovered()) {
                ImGui::SetTooltip("Untrusted web content entered this turn.\nSensitive PC & self-config tools require explicit manual approval.");
            }
        }

        if (active_chat_.archived) {
            ImGui::SameLine(0.0f, 6.0f);
            ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.50f, 0.38f, 0.16f, 1.0f));
            ImGui::SmallButton("Archived");
            ImGui::PopStyleColor();
        }

        // --- ROW 3: Project Selector + Learn + Live Context Pill + Compact + Checkpoint ---
        const ProjectProfile* cur_proj = active_project();
        const char* proj_preview = cur_proj ? cur_proj->name.c_str() : "Project: None";
        float proj_combo_w = std::clamp(ImGui::GetContentRegionAvail().x * 0.24f, 130.0f, 210.0f);
        ImGui::SetNextItemWidth(proj_combo_w);
        if (ImGui::BeginCombo("##ChatProjectCombo", proj_preview)) {
            if (ImGui::Selectable("None (No Project)", active_chat_.project_id.empty())) {
                active_chat_.project_id.clear();
                save_active_chat();
            }
            for (const auto& p : projects_) {
                bool sel = (p.id == active_chat_.project_id);
                if (ImGui::Selectable(p.name.c_str(), sel)) {
                    active_chat_.project_id = p.id;
                    save_active_chat();
                    status_banner_ = "Attached project '" + p.name + "'.";
                }
            }
            ImGui::EndCombo();
        }
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("Attach a local codebase Project to inject knowledge.md & set default working dir.");
        }

        if (cur_proj) {
            ImGui::SameLine(0.0f, 6.0f);
            ImGui::BeginDisabled(learn_running_.load());
            if (ImGui::SmallButton(learn_running_.load() ? "Learning..." : "Learn")) {
                launch_learn_project_async(cur_proj->id);
            }
            ImGui::EndDisabled();
            if (ImGui::IsItemHovered()) {
                ImGui::SetTooltip("Scan %s natively in C++20 (0 tokens) and refresh knowledge.md", cur_proj->root_path.c_str());
            }
        }

        std::string sys_for_est = build_effective_system_prompt(*bot);
        ContextStats cst = ContextManager::inspect_chat(sys_for_est, active_chat_, bot->ctx_size, bot->max_tokens);
        ImVec4 ctx_col = (cst.pct > 0.85f) ? ImVec4(0.76f, 0.22f, 0.22f, 1.0f)
                       : (cst.pct > 0.65f) ? ImVec4(0.78f, 0.54f, 0.14f, 1.0f)
                                           : ImVec4(0.16f, 0.50f, 0.30f, 1.0f);
        char ctx_lbl[64];
        std::snprintf(ctx_lbl, sizeof(ctx_lbl), "Ctx: %.1fk/%.1fk",
                      static_cast<double>(cst.used_tokens) / 1000.0,
                      static_cast<double>(cst.budget_tokens) / 1000.0);
        ImGui::SameLine(0.0f, 8.0f);
        ImGui::PushStyleColor(ImGuiCol_Button,        ctx_col);
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ctx_col);
        ImGui::SmallButton(ctx_lbl);
        ImGui::PopStyleColor(2);
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("Estimated active prompt: %zu / %zu tokens (%.0f%%)\nActive msgs: %zu | Compacted older msgs: %zu (full raw chat preserved on disk)\nAuto-compacts above 70%%.",
                              cst.used_tokens, cst.budget_tokens, cst.pct * 100.0f,
                              cst.active_message_count, cst.compacted_count);
        }

        ImGui::SameLine(0.0f, 6.0f);
        ImGui::BeginDisabled(engine_.is_generating() || active_chat_.messages.size() <= active_chat_.compacted_up_to + 2);
        if (ImGui::SmallButton("Compact")) {
            if (ContextManager::compact_chat(active_chat_, 4, 1800) ||
                ContextManager::compact_chat(active_chat_, 2, 1800)) {
                save_active_chat();
                status_banner_ = "Context compacted (" + std::to_string(active_chat_.compacted_up_to) + " older msgs folded).";
            }
        }
        ImGui::EndDisabled();
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("Fold older turns & bulky tool logs into a concise summary (raw messages stay saved on disk).");
        }

        ImGui::SameLine(0.0f, 6.0f);
        char cp_btn[48];
        if (active_chat_.checkpoints.empty()) {
            std::snprintf(cp_btn, sizeof(cp_btn), "Checkpoint");
        } else {
            std::snprintf(cp_btn, sizeof(cp_btn), "Checkpoint (%zu)", active_chat_.checkpoints.size());
        }
        if (ImGui::SmallButton(cp_btn)) {
            new_cp_name_    = "Point " + std::to_string(active_chat_.checkpoints.size() + 1);
            new_cp_summary_.clear();
            open_checkpoints_popup_ = true;
        }
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("Save a named memory checkpoint or jump back to an earlier point.");
        }
    }

    ImGui::Separator();

    // --- CONVERSATION HISTORY (with strict text wrapping at every window width) ---
    // Reserve the footer from live style metrics so the composer + "Enter to send" hint are
    // always fully visible. Below the history child ImGui consumes:
    //   ItemSpacing (after EndChild) + Spacing() + composer row + ItemSpacing + hint (+ wrapped lines)
    //   + trailing ItemSpacing that counts toward the pane's content size.
    // The old fixed 104 px was ~5-12 px short, which clipped the hint at the bottom.
    const ImGuiStyle& chat_style   = ImGui::GetStyle();
    const float       chat_spacing = chat_style.ItemSpacing.y;
    const float       composer_h   = 72.0f;                                  // multiline input box
    const float       buttons_h    = 34.0f + chat_spacing + 34.0f;            // Send + Stop stacked
    const float       composer_row = std::max(composer_h, buttons_h);
    const char*       hint_text    = "Enter to send · Shift+Enter newline";
    const float       hint_wrap_w  = std::max(40.0f, ImGui::GetContentRegionAvail().x);
    const float       hint_h       = std::max(ImGui::GetTextLineHeight(),
                                              ImGui::CalcTextSize(hint_text, nullptr, false, hint_wrap_w).y);
    const float       breathing    = 6.0f;
    float footer_height = chat_spacing      // spacing ImGui inserts after the history child
                        + chat_spacing      // explicit Spacing() before the composer
                        + composer_row
                        + chat_spacing      // spacing between composer and hint
                        + hint_h
                        + chat_spacing      // trailing spacing included in content size
                        + breathing;
    // Never let the footer reservation swallow the history entirely on very short windows.
    footer_height = std::min(footer_height, std::max(0.0f, ImGui::GetContentRegionAvail().y - 40.0f));
    ImGui::BeginChild("ChatHistory", ImVec2(0.0f, -footer_height), ImGuiChildFlags_Borders,
                      ImGuiWindowFlags_HorizontalScrollbar * 0);

    const float history_inner_w = std::max(140.0f, ImGui::GetContentRegionAvail().x);
    ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + history_inner_w);

    if (active_chat_.messages.empty()) {
        ImGui::Spacing();
        if (bot) {
            ImGui::TextColored(ImVec4(bot->accent_color[0], bot->accent_color[1], bot->accent_color[2], 1.0f),
                               "Chat with %s", bot->name.c_str());
        }
        if (!engine_.is_model_loaded()) {
            ImGui::TextDisabled("Load a model above or in Studio > Models.");
        }
    } else {
        for (size_t i = 0; i < active_chat_.messages.size(); ++i) {
            const auto& m = active_chat_.messages[i];
            bool is_user = (m.role == "user");
            bool is_tool = (m.role == "tool");
            ImGui::PushID(static_cast<int>(i));

            float card_w = std::max(140.0f, ImGui::GetContentRegionAvail().x);
            ImVec4 card_bg = is_user ? ImVec4(0.13f, 0.17f, 0.23f, 1.0f)
                           : is_tool ? ImVec4(0.10f, 0.15f, 0.17f, 1.0f)
                                     : ImVec4(0.12f, 0.13f, 0.16f, 1.0f);
            ImGui::PushStyleColor(ImGuiCol_ChildBg, card_bg);
            ImGui::BeginChild("MsgCard", ImVec2(card_w, 0.0f),
                              ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY,
                              ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);

            float card_right_edge = ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x;
            float wrap_w          = std::max(80.0f, ImGui::GetContentRegionAvail().x);

            // Message header: Speaker + Timestamp + right-aligned Copy
            if (is_user) {
                ImGui::TextColored(ImVec4(0.45f, 0.82f, 1.0f, 1.0f), "You");
            } else if (is_tool) {
                ImGui::TextColored(ImVec4(0.40f, 0.86f, 0.78f, 1.0f), "Tool");
            } else if (bot) {
                ImGui::TextColored(ImVec4(bot->accent_color[0], bot->accent_color[1], bot->accent_color[2], 1.0f),
                                   "%s", bot->name.c_str());
            } else {
                ImGui::TextColored(ImVec4(0.45f, 0.92f, 0.58f, 1.0f), "SkyAI");
            }

            if (!m.timestamp.empty()) {
                ImGui::SameLine();
                ImGui::TextDisabled("%s", short_timestamp(m.timestamp).c_str());
            }

            const float copy_w = 46.0f;
            ImGui::SameLine(std::max(ImGui::GetCursorPosX() + 8.0f, card_right_edge - copy_w));
            if (ImGui::SmallButton("Copy")) {
                ImGui::SetClipboardText(m.content.c_str());
            }

            // Message body
            ImGui::Spacing();
            ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + wrap_w);
            if (is_tool) {
                size_t nl_count = static_cast<size_t>(std::count(m.content.begin(), m.content.end(), '\n'));
                if (nl_count > 6 || m.content.size() > 420) {
                    size_t first_nl = m.content.find('\n');
                    std::string first_line = (first_nl == std::string::npos)
                                                 ? m.content.substr(0, 80)
                                                 : m.content.substr(0, std::min<size_t>(first_nl, 80));
                    if (ImGui::TreeNodeEx((first_line + "##ToolOut").c_str(), ImGuiTreeNodeFlags_SpanAvailWidth)) {
                        ImGui::TextWrapped("%s", m.content.c_str());
                        ImGui::TreePop();
                    }
                } else {
                    ImGui::TextWrapped("%s", m.content.c_str());
                }
            } else if (m.content.empty() && !is_user && engine_.is_generating() && i + 1 == active_chat_.messages.size()) {
                ImGui::TextDisabled("Thinking...");
            } else {
                ImGui::TextWrapped("%s", m.content.c_str());
            }

            // Assistant footer: model & speed
            if (!is_user && !is_tool && (!m.model_used.empty() || m.tok_per_sec > 0.0)) {
                ImGui::Spacing();
                if (m.tok_per_sec > 0.0) {
                    ImGui::TextDisabled("%s  |  %.1f tok/s",
                                        m.model_used.empty() ? "local" : m.model_used.c_str(),
                                        m.tok_per_sec);
                } else {
                    ImGui::TextDisabled("%s", m.model_used.c_str());
                }
            }
            ImGui::PopTextWrapPos();

            ImGui::EndChild();
            ImGui::PopStyleColor();
            ImGui::Spacing();
            ImGui::PopID();
        }
    }

    // --- PENDING TOOL APPROVAL CARD OR RUNNING INDICATOR ---
    if (tool_running_.load()) {
        float card_w = std::max(140.0f, ImGui::GetContentRegionAvail().x);
        ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.11f, 0.16f, 0.20f, 1.0f));
        ImGui::BeginChild("ToolRunningCard", ImVec2(card_w, 0.0f),
                          ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY,
                          ImGuiWindowFlags_NoScrollbar);
        ImGui::TextColored(ImVec4(0.45f, 0.85f, 1.0f, 1.0f), "Running tool: %s...", running_tool_name_.c_str());
        ImGui::EndChild();
        ImGui::PopStyleColor();
        ImGui::Spacing();
    } else if (waiting_tool_approval_ && !pending_tool_queue_.empty()) {
        const ToolCall& pending = pending_tool_queue_.front();
        float card_w = std::max(140.0f, ImGui::GetContentRegionAvail().x);
        ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.19f, 0.16f, 0.10f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_Border,  ImVec4(0.78f, 0.56f, 0.18f, 1.0f));
        ImGui::BeginChild("ToolApprovalCard", ImVec2(card_w, 0.0f),
                          ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY,
                          ImGuiWindowFlags_NoScrollbar);

        float wrap_w = std::max(80.0f, ImGui::GetContentRegionAvail().x);
        ImGui::TextColored(ImVec4(0.98f, 0.78f, 0.30f, 1.0f), "Tool Approval: %s", pending.tool.c_str());
        if (pending_tool_queue_.size() > 1) {
            ImGui::SameLine();
            ImGui::TextDisabled("(+%zu queued)", pending_tool_queue_.size() - 1);
        }

        ImGui::Spacing();
        ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + wrap_w);
        if (web_tainted_turn_ && ToolEngine::is_sensitive_after_web_taint(pending.tool)) {
            ImGui::TextColored(ImVec4(0.98f, 0.50f, 0.24f, 1.0f),
                               "Web-tainted turn: manual approval forced for safety.");
        }
        if (pending.tool == "web_search") {
            std::string q = pending.args.value("query", std::string{});
            ImGui::TextWrapped("Search Query: %s", q.c_str());
        } else if (pending.tool == "web_fetch") {
            std::string u_str = pending.args.value("url", std::string{});
            ImGui::TextWrapped("Fetch URL: %s", u_str.c_str());
        } else if (pending.tool == "run_command" && pending.args.contains("command")) {
            std::string cmd_str = pending.args.value("command", std::string{});
            std::string wd_str  = pending.args.value("working_dir", std::string{});
            ImGui::TextWrapped("$ %s", cmd_str.c_str());
            if (!wd_str.empty()) {
                ImGui::TextDisabled("Dir: %s", wd_str.c_str());
            }
        } else {
            std::string pretty = pending.args.dump(2);
            if (pretty.size() > 800) pretty = pretty.substr(0, 800) + "\n...";
            ImGui::TextWrapped("%s", pretty.c_str());
        }
        ImGui::PopTextWrapPos();

        ImGui::Spacing();
        ImGui::PushStyleColor(ImGuiCol_Button,        ImVec4(0.16f, 0.54f, 0.30f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.20f, 0.64f, 0.36f, 1.0f));
        if (ImGui::Button("Approve", ImVec2(96.0f, 0.0f))) {
            ToolCall approved = pending_tool_queue_.front();
            pending_tool_queue_.pop_front();
            waiting_tool_approval_ = false;
            if (ToolEngine::is_web_tool(approved.tool) && bot) {
                ToolEngine::log_web_audit(workspace_root_, bot->id, approved.tool,
                                          ToolEngine::describe_tool_target(approved), "approved");
            }
            launch_tool_async(approved);
        }
        ImGui::PopStyleColor(2);

        ImGui::SameLine();
        ImGui::PushStyleColor(ImGuiCol_Button,        ImVec4(0.66f, 0.20f, 0.20f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.76f, 0.25f, 0.25f, 1.0f));
        if (ImGui::Button("Deny", ImVec2(84.0f, 0.0f))) {
            ToolCall denied_call = pending_tool_queue_.front();
            std::string denied_name = denied_call.tool;
            if (ToolEngine::is_web_tool(denied_call.tool) && bot) {
                ToolEngine::log_web_audit(workspace_root_, bot->id, denied_call.tool,
                                          ToolEngine::describe_tool_target(denied_call), "denied");
            }
            pending_tool_queue_.pop_front();
            waiting_tool_approval_ = false;
            SavedMessage dm;
            dm.role      = "tool";
            dm.timestamp = BotStore::now_iso8601_utc();
            dm.content   = "[" + denied_name + "] Denied by user.";
            active_chat_.messages.push_back(std::move(dm));
            save_active_chat();
            status_banner_ = "Denied " + denied_name + ".";
            if (pending_tool_queue_.empty()) {
                need_followup_generate_ = false;
            } else {
                dispatch_next_pending_tool();
            }
        }
        ImGui::PopStyleColor(2);

        ImGui::EndChild();
        ImGui::PopStyleColor(2);
        ImGui::Spacing();
    }

    ImGui::PopTextWrapPos();

    if (scroll_to_bottom_) {
        ImGui::SetScrollHereY(1.0f);
        scroll_to_bottom_ = false;
    }
    ImGui::EndChild();

    // Flow selector: run a saved flow instead of the active bot.
    {
        if (flow_files_.empty()) refresh_flow_files();
        ImGui::TextUnformatted("Flow");
        ImGui::SameLine();
        ImGui::SetNextItemWidth(200.0f);
        std::string preview = "Off";
        if (chat_flow_idx_ > 0 && chat_flow_idx_ <= (int)flow_files_.size()) preview = flow_files_[chat_flow_idx_ - 1];
        ImGui::BeginDisabled(flow_runner_.running());
        if (ImGui::BeginCombo("##chatflow", preview.c_str())) {
            refresh_flow_files();
            if (ImGui::Selectable("Off", chat_flow_idx_ == 0)) chat_flow_idx_ = 0;
            for (size_t i = 0; i < flow_files_.size(); ++i)
                if (ImGui::Selectable(flow_files_[i].c_str(), chat_flow_idx_ == (int)i + 1)) chat_flow_idx_ = (int)i + 1;
            ImGui::EndCombo();
        }
        ImGui::EndDisabled();
        if (chat_flow_pending_) { ImGui::SameLine(); ImGui::TextDisabled("Running flow..."); }
    }

    // --- MESSAGE COMPOSER ---
    ImGui::Spacing();
    float avail_w = ImGui::GetContentRegionAvail().x;
    float btn_w   = 104.0f;
    float input_w = std::max(120.0f, avail_w - btn_w - 10.0f);

    bool trigger_send = false;
    ImGuiInputTextFlags input_flags = ImGuiInputTextFlags_CtrlEnterForNewLine;
    input_text_multiline_str("##ChatInput", input_text_, ImVec2(input_w, 72.0f), input_flags);

    if (ImGui::IsItemFocused() && ImGui::IsKeyPressed(ImGuiKey_Enter, false) &&
        !ImGui::GetIO().KeyShift && !ImGui::GetIO().KeyCtrl) {
        if (!engine_.is_generating() && !tool_running_.load() && !flow_runner_.running() &&
            (engine_.is_model_loaded() || chat_flow_idx_ > 0)) {
            trigger_send = true;
        }
    }

    ImGui::SameLine();
    ImGui::BeginGroup();
    ImGui::BeginDisabled(engine_.is_generating() || tool_running_.load() || flow_runner_.running() ||
                         ((!engine_.is_model_loaded() || !bot) && chat_flow_idx_ == 0));
    if (ImGui::Button("Send", ImVec2(btn_w, 34.0f))) {
        trigger_send = true;
    }
    ImGui::EndDisabled();

    ImGui::BeginDisabled(!engine_.is_generating() && !chat_flow_pending_);
    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.70f, 0.20f, 0.20f, 1.0f));
    if (ImGui::Button("Stop", ImVec2(btn_w, 34.0f))) {
        if (chat_flow_pending_) flow_runner_.stop();
        engine_.request_cancel_generation();
        save_active_chat();
    }
    ImGui::PopStyleColor();
    ImGui::EndDisabled();
    ImGui::EndGroup();

    ImGui::PushStyleColor(ImGuiCol_Text, chat_style.Colors[ImGuiCol_TextDisabled]);
    ImGui::PushTextWrapPos(0.0f); // wrap at the right edge of the chat pane
    ImGui::TextWrapped("%s", hint_text);
    ImGui::PopTextWrapPos();
    ImGui::PopStyleColor();

    if (trigger_send && bot && !input_text_.empty()) {
        bool has_non_ws = std::any_of(input_text_.begin(), input_text_.end(),
                                      [](unsigned char c) { return !std::isspace(c); });
        if (has_non_ws) {
            SavedMessage user_msg;
            user_msg.role      = "user";
            user_msg.content   = input_text_;
            user_msg.timestamp = BotStore::now_iso8601_utc();

            bool is_first_msg = active_chat_.messages.empty();
            active_chat_.messages.push_back(std::move(user_msg));
            if (is_first_msg || active_chat_.title == "New Chat") {
                active_chat_.title = BotStore::make_chat_title_from_message(active_chat_.messages.front().content);
            }
            input_text_.clear();

            web_tainted_turn_ = false;
            save_active_chat();
            clear_pending_tools();
            if (chat_flow_idx_ > 0 && chat_flow_idx_ <= (int)flow_files_.size()) {
                Flow f;
                std::string err;
                std::string user = active_chat_.messages.back().content;
                if (!load_flow((fs::path(workspace_root_) / "flows" / flow_files_[chat_flow_idx_ - 1]).string(), f, err) ||
                    !flow_runner_.start(f, user, err)) {
                    SavedMessage m;
                    m.role = "assistant";
                    m.timestamp = BotStore::now_iso8601_utc();
                    m.content = "[Flow] " + err;
                    active_chat_.messages.push_back(std::move(m));
                    save_active_chat();
                } else {
                    chat_flow_pending_ = true;
                }
            } else {
                start_generation_for_active_chat();
            }
        }
    }

    ImGui::EndChild();
}

void AppUI::render_studio_tab() {
    if (ImGui::BeginTabBar("SkyAI_StudioTabs")) {
        if (ImGui::BeginTabItem("Models")) {
            render_models_subtab();
            ImGui::EndTabItem();
        }
        if (ImGui::BeginTabItem("Skills")) {
            render_skills_subtab();
            ImGui::EndTabItem();
        }
        if (ImGui::BeginTabItem("Projects")) {
            render_projects_subtab();
            ImGui::EndTabItem();
        }
        if (ImGui::BeginTabItem("Flows")) {
            render_flows_subtab();
            ImGui::EndTabItem();
        }
        if (ImGui::BeginTabItem("Training")) {
            render_training_subtab();
            ImGui::EndTabItem();
        }
        ImGui::EndTabBar();
    }
}

void AppUI::render_skills_subtab() {
    // Left list of skills
    ImGui::BeginChild("SkillsLeft", ImVec2(260.0f, 0.0f), ImGuiChildFlags_Borders);
    {
        float right_edge = ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x;
        ImGui::TextColored(ImVec4(0.55f, 0.85f, 1.0f, 1.0f), "Skills");
        const float plus_w = 24.0f;
        ImGui::SameLine(std::max(ImGui::GetCursorPosX() + 6.0f, right_edge - plus_w));
        if (ImGui::SmallButton("+##NewSkill")) {
            editing_new_skill_ = true;
            selected_skill_slug_.clear();
            editor_skill_ = SkillDef{};
            editor_skill_.name        = "New Skill";
            editor_skill_.slug        = "new-skill";
            editor_skill_.description = "Describe when and how bots should use this skill.";
            editor_skill_.body        = "# New Skill\n- Write clear instructions here.\n";
            skill_status_.clear();
        }
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("New skill");
    }
    ImGui::Separator();

    if (skills_.empty()) {
        ImGui::TextWrapped("No skills in skills/ yet.");
    } else {
        float list_w = std::max(80.0f, ImGui::GetContentRegionAvail().x);
        for (size_t i = 0; i < skills_.size(); ++i) {
            const auto& sk = skills_[i];
            bool sel = (!editing_new_skill_ && selected_skill_slug_ == sk.slug);
            ImGui::PushID(static_cast<int>(20000 + i));
            std::string fitted = fit_label_to_width(sk.name, list_w - 8.0f);
            if (ImGui::Selectable((fitted + "##sk").c_str(), sel)) {
                editing_new_skill_   = false;
                selected_skill_slug_ = sk.slug;
                editor_skill_        = sk;
                skill_status_.clear();
            }
            if (ImGui::IsItemHovered() && !sk.description.empty()) {
                ImGui::SetTooltip("%s\n%s", sk.name.c_str(), sk.description.c_str());
            }
            ImGui::TextDisabled("  %s", fit_label_to_width("skills/" + sk.slug + "/SKILL.md", list_w - 14.0f).c_str());
            ImGui::PopID();
        }
    }
    ImGui::EndChild();

    ImGui::SameLine();

    // Right live Markdown editor
    ImGui::BeginChild("SkillsEditor", ImVec2(0.0f, 0.0f), ImGuiChildFlags_Borders);
    if (!editing_new_skill_ && selected_skill_slug_.empty()) {
        ImGui::TextDisabled("Select a skill or click '+' to create one.");
    } else {
        ImGui::TextColored(ImVec4(0.35f, 0.85f, 1.0f, 1.0f),
                           editing_new_skill_ ? "New Skill" : "Edit Skill");
        ImGui::Separator();

        float ed_w = std::max(200.0f, ImGui::GetContentRegionAvail().x);
        float half_w = std::max(140.0f, (ed_w - 140.0f) * 0.5f);
        ImGui::SetNextItemWidth(half_w);
        if (input_text_str("Name", editor_skill_.name) && editing_new_skill_) {
            editor_skill_.slug = BotStore::slugify(editor_skill_.name);
        }
        if (ed_w > 540.0f) {
            ImGui::SameLine(0.0f, 16.0f);
        }
        ImGui::SetNextItemWidth(std::max(140.0f, half_w * 0.75f));
        ImGui::BeginDisabled(!editing_new_skill_);
        input_text_str("Slug", editor_skill_.slug);
        ImGui::EndDisabled();

        ImGui::SetNextItemWidth(-FLT_MIN);
        input_text_str("##SkillDesc", editor_skill_.description);
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("Short description of when bots should use this skill.");

        ImGui::Spacing();
        ImGui::Text("Instructions (Markdown)");
        float body_h = std::max(160.0f, ImGui::GetContentRegionAvail().y - 96.0f);
        input_text_multiline_str("##SkillBody", editor_skill_.body, ImVec2(-FLT_MIN, body_h));

        ImGui::Spacing();
        if (ImGui::Button("Save", ImVec2(100.0f, 0.0f))) {
            std::string err;
            editor_skill_.slug = BotStore::slugify(editor_skill_.slug.empty() ? editor_skill_.name : editor_skill_.slug);
            if (store_.save_skill(editor_skill_, &err)) {
                editing_new_skill_   = false;
                selected_skill_slug_ = editor_skill_.slug;
                reload_store();
                skill_status_ = "Saved skills/" + editor_skill_.slug + "/SKILL.md";
            } else {
                skill_status_ = "Error: " + err;
            }
        }

        if (!editing_new_skill_ && !selected_skill_slug_.empty()) {
            ImGui::SameLine();
            ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.65f, 0.18f, 0.18f, 1.0f));
            if (ImGui::Button("Delete Skill", ImVec2(120.0f, 0.0f))) {
                std::string del_slug = selected_skill_slug_;
                store_.delete_skill(del_slug);
                for (auto& b : bots_) {
                    auto it = std::remove(b.enabled_skills.begin(), b.enabled_skills.end(), del_slug);
                    if (it != b.enabled_skills.end()) {
                        b.enabled_skills.erase(it, b.enabled_skills.end());
                        store_.save_bot(b);
                    }
                }
                reload_store();
                if (!skills_.empty()) {
                    selected_skill_slug_ = skills_.front().slug;
                    editor_skill_        = skills_.front();
                } else {
                    selected_skill_slug_.clear();
                    editor_skill_ = SkillDef{};
                }
                skill_status_ = "Deleted skill '" + del_slug + "'.";
            }
            ImGui::PopStyleColor();
        }

        if (!skill_status_.empty()) {
            ImGui::Spacing();
            ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + std::max(100.0f, ImGui::GetContentRegionAvail().x));
            ImGui::TextColored(ImVec4(0.40f, 0.90f, 0.55f, 1.0f), "%s", skill_status_.c_str());
            ImGui::PopTextWrapPos();
        }

        ImGui::Spacing();
        std::string used_by;
        for (const auto& b : bots_) {
            if (std::find(b.enabled_skills.begin(), b.enabled_skills.end(), editor_skill_.slug) != b.enabled_skills.end()) {
                if (!used_by.empty()) used_by += ", ";
                used_by += b.name;
            }
        }
        ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + std::max(100.0f, ImGui::GetContentRegionAvail().x));
        ImGui::TextDisabled("Used by bots: %s", used_by.empty() ? "(none)" : used_by.c_str());
        ImGui::PopTextWrapPos();
    }
    ImGui::EndChild();
}

void AppUI::render_bot_editor_modal() {
    if (open_bot_editor_popup_) {
        ImGui::OpenPopup("Bot Settings");
        open_bot_editor_popup_ = false;
    }

    const ImGuiViewport* vp = ImGui::GetMainViewport();
    ImVec2 init_sz(std::min(820.0f, vp->WorkSize.x * 0.92f), std::min(650.0f, vp->WorkSize.y * 0.90f));
    ImGui::SetNextWindowSize(init_sz, ImGuiCond_FirstUseEver);
    if (ImGui::BeginPopupModal("Bot Settings", nullptr, ImGuiWindowFlags_None)) {
        ImGui::TextColored(ImVec4(0.35f, 0.85f, 1.0f, 1.0f),
                           editing_new_bot_ ? "New Bot" : "Edit Bot");
        ImGui::Separator();

        float body_h = std::max(160.0f, ImGui::GetContentRegionAvail().y - 44.0f);
        ImGui::BeginChild("BotEditorScroll", ImVec2(0.0f, body_h), ImGuiChildFlags_None);

        float modal_w = std::max(260.0f, ImGui::GetContentRegionAvail().x);
        float field_w = std::clamp((modal_w - 220.0f) * 0.45f, 150.0f, 250.0f);

        ImGui::SetNextItemWidth(field_w);
        input_text_str("Name", editor_bot_.name);
        if (modal_w > 560.0f) ImGui::SameLine(0.0f, 14.0f);
        ImGui::SetNextItemWidth(field_w);
        input_text_str("Role", editor_bot_.title);
        if (modal_w > 560.0f) ImGui::SameLine(0.0f, 14.0f);
        ImGui::ColorEdit3("Accent", editor_bot_.accent_color, ImGuiColorEditFlags_NoInputs);

        ImGui::Spacing();

        ImGui::TextColored(ImVec4(0.55f, 0.85f, 1.0f, 1.0f), "Model & Runtime");
        const char* cur_model = editor_bot_.model_file.empty() ? "(None)" : editor_bot_.model_file.c_str();
        ImGui::SetNextItemWidth(std::clamp(modal_w * 0.46f, 180.0f, 340.0f));
        if (ImGui::BeginCombo("Base Model", cur_model)) {
            if (ImGui::Selectable("(None)", editor_bot_.model_file.empty())) {
                editor_bot_.model_file.clear();
            }
            for (const auto& m : base_models_) {
                bool sel = (editor_bot_.model_file == m.filename);
                if (ImGui::Selectable(m.filename.c_str(), sel)) {
                    editor_bot_.model_file = m.filename;
                }
            }
            ImGui::EndCombo();
        }
        if (modal_w > 620.0f) ImGui::SameLine(0.0f, 14.0f);
        const char* cur_lora = editor_bot_.lora_file.empty() ? "(None)" : editor_bot_.lora_file.c_str();
        ImGui::SetNextItemWidth(std::clamp(modal_w * 0.30f, 150.0f, 220.0f));
        if (ImGui::BeginCombo("LoRA", cur_lora)) {
            if (ImGui::Selectable("(None)", editor_bot_.lora_file.empty())) {
                editor_bot_.lora_file.clear();
            }
            for (const auto& l : lora_adapters_) {
                bool sel = (editor_bot_.lora_file == l.filename);
                if (ImGui::Selectable(l.filename.c_str(), sel)) {
                    editor_bot_.lora_file = l.filename;
                }
            }
            ImGui::EndCombo();
        }
        if (!editor_bot_.lora_file.empty()) {
            ImGui::SetNextItemWidth(180.0f);
            ImGui::SliderFloat("LoRA Scale", &editor_bot_.lora_scale, 0.1f, 2.0f, "%.2f");
        }

        const char* tpl_names[] = {
            builtin_template_name(BuiltinTemplate::ChatML_Qwen),
            builtin_template_name(BuiltinTemplate::Phi4),
            builtin_template_name(BuiltinTemplate::Gemma),
            builtin_template_name(BuiltinTemplate::SmolLM3),
            builtin_template_name(BuiltinTemplate::Raw),
        };
        ImGui::SetNextItemWidth(std::clamp(modal_w * 0.36f, 160.0f, 240.0f));
        ImGui::Combo("Template", &editor_bot_.template_preset, tpl_names, IM_ARRAYSIZE(tpl_names));

        if (modal_w > 600.0f) ImGui::SameLine(0.0f, 14.0f);
        int mem_idx = (editor_bot_.memory_mode == "ram_only") ? 1
                    : (editor_bot_.memory_mode == "manual")   ? 2 : 0;
        const char* mem_names[] = { "Auto (VRAM -> RAM)", "RAM Only (CPU)", "Manual GPU Layers" };
        ImGui::SetNextItemWidth(std::clamp(modal_w * 0.36f, 160.0f, 240.0f));
        if (ImGui::Combo("Placement", &mem_idx, mem_names, IM_ARRAYSIZE(mem_names))) {
            editor_bot_.memory_mode = (mem_idx == 1) ? "ram_only" : (mem_idx == 2) ? "manual" : "auto_spillover";
        }
        if (mem_idx == 2) {
            ImGui::SetNextItemWidth(160.0f);
            ImGui::SliderInt("GPU Layers", &editor_bot_.n_gpu_layers, 0, 99);
        }

        float slider_w = std::clamp((modal_w - 220.0f) / 3.0f, 110.0f, 170.0f);
        ImGui::SetNextItemWidth(slider_w);
        ImGui::SliderFloat("Temp", &editor_bot_.temperature, 0.0f, 1.5f, "%.2f");
        if (modal_w > 540.0f) ImGui::SameLine(0.0f, 12.0f);
        ImGui::SetNextItemWidth(slider_w);
        ImGui::SliderInt("Max Tok", &editor_bot_.max_tokens, 64, 4096);
        if (modal_w > 540.0f) ImGui::SameLine(0.0f, 12.0f);
        ImGui::SetNextItemWidth(slider_w);
        ImGui::SliderInt("Ctx", &editor_bot_.ctx_size, 1024, 16384);

        ImGui::Spacing();
        ImGui::Separator();
        ImGui::Spacing();

        ImGui::TextColored(ImVec4(0.55f, 0.85f, 1.0f, 1.0f), "Tools & PC Control");
        ImGui::Checkbox("Self-Config (Skills & Memory)", &editor_bot_.allow_self_config);
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("Allow bot to create/toggle skills, update memory.md, and edit its instructions when asked.");
        }
        if (modal_w > 540.0f) ImGui::SameLine(0.0f, 18.0f);
        ImGui::Checkbox("PC Control (Files & Shell)", &editor_bot_.allow_pc_control);
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("Allow local file read/write and PowerShell/shell commands for coding & tests.");
        }
        ImGui::Checkbox("Allow Web Search / Fetch", &editor_bot_.allow_web);
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("Double-locked: also requires top-bar 'Web Armed' + per-call Approve card.\nRuns through isolated scripts/web_helper.py (zero network DLLs in SkyAI.exe).");
        }
        if (modal_w > 540.0f) ImGui::SameLine(0.0f, 18.0f);
        ImGui::Checkbox("Auto-Approve Tools", &editor_bot_.auto_approve_tools);
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("Run mutating/shell tools automatically without Approve/Deny cards in chat.");
        }
        if (editor_bot_.allow_pc_control) {
            ImGui::SetNextItemWidth(-FLT_MIN);
            input_text_str("Working Dir", editor_bot_.pc_workspace_dir);
            if (ImGui::IsItemHovered()) {
                ImGui::SetTooltip("Default folder for PC file/shell tools (blank = workspace root).");
            }
        }

        ImGui::Spacing();
        ImGui::Separator();
        ImGui::Spacing();

        ImGui::TextColored(ImVec4(0.55f, 0.85f, 1.0f, 1.0f), "Instructions");
        input_text_multiline_str("##BotInstructions", editor_bot_.instructions, ImVec2(-FLT_MIN, 110.0f));

        ImGui::Spacing();
        ImGui::TextColored(ImVec4(0.55f, 0.85f, 1.0f, 1.0f), "Memory");
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("Persisted in bots/<id>/memory.md");
        input_text_multiline_str("##BotMemory", editor_bot_.memory, ImVec2(-FLT_MIN, 84.0f));

        ImGui::Spacing();
        ImGui::TextColored(ImVec4(0.55f, 0.85f, 1.0f, 1.0f), "Skills");
        if (skills_.empty()) {
            ImGui::TextDisabled("No skills yet. Create one in Studio > Skills.");
        } else {
            for (const auto& sk : skills_) {
                auto it = std::find(editor_bot_.enabled_skills.begin(), editor_bot_.enabled_skills.end(), sk.slug);
                bool enabled = (it != editor_bot_.enabled_skills.end());
                std::string lbl = sk.name + " (" + sk.slug + ")";
                if (ImGui::Checkbox(lbl.c_str(), &enabled)) {
                    if (enabled && it == editor_bot_.enabled_skills.end()) {
                        editor_bot_.enabled_skills.push_back(sk.slug);
                    } else if (!enabled && it != editor_bot_.enabled_skills.end()) {
                        editor_bot_.enabled_skills.erase(it);
                    }
                }
                if (!sk.description.empty() && ImGui::IsItemHovered()) {
                    ImGui::SetTooltip("%s", sk.description.c_str());
                }
            }
        }

        ImGui::EndChild();

        ImGui::Separator();
        if (!editor_error_.empty()) {
            ImGui::TextColored(ImVec4(0.95f, 0.35f, 0.35f, 1.0f), "%s", editor_error_.c_str());
            ImGui::SameLine();
        }

        if (ImGui::Button("Save Bot", ImVec2(105.0f, 0.0f))) {
            if (editor_bot_.name.empty()) {
                editor_error_ = "Bot name is required.";
            } else {
                if (editing_new_bot_) {
                    std::string base_id = BotStore::slugify(editor_bot_.name);
                    if (base_id.empty()) base_id = BotStore::make_unique_id("bot");
                    std::string cand = base_id;
                    int suffix = 2;
                    while (std::any_of(bots_.begin(), bots_.end(), [&](const BotProfile& b) { return b.id == cand; })) {
                        cand = base_id + "-" + std::to_string(suffix++);
                    }
                    editor_bot_.id = cand;
                }
                std::string err;
                if (store_.save_bot(editor_bot_, &err)) {
                    reload_store();
                    select_bot(editor_bot_.id, true);
                    status_banner_ = "Saved bot '" + editor_bot_.name + "'.";
                    ImGui::CloseCurrentPopup();
                } else {
                    editor_error_ = err;
                }
            }
        }

        if (!editing_new_bot_) {
            ImGui::SameLine();
            if (ImGui::Button("Duplicate", ImVec2(95.0f, 0.0f))) {
                BotProfile dup = editor_bot_;
                dup.name += " Copy";
                dup.id = BotStore::make_unique_id(BotStore::slugify(editor_bot_.name));
                dup.created_at.clear();
                std::string err;
                if (store_.save_bot(dup, &err)) {
                    reload_store();
                    select_bot(dup.id, true);
                    status_banner_ = "Duplicated bot as '" + dup.name + "'.";
                    ImGui::CloseCurrentPopup();
                }
            }

            ImGui::SameLine();
            ImGui::BeginDisabled(bots_.size() <= 1 || engine_.is_generating());
            ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.65f, 0.18f, 0.18f, 1.0f));
            if (ImGui::Button("Delete Bot", ImVec2(95.0f, 0.0f))) {
                std::string del_id = editor_bot_.id;
                store_.delete_bot(del_id);
                reload_store();
                if (!bots_.empty()) {
                    select_bot(bots_.front().id, true);
                } else {
                    active_bot_id_.clear();
                }
                status_banner_ = "Deleted bot '" + del_id + "'.";
                ImGui::CloseCurrentPopup();
            }
            ImGui::PopStyleColor();
            ImGui::EndDisabled();
        }

        ImGui::SameLine();
        if (ImGui::Button("Cancel", ImVec2(85.0f, 0.0f))) {
            ImGui::CloseCurrentPopup();
        }

        ImGui::EndPopup();
    }
}

void AppUI::render_rename_chat_modal() {
    if (open_rename_chat_popup_) {
        ImGui::OpenPopup("Rename Chat");
        open_rename_chat_popup_ = false;
    }

    if (ImGui::BeginPopupModal("Rename Chat", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
        ImGui::SetNextItemWidth(340.0f);
        bool enter = input_text_str("Title", rename_chat_title_, ImGuiInputTextFlags_EnterReturnsTrue);
        ImGui::Spacing();
        if (ImGui::Button("Save", ImVec2(100.0f, 0.0f)) || enter) {
            if (!rename_chat_title_.empty()) {
                SavedChat c;
                if (store_.load_chat(active_bot_id_, rename_chat_id_, c)) {
                    c.title = rename_chat_title_;
                    std::string err;
                    if (store_.save_chat(c, &err)) {
                        if (active_chat_has_id_ && active_chat_.id == c.id) {
                            active_chat_.title = c.title;
                        }
                        current_chats_ = store_.list_chats(active_bot_id_);
                        status_banner_ = "Renamed conversation.";
                    } else {
                        status_banner_ = "Save error: " + err;
                    }
                }
            }
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine();
        if (ImGui::Button("Cancel", ImVec2(100.0f, 0.0f))) {
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }
}

void AppUI::render_delete_chat_modal() {
    if (open_delete_chat_popup_) {
        ImGui::OpenPopup("Delete Chat?");
        open_delete_chat_popup_ = false;
    }

    if (ImGui::BeginPopupModal("Delete Chat?", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
        ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + 340.0f);
        ImGui::TextWrapped("Permanently delete \"%s\"?",
                           delete_chat_title_.c_str());
        ImGui::PopTextWrapPos();
        ImGui::Spacing();

        ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.70f, 0.20f, 0.20f, 1.0f));
        if (ImGui::Button("Delete", ImVec2(100.0f, 0.0f))) {
            std::string err;
            if (store_.delete_chat(active_bot_id_, delete_chat_id_, &err)) {
                current_chats_ = store_.list_chats(active_bot_id_);
                status_banner_ = "Deleted conversation.";
                if (active_chat_has_id_ && active_chat_.id == delete_chat_id_) {
                    auto next_it = std::find_if(current_chats_.begin(), current_chats_.end(),
                                                [](const SavedChat& c) { return !c.archived; });
                    if (next_it != current_chats_.end()) {
                        open_chat(next_it->id);
                    } else {
                        start_new_chat();
                    }
                }
            } else {
                status_banner_ = "Save error: " + err;
            }
            ImGui::CloseCurrentPopup();
        }
        ImGui::PopStyleColor();

        ImGui::SameLine();
        if (ImGui::Button("Cancel", ImVec2(100.0f, 0.0f))) {
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }
}



void AppUI::load_recommended() {
    recommended_loaded_ = true;
    recommended_.clear();
    std::ifstream f(fs::path(workspace_root_) / "models" / "recommended.json", std::ios::binary);
    if (!f) return;
    try {
        nlohmann::json j = nlohmann::json::parse(f);
        for (const auto& m : j.value("models", nlohmann::json::array())) {
            RecommendedModel r;
            r.name = m.value("name", "");
            r.params = m.value("params", "");
            r.quant = m.value("quant", "");
            r.license = m.value("license", "");
            r.good_for = m.value("good_for", "");
            r.kind = m.value("kind", "base");
            r.url = m.value("url", "");
            r.filename = m.value("filename", "");
            r.size_bytes = m.value("size_bytes", uint64_t{0});
            r.context = m.value("context", 0u);
            recommended_.push_back(std::move(r));
        }
    } catch (...) {}
}

void AppUI::render_download_panel() {
    if (downloader_.consume_completed()) {
        rescan_models();
    }
    if (!show_download_panel_) return;

    ImGui::Spacing();
    ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 4.0f);
    ImGui::BeginChild("DownloadUrlPanel", ImVec2(0.0f, 0.0f),
                      ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY);

    const bool busy = downloader_.busy();
    const float avail = ImGui::GetContentRegionAvail().x;
    const char* kinds[] = {"Base", "LoRA", "Embeddings"};
    const float kind_w = 120.0f;
    const float btn_w = 90.0f;
    const float spacing = ImGui::GetStyle().ItemSpacing.x;

    ImGui::BeginDisabled(busy);
    float url_w = avail - kind_w - btn_w - spacing * 2.0f;
    if (url_w < 160.0f) url_w = avail; // narrow window: stack
    ImGui::SetNextItemWidth(url_w);
    ImGui::InputTextWithHint("##dlurl", "https://huggingface.co/.../model.gguf", download_url_buf_, sizeof(download_url_buf_));
    if (url_w != avail) ImGui::SameLine();
    ImGui::SetNextItemWidth(url_w == avail ? std::min(kind_w, avail) : kind_w);
    ImGui::Combo("##dlkind", &download_kind_idx_, kinds, IM_ARRAYSIZE(kinds));
    if (url_w != avail) ImGui::SameLine();
    const char* kind_ids[] = {"base", "loras", "embeddings"};
    if (!busy) {
        if (ImGui::Button("Download", ImVec2(btn_w, 0.0f))) {
            downloader_.start(download_url_buf_, kind_ids[std::clamp(download_kind_idx_, 0, 2)], true);
        }
    }
    ImGui::EndDisabled();
    if (busy) {
        if (ImGui::Button("Cancel", ImVec2(btn_w, 0.0f))) downloader_.cancel();
    }

    DownloadStatus st = downloader_.status();
    if (st.state == DownloadState::Running || st.state == DownloadState::Verifying) {
        float frac = st.total > 0 ? static_cast<float>(static_cast<double>(st.done) / static_cast<double>(st.total)) : 0.0f;
        char overlay[96];
        if (st.state == DownloadState::Verifying) {
            std::snprintf(overlay, sizeof(overlay), "Verifying...");
        } else if (st.total > 0) {
            std::snprintf(overlay, sizeof(overlay), "%.1f / %.1f MB", st.done / 1048576.0, st.total / 1048576.0);
        } else {
            std::snprintf(overlay, sizeof(overlay), "%.1f MB", st.done / 1048576.0);
        }
        ImGui::ProgressBar(st.state == DownloadState::Verifying ? 1.0f : frac, ImVec2(-1.0f, 0.0f), overlay);
    } else if (st.state == DownloadState::Done) {
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.40f, 0.92f, 0.56f, 1.0f));
        ImGui::TextWrapped("%s", st.message.c_str());
        ImGui::PopStyleColor();
    } else if (st.state == DownloadState::Failed || st.state == DownloadState::Cancelled) {
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.98f, 0.55f, 0.35f, 1.0f));
        ImGui::TextWrapped("%s", st.message.c_str());
        ImGui::PopStyleColor();
    } else {
        ImGui::TextDisabled("HTTPS only. Your click starts this one download.");
    }


    if (!recommended_loaded_) load_recommended();
    if (!recommended_.empty() && ImGui::TreeNodeEx("Recommended", ImGuiTreeNodeFlags_DefaultOpen)) {
        auto snap = telemetry_.snapshot();
        uint64_t vram_mb = snap.vram_total_mb;
        uint64_t ram_mb = snap.ram_total_mb;
        if (ImGui::BeginTable("RecTbl", 8, ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_ScrollY, ImVec2(0.0f, 230.0f))) {
            ImGui::TableSetupColumn("Model", ImGuiTableColumnFlags_WidthStretch, 1.6f);
            ImGui::TableSetupColumn("Params", ImGuiTableColumnFlags_WidthFixed, 52.0f);
            ImGui::TableSetupColumn("Quant", ImGuiTableColumnFlags_WidthFixed, 58.0f);
            ImGui::TableSetupColumn("Size", ImGuiTableColumnFlags_WidthFixed, 72.0f);
            ImGui::TableSetupColumn("Context", ImGuiTableColumnFlags_WidthFixed, 62.0f);
            ImGui::TableSetupColumn("Licence", ImGuiTableColumnFlags_WidthFixed, 78.0f);
            ImGui::TableSetupColumn("Fit", ImGuiTableColumnFlags_WidthStretch, 1.0f);
            ImGui::TableSetupColumn("", ImGuiTableColumnFlags_WidthFixed, 86.0f);
            ImGui::TableHeadersRow();
            for (size_t i = 0; i < recommended_.size(); ++i) {
                const auto& r = recommended_[i];
                ImGui::TableNextRow();
                ImGui::PushID(static_cast<int>(7000 + i));
                ImGui::TableNextColumn();
                ImGui::TextUnformatted(r.name.c_str());
                if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", r.good_for.c_str());
                ImGui::TableNextColumn();
                ImGui::TextUnformatted(r.params.c_str());
                ImGui::TableNextColumn();
                ImGui::TextUnformatted(r.quant.c_str());
                ImGui::TableNextColumn();
                ImGui::TextUnformatted(format_bytes(r.size_bytes).c_str());
                ImGui::TableNextColumn();
                ImGui::Text("%uK", r.context / 1024);
                ImGui::TableNextColumn();
                ImGui::TextUnformatted(r.license.c_str());
                ImGui::TableNextColumn();
                uint64_t need_mb = static_cast<uint64_t>(r.size_bytes / (1024.0 * 1024.0) * 1.15) + 512;
                const char* fit = "RAM";
                ImVec4 col(0.85f, 0.80f, 0.45f, 1.0f);
                if (vram_mb > 0 && need_mb + 512 < vram_mb) { fit = "Fits GPU"; col = ImVec4(0.40f, 0.92f, 0.56f, 1.0f); }
                else if (vram_mb > 0 && need_mb < vram_mb + ram_mb / 4) { fit = "GPU + RAM"; }
                else if (need_mb > ram_mb) { fit = "Too big"; col = ImVec4(0.95f, 0.35f, 0.35f, 1.0f); }
                ImGui::TextColored(col, "%s", fit);
                if (ImGui::IsItemHovered()) ImGui::SetTooltip("Estimate ~%llu MiB with context. VRAM %llu MiB, RAM %llu MiB.",
                    static_cast<unsigned long long>(need_mb), static_cast<unsigned long long>(vram_mb), static_cast<unsigned long long>(ram_mb));
                ImGui::TableNextColumn();
                fs::path dest = fs::path(workspace_root_) / "models" / (r.kind == "embeddings" ? "embeddings" : r.kind == "loras" ? "loras" : "base") / r.filename;
                std::error_code ec;
                if (fs::exists(dest, ec)) {
                    ImGui::TextDisabled("Installed");
                } else {
                    ImGui::BeginDisabled(downloader_.busy());
                    if (ImGui::SmallButton("Download")) {
                        downloader_.start(r.url, r.kind, true);
                    }
                    ImGui::EndDisabled();
                }
                ImGui::PopID();
            }
            ImGui::EndTable();
        }
        ImGui::TreePop();
    }
    ImGui::EndChild();
    ImGui::PopStyleVar();
}

void AppUI::render_models_subtab() {
    ImGui::BeginChild("ModelsSubtabScroll", ImVec2(0.0f, 0.0f), ImGuiChildFlags_None);

    // --- CONTROLS BAR ---
    if (ImGui::Button("Refresh")) {
        rescan_models();
    }
    ImGui::SameLine();
    if (ImGui::Button("Download URL")) {
        show_download_panel_ = !show_download_panel_;
    }
    ImGui::SameLine();
    if (engine_.is_model_loaded()) {
        ImGui::BeginDisabled(engine_.is_busy());
        if (ImGui::Button("Unload All")) {
            engine_.request_unload_all_models();
        }
        ImGui::EndDisabled();
        ImGui::SameLine();
    }
    if (!engine_.active_lora_name().empty()) {
        ImGui::BeginDisabled(engine_.is_busy());
        if (ImGui::Button("Clear LoRA")) {
            engine_.request_clear_lora();
        }
        ImGui::EndDisabled();
    }

    const char* presets[] = {
        "8 GB Safe (Q8_0 KV, 4096 ctx)",
        "8 GB Tight (Q4_0 KV, 8192 ctx)",
        "Full KV (F16 KV, 4096 ctx)"
    };
    float avail_w = ImGui::GetContentRegionAvail().x;
    ImGui::SetNextItemWidth(std::clamp(avail_w * 0.42f, 220.0f, 340.0f));
    if (ImGui::Combo("VRAM Preset", &vram_preset_idx_, presets, IM_ARRAYSIZE(presets))) {
        if (vram_preset_idx_ == 0) {
            load_opts_.kv_cache_type = KvCacheType::Q8_0;
            load_opts_.flash_attn    = true;
            load_opts_.n_ctx         = 4096;
        } else if (vram_preset_idx_ == 1) {
            load_opts_.kv_cache_type = KvCacheType::Q4_0;
            load_opts_.flash_attn    = true;
            load_opts_.n_ctx         = 8192;
        } else {
            load_opts_.kv_cache_type = KvCacheType::F16;
            load_opts_.flash_attn    = true;
            load_opts_.n_ctx         = 4096;
        }
    }

    if (avail_w > 780.0f) ImGui::SameLine(0.0f, 16.0f);
    const char* mem_modes[] = {
        "Auto (VRAM -> RAM)",
        "RAM Only (CPU)",
        "Manual GPU Layers"
    };
    ImGui::SetNextItemWidth(std::clamp(avail_w * 0.32f, 200.0f, 260.0f));
    if (ImGui::Combo("Placement", &memory_mode_idx_, mem_modes, IM_ARRAYSIZE(mem_modes))) {
        if (memory_mode_idx_ == 0) {
            load_opts_.memory_mode = MemoryMode::AutoSpillover;
        } else if (memory_mode_idx_ == 1) {
            load_opts_.memory_mode = MemoryMode::RamOnly;
        } else {
            load_opts_.memory_mode = MemoryMode::GpuPreferred;
        }
    }
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("Auto fits layers into remaining free VRAM (reserving 1024 MiB) and spills overflow—or GPU-less PCs—cleanly into normal System RAM across multiple resident models.");
    }
    if (memory_mode_idx_ == 2) {
        ImGui::SetNextItemWidth(160.0f);
        ImGui::SliderInt("GPU Layers", &load_opts_.n_gpu_layers, 0, 99);
    }

    {
        auto devs = LlamaEngine::list_compute_devices();
        if (devs.empty()) {
            ImGui::TextDisabled("CPU only. Auto uses System RAM.");
        } else if (devs.size() == 1) {
            ImGui::TextDisabled("Device: %s (%s)", devs[0].description.c_str(), devs[0].backend.c_str());
        } else {
            if (device_names_.empty()) {
                device_names_.push_back("Auto");
                for (const auto& d : devs) device_names_.push_back(d.name + " - " + d.description);
                device_names_.push_back("CPU");
            }
            std::vector<const char*> items;
            for (const auto& n : device_names_) items.push_back(n.c_str());
            ImGui::SetNextItemWidth(std::clamp(avail_w * 0.36f, 220.0f, 360.0f));
            if (ImGui::Combo("Device", &device_idx_, items.data(), static_cast<int>(items.size()))) {
                if (device_idx_ <= 0) load_opts_.device_name.clear();
                else if (device_idx_ == static_cast<int>(devs.size()) + 1) load_opts_.device_name = "cpu";
                else load_opts_.device_name = devs[static_cast<size_t>(device_idx_ - 1)].name;
            }
        }
    }

    render_download_panel();

    // --- MULTI-MODEL RESIDENT POOL SECTION ---
    ImGui::Spacing();
    ImGui::Separator();
    ImGui::Spacing();

    auto resident = engine_.loaded_models();
    ImGui::TextColored(ImVec4(0.55f, 0.85f, 1.0f, 1.0f), "Loaded Pool (%zu)", resident.size());
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("Multiple models stay resident simultaneously. Click Load below to add more.");
    }

    if (resident.empty()) {
        ImGui::TextDisabled("No models loaded.");
    } else if (ImGui::BeginTable("ResidentPoolTbl", 5,
                                 ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg |
                                 ImGuiTableFlags_Resizable | ImGuiTableFlags_SizingStretchProp)) {
        ImGui::TableSetupColumn("Resident Model", ImGuiTableColumnFlags_WidthStretch, 2.4f);
        ImGui::TableSetupColumn("Placement",      ImGuiTableColumnFlags_WidthStretch, 1.6f);
        ImGui::TableSetupColumn("Weights / KV",   ImGuiTableColumnFlags_WidthStretch, 1.2f);
        ImGui::TableSetupColumn("Active LoRA",    ImGuiTableColumnFlags_WidthStretch, 1.2f);
        ImGui::TableSetupColumn("Actions",        ImGuiTableColumnFlags_WidthFixed,   160.0f);
        ImGui::TableHeadersRow();

        for (size_t i = 0; i < resident.size(); ++i) {
            const auto& rm = resident[i];
            ImGui::TableNextRow();
            ImGui::PushID(static_cast<int>(5000 + i));

            ImGui::TableNextColumn();
            if (rm.is_active) {
                ImGui::TextColored(ImVec4(0.40f, 0.92f, 0.56f, 1.0f), "* %s", rm.key.c_str());
            } else {
                ImGui::TextUnformatted(rm.key.c_str());
            }

            ImGui::TableNextColumn();
            ImVec4 bcol = placement_badge_color(rm.placement.placement_label);
            ImGui::PushStyleColor(ImGuiCol_Button, bcol);
            ImGui::PushStyleColor(ImGuiCol_ButtonHovered, bcol);
            ImGui::SmallButton(rm.placement.placement_label.c_str());
            ImGui::PopStyleColor(2);
            if (ImGui::IsItemHovered() && !rm.placement.reason.empty()) {
                ImGui::SetTooltip("%s", rm.placement.reason.c_str());
            }

            ImGui::TableNextColumn();
            ImGui::Text("%llu / ~%llu MiB",
                        static_cast<unsigned long long>(rm.placement.model_size_mb),
                        static_cast<unsigned long long>(rm.placement.estimated_kv_mb));

            ImGui::TableNextColumn();
            ImGui::TextDisabled("%s", rm.active_lora_name.empty() ? "(none)" : rm.active_lora_name.c_str());

            ImGui::TableNextColumn();
            if (rm.is_active) {
                ImGui::TextColored(ImVec4(0.40f, 0.92f, 0.56f, 1.0f), "Active");
            } else {
                ImGui::BeginDisabled(engine_.is_busy());
                if (ImGui::SmallButton("Select")) {
                    engine_.request_set_active_model(rm.key);
                }
                ImGui::EndDisabled();
            }
            ImGui::SameLine();
            ImGui::BeginDisabled(engine_.is_busy());
            ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.60f, 0.20f, 0.20f, 1.0f));
            if (ImGui::SmallButton("Unload")) {
                engine_.request_unload_model(rm.key);
            }
            ImGui::PopStyleColor();
            ImGui::EndDisabled();

            ImGui::PopID();
        }
        ImGui::EndTable();
    }

    // --- BASE MODELS LIBRARY ---
    ImGui::Spacing();
    ImGui::Separator();
    ImGui::Spacing();
    ImGui::Text("Base Models");
    if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s\\models\\base", workspace_root_.c_str());

    if (base_models_.empty()) {
        ImGui::TextDisabled("Drop .gguf files into models\\base\\ and click Refresh.");
    } else if (ImGui::BeginTable("BaseModelsTbl", 6,
                                 ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg |
                                 ImGuiTableFlags_Resizable | ImGuiTableFlags_SizingStretchProp)) {
        ImGui::TableSetupColumn("File",        ImGuiTableColumnFlags_WidthStretch, 2.5f);
        ImGui::TableSetupColumn("Size",        ImGuiTableColumnFlags_WidthFixed,   80.0f);
        ImGui::TableSetupColumn("Arch / Ctx",  ImGuiTableColumnFlags_WidthStretch, 1.1f);
        ImGui::TableSetupColumn("GGUF Safety", ImGuiTableColumnFlags_WidthStretch, 1.0f);
        ImGui::TableSetupColumn("SHA-256",     ImGuiTableColumnFlags_WidthFixed,   125.0f);
        ImGui::TableSetupColumn("Actions",     ImGuiTableColumnFlags_WidthFixed,   225.0f);
        ImGui::TableHeadersRow();

        for (size_t i = 0; i < base_models_.size(); ++i) {
            auto& m = base_models_[i];
            bool in_pool   = engine_.is_model_in_pool(m.filename);
            bool is_active = (engine_.active_model_name() == m.filename);

            ImGui::TableNextRow();
            ImGui::PushID(static_cast<int>(i));

            ImGui::TableNextColumn();
            if (is_active) {
                ImGui::TextColored(ImVec4(0.40f, 0.92f, 0.56f, 1.0f), "* %s", m.filename.c_str());
            } else {
                ImGui::TextUnformatted(m.filename.c_str());
            }

            ImGui::TableNextColumn();
            ImGui::TextUnformatted(format_bytes(m.size_bytes).c_str());

            ImGui::TableNextColumn();
            if (m.inspection.valid_gguf) {
                ImGui::Text("%s / %u", m.inspection.architecture.empty() ? "?" : m.inspection.architecture.c_str(),
                            m.inspection.context_length);
            } else {
                ImGui::TextColored(ImVec4(0.9f, 0.3f, 0.3f, 1.0f), "Invalid");
            }

            ImGui::TableNextColumn();
            if (!m.inspection.valid_gguf) {
                ImGui::TextColored(ImVec4(0.9f, 0.3f, 0.3f, 1.0f), "BAD HEADER");
            } else if (m.inspection.has_trailing_data) {
                ImGui::TextColored(ImVec4(0.95f, 0.28f, 0.28f, 1.0f), "TRAILING +%llu B",
                                   static_cast<unsigned long long>(m.inspection.trailing_bytes));
            } else {
                ImGui::TextColored(ImVec4(0.35f, 0.90f, 0.50f, 1.0f), "CLEAN");
            }

            ImGui::TableNextColumn();
            if (m.inspection.sha256_hex.empty()) {
                if (ImGui::SmallButton("SHA-256")) {
                    m.inspection.sha256_hex = GgufInspector::sha256_file(m.full_path);
                }
            } else {
                ImGui::Text("%.12s...", m.inspection.sha256_hex.c_str());
                if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", m.inspection.sha256_hex.c_str());
            }

            ImGui::TableNextColumn();
            if (!in_pool) {
                ImGui::BeginDisabled(!m.inspection.valid_gguf || engine_.is_busy());
                if (ImGui::SmallButton("Load")) {
                    pending_lora_model_.clear();
                    pending_lora_file_.clear();
                    pending_lora_clear_ = false;
                    engine_.request_load_model(m.full_path, load_opts_);
                }
                ImGui::EndDisabled();
            } else {
                if (!is_active) {
                    ImGui::BeginDisabled(engine_.is_busy());
                    if (ImGui::SmallButton("Select")) {
                        engine_.request_set_active_model(m.filename);
                    }
                    ImGui::EndDisabled();
                    ImGui::SameLine();
                }
                ImGui::BeginDisabled(engine_.is_busy());
                ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.60f, 0.20f, 0.20f, 1.0f));
                if (ImGui::SmallButton("Unload")) {
                    engine_.request_unload_model(m.filename);
                }
                ImGui::PopStyleColor();
                ImGui::EndDisabled();
            }
            if (m.inspection.has_embedded_template) {
                ImGui::SameLine();
                if (ImGui::SmallButton("Template")) {
                    modal_model_name_    = m.filename;
                    modal_template_text_ = m.inspection.embedded_template;
                    show_template_modal_ = true;
                }
            }

            ImGui::PopID();
        }
        ImGui::EndTable();
    }

    ImGui::Spacing();
    ImGui::Separator();
    ImGui::Spacing();

    ImGui::Text("LoRA Adapters");
    if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s\\models\\loras", workspace_root_.c_str());
    ImGui::SameLine(0.0f, 16.0f);
    ImGui::SetNextItemWidth(130.0f);
    ImGui::SliderFloat("Scale", &lora_scale_, 0.1f, 2.0f, "%.2f");

    if (lora_adapters_.empty()) {
        ImGui::TextDisabled("Place .gguf LoRAs in models\\loras\\.");
    } else if (ImGui::BeginTable("LorasTbl", 4,
                                 ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg |
                                 ImGuiTableFlags_Resizable | ImGuiTableFlags_SizingStretchProp)) {
        ImGui::TableSetupColumn("Adapter File", ImGuiTableColumnFlags_WidthStretch, 2.5f);
        ImGui::TableSetupColumn("Size",         ImGuiTableColumnFlags_WidthFixed,   90.0f);
        ImGui::TableSetupColumn("Safety",       ImGuiTableColumnFlags_WidthStretch, 1.0f);
        ImGui::TableSetupColumn("Action",       ImGuiTableColumnFlags_WidthFixed,   140.0f);
        ImGui::TableHeadersRow();

        for (size_t i = 0; i < lora_adapters_.size(); ++i) {
            const auto& l = lora_adapters_[i];
            ImGui::TableNextRow();
            ImGui::PushID(static_cast<int>(1000 + i));

            ImGui::TableNextColumn();
            ImGui::TextUnformatted(l.filename.c_str());

            ImGui::TableNextColumn();
            ImGui::TextUnformatted(format_bytes(l.size_bytes).c_str());

            ImGui::TableNextColumn();
            if (l.inspection.has_trailing_data) {
                ImGui::TextColored(ImVec4(0.95f, 0.28f, 0.28f, 1.0f), "TRAILING DATA");
            } else if (l.inspection.valid_gguf) {
                ImGui::TextColored(ImVec4(0.35f, 0.90f, 0.50f, 1.0f), "CLEAN");
            } else {
                ImGui::TextColored(ImVec4(0.9f, 0.3f, 0.3f, 1.0f), "INVALID");
            }

            ImGui::TableNextColumn();
            ImGui::BeginDisabled(!engine_.is_model_loaded() || !l.inspection.valid_gguf || engine_.is_busy());
            if (ImGui::SmallButton("Apply")) {
                engine_.request_apply_lora(l.full_path, lora_scale_);
            }
            ImGui::EndDisabled();

            ImGui::PopID();
        }
        ImGui::EndTable();
    }

    ImGui::Spacing();
    ImGui::Separator();
    ImGui::Spacing();
    ImGui::Text("Embeddings");
    if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s\\models\\embeddings", workspace_root_.c_str());
    if (embedding_models_.empty()) {
        ImGui::TextDisabled("None in models\\embeddings.");
    } else if (ImGui::BeginTable("EmbedTbl", 4,
                                 ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg |
                                 ImGuiTableFlags_Resizable | ImGuiTableFlags_SizingStretchProp)) {
        ImGui::TableSetupColumn("File",   ImGuiTableColumnFlags_WidthStretch, 2.5f);
        ImGui::TableSetupColumn("Size",   ImGuiTableColumnFlags_WidthFixed,   90.0f);
        ImGui::TableSetupColumn("Arch",   ImGuiTableColumnFlags_WidthStretch, 1.0f);
        ImGui::TableSetupColumn("Safety", ImGuiTableColumnFlags_WidthStretch, 1.0f);
        ImGui::TableHeadersRow();
        for (size_t i = 0; i < embedding_models_.size(); ++i) {
            const auto& e = embedding_models_[i];
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(e.filename.c_str());
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(format_bytes(e.size_bytes).c_str());
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(e.inspection.valid_gguf ? (e.inspection.architecture.empty() ? "?" : e.inspection.architecture.c_str()) : "Invalid");
            ImGui::TableNextColumn();
            if (e.inspection.valid_gguf && !e.inspection.has_trailing_data) {
                ImGui::TextColored(ImVec4(0.35f, 0.90f, 0.50f, 1.0f), "CLEAN");
            } else {
                ImGui::TextColored(ImVec4(0.9f, 0.3f, 0.3f, 1.0f), "CHECK");
            }
        }
        ImGui::EndTable();
    }

    ImGui::EndChild();
}

void AppUI::render_template_inspector_modal() {
    if (show_template_modal_) {
        ImGui::OpenPopup("GGUF Template (Read-Only)");
        show_template_modal_ = false;
    }

    if (ImGui::BeginPopupModal("GGUF Template (Read-Only)", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
        ImGui::Text("Model: %s", modal_model_name_.c_str());
        ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + 620.0f);
        ImGui::TextColored(ImVec4(0.95f, 0.75f, 0.25f, 1.0f),
                           "Ignored by default — SkyAI uses built-in templates.");
        ImGui::PopTextWrapPos();
        ImGui::Separator();
        ImGui::BeginChild("TplText", ImVec2(640.0f, 320.0f), ImGuiChildFlags_Borders);
        ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + 610.0f);
        ImGui::TextWrapped("%s", modal_template_text_.c_str());
        ImGui::PopTextWrapPos();
        ImGui::EndChild();
        if (ImGui::Button("Close", ImVec2(120.0f, 0.0f))) {
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }
}


void AppUI::render_projects_subtab() {
    ImGui::Spacing();
    float avail_w = ImGui::GetContentRegionAvail().x;
    float left_w  = std::clamp(avail_w * 0.28f, 200.0f, 280.0f);

    ImGui::BeginChild("ProjectsListPane", ImVec2(left_w, 0.0f), ImGuiChildFlags_Borders);
    ImGui::TextColored(ImVec4(0.55f, 0.85f, 1.0f, 1.0f), "Projects");
    ImGui::SameLine(std::max(80.0f, ImGui::GetContentRegionAvail().x - 10.0f));
    if (ImGui::SmallButton("+ New")) {
        editing_new_project_      = true;
        selected_project_id_.clear();
        editor_project_           = ProjectProfile{};
        editor_project_knowledge_.clear();
        selected_project_checkpoints_.clear();
        project_status_.clear();
    }
    ImGui::Separator();

    if (projects_.empty()) {
        ImGui::TextDisabled("No projects yet.\nClick + New to attach a local codebase.");
    } else {
        for (const auto& p : projects_) {
            bool sel = (!editing_new_project_ && p.id == selected_project_id_);
            std::string lbl = p.name + "##proj_" + p.id;
            if (ImGui::Selectable(lbl.c_str(), sel)) {
                editing_new_project_          = false;
                selected_project_id_          = p.id;
                editor_project_               = p;
                editor_project_knowledge_     = project_store_.load_knowledge(p.id);
                selected_project_checkpoints_ = project_store_.list_checkpoints(p.id);
                project_status_.clear();
            }
            if (ImGui::IsItemHovered()) {
                ImGui::SetTooltip("Root: %s\nFiles: %zu", p.root_path.c_str(), p.file_count);
            }
        }
    }
    ImGui::EndChild();

    ImGui::SameLine();

    ImGui::BeginChild("ProjectEditorPane", ImVec2(0.0f, 0.0f), ImGuiChildFlags_Borders);
    if (!editing_new_project_ && selected_project_id_.empty()) {
        ImGui::TextDisabled("Select a project or click + New.");
    } else {
        ImGui::TextColored(ImVec4(0.55f, 0.85f, 1.0f, 1.0f),
                           "%s", editing_new_project_ ? "New Project" : ("Project: " + editor_project_.name).c_str());
        ImGui::Separator();

        input_text_str("Name", editor_project_.name);
        input_text_str("Root Folder", editor_project_.root_path);
        input_text_str("Description", editor_project_.description);

        if (!editor_project_.last_learned_at.empty()) {
            ImGui::TextDisabled("Last learned: %s  |  Files scanned: %zu",
                                editor_project_.last_learned_at.c_str(), editor_project_.file_count);
        }

        ImGui::Spacing();
        if (ImGui::Button("Save Project", ImVec2(110.0f, 0.0f))) {
            if (editor_project_.name.empty() || editor_project_.root_path.empty()) {
                project_status_ = "Name and Root Folder are required.";
            } else {
                std::string err;
                if (project_store_.save_project(editor_project_, &err)) {
                    editing_new_project_ = false;
                    selected_project_id_ = editor_project_.id;
                    reload_projects();
                    project_status_ = "Saved project '" + editor_project_.name + "'.";
                } else {
                    project_status_ = "Save failed: " + err;
                }
            }
        }

        if (!editing_new_project_ && !selected_project_id_.empty()) {
            ImGui::SameLine();
            ImGui::BeginDisabled(learn_running_.load());
            ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.16f, 0.50f, 0.34f, 1.0f));
            if (ImGui::Button(learn_running_.load() ? "Learning..." : "Learn Workspace", ImVec2(130.0f, 0.0f))) {
                launch_learn_project_async(selected_project_id_);
            }
            ImGui::PopStyleColor();
            ImGui::EndDisabled();

            ImGui::SameLine();
            if (ImGui::Button("Attach to Chat", ImVec2(115.0f, 0.0f))) {
                active_chat_.project_id = selected_project_id_;
                save_active_chat();
                project_status_ = "Attached to active chat.";
                status_banner_  = "Attached project '" + editor_project_.name + "' to chat.";
            }

            ImGui::SameLine();
            ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.62f, 0.20f, 0.20f, 1.0f));
            if (ImGui::Button("Delete", ImVec2(76.0f, 0.0f))) {
                std::string del_id = selected_project_id_;
                project_store_.delete_project(del_id);
                if (active_chat_.project_id == del_id) {
                    active_chat_.project_id.clear();
                    save_active_chat();
                }
                selected_project_id_.clear();
                reload_projects();
                project_status_ = "Deleted project.";
            }
            ImGui::PopStyleColor();
        }

        if (!project_status_.empty()) {
            ImGui::Spacing();
            ImGui::TextColored(ImVec4(0.45f, 0.88f, 0.68f, 1.0f), "%s", project_status_.c_str());
        }

        if (!editing_new_project_ && !selected_project_id_.empty()) {
            ImGui::Spacing();
            ImGui::Separator();
            ImGui::TextColored(ImVec4(0.55f, 0.85f, 1.0f, 1.0f), "Living Knowledge (knowledge.md)");
            ImGui::SameLine();
            if (ImGui::SmallButton("Save Knowledge")) {
                std::string err;
                if (project_store_.save_knowledge(selected_project_id_, editor_project_knowledge_, &err)) {
                    project_status_ = "Saved knowledge.md.";
                } else {
                    project_status_ = "Failed: " + err;
                }
            }

            float know_h = std::max(160.0f, ImGui::GetContentRegionAvail().y - 135.0f);
            input_text_multiline_str("##ProjectKnowledgeMd", editor_project_knowledge_, ImVec2(-FLT_MIN, know_h));

            ImGui::Spacing();
            ImGui::TextColored(ImVec4(0.55f, 0.85f, 1.0f, 1.0f),
                               "Project Checkpoints (%zu)", selected_project_checkpoints_.size());
            ImGui::BeginChild("ProjectCpsList", ImVec2(0.0f, 95.0f), ImGuiChildFlags_Borders);
            if (selected_project_checkpoints_.empty()) {
                ImGui::TextDisabled("No checkpoints saved for this project yet.");
            } else {
                for (const auto& cp : selected_project_checkpoints_) {
                    ImGui::PushID(cp.id.c_str());
                    ImGui::Text("%s (%zu msgs)", cp.name.c_str(), cp.message_count);
                    if (!cp.summary.empty()) {
                        ImGui::SameLine();
                        ImGui::TextDisabled("— %s", cp.summary.c_str());
                    }
                    ImGui::PopID();
                }
            }
            ImGui::EndChild();
        }
    }
    ImGui::EndChild();
}

void AppUI::render_checkpoints_modal() {
    if (open_checkpoints_popup_) {
        ImGui::OpenPopup("Memory Checkpoints");
        open_checkpoints_popup_ = false;
    }

    ImVec2 center = ImGui::GetMainViewport()->GetCenter();
    ImGui::SetNextWindowPos(center, ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(540.0f, 420.0f), ImGuiCond_Appearing);

    if (ImGui::BeginPopupModal("Memory Checkpoints", nullptr, ImGuiWindowFlags_NoSavedSettings)) {
        ImGui::TextColored(ImVec4(0.55f, 0.85f, 1.0f, 1.0f), "Save Current Point");
        input_text_str("Name", new_cp_name_);
        input_text_str("Summary", new_cp_summary_);
        if (ImGui::Button("Save Checkpoint", ImVec2(140.0f, 0.0f))) {
            save_named_checkpoint(new_cp_name_, new_cp_summary_);
            new_cp_name_ = "Point " + std::to_string(active_chat_.checkpoints.size() + 1);
            new_cp_summary_.clear();
        }

        ImGui::Spacing();
        ImGui::Separator();
        ImGui::Spacing();

        ImGui::TextColored(ImVec4(0.55f, 0.85f, 1.0f, 1.0f),
                           "Saved Checkpoints (%zu)", active_chat_.checkpoints.size());
        ImGui::BeginChild("ChatCheckpointsScroll", ImVec2(0.0f, -38.0f), ImGuiChildFlags_Borders);
        if (active_chat_.checkpoints.empty()) {
            ImGui::TextDisabled("No checkpoints yet. Save one above or ask a bot to call save_checkpoint.");
        } else {
            int delete_idx  = -1;
            int restore_idx = -1;
            for (size_t i = active_chat_.checkpoints.size(); i-- > 0;) {
                const auto& cp = active_chat_.checkpoints[i];
                ImGui::PushID(static_cast<int>(i));
                ImGui::TextColored(ImVec4(0.45f, 0.88f, 0.72f, 1.0f), "%s", cp.name.c_str());
                ImGui::SameLine();
                ImGui::TextDisabled("(%zu msgs | %s)", cp.message_count, short_timestamp(cp.timestamp).c_str());
                if (!cp.summary.empty()) {
                    ImGui::TextWrapped("%s", cp.summary.c_str());
                }
                ImGui::BeginDisabled(engine_.is_generating() || tool_running_.load());
                if (ImGui::SmallButton("Restore")) {
                    restore_idx = static_cast<int>(i);
                }
                ImGui::EndDisabled();
                ImGui::SameLine();
                if (ImGui::SmallButton("Delete")) {
                    delete_idx = static_cast<int>(i);
                }
                ImGui::Separator();
                ImGui::PopID();
            }
            if (restore_idx >= 0) {
                ChatCheckpoint cp_copy = active_chat_.checkpoints[static_cast<size_t>(restore_idx)];
                restore_checkpoint(cp_copy);
                ImGui::CloseCurrentPopup();
            } else if (delete_idx >= 0) {
                std::string del_cp_id = active_chat_.checkpoints[static_cast<size_t>(delete_idx)].id;
                active_chat_.checkpoints.erase(active_chat_.checkpoints.begin() + delete_idx);
                save_active_chat();
                if (!active_chat_.project_id.empty()) {
                    project_store_.delete_checkpoint(active_chat_.project_id, del_cp_id);
                    reload_projects();
                }
            }
        }
        ImGui::EndChild();

        ImGui::Spacing();
        if (ImGui::Button("Close", ImVec2(90.0f, 0.0f))) {
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }
}

} // namespace skyai
