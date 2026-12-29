// 选区转 Markdown 引用的纯模型：助手正文 Markdown 的渲染选区反推 GFM/TeX，
// 用户气泡与详情块保持纯文本，跨块/跨 Turn/流式/未落定选区不产生引用。
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace dsh::ui {

// 可引用块的来源：用户气泡（原样保留 > 与脱敏掩码）、助手已落定正文（GFM/TeX）、详情块（纯文本保换行）。
enum class QuoteSourceKind : uint8_t {
  UserBubble = 0,
  AssistantProse,
  Detail,
};

struct QuoteRect {
  float x = 0.f;
  float y = 0.f;
  float w = 0.f;
  float h = 0.f;
};

struct QuoteMarkdownResult {
  std::wstring markdown;          // 规范化 Markdown（或纯文本）；空串表示不可引用
  bool has_settled_content = false; // 是否含已落定正文（流式/未落定为 false）
};

// 将 Markdown 控件内的渲染选区（平铺纯文本）反推为 GFM/TeX Markdown；
// raw_markdown 为渲染源文，selected_rendered_text 为该源文在 Markdown 控件内的选区纯文本。
// settled=false 时仍返回可解析片段，但 has_settled_content 恒为 false（工具栏不得展示）。
QuoteMarkdownResult rangeToMarkdown(std::wstring_view raw_markdown,
                                    std::wstring_view selected_rendered_text,
                                    bool settled = true);

// 用户气泡：仅规范化换行并去除首尾空白，保留 `>` 引用行与已脱敏掩码；不做 Markdown 转义。
std::wstring normalizeUserQuote(std::wstring_view displayed_selection);

// 详情块（思考过程/工具卡等）：退化为纯文本，去除首尾空白但保留内部换行与空行。
std::wstring normalizeDetailQuote(std::wstring_view plain_selection);

// 将引用片段包装成 Markdown 引用块：每行加 `> `（侧边对话等既有发送路径复用）。
std::wstring formatQuoteBlock(std::wstring_view markdown);

// 聊天选区索引解析出的单个可引用切片。
struct QuoteSelectionSlice {
  QuoteSourceKind kind = QuoteSourceKind::AssistantProse;
  std::wstring turn_key;      // 同一 Turn 的稳定标识；跨 Turn 不允许合并
  std::wstring message_id;    // 来源消息/块标识（诊断与去重）
  std::wstring raw_markdown;  // AssistantProse：渲染源文；其余可为空
  std::wstring selected_text; // 该块内的选区文本（AssistantProse 为渲染纯文本，其余为显示文本）
  bool streaming = false;     // 位于流式行/运行中块：不可引用
  bool settled = true;        // false 表示正文尚未落定
  bool whole_block = false;   // true：AssistantProse 直接取 raw_markdown[source_start, source_end) 源切片
  size_t source_start = 0;    // 源文 UTF-16 起始偏移（仅 whole_block=true 使用）
  size_t source_end = 0;      // 源文 UTF-16 结束偏移（不含，仅 whole_block=true 使用）
};

struct QuoteSelectionResult {
  bool valid = false;
  std::wstring markdown;
  bool has_settled_content = false;
};

// 由选区索引产出的切片解析引用：
// - 单个用户气泡：原样保留 `>` 与脱敏掩码；与其它块混选无效。
// - 同一 Turn 的助手正文：只取正文 Markdown（跳过中间 reasoning/工具详情），多段正文以空行连接；
//   跨 Turn、包含流式/未落定块无效。
// - 纯详情块：同一 Turn 内退化为纯文本并保留换行；跨 Turn 无效。
QuoteSelectionResult resolveChatQuoteSelection(const std::vector<QuoteSelectionSlice>& slices);

}  // namespace dsh::ui
