#pragma once

#include "security/gguf_inspector.hpp"
#include "storage/bot_store.hpp"

#include <cstddef>
#include <string>
#include <vector>

namespace skyai {

struct ContextStats {
    size_t used_tokens          = 0;
    size_t budget_tokens        = 0;
    float  pct                  = 0.0f;
    size_t compacted_count      = 0;
    size_t active_message_count = 0;
    bool   was_auto_compacted   = false;
};

struct PromptWindow {
    std::vector<ChatMessage> messages;
    ContextStats             stats;
};

class ContextManager {
public:
    // Fast local token estimate: ceil(chars / 3.8) + framing overhead.
    static size_t estimate_tokens(const std::string& text);

    // Non-mutating live token estimate for the UI Ctx pill.
    static ContextStats inspect_chat(const std::string& system_prompt,
                                     const SavedChat& chat,
                                     int ctx_size,
                                     int max_gen_tokens);

    // Deterministically fold older turns into chat.compacted_summary without deleting chat.messages.
    static bool compact_chat(SavedChat& chat,
                             size_t keep_recent = 6,
                             size_t max_summary_chars = 1800);

    // Build a token-budgeted prompt window. Automatically compacts if active tokens > 70% of budget.
    static PromptWindow build_prompt_window(const std::string& system_prompt,
                                            SavedChat& chat,
                                            int ctx_size,
                                            int max_gen_tokens,
                                            bool force_compact = false);

    // Headless self-test for --self-test
    static bool run_self_test(std::string& report);
};

} // namespace skyai
