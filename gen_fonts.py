"""Regenerate the UI fonts so that Chinese SSIDs and all UI strings render."""
import os
import subprocess
import sys

BASE = os.path.join(
    os.path.dirname(os.path.abspath(__file__)),
    "brookesia-s31", "examples", "agent", "chatbot",
    "main", "modules", "display", "fonts",
)
FONT = os.environ.get("UI_FONT_PATH", r"C:\Windows\Fonts\msyhbd.ttf")

scanned = ""
with open(os.path.join(BASE, "glyphs_uniq.txt"), encoding="utf-8") as f:
    for line in f:
        scanned += line.strip()

# GB2312 level 1 (3755 most common simplified characters): 0xB0A1-0xD7F9
gb = []
for hi in range(0xB0, 0xD8):
    for lo in range(0xA1, 0xFF):
        try:
            gb.append(bytes([hi, lo]).decode("gb2312"))
        except UnicodeDecodeError:
            pass
gb_l1 = "".join(gb)

extra = "".join([
    "加密", "开放", "找到", "点击", "输入", "密码", "正在", "扫描", "没有", "失败",
    "重试", "右上角", "提交", "至少", "明文", "删除", "切换", "连接", "选择", "网络",
    "信号", "个", "位", "已", "请", "先", "再", "次", "确认", "设备", "名称", "版本",
])
print("gb2312 level1 chars:", len(gb_l1), "scanned:", len(scanned))


def run(size, symbols, out):
    cmd = [
        "npx", "--yes", "lv_font_conv@1.5.2",
        "--font", FONT,
        "--size", str(size),
        "--bpp", "4",
        "--format", "lvgl",
        "--no-compress",
        "-r", "0x20-0x7F",
        "--symbols", symbols,
        "-o", os.path.join(BASE, out),
        "--lv-include", "lvgl.h",
    ]
    print("generating", out, "symbols:", len(symbols))
    subprocess.run(cmd, check=True, shell=True)


small = "".join(sorted(set(scanned + extra) - set(chr(i) for i in range(0x20, 0x80))))
big = "".join(sorted(set(gb_l1 + scanned + extra) - set(chr(i) for i in range(0x20, 0x80))))
run(14, big, "font_ui_14.c")
icon_glyphs = "对话相机册乐游戏钟设关音乐关于聊拍听玩时设关闭闹钟天气心率步数"
run(28, "".join(sorted(set(small + icon_glyphs))), "font_ui_28.c")
run(20, big, "font_ui_20.c")
print("done")
