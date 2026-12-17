#pragma once

#include <cstdint>
#include <string>
#include <string_view>

namespace dsh::utf {

// UTF-8 ↔ UTF-16（按 Unicode 码点严格编解码，非有效字节替换 U+FFFD）
std::u16string utf8ToUtf16(std::string_view utf8);
std::string utf16ToUtf8(std::u16string_view utf16);

// UTF-8 ↔ std::wstring（Windows 下为 UTF-16，Linux 下为 UTF-32）
std::wstring utf8ToWide(std::string_view utf8);
std::string wideToUtf8(std::wstring_view wide);

// 剥离前导 UTF-8 BOM（EF BB BF），供配置、技能与 JSON/YAML 加载器共用
inline constexpr std::string_view stripUtf8Bom(std::string_view src) noexcept {
  if (src.size() >= 3 &&
      static_cast<unsigned char>(src[0]) == 0xEF &&
      static_cast<unsigned char>(src[1]) == 0xBB &&
      static_cast<unsigned char>(src[2]) == 0xBF) {
    src.remove_prefix(3);
  }
  return src;
}

inline void stripUtf8BomInPlace(std::string& src) noexcept {
  if (src.size() >= 3 &&
      static_cast<unsigned char>(src[0]) == 0xEF &&
      static_cast<unsigned char>(src[1]) == 0xBB &&
      static_cast<unsigned char>(src[2]) == 0xBF) {
    src.erase(0, 3);
  }
}

// 校验输入字节流是否为严格合法的 UTF-8 序列
bool isValidUtf8(std::string_view src) noexcept;

// 将子进程管道输出归一化为合法 UTF-8（合法 UTF-8 直接返回；Windows 非法序列优先按系统 ACP/GBK 转码）
std::string normalizePipeBytesToUtf8(std::string_view raw);

// 按 UTF-8 码点边界安全截取前缀（绝不切断半个多字节字符），总字节数 <= max_bytes
std::string capUtf8Prefix(std::string_view src, size_t max_bytes);

// 统计 UTF-8 字符串中的 Unicode 码点总数
size_t countCodePoints(std::string_view src) noexcept;

// 按最大 Unicode 码点数量安全截取前缀
std::string capUtf8CodePoints(std::string_view src, size_t max_codepoints);

struct CodePointSlice {
  std::string head;
  std::string tail;
  size_t total_codepoints = 0;
  size_t omitted_codepoints = 0;
};

// 按 Unicode 码点安全提取头部 head_cp 与尾部 tail_cp 片段；
// 若总码点 <= head_cp + tail_cp，则 head 容纳完整原文且 omitted_codepoints = 0
CodePointSlice sliceHeadTailByCodePoints(std::string_view src, size_t head_cp, size_t tail_cp);

// 折叠连续空白与换行符为单个空格、去除首尾空白，并按 UTF-8 码点边界安全截断追加省略符
std::string truncateUtf8Safe(std::string_view src,
                             size_t max_bytes,
                             std::string_view ellipsis = "...");

// 增量流式 UTF-8 → std::wstring 缓冲区：
// 暂存被网络 chunk 截断的多字节 UTF-8 尾部（最多 3 字节），仅对新增字节做增量转码并追加，
// 彻底避免高频 LLM 流式输出时 O(N²) 全量重转码。
class IncrementalWStringBuffer {
public:
  // 追加新到达的 UTF-8 片段，返回本次实际追加到 wide() 的字符数
  size_t appendUtf8(std::string_view chunk);
  // 结束流时冲刷残留不完整字节（转为 U+FFFD）
  size_t finish();
  void clear();

  const std::wstring& wide() const noexcept { return out_; }
  size_t pendingBytes() const noexcept { return pending_len_; }

private:
  std::wstring out_;
  uint8_t pending_[4]{};
  uint8_t pending_len_ = 0;
};

}  // namespace dsh::utf
