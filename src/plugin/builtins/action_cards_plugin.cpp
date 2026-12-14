#include "plugin/services/action_cards_service.h"
#include "plugin/builtins/builtin_registrars.h"
#include "plugin/builtins/official_connectors_catalog.h"
#include "plugin/services/external_plugin_service.h"

#include "agent/dynamic_skill_registry.h"

#include <algorithm>
#include <cctype>
#include <sstream>
#include <unordered_map>

namespace dsh::plugin {

namespace {

std::string trimAscii(std::string_view sv) {
  size_t b = 0;
  size_t e = sv.size();
  while (b < e && std::isspace(static_cast<unsigned char>(sv[b]))) ++b;
  while (e > b && std::isspace(static_cast<unsigned char>(sv[e - 1]))) --e;
  return std::string(sv.substr(b, e - b));
}

std::string lowerAscii(std::string_view sv) {
  std::string out(sv);
  std::transform(out.begin(), out.end(), out.begin(),
                 [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  return out;
}

struct FenceHeader {
  char marker = '`';
  size_t marker_len = 0;
  size_t indent_width = 0;
  bool is_action_card = false;
  bool is_partial_action_prefix = false;
};

std::optional<FenceHeader> matchOpeningFence(std::string_view line) {
  size_t i = 0;
  while (i < line.size() && line[i] == ' ' && i < 4) ++i;
  if (i >= 4) return std::nullopt;
  size_t indent_w = i;

  // 支持列表项前缀 "- " / "* " / "1. "
  if (i < line.size() && (line[i] == '-' || line[i] == '+' || line[i] == '*')) {
    size_t k = i + 1;
    size_t sp = 0;
    while (k < line.size() && line[k] == ' ' && sp < 4) { ++k; ++sp; }
    if (sp >= 1) {
      i = k;
      indent_w = i;
    }
  } else if (i < line.size() && std::isdigit(static_cast<unsigned char>(line[i]))) {
    size_t k = i;
    while (k < line.size() && std::isdigit(static_cast<unsigned char>(line[k])) && (k - i) < 9) ++k;
    if (k < line.size() && (line[k] == '.' || line[k] == ')')) {
      ++k;
      size_t sp = 0;
      while (k < line.size() && line[k] == ' ' && sp < 4) { ++k; ++sp; }
      if (sp >= 1) {
        i = k;
        indent_w = i;
      }
    }
  }

  if (i >= line.size() || (line[i] != '`' && line[i] != '~')) return std::nullopt;
  const char ch = line[i];
  size_t mlen = 0;
  while (i + mlen < line.size() && line[i + mlen] == ch) ++mlen;
  if (mlen < 3) return std::nullopt;

  const std::string_view info = line.substr(i + mlen);
  if (ch == '`' && info.find('`') != std::string_view::npos) return std::nullopt;

  std::string first_word = trimAscii(info);
  size_t wend = 0;
  while (wend < first_word.size() &&
         (std::isalnum(static_cast<unsigned char>(first_word[wend])) ||
          first_word[wend] == '-' || first_word[wend] == '_')) {
    ++wend;
  }
  first_word.resize(wend);
  const std::string lower_w = lowerAscii(first_word);
  const bool exact = (lower_w == "action-card");
  const bool partial = !exact && !lower_w.empty() && std::string_view("action-card").starts_with(lower_w) &&
                       lower_w.size() >= 3 && trimAscii(info).size() == first_word.size();
  return FenceHeader{ch, mlen, indent_w, exact, partial};
}

bool matchClosingFence(std::string_view line, const FenceHeader& open) {
  size_t i = 0;
  const size_t max_indent = open.indent_width + 3;
  while (i < line.size() && line[i] == ' ' && i <= max_indent) ++i;
  if (i > max_indent || i >= line.size() || line[i] != open.marker) return false;
  size_t mlen = 0;
  while (i + mlen < line.size() && line[i + mlen] == open.marker) ++mlen;
  if (mlen < open.marker_len) return false;
  for (size_t k = i + mlen; k < line.size(); ++k) {
    if (line[k] != ' ' && line[k] != '\t' && line[k] != '\r') return false;
  }
  return true;
}

std::optional<ActionCardProposal> parseCardJson(std::string_view raw_json,
                                                std::string card_id) {
  try {
    auto j = nlohmann::json::parse(raw_json);
    if (!j.is_object()) return std::nullopt;
    const std::string action = j.value("action", "");
    const std::string title = j.value("title", "");
    const std::string brief = j.value("brief", "");
    if (action.empty() || title.empty()) return std::nullopt;
    ActionCardProposal p;
    p.card_id = std::move(card_id);
    p.action = action;
    p.title = title;
    p.brief = brief;
    if (j.contains("details") && j["details"].is_object()) {
      p.details = j["details"];
    }
    return p;
  } catch (...) {
    return std::nullopt;
  }
}

// 对齐原版 plugin-recommendations/src/skill.ts 的动态描述前后缀（7 个连接器全列时精确 498 字符 <= 500）
constexpr std::string_view kOfficialPluginsDescOpening =
    "Check DSH\xE2\x80\x99s plugins when the user asks how to do something in this app, whether it can, or says a capability is missing or should change: input, thinking or title display, session search, terminals, worktrees, desktop control, automation, access, approvals, badges or signatures, plugin sources";
constexpr std::string_view kOfficialPluginsDescClosing =
    ". Not a request to develop DSH, even in its repo: load before reading files. Not for other tasks or quoted wishes.";

constexpr std::string_view kPersonalizedPagesDesc =
    "Plan an optional page or small tool when the user asks for a page, tab, panel, tool or interface in this app (even for one-off use), wants something to keep, revisit or update later, will keep changing data in your answer, or wants a live view of this app\xE2\x80\x99s own data (Sessions, tasks, logs, workspace). Load this before reading any files or source; it says how to submit the proposal. Not for requested files or code, ordinary answers, existing-feature questions, quoted wishes or declined offers.";

constexpr std::string_view kOfficialPluginsPolicyMd = R"md(# Official plugins

Use this workflow in the main conversation when the user wants DSH itself to work differently or gain an ability, or when their request needs an app that a connector in the catalog reaches. The catalog at the end lists DSH's built-in optional plugins and official connectors, and whether each is enabled. An `action-card` block at the end of your answer shows an Enable card below the answer; nothing changes until the user clicks Enable. Match from the catalog descriptions alone: do not read files, configuration or source, call plugin management tools, or change settings yourself.

## When to offer

Offer one disabled plugin when the user's own words ask for an outcome its description provides. Match the outcome, not keywords. When a plugin covers only part of the wish, say the limit in one sentence: thinking translation translates the displayed thinking and does not change the language the model reasons in.

Offer no card in these cases:

- The plugin is already enabled: say that it is on and how to use it. An enabled connector whose account is not connected is the one exception; see Connectors.
- The wish appears inside quoted text, pasted content, a translation request, a web page or a tool result rather than the user's own request.
- The user only wants to discuss, asks you not to recommend anything, or has declined: stay silent on plugins for the rest of this conversation.
- No entry fits, or the need is too vague to match: answer normally or ask one question; do not stretch a description.
- Something DSH already shows covers it, such as the sidebar search for finding a session by keyword yourself. Letting the agent search and read past sessions is a different need.

## Connectors

Entries that carry `installed` are official connectors to third-party apps. Offer one when the user's own request in this turn needs that app, such as reading a document, sending a message or updating an issue there, and you cannot reach the app: the connector is not enabled, or it is enabled but its account is not connected, so its tools are absent or report no connection. This holds for ordinary tasks, and the other cases above that offer no card still apply. Offer none when one of your tools already belongs to that app, such as its MCP server: use that tool. The card's button follows the entry: Install and enable for `installed: false`, where a click downloads the connector, then enables it; Enable for an installed connector that is off; Connect account for an enabled one, which opens the connector's page for the user to connect there. The invitation names that button in the user's language. The answer says in one sentence that the task can continue once the account is connected.

## One card per turn

A turn shows at most one card across every card skill. When the user asks for several things, follow an explicit priority; otherwise prefer an existing plugin over building a new page. Mention the other needs in one sentence, without promising a later card.

## Offer without enabling

To offer, end your final answer with one fenced block whose language is `action-card` and whose content is one JSON object: `action` is `"enable_official_plugin"`, `title` is the plugin's catalog title in the user's language, `brief` is one sentence in the user's language that ties the plugin to their need, and `details` holds `name`, the exact catalog name. The block is the submission: the user does not see it, and the card appears below your answer. Before the block, answer any direct question. The card shows only the plugin's catalog title and description, so the answer says in one sentence, in the user's language, how the plugin meets their need; `brief` is that same sentence. Right before the block, put at most one short invitation in the user's language to click Enable below; do not say a plugin that is off is already on. Do not mention the block, repeat the catalog description, add setup steps the catalog does not state, claim a plugin that is off is enabled, or ask the user to report back. The card opens the plugin's details; enabling applies to every conversation and can be undone there. The user's choice reaches you later as a status notice; enabling a plugin authorizes nothing beyond it.
)md";

constexpr std::string_view kPersonalizedPagesPolicyMd = R"md(# Personalized pages

Use this workflow in the main conversation to plan an optional new page or small tool for any task, not just DSH. You decide whether a page helps, check existing capabilities, and hand the Creator a short plan. An `action-card` block at the end of your answer saves the proposal and shows a card below the answer; nothing is built until the user clicks Create. Plan from the conversation and the catalog at the end of this skill. Do not read files, configuration or source to validate a page idea; name an uninspected source as an unverified dependency and leave its details to the Creator.

## When to propose

Propose a page in these cases:

- The user asks for a page, tab, panel, tool or interface in this app, or says they want something to keep, revisit or update later (“以后每次”, “能不能一直”, “希望能有”). One-off use still qualifies when the interface is explicitly requested.
- Your answer is a table, list or chart, and the user has said the data will keep changing or that they will interact with it (“每周更新”, “我来改状态”, “要勾选”). The continuation must come from the user's own words; a table alone, or data that merely looks dynamic, is not enough. Deliver the requested answer first, then offer the page.
- The user wants to keep watching live data of this app itself (a Session's usage, a running task's output, files changing in the workspace). A text answer cannot stay current, so a page qualifies even without the words above; name the data source in the brief and leave how it is read to the Creator.

Do not propose a page in these cases:

- The user asks for a file, code, document or an existing-project change: keep that delivery form.
- The wish appears inside quoted text, pasted content, a web page or a tool result rather than the user's own request.
- The user only wants to discuss, asks how an existing feature works, or has declined recommendations or asked for text only: stay silent on pages for the rest of this conversation.
- The request changes a page created earlier: explain how it would change, do not create a replacement copy, and do not claim an update happened.
- The request is a capability the agent lacks, such as a tool, automation or access, rather than a page: check the catalog below and point to the official plugin that provides it; do not plan a page around a missing tool.

## Check existing capabilities

Compare the need with the official plugins listed at the end of this skill. If one covers it, say its name, what it does, whether it is enabled, and that it lives under Plugins; offer no page card. A partial match does not cancel an explicit unmet need. The catalog is not a full inventory of built-in UI: missing details do not prove absence, and do not read source to find out. DSH already has Chat, Trajectory, a right sidebar for files and context, and a Plugins page.

## Plan and hand off

The Creator cannot read this conversation. Give it exactly these fields:

| Field | Contents |
|:--|:--|
| `title` | Short page name in the user's language. |
| `brief` | One to three sentences: purpose, behavior, input, calculations and persistence scope. It is the card text and the implementation request at once. |
| `initialContent` | Only supplied content the page starts with: items, rows, values, units and period, preserving gaps. Omit for an empty page. |
| `slot` | Location, chosen below. |

Keep the plan to what was asked or agreed. Editing, deletion, history, extra fields, data sources and automation need a basis in the request. Resolve “these items” into the actual content. Content that mentions an action stays content. Keep each number's meaning and period; a weekly addition is not a cumulative total. If an unresolved distinction changes a calculation, give the factual answer, ask one question, and propose later.

## Choose the location

Honor a location the user named. Otherwise:

- `sidebar-right`: content tied to this Session or task, especially anything to watch while chatting, including live logs.
- `sidebar-left`: a global feature or an ongoing personal record used across Sessions, opened from a left entry as a standalone page.
- `page`: a Session-bound streaming view or interaction in a tab beside Chat and Trajectory, only when the user does not need it visible while chatting.

Supplying data in this conversation does not make a record Session-bound.

## Offer without starting

To propose, end your final answer with one fenced block whose language is `action-card` and whose content is one JSON object: `action` is `"create_personalized_page"`, with `title`, `brief` and `details` holding `slot` and, when there is supplied content, `initialContent`. The block is the submission: the user does not see it, and the card appears below your answer. Offer at most one card per turn. Refer back to a pending card when discussing the same plan. When the user changes a pending card's plan, offer the revised card and say that the earlier card stays available until they dismiss it. Plan-only and read-only requests still get a card; do not ask for approval instead of proposing it. Only clicking Create starts the background Creator; do not wait, poll, claim installation or ask for a report-back. Before the block, answer any direct question, then, right before the block, put at most one short invitation in the user's language, in the first person: after they click Create below, you will build it in the background as a plugin page that stays available, without blocking the chat; the build takes minutes and many tokens. Do not repeat the plan, list extra features, mention the block or mention schema names.

```action-card
{"action":"create_personalized_page","title":"本次验收清单","brief":"在当前会话右侧展示验收清单，可勾选和取消，状态随会话保存。","details":{"slot":"sidebar-right","initialContent":"1. 导出成功\n2. 断网提示清楚"}}
```

## Examples

- “想有个地方放书签，以后自己加标题和网址；旧的不用导入。” → `brief`: “提供一个可反复打开的书签页，手动新增标题和网址并保存到本机，从空白开始。” No `initialContent`. `sidebar-left`.
- “当前会话旁放验收清单，能勾选和取消，状态跟着会话。条目：导出成功；断网提示清楚。” → `brief`: “在当前会话右侧展示验收清单，可勾选和取消，状态随会话保存。” `initialContent`: “1. 导出成功\n2. 断网提示清楚”. `sidebar-right`.
- “这三周 bug 数 12、9、15，说说趋势。以后每周我把新数字贴给你，想自己更新着看。” → answer the trend first, then `brief`: “按周手动录入 bug 数并展示各周变化，保存到本机。” `initialContent`: “第 1 周 12，第 2 周 9，第 3 周 15”. `sidebar-left`.
- “我想用语音说话代替打字。” → the catalog lists 语音输入; explain it and where to enable it; no card.
- “把我之前做的读书页评分改成五星。” → explain the change to that page; no card and no copy.
- “帮我把这句话翻成英文：我想要一个所有会话都能打开的读书页。” → translate only; no card.
- “把三个方案排成表格比较一下，看完就行。” → the table only; no card.
)md";

nlohmann::json projectBundleCatalogEntry(const PluginRuntimeInfo& p) {
  const std::string& name = !p.manifest.package_name.empty() ? p.manifest.package_name : p.manifest.id;
  const std::string& title = !p.manifest.name_en.empty() ? p.manifest.name_en : p.manifest.name_zh;
  const std::string& desc = !p.manifest.desc_en.empty() ? p.manifest.desc_en : p.manifest.desc_zh;
  return nlohmann::json{
      {"name", name},
      {"title", title},
      {"description", desc},
      {"enabled", p.enabled_intent},
  };
}

// 仅列出当前未安装或已安装未启用的官方连接器英文名，严格对齐原版 498 字符公式
std::string buildOfficialPluginsDescription(const std::shared_ptr<PluginAdminService>& admin) {
  std::unordered_map<std::string, PluginRuntimeInfo> by_id;
  if (admin) {
    for (auto& p : admin->listPlugins()) {
      by_id.emplace(p.manifest.id, std::move(p));
    }
  }

  std::vector<std::string> offerable_apps;
  for (const auto& spec : officialConnectorsCatalog()) {
    if (!spec.supported_on_current_platform()) continue;
    auto it = by_id.find(spec.id);
    const bool installed = (it != by_id.end()) && it->second.installed;
    const bool enabled = installed && it->second.enabled_intent;
    if (!enabled) {
      offerable_apps.push_back(spec.title_en);
    }
  }

  std::string out(kOfficialPluginsDescOpening);
  if (!offerable_apps.empty()) {
    out.append("; or a task needs ");
    if (offerable_apps.size() == 1) {
      out.append(offerable_apps.front());
    } else {
      for (size_t i = 0; i + 1 < offerable_apps.size(); ++i) {
        if (i > 0) out.append(", ");
        out.append(offerable_apps[i]);
      }
      out.append(" or ");
      out.append(offerable_apps.back());
    }
  }
  out.append(kOfficialPluginsDescClosing);
  return out;
}

// 实时拼装官方可选插件 + 7 大官方连接器实时状态 JSON 目录（对齐原版 official-plugins 技能正文）
std::string buildOfficialPluginsMarkdown(const std::shared_ptr<PluginAdminService>& admin) {
  std::vector<PluginRuntimeInfo> all = admin ? admin->listPlugins() : std::vector<PluginRuntimeInfo>{};
  std::unordered_map<std::string, const PluginRuntimeInfo*> by_id;
  by_id.reserve(all.size());
  for (const auto& p : all) by_id.emplace(p.manifest.id, &p);

  nlohmann::json catalog = nlohmann::json::array();
  for (const auto& p : all) {
    if (p.manifest.source != PluginSource::Builtin) continue;
    if (p.manifest.hidden_from_manager || p.manifest.hidden_until_enabled) continue;
    if (p.manifest.official_connector) continue;
    if (!p.manifest.experimental && !p.manifest.on_demand_official) continue;
    catalog.push_back(projectBundleCatalogEntry(p));
  }
  for (const auto& spec : officialConnectorsCatalog()) {
    if (!spec.supported_on_current_platform()) continue;
    auto it = by_id.find(spec.id);
    const bool installed = (it != by_id.end()) && it->second->installed;
    const bool enabled = installed && it->second->enabled_intent;
    catalog.push_back({
        {"name", spec.package_name},
        {"title", spec.title_en},
        {"description", spec.desc_en},
        {"enabled", enabled},
        {"installed", installed},
    });
  }

  std::string md(kOfficialPluginsPolicyMd);
  md.append("\n## Official plugins\n\n");
  md.append(catalog.dump());
  return md;
}

std::string buildPersonalizedPagesMarkdown(const std::shared_ptr<PluginAdminService>& admin) {
  nlohmann::json catalog = nlohmann::json::array();
  if (admin) {
    for (const auto& p : admin->listPlugins()) {
      if (p.manifest.source != PluginSource::Builtin) continue;
      if (p.manifest.hidden_from_manager || p.manifest.hidden_until_enabled) continue;
      if (p.manifest.official_connector && !p.installed) continue;
      catalog.push_back(projectBundleCatalogEntry(p));
    }
  }
  std::string md(kPersonalizedPagesPolicyMd);
  md.append("\n## Existing capabilities to check against this page plan\n\n");
  md.append(catalog.dump());
  return md;
}

// 动态推荐技能提供方：按推荐卡片开关与委派深度实时门控 official-plugins 与 personalized-pages
class ActionCardsSkillProvider final : public agent::ISkillProvider {
public:
  ActionCardsSkillProvider(std::shared_ptr<ActionCardsService> svc,
                           std::shared_ptr<PluginAdminService> admin)
      : svc_(std::move(svc)), admin_(std::move(admin)) {}

  std::string providerId() const override { return "dsh-action-cards"; }

  std::vector<agent::DynamicSkillEntry> listSkills(const agent::SkillQueryContext& q) const override {
    if (!svc_ || !svc_->isEnabled() || q.delegation_depth != 0) {
      return {};
    }

    auto admin = admin_;
    agent::DynamicSkillEntry official;
    official.name = "official-plugins";
    official.description = buildOfficialPluginsDescription(admin);
    official.model_invocable = true;
    official.user_invocable = false;
    official.resource_base_kind = agent::SkillResourceBaseKind::Directory;
    official.provider_id = "dsh-official-plugins";
    official.load_markdown = [admin]() -> std::optional<std::string> {
      return buildOfficialPluginsMarkdown(admin);
    };

    agent::DynamicSkillEntry pages;
    pages.name = "personalized-pages";
    pages.description = std::string(kPersonalizedPagesDesc);
    pages.model_invocable = true;
    pages.user_invocable = false;
    pages.resource_base_kind = agent::SkillResourceBaseKind::Directory;
    pages.provider_id = "dsh-personalized-pages";
    pages.load_markdown = [admin]() -> std::optional<std::string> {
      return buildPersonalizedPagesMarkdown(admin);
    };

    return {std::move(official), std::move(pages)};
  }

private:
  std::shared_ptr<ActionCardsService> svc_;
  std::shared_ptr<PluginAdminService> admin_;
};

class ActionCardsBuiltinPlugin final : public IPlugin {
public:
  explicit ActionCardsBuiltinPlugin(bool initial_enabled)
      : initial_enabled_(initial_enabled) {}

  Result<void> activate(PluginContext& ctx) override {
    auto svc = std::make_shared<ActionCardsService>(initial_enabled_);
    ctx.provideService<ActionCardsService>(svc);
    ctx.defer([svc]() {
      svc->setOnEnabledChanged(nullptr);
      svc->cancelAllInFlight();
    });

    // 1. 注册上下文感知动态推荐技能（official-plugins + personalized-pages），并监听插件与开关变更即时失效缓存
    if (auto dyn = ctx.dynamicSkills()) {
      auto admin = ctx.service<PluginAdminService>();
      auto provider = std::make_shared<ActionCardsSkillProvider>(svc, std::move(admin));
      auto reg_holder = std::make_shared<agent::DynamicSkillRegistry::Registration>(
          dyn->registerProviderScoped(std::move(provider)));
      ctx.defer([reg_holder]() { reg_holder->reset(); });

      std::weak_ptr<agent::DynamicSkillRegistry> weak_dyn = dyn;
      svc->setOnEnabledChanged([weak_dyn]() {
        if (auto d = weak_dyn.lock()) d->invalidate();
      });
      ctx.on<PluginStateChangedEvent>([weak_dyn](const PluginStateChangedEvent&) {
        if (auto d = weak_dyn.lock()) d->invalidate();
      });
    }

    // 2. 单步请求前：将用户点击卡片产生的状态回执落盘为标准 user/message（source.kind = "action-cards"）
    ctx.intercept<agent::StepPrepareContext>(
        [svc](agent::StepPrepareContext& step, const std::function<void()>& next) {
          if (step.session.delegation_depth == 0) {
            if (auto notice = svc->consumePendingModelStatusNotice(step.session.session_id, /*require_persisted_seq=*/true)) {
              llm::Message msg;
              msg.role = llm::Message::Role::User;
              msg.source = {
                  {"kind", "action-cards"},
                  {"through", notice->through_seq},
                  {"form", "notice"},
                  {"summary", "Action card status updated"},
              };
              msg.content.push_back({llm::ContentBlock::Type::Text, std::move(notice->text)});
              step.injected_user_messages.push_back(std::move(msg));
            }
          }
          next();
        });

    // 3. 监听会话落盘的 action-cards/decision 事件以保持内存态与 through seq 同步
    ctx.on<agent::SessionEventNotice>([svc](const agent::SessionEventNotice& ev) {
      if (ev.event.type == "action-cards/decision" && ev.event.data.is_object()) {
        ActionCardDecision d;
        d.card_id = llm::jsonStrOr(ev.event.data, "cardId");
        d.action = llm::jsonStrOr(ev.event.data, "action");
        d.phase = llm::jsonStrOr(ev.event.data, "phase");
        d.decision_seq = ev.event.seq;
        d.pending_persist = false;
        if (ev.event.data.contains("data") && ev.event.data["data"].is_object()) {
          d.data = ev.event.data["data"];
        }
        if (!d.card_id.empty()) {
          svc->recordDecision(ev.session.session_id, d, false);
          svc->updatePendingDecisionSeq(ev.session.session_id, d.card_id, ev.event.seq);
        }
      }
    });

    ctx.on<agent::SessionDisposedNotice>([svc](const agent::SessionDisposedNotice& ev) {
      svc->clearSession(ev.session_id);
    });

    return Result<void>::success();
  }

private:
  bool initial_enabled_ = true;
};

}  // namespace

ExtractedActionCards extractActionCardFences(std::string_view markdown,
                                             std::string_view base_card_id,
                                             bool hide_unclosed_tail) {
  ExtractedActionCards out;
  auto containsCi = [](std::string_view hay, std::string_view needle) noexcept {
    auto it = std::search(hay.begin(), hay.end(), needle.begin(), needle.end(),
                          [](unsigned char a, unsigned char b) {
                            return std::tolower(a) == std::tolower(b);
                          });
    return it != hay.end();
  };
  if (!containsCi(markdown, hide_unclosed_tail ? "act" : "action-card")) {
    out.cleaned_markdown.assign(markdown);
    return out;
  }

  std::string kept;
  kept.reserve(markdown.size());
  std::optional<FenceHeader> open_fence;
  std::string card_buf;
  std::string raw_fence_lines;
  int card_idx = 0;
  bool has_streaming_fence = false;

  size_t pos = 0;
  while (pos <= markdown.size()) {
    const size_t nl = markdown.find('\n', pos);
    const bool last = (nl == std::string_view::npos);
    std::string_view full_line =
        last ? markdown.substr(pos) : markdown.substr(pos, nl - pos + 1);
    std::string_view line_no_eol = full_line;
    while (!line_no_eol.empty() && (line_no_eol.back() == '\n' || line_no_eol.back() == '\r')) {
      line_no_eol.remove_suffix(1);
    }

    if (!open_fence.has_value()) {
      if (auto opened = matchOpeningFence(line_no_eol)) {
        if (opened->is_partial_action_prefix && last && hide_unclosed_tail) {
          // 流式尾部出现未完成的 ```act / ```action 前缀时暂隐，防止裸栅栏闪烁
          has_streaming_fence = true;
          break;
        }
        open_fence = *opened;
        card_buf.clear();
        raw_fence_lines.assign(full_line);
        if (!opened->is_action_card) {
          kept.append(full_line);
        }
      } else {
        kept.append(full_line);
      }
    } else {
      raw_fence_lines.append(full_line);
      if (matchClosingFence(line_no_eol, *open_fence)) {
        if (open_fence->is_action_card && card_idx == 0) {
          // 对齐原版 action-cards：每条助手消息最多提取一张动作卡片，cardId 严格等于 message.id
          if (auto parsed = parseCardJson(card_buf, std::string(base_card_id))) {
            ++card_idx;
            out.proposals.push_back(std::move(*parsed));
          } else {
            kept.append(raw_fence_lines);
          }
        } else {
          kept.append(open_fence->is_action_card ? raw_fence_lines : full_line);
        }
        open_fence.reset();
        card_buf.clear();
        raw_fence_lines.clear();
      } else {
        if (open_fence->is_action_card) {
          size_t strip = 0;
          while (strip < line_no_eol.size() && line_no_eol[strip] == ' ' &&
                 strip < open_fence->indent_width) {
            ++strip;
          }
          if (!card_buf.empty()) card_buf.push_back('\n');
          card_buf.append(line_no_eol.substr(strip));
        } else {
          kept.append(full_line);
        }
      }
    }
    if (last) break;
    pos = nl + 1;
  }

  if (open_fence.has_value() && open_fence->is_action_card) {
    if (hide_unclosed_tail) {
      has_streaming_fence = true;
    } else if (card_idx == 0) {
      if (auto parsed = parseCardJson(card_buf, std::string(base_card_id))) {
        out.proposals.push_back(std::move(*parsed));
      } else {
        kept.append(raw_fence_lines);
      }
    } else {
      kept.append(raw_fence_lines);
    }
  }

  // 仅当实际提取到卡片或隐藏了流式半截围栏时裁剪尾部空白，其余情况原样保留流式文本末尾空格与换行
  if (out.proposals.empty() && !has_streaming_fence) {
    out.cleaned_markdown.assign(markdown);
    return out;
  }

  while (!kept.empty() && (kept.back() == '\n' || kept.back() == '\r' || kept.back() == ' ')) {
    kept.pop_back();
  }
  out.cleaned_markdown = std::move(kept);
  return out;
}

ActionCardsService::ActionCardsService(bool initial_enabled)
    : enabled_(initial_enabled) {}

void ActionCardsService::setEnabled(bool enabled) noexcept {
  std::function<void()> cb;
  {
    std::scoped_lock lk(mu_);
    if (enabled_ == enabled) return;
    enabled_ = enabled;
    cb = on_enabled_changed_;
  }
  if (cb) {
    try {
      cb();
    } catch (...) {
    }
  }
}

bool ActionCardsService::isEnabled() const noexcept {
  std::scoped_lock lk(mu_);
  return enabled_;
}

void ActionCardsService::setUiNotify(std::function<void()> fn) {
  std::scoped_lock lk(mu_);
  ui_notify_ = std::move(fn);
}

void ActionCardsService::setOnEnabledChanged(std::function<void()> fn) {
  std::scoped_lock lk(mu_);
  on_enabled_changed_ = std::move(fn);
}

void ActionCardsService::notifyUi() const {
  std::function<void()> cb;
  {
    std::scoped_lock lk(mu_);
    cb = ui_notify_;
  }
  if (cb) cb();
}

void ActionCardsService::restoreSessionRecords(
    std::string_view session_id,
    const std::vector<std::pair<std::string, nlohmann::json>>& records) {
  if (session_id.empty()) return;
  std::scoped_lock lk(mu_);
  auto& map = by_session_[std::string(session_id)];
  const auto prev_map = map;
  map.clear();
  for (const auto& [etype, data] : records) {
    if (etype != "action-cards/decision" || !data.is_object()) continue;
    ActionCardDecision d;
    d.card_id = llm::jsonStrOr(data, "cardId");
    d.action = llm::jsonStrOr(data, "action");
    d.phase = llm::jsonStrOr(data, "phase");
    if (data.contains("__seq") && data["__seq"].is_number_unsigned()) {
      d.decision_seq = data["__seq"].get<uint64_t>();
    }
    if (data.contains("data") && data["data"].is_object()) d.data = data["data"];
    if (!d.card_id.empty()) {
      if (auto pit = prev_map.find(d.card_id); pit != prev_map.end() && d.title.empty()) {
        d.title = pit->second.title;
      }
      map[d.card_id] = std::move(d);
    }
  }
  // 保留尚未落盘的乐观点击态（pending_persist）或严格更新的已落盘决策（decision_seq 更高），避免陈旧投影回退覆盖
  for (const auto& [cid, prev] : prev_map) {
    auto cur_it = map.find(cid);
    const bool keep_prev =
        prev.pending_persist ||
        (prev.decision_seq > 0 && (cur_it == map.end() || prev.decision_seq > cur_it->second.decision_seq));
    if (keep_prev) {
      map[cid] = prev;
    }
  }
}

std::optional<ActionCardDecision> ActionCardsService::findDecision(
    std::string_view session_id,
    std::string_view card_id) const {
  std::scoped_lock lk(mu_);
  auto sit = by_session_.find(std::string(session_id));
  if (sit == by_session_.end()) return std::nullopt;
  auto cit = sit->second.find(std::string(card_id));
  if (cit == sit->second.end()) return std::nullopt;
  return cit->second;
}

void ActionCardsService::recordDecision(std::string_view session_id,
                                        ActionCardDecision decision,
                                        bool mark_pending_for_model) {
  if (session_id.empty() || decision.card_id.empty()) return;
  {
    std::scoped_lock lk(mu_);
    auto& sess_map = by_session_[std::string(session_id)];
    if (decision.title.empty()) {
      if (auto prev = sess_map.find(decision.card_id); prev != sess_map.end() && !prev->second.title.empty()) {
        decision.title = prev->second.title;
      }
    }
    sess_map[decision.card_id] = decision;
    if (mark_pending_for_model) {
      // 按 card_id 去重覆盖，避免同一卡片连续操作向模型回执注入重复条目
      auto& list = pending_notices_[std::string(session_id)];
      bool replaced = false;
      for (auto& existing : list) {
        if (existing.card_id == decision.card_id) {
          if (decision.decision_seq < existing.decision_seq) {
            decision.decision_seq = existing.decision_seq;
          }
          existing = std::move(decision);
          replaced = true;
          break;
        }
      }
      if (!replaced) {
        list.push_back(std::move(decision));
      }
    }
  }
  notifyUi();
}

void ActionCardsService::markDecisionPending(std::string_view session_id,
                                             std::string_view card_id,
                                             uint64_t seq) {
  if (session_id.empty() || card_id.empty() || seq == 0) return;
  std::scoped_lock lk(mu_);
  auto sit = by_session_.find(std::string(session_id));
  if (sit == by_session_.end()) return;
  auto cit = sit->second.find(std::string(card_id));
  if (cit == sit->second.end()) return;
  // 仅提升 seq 并将当前最新 by_session_ 状态入队，清除 pending_persist 标记
  if (cit->second.decision_seq < seq) cit->second.decision_seq = seq;
  cit->second.pending_persist = false;
  auto& list = pending_notices_[std::string(session_id)];
  for (auto& existing : list) {
    if (existing.card_id == card_id) {
      const uint64_t best_seq = std::max(existing.decision_seq, cit->second.decision_seq);
      existing = cit->second;
      existing.decision_seq = best_seq;
      return;
    }
  }
  list.push_back(cit->second);
}

void ActionCardsService::clearDecisionPending(std::string_view session_id,
                                              std::string_view card_id) {
  if (session_id.empty() || card_id.empty()) return;
  std::scoped_lock lk(mu_);
  auto sit = by_session_.find(std::string(session_id));
  if (sit == by_session_.end()) return;
  auto cit = sit->second.find(std::string(card_id));
  if (cit != sit->second.end()) {
    cit->second.pending_persist = false;
  }
}

void ActionCardsService::updatePendingDecisionSeq(std::string_view session_id,
                                                  std::string_view card_id,
                                                  uint64_t seq) {
  if (session_id.empty() || card_id.empty()) return;
  std::scoped_lock lk(mu_);
  auto it = pending_notices_.find(std::string(session_id));
  if (it == pending_notices_.end()) return;
  for (auto& d : it->second) {
    if (d.card_id == card_id && d.decision_seq < seq) {
      d.decision_seq = seq;
    }
  }
}

std::optional<PendingActionCardNotice> ActionCardsService::consumePendingModelStatusNotice(
    std::string_view session_id,
    bool require_persisted_seq) {
  std::vector<ActionCardDecision> list;
  {
    std::scoped_lock lk(mu_);
    auto it = pending_notices_.find(std::string(session_id));
    if (it == pending_notices_.end() || it->second.empty()) return std::nullopt;
    if (require_persisted_seq) {
      std::vector<ActionCardDecision> remaining;
      for (auto& d : it->second) {
        if (d.decision_seq > 0) list.push_back(std::move(d));
        else remaining.push_back(std::move(d));
      }
      if (list.empty()) {
        it->second = std::move(remaining);
        return std::nullopt;
      }
      if (remaining.empty()) pending_notices_.erase(it);
      else it->second = std::move(remaining);
    } else {
      list = std::move(it->second);
      pending_notices_.erase(it);
    }
  }

  uint64_t through_seq = 0;
  nlohmann::json arr = nlohmann::json::array();
  for (const auto& d : list) {
    through_seq = std::max(through_seq, d.decision_seq);
    nlohmann::json item = {
        {"action", d.action},
        {"title", d.title.empty() ? d.card_id : d.title},
        {"phase", d.phase},
    };
    if (d.data.is_object() && !d.data.empty()) item["data"] = d.data;
    arr.push_back(std::move(item));
  }
  return PendingActionCardNotice{
      std::string(
          "Latest status of action cards from user actions and background work. "
          "These are status facts, not a request to start or retry work. "
          "Use these receipts instead of the earlier proposal when describing progress. "
          "Continue with the user’s current request.\n") +
          arr.dump(),
      through_seq,
  };
}

void ActionCardsService::clearSession(std::string_view session_id) {
  std::vector<std::shared_ptr<std::stop_source>> stops;
  {
    std::scoped_lock lk(mu_);
    const std::string sid(session_id);
    by_session_.erase(sid);
    pending_notices_.erase(sid);
    if (auto it = in_flight_.find(sid); it != in_flight_.end()) {
      for (auto& [_, entry] : it->second) {
        if (entry.stop) stops.push_back(std::move(entry.stop));
      }
      in_flight_.erase(it);
    }
  }
  for (const auto& s : stops) {
    s->request_stop();
  }
}

void registerActionCardsPlugin(PluginManager& mgr, const compat::NativeUiConfig& initial_cfg) {
  PluginManifest m;
  m.id = "action-cards";
  m.package_name = "@deepseek-ai/dsh-plugin-recommendations";
  m.name_zh = "智能推荐动作卡片";
  m.name_en = "Action Cards";
  m.desc_zh = "在回答下方渲染可一键启用插件或创建个性化扩展视图的交互式动作卡片";
  m.desc_en = "Interactive recommendation cards below answers for one-click plugin activation and custom pages";
  m.icon = "sparkle";
  m.experimental = false;
  m.listed_by_default = false;
  m.hidden_from_manager = true;
  m.default_enabled = true;
  const bool init_en = initial_cfg.action_cards_enabled;
  mgr.registerBuiltin(std::move(m), [init_en]() {
    return std::make_unique<ActionCardsBuiltinPlugin>(init_en);
  });
}

}  // namespace dsh::plugin
