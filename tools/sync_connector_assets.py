#!/usr/bin/env python3
"""从 DSH 仓库同步并光栅化 DSH-N 连接器静态资源。

产出清单：
- res/connectors/icons/{feishu,wecom,dingtalk,tencent-meeting,notion,tencent-docs,linear}.svg
- res/connectors/icons/connectors-72.png  (2x 72x72 透明 PNG，完美还原 <mask> 与渐变描边)
- res/connectors/previews/{feishu,wecom,dingtalk,tencent-meeting,notion,tencent-docs,linear,connectors}{,.zh}.png
  (16 张 2x 1280x600 PNG，像素级还原嵌套 <svg viewBox> 缩放与渐变)
- res/connectors/skills/{feishu,wecom,dingtalk,tencent-meeting}.md

用法：python tools/sync_connector_assets.py --dsh-root <path-to-deepseek-harness>
      （或提前设置环境变量 DSH_SOURCE_DIR 指向 DSH 仓库根目录）
"""

from pathlib import Path
import argparse
import os
import re
import shutil
import subprocess
import tempfile
from PIL import Image

REPO_ROOT = Path(__file__).resolve().parent.parent

CONNECTORS = (
    "feishu",
    "wecom",
    "dingtalk",
    "tencent-meeting",
    "notion",
    "tencent-docs",
    "linear",
)
CLI_CONNECTORS = ("feishu", "wecom", "dingtalk", "tencent-meeting")


def find_browser_exe() -> Path:
    """定位本地 Edge/Chrome 无头浏览器执行高精度 SVG 光栅化。"""
    candidates = [
        Path(r"C:\Program Files (x86)\Microsoft\Edge\Application\msedge.exe"),
        Path(r"C:\Program Files\Microsoft\Edge\Application\msedge.exe"),
        Path(r"C:\Program Files\Google\Chrome\Application\chrome.exe"),
    ]
    for p in candidates:
        if p.exists():
            return p
    for name in ("msedge", "chromium", "google-chrome"):
        found = shutil.which(name)
        if found:
            return Path(found)
    raise RuntimeError("未找到 Edge/Chrome 浏览器，无法执行 SVG 光栅化")


def render_svg_png(
    browser: Path,
    svg_text: str,
    width: int,
    height: int,
    out_png: Path,
    tmp_dir: Path,
    profile_dir: Path,
    tag: str,
) -> None:
    """将 SVG 以指定像素尺寸精确光栅化为 32-bit 透明 RGBA PNG。"""
    # 覆写根 <svg> 的宽高为目标 2x 像素尺寸，保持原 viewBox 精确等比缩放
    svg_scaled = re.sub(
        r"<svg\b([^>]*?)>",
        lambda m: "<svg"
        + re.sub(r'\s+(?:width|height)="[^"]*"', "", m.group(1))
        + f' width="{width}" height="{height}">',
        svg_text,
        count=1,
    )
    html_path = tmp_dir / f"{tag}.html"
    raw_png = tmp_dir / f"{tag}.png"
    html_path.write_text(
        '<!doctype html><html><head><meta charset="utf-8"><style>'
        "html,body{margin:0;padding:0;background:transparent;overflow:hidden;}"
        "svg{display:block;}</style></head><body>"
        + svg_scaled
        + "</body></html>",
        encoding="utf-8",
    )
    win_w = max(width, 256)
    win_h = max(height, 256)
    url = "file:///" + str(html_path).replace("\\", "/")
    cmd = [
        str(browser),
        "--headless=new",
        "--disable-gpu",
        f"--user-data-dir={profile_dir}",
        "--default-background-color=00000000",
        f"--window-size={win_w},{win_h}",
        "--force-device-scale-factor=1",
        "--hide-scrollbars",
        f"--screenshot={raw_png}",
        url,
    ]
    res = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    if res.returncode != 0 or not raw_png.exists():
        raise RuntimeError(f"SVG 光栅化失败 ({tag}): {res.stderr.decode('utf-8', 'ignore')}")
    im = Image.open(raw_png).convert("RGBA")
    if im.size != (width, height):
        im = im.crop((0, 0, width, height))
    out_png.parent.mkdir(parents=True, exist_ok=True)
    im.save(out_png, format="PNG", optimize=True)


def main() -> None:
    parser = argparse.ArgumentParser()
    env_root = os.environ.get("DSH_SOURCE_DIR", "").strip()
    parser.add_argument(
        "--dsh-root",
        type=Path,
        default=Path(env_root) if env_root else None,
        help="原版 deepseek-harness 仓库根目录（也可通过环境变量 DSH_SOURCE_DIR 指定）",
    )
    args = parser.parse_args()
    if args.dsh_root is None:
        parser.error("请通过 --dsh-root <path> 或环境变量 DSH_SOURCE_DIR 指定原版 DSH 源码路径")
    dsh_root: Path = args.dsh_root

    ui_conn = dsh_root / "packages" / "experimental" / "client-ui-connectors"
    conn_dir = dsh_root / "packages" / "connector"
    out_root = REPO_ROOT / "res" / "connectors"
    icons_out = out_root / "icons"
    previews_out = out_root / "previews"
    skills_out = out_root / "skills"
    icons_out.mkdir(parents=True, exist_ok=True)
    previews_out.mkdir(parents=True, exist_ok=True)
    skills_out.mkdir(parents=True, exist_ok=True)

    # 1. 复制 7 个官方连接器 36x36 矢量 SVG 图标
    for cid in CONNECTORS:
        src = ui_conn / "src" / "client" / "assets" / f"{cid}.svg"
        shutil.copyfile(src, icons_out / f"{cid}.svg")

    # 2. 复制 4 篇 CLI 官方连接器入口 SKILL.md
    for cid in CLI_CONNECTORS:
        src = conn_dir / cid / "skills" / cid / "SKILL.md"
        shutil.copyfile(src, skills_out / f"{cid}.md")

    # 3. 光栅化 connectors-72.png 与 16 张 2x (1280x600) 功能预览 PNG
    browser = find_browser_exe()
    with tempfile.TemporaryDirectory(prefix="dsh_conn_assets_") as tmp:
        tmp_dir = Path(tmp)
        profile_dir = tmp_dir / "browser_profile"

        conn_icon_svg = (ui_conn / "icon.svg").read_text(encoding="utf-8")
        render_svg_png(
            browser,
            conn_icon_svg,
            72,
            72,
            icons_out / "connectors-72.png",
            tmp_dir,
            profile_dir,
            "connectors_icon",
        )

        # 7 个连接器中英文预览图（14 张）
        for cid in CONNECTORS:
            for suffix in ("", ".zh"):
                src = ui_conn / "src" / "client" / "assets" / "previews" / f"{cid}{suffix}.svg"
                svg_text = src.read_text(encoding="utf-8")
                out_png = previews_out / f"{cid}{suffix}.png"
                render_svg_png(
                    browser,
                    svg_text,
                    1280,
                    600,
                    out_png,
                    tmp_dir,
                    profile_dir,
                    f"preview_{cid}{suffix.replace('.', '_')}",
                )

        # connectors 自身中英文预览图（2 张）
        for suffix in ("", ".zh"):
            src = ui_conn / "docs" / f"preview{suffix}.svg"
            svg_text = src.read_text(encoding="utf-8")
            out_png = previews_out / f"connectors{suffix}.png"
            render_svg_png(
                browser,
                svg_text,
                1280,
                600,
                out_png,
                tmp_dir,
                profile_dir,
                f"preview_connectors{suffix.replace('.', '_')}",
            )

    total_png = sum(p.stat().st_size for p in previews_out.glob("*.png"))
    print(
        f"连接器静态资源同步完成：7 SVG 图标 + connectors-72.png + 16 预览 PNG ({total_png / 1024:.1f} KiB) + 4 SKILL.md -> {out_root}"
    )


if __name__ == "__main__":
    main()
