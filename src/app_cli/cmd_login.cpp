#include "app_cli/cli_commands.h"

#include "compat/authorization.h"
#include "compat/credentials.h"
#include "compat/paths.h"
#include "llm/provider_login.h"
#include "net/http_transport.h"
#include "base/utf.h"

#include <iostream>
#include <memory>
#include <string>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace dsh::cli {
namespace {

using namespace dsh::compat;

// 控制台交互：notice 直接打印，prompt 从 stdin 读一行（select 可填序号或 id）
class ConsoleInteraction : public AuthorizationInteraction {
 public:
  void notify(const AuthorizationNotice& n) override {
    std::cout << "\n[notice] " << n.message << "\n";
    if (n.url.has_value() && !n.url->empty()) std::cout << "  url:  " << *n.url << "\n";
    if (n.code.has_value() && !n.code->empty()) std::cout << "  code: " << *n.code << "\n";
    std::cout.flush();
  }

  Result<std::optional<std::string>> prompt(const AuthorizationPrompt& p) override {
    std::cout << "\n" << p.message << "\n";
    if (p.placeholder.has_value() && !p.placeholder->empty()) std::cout << "  (" << *p.placeholder << ")\n";
    for (size_t i = 0; i < p.options.size(); ++i) {
      std::cout << "  [" << (i + 1) << "] " << p.options[i].id << " - " << p.options[i].label;
      if (p.options[i].description.has_value()) std::cout << " (" << *p.options[i].description << ")";
      std::cout << "\n";
    }
    std::cout << "> " << std::flush;
    std::string line;
    if (!std::getline(std::cin, line)) {
      return Error::make(ErrorDomain::Cancelled, "DECLINED", "no input on stdin");
    }
    while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) line.pop_back();
    if (p.kind == "select" && !p.options.empty()) {
      for (size_t i = 0; i < p.options.size(); ++i) {
        if (line == p.options[i].id) return std::optional<std::string>(line);
        if (line == std::to_string(i + 1)) return std::optional<std::string>(p.options[i].id);
      }
      if (line.empty()) return std::optional<std::string>(p.options.front().id);
      return std::optional<std::string>(line);
    }
    return std::optional<std::string>(line);
  }
};

#ifdef _WIN32
AuthorizationService* g_active_auth = nullptr;
std::string g_active_key;
BOOL WINAPI consoleCtrlHandler(DWORD type) {
  if (type == CTRL_C_EVENT || type == CTRL_BREAK_EVENT || type == CTRL_CLOSE_EVENT) {
    if (g_active_auth != nullptr) g_active_auth->cancel(g_active_key);
    if (type == CTRL_C_EVENT) return TRUE;
  }
  return FALSE;
}
#endif

}  // namespace

int cmdLogin(int argc, char** argv) {
  const auto home = dsh::compat::resolveDshHome(std::nullopt);
  auto transport = dsh::net::createDefaultHttpTransport();
  if (!transport) {
    std::cerr << "cannot create HTTP transport\n";
    return 2;
  }
  CredentialStore store(home);
  AuthorizationService auth(store);
  dsh::llm::registerPiAiLoginFlows(auth, *transport);

  const auto entries = auth.list();
  std::string want = argc >= 3 ? argv[2] : std::string{};
  std::string want_method;
  for (int i = 3; i + 1 < argc; ++i) {
    if (std::string(argv[i]) == "--method") want_method = argv[i + 1];
  }
  if (want.empty()) {
    std::cout << "Available sign-in flows:\n";
    for (const auto& e : entries) {
      std::cout << "  " << e.key << "  (" << e.label << ")";
      for (const auto& m : e.methods) std::cout << "  [" << m.id << ": " << m.label << "]";
      std::cout << "\n";
    }
    std::cout << "\nUsage: dsh_cli --login <provider> [--method <id>]\n";
    return 0;
  }
  for (const auto& e : entries) {
    if (e.key == want) continue;
    if (e.key.size() > want.size() + 1 && e.key.compare(e.key.size() - want.size(), want.size(), want) == 0 &&
        e.key[e.key.size() - want.size() - 1] == '/') {
      want = e.key;
    }
  }
  ConsoleInteraction interaction;
#ifdef _WIN32
  g_active_auth = &auth;
  g_active_key = want;
  SetConsoleCtrlHandler(consoleCtrlHandler, TRUE);
#endif
  auto outcome = auth.begin(want, want_method, interaction);
#ifdef _WIN32
  SetConsoleCtrlHandler(consoleCtrlHandler, FALSE);
  g_active_auth = nullptr;
#endif
  if (!outcome) {
    std::cerr << "login failed: [" << outcome.error().code << "] " << outcome.error().message << "\n";
    return 1;
  }
  if (outcome.value().status == AuthorizationStatus::Authorized) {
    std::cout << "\nSigned in. Credential stored in " << dsh::utf::wideToUtf8(home.wstring()) << "\\credentials.yaml\n";
    return 0;
  }
  std::cout << "\nLogin cancelled.\n";
  return 3;
}

}  // namespace dsh::cli
