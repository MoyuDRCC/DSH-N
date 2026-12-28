#include "plugin/desktop/cua/cua_protocol.h"

#include <cmath>
#include <cstddef>
#include <utility>

namespace dsh::plugin::cua {
namespace {

using json = nlohmann::json;

const char* kBasicInputSchemaLiteral =
#include "plugin/desktop/cua/cua_protocol_schema_basic.inc"
    ;
const char* kSystemInputSchemaLiteral =
#include "plugin/desktop/cua/cua_protocol_schema_system.inc"
    ;
const char* kNativeOnlySchemaLiteral =
#include "plugin/desktop/cua/cua_protocol_schema_native_only.inc"
    ;

std::string childPath(const std::string& path, const std::string& key) {
  return path.empty() ? key : path + "." + key;
}

bool isIntegerLike(const json& value) {
  if (value.is_number_integer() || value.is_number_unsigned()) return true;
  if (!value.is_number_float()) return false;
  const double n = value.get<double>();
  return std::isfinite(n) && std::trunc(n) == n;
}

bool matchesType(const json& value, const std::string& type) {
  if (type == "object") return value.is_object();
  if (type == "array") return value.is_array();
  if (type == "string") return value.is_string();
  if (type == "boolean") return value.is_boolean();
  if (type == "null") return value.is_null();
  if (type == "number") return value.is_number() && std::isfinite(value.get<double>());
  if (type == "integer") return isIntegerLike(value);
  return true;
}

std::string typeNameOf(const json& value) {
  if (value.is_null()) return "null";
  if (value.is_object()) return "object";
  if (value.is_array()) return "array";
  if (value.is_string()) return "string";
  if (value.is_boolean()) return "boolean";
  if (value.is_number_integer() || value.is_number_unsigned() || value.is_number_float()) return "number";
  return "value";
}

// 解析 #/$defs/<name> 形式的本地引用；当前 schema 仅使用这一种子集
const json* resolveRef(const json& root, const std::string& ref) {
  if (ref.size() < 3 || ref[0] != '#' || ref[1] != '/') return nullptr;
  const json* cur = &root;
  size_t pos = 2;
  while (pos <= ref.size()) {
    const size_t slash = ref.find('/', pos);
    std::string token = ref.substr(pos, slash == std::string::npos ? std::string::npos : slash - pos);
    std::string decoded;
    for (size_t i = 0; i < token.size(); ++i) {
      if (token[i] == '~' && i + 1 < token.size() && token[i + 1] == '1') { decoded.push_back('/'); ++i; }
      else if (token[i] == '~' && i + 1 < token.size() && token[i + 1] == '0') { decoded.push_back('~'); ++i; }
      else decoded.push_back(token[i]);
    }
    if (!cur->is_object() || !cur->contains(decoded)) return nullptr;
    cur = &(*cur)[decoded];
    if (slash == std::string::npos) break;
    pos = slash + 1;
  }
  return cur;
}

std::optional<std::string> validateAt(const json& value, const json& schema, const json& root,
                                      const std::string& path);

std::optional<std::string> validateBranches(const json& value, const json& branches, const json& root,
                                            const std::string& path, bool exclusive) {
  std::vector<std::string> errors;
  int matched = 0;
  const json* method_match = nullptr;
  for (const auto& branch : branches) {
    auto err = validateAt(value, branch, root, path);
    if (!err) ++matched;
    else {
      errors.push_back(*err);
      if (value.is_object() && value.contains("method") && value["method"].is_string() &&
          branch.is_object() && branch.contains("properties") && branch["properties"].is_object()) {
        const auto& mp = branch["properties"];
        if (mp.contains("method") && mp["method"].contains("const") && mp["method"]["const"] == value["method"]) {
          method_match = &branch;
        }
      }
    }
  }
  if (exclusive ? matched == 1 : matched > 0) return std::nullopt;
  if (exclusive && matched > 1) return "matches more than one allowed request form";
  if (method_match) {
    auto err = validateAt(value, *method_match, root, path);
    if (err) return err;
  }
  if (!errors.empty()) return errors.front();
  return "does not match any allowed form";
}

std::optional<std::string> validateAt(const json& value, const json& schema, const json& root,
                                      const std::string& path) {
  if (schema.is_boolean()) {
    if (!schema.get<bool>()) return childPath(path, "<value>") + ": is not allowed";
    return std::nullopt;
  }
  if (!schema.is_object()) return std::nullopt;

  if (schema.contains("$ref") && schema["$ref"].is_string()) {
    const json* resolved = resolveRef(root, schema["$ref"].get<std::string>());
    if (!resolved) return childPath(path, "<ref>") + ": invalid schema reference";
    return validateAt(value, *resolved, root, path);
  }
  if (schema.contains("oneOf") && schema["oneOf"].is_array()) {
    return validateBranches(value, schema["oneOf"], root, path, true);
  }
  if (schema.contains("anyOf") && schema["anyOf"].is_array()) {
    return validateBranches(value, schema["anyOf"], root, path, false);
  }

  if (schema.contains("const") && value != schema["const"]) {
    return childPath(path, "<value>") + ": expected " + schema["const"].dump();
  }
  if (schema.contains("enum") && schema["enum"].is_array()) {
    bool found = false;
    for (const auto& item : schema["enum"]) if (value == item) { found = true; break; }
    if (!found) return childPath(path, "<value>") + ": is not one of the allowed values";
  }
  if (schema.contains("type")) {
    const auto& t = schema["type"];
    bool ok = false;
    if (t.is_string()) ok = matchesType(value, t.get<std::string>());
    else if (t.is_array()) {
      for (const auto& alt : t) if (alt.is_string() && matchesType(value, alt.get<std::string>())) { ok = true; break; }
    }
    if (!ok) {
      return childPath(path, "<value>") + ": expected " + t.dump() + " but got " + typeNameOf(value);
    }
  }

  if (value.is_string()) {
    if (schema.contains("minLength") && schema["minLength"].is_number_unsigned()) {
      if (value.get_ref<const std::string&>().size() < schema["minLength"].get<size_t>()) {
        return childPath(path, "<value>") + ": must not be empty";
      }
    }
  }

  if (value.is_number()) {
    const double n = value.get<double>();
    if (schema.contains("minimum") && n < schema["minimum"].get<double>()) {
      return childPath(path, "<value>") + ": is below the minimum";
    }
    if (schema.contains("maximum") && n > schema["maximum"].get<double>()) {
      return childPath(path, "<value>") + ": is above the maximum";
    }
    if (schema.contains("multipleOf") && schema["multipleOf"].is_number()) {
      const double step = schema["multipleOf"].get<double>();
      if (step > 0 && std::fabs(std::fmod(n, step)) > 1e-9) {
        return childPath(path, "<value>") + ": must be a multiple of the allowed step";
      }
    }
  }

  if (value.is_object()) {
    if (schema.contains("required") && schema["required"].is_array()) {
      for (const auto& key : schema["required"]) {
        if (!key.is_string()) continue;
        const std::string k = key.get<std::string>();
        if (!value.contains(k)) return childPath(path, k) + ": is required";
      }
    }
    if (schema.contains("propertyNames") && schema["propertyNames"].is_object()) {
      for (auto it = value.begin(); it != value.end(); ++it) {
        auto err = validateAt(it.key(), schema["propertyNames"], root, childPath(path, it.key()));
        if (err) return err;
      }
    }
    const json empty_object = json::object();
    const json& props = schema.contains("properties") && schema["properties"].is_object()
                            ? schema["properties"] : empty_object;
    for (auto it = props.begin(); it != props.end(); ++it) {
      if (value.contains(it.key())) {
        auto err = validateAt(value[it.key()], it.value(), root, childPath(path, it.key()));
        if (err) return err;
      }
    }
    if (schema.contains("additionalProperties")) {
      const auto& ap = schema["additionalProperties"];
      for (auto it = value.begin(); it != value.end(); ++it) {
        if (props.contains(it.key())) continue;
        if (ap.is_boolean() && !ap.get<bool>()) {
          return childPath(path, it.key()) + ": is not accepted for these arguments";
        }
        if (ap.is_object()) {
          auto err = validateAt(it.value(), ap, root, childPath(path, it.key()));
          if (err) return err;
        }
      }
    }
  }

  if (value.is_array() && schema.contains("items") && schema["items"].is_object()) {
    for (size_t i = 0; i < value.size(); ++i) {
      auto err = validateAt(value[i], schema["items"], root, childPath(path, std::to_string(i)));
      if (err) return err;
    }
  }
  return std::nullopt;
}

void copyIfPresent(const json& from, const char* from_key, json& to, const char* to_key) {
  const auto it = from.find(from_key);
  if (it != from.end() && !it->is_null()) to[to_key] = *it;
}

}  // namespace

const nlohmann::json& cuaProtocolInputSchema(bool system_input) {
  static const nlohmann::json basic = [] {
    try { return nlohmann::json::parse(kBasicInputSchemaLiteral); }
    catch (...) { return nlohmann::json::object(); }
  }();
  static const nlohmann::json system = [] {
    try { return nlohmann::json::parse(kSystemInputSchemaLiteral); }
    catch (...) { return nlohmann::json::object(); }
  }();
  return system_input ? system : basic;
}

const std::vector<std::string>& cuaProtocolMethods() {
  static const std::vector<std::string> methods = [] {
    std::vector<std::string> out;
    const auto& schema = cuaProtocolInputSchema(true);
    if (schema.contains("oneOf") && schema["oneOf"].is_array()) {
      for (const auto& branch : schema["oneOf"]) {
        if (branch.is_object() && branch.contains("properties") && branch["properties"].is_object()) {
          const auto& mp = branch["properties"];
          if (mp.contains("method") && mp["method"].contains("const") && mp["method"]["const"].is_string()) {
            out.push_back(mp["method"]["const"].get<std::string>());
          }
        }
      }
    }
    return out;
  }();
  return methods;
}

const nlohmann::json& cuaNativeOnlyOperations() {
  static const nlohmann::json operations = [] {
    try { return nlohmann::json::parse(kNativeOnlySchemaLiteral); }
    catch (...) { return nlohmann::json::array(); }
  }();
  return operations;
}

const std::vector<std::string>& cuaNativeOnlyMethods() {
  static const std::vector<std::string> methods = [] {
    std::vector<std::string> out;
    for (const auto& branch : cuaNativeOnlyOperations()) {
      if (branch.is_object() && branch.contains("properties") && branch["properties"].is_object()) {
        const auto& mp = branch["properties"];
        if (mp.contains("method") && mp["method"].is_object() && mp["method"].contains("const") &&
            mp["method"]["const"].is_string()) {
          out.push_back(mp["method"]["const"].get<std::string>());
        }
      }
    }
    return out;
  }();
  return methods;
}

const nlohmann::json& cuaNativeOnlySchema() {
  static const nlohmann::json schema = [] {
    nlohmann::json out = nlohmann::json::object();
    out["$schema"] = "https://json-schema.org/draft/2020-12/schema";
    out["oneOf"] = cuaNativeOnlyOperations();
    return out;
  }();
  return schema;
}

std::optional<CuaRequest> parseCuaNativeOnlyRequest(const nlohmann::json& args, std::string& error) {
  const auto& schema = cuaNativeOnlySchema();
  if (!schema.contains("oneOf") || !schema["oneOf"].is_array() || schema["oneOf"].empty()) {
    error = "native-only schema unavailable";
    return std::nullopt;
  }
  if (auto err = validateAt(args, schema, schema, "")) {
    const std::string method = args.is_object() && args.contains("method") && args["method"].is_string()
                                   ? args["method"].get<std::string>() : std::string();
    error = (method.empty() ? std::string() : method + " ") + *err;
    return std::nullopt;
  }
  CuaRequest request;
  request.method = args["method"].get<std::string>();
  request.params = args["params"];
  return request;
}

std::optional<CuaRequest> parseCuaRequest(const nlohmann::json& args, bool system_input, std::string& error) {
  const auto& schema = cuaProtocolInputSchema(system_input);
  if (auto err = validateAt(args, schema, schema, "")) {
    const std::string method = args.is_object() && args.contains("method") && args["method"].is_string()
                                   ? args["method"].get<std::string>() : std::string();
    error = (method.empty() ? std::string() : method + " ") + *err;
    return std::nullopt;
  }
  CuaRequest request;
  request.method = args["method"].get<std::string>();
  request.params = args["params"];
  return request;
}

std::optional<nlohmann::json> cuaRequestToLegacyArgs(const CuaRequest& request, std::string& error) {
  const json& p = request.params;
  json a = json::object();
  const std::string& m = request.method;

  if (m == "getCapabilities") a["action"] = "get_capabilities";
  else if (m == "listApps") a["action"] = "list_apps";
  else if (m == "findApps") {
    a["action"] = "find_apps";
    copyIfPresent(p, "query", a, "query");
  } else if (m == "getApp") {
    a["action"] = "get_app";
    copyIfPresent(p, "selector", a, "selector");
  } else if (m == "launchApp") {
    a["action"] = "launch_app";
    copyIfPresent(p, "appHandle", a, "app_handle");
  } else if (m == "activate") {
    a["action"] = "activate";
    copyIfPresent(p, "appHandle", a, "app_handle");
  } else if (m == "show") {
    a["action"] = "show";
    copyIfPresent(p, "appHandle", a, "app_handle");
    copyIfPresent(p, "windowId", a, "window_id");
  } else if (m == "listWindows") {
    a["action"] = "list_windows";
    copyIfPresent(p, "appHandle", a, "app_handle");
  } else if (m == "getState") {
    a["action"] = "get_state";
    copyIfPresent(p, "appHandle", a, "app_handle");
    copyIfPresent(p, "windowId", a, "window_id");
    copyIfPresent(p, "includeMenus", a, "include_menus");
    copyIfPresent(p, "details", a, "details");
    copyIfPresent(p, "showDiff", a, "show_diff");
    copyIfPresent(p, "maxElements", a, "max_elements");
    copyIfPresent(p, "maxDepth", a, "max_depth");
  } else if (m == "listActions" || m == "performAction" || m == "invoke" || m == "setValue" || m == "selectText") {
    a["action"] = m == "listActions" ? "list_actions" : m == "performAction" ? "perform_action" :
                  m == "invoke" ? "invoke" : m == "setValue" ? "set_value" : "select_text";
    copyIfPresent(p, "appHandle", a, "app_handle");
    copyIfPresent(p, "windowId", a, "window_id");
    copyIfPresent(p, "snapshotId", a, "snapshot_id");
    copyIfPresent(p, "elementId", a, "element_id");
    if (m == "performAction") {
      copyIfPresent(p, "action", a, "uia_action");
      copyIfPresent(p, "argument", a, "argument");
    } else if (m == "setValue") {
      // schema 的 value 是任意 JsonValue，但本地 UIA ValuePattern 只接受字符串；
      // 非字符串必须显式拒绝，不能交给旧引擎的 jsonStrOr 静默回退为空串。
      const auto value_it = p.find("value");
      if (value_it == p.end() || !value_it->is_string()) {
        error = "setValue params.value: expected string but got " +
                (value_it == p.end() ? std::string("undefined") : typeNameOf(*value_it));
        return std::nullopt;
      }
      a["value"] = *value_it;
    } else if (m == "selectText") {
      copyIfPresent(p, "text", a, "text");
      copyIfPresent(p, "prefix", a, "prefix");
      copyIfPresent(p, "suffix", a, "suffix");
      copyIfPresent(p, "selectionType", a, "selection_type");
    }
  } else if (m == "getActionSchema") {
    a["action"] = "get_action_schema";
    copyIfPresent(p, "action", a, "uia_action");
  } else if (m == "mouseMove") {
    a["action"] = "mouse_move";
    copyIfPresent(p, "appHandle", a, "app_handle");
    copyIfPresent(p, "windowId", a, "window_id");
    copyIfPresent(p, "snapshotId", a, "snapshot_id");
    copyIfPresent(p, "elementId", a, "element_id");
    copyIfPresent(p, "x", a, "x");
    copyIfPresent(p, "y", a, "y");
    copyIfPresent(p, "relative", a, "relative");
    copyIfPresent(p, "moveBy", a, "move_by");
    copyIfPresent(p, "modifiers", a, "modifiers");
    copyIfPresent(p, "useSystemInput", a, "use_system_input");
  } else if (m == "click") {
    a["action"] = "click";
    copyIfPresent(p, "appHandle", a, "app_handle");
    copyIfPresent(p, "windowId", a, "window_id");
    copyIfPresent(p, "snapshotId", a, "snapshot_id");
    copyIfPresent(p, "elementId", a, "element_id");
    copyIfPresent(p, "x", a, "x");
    copyIfPresent(p, "y", a, "y");
    copyIfPresent(p, "relative", a, "relative");
    copyIfPresent(p, "mouseButton", a, "button");
    copyIfPresent(p, "clickCount", a, "clicks");
    copyIfPresent(p, "holdMs", a, "hold_ms");
    copyIfPresent(p, "modifiers", a, "modifiers");
    copyIfPresent(p, "useSystemInput", a, "use_system_input");
  } else if (m == "toggleMouse") {
    a["action"] = "toggle_mouse";
    copyIfPresent(p, "appHandle", a, "app_handle");
    copyIfPresent(p, "windowId", a, "window_id");
    copyIfPresent(p, "mouseButton", a, "button");
    copyIfPresent(p, "direction", a, "direction");
    copyIfPresent(p, "useSystemInput", a, "use_system_input");
  } else if (m == "drag") {
    a["action"] = "drag";
    copyIfPresent(p, "appHandle", a, "app_handle");
    copyIfPresent(p, "windowId", a, "window_id");
    copyIfPresent(p, "snapshotId", a, "snapshot_id");
    copyIfPresent(p, "fromX", a, "from_x");
    copyIfPresent(p, "fromY", a, "from_y");
    copyIfPresent(p, "toX", a, "to_x");
    copyIfPresent(p, "toY", a, "to_y");
    copyIfPresent(p, "relative", a, "relative");
    copyIfPresent(p, "mouseButton", a, "button");
    copyIfPresent(p, "modifiers", a, "modifiers");
    copyIfPresent(p, "useSystemInput", a, "use_system_input");
  } else if (m == "scroll") {
    a["action"] = "scroll";
    copyIfPresent(p, "appHandle", a, "app_handle");
    copyIfPresent(p, "windowId", a, "window_id");
    copyIfPresent(p, "snapshotId", a, "snapshot_id");
    copyIfPresent(p, "x", a, "x");
    copyIfPresent(p, "y", a, "y");
    copyIfPresent(p, "relative", a, "relative");
    copyIfPresent(p, "deltaLinesX", a, "delta_x");
    copyIfPresent(p, "deltaLinesY", a, "delta_y");
  } else if (m == "typeText" || m == "paste") {
    a["action"] = m == "typeText" ? "type_text" : "paste";
    copyIfPresent(p, "appHandle", a, "app_handle");
    copyIfPresent(p, "windowId", a, "window_id");
    copyIfPresent(p, "text", a, "text");
    if (m == "paste") copyIfPresent(p, "format", a, "format");
  } else if (m == "pressKey") {
    a["action"] = "press_key";
    copyIfPresent(p, "appHandle", a, "app_handle");
    copyIfPresent(p, "windowId", a, "window_id");
    copyIfPresent(p, "key", a, "key");
    copyIfPresent(p, "modifiers", a, "modifiers");
    copyIfPresent(p, "useSystemInput", a, "use_system_input");
  } else if (m == "sendKeyEvent") {
    a["action"] = "send_key_event";
    copyIfPresent(p, "appHandle", a, "app_handle");
    copyIfPresent(p, "windowId", a, "window_id");
    copyIfPresent(p, "key", a, "key");
    copyIfPresent(p, "direction", a, "direction");
    copyIfPresent(p, "useSystemInput", a, "use_system_input");
  } else if (m == "screenshot") {
    a["action"] = "screenshot";
    copyIfPresent(p, "appHandle", a, "app_handle");
    copyIfPresent(p, "windowId", a, "window_id");
  } else {
    error = "UNSUPPORTED_METHOD: " + m;
    return std::nullopt;
  }
  return a;
}

std::optional<nlohmann::json> cuaNativeOnlyRequestToLegacyArgs(const CuaRequest& request, std::string& error) {
  // native-only 请求与模型方法分开映射：params 本身已由 schema 校验，这里只做后端动作名与字段转写。
  const json& p = request.params;
  const std::string& m = request.method;
  json a = json::object();
  if (m == "permissionStatus") {
    a["action"] = "permission_status";
  } else if (m == "applicationIcons") {
    a["action"] = "application_icons";
    a["paths"] = p.at("paths");
  } else if (m == "requestPermission") {
    a["action"] = "request_permission";
    a["permission"] = p.at("permission");
  } else if (m == "openPermissionSettings") {
    a["action"] = "open_permission_settings";
    a["permission"] = p.at("permission");
  } else if (m == "getHeldInputs") {
    a["action"] = "get_held_inputs";
  } else if (m == "releaseHeldInputs") {
    a["action"] = "release_held_inputs";
  } else {
    error = "UNSUPPORTED_METHOD: " + m;
    return std::nullopt;
  }
  return a;
}
namespace {

nlohmann::json upstreamWindow(const nlohmann::json& w) {
  nlohmann::json out = nlohmann::json::object();
  out["windowId"] = w.value("window_id", w.value("windowId", std::string{}));
  out["appName"] = w.value("appName", w.value("app_name", w.value("exe_name", std::string{})));
  out["title"] = w.value("title", std::string{});
  nlohmann::json b = nlohmann::json::object();
  const auto& src = w.contains("bounds") && w["bounds"].is_object() ? w["bounds"] : nlohmann::json::object();
  b["x"] = src.value("x", src.value("left", 0.0));
  b["y"] = src.value("y", src.value("top", 0.0));
  b["width"] = src.value("width", 0.0);
  b["height"] = src.value("height", 0.0);
  out["bounds"] = std::move(b);
  out["isOnScreen"] = w.value("isOnScreen", !w.value("minimized", false));
  if (w.contains("onCurrentSpace")) out["onCurrentSpace"] = w["onCurrentSpace"];
  else out["onCurrentSpace"] = nullptr;
  return out;
}

nlohmann::json upstreamApp(const nlohmann::json& a) {
  nlohmann::json out = nlohmann::json::object();
  out["id"] = a.value("id", a.value("selector", a.value("app_id", std::string{})));
  out["identity"] = a.value("identity", nlohmann::json(nullptr));
  out["displayName"] = a.value("displayName", a.value("name", std::string{}));
  out["isRunning"] = a.value("isRunning", a.value("running", false));
  if (a.contains("pid") && a["pid"].is_number_integer()) out["pid"] = a["pid"];
  return out;
}

nlohmann::json upstreamActionResult(const nlohmann::json& legacy) {
  nlohmann::json out = nlohmann::json::object();
  out["dispatched"] = legacy.value("dispatched", true);
  if (legacy.contains("foregroundChanged")) out["foregroundChanged"] = legacy["foregroundChanged"];
  return out;
}

}  // namespace

std::optional<nlohmann::json> cuaResultFromLegacy(const CuaRequest& request, const nlohmann::json& legacy,
                                                   std::string& error) {
  const std::string& m = request.method;
  if (m == "getCapabilities") {
    nlohmann::json out = nlohmann::json::object();
    out["platform"] = legacy.value("platform", std::string("windows"));
    out["permissions"] = {{"accessibility", legacy.value("uia_available", false)},
                          {"screenRecording", legacy.value("wgc_available", false)}};
    out["appLevelAccessibility"] = false;
    out["systemInput"] = legacy.value("systemInput", true);
    out["keyboard"] = nlohmann::json::array({"window"});
    // 探测失败且非明确拒绝访问时，会话锁屏状态未知（协议允许 null）
    out["sessionLocked"] = legacy.value("desktop_status_known", true)
                                 ? nlohmann::json(!legacy.value("desktop_interactive", true))
                                 : nlohmann::json(nullptr);
    out["methods"] = cuaProtocolMethods();
    out["coordinateSpace"] = "screenshot-pixels";
    out["browser"] = false;
    return out;
  }
  if (m == "listApps") {
    // raw listApps 使用 NativeAppsResult（name）；对象 API 再映射为 displayName
    nlohmann::json out = nlohmann::json::array();
    auto add = [&](const nlohmann::json& a) {
      nlohmann::json row = nlohmann::json::object();
      row["id"] = a.value("id", a.value("selector", a.value("app_id", std::string{})));
      row["identity"] = a.value("identity", nlohmann::json(nullptr));
      row["name"] = a.value("name", a.value("displayName", std::string{}));
      row["isRunning"] = a.value("isRunning", a.value("running", false));
      if (a.contains("pid") && a["pid"].is_number_integer()) row["pid"] = a["pid"];
      out.push_back(std::move(row));
    };
    if (legacy.is_array()) {
      for (const auto& a : legacy) add(a);
    } else if (legacy.contains("apps") && legacy["apps"].is_array()) {
      for (const auto& a : legacy["apps"]) add(a);
    }
    return out;
  }
  if (m == "findApps") {
    nlohmann::json out = nlohmann::json::array();
    if (legacy.is_array()) {
      for (const auto& a : legacy) out.push_back(upstreamApp(a));
    } else if (legacy.contains("apps") && legacy["apps"].is_array()) {
      for (const auto& a : legacy["apps"]) out.push_back(upstreamApp(a));
    }
    return out;
  }
  if (m == "getApp") {
    nlohmann::json out = nlohmann::json::object();
    out["appHandle"] = legacy.value("app_handle", legacy.value("appHandle", std::string{}));
    out["name"] = legacy.value("name", std::string{});
    if (legacy.contains("bundleId")) out["bundleId"] = legacy["bundleId"];
    out["running"] = legacy.value("running", false);
    return out;
  }
  if (m == "listWindows") {
    nlohmann::json out = nlohmann::json::array();
    if (legacy.contains("windows") && legacy["windows"].is_array()) {
      for (const auto& w : legacy["windows"]) out.push_back(upstreamWindow(w));
    }
    return out;
  }
  if (m == "getState") {
    nlohmann::json out = nlohmann::json::object();
    const auto& w = legacy.contains("window") && legacy["window"].is_object() ? legacy["window"] : nlohmann::json::object();
    out["appHandle"] = request.params.value("appHandle", std::string{});
    out["windowId"] = request.params.contains("windowId") ? request.params["windowId"]
                                                            : (w.contains("window_id") ? w["window_id"] : nlohmann::json(nullptr));
    if (out["windowId"].is_string() && w.value("foreground", false)) out["focusedWindowId"] = out["windowId"];
    out["snapshotId"] = legacy.value("snapshot_id", legacy.value("snapshotId", std::string{}));
    out["tree"] = legacy.value("tree", std::string{});
    nlohmann::json wins = nlohmann::json::array();
    if (legacy.contains("windows") && legacy["windows"].is_array()) {
      for (const auto& lw : legacy["windows"]) wins.push_back(upstreamWindow(lw));
    } else if (!w.empty()) {
      wins.push_back(upstreamWindow(w));
    }
    out["windows"] = std::move(wins);
    out["truncated"] = legacy.value("truncated", false);
    if (legacy.contains("hasUnreadableElements")) out["hasUnreadableElements"] = legacy["hasUnreadableElements"];
    return out;
  }
  if (m == "listActions") {
    nlohmann::json out = nlohmann::json::array();
    if (legacy.is_array()) {
      for (const auto& a : legacy) {
        if (a.is_string()) out.push_back(a);
        else out.push_back(a.value("action", std::string{}));
      }
    } else if (legacy.contains("actions") && legacy["actions"].is_array()) {
      for (const auto& a : legacy["actions"]) {
        if (a.is_string()) out.push_back(a);
        else out.push_back(a.value("action", std::string{}));
      }
    }
    return out;
  }
  if (m == "getActionSchema") {
    const nlohmann::json arg_schema = legacy.contains("argument_schema") ? legacy["argument_schema"] : nlohmann::json::object();
    nlohmann::json out = nlohmann::json::object();
    // 无参数操作在旧引擎中以 {"type":"null"} 表示，ActionSchemaResult 的 required 必须为空
    const bool has_argument = !arg_schema.is_null() &&
                              !(arg_schema.is_object() && arg_schema.value("type", std::string{}) == "null");
    out["type"] = "object";
    out["properties"] = {{"argument", arg_schema}};
    out["required"] = has_argument ? nlohmann::json::array({"argument"}) : nlohmann::json::array();
    out["additionalProperties"] = false;
    return out;
  }
  if (m == "show") {
    nlohmann::json out = upstreamActionResult(legacy);
    out["windowId"] = legacy.contains("window_id") ? legacy["window_id"]
                      : legacy.contains("windowId") ? legacy["windowId"] : nlohmann::json(nullptr);
    if (!out.contains("foregroundChanged")) out["foregroundChanged"] = nullptr;
    return out;
  }
  if (m == "mouseMove") {
    nlohmann::json out = upstreamActionResult(legacy);
    out["hoverRoute"] = legacy.value("hoverRoute", legacy.value("hover_route", std::string("window-message")));
    out["systemPointerMoved"] = legacy.value("systemPointerMoved", legacy.value("system_pointer_moved", false));
    return out;
  }
  if (m == "screenshot") {
    if (legacy.contains("mimeType") && legacy.contains("data") && legacy.contains("pixelWidth") &&
        legacy.contains("pixelHeight") && legacy.contains("windowId") && legacy.contains("bounds") &&
        legacy.contains("coordinateSpace")) {
      return legacy;
    }
    error = "screenshot requires attachment-aware result conversion";
    return std::nullopt;
  }
  if (m == "launchApp" || m == "activate" || m == "performAction" || m == "invoke" || m == "setValue" ||
      m == "selectText" || m == "toggleMouse" || m == "click" || m == "drag" || m == "scroll" ||
      m == "typeText" || m == "paste" || m == "pressKey" || m == "sendKeyEvent") {
    return upstreamActionResult(legacy);
  }
  error = "UNSUPPORTED_METHOD: " + m;
  return std::nullopt;
}

std::optional<nlohmann::json> cuaNativeOnlyResultFromLegacy(const CuaRequest& request, const nlohmann::json& legacy,
                                                            std::string& error) {
  // 后端已在各动作中产出协议字段；这里只做结构校验与 release 数组的取值收窄。
  const std::string& m = request.method;
  if (m == "permissionStatus" || m == "applicationIcons") {
    if (!legacy.is_object()) {
      error = m + " backend result must be an object";
      return std::nullopt;
    }
    return legacy;
  }
  if (m == "getHeldInputs") {
    if (!legacy.is_array()) {
      error = "getHeldInputs backend result must be an array";
      return std::nullopt;
    }
    return legacy;
  }
  if (m == "releaseHeldInputs") {
    if (!legacy.is_object() || !legacy.contains("inputs") || !legacy["inputs"].is_array()) {
      error = "releaseHeldInputs backend result has no inputs array";
      return std::nullopt;
    }
    return legacy["inputs"];
  }
  if (m == "requestPermission" || m == "openPermissionSettings") {
    // Windows native 对两者固定返回 UNSUPPORTED；若未来平台返回成功，结果已是协议结构。
    return legacy;
  }
  error = "UNSUPPORTED_METHOD: " + m;
  return std::nullopt;
}

}  // namespace dsh::plugin::cua
