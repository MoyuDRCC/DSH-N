#include "agent/multi/cron_rrule.h"
#include "agent/multi/rrule_eval.h"
#include "agent/multi/schedule_service.h"
#include "agent/multi/tz_zoneinfo.h"
#include "agent/wakeup_driver.h"
#include "base/crypto.h"
#include "base/event_bus.h"
#include "base/utf.h"
#include "compat/storage_json.h"
#include "net/proxy_policy.h"
#include "net/url.h"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace {

int g_failures = 0;

#define CHECK(expr)                                                                         \
  do {                                                                                      \
    if (!(expr)) {                                                                          \
      std::cerr << "[FAIL] " << __FILE__ << ":" << __LINE__ << " -> " << #expr << '\n';     \
      ++g_failures;                                                                         \
    }                                                                                       \
  } while (0)

// RAII 临时目录守卫：确保测试完成后自动删除临时目录，不残留任何测试数据
struct ScopedTempDir {
  std::filesystem::path dir;
  ScopedTempDir() {
    dir = std::filesystem::temp_directory_path() /
          ("dsh-net-sched-test-" + dsh::crypto::randomUuidV4());
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
  }
  ~ScopedTempDir() {
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
  }
};

// 1. ProxyPolicy 环境变量优先级、CIDR / 域名后缀 NO_PROXY 与代理认证解析测试
void testProxyPolicyAndPublicIpBoundaries() {
  std::unordered_map<std::string, std::string> env;
  auto lookup = [&](std::string_view k) -> std::optional<std::string> {
    auto it = env.find(std::string(k));
    if (it == env.end()) return std::nullopt;
    return it->second;
  };
  dsh::net::ProxyPolicy policy(lookup);

  // 环回目标（localhost / *.localhost / 127.0.0.0/8 / ::1）无论配置何种代理恒定直连
  env["https_proxy"] = "http://proxy.corp.local:8080";
  env["http_proxy"] = "http://proxy.corp.local:8080";
  CHECK(!policy.selectFor(dsh::net::parseHttpUrl("http://localhost:3000/api").value()).has_value());
  CHECK(!policy.selectFor(dsh::net::parseHttpUrl("http://dev.localhost:5173/").value()).has_value());
  CHECK(!policy.selectFor(dsh::net::parseHttpUrl("http://127.45.67.89:9000/").value()).has_value());
  CHECK(!policy.selectFor(dsh::net::parseHttpUrl("http://[::1]:8080/").value()).has_value());

  // 变量大小写优先级（https_proxy > HTTPS_PROXY > all_proxy > ALL_PROXY）与 Basic 百分号解码
  env.clear();
  env["HTTPS_PROXY"] = "http://upper-proxy:8888";
  env["https_proxy"] = "http://dev%40team:s%3Aecret@lower-proxy:3128";
  auto p1 = policy.selectFor(dsh::net::parseHttpUrl("https://api.deepseek.com/v1").value());
  CHECK(p1.has_value());
  if (p1.has_value()) {
    CHECK(p1->host == "lower-proxy");
    CHECK(p1->port == 3128);
    const std::string expected_cred = "dev@team:s:ecret";
    const std::string expected_b64 = dsh::crypto::toBase64(
        std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(expected_cred.data()), expected_cred.size()));
    CHECK(p1->proxy_auth_header == "Basic " + expected_b64);
  }

  // 高优先级协议专属变量配置为不支持协议（如 socks4://）时直接忽略，绝不回退至 all_proxy
  env.clear();
  env["https_proxy"] = "socks4://127.0.0.1:1080";
  env["all_proxy"] = "http://fallback-proxy:8080";
  CHECK(!policy.selectFor(dsh::net::parseHttpUrl("https://api.deepseek.com/v1").value()).has_value());
  auto http_fb = policy.selectFor(dsh::net::parseHttpUrl("http://example.com/").value());
  CHECK(http_fb.has_value() && http_fb->host == "fallback-proxy");

  // no_proxy > NO_PROXY：测试域名后缀（.corp.io 匹配根域与子域但不误伤 evilcorp.io）、端口限定、IPv4/IPv6 CIDR
  env.clear();
  env["https_proxy"] = "http://egress.local:8080";
  env["http_proxy"] = "http://egress.local:8080";
  env["NO_PROXY"] = "*";  // 低优先级被小写 no_proxy 覆盖
  env["no_proxy"] = ".corp.io, svc.internal:8443, 10.20.0.0/16, 2001:db8:abcd::/48";

  CHECK(!policy.selectFor(dsh::net::parseHttpUrl("https://corp.io/").value()).has_value());
  CHECK(!policy.selectFor(dsh::net::parseHttpUrl("https://git.corp.io/").value()).has_value());
  CHECK(policy.selectFor(dsh::net::parseHttpUrl("https://evilcorp.io/").value()).has_value());

  CHECK(!policy.selectFor(dsh::net::parseHttpUrl("https://svc.internal:8443/").value()).has_value());
  CHECK(policy.selectFor(dsh::net::parseHttpUrl("https://svc.internal:443/").value()).has_value());

  CHECK(!policy.selectFor(dsh::net::parseHttpUrl("http://10.20.255.12/").value()).has_value());
  CHECK(policy.selectFor(dsh::net::parseHttpUrl("http://10.21.0.1/").value()).has_value());

  CHECK(!policy.selectFor(dsh::net::parseHttpUrl("http://[2001:db8:abcd:1::5]/").value()).has_value());
  CHECK(policy.selectFor(dsh::net::parseHttpUrl("http://[2001:db8:abce::1]/").value()).has_value());

  // SSRF 公网网段精确边界校验（CGNAT / RFC1918 / Benchmark / IPv4-mapped / NAT64）
  CHECK(dsh::net::isPublicIpLiteral("100.63.255.255"));
  CHECK(!dsh::net::isPublicIpLiteral("100.64.0.0"));
  CHECK(!dsh::net::isPublicIpLiteral("100.127.255.255"));
  CHECK(dsh::net::isPublicIpLiteral("100.128.0.0"));

  CHECK(dsh::net::isPublicIpLiteral("172.15.255.255"));
  CHECK(!dsh::net::isPublicIpLiteral("172.16.0.0"));
  CHECK(!dsh::net::isPublicIpLiteral("172.31.255.255"));
  CHECK(dsh::net::isPublicIpLiteral("172.32.0.0"));

  CHECK(!dsh::net::isPublicIpLiteral("198.18.0.1"));
  CHECK(!dsh::net::isPublicIpLiteral("198.19.255.254"));
  CHECK(dsh::net::isPublicIpLiteral("198.20.0.1"));

  CHECK(dsh::net::isPublicIpLiteral("::ffff:8.8.8.8"));
  CHECK(!dsh::net::isPublicIpLiteral("::ffff:192.168.0.1"));
  CHECK(dsh::net::isPublicIpLiteral("64:ff9b::1.1.1.1"));
  CHECK(!dsh::net::isPublicIpLiteral("64:ff9b::169.254.169.254"));
}

// 2. IANA 时区解析、夏令时春进缺口（Gap）与秋退重叠（Overlap）及远期年份校验
void testTimeZoneAndDstTransitions() {
  CHECK(dsh::agent::validateTimeZone("UTC").ok());
  CHECK(dsh::agent::validateTimeZone("Asia/Shanghai").ok());
  CHECK(dsh::agent::validateTimeZone("America/New_York").ok());
  CHECK(!dsh::agent::validateTimeZone("../etc/passwd").ok());
  CHECK(!dsh::agent::validateTimeZone("Mars/Olympus_Mons").ok());

  // 固定偏移时区往返测试（Asia/Shanghai UTC+8）
  auto sh_res = dsh::agent::localCivilToUtcMs(2026, 12, 2, 16, 30, 0, 250, "Asia/Shanghai");
  CHECK(sh_res.ok());
  CHECK(sh_res->kind == dsh::agent::LocalResolveKind::Resolved);
  CHECK(dsh::agent::formatCanonicalUtcIsoMs(sh_res->utc_ms) == "2026-12-02T08:30:00.250Z");
  CHECK(dsh::agent::formatZonedLocalIsoSeconds(sh_res->utc_ms, "Asia/Shanghai") ==
        "2026-12-02T16:30:00+08:00");

  // 美东夏令时春进缺口：2026-03-08 02:00 跳变至 03:00，02:30 本地时间不存在
  auto spring_gap = dsh::agent::localCivilToUtcMs(2026, 3, 8, 2, 30, 0, 0, "America/New_York");
  CHECK(spring_gap.ok());
  CHECK(spring_gap->kind == dsh::agent::LocalResolveKind::NonexistentGap);

  // 美东夏令时秋退重叠：2026-11-01 01:30 出现两次（EDT -04:00 与 EST -05:00），规范要求取较早瞬时（05:30Z）
  auto fall_overlap = dsh::agent::localCivilToUtcMs(2026, 11, 1, 1, 30, 0, 0, "America/New_York");
  CHECK(fall_overlap.ok());
  CHECK(fall_overlap->kind == dsh::agent::LocalResolveKind::Resolved);
  CHECK(dsh::agent::formatCanonicalUtcIsoMs(fall_overlap->utc_ms) == "2026-11-01T05:30:00.000Z");

  // 远期年份（2042 年，覆盖 Linux slim TZif POSIX 尾规则区间）：2042-07-04 为 EDT (-04:00)
  auto future_summer = dsh::agent::localCivilToUtcMs(2042, 7, 4, 12, 0, 0, 0, "America/New_York");
  CHECK(future_summer.ok() && future_summer->kind == dsh::agent::LocalResolveKind::Resolved);
  auto zt = dsh::agent::utcMsToZonedLocal(future_summer->utc_ms, "America/New_York");
  CHECK(zt.ok() && zt->utc_offset_sec == -4 * 3600 && zt->hour == 12);
}

// 3. RFC 5545 RRULE 求值器（月末工作日 BYSETPOS、闰年 2 月 29 日跨世纪快进、YEARLY BYDAY 序数）
void testRRuleEvaluatorEdgeCases() {
  // 场景 A：每月最后一个工作日（2026-05-31 是周日，故 5 月最后工作日为 2026-05-29 周五）
  const int64_t pivot_may = dsh::agent::parseStrictOffsetInstantMs("2026-05-15T00:00:00Z").value();
  const std::string rrule_last_weekday =
      "DTSTART;TZID=UTC:20260130T090000\n"
      "RRULE:FREQ=MONTHLY;BYDAY=MO,TU,WE,TH,FR;BYSETPOS=-1";
  auto ev_wd = dsh::agent::detail::parseAndEvaluateRRule(rrule_last_weekday, pivot_may);
  CHECK(ev_wd.ok());
  if (ev_wd.ok()) {
    CHECK(ev_wd->latest_le.has_value() &&
          dsh::agent::formatCanonicalUtcIsoMs(*ev_wd->latest_le) == "2026-04-30T09:00:00.000Z");
    CHECK(ev_wd->first_gt.has_value() &&
          dsh::agent::formatCanonicalUtcIsoMs(*ev_wd->first_gt) == "2026-05-29T09:00:00.000Z");
  }

  // 场景 B：闰日每 4 年重复（2096-02-29 之后 2100 年非闰年，应跨越 8 年在 2104-02-29 触发）
  const int64_t pivot_2098 = dsh::agent::parseStrictOffsetInstantMs("2098-06-01T00:00:00Z").value();
  const std::string rrule_leap =
      "DTSTART:20240229T080000Z\n"
      "RRULE:FREQ=YEARLY;INTERVAL=4;BYMONTH=2;BYMONTHDAY=29";
  auto ev_leap = dsh::agent::detail::parseAndEvaluateRRule(rrule_leap, pivot_2098);
  CHECK(ev_leap.ok());
  if (ev_leap.ok()) {
    CHECK(ev_leap->latest_le.has_value() &&
          dsh::agent::formatCanonicalUtcIsoMs(*ev_leap->latest_le) == "2096-02-29T08:00:00.000Z");
    CHECK(ev_leap->first_gt.has_value() &&
          dsh::agent::formatCanonicalUtcIsoMs(*ev_leap->first_gt) == "2104-02-29T08:00:00.000Z");
  }

  // 场景 C：FREQ=YEARLY 且未指定 BYMONTH 时的全年负向 BYDAY 序数（-1FR：每年最后一个周五；2026-12-25 是周五）
  const int64_t pivot_oct = dsh::agent::parseStrictOffsetInstantMs("2026-10-01T00:00:00Z").value();
  const std::string rrule_yr_byday =
      "DTSTART:20250101T100000Z\n"
      "RRULE:FREQ=YEARLY;BYDAY=-1FR";
  auto ev_yr = dsh::agent::detail::parseAndEvaluateRRule(rrule_yr_byday, pivot_oct);
  CHECK(ev_yr.ok());
  if (ev_yr.ok()) {
    CHECK(ev_yr->first_gt.has_value() &&
          dsh::agent::formatCanonicalUtcIsoMs(*ev_yr->first_gt) == "2026-12-25T10:00:00.000Z");
  }
}

// 4. Cron / Skip-to-Latest 追赶与 ScheduleService 磁盘重启补跑合并及 CAS 编辑测试
class MockWakeupDriver final : public dsh::agent::ISessionWakeupDriver {
public:
  struct DeliveredItem {
    std::string session_id;
    std::string text;
    nlohmann::json source;
  };

  dsh::Result<dsh::agent::WakeupDeliveryOutcome> wakeSession(
      std::string_view session_id,
      std::string text,
      nlohmann::json source,
      dsh::agent::InboxTarget /*target*/) override {
    std::scoped_lock lk(mu);
    const std::string mid = "msg-" + std::to_string(++seq);
    delivered.push_back(DeliveredItem{std::string(session_id), std::move(text), std::move(source)});
    return dsh::agent::WakeupDeliveryOutcome{std::string(session_id), mid};
  }

  dsh::Result<dsh::agent::WakeupDeliveryOutcome> wakeOrCreateSession(
      std::string_view reserved_session_id,
      const std::optional<std::string>& /*cwd*/,
      const std::optional<std::string>& /*agent_preset*/,
      std::string /*session_title*/,
      std::string text,
      nlohmann::json source) override {
    std::scoped_lock lk(mu);
    const std::string sid = reserved_session_id.empty()
                                ? ("created-" + std::to_string(++seq))
                                : std::string(reserved_session_id);
    const std::string mid = "msg-" + std::to_string(++seq);
    delivered.push_back(DeliveredItem{sid, std::move(text), std::move(source)});
    return dsh::agent::WakeupDeliveryOutcome{sid, mid};
  }

  void notifyBackgroundJobExited(std::string_view, std::string_view, int, std::string_view, std::string_view) override {}
  void onJobOutputRead(std::string_view, std::string_view, bool) override {}

  std::mutex mu;
  int seq = 0;
  std::vector<DeliveredItem> delivered;
};

void testScheduleCatchupCoalescingAndCas() {
  const int64_t t0 = dsh::agent::parseStrictOffsetInstantMs("2026-06-01T00:00:00Z").value();

  // 验证 Every 规则离线跨越 10 个周期后的 Skip-to-Latest（仅补跑最近一次到期点并推进至下一未来点）
  auto every_rec = dsh::agent::buildScheduleTimingRecord(
      "t_every", "Heartbeat", "check health",
      nlohmann::json{{"kind", "every"}, {"every_seconds", 300}}, t0);
  CHECK(every_rec.ok());
  const int64_t decision_ms = t0 + 3000 * 1000LL + 42'000LL;  // 50m42s 后恢复
  auto step_res = dsh::agent::resolveScheduleOccurrence(*every_rec, decision_ms);
  CHECK(step_res.ok());
  if (step_res.ok()) {
    CHECK(step_res->occurrence_ms == t0 + 3000 * 1000LL);
    CHECK(step_res->next_scheduled_ms.has_value() &&
          *step_res->next_scheduled_ms == t0 + 3300 * 1000LL);
  }

  // 验证超界秒数防溢出拦截
  CHECK(!dsh::agent::buildScheduleTimingRecord(
             "t_overflow", "Bad", "p",
             nlohmann::json{{"kind", "after"}, {"after_seconds", 999999999999LL}}, t0)
             .ok());

  // 构造磁盘已有两条同会话过期任务，验证 ScheduleService 重启加载后自动合并为单条批量提醒投递
  ScopedTempDir tmp;
  const int64_t now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                             std::chrono::system_clock::now().time_since_epoch())
                             .count();
  const int64_t created_1_ms = now_ms - 180'000;
  const int64_t created_2_ms = now_ms - 150'000;
  const int64_t created_3_ms = now_ms - 120'000;
  const std::string past_1 = dsh::agent::formatCanonicalUtcIsoMs(created_1_ms);
  const std::string past_2 = dsh::agent::formatCanonicalUtcIsoMs(created_2_ms);
  const std::string past_3 = dsh::agent::formatCanonicalUtcIsoMs(created_3_ms);

  auto rec1 = dsh::agent::buildScheduleTimingRecord(
      "sch_due_1", "Once Sync", "Summarize overnight alerts",
      {{"kind", "after"}, {"after_seconds", 60}}, created_1_ms);
  auto rec2 = dsh::agent::buildScheduleTimingRecord(
      "sch_due_2", "Metrics Digest", "Check error budget",
      {{"kind", "every"}, {"every_seconds", 60}}, created_2_ms);
  auto rec3 = dsh::agent::buildScheduleTimingRecord(
      "sch_due_3", "Queue Health", "Check backlog depth",
      {{"kind", "every"}, {"every_seconds", 60}}, created_3_ms);
  CHECK(rec1.ok() && rec2.ok() && rec3.ok());
  if (!rec1 || !rec2 || !rec3) return;

  dsh::compat::JsonUnitDocument doc;
  doc.name = "schedule";
  doc.version = 2;
  doc.tables["tasks"]["sch_due_1"] = {
      {"record", rec1->toStorageJson()},
      {"target", {{"kind", "session"}, {"sessionId", "sess-once"}}},
      {"involvedSessionIds", nlohmann::json::array({"sess-once"})},
      {"status", "active"},
      {"createdAt", past_1},
      {"updatedAt", past_1},
  };
  doc.tables["tasks"]["sch_due_2"] = {
      {"record", rec2->toStorageJson()},
      {"target", {{"kind", "session"}, {"sessionId", "sess-alpha"}}},
      {"involvedSessionIds", nlohmann::json::array({"sess-alpha"})},
      {"status", "active"},
      {"createdAt", past_2},
      {"updatedAt", past_2},
  };
  doc.tables["tasks"]["sch_due_3"] = {
      {"record", rec3->toStorageJson()},
      {"target", {{"kind", "session"}, {"sessionId", "sess-alpha"}}},
      {"involvedSessionIds", nlohmann::json::array({"sess-alpha"})},
      {"status", "active"},
      {"createdAt", past_3},
      {"updatedAt", past_3},
  };
  CHECK(dsh::compat::saveSingleJsonUnit(tmp.dir, doc).ok());

  auto bus = std::make_shared<dsh::EventBus>();
  auto driver = std::make_shared<MockWakeupDriver>();
  dsh::agent::ScheduleService svc(tmp.dir, bus);
  svc.bindWakeupDriver(driver);
  svc.loadFromDisk("sess-alpha");

  // 等待后台定时器完成 500ms 周期批次合并、单次任务独立投递与落盘状态提交
  for (int i = 0; i < 60; ++i) {
    size_t delivered_cnt = 0;
    {
      std::scoped_lock lk(driver->mu);
      delivered_cnt = driver->delivered.size();
    }
    auto v1 = svc.view("sch_due_1");
    if (delivered_cnt >= 2 && v1.has_value() && v1->finished) break;
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
  }

  {
    std::scoped_lock lk(driver->mu);
    CHECK(driver->delivered.size() == 2);
    bool saw_alpha_batch = false;
    bool saw_once_single = false;
    for (const auto& msg : driver->delivered) {
      if (msg.session_id == "sess-alpha") {
        saw_alpha_batch = (msg.text.find("[SCHEDULE REMINDER BATCH]") != std::string::npos &&
                           msg.text.find("sch_due_2") != std::string::npos &&
                           msg.text.find("sch_due_3") != std::string::npos);
      } else if (msg.session_id == "sess-once") {
        saw_once_single = (msg.text.find("[SCHEDULE REMINDER]") != std::string::npos &&
                           msg.text.find("sch_due_1") != std::string::npos);
      }
    }
    CHECK(saw_alpha_batch);
    CHECK(saw_once_single);
  }

  // 验证一次性任务已转为 ended，周期任务推进至未来并支持 CAS 编辑乐观锁校验
  auto r1 = svc.view("sch_due_1");
  auto r2 = svc.view("sch_due_2");
  auto r3 = svc.view("sch_due_3");
  CHECK(r1.has_value() && r1->finished && r1->runs_done == 1);
  CHECK(r2.has_value() && !r2->finished && r2->timing.scheduled_at_ms > now_ms);
  CHECK(r3.has_value() && !r3->finished && r3->timing.scheduled_at_ms > now_ms);

  if (r2.has_value()) {
    dsh::agent::ScheduleService::EditPatch stale_patch;
    stale_patch.title = "Mismatch CAS";
    stale_patch.expected_updated_at = "1999-01-01T00:00:00.000Z";
    auto bad_edit = svc.edit("sch_due_2", stale_patch);
    CHECK(!bad_edit.ok());

    dsh::agent::ScheduleService::EditPatch valid_patch;
    valid_patch.paused = true;
    valid_patch.expected_updated_at = r2->updated_at_iso;
    auto ok_edit = svc.edit("sch_due_2", valid_patch);
    CHECK(ok_edit.ok() && ok_edit->has_value() && (*ok_edit)->paused);
  }

  // 刚投递的周期任务在最小 60s 冷却期内再次 runNow 必须返回 schedule_execution_pending
  auto cooled_res = svc.runNow("sch_due_2");
  CHECK(!cooled_res.ok() && cooled_res.error().code == "schedule_execution_pending");

  // 新建尚未投递过的任务可立即手动 runNow，且 deleteInactive 能清除已结束任务
  auto fresh = svc.createTyped(
      "Manual Check", "Run manual check now",
      {{"kind", "every"}, {"every_seconds", 300}},
      dsh::agent::ScheduleTargetSpec{"session", "sess-manual", std::nullopt, std::nullopt},
      "sess-manual");
  CHECK(fresh.ok());
  if (fresh.ok()) {
    auto manual_res = svc.runNow(fresh->id);
    CHECK(manual_res.ok());
    auto hist = svc.history(fresh->id, 10);
    CHECK(hist.ok() && hist->records.size() == 1 && hist->records[0].prompt == "Run manual check now");
  }
  {
    std::scoped_lock lk(driver->mu);
    CHECK(driver->delivered.size() == 3);
  }
  CHECK(svc.deleteInactive() == 1);
  CHECK(!svc.view("sch_due_1").has_value());

  svc.stop();
}

}  // namespace

int main() {
  testProxyPolicyAndPublicIpBoundaries();
  testTimeZoneAndDstTransitions();
  testRRuleEvaluatorEdgeCases();
  testScheduleCatchupCoalescingAndCas();

  if (g_failures == 0) {
    std::cout << "[PASS] All network proxy & schedule engine tests passed!\n";
    return 0;
  }
  std::cerr << "[FAIL] " << g_failures << " assertion(s) failed.\n";
  return 1;
}
