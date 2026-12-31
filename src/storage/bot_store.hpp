#pragma once

#include "engine/llama_engine.hpp"
#include "security/gguf_inspector.hpp"

#include <cstddef>
#include <string>
#include <vector>

namespace skyai {

struct SkillDef {
    std::string slug;
    std::string name;
    std::string description;
    std::string body;
};

struct BotProfile {
    std::string id;
    std::string name;
    std::string title;
    float       accent_color[3] = { 0.24f, 0.65f, 0.88f };
    std::string instructions;
    std::string memory; // persisted in bots/<id>/memory.md
    std::string model_file;
    std::string lora_file;
    float       lora_scale      = 1.0f;
    int         template_preset = static_cast<int>(BuiltinTemplate::ChatML_Qwen);
    std::string memory_mode     = "auto_spillover"; // auto_spillover | ram_only | manual
    int         n_gpu_layers    = 99;
    float       temperature     = 0.7f;
    int         max_tokens      = 512;
    int         ctx_size        = 4096;
    std::vector<std::string> enabled_skills;
    bool        allow_self_config  = true;
    bool        allow_pc_control   = false;
    bool        allow_web          = false;
    bool        auto_approve_tools = false;
    std::string pc_workspace_dir;
    std::string created_at;
    std::string updated_at;
};

struct SavedMessage {
    std::string role; // "user" | "assistant" | "tool"
    std::string content;
    std::string timestamp;
    std::string model_used;
    double      tok_per_sec = 0.0;
};

struct ChatCheckpoint {
    std::string               id;
    std::string               name;
    std::string               timestamp;
    size_t                    message_count = 0;
    std::string               summary;
    std::vector<SavedMessage> messages_snapshot;
    std::string               compacted_summary;
    size_t                    compacted_up_to = 0;
};

struct SavedChat {
    std::string                 id;
    std::string                 bot_id;
    std::string                 title;
    std::string                 created_at;
    std::string                 updated_at;
    bool                        archived = false;
    std::string                 project_id;
    std::string                 compacted_summary;
    size_t                      compacted_up_to = 0;
    std::vector<ChatCheckpoint> checkpoints;
    std::vector<SavedMessage>   messages;
};

struct AppState {
    std::string last_bot_id;
    std::string last_chat_id;
    bool        mcp_enabled = false; // local MCP server (stdio), off by default
};

class BotStore {
public:
    explicit BotStore(const std::string& workspace_root);

    void ensure_directories();
    void seed_defaults_if_empty();

    // Skills (skills/<slug>/SKILL.md)
    std::vector<SkillDef> list_skills() const;
    bool load_skill(const std::string& slug, SkillDef& out) const;
    bool save_skill(const SkillDef& skill, std::string* err = nullptr);
    bool delete_skill(const std::string& slug, std::string* err = nullptr);

    // Bots (bots/<id>/bot.json + bots/<id>/memory.md)
    std::vector<BotProfile> list_bots() const;
    bool load_bot(const std::string& bot_id, BotProfile& out) const;
    bool save_bot(BotProfile& bot, std::string* err = nullptr);
    bool delete_bot(const std::string& bot_id, std::string* err = nullptr);

    // Chats (bots/<bot_id>/chats/<chat_id>.json)
    std::vector<SavedChat> list_chats(const std::string& bot_id) const;
    bool load_chat(const std::string& bot_id, const std::string& chat_id, SavedChat& out) const;
    bool save_chat(SavedChat& chat, std::string* err = nullptr);
    bool set_chat_archived(const std::string& bot_id, const std::string& chat_id, bool archived, std::string* err = nullptr);
    bool delete_chat(const std::string& bot_id, const std::string& chat_id, std::string* err = nullptr);

    // Root state (state.json)
    AppState load_state() const;
    bool save_state(const AppState& state, std::string* err = nullptr);

    // Effective system prompt composition: Instructions + Memory + Skills + Project Knowledge + Tools
    static std::string compose_effective_system_prompt(const BotProfile& bot,
                                                       const std::vector<SkillDef>& all_skills,
                                                       bool global_web_armed = false,
                                                       const std::string& project_knowledge_excerpt = {},
                                                       const std::string& active_project_root = {});

    // Utility helpers
    static std::string slugify(const std::string& raw);
    static std::string make_unique_id(const std::string& prefix);
    static std::string now_iso8601_utc();
    static std::string make_chat_title_from_message(const std::string& first_user_msg);

    static std::string     template_to_string(BuiltinTemplate t);
    static BuiltinTemplate template_from_string(const std::string& s);
    static std::string     memory_mode_to_string(MemoryMode m);
    static MemoryMode      memory_mode_from_string(const std::string& s);

    // Round-trip self-test for --self-test
    static bool run_self_test(std::string& report);

    const std::string& workspace_root() const { return workspace_root_; }

private:
    std::string workspace_root_;
};

} // namespace skyai
