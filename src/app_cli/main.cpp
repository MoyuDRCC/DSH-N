#include "app_cli/cli_commands.h"

#include "base/crypto.h"
#include "base/log.h"
#include "base/utf.h"
#include "net/url.h"

#include <iostream>
#include <string>
#include <string_view>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <shellapi.h>
#endif

namespace {

void configureConsoleUtf8() {
#ifdef _WIN32
  SetConsoleOutputCP(CP_UTF8);
  SetConsoleCP(CP_UTF8);
#endif
}

}  // namespace

int main(int argc, char** argv) {
  configureConsoleUtf8();
#ifdef _WIN32
  std::vector<std::string> utf8_storage;
  std::vector<char*> utf8_argv;
  int wargc = 0;
  if (LPWSTR* wargv = CommandLineToArgvW(GetCommandLineW(), &wargc); wargv != nullptr && wargc > 0) {
    utf8_storage.reserve(static_cast<size_t>(wargc));
    utf8_argv.reserve(static_cast<size_t>(wargc));
    for (int i = 0; i < wargc; ++i) {
      utf8_storage.push_back(dsh::utf::wideToUtf8(wargv[i]));
    }
    LocalFree(wargv);
    for (auto& s : utf8_storage) utf8_argv.push_back(s.data());
    argc = wargc;
    argv = utf8_argv.data();
  }
#endif
  dsh::log::Config log_cfg;
  log_cfg.min_level = dsh::log::Level::Warn;
  dsh::log::configure(log_cfg);

  if (argc >= 2) {
    const std::string_view cmd = argv[1];
    if (cmd == "--version" || cmd == "-v") {
      std::cout << "dsh-cli " DSH_APP_VERSION " (DSH-N native C++20)\n";
      return 0;
    }
    if (cmd == "--hash" && argc >= 3) {
      std::cout << dsh::crypto::sha256Hex(argv[2]) << '\n';
      return 0;
    }
    if (cmd == "--check-url" && argc >= 3) {
      auto parsed = dsh::net::parseHttpUrl(argv[2]);
      if (!parsed) {
        std::cerr << "INVALID URL [" << parsed.error().code << "]: " << parsed.error().message << '\n';
        return 2;
      }
      const auto& u = parsed.value();
      std::cout << "scheme=" << u.scheme << " host=" << u.host
                << " port=" << u.port << " path=" << u.path_and_query << '\n';
      return 0;
    }
    if (cmd == "--profile" || cmd == "headless" || cmd == "sdk" || cmd == "acp") {
      return dsh::cli::cmdProfileDispatch(argc, argv);
    }
    if (cmd == "--json" || cmd == "--session-id" || cmd == "--permission-mode" ||
        cmd == "--approval-policy" || cmd == "--add-dir" || cmd == "--patch" ||
        cmd == "--dump-config" || cmd == "--dump-default-config" || cmd == "--dump-config-schema") {
      return dsh::cli::cmdHeadlessRun(1, argc, argv);
    }
    if (cmd == "--inspect-home") return dsh::cli::cmdInspectHome(argc, argv);
    if (cmd == "--list-models") return dsh::cli::cmdListModels();
    if (cmd == "--plugins" || cmd == "plugin") return dsh::cli::cmdPlugins(argc, argv);
    if (cmd == "--chat") return dsh::cli::cmdChat(argc, argv);
    if (cmd == "--test-mcp") return dsh::cli::cmdTestMcp(argc, argv);
    if (cmd == "--write-compat-fixture") return dsh::cli::cmdWriteCompatFixture(argc, argv);
    if (cmd == "--audit-history") return dsh::cli::cmdAuditHistory(argc, argv);
    if (cmd == "--inspect-account") return dsh::cli::cmdInspectAccount(argc, argv);
    if (cmd == "--login" || cmd == "login") return dsh::cli::cmdLogin(argc, argv);
  }

  std::cout << "DSH-N Native CLI\n"
            << "Usage:\n"
            << "  dsh_cli --version\n"
            << "  dsh_cli [--profile] headless [--json] [--patch <file>] [--dump-config|--dump-default-config|--dump-config-schema] [--session-id <id>] [--permission-mode <m>] [--approval-policy <p>] [--add-dir <dir>] \"<task>\"\n"
            << "  dsh_cli [--profile] sdk\n"
            << "  dsh_cli [--profile] acp [--provider P] [--model M]\n"
            << "  dsh_cli --hash <text>\n"
            << "  dsh_cli --check-url <url>\n"
            << "  dsh_cli --inspect-home [dsh_home_path]\n"
            << "  dsh_cli --audit-history [dsh_home_path]\n"
            << "  dsh_cli --list-models\n"
            << "  dsh_cli --plugins [list | enable <id> | disable <id> | pack <dir> [-o out.dshn] | inspect <file.dshn> | install <file.dshn|dir|connector_id|pkg> | update <file.dshn|dir> | rollback <id> | uninstall <id> [--purge-data] | allow-version <id@version> --dsh-version <exact> --accept-risk | revoke-version <id@version> --dsh-version <exact> | version-exemptions]\n"
            << "  dsh_cli --chat \"<prompt>\" [--provider P] [--model M] [--effort E] [--with-tools]\n"
            << "  dsh_cli --test-mcp [server_name]\n";
  return 0;
}
