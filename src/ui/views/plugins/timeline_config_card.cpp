#include "ui/views/plugins/plugins_views.h"

#include "base/utf.h"
#include "ui/views/inspect/timeline_views.h"
#include "ui/widgets/form_controls.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cwctype>
#include <string>
#include <vector>

namespace dsh::ui {
namespace {

constexpr int64_t kMinuteMs = 60000;
constexpr int64_t kHourMs = 3600000;
constexpr int64_t kDayMs = 86400000;
constexpr int64_t kHistoryMs = 7LL * kDayMs;
constexpr size_t kPromptLimit = 32768;

constexpr const char* kDefaultTaskPrompt =
    "Use short, outcome-based titles. Break deliverables into checkable child actions. "
    "State the result or blocker in note. Use details for evidence, limits, and the effect on the goal. "
    "Explain unfamiliar names and what meaningful measurements show. Include counts only when they answer the user's question.";

constexpr const char* kDefaultSummaryPrompt =
    "Focus on what changed and why it matters to the user's goal. Lead with a concrete result or finding. "
    "Add useful evidence, consequences, and remaining gaps when the record supports them.";

uint64_t tcHash(std::string_view s) noexcept {
  uint64_t h = 14695981039346656037ULL;
  for (unsigned char c : s) { h ^= c; h *= 1099511628211ULL; }
  return h;
}

std::wstring trimW(std::wstring_view sv) {
  while (!sv.empty() && std::iswspace(static_cast<wint_t>(sv.front()))) sv.remove_prefix(1);
  while (!sv.empty() && std::iswspace(static_cast<wint_t>(sv.back()))) sv.remove_suffix(1);
  return std::wstring(sv);
}

std::wstring formatWithCommas(size_t n) {
  std::wstring s = std::to_wstring(n);
  if (s.size() <= 3) return s;
  std::wstring out;
  const size_t rem = s.size() % 3;
  for (size_t i = 0; i < s.size(); ++i) {
    if (i > 0 && (i % 3 == rem)) out.push_back(L',');
    out.push_back(s[i]);
  }
  return out;
}

std::wstring formatPeriodNumber(int64_t ms, bool hours) {
  const double v = static_cast<double>(ms) / static_cast<double>(hours ? kHourMs : kMinuteMs);
  char buf[40]{};
  std::snprintf(buf, sizeof(buf), "%.4f", v);
  std::string s(buf);
  while (s.find('.') != std::string::npos && (s.back() == '0' || s.back() == '.')) {
    const bool dot = (s.back() == '.');
    s.pop_back();
    if (dot) break;
  }
  return utf::utf8ToWide(s);
}

bool parsePositiveIntW(std::wstring_view raw, int64_t& out) {
  const std::wstring tw = trimW(raw);
  if (tw.empty()) return false;
  int64_t v = 0;
  for (wchar_t ch : tw) {
    if (ch < L'0' || ch > L'9') return false;
    if (v > 100000000LL) return false;
    v = v * 10 + (ch - L'0');
  }
  if (v < 1) return false;
  out = v;
  return true;
}

bool parsePositiveDoubleW(std::wstring_view raw, double& out) {
  const std::string s = utf::wideToUtf8(trimW(raw));
  if (s.empty()) return false;
  char* end = nullptr;
  const double v = std::strtod(s.c_str(), &end);
  if (!end || *end != '\0' || !std::isfinite(v) || v <= 0.0) return false;
  out = v;
  return true;
}

void emitCfgTxt(std::wstring_view txt,
                float sz,
                int weight,
                el::TokenId col,
                el::Modifier mod = {},
                bool tabular = false,
                int max_lines = 0) {
  el::FontSpec fs = el::Tok::font(el::Tk::kFontBase);
  fs.size = sz;
  fs.weight = weight;
  fs.lineHeight = 0.f;
  fs.tabularNums = tabular;
  el::ui::TextProps tp{txt, el::Tk::kFontBase, col};
  tp.fontSpec = &fs;
  if (max_lines > 0) { tp.maxLines = max_lines; tp.ellipsis = true; }
  el::ui::Text(tp, std::move(mod));
}

void renderOptionLabelWithHelp(std::wstring_view label, std::wstring_view tip, const DshPalette& pal) {
  el::ui::Row(el::Mod().gapSize(4.f).alignItems(el::Align::Center), [&]() {
    emitCfgTxt(label, 12.5f, 500, el::Tk::kColorTextPrimary);
    if (!tip.empty()) {
      renderDshTooltip(tip, el::Placement::AboveCenter, [&]() {
        el::ui::Box(
            el::Mod().fixedWidth(20.f).fixedHeight(20.f).radius(5.f)
                .alignItems(el::Align::Center).justifyContent(el::Justify::Center),
            [&]() { renderDshIcon(DshIcon::HelpCircle, 13.5f, pal.text_secondary); });
      }, {}, 150);
    }
  });
}

struct TimelineSettingsDraft {
  std::string sig;
  std::string language = "ui";
  int progress_decimals = 2;
  bool segmented_progress = true;
  bool replace_todo = true;
  bool auto_open_sidebar = true;
  std::wstring reminder_text = L"24";
  bool reports_enabled = true;
  std::vector<int64_t> periods_ms;
  std::vector<std::wstring> period_inputs;
  std::vector<std::string> period_units;  // "minute" | "hour"
  int selected_level = -1;  // -1 = 全局 summary_prompt
  std::wstring summary_prompt;
  std::vector<std::wstring> level_prompts;
  std::wstring task_prompt;
  bool just_saved = false;
};

struct TimelineLoadedConfig {
  std::string language = "ui";
  int progress_decimals = 2;
  bool segmented_progress = true;
  bool replace_todo = true;
  bool auto_open_sidebar = true;
  int64_t reminder_iterations = 24;
  bool reports_enabled = true;
  std::vector<int64_t> periods_ms = {900000, 3600000, 14400000};
  std::string summary_prompt = kDefaultSummaryPrompt;
  std::vector<std::string> level_prompts;
  std::string task_prompt = kDefaultTaskPrompt;
};

TimelineLoadedConfig loadConfigFromRuntime(const plugin::PluginRuntimeInfo& p) {
  TimelineLoadedConfig cfg;
  if (!p.current_config.is_object()) {
    cfg.level_prompts.assign(cfg.periods_ms.size(), {});
    return cfg;
  }
  const auto& c = p.current_config;
  cfg.language = c.value("language", std::string{"ui"});
  cfg.progress_decimals = std::clamp(c.value("progress_decimals", 2), 0, 3);
  cfg.segmented_progress = c.value("segmented_progress", true);
  cfg.replace_todo = c.value("replace_todo", true);
  cfg.auto_open_sidebar = c.value("auto_open_sidebar", true);
  cfg.reminder_iterations = std::max<int64_t>(1, c.value("reminder_iterations", int64_t{24}));
  cfg.reports_enabled = c.value("reports_enabled", true);
  if (c.contains("report_periods_ms") && c["report_periods_ms"].is_array() && !c["report_periods_ms"].empty()) {
    std::vector<int64_t> parsed;
    for (const auto& pv : c["report_periods_ms"]) {
      if (pv.is_number_integer() && parsed.size() < 5) parsed.push_back(pv.get<int64_t>());
    }
    if (!parsed.empty()) cfg.periods_ms = std::move(parsed);
  }
  if (c.contains("summary_prompt") && c["summary_prompt"].is_string()) {
    cfg.summary_prompt = c["summary_prompt"].get<std::string>();
  }
  if (c.contains("task_prompt") && c["task_prompt"].is_string()) {
    cfg.task_prompt = c["task_prompt"].get<std::string>();
  }
  cfg.level_prompts.assign(cfg.periods_ms.size(), {});
  if (c.contains("level_prompts") && c["level_prompts"].is_array()) {
    const size_t n = std::min(cfg.periods_ms.size(), c["level_prompts"].size());
    for (size_t i = 0; i < n; ++i) {
      if (c["level_prompts"][i].is_string()) cfg.level_prompts[i] = c["level_prompts"][i].get<std::string>();
    }
  }
  return cfg;
}

void resetDraftFromLoaded(TimelineSettingsDraft& d, const TimelineLoadedConfig& loaded, const std::string& sig) {
  d.sig = sig;
  d.language = loaded.language;
  d.progress_decimals = loaded.progress_decimals;
  d.segmented_progress = loaded.segmented_progress;
  d.replace_todo = loaded.replace_todo;
  d.auto_open_sidebar = loaded.auto_open_sidebar;
  d.reminder_text = std::to_wstring(loaded.reminder_iterations);
  d.reports_enabled = loaded.reports_enabled;
  d.periods_ms = loaded.periods_ms;
  d.period_inputs.clear();
  d.period_units.clear();
  for (int64_t ms : loaded.periods_ms) {
    const bool is_hr = (ms >= kHourMs && (ms % kHourMs) == 0);
    d.period_units.push_back(is_hr ? "hour" : "minute");
    d.period_inputs.push_back(formatPeriodNumber(ms, is_hr));
  }
  if (d.selected_level >= static_cast<int>(d.periods_ms.size())) d.selected_level = -1;
  d.summary_prompt = utf::utf8ToWide(loaded.summary_prompt);
  d.level_prompts.clear();
  for (const auto& lp : loaded.level_prompts) d.level_prompts.push_back(utf::utf8ToWide(lp));
  d.task_prompt = utf::utf8ToWide(loaded.task_prompt);
}

}  // namespace

// ---- 时间线插件专属设置卡（进度显示 / 任务跟踪 / 1-5 级定时报告与提示词 / 任务编写提示词）----
void renderTimelineConfigCard(const std::shared_ptr<AppController>& ctrl,
                              const plugin::PluginRuntimeInfo& p,
                              const DshPalette& pal) {
  const bool en = ctrl->isEnglish();

  el::ui::Key(tcHash("custom_card:timeline"), [&]() {
    auto draft_st = el::ui::UseState(TimelineSettingsDraft{});
    const std::string cur_sig = p.current_config.dump() + "|" + p.user_config.dump();
    const TimelineLoadedConfig loaded = loadConfigFromRuntime(p);

    if (draft_st.peek().sig != cur_sig) {
      auto& d = draft_st.mutate();
      const bool preserve_saved = d.just_saved;
      resetDraftFromLoaded(d, loaded, cur_sig);
      d.just_saved = preserve_saved;
    }

    const TimelineSettingsDraft snap = draft_st.get();
    const int sel_lvl = (snap.selected_level >= 0 && snap.selected_level < static_cast<int>(snap.periods_ms.size()))
                            ? snap.selected_level
                            : -1;

    // 实时校验：提醒步数、1~5 层递增周期以及提示词长度约束
    int64_t parsed_reminder = 0;
    const bool invalid_reminder = !parsePositiveIntW(snap.reminder_text, parsed_reminder);

    std::vector<int64_t> parsed_periods;
    parsed_periods.reserve(snap.period_inputs.size());
    bool periods_ok = (!snap.period_inputs.empty() && snap.period_inputs.size() <= 5);
    int64_t prev_ms = 0;
    for (size_t i = 0; i < snap.period_inputs.size(); ++i) {
      double num = 0.0;
      if (!parsePositiveDoubleW(snap.period_inputs[i], num)) {
        periods_ok = false;
        parsed_periods.push_back(snap.periods_ms[i]);
        continue;
      }
      const bool is_hr = (i < snap.period_units.size() && snap.period_units[i] == "hour");
      const int64_t ms = static_cast<int64_t>(std::llround(num * static_cast<double>(is_hr ? kHourMs : kMinuteMs)));
      parsed_periods.push_back(ms);
      if (ms < kMinuteMs || ms > kHistoryMs || (i == 0 && ms > kDayMs) || ms <= prev_ms) periods_ok = false;
      prev_ms = ms;
    }

    bool prompts_ok = (snap.task_prompt.size() <= kPromptLimit &&
                       !trimW(snap.summary_prompt).empty() &&
                       snap.summary_prompt.size() <= kPromptLimit);
    for (const auto& lp : snap.level_prompts) {
      if (lp.size() > kPromptLimit) prompts_ok = false;
    }
    const bool invalid = invalid_reminder || !periods_ok || !prompts_ok;

    // 脏态判定：逐项比对草稿与当前已生效配置
    const std::string cur_sum_u8 = utf::wideToUtf8(snap.summary_prompt);
    const std::string cur_task_u8 = utf::wideToUtf8(snap.task_prompt);
    std::vector<std::string> cur_lps_u8;
    cur_lps_u8.reserve(snap.level_prompts.size());
    for (const auto& lp : snap.level_prompts) cur_lps_u8.push_back(utf::wideToUtf8(lp));

    const bool dirty = (snap.language != loaded.language) ||
                       (snap.progress_decimals != loaded.progress_decimals) ||
                       (snap.segmented_progress != loaded.segmented_progress) ||
                       (snap.replace_todo != loaded.replace_todo) ||
                       (snap.auto_open_sidebar != loaded.auto_open_sidebar) ||
                       (invalid_reminder || parsed_reminder != loaded.reminder_iterations) ||
                       (snap.reports_enabled != loaded.reports_enabled) ||
                       (!periods_ok || parsed_periods != loaded.periods_ms) ||
                       (cur_sum_u8 != loaded.summary_prompt) ||
                       (cur_lps_u8 != loaded.level_prompts) ||
                       (cur_task_u8 != loaded.task_prompt);

    auto mutateDraft = [draft_st](auto fn) mutable {
      auto d = draft_st.peek();
      d.just_saved = false;
      fn(d);
      draft_st.set(std::move(d));
    };

    // 报告语言选项（10 语种：ui/chat/en/zh-CN/ja/es/fr/de/ru/pt）与 0..3 位小数精度
    const std::vector<el::ui::SelectOption> lang_opts = {
        {en ? L"Follow app" : L"跟随应用", L"ui"},
        {en ? L"Follow chat" : L"跟随对话", L"chat"},
        {L"English", L"en"},
        {L"简体中文", L"zh-CN"},
        {L"日本語", L"ja"},
        {L"Español", L"es"},
        {L"Français", L"fr"},
        {L"Deutsch", L"de"},
        {L"Русский", L"ru"},
        {L"Português (Brasil)", L"pt"},
    };
    const std::vector<el::ui::SelectOption> dec_opts = {{L"0", L"0"}, {L"1", L"1"}, {L"2", L"2"}, {L"3", L"3"}};
    const std::vector<el::ui::SelectOption> unit_opts = {
        {en ? L"min" : L"分钟", L"minute"},
        {en ? L"hour" : L"小时", L"hour"},
    };

    el::ui::Column(
        el::Mod().fillMaxWidth().background(pal.bg_surface).border(pal.border_card, 1.f)
            .radius(12.f).padding(18.f, 16.f).gapSize(20.f),
        [&]() {
          // 顶部栏：标题 + 保存状态 + 放弃更改 + 保存更改
          el::ui::Row(el::Mod().fillMaxWidth().gapSize(10.f).alignItems(el::Align::Center), [&]() {
            emitCfgTxt(en ? L"Timeline settings" : L"时间线设置", 15.f, 600, el::Tk::kColorTextPrimary,
                       el::Mod().growWeight(1.f));
            const std::wstring status_txt = dirty
                ? (en ? L"Unsaved changes" : L"有未保存的更改")
                : (snap.just_saved ? (en ? L"Saved" : L"已保存") : (en ? L"All changes saved" : L"设置已是最新"));
            emitCfgTxt(status_txt, 12.f, 400, el::Tk::kColorTextSecondary);
            if (dirty) {
              el::ui::ButtonProps disc{en ? L"Discard" : L"放弃更改"};
              disc.size = el::ControlSize::Sm;
              disc.onClick = [draft_st, loaded, cur_sig]() mutable {
                auto d = draft_st.peek();
                resetDraftFromLoaded(d, loaded, cur_sig);
                d.just_saved = false;
                draft_st.set(std::move(d));
              };
              el::ui::Button(disc);
            }
            renderPrimaryActionBtn(
                pal, en ? L"Save changes" : L"保存更改", !dirty || invalid,
                [ctrl, draft_st, snap, parsed_reminder, parsed_periods, cur_sum_u8, cur_lps_u8, cur_task_u8]() mutable {
                  nlohmann::json patch = {
                      {"language", snap.language},
                      {"progress_decimals", snap.progress_decimals},
                      {"segmented_progress", snap.segmented_progress},
                      {"replace_todo", snap.replace_todo},
                      {"auto_open_sidebar", snap.auto_open_sidebar},
                      {"reminder_iterations", parsed_reminder},
                      {"reports_enabled", snap.reports_enabled},
                      {"report_periods_ms", parsed_periods},
                      {"summary_prompt", cur_sum_u8},
                      {"level_prompts", cur_lps_u8},
                      {"task_prompt", cur_task_u8},
                  };
                  auto d = draft_st.peek();
                  d.just_saved = true;
                  draft_st.set(std::move(d));
                  ctrl->savePluginConfig("timeline", std::move(patch));
                });
          });

          // ---- 分区 1：进度显示（语言 / 小数位数 / 分段进度条）----
          el::ui::Box(el::Mod().fillMaxWidth().fixedHeight(1.f).background(pal.border_hairline));
          el::ui::Column(el::Mod().fillMaxWidth().gapSize(12.f), [&]() {
            emitCfgTxt(en ? L"Progress display" : L"进度显示", 14.f, 500, el::Tk::kColorTextPrimary);
            el::ui::Row(el::Mod().fillMaxWidth().gapSize(20.f).alignItems(el::Align::Start), [&]() {
              el::ui::Column(el::Mod().growWeight(1.2f).gapSize(6.f), [&]() {
                renderOptionLabelWithHelp(
                    en ? L"Task and report language" : L"任务与报告语言",
                    en ? L"Applies to new task text and reports. Follow app uses the Harness display language. Follow chat lets the agent choose the language from the conversation."
                       : L"用于新任务文本和报告。跟随应用时使用 Harness 的界面语言，跟随对话时由智能体根据对话选择语言",
                    pal);
                el::ui::Key(tcHash("tl_cfg_lang"), [&]() {
                  el::ui::SelectProps sp;
                  sp.options = &lang_opts;
                  sp.value = utf::utf8ToWide(snap.language);
                  sp.onChange = [mutateDraft](std::wstring v) mutable {
                    mutateDraft([&](TimelineSettingsDraft& d) { d.language = utf::wideToUtf8(v); });
                  };
                  el::ui::Select(sp, el::Mod().fillMaxWidth());
                });
              });

              el::ui::Column(el::Mod().growWeight(0.8f).gapSize(6.f), [&]() {
                renderOptionLabelWithHelp(
                    en ? L"Progress decimal places" : L"进度小数位数",
                    en ? L"Sets the number of decimal places shown for progress." : L"设置进度显示的小数位数",
                    pal);
                el::ui::Key(tcHash("tl_cfg_dec"), [&]() {
                  el::ui::SelectProps sp;
                  sp.options = &dec_opts;
                  sp.value = std::to_wstring(snap.progress_decimals);
                  sp.onChange = [mutateDraft](std::wstring v) mutable {
                    const int dec = (v == L"0") ? 0 : (v == L"1" ? 1 : (v == L"3" ? 3 : 2));
                    mutateDraft([&](TimelineSettingsDraft& d) { d.progress_decimals = std::clamp(dec, 0, 3); });
                  };
                  el::ui::Select(sp, el::Mod().fillMaxWidth());
                });
              });

              el::ui::Column(el::Mod().growWeight(1.f).gapSize(6.f), [&]() {
                renderOptionLabelWithHelp(
                    en ? L"Segmented progress bar" : L"分段进度条",
                    en ? L"Shows completed, active, pending and blocked work as separate parts of the progress bar."
                       : L"在进度条中分别显示已完成、进行中、待开始和已阻塞的工作",
                    pal);
                el::ui::Row(el::Mod().fixedHeight(34.f).alignItems(el::Align::Center), [&]() {
                  el::ui::Key(tcHash("tl_cfg_seg"), [&]() {
                    el::ui::SwitchProps sw;
                    sw.checked = snap.segmented_progress;
                    sw.onChange = [mutateDraft](bool v) mutable {
                      mutateDraft([&](TimelineSettingsDraft& d) { d.segmented_progress = v; });
                    };
                    el::ui::Switch(sw);
                  });
                });
              });
            });
          });

          // ---- 分区 2：任务跟踪（替代待办清单 / 自动打开侧栏 / 提醒更新步数）----
          el::ui::Box(el::Mod().fillMaxWidth().fixedHeight(1.f).background(pal.border_hairline));
          el::ui::Column(el::Mod().fillMaxWidth().gapSize(12.f), [&]() {
            emitCfgTxt(en ? L"Task tracking" : L"任务跟踪", 14.f, 500, el::Tk::kColorTextPrimary);
            el::ui::Row(el::Mod().fillMaxWidth().gapSize(20.f).alignItems(el::Align::Start), [&]() {
              el::ui::Column(el::Mod().growWeight(1.f).gapSize(6.f), [&]() {
                renderOptionLabelWithHelp(
                    en ? L"Replace Todo tools (recommended)" : L"替代待办清单（推荐）",
                    en ? L"Uses Timeline task trees in place of Todo tools in this profile."
                       : L"在当前配置的会话中，用时间线任务树替代待办工具",
                    pal);
                el::ui::Row(el::Mod().fixedHeight(34.f).alignItems(el::Align::Center), [&]() {
                  el::ui::Key(tcHash("tl_cfg_todo"), [&]() {
                    el::ui::SwitchProps sw;
                    sw.checked = snap.replace_todo;
                    sw.onChange = [mutateDraft](bool v) mutable {
                      mutateDraft([&](TimelineSettingsDraft& d) { d.replace_todo = v; });
                    };
                    el::ui::Switch(sw);
                  });
                });
              });

              el::ui::Column(el::Mod().growWeight(1.f).gapSize(6.f), [&]() {
                renderOptionLabelWithHelp(
                    en ? L"Auto-open sidebar" : L"自动打开侧栏",
                    en ? L"Opens the sidebar when the first task tree appears in a session and the window is wider than 768 px. You can still open it from the progress bar."
                       : L"窗口宽度超过 768 像素时，会话中出现第一棵任务树会自动打开侧栏。也可从进度条手动打开。",
                    pal);
                el::ui::Row(el::Mod().fixedHeight(34.f).alignItems(el::Align::Center), [&]() {
                  el::ui::Key(tcHash("tl_cfg_auto"), [&]() {
                    el::ui::SwitchProps sw;
                    sw.checked = snap.auto_open_sidebar;
                    sw.onChange = [mutateDraft](bool v) mutable {
                      mutateDraft([&](TimelineSettingsDraft& d) { d.auto_open_sidebar = v; });
                    };
                    el::ui::Switch(sw);
                  });
                });
              });

              el::ui::Column(el::Mod().growWeight(1.f).gapSize(6.f), [&]() {
                renderOptionLabelWithHelp(
                    en ? L"Task update reminder" : L"提醒智能体更新进度",
                    en ? L"Reminds the agent after this many consecutive steps in a turn without a successful task update."
                       : L"智能体在同一轮中连续这么多步未成功更新任务时，会收到更新提醒",
                    pal);
                el::ui::Row(el::Mod().gapSize(8.f).alignItems(el::Align::Center), [&]() {
                  el::ui::Key(tcHash("tl_cfg_rem"), [&]() {
                    el::ui::InputProps ip;
                    ip.value = snap.reminder_text;
                    ip.invalid = invalid_reminder;
                    ip.onChange = [mutateDraft](std::wstring v) mutable {
                      mutateDraft([&](TimelineSettingsDraft& d) { d.reminder_text = std::move(v); });
                    };
                    el::ui::Input(ip, el::Mod().fixedWidth(84.f));
                  });
                  emitCfgTxt(en ? L"iterations" : L"步", 12.5f, 400, el::Tk::kColorTextSecondary);
                });
              });
            });
          });

          if (invalid) {
            el::ui::Box(
                el::Mod().fillMaxWidth().background(pal.danger.withAlpha(0.06f))
                    .border(pal.danger.withAlpha(0.30f), 1.f).radius(8.f).padding(12.f, 9.f),
                [&]() {
                  const std::wstring err_txt = invalid_reminder
                      ? (en ? L"Use a positive whole number of iterations." : L"步数须为正整数")
                      : (en ? L"Use increasing periods of at least one minute and at most seven days (first level: at most one day). The global prompt must have 1–32,768 characters."
                            : L"间隔须至少一分钟、逐层递增，且不超过七天（第 1 层最多一天）。所有层级的报告要求须为 1–32,768 字符");
                  emitCfgTxt(err_txt, 12.f, 400, el::Tk::kColorDanger);
                });
          }

          // ---- 分区 3：定时报告（总开关 + 1~5 层级递增周期编辑器 + 全局/分层报告提示词）----
          el::ui::Box(el::Mod().fillMaxWidth().fixedHeight(1.f).background(pal.border_hairline));
          el::ui::Column(el::Mod().fillMaxWidth().gapSize(14.f), [&]() {
            emitCfgTxt(en ? L"Timed reports" : L"定时报告", 14.f, 500, el::Tk::kColorTextPrimary);
            el::ui::Column(el::Mod().gapSize(6.f), [&]() {
              renderOptionLabelWithHelp(
                  en ? L"Generate timed reports" : L"生成定时报告",
                  en ? L"Reports are written in the background by the session's model and use extra tokens. Saved reports stay available when this is off."
                     : L"开启后会用当前会话的模型在后台额外生成报告，会消耗额度。关闭后仍可查看已生成的报告",
                  pal);
              el::ui::Key(tcHash("tl_cfg_rep_en"), [&]() {
                el::ui::SwitchProps sw;
                sw.checked = snap.reports_enabled;
                sw.onChange = [mutateDraft](bool v) mutable {
                  mutateDraft([&](TimelineSettingsDraft& d) { d.reports_enabled = v; });
                };
                el::ui::Switch(sw);
              });
            });

            el::ui::Row(el::Mod().fillMaxWidth().gapSize(20.f).alignItems(el::Align::Start), [&]() {
              // 左侧：报告层级周期配置列
              el::ui::Column(el::Mod().fixedWidth(332.f).gapSize(8.f), [&]() {
                renderOptionLabelWithHelp(
                    en ? L"Report hierarchy" : L"报告层级",
                    en ? L"Minimum elapsed intervals must increase. Due work is reported when the session is active; higher levels combine complete reports."
                       : L"每一层的间隔要比上一层长。到了间隔且智能体正在工作时生成一份报告，上一层报告由下一层已生成的报告合并而成",
                    pal);

                // 全局提示词选择卡
                renderHoverSurface(
                    el::LayoutKind::Column,
                    el::Mod().fillMaxWidth().padding(14.f, 11.f).gapSize(3.f).cursorShape(el::CursorShape::Hand),
                    sel_lvl == -1 ? pal.bg_subtle : pal.bg_canvas, pal.bg_hover, 10.f,
                    sel_lvl == -1 ? pal.accent : pal.border_card, 1.f,
                    el::ui::makeClickHandler([draft_st]() mutable {
                      auto d = draft_st.peek();
                      d.selected_level = -1;
                      draft_st.set(std::move(d));
                    }),
                    [&]() {
                      emitCfgTxt(en ? L"Instructions for all levels" : L"所有层级的报告要求", 13.f, 500, el::Tk::kColorTextPrimary);
                      emitCfgTxt(en ? L"Instructions for task progress summaries at every level." : L"每一层报告都会用到这段要求",
                                 11.5f, 400, el::Tk::kColorTextSecondary);
                    });

                // 1~5 层级行
                for (size_t i = 0; i < snap.period_inputs.size(); ++i) {
                  const int idx = static_cast<int>(i);
                  const bool is_sel = (sel_lvl == idx);
                  const el::Color lc = timelineLevelColor(idx, pal);
                  const int64_t shown_ms = (i < parsed_periods.size()) ? parsed_periods[i] : snap.periods_ms[i];
                  const bool can_del = (snap.period_inputs.size() > 1);

                  el::ui::Key(tcHash("tl_cfg_lvl:" + std::to_string(i)), [&]() {
                    el::ui::Row(
                        el::Mod().fillMaxWidth().minSize(0.f, 64.f).padding(10.f, 8.f).gapSize(8.f)
                            .background(is_sel ? pal.bg_subtle : pal.bg_canvas)
                            .border(is_sel ? lc : pal.border_card, 1.f).radius(10.f)
                            .alignItems(el::Align::Center),
                        [&]() {
                          // 点击选择该层以编辑附加提示词
                          el::ui::Row(
                              el::Mod().growWeight(1.f).gapSize(8.f).alignItems(el::Align::Center)
                                  .cursorShape(el::CursorShape::Hand),
                              el::ui::makeClickHandler([draft_st, idx]() mutable {
                                auto d = draft_st.peek();
                                d.selected_level = idx;
                                draft_st.set(std::move(d));
                              }),
                              [&]() {
                                el::ui::Box(
                                    el::Mod().fixedWidth(26.f).fixedHeight(26.f).radius(13.f)
                                        .background(lc.withAlpha(0.12f)).border(lc.withAlpha(0.55f), 0.75f)
                                        .alignItems(el::Align::Center).justifyContent(el::Justify::Center),
                                    [&]() {
                                      emitCfgTxt(std::to_wstring(idx + 1), 11.5f, 600, el::Tk::kColorTextPrimary, {}, true);
                                    });
                                el::ui::Column(el::Mod().gapSize(2.f), [&]() {
                                  emitCfgTxt(formatTimelinePeriod(std::max<int64_t>(kMinuteMs, shown_ms), en),
                                             12.5f, 600, el::Tk::kColorTextPrimary, {}, true);
                                  emitCfgTxt((en ? L"Level " : L"层级 ") + std::to_wstring(idx + 1),
                                             11.f, 400, el::Tk::kColorTextSecondary);
                                });
                              });

                          el::ui::Key(tcHash("tl_cfg_pin:" + std::to_string(i)), [&]() {
                            el::ui::InputProps ip;
                            ip.value = snap.period_inputs[i];
                            ip.size = el::ControlSize::Sm;
                            ip.onChange = [mutateDraft, i](std::wstring v) mutable {
                              mutateDraft([&](TimelineSettingsDraft& d) {
                                if (i < d.period_inputs.size()) {
                                  d.period_inputs[i] = v;
                                  double num = 0.0;
                                  if (parsePositiveDoubleW(v, num)) {
                                    const bool hr = (i < d.period_units.size() && d.period_units[i] == "hour");
                                    d.periods_ms[i] = static_cast<int64_t>(
                                        std::llround(num * static_cast<double>(hr ? kHourMs : kMinuteMs)));
                                  }
                                }
                              });
                            };
                            el::ui::Input(ip, el::Mod().fixedWidth(58.f));
                          });

                          el::ui::Key(tcHash("tl_cfg_pun:" + std::to_string(i)), [&]() {
                            el::ui::SelectProps usp;
                            usp.options = &unit_opts;
                            usp.value = utf::utf8ToWide(i < snap.period_units.size() ? snap.period_units[i] : "minute");
                            usp.size = el::ControlSize::Sm;
                            usp.onChange = [mutateDraft, i](std::wstring v) mutable {
                              const std::string next_u = (v == L"hour") ? "hour" : "minute";
                              mutateDraft([&](TimelineSettingsDraft& d) {
                                if (i < d.period_units.size() && d.period_units[i] != next_u) {
                                  d.period_units[i] = next_u;
                                  d.period_inputs[i] = formatPeriodNumber(d.periods_ms[i], next_u == "hour");
                                }
                              });
                            };
                            el::ui::Select(usp, el::Mod().fixedWidth(72.f));
                          });

                          renderDshTooltip(en ? L"Delete level" : L"删除层级", el::Placement::AboveCenter, [&]() {
                            renderHoverSurface(
                                el::LayoutKind::Row,
                                el::Mod().fixedWidth(28.f).fixedHeight(28.f).alignItems(el::Align::Center)
                                    .justifyContent(el::Justify::Center)
                                    .cursorShape(can_del ? el::CursorShape::Hand : el::CursorShape::Arrow),
                                el::Color(0u), can_del ? pal.danger.withAlpha(0.10f) : el::Color(0u), 7.f,
                                el::Color(0u), 0.f,
                                can_del ? el::ui::makeClickHandler([mutateDraft, i]() mutable {
                                  mutateDraft([&](TimelineSettingsDraft& d) {
                                    if (d.periods_ms.size() <= 1 || i >= d.periods_ms.size()) return;
                                    d.periods_ms.erase(d.periods_ms.begin() + static_cast<ptrdiff_t>(i));
                                    d.period_inputs.erase(d.period_inputs.begin() + static_cast<ptrdiff_t>(i));
                                    d.period_units.erase(d.period_units.begin() + static_cast<ptrdiff_t>(i));
                                    if (i < d.level_prompts.size()) {
                                      d.level_prompts.erase(d.level_prompts.begin() + static_cast<ptrdiff_t>(i));
                                    }
                                    if (d.selected_level == static_cast<int>(i)) d.selected_level = -1;
                                    else if (d.selected_level > static_cast<int>(i)) --d.selected_level;
                                  });
                                }) : el::EventFn{},
                                [&]() { renderDshIcon(DshIcon::Trash, 14.f, can_del ? pal.danger : pal.text_muted); },
                                el::Color(0u), false, !can_del);
                          }, {}, 300, !can_del);
                        });
                  });
                }

                // 添加层级按钮（最多 5 级，默认倍增并上限 7 天）
                const int64_t last_p = parsed_periods.empty() ? kMinuteMs : parsed_periods.back();
                const bool can_add = (snap.periods_ms.size() < 5 && last_p < kHistoryMs && !invalid);
                renderHoverSurface(
                    el::LayoutKind::Row,
                    el::Mod().fillMaxWidth().fixedHeight(44.f).gapSize(6.f).alignItems(el::Align::Center)
                        .justifyContent(el::Justify::Center)
                        .cursorShape(can_add ? el::CursorShape::Hand : el::CursorShape::Arrow),
                    pal.bg_canvas, can_add ? pal.bg_subtle : pal.bg_canvas, 10.f,
                    can_add ? pal.border_card : pal.border_hairline, 1.f,
                    can_add ? el::ui::makeClickHandler([mutateDraft, last_p]() mutable {
                      mutateDraft([&](TimelineSettingsDraft& d) {
                        const int64_t next_ms = std::min<int64_t>(last_p * 2, kHistoryMs);
                        const bool hr = (next_ms >= kHourMs && (next_ms % kHourMs) == 0);
                        d.periods_ms.push_back(next_ms);
                        d.period_units.push_back(hr ? "hour" : "minute");
                        d.period_inputs.push_back(formatPeriodNumber(next_ms, hr));
                        d.level_prompts.push_back({});
                        d.selected_level = static_cast<int>(d.periods_ms.size()) - 1;
                      });
                    }) : el::EventFn{},
                    [&]() {
                      renderDshIcon(DshIcon::PlusThin, 15.f, can_add ? pal.text_secondary : pal.text_muted);
                      emitCfgTxt(en ? L"Add level" : L"添加层级", 12.f, 500,
                                 can_add ? el::Tk::kColorTextSecondary : el::Tk::kColorTextPlaceholder);
                    },
                    el::Color(0u), false, !can_add);
              });

              // 右侧：全局 / 所选层级报告要求编辑器
              el::ui::Column(el::Mod().growWeight(1.f).gapSize(8.f), [&]() {
                const std::wstring cur_prompt = (sel_lvl < 0)
                    ? snap.summary_prompt
                    : (sel_lvl < static_cast<int>(snap.level_prompts.size()) ? snap.level_prompts[static_cast<size_t>(sel_lvl)] : std::wstring{});
                const std::wstring ed_title = (sel_lvl < 0)
                    ? (en ? L"Instructions for all levels" : L"所有层级的报告要求")
                    : ((en ? L"Level " : L"层级 ") + std::to_wstring(sel_lvl + 1) + L" · " +
                       formatTimelinePeriod(std::max<int64_t>(kMinuteMs, parsed_periods[static_cast<size_t>(sel_lvl)]), en) +
                       (en ? L" additional instructions" : L" 附加要求"));

                el::ui::Row(el::Mod().fillMaxWidth().gapSize(8.f).alignItems(el::Align::Center), [&]() {
                  emitCfgTxt(ed_title, 13.5f, 500, el::Tk::kColorTextPrimary, el::Mod().growWeight(1.f));
                  renderDshTooltip(
                      sel_lvl < 0 ? (en ? L"Restore default" : L"恢复默认")
                                  : (en ? L"Clear this level's extra instructions and keep the global prompt."
                                        : L"清除这一层的附加要求，保留所有层级的要求"),
                      el::Placement::AboveEnd,
                      [&]() {
                        el::ui::ButtonProps rb{en ? L"Restore default" : L"恢复默认"};
                        rb.size = el::ControlSize::Sm;
                        rb.onClick = [mutateDraft, sel_lvl]() mutable {
                          mutateDraft([&](TimelineSettingsDraft& d) {
                            if (sel_lvl < 0) d.summary_prompt = utf::utf8ToWide(kDefaultSummaryPrompt);
                            else if (sel_lvl < static_cast<int>(d.level_prompts.size())) d.level_prompts[static_cast<size_t>(sel_lvl)].clear();
                          });
                        };
                        el::ui::Button(rb);
                      }, {}, 300);
                });

                emitCfgTxt(sel_lvl < 0
                               ? (en ? L"Keep progress short and useful. Summaries run in the background with the session's provider and model."
                                     : L"这段要求决定报告侧重什么。报告在后台使用当前会话的提供商和模型生成")
                               : (en ? L"Optional additions to the global prompt. The first level uses task context; higher levels use child summaries."
                                     : L"可选。第 1 层根据对话内容写报告，更高层根据下一层的报告写"),
                           11.5f, 400, el::Tk::kColorTextSecondary);

                el::ui::Key(tcHash("tl_cfg_sp:" + std::to_string(sel_lvl)), [&]() {
                  el::ui::InputProps ip;
                  ip.value = cur_prompt;
                  ip.multiline = true;
                  if (sel_lvl >= 0) {
                    ip.placeholder = en ? L"Optional. Add instructions for this level; the global prompt still applies."
                                        : L"可选。为这一层添加额外要求，所有层级的要求仍然生效";
                  }
                  ip.onChange = [mutateDraft, sel_lvl](std::wstring v) mutable {
                    if (v.size() > kPromptLimit) v.resize(kPromptLimit);
                    mutateDraft([&](TimelineSettingsDraft& d) {
                      if (sel_lvl < 0) d.summary_prompt = std::move(v);
                      else if (sel_lvl < static_cast<int>(d.level_prompts.size())) d.level_prompts[static_cast<size_t>(sel_lvl)] = std::move(v);
                    });
                  };
                  el::ui::Input(ip, el::Mod().fillMaxWidth().minSize(0.f, 220.f).maxSize(10000.f, 340.f));
                });

                el::ui::Row(el::Mod().fillMaxWidth().justifyContent(el::Justify::End), [&]() {
                  emitCfgTxt(formatWithCommas(cur_prompt.size()) + L" / 32,768",
                             11.f, 400, el::Tk::kColorTextSecondary, {}, true);
                });
              });
            });
          });

          // ---- 分区 4：任务编写提示词（taskPrompt + 恢复默认）----
          el::ui::Box(el::Mod().fillMaxWidth().fixedHeight(1.f).background(pal.border_hairline));
          el::ui::Column(el::Mod().fillMaxWidth().gapSize(8.f), [&]() {
            el::ui::Row(el::Mod().fillMaxWidth().gapSize(8.f).alignItems(el::Align::Center), [&]() {
              emitCfgTxt(en ? L"Task writing guidance" : L"任务编写提示词", 14.f, 500, el::Tk::kColorTextPrimary,
                         el::Mod().growWeight(1.f));
              el::ui::ButtonProps rb{en ? L"Restore default" : L"恢复默认"};
              rb.size = el::ControlSize::Sm;
              rb.onClick = [mutateDraft]() mutable {
                mutateDraft([&](TimelineSettingsDraft& d) { d.task_prompt = utf::utf8ToWide(kDefaultTaskPrompt); });
              };
              el::ui::Button(rb);
            });
            emitCfgTxt(en ? L"Controls task titles, descriptions and detailed progress through the task-writing tool description."
                          : L"智能体写任务标题、说明和进展时会参考这段要求",
                       11.5f, 400, el::Tk::kColorTextSecondary);
            el::ui::Key(tcHash("tl_cfg_tp"), [&]() {
              el::ui::InputProps ip;
              ip.value = snap.task_prompt;
              ip.multiline = true;
              ip.onChange = [mutateDraft](std::wstring v) mutable {
                if (v.size() > kPromptLimit) v.resize(kPromptLimit);
                mutateDraft([&](TimelineSettingsDraft& d) { d.task_prompt = std::move(v); });
              };
              el::ui::Input(ip, el::Mod().fillMaxWidth().minSize(0.f, 96.f).maxSize(10000.f, 220.f));
            });
            el::ui::Row(el::Mod().fillMaxWidth().justifyContent(el::Justify::End), [&]() {
              emitCfgTxt(formatWithCommas(snap.task_prompt.size()) + L" / 32,768",
                         11.f, 400, el::Tk::kColorTextSecondary, {}, true);
            });
          });
        });
  });
}

}  // namespace dsh::ui
