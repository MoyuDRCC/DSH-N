// AppController 输入框斜杠命令、@ 引用自动补全、图像附件编码与排队插话管理
#include "ui/state/app_controller.h"

#include "agent/dynamic_skill_registry.h"
#include "agent/session_manager.h"
#include "agent/surface.h"
#include "agent/tool.h"
#include "base/time_utils.h"
#include "base/utf.h"
#include "compat/attachments.h"
#include "compat/paths.h"
#include "exec/runtime/job_manager.h"
#include "plugin/services/cua_service.h"
#include "plugin/services/forge_service.h"
#include "plugin/services/mcp_manager_service.h"
#include "plugin/services/session_ext_services.h"
#include "ui/state/session_log_ops.h"

#include <algorithm>
#include <cctype>
#include <cwctype>
#include <filesystem>
#include <fstream>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

namespace dsh::ui {

std::vector<SlashCommandUiItem> AppController::listComposerSlashCommands() const {
  const std::wstring sec_add(tr(L"添加", L"Add"));
  const std::wstring sec_cmd(tr(L"指令", L"Commands"));
  std::vector<SlashCommandUiItem> out;

  // 分组 1：添加（对齐原版 ui-commands/presentation.ts SECTION_ROWS.add 顺序与空副文）
  out.push_back({L"file", std::wstring(tr(L"文件", L"File")), {}, sec_add, L"paperclip", false, false});
  out.push_back({L"goal", std::wstring(tr(L"目标", L"Goal")),
                 std::wstring(tr(L"设置或查看长期任务目标", L"Set or view the goal for a long-running task")),
                 sec_add, L"goal", false, true});
  if (isPlanModeAllowed()) {
    out.push_back({L"plan", std::wstring(tr(L"计划", L"Plan")),
                   std::wstring(tr(L"进入或退出计划模式", L"Enter or leave plan mode")),
                   sec_add, L"plan", false, false});
  }
  out.push_back({L"feedback", std::wstring(tr(L"反馈", L"Feedback")),
                 std::wstring(tr(L"发送关于当前会话的反馈", L"Record feedback about this session")),
                 sec_add, L"feedback", false, false});

  // 分组 2：指令（对齐原版 SECTION_ROWS.commands 顺序：compact / permission / model / export + 扩展指令）
  out.push_back({L"compact", std::wstring(tr(L"压缩", L"Compact")),
                 std::wstring(tr(L"压缩以上对话内容", L"Compact older conversation history")),
                 sec_cmd, L"compact", false, false});
  out.push_back({L"permission", std::wstring(tr(L"权限", L"Permission")),
                 std::wstring(tr(L"切换权限预设（沙箱模式与审批策略）",
                                 L"Switch the permission preset (sandbox mode + approval policy)")),
                 sec_cmd, L"permission", false, false});
  out.push_back({L"model", std::wstring(tr(L"模型", L"Model")),
                 std::wstring(tr(L"选择本会话使用的模型", L"Select the model for this conversation")),
                 sec_cmd, L"model", false, false});
  out.push_back({L"export", std::wstring(tr(L"下载日志", L"Export")),
                 std::wstring(tr(L"将当前会话内容导出为 ZIP", L"Download this Session log as a ZIP archive")),
                 sec_cmd, L"export", false, false});

  if (slash_commands_) {
    for (const auto& sc : slash_commands_->list()) {
      const std::wstring wname = utf::utf8ToWide(sc.name);
      bool dup = false;
      for (const auto& ex : out) {
        if (ex.name == wname) { dup = true; break; }
      }
      if (dup) continue;
      const std::wstring wdesc = utf::utf8ToWide(isEnglish() ? sc.summary_en : sc.summary_zh);
      // 对齐原版 ui-commands/presentation.ts：扩展插件指令不附带内置图标，直接左齐名称与右齐说明
      out.push_back({wname, wname, wdesc, sec_cmd, {}, false, false});
    }
  }
  // 追加已连接 MCP 服务器暴露的 Prompts 为 /mcp:<server>:<prompt> 斜杠命令
  if (plugin_mgr_) {
    if (auto mcp_svc = plugin_mgr_->services().get<plugin::McpManagerService>()) {
      const std::wstring sec_mcp(tr(L"MCP 提示词", L"MCP Prompts"));
      for (const auto& mp : mcp_svc->listPromptSlashCommands()) {
        std::string cmd_key = mp.slash_command;
        if (!cmd_key.empty() && cmd_key.front() == '/') cmd_key.erase(cmd_key.begin());
        const std::wstring wname = utf::utf8ToWide(cmd_key);
        out.push_back({wname, wname, utf::utf8ToWide(mp.description), sec_mcp, L"puzzle", false, false});
      }
    }
  }
  return out;
}

std::vector<SlashCommandUiItem> AppController::listComposerSkills() const {
  const int64_t now_ms = nowEpochMs();
  const auto dyn_skills = tools_ ? tools_->dynamicSkills() : nullptr;
  const uint64_t dyn_rev = dyn_skills ? dyn_skills->revision() : 0u;
  const bool remote_host = isActiveWorkspaceRemote();
  if (cached_skills_ws_ == active_workspace_w_ &&
      cached_skills_dyn_rev_ == dyn_rev &&
      cached_skills_gen_ == chat_view_generation_ &&
      cached_skills_remote_ == remote_host &&
      cached_skills_sid_ == active_session_id_ &&
      (now_ms - cached_skills_ms_) < 5000 && !cached_skills_.empty()) {
    return cached_skills_;
  }

  std::vector<compat::SkillDescriptor> discovered;
  std::unordered_set<std::string> seen_names;
  auto appendUnique = [&](std::string name, std::string desc, std::filesystem::path md_path = {}) {
    if (name.empty() || !seen_names.insert(name).second) return;
    discovered.push_back({std::move(name), std::move(desc), std::move(md_path), false});
  };

  // 1) 本机磁盘技能（远端执行宿主过滤本机文件系统技能；用户 / 菜单允许仅手动调用的技能）
  if (!remote_host) {
    std::optional<std::filesystem::path> ws_opt;
    if (!active_workspace_w_.empty()) ws_opt = std::filesystem::path(active_workspace_w_);
    for (auto& sk : compat::discoverSkills(dsh_home_, ws_opt)) {
      if (sk.name.empty()) continue;
      appendUnique(std::move(sk.name), std::move(sk.description), std::move(sk.skill_md_path));
    }
  }

  // 2) 上下文感知动态技能注册表（按 user_invocable 过滤，避免内部模型专用技能泄漏到用户 / 菜单）
  if (dyn_skills) {
    const agent::SkillQueryContext qctx{0, remote_host, active_session_id_};
    for (auto& entry : dyn_skills->collectAll(qctx)) {
      if (entry.name.empty() || !entry.user_invocable) continue;
      appendUnique(std::move(entry.name), std::move(entry.description), std::move(entry.resource_dir));
    }
  }

  // 3) 内置默认技能（不覆盖高优先级同名技能）
  appendUnique("dsh-doc",
               "Official guide for authoring custom Agent Presets, Plugin Bundles, and Skills in DSH-N.");
  appendUnique("office",
               "Inspect, render, convert, and recalculate Word, Excel, PowerPoint, and PDF documents.");

  // 4) 聚合已启用非官方连接器插件真实注册的捆绑技能（官方连接器技能已由第 2 步动态注册表统一受远端与就绪门控）
  if (plugin_mgr_) {
    for (const auto& info : plugin_mgr_->listPlugins()) {
      if (info.state != plugin::PluginState::Active) continue;
      if (info.manifest.official_connector) continue;
      for (const auto& c : info.components) {
        if (c.kind == "skill" && c.enabled && c.toggleable) appendUnique(c.id, c.detail);
      }
    }
  }
  std::sort(discovered.begin(), discovered.end(),
            [](const compat::SkillDescriptor& a, const compat::SkillDescriptor& b) { return a.name < b.name; });

  std::vector<SlashCommandUiItem> out;
  out.reserve(discovered.size());
  for (const auto& sk : discovered) {
    const std::wstring wname = utf::utf8ToWide(sk.name);
    // section 不写入语言无关缓存，由 queryComposerSuggestions 按当前语言实时生成
    out.push_back({wname, wname, utf::utf8ToWide(sk.description), {}, {}, true, false});
  }
  cached_skills_ws_ = active_workspace_w_;
  cached_skills_dyn_rev_ = dyn_rev;
  cached_skills_gen_ = chat_view_generation_;
  cached_skills_remote_ = remote_host;
  cached_skills_sid_ = active_session_id_;
  cached_skills_ms_ = now_ms;
  cached_skills_ = out;
  return out;
}

std::vector<el::ui::MentionItem> AppController::queryComposerSuggestions(std::wstring_view query,
                                                                         wchar_t prefix,
                                                                         bool leading) const {
  // 模糊子序列打分：前缀/精确 > 词边界 > 连续子串 > 有序子序列（-1 表示不匹配）
  auto fuzzyScore = [](std::wstring_view hay, std::wstring_view ndl) -> int {
    if (ndl.empty()) return 100;
    auto eq = [](wchar_t a, wchar_t b) { return std::towlower(a) == std::towlower(b); };
    if (hay.size() >= ndl.size()) {
      bool pref = true;
      for (size_t i = 0; i < ndl.size(); ++i) {
        if (!eq(hay[i], ndl[i])) { pref = false; break; }
      }
      if (pref) return (hay.size() == ndl.size()) ? 1000 : 850;
    }
    auto it = std::search(hay.begin(), hay.end(), ndl.begin(), ndl.end(), eq);
    if (it != hay.end()) {
      const size_t pos = static_cast<size_t>(std::distance(hay.begin(), it));
      const bool boundary = (pos == 0 || hay[pos - 1] == L'/' || hay[pos - 1] == L'_' ||
                             hay[pos - 1] == L'-' || hay[pos - 1] == L' ');
      return boundary ? 700 : 520;
    }
    size_t qi = 0;
    int score = 200;
    for (size_t hi = 0; hi < hay.size() && qi < ndl.size(); ++hi) {
      if (eq(hay[hi], ndl[qi])) {
        if (hi == 0 || hay[hi - 1] == L'/' || hay[hi - 1] == L'_' || hay[hi - 1] == L'-') score += 18;
        ++qi;
      }
    }
    return (qi == ndl.size()) ? score : -1;
  };
  auto equalsIgnoreCase = [](std::wstring_view a, std::wstring_view b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
      if (std::towlower(a[i]) != std::towlower(b[i])) return false;
    }
    return true;
  };

  struct Ranked {
    int score = 0;
    el::ui::MentionItem item;
  };
  std::vector<Ranked> ranked;

  if (prefix == L'/') {
    const auto cmds = listComposerSlashCommands();
    const auto skills = listComposerSkills();
    std::unordered_set<std::wstring> cmd_names;
    std::vector<Ranked> cmd_ranked;
    for (const auto& sc : cmds) {
      cmd_names.insert(sc.name);
      if (sc.leading_only && !leading) continue;
      // 对齐原版：同时按英文 name 与本地化 label 匹配，避免描述文本误抢 Enter
      const int s_name = fuzzyScore(sc.name, query);
      const int s_lbl = sc.label.empty() ? -1 : fuzzyScore(sc.label, query);
      const int best = std::max(s_name, s_lbl);
      if (best < 0) continue;
      el::ui::MentionItem it;
      it.key = L"cmd:" + sc.name;
      it.value = sc.name;
      it.label = sc.label.empty() ? sc.name : sc.label;
      if (!equalsIgnoreCase(it.label, sc.name)) it.alias = sc.name;
      it.description = sc.description;
      it.section = query.empty() ? sc.section : std::wstring(tr(L"指令", L"Commands"));
      it.icon = sc.icon;
      cmd_ranked.push_back({best, std::move(it)});
    }
    if (!query.empty()) {
      std::stable_sort(cmd_ranked.begin(), cmd_ranked.end(),
                       [](const Ranked& a, const Ranked& b) { return a.score > b.score; });
    }

    std::vector<Ranked> skill_ranked;
    for (const auto& sk : skills) {
      if (cmd_names.contains(sk.name)) continue;
      const int best = fuzzyScore(sk.name, query);
      if (best < 0) continue;
      el::ui::MentionItem it;
      it.key = L"skill:" + sk.name;
      it.value = sk.name;
      it.label = sk.name;
      it.description = sk.description;
      it.section = std::wstring(tr(L"技能", L"Skills"));
      skill_ranked.push_back({best, std::move(it)});
    }
    if (!query.empty()) {
      std::stable_sort(skill_ranked.begin(), skill_ranked.end(),
                       [](const Ranked& a, const Ranked& b) { return a.score > b.score; });
    }

    std::vector<el::ui::MentionItem> out;
    out.reserve(cmd_ranked.size() + skill_ranked.size());
    for (auto& r : cmd_ranked) out.push_back(std::move(r.item));
    for (auto& r : skill_ranked) out.push_back(std::move(r.item));
    return out;
  }

  if (prefix == L'@' || prefix == 0) {
    const std::wstring sec_files(tr(L"文件", L"Files"));
    const std::wstring sec_sessions(tr(L"对话", L"Sessions"));
    std::unordered_set<std::wstring> seen_dirs;
    std::vector<Ranked> file_ranked;
    const auto& ws_files = dock_state_.workspaceFilesUtf8();
    for (const auto& f : ws_files) {
      const size_t slash = f.rfind('/');
      if (slash == std::string::npos || slash == 0) continue;
      const std::wstring wdir = utf::utf8ToWide(f.substr(0, slash + 1));
      if (!seen_dirs.insert(wdir).second) continue;
      const int sc = fuzzyScore(wdir, query);
      if (sc < 0) continue;
      el::ui::MentionItem it;
      it.key = L"dir:" + wdir;
      it.value = (wdir.find(L' ') != std::wstring::npos) ? (L"\"" + wdir + L"\"") : wdir;
      it.label = wdir;
      it.icon = L"folder";
      it.section = sec_files;
      it.description = std::wstring(tr(L"目录", L"Folder"));
      file_ranked.push_back({sc + 20, std::move(it)});
    }
    std::stable_sort(file_ranked.begin(), file_ranked.end(),
                     [](const Ranked& a, const Ranked& b) { return a.score > b.score; });
    if (file_ranked.size() > 6) file_ranked.resize(6);

    for (const auto& f : ws_files) {
      const std::wstring wf = utf::utf8ToWide(f);
      const size_t slash = wf.rfind(L'/');
      const std::wstring base = (slash != std::wstring::npos) ? wf.substr(slash + 1) : wf;
      const int b_sc = fuzzyScore(base, query);
      const int w_sc = fuzzyScore(wf, query);
      const int sc = std::max(b_sc >= 0 ? (b_sc + 40) : -1, w_sc);
      if (sc >= 0) {
        el::ui::MentionItem it;
        it.key = L"file:" + wf;
        it.value = (wf.find(L' ') != std::wstring::npos) ? (L"\"" + wf + L"\"") : wf;
        it.label = base;
        it.section = sec_files;
        it.description = (slash != std::wstring::npos) ? wf.substr(0, slash) : std::wstring(tr(L"文件", L"File"));
        file_ranked.push_back({sc, std::move(it)});
      }
    }
    std::stable_sort(file_ranked.begin(), file_ranked.end(), [](const Ranked& a, const Ranked& b) { return a.score > b.score; });

    std::vector<Ranked> sess_ranked;
    for (const auto& s : sessions_) {
      // 排除内部子代理会话，避免在 @ 会话引用中泄漏子代理条目
      if (s.archived || s.id == active_session_id_ || compat::isHiddenChildOrigin(s.origin)) continue;
      const int sc = fuzzyScore(s.title, query);
      if (sc >= 0) {
        el::ui::MentionItem it;
        it.key = L"sess:" + utf::utf8ToWide(s.id);
        it.value = L"session:" + utf::utf8ToWide(s.id);
        it.label = s.title;
        it.section = sec_sessions;
        const std::wstring age = formatRelativeAge(s.modified_ms);
        it.description = age.empty() ? std::wstring(tr(L"对话", L"Session")) : age;
        sess_ranked.push_back({sc, std::move(it)});
      }
    }
    std::stable_sort(sess_ranked.begin(), sess_ranked.end(), [](const Ranked& a, const Ranked& b) { return a.score > b.score; });

    std::vector<el::ui::MentionItem> out;
    for (size_t i = 0; i < file_ranked.size() && i < 12; ++i) out.push_back(std::move(file_ranked[i].item));
    for (size_t i = 0; i < sess_ranked.size() && out.size() < 18; ++i) out.push_back(std::move(sess_ranked[i].item));
    return out;
  }
  return {};
}

std::vector<llm::ContentBlock> AppController::encodeImageAttachmentBlocks(
    const std::vector<std::wstring>& paths, const llm::ModelSelection& sel) const {
  std::vector<llm::ContentBlock> blocks;
  if (paths.empty() || !att_store_ || !agent::modelSupportsImages(providers_, sel)) return blocks;
  for (const auto& wp : paths) {
    std::filesystem::path fp(wp);
    std::string ext = utf::wideToUtf8(fp.extension().wstring());
    for (char& c : ext) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    std::string mime;
    if (ext == ".png") mime = "image/png";
    else if (ext == ".jpg" || ext == ".jpeg") mime = "image/jpeg";
    else if (ext == ".gif") mime = "image/gif";
    else if (ext == ".webp") mime = "image/webp";
    if (mime.empty()) continue;

    std::error_code ec;
    const auto fsz = std::filesystem::file_size(fp, ec);
    if (ec || fsz == 0 || fsz > 32u * 1024u * 1024u) continue;
    std::ifstream in(compat::toNativeLongPath(fp), std::ios::binary);
    if (!in.is_open()) continue;
    std::vector<uint8_t> bytes(static_cast<size_t>(fsz));
    in.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    if (!in) continue;
    auto meta = compat::inspectImageBytes(bytes);
    if (!meta.has_value() || meta->width <= 0 || meta->height <= 0) continue;
    if (auto stored = att_store_->putBytes(bytes); stored) {
      llm::ContentBlock ib;
      ib.type = llm::ContentBlock::Type::Image;
      ib.image_media_type = meta->media_type;
      ib.image_hash = compat::canonicalAttachmentId(stored.value());
      ib.file_name = utf::wideToUtf8(fp.filename().wstring());
      ib.file_bytes = static_cast<int64_t>(bytes.size());
      ib.image_width = meta->width;
      ib.image_height = meta->height;
      blocks.push_back(std::move(ib));
    }
  }
  return blocks;
}

void AppController::steerQueuedPrompt(const std::string& id) {
  if (update_install_locked_ || id.empty()) return;
  if (!isAgentRunning()) {
    // 停止后处于空闲态时，将选中排队项作为首轮立即发出，其余保留项按原序重新挂入新轮次队列
    std::optional<QueuedPromptItem> chosen;
    std::vector<QueuedPromptItem> rest;
    for (const auto& q : queued_prompts_) {
      if (!chosen.has_value() && q.id == id && !q.steering) {
        chosen = q;
      } else {
        rest.push_back(q);
      }
    }
    if (!chosen.has_value()) return;
    dispatchQueuedSequenceFromIdle(std::move(*chosen), std::move(rest));
    return;
  }

  std::wstring txt;
  std::vector<std::wstring> atts;
  bool found = false;
  for (const auto& q : queued_prompts_) {
    if (q.id == id && !q.steering) {
      txt = q.text;
      atts = q.attachments;
      found = true;
      break;
    }
  }
  if (!found) return;
  removeQueuedPrompt(id);
  (void)tryEnqueueRunningTurn(utf::wideToUtf8(txt), agent::InboxTarget::Steering, std::move(atts));
  showSidebarToast(std::wstring(tr(L"已将该条排队消息转为插话发送", L"Steered queued message")),
                   ToastTone::Neutral);
  notifyUiChanged();
}

void AppController::steerAllQueuedPrompts() {
  if (update_install_locked_ || queued_prompts_.empty()) return;
  if (!isAgentRunning()) {
    for (const auto& q : queued_prompts_) {
      if (!q.steering) {
        steerQueuedPrompt(q.id);
        return;
      }
    }
    return;
  }

  std::vector<std::pair<std::wstring, std::vector<std::wstring>>> pending;
  std::vector<std::string> ids_to_remove;
  for (const auto& q : queued_prompts_) {
    if (!q.steering) {
      pending.emplace_back(q.text, q.attachments);
      ids_to_remove.push_back(q.id);
    }
  }
  if (pending.empty()) return;
  for (const auto& id : ids_to_remove) removeQueuedPrompt(id);
  for (auto& [t, atts] : pending) {
    (void)tryEnqueueRunningTurn(utf::wideToUtf8(t), agent::InboxTarget::Steering, std::move(atts));
  }
  showSidebarToast(std::wstring(tr(L"已将排队消息转为插话发送", L"Steered queued messages")),
                   ToastTone::Neutral);
  notifyUiChanged();
}

std::shared_ptr<plugin::SessionAutoResumeService> AppController::autoResumeService() const {
  if (!plugin_mgr_) return nullptr;
  return plugin_mgr_->services().get<plugin::SessionAutoResumeService>();
}

void AppController::setSessionPanelPinned(bool p) {
  if (session_panel_pinned_ == p) return;
  session_panel_pinned_ = p;
  persistUiPrefsJsonAsync();
  notifyUiChanged();
}

void AppController::setSessionPanelOverlayOpen(bool o) {
  if (session_panel_overlay_open_ == o) return;
  session_panel_overlay_open_ = o;
  notifyUiChanged();
}

void AppController::toggleSessionPanel(bool can_dock) {
  if (can_dock) {
    session_panel_pinned_ = !session_panel_pinned_;
    session_panel_overlay_open_ = false;
    persistUiPrefsJsonAsync();
  } else {
    session_panel_overlay_open_ = !session_panel_overlay_open_;
  }
  notifyUiChanged();
}

void AppController::setSessionPanelSectionOrder(std::vector<std::string> order) {
  session_panel_section_order_ = std::move(order);
  persistUiPrefsJsonAsync();
  notifyUiChanged();
}

SessionPanelSnapshot AppController::buildActiveSessionPanelSnapshot() const {
  SessionActivityInputs in;
  in.english = isEnglish();
  in.session_id = active_session_id_;
  in.workspace_utf8 = utf::wideToUtf8(active_workspace_w_);
  in.environment_id = active_environment_id_;
  in.environment_cwd = active_environment_cwd_;
  in.subagents = &active_spawned_subagents_;
  in.all_sessions = &sessions_;
  in.sidechat_enabled = isSidechatEnabled();
  in.team = &active_team_projection_;
  std::vector<SessionJobSummary> session_jobs;
  if (!active_session_id_.empty()) {
    for (const auto& j : exec::BackgroundJobManager::shared().listJobs(active_session_id_)) {
      if (!j.running && isSettledJobCleared(active_session_id_, j.job_id)) continue;
      session_jobs.push_back({j.job_id, utf::utf8ToWide(j.command), j.running, j.exit_code,
                              j.started_at_ms, j.finished_at_ms, utf::utf8ToWide(j.combined_output_preview)});
    }
  }
  in.jobs = &session_jobs;

  if (plugin_mgr_ && !in.workspace_utf8.empty()) {
    if (auto forge = plugin_mgr_->services().get<plugin::ForgeService>()) {
      const auto fv = forge->snapshotForWorkspace(in.workspace_utf8);
      in.forge_branch = fv.head_branch;
      if (fv.readiness == plugin::ForgePrView::Readiness::Ready && fv.number > 0) {
        in.forge_pr_number = fv.number;
        in.forge_pr_title = fv.title;
        in.forge_checks_rollup = fv.checks_rollup;
      }
    }
  }
  std::vector<plugin::CuaSessionAppRow> cua_apps;
  if (plugin_mgr_ && !active_session_id_.empty()) {
    if (auto cua = plugin_mgr_->services().get<plugin::CuaAccessService>()) {
      cua_apps = cua->listSessionApps(active_session_id_);
      if (!cua_apps.empty()) in.cua_apps = &cua_apps;
    }
  }
  return buildSessionPanelSnapshot(in);
}

void AppController::forkSideSession(std::string initial_prompt, el::dock::PaneId target_pane) {
  if (update_install_locked_ || !isSidechatEnabled()) return;
  if (active_session_id_.empty() || active_log_path_.empty()) {
    showSidebarToast(std::wstring(tr(L"请先开始对话后再使用 /side 侧边对话",
                                     L"Start a conversation before opening a side chat")),
                     ToastTone::Warning);
    return;
  }
  for (const auto& s : sessions_) {
    if (s.id == active_session_id_) {
      if (compat::isSubagentOrigin(s.origin)) {
        showSidebarToast(std::wstring(tr(L"子智能体会话不能发起侧边对话",
                                         L"A subagent session cannot start a side chat")),
                         ToastTone::Warning);
        return;
      }
      if (compat::isSideOrigin(s.origin)) {
        showSidebarToast(std::wstring(tr(L"侧边对话不支持再次嵌套分支",
                                         L"Side chats cannot be nested")),
                         ToastTone::Warning);
        return;
      }
      break;
    }
  }

  auto self = shared_from_this();
  pool_.post([self,
              parent_id = active_session_id_,
              src_log_path = active_log_path_,
              cwd_utf8 = utf::wideToUtf8(active_workspace_w_),
              base_title = active_session_title_,
              initial_prompt = std::move(initial_prompt),
              target_pane]() mutable {
    auto res = createForkedSessionOnDisk(*self->session_store_, *self->workspace_store_, self->dsh_home_,
                                         parent_id, src_log_path, cwd_utf8, base_title,
                                         UINT64_MAX, 0, self->liveProjectionPrefs().english, false, "side");
    if (!res) {
      const auto err = utf::utf8ToWide(res.error().message);
      self->postUi([self, err]() { self->showSidebarToast(err, ToastTone::Warning); }, el::PostScope::Recompose);
      return;
    }
    const std::string child_id = res.value().row.id;
    const std::wstring child_title = res.value().row.title;
    if (!initial_prompt.empty() && self->session_mgr_) {
      if (auto drv = self->session_mgr_->wakeupDriver()) {
        (void)drv->wakeSession(child_id, initial_prompt, {{"kind", "user"}}, agent::InboxTarget::NextTurn);
      } else if (auto attached = self->session_mgr_->attachSessionById(child_id); attached) {
        attached.value()->enqueueMessage(initial_prompt, agent::InboxTarget::NextTurn);
      }
    }
    const bool has_initial = !initial_prompt.empty();
    self->postUi([self, forked = std::move(res.value()), child_id, child_title, has_initial, target_pane]() mutable {
      self->upsertSessionRow(std::move(forked.row), true);
      if (has_initial) self->notifySidechatUsageIfNeeded(child_id);
      self->rebuildWorkspaceGroups(self->known_workspaces_);
      self->openSessionInDock(child_id, child_title, target_pane);
    }, el::PostScope::Recompose);
  });
}

// 拖拽侧栏会话到输入框松手后，在光标位点插入 @session:<id> 引用令牌并聚焦输入框
void AppController::insertSessionReferenceAtCaret(const std::string& session_id) {
  if (session_id.empty() || session_id == active_session_id_) return;
  const std::wstring token = L"@session:" + utf::utf8ToWide(session_id);
  size_t pos = composer_draft_.size();
  if (composer_caret_pos_ >= 0 && static_cast<size_t>(composer_caret_pos_) <= composer_draft_.size()) {
    pos = static_cast<size_t>(composer_caret_pos_);
  }
  const bool need_lead_space = (pos > 0 && !std::iswspace(composer_draft_[pos - 1]));
  const bool need_trail_space = (pos >= composer_draft_.size() || !std::iswspace(composer_draft_[pos]));
  std::wstring insert_str;
  if (need_lead_space) insert_str.push_back(L' ');
  insert_str += token;
  if (need_trail_space) insert_str.push_back(L' ');
  composer_draft_.insert(pos, insert_str);
  const int new_caret = static_cast<int>(pos + insert_str.size());
  composer_caret_pos_ = new_caret;
  requestComposerCaretAt(new_caret);
  saveCurrentSessionDraft();
  requestFocusComposer();
}

// 侧边对话助手回复「引用到主对话」：格式化为 Markdown 引用块写入主会话输入框并退出 Dock 全屏
void AppController::insertSidechatQuoteToMain(std::wstring quote_text) {
  if (quote_text.empty()) return;
  quoteTextToComposer(quote_text);
  if (dock_state_.isFullscreen()) {
    dock_state_.setFullscreen(false);
  }
  dock_focused_ = false;
  requestFocusComposer();
}

// 侧边对话首次真正发生用户对话使用时，向源主会话写入 ignorable:true 的 plugin:client-ui-sidechat/forked 事件
void AppController::notifySidechatUsageIfNeeded(const std::string& sid) {
  if (!isSidechatEnabled() || sid.empty() || notified_sidechat_parents_.contains(sid)) return;
  std::string parent_id;
  int64_t child_created_ms = 0;
  for (const auto& r : sessions_) {
    if (r.id == sid) {
      if (!compat::isSideOrigin(r.origin) || r.parent_session_id.empty()) return;
      parent_id = r.parent_session_id;
      child_created_ms = r.created_ms > 0 ? r.created_ms : nowEpochMs();
      break;
    }
  }
  if (parent_id.empty()) return;
  notified_sidechat_parents_.insert(sid);

  std::filesystem::path parent_log;
  for (const auto& r : sessions_) {
    if (r.id == parent_id) {
      parent_log = r.log_path;
      break;
    }
  }
  if (parent_id == active_session_id_) {
    if (std::find(active_side_conversation_ids_.begin(), active_side_conversation_ids_.end(), sid) ==
        active_side_conversation_ids_.end()) {
      active_side_conversation_ids_.push_back(sid);
    }
  }

  auto self = shared_from_this();
  sessionStrandFor(parent_id)->post([self, parent_id, parent_log, child_id = sid, child_created_ms]() {
    // 严格对齐原版 client-ui-sidechat/projection.ts recordSchema(.strict()): { sourceId, childId, childCreatedAt }
    nlohmann::json payload = {
        {"sourceId", parent_id},
        {"childId", child_id},
        {"childCreatedAt", child_created_ms},
    };
    if (auto live = self->findLiveAgentFor(parent_id)) {
      (void)live->appendPluginEvent("client-ui-sidechat", "forked", std::move(payload));
      return;
    }
    if (parent_log.empty() || !self->session_store_) return;
    auto wh = self->session_store_->openForWrite(parent_log);
    if (!wh) return;
    compat::SessionEvent ev;
    ev.seq = wh.value().nextSeq();
    ev.time_ms = nowEpochMs();
    ev.type = std::string(compat::kSidechatForkedRecordType);
    ev.ignorable = true;
    ev.data = std::move(payload);
    (void)wh.value().appendEvents({std::move(ev)});
    wh.value().close();
    self->invalidateCachedSessionIndex(parent_log);
  });
}

// 关闭最后一个指向未曾使用的侧边对话的 Dock 标签时，静默归档避免留下垃圾空会话
void AppController::archiveUnusedSidechatIfClosed(const std::string& sid) {
  if (!isSidechatEnabled() || sid.empty() || notified_sidechat_parents_.contains(sid)) return;
  std::filesystem::path log_path;
  bool is_side = false;
  for (const auto& r : sessions_) {
    if (r.id == sid) {
      is_side = compat::isSideOrigin(r.origin);
      log_path = r.log_path;
      if (r.archived) return;
      break;
    }
  }
  if (!is_side || log_path.empty()) return;

  // 若仍有其他 Dock 标签展示同一侧边对话，暂不归档（tab.contentId 为裸 session_id）
  if (auto dm = dock_state_.dockModel()) {
    const std::wstring target_cid = utf::utf8ToWide(sid);
    for (const auto& [_, pane] : dm->state().panes) {
      for (const auto& tid : pane.tabs) {
        if (const auto* tab = dm->findTab(tid); tab && tab->kind == L"session" && tab->contentId == target_cid) {
          return;
        }
      }
    }
  }

  auto self = shared_from_this();
  pool_.post([self, sid, log_path]() {
    bool has_new_activity = false;
    bool past_fork_divider = false;
    (void)self->session_store_->scanSession(log_path, [&](compat::SessionEvent&& ev) {
      if (ev.type == "session/fork") {
        past_fork_divider = true;
        return true;
      }
      if (!past_fork_divider) return true;
      if (ev.type == "turn/start" || ev.type == "user/message" || ev.type == "command/run" ||
          ev.type == "compaction/start" || ev.type == "compaction/summary" ||
          ev.type == "agent/inbox/spliced") {
        has_new_activity = true;
        return false;
      }
      return true;
    });
    if (has_new_activity) return;
    self->postUi([self, sid]() {
      self->setSessionArchived(sid, true, /*silent=*/true);
    }, el::PostScope::Recompose);
  });
}

}  // namespace dsh::ui
