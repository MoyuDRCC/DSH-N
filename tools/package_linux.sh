#!/usr/bin/env bash
# 打包 DSH-N Linux x64 发行归档并生成/合并 GitHub Releases 更新清单 release-manifest.json
set -euo pipefail

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BUILD_DIR="${1:-$REPO_ROOT/build/linux-x64/release}"
VERSION="${2:-}"
CHANNEL="${3:-}"
DIST_ROOT="$REPO_ROOT/dist"

if [[ -z "$VERSION" ]]; then
  BASE_VER="$(sed -nE 's/.*project[[:space:]]*\([[:space:]]*dsh_native[[:space:]]+VERSION[[:space:]]+([0-9]+\.[0-9]+\.[0-9]+).*/\1/p' "$REPO_ROOT/CMakeLists.txt" | head -n1)"
  if [[ -z "$BASE_VER" ]]; then
    echo "无法从 CMakeLists.txt 解析主版本号" >&2
    exit 1
  fi
  PRE_VER="$(sed -nE 's/.*set[[:space:]]*\([[:space:]]*DSH_APP_VERSION_PRERELEASE[[:space:]]+"([^"]*)".*/\1/p' "$REPO_ROOT/CMakeLists.txt" | head -n1)"
  if [[ -n "$PRE_VER" ]]; then
    VERSION="${BASE_VER}-${PRE_VER}"
  else
    VERSION="$BASE_VER"
  fi
fi
VERSION="${VERSION#v}"
VERSION="${VERSION#V}"

if [[ -z "$CHANNEL" ]]; then
  VER_LOW="$(printf '%s' "$VERSION" | tr '[:upper:]' '[:lower:]')"
  if [[ "$VER_LOW" =~ (^|[-.])nightly([-.]|$) ]]; then
    CHANNEL="nightly"
  elif [[ "$VERSION" == *-* ]]; then
    CHANNEL="develop"
  else
    CHANNEL="stable"
  fi
fi

APP_BIN="$BUILD_DIR/src/app_desktop/dsh_desktop"
CLI_BIN="$BUILD_DIR/src/app_cli/dsh_cli"
ICON_256="$REPO_ROOT/res/icons/dsh-native-256.png"
ICON_TRAY="$REPO_ROOT/res/icons/dsh-native-tray-64.png"

for req in "$APP_BIN" "$CLI_BIN" "$ICON_256" "$ICON_TRAY"; do
  if [[ ! -f "$req" ]]; then
    echo "缺少 Linux 打包必需文件: $req" >&2
    exit 1
  fi
done

STAGE_NAME="DSH-N-linux-x64-${VERSION}"
STAGE_DIR="$DIST_ROOT/$STAGE_NAME"
ARCHIVE_PATH="$DIST_ROOT/${STAGE_NAME}.tar.gz"
MANIFEST_PATH="$DIST_ROOT/release-manifest.json"
DIST_SUMS_PATH="$DIST_ROOT/SHA256SUMS.txt"
TAG="v${VERSION}"

rm -rf "$STAGE_DIR" "$ARCHIVE_PATH"
mkdir -p "$STAGE_DIR/icons"
cp "$APP_BIN" "$STAGE_DIR/dsh_desktop"
cp "$CLI_BIN" "$STAGE_DIR/dsh_cli"

# 剥离未压缩调试符号以显著缩小 Linux 发行归档体积（兼容原生 strip / llvm-strip / 交叉工具链 zig objcopy）
strip_elf() {
  local f="$1"
  if [[ -n "${STRIP:-}" ]] && command -v "$STRIP" >/dev/null 2>&1; then
    "$STRIP" --strip-all "$f"
  elif command -v llvm-strip >/dev/null 2>&1; then
    llvm-strip --strip-all "$f"
  elif [[ -n "${ZIG_EXE:-}" ]] && [[ -x "$ZIG_EXE" ]]; then
    "$ZIG_EXE" objcopy --strip-all "$f" "${f}.stripped" && mv -f "${f}.stripped" "$f"
  elif command -v zig >/dev/null 2>&1; then
    zig objcopy --strip-all "$f" "${f}.stripped" && mv -f "${f}.stripped" "$f"
  elif [[ "$(uname -s)" == "Linux" ]] && command -v strip >/dev/null 2>&1; then
    strip --strip-all "$f"
  fi
}
strip_elf "$STAGE_DIR/dsh_desktop"
strip_elf "$STAGE_DIR/dsh_cli"
chmod 0755 "$STAGE_DIR/dsh_desktop" "$STAGE_DIR/dsh_cli"
cp "$ICON_256" "$STAGE_DIR/icons/dsh-native-256.png"
cp "$ICON_TRAY" "$STAGE_DIR/icons/dsh-native-tray-64.png"

(
  cd "$STAGE_DIR"
  sha256sum dsh_desktop dsh_cli icons/dsh-native-256.png icons/dsh-native-tray-64.png > SHA256SUMS.txt
)

# 显式列举归档条目，避免 tar 写入 "." 前缀段被安全解压器 TarGzArchive 拒绝
tar -czf "$ARCHIVE_PATH" -C "$STAGE_DIR" dsh_desktop dsh_cli SHA256SUMS.txt icons
ARCHIVE_SHA="$(sha256sum "$ARCHIVE_PATH" | awk '{print $1}')"
ARCHIVE_SIZE="$(stat -c%s "$ARCHIVE_PATH" 2>/dev/null || wc -c < "$ARCHIVE_PATH")"
PUBLISHED_AT="$(date -u +"%Y-%m-%dT%H:%M:%SZ")"

PYTHON_BIN="${PYTHON:-}"
if [[ -z "$PYTHON_BIN" ]]; then
  if command -v python3 >/dev/null 2>&1 && python3 --version >/dev/null 2>&1; then
    PYTHON_BIN="python3"
  elif command -v python >/dev/null 2>&1; then
    PYTHON_BIN="python"
  else
    echo "缺少 python3/python，无法写入 release-manifest.json" >&2
    exit 1
  fi
fi

"$PYTHON_BIN" - "$MANIFEST_PATH" "$DIST_SUMS_PATH" "$VERSION" "$CHANNEL" "$TAG" "$PUBLISHED_AT" "$(basename "$ARCHIVE_PATH")" "$ARCHIVE_SIZE" "$ARCHIVE_SHA" <<'PY'
import json, os, sys
mpath, spath, ver, ch, tag, pub, fname, size, sha = sys.argv[1:]
data = {"version": ver, "channel": ch, "published_at": pub, "tag": tag, "targets": {}}
if os.path.isfile(mpath):
    try:
        old = json.load(open(mpath, "r", encoding="utf-8"))
        if old.get("version") == ver and isinstance(old.get("targets"), dict):
            data["targets"].update(old["targets"])
    except Exception:
        pass
data["targets"]["linux-x64"] = {"file": fname, "size": int(size), "sha256": sha}
with open(mpath, "w", encoding="utf-8", newline="\n") as f:
    json.dump(data, f, indent=2, ensure_ascii=False)
    f.write("\n")
with open(spath, "w", encoding="utf-8", newline="\n") as f:
    for target in data["targets"].values():
        if isinstance(target, dict) and target.get("sha256") and target.get("file"):
            f.write(f"{target['sha256']}  {target['file']}\n")
PY

echo "Linux x64 打包完成: $ARCHIVE_PATH ($ARCHIVE_SIZE bytes)"
echo "已更新清单: $MANIFEST_PATH"
