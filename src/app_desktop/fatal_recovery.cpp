#include "fatal_recovery.h"

#include "base/log.h"
#include "base/utf.h"
#include "compat/credentials_document_internal.h"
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
#else
#  include <cerrno>
#  include <cstring>
#  include <sys/types.h>
#  include <unistd.h>
#endif

namespace dsh::app {

namespace {

// 恢复对话框使用的全部文案（8 语种，顺序与 RecoveryText 一致）。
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

// 凭据恢复界面文案（8 语种，顺序与 CredentialText 一致）。
enum class CredentialText : int {
  InvalidSummary, File, Reason, ReasonSyntax, ReasonVersion, ReasonEntry, ReasonEntryAt, ReasonContent,
  RecoveryAdvice, ShowFile, RevealFailed, Reset, ResetTitle, ResetQuestion, ResetDetail, ResetConfirm,
  Retry, Cancel, Count,
};

const std::array<std::array<const wchar_t*, static_cast<size_t>(CredentialText::Count)>, 8>& credentialLocales() {
  static const std::array<std::array<const wchar_t*, static_cast<size_t>(CredentialText::Count)>, 8> kLocales = {{
    {L"The saved credentials file is invalid, so the application cannot start.", L"File: {path}", L"Reason: {reason}", L"syntax error near line {line}, column {column}", L"the file version is not one this application reads; a newer version may have written it", L"the entry {key} under {section} is not valid", L"the name of the entry at line {line} under {section} is not valid", L"the content is not in the credentials file format", L"Reset credentials and set them up again, or exit, fix the file, and open the application again. Your tasks are not affected.", L"Show credentials file", L"The file location could not be opened. Use the path below to find the file.", L"Reset and restart", L"Reset credentials", L"Reset saved credentials and restart?", L"The current file is renamed to a backup whose name starts with {name}.bak- and kept in the same folder. Nothing is deleted.\n\nAfter the restart, sign in again and re-enter the API key for each model provider.\n\nTasks, sessions, and other settings are not affected.", L"Confirm", L"Retry", L"Cancel"},
    {L"已保存的凭据文件无效，应用无法启动。", L"文件：{path}", L"原因：{reason}", L"第 {line} 行第 {column} 列附近有语法错误", L"文件版本不是当前应用支持的版本，可能由更新的版本写入", L"{section} 中的条目 {key} 不合规", L"{section} 中第 {line} 行的条目名称不合规", L"内容不符合凭据文件的格式", L"可以重置凭据后重新配置；也可以退出应用，修正该文件后再打开。任务数据不受影响。", L"显示凭据文件", L"无法打开文件位置，请通过下方路径查找文件。", L"重置并重启", L"重置凭据", L"重置已保存的凭据并重启？", L"原文件会改名为以 {name}.bak- 开头的备份文件，保留在原文件夹，不会被删除。\n\n重启后需要重新登录账号，并重新填写各模型服务的 API Key。\n\n任务、会话和其他设置不受影响。", L"确认", L"重试", L"取消"},
    {L"保存済みの認証情報ファイルが無効なため、アプリケーションを起動できません。", L"ファイル: {path}", L"原因: {reason}", L"{line} 行 {column} 列付近に構文エラーがあります", L"ファイルのバージョンがこのアプリケーションで読み取れるものではありません。新しいバージョンが書き込んだ可能性があります", L"{section} の項目 {key} が無効です", L"{section} の {line} 行目の項目名が無効です", L"内容が認証情報ファイルの形式ではありません", L"認証情報をリセットして設定し直すか、アプリケーションを終了してファイルを修正し、もう一度開いてください。タスクには影響しません。", L"認証情報ファイルを表示", L"ファイルの場所を開けませんでした。以下のパスからファイルを探してください。", L"リセットして再起動", L"認証情報をリセット", L"保存済みの認証情報をリセットして再起動しますか？", L"現在のファイルは {name}.bak- で始まる名前のバックアップに変更され、同じフォルダーに残ります。削除されるものはありません。\n\n再起動後、もう一度ログインし、各モデルプロバイダーのAPIキーを入力し直してください。\n\nタスク、セッション、その他の設定には影響しません。", L"確認", L"再試行", L"キャンセル"},
    {L"El archivo de credenciales guardado no es válido, por lo que la aplicación no puede iniciarse.", L"Archivo: {path}", L"Motivo: {reason}", L"error de sintaxis cerca de la línea {line}, columna {column}", L"la versión del archivo no es una que esta aplicación pueda leer; puede que la haya escrito una versión más reciente", L"la entrada {key} de {section} no es válida", L"el nombre de la entrada en la línea {line} de {section} no es válido", L"el contenido no tiene el formato del archivo de credenciales", L"Restablezca las credenciales y configúrelas de nuevo, o salga, corrija el archivo y vuelva a abrir la aplicación. Sus tareas no se ven afectadas.", L"Mostrar el archivo de credenciales", L"No se pudo abrir la ubicación del archivo. Use la ruta que aparece a continuación para encontrarlo.", L"Restablecer y reiniciar", L"Restablecer credenciales", L"¿Restablecer las credenciales guardadas y reiniciar?", L"El archivo actual se renombra como una copia de seguridad cuyo nombre empieza por {name}.bak- y se conserva en la misma carpeta. No se elimina nada.\n\nDespués de reiniciar, inicie sesión de nuevo y vuelva a introducir la clave API de cada proveedor de modelos.\n\nLas tareas, las sesiones y los demás ajustes no se ven afectados.", L"Confirmar", L"Reintentar", L"Cancelar"},
    {L"Le fichier d’identifiants enregistré n’est pas valide ; l’application ne peut donc pas démarrer.", L"Fichier : {path}", L"Raison : {reason}", L"erreur de syntaxe près de la ligne {line}, colonne {column}", L"la version du fichier n’est pas lisible par cette application ; une version plus récente l’a peut-être écrit", L"l’entrée {key} sous {section} n’est pas valide", L"le nom de l’entrée à la ligne {line} sous {section} n’est pas valide", L"le contenu n’est pas au format du fichier d’identifiants", L"Réinitialisez les identifiants et configurez-les de nouveau, ou quittez, corrigez le fichier, puis rouvrez l’application. Vos tâches ne sont pas affectées.", L"Afficher le fichier d’identifiants", L"L’emplacement du fichier n’a pas pu être ouvert. Utilisez le chemin ci-dessous pour trouver le fichier.", L"Réinitialiser et redémarrer", L"Réinitialiser les identifiants", L"Réinitialiser les identifiants enregistrés et redémarrer ?", L"Le fichier actuel est renommé en une sauvegarde dont le nom commence par {name}.bak- et reste dans le même dossier. Rien n’est supprimé.\n\nAprès le redémarrage, connectez-vous de nouveau et saisissez à nouveau la clé API de chaque fournisseur de modèles.\n\nLes tâches, les sessions et les autres paramètres ne sont pas affectés.", L"Confirmer", L"Réessayer", L"Annuler"},
    {L"Die gespeicherte Datei mit den Anmeldedaten ist ungültig, daher kann die Anwendung nicht starten.", L"Datei: {path}", L"Grund: {reason}", L"Syntaxfehler in der Nähe von Zeile {line}, Spalte {column}", L"die Dateiversion kann von dieser Anwendung nicht gelesen werden; möglicherweise hat eine neuere Version sie geschrieben", L"der Eintrag {key} unter {section} ist ungültig", L"der Name des Eintrags in Zeile {line} unter {section} ist ungültig", L"der Inhalt entspricht nicht dem Format der Anmeldedaten-Datei", L"Setzen Sie die Anmeldedaten zurück und richten Sie sie erneut ein, oder beenden Sie die Anwendung, korrigieren Sie die Datei und öffnen Sie die Anwendung erneut. Ihre Aufgaben sind nicht betroffen.", L"Anmeldedaten-Datei anzeigen", L"Der Speicherort der Datei konnte nicht geöffnet werden. Verwenden Sie den folgenden Pfad, um die Datei zu finden.", L"Zurücksetzen und neu starten", L"Anmeldedaten zurücksetzen", L"Gespeicherte Anmeldedaten zurücksetzen und neu starten?", L"Die aktuelle Datei wird in eine Sicherung umbenannt, deren Name mit {name}.bak- beginnt, und bleibt im selben Ordner. Es wird nichts gelöscht.\n\nMelden Sie sich nach dem Neustart erneut an und geben Sie den API-Schlüssel für jeden Modellanbieter erneut ein.\n\nAufgaben, Sitzungen und andere Einstellungen sind nicht betroffen.", L"Bestätigen", L"Erneut versuchen", L"Abbrechen"},
    {L"Сохраненный файл учетных данных недействителен, поэтому приложение не может запуститься.", L"Файл: {path}", L"Причина: {reason}", L"синтаксическая ошибка рядом со строкой {line}, столбцом {column}", L"версия файла не поддерживается этим приложением; возможно, его записала более новая версия", L"запись {key} в разделе {section} недопустима", L"имя записи в строке {line} раздела {section} недопустимо", L"содержимое не соответствует формату файла учетных данных", L"Сбросьте учетные данные и настройте их заново или выйдите, исправьте файл и снова откройте приложение. Ваши задачи не затрагиваются.", L"Показать файл учетных данных", L"Не удалось открыть папку с файлом. Найдите файл по указанному ниже пути.", L"Сбросить и перезапустить", L"Сброс учетных данных", L"Сбросить сохраненные учетные данные и перезапустить?", L"Текущий файл будет переименован в резервную копию, имя которой начинается с {name}.bak-, и останется в той же папке. Ничего не удаляется.\n\nПосле перезапуска войдите снова и заново введите ключ API для каждого провайдера моделей.\n\nЗадачи, сессии и другие настройки не затрагиваются.", L"Подтвердить", L"Повторить", L"Отмена"},
    {L"O arquivo de credenciais salvo é inválido, portanto o aplicativo não pode ser iniciado.", L"Arquivo: {path}", L"Motivo: {reason}", L"erro de sintaxe próximo à linha {line}, coluna {column}", L"a versão do arquivo não é uma que este aplicativo lê; uma versão mais recente pode tê-lo gravado", L"a entrada {key} em {section} não é válida", L"o nome da entrada na linha {line} em {section} não é válido", L"o conteúdo não está no formato do arquivo de credenciais", L"Redefina as credenciais e configure-as novamente, ou saia, corrija o arquivo e abra o aplicativo de novo. Suas tarefas não são afetadas.", L"Mostrar arquivo de credenciais", L"Não foi possível abrir o local do arquivo. Use o caminho abaixo para encontrar o arquivo.", L"Redefinir e reiniciar", L"Redefinir credenciais", L"Redefinir as credenciais salvas e reiniciar?", L"O arquivo atual é renomeado para um backup cujo nome começa com {name}.bak- e permanece na mesma pasta. Nada é excluído.\n\nApós reiniciar, faça login novamente e insira de novo a chave API de cada provedor de modelos.\n\nTarefas, sessões e outras configurações não são afetadas.", L"Confirmar", L"Tentar novamente", L"Cancelar"},
  }};
  return kLocales;
}

std::wstring credentialText(int locale_index, CredentialText text) {
  return credentialLocales()[static_cast<size_t>(locale_index)][static_cast<size_t>(text)];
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

// 界面语言无效时回退系统语言，最后回退英文。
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

// dialogDetail：只显示错误末尾 8 行，连同报告状态、建议与截断提示共占 1200 个 UTF-16 单元。
std::wstring dialogDetail(std::wstring_view error, int locale_index, const ReportState& state,
                          bool include_advice = true) {
  // 凭据重置失败时只显示错误尾部、截断提示与报告状态，不混入通用重装建议。
  const std::wstring advice = include_advice ? L"\n\n" + textOf(locale_index, RecoveryText::StartupReinstallAdvice)
                                             : std::wstring{};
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
  // 按 JS `tail.slice(-budget)` 语义：budget<0 时从开头裁掉 |budget| 个单元（不是 clamp 成空串），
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

std::wstring credentialsReason(const dsh::compat::CredentialsDocumentIssue& issue, int locale_index) {
  using Kind = dsh::compat::CredentialsIssueKind;
  switch (issue.kind) {
    case Kind::Syntax:
      if (issue.line.has_value() && issue.column.has_value()) {
        std::wstring text = credentialText(locale_index, CredentialText::ReasonSyntax);
        text = replaceAll(std::move(text), L"{line}", std::to_wstring(*issue.line));
        return replaceAll(std::move(text), L"{column}", std::to_wstring(*issue.column));
      }
      return credentialText(locale_index, CredentialText::ReasonContent);
    case Kind::Version:
      return credentialText(locale_index, CredentialText::ReasonVersion);
    case Kind::Entry:
      if (issue.section.has_value() && issue.key.has_value()) {
        std::wstring text = credentialText(locale_index, CredentialText::ReasonEntry);
        text = replaceAll(std::move(text), L"{section}", dsh::utf::utf8ToWide(*issue.section));
        return replaceAll(std::move(text), L"{key}", L"\"" + dsh::utf::utf8ToWide(*issue.key) + L"\"");
      }
      if (issue.section.has_value() && issue.line.has_value()) {
        std::wstring text = credentialText(locale_index, CredentialText::ReasonEntryAt);
        text = replaceAll(std::move(text), L"{section}", dsh::utf::utf8ToWide(*issue.section));
        return replaceAll(std::move(text), L"{line}", std::to_wstring(*issue.line));
      }
      return credentialText(locale_index, CredentialText::ReasonContent);
    case Kind::Content:
      return credentialText(locale_index, CredentialText::ReasonContent);
  }
  return credentialText(locale_index, CredentialText::ReasonContent);
}

std::wstring pathWideText(const std::filesystem::path& p) {
#if defined(_WIN32)
  return p.wstring();
#else
  return dsh::utf::utf8ToWide(p.string());
#endif
}

std::wstring credentialsDetail(const dsh::compat::CredentialsDocumentFailure& failure, int locale_index,
                               const ReportState& state) {
  std::wstring file_line = credentialText(locale_index, CredentialText::File);
  file_line = replaceAll(std::move(file_line), L"{path}", pathWideText(failure.path));
  std::wstring reason_line = credentialText(locale_index, CredentialText::Reason);
  reason_line = replaceAll(std::move(reason_line), L"{reason}", credentialsReason(failure.issue, locale_index));
  const std::wstring advice = credentialText(locale_index, CredentialText::RecoveryAdvice);
  return file_line + L"\n" + reason_line + L"\n\n" + advice + reportLine(locale_index, state);
}

std::wstring pathBasenameWide(const std::filesystem::path& p) {
#if defined(_WIN32)
  return p.filename().wstring();
#else
  return dsh::utf::utf8ToWide(p.filename().string());
#endif
}

bool isWordChar(wchar_t ch) {
  return (ch >= L'0' && ch <= L'9') || (ch >= L'A' && ch <= L'Z') || (ch >= L'a' && ch <= L'z') || ch == L'_';
}

// 仅监听端口冲突走“退出其他 DSH 实例”的专用文案。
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
 * 禁用全部第三方插件并净化 profile：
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

  // 二、备份 patch：原文件不存在时 backup 为空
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

void relaunchProcess(const FatalRecoveryOptions& options, bool credentials_reset_notice) {
#if defined(_WIN32)
  if (options.command_line.empty()) throw std::runtime_error("no command line available to restart");
  const std::wstring command_line =
      dsh::compat::CredentialStore::relaunchCommandLine(options.command_line, credentials_reset_notice);
  std::vector<wchar_t> command(command_line.begin(), command_line.end());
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
  // POSIX：按平台命令行规则还原参数并 fork/exec 新进程；父进程继续退出恢复面板。
  const std::wstring command_line =
      dsh::compat::CredentialStore::relaunchCommandLine(options.command_line, credentials_reset_notice);
  const std::vector<std::wstring> tokens = dsh::compat::cred_doc::splitCommandLine(command_line);
  if (tokens.empty() || tokens.front().empty()) {
    throw std::runtime_error("no command line available to restart");
  }
  std::vector<std::string> argv;
  argv.reserve(tokens.size() + 1);
  for (const auto& token : tokens) argv.push_back(dsh::utf::wideToUtf8(token));
  // fork 前完成全部转换；子进程只做异步信号安全的最小系统调用。
  const std::string working_directory =
      options.working_directory.empty() ? std::string() : dsh::utf::wideToUtf8(options.working_directory);
  const pid_t pid = ::fork();
  if (pid < 0) {
    throw std::runtime_error("could not restart the application (fork failed: " + std::string(std::strerror(errno)) +
                             ")");
  }
  if (pid == 0) {
    (void)::setsid();
    if (!working_directory.empty() && ::chdir(working_directory.c_str()) != 0) ::_exit(127);
    std::vector<char*> raw;
    raw.reserve(argv.size() + 1);
    for (auto& arg : argv) raw.push_back(arg.data());
    raw.push_back(nullptr);
    ::execvp(raw[0], raw.data());
    ::_exit(127);
  }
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

// 在文件管理器中定位凭据文档；失败只抛出给调用方转成提示，不影响重置。
std::string pathTextUtf8(const std::filesystem::path& p) {
#if defined(_WIN32)
  return dsh::utf::wideToUtf8(p.wstring());
#else
  return p.string();
#endif
}

void revealCredentialsDocument(const std::filesystem::path& path) {
#if defined(_WIN32)
  std::error_code ec;
  const auto native = dsh::compat::toNativeLongPath(path);
  if (!std::filesystem::exists(native, ec) || ec) {
    throw std::runtime_error("credentials file is no longer available");
  }
  const std::wstring parameters = L"/select,\"" + path.wstring() + L"\"";
  const HINSTANCE result = ShellExecuteW(nullptr, L"open", L"explorer.exe", parameters.c_str(), nullptr,
                                         SW_SHOWNORMAL);
  if (reinterpret_cast<INT_PTR>(result) <= 32) {
    throw std::runtime_error("could not open the credentials file location");
  }
#else
  (void)path;
  throw std::runtime_error("opening the credentials file location is not supported on this platform");
#endif
}

// ---- 恢复面板宿主：独立 elcpp 窗口（启动失败时尚无主窗口，运行期致命失败时主循环已经退出） ----

// 恢复面板的交互状态机。每次返回 response 后循环重新弹窗；
// elcpp 只有一个窗口：用 el::State 持有视图模型，按钮回调里原地更新模型（仅“获取诊断报告”的提示会变）。
struct RecoverySession {
  const FatalRecoveryOptions* options = nullptr;
  int locale_index = 0;
  ReportState report_state;
  std::wstring message;
  std::wstring detail;
  bool finished = false;
  dsh::ui::CrashRecoveryAction chosen = dsh::ui::CrashRecoveryAction::Exit;  // 直接关窗等同取消
  // 凭据文档被拒绝时携带；重置失败后改为通用操作失败模式（可重试）。
  std::optional<dsh::compat::CredentialsDocumentFailure> credentials;
  bool credentials_reset_failed = false;
  bool confirming_reset = false;

  dsh::ui::CrashRecoveryPanelModel buildModel() const {
    using Action = dsh::ui::CrashRecoveryAction;
    dsh::ui::CrashRecoveryPanelModel model;
    model.message = message;
    const auto add_button = [&model](std::wstring label, Action action, bool primary) {
      model.buttons.push_back(dsh::ui::CrashRecoveryButton{std::move(label), action, primary});
    };
    if (credentials.has_value()) {
      if (confirming_reset) {
        // 确认重置：默认（与 Esc）都是取消，原文件保持不变。
        model.title = credentialText(locale_index, CredentialText::ResetTitle);
        model.message = credentialText(locale_index, CredentialText::ResetQuestion);
        model.detail = replaceAll(credentialText(locale_index, CredentialText::ResetDetail), L"{name}",
                                  pathBasenameWide(credentials->path));
        add_button(credentialText(locale_index, CredentialText::ResetConfirm), Action::ConfirmReset, false);
        add_button(credentialText(locale_index, CredentialText::Cancel), Action::CancelReset, true);
        return model;
      }
      model.title = textOf(locale_index, RecoveryText::StartupFailed);
      model.detail = credentials_reset_failed
          ? dialogDetail(detail, locale_index, report_state, false)
          : credentialsDetail(*credentials, locale_index, report_state);
      // 重置优先（问题是文档本身，重启无效）；失败后同一位置改为重试且不再二次确认。
      if (credentials_reset_failed) {
        add_button(credentialText(locale_index, CredentialText::Retry), Action::RetryCredentialsReset, true);
      } else {
        add_button(credentialText(locale_index, CredentialText::Reset), Action::ResetCredentials, true);
      }
      add_button(credentialText(locale_index, CredentialText::ShowFile), Action::RevealCredentials, false);
      if (report_state.kind != ReportState::Kind::Failed) {
        add_button(textOf(locale_index, RecoveryText::GetDiagnosticReport), Action::GetReport, false);
      }
      add_button(textOf(locale_index, RecoveryText::ExitApplication), Action::Exit, false);
      return model;
    }
    const bool address_in_use = detailAddressInUse(detail);
    model.title = textOf(locale_index, RecoveryText::StartupFailed);
    // 地址被占用：用专用提示替换尾行错误与重装建议，且不提供“禁用第三方插件”。
    model.detail = address_in_use
        ? textOf(locale_index, RecoveryText::StartupAddressInUse) + reportLine(locale_index, report_state)
        : dialogDetail(detail, locale_index, report_state);
    add_button(textOf(locale_index, RecoveryText::ExitApplication), Action::Exit, false);
    add_button(textOf(locale_index, RecoveryText::RestartApplication), Action::Restart, true);
    if (!address_in_use) {
      add_button(textOf(locale_index, RecoveryText::DisableThirdPartyPlugins), Action::DisablePlugins, false);
    }
    if (report_state.kind != ReportState::Kind::Failed) {
      add_button(textOf(locale_index, RecoveryText::GetDiagnosticReport), Action::GetReport, false);
    }
    return model;
  }

  // 重置凭据文档成功后带一次性提示重启；任何失败都停留在面板并允许重试。
  std::optional<dsh::ui::CrashRecoveryPanelModel> resetCredentialsAndRestart(
      dsh::ui::CrashRecoveryAction action) {
    try {
      auto backup = dsh::compat::CredentialStore::resetDocument(credentials->path);
      if (!backup) {
        dsh::log::error("desktop", std::string("credentials reset failed: ") + backup.error().message);
        detail = dsh::utf::utf8ToWide(dsh::log::redactSecrets(backup.error().message));
        credentials_reset_failed = true;
        confirming_reset = false;
        message = textOf(locale_index, RecoveryText::RecoveryOperationFailed);
        return buildModel();
      }
      // 文档已被人工删除时不追加欢迎提示（并未代表用户改动任何数据）。
      const bool notice = backup.value().has_value();
      dsh::log::info("desktop", "Desktop credentials recovery completed: credentialsBackup=" +
                                  (notice ? pathTextUtf8(*backup.value()) : std::string("null")));
      relaunchProcess(*options, notice);
      finished = true;
      chosen = action;
      if (auto* platform = el::platformOrNull()) platform->quit();
      return std::nullopt;
    } catch (const std::exception& failure) {
      dsh::log::error("desktop", std::string("credentials reset failed: ") + failure.what());
      detail = dsh::utf::utf8ToWide(dsh::log::redactSecrets(failure.what()));
      credentials_reset_failed = true;
      confirming_reset = false;
      message = textOf(locale_index, RecoveryText::RecoveryOperationFailed);
      return buildModel();
    }
  }

  // 面板按钮回调：返回有值时由视图在同一窗口内 state.set 更新显示；返回空表示已结束（退出/重启）。
  std::optional<dsh::ui::CrashRecoveryPanelModel> handleAction(dsh::ui::CrashRecoveryAction action) {
    if (finished) return std::nullopt;
    const auto finish = [this](dsh::ui::CrashRecoveryAction selected) {
      finished = true;
      chosen = selected;
      if (auto* platform = el::platformOrNull()) platform->quit();
    };

    // 确认框：只有 Confirm 才真正重置；取消、Esc 或关窗都退回原因面板。
    if (credentials.has_value() && confirming_reset) {
      if (action == dsh::ui::CrashRecoveryAction::ConfirmReset) {
        confirming_reset = false;
        return resetCredentialsAndRestart(action);
      }
      confirming_reset = false;
      message = credentials_reset_failed ? textOf(locale_index, RecoveryText::RecoveryOperationFailed)
                                         : credentialText(locale_index, CredentialText::InvalidSummary);
      return buildModel();
    }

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

    if (credentials.has_value()) {
      if (action == dsh::ui::CrashRecoveryAction::RevealCredentials) {
        try {
          revealCredentialsDocument(credentials->path);
        } catch (const std::exception& failure) {
          dsh::log::error("desktop", std::string("could not reveal credentials file: ") + failure.what());
          message = credentialText(locale_index, CredentialText::RevealFailed);
        }
        return buildModel();
      }
      if (action == dsh::ui::CrashRecoveryAction::ResetCredentials) {
        confirming_reset = true;
        return buildModel();
      }
      if (action == dsh::ui::CrashRecoveryAction::RetryCredentialsReset) {
        return resetCredentialsAndRestart(action);
      }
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
      relaunchProcess(*options, false);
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

  // 先落可读诊断报告，面板才能给出准确路径或“无法保存”状态。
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
  session.credentials = options.credentials_failure;
  session.message = options.credentials_failure.has_value()
      ? credentialText(locale_index, CredentialText::InvalidSummary)
      : textOf(locale_index, RecoveryText::FatalSummary);
  session.detail = dsh::utf::utf8ToWide(redacted_error);
  showRecoveryPanel(session);
  return 0;
}


}  // namespace dsh::app
