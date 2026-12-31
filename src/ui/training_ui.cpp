#include "ui/app_ui.hpp"
#include "training/training_manager.hpp"

#include "imgui.h"

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <fstream>

#ifdef _WIN32
#include <windows.h>
#include <shlobj.h>
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "ole32.lib")
#endif

namespace fs = std::filesystem;

namespace skyai {

void AppUI::refresh_datasets() {
    ds_files_.clear();
    std::error_code ec;
    fs::path dir = fs::path(workspace_root_) / "training" / "datasets";
    fs::create_directories(dir, ec);
    for (const auto& e : fs::directory_iterator(dir, ec)) {
        if (e.is_regular_file(ec) && e.path().extension() == ".jsonl") ds_files_.push_back(e.path().filename().string());
    }
    std::sort(ds_files_.begin(), ds_files_.end());
}

bool AppUI::load_dataset(const std::string& name) {
    ds_examples_.clear();
    ds_selected_ = -1;
    std::vector<DatasetIssue> issues;
    fs::path p = fs::path(workspace_root_) / "training" / "datasets" / name;
    if (!load_dataset_jsonl(p.string(), ds_examples_, issues)) {
        ds_status_ = "Cannot read " + name;
        return false;
    }
    ds_file_ = name;
    ds_status_ = issues.empty() ? (std::to_string(ds_examples_.size()) + " examples, valid.")
                                : (std::to_string(issues.size()) + " issue(s). First: line " + std::to_string(issues.front().line) + " " + issues.front().message);
    return true;
}

bool AppUI::save_dataset() {
    if (ds_file_.empty()) { ds_status_ = "No dataset selected."; return false; }
    std::string err;
    if (!save_dataset_jsonl((fs::path(workspace_root_) / "training" / "datasets" / ds_file_).string(), ds_examples_, err)) {
        ds_status_ = err;
        return false;
    }
    ds_status_ = "Saved " + ds_file_;
    return true;
}

static std::string pick_folder() {
#ifdef _WIN32
    std::string result;
    BROWSEINFOW bi{};
    bi.lpszTitle = L"Select Hugging Face weights folder";
    bi.ulFlags = BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE;
    PIDLIST_ABSOLUTE pidl = SHBrowseForFolderW(&bi);
    if (pidl) {
        wchar_t path[MAX_PATH];
        if (SHGetPathFromIDListW(pidl, path)) {
            int n = WideCharToMultiByte(CP_UTF8, 0, path, -1, nullptr, 0, nullptr, nullptr);
            result.resize(n ? n - 1 : 0);
            if (n) WideCharToMultiByte(CP_UTF8, 0, path, -1, result.data(), n, nullptr, nullptr);
        }
        CoTaskMemFree(pidl);
    }
    return result;
#else
    return {};
#endif
}

static void apply_preset(TrainConfig& c, int preset) {
    c.batch = 1;
    c.dropout = 0.05f;
    c.lr = 2e-4f;
    c.seed = 42;
    if (preset == 0) { // 8 GB QLoRA
        c.qlora = true; c.rank = 16; c.alpha = 32; c.seq_len = 512; c.grad_accum = 8; c.epochs = 1;
    } else if (preset == 1) { // 8 GB QLoRA, longer context
        c.qlora = true; c.rank = 8; c.alpha = 16; c.seq_len = 1024; c.grad_accum = 8; c.epochs = 1;
    } else { // FP16 LoRA, small models
        c.qlora = false; c.rank = 8; c.alpha = 16; c.seq_len = 512; c.grad_accum = 4; c.epochs = 1;
    }
}

void AppUI::render_training_subtab() {
    static bool once = false;
    if (!once) {
        once = true;
        refresh_datasets();
        apply_preset(train_cfg_, 0);
        if (train_cfg_.output_name.empty()) train_cfg_.output_name = "my_lora";
    }
    if (trainer_.consume_exported()) rescan_models();

    TrainStatus st = trainer_.status();
    const bool busy = trainer_.busy();

    ImGui::TextColored(ImVec4(0.35f, 0.85f, 1.0f, 1.0f), "Training");
    ImGui::SameLine();
    ImGui::TextDisabled("%s", trainer_.env_ready() ? "Environment ready" : "Environment not set up");
    ImGui::SameLine();
    ImGui::BeginDisabled(busy);
    if (ImGui::Button(trainer_.env_ready() ? "Repair env" : "Set up env")) {
        std::string err;
        if (!trainer_.start_setup(err)) train_status_ = err;
        else train_status_ = "Setting up environment...";
    }
    ImGui::EndDisabled();

    float half = (ImGui::GetContentRegionAvail().x - 8.0f) * 0.48f;
    ImGui::BeginChild("DatasetPane", ImVec2(half, 0), ImGuiChildFlags_Borders);

    ImGui::TextUnformatted("Dataset");
    ImGui::SetNextItemWidth(180.0f);
    if (ImGui::BeginCombo("##dslist", ds_file_.empty() ? "(none)" : ds_file_.c_str())) {
        refresh_datasets();
        for (const auto& f : ds_files_) if (ImGui::Selectable(f.c_str(), f == ds_file_)) load_dataset(f);
        ImGui::EndCombo();
    }
    ImGui::SameLine();
    ImGui::SetNextItemWidth(110.0f);
    ImGui::InputTextWithHint("##newds", "new name", ds_new_name_, sizeof(ds_new_name_));
    ImGui::SameLine();
    if (ImGui::Button("Create")) {
        std::string name = ds_new_name_;
        for (auto& c : name) if (!std::isalnum((unsigned char)c) && c != '-' && c != '_') c = '_';
        if (!name.empty()) {
            if (name.size() < 6 || name.substr(name.size() - 6) != ".jsonl") name += ".jsonl";
            ds_file_ = name;
            ds_examples_.clear();
            ds_selected_ = -1;
            save_dataset();
            refresh_datasets();
            ds_new_name_[0] = 0;
        }
    }

    if (ImGui::Button("Add example")) {
        DatasetExample ex;
        ex.messages.push_back({"user", ""});
        ex.messages.push_back({"assistant", ""});
        ds_examples_.push_back(ex);
        ds_selected_ = (int)ds_examples_.size() - 1;
    }
    ImGui::SameLine();
    if (ImGui::Button("From chat")) {
        // Pair each user message with the following assistant reply.
        int added = 0;
        const auto& msgs = active_chat_.messages;
        for (size_t i = 0; i + 1 < msgs.size(); ++i) {
            if (msgs[i].role == "user" && msgs[i + 1].role == "assistant" &&
                !msgs[i + 1].content.empty() && msgs[i + 1].content.rfind("[Flow]", 0) != 0) {
                DatasetExample ex;
                ex.messages.push_back({"user", msgs[i].content});
                ex.messages.push_back({"assistant", msgs[i + 1].content});
                ds_examples_.push_back(std::move(ex));
                added++;
            }
        }
        ds_status_ = added ? ("Added " + std::to_string(added) + " from current chat.") : "No user/assistant pairs in current chat.";
    }
    ImGui::SameLine();
    ImGui::BeginDisabled(ds_selected_ < 0 || ds_selected_ >= (int)ds_examples_.size());
    if (ImGui::Button("Delete")) {
        ds_examples_.erase(ds_examples_.begin() + ds_selected_);
        ds_selected_ = -1;
    }
    ImGui::EndDisabled();
    ImGui::SameLine();
    if (ImGui::Button("Save##ds")) save_dataset();

    ImGui::TextDisabled("%s", ds_status_.c_str());

    float list_h = 120.0f;
    if (ImGui::BeginTable("DsRows", 2, ImGuiTableFlags_RowBg | ImGuiTableFlags_ScrollY | ImGuiTableFlags_BordersInnerV, ImVec2(0, list_h))) {
        ImGui::TableSetupColumn("#", ImGuiTableColumnFlags_WidthFixed, 32.0f);
        ImGui::TableSetupColumn("User", ImGuiTableColumnFlags_WidthStretch);
        for (int i = 0; i < (int)ds_examples_.size(); ++i) {
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            char lbl[32];
            std::snprintf(lbl, sizeof(lbl), "%d", i + 1);
            if (ImGui::Selectable(lbl, ds_selected_ == i, ImGuiSelectableFlags_SpanAllColumns)) ds_selected_ = i;
            ImGui::TableNextColumn();
            std::string u;
            for (const auto& m : ds_examples_[i].messages) if (m.role == "user") { u = m.content; break; }
            if (u.size() > 90) u = u.substr(0, 90) + "...";
            for (auto& c : u) if (c == '\n') c = ' ';
            auto issues = validate_example(ds_examples_[i], i + 1);
            if (!issues.empty()) ImGui::TextColored(ImVec4(0.95f, 0.5f, 0.4f, 1.0f), "%s", u.empty() ? "(empty)" : u.c_str());
            else ImGui::TextUnformatted(u.c_str());
        }
        ImGui::EndTable();
    }

    if (ds_selected_ >= 0 && ds_selected_ < (int)ds_examples_.size()) {
        auto& ex = ds_examples_[ds_selected_];
        for (size_t m = 0; m < ex.messages.size(); ++m) {
            ImGui::PushID((int)m);
            const char* roles[] = {"system", "user", "assistant"};
            int ri = ex.messages[m].role == "system" ? 0 : ex.messages[m].role == "assistant" ? 2 : 1;
            ImGui::SetNextItemWidth(110.0f);
            if (ImGui::Combo("##role", &ri, roles, 3)) ex.messages[m].role = roles[ri];
            ImGui::SameLine();
            if (ImGui::SmallButton("Remove")) {
                ex.messages.erase(ex.messages.begin() + m);
                ImGui::PopID();
                break;
            }
            char buf[8192];
            std::snprintf(buf, sizeof(buf), "%s", ex.messages[m].content.c_str());
            if (ImGui::InputTextMultiline("##content", buf, sizeof(buf), ImVec2(-1, 60))) ex.messages[m].content = buf;
            ImGui::PopID();
        }
        if (ImGui::SmallButton("Add message")) ex.messages.push_back({"assistant", ""});
        auto issues = validate_example(ex, ds_selected_ + 1);
        for (const auto& is : issues) ImGui::TextColored(ImVec4(0.95f, 0.5f, 0.4f, 1.0f), "%s", is.message.c_str());
    }
    ImGui::EndChild();

    ImGui::SameLine();
    ImGui::BeginChild("TrainPane", ImVec2(0, 0), ImGuiChildFlags_Borders);
    ImGui::TextUnformatted("Base weights (HF folder)");
    ImGui::SetNextItemWidth(std::max(120.0f, ImGui::GetContentRegionAvail().x - 80.0f));
    ImGui::InputText("##weights", train_weights_, sizeof(train_weights_));
    ImGui::SameLine();
    if (ImGui::Button("Browse")) {
        std::string p = pick_folder();
        if (!p.empty()) std::snprintf(train_weights_, sizeof(train_weights_), "%s", p.c_str());
    }
    // Local downloaded weights
    {
        std::error_code ec;
        fs::path wdir = fs::path(workspace_root_) / "training" / "weights";
        if (fs::exists(wdir, ec)) {
            ImGui::SetNextItemWidth(220.0f);
            if (ImGui::BeginCombo("##localweights", "Local weights")) {
                for (const auto& e : fs::directory_iterator(wdir, ec)) {
                    if (e.is_directory(ec) && fs::exists(e.path() / "config.json", ec)) {
                        std::string name = e.path().filename().string();
                        if (ImGui::Selectable(name.c_str())) std::snprintf(train_weights_, sizeof(train_weights_), "%s", e.path().string().c_str());
                    }
                }
                ImGui::EndCombo();
            }
        }
    }
    ImGui::SetNextItemWidth(std::max(120.0f, ImGui::GetContentRegionAvail().x - 100.0f));
    ImGui::InputTextWithHint("##wurl", "Qwen/Qwen3-0.6B", train_url_, sizeof(train_url_));
    ImGui::SameLine();
    ImGui::BeginDisabled(busy || !trainer_.env_ready());
    if (ImGui::Button("Download")) {
        std::string err;
        if (!trainer_.start_weights_download(train_url_, err)) train_status_ = err;
    }
    ImGui::EndDisabled();

    ImGui::Separator();
    ImGui::TextUnformatted("Dataset");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(180.0f);
    const char* dsprev = (train_ds_idx_ >= 0 && train_ds_idx_ < (int)ds_files_.size()) ? ds_files_[train_ds_idx_].c_str() : "(none)";
    if (ImGui::BeginCombo("##trainds", dsprev)) {
        refresh_datasets();
        for (int i = 0; i < (int)ds_files_.size(); ++i) if (ImGui::Selectable(ds_files_[i].c_str(), train_ds_idx_ == i)) train_ds_idx_ = i;
        ImGui::EndCombo();
    }

    const char* presets[] = {"8 GB QLoRA", "8 GB QLoRA long", "FP16 LoRA (small)"};
    ImGui::SetNextItemWidth(180.0f);
    if (ImGui::Combo("Preset", &train_preset_, presets, 3)) apply_preset(train_cfg_, train_preset_);
    ImGui::SetNextItemWidth(120.0f);
    ImGui::InputInt("Rank", &train_cfg_.rank);
    ImGui::SameLine();
    ImGui::SetNextItemWidth(120.0f);
    ImGui::InputInt("Alpha", &train_cfg_.alpha);
    ImGui::SetNextItemWidth(120.0f);
    ImGui::InputInt("Epochs", &train_cfg_.epochs);
    ImGui::SameLine();
    ImGui::SetNextItemWidth(120.0f);
    ImGui::InputInt("Max steps", &train_cfg_.max_steps);
    ImGui::SetNextItemWidth(120.0f);
    ImGui::InputInt("Seq len", &train_cfg_.seq_len);
    ImGui::SameLine();
    ImGui::SetNextItemWidth(120.0f);
    ImGui::InputFloat("LR", &train_cfg_.lr, 0.0f, 0.0f, "%.5f");
    char oname[96];
    std::snprintf(oname, sizeof(oname), "%s", train_cfg_.output_name.c_str());
    ImGui::SetNextItemWidth(180.0f);
    if (ImGui::InputText("LoRA name", oname, sizeof(oname))) train_cfg_.output_name = oname;
    train_cfg_.rank = std::clamp(train_cfg_.rank, 1, 128);
    train_cfg_.alpha = std::clamp(train_cfg_.alpha, 1, 256);
    train_cfg_.epochs = std::clamp(train_cfg_.epochs, 1, 50);
    train_cfg_.max_steps = std::clamp(train_cfg_.max_steps, 0, 100000);
    train_cfg_.seq_len = std::clamp(train_cfg_.seq_len, 64, 4096);

    ImGui::BeginDisabled(busy || flow_runner_.running());
    if (ImGui::Button("Start", ImVec2(80, 0))) {
        if (engine_.loaded_model_count() > 0 && !train_confirm_unload_) {
            train_confirm_unload_ = true;
            train_status_ = "Models are loaded. Unload them and start?";
        } else {
            train_confirm_unload_ = false;
            if (engine_.loaded_model_count() > 0) engine_.request_unload_all_models();
            train_cfg_.weights_dir = train_weights_;
            train_cfg_.dataset = (train_ds_idx_ >= 0 && train_ds_idx_ < (int)ds_files_.size()) ? ds_files_[train_ds_idx_] : "";
            std::string err;
            if (!trainer_.start_training(train_cfg_, err)) train_status_ = err;
            else train_status_.clear();
        }
    }
    ImGui::EndDisabled();
    if (train_confirm_unload_) {
        ImGui::SameLine();
        if (ImGui::Button("Unload and start")) {
            train_confirm_unload_ = false;
            engine_.request_unload_all_models();
            train_cfg_.weights_dir = train_weights_;
            train_cfg_.dataset = (train_ds_idx_ >= 0 && train_ds_idx_ < (int)ds_files_.size()) ? ds_files_[train_ds_idx_] : "";
            std::string err;
            if (!trainer_.start_training(train_cfg_, err)) train_status_ = err;
        }
        ImGui::SameLine();
        if (ImGui::Button("Cancel")) train_confirm_unload_ = false;
    }
    ImGui::SameLine();
    ImGui::BeginDisabled(!busy);
    if (ImGui::Button("Stop", ImVec2(80, 0))) trainer_.stop();
    ImGui::EndDisabled();

    std::string msg = !train_status_.empty() && !busy ? train_status_ : st.message;
    ImGui::TextWrapped("%s", msg.c_str());
    if (st.total_steps > 0) {
        float frac = (float)st.step / (float)st.total_steps;
        char pb[64];
        std::snprintf(pb, sizeof(pb), "%d / %d", st.step, st.total_steps);
        ImGui::ProgressBar(frac, ImVec2(-1, 0), pb);
    }
    if (st.vram_total > 0) ImGui::Text("VRAM %.0f / %.0f MiB", st.vram_used, st.vram_total);
    if (!st.loss.empty()) {
        float mx = *std::max_element(st.loss.begin(), st.loss.end());
        ImGui::PlotLines("##loss", st.loss.data(), (int)st.loss.size(), 0, "Loss", 0.0f, mx * 1.1f + 0.01f, ImVec2(-1, 90));
    }
    if (!st.exported.empty()) ImGui::TextWrapped("Exported: %s", fs::path(st.exported).filename().string().c_str());
    if (!st.log.empty() && ImGui::TreeNode("Log")) {
        ImGui::BeginChild("TrainLog", ImVec2(0, 100), ImGuiChildFlags_Borders);
        for (const auto& l : st.log) ImGui::TextUnformatted(l.c_str());
        ImGui::EndChild();
        ImGui::TreePop();
    }
    ImGui::EndChild();
}

} // namespace skyai
