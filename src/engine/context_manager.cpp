#include "engine/context_manager.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <sstream>

namespace skyai {

namespace {

constexpr size_t kSafetyMarginTokens  = 128;
constexpr size_t kMaxActiveToolChars  = 2400;

std::string collapse_single_line(const std::string& s, size_t max_chars) {
    std::string out;
    out.reserve(std::min(s.size(), max_chars + 4));
    bool prev_sp = false;
    for (char ch : s) {
        if (ch == '\r' || ch == '\n' || ch == '\t' || ch == ' ') {
            if (!out.empty() && !prev_sp) {
                out.push_back(' ');
                prev_sp = true;
            }
        } else {
            out.push_back(ch);
            prev_sp = false;
        }
        if (out.size() >= max_chars) break;
    }
    while (!out.empty() && out.back() == ' ') out.pop_back();
    if (s.size() > max_chars && out.size() >= max_chars) {
        out += "...";
    }
    return out;
}

std::string strip_tool_call_tags(const std::string& s) {
    std::string out;
    size_t pos = 0;
    const std::string open  = "<tool_call>";
    const std::string close = "</tool_call>";
    while (pos < s.size()) {
        size_t a = s.find(open, pos);
        if (a == std::string::npos) {
            out.append(s, pos, s.size() - pos);
            break;
        }
        out.append(s, pos, a - pos);
        size_t b = s.find(close, a + open.size());
        if (b == std::string::npos) break;
        pos = b + close.size();
    }
    return out;
}

std::string summarize_single_message(const SavedMessage& m) {
    if (m.role == "tool") {
        // Keep header line + tiny preview, stripping huge raw stdout dumps
        size_t nl = m.content.find('\n');
        std::string head = (nl == std::string::npos) ? m.content : m.content.substr(0, nl);
        std::string rest = (nl == std::string::npos) ? std::string{} : m.content.substr(nl + 1);
        std::string preview = collapse_single_line(rest, 95);
        std::string line = "- Tool " + collapse_single_line(head, 60);
        if (!preview.empty()) line += ": " + preview;
        return line;
    }
    if (m.role == "user") {
        return "- User: " + collapse_single_line(m.content, 140);
    }
    std::string clean = strip_tool_call_tags(m.content);
    std::string preview = collapse_single_line(clean, 150);
    if (preview.empty()) return "- Bot: (ran tool call)";
    return "- Bot: " + preview;
}

std::string cap_active_tool_body(const std::string& content) {
    if (content.size() <= kMaxActiveToolChars) return content;
    return content.substr(0, kMaxActiveToolChars) + "\n...[tool output trimmed for context efficiency]";
}

size_t compute_budget(int ctx_size, int max_gen_tokens) {
    int avail = ctx_size - max_gen_tokens - static_cast<int>(kSafetyMarginTokens);
    return static_cast<size_t>(std::max(512, avail));
}

} // namespace

size_t ContextManager::estimate_tokens(const std::string& text) {
    if (text.empty()) return 0;
    return static_cast<size_t>(std::ceil(static_cast<double>(text.size()) / 3.8)) + 4;
}

ContextStats ContextManager::inspect_chat(const std::string& system_prompt,
                                          const SavedChat& chat,
                                          int ctx_size,
                                          int max_gen_tokens) {
    ContextStats st;
    st.budget_tokens = compute_budget(ctx_size, max_gen_tokens);
    st.compacted_count = std::min(chat.compacted_up_to, chat.messages.size());

    size_t used = estimate_tokens(system_prompt);
    if (!chat.compacted_summary.empty()) {
        used += estimate_tokens("[Earlier Conversation Summary]\n" + chat.compacted_summary);
    }
    for (size_t i = st.compacted_count; i < chat.messages.size(); ++i) {
        const auto& m = chat.messages[i];
        if (m.role == "tool") {
            used += estimate_tokens("[Tool Result]\n" + cap_active_tool_body(m.content));
        } else {
            used += estimate_tokens(m.content);
        }
        ++st.active_message_count;
    }
    st.used_tokens = used;
    st.pct = (st.budget_tokens > 0)
                 ? static_cast<float>(used) / static_cast<float>(st.budget_tokens)
                 : 0.0f;
    return st;
}

bool ContextManager::compact_chat(SavedChat& chat,
                                  size_t keep_recent,
                                  size_t max_summary_chars) {
    if (chat.compacted_up_to > chat.messages.size()) {
        chat.compacted_up_to = chat.messages.size();
    }
    if (chat.messages.size() <= chat.compacted_up_to + keep_recent) {
        return false;
    }

    size_t cutoff = chat.messages.size() - keep_recent;
    std::ostringstream ss;
    if (!chat.compacted_summary.empty()) {
        ss << chat.compacted_summary;
        if (chat.compacted_summary.back() != '\n') ss << "\n";
    }
    for (size_t i = chat.compacted_up_to; i < cutoff; ++i) {
        ss << summarize_single_message(chat.messages[i]) << "\n";
    }

    std::string combined = ss.str();
    // Trim oldest summary lines if over max_summary_chars, keeping newest context
    if (combined.size() > max_summary_chars) {
        size_t drop_from = combined.size() - max_summary_chars;
        size_t next_nl = combined.find('\n', drop_from);
        if (next_nl != std::string::npos && next_nl + 1 < combined.size()) {
            combined = combined.substr(next_nl + 1);
        } else {
            combined = combined.substr(drop_from);
        }
    }

    chat.compacted_summary = std::move(combined);
    chat.compacted_up_to   = cutoff;
    return true;
}

PromptWindow ContextManager::build_prompt_window(const std::string& system_prompt,
                                                 SavedChat& chat,
                                                 int ctx_size,
                                                 int max_gen_tokens,
                                                 bool force_compact) {
    PromptWindow win;
    ContextStats st = inspect_chat(system_prompt, chat, ctx_size, max_gen_tokens);

    bool compacted = false;
    if (force_compact || st.pct > 0.70f) {
        if (compact_chat(chat, 6, 1800)) {
            compacted = true;
            st = inspect_chat(system_prompt, chat, ctx_size, max_gen_tokens);
        }
        for (size_t keep : { size_t{4}, size_t{2} }) {
            if (st.pct <= 0.75f) break;
            if (compact_chat(chat, keep, 1400)) {
                compacted = true;
                st = inspect_chat(system_prompt, chat, ctx_size, max_gen_tokens);
            }
        }
    }

    if (!chat.compacted_summary.empty()) {
        win.messages.push_back({ "user", "[Earlier Conversation Summary]\n" + chat.compacted_summary });
    }
    size_t start_idx = std::min(chat.compacted_up_to, chat.messages.size());
    for (size_t i = start_idx; i < chat.messages.size(); ++i) {
        const auto& sm = chat.messages[i];
        if (sm.role == "tool") {
            win.messages.push_back({ "user", "[Tool Result]\n" + cap_active_tool_body(sm.content) });
        } else {
            win.messages.push_back({ sm.role, sm.content });
        }
    }

    st.was_auto_compacted = compacted;
    win.stats = st;
    return win;
}

bool ContextManager::run_self_test(std::string& report) {
    SavedChat chat;
    chat.id     = "chat-ctx-test";
    chat.bot_id = "bot-ctx-test";
    chat.title  = "Context Self-Test";

    std::string bulky_stdout(8192, 'X');
    for (int i = 0; i < 20; ++i) {
        SavedMessage m;
        m.timestamp = "2026-12-29T00:00:00Z";
        if (i == 18) {
            m.role    = "user";
            m.content = "Final question: summarize our latest optimisation.";
        } else if (i == 19) {
            m.role    = "assistant";
            m.content = "All modules optimised cleanly with zero regressions.";
        } else if (i % 3 == 0) {
            m.role    = "user";
            m.content = "Step " + std::to_string(i) + ": inspect and optimise local module.";
        } else if (i % 3 == 1) {
            m.role    = "tool";
            m.content = "[run_command — OK]\nexit_code: 0\n" + bulky_stdout;
        } else {
            m.role    = "assistant";
            m.content = "Finished step " + std::to_string(i) + " cleanly.";
        }
        chat.messages.push_back(std::move(m));
    }

    std::string sys = "You are a concise local coding assistant.";
    PromptWindow win = build_prompt_window(sys, chat, 4096, 512, false);

    if (!win.stats.was_auto_compacted) {
        report = "Expected automatic compaction on 20-message bulky chat";
        return false;
    }
    if (win.stats.used_tokens >= win.stats.budget_tokens) {
        report = "Compacted prompt still exceeded budget (" + std::to_string(win.stats.used_tokens) +
                 " >= " + std::to_string(win.stats.budget_tokens) + ")";
        return false;
    }
    if (chat.messages.size() != 20) {
        report = "Raw chat messages were modified/deleted during compaction!";
        return false;
    }
    if (win.messages.empty() || win.messages.back().content != chat.messages.back().content) {
        report = "Most recent turn was not preserved verbatim";
        return false;
    }

    report = "Auto-compacted 20 bulky turns -> " + std::to_string(win.stats.used_tokens) + "/" +
             std::to_string(win.stats.budget_tokens) + " tok (" +
             std::to_string(win.stats.compacted_count) + " compacted, 20 raw preserved)";
    return true;
}

} // namespace skyai
