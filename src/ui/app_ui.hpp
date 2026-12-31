#pragma once

#include "engine/context_manager.hpp"
#include "engine/llama_engine.hpp"
#include "security/gguf_inspector.hpp"
#include "storage/bot_store.hpp"
#include "telemetry/telemetry.hpp"
#include "tools/tool_engine.hpp"
#include "flows/flow.hpp"
#include "flows/flow_runner.hpp"
#include "models/model_download.hpp"
#include "training/training_manager.hpp"
#include "workspace/project_store.hpp"

#include <atomic>
#include <chrono>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace skyai {

struct LocalModelEntry {
    std::string    filename;
    std::string    full_path;
    uint64_t       size_bytes = 0;
    bool           is_lora    = false;
    GgufInspection inspection;
};


class AppUI {
public:
    AppUI(const std::string& workspace_root, Telemetry& telemetry, LlamaEngine& engine);
    ~AppUI();

    void apply_theme();
    void render();
    void on_shutdown();

private:
    void rescan_models();
    void reload_store();
    void reload_projects();
    void select_bot(const std::string& bot_id, bool auto_sync_model = true);
    void start_new_chat();
    void open_chat(const std::string& chat_id);
    void save_active_chat();
    void persist_state();
    void load_model_for_bot(const BotProfile& bot);
    void sync_lora_for_bot(const BotProfile& bot);
    const BotProfile*     active_bot() const;
    BotProfile*           active_bot_mut();
    const ProjectProfile* active_project() const;
    std::string           find_model_path(const std::string& filename, bool is_lora) const;
    std::string           build_effective_system_prompt(const BotProfile& bot) const;

    // Workspace Learning & Checkpoints helpers
    void launch_learn_project_async(const std::string& project_id);
    void poll_learn_results();
    void save_named_checkpoint(const std::string& name, const std::string& summary);
    void restore_checkpoint(const ChatCheckpoint& cp);

    // Generation & Local Tool Engine helpers
    void start_generation_for_active_chat();
    void clear_pending_tools();
    void dispatch_next_pending_tool();
    void launch_tool_async(const ToolCall& call);
    void poll_tool_results();

    void process_engine_events();
    void render_top_bar();
    void render_chat_tab();
    void render_chat_sidebar();
    void render_chat_row(const SavedChat& c, int id_salt, std::string& archive_toggle_id, bool& archive_target_val);
    void render_chat_pane();
    void render_studio_tab();
    void render_models_subtab();
    void render_download_panel();
    void render_skills_subtab();
    void render_projects_subtab();
    void render_flows_subtab();
    void poll_flow_run();
    void render_training_subtab();
    void render_bot_editor_modal();
    void render_rename_chat_modal();
    void render_delete_chat_modal();
    void render_checkpoints_modal();
    void render_template_inspector_modal();

    std::string  workspace_root_;
    Telemetry&   telemetry_;
    LlamaEngine& engine_;
    BotStore     store_;
    ProjectStore project_store_;

    std::chrono::steady_clock::time_point last_telemetry_poll_;

    // Hardened Security: runtime-only web lock (ALWAYS false on launch, never persisted as armed)
    bool global_web_armed_ = false;
    bool web_tainted_turn_ = false;

    // Persistent Bots, Skills, Projects & Conversations
    std::vector<BotProfile>     bots_;
    std::vector<SkillDef>       skills_;
    std::vector<ProjectProfile> projects_;
    std::vector<SavedChat>      current_chats_;
    std::string                 active_bot_id_;
    SavedChat                   active_chat_;
    bool                        active_chat_has_id_ = false;

    // Async Workspace Learner state
    std::atomic<bool> learn_running_{false};
    std::string       learning_project_id_;
    std::thread       learn_worker_;
    std::mutex        learn_res_mutex_;
    bool              learn_res_ready_ = false;
    bool              learn_res_ok_    = false;
    std::string       learn_res_project_id_;
    std::string       learn_res_msg_;

    // Pending LoRA to auto-apply once a bot's base model finishes loading
    std::string pending_lora_model_;
    std::string pending_lora_file_;
    float       pending_lora_scale_ = 1.0f;
    bool        pending_lora_clear_ = false;

    // Local Tool Execution & In-Chat Approval state
    std::deque<ToolCall>   pending_tool_queue_;
    bool                   waiting_tool_approval_ = false;
    std::atomic<bool>      tool_running_{false};
    std::string            running_tool_name_;
    std::thread            tool_worker_;
    std::mutex             tool_res_mutex_;
    std::deque<ToolResult> completed_tool_results_;
    int                    consecutive_tool_steps_ = 0;
    bool                   need_followup_generate_ = false;

    // Chat UI state
    bool        sidebar_visible_   = true;
    float       sidebar_width_     = 280.0f;
    std::string input_text_;
    bool        scroll_to_bottom_  = false;
    std::string status_banner_     = "Ready.";

    // Bot Editor modal state
    bool        open_bot_editor_popup_ = false;
    bool        editing_new_bot_       = false;
    BotProfile  editor_bot_;
    std::string editor_error_;

    // Rename Chat modal state
    bool        open_rename_chat_popup_ = false;
    std::string rename_chat_id_;
    std::string rename_chat_title_;

    // Delete Chat confirmation modal state
    bool        open_delete_chat_popup_ = false;
    std::string delete_chat_id_;
    std::string delete_chat_title_;

    // Checkpoints modal state
    bool        open_checkpoints_popup_ = false;
    std::string new_cp_name_;
    std::string new_cp_summary_;

    // Studio -> Skills tab state
    std::string selected_skill_slug_;
    bool        editing_new_skill_ = false;
    SkillDef    editor_skill_;
    std::string skill_status_;

    // Studio -> Projects tab state
    std::string                    selected_project_id_;
    bool                           editing_new_project_ = false;
    ProjectProfile                 editor_project_;
    std::string                    editor_project_knowledge_;
    std::vector<ProjectCheckpoint> selected_project_checkpoints_;
    std::string                    project_status_;

    // Studio -> Models state
    std::vector<LocalModelEntry> base_models_;
    std::vector<LocalModelEntry> lora_adapters_;
    std::vector<LocalModelEntry> embedding_models_;

    // Studio -> Models -> Download URL
    ModelDownloader downloader_;
    bool            show_download_panel_ = false;
    char            download_url_buf_[2048] = {};
    int             download_kind_idx_ = 0; // 0 base, 1 loras, 2 embeddings
    int                          vram_preset_idx_ = 0; // 0 = 8GB Safe, 1 = 8GB Tight, 2 = F16 KV
    int                          memory_mode_idx_ = 0; // 0 = Auto Spillover, 1 = System RAM Only, 2 = Manual GPU Layers
    LoadOptions                  load_opts_;
    float                        lora_scale_ = 1.0f;
    std::vector<std::string>     device_names_;
    int                          device_idx_ = 0;

    // Local MCP server toggle (persisted in state.json, off by default)
    bool mcp_enabled_ = false;
    bool show_mcp_config_ = false;

    struct RecommendedModel {
        std::string name, params, quant, license, good_for, kind, url, filename;
        uint64_t size_bytes = 0;
        uint32_t context = 0;
    };
    std::vector<RecommendedModel> recommended_;
    bool recommended_loaded_ = false;
    void load_recommended();

    // Read-only Template Inspector modal
    bool        show_template_modal_ = false;
    std::string modal_model_name_;
    // Flows
    FlowRunner flow_runner_;
    Flow       flow_;
    std::string flow_file_;
    std::vector<std::string> flow_files_;
    std::string flow_selected_id_;
    std::string flow_link_from_node_;
    std::string flow_link_from_pin_;
    char        flow_input_[4096] = {};
    char        flow_name_buf_[128] = {};
    std::string flow_status_;
    float       flow_pan_x_ = 0.0f;
    float       flow_pan_y_ = 0.0f;
    FlowRunState flow_view_;
    bool        flow_loaded_once_ = false;
    int         chat_flow_idx_ = 0; // 0 = off
    bool        chat_flow_pending_ = false;
    std::string chat_flow_reply_prefix_;

    // Training
    TrainingManager trainer_;
    std::vector<std::string> ds_files_;
    std::string ds_file_;
    std::vector<DatasetExample> ds_examples_;
    int         ds_selected_ = -1;
    std::string ds_status_;
    char        ds_new_name_[64] = {};
    int         train_preset_ = 0;
    TrainConfig train_cfg_;
    char        train_weights_[512] = {};
    char        train_url_[512] = {};
    int         train_ds_idx_ = 0;
    std::string train_status_;
    bool        train_confirm_unload_ = false;
    void refresh_flow_files();
    void refresh_datasets();
    bool load_dataset(const std::string& name);
    bool save_dataset();

    std::string modal_template_text_;
};

} // namespace skyai
