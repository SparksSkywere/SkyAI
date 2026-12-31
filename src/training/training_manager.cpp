#include "training/training_manager.hpp"

#include <nlohmann/json.hpp>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <sstream>

#ifdef _WIN32
#include <windows.h>
#endif

namespace fs = std::filesystem;
using json = nlohmann::json;

namespace skyai {

std::vector<DatasetIssue> validate_example(const DatasetExample& ex, int line) {
    std::vector<DatasetIssue> issues;
    if (ex.messages.empty()) { issues.push_back({line, "messages is empty"}); return issues; }
    bool has_user = false, has_asst = false;
    for (size_t i = 0; i < ex.messages.size(); ++i) {
        const auto& m = ex.messages[i];
        if (m.role != "system" && m.role != "user" && m.role != "assistant")
            issues.push_back({line, "bad role: " + m.role});
        if (m.role == "system" && i != 0) issues.push_back({line, "system must be first"});
        if (m.content.find_first_not_of(" \t\r\n") == std::string::npos) issues.push_back({line, "empty " + m.role + " message"});
        if (m.role == "user") has_user = true;
        if (m.role == "assistant") has_asst = true;
    }
    if (!has_user) issues.push_back({line, "no user message"});
    if (!has_asst) issues.push_back({line, "no assistant message"});
    if (ex.messages.back().role != "assistant") issues.push_back({line, "last message must be assistant"});
    return issues;
}

bool load_dataset_jsonl(const std::string& path, std::vector<DatasetExample>& out, std::vector<DatasetIssue>& issues) {
    out.clear();
    issues.clear();
    std::ifstream f(path, std::ios::binary);
    if (!f) return false;
    std::string line;
    int n = 0;
    while (std::getline(f, line)) {
        n++;
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.find_first_not_of(" \t") == std::string::npos) continue;
        try {
            json j = json::parse(line);
            DatasetExample ex;
            if (!j.contains("messages") || !j["messages"].is_array()) { issues.push_back({n, "missing messages array"}); continue; }
            for (const auto& m : j["messages"]) {
                DatasetMessage dm;
                dm.role = m.value("role", "");
                dm.content = m.value("content", "");
                ex.messages.push_back(dm);
            }
            if (j.contains("tags") && j["tags"].is_array())
                for (const auto& t : j["tags"]) if (t.is_string()) ex.tags.push_back(t.get<std::string>());
            auto bad = validate_example(ex, n);
            issues.insert(issues.end(), bad.begin(), bad.end());
            out.push_back(std::move(ex));
        } catch (const std::exception& e) {
            issues.push_back({n, std::string("invalid JSON: ") + e.what()});
        }
    }
    return true;
}

bool save_dataset_jsonl(const std::string& path, const std::vector<DatasetExample>& examples, std::string& err) {
    fs::path dst(path);
    fs::path tmp = dst;
    tmp += ".tmp";
    std::ofstream o(tmp, std::ios::binary | std::ios::trunc);
    if (!o) { err = "Cannot write dataset."; return false; }
    for (const auto& ex : examples) {
        json j;
        j["messages"] = json::array();
        for (const auto& m : ex.messages) j["messages"].push_back({{"role", m.role}, {"content", m.content}});
        if (!ex.tags.empty()) j["tags"] = ex.tags;
        o << j.dump() << "\n";
    }
    o.close();
    std::error_code ec;
    fs::rename(tmp, dst, ec);
    if (ec) {
        fs::remove(dst, ec);
        fs::rename(tmp, dst, ec);
        if (ec) { err = "Cannot replace dataset."; return false; }
    }
    return true;
}

TrainingManager::TrainingManager(std::string workspace_root) : root_(std::move(workspace_root)) {}

TrainingManager::~TrainingManager() {
    stop();
    if (worker_.joinable()) worker_.join();
}

std::string TrainingManager::python_path() const {
#ifdef _WIN32
    return (fs::path(root_) / "training" / ".venv" / "Scripts" / "python.exe").string();
#else
    return (fs::path(root_) / "training" / ".venv" / "bin" / "python").string();
#endif
}

bool TrainingManager::env_ready() const {
    std::error_code ec;
    return fs::exists(python_path(), ec) && fs::exists(fs::path(root_) / "training" / ".venv" / ".skyai_ready", ec);
}

TrainStatus TrainingManager::status() const {
    std::lock_guard<std::mutex> lk(mu_);
    return st_;
}

bool TrainingManager::consume_exported() { return exported_.exchange(false); }

void TrainingManager::stop() {
    if (!busy_.load()) return;
    stop_.store(true);
    if (!cancel_file_.empty()) {
        std::ofstream f(cancel_file_, std::ios::binary);
        f << "cancel";
    }
}

#ifdef _WIN32
static std::wstring widen(const std::string& s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    std::wstring w(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), w.data(), n);
    return w;
}
static std::wstring qarg(const std::wstring& arg) {
    std::wstring out = L"\"";
    size_t bs = 0;
    for (wchar_t c : arg) {
        if (c == L'\\') bs++;
        else if (c == L'"') { out.append(bs * 2 + 1, L'\\'); out.push_back(c); bs = 0; }
        else { out.append(bs, L'\\'); out.push_back(c); bs = 0; }
    }
    out.append(bs * 2, L'\\');
    out.push_back(L'"');
    return out;
}
#endif

void TrainingManager::handle_line(const std::string& line) {
    std::lock_guard<std::mutex> lk(mu_);
    try {
        json j = json::parse(line);
        std::string ev = j.value("event", "");
        if (ev == "step") {
            st_.step = j.value("step", st_.step);
            st_.total_steps = j.value("total_steps", st_.total_steps);
            st_.epoch = j.value("epoch", 0.0f);
            if (j.contains("loss")) st_.loss.push_back(j.value("loss", 0.0f));
            st_.vram_used = j.value("vram_used_mib", st_.vram_used);
            st_.vram_total = j.value("vram_total_mib", st_.vram_total);
            st_.message = "Step " + std::to_string(st_.step) + " / " + std::to_string(st_.total_steps);
        } else if (ev == "start") {
            st_.total_steps = j.value("total_steps", 0);
            st_.message = "Training...";
        } else if (ev == "export") {
            st_.exported = j.value("path", "");
            st_.message = "Exported " + fs::path(st_.exported).filename().string();
        } else if (ev == "error") {
            st_.phase = "error";
            st_.message = j.value("message", "Training error");
        } else if (ev == "end") {
            std::string s = j.value("status", "");
            if (s == "stopped") { st_.phase = "stopped"; st_.message = "Stopped."; }
            else if (st_.phase != "error") { st_.phase = "done"; st_.message = "Finished."; }
        } else if (ev == "log") {
            st_.log.push_back(j.value("message", ""));
            st_.message = j.value("message", st_.message);
        } else if (ev == "progress") {
            st_.message = j.value("message", st_.message);
        }
        if (st_.log.size() > 400) st_.log.erase(st_.log.begin(), st_.log.begin() + 100);
        return;
    } catch (...) {}
    if (!line.empty()) {
        st_.log.push_back(line);
        if (st_.log.size() > 400) st_.log.erase(st_.log.begin());
    }
}

void TrainingManager::run_process(std::vector<std::string> argv, std::vector<std::pair<std::string, std::string>> env, std::string phase) {
    {
        std::lock_guard<std::mutex> lk(mu_);
        st_.running = true;
        st_.phase = phase;
    }
#ifdef _WIN32
    for (auto& kv : env) SetEnvironmentVariableW(widen(kv.first).c_str(), widen(kv.second).c_str());

    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;
    HANDLE rd = nullptr, wr = nullptr;
    std::string output_tail;
    int exit_code = -1;
    if (CreatePipe(&rd, &wr, &sa, 0)) {
        SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
        STARTUPINFOW si{};
        si.cb = sizeof(si);
        si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
        si.hStdOutput = wr;
        si.hStdError = wr;
        si.wShowWindow = SW_HIDE;
        std::wstring cmd;
        for (size_t i = 0; i < argv.size(); ++i) {
            if (i) cmd += L" ";
            cmd += qarg(widen(argv[i]));
        }
        std::vector<wchar_t> buf(cmd.begin(), cmd.end());
        buf.push_back(L'\0');
        PROCESS_INFORMATION pi{};
        std::wstring wd = widen(root_);
        if (CreateProcessW(nullptr, buf.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr, wd.c_str(), &si, &pi)) {
            CloseHandle(wr);
            proc_.store(reinterpret_cast<uintptr_t>(pi.hProcess));
            std::string pending;
            char rb[4096];
            bool killed = false;
            auto stop_at = std::chrono::steady_clock::time_point{};
            for (;;) {
                DWORD got = 0;
                if (!ReadFile(rd, rb, sizeof(rb), &got, nullptr) || got == 0) break;
                pending.append(rb, got);
                size_t nl;
                while ((nl = pending.find('\n')) != std::string::npos) {
                    std::string line = pending.substr(0, nl);
                    pending.erase(0, nl + 1);
                    if (!line.empty() && line.back() == '\r') line.pop_back();
                    handle_line(line);
                }
                if (stop_.load() && !killed && phase == "setup") {
                    TerminateProcess(pi.hProcess, 130);
                    killed = true;
                }
                if (stop_.load() && phase != "setup" && stop_at.time_since_epoch().count() == 0)
                    stop_at = std::chrono::steady_clock::now();
                if (stop_at.time_since_epoch().count() != 0 && !killed &&
                    std::chrono::steady_clock::now() - stop_at > std::chrono::seconds(90)) {
                    TerminateProcess(pi.hProcess, 130);
                    killed = true;
                }
            }
            if (!pending.empty()) handle_line(pending);
            WaitForSingleObject(pi.hProcess, INFINITE);
            DWORD code = 0;
            GetExitCodeProcess(pi.hProcess, &code);
            exit_code = (int)code;
            proc_.store(0);
            CloseHandle(pi.hProcess);
            CloseHandle(pi.hThread);
        } else {
            CloseHandle(wr);
        }
        CloseHandle(rd);
    }
#else
    (void)argv; (void)env;
    int exit_code = -1;
#endif
    {
        std::lock_guard<std::mutex> lk(mu_);
        st_.running = false;
        if (stop_.load() && st_.phase != "error") { st_.phase = "stopped"; st_.message = "Stopped."; }
        else if (exit_code != 0 && st_.phase != "error") {
            st_.phase = "error";
            if (st_.message.empty() || st_.message == "Training..." || st_.message == "Working...")
                st_.message = "Process failed (exit " + std::to_string(exit_code) + "). See log.";
        } else if (st_.phase != "error" && st_.phase != "stopped") {
            st_.phase = "done";
            if (phase == "setup") st_.message = "Environment ready.";
            if (phase == "weights") st_.message = "Weights downloaded.";
        }
        if (!st_.exported.empty()) exported_.store(true);
    }
    busy_.store(false);
}

static std::vector<std::pair<std::string, std::string>> offline_env(const std::string& root, bool offline) {
    fs::path cache = fs::path(root) / "training" / "cache";
    std::vector<std::pair<std::string, std::string>> e = {
        {"HF_HOME", (cache / "hf").string()},
        {"HUGGINGFACE_HUB_CACHE", (cache / "hf" / "hub").string()},
        {"TRANSFORMERS_CACHE", (cache / "hf" / "transformers").string()},
        {"PIP_CACHE_DIR", (cache / "pip").string()},
        {"TORCH_HOME", (cache / "torch").string()},
        {"TMP", (cache / "tmp").string()},
        {"TEMP", (cache / "tmp").string()},
        {"WANDB_DISABLED", "true"},
        {"WANDB_MODE", "disabled"},
        {"DO_NOT_TRACK", "1"},
        {"HF_HUB_DISABLE_TELEMETRY", "1"},
        {"PYTHONUNBUFFERED", "1"},
        {"USE_HUB_KERNELS", "NO"},
    };
    if (offline) {
        e.push_back({"HF_HUB_OFFLINE", "1"});
        e.push_back({"TRANSFORMERS_OFFLINE", "1"});
        e.push_back({"HF_DATASETS_OFFLINE", "1"});
    }
    std::error_code ec;
    fs::create_directories(cache / "tmp", ec);
    return e;
}

bool TrainingManager::start_setup(std::string& err) {
    if (busy_.load()) { err = "Busy."; return false; }
    fs::path script = fs::path(root_) / "training" / "sidecar" / "setup_env.py";
    if (!fs::exists(script)) { err = "Missing training/sidecar/setup_env.py"; return false; }
    if (worker_.joinable()) worker_.join();
    stop_.store(false);
    busy_.store(true);
    { std::lock_guard<std::mutex> lk(mu_); st_ = TrainStatus{}; st_.message = "Setting up environment..."; }
#ifdef _WIN32
    std::string py = "python";
    if (fs::exists("C:\\Program Files\\Python314\\python.exe")) py = "C:\\Program Files\\Python314\\python.exe";
#else
    std::string py = "python3";
#endif
    std::vector<std::string> argv = {py, "-u", script.string(), "--root", root_};
    auto env = offline_env(root_, false);
    worker_ = std::thread([this, argv, env]() { run_process(argv, env, "setup"); });
    return true;
}

bool TrainingManager::start_weights_download(const std::string& repo_or_url, std::string& err) {
    if (busy_.load()) { err = "Busy."; return false; }
    if (!env_ready()) { err = "Set up the training environment first."; return false; }
    fs::path script = fs::path(root_) / "scripts" / "model_download.py";
    if (!fs::exists(script)) { err = "Missing scripts/model_download.py"; return false; }
    if (worker_.joinable()) worker_.join();
    stop_.store(false);
    busy_.store(true);
    { std::lock_guard<std::mutex> lk(mu_); st_ = TrainStatus{}; st_.message = "Downloading weights..."; }
    std::vector<std::string> argv = {python_path(), "-u", script.string(), "weights", repo_or_url, "--root", root_};
    auto env = offline_env(root_, false);
    worker_ = std::thread([this, argv, env]() { run_process(argv, env, "weights"); });
    return true;
}

bool TrainingManager::start_training(const TrainConfig& cfg, std::string& err) {
    if (busy_.load()) { err = "Busy."; return false; }
    if (!env_ready()) { err = "Set up the training environment first."; return false; }
    if (cfg.weights_dir.empty() || !fs::exists(fs::path(cfg.weights_dir) / "config.json")) { err = "Pick a local weights folder with config.json."; return false; }
    fs::path ds = fs::path(root_) / "training" / "datasets" / cfg.dataset;
    if (cfg.dataset.empty() || !fs::exists(ds)) { err = "Pick a dataset."; return false; }
    fs::path script = fs::path(root_) / "training" / "sidecar" / "train_role.py";
    if (!fs::exists(script)) { err = "Missing training/sidecar/train_role.py"; return false; }

    fs::path cfg_dir = fs::path(root_) / "training" / "configs";
    std::error_code ec;
    fs::create_directories(cfg_dir, ec);
    json j = {
        {"weights_dir", cfg.weights_dir},
        {"dataset", ds.string()},
        {"output_name", cfg.output_name.empty() ? "lora" : cfg.output_name},
        {"rank", cfg.rank}, {"alpha", cfg.alpha}, {"dropout", cfg.dropout},
        {"lr", cfg.lr}, {"epochs", cfg.epochs}, {"max_steps", cfg.max_steps},
        {"seq_len", cfg.seq_len}, {"batch", cfg.batch}, {"grad_accum", cfg.grad_accum},
        {"qlora", cfg.qlora}, {"seed", cfg.seed},
        {"root", root_}
    };
    fs::path cfg_path = cfg_dir / "last_run.json";
    { std::ofstream o(cfg_path, std::ios::binary); o << j.dump(2); }

    cancel_file_ = (fs::path(root_) / "training" / "output" / "cancel.flag").string();
    fs::remove(cancel_file_, ec);

    if (worker_.joinable()) worker_.join();
    stop_.store(false);
    busy_.store(true);
    { std::lock_guard<std::mutex> lk(mu_); st_ = TrainStatus{}; st_.message = "Starting training..."; }
    std::vector<std::string> argv = {python_path(), "-u", script.string(), "--config", cfg_path.string(), "--cancel-file", cancel_file_};
    auto env = offline_env(root_, true);
    worker_ = std::thread([this, argv, env]() { run_process(argv, env, "train"); });
    return true;
}

} // namespace skyai
