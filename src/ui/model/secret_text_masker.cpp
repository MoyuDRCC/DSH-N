#include "ui/model/secret_text_masker.h"

#include <algorithm>
#include <array>
#include <cwctype>

namespace dsh::ui {

namespace {

bool isTokenChar(wchar_t c) noexcept {
  return (c >= L'a' && c <= L'z') || (c >= L'A' && c <= L'Z') ||
         (c >= L'0' && c <= L'9') || c == L'_' || c == L'-' || c == L'.' ||
         c == L'+' || c == L'/' || c == L'=';
}

bool matchBearerPrefix(std::wstring_view text, size_t pos, size_t& out_tok_start) noexcept {
  if (pos + 7 > text.size()) return false;
  constexpr std::wstring_view kBearer = L"bearer";
  for (size_t k = 0; k < 6; ++k) {
    if (std::towlower(text[pos + k]) != kBearer[k]) return false;
  }
  size_t s = pos + 6;
  if (s >= text.size() || !std::iswspace(text[s])) return false;
  while (s < text.size() && (text[s] == L' ' || text[s] == L'\t')) ++s;
  out_tok_start = s;
  return s < text.size();
}

size_t trimTrailingPunctuation(std::wstring_view text, size_t start, size_t end) noexcept {
  while (end > start && text[end - 1] == L'.') --end;
  return end;
}

uint64_t fnv1a64W(std::wstring_view s) noexcept {
  uint64_t h = 14695981039346656037ULL;
  for (wchar_t c : s) {
    h ^= static_cast<uint64_t>(c);
    h *= 1099511628211ULL;
  }
  return h;
}

std::wstring maskToken(std::wstring_view tok) {
  if (tok.size() <= 10) return L"••••••••";
  return std::wstring(tok.substr(0, 4)) + L"••••••" + std::wstring(tok.substr(tok.size() - 4));
}

struct SecretHit {
  size_t pos = 0;
  size_t len = 0;
};

template <typename OnHit>
void scanSecrets(std::wstring_view text, OnHit&& on_hit) {
  static constexpr std::array<std::wstring_view, 9> kPrefixes = {
      L"sk-proj-", L"sk-ant-", L"sk-", L"ghp_", L"gho_", L"github_pat_", L"xoxb-", L"xoxp-", L"AKIA",
  };
  size_t i = 0;
  while (i < text.size()) {
    size_t matched_len = 0;
    const bool boundary_ok = (i == 0 || !isTokenChar(text[i - 1]));
    if (boundary_ok) {
      for (auto pfx : kPrefixes) {
        if (i + pfx.size() < text.size() && text.substr(i, pfx.size()) == pfx) {
          size_t end = i + pfx.size();
          while (end < text.size() && isTokenChar(text[end])) ++end;
          end = trimTrailingPunctuation(text, i, end);
          const size_t total = end - i;
          const size_t min_len = (pfx == L"AKIA") ? 20u : 22u;
          if (total >= min_len) {
            matched_len = total;
            break;
          }
        }
      }
      size_t bearer_start = 0;
      if (matched_len == 0 && matchBearerPrefix(text, i, bearer_start)) {
        size_t end = bearer_start;
        while (end < text.size() && isTokenChar(text[end])) ++end;
        end = trimTrailingPunctuation(text, bearer_start, end);
        if (end - bearer_start >= 20) {
          if (!on_hit(SecretHit{bearer_start, end - bearer_start})) return;
          i = end;
          continue;
        }
      }
    }
    if (matched_len > 0) {
      if (!on_hit(SecretHit{i, matched_len})) return;
      i += matched_len;
    } else {
      ++i;
    }
  }
}

}  // namespace

bool containsLikelySecret(std::wstring_view text) noexcept {
  if (text.size() < 20) return false;
  bool found = false;
  scanSecrets(text, [&](const SecretHit&) {
    found = true;
    return false;
  });
  return found;
}

std::vector<SecretTextSpan> splitSecretTextSpans(std::wstring_view text) {
  std::vector<SecretTextSpan> out;
  size_t cur = 0;
  scanSecrets(text, [&](const SecretHit& h) {
    if (h.pos > cur) {
      out.push_back({std::wstring(text.substr(cur, h.pos - cur)), {}, 0, false});
    }
    const std::wstring_view tok = text.substr(h.pos, h.len);
    out.push_back({std::wstring(tok), maskToken(tok), fnv1a64W(tok) ^ h.pos, true});
    cur = h.pos + h.len;
    return true;
  });
  if (cur < text.size() || out.empty()) {
    out.push_back({std::wstring(text.substr(cur)), {}, 0, false});
  }
  return out;
}

std::wstring maskUserSecretsForDisplay(std::wstring_view text) {
  std::wstring out;
  size_t cur = 0;
  bool any = false;
  scanSecrets(text, [&](const SecretHit& h) {
    if (!any) {
      out.reserve(text.size());
      any = true;
    }
    if (h.pos > cur) out.append(text.substr(cur, h.pos - cur));
    out.append(maskToken(text.substr(h.pos, h.len)));
    cur = h.pos + h.len;
    return true;
  });
  if (!any) return std::wstring(text);
  if (cur < text.size()) out.append(text.substr(cur));
  return out;
}

}  // namespace dsh::ui
