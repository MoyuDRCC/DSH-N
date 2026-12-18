// AppController 输入框斜杠命令、@ 引用自动补全、图像附件编码与排队插话管理
#include "ui/state/app_controller.h"

#include "agent/dynamic_skill_registry.h"
#include "agent/preset_registry.h"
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
  return listComposerSlashCommandsForSession(active_session_id_, /*include_main_only=*/true);
}

std::vector<SlashCommandUiItem> AppController::listComposerSlashCommandsForSession(
    std::string_view session_id,
    bool include_main_only) const {
  const std::wstring sec_add(tr(L"添加", L"Add"));
  const std::wstring sec_cmd(tr(L"指令", L"Commands"));
  auto specLeadingOnly = [&](std::string_view name, bool default_leading) {
    if (slash_commands_) {
      if (auto sp = slash_commands_->findByNameOrAlias(name)) return sp->leading_only;
    }
    return default_leading;
  };
  auto specDesc = [&](std::string_view name) -> std::wstring {
    if (slash_commands_) {
      if (auto sp = slash_commands_->findByNameOrAlias(name)) {
        const std::string& s = isEnglish() ? sp->summary_en : sp->summary_zh;
        if (!s.empty()) return utf::utf8ToWide(s);
      }
    }
    return {};
  };

  std::vector<SlashCommandUiItem> out;
  // 分组 1：添加（固定顺序：file / goal / plan / feedback）
  out.push_back({L"file", std::wstring(tr(L"文件", L"File")), {}, sec_add, L"paperclip", false, false});
  out.push_back({L"goal", std::wstring(tr(L"目标", L"Goal")), specDesc("goal"),
                 sec_add, L"goal", false, specLeadingOnly("goal", true)});
  if (isPlanModeAllowedForSession(session_id)) {
    out.push_back({L"plan", std::wstring(tr(L"计划", L"Plan")), specDesc("plan"),
                   sec_add, L"plan", false, specLeadingOnly("plan", true)});
  }
  out.push_back({L"feedback", std::wstring(tr(L"反馈", L"Feedback")), specDesc("feedback"),
                 sec_add, L"feedback", false, specLeadingOnly("feedback", true)});

  // 分组 2：指令（固定顺序：compact / permission / model / export + 其他非内置插件指令）
  out.push_back({L"compact", std::wstring(tr(L"压缩", L"Compact")), specDesc("compact"),
                 sec_cmd, L"compact", false, specLeadingOnly("compact", false)});
  out.push_back({L"permission", std::wstring(tr(L"权限", L"Permission")), specDesc("permission"),
                 sec_cmd, L"permission", false, specLeadingOnly("permission", true)});
  out.push_back({L"model", std::wstring(tr(L"模型", L"Model")),
                 std::wstring(tr(L"选择本会话使用的模型", L"Select the model for this conversation")),
                 sec_cmd, L"model", false, false});
  out.push_back({L"export", std::wstring(tr(L"下载日志", L"Export")), specDesc("export"),
                 sec_cmd, L"export", false, specLeadingOnly("export", false)});

  if (slash_commands_) {
    for (const auto& sc : slash_commands_->list()) {
      if (sc.builtin) continue;
      // 非主区会话过滤依赖主区专属面板的命令
      if (!include_main_only && (sc.name == "side" || sc.name == "timeline")) {
        continue;
      }
      const std::wstring wname = utf::utf8ToWide(sc.name);
      bool dup = false;
      for (const auto& ex : out) {
        if (ex.name == wname) { dup = true; break; }
      }
      if (dup) continue;
      const std::wstring wdesc = utf::utf8ToWide(isEnglish() ? sc.summary_en : sc.summary_zh);
      out.push_back({wname, wname, wdesc, sec_cmd, {}, false, sc.leading_only});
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
  return listComposerSkillsForSession(active_session_id_);
}

std::vector<SlashCommandUiItem> AppController::listComposerSkillsForSession(std::string_view session_id) const {
  const std::string target_sid(session_id);
  const bool is_active = (target_sid == active_session_id_);
  const std::wstring target_ws_w = workspacePathForSession(target_sid);
  const bool target_remote = is_active ? isActiveWorkspaceRemote() : target_ws_w.starts_with(L"ssh://");
  const int64_t now_ms = nowEpochMs();
  const auto dyn_skills = tools_ ? tools_->dynamicSkills() : nullptr;
  const uint64_t dyn_rev = dyn_skills ? dyn_skills->revision() : 0u;

  std::string preset_id;
  if (is_active) {
    preset_id = active_session_id_.empty() ? heroSelectedPreset() : active_session_preset_id_;
  } else if (auto live = findLiveAgentFor(target_sid)) {
    preset_id = live->options().preset;
  }
  if (preset_id.empty()) {
    for (const auto& r : sessions_) {
      if (r.id == target_sid) {
        preset_id = r.agent_preset;
        break;
      }
    }
  }
  if (preset_id.empty()) preset_id = defaultAgentPreset();

  const std::string cache_key = target_sid + "|" + preset_id + "|" + utf::wideToUtf8(target_ws_w);
  if (auto it = skills_cache_.find(cache_key); it != skills_cache_.end()) {
    const auto& entry = it->second;
    const bool gen_ok = !is_active || (entry.chat_gen == chat_view_generation_);
    if (entry.workspace_w == target_ws_w && entry.dyn_rev == dyn_rev &&
        entry.remote == target_remote && gen_ok &&
        (now_ms - entry.cached_ms) < 5000 && !entry.items.empty()) {
      return entry.items;
    }
  }

  std::unordered_set<std::string> excluded_skills;
  if (auto pdesc = agent::AgentPresetRegistry::shared().find(preset_id);
      pdesc.has_value() && !pdesc->isBroken()) {
    for (const auto& ex : pdesc->excluded_skills) excluded_skills.insert(ex);
  }

  // 与模型 <available_skills> 共用单一 4 级技能目录解析器（项目 > 动态注册表 > 内置 > 用户全局）
  agent::SkillCatalogOptions cat_opts;
  cat_opts.dsh_home = dsh_home_;
  if (!target_ws_w.empty()) cat_opts.workspace_root = std::filesystem::path(target_ws_w);
  cat_opts.dynamic_skills = dyn_skills.get();
  cat_opts.query_ctx = agent::SkillQueryContext{0, target_remote, target_sid};
  cat_opts.excluded_skills = excluded_skills.empty() ? nullptr : &excluded_skills;
  cat_opts.require_user_invocable = true;
  const auto discovered = agent::collectOrderedSessionSkills(cat_opts);

  std::vector<SlashCommandUiItem> out;
  out.reserve(discovered.size());
  for (const auto& sk : discovered) {
    const std::wstring wname = utf::utf8ToWide(sk.name);
    // section 不写入语言无关缓存，由 queryComposerSuggestions 按当前语言实时生成
    out.push_back({wname, wname, utf::utf8ToWide(sk.description), {}, {}, true, false});
  }
  if (skills_cache_.size() >= 16u) skills_cache_.clear();
  skills_cache_[cache_key] = SkillsCacheEntry{
      target_ws_w, dyn_rev, chat_view_generation_, target_remote, now_ms, out};
  return out;
}

std::vector<el::ui::MentionItem> AppController::queryComposerSuggestions(std::wstring_view query,
                                                                         wchar_t prefix,
                                                                         bool leading) const {
  return queryComposerSuggestionsForSession(active_session_id_, query, prefix, leading, /*is_main_composer=*/true);
}

std::vector<el::ui::MentionItem> AppController::queryComposerSuggestionsForSession(std::string_view session_id,
                                                                                   std::wstring_view query,
                                                                                   wchar_t prefix,
                                                                                   bool leading,
                                                                                   bool is_main_composer) const {
  const std::string target_sid(session_id);
  const bool same_as_active = (target_sid == active_session_id_);
  const bool include_main_only = is_main_composer && same_as_active;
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
    const auto cmds = listComposerSlashCommandsForSession(target_sid, include_main_only);
    const auto skills = listComposerSkillsForSession(target_sid);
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
      // 排除内部子代理会话及当前目标会话自身，避免在 @ 会话引用中自引用或泄漏子代理
      if (s.archived || s.id == target_sid || compat::isHiddenChildOrigin(s.origin)) continue;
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

std::vector<llm::ContentBlock> AppController::encodeAttachmentBlocks(
    const std::vector<std::wstring>& paths, const llm::ModelSelection& sel) const {
  std::vector<llm::ContentBlock> blocks;
  if (paths.empty() || !att_store_) return blocks;
  const bool vision_ok = agent::modelSupportsImages(providers_, sel);
  for (const auto& wp : paths) {
    if (wp.empty()) continue;
    std::filesystem::path fp(wp);
    if (vision_ok && isSupportedVisionImagePath(wp)) {
      std::error_code ec;
      const auto fsz = std::filesystem::file_size(compat::toNativeLongPath(fp), ec);
      if (ec || fsz == 0 || fsz > 50ull * 1024ull * 1024ull) continue;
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
      continue;
    }

    // 非图片附件统一通过 AttachmentStore::putFile 内容寻址落盘，构造规范 ContentBlock::Type::File
    if (auto stored = att_store_->putFile(fp); stored) {
      llm::ContentBlock fb;
      fb.type = llm::ContentBlock::Type::File;
      fb.image_hash = stored.value().id;
      fb.file_name = stored.value().name;
      fb.file_bytes = static_cast<int64_t>(stored.value().bytes);
      blocks.push_back(std::move(fb));
    }
  }
  return blocks;
}

std::wstring AppController::sessionDraft(std::string_view session_id) const {
  if (session_id == active_session_id_) return composer_draft_;
  const std::string key = session_id.empty() ? "__hero__" : std::string(session_id);
  if (auto it = session_drafts_.find(key); it != session_drafts_.end()) return it->second.draft;
  return {};
}

void AppController::setSessionDraft(std::string_view session_id, std::wstring text) {
  if (session_id == active_session_id_) {
    composer_draft_ = std::move(text);
    saveCurrentSessionDraft();
    notifyUiChanged();
    return;
  }
  const std::string key = session_id.empty() ? "__hero__" : std::string(session_id);
  auto& st = session_drafts_[key];
  st.draft = std::move(text);
  if (st.draft.empty() && st.attachments.empty() && !st.quote_chip.has_value()) {
    session_drafts_.erase(key);
  }
  persistUiPrefsJsonAsync();
  notifyUiChanged();
}

std::vector<std::wstring> AppController::sessionAttachments(std::string_view session_id) const {
  if (session_id == active_session_id_) return pending_attachments_;
  const std::string key = session_id.empty() ? "__hero__" : std::string(session_id);
  if (auto it = session_drafts_.find(key); it != session_drafts_.end()) return it->second.attachments;
  return {};
}

bool AppController::consumeSessionDraftRange(std::string_view session_id, size_t start, size_t end) {
  if (session_id == active_session_id_) {
    return consumeComposerRange(start, end);
  }
  std::wstring cur = sessionDraft(session_id);
  if (start == std::wstring::npos || start > end || end > cur.size()) return false;
  std::wstring next = cur.substr(0, start) + cur.substr(end);
  if (start == 0) {
    while (!next.empty() && (next.front() == L' ' || next.front() == L'\t')) next.erase(next.begin());
  }
  setSessionDraft(session_id, std::move(next));
  return true;
}

// 图片批次统一原子预检（张数 ≤ 20、单张 ≤ 50 MB、总计 ≤ 200 MB），任一超限整批拒绝并提示一次
bool AppController::validateImageBatchForSession(std::string_view session_id,
                                                 const std::vector<std::wstring>& existing_atts,
                                                 const std::vector<std::wstring>& candidate_imgs) {
  if (candidate_imgs.empty()) return true;
  size_t existing_img_count = 0;
  uint64_t total_img_bytes = 0;
  for (const auto& existing : existing_atts) {
    if (!isSupportedVisionImagePath(existing)) continue;
    ++existing_img_count;
    std::error_code ec;
    const auto esz = std::filesystem::file_size(compat::toNativeLongPath(std::filesystem::path(existing)), ec);
    if (!ec) total_img_bytes += esz;
  }
  if (existing_img_count + candidate_imgs.size() > 20u) {
    showSidebarToast(std::wstring(tr(L"单条消息最多附加 20 张图片", L"Up to 20 images per message")),
                     ToastTone::Warning);
    return false;
  }
  for (const auto& img_p : candidate_imgs) {
    std::error_code ec;
    const auto fsz = std::filesystem::file_size(compat::toNativeLongPath(std::filesystem::path(img_p)), ec);
    if (!ec && fsz > 50ull * 1024ull * 1024ull) {
      showSidebarToast(std::wstring(tr(L"单张图片不能超过 50 MB", L"Image exceeds 50 MB limit")),
                       ToastTone::Warning);
      return false;
    }
    if (!ec) total_img_bytes += fsz;
  }
  if (total_img_bytes > 200ull * 1024ull * 1024ull) {
    showSidebarToast(std::wstring(tr(L"单条消息图片总大小不能超过 200 MB",
                                     L"Total image size exceeds 200 MB limit")),
                     ToastTone::Warning);
    return false;
  }
  const llm::ModelSelection sel = modelSelectionForSession(session_id);
  if (!agent::modelSupportsImages(providers_, sel)) {
    showSidebarToast(std::wstring(tr(L"当前模型不支持图片输入，发送前请切换多模态模型",
                                     L"Current model does not support images; switch models before sending")),
                     ToastTone::Neutral);
  }
  return true;
}

void AppController::removePendingAttachmentForSession(std::string_view session_id, size_t index) {
  if (session_id == active_session_id_) {
    if (index < pending_attachments_.size()) {
      pending_attachments_.erase(pending_attachments_.begin() + static_cast<ptrdiff_t>(index));
      saveCurrentSessionDraft();
      notifyUiChanged();
    }
    return;
  }
  const std::string key = session_id.empty() ? "__hero__" : std::string(session_id);
  auto it = session_drafts_.find(key);
  if (it == session_drafts_.end() || index >= it->second.attachments.size()) return;
  it->second.attachments.erase(it->second.attachments.begin() + static_cast<ptrdiff_t>(index));
  if (it->second.draft.empty() && it->second.attachments.empty() && !it->second.quote_chip.has_value()) {
    session_drafts_.erase(it);
  }
  persistUiPrefsJsonAsync();
  notifyUiChanged();
}

void AppController::pickAndAddAttachmentsForSession(std::string_view session_id) {
  if (isReadOnlySubagentSession(session_id)) return;
  el::ui::FileDialogOptions opt;
  opt.mode = el::ui::FileDialogMode::OpenFile;
  opt.multiple = true;
  opt.title = std::wstring(tr(L"选择附件文件", L"Select attachment files"));
  const std::wstring target_ws = workspacePathForSession(session_id);
  if (!target_ws.empty() && !target_ws.starts_with(L"ssh://")) {
    opt.initialDir = target_ws;
  }
  auto chosen = el::ui::showFileDialog(opt);
  for (auto& p : chosen) {
    addPendingAttachmentForSession(session_id, std::move(p));
  }
}

void AppController::addPendingAttachmentForSession(std::string_view session_id, std::wstring path) {
  if (path.empty() || isReadOnlySubagentSession(session_id)) return;
  const bool is_active = (session_id == active_session_id_);
  const std::string key = session_id.empty() ? "__hero__" : std::string(session_id);
  std::vector<std::wstring>& atts = is_active ? pending_attachments_ : session_drafts_[key].attachments;
  if (std::find(atts.begin(), atts.end(), path) != atts.end()) return;
  if (isSupportedVisionImagePath(path)) {
    if (!validateImageBatchForSession(session_id, atts, {path})) return;
  }
  atts.push_back(std::move(path));
  if (is_active) saveCurrentSessionDraft();
  else persistUiPrefsJsonAsync();
  notifyUiChanged();
}

// 拖放与粘贴文件统一入口：
// 1) 子代理按能力校验（只读全拒；可续写子代理拒绝非图片/目录混合批次）；
// 2) 图片批次整批原子预检（张数 ≤ 20、单张 ≤ 50 MB、总计 ≤ 200 MB），任一超限整批拒绝仅弹一次提示；
// 3) 非图片转为 @路径 引用并插入目标会话草稿（主区插在光标处，Dock 追加在末尾）。
void AppController::addDroppedFilesForSession(std::string_view session_id,
                                              const std::vector<std::wstring>& paths) {
  if (paths.empty() || isReadOnlySubagentSession(session_id)) return;
  const bool is_active = (session_id == active_session_id_);

  bool continuable_subagent = false;
  if (is_active) {
    continuable_subagent = active_subagent_lineage_.is_subagent && active_subagent_lineage_.continuable;
  } else {
    for (const auto& r : sessions_) {
      if (r.id == session_id) {
        continuable_subagent = compat::isSubagentOrigin(r.origin);
        break;
      }
    }
  }
  if (continuable_subagent) {
    for (const auto& p : paths) {
      if (p.empty()) continue;
      std::error_code ec;
      const bool is_dir = std::filesystem::is_directory(compat::toNativeLongPath(std::filesystem::path(p)), ec);
      if (is_dir || !isSupportedVisionImagePath(p)) {
        showSidebarToast(std::wstring(tr(L"子代理会话仅支持附加图片",
                                         L"Subagent sessions only support image attachments")),
                         ToastTone::Warning);
        return;
      }
    }
  }

  static const std::vector<std::wstring> kEmptyAtts;
  const std::string key = session_id.empty() ? "__hero__" : std::string(session_id);
  const auto draft_it = session_drafts_.find(key);
  const std::vector<std::wstring>& cur_atts =
      is_active ? pending_attachments_ : (draft_it != session_drafts_.end() ? draft_it->second.attachments : kEmptyAtts);
  std::vector<std::wstring> batch_imgs;
  std::vector<std::wstring> batch_refs;
  for (const auto& p : paths) {
    if (p.empty()) continue;
    std::error_code ec;
    const bool is_dir = std::filesystem::is_directory(compat::toNativeLongPath(std::filesystem::path(p)), ec);
    if (!is_dir && isSupportedVisionImagePath(p)) {
      if (std::find(cur_atts.begin(), cur_atts.end(), p) == cur_atts.end() &&
          std::find(batch_imgs.begin(), batch_imgs.end(), p) == batch_imgs.end()) {
        batch_imgs.push_back(p);
      }
    } else {
      batch_refs.push_back(p);
    }
  }

  bool staged_any_img = false;
  if (!batch_imgs.empty()) {
    if (!validateImageBatchForSession(session_id, cur_atts, batch_imgs)) return;
    std::vector<std::wstring>& dst_atts = is_active ? pending_attachments_ : session_drafts_[key].attachments;
    for (auto& img_p : batch_imgs) dst_atts.push_back(std::move(img_p));
    staged_any_img = true;
  }

  const std::wstring target_ws = workspacePathForSession(session_id);
  const bool is_remote = target_ws.starts_with(L"ssh://");
  const std::filesystem::path ws_root(target_ws);
  std::wstring batch_tokens;
  for (const auto& p : batch_refs) {
    if (is_remote) {
      showSidebarToast(std::wstring(tr(L"远程 SSH 会话不支持直接引用本机路径",
                                       L"Local file paths cannot be referenced in remote SSH sessions")),
                       ToastTone::Warning);
      continue;
    }
    std::filesystem::path fp(p);
    std::error_code ec;
    const bool is_dir = std::filesystem::is_directory(compat::toNativeLongPath(fp), ec);
    std::wstring ref_path = p;
    if (!target_ws.empty()) {
      std::error_code rel_ec;
      auto rel = std::filesystem::relative(fp, ws_root, rel_ec);
      if (!rel_ec && !rel.empty()) {
        std::wstring rw = rel.generic_wstring();
        if (rw != L".." && !rw.starts_with(L"../")) ref_path = std::move(rw);
      }
    }
    for (wchar_t& ch : ref_path) {
      if (ch == L'\\') ch = L'/';
    }
    if (is_dir && !ref_path.empty() && ref_path.back() != L'/') ref_path.push_back(L'/');
    const bool has_space = (ref_path.find(L' ') != std::wstring::npos);
    if (!batch_tokens.empty()) batch_tokens.push_back(L' ');
    batch_tokens += has_space ? (L"@\"" + ref_path + L"\"") : (L"@" + ref_path);
  }

  if (!batch_tokens.empty()) {
    if (is_active) {
      const size_t pos = (composer_caret_pos_ >= 0 &&
                          static_cast<size_t>(composer_caret_pos_) <= composer_draft_.size())
                             ? static_cast<size_t>(composer_caret_pos_)
                             : composer_draft_.size();
      std::wstring ins;
      if (pos > 0 && std::iswspace(static_cast<wint_t>(composer_draft_[pos - 1])) == 0) ins.push_back(L' ');
      ins += batch_tokens;
      if (pos == composer_draft_.size() || std::iswspace(static_cast<wint_t>(composer_draft_[pos])) == 0) {
        ins.push_back(L' ');
      }
      composer_draft_.insert(pos, ins);
      const int new_caret = static_cast<int>(pos + ins.size());
      composer_caret_pos_ = new_caret;
      requestComposerCaretAt(new_caret);
      saveCurrentSessionDraft();
    } else {
      auto& dst_draft = session_drafts_[key].draft;
      if (!dst_draft.empty() && std::iswspace(static_cast<wint_t>(dst_draft.back())) == 0) dst_draft.push_back(L' ');
      dst_draft += batch_tokens;
      dst_draft.push_back(L' ');
      persistUiPrefsJsonAsync();
    }
    notifyUiChanged();
  } else if (staged_any_img) {
    if (is_active) saveCurrentSessionDraft();
    else persistUiPrefsJsonAsync();
    notifyUiChanged();
  }
}

// 原子将单条排队消息转为插话并同步活跃会话 UI 缓存（已被认领时静默收敛，硬错误向上回报）
AppController::SteerItemOutcome AppController::steerOneQueuedItem(
    const std::string& sid,
    bool is_active,
    const std::shared_ptr<agent::AgentLoop>& ag,
    const std::shared_ptr<SessionRunState>& run,
    const std::string& id) {
  (void)sid;
  SteerItemOutcome outcome = SteerItemOutcome::Gone;
  if (id.starts_with("pre-")) {
    if (run) {
      std::scoped_lock rlk(run->mu);
      for (auto& pre : run->pre_attach_inbox) {
        if (pre.id == id && pre.target != agent::InboxTarget::Steering) {
          pre.target = agent::InboxTarget::Steering;
          outcome = SteerItemOutcome::Steered;
          break;
        }
      }
    }
  } else if (ag) {
    auto res = ag->steerQueuedMessage(id);
    if (!res) return SteerItemOutcome::HardError;
    outcome = res.value() ? SteerItemOutcome::Steered : SteerItemOutcome::Gone;
  }

  if (is_active) {
    if (outcome == SteerItemOutcome::Steered) {
      for (auto& q : queued_prompts_) {
        if (q.id == id) {
          q.steering = true;
          break;
        }
      }
    } else {
      queued_prompts_.erase(
          std::remove_if(queued_prompts_.begin(), queued_prompts_.end(),
                         [&](const QueuedPromptItem& q) { return q.id == id; }),
          queued_prompts_.end());
    }
  }
  return outcome;
}

void AppController::steerQueuedPrompt(const std::string& id) {
  steerQueuedPromptForSession(active_session_id_, id);
}

void AppController::steerQueuedPromptForSession(std::string_view session_id, const std::string& id) {
  if (update_install_locked_ || session_id.empty() || id.empty()) return;
  const std::string sid(session_id);
  const bool is_active = (sid == active_session_id_);
  const bool running = is_active ? isAgentRunning() : isSessionActivelyExecuting(sid);
  // 严格对齐原版：仅运行中可插话发送，空闲态停泊队列不可直接插话
  if (!running) return;

  const auto outcome = steerOneQueuedItem(sid, is_active, findLiveAgentFor(sid), findRunState(sid), id);
  if (outcome == SteerItemOutcome::HardError) {
    showSidebarToast(std::wstring(tr(L"插话发送失败，请重试。", L"Failed to steer queued message. Please try again.")),
                     ToastTone::Warning);
  } else if (outcome == SteerItemOutcome::Steered && is_active) {
    ++user_submit_seq_;
  }
  notifyUiChanged();
}

void AppController::steerAllQueuedPrompts() {
  steerAllQueuedPromptsForSession(active_session_id_);
}

void AppController::steerAllQueuedPromptsForSession(std::string_view session_id) {
  if (update_install_locked_ || session_id.empty()) return;
  const std::string sid(session_id);
  const bool is_active = (sid == active_session_id_);
  const bool running = is_active ? isAgentRunning() : isSessionActivelyExecuting(sid);
  if (!running) return;

  std::vector<std::string> next_turn_ids;
  const auto items = is_active ? queued_prompts_ : queuedPromptsForSession(sid);
  for (const auto& q : items) {
    if (!q.steering) next_turn_ids.push_back(q.id);
  }
  if (next_turn_ids.empty()) return;

  auto ag = findLiveAgentFor(sid);
  auto run = findRunState(sid);
  bool any_steered = false;
  for (const auto& id : next_turn_ids) {
    const auto outcome = steerOneQueuedItem(sid, is_active, ag, run, id);
    if (outcome == SteerItemOutcome::HardError) {
      showSidebarToast(std::wstring(tr(L"插话发送失败，请重试。", L"Failed to steer queued message. Please try again.")),
                       ToastTone::Warning);
      break;
    }
    if (outcome == SteerItemOutcome::Steered) {
      any_steered = true;
    } else {
      // 已被认领离队或停止：对齐原版 steerQueue 静默收敛并终止剩余遍历
      break;
    }
  }
  if (is_active && any_steered) {
    ++user_submit_seq_;
  }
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

  ForkSessionDiskRequest req;
  req.parent_id = active_session_id_;
  req.src_log_path = active_log_path_;
  req.base_title = active_session_title_;
  req.cut_mode = ForkCutMode::HeadWithClosers;
  req.origin_override = "side";

  auto self = shared_from_this();
  pool_.post([self,
              req = std::move(req),
              initial_prompt = std::move(initial_prompt),
              target_pane]() mutable {
    req.english = self->liveProjectionPrefs().english;
    self->syncLiveParentBeforeFork(req);
    auto res = createForkedSessionOnDisk(*self->session_store_, req);
    if (!res) {
      const auto err = utf::utf8ToWide(res.error().message);
      self->postUi([self, err]() { self->showSidebarToast(err, ToastTone::Warning); }, el::PostScope::Recompose);
      return;
    }
    self->syncForkedSessionSummary(res.value().row);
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
