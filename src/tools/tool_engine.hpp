#pragma once

#include "storage/bot_store.hpp"

#include <nlohmann/json.hpp>

#include <string>
#include <vector>

namespace skyai {

struct ToolCall {
    std::string    tool;
    nlohmann::json args;
    std::string    raw_json;
};

struct ToolExecutionContext {
    std::string workspace_root;
    std::string active_project_id;
    std::string active_project_root;
    std::string active_chat_id;
    bool        global_web_armed = false;
};

struct ToolResult {
    std::string tool;
    bool        ok                   = false;
    bool        config_changed       = false;
    bool        project_changed      = false;
    bool        is_web_content       = false;
    bool        checkpoint_requested = false;
    std::string checkpoint_name;
    std::string checkpoint_summary;
    int         exit_code            = 0;
    std::string output;
};

class ToolEngine {
public:
    // Extract all valid <tool_call>...</tool_call> JSON blocks from assistant output.
    static std::vector<ToolCall> parse_tool_calls(const std::string& assistant_text);

    // True for read-only local PC tools (list_dir, read_file, learn_workspace).
    static bool is_read_only_tool(const std::string& tool_name);

    // True for isolated web helper tools (web_search, web_fetch).
    static bool is_web_tool(const std::string& tool_name);

    // True for tools that MUST force explicit manual approval if the turn is web-tainted.
    static bool is_sensitive_after_web_taint(const std::string& tool_name);

    // Extract human-readable target (query/URL) for web approval cards and audit logs.
    static std::string describe_tool_target(const ToolCall& call);

    // True if the bot's permission flags (and global web lock / project attachment) permit this tool.
    static bool is_tool_allowed(const BotProfile& bot,
                                const std::string& tool_name,
                                bool global_web_armed = false,
                                bool has_active_project = false);

    // Append one JSON line to <workspace_root>/logs/web_audit.jsonl.
    static void log_web_audit(const std::string& workspace_root,
                              const std::string& bot_id,
                              const std::string& tool,
                              const std::string& target,
                              const std::string& decision);

    // Compact, small-model-friendly tool instructions appended to the system prompt.
    static std::string build_tools_prompt_section(const BotProfile& bot,
                                                  bool global_web_armed = false,
                                                  bool has_active_project = false,
                                                  const std::string& active_project_root = {});

    // Execute one tool call locally (or via isolated web_helper.py when double-locked).
    static ToolResult execute_tool(const ToolCall& call,
                                   BotStore& store,
                                   BotProfile& bot,
                                   const ToolExecutionContext& ctx);

    // Backward-compatible overload
    static ToolResult execute_tool(const ToolCall& call,
                                   BotStore& store,
                                   BotProfile& bot,
                                   const std::string& workspace_root);

    // Headless self-test for --self-test
    static bool run_self_test(std::string& report);
};

} // namespace skyai
