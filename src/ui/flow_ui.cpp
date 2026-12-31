#include "ui/app_ui.hpp"

#include "imgui.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <sstream>
#include <filesystem>

namespace fs = std::filesystem;

namespace skyai {

static void copy_buf(char* dst, size_t n, const std::string& s) {
    std::snprintf(dst, n, "%s", s.c_str());
}

void AppUI::refresh_flow_files() {
    flow_files_.clear();
    std::error_code ec;
    fs::path dir = fs::path(workspace_root_) / "flows";
    fs::create_directories(dir, ec);
    for (const auto& e : fs::directory_iterator(dir, ec)) {
        if (e.is_regular_file(ec) && e.path().extension() == ".json") flow_files_.push_back(e.path().filename().string());
    }
    std::sort(flow_files_.begin(), flow_files_.end());
}

static FlowNode* find_node(Flow& f, const std::string& id) {
    for (auto& n : f.nodes) if (n.id == id) return &n;
    return nullptr;
}

static std::string unique_node_id(const Flow& f, const std::string& base) {
    for (int i = 1;; ++i) {
        std::string id = base + "_" + std::to_string(i);
        bool used = false;
        for (const auto& n : f.nodes) if (n.id == id) used = true;
        if (!used) return id;
    }
}

static ImU32 status_color(const std::string& s) {
    if (s == "running") return IM_COL32(240, 190, 60, 255);
    if (s == "done") return IM_COL32(70, 200, 110, 255);
    if (s == "error") return IM_COL32(230, 80, 80, 255);
    if (s == "skipped") return IM_COL32(120, 120, 130, 255);
    return IM_COL32(90, 110, 140, 255);
}

void AppUI::poll_flow_run() {
    if (flow_runner_.running() || chat_flow_pending_) flow_view_ = flow_runner_.state();
    FlowRunState fin;
    if (!flow_runner_.consume_finished(fin)) return;
    flow_view_ = fin;
    flow_status_ = fin.message;
    if (chat_flow_pending_) {
        chat_flow_pending_ = false;
        SavedMessage m;
        m.role = "assistant";
        m.timestamp = BotStore::now_iso8601_utc();
        m.model_used = fin.route.empty() ? "flow" : ("flow:" + fin.route);
        if (fin.ok) m.content = fin.result;
        else m.content = "[Flow] " + fin.message;
        active_chat_.messages.push_back(std::move(m));
        save_active_chat();
        scroll_to_bottom_ = true;
        status_banner_ = fin.ok ? "Flow finished." : ("Flow: " + fin.message);
    }
}

void AppUI::render_flows_subtab() {
    if (!flow_loaded_once_) {
        flow_loaded_once_ = true;
        ensure_example_flow(workspace_root_);
        refresh_flow_files();
        std::string want = "router_example.json";
        if (!flow_files_.empty() && std::find(flow_files_.begin(), flow_files_.end(), want) == flow_files_.end()) want = flow_files_.front();
        Flow f;
        std::string err;
        if (load_flow((fs::path(workspace_root_) / "flows" / want).string(), f, err)) {
            flow_ = f;
            flow_file_ = want;
            copy_buf(flow_name_buf_, sizeof(flow_name_buf_), flow_.name);
        }
    }

    const bool running = flow_runner_.running();
    ImGui::TextColored(ImVec4(0.35f, 0.85f, 1.0f, 1.0f), "Flows");
    ImGui::SameLine();

    ImGui::SetNextItemWidth(190.0f);
    if (ImGui::BeginCombo("##flowfile", flow_file_.empty() ? "(none)" : flow_file_.c_str())) {
        refresh_flow_files();
        for (const auto& fn : flow_files_) {
            if (ImGui::Selectable(fn.c_str(), fn == flow_file_)) {
                Flow f;
                std::string err;
                if (load_flow((fs::path(workspace_root_) / "flows" / fn).string(), f, err)) {
                    flow_ = f;
                    flow_file_ = fn;
                    flow_selected_id_.clear();
                    flow_link_from_node_.clear();
                    copy_buf(flow_name_buf_, sizeof(flow_name_buf_), flow_.name);
                    flow_status_ = "Loaded " + fn;
                    flow_view_ = FlowRunState{};
                } else flow_status_ = err;
            }
        }
        ImGui::EndCombo();
    }
    ImGui::SameLine();
    ImGui::BeginDisabled(running);
    if (ImGui::Button("New")) {
        flow_ = Flow{};
        flow_.id = "new_flow";
        flow_.name = "New Flow";
        FlowNode in; in.id = "n_input"; in.type = "input"; in.title = "Input"; in.x = 30; in.y = 120;
        FlowNode out; out.id = "n_output"; out.type = "output"; out.title = "Output"; out.x = 520; out.y = 120;
        flow_.nodes = {in, out};
        flow_file_.clear();
        flow_selected_id_.clear();
        copy_buf(flow_name_buf_, sizeof(flow_name_buf_), flow_.name);
        flow_status_ = "New flow. Save to keep it.";
        flow_view_ = FlowRunState{};
    }
    ImGui::SameLine();
    if (ImGui::Button("Save")) {
        flow_.name = flow_name_buf_;
        std::string stem = flow_file_;
        if (stem.empty()) {
            stem = flow_.name;
            for (auto& c : stem) if (!std::isalnum((unsigned char)c) && c != '-' && c != '_') c = '_';
            if (stem.empty()) stem = "flow";
            stem += ".json";
        }
        std::string err;
        fs::create_directories(fs::path(workspace_root_) / "flows");
        if (save_flow((fs::path(workspace_root_) / "flows" / stem).string(), flow_, err)) {
            flow_file_ = stem;
            flow_status_ = "Saved " + stem;
            refresh_flow_files();
        } else flow_status_ = err;
    }
    ImGui::EndDisabled();

    ImGui::SameLine();
    ImGui::SetNextItemWidth(120.0f);
    const char* add_types[] = {"Add node", "Router", "Model", "Guardrail", "Output"};
    int add = 0;
    ImGui::BeginDisabled(running);
    if (ImGui::Combo("##addnode", &add, add_types, 5) && add > 0) {
        FlowNode n;
        n.x = 260.0f + 20.0f * (float)(flow_.nodes.size() % 5);
        n.y = 60.0f + 30.0f * (float)(flow_.nodes.size() % 6);
        if (add == 1) { n.type = "router"; n.title = "Router"; n.routes = {"general", "code"}; n.fallback_route = "general"; n.max_tokens = 24; n.temperature = 0; }
        if (add == 2) { n.type = "specialist"; n.title = "Model"; }
        if (add == 3) { n.type = "guardrail"; n.title = "Guardrail"; }
        if (add == 4) { n.type = "output"; n.title = "Output"; }
        n.id = unique_node_id(flow_, n.type);
        if (!base_models_.empty() && (n.type == "router" || n.type == "specialist")) n.model = base_models_.front().filename;
        flow_.nodes.push_back(n);
        flow_selected_id_ = n.id;
    }
    ImGui::EndDisabled();

    ImGui::SameLine();
    ImGui::SetNextItemWidth(160.0f);
    ImGui::InputTextWithHint("##flowname", "Flow name", flow_name_buf_, sizeof(flow_name_buf_));

    // Validation summary
    std::vector<std::string> warns;
    auto errs = validate_flow(flow_, workspace_root_, &warns);

    const float inspector_w = 300.0f;
    float avail_h = ImGui::GetContentRegionAvail().y;
    float bottom_h = 150.0f;
    float canvas_h = std::max(180.0f, avail_h - bottom_h - 8.0f);
    float canvas_w = std::max(200.0f, ImGui::GetContentRegionAvail().x - inspector_w - 8.0f);

    ImGui::BeginChild("FlowCanvas", ImVec2(canvas_w, canvas_h), ImGuiChildFlags_Borders, ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
    ImDrawList* dl = ImGui::GetWindowDrawList();
    ImVec2 origin = ImGui::GetCursorScreenPos();
    origin.x += flow_pan_x_;
    origin.y += flow_pan_y_;
    const float node_w = 170.0f;
    const float head_h = 24.0f;
    const float pin_h = 18.0f;

    auto node_h = [&](const FlowNode& n) {
        return head_h + pin_h * (float)std::max<size_t>(1, flow_output_pins(n).size()) + 8.0f;
    };
    auto pin_pos = [&](const FlowNode& n, const std::string& pin, bool output) {
        ImVec2 p(origin.x + n.x, origin.y + n.y);
        if (!output) return ImVec2(p.x, p.y + head_h + pin_h * 0.5f);
        auto pins = flow_output_pins(n);
        size_t idx = 0;
        for (size_t i = 0; i < pins.size(); ++i) if (pins[i] == pin) idx = i;
        return ImVec2(p.x + node_w, p.y + head_h + pin_h * ((float)idx + 0.5f));
    };

    // links
    std::string delete_link;
    for (const auto& l : flow_.links) {
        const FlowNode* a = find_node(flow_, l.from_node);
        const FlowNode* b = find_node(flow_, l.to_node);
        if (!a || !b) continue;
        ImVec2 p1 = pin_pos(*a, l.from_pin, true);
        ImVec2 p2 = pin_pos(*b, "in", false);
        dl->AddBezierCubic(p1, ImVec2(p1.x + 50, p1.y), ImVec2(p2.x - 50, p2.y), p2, IM_COL32(120, 190, 230, 220), 2.0f);
    }

    bool canvas_hovered = ImGui::IsWindowHovered();
    std::string click_out_node, click_out_pin, click_in_node;
    bool clicked_node = false;

    for (auto& n : flow_.nodes) {
        ImVec2 p(origin.x + n.x, origin.y + n.y);
        float h = node_h(n);
        ImVec2 q(p.x + node_w, p.y + h);
        std::string st = "idle";
        auto it = flow_view_.nodes.find(n.id);
        if (it != flow_view_.nodes.end()) st = it->second.status;
        bool sel = n.id == flow_selected_id_;
        dl->AddRectFilled(p, q, IM_COL32(28, 34, 46, 245), 6.0f);
        dl->AddRectFilled(p, ImVec2(q.x, p.y + head_h), IM_COL32(40, 52, 72, 255), 6.0f, ImDrawFlags_RoundCornersTop);
        dl->AddRect(p, q, sel ? IM_COL32(90, 200, 255, 255) : status_color(st), sel ? 2.5f : 1.5f, 6.0f);
        std::string title = n.title.empty() ? n.type : n.title;
        dl->AddText(ImVec2(p.x + 8, p.y + 4), IM_COL32(230, 235, 245, 255), title.c_str());
        dl->AddCircleFilled(ImVec2(q.x - 12, p.y + 12), 4.0f, status_color(st));

        if (n.type != "input") {
            ImVec2 ip = pin_pos(n, "in", false);
            dl->AddCircleFilled(ip, 5.0f, IM_COL32(200, 210, 225, 255));
        }
        auto pins = flow_output_pins(n);
        for (size_t i = 0; i < pins.size(); ++i) {
            ImVec2 op = pin_pos(n, pins[i], true);
            bool pending = flow_link_from_node_ == n.id && flow_link_from_pin_ == pins[i];
            dl->AddCircleFilled(op, 5.0f, pending ? IM_COL32(255, 210, 80, 255) : IM_COL32(120, 200, 240, 255));
            if (pins[i] != "out") {
                std::string label = pins[i].substr(6);
                ImVec2 ts = ImGui::CalcTextSize(label.c_str());
                dl->AddText(ImVec2(op.x - 10 - ts.x, op.y - ts.y * 0.5f), IM_COL32(180, 195, 215, 255), label.c_str());
            }
        }

        ImGui::SetCursorScreenPos(p);
        ImGui::PushID(n.id.c_str());
        ImGui::InvisibleButton("node", ImVec2(node_w, h));
        if (ImGui::IsItemActivated()) {
            flow_selected_id_ = n.id;
            clicked_node = true;
            ImVec2 m = ImGui::GetIO().MousePos;
            // pin hit?
            auto near = [&](ImVec2 a) { float dx = m.x - a.x, dy = m.y - a.y; return dx * dx + dy * dy < 12 * 12; };
            if (n.type != "input" && near(pin_pos(n, "in", false))) click_in_node = n.id;
            for (const auto& pin : pins) if (near(pin_pos(n, pin, true))) { click_out_node = n.id; click_out_pin = pin; }
        }
        if (ImGui::IsItemActive() && ImGui::IsMouseDragging(ImGuiMouseButton_Left) && click_out_node.empty() && flow_link_from_node_.empty() && !running) {
            // only move when drag started on body; skip if a link is being drawn
            if (flow_link_from_node_.empty()) {
                n.x += ImGui::GetIO().MouseDelta.x;
                n.y += ImGui::GetIO().MouseDelta.y;
            }
        }
        ImGui::PopID();
    }

    if (!click_out_node.empty()) {
        flow_link_from_node_ = click_out_node;
        flow_link_from_pin_ = click_out_pin;
        flow_status_ = "Click an input pin to connect.";
    } else if (!click_in_node.empty() && !flow_link_from_node_.empty()) {
        if (click_in_node != flow_link_from_node_) {
            flow_.links.erase(std::remove_if(flow_.links.begin(), flow_.links.end(), [&](const FlowLink& l) {
                return l.from_node == flow_link_from_node_ && l.from_pin == flow_link_from_pin_;
            }), flow_.links.end());
            FlowLink l;
            l.id = "l" + std::to_string(flow_.links.size() + 1) + "_" + flow_link_from_node_;
            l.from_node = flow_link_from_node_;
            l.from_pin = flow_link_from_pin_;
            l.to_node = click_in_node;
            flow_.links.push_back(l);
            flow_status_ = "Connected.";
        }
        flow_link_from_node_.clear();
    } else if (clicked_node && click_in_node.empty()) {
        flow_link_from_node_.clear();
    }

    if (!flow_link_from_node_.empty()) {
        if (const FlowNode* a = find_node(flow_, flow_link_from_node_)) {
            ImVec2 p1 = pin_pos(*a, flow_link_from_pin_, true);
            dl->AddLine(p1, ImGui::GetIO().MousePos, IM_COL32(255, 210, 80, 200), 2.0f);
        }
    }

    if (canvas_hovered && ImGui::IsMouseDragging(ImGuiMouseButton_Middle)) {
        flow_pan_x_ += ImGui::GetIO().MouseDelta.x;
        flow_pan_y_ += ImGui::GetIO().MouseDelta.y;
    }
    if (canvas_hovered && ImGui::IsMouseClicked(ImGuiMouseButton_Left) && !ImGui::IsAnyItemHovered()) {
        flow_selected_id_.clear();
        flow_link_from_node_.clear();
    }
    if (canvas_hovered && !running && ImGui::IsKeyPressed(ImGuiKey_Delete) && !flow_selected_id_.empty()) {
        std::string id = flow_selected_id_;
        flow_.nodes.erase(std::remove_if(flow_.nodes.begin(), flow_.nodes.end(), [&](const FlowNode& n) { return n.id == id; }), flow_.nodes.end());
        flow_.links.erase(std::remove_if(flow_.links.begin(), flow_.links.end(), [&](const FlowLink& l) { return l.from_node == id || l.to_node == id; }), flow_.links.end());
        flow_selected_id_.clear();
    }
    (void)delete_link;
    ImGui::EndChild();

    ImGui::SameLine();
    ImGui::BeginChild("FlowInspector", ImVec2(inspector_w, canvas_h), ImGuiChildFlags_Borders);
    FlowNode* sel = find_node(flow_, flow_selected_id_);
    if (!sel) {
        ImGui::TextDisabled("Select a node.");
        ImGui::Spacing();
        ImGui::TextWrapped("Drag a node to move it. Click an output pin, then an input pin, to connect. Delete removes the selected node.");
    } else {
        ImGui::BeginDisabled(running);
        char title[96];
        copy_buf(title, sizeof(title), sel->title);
        ImGui::SetNextItemWidth(-1);
        if (ImGui::InputText("##title", title, sizeof(title))) sel->title = title;
        ImGui::TextDisabled("%s", sel->type.c_str());
        ImGui::Separator();

        auto model_combo = [&](std::string& value, const char* label, const std::vector<LocalModelEntry>& list, bool allow_none) {
            ImGui::TextUnformatted(label);
            ImGui::SetNextItemWidth(-1);
            std::string preview = value.empty() ? "(none)" : value;
            if (ImGui::BeginCombo((std::string("##") + label).c_str(), preview.c_str())) {
                if (allow_none && ImGui::Selectable("(none)", value.empty())) value.clear();
                for (const auto& m : list) if (ImGui::Selectable(m.filename.c_str(), m.filename == value)) value = m.filename;
                ImGui::EndCombo();
            }
        };

        if (sel->type == "router" || sel->type == "specialist") {
            if (sel->type == "specialist") {
                ImGui::TextUnformatted("Bot");
                ImGui::SetNextItemWidth(-1);
                std::string bp = sel->bot.empty() ? "(none)" : sel->bot;
                if (ImGui::BeginCombo("##bot", bp.c_str())) {
                    if (ImGui::Selectable("(none)", sel->bot.empty())) sel->bot.clear();
                    for (const auto& b : bots_) if (ImGui::Selectable(b.name.c_str(), b.id == sel->bot)) sel->bot = b.id;
                    ImGui::EndCombo();
                }
            }
            model_combo(sel->model, "Model", base_models_, !sel->bot.empty());
            model_combo(sel->lora, "LoRA", lora_adapters_, true);
            if (!sel->lora.empty()) {
                ImGui::SetNextItemWidth(-1);
                ImGui::SliderFloat("##scale", &sel->lora_scale, 0.0f, 2.0f, "Scale %.2f");
            }
        }
        if (sel->type == "specialist") {
            ImGui::TextUnformatted("Prompt");
            char prompt[2048];
            copy_buf(prompt, sizeof(prompt), sel->system_prompt);
            if (ImGui::InputTextMultiline("##prompt", prompt, sizeof(prompt), ImVec2(-1, 70))) sel->system_prompt = prompt;
            ImGui::SetNextItemWidth(-1);
            ImGui::SliderFloat("##temp", &sel->temperature, 0.0f, 1.5f, "Temp %.2f");
            ImGui::SetNextItemWidth(-1);
            ImGui::SliderInt("##tok", &sel->max_tokens, 16, 2048, "Tokens %d");
            ImGui::Checkbox("Strip thinking", &sel->strip_thinking);
        }
        if (sel->type == "router") {
            ImGui::TextUnformatted("Routes (comma separated)");
            std::string joined;
            for (size_t i = 0; i < sel->routes.size(); ++i) { if (i) joined += ", "; joined += sel->routes[i]; }
            char rb[256];
            copy_buf(rb, sizeof(rb), joined);
            ImGui::SetNextItemWidth(-1);
            if (ImGui::InputText("##routes", rb, sizeof(rb))) {
                std::vector<std::string> routes;
                std::string cur;
                for (char c : std::string(rb)) {
                    if (c == ',') { 
                        size_t a = cur.find_first_not_of(" "); size_t b = cur.find_last_not_of(" ");
                        if (a != std::string::npos) routes.push_back(cur.substr(a, b - a + 1));
                        cur.clear();
                    } else cur += c;
                }
                size_t a = cur.find_first_not_of(" "); size_t b = cur.find_last_not_of(" ");
                if (a != std::string::npos) routes.push_back(cur.substr(a, b - a + 1));
                // drop links for removed routes
                sel->routes = routes;
                flow_.links.erase(std::remove_if(flow_.links.begin(), flow_.links.end(), [&](const FlowLink& l) {
                    if (l.from_node != sel->id || l.from_pin.rfind("route:", 0) != 0) return false;
                    std::string r = l.from_pin.substr(6);
                    return std::find(routes.begin(), routes.end(), r) == routes.end();
                }), flow_.links.end());
            }
            for (size_t ri = 0; ri < sel->routes.size(); ++ri) {
                const std::string& rn = sel->routes[ri];
                ImGui::PushID((int)ri + 1000);
                std::string lbl = rn + " description";
                ImGui::TextUnformatted(lbl.c_str());
                char db[256];
                copy_buf(db, sizeof(db), sel->route_descriptions.count(rn) ? sel->route_descriptions[rn] : "");
                ImGui::SetNextItemWidth(-1);
                if (ImGui::InputTextWithHint("##desc", "optional", db, sizeof(db))) sel->route_descriptions[rn] = db;
                ImGui::PopID();
            }
            ImGui::TextUnformatted("Examples (text => route)");
            {
                std::string joined;
                for (const auto& ex : sel->route_examples) joined += ex.first + " => " + ex.second + "\n";
                static char eb[2048];
                static std::string eb_node;
                if (!ImGui::IsAnyItemActive() || eb_node != sel->id) { copy_buf(eb, sizeof(eb), joined); eb_node = sel->id; }
                ImGui::InputTextMultiline("##examples", eb, sizeof(eb), ImVec2(-1, 60));
                if (ImGui::IsItemDeactivatedAfterEdit()) {
                    std::vector<std::pair<std::string, std::string>> exs;
                    std::string all = eb, line;
                    std::stringstream ss(all);
                    auto trim = [](std::string s) {
                        size_t a = s.find_first_not_of(" \t\r"); size_t b = s.find_last_not_of(" \t\r");
                        return a == std::string::npos ? std::string{} : s.substr(a, b - a + 1);
                    };
                    while (std::getline(ss, line)) {
                        size_t k = line.rfind("=>");
                        if (k == std::string::npos) continue;
                        std::string t = trim(line.substr(0, k)), r = trim(line.substr(k + 2));
                        if (!t.empty() && !r.empty()) exs.push_back({t, r});
                    }
                    sel->route_examples = exs;
                }
            }
            ImGui::TextUnformatted("Fallback");
            ImGui::SetNextItemWidth(-1);
            if (ImGui::BeginCombo("##fallback", sel->fallback_route.empty() ? "(first route)" : sel->fallback_route.c_str())) {
                for (const auto& r : sel->routes) if (ImGui::Selectable(r.c_str(), r == sel->fallback_route)) sel->fallback_route = r;
                ImGui::EndCombo();
            }
        }
        if (sel->type == "guardrail") {
            ImGui::Checkbox("Strip thinking", &sel->strip_thinking);
            ImGui::SetNextItemWidth(-1);
            ImGui::InputInt("Max chars", &sel->max_chars);
            if (sel->max_chars < 0) sel->max_chars = 0;
        }
        ImGui::Spacing();
        if (ImGui::Button("Delete node")) {
            std::string id = sel->id;
            flow_.nodes.erase(std::remove_if(flow_.nodes.begin(), flow_.nodes.end(), [&](const FlowNode& n) { return n.id == id; }), flow_.nodes.end());
            flow_.links.erase(std::remove_if(flow_.links.begin(), flow_.links.end(), [&](const FlowLink& l) { return l.from_node == id || l.to_node == id; }), flow_.links.end());
            flow_selected_id_.clear();
        }
        ImGui::SameLine();
        if (ImGui::Button("Unlink")) {
            std::string id = sel->id;
            flow_.links.erase(std::remove_if(flow_.links.begin(), flow_.links.end(), [&](const FlowLink& l) { return l.from_node == id || l.to_node == id; }), flow_.links.end());
        }
        ImGui::EndDisabled();
    }
    ImGui::EndChild();

    // Bottom: run controls and outputs
    ImGui::BeginChild("FlowRun", ImVec2(0, 0), ImGuiChildFlags_Borders);
    ImGui::SetNextItemWidth(std::max(160.0f, ImGui::GetContentRegionAvail().x - 250.0f));
    ImGui::InputTextWithHint("##flowinput", "Flow input", flow_input_, sizeof(flow_input_));
    ImGui::SameLine();
    ImGui::BeginDisabled(running || !errs.empty() || trainer_.busy());
    if (ImGui::Button("Run", ImVec2(70, 0))) {
        std::string err;
        if (flow_runner_.start(flow_, flow_input_, err)) { flow_status_ = "Running..."; flow_view_ = flow_runner_.state(); }
        else flow_status_ = err;
    }
    ImGui::EndDisabled();
    ImGui::SameLine();
    ImGui::BeginDisabled(!running);
    if (ImGui::Button("Stop", ImVec2(70, 0))) flow_runner_.stop();
    ImGui::EndDisabled();

    if (!errs.empty()) ImGui::TextColored(ImVec4(0.95f, 0.45f, 0.4f, 1.0f), "%s", errs.front().c_str());
    else if (!warns.empty()) ImGui::TextColored(ImVec4(0.95f, 0.75f, 0.3f, 1.0f), "%s", warns.front().c_str());
    else ImGui::TextDisabled("%s", flow_status_.empty() ? "Ready." : flow_status_.c_str());

    if (ImGui::BeginTable("FlowOut", 3, ImGuiTableFlags_RowBg | ImGuiTableFlags_ScrollY | ImGuiTableFlags_BordersInnerV)) {
        ImGui::TableSetupColumn("Node", ImGuiTableColumnFlags_WidthFixed, 140.0f);
        ImGui::TableSetupColumn("Status", ImGuiTableColumnFlags_WidthFixed, 70.0f);
        ImGui::TableSetupColumn("Output", ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableHeadersRow();
        for (const auto& n : flow_.nodes) {
            auto it = flow_view_.nodes.find(n.id);
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(n.title.c_str());
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(it == flow_view_.nodes.end() ? "-" : it->second.status.c_str());
            ImGui::TableNextColumn();
            if (it != flow_view_.nodes.end()) {
                std::string o = it->second.output;
                if (o.size() > 240) o = o.substr(0, 240) + "...";
                for (auto& c : o) if (c == '\n') c = ' ';
                ImGui::TextUnformatted(o.c_str());
                if (ImGui::IsItemHovered() && !it->second.output.empty()) ImGui::SetTooltip("%s", it->second.output.c_str());
            }
        }
        ImGui::EndTable();
    }
    ImGui::EndChild();
}

} // namespace skyai
