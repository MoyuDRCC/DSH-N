#!/usr/bin/env python3
"""DSH-N 透明原生图标生成脚本（方案 A：液态钛蓝金属 + 棱镜斜光 + 精密切角 N 标）。

以同一份精确矢量源产出：
- res/icons/dsh-native.svg           主图标矢量源（1024x1024，纯透明背景，含右下角 N 徽标）
- res/icons/dsh-native-tray.svg      小尺寸托盘矢量源（1024x1024，纯透明背景，放大占比、无 N 标）
- res/icons/dsh-native.ico           Windows EXE/任务栏/窗口多尺寸图标（<=24px 自动采用托盘版轮廓）
- res/icons/dsh-native-tray.ico      Windows 系统托盘专用多 DPI 图标（16~64px）
- res/icons/dsh-native-{size}.png    Linux 窗口/桌面入口透明 PNG
- res/icons/dsh-native-tray-64.png   Linux 系统托盘透明 PNG

用法：python tools/make_icons.py
"""

from io import BytesIO
from pathlib import Path
import re
import shutil
import struct
import subprocess
import tempfile
from PIL import Image

REPO_ROOT = Path(__file__).resolve().parent.parent
OUT_DIR = REPO_ROOT / "res" / "icons"

# 从原版 DSH icon.svg 提取的精确鲸鱼贝塞尔轮廓（原始有效边界 x=[172, 978], y=[276, 868]）
WHALE_PATH_D = (
    "M968.002 326.025C959.5 321.85 955.842 329.804 950.865 333.835C949.162 335.143 947.722 336.834 "
    "946.283 338.393C933.859 351.673 919.336 360.407 900.376 359.363C872.649 357.804 848.963 366.525 "
    "828.035 387.759C823.586 361.583 808.812 345.951 786.313 335.936C774.536 330.729 762.64 325.51 "
    "754.401 314.186C748.645 306.112 747.074 297.127 744.195 288.274C742.36 282.936 740.538 277.465 "
    "734.385 276.554C727.718 275.51 725.103 281.112 722.476 285.803C712.006 304.95 707.952 326.039 "
    "708.349 347.405C709.26 395.463 729.54 433.742 769.823 460.962C774.404 464.094 775.579 467.212 "
    "774.14 471.771C771.394 481.153 768.119 490.257 765.241 499.639C763.406 505.624 760.66 506.933 "
    "754.256 504.329C732.154 495.08 713.049 481.417 696.175 464.874C667.524 437.138 641.633 406.536 "
    "609.325 382.566C601.733 376.964 594.154 371.758 586.298 366.802C553.33 334.773 590.616 308.464 "
    "599.251 305.333C608.282 302.082 602.393 290.877 573.214 291.009C544.048 291.141 517.364 300.906 "
    "483.353 313.935C478.389 315.891 473.147 317.318 467.786 318.494C436.917 312.64 404.873 311.332 "
    "371.377 315.111C308.332 322.141 257.975 351.964 220.953 402.876C176.471 464.081 166.014 533.624 "
    "178.835 606.153C192.302 682.594 231.291 745.887 291.194 795.372C353.328 846.68 424.876 871.813 "
    "506.498 866.99C556.076 864.122 611.279 857.489 673.532 804.74C689.23 812.55 705.708 815.681 "
    "733.052 818.02C754.111 819.976 774.391 816.976 790.076 813.726C814.674 808.519 812.971 785.726 "
    "804.072 781.564C731.995 747.962 747.826 761.638 733.435 750.565C770.06 707.198 825.263 662.139 "
    "846.85 516.156C848.553 504.567 847.114 497.273 846.85 487.892C846.718 482.157 848.025 479.95 "
    "854.574 479.303C872.623 477.215 890.156 472.273 906.238 463.42C952.938 437.892 971.765 395.965 "
    "976.215 345.7C976.875 338.01 976.083 330.069 967.976 326.039L968.002 326.025ZM561.067 778.432"
    "C491.222 723.477 457.343 705.374 443.347 706.154C430.263 706.933 432.626 721.918 435.505 731.682"
    "C438.515 741.315 442.436 747.962 447.929 756.418C451.718 762.021 454.346 770.345 444.14 776.609"
    "C421.641 790.549 382.533 771.918 380.698 771.006C335.174 744.182 297.109 708.757 270.293 660.316"
    "C244.389 613.698 229.35 563.685 226.868 510.302C226.208 497.406 230.01 492.847 242.831 490.508"
    "C259.704 487.376 277.106 486.729 293.98 489.2C365.264 499.625 425.959 531.523 476.844 582.052"
    "C505.878 610.831 527.861 645.213 550.491 678.815C574.561 714.492 600.452 748.49 633.42 776.358"
    "C645.066 786.122 654.348 793.548 663.247 799.019C636.431 802.018 591.698 802.666 561.08 778.445"
    "L561.067 778.432ZM594.55 562.905C594.55 557.171 599.132 552.625 604.888 552.625C606.195 552.625 "
    "607.371 552.876 608.414 553.273C609.853 553.801 611.16 554.581 612.203 555.744C614.038 557.567 "
    "615.081 560.17 615.081 562.905C615.081 568.64 610.5 573.185 604.743 573.185C598.987 573.185 "
    "594.537 568.627 594.537 562.905H594.55ZM698.539 616.301C691.871 619.037 685.19 621.375 678.787 "
    "621.64C668.845 622.155 657.992 618.125 652.103 613.17C642.953 605.479 636.404 601.185 633.658 "
    "587.773C632.483 582.039 633.13 573.185 634.186 568.111C636.536 557.171 633.922 550.141 626.212 "
    "543.759C619.927 538.553 611.952 537.112 603.185 537.112C599.911 537.112 596.914 535.685 594.682 "
    "534.509C591.025 532.686 588.015 528.127 590.893 522.525C591.804 520.701 596.254 516.275 597.297 "
    "515.495C609.206 508.716 622.937 510.936 635.625 516.01C647.403 520.833 656.288 529.686 669.109 "
    "542.186C682.193 557.289 684.543 561.465 692.003 572.789C697.892 581.642 703.252 590.759 706.909 "
    "601.185C709.128 607.699 706.249 613.038 698.539 616.288V616.301Z"
)

WHALE_BBOX = (172.0, 276.0, 978.0, 868.0)

APP_ICO_SIZES = (16, 20, 24, 32, 40, 48, 64, 128, 256)
TRAY_ICO_SIZES = (16, 20, 24, 32, 40, 48, 64)
APP_PNG_SIZES = (32, 64, 128, 256, 512)


def whale_transform(target_w: float, cx_target: float, cy_target: float) -> str:
    """计算鲸鱼轮廓映射到 1024x1024 透明画布的居中缩放矩阵。"""
    x0, y0, x1, y1 = WHALE_BBOX
    cx = (x0 + x1) / 2.0
    cy = (y0 + y1) / 2.0
    scale = target_w / (x1 - x0)
    return f"translate({cx_target:.2f} {cy_target:.2f}) scale({scale:.6f}) translate({-cx:.2f} {-cy:.2f})"


def build_main_svg() -> str:
    """生成主图标矢量源（液态钛蓝金属 + 45° 镜面扫光 + 右下角切角 N 徽标）。"""
    tr = whale_transform(target_w=896.0, cx_target=502.0, cy_target=482.0)
    return f'''<svg xmlns="http://www.w3.org/2000/svg" width="1024" height="1024" viewBox="0 0 1024 1024" fill="none">
  <title>DSH-N Native Icon</title>
  <defs>
    <clipPath id="whaleClip">
      <path d="{WHALE_PATH_D}" transform="{tr}"/>
    </clipPath>
    <filter id="softShadow" x="-10%" y="-10%" width="120%" height="125%" color-interpolation-filters="sRGB">
      <feDropShadow dx="0" dy="14" stdDeviation="16" flood-color="#0B1938" flood-opacity="0.28"/>
    </filter>
    <filter id="badgeShadow" x="-25%" y="-25%" width="150%" height="150%" color-interpolation-filters="sRGB">
      <feDropShadow dx="0" dy="10" stdDeviation="14" flood-color="#07122B" flood-opacity="0.42"/>
    </filter>
    <linearGradient id="metalBase" x1="140" y1="140" x2="860" y2="820" gradientUnits="userSpaceOnUse">
      <stop offset="0%" stop-color="#38BDF8"/>
      <stop offset="30%" stop-color="#4176E6"/>
      <stop offset="68%" stop-color="#2554C7"/>
      <stop offset="100%" stop-color="#172A63"/>
    </linearGradient>
    <radialGradient id="topGlow" cx="0.38" cy="0.24" r="0.62">
      <stop offset="0%" stop-color="#E0F2FE" stop-opacity="0.58"/>
      <stop offset="45%" stop-color="#7DD3FC" stop-opacity="0.18"/>
      <stop offset="100%" stop-color="#38BDF8" stop-opacity="0"/>
    </radialGradient>
    <radialGradient id="bounceLight" cx="0.72" cy="0.82" r="0.48">
      <stop offset="0%" stop-color="#38BDF8" stop-opacity="0.34"/>
      <stop offset="100%" stop-color="#1D4ED8" stop-opacity="0"/>
    </radialGradient>
    <linearGradient id="specBand" x1="160" y1="180" x2="660" y2="680" gradientUnits="userSpaceOnUse">
      <stop offset="0%" stop-color="#FFFFFF" stop-opacity="0.42"/>
      <stop offset="55%" stop-color="#BAE6FD" stop-opacity="0.14"/>
      <stop offset="100%" stop-color="#FFFFFF" stop-opacity="0"/>
    </linearGradient>
    <linearGradient id="rimLight" x1="120" y1="120" x2="880" y2="820" gradientUnits="userSpaceOnUse">
      <stop offset="0%" stop-color="#F0F9FF" stop-opacity="0.88"/>
      <stop offset="45%" stop-color="#7DD3FC" stop-opacity="0.42"/>
      <stop offset="100%" stop-color="#38BDF8" stop-opacity="0.68"/>
    </linearGradient>
    <linearGradient id="tailLight" x1="650" y1="160" x2="940" y2="420" gradientUnits="userSpaceOnUse">
      <stop offset="0%" stop-color="#7DD3FC" stop-opacity="0.55"/>
      <stop offset="100%" stop-color="#3B82F6" stop-opacity="0"/>
    </linearGradient>
    <linearGradient id="badgeBg" x1="680" y1="670" x2="950" y2="940" gradientUnits="userSpaceOnUse">
      <stop offset="0%" stop-color="#1E3A8A"/>
      <stop offset="55%" stop-color="#111C3D"/>
      <stop offset="100%" stop-color="#0B1226"/>
    </linearGradient>
    <linearGradient id="badgeStroke" x1="680" y1="670" x2="950" y2="940" gradientUnits="userSpaceOnUse">
      <stop offset="0%" stop-color="#7DD3FC"/>
      <stop offset="50%" stop-color="#4176E6"/>
      <stop offset="100%" stop-color="#38BDF8"/>
    </linearGradient>
    <linearGradient id="letterN" x1="750" y1="730" x2="880" y2="890" gradientUnits="userSpaceOnUse">
      <stop offset="0%" stop-color="#FFFFFF"/>
      <stop offset="100%" stop-color="#BAE6FD"/>
    </linearGradient>
  </defs>

  <g filter="url(#softShadow)">
    <path d="{WHALE_PATH_D}" transform="{tr}" fill="url(#metalBase)"/>
    <g clip-path="url(#whaleClip)">
      <rect x="40" y="100" width="940" height="760" fill="url(#topGlow)"/>
      <rect x="40" y="100" width="940" height="760" fill="url(#bounceLight)"/>
      <ellipse cx="830" cy="255" rx="220" ry="150" fill="url(#tailLight)"/>
      <polygon points="40,560 510,90 615,90 145,560" fill="url(#specBand)"/>
      <polygon points="185,595 655,125 692,125 222,595" fill="#FFFFFF" fill-opacity="0.22"/>
      <path d="{WHALE_PATH_D}" transform="{tr}" fill="none" stroke="url(#rimLight)" stroke-width="18" stroke-linejoin="round"/>
      <path d="{WHALE_PATH_D}" transform="translate(0 -8) {tr}" fill="none" stroke="#0B193D" stroke-opacity="0.32" stroke-width="14"/>
    </g>
    <path d="{WHALE_PATH_D}" transform="{tr}" fill="none" stroke="#7DD3FC" stroke-opacity="0.35" stroke-width="3.5"/>
  </g>

  <g filter="url(#badgeShadow)">
    <rect x="692" y="688" width="256" height="256" rx="64" fill="url(#badgeBg)" stroke="url(#badgeStroke)" stroke-width="11"/>
    <path d="M722 706 C765 693 870 693 918 708" stroke="#E0F2FE" stroke-opacity="0.48" stroke-width="4" stroke-linecap="round"/>
    <path d="M760 882 V750 H796 L856 838 V750 H890 V882 H854 L794 794 V882 Z" fill="url(#letterN)"/>
  </g>
</svg>
'''


def build_tray_svg() -> str:
    """生成托盘专用矢量源（隐藏 N 标、放大主体至 94%、高对比边缘高光，深浅任务栏通吃）。"""
    tr = whale_transform(target_w=956.0, cx_target=512.0, cy_target=512.0)
    return f'''<svg xmlns="http://www.w3.org/2000/svg" width="1024" height="1024" viewBox="0 0 1024 1024" fill="none">
  <title>DSH-N Native Tray Icon</title>
  <defs>
    <clipPath id="whaleClipTray">
      <path d="{WHALE_PATH_D}" transform="{tr}"/>
    </clipPath>
    <linearGradient id="metalBaseTray" x1="120" y1="160" x2="880" y2="860" gradientUnits="userSpaceOnUse">
      <stop offset="0%" stop-color="#38BDF8"/>
      <stop offset="42%" stop-color="#3B82F6"/>
      <stop offset="82%" stop-color="#1D4ED8"/>
      <stop offset="100%" stop-color="#1E3A8A"/>
    </linearGradient>
    <linearGradient id="slashTray" x1="200" y1="140" x2="760" y2="720" gradientUnits="userSpaceOnUse">
      <stop offset="0%" stop-color="#FFFFFF" stop-opacity="0.55"/>
      <stop offset="48%" stop-color="#BAE6FD" stop-opacity="0.18"/>
      <stop offset="100%" stop-color="#FFFFFF" stop-opacity="0"/>
    </linearGradient>
    <linearGradient id="rimTray" x1="150" y1="160" x2="860" y2="850" gradientUnits="userSpaceOnUse">
      <stop offset="0%" stop-color="#E0F2FE" stop-opacity="0.85"/>
      <stop offset="55%" stop-color="#60A5FA" stop-opacity="0.45"/>
      <stop offset="100%" stop-color="#38BDF8" stop-opacity="0.7"/>
    </linearGradient>
  </defs>
  <g>
    <path d="{WHALE_PATH_D}" transform="{tr}" fill="url(#metalBaseTray)"/>
    <g clip-path="url(#whaleClipTray)">
      <ellipse cx="420" cy="240" rx="440" ry="230" fill="url(#slashTray)"/>
      <polygon points="80,580 560,100 690,100 210,580" fill="#FFFFFF" fill-opacity="0.18"/>
      <path d="{WHALE_PATH_D}" transform="{tr}" fill="none" stroke="url(#rimTray)" stroke-width="26" stroke-linejoin="round"/>
    </g>
  </g>
</svg>
'''


def find_browser_exe() -> Path:
    """定位本地 Edge/Chrome 无头浏览器用于高精度透明 SVG 光栅化。"""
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


def render_svg_size(browser: Path, svg_text: str, size: int, tmp_dir: Path, profile_dir: Path) -> Image.Image:
    """独立按目标像素尺寸将透明 SVG 光栅化为精确 32-bit RGBA 图像。"""
    svg_scaled = re.sub(
        r"<svg\b([^>]*?)>",
        lambda m: "<svg"
        + re.sub(r'\s+(?:width|height)="[^"]*"', "", m.group(1))
        + f' width="{size}" height="{size}">',
        svg_text,
        count=1,
    )
    html_path = tmp_dir / f"render_{size}.html"
    png_path = tmp_dir / f"render_{size}.png"
    html_path.write_text(
        '<!doctype html><html><head><meta charset="utf-8"><style>'
        "html,body{margin:0;padding:0;background:transparent;overflow:hidden;}"
        "svg{display:block;}</style></head><body>"
        + svg_scaled
        + "</body></html>",
        encoding="utf-8",
    )
    win_sz = max(size, 256)
    url = "file:///" + str(html_path).replace("\\", "/")
    cmd = [
        str(browser),
        "--headless=new",
        "--disable-gpu",
        f"--user-data-dir={profile_dir}",
        "--default-background-color=00000000",
        f"--window-size={win_sz},{win_sz}",
        "--force-device-scale-factor=1",
        "--hide-scrollbars",
        f"--screenshot={png_path}",
        url,
    ]
    res = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    if res.returncode != 0 or not png_path.exists():
        raise RuntimeError(f"SVG 光栅化失败 ({size}px): {res.stderr.decode('utf-8', 'ignore')}")
    im = Image.open(png_path).convert("RGBA")
    return im.crop((0, 0, size, size)) if im.size != (size, size) else im


def pack_ico_png(entries: list[tuple[int, Image.Image]], out_path: Path) -> None:
    """将多尺寸透明 RGBA 图像按 PNG-in-ICO 规范打包为 Windows ICO 文件。"""
    payloads: list[tuple[int, bytes]] = []
    for size, img in entries:
        buf = BytesIO()
        img.save(buf, format="PNG", optimize=True)
        payloads.append((size, buf.getvalue()))

    header = bytearray(struct.pack("<HHH", 0, 1, len(payloads)))
    offset = 6 + 16 * len(payloads)
    for size, png_bytes in payloads:
        edge = 0 if size == 256 else size
        header += struct.pack("<BBBBHHII", edge, edge, 0, 0, 1, 32, len(png_bytes), offset)
        offset += len(png_bytes)

    out_path.write_bytes(bytes(header) + b"".join(p for _, p in payloads))


def main() -> None:
    OUT_DIR.mkdir(parents=True, exist_ok=True)
    browser = find_browser_exe()

    main_svg_text = build_main_svg()
    tray_svg_text = build_tray_svg()
    (OUT_DIR / "dsh-native.svg").write_text(main_svg_text, encoding="utf-8")
    (OUT_DIR / "dsh-native-tray.svg").write_text(tray_svg_text, encoding="utf-8")

    with tempfile.TemporaryDirectory(prefix="dsh_icons_") as tmp:
        tmp_dir = Path(tmp)
        profile_dir = tmp_dir / "browser_profile"

        # 逐尺寸独立光栅化主图标与托盘专用图标
        main_cache: dict[int, Image.Image] = {}
        for sz in sorted(set(APP_ICO_SIZES) | set(APP_PNG_SIZES)):
            if sz >= 32:
                main_cache[sz] = render_svg_size(browser, main_svg_text, sz, tmp_dir, profile_dir)

        tray_cache: dict[int, Image.Image] = {}
        for sz in TRAY_ICO_SIZES:
            tray_cache[sz] = render_svg_size(browser, tray_svg_text, sz, tmp_dir, profile_dir)

        # 导出多尺寸透明 PNG（Linux 窗口/托盘/打包使用）
        for sz in APP_PNG_SIZES:
            main_cache[sz].save(OUT_DIR / f"dsh-native-{sz}.png", format="PNG", optimize=True)
        tray_cache[64].save(OUT_DIR / "dsh-native-tray-64.png", format="PNG", optimize=True)

        # 打包 EXE/窗口主 ICO：<=24px 选用无 N 标托盘版确保极小尺寸锐利，>=32px 选用完整主图标
        app_entries = [(sz, tray_cache[sz] if sz <= 24 else main_cache[sz]) for sz in APP_ICO_SIZES]
        pack_ico_png(app_entries, OUT_DIR / "dsh-native.ico")

        # 打包 Windows 系统托盘专用 ICO（全 DPI 均隐藏 N 标）
        tray_entries = [(sz, tray_cache[sz]) for sz in TRAY_ICO_SIZES]
        pack_ico_png(tray_entries, OUT_DIR / "dsh-native-tray.ico")

    print(f"已生成全套 DSH-N 透明原生图标 -> {OUT_DIR}")


if __name__ == "__main__":
    main()
