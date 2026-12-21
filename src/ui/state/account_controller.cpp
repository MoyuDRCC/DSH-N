#include "ui/state/account_controller.h"

#include "base/crypto.h"
#include "base/utf.h"

#include <nlohmann/json.hpp>

#include <cwctype>

namespace dsh::ui {

AccountController::AccountController(std::shared_ptr<net::IHttpTransport> http,
                                     std::shared_ptr<compat::CredentialStore> cred_store,
                                     ThreadPool& pool)
    : http_(std::move(http)),
      cred_store_(std::move(cred_store)),
      service_(std::make_shared<account::DeepSeekAccountService>(http_, cred_store_)),
      pool_(pool),
      snapshot_(service_->snapshot()) {}

void AccountController::bindUiCallbacks(PostUiFn post_ui,
                                        BannerFn on_banner,
                                        std::function<bool()> is_english) {
  post_ui_ = std::move(post_ui);
  on_banner_ = std::move(on_banner);

  std::weak_ptr<AccountController> weak_self = weak_from_this();
  service_->setOnStateChanged([weak_self, is_english]() {
    auto self = weak_self.lock();
    if (!self || !self->post_ui_) return;
    self->invalidateCredentialCache();
    auto snap = self->service_->snapshot();
    self->post_ui_([weak_self, snap = std::move(snap), is_english]() mutable {
      auto s = weak_self.lock();
      if (!s) return;
      const bool just_succeeded = (snap.sign_in_phase == account::SignInPhase::Succeeded && s->sign_in_modal_open_);
      s->snapshot_ = std::move(snap);
      if (just_succeeded) {
        s->sign_in_modal_open_ = false;
        const bool en = is_english && is_english();
        if (s->on_banner_) {
          s->on_banner_(en ? L"Signed in to DeepSeek account" : L"DeepSeek 账号登录成功");
        }
      }
    });
  });

  service_->setOnSessionExpired([weak_self, is_english]() {
    auto self = weak_self.lock();
    if (!self || !self->post_ui_) return;
    self->invalidateCredentialCache();
    self->post_ui_([weak_self, is_english]() {
      auto s = weak_self.lock();
      if (!s || !s->on_banner_) return;
      const bool en = is_english && is_english();
      s->on_banner_(en ? L"You have signed out of your account, please log in again."
                       : L"登录信息已失效，请重新登录");
    });
  });
}

void AccountController::shutdown() {
  sign_in_stop_.request_stop();
  if (service_) {
    service_->setOnStateChanged(nullptr);
    service_->setOnSessionExpired(nullptr);
  }
}

std::wstring AccountController::displayName(bool english) const {
  if (!snapshot_.signed_in) {
    return english ? L"Not signed in" : L"未登录";
  }
  if (snapshot_.profile.has_value()) {
    if (!snapshot_.profile->name.empty()) {
      return utf::utf8ToWide(snapshot_.profile->name);
    }
    if (!snapshot_.profile->contact.empty()) {
      return utf::utf8ToWide(snapshot_.profile->contact);
    }
  }
  return english ? L"DeepSeek Account" : L"DeepSeek 账号";
}

std::wstring AccountController::avatarInitial(bool english) const {
  const std::wstring name = displayName(english);
  for (wchar_t ch : name) {
    if (ch > L' ') {
      return std::wstring(1, static_cast<wchar_t>(std::towupper(ch)));
    }
  }
  return L"D";
}

void AccountController::openSignInModal(bool auto_start, const std::string& locale) {
  sign_in_modal_open_ = true;
  if (auto_start && !snapshot_.signed_in &&
      snapshot_.sign_in_phase != account::SignInPhase::Initializing &&
      snapshot_.sign_in_phase != account::SignInPhase::WaitingBrowser &&
      snapshot_.sign_in_phase != account::SignInPhase::Exchanging &&
      snapshot_.sign_in_phase != account::SignInPhase::Committing) {
    startSignIn(true, locale);
  }
}

void AccountController::closeSignInModal() {
  cancelSignIn();
  sign_in_modal_open_ = false;
  if (service_) {
    service_->clearSignInAttemptState();
  }
}

void AccountController::startSignIn(bool auto_open_browser, const std::string& locale) {
  if (!service_) return;
  sign_in_stop_.request_stop();
  sign_in_stop_ = std::stop_source{};
  sign_in_modal_open_ = true;

  const std::string attempt_id = crypto::randomUuidV4();
  auto stop_tok = sign_in_stop_.get_token();
  auto svc = service_;
  pool_.post([svc, attempt_id, locale, auto_open_browser, stop_tok]() {
    (void)svc->runSignIn(attempt_id, locale, auto_open_browser, stop_tok);
  });
}

void AccountController::cancelSignIn() {
  sign_in_stop_.request_stop();
}

void AccountController::reopenAuthorizeBrowser(bool english) {
  if (!snapshot_.authorize_url.empty()) {
    auto res = account::openExternalHttpsUrl(snapshot_.authorize_url);
    if (!res && on_banner_) {
      on_banner_(english ? L"Failed to open browser, please copy the sign-in link"
                         : L"打开浏览器失败，请点击复制登录链接手动打开");
    }
  }
}

void AccountController::refreshDetails(const std::string& locale, std::stop_token app_stop) {
  invalidateCredentialCache();
  if (!service_) return;
  auto svc = service_;
  auto http = http_;
  auto post_ui = post_ui_;
  std::weak_ptr<AccountController> weak_self = weak_from_this();
  pool_.post([svc, http, post_ui, weak_self, locale, app_stop]() {
    svc->refreshDetails(locale, app_stop);
    if (!http || !post_ui) return;
    auto tok_res = svc->resolveAccountToken();
    if (!tok_res || !tok_res.value().has_value()) {
      post_ui([weak_self]() {
        if (auto s = weak_self.lock()) s->notifications_.clear();
      });
      return;
    }
    auto nres = account::fetchAccountNotifications(
        *http, account::kDefaultHarnessOrigin, tok_res.value()->expose(), locale, app_stop);
    if (nres) {
      post_ui([weak_self, list = std::move(nres.value().notifications)]() mutable {
        if (auto s = weak_self.lock()) s->notifications_ = std::move(list);
      });
    }
  });
}

void AccountController::dismissNotification(const std::string& notification_id,
                                            const std::string& locale,
                                            std::stop_token app_stop) {
  notifications_.erase(
      std::remove_if(notifications_.begin(), notifications_.end(),
                     [&](const account::AccountNotification& n) { return n.id == notification_id; }),
      notifications_.end());
  if (!service_ || !http_ || notification_id.empty()) return;
  auto svc = service_;
  auto http = http_;
  pool_.post([svc, http, notification_id, locale, app_stop]() {
    auto tok_res = svc->resolveAccountToken();
    if (!tok_res || !tok_res.value().has_value()) return;
    (void)account::reportAccountNotificationEvent(
        *http, account::kDefaultHarnessOrigin, tok_res.value()->expose(), notification_id, "dismissed", locale, app_stop);
  });
}

void AccountController::reportNotificationCtaClicked(const std::string& notification_id,
                                                     const std::string& locale,
                                                     std::stop_token app_stop) {
  if (!service_ || !http_ || notification_id.empty()) return;
  auto svc = service_;
  auto http = http_;
  pool_.post([svc, http, notification_id, locale, app_stop]() {
    auto tok_res = svc->resolveAccountToken();
    if (!tok_res || !tok_res.value().has_value()) return;
    (void)account::reportAccountNotificationEvent(
        *http, account::kDefaultHarnessOrigin, tok_res.value()->expose(), notification_id, "cta_clicked", locale, app_stop);
  });
}

bool AccountController::requestSignOut() {
  if (!snapshot_.signed_in) return false;
  sign_out_modal_open_ = true;
  return true;
}

void AccountController::confirmSignOut(const std::string& locale, std::stop_token app_stop) {
  sign_out_modal_open_ = false;
  cancelSignIn();
  invalidateCredentialCache();
  const bool en = locale.starts_with("en");
  auto svc = service_;
  auto post_ui = post_ui_;
  std::weak_ptr<AccountController> weak_self = weak_from_this();
  pool_.post([svc, locale, app_stop, post_ui, weak_self, en]() {
    if (svc) {
      (void)svc->signOut(locale, app_stop);
    }
    if (auto s = weak_self.lock()) {
      s->invalidateCredentialCache();
    }
    if (post_ui) {
      post_ui([weak_self, en]() {
        if (auto s = weak_self.lock()) {
          s->notifications_.clear();
          if (s->on_banner_) {
            s->on_banner_(en ? L"Signed out of DeepSeek account" : L"已退出 DeepSeek 账号");
          }
        }
      });
    }
  });
}

void AccountController::openPlatformWebPath(std::string_view path, bool english) {
  if (!service_) return;
  std::string url = service_->platformOrigin();
  if (path.empty() || path.front() != '/') url.push_back('/');
  url.append(path);
  auto res = account::openExternalHttpsUrl(url);
  if (!res && on_banner_) {
    on_banner_(english ? L"Failed to open platform page in browser" : L"无法在浏览器打开平台页面");
  }
}

compat::CredentialStatusInfo AccountController::describeCredentialRef(std::string_view ref) const {
  if (!cred_store_ || ref.empty()) return {};
  const std::string key(ref);
  uint64_t epoch = 0;
  {
    std::lock_guard lk(cred_cache_mu_);
    if (auto it = cred_cache_.find(key); it != cred_cache_.end()) {
      return it->second;
    }
    epoch = cred_cache_epoch_;
  }
  // 缓存未命中时按需读盘，仅在代次未变化时回填，防止与异步写盘失效产生竞态
  auto res = cred_store_->describe(ref);
  compat::CredentialStatusInfo info = res.ok() ? res.value() : compat::CredentialStatusInfo{};
  {
    std::lock_guard lk(cred_cache_mu_);
    if (cred_cache_epoch_ == epoch) cred_cache_[key] = info;
  }
  return info;
}

void AccountController::invalidateCredentialCache(std::string_view ref) {
  std::lock_guard lk(cred_cache_mu_);
  ++cred_cache_epoch_;
  if (ref.empty()) {
    cred_cache_.clear();
  } else {
    cred_cache_.erase(std::string(ref));
  }
}

void AccountController::discoverProviderModelsAsync(
    std::string base_url,
    std::string protocol,
    std::string api_key_or_ref,
    bool is_raw_key,
    std::stop_token app_stop,
    std::function<void(Result<std::vector<compat::ModelDefinition>>)> on_done) {
  auto http = http_;
  auto cred_store = cred_store_;
  auto post_ui = post_ui_;
  pool_.post([http, cred_store, post_ui, base_url = std::move(base_url), protocol = std::move(protocol),
              api_key_or_ref = std::move(api_key_or_ref), is_raw_key,
              on_done = std::move(on_done), app_stop]() mutable {
    auto finish = [&](Result<std::vector<compat::ModelDefinition>> out) {
      if (!on_done || !post_ui) return;
      post_ui([cb = std::move(on_done), out = std::move(out)]() mutable {
        cb(std::move(out));
      });
    };

    std::string base = base_url;
    while (!base.empty() && base.back() == '/') base.pop_back();
    if (base.empty()) {
      finish(Error::make(ErrorDomain::Format, "EMPTY_BASE_URL", "Base URL is required"));
      return;
    }

    // 模型探测端点拼接规则（对齐各协议官方 API）
    std::string endpoint;
    if (protocol == "google-generative-ai" || protocol == "google-interactions") {
      endpoint = base + "/models?pageSize=1000";
    } else if (protocol == "anthropic-messages") {
      const std::string root = base.ends_with("/v1") ? base.substr(0, base.size() - 3) : base;
      endpoint = root + "/v1/models?limit=1000";
    } else if (protocol == "mistral-conversations") {
      const std::string root = base.ends_with("/v1") ? base.substr(0, base.size() - 3) : base;
      endpoint = root + "/v1/models";
    } else {
      endpoint = base + "/models";
    }

    std::string secret;
    if (is_raw_key) {
      secret = api_key_or_ref;
    } else if (!api_key_or_ref.empty() && cred_store) {
      auto cred = cred_store->resolve(api_key_or_ref);
      if (cred && cred.value().has_value()) {
        secret = std::string(cred.value()->secret.expose());
      }
    }

    net::HttpRequest req;
    req.method = "GET";
    req.url = endpoint;
    req.headers.emplace_back("Accept", "application/json");
    if (protocol == "anthropic-messages") {
      req.headers.emplace_back("anthropic-version", "2023-06-01");
      if (!secret.empty()) req.headers.emplace_back("x-api-key", secret);
    } else if (protocol == "google-generative-ai") {
      if (!secret.empty()) req.headers.emplace_back("x-goog-api-key", secret);
    } else if (!secret.empty()) {
      req.headers.emplace_back("Authorization", "Bearer " + secret);
    }
    req.connect_timeout_ms = 10'000;
    req.idle_timeout_ms = 15'000;
    req.allow_redirects = false;

    auto res = http->sendBuffered(req, app_stop, 4u * 1024u * 1024u);
    if (!res) {
      finish(res.error());
      return;
    }
    if (res.value().first.status_code < 200 || res.value().first.status_code >= 300) {
      std::string msg = endpoint + " answered " + std::to_string(res.value().first.status_code);
      if (res.value().first.status_code == 401 || res.value().first.status_code == 403) {
        msg += "; check the API key";
      }
      finish(Error::make(ErrorDomain::Llm, "DISCOVER_HTTP_ERROR", std::move(msg)));
      return;
    }

    const auto root = nlohmann::json::parse(res.value().second, nullptr, false);
    if (root.is_discarded()) {
      finish(Error::make(ErrorDomain::Llm, "DISCOVERY_FAILED", endpoint + " did not answer with JSON"));
      return;
    }

    auto readIntField = [](const nlohmann::json& obj, std::initializer_list<const char*> keys) -> int64_t {
      for (const char* k : keys) {
        if (obj.contains(k) && obj[k].is_number_integer()) {
          const int64_t v = obj[k].get<int64_t>();
          if (v > 0) return v;
        }
      }
      return 0;
    };

    std::vector<compat::ModelDefinition> discovered;
    if (protocol == "google-generative-ai" || protocol == "google-interactions") {
      if (!root.is_object() || !root.contains("models") || !root["models"].is_array()) {
        finish(Error::make(ErrorDomain::Llm, "DISCOVERY_FAILED",
                           "Gemini listing has no \"models\" array"));
        return;
      }
      for (const auto& item : root["models"]) {
        if (!item.is_object()) continue;
        if (item.contains("supportedGenerationMethods") && item["supportedGenerationMethods"].is_array()) {
          bool supports_gen = false;
          for (const auto& m : item["supportedGenerationMethods"]) {
            if (m.is_string() && m.get<std::string>() == "generateContent") {
              supports_gen = true;
              break;
            }
          }
          if (!supports_gen) continue;
        }
        std::string id = item.value("name", std::string{});
        if (id.starts_with("models/")) id.erase(0, 7);
        if (id.empty()) continue;
        compat::ModelDefinition md;
        md.id = id;
        md.name = item.value("displayName", id);
        md.context_window = readIntField(item, {"inputTokenLimit"});
        md.max_tokens = static_cast<int>(readIntField(item, {"outputTokenLimit"}));
        discovered.push_back(std::move(md));
      }
      finish(std::move(discovered));
      return;
    }

    auto parseEntry = [&](const std::string& map_key, const nlohmann::json& item) {
      if (!item.is_object()) return;
      std::string id = !map_key.empty() ? map_key : item.value("id", std::string{});
      if (id.empty()) return;
      compat::ModelDefinition md;
      md.id = id;
      for (const char* nk : {"name", "display_name", "displayName"}) {
        if (item.contains(nk) && item[nk].is_string() && !item[nk].get<std::string>().empty()) {
          md.name = item[nk].get<std::string>();
          break;
        }
      }
      if (md.name.empty()) md.name = id;
      md.context_window = readIntField(item, {"contextWindow", "context_window", "context_length", "max_input_tokens"});
      if (md.context_window == 0 && item.contains("limit") && item["limit"].is_object()) {
        md.context_window = readIntField(item["limit"], {"context"});
      }
      int64_t mt = readIntField(item, {"maxOutputTokens", "max_output_tokens", "maxTokens", "max_tokens"});
      if (mt == 0 && item.contains("limit") && item["limit"].is_object()) {
        mt = readIntField(item["limit"], {"output"});
      }
      if (mt == 0 && item.contains("top_provider") && item["top_provider"].is_object()) {
        mt = readIntField(item["top_provider"], {"max_completion_tokens"});
      }
      md.max_tokens = static_cast<int>(mt);
      discovered.push_back(std::move(md));
    };

    if (root.is_object() && root.contains("data") && root["data"].is_array()) {
      for (const auto& item : root["data"]) parseEntry({}, item);
    } else if (root.is_object() && root.contains("models") && root["models"].is_object()) {
      for (auto it = root["models"].begin(); it != root["models"].end(); ++it) {
        parseEntry(it.key(), it.value());
      }
    } else if (root.is_object() && root.contains("models") && root["models"].is_array()) {
      for (const auto& item : root["models"]) parseEntry({}, item);
    } else if (root.is_array()) {
      for (const auto& item : root) parseEntry({}, item);
    }
    finish(std::move(discovered));
  });
}

}  // namespace dsh::ui
