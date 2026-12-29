"""Compile production media-focus methods with a deterministic playback device."""
import os
import re
import subprocess
import tempfile
from pathlib import Path

root = Path(__file__).resolve().parents[1] / "brookesia-s31"
helper = root / "service/framework/brookesia_service_helper/include/brookesia/service_helper/media"
src = (root / "service/media/brookesia_service_audio/src/audio_playback.cpp").read_text(encoding="utf8")
# The framework dispatches by ordinal. Its zero-parameter macro discards
# the function_id argument, so testing method implementations alone is insufficient.
schema = (helper / "audio.hpp").read_text(encoding="utf8")
service = (root / "service/media/brookesia_service_audio/include/brookesia/service_audio/service_audio.hpp").read_text(encoding="utf8")
tables = service.split("FunctionHandlerMap get_function_handlers() override")[1:]
assert len(tables) == 3
for group, table in zip(("Playback", "Encoder", "Decoder"), tables):
    enum = schema.split("enum class " + group + "FunctionId : uint8_t {", 1)[1].split("};", 1)[0]
    ids = re.findall(r"^\s*(\w+)(?:\s*=\s*\d+)?,", enum, re.M)
    ids = [item for item in ids if item != "Max"]
    spec = schema.split(group.upper() + "_FUNCTION_SPECS = {{", 1)[1].split("};", 1)[0]
    names = re.findall(r'^ {16}\.name = "(\w+)"', spec, re.M)
    calls = re.findall(r"Helper::FunctionId::(\w+)", table.split("};", 1)[0])
    assert ids == names == calls, (group, ids, names, calls)
    print("PASS", group, len(ids), "service handler positions")
begin = src.index("std::expected<void, std::string> AudioPlayback::sync_playback_focus()")
end = src.index("std::expected<void, std::string> AudioPlayback::function_stop()", begin)
cpp = r"""
#include "playback_focus.hpp"
#include <algorithm>
#include <array>
#include <cassert>
#include <cstdio>
#include <string>
#include <expected>
#include <optional>
namespace helper = esp_brookesia::service::helper;
using namespace helper;
#define BROOKESIA_LOG_TRACE_GUARD_WITH_THIS()
#define BROOKESIA_LOGI(...)
enum class AudioPlayState {Playing,Paused,Idle};
enum class PlaylistPhase {PlayingCurrentItem,WaitingToStart};
bool expired;
bool (*vocat_music_stop_due)() = []{return expired;};
struct AudioPlayback {
    struct {unsigned session_id=27; PlaylistPhase phase=PlaylistPhase::PlayingCurrentItem; int current_url_index=3;} playlist_state_;
    AudioPlayState play_state_=AudioPlayState::Playing;
    bool pause_requested_=false, stop_for_pending_interrupt_=false, focus_deferred_=false;
    FocusTicket focus_ticket_;
    bool desired_mute_=false, success=true;
    int applied_output_=30, desired_volume_=30;
    std::optional<int> pending_interrupt_request_;
    AudioPlayback *playback_iface_=this;
    int pauses=0,resumes=0,starts=0;
    bool pause(){++pauses; return success;}
    bool resume(){++resumes; return success;}
    void play_playlist_url_at_index(int index){assert(index==3); ++starts;}
    void cancel_playlist_scheduled_task(){focus_deferred_=false; focus_ticket_.clear();}
    void suspend_playlist_scheduled_task(){}
    void resume_playlist_scheduled_task(){}
    bool apply_control_state_to_hal(){applied_output_=playback_focus.output_volume(desired_mute_?0:desired_volume_);return true;}
    std::expected<void,std::string> sync_playback_focus(),function_pause(),function_resume();
    void sync(){assert(sync_playback_focus());}
    void paused(){pause_requested_=false; play_state_=AudioPlayState::Paused;sync();}
};
""" + src[begin:end] + r"""
int main(){
    auto &f=playback_focus;
    using A=AudioOwner;
    std::array owners{A::Camera,A::Monitor,A::Call,A::Voice,A::Recording,A::Alarm,A::Timer,A::Decoder};
    unsigned count=0;
    for(auto a:owners) for(auto b:owners) for(auto c:owners) {
        if(a==b || a==c || b==c) continue;
        std::array sequence{a,b,c};
        std::sort(sequence.begin(),sequence.end());
        do {
            AudioPlayback t;
            for(auto x:{a,b,c}) {
                assert(f.set(x,true));t.sync();
                assert(!f.set(x,true));t.sync();
                assert(t.pauses==1);t.paused();assert(!t.function_resume());
            }
            for(auto x:sequence) {
                assert(f.set(x,false)); t.sync();assert(!f.set(x,false)); t.sync();
                assert(t.resumes==int(!f.held()));
            }
            ++count;
        } while(std::next_permutation(sequence.begin(),sequence.end()));
    }
    for(int i=0; i<8; ++i) {
        AudioPlayback t;
        if(i==0) t.paused();
        f.set(A::Monitor,true);t.sync();
        if(i!=1) t.paused();
        if(i==2) f.cancel_resume();
        if(i==3) t.playlist_state_.session_id++;
        if(i==4) expired=true;
        if(i==5) assert(t.function_pause());
        if(i==6) t.play_state_=AudioPlayState::Idle;
        if(i==7) t.desired_volume_=78;
        f.set(A::Monitor,false); t.sync();
        if(i==1){assert(t.resumes==0); t.paused();}
        assert(t.resumes==int(i==1||i==7));
        if(i==7) assert(t.applied_output_==78);
        expired=false;
    }
    AudioPlayback t;
    f.set(A::Call,true);t.success=false;assert(!t.sync_playback_focus());t.success=true;t.sync();t.paused();
    f.set(A::Alarm,true);f.set(A::Bell,true);t.desired_mute_=true;t.sync();assert(t.applied_output_==70);
    f.set(A::Bell,false);f.set(A::Alarm,false);t.sync();assert(!t.applied_output_ && !t.resumes);
    f.set(A::Call,false);t.sync();assert(t.resumes==1 && !t.applied_output_);
    for(bool cancel:{false,true}) {
        AudioPlayback q;q.playlist_state_.phase=PlaylistPhase::WaitingToStart;q.focus_deferred_=true;
        q.focus_ticket_.remember(27,f.intent()); f.set(A::Monitor,true);q.sync();assert(!q.starts);
        if(cancel) f.cancel_resume();
        f.set(A::Monitor,false);q.sync();q.sync();assert(q.starts==int(!cancel));
    }
    printf("PASS %u overlapping owner orderings, intent, stale session, expiry, manual pause, deferred start, volume and retry\n",count);
}
"""
with tempfile.TemporaryDirectory() as temp:
    folder = Path(temp)
    (folder / "focus.cpp").write_text(cpp, encoding="utf8")
    cmd = (["cl", "/nologo", "/utf-8", "/EHsc", "/std:c++latest", "/I" + str(helper), "focus.cpp"]
           if os.name == "nt" else ["c++", "-std=c++23", "-I" + str(helper), "focus.cpp", "-o", "focus"])
    subprocess.run(cmd, cwd=folder, check=True)
    subprocess.run([str(folder / ("focus.exe" if os.name == "nt" else "focus"))], check=True)
