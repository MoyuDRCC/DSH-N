#include "ui/views/settings/settings_general_controls.h"

#include "base/utf.h"
#include "ui/theme/dsh_icons.h"
#include "ui/theme/motion_primitives.h"
#include "ui/views/settings/settings_views.h"
#include "ui/widgets/view_common.h"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <sstream>

#if defined(_WIN32)
#  include <windows.h>
#elif defined(__linux__)
#  include <cstdlib>
#  include <unistd.h>
#endif

namespace dsh::ui {

namespace {

std::filesystem::path currentExecutableDir() {
#if defined(_WIN32)
  wchar_t buf[MAX_PATH]{};
  const DWORD len = GetModuleFileNameW(nullptr, buf, MAX_PATH);
  if (len > 0 && len < MAX_PATH) {
    return std::filesystem::path(buf).parent_path();
  }
#elif defined(__linux__)
  char buf[4096]{};
  const ssize_t len = readlink("/proc/self/exe", buf, sizeof(buf) - 1);
  if (len > 0) {
    buf[len] = '\0';
    return std::filesystem::path(buf).parent_path();
  }
#endif
  return {};
}

std::filesystem::path locateBundledCliExe() {
  const auto dir = currentExecutableDir();
  if (dir.empty()) return {};
  std::error_code ec;
#if defined(_WIN32)
  constexpr const wchar_t* kCliName = L"dsh_cli.exe";
#else
  constexpr const char* kCliName = "dsh_cli";
#endif
  const auto same_dir = dir / kCliName;
  if (std::filesystem::exists(same_dir, ec)) return same_dir;
  // 开发期构建目录回退：build/src/app_desktop -> build/src/app_cli
  const auto dev_sibling = dir.parent_path() / "app_cli" / kCliName;
  if (std::filesystem::exists(dev_sibling, ec)) return dev_sibling;
  return {};
}

#if defined(_WIN32)
std::wstring normalizeDirCompareKey(std::wstring_view raw) {
  std::wstring out;
  out.reserve(raw.size());
  for (wchar_t ch : raw) {
    if (ch == L'"') continue;
    out.push_back(ch == L'/' ? L'\\' : static_cast<wchar_t>(towlower(ch)));
  }
  while (!out.empty() && (out.back() == L' ' || out.back() == L'\t' || out.back() == L'\\')) {
    out.pop_back();
  }
  size_t b = 0;
  while (b < out.size() && (out[b] == L' ' || out[b] == L'\t')) ++b;
  return out.substr(b);
}

std::wstring readUserPathEnv() {
  HKEY hk = nullptr;
  if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Environment", 0, KEY_READ, &hk) != ERROR_SUCCESS) {
    return {};
  }
  DWORD type = 0;
  DWORD bytes = 0;
  std::wstring out;
  if (RegQueryValueExW(hk, L"Path", nullptr, &type, nullptr, &bytes) == ERROR_SUCCESS && bytes > 0 &&
      (type == REG_SZ || type == REG_EXPAND_SZ)) {
    out.resize(bytes / sizeof(wchar_t));
    if (RegQueryValueExW(hk, L"Path", nullptr, &type, reinterpret_cast<LPBYTE>(out.data()), &bytes) == ERROR_SUCCESS) {
      while (!out.empty() && out.back() == L'\0') out.pop_back();
    } else {
      out.clear();
    }
  }
  RegCloseKey(hk);
  return out;
}

bool writeUserPathEnv(const std::wstring& value) {
  HKEY hk = nullptr;
  if (RegCreateKeyExW(HKEY_CURRENT_USER, L"Environment", 0, nullptr, 0, KEY_SET_VALUE, nullptr, &hk, nullptr) !=
      ERROR_SUCCESS) {
    return false;
  }
  const DWORD bytes = static_cast<DWORD>((value.size() + 1) * sizeof(wchar_t));
  const LSTATUS st =
      RegSetValueExW(hk, L"Path", 0, REG_EXPAND_SZ, reinterpret_cast<const BYTE*>(value.c_str()), bytes);
  RegCloseKey(hk);
  if (st != ERROR_SUCCESS) return false;
  SendMessageTimeoutW(HWND_BROADCAST, WM_SETTINGCHANGE, 0,
                      reinterpret_cast<LPARAM>(L"Environment"), SMTO_ABORTIFHUNG, 1500, nullptr);
  return true;
}

bool isDirInUserPath(const std::filesystem::path& dir) {
  const std::wstring target_key = normalizeDirCompareKey(dir.wstring());
  if (target_key.empty()) return false;
  const std::wstring env = readUserPathEnv();
  size_t pos = 0;
  while (pos <= env.size()) {
    const size_t semi = env.find(L';', pos);
    const std::wstring_view seg =
        semi == std::wstring::npos ? std::wstring_view(env).substr(pos) : std::wstring_view(env).substr(pos, semi - pos);
    if (!seg.empty() && normalizeDirCompareKey(seg) == target_key) return true;
    if (semi == std::wstring::npos) break;
    pos = semi + 1;
  }
  return false;
}

// 单次读-改-写批量更新用户 Path（移除多目录或新增单目录），无变化时跳过写盘与 WM_SETTINGCHANGE 广播
bool updateDirsInUserPath(const std::vector<std::filesystem::path>& dirs, bool add) {
  std::vector<std::wstring> target_keys;
  target_keys.reserve(dirs.size());
  for (const auto& d : dirs) {
    const std::wstring k = normalizeDirCompareKey(d.wstring());
    if (!k.empty()) target_keys.push_back(k);
  }
  if (target_keys.empty()) return false;
  auto matchesAny = [&](std::wstring_view seg) {
    const std::wstring nk = normalizeDirCompareKey(seg);
    return std::find(target_keys.begin(), target_keys.end(), nk) != target_keys.end();
  };
  const std::wstring env = readUserPathEnv();
  std::vector<std::wstring> parts;
  bool removed_any = false;
  size_t pos = 0;
  while (pos <= env.size()) {
    const size_t semi = env.find(L';', pos);
    const std::wstring_view seg =
        semi == std::wstring::npos ? std::wstring_view(env).substr(pos) : std::wstring_view(env).substr(pos, semi - pos);
    if (!seg.empty()) {
      if (matchesAny(seg)) {
        removed_any = true;
      } else {
        parts.emplace_back(seg);
      }
    }
    if (semi == std::wstring::npos) break;
    pos = semi + 1;
  }
  if (!add && !removed_any) return true;
  if (add) {
    for (const auto& d : dirs) {
      if (!d.empty()) parts.push_back(d.wstring());
    }
  }
  std::wstring joined;
  for (size_t i = 0; i < parts.size(); ++i) {
    if (i > 0) joined.push_back(L';');
    joined += parts[i];
  }
  return writeUserPathEnv(joined);
}

bool ensureCliCmdWrapper(const std::filesystem::path& cli_exe, const std::filesystem::path& wrapper_dir) {
  std::error_code ec;
  std::filesystem::create_directories(wrapper_dir, ec);
  const std::filesystem::path cmd_path = wrapper_dir / L"dsh.cmd";
  std::ofstream ofs(cmd_path, std::ios::binary | std::ios::trunc);
  if (!ofs) return false;
  ofs << "@echo off\r\n\"" << utf::wideToUtf8(cli_exe.wstring()) << "\" %*\r\n";
  return static_cast<bool>(ofs);
}
#elif defined(__linux__)
// 探测 Linux ~/.local/bin/dsh 软链状态：0=未安装 1=已指向当前 dsh_cli 2=被外部文件或非 dsh 软链占用 3=旧版/失效 dsh 软链
int probeLinuxCliSymlinkState(const std::filesystem::path& link_path,
                              const std::filesystem::path& cli_exe) {
  if (link_path.empty()) return 0;
  std::error_code ec;
  const auto st = std::filesystem::symlink_status(link_path, ec);
  if (ec || !std::filesystem::exists(st)) return 0;
  if (!std::filesystem::is_symlink(st)) return 2;
  const auto target = std::filesystem::read_symlink(link_path, ec);
  if (ec) return 3;
  if (!cli_exe.empty() && target == cli_exe) return 1;
  std::error_code tec;
  const auto resolved = target.is_absolute() ? target : (link_path.parent_path() / target);
  const bool broken = !std::filesystem::exists(resolved, tec) || tec;
  const std::string fname = target.filename().string();
  return (broken || fname == "dsh_cli") ? 3 : 2;
}
// 检查给定目录是否已出现在当前进程 PATH 环境变量中（兼容末尾斜杠差异）
bool isDirInLinuxPath(const std::filesystem::path& dir) {
  const char* path_env = std::getenv("PATH");
  if (!path_env || path_env[0] == '\0' || dir.empty()) return false;
  std::string tgt = dir.lexically_normal().string();
  while (tgt.size() > 1 && tgt.back() == '/') tgt.pop_back();
  std::string_view sv(path_env);
  size_t pos = 0;
  while (pos <= sv.size()) {
    const size_t colon = sv.find(':', pos);
    const std::string_view seg =
        (colon == std::string_view::npos) ? sv.substr(pos) : sv.substr(pos, colon - pos);
    if (!seg.empty()) {
      std::string norm = std::filesystem::path(seg).lexically_normal().string();
      while (norm.size() > 1 && norm.back() == '/') norm.pop_back();
      if (norm == tgt) return true;
    }
    if (colon == std::string_view::npos) break;
    pos = colon + 1;
  }
  return false;
}
#endif

#if defined(_WIN32) || defined(__linux__)
// Windows 与 Linux 共用的命令行工具安装/卸载行渲染（支持键盘焦点与回车/空格激活）
void renderCliActionRow(const std::shared_ptr<AppController>& ctrl,
                        const DshPalette& pal,
                        std::wstring_view desc,
                        std::wstring_view btn_label,
                        bool can_act,
                        std::function<void()> on_click,
                        bool with_divider) {
  renderSettingsFlatRow(
      pal,
      ctrl->tr(L"命令行工具 (dsh)", L"Command-line tool (dsh)"),
      desc,
      [&]() {
        renderHoverSurface(
            el::LayoutKind::Row,
            el::Mod()
                .fixedHeight(36.f)
                .padding(14.f, 0.f)
                .alignItems(el::Align::Center)
                .cursorShape(can_act ? el::CursorShape::Hand : el::CursorShape::Arrow),
            pal.bg_module_platform, can_act ? pal.bg_hover : pal.bg_module_platform,
            12.f, pal.border_card, 0.5f,
            can_act ? el::ui::makeActivatableHandler(std::move(on_click)) : el::EventFn{},
            [&]() {
              el::FontSpec bf = el::Tok::font(el::Tk::kFontBase);
              bf.size = 14.f;
              bf.weight = 400;
              bf.lineHeight = 22.f;
              el::ui::TextProps bp{btn_label, el::Tk::kFontBase,
                                   can_act ? el::Tk::kColorTextPrimary : el::Tk::kColorTextPlaceholder};
              bp.fontSpec = &bf;
              el::ui::Text(bp);
            },
            pal.bg_active, can_act, !can_act);
      },
      with_divider, true);
}
#endif

}  // namespace

void renderHighContrastSwitch(const DshPalette& pal,
                              bool checked,
                              bool disabled,
                              std::function<void(bool)> on_change) {
  el::TweenOptions tw;
  tw.durationMs = 120;
  tw.affectsLayout = false;
  const float anim = el::ui::UseTweenFloat(checked ? 1.f : 0.f, tw);

  el::ui::PaintBoxProps pb;
  pb.paint = [pal, anim, disabled](el::Canvas& cv, const el::Rect& r) {
    const float alpha = disabled ? 0.5f : 1.f;
    const el::Color track_off = pal.border_card;
    const el::Color track_on = pal.btn_primary_fill;
    const el::Color track = track_off.mix(track_on, anim).withAlpha(
        (static_cast<float>(track_off.mix(track_on, anim).a()) / 255.f) * alpha);
    cv.fillRoundRect(r, r.h * 0.5f, track);

    const float thumb_d = 16.f;
    const float tx = r.x + 2.f + anim * (r.w - 4.f - thumb_d);
    const float ty = r.y + (r.h - thumb_d) * 0.5f;
    const el::Color thumb = pal.switch_thumb_off.mix(pal.btn_primary_fg, anim);
    cv.fillEllipse({tx, ty, thumb_d, thumb_d}, thumb);
  };

  el::ui::Box(
      el::Mod()
          .fixedWidth(36.f)
          .fixedHeight(20.f)
          .cursorShape(disabled ? el::CursorShape::Arrow : el::CursorShape::Hand),
      [checked, disabled, on_change = std::move(on_change)](el::Event& ev) {
        if (!disabled && ev.type == el::EventType::PointerDown && ev.button == 0) {
          if (on_change) on_change(!checked);
          ev.stop();
          return true;
        }
        return false;
      },
      [&]() { el::ui::PaintBox(pb, el::Mod().fillMaxSize()); });
}

void renderPillSelector(const DshPalette& pal,
                        const std::vector<PillOption>& options,
                        std::wstring_view current_value,
                        std::function<void(std::wstring)> on_select,
                        float menu_width,
                        bool busy,
                        std::wstring_view fallback_label) {
  auto open_st = el::ui::UseState(false);
  auto hide_fn = el::ui::UseState(std::make_shared<std::function<void()>>());

  std::wstring active_label(fallback_label.empty() ? current_value : fallback_label);
  for (const auto& opt : options) {
    if (opt.value == current_value) {
      active_label = opt.label;
      break;
    }
  }

  if (busy && open_st.peek()) {
    if (hide_fn.peek() && *hide_fn.peek()) (*hide_fn.peek())();
    open_st.mutate() = false;
  }

  el::ui::PopoverProps pp;
  pp.placement = el::Placement::BelowEnd;
  pp.trigger = el::ui::PopoverTrigger::Click;
  pp.disabled = busy;
  pp.showArrow = false;
  pp.menuSurface = true;
  pp.paddingX = 4.f;
  pp.paddingY = 4.f;
  pp.anchorMargin = 4.f;
  pp.width = menu_width;
  pp.onOpenChange = [open_st](bool v) mutable { open_st.set(v); };
  pp.onReady = [hide_fn](std::function<void()> fn) mutable {
    if (hide_fn.peek()) *hide_fn.peek() = std::move(fn);
  };

  el::ui::Popover(
      pp,
      [&]() {
        el::Modifier trig_mod = el::Mod()
                                    .fixedHeight(36.f)
                                    .padding(14.f, 0.f)
                                    .gapSize(12.f)
                                    .alignItems(el::Align::Center)
                                    .cursorShape(busy ? el::CursorShape::Arrow : el::CursorShape::Hand);
        if (busy) trig_mod.opacity(0.75f);
        renderHoverSurface(
            el::LayoutKind::Row,
            std::move(trig_mod),
            pal.bg_module_platform, busy ? pal.bg_module_platform : pal.bg_hover, 12.f, el::Color(0u), 0.f, {},
            [&]() {
              el::FontSpec lf = el::Tok::font(el::Tk::kFontBase);
              lf.size = 14.f;
              lf.weight = 400;
              lf.lineHeight = 22.f;
              el::ui::TextProps lp{active_label, el::Tk::kFontBase, el::Tk::kColorTextPrimary};
              lp.fontSpec = &lf;
              lp.maxLines = 1;
              el::ui::Text(lp);

              if (busy) {
                renderStateDot(SessionDotState::Ongoing, pal.text_primary, 14.f);
              } else {
                renderAnimatedChevron(open_st.get(), 14.f, pal.text_primary);
              }
            });
      },
      [&]() {
        el::ui::Column(el::Mod().fillMaxWidth().gapSize(0.f), [&]() {
          for (const auto& opt : options) {
            const bool is_sel = (opt.value == current_value);
            renderHoverSurface(
                el::LayoutKind::Row,
                el::Mod()
                    .fillMaxWidth()
                    .fixedHeight(34.f)
                    .padding(8.f, 0.f)
                    .gapSize(6.f)
                    .alignItems(el::Align::Center)
                    .cursorShape(el::CursorShape::Hand),
                el::Color(0u), pal.bg_hover, 12.f, el::Color(0u), 0.f,
                [hide_fn, on_select, val = opt.value](el::Event& ev) mutable {
                  if (ev.type == el::EventType::PointerDown && ev.button == 0) {
                    if (hide_fn.peek() && *hide_fn.peek()) (*hide_fn.peek())();
                    if (on_select) on_select(val);
                    ev.stop();
                    return true;
                  }
                  return false;
                },
                [&]() {
                  el::FontSpec of = el::Tok::font(el::Tk::kFontBase);
                  of.size = 13.f;
                  of.weight = 400;
                  of.lineHeight = 20.f;
                  el::ui::TextProps op{opt.label, el::Tk::kFontBase, el::Tk::kColorTextPrimary};
                  op.fontSpec = &of;
                  op.maxLines = 1;
                  op.ellipsis = true;
                  el::ui::Text(op, el::Mod().growWeight(1.f));
                  if (is_sel) {
                    renderVecIcon(L"check", 14.f, pal.text_primary);
                  }
                });
          }
        });
      });
}

void renderFontSizeStepperRow(const DshPalette& pal,
                              std::wstring_view title,
                              std::wstring_view desc,
                              int value,
                              int min_val,
                              int max_val,
                              std::function<void(int)> on_change,
                              bool with_expander,
                              bool expanded,
                              std::wstring_view expander_tip,
                              std::function<void()> on_toggle_expand,
                              bool with_divider) {
  auto stepper_hover = el::ui::UseState(false);

  renderSettingsFlatRow(
      pal, title, desc,
      [&]() {
        el::ui::Row(el::Mod().gapSize(8.f).alignItems(el::Align::Center), [&]() {
          const bool hot = stepper_hover.get();

          el::ui::Stack(
              el::Mod()
                  .fixedWidth(72.f)
                  .fixedHeight(36.f)
                  .background(pal.bg_module_platform)
                  .radius(12.f),
              [stepper_hover](el::Event& ev) mutable {
                if (ev.type == el::EventType::PointerEnter) stepper_hover.set(true);
                else if (ev.type == el::EventType::PointerLeave) stepper_hover.set(false);
                return false;
              },
              [&]() {
                el::ui::Row(
                    el::Mod()
                        .fixedWidth(72.f)
                        .fixedHeight(36.f)
                        .alignItems(el::Align::Center)
                        .justifyContent(el::Justify::Center),
                    [&]() {
                      el::FontSpec vf = el::Tok::font(el::Tk::kFontBase);
                      vf.size = 14.f;
                      vf.weight = 400;
                      vf.lineHeight = 0.f;
                      const std::wstring num_w = std::to_wstring(value);
                      el::ui::TextProps vp{num_w, el::Tk::kFontBase, el::Tk::kColorTextPrimary};
                      vp.fontSpec = &vf;
                      vp.wrap = false;
                      el::ui::Text(vp);
                    });

                el::ui::Key(0x57E90001ULL, [&]() {
                  el::EmitSpec arrow_row;
                  arrow_row.kind = el::ComponentKind::Box;
                  arrow_row.layout = el::LayoutKind::Row;
                  arrow_row.hitTestable = false;
                  arrow_row.inert = !hot;
                  arrow_row.transition.mask = el::kTransOpacity;
                  arrow_row.transition.durationMs = 110;
                  el::Emit(
                      arrow_row,
                      el::Mod()
                          .fixedWidth(72.f)
                          .fixedHeight(36.f)
                          .padding(0.f, 0.f, 7.f, 0.f)
                          .alignItems(el::Align::Center)
                          .justifyContent(el::Justify::End)
                          .opacity(hot ? 1.f : 0.f),
                      [&]() {
                          el::ui::Column(el::Mod().gapSize(2.f), [&]() {
                            const bool can_inc = value < max_val;
                            const bool can_dec = value > min_val;
                            const el::Color chip_rest = pal.bg_surface.withAlpha(0.75f);

                            renderHoverSurface(
                                el::LayoutKind::Row,
                                el::Mod()
                                    .fixedWidth(17.f)
                                    .fixedHeight(12.f)
                                    .alignItems(el::Align::Center)
                                    .justifyContent(el::Justify::Center)
                                    .cursorShape(can_inc ? el::CursorShape::Hand : el::CursorShape::Arrow),
                                chip_rest, can_inc ? pal.bg_surface : chip_rest, 4.f, el::Color(0u), 0.f,
                                [can_inc, value, on_change](el::Event& ev) {
                                  if (can_inc && ev.type == el::EventType::PointerDown && ev.button == 0) {
                                    if (on_change) on_change(value + 1);
                                    ev.stop();
                                    return true;
                                  }
                                  return false;
                                },
                                [&]() {
                                  renderDshIcon(DshIcon::ChevronUp, 9.f,
                                                can_inc ? pal.text_primary : pal.text_muted);
                                });

                            renderHoverSurface(
                                el::LayoutKind::Row,
                                el::Mod()
                                    .fixedWidth(17.f)
                                    .fixedHeight(12.f)
                                    .alignItems(el::Align::Center)
                                    .justifyContent(el::Justify::Center)
                                    .cursorShape(can_dec ? el::CursorShape::Hand : el::CursorShape::Arrow),
                                chip_rest, can_dec ? pal.bg_surface : chip_rest, 4.f, el::Color(0u), 0.f,
                                [can_dec, value, on_change](el::Event& ev) {
                                  if (can_dec && ev.type == el::EventType::PointerDown && ev.button == 0) {
                                    if (on_change) on_change(value - 1);
                                    ev.stop();
                                    return true;
                                  }
                                  return false;
                                },
                                [&]() {
                                  renderDshIcon(DshIcon::ChevronDown, 9.f,
                                                can_dec ? pal.text_primary : pal.text_muted);
                                });
                          });
                      });
                });
              });

          el::FontSpec uf = el::Tok::font(el::Tk::kFontBase);
          uf.size = 14.f;
          uf.lineHeight = 22.f;
          el::ui::TextProps up{L"px", el::Tk::kFontBase, el::Tk::kColorTextSecondary};
          up.fontSpec = &uf;
          el::ui::Text(up);

          if (with_expander) {
            el::ui::Key(0x57E90002ULL, [&]() {
              el::ui::TooltipProps tip;
              tip.text = expander_tip;
              tip.placement = el::Placement::AboveCenter;
              tip.showAfter = 350;
              tip.showArrow = false;
              el::ui::Tooltip(tip, [&]() {
                renderHoverSurface(
                    el::LayoutKind::Row,
                    el::Mod()
                        .fixedWidth(24.f)
                        .fixedHeight(24.f)
                        .alignItems(el::Align::Center)
                        .justifyContent(el::Justify::Center)
                        .cursorShape(el::CursorShape::Hand),
                    el::Color(0u), pal.bg_hover, 4.f, el::Color(0u), 0.f,
                    [on_toggle_expand = std::move(on_toggle_expand)](el::Event& ev) {
                      if (ev.type == el::EventType::PointerDown && ev.button == 0) {
                        if (on_toggle_expand) on_toggle_expand();
                        ev.stop();
                        return true;
                      }
                      return false;
                    },
                    [&]() { renderAnimatedChevron(expanded, 12.f, pal.text_tertiary); });
              });
            });
          }
        });
      },
      with_divider);
}

void renderFontFamilySettingRow(const DshPalette& pal,
                                std::wstring_view title,
                                std::wstring_view desc,
                                const std::string& persisted_utf8,
                                std::wstring_view placeholder,
                                std::function<void(std::string)> on_commit,
                                bool with_divider) {
  auto draft = el::ui::UseState(utf::utf8ToWide(persisted_utf8));
  auto synced = el::ui::UseState(persisted_utf8);
  if (synced.peek() != persisted_utf8) {
    synced.set(persisted_utf8);
    draft.set(utf::utf8ToWide(persisted_utf8));
  }

  auto commit = [draft, synced, on_commit = std::move(on_commit)]() mutable {
    const std::string norm = normalizeFontFamilyList(utf::wideToUtf8(draft.peek()));
    draft.set(utf::utf8ToWide(norm));
    if (norm != synced.peek()) {
      synced.set(norm);
      if (on_commit) on_commit(norm);
    }
  };

  renderSettingsFlatRow(
      pal, title, desc,
      [&]() {
        el::ui::InputProps in;
        in.value = draft.get();
        in.placeholder = placeholder;
        in.maxLength = 200;
        in.onChange = [draft](std::wstring v) mutable { draft.set(std::move(v)); };
        in.onBlur = [commit]() mutable { commit(); };
        in.onKeyDown = [commit](el::Event& ev) mutable -> bool {
          if (ev.type == el::EventType::KeyDown && ev.vk == el::Key::kEnter) {
            commit();
            return true;
          }
          return false;
        };
        el::ui::Input(in, el::Mod().fixedWidth(240.f));
      },
      with_divider);
}

void renderCliPathRow(const std::shared_ptr<AppController>& ctrl,
                      const DshPalette& pal,
                      bool with_divider) {
#if defined(_WIN32)
  // 首次挂载时惰性探测一次 CLI 路径与用户 PATH，避免常规设置每帧重复查询注册表与文件系统
  const auto& cli_exe = el::ui::UseMemo<std::filesystem::path>(0x434C4957u, []() {
    return locateBundledCliExe();
  });
  const auto bin_dir = ctrl->dshHome() / L"bin";
  auto installed_st = el::ui::UseStateInit<bool>([&]() {
    return !cli_exe.empty() && (isDirInUserPath(cli_exe.parent_path()) || isDirInUserPath(bin_dir));
  });
  auto feedback_st = el::ui::UseState(std::wstring{});

  const bool installed = installed_st.get();
  std::wstring desc;
  if (cli_exe.empty()) {
    desc = std::wstring(ctrl->tr(L"未在应用目录检测到 dsh_cli.exe",
                                 L"dsh_cli.exe was not found alongside this application"));
  } else if (!feedback_st.get().empty()) {
    desc = feedback_st.get();
  } else if (installed) {
    desc = std::wstring(ctrl->tr(L"已安装到用户 PATH，可在新开终端直接运行 dsh 命令",
                                 L"Installed in user PATH; run 'dsh' in any new terminal"));
  } else {
    desc = std::wstring(ctrl->tr(L"将 dsh 命令行工具安装到用户 PATH（支持 headless / sdk / acp 与插件打包）",
                                 L"Install the 'dsh' CLI to your user PATH for headless, SDK, ACP, and plugin packaging"));
  }

  const bool can_act = !cli_exe.empty();
  renderCliActionRow(
      ctrl, pal, desc,
      installed ? ctrl->tr(L"从 PATH 移除", L"Uninstall") : ctrl->tr(L"安装到 PATH", L"Install to PATH"),
      can_act,
      [ctrl, cli_exe, bin_dir, installed, installed_st, feedback_st]() mutable {
        if (cli_exe.empty()) return;
        if (installed) {
          const bool ok = updateDirsInUserPath({bin_dir, cli_exe.parent_path()}, false);
          if (ok) {
            std::error_code ec;
            std::filesystem::remove(bin_dir / L"dsh.cmd", ec);
          }
          installed_st.set(isDirInUserPath(cli_exe.parent_path()) || isDirInUserPath(bin_dir));
          feedback_st.set(std::wstring(
              ok ? ctrl->tr(L"已从用户 PATH 移除，重开终端后生效", L"Removed from user PATH (restart terminal)")
                 : ctrl->tr(L"更新用户 PATH 失败", L"Failed to update user PATH")));
        } else {
          const bool wrapped = ensureCliCmdWrapper(cli_exe, bin_dir);
          const bool ok = wrapped && updateDirsInUserPath({bin_dir}, true);
          installed_st.set(isDirInUserPath(cli_exe.parent_path()) || isDirInUserPath(bin_dir));
          feedback_st.set(std::wstring(
              ok ? ctrl->tr(L"已安装到用户 PATH，重开终端即可运行 dsh", L"Installed to user PATH (open a new terminal to use 'dsh')")
                 : ctrl->tr(L"写入用户 PATH 失败", L"Failed to write user PATH")));
        }
      },
      with_divider);
#elif defined(__linux__)
  // Linux 下将内置 dsh_cli 软链安装至 ~/.local/bin/dsh（首次挂载惰性探测，点击操作后按需刷新）
  const auto& cli_exe = el::ui::UseMemo<std::filesystem::path>(0x434C494Cu, []() {
    return locateBundledCliExe();
  });
  const char* home_env = std::getenv("HOME");
  const std::filesystem::path link_path =
      (home_env && home_env[0] != '\0') ? (std::filesystem::path(home_env) / ".local" / "bin" / "dsh")
                                        : std::filesystem::path{};
  const bool local_bin_in_path = el::ui::UseMemo<bool>(0x434C4950u, [&]() {
    return !link_path.empty() && isDirInLinuxPath(link_path.parent_path());
  });
  auto state_st = el::ui::UseStateInit<int>([&]() {
    return probeLinuxCliSymlinkState(link_path, cli_exe);
  });
  auto feedback_st = el::ui::UseState(std::wstring{});
  const int st_val = state_st.get();
  const bool installed = (st_val == 1);
  const bool occupied = (st_val == 2);

  std::wstring desc;
  if (cli_exe.empty()) {
    desc = std::wstring(ctrl->tr(L"未在应用目录检测到 dsh_cli", L"dsh_cli was not found alongside this application"));
  } else if (!feedback_st.get().empty()) {
    desc = feedback_st.get();
  } else if (installed) {
    desc = std::wstring(local_bin_in_path
                            ? ctrl->tr(L"已链接至 ~/.local/bin/dsh，可在终端直接运行 dsh",
                                       L"Linked at ~/.local/bin/dsh; run 'dsh' in your terminal")
                            : ctrl->tr(L"已链接至 ~/.local/bin/dsh（请将 ~/.local/bin 加入 PATH 后运行 dsh）",
                                       L"Linked at ~/.local/bin/dsh (add ~/.local/bin to PATH to run 'dsh')"));
  } else if (occupied) {
    desc = std::wstring(ctrl->tr(L"~/.local/bin/dsh 已被其他文件占用，请手动移除后再安装",
                                 L"~/.local/bin/dsh is occupied by another file; remove it first"));
  } else {
    desc = std::wstring(ctrl->tr(L"在 ~/.local/bin/dsh 创建软链，便捷使用 dsh 命令行工具",
                                 L"Create a symlink at ~/.local/bin/dsh for the 'dsh' CLI"));
  }

  const bool can_act = !cli_exe.empty() && !link_path.empty() && !occupied;
  renderCliActionRow(
      ctrl, pal, desc,
      installed ? ctrl->tr(L"卸载命令", L"Uninstall") : ctrl->tr(L"安装命令", L"Install"),
      can_act,
      [ctrl, cli_exe, link_path, local_bin_in_path, can_act, installed, state_st, feedback_st]() mutable {
        if (!can_act) return;
        std::error_code ec;
        if (installed) {
          std::filesystem::remove(link_path, ec);
          state_st.set(probeLinuxCliSymlinkState(link_path, cli_exe));
          feedback_st.set(std::wstring(
              !ec ? ctrl->tr(L"已移除 ~/.local/bin/dsh 软链", L"Removed ~/.local/bin/dsh symlink")
                  : ctrl->tr(L"移除软链失败", L"Failed to remove symlink")));
        } else {
          const int cur_state = probeLinuxCliSymlinkState(link_path, cli_exe);
          if (cur_state == 2) {
            state_st.set(2);
            feedback_st.set(std::wstring(ctrl->tr(
                L"~/.local/bin/dsh 已被其他文件占用，未执行覆盖",
                L"~/.local/bin/dsh is occupied by another file; not overwritten")));
            return;
          }
          std::filesystem::create_directories(link_path.parent_path(), ec);
          if (cur_state == 3) {
            std::filesystem::remove(link_path, ec);
          }
          std::filesystem::create_symlink(cli_exe, link_path, ec);
          state_st.set(probeLinuxCliSymlinkState(link_path, cli_exe));
          feedback_st.set(std::wstring(
              !ec ? (local_bin_in_path
                         ? ctrl->tr(L"已安装至 ~/.local/bin/dsh", L"Installed at ~/.local/bin/dsh")
                         : ctrl->tr(L"已安装至 ~/.local/bin/dsh（请将 ~/.local/bin 加入 PATH）",
                                    L"Installed at ~/.local/bin/dsh (add ~/.local/bin to PATH)"))
                  : ctrl->tr(L"创建 ~/.local/bin/dsh 软链失败", L"Failed to create symlink at ~/.local/bin/dsh")));
        }
      },
      with_divider);
#else
  (void)ctrl;
  (void)pal;
  (void)with_divider;
#endif
}

}  // namespace dsh::ui
