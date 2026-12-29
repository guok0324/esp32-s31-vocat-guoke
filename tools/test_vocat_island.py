"""Run the real VoCat island logic on a host C++20 compiler, without IDF."""
from pathlib import Path
import os
import shutil
import subprocess
import tempfile
import textwrap


ROOT = Path(__file__).resolve().parents[1]
EMOTE = ROOT / "brookesia-s31/service/expression/brookesia_expression_emote"
APP = ROOT / "brookesia-s31/examples/agent/chatbot"
MODULES = APP / "main/modules"


def fragment(path, start, stop):
    # Fail visibly if a production function moves. Never fall back to a copy.
    text = path.read_text(encoding="utf-8")
    begin = text.index(start)
    end = text.index(stop, begin)
    return textwrap.dedent(text[begin:end])


def prepare(work):
    # GFX stubs cannot reproduce IDF's cache-disabled stack assertion. Check
    # the actual display configuration used by the timed SYS icon reload too.
    setup = fragment(MODULES / "display/display.cpp", "bool Display::start_expression_emote_assets()",
                     "EmoteHelper::FunctionId::LoadAssetsSource")
    if ".task_stack_in_ext = true" in setup and ".flag_enable_mmap = true" not in setup:
        raise RuntimeError("GFX on a PSRAM stack requires mapped partition icons")
    # esp_timer and the GFX hooks are supplied by test_vocat_island.cpp.
    for name in ("esp_timer.h", "gfx.h"):
        (work / name).write_text("#pragma once\n", encoding="utf-8")
    agent = MODULES / "ai_agents.cpp"
    src = {
        "recent": (MODULES / "alarm/alarm_manager.cpp",
                   "std::optional<NotificationItem> AlarmManager::recent_notification()",
                   "std::vector<NotificationItem> AlarmManager::list_notifications()"),
        "captions": (agent, "static std::string to_lower_ascii(", "service::ServiceBinding camera_video_decoder_binding;"),
        "choose": (agent, "const auto notice = watch_alarm::AlarmManager::get_instance().recent_notification();",
                   "std::string msg;"),
        "encode": (agent, "const auto key = pair.primary == Item::Notice",
                   "if (EmoteHelper::call_function_async"),
        "prompts": (EMOTE / "src/emote.cpp", "struct IslandPrompts {", "struct EmoteEventMsgResult"),
        "pace": (EMOTE / "src/emote.cpp", "// Dispatch timed prompts", "auto set_result = emote_set_event_msg_or_toast"),
        "decode": (EMOTE / "src/emote.cpp", "island::Pair items{native_event == EMOTE_MGR_EVT_IDLE",
                   "// Dispatch timed prompts"),
    }
    timers = (EMOTE / "src/private/gfx_animation_timers.c").read_text(encoding="utf-8")
    begin = timers.index("static void island_text_tick(")
    end = timers.index("\n}", timers.index("void brookesia_gfx_start_island_marquee(", begin))
    (work / "ticker.inc").write_text(timers[begin:end + 2].replace(
        "gfx_obj_t *obj = arg;", "auto *obj = static_cast<gfx_obj_t *>(arg);"), encoding="utf-8")
    for name, args in src.items():
        (work / f"{name}.inc").write_text(fragment(*args), encoding="utf-8")


def main():
    build = APP / "build"
    build.mkdir(exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="island-host-", dir=build) as tmp:
        work = Path(tmp)
        prepare(work)
        source = Path(__file__).with_suffix(".cpp").resolve()
        cxx = os.environ.get("CXX") or ("cl" if os.name == "nt" else "c++")
        if not shutil.which(cxx):
            raise SystemExit(f"{cxx} not found. Use a Developer Command Prompt or set CXX.")
        includes = [work, EMOTE / "include", EMOTE / "src", MODULES / "power"]
        if Path(cxx).stem.lower() in ("cl", "clang-cl"):
            exe = work / "test.exe"
            args = ["/nologo", "/std:c++20", "/O2", "/EHsc", "/utf-8", "/W4",
                    *(f"/I{i}" for i in includes), f"/Fe{exe}"]
        else:
            exe = work / ("test.exe" if os.name == "nt" else "test")
            args = ["-std=c++20", "-O2", "-pthread", "-Wall", "-Wextra",
                    *(f"-I{i}" for i in includes), "-o", exe]
        subprocess.run([cxx, *args, source], cwd=work, check=True)
        subprocess.run([exe], cwd=work, check=True, timeout=30)


if __name__ == "__main__":
    main()
