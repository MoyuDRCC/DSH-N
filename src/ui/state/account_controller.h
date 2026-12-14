#pragma once

#include "account/deepseek_account.h"
#include "base/result.h"
#include "base/thread_pool.h"
#include "compat/config_store.h"
#include "compat/credentials.h"
#include "net/http_transport.h"

#include <functional>
#include <memory>
#include <mutex>
#include <stop_token>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace dsh::ui {

// 官方账号登录状态机、凭证引用查询与多协议模型远程发现控制器（零上层 AppController 反向依赖）
class AccountController final : public std::enable_shared_from_this<AccountController> {
public:
  using PostUiFn = std::function<void(std::function<void()>)>;
  using BannerFn = std::function<void(std::wstring)>;

  AccountController(std::shared_ptr<net::IHttpTransport> http,
                    std::shared_ptr<compat::CredentialStore> cred_store,
                    ThreadPool& pool);
  ~AccountController() { shutdown(); }

  AccountController(const AccountController&) = delete;
  AccountController& operator=(const AccountController&) = delete;

  void bindUiCallbacks(PostUiFn post_ui, BannerFn on_banner, std::function<bool()> is_english);
  void shutdown();

  const std::shared_ptr<account::DeepSeekAccountService>& service() const noexcept { return service_; }
  const account::AccountSnapshot& snapshot() const noexcept { return snapshot_; }
  const std::vector<account::AccountNotification>& notifications() const noexcept { return notifications_; }
  void dismissNotification(const std::string& notification_id, const std::string& locale, std::stop_token app_stop);
  void reportNotificationCtaClicked(const std::string& notification_id, const std::string& locale, std::stop_token app_stop);
  bool isSignInModalOpen() const noexcept { return sign_in_modal_open_; }
  bool isSignOutModalOpen() const noexcept { return sign_out_modal_open_; }

  std::wstring displayName(bool english) const;
  std::wstring avatarInitial(bool english) const;

  void openSignInModal(bool auto_start, const std::string& locale);
  void closeSignInModal();
  void startSignIn(bool auto_open_browser, const std::string& locale);
  void cancelSignIn();
  void reopenAuthorizeBrowser(bool english);
  void refreshDetails(const std::string& locale, std::stop_token app_stop);

  bool requestSignOut();
  void setSignOutModalOpen(bool open) noexcept { sign_out_modal_open_ = open; }
  void confirmSignOut(const std::string& locale, std::stop_token app_stop);
  void openPlatformWebPath(std::string_view path, bool english);

  compat::CredentialStatusInfo describeCredentialRef(std::string_view ref) const;
  void invalidateCredentialCache(std::string_view ref = {});

  // 对齐四协议（OpenAI / Anthropic / Gemini / 通用列表）探测远程可用模型目录
  void discoverProviderModelsAsync(
      std::string base_url,
      std::string protocol,
      std::string api_key_or_ref,
      bool is_raw_key,
      std::stop_token app_stop,
      std::function<void(Result<std::vector<compat::ModelDefinition>>)> on_done);

private:
  std::shared_ptr<net::IHttpTransport> http_;
  std::shared_ptr<compat::CredentialStore> cred_store_;
  std::shared_ptr<account::DeepSeekAccountService> service_;
  ThreadPool& pool_;

  PostUiFn post_ui_;
  BannerFn on_banner_;
  account::AccountSnapshot snapshot_;
  std::vector<account::AccountNotification> notifications_;
  bool sign_in_modal_open_ = false;
  bool sign_out_modal_open_ = false;
  std::stop_source sign_in_stop_;
  // 凭证状态内存缓存与代次戳，避免渲染帧高频同步读盘及并发失效 TOCTOU
  mutable std::mutex cred_cache_mu_;
  mutable uint64_t cred_cache_epoch_ = 0;
  mutable std::unordered_map<std::string, compat::CredentialStatusInfo> cred_cache_;
};

}  // namespace dsh::ui
