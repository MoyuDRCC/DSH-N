#include "fatal_recovery.h"

#include "base/log.h"
#include "base/utf.h"
#include "compat/paths.h"
#include "el/ui.h"
#include "ui/theme/dsh_theme.h"
#include "ui/views/shell/crash_recovery_view.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string_view>
#include <system_error>
#include <vector>

#include <nlohmann/json.hpp>

#if defined(_WIN32)
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
#  include <shellapi.h>
#  pragma comment(lib, "shell32.lib")
#endif

namespace dsh::app {

namespace {

// 原版 apps/desktop/src/locale.ts 中恢复对话框使用的全部文案（8 语种，顺序与 RecoveryText 一致）。
enum class RecoveryText : int {
  StartupFailed, FatalSummary, StartupAddressInUse, DiagnosticTruncated, ReportWrittenTo,
  GetDiagnosticReport, ReportPending, ReportUnavailable, ReportShareHint, ReportRevealFailed,
  StartupReinstallAdvice, ExitApplication, RestartApplication, RecoveryOperationFailed,
  DisableThirdPartyPlugins, Count,
};

struct RecoveryLocale {
  const char* id;
  std::array<const wchar_t*, static_cast<size_t>(RecoveryText::Count)> text;
};

const std::array<RecoveryLocale, 8>& recoveryLocales() {
  static const std::array<RecoveryLocale, 8> kLocales = {
  {
    {"en", {L"DeepSeek Harness is unavailable", L"The application could not start or stopped unexpectedly.", L"Another DSH instance (such as dsh web or the desktop app) is running. They cannot start at the same time. Quit the other running DSH instance, then restart.", L"… Error details shortened.", L"Diagnostic report: {path}", L"Get diagnostic report", L"The diagnostic report is still being saved. Choose Get diagnostic report to check again.", L"The diagnostic report could not be saved. You can provide a screenshot of this dialog when requesting support.", L"The report location has been opened. Attach the selected file to your support ticket.", L"The report location could not be opened. Use the path below to find the file.", L"If application files are missing or damaged, close the application and reinstall it. Your tasks are stored separately.", L"Exit", L"Restart", L"The recovery operation failed", L"Disable third-party plugins, back up profile patch, and restart"}},
    {"zh-CN", {L"DeepSeek Harness 无法使用", L"应用无法启动或已意外停止。", L"有其他正在运行的 DSH（如其他 dsh web、桌面端），无法同时启动，请退出其他正在运行的 DSH 后重启。", L"… 错误详情已截短。", L"诊断报告：{path}", L"获取诊断报告", L"诊断报告仍在保存，可点击“获取诊断报告”再次检查。", L"诊断报告未能保存，反馈问题时可提供此窗口的截图。", L"已打开报告位置，请将选中的文件附在支持工单中。", L"无法打开报告位置，请通过下方路径查找文件。", L"如果应用文件缺失或损坏，请关闭应用并重新安装。任务数据存储在独立位置。", L"退出", L"重启", L"恢复操作失败", L"禁用第三方插件、备份 profile patch 并重启"}},
    {"ja", {L"DeepSeek Harness を利用できません", L"アプリケーションを起動できなかったか、予期せず停止しました。", L"別の DSH インスタンス (dsh web やデスクトップアプリなど) が実行中です。同時に起動することはできません。実行中の他の DSH インスタンスを終了してから再起動してください。", L"… エラー詳細は省略されています。", L"診断レポート: {path}", L"診断レポートを取得", L"診断レポートを保存中です。「診断レポートを取得」を選択して再度確認してください。", L"診断レポートを保存できませんでした。サポートへのお問い合わせ時に、このダイアログのスクリーンショットを提供できます。", L"レポートの保存場所を開きました。選択されたファイルをサポートチケットに添付してください。", L"レポートの保存場所を開けませんでした。以下のパスからファイルを探してください。", L"アプリケーションファイルが見つからないか破損している場合は、アプリケーションを閉じて再インストールしてください。タスクは別途保存されています。", L"終了", L"再起動", L"復旧操作に失敗しました", L"サードパーティのプラグインを無効化し、プロファイルパッチをバックアップして再起動"}},
    {"es", {L"DeepSeek Harness no está disponible", L"La aplicación no pudo iniciarse o se detuvo inesperadamente.", L"Se está ejecutando otra instancia de DSH (como la web de dsh o la aplicación de escritorio). No pueden empezar al mismo tiempo. Salga de la otra instancia DSH en ejecución y luego reinicie.", L"… Detalles del error acortados.", L"Informe de diagnóstico: {path}", L"Obtener informe de diagnóstico", L"El informe de diagnóstico se está guardando. Seleccione Obtener informe de diagnóstico para volver a comprobarlo.", L"No se pudo guardar el informe de diagnóstico. Puede proporcionar una captura de pantalla de este diálogo al solicitar asistencia.", L"Se ha abierto la ubicación del informe. Adjunte el archivo seleccionado a su solicitud de asistencia.", L"No se pudo abrir la ubicación del informe. Use la ruta que aparece a continuación para encontrar el archivo.", L"Si faltan archivos de la aplicación o están dañados, ciérrela y vuelva a instalarla. Sus tareas se almacenan por separado.", L"Salir", L"Reiniciar", L"La operación de recuperación falló", L"Deshabilite los complementos de terceros, haga una copia de seguridad del parche del perfil y reinicie"}},
    {"fr", {L"DeepSeek Harness n'est pas disponible", L"L'application n'a pas pu démarrer ou s'est arrêtée de manière inattendue.", L"Une autre instance DSH (telle que le Web dsh ou l'application de bureau) est en cours d'exécution. Ils ne peuvent pas démarrer en même temps. Quittez l'autre instance DSH en cours d'exécution, puis redémarrez.", L"… Détails de l’erreur raccourcis.", L"Rapport de diagnostic : {path}", L"Obtenir le rapport de diagnostic", L"Le rapport de diagnostic est en cours d’enregistrement. Sélectionnez Obtenir le rapport de diagnostic pour vérifier à nouveau.", L"Le rapport de diagnostic n’a pas pu être enregistré. Vous pouvez fournir une capture d’écran de cette boîte de dialogue lorsque vous contactez l’assistance.", L"L’emplacement du rapport a été ouvert. Joignez le fichier sélectionné à votre demande d’assistance.", L"L’emplacement du rapport n’a pas pu être ouvert. Utilisez le chemin ci-dessous pour trouver le fichier.", L"Si les fichiers de l'application sont manquants ou endommagés, fermez l'application et réinstallez-la. Vos tâches sont stockées séparément.", L"Quitter", L"Redémarrer", L"L'opération de récupération a échoué", L"Désactivez les plugins tiers, sauvegardez le correctif de profil et redémarrez"}},
    {"de", {L"DeepSeek Harness ist nicht verfügbar", L"Die Anwendung konnte nicht gestartet werden oder wurde unerwartet gestoppt.", L"Eine andere DSH-Instanz (z. B. dsh Web oder die Desktop-App) wird ausgeführt. Sie können nicht gleichzeitig starten. Beenden Sie die andere laufende DSH-Instanz und starten Sie sie neu.", L"… Fehlerdetails gekürzt.", L"Diagnosebericht: {path}", L"Diagnosebericht abrufen", L"Der Diagnosebericht wird noch gespeichert. Wählen Sie „Diagnosebericht abrufen“, um ihn erneut zu prüfen.", L"Der Diagnosebericht konnte nicht gespeichert werden. Sie können bei einer Supportanfrage einen Screenshot dieses Dialogs bereitstellen.", L"Der Speicherort des Berichts wurde geöffnet. Fügen Sie die ausgewählte Datei Ihrer Supportanfrage bei.", L"Der Speicherort des Berichts konnte nicht geöffnet werden. Verwenden Sie den folgenden Pfad, um die Datei zu finden.", L"Wenn Anwendungsdateien fehlen oder beschädigt sind, schließen Sie die Anwendung und installieren Sie sie erneut. Ihre Aufgaben werden separat gespeichert.", L"Beenden", L"Neustart", L"Der Wiederherstellungsvorgang ist fehlgeschlagen", L"Deaktivieren Sie Plugins von Drittanbietern, sichern Sie den Profil-Patch und starten Sie neu"}},
    {"ru", {L"DeepSeek Harness недоступен.", L"Приложение не могло запуститься или неожиданно остановилось.", L"Другой экземпляр DSH (например, веб-приложение dsh или настольное приложение) запущен. Они не могут начаться одновременно. Закройте другой работающий экземпляр DSH, а затем перезапустите.", L"… Подробности об ошибках сокращены.", L"Диагностический отчет: {path}", L"Получить диагностический отчет", L"Диагностический отчет еще сохраняется. Выберите «Получить диагностический отчет», чтобы проверить еще раз.", L"Не удалось сохранить диагностический отчет. При обращении в службу поддержки можно приложить снимок экрана этого диалогового окна.", L"Открыта папка с отчетом. Прикрепите выбранный файл к обращению в службу поддержки.", L"Не удалось открыть папку с отчетом. Найдите файл по указанному ниже пути.", L"Если файлы приложения отсутствуют или повреждены, закройте приложение и переустановите его. Ваши задачи хранятся отдельно.", L"Выход", L"Перезапустить", L"Операция восстановления не удалась", L"Отключите сторонние плагины, создайте резервную копию патча профиля и перезапустите."}},
    {"pt", {L"DeepSeek Harness não está disponível", L"O aplicativo não pôde ser iniciado ou parou inesperadamente.", L"Outra instância DSH (como dsh web ou aplicativo de desktop) está em execução. Eles não podem começar ao mesmo tempo. Saia da outra instância DSH em execução e reinicie.", L"… Detalhes do erro reduzidos.", L"Relatório de diagnóstico: {path}", L"Obter relatório de diagnóstico", L"O relatório de diagnóstico ainda está sendo salvo. Selecione Obter relatório de diagnóstico para verificar novamente.", L"Não foi possível salvar o relatório de diagnóstico. Você pode fornecer uma captura de tela desta caixa de diálogo ao solicitar suporte.", L"O local do relatório foi aberto. Anexe o arquivo selecionado à sua solicitação de suporte.", L"Não foi possível abrir o local do relatório. Use o caminho abaixo para encontrar o arquivo.", L"Se os arquivos do aplicativo estiverem ausentes ou danificados, feche o aplicativo e reinstale-o. Suas tarefas são armazenadas separadamente.", L"Sair", L"Reiniciar", L"A operação de recuperação falhou", L"Desative plug-ins de terceiros, faça backup do patch do perfil e reinicie"}},
  }
  };
  return kLocales;
}

std::string lowerAscii(std::string_view raw) {
  std::string out(raw);
  for (char& ch : out) {
    if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch - 'A' + 'a');
  }
  return out;
}

std::string localePrimary(std::string_view raw) {
  const std::string lowered = lowerAscii(raw);
  const size_t cut = lowered.find_first_of("-_");
  return lowered.substr(0, cut == std::string::npos ? lowered.size() : cut);
}

int localeIndexForPrimary(std::string_view primary) {
  static constexpr const char* kPrimaries[] = {"en", "zh", "ja", "es", "fr", "de", "ru", "pt"};
  for (int i = 0; i < 8; ++i) {
    if (primary == kPrimaries[i]) return i;
  }
  return -1;
}

// 原版 resolveDesktopLocale：界面语言无效时回退系统语言，最后回退英文。
int resolveLocaleIndex(std::string_view preference) {
  if (const int idx = localeIndexForPrimary(localePrimary(preference)); idx >= 0) return idx;
#if defined(_WIN32)
  wchar_t name[LOCALE_NAME_MAX_LENGTH]{};
  if (GetUserDefaultLocaleName(name, LOCALE_NAME_MAX_LENGTH) > 0) {
    if (const int idx = localeIndexForPrimary(localePrimary(dsh::utf::wideToUtf8(name))); idx >= 0) return idx;
  }
#else
  for (const char* var : {"LC_ALL", "LC_MESSAGES", "LANG"}) {
    if (const char* value = std::getenv(var); value && *value) {
      if (const int idx = localeIndexForPrimary(localePrimary(value)); idx >= 0) return idx;
    }
  }
#endif
  return 0;
}

std::wstring textOf(int locale_index, RecoveryText text) {
  return recoveryLocales()[static_cast<size_t>(locale_index)].text[static_cast<size_t>(text)];
}

std::wstring replaceAll(std::wstring text, std::wstring_view from, std::wstring_view to) {
  size_t pos = 0;
  while ((pos = text.find(from, pos)) != std::wstring::npos) {
    text.replace(pos, from.size(), to.data(), to.size());
    pos += to.size();
  }
  return text;
}

struct ReportState {
  enum class Kind { Pending, Failed, Ready };
  Kind kind = Kind::Pending;
  std::wstring path;
};

std::wstring reportLine(int locale_index, const ReportState& state) {
  switch (state.kind) {
    case ReportState::Kind::Ready:
      return L"\n" + replaceAll(textOf(locale_index, RecoveryText::ReportWrittenTo), L"{path}", state.path);
    case ReportState::Kind::Failed:
      return L"\n" + textOf(locale_index, RecoveryText::ReportUnavailable);
    default:
      return L"\n" + textOf(locale_index, RecoveryText::ReportPending);
  }
}

std::vector<std::wstring_view> splitDetailLines(std::wstring_view detail) {
  std::vector<std::wstring_view> lines;
  size_t start = 0;
  for (size_t i = 0; i < detail.size(); ++i) {
    const wchar_t ch = detail[i];
    if (ch == L'\r') {
      lines.push_back(detail.substr(start, i - start));
      if (i + 1 < detail.size() && detail[i + 1] == L'\n') ++i;
      start = i + 1;
    } else if (ch == L'\n' || ch == 0x2028 || ch == 0x2029) {
      lines.push_back(detail.substr(start, i - start));
      start = i + 1;
    }
  }
  lines.push_back(detail.substr(start));
  return lines;
}

// 原版 dialogDetail：只显示错误末尾 8 行，连同报告状态、建议与截断提示共占 1200 个 UTF-16 单元。
std::wstring dialogDetail(std::wstring_view error, int locale_index, const ReportState& state) {
  const std::wstring advice = L"\n\n" + textOf(locale_index, RecoveryText::StartupReinstallAdvice);
  const std::wstring report = reportLine(locale_index, state);
  const std::wstring truncated = textOf(locale_index, RecoveryText::DiagnosticTruncated);
  const std::vector<std::wstring_view> lines = splitDetailLines(error);
  const size_t first = lines.size() > 8 ? lines.size() - 8 : 0;
  std::wstring tail;
  for (size_t i = first; i < lines.size(); ++i) {
    if (i != first) tail.push_back(L'\n');
    tail += lines[i];
  }
  const long long raw_budget = 1200 - static_cast<long long>(advice.size()) -
                              static_cast<long long>(report.size()) -
                              static_cast<long long>(truncated.size()) - 1;
  // 复刻 JS `tail.slice(-budget)`：budget<0 时从开头裁掉 |budget| 个单元（不是 clamp 成空串），
  // budget==0 时 slice(0) 返回整段 tail。
  const long long slice_start = -raw_budget;
  std::wstring shortened;
  if (slice_start < 0) {
    const size_t from_end = static_cast<size_t>(-slice_start);
    shortened = from_end >= tail.size() ? tail : tail.substr(tail.size() - from_end);
  } else {
    const size_t from_start = static_cast<size_t>(slice_start);
    shortened = from_start >= tail.size() ? std::wstring{} : tail.substr(from_start);
  }
  if (!shortened.empty() && shortened.front() >= 0xDC00 && shortened.front() <= 0xDFFF) {
    shortened.erase(shortened.begin());  // 切掉半个代理对的开头，保持 UTF-16 合法
  }
  const bool whole = std::wstring_view(shortened) == error;
  std::wstring displayed = whole ? std::wstring(error) : truncated + L"\n" + shortened;
  return displayed + report + advice;
}

bool isWordChar(wchar_t ch) {
  return (ch >= L'0' && ch <= L'9') || (ch >= L'A' && ch <= L'Z') || (ch >= L'a' && ch <= L'z') || ch == L'_';
}

// 原版 /\blisten EADDRINUSE\b/u：仅监听端口冲突走“退出其他 DSH 实例”的专用文案。
bool detailAddressInUse(std::wstring_view detail) {
  constexpr std::wstring_view kNeedle = L"listen EADDRINUSE";
  size_t pos = detail.find(kNeedle);
  while (pos != std::wstring_view::npos) {
    const bool left_ok = pos == 0 || !isWordChar(detail[pos - 1]);
    const size_t end = pos + kNeedle.size();
    const bool right_ok = end >= detail.size() || !isWordChar(detail[end]);
    if (left_ok && right_ok) return true;
    pos = detail.find(kNeedle, pos + 1);
  }
  return false;
}

const char* hostPlatform() {
#if defined(_WIN32)
  return "win32";
#elif defined(__linux__)
  return "linux";
#else
  return "unknown";
#endif
}

const char* hostArch() {
#if defined(_M_ARM64) || defined(__aarch64__)
  return "arm64";
#elif defined(_M_X64) || defined(__x86_64__)
  return "x64";
#else
  return "x86";
#endif
}

// ---- 文件读取 / 原子写入（恢复动作不经过任何插件或配置加载） ----

std::string readFileText(const std::filesystem::path& path) {
  std::ifstream in(dsh::compat::toNativeLongPath(path), std::ios::binary);
  if (!in.is_open()) throw std::runtime_error("cannot read " + dsh::utf::wideToUtf8(path.wstring()));
  std::ostringstream buffer;
  buffer << in.rdbuf();
  return buffer.str();
}

void writeFileAtomic(const std::filesystem::path& path, const std::string& content) {
  const std::filesystem::path target = dsh::compat::toNativeLongPath(path);
  const std::filesystem::path temp = dsh::compat::toNativeLongPath(
      path.wstring() + L".tmp-" + std::to_wstring(static_cast<unsigned long long>(nowUnixMs())));
  {
    std::ofstream out(temp, std::ios::binary | std::ios::trunc);
    if (!out.is_open()) throw std::runtime_error("cannot write " + dsh::utf::wideToUtf8(path.wstring()));
    out.write(content.data(), static_cast<std::streamsize>(content.size()));
    out.close();
    if (!out) throw std::runtime_error("cannot write " + dsh::utf::wideToUtf8(path.wstring()));
  }
#if defined(_WIN32)
  if (!MoveFileExW(temp.c_str(), target.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
    std::error_code cleanup_ec;
    std::filesystem::remove(temp, cleanup_ec);
    throw std::runtime_error("cannot replace " + dsh::utf::wideToUtf8(path.wstring()));
  }
#else
  std::error_code ec;
  std::filesystem::rename(temp, target, ec);
  if (ec) throw std::runtime_error("cannot replace " + dsh::utf::wideToUtf8(path.wstring()));
#endif
}

nlohmann::json parseJsonObjectText(const std::string& text, const char* what) {
  nlohmann::json parsed;
  try {
    parsed = nlohmann::json::parse(text);
  } catch (const std::exception& failure) {
    throw std::runtime_error(std::string(what) + " is not valid JSON: " + failure.what());
  }
  if (!parsed.is_object()) throw std::runtime_error(std::string(what) + " must hold a JSON object");
  return parsed;
}

// $DSH_HOME/plugins/<id>/plugin.json：外部（第三方）插件只来自这里，内置插件不在其列。
std::vector<std::string> thirdPartyPluginIds(const std::filesystem::path& dsh_home) {
  std::vector<std::string> ids;
  const std::filesystem::path root = dsh_home / "plugins";
  std::error_code ec;
  if (!std::filesystem::is_directory(dsh::compat::toNativeLongPath(root), ec) || ec) return ids;
  for (const auto& entry : std::filesystem::directory_iterator(dsh::compat::toNativeLongPath(root), ec)) {
    if (ec) break;
    std::error_code dir_ec;
    if (!entry.is_directory(dir_ec) || dir_ec) continue;
    std::string id = dsh::utf::wideToUtf8(entry.path().filename().wstring());
    const std::filesystem::path manifest = entry.path() / "plugin.json";
    std::error_code file_ec;
    if (std::filesystem::is_regular_file(dsh::compat::toNativeLongPath(manifest), file_ec) && !file_ec) {
      try {
        const nlohmann::json parsed = nlohmann::json::parse(readFileText(manifest));
        if (parsed.is_object() && parsed.contains("id") && parsed["id"].is_string() &&
            !parsed["id"].get_ref<const std::string&>().empty()) {
          id = parsed["id"].get<std::string>();
        }
      } catch (...) {
        // 损坏的 plugin.json 本来就不会被加载；保留目录名作为禁用键即可
      }
    }
    if (!id.empty()) ids.push_back(std::move(id));
  }
  return ids;
}

/*
 * 对应 rc.4 DesktopProjectManager::disableAllPlugins → app-boot sanitizeProfile：
 * 1) profiles/desktop/cordis.patch.yml 改名为 .bak-<Unix 毫秒>（重名追加序号），patch 不解析；
 * 2) 若 profiles/desktop/package.json 存在，仅把 dsh.profile.bundles 恢复为桌面核心 bundle 列表，
 *    已安装包与其它字段保留；dsh/dsh.profile 不是对象就视为无效 manifest；
 * 3) DSH-N 外部插件状态在 dsh-native/config.json：对 $DSH_HOME/plugins 下发现的第三方插件写 enabled=false
 *    （内置插件不动）。home 级 patch 保持原样。
 * 先在内存中完成全部解析、形状校验与新内容生成，之后才改名/写盘；中途任一步失败都回滚已做的改名与写入，
 * 不留下“patch 已备份但 manifest 未改”之类的半完成状态。返回备份路径（原文件不存在时为空）。
 */
std::wstring disableThirdPartyPlugins(const std::filesystem::path& dsh_home) {
  const std::filesystem::path profile_dir = dsh_home / "profiles" / "desktop";
  const std::filesystem::path manifest_path = profile_dir / "package.json";
  const std::filesystem::path patch_path = profile_dir / "cordis.patch.yml";
  const std::filesystem::path native_config = dsh_home / "dsh-native" / "config.json";
  std::error_code ec;

  // 一、纯内存阶段：校验 manifest 形状并生成改写后的内容（此时尚未碰任何文件）
  bool has_manifest = false;
  std::string manifest_original;
  std::string manifest_updated;
  if (std::filesystem::exists(dsh::compat::toNativeLongPath(manifest_path), ec) && !ec) {
    has_manifest = true;
    manifest_original = readFileText(manifest_path);
    nlohmann::json m = parseJsonObjectText(manifest_original, "profile manifest");
    if (!m.contains("dsh") || m["dsh"].is_null()) m["dsh"] = nlohmann::json::object();
    if (!m["dsh"].is_object()) throw std::runtime_error("profile manifest field dsh must be an object");
    nlohmann::json& dsh = m["dsh"];
    if (!dsh.contains("profile") || dsh["profile"].is_null()) dsh["profile"] = nlohmann::json::object();
    if (!dsh["profile"].is_object()) throw std::runtime_error("profile manifest field dsh.profile must be an object");
    dsh["profile"]["bundles"] = nlohmann::json::array(
        {"@deepseek-ai/dsh-base", "@deepseek-ai/dsh-web-app", "@deepseek-ai/dsh-desktop-host"});
    manifest_updated = m.dump(2) + "\n";
  }

  // 同样在内存里先算好第三方插件状态文件的新内容（形状错误也只会在改名前抛出）
  bool write_native_config = false;
  std::string native_config_updated;
  const std::vector<std::string> third_party_ids = thirdPartyPluginIds(dsh_home);
  if (!third_party_ids.empty()) {
    write_native_config = true;
    nlohmann::json config = nlohmann::json::object();
    std::error_code config_ec;
    if (std::filesystem::exists(dsh::compat::toNativeLongPath(native_config), config_ec) && !config_ec) {
      config = parseJsonObjectText(readFileText(native_config), "native config");
    }
    if (!config.contains("plugins") || config["plugins"].is_null()) config["plugins"] = nlohmann::json::object();
    if (!config["plugins"].is_object()) throw std::runtime_error("native config field plugins must be an object");
    for (const auto& id : third_party_ids) {
      nlohmann::json& entry = config["plugins"][id];
      if (!entry.is_object()) entry = nlohmann::json::object();
      entry["enabled"] = false;
    }
    native_config_updated = config.dump(2) + "\n";
  }

  // 二、备份 patch：原文件不存在时 backup 为空（与原版 rename ENOENT 的处理一致）
  const std::wstring backup_stamp = std::to_wstring(nowUnixMs());
  std::wstring backup = patch_path.wstring() + L".bak-" + backup_stamp;
  for (int ordinal = 1; std::filesystem::exists(dsh::compat::toNativeLongPath(backup), ec) && !ec; ++ordinal) {
    backup = patch_path.wstring() + L".bak-" + backup_stamp + L"-" + std::to_wstring(ordinal);
  }
  std::error_code rename_ec;
  std::filesystem::rename(dsh::compat::toNativeLongPath(patch_path), dsh::compat::toNativeLongPath(backup), rename_ec);
  if (rename_ec) {
    if (rename_ec == std::errc::no_such_file_or_directory) backup.clear();
    else throw std::runtime_error("profile patch could not be moved: " + rename_ec.message());
  }

  // 三、落盘；任一步失败就回滚（manifest 写回原文、patch 备份改回原名）
  bool manifest_written = false;
  try {
    if (has_manifest) {
      writeFileAtomic(manifest_path, manifest_updated);
      manifest_written = true;
    }
    if (write_native_config) {
      std::error_code dir_ec;
      std::filesystem::create_directories(native_config.parent_path(), dir_ec);
      writeFileAtomic(native_config, native_config_updated);
    }
  } catch (...) {
    if (manifest_written) {
      try {
        writeFileAtomic(manifest_path, manifest_original);
      } catch (const std::exception& failure) {
        dsh::log::error("desktop", std::string("profile manifest rollback failed: ") + failure.what());
      }
    }
    if (!backup.empty()) {
      std::error_code restore_ec;
      std::filesystem::rename(dsh::compat::toNativeLongPath(backup), dsh::compat::toNativeLongPath(patch_path),
                              restore_ec);
      if (restore_ec) {
        dsh::log::error("desktop", "profile patch rollback failed: " + restore_ec.message());
      }
    }
    throw;
  }
  return backup;
}

// ---- 恢复动作：重启进程与在文件管理器中定位报告 ----

void relaunchProcess(const FatalRecoveryOptions& options) {
#if defined(_WIN32)
  if (options.command_line.empty()) throw std::runtime_error("no command line available to restart");
  std::vector<wchar_t> command(options.command_line.begin(), options.command_line.end());
  command.push_back(L'\0');
  STARTUPINFOW startup{};
  startup.cb = sizeof(startup);
  PROCESS_INFORMATION process{};
  // 显式带上进程最初的工作目录：恢复流程期间若被驱动改过 cwd，重启后仍与首次启动一致。
  const wchar_t* working_directory = options.working_directory.empty() ? nullptr : options.working_directory.c_str();
  if (!CreateProcessW(nullptr, command.data(), nullptr, nullptr, FALSE, 0, nullptr, working_directory, &startup,
                      &process)) {
    throw std::runtime_error("could not restart the application (error " + std::to_string(GetLastError()) + ")");
  }
  CloseHandle(process.hThread);
  CloseHandle(process.hProcess);
#else
  (void)options;
  throw std::runtime_error("restarting the application is not supported on this platform");
#endif
}

void revealCrashReport(const std::wstring& report_path) {
#if defined(_WIN32)
  std::error_code ec;
  if (!std::filesystem::exists(dsh::compat::toNativeLongPath(report_path), ec) || ec) {
    throw std::runtime_error("crash report is no longer available");
  }
  const std::wstring parameters = L"/select,\"" + report_path + L"\"";
  const HINSTANCE result = ShellExecuteW(nullptr, L"open", L"explorer.exe", parameters.c_str(), nullptr, SW_SHOWNORMAL);
  if (reinterpret_cast<INT_PTR>(result) <= 32) throw std::runtime_error("could not open the report location");
#else
  (void)report_path;
  throw std::runtime_error("opening the report location is not supported on this platform");
#endif
}

// ---- 恢复面板宿主：独立 elcpp 窗口（启动失败时尚无主窗口，运行期致命失败时主循环已经退出） ----

// 恢复面板的交互状态机。原版 Electron 的 MessageBox 每次返回 response 后循环重新弹窗；
// elcpp 只有一个窗口：用 el::State 持有视图模型，按钮回调里原地更新模型（仅“获取诊断报告”的提示会变）。
struct RecoverySession {
  const FatalRecoveryOptions* options = nullptr;
  int locale_index = 0;
  ReportState report_state;
  std::wstring message;
  std::wstring detail;
  bool finished = false;
  dsh::ui::CrashRecoveryAction chosen = dsh::ui::CrashRecoveryAction::Exit;  // 直接关窗等同原版 cancelId=0

  dsh::ui::CrashRecoveryPanelModel buildModel() const {
    const bool address_in_use = detailAddressInUse(detail);
    dsh::ui::CrashRecoveryPanelModel model;
    model.title = textOf(locale_index, RecoveryText::StartupFailed);
    model.message = message;
    // 地址被占用：原版用专用提示替换尾行错误与重装建议，且不提供“禁用第三方插件”。
    model.detail = address_in_use
        ? textOf(locale_index, RecoveryText::StartupAddressInUse) + reportLine(locale_index, report_state)
        : dialogDetail(detail, locale_index, report_state);
    model.exit_label = textOf(locale_index, RecoveryText::ExitApplication);
    model.restart_label = textOf(locale_index, RecoveryText::RestartApplication);
    model.disable_plugins_label = textOf(locale_index, RecoveryText::DisableThirdPartyPlugins);
    model.get_report_label = textOf(locale_index, RecoveryText::GetDiagnosticReport);
    model.show_disable_plugins = !address_in_use;
    model.show_get_report = report_state.kind != ReportState::Kind::Failed;
    return model;
  }

  // 面板按钮回调：返回有值时由视图在同一窗口内 state.set 更新显示；返回空表示已结束（退出/重启）。
  std::optional<dsh::ui::CrashRecoveryPanelModel> handleAction(dsh::ui::CrashRecoveryAction action) {
    if (finished) return std::nullopt;
    const auto finish = [this](dsh::ui::CrashRecoveryAction selected) {
      finished = true;
      chosen = selected;
      if (auto* platform = el::platformOrNull()) platform->quit();
    };

    if (action == dsh::ui::CrashRecoveryAction::GetReport) {
      // 获取报告不停止、不重启：定位成功后只替换标题提示，错误详情与恢复错误保持不变。
      if (report_state.kind == ReportState::Kind::Ready) {
        try {
          revealCrashReport(report_state.path);
          message = textOf(locale_index, RecoveryText::ReportShareHint);
        } catch (const std::exception& failure) {
          dsh::log::error("desktop", std::string("could not reveal crash report: ") + failure.what());
          message = textOf(locale_index, RecoveryText::ReportRevealFailed);
        }
      }
      return buildModel();
    }
    if (action == dsh::ui::CrashRecoveryAction::Exit) {
      finish(action);
      return std::nullopt;
    }

    // 重启 / 禁用第三方插件后重启：任一步失败都把失败原因显示回面板，不假装恢复成功。
    try {
      if (action == dsh::ui::CrashRecoveryAction::DisablePlugins) {
        const std::wstring backup = disableThirdPartyPlugins(options->dsh_home);
        dsh::log::info("desktop", "Desktop profile recovery completed: profilePatchBackup=" +
                                    (backup.empty() ? std::string("null") : dsh::utf::wideToUtf8(backup)) +
                                    ", homePatch=unchanged");
      }
      relaunchProcess(*options);
      finish(action);
      return std::nullopt;
    } catch (const std::exception& failure) {
      dsh::log::error("desktop", std::string("fatal recovery operation failed: ") + failure.what());
      message = textOf(locale_index, RecoveryText::RecoveryOperationFailed);
      detail = dsh::utf::utf8ToWide(dsh::log::redactSecrets(failure.what()));
      return buildModel();
    }
  }
};

dsh::ui::CrashRecoveryAction showRecoveryPanel(RecoverySession& session) {
  el::AppConfig app_config;
  app_config.dark = true;
  app_config.targetFps = 30;
  el::App app(app_config);
  dsh::ui::applyDshThemeTokens(true);

  el::WindowConfig window_config;
  window_config.title = L"DeepSeek Harness";
  window_config.size = {720.f, 520.f};
  window_config.minSize = {520.f, 360.f};
  window_config.placement = el::WindowPlacement::Center;
  el::Window* window = app.openWindow(window_config, [&session]() {
    dsh::ui::renderCrashRecoveryPanel(session.buildModel(), [&session](dsh::ui::CrashRecoveryAction action) {
      return session.handleAction(action);
    });
  });
  if (!window) {
    // 渲染基座本身不可用时只剩系统消息框：只展示原文并提供系统确认按钮，不再伪造恢复入口。
#if defined(_WIN32)
    const dsh::ui::CrashRecoveryPanelModel model = session.buildModel();
    const std::wstring fallback_text = model.message + L"\n\n" + model.detail;
    MessageBoxW(nullptr, fallback_text.c_str(), model.title.c_str(), MB_OK | MB_ICONERROR);
#endif
    return dsh::ui::CrashRecoveryAction::Exit;
  }
  app.run();
  return session.chosen;
}

}  // namespace

const char* recoveryLocaleId(std::string_view language) {
  return recoveryLocales()[static_cast<size_t>(resolveLocaleIndex(language))].id;
}

int runFatalRecovery(const FatalRecoveryOptions& options, const std::string& error) {
  static std::mutex state_mu;
  static bool reported = false;
  {
    std::scoped_lock lock(state_mu);
    if (reported) return 0;  // 每个进程只开一次恢复面板，后续致命报告不替换首次错误
    reported = true;
  }

  const int locale_index = resolveLocaleIndex(options.language);
  const std::string redacted_error = dsh::log::redactSecrets(error);

  // 先落可读诊断报告，面板才能给出准确路径或“无法保存”状态（原版同样先写报告再弹窗）。
  CrashReportInput report_input;
  report_input.source = CrashReportSource::Main;
  report_input.phase = options.phase;
  report_input.error = redacted_error;
  report_input.app.version = options.app_version;
  report_input.app.platform = hostPlatform();
  report_input.app.arch = hostArch();
  report_input.app.runtime = "native (elcpp)";
  report_input.app.locale = recoveryLocaleId(options.language);
  report_input.time_unix_ms = nowUnixMs();
  const std::wstring written_path = writeCrashReport(options.dsh_home / "crashes", report_input);
  // 恢复面板的全部交互都在同一个窗口内完成（GetReport 只更新提示），不再反复构造 el::App。
  RecoverySession session;
  session.options = &options;
  session.locale_index = locale_index;
  if (written_path.empty()) {
    session.report_state.kind = ReportState::Kind::Failed;
  } else {
    session.report_state.kind = ReportState::Kind::Ready;
    session.report_state.path = written_path;
  }
  session.message = textOf(locale_index, RecoveryText::FatalSummary);
  session.detail = dsh::utf::utf8ToWide(redacted_error);
  showRecoveryPanel(session);
  return 0;
}


int runNativeFatalRecovery(const FatalRecoveryOptions& options, const std::string& error, const std::wstring& report_path) {
#if defined(_WIN32)
  const int locale_index = resolveLocaleIndex(options.language);
  const std::string redacted_error = dsh::log::redactSecrets(error);
  ReportState state;
  if (report_path.empty()) {
    state.kind = ReportState::Kind::Failed;
  } else {
    state.kind = ReportState::Kind::Ready;
    state.path = report_path;
  }
  std::wstring text = textOf(locale_index, RecoveryText::FatalSummary);
  text += L"\n\n";
  text += dsh::utf::utf8ToWide(redacted_error);
  text += L"\n";
  text += reportLine(locale_index, state);
  text += L"\n\n[Yes] ";
  text += textOf(locale_index, RecoveryText::RestartApplication);
  text += L"\n[No] ";
  text += textOf(locale_index, RecoveryText::DisableThirdPartyPlugins);
  text += L"\n[Cancel] ";
  text += textOf(locale_index, RecoveryText::ExitApplication);
  const std::wstring title = textOf(locale_index, RecoveryText::StartupFailed);
  const int choice = MessageBoxW(nullptr, text.c_str(), title.c_str(),
                                 MB_YESNOCANCEL | MB_ICONERROR | MB_SETFOREGROUND);
  if (choice != IDYES && choice != IDNO) return 0;
  try {
    if (choice == IDNO) {
      const std::wstring backup = disableThirdPartyPlugins(options.dsh_home);
      dsh::log::info("desktop", "Desktop profile recovery completed: profilePatchBackup=" +
                                  (backup.empty() ? std::string("null") : dsh::utf::wideToUtf8(backup)) +
                                  ", homePatch=unchanged");
    }
    relaunchProcess(options);
  } catch (const std::exception& failure) {
    dsh::log::error("desktop", std::string("fatal recovery operation failed: ") + failure.what());
    const std::wstring failure_text = dsh::utf::utf8ToWide(failure.what());
    const std::wstring fail_title = textOf(locale_index, RecoveryText::RecoveryOperationFailed);
    MessageBoxW(nullptr, failure_text.c_str(), fail_title.c_str(), MB_OK | MB_ICONERROR);
  }
  return 0;
#else
  (void)options;
  (void)error;
  (void)report_path;
  return 0;
#endif
}

}  // namespace dsh::app