#include "mcp/mcp_server.hpp"

#include "engine/llama_engine.hpp"
#include "security/gguf_inspector.hpp"
#include "storage/bot_store.hpp"
#include "telemetry/telemetry.hpp"
#include "workspace/project_store.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#endif

namespace fs = std::filesystem;
using json = nlohmann::json;

namespace skyai {

namespace {

void audit(const std::string& root, const std::string& method, const std::string& tool, const std::string& decision) {
    std::error_code ec;
    fs::path dir = fs::path(root) / "logs";
    fs::create_directories(dir, ec);
    std::ofstream f(dir / "mcp_audit.jsonl", std::ios::binary | std::ios::app);
    if (!f) return;
    json e = {{"timestamp", BotStore::now_iso8601_utc()}, {"method", method}, {"tool", tool}, {"decision", decision}};
    f << e.dump() << "\n";
}

void send(const json& msg) {
    std::cout << msg.dump() << "\n";
    std::cout.flush();
}

json rpc_error(const json& id, int code, const std::string& message) {
    return json{{"jsonrpc", "2.0"}, {"id", id}, {"error", {{"code", code}, {"message", message}}}};
}

json rpc_result(const json& id, const json& result) {
    return json{{"jsonrpc", "2.0"}, {"id", id}, {"result", result}};
}

json text_result(const std::string& text, bool is_error = false) {
    return json{{"content", json::array({json{{"type", "text"}, {"text", text}}})}, {"isError", is_error}};
}

std::vector<std::string> list_gguf(const fs::path& dir) {
    std::vector<std::string> out;
    std::error_code ec;
    if (!fs::exists(dir, ec)) return out;
    for (const auto& e : fs::directory_iterator(dir, ec)) {
        if (!e.is_regular_file(ec)) continue;
        auto ext = e.path().extension().string();
        for (auto& c : ext) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        if (ext == ".gguf") out.push_back(e.path().filename().string());
    }
    std::sort(out.begin(), out.end());
    return out;
}

bool safe_name(const std::string& s) {
    if (s.empty() || s.size() > 200) return false;
    if (s.find("..") != std::string::npos || s.find('/') != std::string::npos || s.find('\\') != std::string::npos ||
        s.find(':') != std::string::npos)
        return false;
    return true;
}

// Load a model (if needed) and generate a reply. Returns false on failure.
bool generate_once(LlamaEngine& engine, const std::string& model_path, const std::string& system_prompt,
                   const std::string& user_msg, float temperature, int max_tokens, BuiltinTemplate tpl,
                   std::string& out, std::string& err) {
    if (!engine.is_model_in_pool(fs::path(model_path).filename().string())) {
        LoadOptions lo;
        lo.memory_mode = MemoryMode::AutoSpillover;
        lo.n_ctx = 4096;
        engine.request_load_model(model_path, lo);
        bool loaded = false;
        auto t0 = std::chrono::steady_clock::now();
        while (!loaded) {
            for (const auto& ev : engine.poll_events()) {
                if (ev.type == EngineEvent::Type::ModelLoaded) loaded = true;
                if (ev.type == EngineEvent::Type::Error) { err = ev.text; return false; }
            }
            if (std::chrono::steady_clock::now() - t0 > std::chrono::minutes(5)) { err = "Model load timed out."; return false; }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    } else {
        engine.request_set_active_model(fs::path(model_path).filename().string());
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        engine.poll_events();
    }

    std::vector<ChatMessage> hist = {{"user", user_msg}};
    std::string prompt = format_with_builtin_template(tpl, system_prompt, hist);
    GenerateOptions go;
    go.temperature = temperature;
    go.max_tokens = std::clamp(max_tokens, 1, 2048);
    engine.request_generate(prompt, go);
    out.clear();
    auto t0 = std::chrono::steady_clock::now();
    while (true) {
        for (const auto& ev : engine.poll_events()) {
            if (ev.type == EngineEvent::Type::Token) out += ev.text;
            if (ev.type == EngineEvent::Type::GenerationDone) return true;
            if (ev.type == EngineEvent::Type::Error) { err = ev.text; return false; }
        }
        if (std::chrono::steady_clock::now() - t0 > std::chrono::minutes(10)) { err = "Generation timed out."; return false; }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
}

json tools_list() {
    auto str = [](const char* d) { return json{{"type", "string"}, {"description", d}}; };
    return json{{"tools", json::array({
        json{{"name", "list_models"}, {"description", "List local GGUF models in models/base, models/loras and models/embeddings."},
             {"inputSchema", {{"type", "object"}, {"properties", json::object()}}},
             {"annotations", {{"readOnlyHint", true}}}},
        json{{"name", "list_bots"}, {"description", "List local SkyAI bots (id, name, model)."},
             {"inputSchema", {{"type", "object"}, {"properties", json::object()}}},
             {"annotations", {{"readOnlyHint", true}}}},
        json{{"name", "ask_bot"}, {"description", "Ask a SkyAI bot a question. Uses the bot's instructions, memory, skills and assigned model. No tools are available to the bot."},
             {"inputSchema", {{"type", "object"},
                              {"properties", {{"bot", str("Bot id or name")}, {"message", str("User message")},
                                              {"max_tokens", {{"type", "integer"}, {"description", "1-2048, default 512"}}}}},
                              {"required", json::array({"bot", "message"})}}}},
        json{{"name", "ask_model"}, {"description", "Ask a local base model directly."},
             {"inputSchema", {{"type", "object"},
                              {"properties", {{"model", str("Model filename in models/base")}, {"message", str("User message")},
                                              {"max_tokens", {{"type", "integer"}}}}},
                              {"required", json::array({"model", "message"})}}}},
        json{{"name", "read_project_knowledge"}, {"description", "Read a project's knowledge.md (workspace learning notes)."},
             {"inputSchema", {{"type", "object"}, {"properties", {{"project", str("Project id")}}},
                              {"required", json::array({"project"})}}},
             {"annotations", {{"readOnlyHint", true}}}}
    })}};
}

} // namespace

int run_mcp_stdio(const std::string& workspace_root) {
#ifdef _WIN32
    _setmode(_fileno(stdin), _O_BINARY);
    _setmode(_fileno(stdout), _O_BINARY);
#endif
    BotStore store(workspace_root);
    const bool enabled = store.load_state().mcp_enabled;
    audit(workspace_root, "connect", "", enabled ? "accepted" : "refused_disabled");
    if (!enabled) {
        std::cerr << "SkyAI MCP is disabled. Turn on MCP in the SkyAI window (top bar) first." << std::endl;
        // Answer the first request with an error so clients see why, then exit.
        std::string line;
        if (std::getline(std::cin, line)) {
            json id = nullptr;
            try { id = json::parse(line).value("id", json(nullptr)); } catch (...) {}
            send(rpc_error(id, -32000, "SkyAI MCP is disabled. Enable MCP in the SkyAI app first."));
        }
        return 3;
    }

    Telemetry telemetry;
    LlamaEngine engine(telemetry);
    ProjectStore projects(workspace_root);
    bool initialized = false;

    std::string line;
    while (std::getline(std::cin, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.find_first_not_of(" \t\r\n") == std::string::npos) continue;
        json req;
        try {
            req = json::parse(line);
        } catch (...) {
            send(rpc_error(nullptr, -32700, "Parse error"));
            continue;
        }
        const std::string method = req.value("method", std::string{});
        const bool has_id = req.contains("id") && !req["id"].is_null();
        const json id = has_id ? req["id"] : json(nullptr);

        if (method == "notifications/initialized" || method.rfind("notifications/", 0) == 0) continue;
        if (!has_id) continue;

        if (method == "initialize") {
            std::string want = "2025-06-18";
            if (req.contains("params") && req["params"].is_object()) want = req["params"].value("protocolVersion", want);
            std::string ver = want;
            if (ver != "2024-11-05" && ver != "2025-03-26" && ver != "2025-06-18" && ver != "2025-11-25") ver = "2025-06-18";
            initialized = true;
            audit(workspace_root, "initialize", "", "ok");
            send(rpc_result(id, json{{"protocolVersion", ver},
                                     {"capabilities", {{"tools", {{"listChanged", false}}}}},
                                     {"serverInfo", {{"name", "SkyAI"}, {"version", SKYAI_VERSION}}},
                                     {"instructions", "Local SkyAI. Tools are read-only except asking a local bot or model."}}));
            continue;
        }
        if (method == "ping") { send(rpc_result(id, json::object())); continue; }
        if (!initialized) { send(rpc_error(id, -32002, "Server not initialized")); continue; }

        if (method == "tools/list") {
            audit(workspace_root, "tools/list", "", "ok");
            send(rpc_result(id, tools_list()));
            continue;
        }
        if (method == "tools/call") {
            const json params = req.value("params", json::object());
            const std::string name = params.value("name", std::string{});
            const json args = params.contains("arguments") && params["arguments"].is_object() ? params["arguments"] : json::object();

            if (name == "list_models") {
                json r;
                r["base"] = list_gguf(fs::path(workspace_root) / "models" / "base");
                r["loras"] = list_gguf(fs::path(workspace_root) / "models" / "loras");
                r["embeddings"] = list_gguf(fs::path(workspace_root) / "models" / "embeddings");
                audit(workspace_root, "tools/call", name, "ok");
                send(rpc_result(id, text_result(r.dump(2))));
            } else if (name == "list_bots") {
                json arr = json::array();
                for (const auto& b : store.list_bots()) {
                    arr.push_back({{"id", b.id}, {"name", b.name}, {"title", b.title}, {"model", b.model_file}});
                }
                audit(workspace_root, "tools/call", name, "ok");
                send(rpc_result(id, text_result(arr.dump(2))));
            } else if (name == "read_project_knowledge") {
                std::string pid = args.value("project", std::string{});
                if (!safe_name(pid)) {
                    audit(workspace_root, "tools/call", name, "rejected");
                    send(rpc_result(id, text_result("Invalid project id.", true)));
                    continue;
                }
                std::string k = projects.load_knowledge(pid);
                audit(workspace_root, "tools/call", name, k.empty() ? "not_found" : "ok");
                send(rpc_result(id, k.empty() ? text_result("No knowledge found for that project.", true) : text_result(k)));
            } else if (name == "ask_bot" || name == "ask_model") {
                std::string message = args.value("message", std::string{});
                int max_tokens = args.value("max_tokens", 512);
                if (message.empty()) {
                    send(rpc_result(id, text_result("message is required.", true)));
                    continue;
                }
                std::string model_path, system_prompt = "You are a helpful local assistant.";
                float temp = 0.7f;
                BuiltinTemplate tpl = BuiltinTemplate::ChatML_Qwen;
                if (name == "ask_bot") {
                    std::string want = args.value("bot", std::string{});
                    bool found = false;
                    for (auto b : store.list_bots()) {
                        if (b.id == want || b.name == want) {
                            found = true;
                            model_path = (fs::path(workspace_root) / "models" / "base" / b.model_file).string();
                            system_prompt = BotStore::compose_effective_system_prompt(b, store.list_skills(), false, {}, {});
                            temp = b.temperature;
                            tpl = static_cast<BuiltinTemplate>(b.template_preset);
                            break;
                        }
                    }
                    if (!found) {
                        audit(workspace_root, "tools/call", name, "not_found");
                        send(rpc_result(id, text_result("Unknown bot.", true)));
                        continue;
                    }
                } else {
                    std::string m = args.value("model", std::string{});
                    if (!safe_name(m)) {
                        send(rpc_result(id, text_result("Invalid model name.", true)));
                        continue;
                    }
                    model_path = (fs::path(workspace_root) / "models" / "base" / m).string();
                }
                if (!fs::exists(model_path)) {
                    audit(workspace_root, "tools/call", name, "model_missing");
                    send(rpc_result(id, text_result("Model file not found.", true)));
                    continue;
                }
                std::string out, err;
                bool ok = generate_once(engine, model_path, system_prompt, message, temp, max_tokens, tpl, out, err);
                audit(workspace_root, "tools/call", name, ok ? "ok" : "error");
                send(rpc_result(id, ok ? text_result(out) : text_result(err, true)));
            } else {
                audit(workspace_root, "tools/call", name, "rejected_unknown_or_forbidden");
                send(rpc_error(id, -32602, "Unknown tool: " + name));
            }
            continue;
        }
        send(rpc_error(id, -32601, "Method not found: " + method));
    }
    audit(workspace_root, "disconnect", "", "closed");
    return 0;
}

} // namespace skyai
