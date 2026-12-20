#pragma once

#include "base/result.h"

#include <nlohmann/json.hpp>

#include <cstdint>
#include <initializer_list>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace dsh::compat::migration_detail {

using Json = nlohmann::json;

// JS Number.MAX_SAFE_INTEGER：原版 sessionFormatCount/SafeInteger 的上界
inline constexpr int64_t kMaxSafeInteger = 9007199254740991LL;

// 迁移在阶段内部以异常短路，由 migrateSessionToV4 统一转成 Error；
// 这样各字段校验保持可读的线性结构，也不会产生半截输出。
struct MigrationFailure {
  Error error;
};
[[noreturn]] void failMalformed(std::string message);
[[noreturn]] void failUnsupported(std::string message);

bool isObject(const Json& v) noexcept;
std::optional<int64_t> asSafeInteger(const Json& v) noexcept;
// 非负安全整数（原版 sessionFormatCount 语义）
std::optional<int64_t> asCount(const Json& v) noexcept;
std::optional<std::string> asString(const Json& v);

const Json& requireObjectMember(const Json& obj, const char* key, const std::string& label);
Json& requireObjectMember(Json& obj, const char* key, const std::string& label);
int64_t requireSafeInteger(const Json& obj, const char* key, const std::string& label);
int64_t requireCount(const Json& obj, const char* key, const std::string& label);
std::string requireString(const Json& obj, const char* key, const std::string& label);
std::string eventLabel(const Json& ev);

void checkExactKeys(const Json& obj, std::initializer_list<std::string_view> required,
                    std::initializer_list<std::string_view> optional, const std::string& label);

// v0/v1 物理紧凑 assistant 行（text-chunks/reasoning-chunks/tool-call-chunks）的逻辑形态
struct ChunkRun {
  Json record;                 // 紧凑流记录本体，seq 由 first_seq 起逐片展开
  int64_t turn = 0;
  int64_t step = 0;
  uint64_t first_seq = 0;
  uint64_t event_count = 0;
  int64_t last_time = 0;
};

// 迁移中间项：普通逻辑事件，或尚未展开的 v0/v1 物理 chunk run
struct Item {
  Json event;
  std::optional<ChunkRun> run;
};

bool isReleasedV0EventType(std::string_view type) noexcept;
bool isReleasedV2EventType(std::string_view type) noexcept;
// 校验 v0/v1/v2 源事件的顶层 payload 成员（required/optional 精确集合）
void checkHistoricalPayloadKeys(const Json& ev, int version);

// 物理 header → 逻辑 header（保留 version），并给出 v0/v1 的 seedLength 继承计数
Json decodeLogicalHeader(int version, const Json& physical, uint64_t& inherited_count);
// 物理行解码：v0/v1 展开打包行、解码 sourceEventSeqs 区间；v2/v3 解码区间并校验密集 seq
std::vector<Item> decodePhysicalRows(int version, const Json& header, const std::vector<Json>& rows);

// ---- 四个相邻迁移阶段（rc.4 语义，失败抛 MigrationFailure） ----
std::vector<Item> migrateV0ToV1Stage(const Json& header, uint64_t inherited_count,
                                     std::vector<Item> items, uint64_t& out_inherited);
std::vector<Json> migrateV1ToV2Stage(const Json& header, std::optional<uint64_t> source_inherited,
                                     std::vector<Item> items, uint64_t& out_inherited);
std::vector<Json> migrateV2ToV3Stage(const Json& header, std::optional<uint64_t> source_inherited,
                                     std::vector<Json> events, uint64_t& out_inherited);
std::vector<Json> migrateV3ToV4Stage(const Json& header, std::optional<uint64_t> source_inherited,
                                     std::vector<Json> events, uint64_t& out_inherited,
                                     const std::vector<Json>& children = {});

// 原版 v3→v4 facts.ts：校验一条外部子会话证据形状；按 descriptor 推出 catalog fact；
// 不适用的证据返回 nullopt（调用方据此落为 mode:"unknown" 的版本 1 条目）。
void validateChildCatalogSource(const Json& source);
std::optional<Json> childCatalogFact(const Json& source);

// v4 目标不变量：密集 seq、surface 标记、tool-role 提升结果与继承截止点
void assertV4Artifact(const Json& header, const std::vector<Json>& events, uint64_t inherited_count);

}  // namespace dsh::compat::migration_detail
