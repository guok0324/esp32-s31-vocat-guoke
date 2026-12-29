"""Build the production Game Hub with host LVGL 9, deterministic input and fake storage.

In a VS x64 developer prompt with CMake and Ninja, run python tools/test_vocat_games.py.
Uses managed LVGL and cJSON sources installed by the firmware build. For a prebuilt
16-bit LVGL with compressed fonts, pass --lvgl-lib <lvgl.lib> --conf <lv_conf.h>.
All generated files live in the ignored firmware build directory.
"""
import argparse
from pathlib import Path
import re
import subprocess

ROOT = Path(__file__).resolve().parents[1]
APP = ROOT / "brookesia-s31/examples/agent/chatbot"
MODULES = APP / "main/modules"
SCREEN = MODULES / "display/screens"
EMOTE = ROOT / "brookesia-s31/service/expression/brookesia_expression_emote"
WORK = APP / "build/games-host"


def read(path):
    return path.read_text(encoding="utf-8")


def write(name, source):
    path = WORK / name
    if not path.exists() or read(path) != source:
        path.write_text(source, encoding="utf-8")


def fragment(text, start, end):
    i = text.index(start)
    return text[i:text.index(end, i)]


def prepare():
    WORK.mkdir(parents=True, exist_ok=True)
    common = read(SCREEN / "common.hpp")
    widgets = read(MODULES / "display/ui/ui_widgets.cpp")
    constants = [x for x in common.splitlines() if x.startswith("#define WI_")]
    card = fragment(common, "inline void style_card(", "\n}") + "\n}"
    pill = fragment(widgets, "lv_obj_t *create_solid_pill(", "\n}") + "\n}"
    pill = pill.replace("**label_out)", "**label_out = nullptr)")
    write("widgets.inc", "\n".join(constants + [card, pill]))
    declaration = fragment(read(SCREEN / "apps_extra.hpp"), "class ScreenGame :", "\n};")
    declaration = declaration.replace("private:", "public:").replace(" override", "")
    declaration = "class ScreenGame {" + declaration.split("{", 1)[1] + "\n};\n"
    body = read(SCREEN / "game_hub.cpp")
    body = body[body.index("namespace {"):]
    body = re.sub(r"    : StateBase[^\n]+\n", "", body)
    write("games.inc", declaration + body)
    stats = MODULES / "game"
    header = read(stats / "game_stats.hpp")
    body = read(stats / "game_stats.cpp")
    write("stats.inc", header + "\n" + body[body.index("namespace watch_game {"):])
    for name in ("font_ui_14", "font_ui_20", "font_icons", "font_ui_extra",
                 "font_ui_14_supp", "font_ui_20_supp", "font_vocat_supplement"):
        source = read(MODULES / f"display/fonts/{name}.c")
        source = source.replace('#include "font_glyph_cache.h"', "")
        write(name + ".c", source.replace("vocat_font_get_bitmap_cached", "lv_font_get_bitmap_fmt_txt"))


def build_lvgl():
    write("lv_conf.h", """#ifndef LV_CONF_H
#define LV_CONF_H
#define LV_USE_FONT_COMPRESSED 1
#define LV_COLOR_DEPTH 16
#define LV_MEM_SIZE (2U * 1024 * 1024)
#define LV_USE_LOG 1
#define LV_LOG_PRINTF 1
#define LV_USE_ASSERT_OBJ 1
#define LV_USE_ASSERT_MEM_INTEGRITY 1
#define LV_USE_ASSERT_STYLE 1
#define LV_USE_ASSERT_NULL 1
#define LV_USE_ASSERT_MALLOC 1
#define LV_ASSERT_HANDLER abort();
#define LV_ASSERT_HANDLER_INCLUDE <stdlib.h>
#endif
""")
    build = WORK / "lvgl"
    subprocess.run(["cmake", "-S", str(APP / "managed_components/lvgl__lvgl"), "-B", str(build),
                    "-G", "Ninja", "-DCMAKE_BUILD_TYPE=Release", "-DCMAKE_TRY_COMPILE_CONFIGURATION=Release",
                    f"-DLV_BUILD_CONF_DIR={WORK}", "-DCONFIG_LV_BUILD_EXAMPLES=OFF",
                    "-DCONFIG_LV_BUILD_DEMOS=OFF", "-DCONFIG_LV_USE_THORVG_INTERNAL=OFF",
                    "-DBUILD_SHARED_LIBS=OFF"], check=True)
    subprocess.run(["cmake", "--build", str(build), "--parallel", "8", "--target", "lvgl"], check=True)
    return build / "lib/lvgl.lib"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--lvgl-lib", type=Path)
    parser.add_argument("--conf", type=Path)
    config = parser.parse_args()
    if bool(config.lvgl_lib) != bool(config.conf):
        parser.error("Provide both --lvgl-lib and --conf, or neither.")
    prepare()
    if config.conf:
        write("lv_conf.h", read(config.conf))
    else:
        config.lvgl_lib = build_lvgl()
    for name in ("esp_timer.h", "gfx.h"):
        write(name, "#pragma once\n")
    cjson = APP / "managed_components/espressif__cjson/cJSON"
    opts = ["/nologo", "/utf-8", "/O2", "/MD", "/DLV_CONF_INCLUDE_SIMPLE", "/I.",
            "/DCJSON_HIDE_SYMBOLS", "/I" + str(cjson),
            "/I" + str(APP / "managed_components/lvgl__lvgl"), "/I" + str(SCREEN),
            "/I" + str(EMOTE / "include"), "/I" + str(EMOTE / "src")]
    subprocess.run(["cl", *opts, "/c", "/std:c17", str(cjson / "cJSON.c")], cwd=WORK, check=True)
    fonts = sorted(WORK.glob("font*.c"))
    if any(not f.with_suffix(".obj").exists() or f.with_suffix(".obj").stat().st_mtime < max(
           f.stat().st_mtime, (WORK / "lv_conf.h").stat().st_mtime)
           for f in fonts):
        subprocess.run(["cl", *opts, "/c", "/std:c17", *map(str, fonts)], cwd=WORK, check=True)
    subprocess.run(["cl", *opts, "/std:c++20", "/EHsc", str(Path(__file__).with_suffix(".cpp").resolve()),
                    "cJSON.obj", *[str(f.with_suffix(".obj")) for f in fonts], str(config.lvgl_lib.resolve()),
                    "/Fe:games.exe"], cwd=WORK, check=True)
    subprocess.run([str(WORK / "games.exe")], cwd=WORK, check=True)


if __name__ == "__main__":
    main()
