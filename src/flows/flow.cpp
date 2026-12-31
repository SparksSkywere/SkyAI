#include "flows/flow.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <functional>
#include <map>
#include <filesystem>
#include <fstream>
#include <set>
#include <sstream>

namespace fs = std::filesystem;
using json = nlohmann::json;

namespace skyai {

std::vector<std::string> flow_output_pins(const FlowNode& n) {
    if (n.type == "output") return {};
    if (n.type == "router") {
        std::vector<std::string> pins;
        for (const auto& r : n.routes) pins.push_back("route:" + r);
        return pins;
    }
    return {"out"};
}

static std::string read_all(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    std::ostringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

bool load_flow(const std::string& path, Flow& out, std::string& err) {
    std::string raw = read_all(path);
    if (raw.empty()) { err = "Flow file is empty or unreadable."; return false; }
    json j;
    try { j = json::parse(raw); } catch (const std::exception& e) { err = std::string("Invalid JSON: ") + e.what(); return false; }
    if (!j.is_object()) { err = "Flow JSON must be an object."; return false; }
    out = Flow{};
    out.schema_version = j.value("schema_version", 1);
    if (out.schema_version != 1) { err = "Unsupported schema_version."; return false; }
    out.id = j.value("id", std::string{});
    out.name = j.value("name", out.id);
    out.description = j.value("description", std::string{});
    if (j.contains("limits") && j["limits"].is_object()) out.max_node_executions = j["limits"].value("max_node_executions", 16);
    if (!j.contains("nodes") || !j["nodes"].is_array()) { err = "Flow has no nodes array."; return false; }
    for (const auto& jn : j["nodes"]) {
        FlowNode n;
        n.id = jn.value("id", std::string{});
        n.type = jn.value("type", std::string{});
        n.title = jn.value("title", n.type);
        if (jn.contains("position") && jn["position"].is_array() && jn["position"].size() >= 2) {
            n.x = jn["position"][0].get<float>();
            n.y = jn["position"][1].get<float>();
        }
        const json p = jn.contains("params") && jn["params"].is_object() ? jn["params"] : json::object();
        auto rel_name = [](std::string s) {
            std::replace(s.begin(), s.end(), '\\', '/');
            auto k = s.find_last_of('/');
            return k == std::string::npos ? s : s.substr(k + 1);
        };
        if (p.contains("model") && p["model"].is_string()) n.model = rel_name(p["model"].get<std::string>());
        if (p.contains("lora") && p["lora"].is_string()) n.lora = rel_name(p["lora"].get<std::string>());
        n.lora_scale = p.value("lora_scale", 1.0f);
        n.bot = p.value("bot", std::string{});
        n.system_prompt = p.value("system_prompt", std::string{});
        n.temperature = p.value("temperature", n.type == "router" ? 0.0f : 0.7f);
        n.max_tokens = p.value("max_output_tokens", n.type == "router" ? 24 : 512);
        n.fallback_route = p.value("fallback_route", std::string{});
        n.max_chars = p.value("max_chars", 0);
        n.strip_thinking = p.value("strip_thinking", true);
        if (p.contains("routes") && p["routes"].is_array()) {
            for (const auto& r : p["routes"]) {
                if (r.is_string()) n.routes.push_back(r.get<std::string>());
                else if (r.is_object() && r.contains("name") && r["name"].is_string()) {
                    // Object form: {"name": ..., "description": ..., "examples": [...]}
                    std::string name = r["name"].get<std::string>();
                    n.routes.push_back(name);
                    if (r.contains("description") && r["description"].is_string()) n.route_descriptions[name] = r["description"].get<std::string>();
                    if (r.contains("examples") && r["examples"].is_array())
                        for (const auto& e : r["examples"]) if (e.is_string()) n.route_examples.push_back({e.get<std::string>(), name});
                }
            }
        }
        if (p.contains("route_descriptions") && p["route_descriptions"].is_object()) {
            for (auto it = p["route_descriptions"].begin(); it != p["route_descriptions"].end(); ++it)
                if (it.value().is_string()) n.route_descriptions[it.key()] = it.value().get<std::string>();
        }
        if (p.contains("route_examples") && p["route_examples"].is_array()) {
            for (const auto& e : p["route_examples"]) {
                if (e.is_object() && e.contains("text") && e.contains("route") && e["text"].is_string() && e["route"].is_string())
                    n.route_examples.push_back({e["text"].get<std::string>(), e["route"].get<std::string>()});
            }
        }
        if (p.contains("checks") && p["checks"].is_array()) {
            for (const auto& c : p["checks"]) {
                if (!c.is_object()) continue;
                std::string kind = c.value("kind", std::string{});
                if (kind == "strip_thinking") n.strip_thinking = c.value("value", true);
                if (kind == "max_chars" && c.contains("value") && c["value"].is_number()) n.max_chars = c["value"].get<int>();
            }
        }
        out.nodes.push_back(std::move(n));
    }
    if (j.contains("links") && j["links"].is_array()) {
        int i = 0;
        for (const auto& jl : j["links"]) {
            FlowLink l;
            l.id = jl.value("id", "l" + std::to_string(++i));
            if (jl.contains("from") && jl["from"].is_object()) {
                l.from_node = jl["from"].value("node", std::string{});
                l.from_pin = jl["from"].value("pin", std::string{"out"});
            }
            if (jl.contains("to") && jl["to"].is_object()) l.to_node = jl["to"].value("node", std::string{});
            out.links.push_back(std::move(l));
        }
    }
    return true;
}

bool save_flow(const std::string& path, const Flow& f, std::string& err) {
    json j;
    j["schema_version"] = 1;
    j["id"] = f.id;
    j["name"] = f.name;
    j["description"] = f.description;
    j["limits"] = {{"max_node_executions", f.max_node_executions}};
    j["nodes"] = json::array();
    for (const auto& n : f.nodes) {
        json p = json::object();
        if (n.type == "router" || n.type == "specialist") {
            if (!n.model.empty()) p["model"] = "models/base/" + n.model;
            if (!n.lora.empty()) p["lora"] = "models/loras/" + n.lora;
            p["lora_scale"] = n.lora_scale;
            p["temperature"] = n.temperature;
            p["max_output_tokens"] = n.max_tokens;
        }
        if (n.type == "specialist") {
            p["system_prompt"] = n.system_prompt;
            if (!n.bot.empty()) p["bot"] = n.bot;
            p["strip_thinking"] = n.strip_thinking;
        }
        if (n.type == "router") {
            p["routes"] = n.routes;
            json rd = json::object();
            for (const auto& r : n.routes) {
                auto d = n.route_descriptions.find(r);
                if (d != n.route_descriptions.end() && !d->second.empty()) rd[r] = d->second;
            }
            if (!rd.empty()) p["route_descriptions"] = rd;
            json rx = json::array();
            for (const auto& e : n.route_examples) {
                if (std::find(n.routes.begin(), n.routes.end(), e.second) != n.routes.end() && !e.first.empty())
                    rx.push_back({{"text", e.first}, {"route", e.second}});
            }
            if (!rx.empty()) p["route_examples"] = rx;
            p["fallback_route"] = n.fallback_route;
            p["grammar"] = "router_v1";
        }
        if (n.type == "guardrail") {
            p["checks"] = json::array();
            p["checks"].push_back({{"kind", "strip_thinking"}, {"value", n.strip_thinking}});
            if (n.max_chars > 0) p["checks"].push_back({{"kind", "max_chars"}, {"value", n.max_chars}});
        }
        j["nodes"].push_back({{"id", n.id}, {"type", n.type}, {"title", n.title}, {"position", {n.x, n.y}}, {"params", p}});
    }
    j["links"] = json::array();
    for (const auto& l : f.links) {
        j["links"].push_back({{"id", l.id}, {"from", {{"node", l.from_node}, {"pin", l.from_pin}}}, {"to", {{"node", l.to_node}, {"pin", "in"}}}});
    }
    fs::path dst(path);
    fs::path tmp = dst;
    tmp += ".tmp";
    {
        std::ofstream o(tmp, std::ios::binary | std::ios::trunc);
        if (!o) { err = "Cannot write " + tmp.string(); return false; }
        o << j.dump(2) << "\n";
    }
    std::error_code ec;
    fs::rename(tmp, dst, ec);
    if (ec) {
        fs::remove(dst, ec);
        fs::rename(tmp, dst, ec);
        if (ec) { err = "Cannot replace " + dst.string(); return false; }
    }
    return true;
}

std::vector<std::string> validate_flow(const Flow& f, const std::string& workspace_root, std::vector<std::string>* warnings) {
    std::vector<std::string> errs;
    std::map<std::string, const FlowNode*> by_id;
    int inputs = 0, outputs = 0;
    for (const auto& n : f.nodes) {
        if (n.id.empty()) errs.push_back("A node has an empty id.");
        if (by_id.count(n.id)) errs.push_back("Duplicate node id: " + n.id);
        by_id[n.id] = &n;
        if (n.type == "input") inputs++;
        else if (n.type == "output") outputs++;
        else if (n.type == "router") {
            if (n.routes.empty()) errs.push_back("Router '" + n.title + "' has no routes.");
            if (n.model.empty() && n.bot.empty()) errs.push_back("Router '" + n.title + "' has no model.");
        } else if (n.type == "specialist") {
            if (n.model.empty() && n.bot.empty()) errs.push_back("Node '" + n.title + "' has no model or bot.");
        } else if (n.type != "guardrail") {
            errs.push_back("Unsupported node type: " + n.type);
        }
    }
    if (inputs != 1) errs.push_back("Flow needs exactly one Input node.");
    if (outputs < 1) errs.push_back("Flow needs at least one Output node.");

    std::map<std::string, std::vector<std::string>> adj;
    std::set<std::string> used_pins;
    for (const auto& l : f.links) {
        auto a = by_id.find(l.from_node), b = by_id.find(l.to_node);
        if (a == by_id.end() || b == by_id.end()) { errs.push_back("Link " + l.id + " references a missing node."); continue; }
        auto pins = flow_output_pins(*a->second);
        if (std::find(pins.begin(), pins.end(), l.from_pin) == pins.end())
            errs.push_back("Link " + l.id + " uses unknown pin " + l.from_pin + " on " + l.from_node);
        if (b->second->type == "input") errs.push_back("Input node cannot have incoming links.");
        std::string key = l.from_node + "|" + l.from_pin;
        if (!used_pins.insert(key).second) errs.push_back("Pin " + l.from_pin + " on " + l.from_node + " has more than one link.");
        adj[l.from_node].push_back(l.to_node);
    }
    for (const auto& n : f.nodes) {
        if (n.type != "router") continue;
        for (const auto& r : n.routes) {
            if (!used_pins.count(n.id + "|route:" + r) && warnings)
                warnings->push_back("Route '" + r + "' on " + n.title + " is not connected (uses fallback).");
        }
    }

    // Cycle detection
    std::map<std::string, int> color;
    std::function<bool(const std::string&)> dfs = [&](const std::string& u) {
        color[u] = 1;
        for (const auto& v : adj[u]) {
            if (color[v] == 1) return true;
            if (color[v] == 0 && dfs(v)) return true;
        }
        color[u] = 2;
        return false;
    };
    for (const auto& n : f.nodes) {
        if (color[n.id] == 0 && dfs(n.id)) { errs.push_back("Flow contains a cycle."); break; }
    }

    // Missing model files are warnings (shown in editor), runtime reports errors.
    if (warnings) {
        std::error_code ec;
        for (const auto& n : f.nodes) {
            if ((n.type == "router" || n.type == "specialist") && !n.model.empty()) {
                if (!fs::exists(fs::path(workspace_root) / "models" / "base" / n.model, ec))
                    warnings->push_back("Missing model: " + n.model);
            }
            if (!n.lora.empty() && !fs::exists(fs::path(workspace_root) / "models" / "loras" / n.lora, ec))
                warnings->push_back("Missing LoRA: " + n.lora);
        }
    }
    return errs;
}

std::string router_grammar(const std::vector<std::string>& routes) {
    std::string g = "root ::= \"{\" ws \"\\\"route\\\"\" ws \":\" ws route ws \"}\"\nroute ::= ";
    for (size_t i = 0; i < routes.size(); ++i) {
        if (i) g += " | ";
        g += "\"\\\"" + routes[i] + "\\\"\"";
    }
    g += "\nws ::= [ \\t\\n]*\n";
    return g;
}

bool ensure_example_flow(const std::string& workspace_root) {
    fs::path dir = fs::path(workspace_root) / "flows";
    std::error_code ec;
    fs::create_directories(dir, ec);
    fs::path p = dir / "router_example.json";
    if (fs::exists(p, ec)) return true;
    Flow f;
    f.id = "router_example";
    f.name = "Router Example";
    f.description = "Qwen3-0.6B routes to a general or code specialist.";
    auto add = [&](FlowNode n) { f.nodes.push_back(std::move(n)); };
    FlowNode in; in.id = "n_input"; in.type = "input"; in.title = "Input"; in.x = 30; in.y = 160; add(in);
    FlowNode rt; rt.id = "n_router"; rt.type = "router"; rt.title = "Router"; rt.x = 250; rt.y = 150;
    rt.model = "Qwen3-0.6B-Q8_0.gguf"; rt.routes = {"general", "code"}; rt.fallback_route = "general";
    rt.route_descriptions = {{"general", "everyday questions, facts, chat, advice and writing"}, {"code", "programming, source code, scripts, debugging and developer tools"}};
    rt.route_examples = {{"Write a haiku about the sea.", "general"}, {"Explain this SQL query: SELECT * FROM users;", "code"}}; rt.temperature = 0; rt.max_tokens = 24; add(rt);
    FlowNode code; code.id = "n_code"; code.type = "specialist"; code.title = "Code"; code.x = 500; code.y = 40;
    code.model = "Qwen3-1.7B-Q8_0.gguf"; code.system_prompt = "You are a coding assistant. Answer with correct, concise code."; code.temperature = 0.2f; code.max_tokens = 400; add(code);
    FlowNode gen; gen.id = "n_general"; gen.type = "specialist"; gen.title = "General"; gen.x = 500; gen.y = 260;
    gen.model = "Qwen3-1.7B-Q8_0.gguf"; gen.system_prompt = "You are a helpful local assistant. Answer concisely."; gen.temperature = 0.7f; gen.max_tokens = 400; add(gen);
    FlowNode out; out.id = "n_output"; out.type = "output"; out.title = "Output"; out.x = 760; out.y = 160; add(out);
    auto link = [&](const char* id, const char* a, const char* pin, const char* b) { f.links.push_back({id, a, pin, b}); };
    link("l1", "n_input", "out", "n_router");
    link("l2", "n_router", "route:code", "n_code");
    link("l3", "n_router", "route:general", "n_general");
    link("l4", "n_code", "out", "n_output");
    link("l5", "n_general", "out", "n_output");
    std::string err;
    return save_flow(p.string(), f, err);
}

} // namespace skyai
