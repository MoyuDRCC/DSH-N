#pragma once

#include "plugin/services/session_ext_services.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace dsh::plugin::terminal_detail {

inline constexpr const char* kPtyToolGuidance =
    "Use a terminal session only when work needs persistent terminal state or interactive stdin; "
    "prefer shell/read/write/edit for bounded one-shot operations. Track every terminal session id "
    "and close sessions that no longer matter. An inferred_idle or timeout result does not prove "
    "the foreground command exited.";

inline constexpr const char* kPtyPanelGuidance =
    "Terminals you open with terminal_open appear in the user's side panel. The user can watch them "
    "and type into them; once the user types into one, you can only read it until the user hands it back; "
    "terminal_list shows control=user for such a terminal and control=agent once it is yours again. "
    "After a hand-back, read the terminal with terminal_read before you send, because the user may have "
    "left a program running or text on the input line. terminal_close on a terminal the user controls only "
    "removes it from your terminal list: its shell and processes keep running for the user, and it can no "
    "longer be handed back. Use visible terminals for long-running processes the user should see, such as "
    "dev servers and watchers; keep using bash for short commands whose output you need now. Commands in "
    "these terminals run in the session sandbox and cannot request more access; when one is denied "
    "permission, run it with bash instead. Never type passwords or one-time codes; ask the user to enter "
    "them in the terminal.";

inline constexpr const char* kSubagentOpenRefusal =
    "Subagents cannot open terminals because the user cannot see them; use bash for shell commands instead.";

inline constexpr const char* kUserTerminalRefusal =
    "Subagents cannot read the user's terminals, which belong to the main conversation; "
    "report what you need to the main agent instead.";

inline constexpr const char* kTakenOverError =
    "The user has taken over this terminal; read it with terminal_read or open a new terminal. "
    "You can send to it again after the user hands it back, when terminal_list shows control=agent.";

inline constexpr int64_t kDefaultSendTimeoutMs = 30'000;
inline constexpr int64_t kPromptSilenceMs = 300;
inline constexpr int64_t kIdleSilenceMs = 3'000;
inline constexpr size_t kMaxSendOutputBytes = 256u * 1024u;

// 持久终端输出提示符识别与分页裁剪（纯文本处理）
bool looksLikePromptTail(std::string_view text);
void trimTailToUtf8Bound(std::string& dst, size_t max_bytes, bool& truncated);
void appendTailBounded(std::string& dst, std::string_view chunk, bool& truncated,
                        size_t max_bytes = kMaxSendOutputBytes);
UserTerminalScreenPage sliceNewestLines(std::string_view raw_text, int offset, int count,
                                         size_t max_bytes = 256 * 1024);
std::string formatScreenPage(const UserTerminalScreenPage& page);

}  // namespace dsh::plugin::terminal_detail
