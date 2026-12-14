#include "ui/theme/i18n_catalog.h"

#include "base/utf.h"
#include "compat/paths.h"

#include <nlohmann/json.hpp>

#include <fstream>
#include <unordered_map>

namespace dsh::ui {

namespace {

std::string normalizeLangPrefix(std::string_view raw) {
  std::string out;
  for (char c : raw) {
    if (c == '-' || c == '_') break;
    if (c >= 'A' && c <= 'Z') out.push_back(static_cast<char>(c - 'A' + 'a'));
    else out.push_back(c);
  }
  return out;
}

bool isSafeLocaleToken(std::string_view tok) noexcept {
  if (tok.empty() || tok.size() > 32) return false;
  for (unsigned char c : tok) {
    if (!(std::isalnum(c) || c == '-' || c == '_')) return false;
  }
  return true;
}

template <typename MapT>
void seedBuiltinCommonPhrases(std::string_view pfx, MapT& m) {
  if (pfx == "ja") {
    m = {
        {L"New Session", L"新しいセッション"}, {L"Plugins", L"プラグイン"}, {L"Automations", L"自動化"},
        {L"More", L"その他"}, {L"Settings", L"設定"}, {L"Sign in", L"ログイン"}, {L"Sign out", L"ログアウト"},
        {L"Contact us", L"お問い合わせ"}, {L"Chat", L"チャット"}, {L"Trajectory", L"軌跡"}, {L"Stats", L"統計"},
        {L"General", L"一般"}, {L"Account", L"アカウント"}, {L"Models", L"モデル"}, {L"Presets", L"プリセット"},
        {L"Language", L"言語"}, {L"Appearance", L"外観"}, {L"Light", L"ライト"}, {L"Dark", L"ダーク"},
        {L"System", L"システム"}, {L"Permission", L"権限"}, {L"Files", L"ファイル"}, {L"Terminal", L"ターミナル"},
        {L"Browser", L"ブラウザ"}, {L"Save", L"保存"}, {L"Cancel", L"キャンセル"}, {L"Send", L"送信"},
        {L"Show Window", L"ウィンドウを表示"}, {L"Quit", L"終了"}, {L"Ready", L"準備完了"},
    };
  } else if (pfx == "de") {
    m = {
        {L"New Session", L"Neue Sitzung"}, {L"Plugins", L"Plugins"}, {L"Automations", L"Automationen"},
        {L"More", L"Mehr"}, {L"Settings", L"Einstellungen"}, {L"Sign in", L"Anmelden"}, {L"Sign out", L"Abmelden"},
        {L"Contact us", L"Kontakt"}, {L"Chat", L"Chat"}, {L"Trajectory", L"Verlauf"}, {L"Stats", L"Statistik"},
        {L"General", L"Allgemein"}, {L"Account", L"Konto"}, {L"Models", L"Modelle"}, {L"Presets", L"Vorlagen"},
        {L"Language", L"Sprache"}, {L"Appearance", L"Erscheinungsbild"}, {L"Light", L"Hell"}, {L"Dark", L"Dunkel"},
        {L"System", L"System"}, {L"Permission", L"Berechtigung"}, {L"Files", L"Dateien"}, {L"Terminal", L"Terminal"},
        {L"Browser", L"Browser"}, {L"Save", L"Speichern"}, {L"Cancel", L"Abbrechen"}, {L"Send", L"Senden"},
        {L"Show Window", L"Fenster anzeigen"}, {L"Quit", L"Beenden"}, {L"Ready", L"Bereit"},
    };
  } else if (pfx == "es") {
    m = {
        {L"New Session", L"Nueva sesión"}, {L"Plugins", L"Complementos"}, {L"Automations", L"Automatizaciones"},
        {L"More", L"Más"}, {L"Settings", L"Ajustes"}, {L"Sign in", L"Iniciar sesión"}, {L"Sign out", L"Cerrar sesión"},
        {L"Contact us", L"Contacto"}, {L"Chat", L"Chat"}, {L"Trajectory", L"Trayectoria"}, {L"Stats", L"Estadísticas"},
        {L"General", L"General"}, {L"Account", L"Cuenta"}, {L"Models", L"Modelos"}, {L"Presets", L"Preajustes"},
        {L"Language", L"Idioma"}, {L"Appearance", L"Apariencia"}, {L"Light", L"Claro"}, {L"Dark", L"Oscuro"},
        {L"System", L"Sistema"}, {L"Permission", L"Permisos"}, {L"Files", L"Archivos"}, {L"Terminal", L"Terminal"},
        {L"Browser", L"Navegador"}, {L"Save", L"Guardar"}, {L"Cancel", L"Cancelar"}, {L"Send", L"Enviar"},
        {L"Show Window", L"Mostrar ventana"}, {L"Quit", L"Salir"}, {L"Ready", L"Listo"},
    };
  } else if (pfx == "fr") {
    m = {
        {L"New Session", L"Nouvelle session"}, {L"Plugins", L"Extensions"}, {L"Automations", L"Automatisations"},
        {L"More", L"Plus"}, {L"Settings", L"Paramètres"}, {L"Sign in", L"Connexion"}, {L"Sign out", L"Déconnexion"},
        {L"Contact us", L"Nous contacter"}, {L"Chat", L"Discussion"}, {L"Trajectory", L"Trajectoire"}, {L"Stats", L"Statistiques"},
        {L"General", L"Général"}, {L"Account", L"Compte"}, {L"Models", L"Modèles"}, {L"Presets", L"Préréglages"},
        {L"Language", L"Langue"}, {L"Appearance", L"Apparence"}, {L"Light", L"Clair"}, {L"Dark", L"Sombre"},
        {L"System", L"Système"}, {L"Permission", L"Permissions"}, {L"Files", L"Fichiers"}, {L"Terminal", L"Terminal"},
        {L"Browser", L"Navigateur"}, {L"Save", L"Enregistrer"}, {L"Cancel", L"Annuler"}, {L"Send", L"Envoyer"},
        {L"Show Window", L"Afficher la fenêtre"}, {L"Quit", L"Quitter"}, {L"Ready", L"Prêt"},
    };
  } else if (pfx == "pt") {
    m = {
        {L"New Session", L"Nova sessão"}, {L"Plugins", L"Plugins"}, {L"Automations", L"Automações"},
        {L"More", L"Mais"}, {L"Settings", L"Configurações"}, {L"Sign in", L"Entrar"}, {L"Sign out", L"Sair"},
        {L"Contact us", L"Contato"}, {L"Chat", L"Chat"}, {L"Trajectory", L"Trajetória"}, {L"Stats", L"Estatísticas"},
        {L"General", L"Geral"}, {L"Account", L"Conta"}, {L"Models", L"Modelos"}, {L"Presets", L"Predefinições"},
        {L"Language", L"Idioma"}, {L"Appearance", L"Aparência"}, {L"Light", L"Claro"}, {L"Dark", L"Escuro"},
        {L"System", L"Sistema"}, {L"Permission", L"Permissões"}, {L"Files", L"Arquivos"}, {L"Terminal", L"Terminal"},
        {L"Browser", L"Navegador"}, {L"Save", L"Salvar"}, {L"Cancel", L"Cancelar"}, {L"Send", L"Enviar"},
        {L"Show Window", L"Mostrar janela"}, {L"Quit", L"Sair"}, {L"Ready", L"Pronto"},
    };
  } else if (pfx == "ru") {
    m = {
        {L"New Session", L"Новая сессия"}, {L"Plugins", L"Плагины"}, {L"Automations", L"Автоматизация"},
        {L"More", L"Ещё"}, {L"Settings", L"Настройки"}, {L"Sign in", L"Войти"}, {L"Sign out", L"Выйти"},
        {L"Contact us", L"Связаться"}, {L"Chat", L"Чат"}, {L"Trajectory", L"Траектория"}, {L"Stats", L"Статистика"},
        {L"General", L"Основные"}, {L"Account", L"Аккаунт"}, {L"Models", L"Модели"}, {L"Presets", L"Пресеты"},
        {L"Language", L"Язык"}, {L"Appearance", L"Оформление"}, {L"Light", L"Светлая"}, {L"Dark", L"Тёмная"},
        {L"System", L"Системная"}, {L"Permission", L"Права"}, {L"Files", L"Файлы"}, {L"Terminal", L"Терминал"},
        {L"Browser", L"Браузер"}, {L"Save", L"Сохранить"}, {L"Cancel", L"Отмена"}, {L"Send", L"Отправить"},
        {L"Show Window", L"Показать окно"}, {L"Quit", L"Выход"}, {L"Ready", L"Готово"},
    };
  }
}

}  // namespace

I18nCatalog& I18nCatalog::shared() {
  static I18nCatalog instance;
  return instance;
}

void I18nCatalog::configure(const std::filesystem::path& dsh_home, std::string_view lang_code) {
  if (!dsh_home.empty()) dsh_home_ = dsh_home;
  active_lang_ = isSafeLocaleToken(lang_code) ? std::string(lang_code) : std::string("zh-CN");
  const std::string pfx = normalizeLangPrefix(active_lang_);
  is_zh_ = (pfx == "zh");
  is_en_ = (pfx == "en");
  entries_.clear();
  if (is_zh_ || is_en_) return;

  seedBuiltinCommonPhrases(pfx, entries_);

  // 允许通过 $DSH_HOME/locales/<lang>.json 或 <pfx>.json 覆盖/扩展任意词条（严格校验安全文件名）
  if (!dsh_home_.empty()) {
    std::error_code ec;
    for (const std::string& tok : {active_lang_, pfx}) {
      if (!isSafeLocaleToken(tok)) continue;
      const std::filesystem::path p = dsh_home_ / "locales" / utf::utf8ToWide(tok + ".json");
      if (!std::filesystem::exists(compat::toNativeLongPath(p), ec)) continue;
      std::ifstream ifs(compat::toNativeLongPath(p), std::ios::binary);
      if (!ifs) continue;
      const auto j = nlohmann::json::parse(ifs, nullptr, false);
      if (!j.is_object()) continue;
      for (auto it = j.begin(); it != j.end(); ++it) {
        if (it.value().is_string()) {
          entries_[utf::utf8ToWide(it.key())] = utf::utf8ToWide(it.value().get<std::string>());
        }
      }
      break;
    }
  }
}

std::wstring_view I18nCatalog::translate(const wchar_t* zh, const wchar_t* en) const noexcept {
  if (is_zh_) return std::wstring_view(zh);
  const std::wstring_view en_sv(en);
  if (is_en_ || entries_.empty()) return en_sv;
  auto it = entries_.find(en_sv);
  if (it != entries_.end()) return std::wstring_view(it->second);
  return en_sv;
}

}  // namespace dsh::ui
