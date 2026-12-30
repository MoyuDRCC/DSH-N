#include "ui/views/settings/chat_import_modal.h"

#include "base/utf.h"
#include "ui/widgets/view_common.h"

#include <algorithm>
#include <cstdio>
#include <filesystem>

namespace dsh::ui {

namespace {

std::wstring formatBytesWide(uint64_t bytes) {
  wchar_t buf[48]{};
  if (bytes < 1024ull) {
    std::swprintf(buf, 48, L"%llu B", static_cast<unsigned long long>(bytes));
  } else if (bytes < 1024ull * 1024ull) {
    std::swprintf(buf, 48, L"%.1f KB", static_cast<double>(bytes) / 1024.0);
  } else if (bytes < 1024ull * 1024ull * 1024ull) {
    std::swprintf(buf, 48, L"%.1f MB", static_cast<double>(bytes) / (1024.0 * 1024.0));
  } else {
    std::swprintf(buf, 48, L"%.2f GB", static_cast<double>(bytes) / (1024.0 * 1024.0 * 1024.0));
  }
  return buf;
}

void emitModalText(std::wstring_view text,
                   el::TokenId font_tok,
                   el::TokenId col,
                   float size = 0.f,
                   int weight = 400,
                   bool wrap = true,
                   int max_lines = 0) {
  el::FontSpec f = el::Tok::font(font_tok);
  if (size > 0.f) f.size = size;
  if (weight != 400) f.weight = weight;
  el::ui::TextProps tp{text, font_tok, col};
  tp.fontSpec = &f;
  tp.wrap = wrap;
  if (max_lines > 0) {
    tp.maxLines = max_lines;
    tp.ellipsis = true;
  }
  el::ui::Text(tp);
}

void emitModalButton(std::wstring_view label,
                     std::function<void()> on_click,
                     el::ui::ButtonType type = el::ui::ButtonType::Default,
                     bool disabled = false) {
  el::ui::ButtonProps bp;
  bp.label = label;
  bp.type = type;
  bp.size = el::ControlSize::Sm;
  bp.disabled = disabled;
  bp.onClick = std::move(on_click);
  el::ui::Button(bp);
}

}  // namespace

void openChatImportModalState(const std::shared_ptr<ChatImportModalState>& st,
                              const std::wstring& default_ws,
                              bool account_signed_in) {
  if (!st) return;
  std::scoped_lock lk(st->mu);
  st->open = true;
  if (!st->running) {
    st->has_summary = false;
    st->error.clear();
    st->done = st->total = 0;
    st->dl_received = 0;
    st->dl_total = -1;
    st->reused_account_export = false;
    st->tab = account_signed_in ? ChatImportModalState::SourceTab::Account
                                : ChatImportModalState::SourceTab::File;
  }
  if (st->target_ws.empty() && !default_ws.empty() && !default_ws.starts_with(L"ssh://")) {
    st->target_ws = default_ws;
  }
}

void closeChatImportModalState(const std::shared_ptr<ChatImportModalState>& st) {
  if (!st) return;
  std::shared_ptr<std::stop_source> stop_src;
  {
    std::scoped_lock lk(st->mu);
    if (st->running && st->cancel_src) {
      stop_src = st->cancel_src;
    } else {
      st->open = false;
    }
  }
  if (stop_src) stop_src->request_stop();
}

bool isChatImportModalStateOpen(const std::shared_ptr<ChatImportModalState>& st) noexcept {
  if (!st) return false;
  std::scoped_lock lk(st->mu);
  return st->open;
}

void renderChatImportModalDialog(const std::shared_ptr<ChatImportModalState>& st,
                                 const std::shared_ptr<AppController>& ctrl,
                                 const DshPalette& pal) {
  if (!st || !ctrl) return;

  bool open = false, running = false, has_summary = false, reused_export = false;
  ChatImportModalState::SourceTab tab = ChatImportModalState::SourceTab::Account;
  plugin::ChatImportAccountPhase phase = plugin::ChatImportAccountPhase::Requesting;
  uint64_t dl_received = 0;
  int64_t dl_total = -1;
  std::wstring file_path, target_ws, err_msg;
  int done = 0, total = 0, imported_cnt = 0, omitted_cnt = 0, skipped_cnt = 0;
  std::string first_session_id;
  std::vector<el::ui::SelectOption> ws_opts;
  {
    std::scoped_lock lk(st->mu);
    open = st->open;
    running = st->running;
    if (open) {
      if (st->target_ws.empty()) st->target_ws = ctrl->activeWorkspacePath();
      st->ws_options.clear();
      auto addWsOpt = [&](const std::wstring& wp) {
        if (wp.empty() || wp.starts_with(L"ssh://")) return;
        for (const auto& o : st->ws_options) {
          if (o.value == wp) return;
        }
        st->ws_options.push_back({wp, wp});
      };
      addWsOpt(ctrl->activeWorkspacePath());
      for (const auto& w : ctrl->knownWorkspaces()) addWsOpt(utf::utf8ToWide(w.path));
      if (!st->ws_options.empty() &&
          !std::any_of(st->ws_options.begin(), st->ws_options.end(),
                       [&](const auto& o) { return o.value == st->target_ws; })) {
        st->target_ws = st->ws_options.front().value;
      }
      ws_opts = st->ws_options;
    } else if (!st->ws_options.empty()) {
      ws_opts = st->ws_options;
    }
    tab = st->tab;
    phase = st->phase;
    dl_received = st->dl_received;
    dl_total = st->dl_total;
    file_path = st->file_path;
    target_ws = st->target_ws;
    done = st->done;
    total = st->total;
    has_summary = st->has_summary;
    imported_cnt = st->imported_count;
    omitted_cnt = st->omitted_count;
    skipped_cnt = st->skipped_count;
    reused_export = st->reused_account_export;
    first_session_id = st->first_session_id;
    err_msg = st->error;
  }

  const bool en = ctrl->isEnglish();
  const bool signed_in = ctrl->accountSnapshot().signed_in;

  auto startImport = [st, ctrl, tab, file_path, target_ws]() {
    auto svc = ctrl->pluginManager().services().get<plugin::ChatImportService>();
    if (!svc) return;
    auto stop_src = std::make_shared<std::stop_source>();
    {
      std::scoped_lock lk(st->mu);
      if (st->running) return;
      st->running = true;
      st->phase = (tab == ChatImportModalState::SourceTab::Account)
                      ? plugin::ChatImportAccountPhase::Requesting
                      : plugin::ChatImportAccountPhase::Importing;
      st->dl_received = 0;
      st->dl_total = -1;
      st->done = st->total = 0;
      st->has_summary = false;
      st->reused_account_export = false;
      st->error.clear();
      st->cancel_src = stop_src;
    }
    ctrl->requestRecompose();

    const std::string ws_u8 = utf::wideToUtf8(target_ws);
    const std::string locale = ctrl->config().language;
    auto acct_svc = ctrl->accountService();
    auto http_t = ctrl->httpTransport();
    std::weak_ptr<AppController> weak_c = ctrl;

    ctrl->workerPool().post([st, svc, weak_c, tab, fpath = std::filesystem::path(file_path),
                             ws_u8, locale, acct_svc, http_t, stop_src]() {
      Result<plugin::ChatImportSummary> res = Error::make(ErrorDomain::Internal, "UNSET", "Import did not run");
      if (tab == ChatImportModalState::SourceTab::Account) {
        plugin::ChatImportCallbacks cbs;
        cbs.on_phase = [st, weak_c](plugin::ChatImportAccountPhase ph) {
          {
            std::scoped_lock lk(st->mu);
            st->phase = ph;
          }
          if (auto c = weak_c.lock()) static_cast<IUiHostBridge&>(*c).postUi([c]() { c->requestRecompose(); });
        };
        cbs.on_download = [st, weak_c](uint64_t rx, int64_t tot) {
          {
            std::scoped_lock lk(st->mu);
            st->phase = plugin::ChatImportAccountPhase::Downloading;
            st->dl_received = rx;
            st->dl_total = tot;
          }
          if (auto c = weak_c.lock()) static_cast<IUiHostBridge&>(*c).postUi([c]() { c->requestRecompose(); });
        };
        cbs.on_progress = [st, weak_c](int d, int t) {
          {
            std::scoped_lock lk(st->mu);
            st->phase = plugin::ChatImportAccountPhase::Importing;
            st->done = d;
            st->total = t;
          }
          if (auto c = weak_c.lock()) static_cast<IUiHostBridge&>(*c).postUi([c]() { c->requestRecompose(); });
        };
        res = svc->importFromAccount(acct_svc.get(), http_t.get(), ws_u8, locale, std::move(cbs),
                                     stop_src->get_token());
      } else {
        res = svc->importFromFile(
            fpath, ws_u8,
            [st, weak_c](int d, int t) {
              {
                std::scoped_lock lk(st->mu);
                st->phase = plugin::ChatImportAccountPhase::Importing;
                st->done = d;
                st->total = t;
              }
              if (auto c = weak_c.lock()) static_cast<IUiHostBridge&>(*c).postUi([c]() { c->requestRecompose(); });
            },
            stop_src->get_token());
      }

      const bool import_ok = static_cast<bool>(res);
      {
        std::scoped_lock lk(st->mu);
        st->running = false;
        st->cancel_src.reset();
        if (res) {
          st->has_summary = true;
          st->imported_count = res.value().imported_count;
          st->omitted_count = res.value().omitted_count;
          st->skipped_count = res.value().skipped_count;
          st->reused_account_export = res.value().reused_account_export;
          st->first_session_id = res.value().first_session_id;
        } else if (res.error().code == "CANCELLED") {
          st->error = {};
        } else {
          st->error = utf::utf8ToWide(res.error().message);
        }
      }
      if (auto c = weak_c.lock()) {
        static_cast<IUiHostBridge&>(*c).postUi([c, import_ok]() {
          if (import_ok) c->startInitialLoad(c->activeSessionId());
          else c->requestRecompose();
        });
      }
    });
  };

  auto cancelImport = [st, ctrl]() {
    std::shared_ptr<std::stop_source> s;
    {
      std::scoped_lock lk(st->mu);
      s = st->cancel_src;
    }
    if (s) s->request_stop();
    ctrl->requestRecompose();
  };

  el::ui::Key(0x445348494D505254ULL, [&]() {
    el::ui::DialogProps dp;
    dp.title = ctrl->tr(L"导入 DeepSeek 官网对话", L"Import DeepSeek chats");
    dp.width = 520.f;
    dp.onClose = [st, ctrl]() {
      closeChatImportModalState(st);
      ctrl->requestRecompose();
    };

    el::ui::Dialog(dp, [&]() {
      el::ui::Column(el::Mod().fillMaxWidth().gapSize(12.f), [&]() {
        // 顶部双源切换（账号一键导出 / 本地 ZIP64 或 JSON 文件）
        el::ui::Row(
            el::Mod()
                .fillMaxWidth()
                .background(pal.bg_subtle)
                .border(pal.border_hairline, 1.f)
                .radius(10.f)
                .padding(3.f)
                .gapSize(4.f),
            [&]() {
              auto renderTab = [&](ChatImportModalState::SourceTab id, std::wstring_view lbl) {
                const bool active = (tab == id);
                renderHoverSurface(
                    el::LayoutKind::Row,
                    el::Mod()
                        .growWeight(1.f)
                        .fixedHeight(30.f)
                        .alignItems(el::Align::Center)
                        .justifyContent(el::Justify::Center)
                        .cursorShape(running ? el::CursorShape::Arrow : el::CursorShape::Hand),
                    active ? pal.bg_elevated : el::Color(0u),
                    active ? pal.bg_elevated : pal.bg_hover,
                    7.f,
                    active ? pal.border_hairline : el::Color(0u),
                    active ? 0.5f : 0.f,
                    [st, ctrl, id, running](el::Event& ev) {
                      if (!running && ev.type == el::EventType::PointerDown && ev.button == 0) {
                        {
                          std::scoped_lock lk(st->mu);
                          st->tab = id;
                          st->error.clear();
                          st->has_summary = false;
                        }
                        ctrl->requestRecompose();
                        ev.stop();
                        return true;
                      }
                      return false;
                    },
                    [&]() {
                      emitModalText(lbl, el::Tk::kFontBase,
                                    active ? el::Tk::kColorTextPrimary : el::Tk::kColorTextSecondary,
                                    12.5f, active ? 600 : 400, false, 1);
                    });
              };
              renderTab(ChatImportModalState::SourceTab::Account,
                        ctrl->tr(L"DeepSeek 账号一键导入", L"From DeepSeek Account"));
              renderTab(ChatImportModalState::SourceTab::File,
                        ctrl->tr(L"本地导出文件 (ZIP / JSON)", L"Local Export File (ZIP / JSON)"));
            });

        if (tab == ChatImportModalState::SourceTab::Account) {
          el::ui::Key(0x494D5054414231ULL, [&]() {
            el::ui::Box(
                el::Mod()
                    .fillMaxWidth()
                    .background(pal.bg_subtle)
                    .border(pal.border_hairline, 1.f)
                    .radius(10.f)
                    .padding(12.f, 10.f),
                [&]() {
                  el::ui::Column(el::Mod().fillMaxWidth().gapSize(8.f), [&]() {
                    if (signed_in) {
                      emitModalText(
                          ctrl->tr(L"将通过已登录的 DeepSeek 账号自动请求官网对话导出并流式导入本地。支持超大归档（最高 5 GiB），导入后的会话保留选择模式的灵活性。",
                                   L"Automatically requests a chat history export from your signed-in DeepSeek account and imports it locally (up to 5 GiB). Imported conversations remain mode-selectable until your next message."),
                          el::Tk::kFontBase, el::Tk::kColorTextSecondary, 12.5f);
                    } else {
                      emitModalText(
                          ctrl->tr(L"请先登录 DeepSeek 官方账号，然后即可直接一键拉取并导入官网历史对话。",
                                   L"Sign in to your DeepSeek account first to export and import your chat history directly."),
                          el::Tk::kFontBase, el::Tk::kColorTextSecondary, 12.5f);
                      el::ui::Row(el::Mod().fillMaxWidth().justifyContent(el::Justify::Start), [&]() {
                        emitModalButton(
                            ctrl->tr(L"登录 DeepSeek 账号", L"Sign in to DeepSeek"),
                            [ctrl]() { ctrl->openAccountSignInModal(true); },
                            el::ui::ButtonType::Primary, running);
                      });
                    }
                  });
                });
          });
        } else {
          el::ui::Key(0x494D5054414232ULL, [&]() {
            el::ui::Column(el::Mod().fillMaxWidth().gapSize(8.f), [&]() {
              emitModalText(
                  ctrl->tr(L"选择从 DeepSeek 官网导出的 ZIP 归档（支持 ZIP64，最高 5 GiB）或 conversations.json 文件。",
                           L"Select a DeepSeek chat export ZIP archive (ZIP64 supported, up to 5 GiB) or conversations.json."),
                  el::Tk::kFontBase, el::Tk::kColorTextSecondary, 12.5f);
              el::ui::Row(el::Mod().fillMaxWidth().gapSize(8.f).alignItems(el::Align::Center), [&]() {
                el::ui::Box(
                    el::Mod()
                        .growWeight(1.f)
                        .background(pal.bg_subtle)
                        .border(pal.border_card, 1.f)
                        .radius(8.f)
                        .padding(10.f, 7.f),
                    [&]() {
                      const std::wstring shown =
                          file_path.empty()
                              ? std::wstring(ctrl->tr(L"尚未选择导出文件 (.zip / .json)",
                                                      L"No export file selected (.zip / .json)"))
                              : file_path;
                      emitModalText(shown, el::Tk::kFontMono,
                                    file_path.empty() ? el::Tk::kColorTextSecondary : el::Tk::kColorTextPrimary,
                                    12.f, 400, false, 1);
                    });
                emitModalButton(
                    ctrl->tr(L"选择文件…", L"Browse…"),
                    [st, ctrl]() {
                      el::ui::FileDialogOptions opt;
                      opt.mode = el::ui::FileDialogMode::OpenFile;
                      opt.initialDir = ctrl->activeWorkspacePath();
                      opt.title = std::wstring(ctrl->tr(L"选择 DeepSeek 导出文件", L"Select DeepSeek export archive"));
                      opt.filters = {
                          {L"DeepSeek Export (*.zip;*.json)", L"zip;json"},
                          {L"ZIP (*.zip)", L"zip"},
                          {L"JSON (*.json)", L"json"},
                      };
                      if (auto chosen = el::ui::showFileDialog(opt); !chosen.empty()) {
                        {
                          std::scoped_lock lk(st->mu);
                          st->file_path = chosen.front();
                          st->has_summary = false;
                          st->error.clear();
                        }
                        ctrl->requestRecompose();
                      }
                    },
                    el::ui::ButtonType::Default, running);
              });
            });
          });
        }

        // 目标工作区选择
        el::ui::Key(0x494D50575353454CULL, [&]() {
          el::ui::Column(el::Mod().fillMaxWidth().gapSize(4.f), [&]() {
            emitModalText(ctrl->tr(L"目标工作区", L"Target workspace"),
                          el::Tk::kFontBase, el::Tk::kColorTextPrimary, 12.5f, 500, false, 1);
            el::ui::SelectProps sp;
            sp.options = &ws_opts;
            sp.value = target_ws;
            sp.size = el::ControlSize::Sm;
            sp.disabled = running;
            sp.onChange = [st, ctrl](std::wstring v) {
              {
                std::scoped_lock lk(st->mu);
                st->target_ws = std::move(v);
              }
              ctrl->requestRecompose();
            };
            el::ui::Select(sp, el::Mod().fillMaxWidth());
          });
        });

        // 4 阶段实时进度条 / 错误提示 / 导入完成汇总
        if (running) {
          el::ui::Key(0x494D5050524F47ULL, [&]() {
            std::wstring stage_text;
            float frac = 0.12f;
            switch (phase) {
              case plugin::ChatImportAccountPhase::Requesting:
                stage_text = std::wstring(ctrl->tr(L"1/4 正在向 DeepSeek 请求对话导出…",
                                                   L"1/4 Requesting chat history export from DeepSeek…"));
                frac = 0.15f;
                break;
              case plugin::ChatImportAccountPhase::Waiting:
                stage_text = std::wstring(ctrl->tr(L"2/4 服务端正在打包导出归档，请稍候…",
                                                   L"2/4 Waiting for DeepSeek to prepare the export archive…"));
                frac = 0.30f;
                break;
              case plugin::ChatImportAccountPhase::Downloading: {
                std::wstring extra;
                if (dl_total > 0) {
                  extra = L" (" + formatBytesWide(dl_received) + L" / " +
                          formatBytesWide(static_cast<uint64_t>(dl_total)) + L")";
                  frac = 0.30f + 0.35f * std::clamp(static_cast<float>(dl_received) / static_cast<float>(dl_total), 0.f, 1.f);
                } else if (dl_received > 0) {
                  extra = L" (" + formatBytesWide(dl_received) + L")";
                  frac = 0.45f;
                } else {
                  frac = 0.35f;
                }
                stage_text = std::wstring(ctrl->tr(L"3/4 正在下载导出归档…", L"3/4 Downloading export archive…")) + extra;
                break;
              }
              case plugin::ChatImportAccountPhase::Importing: {
                if (total > 0) {
                  frac = (tab == ChatImportModalState::SourceTab::Account)
                             ? (0.65f + 0.35f * std::clamp(static_cast<float>(done) / static_cast<float>(total), 0.f, 1.f))
                             : std::clamp(static_cast<float>(done) / static_cast<float>(total), 0.05f, 1.f);
                  stage_text = std::wstring(ctrl->tr(L"正在写入本地会话… (", L"Importing conversations… (")) +
                               std::to_wstring(done) + L" / " + std::to_wstring(total) + L")";
                } else {
                  frac = 0.70f;
                  stage_text = std::wstring(ctrl->tr(L"正在解析并解压导出归档…", L"Extracting and parsing archive…"));
                }
                break;
              }
            }
            el::ui::Column(el::Mod().fillMaxWidth().gapSize(6.f), [&]() {
              emitModalText(stage_text, el::Tk::kFontMono, el::Tk::kColorPrimary, 12.f, 400, true);
              el::ui::PaintBoxProps pbp;
              pbp.paint = [frac, trk = pal.bg_hover, fil = pal.accent](el::Canvas& cv, const el::Rect& r) {
                cv.fillRoundRect(r, r.h * 0.5f, trk);
                cv.fillRoundRect(el::Rect{r.x, r.y, std::max(6.f, r.w * frac), r.h}, r.h * 0.5f, fil);
              };
              el::ui::PaintBox(pbp, el::Mod().fillMaxWidth().fixedHeight(6.f));
            });
          });
        } else if (!err_msg.empty()) {
          el::ui::Key(0x494D50455252ULL, [&]() {
            el::ui::Box(
                el::Mod()
                    .fillMaxWidth()
                    .background(pal.bg_subtle)
                    .border(pal.border_card, 1.f)
                    .radius(8.f)
                    .padding(10.f, 8.f),
                [&]() { emitModalText(err_msg, el::Tk::kFontBase, el::Tk::kColorDanger, 12.5f); });
          });
        } else if (has_summary) {
          el::ui::Key(0x494D5053554DULL, [&]() {
            el::ui::Box(
                el::Mod()
                    .fillMaxWidth()
                    .background(pal.bg_subtle)
                    .border(pal.border_card, 1.f)
                    .radius(8.f)
                    .padding(12.f, 10.f),
                [&]() {
                  el::ui::Column(el::Mod().fillMaxWidth().gapSize(4.f), [&]() {
                    emitModalText(
                        en ? (L"Imported: " + std::to_wstring(imported_cnt) + L"  ·  Omitted: " +
                              std::to_wstring(omitted_cnt) + L"  ·  Skipped: " + std::to_wstring(skipped_cnt))
                           : (L"已导入: " + std::to_wstring(imported_cnt) + L"  ·  超出上限省略: " +
                              std::to_wstring(omitted_cnt) + L"  ·  跳过: " + std::to_wstring(skipped_cnt)),
                        el::Tk::kFontMono, el::Tk::kColorPrimary, 12.5f, 500);
                    if (reused_export) {
                      emitModalText(
                          ctrl->tr(L"已复用最近一次账号导出归档（避免重复排队等待）。",
                                   L"Reused the most recent account export archive."),
                          el::Tk::kFontBase, el::Tk::kColorTextSecondary, 11.5f);
                    }
                  });
                });
          });
        }

        // 底部动作区：运行期可随时取消，完成后可直接跳转打开首个导入会话
        const bool can_start =
            !running && !target_ws.empty() &&
            ((tab == ChatImportModalState::SourceTab::Account && signed_in) ||
             (tab == ChatImportModalState::SourceTab::File && !file_path.empty()));

        el::ui::Row(el::Mod().fillMaxWidth().gapSize(8.f).justifyContent(el::Justify::End), [&]() {
          if (running) {
            emitModalButton(ctrl->tr(L"取消导入", L"Cancel import"), cancelImport, el::ui::ButtonType::Default, false);
          } else {
            emitModalButton(
                has_summary ? ctrl->tr(L"关闭", L"Close") : ctrl->tr(L"取消", L"Cancel"),
                [st, ctrl]() {
                  {
                    std::scoped_lock lk(st->mu);
                    st->open = false;
                  }
                  ctrl->requestRecompose();
                },
                el::ui::ButtonType::Default, false);
          }

          if (!running && has_summary && !first_session_id.empty()) {
            emitModalButton(
                ctrl->tr(L"查看导入的会话", L"Open imported session"),
                [st, ctrl, ws_u8 = utf::wideToUtf8(target_ws), first_id = first_session_id]() {
                  {
                    std::scoped_lock lk(st->mu);
                    st->open = false;
                  }
                  if (!ws_u8.empty() && ws_u8 != ctrl->activeWorkspaceUtf8()) {
                    ctrl->switchActiveWorkspace(ws_u8);
                  }
                  // 打开导入对话时自动启用聊天模式，除非用户已显式关闭
                  if (!ctrl->config().chat_enabled.has_value()) ctrl->setChatModeEnabled(true);
                  ctrl->startInitialLoad(first_id);
                },
                el::ui::ButtonType::Primary, false);
          } else {
            emitModalButton(
                running ? ctrl->tr(L"导入中…", L"Importing…")
                        : (tab == ChatImportModalState::SourceTab::Account
                               ? ctrl->tr(L"从账号导入", L"Import from account")
                               : ctrl->tr(L"开始导入", L"Import")),
                startImport, el::ui::ButtonType::Primary, !can_start);
          }
        });
      });
    }, open);
  });
}

}  // namespace dsh::ui
