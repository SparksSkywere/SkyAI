#include "storage/bot_store.hpp"
#include "tools/tool_engine.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <random>
#include <sstream>
#include <thread>
#ifdef _WIN32
#include <windows.h>
#endif

namespace fs = std::filesystem;
using json = nlohmann::json;

namespace skyai {

namespace {

std::string trim(const std::string& s) {
    size_t start = 0;
    while (start < s.size() && std::isspace(static_cast<unsigned char>(s[start]))) ++start;
    size_t end = s.size();
    while (end > start && std::isspace(static_cast<unsigned char>(s[end - 1]))) --end;
    return s.substr(start, end - start);
}

bool read_text_file(const fs::path& p, std::string& out) {
    std::ifstream f(p, std::ios::binary);
    if (!f.is_open()) return false;
    std::ostringstream ss;
    ss << f.rdbuf();
    out = ss.str();
    return true;
}

bool write_text_file_atomic(const fs::path& p, const std::string& content, std::string* err) {
    std::error_code ec;
    fs::create_directories(p.parent_path(), ec);
    if (ec) {
        if (err) *err = "Failed to create directory: " + ec.message();
        return false;
    }

    fs::path tmp = p;
    tmp += ".tmp";
    {
        std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
        if (!f.is_open()) {
            if (err) *err = "Failed to open file for writing: " + tmp.string();
            return false;
        }
        f.write(content.data(), static_cast<std::streamsize>(content.size()));
        f.flush();
        if (!f.good()) {
            if (err) *err = "Failed while writing: " + tmp.string();
            return false;
        }
    }

#ifdef _WIN32
    const std::wstring wtmp = tmp.wstring();
    const std::wstring wdst = p.wstring();
    DWORD last_err = 0;
    for (int attempt = 0; attempt < 4; ++attempt) {
        if (MoveFileExW(wtmp.c_str(), wdst.c_str(),
                        MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0) {
            return true;
        }
        last_err = GetLastError();
        std::this_thread::sleep_for(std::chrono::milliseconds(15));
    }
    std::error_code rm_ec;
    fs::remove(tmp, rm_ec);
    if (err) *err = "Failed to atomically commit file (Win32 error " + std::to_string(last_err) + "): " + p.string();
    return false;
#else
    fs::rename(tmp, p, ec);
    if (ec) {
        std::error_code rm_ec;
        fs::remove(tmp, rm_ec);
        if (err) *err = "Failed to commit file: " + ec.message();
        return false;
    }
    return true;
#endif
}

bool parse_hex_color(const std::string& hex, float out[3]) {
    std::string s = hex;
    if (!s.empty() && s[0] == '#') s = s.substr(1);
    if (s.size() != 6) return false;
    unsigned int r = 0, g = 0, b = 0;
    if (std::sscanf(s.c_str(), "%02x%02x%02x", &r, &g, &b) != 3) return false;
    out[0] = static_cast<float>(r) / 255.0f;
    out[1] = static_cast<float>(g) / 255.0f;
    out[2] = static_cast<float>(b) / 255.0f;
    return true;
}

void parse_skill_markdown(const std::string& raw, const std::string& slug, SkillDef& out) {
    out = SkillDef{};
    out.slug = slug;
    out.name = slug;

    // Normalize CRLF -> LF for clean parsing
    std::string text;
    text.reserve(raw.size());
    for (size_t i = 0; i < raw.size(); ++i) {
        if (raw[i] == '\r') {
            if (i + 1 < raw.size() && raw[i + 1] == '\n') continue;
            text.push_back('\n');
        } else {
            text.push_back(raw[i]);
        }
    }

    if (text.rfind("---\n", 0) == 0) {
        size_t close_pos = text.find("\n---", 4);
        if (close_pos != std::string::npos) {
            std::string fm = text.substr(4, close_pos - 4);
            std::istringstream iss(fm);
            std::string line;
            while (std::getline(iss, line)) {
                size_t colon = line.find(':');
                if (colon == std::string::npos) continue;
                std::string key = trim(line.substr(0, colon));
                std::string val = trim(line.substr(colon + 1));
                if (val.size() >= 2 && ((val.front() == '"' && val.back() == '"') ||
                                        (val.front() == '\'' && val.back() == '\''))) {
                    val = val.substr(1, val.size() - 2);
                }
                if (key == "name" && !val.empty()) {
                    out.name = val;
                } else if (key == "description") {
                    out.description = val;
                }
            }
            size_t body_start = close_pos + 4;
            while (body_start < text.size() && (text[body_start] == '\n' || text[body_start] == '\r')) {
                ++body_start;
            }
            out.body = text.substr(body_start);
            return;
        }
    }

    out.body = text;
}

std::string serialize_skill_markdown(const SkillDef& skill) {
    std::ostringstream ss;
    auto sanitize_fm = [](const std::string& v) {
        std::string out = v;
        std::replace(out.begin(), out.end(), '\r', ' ');
        std::replace(out.begin(), out.end(), '\n', ' ');
        return trim(out);
    };
    ss << "---\n";
    ss << "name: " << sanitize_fm(skill.name.empty() ? skill.slug : skill.name) << "\n";
    ss << "description: " << sanitize_fm(skill.description) << "\n";
    ss << "---\n\n";
    ss << skill.body;
    if (!skill.body.empty() && skill.body.back() != '\n') {
        ss << "\n";
    }
    return ss.str();
}

} // namespace

BotStore::BotStore(const std::string& workspace_root)
    : workspace_root_(workspace_root) {}

void BotStore::ensure_directories() {
    std::error_code ec;
    fs::create_directories(fs::path(workspace_root_) / "bots", ec);
    fs::create_directories(fs::path(workspace_root_) / "skills", ec);
}

void BotStore::seed_defaults_if_empty() {
    ensure_directories();
    auto existing_bots   = list_bots();
    auto existing_skills = list_skills();
    if (!existing_bots.empty() || !existing_skills.empty()) {
        return;
    }

    // 1. Seed 2 starter skills
    SkillDef concise;
    concise.slug        = "concise-tech";
    concise.name        = "Concise Tech";
    concise.description = "Practical, straight-talking IT answers without fluff.";
    concise.body        =
        "# Concise Tech\n"
        "- Give direct, practical, technically accurate answers.\n"
        "- Skip filler, corporate phrasing, and unnecessary disclaimers.\n"
        "- Prefer concrete commands, file paths, and numbers over vague advice.\n"
        "- When a trade-off matters (VRAM, latency, safety), state it in one crisp line.\n";
    save_skill(concise);

    SkillDef code_review;
    code_review.slug        = "code-review";
    code_review.name        = "Code Review";
    code_review.description = "Structured bug, performance, and safety checklist for code snippets.";
    code_review.body        =
        "# Code Review\n"
        "When reviewing code, structure your feedback in four short sections:\n"
        "1. **Correctness & Edge Cases**: bugs, null/bounds issues, race conditions.\n"
        "2. **Performance & Memory**: unnecessary copies, allocations, or blocking calls.\n"
        "3. **Security & Privacy**: unsafe inputs, injection risks, unintended network calls.\n"
        "4. **Suggested Fix**: concise drop-in patch or improved snippet.\n";
    save_skill(code_review);

    // 2. Seed 2 starter bots using the local models in models/base/
    BotProfile router;
    router.id             = "quick-router";
    router.name           = "Quick Router";
    router.title          = "Fast Q&A & Triage";
    router.accent_color[0] = 0.22f;
    router.accent_color[1] = 0.78f;
    router.accent_color[2] = 0.68f;
    router.instructions   =
        "You are Quick Router, a fast, lightweight local assistant running privately inside SkyAI. "
        "Give snappy, clear answers and help triage questions quickly with minimal overhead.";
    router.memory         = "";
    router.model_file     = "Qwen3-0.6B-Q8_0.gguf";
    router.lora_file      = "";
    router.lora_scale     = 1.0f;
    router.template_preset = static_cast<int>(BuiltinTemplate::ChatML_Qwen);
    router.memory_mode    = "auto_spillover";
    router.temperature    = 0.5f;
    router.max_tokens     = 512;
    router.ctx_size       = 4096;
    router.enabled_skills = { "concise-tech" };
    save_bot(router);

    BotProfile assistant;
    assistant.id             = "local-assistant";
    assistant.name           = "Local Assistant";
    assistant.title          = "Everyday Local Specialist";
    assistant.accent_color[0] = 0.28f;
    assistant.accent_color[1] = 0.64f;
    assistant.accent_color[2] = 0.96f;
    assistant.instructions   =
        "You are Local Assistant, a private, offline general-purpose specialist running inside SkyAI. "
        "Help with everyday engineering, writing, troubleshooting, and planning clearly and honestly.";
    assistant.memory         = "";
    assistant.model_file     = "Qwen3-1.7B-Q8_0.gguf";
    assistant.lora_file      = "";
    assistant.lora_scale     = 1.0f;
    assistant.template_preset = static_cast<int>(BuiltinTemplate::ChatML_Qwen);
    assistant.memory_mode    = "auto_spillover";
    assistant.temperature    = 0.7f;
    assistant.max_tokens     = 1024;
    assistant.ctx_size       = 4096;
    assistant.enabled_skills = { "concise-tech" };
    save_bot(assistant);

    AppState st;
    st.last_bot_id = assistant.id;
    save_state(st);
}

std::vector<SkillDef> BotStore::list_skills() const {
    std::vector<SkillDef> result;
    std::error_code ec;
    fs::path dir = fs::path(workspace_root_) / "skills";
    if (!fs::exists(dir, ec)) return result;

    for (const auto& entry : fs::directory_iterator(dir, ec)) {
        if (!entry.is_directory(ec)) continue;
        std::string slug = entry.path().filename().string();
        SkillDef def;
        if (load_skill(slug, def)) {
            result.push_back(std::move(def));
        }
    }
    std::sort(result.begin(), result.end(), [](const SkillDef& a, const SkillDef& b) {
        return a.name < b.name;
    });
    return result;
}

bool BotStore::load_skill(const std::string& slug, SkillDef& out) const {
    if (slug.empty()) return false;
    fs::path p = fs::path(workspace_root_) / "skills" / slug / "SKILL.md";
    std::string raw;
    if (!read_text_file(p, raw)) return false;
    parse_skill_markdown(raw, slug, out);
    return true;
}

bool BotStore::save_skill(const SkillDef& skill, std::string* err) {
    std::string clean_slug = slugify(skill.slug.empty() ? skill.name : skill.slug);
    if (clean_slug.empty()) {
        if (err) *err = "Skill slug cannot be empty.";
        return false;
    }
    SkillDef copy = skill;
    copy.slug = clean_slug;
    fs::path p = fs::path(workspace_root_) / "skills" / clean_slug / "SKILL.md";
    return write_text_file_atomic(p, serialize_skill_markdown(copy), err);
}

bool BotStore::delete_skill(const std::string& slug, std::string* err) {
    if (slug.empty()) return false;
    std::error_code ec;
    fs::path dir = fs::path(workspace_root_) / "skills" / slug;
    if (!fs::exists(dir, ec)) return true;
    fs::remove_all(dir, ec);
    if (ec) {
        if (err) *err = "Failed to delete skill: " + ec.message();
        return false;
    }
    return true;
}

std::vector<BotProfile> BotStore::list_bots() const {
    std::vector<BotProfile> result;
    std::error_code ec;
    fs::path dir = fs::path(workspace_root_) / "bots";
    if (!fs::exists(dir, ec)) return result;

    for (const auto& entry : fs::directory_iterator(dir, ec)) {
        if (!entry.is_directory(ec)) continue;
        std::string id = entry.path().filename().string();
        BotProfile bot;
        if (load_bot(id, bot)) {
            result.push_back(std::move(bot));
        }
    }
    std::sort(result.begin(), result.end(), [](const BotProfile& a, const BotProfile& b) {
        return a.name < b.name;
    });
    return result;
}

bool BotStore::load_bot(const std::string& bot_id, BotProfile& out) const {
    if (bot_id.empty()) return false;
    fs::path bot_dir = fs::path(workspace_root_) / "bots" / bot_id;
    std::string raw;
    if (!read_text_file(bot_dir / "bot.json", raw)) return false;

    try {
        json j = json::parse(raw);
        out = BotProfile{};
        out.id           = j.value("id", bot_id);
        out.name         = j.value("name", bot_id);
        out.title        = j.value("title", std::string{});
        out.instructions = j.value("instructions", std::string{});
        out.model_file   = j.value("model_file", std::string{});
        out.lora_file    = j.value("lora_file", std::string{});
        out.lora_scale   = j.value("lora_scale", 1.0f);
        out.memory_mode  = j.value("memory_mode", std::string{"auto_spillover"});
        out.n_gpu_layers = j.value("n_gpu_layers", 99);
        out.temperature  = j.value("temperature", 0.7f);
        out.max_tokens   = j.value("max_tokens", 512);
        out.ctx_size           = j.value("ctx_size", 4096);
        out.allow_self_config  = j.value("allow_self_config", true);
        out.allow_pc_control   = j.value("allow_pc_control", false);
        out.allow_web          = j.value("allow_web", false);
        out.auto_approve_tools = j.value("auto_approve_tools", false);
        out.pc_workspace_dir   = j.value("pc_workspace_dir", std::string{});
        out.created_at         = j.value("created_at", std::string{});
        out.updated_at   = j.value("updated_at", std::string{});

        if (j.contains("accent_color")) {
            const auto& ac = j["accent_color"];
            if (ac.is_array() && ac.size() >= 3) {
                out.accent_color[0] = ac[0].get<float>();
                out.accent_color[1] = ac[1].get<float>();
                out.accent_color[2] = ac[2].get<float>();
            } else if (ac.is_string()) {
                parse_hex_color(ac.get<std::string>(), out.accent_color);
            }
        }

        if (j.contains("template_preset")) {
            const auto& tp = j["template_preset"];
            if (tp.is_string()) {
                out.template_preset = static_cast<int>(template_from_string(tp.get<std::string>()));
            } else if (tp.is_number_integer()) {
                out.template_preset = std::clamp(tp.get<int>(), 0, 4);
            }
        }

        if (j.contains("enabled_skills") && j["enabled_skills"].is_array()) {
            for (const auto& s : j["enabled_skills"]) {
                if (s.is_string()) out.enabled_skills.push_back(s.get<std::string>());
            }
        }
    } catch (...) {
        return false;
    }

    // Load companion memory.md if present
    std::string mem;
    if (read_text_file(bot_dir / "memory.md", mem)) {
        out.memory = std::move(mem);
    }
    return true;
}

bool BotStore::save_bot(BotProfile& bot, std::string* err) {
    if (bot.id.empty()) {
        bot.id = slugify(bot.name);
        if (bot.id.empty()) bot.id = make_unique_id("bot");
    } else {
        bot.id = slugify(bot.id);
    }
    std::string now = now_iso8601_utc();
    if (bot.created_at.empty()) bot.created_at = now;
    bot.updated_at = now;

    fs::path bot_dir = fs::path(workspace_root_) / "bots" / bot.id;
    std::error_code ec;
    fs::create_directories(bot_dir / "chats", ec);

    json j;
    j["id"]              = bot.id;
    j["name"]            = bot.name;
    j["title"]           = bot.title;
    j["accent_color"]    = { bot.accent_color[0], bot.accent_color[1], bot.accent_color[2] };
    j["instructions"]    = bot.instructions;
    j["model_file"]      = bot.model_file;
    j["lora_file"]       = bot.lora_file;
    j["lora_scale"]      = bot.lora_scale;
    j["template_preset"] = template_to_string(static_cast<BuiltinTemplate>(std::clamp(bot.template_preset, 0, 4)));
    j["memory_mode"]     = bot.memory_mode;
    j["n_gpu_layers"]    = bot.n_gpu_layers;
    j["temperature"]     = bot.temperature;
    j["max_tokens"]      = bot.max_tokens;
    j["ctx_size"]        = bot.ctx_size;
    j["enabled_skills"]     = bot.enabled_skills;
    j["allow_self_config"]  = bot.allow_self_config;
    j["allow_pc_control"]   = bot.allow_pc_control;
    j["allow_web"]          = bot.allow_web;
    j["auto_approve_tools"] = bot.auto_approve_tools;
    j["pc_workspace_dir"]   = bot.pc_workspace_dir;
    j["created_at"]         = bot.created_at;
    j["updated_at"]      = bot.updated_at;

    if (!write_text_file_atomic(bot_dir / "bot.json", j.dump(2) + "\n", err)) {
        return false;
    }
    if (!write_text_file_atomic(bot_dir / "memory.md", bot.memory, err)) {
        return false;
    }
    return true;
}

bool BotStore::delete_bot(const std::string& bot_id, std::string* err) {
    if (bot_id.empty()) return false;
    std::error_code ec;
    fs::path dir = fs::path(workspace_root_) / "bots" / bot_id;
    if (!fs::exists(dir, ec)) return true;
    fs::remove_all(dir, ec);
    if (ec) {
        if (err) *err = "Failed to delete bot: " + ec.message();
        return false;
    }
    return true;
}

std::vector<SavedChat> BotStore::list_chats(const std::string& bot_id) const {
    std::vector<SavedChat> result;
    if (bot_id.empty()) return result;
    std::error_code ec;
    fs::path dir = fs::path(workspace_root_) / "bots" / bot_id / "chats";
    if (!fs::exists(dir, ec)) return result;

    for (const auto& entry : fs::directory_iterator(dir, ec)) {
        if (!entry.is_regular_file(ec)) continue;
        if (entry.path().extension() != ".json") continue;
        SavedChat c;
        if (load_chat(bot_id, entry.path().stem().string(), c)) {
            result.push_back(std::move(c));
        }
    }
    // Newest-first by updated_at (ISO-8601 UTC sorts lexicographically)
    std::sort(result.begin(), result.end(), [](const SavedChat& a, const SavedChat& b) {
        if (a.updated_at != b.updated_at) return a.updated_at > b.updated_at;
        return a.id > b.id;
    });
    return result;
}

bool BotStore::load_chat(const std::string& bot_id, const std::string& chat_id, SavedChat& out) const {
    if (bot_id.empty() || chat_id.empty()) return false;
    fs::path p = fs::path(workspace_root_) / "bots" / bot_id / "chats" / (chat_id + ".json");
    std::string raw;
    if (!read_text_file(p, raw)) return false;

    try {
        json j = json::parse(raw);
        out = SavedChat{};
        out.id         = j.value("id", chat_id);
        out.bot_id     = j.value("bot_id", bot_id);
        out.title      = j.value("title", std::string{"Untitled Chat"});
        out.created_at = j.value("created_at", std::string{});
        out.updated_at = j.value("updated_at", std::string{});
        out.archived          = j.value("archived", false);
        out.project_id        = j.value("project_id", std::string{});
        out.compacted_summary = j.value("compacted_summary", std::string{});
        out.compacted_up_to   = j.value("compacted_up_to", static_cast<size_t>(0));

        if (j.contains("checkpoints") && j["checkpoints"].is_array()) {
            for (const auto& cpj : j["checkpoints"]) {
                ChatCheckpoint cp;
                cp.id                = cpj.value("id", std::string{});
                cp.name              = cpj.value("name", std::string{"Checkpoint"});
                cp.timestamp         = cpj.value("timestamp", std::string{});
                cp.message_count     = cpj.value("message_count", static_cast<size_t>(0));
                cp.summary           = cpj.value("summary", std::string{});
                cp.compacted_summary = cpj.value("compacted_summary", std::string{});
                cp.compacted_up_to   = cpj.value("compacted_up_to", static_cast<size_t>(0));
                if (cpj.contains("messages_snapshot") && cpj["messages_snapshot"].is_array()) {
                    for (const auto& m : cpj["messages_snapshot"]) {
                        SavedMessage sm;
                        sm.role        = m.value("role", std::string{"user"});
                        sm.content     = m.value("content", std::string{});
                        sm.timestamp   = m.value("timestamp", std::string{});
                        sm.model_used  = m.value("model_used", std::string{});
                        sm.tok_per_sec = m.value("tok_per_sec", 0.0);
                        cp.messages_snapshot.push_back(std::move(sm));
                    }
                }
                out.checkpoints.push_back(std::move(cp));
            }
        }

        if (j.contains("messages") && j["messages"].is_array()) {
            for (const auto& m : j["messages"]) {
                SavedMessage sm;
                sm.role        = m.value("role", std::string{"user"});
                sm.content     = m.value("content", std::string{});
                sm.timestamp   = m.value("timestamp", std::string{});
                sm.model_used  = m.value("model_used", std::string{});
                sm.tok_per_sec = m.value("tok_per_sec", 0.0);
                out.messages.push_back(std::move(sm));
            }
        }
    } catch (...) {
        return false;
    }
    return true;
}

bool BotStore::save_chat(SavedChat& chat, std::string* err) {
    if (chat.bot_id.empty()) {
        if (err) *err = "Chat bot_id cannot be empty.";
        return false;
    }
    if (chat.id.empty()) {
        chat.id = make_unique_id("chat");
    }
    std::string now = now_iso8601_utc();
    if (chat.created_at.empty()) chat.created_at = now;
    chat.updated_at = now;
    if (chat.title.empty()) chat.title = "New Chat";

    json msgs = json::array();
    for (const auto& m : chat.messages) {
        msgs.push_back({
            {"role",        m.role},
            {"content",     m.content},
            {"timestamp",   m.timestamp},
            {"model_used",  m.model_used},
            {"tok_per_sec", m.tok_per_sec}
        });
    }

    json j;
    j["id"]         = chat.id;
    j["bot_id"]     = chat.bot_id;
    j["title"]      = chat.title;
    j["created_at"] = chat.created_at;
    j["updated_at"] = chat.updated_at;
    json cps = json::array();
    for (const auto& cp : chat.checkpoints) {
        json snap = json::array();
        for (const auto& m : cp.messages_snapshot) {
            snap.push_back({
                {"role",        m.role},
                {"content",     m.content},
                {"timestamp",   m.timestamp},
                {"model_used",  m.model_used},
                {"tok_per_sec", m.tok_per_sec}
            });
        }
        cps.push_back({
            {"id",                cp.id},
            {"name",              cp.name},
            {"timestamp",         cp.timestamp},
            {"message_count",     cp.messages_snapshot.size()},
            {"summary",           cp.summary},
            {"compacted_summary", cp.compacted_summary},
            {"compacted_up_to",   cp.compacted_up_to},
            {"messages_snapshot", std::move(snap)}
        });
    }

    j["archived"]          = chat.archived;
    j["project_id"]        = chat.project_id;
    j["compacted_summary"] = chat.compacted_summary;
    j["compacted_up_to"]   = chat.compacted_up_to;
    j["checkpoints"]       = std::move(cps);
    j["messages"]          = std::move(msgs);

    fs::path p = fs::path(workspace_root_) / "bots" / chat.bot_id / "chats" / (chat.id + ".json");
    return write_text_file_atomic(p, j.dump(2) + "\n", err);
}

bool BotStore::set_chat_archived(const std::string& bot_id, const std::string& chat_id, bool archived, std::string* err) {
    SavedChat chat;
    if (!load_chat(bot_id, chat_id, chat)) {
        if (err) *err = "Chat not found: " + chat_id;
        return false;
    }
    chat.archived = archived;
    return save_chat(chat, err);
}

bool BotStore::delete_chat(const std::string& bot_id, const std::string& chat_id, std::string* err) {
    if (bot_id.empty() || chat_id.empty()) return false;
    std::error_code ec;
    fs::path p = fs::path(workspace_root_) / "bots" / bot_id / "chats" / (chat_id + ".json");
    if (!fs::exists(p, ec)) return true;
    fs::remove(p, ec);
    if (ec) {
        if (err) *err = "Failed to delete chat: " + ec.message();
        return false;
    }
    return true;
}

AppState BotStore::load_state() const {
    AppState st;
    fs::path p = fs::path(workspace_root_) / "state.json";
    std::string raw;
    if (!read_text_file(p, raw)) return st;
    try {
        json j = json::parse(raw);
        st.last_bot_id  = j.value("last_bot_id", std::string{});
        st.last_chat_id = j.value("last_chat_id", std::string{});
        st.mcp_enabled  = j.value("mcp_enabled", false);
    } catch (...) {}
    return st;
}

bool BotStore::save_state(const AppState& state, std::string* err) {
    json j;
    j["last_bot_id"]  = state.last_bot_id;
    j["last_chat_id"] = state.last_chat_id;
    j["mcp_enabled"]  = state.mcp_enabled;
    fs::path p = fs::path(workspace_root_) / "state.json";
    return write_text_file_atomic(p, j.dump(2) + "\n", err);
}

std::string BotStore::compose_effective_system_prompt(const BotProfile& bot,
                                                      const std::vector<SkillDef>& all_skills,
                                                      bool global_web_armed,
                                                      const std::string& project_knowledge_excerpt,
                                                      const std::string& active_project_root) {
    std::ostringstream ss;
    std::string instr = trim(bot.instructions);
    if (!instr.empty()) {
        ss << instr;
    }

    std::string mem = trim(bot.memory);
    if (!mem.empty()) {
        if (ss.tellp() > 0) ss << "\n\n";
        ss << "## Durable Memory\n" << mem;
    }

    for (const auto& slug : bot.enabled_skills) {
        auto it = std::find_if(all_skills.begin(), all_skills.end(),
                               [&](const SkillDef& s) { return s.slug == slug; });
        if (it == all_skills.end()) continue;
        std::string body = trim(it->body);
        if (body.empty()) continue;
        if (ss.tellp() > 0) ss << "\n\n";
        ss << "## Skill: " << (it->name.empty() ? it->slug : it->name) << "\n" << body;
    }

    std::string pk = trim(project_knowledge_excerpt);
    if (!pk.empty()) {
        if (ss.tellp() > 0) ss << "\n\n";
        ss << "## Attached Project Knowledge\n" << pk;
    }

    std::string tools_sec = ToolEngine::build_tools_prompt_section(
        bot, global_web_armed, !active_project_root.empty(), active_project_root);
    if (!tools_sec.empty()) {
        if (ss.tellp() > 0) ss << "\n\n";
        ss << tools_sec;
    }

    return ss.str();
}

std::string BotStore::slugify(const std::string& raw) {
    std::string out;
    bool prev_dash = false;
    for (unsigned char ch : raw) {
        if (std::isalnum(ch)) {
            out.push_back(static_cast<char>(std::tolower(ch)));
            prev_dash = false;
        } else if (ch == '-' || ch == '_' || std::isspace(ch)) {
            if (!out.empty() && !prev_dash) {
                out.push_back('-');
                prev_dash = true;
            }
        }
    }
    while (!out.empty() && out.back() == '-') out.pop_back();
    return out;
}

std::string BotStore::make_unique_id(const std::string& prefix) {
    auto now = std::chrono::system_clock::now();
    std::time_t tt = std::chrono::system_clock::to_time_t(now);
    std::tm utc_tm{};
#ifdef _WIN32
    gmtime_s(&utc_tm, &tt);
#else
    gmtime_r(&tt, &utc_tm);
#endif
    static thread_local std::mt19937 rng{ std::random_device{}() };
    std::uniform_int_distribution<unsigned int> dist(0, 0xFFFF);

    char buf[64];
    std::snprintf(buf, sizeof(buf), "%s_%04d%02d%02d_%02d%02d%02d_%04x",
                  prefix.c_str(),
                  utc_tm.tm_year + 1900, utc_tm.tm_mon + 1, utc_tm.tm_mday,
                  utc_tm.tm_hour, utc_tm.tm_min, utc_tm.tm_sec,
                  dist(rng));
    return buf;
}

std::string BotStore::now_iso8601_utc() {
    auto now = std::chrono::system_clock::now();
    std::time_t tt = std::chrono::system_clock::to_time_t(now);
    std::tm utc_tm{};
#ifdef _WIN32
    gmtime_s(&utc_tm, &tt);
#else
    gmtime_r(&tt, &utc_tm);
#endif
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%04d-%02d-%02dT%02d:%02d:%02dZ",
                  utc_tm.tm_year + 1900, utc_tm.tm_mon + 1, utc_tm.tm_mday,
                  utc_tm.tm_hour, utc_tm.tm_min, utc_tm.tm_sec);
    return buf;
}

std::string BotStore::make_chat_title_from_message(const std::string& first_user_msg) {
    std::string clean;
    clean.reserve(64);
    bool prev_space = true;
    for (unsigned char ch : first_user_msg) {
        if (ch == '\n' || ch == '\r' || ch == '\t' || ch == ' ') {
            if (!prev_space) {
                clean.push_back(' ');
                prev_space = true;
            }
        } else {
            clean.push_back(static_cast<char>(ch));
            prev_space = false;
        }
        if (clean.size() >= 48) break;
    }
    clean = trim(clean);
    if (clean.empty()) return "New Chat";
    if (first_user_msg.size() > 48 && clean.size() >= 45) {
        clean += "...";
    }
    return clean;
}

std::string BotStore::template_to_string(BuiltinTemplate t) {
    switch (t) {
        case BuiltinTemplate::ChatML_Qwen: return "ChatML_Qwen";
        case BuiltinTemplate::Phi4:        return "Phi4";
        case BuiltinTemplate::Gemma:       return "Gemma";
        case BuiltinTemplate::SmolLM3:     return "SmolLM3";
        case BuiltinTemplate::Raw:         return "Raw";
    }
    return "ChatML_Qwen";
}

BuiltinTemplate BotStore::template_from_string(const std::string& s) {
    if (s == "Phi4")    return BuiltinTemplate::Phi4;
    if (s == "Gemma")   return BuiltinTemplate::Gemma;
    if (s == "SmolLM3") return BuiltinTemplate::SmolLM3;
    if (s == "Raw")     return BuiltinTemplate::Raw;
    return BuiltinTemplate::ChatML_Qwen;
}

std::string BotStore::memory_mode_to_string(MemoryMode m) {
    switch (m) {
        case MemoryMode::AutoSpillover: return "auto_spillover";
        case MemoryMode::RamOnly:       return "ram_only";
        case MemoryMode::GpuPreferred:  return "manual";
    }
    return "auto_spillover";
}

MemoryMode BotStore::memory_mode_from_string(const std::string& s) {
    if (s == "ram_only") return MemoryMode::RamOnly;
    if (s == "manual")   return MemoryMode::GpuPreferred;
    return MemoryMode::AutoSpillover;
}

bool BotStore::run_self_test(std::string& report) {
    std::error_code ec;
    fs::path temp_root = fs::temp_directory_path(ec) / make_unique_id("skyai_store_test");
    if (ec) {
        report = "Unable to resolve temp directory: " + ec.message();
        return false;
    }

    auto cleanup = [&]() {
        std::error_code rm_ec;
        fs::remove_all(temp_root, rm_ec);
    };

    try {
        BotStore writer(temp_root.string());
        writer.ensure_directories();

        // 1. Create and save a skill
        SkillDef sk;
        sk.slug        = "unit-test-skill";
        sk.name        = "Unit Test Skill";
        sk.description = "Verifies Markdown frontmatter + body round-trip.";
        sk.body        = "Always answer in bullet points.";
        std::string err;
        if (!writer.save_skill(sk, &err)) {
            report = "save_skill failed: " + err;
            cleanup();
            return false;
        }

        // 2. Create and save a bot referencing that skill + durable memory
        BotProfile bot;
        bot.id              = "test-bot";
        bot.name            = "Test Bot";
        bot.title           = "Round-Trip Verifier";
        bot.accent_color[0] = 0.25f;
        bot.accent_color[1] = 0.75f;
        bot.accent_color[2] = 0.50f;
        bot.instructions    = "You are a test specialist.";
        bot.memory          = "- User rig: SP-MAIN (RTX 2060 SUPER 8 GB).";
        bot.model_file      = "Qwen3-1.7B-Q8_0.gguf";
        bot.lora_file       = "role_test.gguf";
        bot.lora_scale      = 0.85f;
        bot.template_preset = static_cast<int>(BuiltinTemplate::ChatML_Qwen);
        bot.memory_mode     = "auto_spillover";
        bot.temperature     = 0.6f;
        bot.max_tokens      = 512;
        bot.ctx_size        = 4096;
        bot.enabled_skills  = { sk.slug };

        if (!writer.save_bot(bot, &err)) {
            report = "save_bot failed: " + err;
            cleanup();
            return false;
        }

        // 3. Compose effective system prompt and verify all 3 sections
        std::string composed = compose_effective_system_prompt(bot, writer.list_skills());
        if (composed.find("You are a test specialist.") == std::string::npos ||
            composed.find("SP-MAIN (RTX 2060 SUPER 8 GB)") == std::string::npos ||
            composed.find("Always answer in bullet points.") == std::string::npos) {
            report = "compose_effective_system_prompt missing expected sections";
            cleanup();
            return false;
        }

        // 4. Create & save a chat
        SavedChat chat;
        chat.id     = "chat_roundtrip_01";
        chat.bot_id = bot.id;
        chat.title  = make_chat_title_from_message("Check my local GPU setup");
        chat.messages.push_back({"user", "Check my local GPU setup", now_iso8601_utc(), "", 0.0});
        chat.messages.push_back({"assistant", "RTX 2060 SUPER 8 GB ready.", now_iso8601_utc(), "Qwen3-1.7B-Q8_0.gguf", 54.2});
        if (!writer.save_chat(chat, &err)) {
            report = "save_chat failed: " + err;
            cleanup();
            return false;
        }

        AppState st{ bot.id, chat.id };
        if (!writer.save_state(st, &err)) {
            report = "save_state failed: " + err;
            cleanup();
            return false;
        }

        // 5. Reload everything from disk with a fresh BotStore instance
        BotStore reader(temp_root.string());
        SkillDef loaded_sk;
        BotProfile loaded_bot;
        SavedChat loaded_chat;
        AppState loaded_st = reader.load_state();

        if (!reader.load_skill(sk.slug, loaded_sk) ||
            loaded_sk.name != sk.name ||
            loaded_sk.description != sk.description ||
            trim(loaded_sk.body) != trim(sk.body)) {
            report = "Skill round-trip mismatch";
            cleanup();
            return false;
        }

        if (!reader.load_bot(bot.id, loaded_bot) ||
            loaded_bot.name != bot.name ||
            loaded_bot.instructions != bot.instructions ||
            loaded_bot.memory != bot.memory ||
            loaded_bot.model_file != bot.model_file ||
            loaded_bot.lora_file != bot.lora_file ||
            loaded_bot.enabled_skills != bot.enabled_skills) {
            report = "Bot round-trip mismatch";
            cleanup();
            return false;
        }

        if (!reader.load_chat(bot.id, chat.id, loaded_chat) ||
            loaded_chat.title != chat.title ||
            loaded_chat.messages.size() != 2 ||
            loaded_chat.messages[0].content != "Check my local GPU setup" ||
            loaded_chat.messages[1].content != "RTX 2060 SUPER 8 GB ready." ||
            loaded_chat.messages[1].model_used != "Qwen3-1.7B-Q8_0.gguf") {
            report = "Chat round-trip mismatch";
            cleanup();
            return false;
        }

        if (loaded_st.last_bot_id != bot.id || loaded_st.last_chat_id != chat.id) {
            report = "state.json round-trip mismatch";
            cleanup();
            return false;
        }

        // 6. Verify archive -> unarchive -> delete persistence round-trip
        if (loaded_chat.archived) {
            report = "New chat unexpectedly archived";
            cleanup();
            return false;
        }
        if (!writer.set_chat_archived(bot.id, chat.id, true, &err)) {
            report = "set_chat_archived(true) failed: " + err;
            cleanup();
            return false;
        }
        SavedChat arch_chat;
        if (!reader.load_chat(bot.id, chat.id, arch_chat) || !arch_chat.archived) {
            report = "Archived flag failed to persist";
            cleanup();
            return false;
        }
        if (!writer.set_chat_archived(bot.id, chat.id, false, &err)) {
            report = "set_chat_archived(false) failed: " + err;
            cleanup();
            return false;
        }
        SavedChat unarch_chat;
        if (!reader.load_chat(bot.id, chat.id, unarch_chat) || unarch_chat.archived) {
            report = "Unarchived flag failed to persist";
            cleanup();
            return false;
        }
        if (!writer.delete_chat(bot.id, chat.id, &err) || reader.load_chat(bot.id, chat.id, unarch_chat)) {
            report = "delete_chat failed to remove chat file";
            cleanup();
            return false;
        }
    } catch (const std::exception& ex) {
        report = std::string("Exception: ") + ex.what();
        cleanup();
        return false;
    }

    cleanup();
    report = "Bot/Skill/Chat + Archive/Unarchive/Delete atomic persistence round-trip OK";
    return true;
}

} // namespace skyai
