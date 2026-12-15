#include "ui/views/schedules/schedule_artwork.h"
#include "ui/views/schedules/schedule_format.h"

#include "el/gfx/svg_doc.h"

#include <cstdio>
#include <string>
#include <unordered_map>

namespace dsh::ui {

namespace {

std::string replaceAll(std::string text, std::string_view from, std::string_view to) {
  size_t pos = 0;
  while ((pos = text.find(from, pos)) != std::string::npos) {
    text.replace(pos, from.size(), to);
    pos += to.size();
  }
  return text;
}

std::string colorToHexRgb(el::Color c) {
  char buf[16]{};
  std::snprintf(buf, sizeof(buf), "#%02X%02X%02X",
                static_cast<unsigned>(c.r()), static_cast<unsigned>(c.g()), static_cast<unsigned>(c.b()));
  return buf;
}

const el::SvgDocument& cachedScheduleSvg(const std::string& cache_key, std::string_view xml) {
  static std::unordered_map<std::string, el::SvgDocument> s_docs;
  auto it = s_docs.find(cache_key);
  if (it != s_docs.end()) return it->second;
  el::SvgDocument doc;
  el::SvgDocument::parse(xml, &doc);
  auto [ins, _] = s_docs.emplace(cache_key, std::move(doc));
  return ins->second;
}

constexpr std::string_view kEmptyIllustrationTemplate = R"SVG(
<svg width="170" height="170" viewBox="0 0 170 170" fill="none" xmlns="http://www.w3.org/2000/svg">
  <path d="M163.819 97.9382C163.819 126.572 144.48 135.329 115.847 135.329C87.2129 135.329 60.1276 126.572 60.1276 97.9382C60.1276 69.3047 101.003 46.0927 129.637 46.0927C158.27 46.0927 163.819 69.3047 163.819 97.9382Z" fill="__BG__"/>
  <path d="M9.49521 88.6735C20.8278 111.218 39.5801 110.429 62.2137 99.0519C84.8474 87.6748 102.791 70.018 91.4589 47.4731C80.1263 24.9282 38.6291 22.8935 15.9955 34.2706C-6.63818 45.6478 -1.83735 66.1286 9.49521 88.6735Z" fill="__BG__"/>
  <path d="M25.2636 34.442C24.727 29.8132 28.0445 25.6258 32.6733 25.0893L101.373 17.126C106.002 16.5895 110.189 19.9069 110.726 24.5358L120.107 105.466C120.643 110.095 117.326 114.282 112.697 114.818L43.9972 122.782C39.3684 123.318 35.181 120.001 34.6445 115.372L25.2636 34.442Z" fill="__BACKING__"/>
  <path d="M40.169 25.1368C40.169 20.477 43.9466 16.6995 48.6064 16.6995H117.766C122.426 16.6995 126.204 20.477 126.204 25.1368V106.609C126.204 111.268 122.426 115.046 117.766 115.046H48.6064C43.9466 115.046 40.169 111.268 40.169 106.609V25.1368Z" fill="__SURFACE__"/>
  <path d="M110.258 44.9883V50.3516H72.0831V44.9883H110.258Z" fill="__DETAIL__"/>
  <path d="M110.258 63.2803V68.6436H72.0831V63.2803H110.258Z" fill="__DETAIL__"/>
  <path d="M91.171 81.5713V86.9346H72.0831V81.5713H91.171Z" fill="__DETAIL__"/>
  <path d="M56.1124 43.4998H64.0964V51.4838H56.1124V43.4998Z" fill="__DETAIL__"/>
  <path d="M56.1124 61.97H64.0964V69.954H56.1124V61.97Z" fill="__DETAIL__"/>
  <path d="M56.1124 80.2607H64.0964V88.2448H56.1124V80.2607Z" fill="__DETAIL__"/>
  <path d="M126.205 148.002C126.205 149.615 105.321 150.923 79.5592 150.923C53.7973 150.923 32.9132 149.615 32.9132 148.002C32.9132 146.388 53.7973 145.08 79.5592 145.08C105.321 145.08 126.205 146.388 126.205 148.002Z" fill="__SHADOW__"/>
  <path d="M13.1544 119.318C14.7101 119.318 16.2657 119.43 17.8214 119.656L18.3399 119.737V120.238L17.8214 120.319C16.2657 120.545 14.7101 120.657 13.1544 120.657C11.5986 120.657 10.0423 120.545 8.48643 120.319L7.96787 120.238V119.737L8.48643 119.656C10.0423 119.43 11.5986 119.318 13.1544 119.318Z" fill="__DETAIL__"/>
  <path d="M125.197 2.96338C126.287 2.96338 127.378 3.076 128.468 3.30225L128.831 3.38232V3.88428L128.468 3.96436C127.378 4.1906 126.287 4.30322 125.197 4.30322C124.108 4.30319 123.018 4.19057 121.928 3.96436L121.565 3.88428V3.38232L121.928 3.30225C123.018 3.07603 124.108 2.96341 125.197 2.96338Z" fill="__DETAIL__"/>
  <path d="M145.187 32.6399C146.742 32.6399 148.298 32.7525 149.854 32.9788L150.372 33.0588V33.5608L149.854 33.6409C148.298 33.8671 146.742 33.9797 145.187 33.9797C143.631 33.9797 142.074 33.8671 140.519 33.6409L140 33.5608V33.0588L140.519 32.9788C142.074 32.7525 143.631 32.6399 145.187 32.6399Z" fill="__DETAIL__"/>
  <path d="M12.4776 119.987C12.4777 118.431 12.5903 116.875 12.8165 115.32L12.8966 114.801H13.3985L13.4786 115.32C13.7048 116.875 13.8175 118.431 13.8175 119.987C13.8175 121.542 13.7049 123.099 13.4786 124.654L13.3985 125.173H12.8966L12.8165 124.654C12.5903 123.099 12.4776 121.542 12.4776 119.987Z" fill="__DETAIL__"/>
  <path d="M124.522 3.63379C124.522 2.54381 124.634 1.45326 124.86 0.363281L124.941 0H125.442L125.523 0.363281C125.749 1.45326 125.861 2.54381 125.861 3.63379C125.861 4.72362 125.749 5.81349 125.523 6.90332L125.442 7.2666H124.941L124.86 6.90332C124.634 5.81349 124.522 4.72362 124.522 3.63379Z" fill="__DETAIL__"/>
  <path d="M144.509 33.3101C144.509 31.7544 144.622 30.1987 144.848 28.6431L144.928 28.1245H145.43L145.51 28.6431C145.736 30.1987 145.849 31.7544 145.849 33.3101C145.849 34.8659 145.736 36.4222 145.51 37.978L145.43 38.4966H144.928L144.848 37.978C144.622 36.4222 144.509 34.8659 144.509 33.3101Z" fill="__DETAIL__"/>
  <path d="M149.05 98.8527C149.05 112.66 137.857 123.853 124.05 123.853C110.242 123.853 99.0496 112.66 99.0496 98.8527C99.0496 85.0455 110.242 73.8527 124.05 73.8527C137.857 73.8527 149.05 85.0455 149.05 98.8527Z" fill="__DETAIL__"/>
  <path d="M144.192 98.8529C144.192 109.978 135.174 118.997 124.049 118.997C112.923 118.997 103.905 109.978 103.905 98.8529C103.905 87.7278 112.923 78.709 124.049 78.709C135.174 78.709 144.192 87.7278 144.192 98.8529Z" fill="__INSET__"/>
  <path d="M125.124 86.7281L125.123 99.2824L134.923 104.132L132.824 108.375L122.76 103.395C121.309 102.677 120.39 101.197 120.39 99.5782L120.389 86.7275L125.124 86.7281Z" fill="__DETAIL__"/>
</svg>)SVG";

std::string_view recommendationGlyphBody(std::string_view rec_id) {
  if (rec_id == "dailyBrief") {
    return R"(<path fill="__ACCENT__" fill-opacity="0.16" d="M5 14A5 5 0 0 1 15 14Z"/><path d="M2.5 14H17.5"/><path d="M6.5 17H13.5"/><path d="M10 4.75V6.75"/><path d="M3.92 7.92L5.19 9.19"/><path d="M16.08 7.92L14.81 9.19"/>)";
  }
  if (rec_id == "weeklyReview") {
    return R"(<path fill="__ACCENT__" fill-opacity="0.16" d="M5 4.5H15A2 2 0 0 1 17 6.5V15A2 2 0 0 1 15 17H5A2 2 0 0 1 3 15V6.5A2 2 0 0 1 5 4.5Z"/><path d="M3 8.5H17"/><path d="M7 2.75V6"/><path d="M13 2.75V6"/><path d="M7.5 12.75L9.25 14.5L12.75 11"/>)";
  }
  if (rec_id == "issueScan") {
    return R"(<circle fill="__ACCENT__" fill-opacity="0.16" cx="10" cy="10" r="7"/><circle cx="10" cy="10" r="1.75" fill="__ACCENT__" stroke="none"/>)";
  }
  if (rec_id == "pluginCompat") {
    return R"(<path fill="__ACCENT__" fill-opacity="0.16" d="M4.5 6.5H7A2 2 0 1 1 11 6.5H13.5A1 1 0 0 1 14.5 7.5V10A2 2 0 1 1 14.5 14V16.5A1 1 0 0 1 13.5 17.5H4.5A1 1 0 0 1 3.5 16.5V7.5A1 1 0 0 1 4.5 6.5Z"/><path d="M6.5 12.25L8.25 14L11.5 10.5"/>)";
  }
  if (rec_id == "topicTracking") {
    return R"(<path fill="__ACCENT__" fill-opacity="0.16" d="M4.5 3.5H15.5A2 2 0 0 1 17.5 5.5V14.5A2 2 0 0 1 15.5 16.5H4.5A2 2 0 0 1 2.5 14.5V5.5A2 2 0 0 1 4.5 3.5Z"/><path fill="__ACCENT__" fill-opacity="0.16" d="M5.5 6.75H9.25V10.25H5.5Z"/><path d="M11.75 7H14.5"/><path d="M11.75 10H14.5"/><path d="M5.5 13.25H14.5"/>)";
  }
  if (rec_id == "branchCleanup") {
    return R"(<circle fill="__ACCENT__" fill-opacity="0.16" cx="6" cy="4.5" r="2"/><circle fill="__ACCENT__" fill-opacity="0.16" cx="6" cy="15.5" r="2"/><circle fill="__ACCENT__" fill-opacity="0.16" cx="14" cy="6.5" r="2"/><path d="M6 6.5V13.5"/><path d="M14 8.5V9A4.5 4.5 0 0 1 9.5 13.5H6"/>)";
  }
  if (rec_id == "weather") {
    return R"(<path d="M10.43 8.12A3 3 0 1 0 6.62 10.37"/><path d="M7.5 1.9V3.1"/><path d="M1.9 7.5H3.1"/><path d="M3.54 3.54L4.39 4.39"/><path d="M11.46 3.54L10.61 4.39"/><path d="M3.54 11.46L4.39 10.61"/><path fill="__ACCENT__" fill-opacity="0.16" d="M7 16.5H14.5A3 3 0 0 0 14.5 10.5A4.5 4.5 0 0 0 6.2 12.4A2.1 2.1 0 0 0 7 16.5Z"/>)";
  }
  return R"(<path d="M7.5 10H12.5"/><path fill="__ACCENT__" fill-opacity="0.16" d="M6 4.5H7.5V15.5H6A1.5 1.5 0 0 1 4.5 14V6A1.5 1.5 0 0 1 6 4.5Z"/><path fill="__ACCENT__" fill-opacity="0.16" d="M14 4.5H12.5V15.5H14A1.5 1.5 0 0 0 15.5 14V6A1.5 1.5 0 0 0 14 4.5Z"/><path d="M4.5 7H3A1 1 0 0 0 2 8V12A1 1 0 0 0 3 13H4.5"/><path d="M15.5 7H17A1 1 0 0 1 18 8V12A1 1 0 0 1 17 13H15.5"/>)";
}

}  // namespace

el::Color scheduleIllustrationBg(bool dark) noexcept {
  return dark ? el::Color(0xFF2C2C2Eu) : el::Color(0xFFF5F7FAu);
}

void renderScheduleEmptyIllustration(bool dark, float size) {
  const std::string key = dark ? "sched_empty_dark" : "sched_empty_light";
  std::string xml(kEmptyIllustrationTemplate);
  if (dark) {
    xml = replaceAll(std::move(xml), "__BG__", "#2C2C2E");
    xml = replaceAll(std::move(xml), "__BACKING__", "#43454A");
    xml = replaceAll(std::move(xml), "__SURFACE__", "#61666B");
    xml = replaceAll(std::move(xml), "__DETAIL__", "#81858C");
    xml = replaceAll(std::move(xml), "__INSET__", "#43454A");
    xml = replaceAll(std::move(xml), "__SHADOW__", "#43454A");
  } else {
    xml = replaceAll(std::move(xml), "__BG__", "#F5F7FA");
    xml = replaceAll(std::move(xml), "__BACKING__", "#CAD2DB");
    xml = replaceAll(std::move(xml), "__SURFACE__", "#EDF0F4");
    xml = replaceAll(std::move(xml), "__DETAIL__", "#CAD2DB");
    xml = replaceAll(std::move(xml), "__INSET__", "#EDF0F4");
    xml = replaceAll(std::move(xml), "__SHADOW__", "#EDF0F4");
  }
  const el::SvgDocument& doc = cachedScheduleSvg(key, xml);
  el::ui::PaintBoxProps pb;
  pb.paint = [&doc](el::Canvas& cv, const el::Rect& r) {
    doc.paint(cv, r, el::Color(0u));
  };
  el::ui::PaintBox(pb, el::Mod().fixedWidth(size).fixedHeight(size));
}

void renderScheduleRecommendationGlyph(std::string_view rec_id, float size, el::Color accent) {
  const std::string hex = colorToHexRgb(accent);
  const std::string key = "sched_rec_" + std::string(rec_id) + "_" + hex;
  std::string xml =
      "<svg width=\"20\" height=\"20\" viewBox=\"0 0 20 20\" fill=\"none\" stroke=\"" + hex +
      "\" stroke-width=\"1.25\" stroke-linecap=\"round\" stroke-linejoin=\"round\" xmlns=\"http://www.w3.org/2000/svg\">";
  xml += replaceAll(std::string(recommendationGlyphBody(rec_id)), "__ACCENT__", hex);
  xml += "</svg>";
  const el::SvgDocument& doc = cachedScheduleSvg(key, xml);
  el::ui::PaintBoxProps pb;
  pb.paint = [&doc](el::Canvas& cv, const el::Rect& r) {
    doc.paint(cv, r, el::Color(0u));
  };
  el::ui::PaintBox(pb, el::Mod().fixedWidth(size).fixedHeight(size));
}

const std::vector<ScheduleRecommendationItem>& officialScheduleRecommendations() {
  static const std::vector<ScheduleRecommendationItem> kItems = {
      {"dailyBrief",
       L"每日简报", L"Daily brief",
       L"汇总工作区最近的变化和待跟进的事，列出今天先做什么。",
       L"Recent changes in the workspace and what needs follow-up, with what to do first today.",
       L"工作日 9:00", L"Weekdays at 9:00",
       L"创建一个名为「每日简报」的自动化任务：每个工作日 9:00 查看当前工作区过去 24 小时的变化，列出需要我跟进的事和今天先做的事；工作区是代码仓库时，也看新提交、待我评审的 PR 和失败的 CI。",
       L"Create an automation task named \"Daily brief\": every weekday at 9:00, review the last 24 hours of changes in the current workspace and list what needs my follow-up and what to do first today; when the workspace is a code repository, also cover new commits, pull requests awaiting my review, and failing CI."},
      {"weeklyReview",
       L"每周回顾", L"Weekly review",
       L"回顾自己这周在工作区做的事，列出没收尾的事和下周先做什么。",
       L"Your work in the workspace this week, with loose ends and what to do first next week.",
       L"周五 16:00", L"Fridays at 16:00",
       L"创建一个名为「每周回顾」的自动化任务：每周五 16:00 回顾我这一周在当前工作区做了什么，列出还没收尾的事和下周先做的事；工作区是代码仓库时，只看我这周的提交，以及我提的、这周合入或还开着的 PR。只在这里汇总，不改工作区里的文件。",
       L"Create an automation task named \"Weekly review\": every Friday at 16:00, review what I did in the current workspace this week and list what is still unfinished and what to do first next week; when the workspace is a code repository, look only at my commits this week and the pull requests I opened that were merged this week or are still open. Summarize here only; do not change files in the workspace."},
      {"issueScan",
       L"Issue 扫描", L"Issue scan",
       L"把新开的 issue 分成 bug、需求、提问，标出重复的和需要回复的。",
       L"Sort new issues into bugs, requests, and questions, and flag duplicates and ones that need a reply.",
       L"工作日 10:00", L"Weekdays at 10:00",
       L"创建一个名为「Issue 扫描」的自动化任务：每个工作日 10:00 扫描当前工作区仓库新开的 issue，分成 bug、需求、提问，标出重复的和需要我回复的，只在这里汇总，不在 GitHub 上回复。",
       L"Create an automation task named \"Issue scan\": every weekday at 10:00, scan new issues in the current workspace repository, sort them into bugs, requests, and questions, and flag duplicates and ones that need my reply. Summarize here only; do not reply on GitHub."},
      {"pluginCompat",
       L"插件兼容检查", L"Plugin compatibility check",
       L"DSH 出新版本时，检查已装的插件和自己做的插件要不要改。",
       L"When a new DSH version ships, check whether installed and self-made plugins need changes.",
       L"每天 10:00", L"Daily at 10:00",
       L"创建一个名为「插件兼容检查」的自动化任务：每天 10:00 检查 DSH 有没有新版本；有的话读这个版本的升级指引，逐个检查我装的非官方插件和自己做的插件会不会受影响，列出要改的地方和改法。",
       L"Create an automation task named \"Plugin compatibility check\": every day at 10:00, check whether a new DSH version is available; if so, read its upgrade guide, check whether each non-official or self-made plugin I have installed is affected, and list what to change and how."},
      {"topicTracking",
       L"主题和论文追踪", L"Topic and paper tracking",
       L"搜索关注主题的新消息和 arXiv 新论文，各列几条要点。",
       L"Search for news and new arXiv papers on chosen topics and list the key points.",
       L"每天 9:00", L"Daily at 9:00",
       L"创建一个名为「主题和论文追踪」的自动化任务：每天 9:00 搜索我关注主题的新消息和 arXiv 新论文，各列几条要点。创建前先问我主题、关键词和来源。",
       L"Create an automation task named \"Topic and paper tracking\": every day at 9:00, search for new articles and arXiv papers on the topics I follow and list a few key points for each. Before creating it, ask me for the topics, keywords, and sources."},
      {"branchCleanup",
       L"分支和 worktree 清理", L"Branch and worktree cleanup",
       L"列出 PR 已合并或关闭的本地分支和 worktree，确认后再删。",
       L"List local branches and worktrees whose pull requests merged or closed, and delete them after confirmation.",
       L"周五 17:00", L"Fridays at 17:00",
       L"创建一个名为「分支和 worktree 清理」的自动化任务：每周五 17:00 列出当前工作区里 PR 已合并或关闭的本地分支和 worktree，我确认后再删。",
       L"Create an automation task named \"Branch and worktree cleanup\": every Friday at 17:00, list local branches and worktrees in the current workspace whose pull requests are merged or closed, and delete them only after I confirm."},
      {"weather",
       L"天气和出行", L"Weather and travel",
       L"今天和接下来三天的天气，要带伞或加衣时提一句。",
       L"Weather for today and the next three days, with a note when an umbrella or warmer clothes are needed.",
       L"每天 7:30", L"Daily at 7:30",
       L"创建一个名为「天气和出行」的自动化任务：每天 7:30 告诉我所在城市今天和接下来三天的天气，要带伞、加衣或出行受影响时单独提一句。创建前先问我城市。",
       L"Create an automation task named \"Weather and travel\": every day at 7:30, tell me the weather in my city for today and the next three days, and call out when I should bring an umbrella, dress warmer, or expect travel disruption. Before creating it, ask me for my city."},
      {"workout",
       L"一周运动计划", L"Weekly workout plan",
       L"按目标和每周能练的日子排好下周的运动计划。",
       L"Plan next week's workouts around your goals and training days.",
       L"周日 20:00", L"Sundays at 20:00",
       L"创建一个名为「一周运动计划」的自动化任务：每周日 20:00 按我的目标和每周能练的日子排好下周的运动计划，运行时不再问我。创建前先问我目标、每周能练几天、哪几天有空、在哪练。",
       L"Create an automation task named \"Weekly workout plan\": every Sunday at 20:00, plan my workouts for next week around my goals and the days I can train, without asking me anything when it runs. Before creating it, ask me about my goals, how many days a week I can train, which days I am free, and where I train."},
  };
  return kItems;
}

}  // namespace dsh::ui
