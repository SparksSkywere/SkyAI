#include "models/model_download.hpp"

#include "security/gguf_inspector.hpp"
#include "storage/bot_store.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#else
#include <fcntl.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace fs = std::filesystem;
using json = nlohmann::json;

namespace skyai {

namespace {

std::string trim(const std::string& s) {
    size_t a = 0, b = s.size();
    while (a < b && (static_cast<unsigned char>(s[a]) <= ' ' || s[a] == '"' || s[a] == '\'')) ++a;
    while (b > a && (static_cast<unsigned char>(s[b - 1]) <= ' ' || s[b - 1] == '"' || s[b - 1] == '\'')) --b;
    return s.substr(a, b - a);
}

std::string lower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

int hexval(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

std::string pct_decode(const std::string& s) {
    std::string out;
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '%' && i + 2 < s.size() && hexval(s[i + 1]) >= 0 && hexval(s[i + 2]) >= 0) {
            out.push_back(static_cast<char>(hexval(s[i + 1]) * 16 + hexval(s[i + 2])));
            i += 2;
        } else {
            out.push_back(s[i]);
        }
    }
    return out;
}

bool parse_ipv4(const std::string& h, unsigned& a, unsigned& b) {
    unsigned p[4];
    char tail = 0;
    if (std::sscanf(h.c_str(), "%u.%u.%u.%u%c", &p[0], &p[1], &p[2], &p[3], &tail) != 4) return false;
    for (unsigned v : p) if (v > 255) return false;
    a = p[0];
    b = p[1];
    return true;
}

bool host_is_local_or_private(const std::string& host_in) {
    std::string h = lower(host_in);
    if (!h.empty() && h.back() == '.') h.pop_back();
    if (h.empty()) return true;
    auto ends = [&](const char* suf) {
        std::string s(suf);
        return h.size() >= s.size() && h.compare(h.size() - s.size(), s.size(), s) == 0;
    };
    if (h == "localhost" || ends(".localhost") || ends(".local") || ends(".internal") || ends(".lan")) return true;
    if (h.front() == '[') {
        // IPv6 literal: allow only global unicast 2000::/3 roughly; block loopback, ULA, link-local, mapped.
        std::string ip = h.substr(1, h.size() >= 2 && h.back() == ']' ? h.size() - 2 : std::string::npos);
        if (ip == "::1" || ip == "::") return true;
        if (ip.rfind("fc", 0) == 0 || ip.rfind("fd", 0) == 0 || ip.rfind("fe8", 0) == 0 ||
            ip.rfind("fe9", 0) == 0 || ip.rfind("fea", 0) == 0 || ip.rfind("feb", 0) == 0 ||
            ip.rfind("::ffff:", 0) == 0 || ip.rfind("ff", 0) == 0) return true;
        return false;
    }
    unsigned a = 0, b = 0;
    if (parse_ipv4(h, a, b)) {
        if (a == 0 || a == 10 || a == 127 || a >= 224) return true;
        if (a == 192 && b == 168) return true;
        if (a == 172 && b >= 16 && b <= 31) return true;
        if (a == 169 && b == 254) return true;
        if (a == 100 && b >= 64 && b <= 127) return true;
        if (a == 192 && b == 0) return true;
        if (a == 198 && (b == 18 || b == 19)) return true;
    }
    // Bare numeric hostnames / no dot (intranet names)
    if (h.find('.') == std::string::npos) return true;
    return false;
}

} // namespace

std::string sanitize_model_filename(const std::string& name_in) {
    std::string name = pct_decode(name_in);
    std::replace(name.begin(), name.end(), '\\', '/');
    auto slash = name.find_last_of('/');
    if (slash != std::string::npos) name = name.substr(slash + 1);
    if (name.size() >= 2 && std::isalpha(static_cast<unsigned char>(name[0])) && name[1] == ':') name = name.substr(2);
    {
        std::string ln = lower(name);
        auto ads = ln.find(".gguf:");
        if (ads != std::string::npos) name = name.substr(0, ads + 5);
    }
    std::string out;
    for (unsigned char ch : name) {
        if (ch < 32 || ch == '<' || ch == '>' || ch == ':' || ch == '"' || ch == '/' || ch == '\\' ||
            ch == '|' || ch == '?' || ch == '*') {
            out.push_back('_');
        } else {
            out.push_back(static_cast<char>(ch));
        }
    }
    auto strip = [](std::string s) {
        while (!s.empty() && (s.front() == ' ' || s.front() == '.')) s.erase(s.begin());
        while (!s.empty() && (s.back() == ' ' || s.back() == '.')) s.pop_back();
        return s;
    };
    out = strip(out);
    std::string collapsed;
    for (char c : out) {
        if (c == '_' && !collapsed.empty() && collapsed.back() == '_') continue;
        collapsed.push_back(c);
    }
    out = collapsed;
    if (out.size() < 6) return {};
    std::string ext = lower(out.substr(out.size() - 5));
    if (ext != ".gguf") return {};
    std::string stem = strip(out.substr(0, out.size() - 5));
    if (stem.empty()) return {};
    std::string us = stem;
    std::transform(us.begin(), us.end(), us.begin(), [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
    static const char* reserved[] = {"CON", "PRN", "AUX", "NUL", "COM1", "COM2", "COM3", "COM4", "COM5",
                                     "COM6", "COM7", "COM8", "COM9", "LPT1", "LPT2", "LPT3", "LPT4",
                                     "LPT5", "LPT6", "LPT7", "LPT8", "LPT9"};
    for (const char* r : reserved) {
        if (us == r) { stem = "_" + stem; break; }
    }
    if (stem.size() > 150) stem = stem.substr(0, 150);
    return stem + ".gguf";
}

std::string model_kind_folder(const std::string& kind) {
    if (kind == "loras" || kind == "embeddings") return kind;
    return "base";
}

ModelUrlInfo parse_model_url(const std::string& input) {
    ModelUrlInfo r;
    std::string url = trim(input);
    if (url.empty()) { r.error = "Paste a URL first."; return r; }
    if (url.rfind("hf://", 0) == 0) url = "https://huggingface.co/" + url.substr(5);

    auto scheme_end = url.find("://");
    if (scheme_end == std::string::npos) { r.error = "Not a valid URL (expected https://...)."; return r; }
    std::string scheme = lower(url.substr(0, scheme_end));
    if (scheme != "https") { r.error = "Only https:// URLs are allowed."; return r; }

    std::string rest = url.substr(scheme_end + 3);
    size_t auth_end = rest.find_first_of("/?#");
    std::string authority = auth_end == std::string::npos ? rest : rest.substr(0, auth_end);
    std::string tail = auth_end == std::string::npos ? "" : rest.substr(auth_end);
    if (authority.find('@') != std::string::npos) { r.error = "URLs with embedded credentials are not allowed."; return r; }

    std::string host = authority;
    std::string port;
    if (!host.empty() && host.front() == '[') {
        auto rb = host.find(']');
        if (rb == std::string::npos) { r.error = "Malformed IPv6 host."; return r; }
        port = host.substr(rb + 1);
        host = host.substr(0, rb + 1);
    } else {
        auto colon = host.find(':');
        if (colon != std::string::npos) { port = host.substr(colon); host = host.substr(0, colon); }
    }
    if (!port.empty() && port != ":443") { r.error = "Only the standard HTTPS port (443) is allowed."; return r; }
    if (host_is_local_or_private(host)) { r.error = "Local, private or LAN addresses are blocked."; return r; }

    std::string path = tail, query;
    auto hash = path.find('#');
    if (hash != std::string::npos) path = path.substr(0, hash);
    auto q = path.find('?');
    if (q != std::string::npos) { query = path.substr(q); path = path.substr(0, q); }

    std::string lhost = lower(host);
    bool hf = (lhost == "huggingface.co" || lhost == "www.huggingface.co" || lhost == "hf.co" || lhost == "www.hf.co");
    if (hf) {
        host = "huggingface.co";
        // /<org>/<repo>/blob/<rev>/<file> -> /<org>/<repo>/resolve/<rev>/<file>
        if (!path.empty() && path[0] == '/') {
            std::vector<size_t> slashes;
            for (size_t i = 0; i < path.size(); ++i) if (path[i] == '/') slashes.push_back(i);
            if (slashes.size() >= 4) {
                size_t s3 = slashes[2];
                size_t seg_end = slashes[3];
                std::string seg = path.substr(s3 + 1, seg_end - s3 - 1);
                if (seg == "blob") path.replace(s3 + 1, 4, "resolve");
            }
        }
    }

    r.url = "https://" + host + path + query;
    r.log_url = "https://" + lhost + path;
    if (hf) r.log_url = "https://huggingface.co" + path;

    std::string last = path;
    auto ls = last.find_last_of('/');
    if (ls != std::string::npos) last = last.substr(ls + 1);
    r.filename = sanitize_model_filename(last);
    if (r.filename.empty() && !hf) {
        // Other hosts may serve the name via Content-Disposition; helper decides later.
    }
    if (hf && r.filename.empty()) {
        r.error = "That Hugging Face link does not point at a .gguf file.";
        return r;
    }
    r.ok = true;
    return r;
}

// ---------------------------------------------------------------------------
// Audit log (query strings / fragments stripped so tokens never hit disk logs)
// ---------------------------------------------------------------------------
static void audit(const std::string& root, const std::string& target, const std::string& decision) {
    if (root.empty()) return;
    std::error_code ec;
    fs::path dir = fs::path(root) / "logs";
    fs::create_directories(dir, ec);
    std::ofstream f(dir / "web_audit.jsonl", std::ios::binary | std::ios::app);
    if (!f) return;
    json e = {
        {"timestamp", BotStore::now_iso8601_utc()},
        {"bot_id", "user"},
        {"tool", "model_download"},
        {"target", target},
        {"decision", decision}
    };
    f << e.dump() << "\n";
}

// ---------------------------------------------------------------------------
// Process helpers
// ---------------------------------------------------------------------------
#ifdef _WIN32
static std::wstring to_wide(const std::string& s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring w(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
    return w;
}

static std::wstring quote_arg(const std::wstring& arg) {
    std::wstring out = L"\"";
    size_t bs = 0;
    for (wchar_t c : arg) {
        if (c == L'\\') { bs++; }
        else if (c == L'"') { out.append(bs * 2 + 1, L'\\'); out.push_back(c); bs = 0; }
        else { out.append(bs, L'\\'); out.push_back(c); bs = 0; }
    }
    out.append(bs * 2, L'\\');
    out.push_back(L'"');
    return out;
}
#endif

ModelDownloader::ModelDownloader(std::string workspace_root) : workspace_root_(std::move(workspace_root)) {}

ModelDownloader::~ModelDownloader() {
    cancel();
    if (worker_.joinable()) worker_.join();
}

DownloadStatus ModelDownloader::status() const {
    std::lock_guard<std::mutex> lk(mu_);
    return status_;
}

bool ModelDownloader::busy() const { return running_.load(); }

bool ModelDownloader::consume_completed() { return completed_.exchange(false); }

void ModelDownloader::set_status(DownloadState st, const std::string& msg) {
    std::lock_guard<std::mutex> lk(mu_);
    status_.state = st;
    status_.message = msg;
}

void ModelDownloader::cancel() {
    if (!running_.load()) return;
    cancel_.store(true);
#ifdef _WIN32
    uintptr_t h = proc_handle_.load();
    if (h) TerminateProcess(reinterpret_cast<HANDLE>(h), 130);
#else
    uintptr_t h = proc_handle_.load();
    if (h) kill(static_cast<pid_t>(h), SIGKILL);
#endif
}

bool ModelDownloader::start(const std::string& url, const std::string& kind, bool user_initiated) {
    if (!user_initiated) return false;  // bots can never trigger downloads
    if (running_.load()) return false;
    ModelUrlInfo info = parse_model_url(url);
    if (!info.ok) {
        std::lock_guard<std::mutex> lk(mu_);
        status_ = DownloadStatus{};
        status_.state = DownloadState::Failed;
        status_.message = info.error;
        audit(workspace_root_, info.log_url.empty() ? "(invalid url)" : info.log_url, "blocked");
        return false;
    }
    if (worker_.joinable()) worker_.join();
    cancel_.store(false);
    {
        std::lock_guard<std::mutex> lk(mu_);
        status_ = DownloadStatus{};
        status_.state = DownloadState::Running;
        status_.message = "Starting...";
        status_.kind = model_kind_folder(kind);
        status_.filename = info.filename;
    }
    running_.store(true);
    audit(workspace_root_, info.log_url, "user_started:" + model_kind_folder(kind));
    worker_ = std::thread(&ModelDownloader::worker, this, info, model_kind_folder(kind));
    return true;
}

void ModelDownloader::worker(ModelUrlInfo info, std::string kind) {
    std::error_code ec;
    fs::path dest_dir = fs::path(workspace_root_) / "models" / kind;
    fs::create_directories(dest_dir, ec);
    fs::path helper = fs::path(workspace_root_) / "scripts" / "model_download.py";

    auto finish = [&](DownloadState st, const std::string& msg, const std::string& decision) {
        {
            std::lock_guard<std::mutex> lk(mu_);
            status_.state = st;
            status_.message = msg;
        }
        audit(workspace_root_, info.log_url, decision);
        running_.store(false);
    };

    if (!fs::exists(helper, ec)) {
        finish(DownloadState::Failed, "Missing scripts/model_download.py", "failed");
        return;
    }

    // Partial path: unique per attempt, inside the destination folder (same volume for atomic move).
    std::string base_name = info.filename.empty() ? "download.gguf" : info.filename;
    fs::path partial = dest_dir / (base_name + ".skyai.part");
    fs::remove(partial, ec);

    if (!info.filename.empty() && fs::exists(dest_dir / info.filename, ec)) {
        finish(DownloadState::Failed, info.filename + " already exists in models/" + kind + " (not overwritten).", "refused_exists");
        return;
    }

    // Free-space pre-check (need at least 512 MiB free to start).
    auto sp = fs::space(dest_dir, ec);
    if (!ec && sp.available < 512ULL * 1024ULL * 1024ULL) {
        finish(DownloadState::Failed, "Not enough free disk space (under 512 MiB free).", "failed_disk");
        return;
    }

    std::vector<std::string> argv;
#ifdef _WIN32
    argv.push_back("python");
#else
    argv.push_back("python3");
#endif
    argv.push_back("-u");
    argv.push_back(helper.string());
    argv.push_back("download");
    argv.push_back(info.url);
    argv.push_back("--out");
    argv.push_back(partial.string());
    argv.push_back("--workspace");
    argv.push_back(workspace_root_);

    std::string output;
    int exit_code = -1;
    bool launched = false;

#ifdef _WIN32
    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;
    HANDLE rd = nullptr, wr = nullptr;
    if (CreatePipe(&rd, &wr, &sa, 0)) {
        SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
        STARTUPINFOW si{};
        si.cb = sizeof(si);
        si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
        si.hStdOutput = wr;
        si.hStdError = wr;
        si.hStdInput = nullptr;
        si.wShowWindow = SW_HIDE;
        std::wstring cmd;
        for (size_t i = 0; i < argv.size(); ++i) {
            if (i) cmd += L" ";
            cmd += quote_arg(to_wide(argv[i]));
        }
        std::vector<wchar_t> buf(cmd.begin(), cmd.end());
        buf.push_back(L'\0');
        PROCESS_INFORMATION pi{};
        std::wstring wdir = to_wide(workspace_root_);
        if (CreateProcessW(nullptr, buf.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr,
                           wdir.empty() ? nullptr : wdir.c_str(), &si, &pi)) {
            launched = true;
            CloseHandle(wr);
            proc_handle_.store(reinterpret_cast<uintptr_t>(pi.hProcess));
            if (cancel_.load()) TerminateProcess(pi.hProcess, 130);
            std::string pending;
            char rb[8192];
            for (;;) {
                DWORD got = 0;
                if (!ReadFile(rd, rb, sizeof(rb), &got, nullptr) || got == 0) break;
                output.append(rb, got);
                pending.append(rb, got);
                size_t nl;
                while ((nl = pending.find('\n')) != std::string::npos) {
                    std::string line = pending.substr(0, nl);
                    pending.erase(0, nl + 1);
                    try {
                        auto j = json::parse(line);
                        if (j.value("event", "") == "progress" || j.value("event", "") == "meta") {
                            std::lock_guard<std::mutex> lk(mu_);
                            status_.done = j.value("done", status_.done);
                            status_.total = j.value("total", status_.total);
                            std::string fn = j.value("filename", std::string{});
                            if (!fn.empty() && status_.filename.empty()) status_.filename = sanitize_model_filename(fn);
                            status_.message = "Downloading...";
                        }
                    } catch (...) {}
                }
            }
            WaitForSingleObject(pi.hProcess, INFINITE);
            DWORD code = 0;
            GetExitCodeProcess(pi.hProcess, &code);
            exit_code = static_cast<int>(code);
            proc_handle_.store(0);
            CloseHandle(pi.hProcess);
            CloseHandle(pi.hThread);
        } else {
            CloseHandle(wr);
        }
        CloseHandle(rd);
    }
#else
    int pipefd[2];
    if (pipe(pipefd) == 0) {
        pid_t pid = fork();
        if (pid == 0) {
            close(pipefd[0]);
            dup2(pipefd[1], STDOUT_FILENO);
            dup2(pipefd[1], STDERR_FILENO);
            close(pipefd[1]);
            if (!workspace_root_.empty()) (void)chdir(workspace_root_.c_str());
            std::vector<char*> cargv;
            for (auto& a : argv) cargv.push_back(const_cast<char*>(a.c_str()));
            cargv.push_back(nullptr);
            execvp(cargv[0], cargv.data());
            _exit(127);
        } else if (pid > 0) {
            launched = true;
            close(pipefd[1]);
            proc_handle_.store(static_cast<uintptr_t>(pid));
            if (cancel_.load()) kill(pid, SIGKILL);
            std::string pending;
            char rb[8192];
            for (;;) {
                ssize_t got = read(pipefd[0], rb, sizeof(rb));
                if (got <= 0) break;
                output.append(rb, static_cast<size_t>(got));
                pending.append(rb, static_cast<size_t>(got));
                size_t nl;
                while ((nl = pending.find('\n')) != std::string::npos) {
                    std::string line = pending.substr(0, nl);
                    pending.erase(0, nl + 1);
                    try {
                        auto j = json::parse(line);
                        std::string ev = j.value("event", "");
                        if (ev == "progress" || ev == "meta") {
                            std::lock_guard<std::mutex> lk(mu_);
                            status_.done = j.value("done", status_.done);
                            status_.total = j.value("total", status_.total);
                            std::string fn = j.value("filename", std::string{});
                            if (!fn.empty() && status_.filename.empty()) status_.filename = sanitize_model_filename(fn);
                            status_.message = "Downloading...";
                        }
                    } catch (...) {}
                }
            }
            close(pipefd[0]);
            int st = 0;
            waitpid(pid, &st, 0);
            exit_code = WIFEXITED(st) ? WEXITSTATUS(st) : -1;
            proc_handle_.store(0);
        }
    }
#endif

    auto cleanup_partial = [&]() { std::error_code e2; fs::remove(partial, e2); };

    if (cancel_.load()) {
        cleanup_partial();
        finish(DownloadState::Cancelled, "Download cancelled.", "cancelled");
        return;
    }
    if (!launched) {
        cleanup_partial();
        finish(DownloadState::Failed, "Could not launch Python for the download helper. Is Python installed?", "failed");
        return;
    }

    // Parse helper output lines.
    json done_ev, err_ev;
    {
        std::istringstream ss(output);
        std::string line;
        while (std::getline(ss, line)) {
            try {
                auto j = json::parse(line);
                std::string ev = j.value("event", "");
                if (ev == "done") done_ev = j;
                else if (ev == "error") err_ev = j;
            } catch (...) {}
        }
    }

    if (exit_code != 0 || done_ev.is_null() || !fs::exists(partial, ec)) {
        cleanup_partial();
        std::string msg = err_ev.is_object() ? err_ev.value("error", std::string{}) : std::string{};
        if (msg.empty()) {
            std::string o = output;
            if (o.size() > 300) o = o.substr(0, 300);
            msg = o.empty() ? "Download failed." : ("Download failed: " + o);
        }
        std::string code = err_ev.is_object() ? err_ev.value("code", std::string{"failed"}) : "failed";
        finish(DownloadState::Failed, msg, "failed:" + code);
        return;
    }

    set_status(DownloadState::Verifying, "Verifying...");

    std::string helper_name = sanitize_model_filename(done_ev.value("filename", std::string{}));
    std::string final_name = !info.filename.empty() ? info.filename : helper_name;
    if (final_name.empty()) {
        cleanup_partial();
        finish(DownloadState::Failed, "Could not determine a safe .gguf filename.", "failed_name");
        return;
    }

    auto insp = GgufInspector::inspect_file(partial.string(), true);
    if (!insp.valid_gguf) {
        cleanup_partial();
        finish(DownloadState::Failed, "Rejected: not a valid GGUF (" + insp.error + ").", "rejected_gguf");
        return;
    }
    if (insp.has_trailing_data) {
        cleanup_partial();
        finish(DownloadState::Failed, "Rejected: unexpected trailing data after the last tensor (" +
               std::to_string(insp.trailing_bytes) + " bytes).", "rejected_trailing");
        return;
    }

    std::string expected = lower(done_ev.value("expected_sha256", std::string{}));
    std::string actual = lower(insp.sha256_hex);
    std::string helper_sha = lower(done_ev.value("sha256", std::string{}));
    if (!helper_sha.empty() && !actual.empty() && helper_sha != actual) {
        cleanup_partial();
        finish(DownloadState::Failed, "Rejected: file changed after download (hash mismatch).", "rejected_sha");
        return;
    }
    bool sha_ok = false;
    if (!expected.empty()) {
        if (expected != actual) {
            cleanup_partial();
            finish(DownloadState::Failed, "Rejected: SHA-256 does not match the hash published by the host.", "rejected_sha");
            return;
        }
        sha_ok = true;
    }

    fs::path dest = dest_dir / final_name;
    if (fs::exists(dest, ec)) {
        cleanup_partial();
        finish(DownloadState::Failed, final_name + " already exists in models/" + kind + " (not overwritten).", "refused_exists");
        return;
    }
#ifdef _WIN32
    // MoveFileW fails if the destination exists (no silent overwrite).
    if (!MoveFileW(partial.wstring().c_str(), dest.wstring().c_str())) {
        cleanup_partial();
        finish(DownloadState::Failed, "Could not move the verified file into place.", "failed_move");
        return;
    }
#else
    if (link(partial.c_str(), dest.c_str()) == 0) {
        fs::remove(partial, ec);
    } else {
        fs::rename(partial, dest, ec);
        if (ec) {
            cleanup_partial();
            finish(DownloadState::Failed, "Could not move the verified file into place.", "failed_move");
            return;
        }
    }
#endif

    {
        std::lock_guard<std::mutex> lk(mu_);
        status_.state = DownloadState::Done;
        status_.filename = final_name;
        status_.done = status_.total ? status_.total : status_.done;
        status_.sha_verified = sha_ok;
        status_.message = "Saved " + final_name + " to models/" + kind + (sha_ok ? " (SHA-256 verified)" : " (GGUF checked)");
    }
    audit(workspace_root_, info.log_url, sha_ok ? "completed_sha256_ok" : "completed_gguf_ok");
    completed_.store(true);
    running_.store(false);
}

bool ModelDownloader::run_self_test(std::string& report) {
    int checks = 0;
    auto fail = [&](const std::string& m) { report = "model download self-test FAILED: " + m; return false; };

    auto a = parse_model_url("https://huggingface.co/Qwen/Qwen3-0.6B-GGUF/blob/main/Qwen3-0.6B-Q8_0.gguf");
    if (!a.ok || a.url != "https://huggingface.co/Qwen/Qwen3-0.6B-GGUF/resolve/main/Qwen3-0.6B-Q8_0.gguf" ||
        a.filename != "Qwen3-0.6B-Q8_0.gguf") return fail("HF /blob/ normalisation");
    ++checks;

    auto b = parse_model_url("  \"https://hf.co/org/repo/blob/main/sub/Model.gguf?download=true\" ");
    if (!b.ok || b.url != "https://huggingface.co/org/repo/resolve/main/sub/Model.gguf?download=true" ||
        b.filename != "Model.gguf") return fail("hf.co /blob/ + query");
    ++checks;

    auto c = parse_model_url("https://huggingface.co/org/repo/resolve/main/M.gguf?token=SECRET123");
    if (!c.ok || c.log_url.find("SECRET123") != std::string::npos || c.log_url.find('?') != std::string::npos)
        return fail("audit URL must drop query string");
    ++checks;

    auto d = parse_model_url("https://example.com/files/Some%20Model.gguf");
    if (!d.ok || d.filename != "Some Model.gguf") return fail("direct https link / percent-decoding");
    ++checks;

    const char* bad[] = {
        "http://huggingface.co/a/b/resolve/main/x.gguf",
        "file:///C:/models/x.gguf",
        "ftp://example.com/x.gguf",
        "https://127.0.0.1/x.gguf",
        "https://localhost/x.gguf",
        "https://192.168.1.5/x.gguf",
        "https://10.0.0.2/x.gguf",
        "https://172.16.3.4/x.gguf",
        "https://169.254.1.1/x.gguf",
        "https://[::1]/x.gguf",
        "https://nas.local/x.gguf",
        "https://intranet/x.gguf",
        "https://user:pw@example.com/x.gguf",
        "https://example.com:8443/x.gguf",
        "https://huggingface.co/org/repo/blob/main/README.md",
        "not a url",
    };
    for (const char* u : bad) {
        if (parse_model_url(u).ok) return fail(std::string("should reject: ") + u);
        ++checks;
    }

    struct FC { const char* in; const char* want; };
    FC fcs[] = {
        {"Qwen3-0.6B-Q8_0.gguf", "Qwen3-0.6B-Q8_0.gguf"},
        {"..\\..\\evil.gguf", "evil.gguf"},
        {"../../evil.gguf", "evil.gguf"},
        {"C:\\Windows\\x.gguf", "x.gguf"},
        {"a<b>:c|.gguf", "a_b_c_.gguf"},
        {"CON.gguf", "_CON.gguf"},
        {"model.gguf:stream", "model.gguf"},
        {"  spaced.GGUF  ", "spaced.gguf"},
        {"readme.md", ""},
        {"", ""},
        {".gguf", ""},
    };
    for (const auto& f : fcs) {
        std::string got = sanitize_model_filename(f.in);
        if (got != f.want) return fail(std::string("sanitize '") + f.in + "' -> '" + got + "'");
        ++checks;
    }

    if (model_kind_folder("loras") != "loras" || model_kind_folder("embeddings") != "embeddings" ||
        model_kind_folder("../x") != "base") return fail("kind folder mapping");
    ++checks;

    // Bots cannot start downloads: start() refuses when not user-initiated (no process launched).
    {
        ModelDownloader dl("");
        if (dl.start("https://example.com/x.gguf", "base", false)) return fail("non-user download must be refused");
        ++checks;
    }

    report = "URL handling + filename sanitising OK (" + std::to_string(checks) + " offline checks, 0 network calls)";
    return true;
}

} // namespace skyai
