#include "flows/flow_runner.hpp"

#include "engine/llama_engine.hpp"
#include "security/gguf_inspector.hpp"
#include "storage/bot_store.hpp"

#include <nlohmann/json.hpp>
#include <algorithm>
#include <chrono>
#include <filesystem>
#include <regex>
#include <thread>

namespace fs = std::filesystem;

namespace skyai {

namespace {

std::string strip_think(std::string s) {
    static const std::regex re("<think>[\\s\\S]*?</think>");
    s = std::regex_replace(s, re, "");
    // Unclosed think block: drop everything before a closing tag if present, else keep.
    auto close = s.find("</think>");
    if (close != std::string::npos) s = s.substr(close + 8);
    size_t a = s.find_first_not_of(" \t\r\n");
    if (a == std::string::npos) return {};
    size_t b = s.find_last_not_of(" \t\r\n");
    return s.substr(a, b - a + 1);
}

struct GenResult {
    bool ok = false;
    std::string text;
    std::string error;
};

} // namespace

FlowRunner::FlowRunner(LlamaEngine& engine, BotStore& store, std::string workspace_root)
    : engine_(engine), store_(store), root_(std::move(workspace_root)) {}

FlowRunner::~FlowRunner() {
    stop();
    if (worker_.joinable()) worker_.join();
}

FlowRunState FlowRunner::state() const {
    std::lock_guard<std::mutex> lk(mu_);
    return state_;
}

bool FlowRunner::consume_finished(FlowRunState& out) {
    std::lock_guard<std::mutex> lk(mu_);
    if (!finished_pending_) return false;
    finished_pending_ = false;
    out = state_;
    return true;
}

void FlowRunner::set_node(const std::string& id, const std::string& status, const std::string& output) {
    std::lock_guard<std::mutex> lk(mu_);
    auto& n = state_.nodes[id];
    n.status = status;
    if (!output.empty() || status != "running") n.output = output;
}

void FlowRunner::stop() {
    if (!running_.load()) return;
    stop_.store(true);
    engine_.request_cancel_generation();
}

bool FlowRunner::start(const Flow& flow, const std::string& input, std::string& err) {
    if (running_.load()) { err = "A flow is already running."; return false; }
    auto errs = validate_flow(flow, root_);
    if (!errs.empty()) { err = errs.front(); return false; }
    if (input.find_first_not_of(" \t\r\n") == std::string::npos) { err = "Enter an input first."; return false; }
    if (worker_.joinable()) worker_.join();
    stop_.store(false);
    {
        std::lock_guard<std::mutex> lk(mu_);
        state_ = FlowRunState{};
        state_.running = true;
        state_.message = "Running...";
        for (const auto& n : flow.nodes) state_.nodes[n.id] = FlowNodeRun{};
        finished_pending_ = false;
    }
    running_.store(true);
    worker_ = std::thread(&FlowRunner::run, this, flow, input);
    return true;
}

static bool wait_idle_events_load(LlamaEngine& engine, std::string& err, const std::atomic<bool>& stop) {
    auto t0 = std::chrono::steady_clock::now();
    while (true) {
        for (const auto& ev : engine.poll_events()) {
            if (ev.type == EngineEvent::Type::ModelLoaded) return true;
            if (ev.type == EngineEvent::Type::Error) { err = ev.text; return false; }
        }
        if (stop.load()) { err = "Stopped."; return false; }
        if (std::chrono::steady_clock::now() - t0 > std::chrono::minutes(5)) { err = "Model load timed out."; return false; }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
}

void FlowRunner::run(Flow flow, std::string input) {
    std::map<std::string, const FlowNode*> by_id;
    for (const auto& n : flow.nodes) by_id[n.id] = &n;

    auto next_of = [&](const std::string& node, const std::string& pin) -> std::string {
        for (const auto& l : flow.links) if (l.from_node == node && l.from_pin == pin) return l.to_node;
        return {};
    };

    auto finish = [&](bool ok, const std::string& msg) {
        std::lock_guard<std::mutex> lk(mu_);
        state_.running = false;
        state_.finished = true;
        state_.ok = ok;
        state_.message = msg;
        finished_pending_ = true;
        running_.store(false);
    };

    auto ensure_model = [&](const std::string& file, std::string& err) -> bool {
        fs::path p = fs::path(root_) / "models" / "base" / file;
        std::error_code ec;
        if (file.empty() || !fs::exists(p, ec)) { err = "Missing model: " + (file.empty() ? std::string("(none)") : file); return false; }
        if (engine_.is_model_in_pool(file)) return true;
        LoadOptions lo;
        lo.memory_mode = MemoryMode::AutoSpillover;
        lo.n_ctx = 4096;
        engine_.request_load_model(p.string(), lo);
        return wait_idle_events_load(engine_, err, stop_);
    };

    auto wait_event = [&](EngineEvent::Type want, std::string& err) -> bool {
        auto t0 = std::chrono::steady_clock::now();
        while (true) {
            for (const auto& ev : engine_.poll_events()) {
                if (ev.type == want) return true;
                if (ev.type == EngineEvent::Type::Error) { err = ev.text; return false; }
            }
            if (stop_.load()) { err = "Stopped."; return false; }
            if (std::chrono::steady_clock::now() - t0 > std::chrono::seconds(60)) { err = "Engine did not respond."; return false; }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    };

    auto generate = [&](const std::string& model_file, const std::string& prompt, GenerateOptions go, std::string& lora, float scale) -> GenResult {
        GenResult r;
        engine_.request_set_active_model(model_file);
        if (!wait_event(EngineEvent::Type::ModelSwitched, r.error)) return r;
        if (!lora.empty()) {
            fs::path lp = fs::path(root_) / "models" / "loras" / lora;
            if (!fs::exists(lp)) { r.error = "Missing LoRA: " + lora; return r; }
            engine_.request_apply_lora(lp.string(), scale, model_file);
            if (!wait_event(EngineEvent::Type::LoraApplied, r.error)) return r;
        } else {
            engine_.request_clear_lora(model_file);
            if (!wait_event(EngineEvent::Type::LoraCleared, r.error)) return r;
        }
        engine_.request_generate(prompt, go);
        auto t0 = std::chrono::steady_clock::now();
        while (true) {
            for (const auto& ev : engine_.poll_events()) {
                if (ev.type == EngineEvent::Type::Token) r.text += ev.text;
                if (ev.type == EngineEvent::Type::GenerationDone) {
                    if (stop_.load()) { r.error = "Stopped."; return r; }
                    r.ok = true;
                    return r;
                }
                if (ev.type == EngineEvent::Type::Error) { r.error = ev.text; return r; }
            }
            if (stop_.load()) engine_.request_cancel_generation();
            if (std::chrono::steady_clock::now() - t0 > std::chrono::minutes(10)) {
                engine_.request_cancel_generation();
                r.error = "Generation timed out.";
                return r;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    };

    const FlowNode* input_node = nullptr;
    for (const auto& n : flow.nodes) if (n.type == "input") input_node = &n;
    set_node(input_node->id, "done", input);

    std::string current = next_of(input_node->id, "out");
    std::string text = input;
    std::string previous;
    int executions = 0;
    std::string route_taken;

    if (current.empty()) { finish(false, "Input node is not connected."); return; }

    while (!current.empty()) {
        if (stop_.load()) { finish(false, "Stopped."); return; }
        if (++executions > std::max(1, flow.max_node_executions)) { finish(false, "Flow exceeded its node execution limit."); return; }
        const FlowNode* n = by_id[current];
        if (!n) { finish(false, "Broken link to " + current); return; }
        set_node(n->id, "running", "");

        if (n->type == "output") {
            std::string result = previous.empty() ? text : previous;
            set_node(n->id, "done", result);
            {
                std::lock_guard<std::mutex> lk(mu_);
                state_.result = result;
                state_.route = route_taken;
            }
            finish(true, route_taken.empty() ? "Done." : ("Done. Route: " + route_taken));
            return;
        }

        if (n->type == "guardrail") {
            std::string out = previous.empty() ? text : previous;
            if (n->strip_thinking) out = strip_think(out);
            if (n->max_chars > 0 && static_cast<int>(out.size()) > n->max_chars) out = out.substr(0, static_cast<size_t>(n->max_chars));
            previous = out;
            set_node(n->id, "done", out);
            current = next_of(n->id, "out");
            if (current.empty()) { finish(false, "Guardrail '" + n->title + "' is not connected."); return; }
            continue;
        }

        // Resolve model / bot
        std::string model = n->model;
        std::string system = n->system_prompt;
        std::string lora = n->lora;
        if (!n->bot.empty()) {
            bool found = false;
            for (const auto& b : store_.list_bots()) {
                if (b.id == n->bot || b.name == n->bot) {
                    found = true;
                    if (model.empty()) model = b.model_file;
                    if (lora.empty()) lora = b.lora_file;
                    std::string bp = BotStore::compose_effective_system_prompt(b, store_.list_skills(), false, {}, {});
                    if (system.empty()) system = bp;
                    else system = bp + "\n\n" + system;
                    break;
                }
            }
            if (!found) { set_node(n->id, "error", "Unknown bot: " + n->bot); finish(false, "Unknown bot: " + n->bot); return; }
        }
        std::string err;
        if (!ensure_model(model, err)) { set_node(n->id, "error", err); finish(false, err); return; }

        if (n->type == "router") {
            std::string sys = "Classify the user's message into exactly one category.\nCategories:\n";
            for (const auto& r : n->routes) {
                sys += "- " + r;
                auto d = n->route_descriptions.find(r);
                if (d != n->route_descriptions.end() && !d->second.empty()) sys += ": " + d->second;
                sys += "\n";
            }
            sys += "Answer with JSON only: {\"route\": \"<category>\"}";
            std::vector<ChatMessage> hist;
            for (const auto& ex : n->route_examples) {
                if (ex.first.empty() || std::find(n->routes.begin(), n->routes.end(), ex.second) == n->routes.end()) continue;
                hist.push_back({"user", ex.first});
                hist.push_back({"assistant", "{\"route\": \"" + ex.second + "\"}"});
            }
            hist.push_back({"user", text});
            std::string prompt = format_with_builtin_template(BuiltinTemplate::ChatML_Qwen, sys, hist);
            // Ask Qwen3 not to think: add empty think block after assistant prefix if template ends with assistant start.
            prompt += "<think>\n\n</think>\n\n"; // Qwen3 no-think prefill
            GenerateOptions go;
            go.temperature = 0.0f;
            go.top_p = 1.0f;
            go.min_p = 0.0f;
            go.max_tokens = std::clamp(n->max_tokens, 8, 64);
            go.seed = 42;
            go.grammar = router_grammar(n->routes);
            auto gr = generate(model, prompt, go, lora, n->lora_scale);
            if (!gr.ok) { set_node(n->id, "error", gr.error); finish(false, gr.error); return; }
            std::string route;
            try {
                size_t ob = gr.text.find('{');
                size_t cb = gr.text.rfind('}');
                if (ob != std::string::npos && cb != std::string::npos && cb > ob) {
                    nlohmann::json jr = nlohmann::json::parse(gr.text.substr(ob, cb - ob + 1));
                    std::string got = jr.value("route", std::string{});
                    if (std::find(n->routes.begin(), n->routes.end(), got) != n->routes.end()) route = got;
                }
            } catch (...) {}
            if (route.empty()) {
                // Exact quoted match, so "bill" does not match "billing".
                for (const auto& r : n->routes) {
                    if (gr.text.find("\"" + r + "\"") != std::string::npos) { route = r; break; }
                }
            }
            if (route.empty()) route = n->fallback_route.empty() ? n->routes.front() : n->fallback_route;
            route_taken = route;
            set_node(n->id, "done", route + "  " + gr.text);
            std::string nxt = next_of(n->id, "route:" + route);
            if (nxt.empty() && !n->fallback_route.empty()) nxt = next_of(n->id, "route:" + n->fallback_route);
            if (nxt.empty()) { finish(false, "Route '" + route + "' is not connected."); return; }
            previous.clear();
            current = nxt;
            continue;
        }

        if (n->type == "specialist") {
            std::string user = text;
            if (!previous.empty()) user += "\n\nPrevious step output:\n" + previous;
            if (system.empty()) system = "You are a helpful local assistant.";
            std::vector<ChatMessage> hist = {{"user", user}};
            std::string prompt = format_with_builtin_template(BuiltinTemplate::ChatML_Qwen, system, hist);
            if (n->strip_thinking) prompt += "<think>\n\n</think>\n\n"; // Qwen3: answer directly
            GenerateOptions go;
            go.temperature = n->temperature;
            go.max_tokens = std::clamp(n->max_tokens, 1, 4096);
            auto gr = generate(model, prompt, go, lora, n->lora_scale);
            if (!gr.ok) { set_node(n->id, "error", gr.error); finish(false, gr.error); return; }
            std::string out = n->strip_thinking ? strip_think(gr.text) : gr.text;
            previous = out;
            set_node(n->id, "done", out);
            current = next_of(n->id, "out");
            if (current.empty()) {
                std::lock_guard<std::mutex> lk(mu_);
                state_.result = out;
                state_.route = route_taken;
                // unlock before finish which locks
            }
            if (current.empty()) { finish(false, "Node '" + n->title + "' is not connected to an Output."); return; }
            continue;
        }

        set_node(n->id, "error", "Unsupported node");
        finish(false, "Unsupported node type: " + n->type);
        return;
    }
    finish(false, "Flow ended without an Output node.");
}

} // namespace skyai
