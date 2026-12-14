#include "agent/latest_reminder.h"

#include "base/crypto.h"

#include <array>
#include <cctype>
#include <cstdio>
#include <ctime>

namespace dsh::agent {

namespace {

struct ReminderVocabulary {
  std::string_view code;
  std::string_view lang_name;
  // 按 tm_wday 索引（0 = Sunday .. 6 = Saturday）
  std::array<std::string_view, 7> weekdays;
};

// 严格对齐原版 @deepseek-ai/dsh-latest-reminder/src/reminder.ts 8 语种词表
constexpr std::array<ReminderVocabulary, 8> kVocabularies = {{
    {"zh", "中文", {"星期日", "星期一", "星期二", "星期三", "星期四", "星期五", "星期六"}},
    {"en", "English", {"Sunday", "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday"}},
    {"ja", "日本語", {"日曜日", "月曜日", "火曜日", "水曜日", "木曜日", "金曜日", "土曜日"}},
    {"es", "español", {"Domingo", "Lunes", "Martes", "Miércoles", "Jueves", "Viernes", "Sábado"}},
    {"fr", "français", {"Dimanche", "Lundi", "Mardi", "Mercredi", "Jeudi", "Vendredi", "Samedi"}},
    {"de", "Deutsch", {"Sonntag", "Montag", "Dienstag", "Mittwoch", "Donnerstag", "Freitag", "Samstag"}},
    {"ru", "русский", {"Воскресенье", "Понедельник", "Вторник", "Среда", "Четверг", "Пятница", "Суббота"}},
    {"pt", "português",
     {"Domingo", "Segunda-feira", "Terça-feira", "Quarta-feira", "Quinta-feira", "Sexta-feira", "Sábado"}},
}};

const ReminderVocabulary& findVocabulary(std::string_view code) noexcept {
  for (const auto& v : kVocabularies) {
    if (v.code == code) return v;
  }
  return kVocabularies[1];  // 默认回退 en
}

}  // namespace

std::string_view normalizeReminderLanguage(std::string_view locale_or_lang) noexcept {
  if (locale_or_lang.empty()) return "en";
  size_t sep = locale_or_lang.find_first_of("-_");
  std::string_view primary = (sep == std::string_view::npos) ? locale_or_lang : locale_or_lang.substr(0, sep);
  char low[8]{};
  const size_t n = primary.size() < 7 ? primary.size() : 7;
  for (size_t i = 0; i < n; ++i) {
    low[i] = static_cast<char>(std::tolower(static_cast<unsigned char>(primary[i])));
  }
  const std::string_view low_sv(low, n);
  for (const auto& v : kVocabularies) {
    if (v.code == low_sv) return v.code;
  }
  return "en";
}

std::string renderLatestReminderLine(int64_t now_epoch_ms, std::string_view language_code) {
  const std::time_t secs = static_cast<std::time_t>(now_epoch_ms / 1000);
  std::tm local_tm{};
#if defined(_WIN32)
  localtime_s(&local_tm, &secs);
#else
  localtime_r(&secs, &local_tm);
#endif
  const auto& vocab = findVocabulary(normalizeReminderLanguage(language_code));
  const int wday = (local_tm.tm_wday >= 0 && local_tm.tm_wday < 7) ? local_tm.tm_wday : 0;

  char date_buf[24]{};
  std::snprintf(date_buf, sizeof(date_buf), "%04d-%02d-%02d",
                local_tm.tm_year + 1900, local_tm.tm_mon + 1, local_tm.tm_mday);

  std::string out(date_buf);
  out.push_back(',');
  out.append(vocab.weekdays[static_cast<size_t>(wday)]);
  out.append(",,Web,");
  out.append(vocab.lang_name);
  return out;
}

llm::Message buildLatestReminderMessage(int64_t now_epoch_ms, std::string_view language_code) {
  const std::string line = renderLatestReminderLine(now_epoch_ms, language_code);
  llm::Message msg;
  msg.id = "msg-" + crypto::randomUuidV4();
  msg.role = llm::Message::Role::User;
  msg.content.push_back({llm::ContentBlock::Type::Text, "<system-reminder>\n" + line + "\n</system-reminder>"});
  msg.source = {
      {"kind", "latest-reminder"},
      {"form", "snapshot"},
      {"sections", nlohmann::json::array({{{"name", "latest-reminder"}, {"text", line}}})},
  };
  return msg;
}

bool isHumanUserMessage(const llm::Message& msg) noexcept {
  if (msg.role != llm::Message::Role::User) return false;
  if (!msg.source.is_object()) return true;
  auto it = msg.source.find("kind");
  if (it == msg.source.end() || !it->is_string()) return true;
  return it->get_ref<const std::string&>() == "user";
}

}  // namespace dsh::agent
