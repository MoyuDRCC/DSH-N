#include "ui/views/shell/shell_views.h"

#include "agent/multi/tz_zoneinfo.h"
#include "base/utf.h"
#include "ui/theme/dsh_icons.h"
#include "ui/theme/dsh_theme.h"
#include "ui/views/chat/action_card_view.h"
#include "ui/views/inspect/inspect_views.h"

#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <string>

namespace dsh::ui {

namespace {

struct SshTofuPromptView {
  std::wstring host_alias;
  std::wstring endpoint;
  std::wstring algorithm;
  std::wstring fingerprint;
  std::wstring fallback_raw;
};

// 从 ssh_auth 构造的提示文本提取主机地址、算法与公钥指纹，便于弹窗结构化展示
SshTofuPromptView parseSshTofuPrompt(const PendingUserQuestion& q) {
  SshTofuPromptView out;
  constexpr std::string_view kCallPfx = "ssh_hostkey_";
  if (q.call_id.starts_with(kCallPfx)) {
    out.host_alias = utf::utf8ToWide(q.call_id.substr(kCallPfx.size()));
  }
  if (q.questions.empty()) return out;

  const std::string& raw_q = q.questions.front().question;
  out.fallback_raw = utf::utf8ToWide(raw_q);
  size_t pos = 0;
  while (pos < raw_q.size()) {
    size_t nl = raw_q.find('\n', pos);
    std::string_view line = (nl == std::string::npos)
                                ? std::string_view(raw_q).substr(pos)
                                : std::string_view(raw_q).substr(pos, nl - pos);
    pos = (nl == std::string::npos) ? raw_q.size() : nl + 1;
    constexpr std::string_view kHostPfx = "首次连接远程主机 ";
    constexpr std::string_view kAlgoPfx = "算法: ";
    constexpr std::string_view kFpPfx = "公钥指纹: ";
    if (line.starts_with(kHostPfx)) out.endpoint = utf::utf8ToWide(line.substr(kHostPfx.size()));
    else if (line.starts_with(kAlgoPfx)) out.algorithm = utf::utf8ToWide(line.substr(kAlgoPfx.size()));
    else if (line.starts_with(kFpPfx)) out.fingerprint = utf::utf8ToWide(line.substr(kFpPfx.size()));
  }
  return out;
}

// SSH 主机密钥首次信任 (TOFU) 顶层安全弹窗（缓存最近快照以保证退场淡出动画无闪空）
void renderSshTofuModal(const std::shared_ptr<AppController>& ctrl) {
  auto last_view = el::ui::UseState(SshTofuPromptView{});
  auto last_seq = el::ui::UseState<uint64_t>(0);
  const auto& tofu_q = ctrl->pendingSshTofuQuestion();
  const bool is_ssh_tofu = tofu_q.has_value() && !tofu_q->questions.empty();
  if (is_ssh_tofu && last_seq.peek() != tofu_q->req_seq) {
    last_seq.mutate() = tofu_q->req_seq;
    last_view.mutate() = parseSshTofuPrompt(*tofu_q);
  }
  const SshTofuPromptView& view = last_view.peek();
  const DshPalette pal = dshPalette(ctrl->isDarkTheme());

  el::ui::DialogProps ap;
  ap.title = ctrl->tr(L"验证 SSH 主机密钥", L"Verify SSH Host Key");
  ap.width = 540.f;
  ap.titleWeight = 600;
  ap.closeOnEsc = true;
  ap.closeOnClickModal = false;
  ap.showClose = true;
  ap.onClose = [ctrl]() { ctrl->resolveSshTofuQuestion(false); };
  el::ui::Dialog(
      ap,
      [&]() {
        auto renderInfoRow = [&](std::wstring_view label, std::wstring_view value, bool mono) {
          el::ui::Row(el::Mod().fillMaxWidth().gapSize(12.f).alignItems(el::Align::Start), [&]() {
            el::FontSpec lf = el::Tok::font(el::Tk::kFontBase);
            lf.size = 12.f;
            lf.weight = 500;
            el::ui::TextProps lp{label, el::Tk::kFontBase, el::Tk::kColorTextPlaceholder};
            lp.fontSpec = &lf;
            lp.wrap = false;
            el::ui::Text(lp, el::Mod().fixedWidth(84.f));

            const el::TokenId ftok = mono ? el::Tk::kFontMono : el::Tk::kFontBase;
            el::FontSpec vf = el::Tok::font(ftok);
            vf.size = mono ? 12.f : 12.5f;
            vf.weight = mono ? 500 : 400;
            el::ui::TextProps vp{value, ftok, el::Tk::kColorTextPrimary};
            vp.fontSpec = &vf;
            vp.selectable = true;
            el::ui::Text(vp, el::Mod().growWeight(1.f));
          });
        };

        el::ui::Column(el::Mod().fillMaxWidth().gapSize(12.f), [&]() {
          el::ui::Row(
              el::Mod()
                  .fillMaxWidth()
                  .background(pal.warning.withAlpha(ctrl->isDarkTheme() ? 0.14f : 0.10f))
                  .border(pal.warning.withAlpha(0.35f), 0.5f)
                  .radius(10.f)
                  .padding(12.f, 10.f)
                  .gapSize(8.f)
                  .alignItems(el::Align::Center),
              [&]() {
                renderDshIcon(DshIcon::ShieldPerm, 16.f, pal.warning);
                el::FontSpec tf = el::Tok::font(el::Tk::kFontBase);
                tf.size = 12.5f;
                el::ui::TextProps tp{
                    ctrl->tr(L"首次连接该远程服务器，请核对下方公钥指纹后确认是否信任并写入 ~/.ssh/known_hosts。",
                             L"First connection to this SSH host. Verify its public key fingerprint before saving to ~/.ssh/known_hosts."),
                    el::Tk::kFontBase, el::Tk::kColorTextPrimary};
                tp.fontSpec = &tf;
                el::ui::Text(tp, el::Mod().growWeight(1.f));
              });

          el::ui::Column(
              el::Mod()
                  .fillMaxWidth()
                  .background(pal.bg_subtle)
                  .border(pal.border_hairline, 0.5f)
                  .radius(12.f)
                  .padding(14.f, 12.f)
                  .gapSize(8.f),
              [&]() {
                if (!view.endpoint.empty() || !view.fingerprint.empty()) {
                  if (!view.host_alias.empty()) {
                    renderInfoRow(ctrl->tr(L"配置别名", L"Host alias"), view.host_alias, false);
                  }
                  if (!view.endpoint.empty()) {
                    renderInfoRow(ctrl->tr(L"远程地址", L"Endpoint"), view.endpoint, true);
                  }
                  if (!view.algorithm.empty()) {
                    renderInfoRow(ctrl->tr(L"密钥算法", L"Algorithm"), view.algorithm, true);
                  }
                  if (!view.fingerprint.empty()) {
                    renderInfoRow(ctrl->tr(L"公钥指纹", L"Fingerprint"), view.fingerprint, true);
                  }
                } else if (!view.fallback_raw.empty()) {
                  el::ui::TextProps raw_p{view.fallback_raw, el::Tk::kFontMono, el::Tk::kColorTextRegular};
                  raw_p.selectable = true;
                  el::ui::Text(raw_p, el::Mod().fillMaxWidth());
                }
              });
        });
      },
      is_ssh_tofu,
      [&]() {
        el::ui::Row(el::Mod().gapSize(8.f), [&]() {
          el::ui::ButtonProps deny;
          deny.label = ctrl->tr(L"拒绝", L"Reject");
          deny.type = el::ui::ButtonType::Danger;
          deny.onClick = [ctrl]() { ctrl->resolveSshTofuQuestion(false); };
          el::ui::Button(deny);

          el::ui::ButtonProps allow;
          allow.label = ctrl->tr(L"信任并连接", L"Trust & Connect");
          allow.type = el::ui::ButtonType::Primary;
          allow.onClick = [ctrl]() { ctrl->resolveSshTofuQuestion(true); };
          el::ui::Button(allow);
        });
      });
}

}  // namespace

void renderAuxModals(const std::shared_ptr<AppController>& ctrl) {
  // 1) 重命名会话弹窗（仅在弹窗打开或目标会话切换时同步初值，允许清空重输并回车提交）
  auto rename_buf = el::ui::UseState(std::wstring{});
  auto rename_synced_id = el::ui::UseState(std::string{});
  const bool rename_open = ctrl->isRenameModalOpen();
  const std::string rename_sync_key =
      !ctrl->renameModalTargetId().empty()
          ? ctrl->renameModalTargetId()
          : (!ctrl->activeSessionId().empty() ? ctrl->activeSessionId() : std::string("__open__"));
  if (rename_open && rename_synced_id.peek() != rename_sync_key) {
    rename_synced_id.set(rename_sync_key);
    rename_buf.set(ctrl->renameModalTargetTitle());
  } else if (!rename_open && (!rename_synced_id.peek().empty() || !rename_buf.peek().empty())) {
    rename_synced_id.set(std::string{});
    rename_buf.set(std::wstring{});
  }

  el::ui::DialogProps rp;
  rp.title = ctrl->tr(L"重命名会话", L"Rename session");
  rp.width = 380.f;
  rp.titleWeight = 500;
  rp.onClose = [ctrl, rename_buf, rename_synced_id]() mutable {
    rename_buf.set(L"");
    rename_synced_id.set("");
    ctrl->setRenameModalOpen(false);
  };
  el::ui::Dialog(
      rp,
      [&]() {
        el::ui::InputProps in;
        in.value = rename_buf.get();
        in.placeholder = ctrl->tr(L"输入新的会话标题…", L"Enter new session title…");
        in.autoFocus = true;
        in.selectAllOnFocus = true;
        in.onChange = [rename_buf](std::wstring v) mutable { rename_buf.set(std::move(v)); };
        in.onKeyDown = [ctrl, rename_buf, rename_synced_id](el::Event& ev) mutable -> bool {
          if (ev.vk == el::Key::kEnter) {
            const std::wstring v = rename_buf.peek();
            rename_buf.set(L"");
            rename_synced_id.set("");
            if (!v.empty()) ctrl->renameActiveSession(v);
            else ctrl->setRenameModalOpen(false);
            return true;
          }
          return false;
        };
        el::ui::Input(in, el::Mod().fillMaxWidth());
      },
      rename_open,
      [&]() {
        el::ui::Row(el::Mod().gapSize(8.f), [&]() {
          el::ui::ButtonProps cancel;
          cancel.label = ctrl->tr(L"取消", L"Cancel");
          cancel.onClick = [ctrl, rename_buf, rename_synced_id]() mutable {
            rename_buf.set(L"");
            rename_synced_id.set("");
            ctrl->setRenameModalOpen(false);
          };
          el::ui::Button(cancel);

          el::ui::ButtonProps ok;
          ok.label = ctrl->tr(L"保存", L"Save");
          ok.type = el::ui::ButtonType::Primary;
          ok.onClick = [ctrl, rename_buf, rename_synced_id]() mutable {
            const std::wstring v = rename_buf.peek();
            rename_buf.set(L"");
            rename_synced_id.set("");
            if (!v.empty()) ctrl->renameActiveSession(v);
            else ctrl->setRenameModalOpen(false);
          };
          el::ui::Button(ok);
        });
      });

  // 2) 新建自动化任务弹窗（支持固定间隔、每日定点、Cron 五段表达式、RFC 5545 RRULE 与单次延迟）
  auto sch_title = el::ui::UseState(std::wstring{});
  auto sch_prompt = el::ui::UseState(std::wstring{});
  auto sch_mode = el::ui::UseState(std::wstring(L"every"));
  auto sch_target = el::ui::UseState(std::wstring(L"new_once"));
  auto sch_sec = el::ui::UseState(std::wstring(L"300"));
  auto sch_daily_time = el::ui::UseState(std::wstring(L"09:00:00"));
  auto sch_cron_expr = el::ui::UseState(std::wstring(L"0 9 * * 1-5"));
  auto sch_tz = el::ui::UseState(utf::utf8ToWide(agent::detectSystemIanaTimeZone()));
  // 动态计算次日 09:00 作为默认 RRULE 起始日期，避免静态历史日期失效
  auto makeDefaultRrule = []() -> std::wstring {
    const std::string tz_u8 = agent::detectSystemIanaTimeZone();
    std::time_t t = std::time(nullptr) + 86400;
    std::tm ltm{};
#if defined(_WIN32)
    localtime_s(&ltm, &t);
#else
    localtime_r(&t, &ltm);
#endif
    char buf[32]{};
    std::snprintf(buf, sizeof(buf), "%04d%02d%02dT090000",
                  ltm.tm_year + 1900, ltm.tm_mon + 1, ltm.tm_mday);
    return L"DTSTART;TZID=" + utf::utf8ToWide(tz_u8) + L":" + utf::utf8ToWide(buf) +
           L"\nRRULE:FREQ=DAILY;INTERVAL=1";
  };
  auto sch_rrule = el::ui::UseState(makeDefaultRrule());
  auto sch_error = el::ui::UseState(std::wstring{});
  const bool sch_open = ctrl->isCreateScheduleModalOpen();
  if (!sch_open && !sch_error.peek().empty()) {
    sch_error.set(L"");
  }

  auto clearSchError = [sch_error]() mutable {
    if (!sch_error.peek().empty()) sch_error.set(L"");
  };

  el::ui::DialogProps sp;
  sp.title = ctrl->tr(L"新建自动化任务", L"New automation");
  sp.width = 520.f;
  sp.titleWeight = 500;
  sp.onClose = [ctrl, sch_error]() mutable {
    sch_error.set(L"");
    ctrl->setCreateScheduleModalOpen(false);
  };
  el::ui::Dialog(
      sp,
      [&]() {
        const std::wstring cur_mode = sch_mode.get();
        el::ui::Column(el::Mod().fillMaxWidth().gapSize(10.f), [&]() {
          el::ui::InputProps ti;
          ti.value = sch_title.get();
          ti.placeholder = ctrl->tr(L"任务名称（如：每日构建健康检查）", L"Task title (e.g. Daily build check)");
          ti.onChange = [sch_title, clearSchError](std::wstring v) mutable {
            clearSchError();
            sch_title.set(std::move(v));
          };
          el::ui::Input(ti, el::Mod().fillMaxWidth());

          el::ui::InputProps pi;
          pi.value = sch_prompt.get();
          pi.placeholder = ctrl->tr(L"到期执行的指令（如：检查 git status 并汇总未提交改动）",
                                    L"Instruction to run when due (e.g. Check git status and summarize)");
          pi.onChange = [sch_prompt, clearSchError](std::wstring v) mutable {
            clearSchError();
            sch_prompt.set(std::move(v));
          };
          el::ui::Input(pi, el::Mod().fillMaxWidth());

          el::ui::Row(el::Mod().fillMaxWidth().gapSize(8.f).alignItems(el::Align::Center), [&]() {
            static thread_local std::vector<el::ui::SelectOption> mode_options;
            mode_options = {
                el::ui::SelectOption{std::wstring(ctrl->tr(L"固定间隔 (Every)", L"Fixed interval (Every)")), L"every"},
                el::ui::SelectOption{std::wstring(ctrl->tr(L"每日定点 (Daily)", L"Daily wall-clock")), L"daily"},
                el::ui::SelectOption{std::wstring(ctrl->tr(L"Cron 表达式", L"5-field Cron")), L"cron"},
                el::ui::SelectOption{std::wstring(ctrl->tr(L"RFC 5545 RRULE", L"RFC 5545 RRULE")), L"rrule"},
                el::ui::SelectOption{std::wstring(ctrl->tr(L"单次延迟 (After)", L"One-shot delay (After)")), L"after"},
            };
            el::ui::SelectProps mp;
            mp.value = cur_mode;
            mp.size = el::ControlSize::Sm;
            mp.options = &mode_options;
            mp.onChange = [sch_mode, clearSchError](std::wstring v) mutable {
              clearSchError();
              sch_mode.set(std::move(v));
            };
            el::ui::Select(mp, el::Mod().growWeight(1.f));

            const bool has_active_sess = !ctrl->activeSessionId().empty();
            static thread_local std::vector<el::ui::SelectOption> target_options;
            target_options.clear();
            target_options.push_back(el::ui::SelectOption{
                std::wstring(ctrl->tr(L"独立固定会话", L"Dedicated session")), L"new_once"});
            if (has_active_sess) {
              target_options.push_back(el::ui::SelectOption{
                  std::wstring(ctrl->tr(L"投递当前会话", L"Current session")), L"session"});
            }
            target_options.push_back(el::ui::SelectOption{
                std::wstring(ctrl->tr(L"每次新建会话", L"Fresh session each run")), L"new"});
            if (!has_active_sess && sch_target.peek() == L"session") {
              sch_target.set(L"new_once");
            }
            el::ui::SelectProps tp_sel;
            tp_sel.value = sch_target.get();
            tp_sel.size = el::ControlSize::Sm;
            tp_sel.options = &target_options;
            tp_sel.onChange = [sch_target, clearSchError](std::wstring v) mutable {
              clearSchError();
              sch_target.set(std::move(v));
            };
            el::ui::Select(tp_sel, el::Mod().growWeight(1.f));
          });

          // 各调度模式输入框独立 Key 隔离，避免切换 daily/cron 等分支时复用到旧输入态
          if (cur_mode == L"every" || cur_mode == L"after") {
            el::ui::Key(0x534345u, [&]() {
              el::ui::Row(el::Mod().fillMaxWidth().gapSize(10.f).alignItems(el::Align::Center), [&]() {
                el::ui::Text(el::ui::TextProps{
                    cur_mode == L"every" ? ctrl->tr(L"间隔秒数 (>=60):", L"Interval sec (>=60):")
                                         : ctrl->tr(L"延迟秒数 (>0):", L"Delay sec (>0):"),
                    el::Tk::kFontBase, el::Tk::kColorTextSecondary});
                el::ui::InputProps si;
                si.value = sch_sec.get();
                si.size = el::ControlSize::Sm;
                si.onChange = [sch_sec, clearSchError](std::wstring v) mutable {
                  clearSchError();
                  sch_sec.set(std::move(v));
                };
                el::ui::Input(si, el::Mod().fixedWidth(120.f));
              });
            });
          } else if (cur_mode == L"daily") {
            el::ui::Key(0x534344u, [&]() {
              el::ui::Row(el::Mod().fillMaxWidth().gapSize(8.f).alignItems(el::Align::Center), [&]() {
                el::ui::InputProps di;
                di.value = sch_daily_time.get();
                di.placeholder = L"HH:mm:ss";
                di.size = el::ControlSize::Sm;
                di.onChange = [sch_daily_time, clearSchError](std::wstring v) mutable {
                  clearSchError();
                  sch_daily_time.set(std::move(v));
                };
                el::ui::Input(di, el::Mod().fixedWidth(130.f));

                el::ui::InputProps tzi;
                tzi.value = sch_tz.get();
                tzi.placeholder = L"Asia/Shanghai";
                tzi.size = el::ControlSize::Sm;
                tzi.onChange = [sch_tz, clearSchError](std::wstring v) mutable {
                  clearSchError();
                  sch_tz.set(std::move(v));
                };
                el::ui::Input(tzi, el::Mod().growWeight(1.f));
              });
            });
          } else if (cur_mode == L"cron") {
            el::ui::Key(0x534343u, [&]() {
              el::ui::Row(el::Mod().fillMaxWidth().gapSize(8.f).alignItems(el::Align::Center), [&]() {
                el::ui::InputProps ci;
                ci.value = sch_cron_expr.get();
                ci.placeholder = L"0 9 * * 1-5";
                ci.size = el::ControlSize::Sm;
                ci.onChange = [sch_cron_expr, clearSchError](std::wstring v) mutable {
                  clearSchError();
                  sch_cron_expr.set(std::move(v));
                };
                el::ui::Input(ci, el::Mod().growWeight(1.f));

                el::ui::InputProps tzi;
                tzi.value = sch_tz.get();
                tzi.placeholder = L"Asia/Shanghai";
                tzi.size = el::ControlSize::Sm;
                tzi.onChange = [sch_tz, clearSchError](std::wstring v) mutable {
                  clearSchError();
                  sch_tz.set(std::move(v));
                };
                el::ui::Input(tzi, el::Mod().fixedWidth(170.f));
              });
            });
          } else {
            el::ui::Key(0x534352u, [&]() {
              el::ui::InputProps ri;
              ri.value = sch_rrule.get();
              ri.multiline = true;
              ri.size = el::ControlSize::Sm;
              ri.onChange = [sch_rrule, clearSchError](std::wstring v) mutable {
                clearSchError();
                sch_rrule.set(std::move(v));
              };
              el::ui::Input(ri, el::Mod().fillMaxWidth().fixedHeight(64.f));
            });
          }

          const std::wstring err_msg = sch_error.get();
          if (!err_msg.empty()) {
            el::FontSpec ef = el::Tok::font(el::Tk::kFontBase);
            ef.size = 12.f;
            el::ui::TextProps ep{err_msg, el::Tk::kFontBase, el::Tk::kColorDanger};
            ep.fontSpec = &ef;
            el::ui::Text(ep, el::Mod().fillMaxWidth());
          }
        });
      },
      sch_open,
      [&]() {
        el::ui::Row(el::Mod().gapSize(8.f), [&]() {
          el::ui::ButtonProps cancel;
          cancel.label = ctrl->tr(L"取消", L"Cancel");
          cancel.onClick = [ctrl, sch_error]() mutable {
            sch_error.set(L"");
            ctrl->setCreateScheduleModalOpen(false);
          };
          el::ui::Button(cancel);

          const std::wstring cur_prompt = sch_prompt.get();
          const bool prompt_blank = (cur_prompt.find_first_not_of(L" \t\r\n") == std::wstring::npos);
          el::ui::ButtonProps ok;
          ok.label = ctrl->tr(L"创建", L"Create");
          ok.type = el::ui::ButtonType::Primary;
          ok.disabled = prompt_blank;
          ok.onClick = [ctrl, sch_title, sch_prompt, sch_mode, sch_target, sch_sec,
                        sch_daily_time, sch_cron_expr, sch_tz, sch_rrule, sch_error]() mutable {
            const std::wstring pw = sch_prompt.peek();
            if (pw.find_first_not_of(L" \t\r\n") == std::wstring::npos) return;
            const std::string p = utf::wideToUtf8(pw);
            const std::string t = utf::wideToUtf8(sch_title.peek());
            const std::wstring m = sch_mode.peek();
            const std::string tgt = utf::wideToUtf8(sch_target.peek());
            const std::string tz = utf::wideToUtf8(sch_tz.peek());

            auto parsePositiveInt = [](std::wstring_view raw, int& out_v) -> bool {
              const std::string s = utf::wideToUtf8(raw);
              size_t b = 0, e = s.size();
              while (b < e && (s[b] == ' ' || s[b] == '\t')) ++b;
              while (e > b && (s[e - 1] == ' ' || s[e - 1] == '\t')) --e;
              if (b >= e) return false;
              int64_t acc = 0;
              for (size_t i = b; i < e; ++i) {
                if (s[i] < '0' || s[i] > '9') return false;
                acc = acc * 10 + (s[i] - '0');
                if (acc > 86400LL * 365LL) return false;
              }
              out_v = static_cast<int>(acc);
              return true;
            };

            nlohmann::json spec;
            if (m == L"every") {
              int secs = 0;
              if (!parsePositiveInt(sch_sec.peek(), secs) || secs < 60) {
                sch_error.set(std::wstring(ctrl->tr(L"请输入有效的间隔秒数（至少 60 秒）",
                                                    L"Enter a valid interval in seconds (at least 60)")));
                return;
              }
              spec = {{"kind", "every"}, {"every_seconds", secs}};
            } else if (m == L"after") {
              int secs = 0;
              if (!parsePositiveInt(sch_sec.peek(), secs) || secs < 1) {
                sch_error.set(std::wstring(ctrl->tr(L"请输入有效的延迟秒数（至少 1 秒）",
                                                    L"Enter a valid delay in seconds (at least 1)")));
                return;
              }
              spec = {{"kind", "after"}, {"after_seconds", secs}};
            } else if (m == L"daily") {
              spec = {{"kind", "daily"},
                      {"daily", {{"time", utf::wideToUtf8(sch_daily_time.peek())}, {"time_zone", tz}}}};
            } else if (m == L"cron") {
              spec = {{"kind", "cron"},
                      {"cron", {{"expression", utf::wideToUtf8(sch_cron_expr.peek())}, {"time_zone", tz}}}};
            } else {
              spec = {{"kind", "rrule"}, {"rrule", utf::wideToUtf8(sch_rrule.peek())}};
            }
            const std::wstring err = ctrl->addScheduledTaskTyped(t, p, std::move(spec), tgt);
            if (err.empty()) {
              sch_title.set(L"");
              sch_prompt.set(L"");
              sch_error.set(L"");
            } else {
              sch_error.set(err);
            }
          };
          el::ui::Button(ok);
        });
      });

  // 3) DeepSeek 账号 PKCE 浏览器登录弹窗（对齐原版 SignInDialog.tsx；提交令牌期间禁止关闭）
  const auto& acc = ctrl->accountSnapshot();
  const bool sign_in_committing = (acc.sign_in_phase == account::SignInPhase::Committing);
  const DshPalette pal = dshPalette(ctrl->isDarkTheme());
  el::ui::DialogProps sip;
  sip.title = ctrl->tr(L"开始使用 DeepSeek Harness", L"Get started with DeepSeek Harness");
  sip.width = 440.f;
  sip.titleWeight = 500;
  sip.closeOnEsc = !sign_in_committing;
  sip.closeOnClickModal = !sign_in_committing;
  sip.showClose = !sign_in_committing;
  sip.onClose = [ctrl, sign_in_committing]() {
    if (!sign_in_committing) ctrl->closeAccountSignInModal();
  };
  el::ui::Dialog(
      sip,
      [&]() {
        el::ui::Column(el::Mod().fillMaxWidth().gapSize(12.f), [&]() {
          el::ui::Row(el::Mod().fillMaxWidth().gapSize(12.f).alignItems(el::Align::Center), [&]() {
            el::ui::Box(
                el::Mod()
                    .fixedWidth(40.f)
                    .fixedHeight(40.f)
                    .radius(20.f)
                    .background(pal.accent_soft)
                    .alignItems(el::Align::Center)
                    .justifyContent(el::Justify::Center),
                [&]() { renderWhaleLogo(22.f, pal.accent); });

            std::wstring status_title;
            std::wstring status_desc;
            switch (acc.sign_in_phase) {
              case account::SignInPhase::Initializing:
                status_title = std::wstring(ctrl->tr(L"正在准备登录…", L"Initializing sign in…"));
                status_desc = std::wstring(ctrl->tr(L"正在向 DeepSeek 平台申请安全授权会话", L"Requesting PKCE authorization session"));
                break;
              case account::SignInPhase::WaitingBrowser:
                status_title = std::wstring(ctrl->tr(L"等待登录", L"Waiting for sign in"));
                status_desc = std::wstring(ctrl->tr(L"请在打开的浏览器页面中完成 DeepSeek 账号授权", L"Complete authorization in your browser"));
                break;
              case account::SignInPhase::Exchanging:
              case account::SignInPhase::Committing:
                status_title = std::wstring(ctrl->tr(L"正在验证登录凭证…", L"Verifying credentials…"));
                status_desc = std::wstring(ctrl->tr(L"已收到浏览器回调，正在安全保存账号令牌", L"Exchanging authorization code and saving grant"));
                break;
              case account::SignInPhase::Expired:
                status_title = std::wstring(ctrl->tr(L"登录已超时", L"Sign-in expired"));
                status_desc = std::wstring(ctrl->tr(L"浏览器授权等待超时，请点击下方重试", L"The sign-in session timed out. Please try again."));
                break;
              case account::SignInPhase::Failed:
                status_title = std::wstring(ctrl->tr(L"登录未完成", L"Sign-in failed"));
                status_desc = std::wstring(ctrl->tr(L"无法连接平台服务或授权校验失败，请重试或配置 API Key", L"Unable to complete platform sign-in. Retry or add an API key."));
                break;
              default:
                status_title = std::wstring(ctrl->tr(L"登录 DeepSeek 账号", L"Sign in with DeepSeek"));
                status_desc = std::wstring(ctrl->tr(L"使用浏览器一键授权获取官方模型访问权限", L"Authorize in browser to access official DeepSeek models"));
                break;
            }

            el::ui::Column(el::Mod().growWeight(1.f).gapSize(3.f), [&]() {
              el::FontSpec tf = el::Tok::font(el::Tk::kFontBase);
              tf.size = 14.5f;
              tf.weight = 600;
              el::ui::TextProps tp{status_title, el::Tk::kFontBase, el::Tk::kColorTextPrimary};
              tp.fontSpec = &tf;
              el::ui::Text(tp);

              el::FontSpec df = el::Tok::font(el::Tk::kFontBase);
              df.size = 12.5f;
              el::ui::TextProps dp{status_desc, el::Tk::kFontBase, el::Tk::kColorTextSecondary};
              dp.fontSpec = &df;
              el::ui::Text(dp, el::Mod().fillMaxWidth());
            });
          });

          if (acc.sign_in_phase == account::SignInPhase::WaitingBrowser && !acc.authorize_url.empty()) {
            el::ui::Column(
                el::Mod()
                    .fillMaxWidth()
                    .background(pal.bg_surface)
                    .border(pal.border_card, 1.f)
                    .radius(10.f)
                    .padding(12.f, 10.f)
                    .gapSize(8.f),
                [&]() {
                  el::FontSpec hf = el::Tok::font(el::Tk::kFontBase);
                  hf.size = 12.f;
                  el::ui::TextProps hp{
                      ctrl->tr(L"没有自动打开新页面？可重新拉起浏览器或复制链接手动打开：",
                               L"Browser didn't open automatically? Open again or copy the link:"),
                      el::Tk::kFontBase, el::Tk::kColorTextSecondary};
                  hp.fontSpec = &hf;
                  el::ui::Text(hp, el::Mod().fillMaxWidth());

                  el::ui::Row(el::Mod().gapSize(8.f).alignItems(el::Align::Center), [&]() {
                    el::ui::ButtonProps open_b;
                    open_b.label = ctrl->tr(L"打开登录页面", L"Open browser");
                    open_b.size = el::ControlSize::Sm;
                    open_b.type = el::ui::ButtonType::Primary;
                    open_b.onClick = [ctrl]() { ctrl->reopenAccountAuthorizeBrowser(); };
                    el::ui::Button(open_b);

                    el::ui::ButtonProps copy_b;
                    copy_b.label = ctrl->tr(L"复制登录链接", L"Copy sign-in link");
                    copy_b.size = el::ControlSize::Sm;
                    copy_b.onClick = [ctrl]() { ctrl->copyAccountAuthorizeLink(); };
                    el::ui::Button(copy_b);
                  });
                });
          }
        });
      },
      ctrl->isSignInModalOpen(),
      [&]() {
        el::ui::Row(el::Mod().gapSize(8.f).alignItems(el::Align::Center), [&]() {
          el::ui::ButtonProps api_btn;
          api_btn.label = ctrl->tr(L"添加 API Key", L"Add API Key");
          api_btn.disabled = sign_in_committing;
          api_btn.onClick = [ctrl, sign_in_committing]() {
            if (sign_in_committing) return;
            ctrl->closeAccountSignInModal();
            ctrl->openSettings(SettingsSection::Models);
          };
          el::ui::Button(api_btn);

          if (acc.sign_in_phase == account::SignInPhase::Failed ||
              acc.sign_in_phase == account::SignInPhase::Expired ||
              acc.sign_in_phase == account::SignInPhase::Cancelled ||
              acc.sign_in_phase == account::SignInPhase::Idle) {
            el::ui::ButtonProps retry;
            retry.label = ctrl->tr(L"重试登录", L"Retry");
            retry.type = el::ui::ButtonType::Primary;
            retry.onClick = [ctrl]() { ctrl->startAccountSignIn(true); };
            el::ui::Button(retry);
          }

          el::ui::ButtonProps cancel;
          cancel.label = ctrl->tr(L"取消", L"Cancel");
          cancel.disabled = sign_in_committing;
          cancel.onClick = [ctrl, sign_in_committing]() {
            if (!sign_in_committing) ctrl->closeAccountSignInModal();
          };
          el::ui::Button(cancel);
        });
      });

  // 5) 退出账号确认弹窗（对齐原版 SignOutDialog：检测是否有正在使用账号计费的活跃任务）
  el::ui::DialogProps sop;
  sop.title = ctrl->tr(L"退出登录", L"Sign out");
  sop.width = 380.f;
  sop.titleWeight = 500;
  sop.onClose = [ctrl]() { ctrl->setSignOutModalOpen(false); };
  el::ui::Dialog(
      sop,
      [&]() {
        const bool busy = ctrl->isActiveTurnUsingAccount();
        const std::wstring msg = busy
            ? std::wstring(ctrl->tr(
                  L"当前有正在运行的对话正在使用该账号计费，退出登录将立即中断当前任务。您手动添加的 API Key 仍会保留。",
                  L"A running task is currently billing this account and will be interrupted if you sign out. Manually configured API keys will be kept."))
            : std::wstring(ctrl->tr(
                  L"确定要退出当前 DeepSeek Harness 账号吗？退出后您手动配置的 API Key 仍会保留。",
                  L"Sign out of your DeepSeek Harness account? Manually configured API keys will be kept."));
        el::ui::TextProps tp{msg, el::Tk::kFontBase, el::Tk::kColorTextPrimary};
        el::ui::Text(tp, el::Mod().fillMaxWidth());
      },
      ctrl->isSignOutModalOpen(),
      [&]() {
        el::ui::Row(el::Mod().gapSize(8.f), [&]() {
          el::ui::ButtonProps cancel;
          cancel.label = ctrl->tr(L"取消", L"Cancel");
          cancel.onClick = [ctrl]() { ctrl->setSignOutModalOpen(false); };
          el::ui::Button(cancel);

          el::ui::ButtonProps out_btn;
          out_btn.label = ctrl->tr(L"退出登录", L"Sign out");
          out_btn.type = el::ui::ButtonType::Danger;
          out_btn.onClick = [ctrl]() { ctrl->confirmAccountSignOut(); };
          el::ui::Button(out_btn);
        });
      });

  // 6) 对话中途关闭智能体团队协作二次确认弹窗
  renderTeamDisableConfirmModal(ctrl);

  // 7) 远程 SSH 工作区目录选择模态窗
  renderSshWorkspaceModal(ctrl);

  // 8) 左侧栏工作区重命名 / 删除确认 / 停止运行并归档确认弹窗
  const auto& sm = ctrl->sidebarActionModal();
  auto ws_rename_buf = el::ui::UseState(std::wstring{});
  auto ws_rename_key = el::ui::UseState(std::string{});
  if (sm.kind == SidebarModalKind::RenameWorkspace && ws_rename_key.peek() != sm.target_key) {
    ws_rename_key.set(sm.target_key);
    ws_rename_buf.set(sm.current_name);
  } else if (sm.kind != SidebarModalKind::RenameWorkspace && !ws_rename_key.peek().empty()) {
    ws_rename_key.set(std::string{});
  }

  el::ui::DialogProps wrp;
  wrp.title = ctrl->tr(L"重命名工作区", L"Rename workspace");
  wrp.width = 380.f;
  wrp.titleWeight = 500;
  wrp.onClose = [ctrl]() { ctrl->closeSidebarActionModal(); };
  el::ui::Dialog(
      wrp,
      [&]() {
        el::ui::Column(el::Mod().fillMaxWidth().gapSize(8.f), [&]() {
          if (!sm.detail.empty()) {
            el::FontSpec df = el::Tok::font(el::Tk::kFontBase);
            df.size = 12.f;
            el::ui::TextProps dp{sm.detail, el::Tk::kFontBase, el::Tk::kColorTextSecondary};
            dp.fontSpec = &df;
            dp.ellipsis = true;
            dp.maxLines = 1;
            el::ui::Text(dp, el::Mod().fillMaxWidth());
          }
          el::ui::InputProps in;
          in.value = ws_rename_buf.get();
          in.placeholder = ctrl->tr(L"输入工作区显示名称…", L"Enter workspace name…");
          in.autoFocus = true;
          in.selectAllOnFocus = true;
          in.onChange = [ws_rename_buf](std::wstring v) mutable { ws_rename_buf.set(std::move(v)); };
          in.onKeyDown = [ctrl, ws_rename_buf](el::Event& ev) mutable -> bool {
            if (ev.vk == el::Key::kEnter) {
              ctrl->confirmRenameWorkspace(ws_rename_buf.peek());
              return true;
            }
            return false;
          };
          el::ui::Input(in, el::Mod().fillMaxWidth());
        });
      },
      sm.kind == SidebarModalKind::RenameWorkspace,
      [&]() {
        el::ui::Row(el::Mod().gapSize(8.f), [&]() {
          el::ui::ButtonProps cancel;
          cancel.label = ctrl->tr(L"取消", L"Cancel");
          cancel.onClick = [ctrl]() { ctrl->closeSidebarActionModal(); };
          el::ui::Button(cancel);

          el::ui::ButtonProps ok;
          ok.label = ctrl->tr(L"保存", L"Save");
          ok.type = el::ui::ButtonType::Primary;
          ok.onClick = [ctrl, ws_rename_buf]() mutable {
            ctrl->confirmRenameWorkspace(ws_rename_buf.peek());
          };
          el::ui::Button(ok);
        });
      });

  el::ui::DialogProps wdp;
  wdp.title = ctrl->tr(L"删除工作区", L"Remove workspace");
  wdp.width = 380.f;
  wdp.titleWeight = 500;
  wdp.onClose = [ctrl]() { ctrl->closeSidebarActionModal(); };
  el::ui::Dialog(
      wdp,
      [&]() {
        el::ui::Column(el::Mod().fillMaxWidth().gapSize(6.f), [&]() {
          const std::wstring msg =
              ctrl->isEnglish()
                  ? (L"Remove \"" + sm.current_name +
                     L"\" from the workspace list. Your folder and session history will be kept, and its sessions will appear under \"Ungrouped\".")
                  : (L"将把“" + sm.current_name +
                     L"”从工作区列表中移除。文件夹与会话记录会保留，其会话将显示在“未分组”下。");
          el::ui::Text(el::ui::TextProps{msg, el::Tk::kFontBase, el::Tk::kColorTextPrimary},
                       el::Mod().fillMaxWidth());
          if (!sm.detail.empty()) {
            el::FontSpec df = el::Tok::font(el::Tk::kFontBase);
            df.size = 12.f;
            el::ui::TextProps dp{sm.detail, el::Tk::kFontBase, el::Tk::kColorTextSecondary};
            dp.fontSpec = &df;
            el::ui::Text(dp, el::Mod().fillMaxWidth());
          }
        });
      },
      sm.kind == SidebarModalKind::DeleteWorkspace,
      [&]() {
        el::ui::Row(el::Mod().gapSize(8.f), [&]() {
          el::ui::ButtonProps cancel;
          cancel.label = ctrl->tr(L"取消", L"Cancel");
          cancel.onClick = [ctrl]() { ctrl->closeSidebarActionModal(); };
          el::ui::Button(cancel);

          el::ui::ButtonProps del;
          del.label = ctrl->tr(L"删除工作区", L"Remove");
          del.type = el::ui::ButtonType::Danger;
          del.onClick = [ctrl]() { ctrl->confirmDeleteWorkspace(); };
          el::ui::Button(del);
        });
      });

  el::ui::DialogProps cap;
  cap.title = ctrl->tr(L"停止并归档会话", L"Stop and archive session");
  cap.width = 380.f;
  cap.titleWeight = 500;
  cap.onClose = [ctrl]() { ctrl->closeSidebarActionModal(); };
  el::ui::Dialog(
      cap,
      [&]() {
        el::ui::Column(el::Mod().fillMaxWidth().gapSize(6.f), [&]() {
          const std::wstring msg =
              ctrl->isEnglish()
                  ? (L"Session \"" + sm.current_name +
                     L"\" is currently running. Stop the active turn and archive this session?")
                  : (L"会话「" + sm.current_name +
                     L"」正在运行中。归档前将先停止当前任务，确定继续吗？");
          el::ui::Text(el::ui::TextProps{msg, el::Tk::kFontBase, el::Tk::kColorTextPrimary},
                       el::Mod().fillMaxWidth());
        });
      },
      sm.kind == SidebarModalKind::ConfirmStopArchive,
      [&]() {
        el::ui::Row(el::Mod().gapSize(8.f), [&]() {
          el::ui::ButtonProps cancel;
          cancel.label = ctrl->tr(L"取消", L"Cancel");
          cancel.onClick = [ctrl]() { ctrl->closeSidebarActionModal(); };
          el::ui::Button(cancel);

          el::ui::ButtonProps stop_arch;
          stop_arch.label = ctrl->tr(L"停止并归档", L"Stop & Archive");
          stop_arch.type = el::ui::ButtonType::Danger;
          stop_arch.onClick = [ctrl]() { ctrl->confirmStopAndArchiveSession(); };
          el::ui::Button(stop_arch);
        });
      });

  // 8) 轮次回答点赞/点踩反馈弹窗（顶层渲染，避免嵌套在 VirtualList 行内）
  renderTurnFeedbackDialog(ctrl, pal);

  // 8.5) 托盘退出活跃任务确认弹窗（对齐原版 DesktopQuitConfirmation）
  el::ui::DialogProps qdp;
  qdp.title = ctrl->tr(L"退出 DeepSeek Harness？", L"Quit DeepSeek Harness?");
  qdp.width = 380.f;
  qdp.titleWeight = 500;
  qdp.onClose = [ctrl]() { ctrl->cancelAppQuit(); };
  el::ui::Dialog(
      qdp,
      [&]() {
        const bool has_active = ctrl->quitConfirmHasActiveTasks();
        const bool has_sched = ctrl->quitConfirmHasScheduledTasks();
        std::wstring_view msg = ctrl->tr(
            L"当前有正在运行中的任务，退出将会中断它们。确定要退出吗？",
            L"Active tasks are running. Quitting will interrupt them. Are you sure?");
        if (has_active && has_sched) {
          msg = ctrl->tr(
              L"当前有正在运行中的对话任务和已启用的自动化定时任务，退出将会中断运行并停止调度。确定要退出吗？",
              L"Active tasks and scheduled automations are running. Quitting will interrupt them and stop scheduling. Are you sure?");
        } else if (!has_active && has_sched) {
          msg = ctrl->tr(
              L"当前有已启用的自动化定时任务，应用退出后将无法按计划运行。确定要退出吗？",
              L"Scheduled automations are enabled and will not run after quitting. Are you sure?");
        }
        el::ui::Text(el::ui::TextProps{msg, el::Tk::kFontBase, el::Tk::kColorTextPrimary},
                     el::Mod().fillMaxWidth());
      },
      ctrl->isQuitConfirmModalOpen(),
      [&]() {
        el::ui::Row(el::Mod().gapSize(8.f), [&]() {
          el::ui::ButtonProps cancel;
          cancel.label = ctrl->tr(L"取消", L"Cancel");
          cancel.onClick = [ctrl]() { ctrl->cancelAppQuit(); };
          el::ui::Button(cancel);

          el::ui::ButtonProps quit_btn;
          quit_btn.label = ctrl->tr(L"退出", L"Quit");
          quit_btn.type = el::ui::ButtonType::Danger;
          quit_btn.onClick = [ctrl]() { ctrl->confirmAppQuit(); };
          el::ui::Button(quit_btn);
        });
      });

  // 9) SSH 主机密钥首次信任 (TOFU) 安全弹窗（置于末尾，确保始终覆盖设置窗口、SSH 工作区弹窗及所有页面）
  renderSshTofuModal(ctrl);
}

}  // namespace dsh::ui
