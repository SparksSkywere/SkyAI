#pragma once

#include "flows/flow.hpp"

#include <atomic>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace skyai {

class LlamaEngine;
class BotStore;

struct FlowNodeRun {
    std::string status = "idle"; // idle | running | done | error | skipped
    std::string output;
};

struct FlowRunState {
    bool running = false;
    bool finished = false;
    bool ok = false;
    std::string message;
    std::string route;
    std::string result;
    std::map<std::string, FlowNodeRun> nodes;
};

// Executes a flow on the shared engine (multi-model pool). The caller must not
// poll engine events while a run is active (see AppUI::process_engine_events).
class FlowRunner {
public:
    FlowRunner(LlamaEngine& engine, BotStore& store, std::string workspace_root);
    ~FlowRunner();

    bool start(const Flow& flow, const std::string& input, std::string& err);
    void stop();
    bool running() const { return running_.load(); }
    FlowRunState state() const;
    // True once after a run finishes.
    bool consume_finished(FlowRunState& out);

private:
    void run(Flow flow, std::string input);
    void set_node(const std::string& id, const std::string& status, const std::string& output);

    LlamaEngine& engine_;
    BotStore& store_;
    std::string root_;
    std::thread worker_;
    std::atomic<bool> running_{false};
    std::atomic<bool> stop_{false};
    mutable std::mutex mu_;
    FlowRunState state_;
    bool finished_pending_ = false;
};

} // namespace skyai
