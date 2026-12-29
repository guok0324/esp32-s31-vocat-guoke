#!/usr/bin/env python3
"""Offline continuation/End regression. Real reply clock + controller, fake clock/agent; no serial or voice."""
import os
import subprocess
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
MAIN = ROOT / "brookesia-s31/examples/agent/chatbot/main"
s = (MAIN / "modules/ai_agents.cpp").read_text(encoding="utf-8")
m = (MAIN / "main.cpp").read_text(encoding="utf-8")
agent_dir = ROOT / "brookesia-s31/service/agent/brookesia_agent_xiaozhi/src"
agent = (agent_dir / "agent_xiaozhi.cpp").read_text(encoding="utf-8")


def section(a, b):
    i = s.index(a)
    return s[i:s.index(b, i)]


def run():
    user = section("void AI_Agents::process_emote_when_user_speaking_text_got()", "AgentHelper::EventId::UserSpeakingTextGot")
    ack = section("void AI_Agents::process_emote_when_agent_speaking_text_got()", "AgentHelper::EventId::AgentSpeakingTextGot")
    # Replay the real display callback branches with a stub for the emote queue.
    speaking = section("void AI_Agents::process_emote_when_speaking_status_changed()",
                       "void AI_Agents::process_emote_when_listening_status_changed()")
    user_body = user[user.index("if (text.find_first_not_of"):user.rindex("    };")]
    start_body = speaking[speaking.index("if (!s_has_voice_caption"):speaking.index("        } else {\n            is_speaking_ = false;")]
    agent_body = ack[ack.index("if (display_text.empty()"):ack.rindex("    };")]
    assert "s_has_voice_caption.store(false" in speaking
    assert "request_voice_end" not in user
    assert "vocat_xiaozhi_new_turn(text_data.text)" in agent
    assert "request_voice_end" not in ack
    assert "VoiceEnd::Model" in section('add("Conversation.End"', 'add("Alarm.Control"')
    assert "VoiceEnd::Control" in section("void end_voice_after_single_turn()", "} // namespace")
    assert "ai_agents_poll_voice_exit();" in m
    assert "schedule_voice_handoff(10000)" not in section("void end_voice_after_single_turn()", "} // namespace")
    interrupt = agent[agent.index("bool XiaoZhi::on_interrupt_speaking()"):agent.index("bool XiaoZhi::on_manual_start_listening()")]
    assert interrupt.index("reply_fence.cancel()") < interrupt.index("vocat_xiaozhi_new_turn(nullptr)") < interrupt.index("set_speaking(false)")
    assert interrupt.index("set_speaking(false)") < interrupt.index("get_chat_mode() != ChatMode::Manual") < interrupt.index("set_listening(true)")
    assert "vocat_xiaozhi_reply_finished(token)" in agent
    assert "if (!ending && is_xiaozhi_audio_channel_opened()" in agent
    code = r'''
#include <atomic>
namespace watch_audio { inline void retry_focus() {} }
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <cassert>
#include "private/reply_fence.hpp"
#include "modules/audio/music_reply.hpp"
watch_audio::MusicReply s_music_reply;
std::atomic_bool s_drop_music_repeat{false};
using esp_brookesia::agent::ReplyFence;
#define __attribute__(a)
extern "C" void vocat_xiaozhi_retry_reply(bool) {}
#define ESP_LOGI(tag, ...) ((void)0)
#define ESP_LOGW(tag, ...) ((void)0)
#define BROOKESIA_DESCRIBE_TO_STR(x) 1
int requests = 0;
bool queue_ok = true;
struct AgentHelper {
    enum class FunctionId { TriggerGeneralAction };
    static bool call_function_async(FunctionId, int) { ++requests; return queue_ok; }
};
int64_t clock_ms = 100;
int64_t esp_timer_get_time() { return clock_ms * 1000; }
std::atomic<bool> s_agent_awake{true}, s_conversation_enabled{true};
std::atomic<bool> s_voice_search_active{false}, s_cam_voice_active{false};
std::optional<int> s_voice_music;
bool s_voice_page_exit = false;
std::mutex s_voice_music_mutex;
''' + section("std::string trim_voice_text(", "std::string strip_voice_search_fillers(") + section(
        "bool is_dismiss_command(", "void launch_voice_music()") + section(
        'extern "C" void vocat_xiaozhi_new_turn(const char *utterance)', "bool ai_agents_is_bt_music_playing()") + r'''
std::atomic<bool> s_has_voice_caption{false};
struct EmoteHelper {
    enum class FunctionId { SetEventMessage };
    static inline std::string shown;
    static void call_function_async(FunctionId, int, const std::string &line = {}) { shown = line; }
};
void show_user(const std::string& text){''' + user_body + r'''}
void show_start(){''' + start_body + r'''}
void show_reply(const std::string& display_text){''' + agent_body + r'''}
int main() {
    show_user("播放音乐");show_start();show_reply("");
    assert(EmoteHelper::shown=="播放音乐");
    show_reply("好的");show_start();assert(EmoteHelper::shown=="好的");
    s_has_voice_caption=false;show_user("  ");show_start();assert(EmoteHelper::shown.empty());
    s_agent_awake=false;show_user("迟到字幕");assert(EmoteHelper::shown.empty());
    s_agent_awake=true;puts("PASS user caption -> TTS start -> reply, empty and stale messages");
    for (auto s : {"退下", "请退下！", "小智，退下吧。", "你可以退下了", "小智小智，请你退下。", " 退下 ! "})
        assert(is_dismiss_command(s));
    for (auto s : {"", "不要退下", "不要让小智退下", "退下是什么意思", "说一句退下", "播放退下", "退下后提醒我", "退下？",
                   "“退下”", "‘退下’", "小智，‘退下’", "退下一步", "先别退下", "退下吧，不，继续说", "谢谢", "好了", "我说的是退下", "小智，我没说退下"})
        assert(!is_dismiss_command(s));
    // A decision can precede START, arrive during TTS, or arrive late. It
    // must not depend on the presence or contents of an assistant caption.
    ReplyFence fence;
    auto begin = [&](){ vocat_xiaozhi_new_turn(nullptr); requests=0; queue_ok=true; };
    auto start = [&](){ auto id=fence.start(clock_ms); vocat_xiaozhi_reply_started(id); return id; };
    auto frame = [&](){
        auto token=fence.enter_packet(clock_ms); assert(token);
        fence.leave_packet(token, clock_ms, true, 60);
    };
    auto finish = [&](uint32_t token, bool stop, unsigned packets){
        auto result=fence.check(token,clock_ms);
        assert(result.wait_ms==0 && result.stopped==stop && result.packets==packets);
        assert(fence.check(token,clock_ms).wait_ms==-1);
        return vocat_xiaozhi_reply_finished(token);
    };
    for(auto source : {VoiceEnd::None,VoiceEnd::Model,VoiceEnd::Control,VoiceEnd::Explicit}){
        const bool end=source!=VoiceEnd::None;
        for(int order=0;order<3;++order) for(bool stop : {false,true}){
            begin();
            if(end && order==0) assert(request_voice_end(source));
            auto token=start();
            for(int n=0;n<48;n++){
                if(end && order==1 && n==3) assert(request_voice_end(source));
                frame();clock_ms+=60;ai_agents_poll_voice_exit();assert(!requests);
            }
            if(stop) {
                assert(fence.stop(clock_ms)==token);assert(fence.check(token,clock_ms).wait_ms==120);
                clock_ms+=120;
            } else {
                clock_ms+=3939;assert(fence.check(token,clock_ms).wait_ms==1);
                ++clock_ms;
            }
            bool ending=finish(token,stop,48);
            assert(ending==(end && order!=2));
            if(end && order==2) assert(request_voice_end(source));
            ai_agents_poll_voice_exit(); assert(requests==int(end));
            assert(voice_handoff_pending()==end);
            assert(!fence.stop(clock_ms));assert(!fence.current());
        }
    }
    begin(); vocat_xiaozhi_new_turn("退下");assert(s_voice_end==VoiceEnd::Explicit);
    vocat_xiaozhi_new_turn("接着讲");assert(!s_dismiss_pending);
    vocat_xiaozhi_new_turn("好的那没事了");assert(!s_dismiss_pending); // End comes from model, not a string match.
    assert(request_voice_end(VoiceEnd::Model));assert(s_voice_end==VoiceEnd::Model);
    // A normal follow-up, then an explicit End in the same awake session.
    begin(); auto token=start(); frame(); clock_ms+=200; assert(fence.stop(clock_ms));clock_ms+=120;
    assert(!finish(token,true,1)); assert(!requests);
    vocat_xiaozhi_new_turn(nullptr); token=start(); assert(request_voice_end(VoiceEnd::Model));
    frame(); clock_ms+=4000; assert(finish(token,false,1)); assert(requests==1);
    // A late UDP packet must be budgeted even if MQTT STOP arrives first.
    begin();token=start(); assert(fence.stop(clock_ms)==token);
    clock_ms+=80;assert(fence.check(token,clock_ms).wait_ms==40);frame();
    clock_ms+=40;assert(fence.stop(clock_ms)==token);assert(fence.check(token,clock_ms).wait_ms==100);
    clock_ms+=100;assert(!finish(token,true,1));
    begin();auto old=token;token=start();assert(request_voice_end(VoiceEnd::Model));
    assert(!vocat_xiaozhi_reply_finished(old));assert(!requests && !s_dismiss_reply_stopped);
    // No projected deadline can close an ongoing turn. A burst of 16 packets
    // must reserve its full negotiated duration plus output margin, even on STOP.
    begin(); clock_ms=UINT32_MAX-100; token=start(); assert(request_voice_end(VoiceEnd::Model));
    for(int n=0;n<220;n++){frame();clock_ms+=60;ai_agents_poll_voice_exit();assert(!requests);}
    for(int n=0;n<16;n++) frame();
    assert(fence.stop(clock_ms)==token);assert(fence.check(token,clock_ms).wait_ms==1040);
    clock_ms+=1040;auto inflight=fence.enter_packet(clock_ms);
    assert(fence.check(token,clock_ms).wait_ms>0);
    fence.leave_packet(inflight,clock_ms,true,60);clock_ms+=140;
    assert(finish(token,true,237));assert(requests==1);
    // A sentence can still arrive after a network gap. Do not treat a
    // general speaking=false (interrupt, power or navigation) as TTS STOP.
    begin(); token=start(); frame(); clock_ms+=3900;fence.sentence(clock_ms);
    clock_ms+=100; assert(fence.check(token,clock_ms).wait_ms==3900);
    for(auto entry : {VoiceEnd::Explicit,VoiceEnd::Model}){
        assert(request_voice_end(entry)); fence.cancel(); vocat_xiaozhi_new_turn(nullptr);
        auto next=start(); clock_ms+=20000;
        assert(fence.check(token,clock_ms).wait_ms==-1);assert(!requests && !voice_handoff_pending());
        token=next;
    }
    // A new turn cancels old decisions; never synthesize Sleep on ordinary speech.
    begin();token=start();assert(request_voice_end(VoiceEnd::Model));vocat_xiaozhi_new_turn(nullptr);
    clock_ms+=10000;assert(!finish(token,false,0)); assert(!requests);
    begin(); assert(request_voice_end(VoiceEnd::Control)); clock_ms+=9999;
    ai_agents_poll_voice_exit();assert(!requests); ++clock_ms;ai_agents_poll_voice_exit();assert(requests==1);
    // Duplicate End and explicit fallback merge. Busy queues may retry, but must
    // not keep the listening indicator suppressed after a rejected submission.
    begin();token=start();assert(request_voice_end(VoiceEnd::Model));
    assert(request_voice_end(VoiceEnd::Explicit));assert(s_voice_end==VoiceEnd::Model);
    queue_ok=false;fence.stop(clock_ms);clock_ms+=120;assert(!finish(token,true,0));assert(!voice_end_queued());
    clock_ms+=1999;ai_agents_poll_voice_exit();assert(requests==1);
    ++clock_ms;queue_ok=true;ai_agents_poll_voice_exit();assert(requests==2);
    vocat_xiaozhi_new_turn(nullptr);clock_ms+=3000;ai_agents_poll_voice_exit();assert(requests==2);
    begin();queue_ok=false;assert(request_voice_end(VoiceEnd::Model));clock_ms+=10000;
    for(int n=0;n<10;n++){ai_agents_poll_voice_exit();clock_ms+=2000;}
    assert(requests==3 && !s_dismiss_pending);
    for(int i=0;i<6;i++){
        begin();
        if(i==0)s_voice_search_active=true;
        if(i==1)s_cam_voice_active=true;
        if(i==2)s_conversation_enabled=false;
        if(i==3)s_voice_page_exit=true;
        if(i==4)s_voice_music=1;
        if(i==5)s_agent_awake=false;
        assert(!request_voice_end(VoiceEnd::Model)); assert(!requests);
        s_voice_search_active=false; s_cam_voice_active=false; s_conversation_enabled=true;
        s_voice_page_exit=false; s_voice_music.reset(); s_agent_awake=true;
    }
    begin(); token=start(); s_voice_music=1;
    assert(vocat_xiaozhi_reply_finished(token) && !requests);
    s_voice_music.reset();
    auto &ack = s_music_reply;
    assert(!ack.observe("正在为你播放。"));
    ack.arm();
    assert(!ack.observe("好，") && !ack.observe("正在为你播放。"));
    assert(!ack.observe("% Custom.Conversation.End"));
    assert(ack.observe("好，") && ack.observe("正在为你播放。"));
    assert(!ack.observe("播放失败，请重试。"));
    assert(!ack.observe("好，"));
    ack.arm();
    assert(!ack.observe("好，正在为你播放。"));
    assert(ack.observe("好，正在为你播放。"));
    begin();
    assert(!ack.observe("好，正在为你播放。"));
    std::puts("PASS music acknowledgement, duplicate End and reset");
    std::puts("PASS 24 continuation/End order cases, mixed turns, missing STOP, interrupt, burst/feed fence, long speech, cancellation, retries and exclusions");
}
'''
    with tempfile.TemporaryDirectory(prefix="vocat-voice-") as tmp:
        p = Path(tmp)
        source = p / "test.cpp"
        source.write_text(code, encoding="utf-8")
        exe = p / ("verify.exe" if os.name == "nt" else "verify")
        cmd = (["cl", "/nologo", "/EHsc", "/std:c++20", "/utf-8", "/I" + str(agent_dir), "/I" + str(MAIN), str(source), "/Fe:" + str(exe)]
               if os.name == "nt" else [os.environ.get("CXX","c++"), "-std=c++20", "-I", str(agent_dir), "-I", str(MAIN), str(source), "-o", str(exe)])
        subprocess.run(cmd, cwd=p, check=True)
        subprocess.run([str(exe)], cwd=p, check=True)


if __name__ == "__main__":
    run()
