#include <dsh_sdk/plugin_app.hpp>

#include <chrono>
#include <ctime>
#include <string>

// 生成当前本地时间字符串，供工具与 UI 方法返回
static std::string nowText() {
  const auto now = std::chrono::system_clock::now();
  const std::time_t t = std::chrono::system_clock::to_time_t(now);
  std::tm local{};
  localtime_s(&local, &t);
  char buf[64];
  std::strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S", &local);
  return buf;
}

int main() {
  dsh::sdk::PluginApp app("creator-native-hello", "1.0.0");

  // 注册原生工具：返回问候语与当前时间
  app.addTool({"hello", "返回问候与当前本地时间", nlohmann::json{{"type", "object"}, {"properties", nlohmann::json::object()}}, true},
              [](const nlohmann::json&) -> std::string {
                nlohmann::json out = {{"message", "hello from native C++20"}, {"time", nowText()}};
                return out.dump();
              });

  // 注册 UI RPC 方法，验证 ui 调用链路
  app.addUiMethod("ping", [](const nlohmann::json& params) -> nlohmann::json {
    return {{"ok", true}, {"echo", params}, {"time", nowText()}};
  });

  return app.run(4);
}
