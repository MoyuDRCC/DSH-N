#include "ui/plugin_ui/plugin_modal_host.h"

#include "base/utf.h"
#include "ui/plugin_ui/plugin_ui_icons.h"
#include "ui/state/app_controller.h"
#include "ui/theme/dsh_icons.h"
#include "ui/widgets/view_common.h"

#include <algorithm>
#include <cctype>
#include <cwctype>

namespace dsh::ui {

namespace {

std::wstring strW(const nlohmann::json& j, const char* k, std::wstring_view fallback = {}) {
  if (!j.is_object()) return std::wstring(fallback);
  auto it = j.find(k);
  return (it != j.end() && it->is_string()) ? utf::utf8ToWide(it->get<std::string>()) : std::wstring(fallback);
}

std::string strU8(const nlohmann::json& j, const char* k, std::string_view fallback = {}) {
  if (!j.is_object()) return std::string(fallback);
  auto it = j.find(k);
  return (it != j.end() && it->is_string()) ? it->get<std::string>() : std::string(fallback);
}

std::wstring trimWide(std::wstring s) {
  while (!s.empty() && std::iswspace(s.front())) s.erase(s.begin());
  while (!s.empty() && std::iswspace(s.back())) s.pop_back();
  return s;
}

bool containsWideInsensitive(std::wstring_view hay, std::wstring_view needle) {
  if (needle.empty()) return true;
  return std::search(hay.begin(), hay.end(), needle.begin(), needle.end(), [](wchar_t a, wchar_t b) {
           return std::towlower(a) == std::towlower(b);
         }) != hay.end();
}

}  // namespace

PluginModalHost::PluginModalHost(HostCallbacks cb) : cb_(std::move(cb)) {}

PluginModalHost::~PluginModalHost() {
  cancelAll();
}

bool PluginModalHost::hasOpenModal() const noexcept {
  std::scoped_lock lk(mu_);
  return active_ != nullptr || web_overlay_.has_value();
}

Result<nlohmann::json> PluginModalHost::runModalSync(std::shared_ptr<ActiveModal> req, std::stop_token stop) {
  if (stop.stop_requested()) {
    return Error::make(ErrorDomain::Cancelled, "CANCELLED", "Request cancelled");
  }
  if (cb_.is_other_modal_open && cb_.is_other_modal_open()) {
    return Error::make(ErrorDomain::Internal, "MODAL_BUSY", "Another modal dialog is currently open");
  }

  uint64_t seq = 0;
  {
    std::scoped_lock lk(mu_);
    if (shutting_down_) {
      return Error::make(ErrorDomain::Cancelled, "HOST_SHUTDOWN", "Desktop host is shutting down");
    }
    if (active_ != nullptr) {
      return Error::make(ErrorDomain::Internal, "MODAL_BUSY", "Another plugin modal dialog is currently open");
    }
    seq = next_seq_++;
    req->seq = seq;
    active_ = req;
  }

  if (cb_.request_recompose) cb_.request_recompose();

  // 监听外部取消令牌（插件停用/RPC取消），立即关闭并唤醒阻塞线程
  std::stop_callback stop_cb(stop, [this, seq]() {
    finishActiveModal(seq, Error::make(ErrorDomain::Cancelled, "CANCELLED", "Modal request cancelled"));
  });

  std::unique_lock lk(req->mu);
  req->cv.wait(lk, [&]() { return req->done; });
  return std::move(req->outcome);
}

void PluginModalHost::finishActiveModal(uint64_t seq, Result<nlohmann::json> result) {
  std::shared_ptr<ActiveModal> target;
  {
    // 严格先清空 active_ 槽位再唤醒工作线程，确保连环弹窗（如 QuickPick -> FormModal）零 MODAL_BUSY 竞态
    std::scoped_lock lk(mu_);
    if (active_ && active_->seq == seq) {
      target = std::move(active_);
    }
  }
  if (!target) return;
  {
    std::scoped_lock tlk(target->mu);
    if (!target->done) {
      target->outcome = std::move(result);
      target->done = true;
    }
  }
  target->cv.notify_all();
  if (cb_.request_recompose) cb_.request_recompose();
}

void PluginModalHost::cancelForPlugin(std::string_view plugin_id) {
  std::shared_ptr<ActiveModal> doomed;
  bool changed = false;
  {
    std::scoped_lock lk(mu_);
    if (active_ && active_->owner_plugin_id == plugin_id) {
      doomed = std::move(active_);
      changed = true;
    }
    if (web_overlay_.has_value() && web_overlay_->plugin_id == plugin_id) {
      web_overlay_.reset();
      changed = true;
    }
  }
  if (doomed) {
    {
      std::scoped_lock dlk(doomed->mu);
      if (!doomed->done) {
        doomed->outcome = Error::make(ErrorDomain::Cancelled, "PLUGIN_STOPPED", "Plugin stopped");
        doomed->done = true;
      }
    }
    doomed->cv.notify_all();
  }
  if (changed && cb_.request_recompose) cb_.request_recompose();
}

void PluginModalHost::cancelAll() {
  std::shared_ptr<ActiveModal> doomed;
  {
    std::scoped_lock lk(mu_);
    shutting_down_ = true;
    doomed = std::move(active_);
    web_overlay_.reset();
  }
  if (doomed) {
    {
      std::scoped_lock dlk(doomed->mu);
      if (!doomed->done) {
        doomed->outcome = Error::make(ErrorDomain::Cancelled, "HOST_SHUTDOWN", "Desktop host shutting down");
        doomed->done = true;
      }
    }
    doomed->cv.notify_all();
  }
}

bool PluginModalHost::closeTopmost() {
  uint64_t active_seq = 0;
  bool closed_overlay = false;
  {
    std::scoped_lock lk(mu_);
    if (active_) {
      active_seq = active_->seq;
    } else if (web_overlay_.has_value()) {
      web_overlay_.reset();
      closed_overlay = true;
    }
  }
  if (active_seq != 0) {
    finishActiveModal(active_seq, nlohmann::json{{"cancelled", true}});
    return true;
  }
  if (closed_overlay) {
    if (cb_.request_recompose) cb_.request_recompose();
    return true;
  }
  return false;
}

Result<nlohmann::json> PluginModalHost::showQuickPick(std::string_view owner_plugin_id,
                                                      const nlohmann::json& spec,
                                                      std::stop_token stop) {
  auto m = std::make_shared<ActiveModal>();
  m->kind = ModalKind::QuickPick;
  m->owner_plugin_id = std::string(owner_plugin_id);
  m->title = strW(spec, "title", I18nCatalog::shared().translate(L"选择", L"Select"));
  m->subtitle = strW(spec, "subtitle");
  m->search_placeholder = strW(spec, "placeholder", I18nCatalog::shared().translate(L"搜索选项…", L"Search…"));
  m->create_action_id = strU8(spec, "createActionId");
  m->create_action_label = strW(spec, "createActionLabel");
  m->secondary_action_id = strU8(spec, "secondaryActionId");
  m->secondary_action_label = strW(spec, "secondaryActionLabel");

  if (spec.contains("items") && spec["items"].is_array()) {
    for (const auto& it : spec["items"]) {
      if (!it.is_object() || m->qp_items.size() >= 200) break;
      QuickPickItem qi;
      qi.id = strU8(it, "id");
      qi.label = strW(it, "label");
      if (qi.id.empty() || qi.label.empty()) continue;
      qi.description = strW(it, "description");
      qi.color = strU8(it, "color");
      qi.icon = strU8(it, "icon");
      qi.checked = it.value("checked", false);
      qi.disabled = it.value("disabled", false);
      m->qp_items.push_back(std::move(qi));
    }
  }
  return runModalSync(std::move(m), stop);
}

Result<nlohmann::json> PluginModalHost::showFormModal(std::string_view owner_plugin_id,
                                                      const nlohmann::json& spec,
                                                      std::stop_token stop) {
  auto m = std::make_shared<ActiveModal>();
  m->kind = ModalKind::FormModal;
  m->owner_plugin_id = std::string(owner_plugin_id);
  m->title = strW(spec, "title", I18nCatalog::shared().translate(L"编辑", L"Edit"));
  m->subtitle = strW(spec, "subtitle");
  m->confirm_label = strW(spec, "confirmLabel", I18nCatalog::shared().translate(L"保存", L"Save"));
  m->cancel_label = strW(spec, "cancelLabel", I18nCatalog::shared().translate(L"取消", L"Cancel"));
  m->danger = spec.value("danger", false);

  if (spec.contains("fields") && spec["fields"].is_array()) {
    for (const auto& f : spec["fields"]) {
      if (!f.is_object() || m->fields.size() >= 16) break;
      FormField ff;
      ff.key = strU8(f, "key");
      ff.kind = strU8(f, "kind", "text");
      if (ff.key.empty()) continue;
      ff.label = strW(f, "label", utf::utf8ToWide(ff.key));
      ff.placeholder = strW(f, "placeholder");
      ff.required = f.value("required", false);
      ff.trim = f.value("trim", true);
      ff.max_length = static_cast<size_t>(std::clamp(f.value("maxLength", 120), 1, 2000));
      if (f.contains("forbiddenValues") && f["forbiddenValues"].is_array()) {
        for (const auto& fv : f["forbiddenValues"]) {
          if (fv.is_string()) ff.forbidden_values.push_back(utf::utf8ToWide(fv.get<std::string>()));
        }
      }
      if (f.contains("options") && f["options"].is_array()) {
        for (const auto& op : f["options"]) {
          if (op.is_object()) {
            const std::string val = strU8(op, "value");
            const std::wstring lbl = strW(op, "label", utf::utf8ToWide(val));
            ff.select_options.push_back({lbl, utf::utf8ToWide(val), op.value("disabled", false)});
          } else if (op.is_string()) {
            const std::wstring w = utf::utf8ToWide(op.get<std::string>());
            ff.select_options.push_back({w, w, false});
          }
        }
      }
      if (f.contains("value")) {
        if (f["value"].is_boolean()) ff.bool_value = f["value"].get<bool>();
        else if (f["value"].is_string()) {
          ff.str_value = f["value"].get<std::string>();
          ff.text_value = utf::utf8ToWide(ff.str_value);
        }
      }
      m->fields.push_back(std::move(ff));
    }
  }
  return runModalSync(std::move(m), stop);
}

Result<nlohmann::json> PluginModalHost::showConfirm(std::string_view owner_plugin_id,
                                                    const nlohmann::json& spec,
                                                    std::stop_token stop) {
  auto m = std::make_shared<ActiveModal>();
  m->kind = ModalKind::Confirm;
  m->owner_plugin_id = std::string(owner_plugin_id);
  m->title = strW(spec, "title", I18nCatalog::shared().translate(L"确认操作", L"Confirm"));
  m->subtitle = strW(spec, "message", strW(spec, "detail"));
  m->confirm_label = strW(spec, "confirmLabel", I18nCatalog::shared().translate(L"确认", L"Confirm"));
  m->cancel_label = strW(spec, "cancelLabel", I18nCatalog::shared().translate(L"取消", L"Cancel"));
  m->danger = spec.value("danger", false);
  return runModalSync(std::move(m), stop);
}

void PluginModalHost::openWebOverlay(std::string plugin_id,
                                     std::string overlay_id,
                                     std::wstring title,
                                     std::string url,
                                     int width,
                                     int height) {
  {
    std::scoped_lock lk(mu_);
    ActiveWebOverlay ov;
    ov.plugin_id = std::move(plugin_id);
    ov.overlay_id = std::move(overlay_id);
    ov.title = std::move(title);
    ov.url = std::move(url);
    ov.width = std::clamp(width, 360, 1280);
    ov.height = std::clamp(height, 260, 900);
    ov.wv_ctrl = el::ui::WebViewController::create();
    web_overlay_ = std::move(ov);
  }
  if (cb_.request_recompose) cb_.request_recompose();
}

void PluginModalHost::closeWebOverlay() {
  {
    std::scoped_lock lk(mu_);
    if (!web_overlay_.has_value()) return;
    web_overlay_.reset();
  }
  if (cb_.request_recompose) cb_.request_recompose();
}

void PluginModalHost::render(const std::shared_ptr<AppController>& ctrl, const DshPalette& pal) {
  std::shared_ptr<ActiveModal> cur;
  std::optional<ActiveWebOverlay> ov;
  {
    std::scoped_lock lk(mu_);
    cur = active_;
    ov = web_overlay_;
  }

  // 1) 渲染插件独立 WebView 浮窗
  if (ov.has_value()) {
    el::ui::DialogProps dp;
    dp.title = ov->title;
    dp.width = static_cast<float>(ov->width);
    dp.titleWeight = 500;
    dp.onClose = [this]() { closeWebOverlay(); };
    el::ui::Dialog(
        dp,
        [&]() {
          const std::wstring ov_url_w = utf::utf8ToWide(ov->url);
          el::ui::NativeWebViewProps wp;
          wp.url = ov_url_w;
          wp.controller = ov->wv_ctrl;
          wp.visible = (cur == nullptr) || (ov->wv_ctrl && ov->wv_ctrl->isCompositionMode());
          wp.showToolbar = false;
          wp.devTools = true;
          wp.airspaceAutoHide = true;
          el::ui::NativeWebView(wp, el::Mod().fillMaxWidth().fixedHeight(static_cast<float>(ov->height)));
        },
        true,
        nullptr);
  }

  // 2) 渲染通用原生插件模态框（QuickPick / FormModal / Confirm）
  auto synced_seq = el::ui::UseState<uint64_t>(0u);
  auto qp_query = el::ui::UseState<std::wstring>(std::wstring{});
  auto form_texts = el::ui::UseState<std::vector<std::wstring>>(std::vector<std::wstring>{});
  auto form_strs = el::ui::UseState<std::vector<std::string>>(std::vector<std::string>{});
  auto form_bools = el::ui::UseState<std::vector<bool>>(std::vector<bool>{});
  auto form_err = el::ui::UseState<std::wstring>(std::wstring{});

  if (cur && synced_seq.peek() != cur->seq) {
    synced_seq.set(cur->seq);
    qp_query.set(L"");
    form_err.set(L"");
    std::vector<std::wstring> ts;
    std::vector<std::string> ss;
    std::vector<bool> bs;
    ts.reserve(cur->fields.size());
    ss.reserve(cur->fields.size());
    bs.reserve(cur->fields.size());
    for (const auto& f : cur->fields) {
      ts.push_back(f.text_value);
      ss.push_back(f.str_value);
      bs.push_back(f.bool_value);
    }
    form_texts.set(std::move(ts));
    form_strs.set(std::move(ss));
    form_bools.set(std::move(bs));
  } else if (!cur && synced_seq.peek() != 0u) {
    synced_seq.set(0u);
    qp_query.set(L"");
    form_err.set(L"");
  }

  const bool open = (cur != nullptr);
  const uint64_t cur_seq = cur ? cur->seq : 0u;

  auto submitForm = [this, cur, cur_seq, form_texts, form_strs, form_bools, form_err]() mutable {
    if (!cur) return;
    nlohmann::json values = nlohmann::json::object();
    const auto& ts = form_texts.peek();
    const auto& ss = form_strs.peek();
    const auto& bs = form_bools.peek();
    for (size_t i = 0; i < cur->fields.size(); ++i) {
      const auto& f = cur->fields[i];
      if (f.kind == "text") {
        std::wstring v = (i < ts.size()) ? ts[i] : std::wstring{};
        if (f.trim) v = trimWide(std::move(v));
        if (f.required && v.empty()) {
          form_err.set(std::wstring(I18nCatalog::shared().translate(L"请输入", L"Please enter ")) + f.label);
          return;
        }
        if (v.size() > f.max_length) {
          form_err.set(std::wstring(I18nCatalog::shared().translate(L"输入内容超出最大长度限制", L"Input exceeds maximum length")));
          return;
        }
        for (const auto& fv : f.forbidden_values) {
          if (v == fv) {
            form_err.set(std::wstring(I18nCatalog::shared().translate(L"该名称已存在，请更换其他名称", L"Name already exists")));
            return;
          }
        }
        values[f.key] = utf::wideToUtf8(v);
      } else if (f.kind == "toggle") {
        values[f.key] = (i < bs.size()) ? bs[i] : false;
      } else {
        values[f.key] = (i < ss.size()) ? ss[i] : std::string{};
      }
    }
    finishActiveModal(cur_seq, nlohmann::json{{"cancelled", false}, {"values", std::move(values)}});
  };

  el::ui::DialogProps dp;
  dp.title = cur ? std::wstring_view(cur->title) : std::wstring_view{};
  dp.width = (cur && cur->kind == ModalKind::FormModal) ? 440.f : 400.f;
  dp.titleWeight = 500;
  dp.onClose = [this, cur_seq]() {
    if (cur_seq != 0u) {
      finishActiveModal(cur_seq, nlohmann::json{{"cancelled", true}, {"confirmed", false}});
    }
  };

  el::ui::Dialog(
      dp,
      [&]() {
        if (!cur) return;
        if (cur->kind == ModalKind::Confirm) {
          el::FontSpec mf = el::Tok::font(el::Tk::kFontBase);
          mf.size = 13.5f;
          mf.lineHeight = 21.f;
          el::ui::TextProps mp{cur->subtitle, el::Tk::kFontBase, el::Tk::kColorTextSecondary};
          mp.fontSpec = &mf;
          el::ui::Text(mp, el::Mod().fillMaxWidth());
          return;
        }

        if (cur->kind == ModalKind::QuickPick) {
          el::ui::Column(el::Mod().fillMaxWidth().gapSize(10.f), [&]() {
            if (!cur->subtitle.empty()) {
              el::FontSpec sf = el::Tok::font(el::Tk::kFontBase);
              sf.size = 12.5f;
              el::ui::TextProps sp{cur->subtitle, el::Tk::kFontBase, el::Tk::kColorTextPlaceholder};
              sp.fontSpec = &sf;
              sp.maxLines = 1;
              sp.ellipsis = true;
              el::ui::Text(sp, el::Mod().fillMaxWidth());
            }

            el::ui::InputProps si;
            si.value = qp_query.get();
            si.placeholder = cur->search_placeholder;
            si.autoFocus = true;
            si.size = el::ControlSize::Sm;
            si.onChange = [qp_query](std::wstring v) mutable { qp_query.set(std::move(v)); };
            el::ui::Input(si, el::Mod().fillMaxWidth());

            const std::wstring q = qp_query.get();
            el::ui::ScrollProps sp;
            sp.showBar = true;
            el::ui::Scroll(sp, el::Mod().fillMaxWidth().maxSize(400.f, 280.f), [&]() {
              el::ui::Column(el::Mod().fillMaxWidth().gapSize(2.f), [&]() {
                size_t shown = 0;
                for (const auto& item : cur->qp_items) {
                  if (!q.empty() && !containsWideInsensitive(item.label, q) &&
                      !containsWideInsensitive(item.description, q)) {
                    continue;
                  }
                  ++shown;
                  el::ui::Key(std::hash<std::string>{}("qp:" + item.id), [&]() {
                    const el::Color ic_col =
                        item.color.empty() ? pal.text_secondary : parseHexColorOr(item.color, pal.text_secondary);
                    renderHoverSurface(
                        el::LayoutKind::Row,
                        el::Mod()
                            .fillMaxWidth()
                            .fixedHeight(34.f)
                            .padding(10.f, 0.f)
                            .gapSize(8.f)
                            .alignItems(el::Align::Center)
                            .cursorShape(item.disabled ? el::CursorShape::Arrow : el::CursorShape::Hand)
                            .opacity(item.disabled ? 0.5f : 1.f),
                        el::Color(0u), item.disabled ? el::Color(0u) : pal.bg_hover, 8.f, el::Color(0u), 0.f,
                        [this, cur_seq, id = item.id, disabled = item.disabled](el::Event& ev) {
                          if (!disabled && ev.type == el::EventType::PointerDown && ev.button == 0) {
                            finishActiveModal(cur_seq, nlohmann::json{{"cancelled", false}, {"selectedId", id}});
                            return true;
                          }
                          return false;
                        },
                        [&]() {
                          renderPluginSemanticIcon(item.icon.empty() ? "grid" : item.icon, 14.f, ic_col);
                          el::FontSpec lf = el::Tok::font(el::Tk::kFontBase);
                          lf.size = 13.5f;
                          lf.weight = item.checked ? 500 : 400;
                          el::ui::TextProps lp{item.label, el::Tk::kFontBase, el::Tk::kColorTextPrimary};
                          lp.fontSpec = &lf;
                          lp.maxLines = 1;
                          lp.ellipsis = true;
                          el::ui::Text(lp, el::Mod().growWeight(1.f));
                          if (!item.description.empty()) {
                            el::FontSpec df = el::Tok::font(el::Tk::kFontBase);
                            df.size = 12.f;
                            el::ui::TextProps dp2{item.description, el::Tk::kFontBase, el::Tk::kColorTextPlaceholder};
                            dp2.fontSpec = &df;
                            dp2.maxLines = 1;
                            el::ui::Text(dp2);
                          }
                          if (item.checked) {
                            renderDshIcon(DshIcon::CheckMark, 13.5f, pal.accent);
                          }
                        });
                  });
                }
                if (shown == 0) {
                  el::ui::Box(el::Mod().fillMaxWidth().padding(10.f, 16.f), [&]() {
                    el::FontSpec ef = el::Tok::font(el::Tk::kFontBase);
                    ef.size = 13.f;
                    el::ui::TextProps ep{I18nCatalog::shared().translate(L"无匹配选项", L"No matching items"), el::Tk::kFontBase,
                                         el::Tk::kColorTextPlaceholder};
                    ep.fontSpec = &ef;
                    el::ui::Text(ep);
                  });
                }
              });
            });

            // 底部快捷动作区（如「移出分类」与「＋ 新建分类并移入」）
            if (!cur->secondary_action_id.empty() || !cur->create_action_id.empty()) {
              el::ui::Box(el::Mod().fillMaxWidth().fixedHeight(1.f).background(pal.border_hairline));
              el::ui::Row(el::Mod().fillMaxWidth().gapSize(8.f).alignItems(el::Align::Center), [&]() {
                if (!cur->create_action_id.empty()) {
                  renderHoverSurface(
                      el::LayoutKind::Row,
                      el::Mod()
                          .fixedHeight(30.f)
                          .padding(8.f, 0.f)
                          .gapSize(6.f)
                          .alignItems(el::Align::Center)
                          .cursorShape(el::CursorShape::Hand),
                      el::Color(0u), pal.bg_hover, 8.f, el::Color(0u), 0.f,
                      [this, cur_seq, aid = cur->create_action_id](el::Event& ev) {
                        if (ev.type == el::EventType::PointerDown && ev.button == 0) {
                          finishActiveModal(cur_seq, nlohmann::json{{"cancelled", false}, {"actionId", aid}});
                          return true;
                        }
                        return false;
                      },
                      [&]() {
                        renderDshIcon(DshIcon::PlusThin, 13.5f, pal.accent);
                        el::FontSpec af = el::Tok::font(el::Tk::kFontBase);
                        af.size = 13.f;
                        af.weight = 500;
                        el::ui::TextProps ap{cur->create_action_label, el::Tk::kFontBase, el::Tk::kColorPrimary};
                        ap.fontSpec = &af;
                        el::ui::Text(ap);
                      });
                }
                el::ui::Box(el::Mod().growWeight(1.f));
                if (!cur->secondary_action_id.empty()) {
                  renderHoverSurface(
                      el::LayoutKind::Row,
                      el::Mod()
                          .fixedHeight(30.f)
                          .padding(8.f, 0.f)
                          .alignItems(el::Align::Center)
                          .cursorShape(el::CursorShape::Hand),
                      el::Color(0u), pal.bg_hover, 8.f, el::Color(0u), 0.f,
                      [this, cur_seq, aid = cur->secondary_action_id](el::Event& ev) {
                        if (ev.type == el::EventType::PointerDown && ev.button == 0) {
                          finishActiveModal(cur_seq, nlohmann::json{{"cancelled", false}, {"actionId", aid}});
                          return true;
                        }
                        return false;
                      },
                      [&]() {
                        el::FontSpec af = el::Tok::font(el::Tk::kFontBase);
                        af.size = 13.f;
                        el::ui::TextProps ap{cur->secondary_action_label, el::Tk::kFontBase,
                                             el::Tk::kColorTextSecondary};
                        ap.fontSpec = &af;
                        el::ui::Text(ap);
                      });
                }
              });
            }
          });
          return;
        }

        // FormModal
        el::ui::Column(el::Mod().fillMaxWidth().gapSize(12.f), [&]() {
          if (!cur->subtitle.empty()) {
            el::FontSpec sf = el::Tok::font(el::Tk::kFontBase);
            sf.size = 12.5f;
            el::ui::TextProps sp{cur->subtitle, el::Tk::kFontBase, el::Tk::kColorTextPlaceholder};
            sp.fontSpec = &sf;
            el::ui::Text(sp, el::Mod().fillMaxWidth());
          }
          for (size_t idx = 0; idx < cur->fields.size(); ++idx) {
            const auto& f = cur->fields[idx];
            el::ui::Key(std::hash<std::string>{}("fm:" + f.key), [&]() {
              el::ui::Column(el::Mod().fillMaxWidth().gapSize(6.f), [&]() {
                if (f.kind != "toggle") {
                  el::FontSpec lf = el::Tok::font(el::Tk::kFontBase);
                  lf.size = 12.5f;
                  lf.weight = 500;
                  el::ui::TextProps lp{f.label, el::Tk::kFontBase, el::Tk::kColorTextSecondary};
                  lp.fontSpec = &lf;
                  el::ui::Text(lp);
                }

                if (f.kind == "text") {
                  el::ui::InputProps in;
                  in.value = (idx < form_texts.get().size()) ? form_texts.get()[idx] : std::wstring{};
                  in.placeholder = f.placeholder;
                  in.autoFocus = (idx == 0);
                  in.selectAllOnFocus = (idx == 0);
                  in.onChange = [idx, form_texts, form_err](std::wstring v) mutable {
                    form_err.set(L"");
                    auto next = form_texts.peek();
                    if (idx < next.size()) next[idx] = std::move(v);
                    form_texts.set(std::move(next));
                  };
                  in.onKeyDown = [submitForm](el::Event& ev) mutable -> bool {
                    if (ev.vk == el::Key::kEnter) {
                      submitForm();
                      return true;
                    }
                    return false;
                  };
                  el::ui::Input(in, el::Mod().fillMaxWidth());
                } else if (f.kind == "color_palette") {
                  const std::string cur_col = (idx < form_strs.get().size()) ? form_strs.get()[idx] : std::string{};
                  el::ui::Row(el::Mod().fillMaxWidth().gapSize(6.f).alignItems(el::Align::Center), [&]() {
                    // 自动配色胶囊
                    const bool is_auto = cur_col.empty();
                    renderHoverSurface(
                        el::LayoutKind::Row,
                        el::Mod()
                            .fixedHeight(24.f)
                            .padding(8.f, 0.f)
                            .alignItems(el::Align::Center)
                            .cursorShape(el::CursorShape::Hand),
                        is_auto ? pal.accent_soft : pal.bg_subtle, pal.bg_hover, 6.f,
                        is_auto ? pal.accent : pal.border_hairline, 1.f,
                        [idx, form_strs](el::Event& ev) mutable {
                          if (ev.type == el::EventType::PointerDown && ev.button == 0) {
                            auto next = form_strs.peek();
                            if (idx < next.size()) next[idx].clear();
                            form_strs.set(std::move(next));
                            return true;
                          }
                          return false;
                        },
                        [&]() {
                          el::FontSpec af = el::Tok::font(el::Tk::kFontBase);
                          af.size = 11.5f;
                          el::ui::TextProps ap{I18nCatalog::shared().translate(L"自动", L"Auto"), el::Tk::kFontBase,
                                               is_auto ? el::Tk::kColorPrimary : el::Tk::kColorTextSecondary};
                          ap.fontSpec = &af;
                          el::ui::Text(ap);
                        });

                    for (size_t ci = 0; ci < kPluginCategoryPaletteHex.size(); ++ci) {
                      const std::string hex(kPluginCategoryPaletteHex[ci]);
                      const bool sel = (cur_col.size() == hex.size() &&
                                        std::equal(cur_col.begin(), cur_col.end(), hex.begin(), [](char a, char b) {
                                          return std::tolower(static_cast<unsigned char>(a)) ==
                                                 std::tolower(static_cast<unsigned char>(b));
                                        }));
                      const el::Color sw(0xFF000000u | kPluginCategoryPaletteRgb[ci]);
                      el::ui::Box(
                          el::Mod()
                              .fixedWidth(20.f)
                              .fixedHeight(20.f)
                              .radius(10.f)
                              .background(sw)
                              .border(sel ? pal.text_primary : el::Color(0u), sel ? 2.f : 0.f)
                              .cursorShape(el::CursorShape::Hand),
                          [idx, hex, form_strs](el::Event& ev) mutable {
                            if (ev.type == el::EventType::PointerDown && ev.button == 0) {
                              auto next = form_strs.peek();
                              if (idx < next.size()) next[idx] = hex;
                              form_strs.set(std::move(next));
                              return true;
                            }
                            return false;
                          },
                          nullptr);
                    }
                  });
                } else if (f.kind == "icon_picker") {
                  const std::string cur_ic = (idx < form_strs.get().size()) ? form_strs.get()[idx] : std::string{"grid"};
                  el::ui::Row(el::Mod().fillMaxWidth().gapSize(6.f).alignItems(el::Align::Center), [&]() {
                    for (std::string_view ic : kPluginSemanticIcons) {
                      const std::string ic_s(ic);
                      const bool sel = (cur_ic == ic_s || (cur_ic.empty() && ic == "grid"));
                      renderHoverSurface(
                          el::LayoutKind::Row,
                          el::Mod()
                              .fixedWidth(30.f)
                              .fixedHeight(30.f)
                              .alignItems(el::Align::Center)
                              .justifyContent(el::Justify::Center)
                              .cursorShape(el::CursorShape::Hand),
                          sel ? pal.accent_soft : pal.bg_subtle, pal.bg_hover, 8.f,
                          sel ? pal.accent : pal.border_hairline, 1.f,
                          [idx, ic_s, form_strs](el::Event& ev) mutable {
                            if (ev.type == el::EventType::PointerDown && ev.button == 0) {
                              auto next = form_strs.peek();
                              if (idx < next.size()) next[idx] = ic_s;
                              form_strs.set(std::move(next));
                              return true;
                            }
                            return false;
                          },
                          [&]() {
                            renderPluginSemanticIcon(ic, 15.f, sel ? pal.accent : pal.text_secondary);
                          });
                    }
                  });
                } else if (f.kind == "toggle") {
                  const bool val = (idx < form_bools.get().size()) ? form_bools.get()[idx] : false;
                  el::ui::Row(
                      el::Mod().fillMaxWidth().gapSize(8.f).alignItems(el::Align::Center).cursorShape(el::CursorShape::Hand),
                      [idx, form_bools](el::Event& ev) mutable {
                        if (ev.type == el::EventType::PointerDown && ev.button == 0) {
                          auto next = form_bools.peek();
                          if (idx < next.size()) next[idx] = !next[idx];
                          form_bools.set(std::move(next));
                          return true;
                        }
                        return false;
                      },
                      [&]() {
                        el::ui::SwitchProps sw;
                        sw.checked = val;
                        sw.size = el::ControlSize::Sm;
                        sw.onChange = [idx, form_bools](bool v) mutable {
                          auto next = form_bools.peek();
                          if (idx < next.size()) next[idx] = v;
                          form_bools.set(std::move(next));
                        };
                        el::ui::Switch(sw);
                        el::FontSpec tf = el::Tok::font(el::Tk::kFontBase);
                        tf.size = 13.f;
                        el::ui::TextProps tp{f.label, el::Tk::kFontBase, el::Tk::kColorTextPrimary};
                        tp.fontSpec = &tf;
                        el::ui::Text(tp);
                      });
                } else if (f.kind == "select") {
                  // 直接引用 FormField 内持久化的 SelectOption 列表，支持同弹窗内多个独立下拉控件且无悬垂指针
                  const std::wstring cur_v =
                      (idx < form_strs.get().size()) ? utf::utf8ToWide(form_strs.get()[idx]) : std::wstring{};
                  el::ui::SelectProps sp;
                  sp.options = &f.select_options;
                  sp.value = cur_v;
                  sp.size = el::ControlSize::Sm;
                  sp.onChange = [idx, form_strs](std::wstring v) mutable {
                    auto next = form_strs.peek();
                    if (idx < next.size()) next[idx] = utf::wideToUtf8(v);
                    form_strs.set(std::move(next));
                  };
                  el::ui::Select(sp, el::Mod().fillMaxWidth());
                }
              });
            });
          }

          if (!form_err.get().empty()) {
            el::FontSpec ef = el::Tok::font(el::Tk::kFontBase);
            ef.size = 12.f;
            el::ui::TextProps ep{form_err.get(), el::Tk::kFontBase, el::Tk::kColorDanger};
            ep.fontSpec = &ef;
            el::ui::Text(ep, el::Mod().fillMaxWidth());
          }
        });
      },
      open,
      [&]() {
        if (!cur || cur->kind == ModalKind::QuickPick) return;
        el::ui::Row(el::Mod().gapSize(8.f), [&]() {
          el::ui::ButtonProps cancel;
          cancel.label = cur->cancel_label;
          cancel.onClick = [this, cur_seq]() {
            finishActiveModal(cur_seq, nlohmann::json{{"cancelled", true}, {"confirmed", false}});
          };
          el::ui::Button(cancel);

          el::ui::ButtonProps ok;
          ok.label = cur->confirm_label;
          ok.type = cur->danger ? el::ui::ButtonType::Danger : el::ui::ButtonType::Primary;
          ok.onClick = [this, cur, cur_seq, submitForm]() mutable {
            if (cur->kind == ModalKind::Confirm) {
              finishActiveModal(cur_seq, nlohmann::json{{"cancelled", false}, {"confirmed", true}});
            } else {
              submitForm();
            }
          };
          el::ui::Button(ok);
        });
      });
}

}  // namespace dsh::ui
