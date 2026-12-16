#include "ui/widgets/open_in_app.h"

#include "base/utf.h"
#include "el/gfx/image.h"
#include "el/widgets/dropdown.h"
#include "ui/theme/dsh_icons.h"
#include "ui/widgets/view_common.h"

#include <algorithm>
#include <cwctype>
#include <filesystem>
#include <fstream>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shlwapi.h>
#include <shobjidl.h>
#endif

namespace dsh::ui {

namespace {

struct AssociatedApp {
  std::wstring id;            // 唯一标识（规范化后的路径或 handler 名称）
  std::wstring name;          // 展示用友好名称（如 Microsoft Edge）
  std::wstring handler_name;  // IAssocHandler::GetName 返回值（用于按需回查 Invoke）
  std::wstring exe_path;      // 可直接启动的 .exe 路径（回退 ShellExecute）
  bool is_default = false;    // 仅真正匹配系统默认关联时为 true
  int icon_w = 0;
  int icon_h = 0;
  std::vector<uint8_t> icon_rgba;
  std::vector<uint8_t> icon_png;
};

// 绑定到当前窗口 ImageStore 生命周期的局部 GPU 纹理缓存（跨主窗/浮窗互不干扰，卸载自动回收）
struct LocalIconTextureCache {
  el::ImageStore* store = nullptr;
  std::unordered_map<std::wstring, el::ImageHandle> handles;

  ~LocalIconTextureCache() { releaseAll(); }

  void releaseAll() {
    el::ImageStore* cur = el::imagesOrNull();
    if (cur && cur == store) {
      for (auto& [k, h] : handles) {
        if (h.valid()) cur->release(h);
      }
    }
    handles.clear();
    store = nullptr;
  }

  el::ImageRef acquire(const AssociatedApp& app) {
    el::ImageStore* cur = el::imagesOrNull();
    if (!cur) return {};
    if (store != cur) {
      releaseAll();
      store = cur;
    }
    auto it = handles.find(app.id);
    if (it != handles.end() && it->second.valid()) {
      el::ImageRef ref = cur->acquireHandle(it->second);
      if (ref.valid()) return ref;
      it->second = {};
    }
    el::ImageHandle h{};
    if (!app.icon_rgba.empty() && app.icon_w > 0 && app.icon_h > 0) {
      h = cur->createRgba(app.icon_w, app.icon_h, app.icon_w * 4, app.icon_rgba.data());
    } else if (!app.icon_png.empty()) {
      h = cur->create(app.icon_png.data(), app.icon_png.size());
    }
    if (!h.valid()) return {};
    handles[app.id] = h;
    return cur->acquireHandle(h);
  }
};

std::wstring toLowerW(std::wstring_view s) {
  std::wstring out;
  out.reserve(s.size());
  for (wchar_t c : s) out.push_back(static_cast<wchar_t>(std::towlower(c)));
  return out;
}

bool endsWithCiW(std::wstring_view s, std::wstring_view suffix) {
  if (s.size() < suffix.size()) return false;
  const size_t off = s.size() - suffix.size();
  for (size_t i = 0; i < suffix.size(); ++i) {
    if (std::towlower(s[off + i]) != std::towlower(suffix[i])) return false;
  }
  return true;
}

std::wstring resolveAbsoluteLocalPath(const AppController& ctrl, const std::wstring& path) {
  std::filesystem::path target(path);
  if (target.is_relative() && !ctrl.activeWorkspacePath().empty()) {
    target = std::filesystem::path(ctrl.activeWorkspacePath()) / target;
  }
  std::wstring norm = target.wstring();
#ifdef _WIN32
  for (wchar_t& ch : norm) {
    if (ch == L'/') ch = L'\\';
  }
#endif
  return norm;
}

void paintAppIconOrFallback(const std::shared_ptr<LocalIconTextureCache>& tex_cache,
                            const std::shared_ptr<AssociatedApp>& app,
                            el::Canvas& cv,
                            const el::Rect& r,
                            el::Color fallback_color) {
  if (tex_cache && app) {
    const el::ImageRef ref = tex_cache->acquire(*app);
    if (ref.valid()) {
      cv.drawImage(ref, r, {}, 1.f);
      return;
    }
  }
  paintDshIcon(DshIcon::ExternalLink, cv, r, fallback_color);
}

void revealFileInExplorer(const std::shared_ptr<AppController>& ctrl, const std::wstring& full_path) {
  const std::wstring norm = resolveAbsoluteLocalPath(*ctrl, full_path);
#ifdef _WIN32
  const std::wstring args = L"/select,\"" + norm + L"\"";
  ShellExecuteW(nullptr, L"open", L"explorer.exe", args.c_str(), nullptr, SW_SHOWNORMAL);
#else
  ctrl->revealWorkspaceInExplorer(
      utf::wideToUtf8(std::filesystem::path(norm).parent_path().wstring()));
#endif
}

#ifdef _WIN32

// 将 HICON 转换为未预乘 RGBA8888（兼容 32 位真 Alpha 图标与传统 AND 掩码图标）
bool extractHiconToRgba(HICON icon, int& outW, int& outH, std::vector<uint8_t>& outRgba) {
  if (!icon) return false;
  ICONINFO ii{};
  if (!GetIconInfo(icon, &ii)) return false;

  bool ok = false;
  BITMAP bm{};
  if (ii.hbmColor && GetObjectW(ii.hbmColor, sizeof(bm), &bm) && bm.bmWidth > 0 && bm.bmHeight > 0) {
    const int w = bm.bmWidth;
    const int h = bm.bmHeight;
    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = w;
    bi.bmiHeader.biHeight = -h;  // top-down
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;

    std::vector<uint8_t> bgra(static_cast<size_t>(w) * static_cast<size_t>(h) * 4u, 0u);
    HDC hdc = GetDC(nullptr);
    if (hdc && GetDIBits(hdc, ii.hbmColor, 0, static_cast<UINT>(h), bgra.data(), &bi, DIB_RGB_COLORS) > 0) {
      bool hasAlpha = false;
      for (size_t i = 3; i < bgra.size(); i += 4) {
        if (bgra[i] != 0) {
          hasAlpha = true;
          break;
        }
      }
      std::vector<uint8_t> maskBgra;
      if (!hasAlpha && ii.hbmMask) {
        maskBgra.assign(bgra.size(), 0u);
        GetDIBits(hdc, ii.hbmMask, 0, static_cast<UINT>(h), maskBgra.data(), &bi, DIB_RGB_COLORS);
      }
      outRgba.resize(bgra.size());
      for (size_t i = 0; i + 3 < bgra.size(); i += 4) {
        outRgba[i + 0] = bgra[i + 2];
        outRgba[i + 1] = bgra[i + 1];
        outRgba[i + 2] = bgra[i + 0];
        if (hasAlpha) {
          outRgba[i + 3] = bgra[i + 3];
        } else if (!maskBgra.empty()) {
          outRgba[i + 3] = (maskBgra[i + 0] == 0 && maskBgra[i + 1] == 0 && maskBgra[i + 2] == 0) ? 255u : 0u;
        } else {
          outRgba[i + 3] = 255u;
        }
      }
      outW = w;
      outH = h;
      ok = true;
    }
    if (hdc) ReleaseDC(nullptr, hdc);
  }

  if (ii.hbmColor) DeleteObject(ii.hbmColor);
  if (ii.hbmMask) DeleteObject(ii.hbmMask);
  return ok;
}

bool loadAppIconFromLocation(const std::wstring& icon_loc, int icon_index, AssociatedApp& app) {
  if (icon_loc.empty()) return false;

  // UWP / MSIX 应用图标通常返回 @{Package?ms-resource://...} 间接字符串，需先解析为实际文件路径
  std::wstring resolved = icon_loc;
  if (resolved.size() >= 2 && resolved[0] == L'@' && resolved[1] == L'{') {
    wchar_t buf[1024]{};
    if (SUCCEEDED(SHLoadIndirectString(resolved.c_str(), buf, static_cast<UINT>(std::size(buf)), nullptr))) {
      resolved = buf;
    } else {
      return false;
    }
  }

  if (endsWithCiW(resolved, L".png")) {
    std::ifstream in(std::filesystem::path(resolved), std::ios::binary);
    if (in) {
      in.seekg(0, std::ios::end);
      const auto sz = in.tellg();
      if (sz > 0 && sz < 4 * 1024 * 1024) {
        in.seekg(0, std::ios::beg);
        app.icon_png.resize(static_cast<size_t>(sz));
        in.read(reinterpret_cast<char*>(app.icon_png.data()), sz);
        return !app.icon_png.empty();
      }
    }
  }

  HICON hIcon = nullptr;
  if (SUCCEEDED(SHDefExtractIconW(resolved.c_str(), icon_index, 0, &hIcon, nullptr, 32)) && hIcon) {
    const bool ok = extractHiconToRgba(hIcon, app.icon_w, app.icon_h, app.icon_rgba);
    DestroyIcon(hIcon);
    if (ok) return true;
  }

  SHFILEINFOW sfi{};
  if (SHGetFileInfoW(resolved.c_str(), FILE_ATTRIBUTE_NORMAL, &sfi, sizeof(sfi),
                     SHGFI_ICON | SHGFI_LARGEICON) &&
      sfi.hIcon) {
    const bool ok = extractHiconToRgba(sfi.hIcon, app.icon_w, app.icon_h, app.icon_rgba);
    DestroyIcon(sfi.hIcon);
    if (ok) return true;
  }
  return false;
}

std::wstring queryAssocString(ASSOCSTR str, const std::wstring& ext) {
  DWORD len = 0;
  HRESULT hr = AssocQueryStringW(ASSOCF_NONE, str, ext.c_str(), L"open", nullptr, &len);
  if (hr != S_FALSE || len <= 1 || len > 2048) return {};
  std::wstring buf(len, L'\0');
  hr = AssocQueryStringW(ASSOCF_NONE, str, ext.c_str(), L"open", buf.data(), &len);
  if (FAILED(hr) || len == 0) return {};
  while (!buf.empty() && buf.back() == L'\0') buf.pop_back();
  return buf;
}

std::vector<std::shared_ptr<AssociatedApp>> queryWindowsAppsForExtension(const std::wstring& ext) {
  std::vector<std::shared_ptr<AssociatedApp>> apps;
  if (ext.empty() || ext[0] != L'.') return apps;

  const std::wstring def_exe = queryAssocString(ASSOCSTR_EXECUTABLE, ext);
  const std::wstring def_friendly = queryAssocString(ASSOCSTR_FRIENDLYAPPNAME, ext);
  const std::wstring def_exe_lo = toLowerW(def_exe);
  const std::wstring def_name_lo = toLowerW(def_friendly);

  std::unordered_set<std::wstring> seen;

  IEnumAssocHandlers* enumerator = nullptr;
  if (SUCCEEDED(SHAssocEnumHandlers(ext.c_str(), ASSOC_FILTER_RECOMMENDED, &enumerator)) && enumerator) {
    IAssocHandler* handler = nullptr;
    ULONG fetched = 0;
    while (apps.size() < 8 && enumerator->Next(1, &handler, &fetched) == S_OK && fetched == 1 && handler) {
      LPWSTR ui_name = nullptr;
      LPWSTR full_name = nullptr;
      LPWSTR icon_loc = nullptr;
      int icon_idx = 0;
      handler->GetUIName(&ui_name);
      handler->GetName(&full_name);
      handler->GetIconLocation(&icon_loc, &icon_idx);

      std::wstring name_s = ui_name ? ui_name : L"";
      std::wstring hname_s = full_name ? full_name : L"";
      std::wstring iloc_s = icon_loc ? icon_loc : L"";

      if (ui_name) CoTaskMemFree(ui_name);
      if (full_name) CoTaskMemFree(full_name);
      if (icon_loc) CoTaskMemFree(icon_loc);
      handler->Release();

      if (name_s.empty() && hname_s.empty()) continue;
      if (name_s.empty()) name_s = std::filesystem::path(hname_s).stem().wstring();
      const std::wstring dedup_key = toLowerW(name_s);
      if (!seen.insert(dedup_key).second) continue;

      auto app = std::make_shared<AssociatedApp>();
      app->id = !hname_s.empty() ? toLowerW(hname_s) : dedup_key;
      app->name = name_s;
      app->handler_name = hname_s;
      if (endsWithCiW(hname_s, L".exe")) app->exe_path = hname_s;

      const std::wstring hname_lo = toLowerW(hname_s);
      if ((!def_exe_lo.empty() && hname_lo == def_exe_lo) ||
          (!def_name_lo.empty() && dedup_key == def_name_lo)) {
        app->is_default = true;
      }

      if (!loadAppIconFromLocation(iloc_s, icon_idx, *app) && !app->exe_path.empty()) {
        loadAppIconFromLocation(app->exe_path, 0, *app);
      }
      apps.push_back(std::move(app));
    }
    enumerator->Release();
  }

  // 若系统默认关联应用未出现在推荐列表里（或存在默认关联），优先补齐并置顶；无默认关联时不伪造默认标记
  auto def_it = std::find_if(apps.begin(), apps.end(), [](const auto& a) { return a->is_default; });
  if (def_it != apps.end()) {
    if (def_it != apps.begin()) std::rotate(apps.begin(), def_it, def_it + 1);
  } else if (!def_exe.empty()) {
    auto app = std::make_shared<AssociatedApp>();
    app->id = def_exe_lo;
    app->name = !def_friendly.empty() ? def_friendly : std::filesystem::path(def_exe).stem().wstring();
    app->handler_name = def_exe;
    app->exe_path = def_exe;
    app->is_default = true;
    loadAppIconFromLocation(def_exe, 0, *app);
    apps.insert(apps.begin(), std::move(app));
  }

  return apps;
}

void launchFileWithApp(const std::shared_ptr<AppController>& ctrl,
                       const std::wstring& full_path,
                       const std::shared_ptr<AssociatedApp>& app) {
  const std::wstring norm = resolveAbsoluteLocalPath(*ctrl, full_path);
  if (!app || app->is_default) {
    ctrl->openExternalPath(norm);
    return;
  }

  // 优先走 Windows Shell IAssocHandler::Invoke（完整保留命令行开关模板并兼容 UWP/Store 应用）
  const std::wstring ext = toLowerW(std::filesystem::path(norm).extension().wstring());
  const std::wstring target_hname = toLowerW(app->handler_name);
  bool invoked = false;
  if (!ext.empty() && !target_hname.empty()) {
    IShellItem* item = nullptr;
    IDataObject* data_obj = nullptr;
    IEnumAssocHandlers* enumerator = nullptr;
    if (SUCCEEDED(SHCreateItemFromParsingName(norm.c_str(), nullptr, IID_PPV_ARGS(&item))) && item) {
      if (SUCCEEDED(item->BindToHandler(nullptr, BHID_DataObject, IID_PPV_ARGS(&data_obj))) && data_obj) {
        if (SUCCEEDED(SHAssocEnumHandlers(ext.c_str(), ASSOC_FILTER_RECOMMENDED, &enumerator)) && enumerator) {
          IAssocHandler* handler = nullptr;
          ULONG fetched = 0;
          while (enumerator->Next(1, &handler, &fetched) == S_OK && fetched == 1 && handler) {
            LPWSTR hname = nullptr;
            handler->GetName(&hname);
            const bool matched = hname && toLowerW(hname) == target_hname;
            if (hname) CoTaskMemFree(hname);
            if (matched) {
              invoked = SUCCEEDED(handler->Invoke(data_obj));
              handler->Release();
              break;
            }
            handler->Release();
          }
          enumerator->Release();
        }
        data_obj->Release();
      }
      item->Release();
    }
  }
  if (invoked) return;

  if (!app->exe_path.empty()) {
    const std::wstring quoted = L"\"" + norm + L"\"";
    ShellExecuteW(nullptr, L"open", app->exe_path.c_str(), quoted.c_str(), nullptr, SW_SHOWNORMAL);
    return;
  }
  ctrl->openExternalPath(norm);
}

#endif

const std::vector<std::shared_ptr<AssociatedApp>>& cachedAppsForPath(const std::wstring& full_path) {
  static std::unordered_map<std::wstring, std::vector<std::shared_ptr<AssociatedApp>>> sCache;
  static const std::vector<std::shared_ptr<AssociatedApp>> sEmpty;
#ifdef _WIN32
  const std::wstring ext = toLowerW(std::filesystem::path(full_path).extension().wstring());
  if (ext.empty()) return sEmpty;
  auto it = sCache.find(ext);
  if (it != sCache.end()) return it->second;
  auto [ins, _] = sCache.emplace(ext, queryWindowsAppsForExtension(ext));
  return ins->second;
#else
  (void)full_path;
  (void)sCache;
  return sEmpty;
#endif
}

}  // namespace

void renderOpenFileTargetButton(const std::shared_ptr<AppController>& ctrl,
                                const DshPalette& pal,
                                const std::wstring& full_path,
                                bool prominent) {
  if (!ctrl || full_path.empty()) return;
#ifdef _WIN32
  if (full_path.front() == L'/') return;
#endif

  auto tex_cache = el::ui::UseMemo<std::shared_ptr<LocalIconTextureCache>>(
      1u, []() { return std::make_shared<LocalIconTextureCache>(); });
  el::ui::UseEffectCleanup(0u, [tex_cache]() {
    return [tex_cache]() { tex_cache->releaseAll(); };
  });
  auto primary_armed = el::ui::UseMemo<std::shared_ptr<bool>>(2u, []() { return std::make_shared<bool>(false); });

  const auto& apps = cachedAppsForPath(full_path);
  const std::shared_ptr<AssociatedApp> preferred = apps.empty() ? nullptr : apps.front();
  // 对齐原版 OpenTargetButton：无可用关联应用时将「显示文件位置」提升为主按钮并隐藏下拉箭头
  const bool reveal_primary = !preferred;
  const bool has_menu = !reveal_primary;

  const std::wstring reveal_label(ctrl->tr(L"显示文件位置", L"Show file location"));
  const std::wstring primary_tip =
      preferred
          ? (ctrl->isEnglish() ? (L"Open in " + preferred->name) : (L"用 " + preferred->name + L" 打开"))
          : reveal_label;
  const std::wstring prominent_label =
      preferred ? std::wstring(ctrl->tr(L"打开", L"Open")) : reveal_label;

  // 构建下拉菜单项（所有推荐应用 + 分隔线 + 显示文件位置）
  auto menu_items = std::make_shared<std::vector<el::ui::DropdownItem>>();
  auto item_apps = std::make_shared<std::unordered_map<std::wstring, std::shared_ptr<AssociatedApp>>>();
  if (has_menu) {
    for (size_t i = 0; i < apps.size(); ++i) {
      const auto& app = apps[i];
      const std::wstring key = L"app:" + std::to_wstring(i);
      const std::wstring label =
          app->is_default ? (ctrl->isEnglish() ? (app->name + L" (Default)") : (app->name + L"（默认）")) : app->name;
      menu_items->push_back(el::ui::DropdownItem{ .key = key, .label = label });
      item_apps->emplace(key, app);
    }
    menu_items->push_back(el::ui::DropdownItem{
        .key = L"reveal",
        .label = reveal_label,
        .divided = !apps.empty(),
    });
  }

  const el::Color border_col = prominent ? pal.border_hairline : pal.border_l4;
  const el::Color hover_bg = pal.bg_hover;
  const float btn_h = prominent ? 36.f : 24.f;
  const float btn_r = prominent ? 12.f : 6.f;
  const float icon_sz = prominent ? 18.f : 13.f;
  const float chev_sz = prominent ? 14.f : 10.f;

  // 外框：紧凑态 24px (r=6, border-l4) / 空态突出态 36px (r=12, border-l2)
  el::ui::Row(
      el::Mod()
          .fixedHeight(btn_h)
          .radius(btn_r)
          .border(border_col, 0.5f)
          .clipContent()
          .alignItems(el::Align::Stretch),
      [&]() {
        // 左侧主按钮：首选应用真实图标（或无关联应用时为显示文件位置图标）
        renderDshTooltip(
            primary_tip, el::Placement::BelowEnd,
            [&]() {
              el::Modifier primary_mod = prominent
                                             ? el::Mod()
                                                   .minSize(36.f, btn_h)
                                                   .padding(14.f, 6.f)
                                                   .gapSize(6.f)
                                                   .alignItems(el::Align::Center)
                                                   .justifyContent(el::Justify::Center)
                                                   .cursorShape(el::CursorShape::Hand)
                                             : el::Mod()
                                                   .minSize(24.f, btn_h)
                                                   .padding(5.f, 0.f)
                                                   .alignItems(el::Align::Center)
                                                   .justifyContent(el::Justify::Center)
                                                   .cursorShape(el::CursorShape::Hand);
              renderHoverSurface(
                  el::LayoutKind::Row, std::move(primary_mod),
                  el::Color(0u), hover_bg, 0.f, el::Color(0u), 0.f,
                  [ctrl, p = full_path, preferred, reveal_primary, primary_armed](el::Event& ev) {
                    if (ev.type == el::EventType::PointerDown && ev.button == 0) {
                      *primary_armed = true;
                      ev.stop();
                      return true;
                    }
                    if (ev.type == el::EventType::PointerLeave) {
                      *primary_armed = false;
                      return false;
                    }
                    if (ev.type == el::EventType::PointerUp && ev.button == 0 && *primary_armed) {
                      *primary_armed = false;
                      if (ev.insideBounds()) {
                        if (reveal_primary) {
                          revealFileInExplorer(ctrl, p);
                        } else {
#ifdef _WIN32
                          launchFileWithApp(ctrl, p, preferred);
#else
                          ctrl->openExternalPath(resolveAbsoluteLocalPath(*ctrl, p));
#endif
                        }
                      }
                      ev.stop();
                      return true;
                    }
                    return false;
                  },
                  [&]() {
                    if (reveal_primary) {
                      renderDshIcon(DshIcon::FolderOpen, icon_sz, pal.text_primary);
                    } else {
                      el::ui::PaintBoxProps pb;
                      pb.paint = [tex_cache, preferred, fallback = pal.text_secondary](el::Canvas& cv, const el::Rect& r) {
                        paintAppIconOrFallback(tex_cache, preferred, cv, r, fallback);
                      };
                      el::ui::PaintBox(pb, el::Mod().fixedWidth(icon_sz).fixedHeight(icon_sz));
                    }
                    if (prominent) {
                      el::FontSpec fs = el::Tok::font(el::Tk::kFontBase);
                      fs.size = 14.f;
                      fs.weight = 400;
                      el::ui::TextProps tp{ prominent_label, el::Tk::kFontBase, el::Tk::kColorTextPrimary };
                      tp.fontSpec = &fs;
                      tp.wrap = false;
                      tp.maxLines = 1;
                      el::ui::Text(tp);
                    }
                  });
            },
            {}, 500);

        if (!has_menu) return;

        // 中间 0.5px 竖线分隔
        el::ui::Box(el::Mod().fixedWidth(0.5f).fillMaxHeight().background(border_col));

        // 右侧下拉箭头按钮：展开应用选择与「显示文件位置」菜单
        el::ui::DropdownProps dp;
        dp.items = menu_items.get();
        dp.placement = el::Placement::BelowEnd;
        dp.dense = true;
        dp.minWidth = 188.f;
        dp.itemSlot = [pal, tex_cache, item_apps](const el::ui::DropdownItem& item) {
          el::ui::Row(
              el::Mod()
                  .fillMaxWidth()
                  .padding(8.f, 0.f)
                  .gapSize(8.f)
                  .alignItems(el::Align::Center),
              [&]() {
                if (item.key == L"reveal") {
                  renderDshIcon(DshIcon::FolderOpen, 14.f, pal.text_secondary);
                } else {
                  auto it = item_apps->find(item.key);
                  auto app = (it != item_apps->end()) ? it->second : nullptr;
                  el::ui::PaintBoxProps pb;
                  pb.paint = [tex_cache, app, fallback = pal.text_secondary](el::Canvas& cv, const el::Rect& r) {
                    paintAppIconOrFallback(tex_cache, app, cv, r, fallback);
                  };
                  el::ui::PaintBox(pb, el::Mod().fixedWidth(14.f).fixedHeight(14.f));
                }
                el::FontSpec fs = el::Tok::font(el::Tk::kFontBase);
                fs.size = 12.5f;
                fs.weight = 400;
                el::ui::TextProps tp{ item.label, el::Tk::kFontBase, el::Tk::kColorTextPrimary };
                tp.fontSpec = &fs;
                tp.maxLines = 1;
                tp.ellipsis = true;
                tp.wrap = false;
                el::ui::Text(tp, el::Mod().growWeight(1.f));
              });
        };
        dp.onCommand = [ctrl, p = full_path, item_apps, menu_items](std::wstring cmd) {
          if (cmd == L"reveal") {
            revealFileInExplorer(ctrl, p);
            return;
          }
          auto it = item_apps->find(cmd);
          if (it != item_apps->end() && it->second) {
#ifdef _WIN32
            launchFileWithApp(ctrl, p, it->second);
#else
            ctrl->openExternalPath(resolveAbsoluteLocalPath(*ctrl, p));
#endif
          } else {
            ctrl->openExternalPath(resolveAbsoluteLocalPath(*ctrl, p));
          }
        };
        el::ui::Dropdown(dp, [&]() {
          el::Modifier chev_mod = prominent
                                      ? el::Mod()
                                            .fixedHeight(btn_h)
                                            .padding(10.f, 6.f)
                                            .alignItems(el::Align::Center)
                                            .justifyContent(el::Justify::Center)
                                            .cursorShape(el::CursorShape::Hand)
                                      : el::Mod()
                                            .fixedWidth(22.f)
                                            .fixedHeight(btn_h)
                                            .alignItems(el::Align::Center)
                                            .justifyContent(el::Justify::Center)
                                            .cursorShape(el::CursorShape::Hand);
          renderHoverSurface(
              el::LayoutKind::Row, std::move(chev_mod),
              el::Color(0u), hover_bg, 0.f, el::Color(0u), 0.f, {},
              [&]() { renderDshIcon(DshIcon::ChevronDown, chev_sz, pal.text_secondary); });
        });
      });
}

}  // namespace dsh::ui
