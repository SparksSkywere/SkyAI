#pragma once

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>

namespace skyai {

// Pure helpers (offline, unit-tested in --self-test).
struct ModelUrlInfo {
    bool        ok = false;
    std::string error;
    std::string url;       // normalised direct HTTPS URL (HF /blob/ -> /resolve/)
    std::string filename;  // sanitised *.gguf name guessed from the URL (may be empty)
    std::string log_url;   // scheme://host/path only (no query/fragment/userinfo) for audit logs
};

// Normalise + offline-validate a pasted model URL. DNS/SSRF resolution is done
// again by scripts/model_download.py at download time (and on every redirect).
ModelUrlInfo parse_model_url(const std::string& input);

// Returns a safe bare *.gguf filename or "" if impossible.
std::string sanitize_model_filename(const std::string& name);

// "base", "loras" or "embeddings"; anything else -> "base".
std::string model_kind_folder(const std::string& kind);

enum class DownloadState { Idle, Running, Verifying, Done, Failed, Cancelled };

struct DownloadStatus {
    DownloadState state = DownloadState::Idle;
    uint64_t      done  = 0;
    uint64_t      total = 0;
    std::string   message;
    std::string   filename;
    std::string   kind;
    bool          sha_verified = false;
};

// Background model downloader. Launches scripts/model_download.py directly
// (no shell) so SkyAI.exe stays free of networking DLLs. Writes to a partial
// file, verifies with GgufInspector (+ SHA-256 when the host publishes one),
// and only then moves the file into models/<kind>/. Never overwrites.
class ModelDownloader {
public:
    explicit ModelDownloader(std::string workspace_root);
    ~ModelDownloader();

    // user_initiated must be true (explicit UI click). Returns false if refused.
    bool start(const std::string& url, const std::string& kind, bool user_initiated);
    void cancel();
    DownloadStatus status() const;
    bool busy() const;
    // True once after a successful download (UI uses it to rescan the model list).
    bool consume_completed();

    static bool run_self_test(std::string& report);

private:
    void worker(ModelUrlInfo info, std::string kind);
    void set_status(DownloadState st, const std::string& msg);

    std::string workspace_root_;
    std::thread worker_;
    mutable std::mutex mu_;
    DownloadStatus status_;
    std::atomic<bool> cancel_{false};
    std::atomic<bool> running_{false};
    std::atomic<bool> completed_{false};
    std::atomic<uintptr_t> proc_handle_{0};
};

} // namespace skyai
