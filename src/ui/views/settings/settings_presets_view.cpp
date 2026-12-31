#include "ui/views/settings/settings_views.h"

#include "agent/preset_registry.h"
#include "base/utf.h"
#include "ui/widgets/view_common.h"

#include <memory>
#include <functional>
#include <string>
#include <vector>

namespace dsh::ui {

namespace {

struct DashedCreatorBtnVisual : el::VisualBase {
  el::Color bg;
  el::Color border;
  float radius = 12.f;
};

void drawDashedCreatorBtn(const void* vp, el::Canvas& c) {
  const auto& v = *static_cast<const DashedCreatorBtnVisual*>(vp);
  if (v.bg.a() > 0) {
    c.fillRoundRect(v.bounds, v.radius, v.bg);
  }
  c.strokeRoundRectDashed(v.bounds, el::Corners(v.radius), v.border, 1.f, 5.f, 4.f);
}

struct ExampleTaskCard {
  const wchar_t* title_zh;
  const wchar_t* title_en;
  const wchar_t* prompt_zh;
  const wchar_t* prompt_en;
  const wchar_t* expected_zh;
  const wchar_t* expected_en;
};

struct BuiltInGuideCopy {
  const char* id;
  const wchar_t* name_zh;
  const wchar_t* name_en;
  const wchar_t* intro_zh;
  const wchar_t* intro_en;
  const wchar_t* explanation_md_zh;
  const wchar_t* explanation_md_en;
  std::vector<ExampleTaskCard> examples;
};

const BuiltInGuideCopy* findBuiltInGuide(std::string_view id) {
  static const std::vector<BuiltInGuideCopy> kGuides = {
      {
          "standard",
          L"传统模式",
          L"Legacy mode",
          L"新建任务时可在「高级设置」中开启传统模式，Agent 直接调用工具读写文件、执行命令。",
          L"Enable Legacy mode in Advanced settings to let the agent call tools directly for files and commands.",
          L"### 工作方式\n\n"
          L"Agent 直接调用工具来读写文件、检索资料、导航代码符号（LSP）并执行三级容错终端命令（PowerShell 7 → 5.1 → cmd）。"
          L"包含保序并发工具批次调度、Skills 技能按需加载、Plan 实施计划评审、长周期 Goal 自动续航、异步子智能体团队与自动上下文压缩。\n\n"
          L"对于 DSH 定制问题以及你要求的插件或预设工作，内置 `dsh-doc` 技能引导 Agent 按原生规范生成配置；仅在与任务相关时按需加载。\n\n"
          L"### 什么时候选\n\n"
          L"日常编程、文件处理、代码审查与资料整理都可以从这里开始。传统模式同样能够编写脚本、并行读取分析并批量处理文件。",
          L"### How it works\n\n"
          L"The agent directly invokes tools to read/edit files, search, query LSP symbols, and run shell commands with automatic bounded read-only parallelism. "
          L"Includes Skills, Plan mode review, autonomous multi-round Goals, async subagent teams, and context compaction.\n\n"
          L"### When to choose it\n\n"
          L"Use Legacy mode for workflows that depend on direct tool calls, including everyday coding and file processing.",
          {
              {
                  L"修复一个问题",
                  L"Fix a bug",
                  L"搜索表单连续提交两次后结果会消失。请定位原因、修复问题并运行相关测试，最后说明原因和修改内容。",
                  L"Find out why submitting the search form twice makes results disappear. Fix it, run relevant tests, and explain the root cause.",
                  L"预期产出：代码修改、相关测试验证结果，以及问题根因说明。",
                  L"Expected output: a verified code fix, test results, and a root-cause explanation.",
              },
              {
                  L"整理项目资料",
                  L"Organize project notes",
                  L"阅读项目中的 Markdown 文档，整理已经达成的架构结论和仍待确认的问题，并附上对应文件链接。",
                  L"Read the Markdown notes in this project and summarize agreed decisions and open questions with source file links.",
                  L"预期产出：一份带来源引用的结构化总结，方便回到原文核对。",
                  L"Expected output: a structured summary with source references.",
              },
          },
      },
      {
          "ptc",
          L"智能体模式",
          L"Agent mode",
          L"新建任务时默认使用「智能体模式」，说明输入文件范围、处理规则和输出格式。编排程序由 Agent 自动编写。",
          L"Agent mode is the default for new tasks. Specify input files, processing rules, and output format; the agent writes the program.",
          L"### 怎样调用工具\n\n"
          L"智能体模式基于 Programmatic Tool Calling：Agent 通过 `run_code` 编写沙箱化的可擦除 TypeScript 程序，"
          L"通过 `await tools.*` 调用生成的 SDK 发起操作。程序内可直接组织循环、条件判断、`try/catch` 容错，以及通过 `Promise.all` 发起最高 10 路只读并发调用。\n\n"
          L"### 哪些结果交给模型\n\n"
          L"工具返回的结构化数据先进入本地沙箱内存完成筛选、统计或合并，**仅将传给 `inspect(...)` 的最终摘要或图片返回给大模型**。"
          L"程序中的每一次嵌套工具调用仍完整写入轨迹日志，也严格受沙箱策略与工具审批约束。\n\n"
          L"### 与传统模式的区别\n\n"
          L"传统模式直接向模型暴露各个独立工具，适合常规交互式研发；PTC 让模型用一段程序在单轮内批量编排上百次工具调用并隔离海量中间数据，大幅节省多轮推理往返与上下文 Token。",
          L"### How tools are called\n\n"
          L"PTC stands for Programmatic Tool Calling. The agent writes sandboxed erasable TypeScript programs in `run_code` calling the generated `tools.*` SDK "
          L"with `await`, loops, conditionals, `try/catch`, and `Promise.all` concurrent read-only batches.\n\n"
          L"### What reaches the model\n\n"
          L"Tool results arrive in sandbox RAM first for filtering and aggregation; only values or images passed to `inspect(...)` enter model context, while every nested sub-call remains logged and governed by permissions.",
          {
              {
                  L"批量检查配置文件",
                  L"Validate configuration files in batch",
                  L"检查 configs/ 下所有 JSON 文件，按照 schema.json 找出缺失字段和不合法的值。每个问题写成 CSV 中的一行；读取失败的文件也记入报告并继续检查其余文件，保留原文件不变。",
                  L"Check all JSON files under configs/ against schema.json for missing required fields and invalid values. Save a CSV report with one row per issue while continuing past unreadable files.",
                  L"预期产出：问题汇总与 CSV 报告。程序可并发读取多份文件并在内存中完成校验聚合。",
                  L"Expected output: an issue summary and CSV report aggregated in-program before reaching the model.",
              },
              {
                  L"汇总高频错误日志",
                  L"Summarize high-frequency error logs",
                  L"分析 logs/ 下的全部日志文件，按服务名和错误类型统计出现次数，列出出现最多的十类错误并每类保留一条示例，完整统计另存为 CSV。",
                  L"Analyze all log files under logs/, group errors by service and error type, show the top 10 most frequent groups with one example each, and save full counts to CSV.",
                  L"预期产出：Top 10 高频错误摘要与完整统计 CSV，海量原始日志仅在程序内存中聚合，不污染对话上下文。",
                  L"Expected output: top 10 error groups and a full count CSV without flooding context with raw logs.",
              },
          },
      },
      {
          "minimal",
          L"极简模式",
          L"Minimal mode",
          L"新建任务时选择「极简模式」。做对照测试时，保持模型、权限、任务输入和工作区起始状态一致。",
          L"Choose Minimal mode for baseline comparisons while keeping model, permissions, input, and workspace state constant.",
          L"### 保留哪些能力\n\n"
          L"仅提供持久终端 Shell（Windows 为 `pwsh`，macOS/Linux 为 `bash`，跨命令保留工作目录与环境变量）和图像读取工具（`read_image`），并使用固定精简系统提示词。读取图片需要支持图片输入的视觉模型。"
          L"上下文压力达到阈值时自动压缩较早历史；Agent 空闲时可输入 `/compact` 手动压缩。"
          L"内置极简预设不加载 `AGENTS.md`、不注入 Skills 目录，也不启用 Plan 模式。\n\n"
          L"### 什么时候选\n\n"
          L"适合作为模型基础能力实验与对照测试的纯粹基线。Agent 仍能通过终端命令读写文件、运行脚本，但缺少管理长任务的内置辅助工具。工具少并不代表对新手更容易。",
          L"### What is included\n\n"
          L"Provides only a persistent shell tool (`pwsh` on Windows, `bash` on macOS/Linux, preserving working directory and environment across calls) and `read_image` (on vision models) with a fixed minimal system prompt. "
          L"Older history auto-compacts under context pressure, and `/compact` remains available when idle. "
          L"Does not load `AGENTS.md`, Skills, or Plan mode.\n\n"
          L"### When to choose it\n\n"
          L"Use it as a clean baseline for model evaluation and A/B comparisons.",
          {
              {
                  L"对比基础修复表现",
                  L"Compare baseline bug-fix performance",
                  L"运行这个项目的测试，找出失败原因，做最小修复，再运行相关测试并报告结果。",
                  L"Run the tests for this project, find the cause of the failure, make the smallest fix, and re-run the tests.",
                  L"分别用传统模式和极简模式从相同工作区状态执行该任务，对比完成情况、终端调用次数和最终修改。",
                  L"Run the same task in Legacy and Minimal modes from the same starting state to compare tool usage and outcomes.",
              },
          },
      },
      {
          "chat",
          L"聊天模式",
          L"Chat mode",
          L"新建任务或继续导入的官网对话时选择「聊天模式」，专注直接问答、写作、分析与联网检索，不读写本地文件。",
          L"Choose Chat mode for direct Q&A, writing, brainstorming, and web research without touching local workspace files.",
          L"### 工作方式\n\n"
          L"聊天模式采用面向通用对话的独立人设与精简上下文，**不注入工作区目录、终端环境与开发技能**，仅保留联网搜索（`web_search`）与网页抓取（`web_fetch`）能力。\n\n"
          L"### 什么时候选\n\n"
          L"适合知识问答、文档润色、思路头脑风暴、资料查证，以及无缝承接从 DeepSeek 官网导入的历史对话。",
          L"### How it works\n\n"
          L"Chat mode uses a focused conversational persona without workspace paths, shell context, or developer skills, exposing only web search (`web_search`) and web fetch (`web_fetch`).\n\n"
          L"### When to choose it\n\n"
          L"Ideal for general Q&A, writing, analysis, web research, and continuing conversations imported from DeepSeek Chat.",
          {
              {
                  L"快速调研技术方案",
                  L"Quick technical research",
                  L"对比 SQLite WAL 模式与 DuckDB 在本地桌面端分析场景下的并发读写和内存表现，给出选型建议。",
                  L"Compare SQLite WAL mode and DuckDB for local desktop analytics across concurrency and memory footprint, and recommend when to use each.",
                  L"预期产出：结构清晰的技术对比与选型结论，不触碰本地代码仓库。",
                  L"Expected output: a structured comparison and recommendation without modifying workspace files.",
              },
              {
                  L"润色文档与方案",
                  L"Polish a design memo",
                  L"请帮我把下面这段产品更新说明润色得更简洁专业，保留关键变化并分成「新功能」「体验优化」「修复」三段。",
                  L"Polish these release notes to be crisp and professional, grouped into New Features, Improvements, and Fixes.",
                  L"预期产出：可直接发布的清晰中英文更新说明。",
                  L"Expected output: publication-ready release notes.",
              },
          },
      },
  };

  for (const auto& g : kGuides) {
    if (id == g.id) return &g;
  }
  return nullptr;
}

void renderPresetCard(const std::shared_ptr<AppController>& ctrl,
                      const agent::AgentPresetDescriptor& row,
                      const std::string& effective_default_id,
                      const DshPalette& pal,
                      el::State<std::string> guide_preset_id,
                      el::State<std::wstring> guide_tab,
                      el::State<std::string> viewed_preset_id) {
  const bool en = ctrl->isEnglish();
  const bool is_default = (!row.isBroken() && row.id == effective_default_id);
  const bool is_broken = row.isBroken();
  const std::wstring disp_name = utf::utf8ToWide(en ? row.name_en : row.name_zh);
  const std::wstring disp_desc =
      utf::utf8ToWide((en ? row.desc_en : row.desc_zh).empty()
                          ? std::string(en ? "No description." : "暂无描述。")
                          : (en ? row.desc_en : row.desc_zh));
  const auto* guide = row.isBuiltIn() ? findBuiltInGuide(row.id) : nullptr;

  auto card_hover = el::ui::UseState(false);

  const el::Color card_bg =
      is_default ? pal.bg_module_platform
                 : (card_hover.get() && !is_broken ? pal.bg_hover : pal.bg_elevated);
  const el::Color border_col =
      is_broken ? pal.danger : (is_default ? pal.border_selected : pal.border_l4);
  const float border_w = is_default ? 1.f : 0.5f;

  el::ui::Column(
      el::Mod()
          .growWeight(1.f)
          .fillMaxHeight()
          .background(card_bg)
          .border(border_col, border_w)
          .radius(20.f)
          .clipContent(),
      [&]() {
        // 卡片上半部可点击主体 (.cardMain)：悬停提示当前默认态，点击设为新任务默认预设
        renderDshTooltip(
            is_default ? ctrl->tr(L"新任务默认", L"New task default")
                       : ctrl->tr(L"设为新任务默认", L"Set as default for new tasks"),
            el::Placement::AboveCenter,
            [&]() {
        el::ui::Column(
            el::Mod()
                .fillMaxWidth()
                .growWeight(1.f)
                .padding(16.f, 14.f, 16.f, 12.f)
                .gapSize(10.f)
                .cursorShape((is_default || is_broken) ? el::CursorShape::Arrow : el::CursorShape::Hand),
            [ctrl, id = row.id, is_default, is_broken, card_hover](el::Event& ev) mutable {
              if (ev.type == el::EventType::PointerEnter) {
                card_hover.set(true);
                return false;
              }
              if (ev.type == el::EventType::PointerLeave) {
                card_hover.set(false);
                return false;
              }
              if (!is_default && !is_broken && ev.type == el::EventType::PointerDown && ev.button == 0) {
                ctrl->setDefaultAgentPreset(id);
                return true;
              }
              return false;
            },
            [&]() {
              // 头部行：左（模式名称 + 状态胶囊 Tag）+ 右（等宽 preset id）
              el::ui::Row(el::Mod().fillMaxWidth().gapSize(10.f).alignItems(el::Align::Center), [&]() {
                el::ui::Row(el::Mod().growWeight(1.f).gapSize(6.f).alignItems(el::Align::Center), [&]() {
                  el::FontSpec nf = el::Tok::font(el::Tk::kFontBase);
                  nf.size = 15.f;
                  nf.weight = 500;
                  el::ui::TextProps np{disp_name, el::Tk::kFontBase, el::Tk::kColorTextPrimary};
                  np.fontSpec = &nf;
                  np.maxLines = 1;
                  np.ellipsis = true;
                  el::ui::Text(np);

                  if (is_broken) {
                    const std::wstring broken_tip = utf::utf8ToWide(row.broken_reason);
                    el::ui::TooltipProps btip;
                    btip.text = broken_tip;
                    btip.placement = el::Placement::BelowStart;
                    btip.maxWidth = 340.f;
                    btip.showAfter = 180;
                    btip.showArrow = false;
                    el::ui::Tooltip(btip, [&]() {
                      el::ui::TagProps tag;
                      tag.text = ctrl->tr(L"加载失败", L"Failed to load");
                      tag.type = 3;  // Danger
                      tag.effect = el::ui::TagEffect::Dark;
                      tag.round = true;
                      tag.size = el::ControlSize::Sm;
                      el::ui::Tag(tag);
                    });
                  }
                  if (is_default) {
                    el::ui::Box(
                        el::Mod()
                            .background(pal.btn_primary_fill)
                            .radius(999.f)
                            .padding(8.f, 2.f)
                            .alignItems(el::Align::Center),
                        [&]() {
                          el::FontSpec tf = el::Tok::font(el::Tk::kFontBase);
                          tf.size = 11.f;
                          tf.weight = 500;
                          el::ui::TextProps tp{ctrl->tr(L"新任务默认", L"New task default"),
                                               el::Tk::kFontBase, el::Tk::kColorBgPage};
                          tp.fontSpec = &tf;
                          el::ui::Text(tp);
                        });
                  } else {
                    el::ui::TagProps tag;
                    tag.text = row.isBuiltIn() ? ctrl->tr(L"内置", L"Built-in")
                                               : ctrl->tr(L"自定义", L"Custom");
                    tag.type = 0;
                    tag.effect = el::ui::TagEffect::Plain;
                    tag.round = true;
                    tag.size = el::ControlSize::Sm;
                    el::ui::Tag(tag);
                  }
                });

                const std::wstring wid = utf::utf8ToWide(row.id);
                el::FontSpec idf = el::Tok::font(el::Tk::kFontMono);
                idf.size = 11.f;
                el::ui::TextProps idp{wid, el::Tk::kFontMono, el::Tk::kColorTextPlaceholder};
                idp.fontSpec = &idf;
                idp.maxLines = 1;
                idp.ellipsis = true;
                el::ui::Text(idp);
              });

              // 描述区：固定在标题下方起排，最多 4 行截断，悬停气泡展示全文
              el::ui::TooltipProps dtip;
              dtip.text = disp_desc;
              dtip.placement = el::Placement::BelowCenter;
              dtip.maxWidth = 360.f;
              dtip.showAfter = 420;
              dtip.showArrow = false;
              dtip.disabled = disp_desc.size() < 36;
              el::ui::Tooltip(dtip, [&]() {
                el::FontSpec df = el::Tok::font(el::Tk::kFontBase);
                df.size = 13.f;
                el::ui::TextProps dp{disp_desc, el::Tk::kFontBase, el::Tk::kColorTextSecondary};
                dp.fontSpec = &df;
                dp.maxLines = 4;
                dp.ellipsis = true;
                el::ui::Text(dp, el::Mod().fillMaxWidth());
              });

              // 弹性留白沉底：确保同一行两张卡片的底栏分割线严格水平对齐
              el::ui::Box(el::Mod().growWeight(1.f));
            });
            },
            {}, 500, is_broken);

        // 底部分割线与操作栏 (.cardFoot)
        renderSettingsHairline(pal);
        el::ui::Row(
            el::Mod().fillMaxWidth().padding(10.f, 5.f).gapSize(4.f).alignItems(el::Align::Center),
            [&]() {
              if (guide != nullptr) {
                el::ui::ButtonProps exp_btn;
                exp_btn.label = ctrl->tr(L"模式说明", L"Mode details");
                exp_btn.type = el::ui::ButtonType::Text;
                exp_btn.size = el::ControlSize::Sm;
                exp_btn.onClick = [guide_preset_id, guide_tab, id = row.id]() mutable {
                  guide_tab.set(L"explanation");
                  guide_preset_id.set(id);
                };
                el::ui::Button(exp_btn);

                el::ui::ButtonProps use_btn;
                use_btn.label = ctrl->tr(L"如何使用", L"How to use");
                use_btn.type = el::ui::ButtonType::Text;
                use_btn.size = el::ControlSize::Sm;
                use_btn.onClick = [guide_preset_id, guide_tab, id = row.id]() mutable {
                  guide_tab.set(L"usage");
                  guide_preset_id.set(id);
                };
                el::ui::Button(use_btn);
              }

              el::ui::Box(el::Mod().growWeight(1.f));

              // 右侧只读配置查看器触发按钮（损坏预设同样可点击查看原始错误配置）
              el::ui::TooltipProps vtip;
              vtip.text = ctrl->tr(L"查看配置", L"View configuration");
              vtip.placement = el::Placement::AboveCenter;
              vtip.showAfter = 220;
              vtip.showArrow = false;
              el::ui::Tooltip(vtip, [&]() {
                renderSmallIconBtn(
                    28.f,
                    [&]() { renderDshIcon(DshIcon::Eye, 14.5f, pal.text_muted); },
                    [viewed_preset_id, id = row.id]() mutable { viewed_preset_id.set(id); });
              });
            });
      });
}

void renderPresetGrid(const std::shared_ptr<AppController>& ctrl,
                      const std::vector<agent::AgentPresetDescriptor>& rows,
                      const std::string& effective_default_id,
                      const DshPalette& pal,
                      el::State<std::string> guide_preset_id,
                      el::State<std::wstring> guide_tab,
                      el::State<std::string> viewed_preset_id) {
  el::ui::Column(el::Mod().fillMaxWidth().gapSize(12.f), [&]() {
    for (size_t i = 0; i < rows.size(); i += 2) {
      el::ui::Key(std::hash<std::string>{}("preset_row:" + rows[i].id), [&]() {
        el::ui::Row(
            el::Mod().fillMaxWidth().gapSize(12.f).alignItems(el::Align::Stretch),
            [&]() {
              renderPresetCard(ctrl, rows[i], effective_default_id, pal,
                               guide_preset_id, guide_tab, viewed_preset_id);
              if (i + 1 < rows.size()) {
                renderPresetCard(ctrl, rows[i + 1], effective_default_id, pal,
                                 guide_preset_id, guide_tab, viewed_preset_id);
              } else {
                el::ui::Box(el::Mod().growWeight(1.f));
              }
            });
      });
    }
  });
}

}  // namespace

void renderSettingsPresetsSection(const std::shared_ptr<AppController>& ctrl, const DshPalette& pal) {
  const bool en = ctrl->isEnglish();
  const bool coding_tools = ctrl->config().show_code_work_view;
  const std::string effective_default = ctrl->defaultAgentPreset();
  const bool legacy_enabled = ctrl->config().legacy_enabled.value_or(false);
  const bool chat_is_default = effective_default == "chat";
  const bool chat_visible = ctrl->config().chat_enabled.value_or(false) || chat_is_default;
  const auto all_rows = agent::AgentPresetRegistry::shared().listOffered(
      coding_tools, legacy_enabled, chat_visible, chat_is_default);

  std::vector<agent::AgentPresetDescriptor> builtin_rows;
  std::vector<agent::AgentPresetDescriptor> custom_rows;
  for (const auto& r : all_rows) {
    if (r.isBuiltIn()) builtin_rows.push_back(r);
    else custom_rows.push_back(r);
  }

  auto guide_preset_id = el::ui::UseState(std::string{});
  auto guide_tab = el::ui::UseState(std::wstring{L"explanation"});
  auto viewed_preset_id = el::ui::UseState(std::string{});
  auto creator_btn_hover = el::ui::UseState(false);
  auto advanced_open = el::ui::UseState(false);

  el::ui::Column(el::Mod().fillMaxWidth().gapSize(22.f), [&]() {
    // 1) 分区头部（标题 + 导语）
    el::ui::Column(el::Mod().fillMaxWidth().gapSize(4.f), [&]() {
      el::FontSpec tf = el::Tok::font(el::Tk::kFontBase);
      tf.size = 16.f;
      tf.weight = 600;
      el::ui::TextProps tp{ctrl->tr(L"会话模式", L"Session modes"), el::Tk::kFontBase, el::Tk::kColorTextPrimary};
      tp.fontSpec = &tf;
      el::ui::Text(tp);

      el::FontSpec inf = el::Tok::font(el::Tk::kFontBase);
      inf.size = 14.f;
      el::ui::TextProps ip{
          ctrl->tr(L"选择新任务的默认模式。有多个模式可选时，你可以在发送第一条消息前切换。",
                   L"Choose the default mode for new tasks. If several modes are available, you can switch before sending the first message."),
          el::Tk::kFontBase,
          el::Tk::kColorTextSecondary};
      ip.fontSpec = &inf;
      el::ui::Text(ip, el::Mod().fillMaxWidth());
    });

    // 2) 「内置」分组
    if (!builtin_rows.empty()) {
      el::ui::Column(el::Mod().fillMaxWidth().gapSize(10.f), [&]() {
        el::ui::Row(el::Mod().fillMaxWidth().gapSize(8.f).alignItems(el::Align::Center), [&]() {
          el::FontSpec gf = el::Tok::font(el::Tk::kFontBase);
          gf.size = 12.f;
          gf.weight = 500;
          el::ui::TextProps gp{ctrl->tr(L"内置", L"Built-in"), el::Tk::kFontBase, el::Tk::kColorTextPlaceholder};
          gp.fontSpec = &gf;
          el::ui::Text(gp);
          el::ui::Box(el::Mod().growWeight(1.f));
          el::ui::ButtonProps adv_btn;
          adv_btn.label = ctrl->tr(L"高级设置", L"Advanced settings");
          adv_btn.type = el::ui::ButtonType::Text;
          adv_btn.size = el::ControlSize::Sm;
          adv_btn.onClick = [advanced_open]() mutable { advanced_open.set(!advanced_open.get()); };
          el::ui::Button(adv_btn);
        });

        if (advanced_open.get()) {
          const bool chat_on = chat_visible;
          // 错误优先于常规说明展示：默认保护提示与保存失败提示按控制器状态切换
          const ChatModeError chat_err = ctrl->chatModeError();
          const ChatModeError legacy_err = ctrl->legacySaveError();
          el::ui::Column(
              el::Mod().fillMaxWidth().background(pal.bg_surface).border(pal.border_hairline, 0.5f).radius(12.f).gapSize(0.f),
              [&]() {
                auto renderSwitchRow = [&](std::wstring_view title, std::wstring_view hint, bool checked,
                                           std::function<void(bool)> on_change) {
                  el::ui::Row(el::Mod().fillMaxWidth().padding(14.f, 10.f).gapSize(12.f).alignItems(el::Align::Center),
                              [&]() {
                                el::ui::Column(el::Mod().growWeight(1.f).gapSize(3.f), [&]() {
                                  el::FontSpec hf = el::Tok::font(el::Tk::kFontBase);
                                  hf.size = 13.f;
                                  hf.weight = 500;
                                  el::ui::TextProps tp{title, el::Tk::kFontBase, el::Tk::kColorTextPrimary};
                                  tp.fontSpec = &hf;
                                  el::ui::Text(tp);
                                  el::FontSpec df = el::Tok::font(el::Tk::kFontBase);
                                  df.size = 12.f;
                                  el::ui::TextProps dp{hint, el::Tk::kFontBase, el::Tk::kColorTextSecondary};
                                  dp.fontSpec = &df;
                                  dp.wrap = true;
                                  el::ui::Text(dp, el::Mod().fillMaxWidth());
                                });
                                el::ui::SwitchProps sw;
                                sw.checked = checked;
                                sw.onChange = std::move(on_change);
                                el::ui::Switch(sw);
                              });
                };
                renderSwitchRow(
                    ctrl->tr(L"启用聊天模式", L"Enable Chat mode"),
                    chat_err == ChatModeError::SaveFailed
                        ? ctrl->tr(L"无法保存聊天模式设置，请重试",
                                   L"Could not save the Chat mode setting. Try again.")
                        : (chat_err == ChatModeError::DefaultProtected || chat_is_default
                               ? ctrl->tr(L"请先选择其他默认模式，再关闭聊天模式",
                                          L"Choose another default mode before turning off Chat.")
                               : ctrl->tr(L"启用后，可在新任务中选择聊天模式。",
                                          L"When enabled, you can select Chat mode for new tasks.")),
                    chat_on, [ctrl](bool next) { ctrl->setChatModeEnabled(next); });
                el::ui::Box(el::Mod().fillMaxWidth().fixedHeight(0.5f).background(pal.border_hairline), []() {});
                renderSwitchRow(
                    ctrl->tr(L"启用传统模式（原标准模式）", L"Enable legacy mode (formerly Standard mode)"),
                    legacy_err == ChatModeError::SaveFailed
                        ? ctrl->tr(L"无法保存传统模式设置，请重试",
                                   L"Could not save the legacy mode setting. Try again.")
                        : ctrl->tr(L"启用后，可在新任务中选择传统模式。",
                                   L"When enabled, you can select Legacy mode for new tasks."),
                    legacy_enabled, [ctrl](bool next) { ctrl->setLegacyPresetsEnabled(next); });
              });
        }

        renderPresetGrid(ctrl, builtin_rows, effective_default, pal,
                         guide_preset_id, guide_tab, viewed_preset_id);
      });
    }

    // 3) 「自定义」分组（有自定义预设或存在可用创造模式时显示）
    const bool has_creator = agent::AgentPresetRegistry::shared().isHealthySelectable("ptc", coding_tools);
    if (!custom_rows.empty() || has_creator) {
      el::ui::Column(el::Mod().fillMaxWidth().padding(0.f, 4.f, 0.f, 0.f).gapSize(10.f), [&]() {
        el::FontSpec gf = el::Tok::font(el::Tk::kFontBase);
        gf.size = 12.f;
        gf.weight = 500;
        el::ui::TextProps gp{ctrl->tr(L"自定义", L"Custom"), el::Tk::kFontBase, el::Tk::kColorTextPlaceholder};
        gp.fontSpec = &gf;
        el::ui::Text(gp);

        if (!custom_rows.empty()) {
          renderPresetGrid(ctrl, custom_rows, effective_default, pal,
                           guide_preset_id, guide_tab, viewed_preset_id);
        }

        if (has_creator) {
          // 44px 虚线圆角创造引导入口 (.creatorButton)
          auto dv = std::make_shared<DashedCreatorBtnVisual>();
          dv->bg = creator_btn_hover.get() ? pal.bg_hover : el::Color(0u);
          dv->border = pal.border_card;
          dv->radius = 12.f;

          el::EmitSpec es{};
          es.visual = dv;
          es.draw = drawDashedCreatorBtn;
          es.layout = el::LayoutKind::Row;
          es.hitTestable = true;
          es.onEvent = [ctrl, creator_btn_hover](el::Event& ev) mutable -> bool {
            if (ev.type == el::EventType::PointerEnter) {
              creator_btn_hover.set(true);
              return false;
            }
            if (ev.type == el::EventType::PointerLeave) {
              creator_btn_hover.set(false);
              return false;
            }
            if (ev.type == el::EventType::PointerDown && ev.button == 0) {
              ctrl->startCreatorDraft();
              return true;
            }
            return false;
          };

          el::Emit(
              es,
              el::Mod()
                  .fillMaxWidth()
                  .fixedHeight(44.f)
                  .gapSize(6.f)
                  .alignItems(el::Align::Center)
                  .justifyContent(el::Justify::Center)
                  .cursorShape(el::CursorShape::Hand),
              [&]() {
                renderVecIcon(L"plus", 14.f, pal.text_primary);
                el::FontSpec cf = el::Tok::font(el::Tk::kFontBase);
                cf.size = 14.f;
                el::ui::TextProps cp{
                    ctrl->tr(L"让 Agent 创建会话模式", L"Let the agent create a session mode"),
                    el::Tk::kFontBase,
                    el::Tk::kColorTextPrimary};
                cp.fontSpec = &cf;
                el::ui::Text(cp);
              });
        }
      });
    }
  });

  // 4) 模式说明与使用示例弹窗 (PresetGuideDialog —— 只读，绝不改动默认预设)
  const BuiltInGuideCopy* active_guide =
      guide_preset_id.get().empty() ? nullptr : findBuiltInGuide(guide_preset_id.get());
  el::ui::DialogProps gp;
  gp.title = active_guide ? std::wstring_view(en ? active_guide->name_en : active_guide->name_zh)
                          : std::wstring_view{};
  gp.width = 640.f;
  gp.closeOnClickModal = true;
  gp.onClose = [guide_preset_id]() mutable { guide_preset_id.set(std::string{}); };
  el::ui::Dialog(
      gp,
      [&]() {
        if (!active_guide) return;
        el::ui::Column(el::Mod().fillMaxWidth().gapSize(14.f), [&]() {
          el::FontSpec inf = el::Tok::font(el::Tk::kFontBase);
          inf.size = 13.5f;
          el::ui::TextProps ip{en ? active_guide->intro_en : active_guide->intro_zh,
                               el::Tk::kFontBase, el::Tk::kColorTextSecondary};
          ip.fontSpec = &inf;
          el::ui::Text(ip, el::Mod().fillMaxWidth());

          const std::vector<el::ui::SegmentedOption> seg_opts = {
              {L"explanation", std::wstring(ctrl->tr(L"模式说明", L"Mode details"))},
              {L"usage", std::wstring(ctrl->tr(L"如何使用", L"How to use"))},
          };
          el::ui::SegmentedProps sp;
          sp.value = guide_tab.get();
          sp.options = &seg_opts;
          sp.block = true;
          sp.onChange = [guide_tab](std::wstring v) mutable { guide_tab.set(std::move(v)); };
          el::ui::Segmented(sp, el::Mod().fillMaxWidth());

          // 双标签独立 Key 隔离滚动位置，避免切换标签串扰滚动条
          const bool is_usage = (guide_tab.get() == L"usage");
          el::ui::Key(is_usage ? 0x50475553u : 0x50474558u, [&]() {
          el::ui::Scroll(el::ui::ScrollProps{}, el::Mod().fillMaxWidth().fixedHeight(420.f), [&]() {
            if (is_usage) {
              el::ui::Column(el::Mod().fillMaxWidth().padding(0.f, 4.f, 6.f, 4.f).gapSize(18.f), [&]() {
                for (size_t idx = 0; idx < active_guide->examples.size(); ++idx) {
                  const auto& ex = active_guide->examples[idx];
                  const std::wstring ex_prompt = en ? ex.prompt_en : ex.prompt_zh;
                  el::ui::Key(static_cast<uint64_t>(idx + 500), [&]() {
                    el::ui::Column(el::Mod().fillMaxWidth().gapSize(8.f), [&]() {
                      el::ui::Row(el::Mod().fillMaxWidth().gapSize(8.f).alignItems(el::Align::Center), [&]() {
                        el::FontSpec tf = el::Tok::font(el::Tk::kFontBase);
                        tf.size = 15.f;
                        tf.weight = 600;
                        el::ui::TextProps tp{en ? ex.title_en : ex.title_zh,
                                             el::Tk::kFontBase, el::Tk::kColorTextPrimary};
                        tp.fontSpec = &tf;
                        el::ui::Text(tp);

                        el::ui::TagProps etag;
                        etag.text = ctrl->tr(L"示例任务", L"Example task");
                        etag.effect = el::ui::TagEffect::Light;
                        etag.round = true;
                        etag.size = el::ControlSize::Sm;
                        el::ui::Tag(etag);

                        el::ui::Box(el::Mod().growWeight(1.f));

                        renderDshTooltip(
                            ctrl->tr(L"复制示例提示词", L"Copy prompt"),
                            el::Placement::AboveCenter,
                            [&]() {
                              renderSmallIconBtn(
                                  26.f,
                                  [&]() { renderDshIcon(DshIcon::Copy, 13.f, pal.text_muted); },
                                  [ctrl, ex_prompt]() {
                                    ctrl->copyTextWithToast(
                                        ex_prompt, std::wstring(ctrl->tr(L"已复制示例提示词", L"Prompt copied")));
                                  });
                            },
                            {}, 300);
                      });

                      el::ui::Box(
                          el::Mod()
                              .fillMaxWidth()
                              .background(pal.bg_elevated)
                              .border(pal.border_hairline, 1.f)
                              .radius(12.f)
                              .padding(14.f, 12.f),
                          [&]() {
                            el::FontSpec pf = el::Tok::font(el::Tk::kFontBase);
                            pf.size = 14.f;
                            el::ui::TextProps pp{ex_prompt, el::Tk::kFontBase, el::Tk::kColorTextPrimary};
                            pp.fontSpec = &pf;
                            pp.selectable = true;
                            el::ui::Text(pp, el::Mod().fillMaxWidth());
                          });

                      el::FontSpec ef = el::Tok::font(el::Tk::kFontBase);
                      ef.size = 13.f;
                      el::ui::TextProps ep{en ? ex.expected_en : ex.expected_zh,
                                           el::Tk::kFontBase, el::Tk::kColorTextSecondary};
                      ep.fontSpec = &ef;
                      el::ui::Text(ep, el::Mod().fillMaxWidth());
                    });
                  });
                }
              });
            } else {
              el::ui::MarkdownProps mp;
              mp.markdown = en ? active_guide->explanation_md_en : active_guide->explanation_md_zh;
              mp.fontSize = 14.f;
              mp.selectable = true;
              mp.enableGfm = true;
              el::ui::Markdown(mp, el::Mod().fillMaxWidth().padding(0.f, 4.f, 6.f, 4.f));
            }
          });
          });
        });
      },
      active_guide != nullptr,
      {});

  // 5) 只读配置查看器弹窗 (PresetConfigViewer —— 支持查看健康预设与损坏预设原文)
  std::optional<agent::AgentPresetDescriptor> viewed_desc;
  if (!viewed_preset_id.get().empty()) {
    viewed_desc = agent::AgentPresetRegistry::shared().find(viewed_preset_id.get());
  }
  std::wstring vp_title;
  el::ui::DialogProps vp;
  if (viewed_desc.has_value()) {
    const std::wstring vname = utf::utf8ToWide(en ? viewed_desc->name_en : viewed_desc->name_zh);
    vp_title = std::wstring(ctrl->tr(L"查看配置 · ", L"View configuration · ")) + vname;
    vp.title = vp_title;
  }
  vp.width = 720.f;
  vp.closeOnClickModal = true;
  vp.onClose = [viewed_preset_id]() mutable { viewed_preset_id.set(std::string{}); };
  el::ui::Dialog(
      vp,
      [&]() {
        if (!viewed_desc.has_value()) return;
        el::ui::Column(el::Mod().fillMaxWidth().gapSize(10.f), [&]() {
          if (viewed_desc->isBroken()) {
            el::ui::Box(
                el::Mod()
                    .fillMaxWidth()
                    .background(ctrl->isDarkTheme() ? el::Color(0x28F25A5Au) : el::Color(0x1FEF4444u))
                    .border(pal.danger, 1.f)
                    .radius(10.f)
                    .padding(12.f, 8.f),
                [&]() {
                  const std::wstring diag = utf::utf8ToWide(viewed_desc->broken_reason);
                  el::FontSpec ef = el::Tok::font(el::Tk::kFontMono);
                  ef.size = 12.f;
                  el::ui::TextProps ep{diag, el::Tk::kFontMono, el::Tk::kColorDanger};
                  ep.fontSpec = &ef;
                  ep.selectable = true;
                  el::ui::Text(ep, el::Mod().fillMaxWidth());
                });
          }

          el::ui::Scroll(el::ui::ScrollProps{}, el::Mod().fillMaxWidth().fixedHeight(440.f), [&]() {
            el::ui::Box(
                el::Mod()
                    .fillMaxWidth()
                    .background(pal.bg_subtle)
                    .border(pal.border_hairline, 1.f)
                    .radius(10.f)
                    .padding(14.f, 12.f),
                [&]() {
                  const std::wstring code_w = utf::utf8ToWide(viewed_desc->raw_declaration);
                  el::FontSpec cf = el::Tok::font(el::Tk::kFontMono);
                  cf.size = 12.5f;
                  el::ui::TextProps cp{code_w, el::Tk::kFontMono, el::Tk::kColorTextSecondary};
                  cp.fontSpec = &cf;
                  cp.selectable = true;
                  el::ui::Text(cp, el::Mod().fillMaxWidth());
                });
          });
        });
      },
      viewed_desc.has_value(),
      [&]() {
        el::ui::ButtonProps close_btn;
        close_btn.label = ctrl->tr(L"关闭", L"Close");
        close_btn.onClick = [viewed_preset_id]() mutable { viewed_preset_id.set(std::string{}); };
        el::ui::Button(close_btn);
      });
}

void renderHeroPresetSeat(const std::shared_ptr<AppController>& ctrl,
                          const DshPalette& pal,
                          float max_label_w) {
  const bool en = ctrl->isEnglish();
  const bool coding_tools = ctrl->config().show_code_work_view;
  const std::string cur_id = ctrl->heroSelectedPreset();
  const std::wstring cur_label = ctrl->presetDisplayLabel(cur_id);
  const bool introduced = ctrl->isPresetIntroducedCue();

  auto seat_open = el::ui::UseState(false);
  auto cue_armed = el::ui::UseState(false);
  auto hide_pop = el::ui::UseState(std::make_shared<std::function<void()>>());

  // 引入态高亮 1.8s 后自动消退，避免长期驻留蓝色胶囊
  if (introduced && !cue_armed.peek()) {
    cue_armed.mutate() = true;
    el::postDelayed(1.8, [ctrl, cue_armed]() mutable {
      if (cue_armed.valid()) cue_armed.mutate() = false;
      ctrl->clearPresetIntroducedCue();
      el::requestCompose();
    });
  } else if (!introduced && cue_armed.peek()) {
    cue_armed.mutate() = false;
  }

  std::vector<agent::AgentPresetDescriptor> selectable;
  const bool legacy_enabled = ctrl->config().legacy_enabled.value_or(false);
  const std::string effective_default = ctrl->defaultAgentPreset();
  const bool chat_is_default = effective_default == "chat";
  const bool chat_visible = ctrl->config().chat_enabled.value_or(false) || chat_is_default;
  for (auto& d : agent::AgentPresetRegistry::shared().listOffered(
           coding_tools, legacy_enabled, chat_visible, chat_is_default)) {
    if (!d.isBroken()) selectable.push_back(std::move(d));
  }
  // 仅一个可选模式时不提供切换入口，保留当前模式的固定标签
  if (selectable.size() <= 1) {
    el::ui::Key(0xD514u, [&]() {
      el::ui::Row(el::Mod().fixedHeight(28.f).padding(8.f, 0.f).gapSize(5.f).alignItems(el::Align::Center), [&]() {
        renderDshIcon(DshIcon::BotPreset, 14.f, pal.text_primary);
        el::FontSpec pf = el::Tok::font(el::Tk::kFontBase);
        pf.size = 13.f;
        pf.weight = 500;
        el::ui::TextProps tp{cur_label, el::Tk::kFontBase, el::Tk::kColorTextPrimary};
        tp.fontSpec = &pf;
        tp.maxLines = 1;
        tp.ellipsis = true;
        el::ui::Text(tp, el::Mod().maxSize(std::clamp(max_label_w, 40.f, 188.f), 20.f));
      });
    });
    return;
  }

  el::ui::PopoverProps pp;
  pp.placement = el::Placement::BelowStart;
  pp.trigger = el::ui::PopoverTrigger::Click;
  pp.showArrow = false;
  pp.menuSurface = true;
  pp.paddingX = 4.f;
  pp.paddingY = 4.f;
  pp.anchorMargin = 4.f;
  pp.autoClose = true;
  pp.width = 304.f;
  pp.onReady = [hide_pop](std::function<void()> hide) {
    if (hide_pop.peek()) *hide_pop.peek() = std::move(hide);
  };
  pp.onOpenChange = [ctrl, seat_open](bool open) mutable {
    if (open) {
      ctrl->reloadAgentPresets();
      ctrl->clearPresetIntroducedCue();
    }
    seat_open.set(open);
  };

  el::ui::Key(0xD514u, [&]() {
    el::ui::Popover(
        pp,
        [&]() {
          renderDshTooltip(
              ctrl->tr(L"选择新任务使用的会话模式", L"Choose the session mode for your new task"),
              el::Placement::AboveCenter,
              [&]() {
                const el::Color rest_bg =
                    introduced ? pal.bg_preview_badge
                               : (seat_open.get() ? pal.bg_hover : el::Color(0u));
                renderHoverSurface(
                    el::LayoutKind::Row,
                    el::Mod()
                        .fixedHeight(28.f)
                        .maxSize(240.f, 28.f)
                        .padding(8.f, 0.f)
                        .gapSize(5.f)
                        .alignItems(el::Align::Center)
                        .cursorShape(el::CursorShape::Hand),
                    rest_bg, pal.bg_hover, 8.f, el::Color(0u), 0.f,
                    [](el::Event& ev) {
                      // 消费左键按下防止冒泡误触发 Hero 跃水鲸鱼动画
                      if (ev.type == el::EventType::PointerDown && ev.button == 0) {
                        ev.stop();
                        return true;
                      }
                      return false;
                    },
                    [&]() {
                      renderDshIcon(DshIcon::BotPreset, 14.f,
                                    introduced ? pal.accent : pal.text_primary);
                      el::FontSpec pf = el::Tok::font(el::Tk::kFontBase);
                      pf.size = 13.f;
                      pf.weight = 500;
                      el::ui::TextProps tp{cur_label, el::Tk::kFontBase,
                                           introduced ? el::Tk::kColorPrimary : el::Tk::kColorTextPrimary};
                      tp.fontSpec = &pf;
                      tp.maxLines = 1;
                      tp.ellipsis = true;
                      el::ui::Text(tp, el::Mod().maxSize(std::clamp(max_label_w, 40.f, 188.f), 20.f));
                      renderAnimatedChevron(seat_open.get(), 11.f, pal.text_muted);
                    });
              },
              {}, 500, seat_open.get());
        },
      [&]() {
        el::ui::Column(el::Mod().fillMaxWidth().gapSize(0.f), [&]() {
          for (const auto& opt : selectable) {
            const bool is_sel = (opt.id == cur_id);
            const std::wstring oname = utf::utf8ToWide(en ? opt.name_en : opt.name_zh);
            const std::string raw_desc = en ? opt.desc_en : opt.desc_zh;
            const std::wstring odesc = utf::utf8ToWide(raw_desc.empty() ? (en ? "No description." : "暂无描述。") : raw_desc);

            el::ui::Key(std::hash<std::string>{}("seat_opt:" + opt.id), [&]() {
              auto item_hover = el::ui::UseState(false);
              const el::Color item_bg = item_hover.get() ? pal.bg_hover : el::Color(0u);
              el::ui::Row(
                  el::Mod()
                      .fillMaxWidth()
                      .background(item_bg)
                      .radius(12.f)
                      .padding(8.f, 6.f)
                      .gapSize(8.f)
                      .alignItems(el::Align::Start)
                      .cursorShape(el::CursorShape::Hand),
                  [ctrl, id = opt.id, item_hover, hide_pop](el::Event& ev) mutable {
                    if (ev.type == el::EventType::PointerEnter) {
                      item_hover.set(true);
                      return false;
                    }
                    if (ev.type == el::EventType::PointerLeave) {
                      item_hover.set(false);
                      return false;
                    }
                    if (ev.type == el::EventType::PointerDown && ev.button == 0) {
                      ctrl->stageNextSessionPreset(id);
                      if (hide_pop.get() && *hide_pop.get()) (*hide_pop.get())();
                      return true;
                    }
                    return false;
                  },
                  [&]() {
                    el::ui::Column(el::Mod().growWeight(1.f).gapSize(2.f), [&]() {
                      el::FontSpec nf = el::Tok::font(el::Tk::kFontBase);
                      nf.size = 13.f;
                      nf.lineHeight = 20.f;
                      nf.weight = 400;
                      el::ui::TextProps np{oname, el::Tk::kFontBase, el::Tk::kColorTextPrimary};
                      np.fontSpec = &nf;
                      el::ui::Text(np);

                      el::FontSpec df = el::Tok::font(el::Tk::kFontBase);
                      df.size = 12.f;
                      df.lineHeight = 16.f;
                      el::ui::TextProps dp{odesc, el::Tk::kFontBase, el::Tk::kColorTextSecondary};
                      dp.fontSpec = &df;
                      dp.maxLines = 3;
                      dp.ellipsis = true;
                      el::ui::Text(dp, el::Mod().fillMaxWidth());
                    });

                    if (is_sel) {
                      renderVecIcon(L"check", 14.f, pal.text_primary);
                    }
                  });
            });
          }
        });
      });
  });
}

}  // namespace dsh::ui
