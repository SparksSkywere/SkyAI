#pragma once

#include <atomic>
#include <mutex>
#include <cstdint>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace skyai {

struct DatasetMessage {
    std::string role;
    std::string content;
};

struct DatasetExample {
    std::vector<DatasetMessage> messages;
    std::vector<std::string> tags;
};

struct DatasetIssue {
    int line = 0;
    std::string message;
};

// Loads JSONL chat examples. Invalid lines are reported, valid ones returned.
bool load_dataset_jsonl(const std::string& path, std::vector<DatasetExample>& out, std::vector<DatasetIssue>& issues);
bool save_dataset_jsonl(const std::string& path, const std::vector<DatasetExample>& examples, std::string& err);
std::vector<DatasetIssue> validate_example(const DatasetExample& ex, int line);

struct TrainConfig {
    std::string weights_dir;
    std::string dataset;      // filename in training/datasets
    std::string output_name;  // lora name without extension
    int rank = 16;
    int alpha = 32;
    float dropout = 0.05f;
    float lr = 2e-4f;
    int epochs = 1;
    int max_steps = 0;        // 0 = use epochs
    int seq_len = 512;
    int batch = 1;
    int grad_accum = 8;
    bool qlora = true;
    int seed = 42;
};

struct TrainStatus {
    bool running = false;
    std::string phase;   // idle | setup | train | export | done | error | stopped
    std::string message;
    int step = 0;
    int total_steps = 0;
    float epoch = 0;
    float vram_used = 0;
    float vram_total = 0;
    std::vector<float> loss;
    std::vector<std::string> log;
    std::string exported;
};

class TrainingManager {
public:
    explicit TrainingManager(std::string workspace_root);
    ~TrainingManager();

    bool env_ready() const;
    std::string python_path() const;

    bool start_setup(std::string& err);
    bool start_weights_download(const std::string& repo_or_url, std::string& err);
    bool start_training(const TrainConfig& cfg, std::string& err);
    void stop();
    bool busy() const { return busy_.load(); }
    TrainStatus status() const;
    bool consume_exported();

private:
    void run_process(std::vector<std::string> argv, std::vector<std::pair<std::string, std::string>> env, std::string phase);
    void handle_line(const std::string& line);

    std::string root_;
    std::thread worker_;
    std::atomic<bool> busy_{false};
    std::atomic<bool> stop_{false};
    std::atomic<uintptr_t> proc_{0};
    mutable std::mutex mu_;
    TrainStatus st_;
    std::atomic<bool> exported_{false};
    std::string cancel_file_;
};

} // namespace skyai
