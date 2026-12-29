#pragma once

#include <string>
#include <string_view>

namespace watch_audio {

// Per voice-music turn. Lets the first complete confirmation sentence speak
// normally regardless of persona wording, then drops duplicated confirmation
// sentences or back-to-back repeated TTS acknowledgements in the same turn.
class MusicReply {
public:
    void reset() { *this = {}; }
    void arm()
    {
        armed_ = true;
        completed_ = false;
        accum_bytes_ = 0;
        first_norm_.clear();
    }

    bool observe(std::string_view text)
    {
        if (!armed_) return false;
        if (text.empty() || text.starts_with("%") || text.starts_with("Custom.")) return false;

        const std::string norm = normalize(text);
        if (norm.empty()) return false;

        const bool cue = has_confirm_cue(text);
        const bool ack = is_short_ack(norm);
        const bool term = ends_sentence(text);

        if (completed_) {
            const bool overlap = !first_norm_.empty() &&
                ((norm.size() >= 6 && first_norm_.find(norm) != std::string::npos) ||
                 (first_norm_.size() >= 6 && norm.find(first_norm_) != std::string::npos));
            if (cue || ack || overlap) return true;
            return false;
        }

        if (cue) {
            completed_ = true;
            if (first_norm_.empty()) first_norm_ = norm;
            return false;
        }
        if (!ack) {
            if (first_norm_.empty()) first_norm_ = norm;
            accum_bytes_ += norm.size();
            if (accum_bytes_ >= 24 && term) {
                completed_ = true;
            }
        }
        return false;
    }

private:
    static bool has_confirm_cue(std::string_view t)
    {
        static constexpr std::string_view kCues[] = {
            "正在播放", "为你播放", "给你播放", "开始播放", "已播放", "已安排",
            "打开搜索", "搜索结果", "搜歌", "搜到", "帮你搜", "找到了", "找到啦",
            "点选", "点击播放", "点击听歌", "选一首", "播起", "播放《", "播放 ",
        };
        for (const auto cue : kCues) {
            if (t.find(cue) != std::string_view::npos) return true;
        }
        return false;
    }

    static bool is_short_ack(std::string_view n)
    {
        static constexpr std::string_view kAcks[] = {
            "好", "好的", "好呀", "好哒", "好滴", "好嘞", "好呢", "好啦",
            "行", "行呀", "行哒", "嗯", "嗯嗯", "收到", "没问题", "明白",
        };
        for (const auto ack : kAcks) {
            if (n == ack) return true;
        }
        return false;
    }

    static bool ends_sentence(std::string_view t)
    {
        while (!t.empty() && (t.back() == ' ' || t.back() == '\t' || t.back() == '\r' || t.back() == '\n')) {
            t.remove_suffix(1);
        }
        if (t.empty()) return false;
        const char last = t.back();
        if (last == '.' || last == '!' || last == '?' || last == '~') return true;
        static constexpr std::string_view kEnds[] = {"。", "！", "？", "～", "…"};
        for (const auto e : kEnds) {
            if (t.ends_with(e)) return true;
        }
        return false;
    }

    static std::string normalize(std::string_view s)
    {
        std::string out;
        out.reserve(s.size());
        for (size_t i = 0; i < s.size();) {
            const unsigned char c = static_cast<unsigned char>(s[i]);
            if (c <= 0x20 || c == ',' || c == '.' || c == '!' || c == '?' ||
                c == '~' || c == '"' || c == '\'' || c == ':' || c == ';') {
                ++i;
                continue;
            }
            if (i + 3 <= s.size()) {
                const std::string_view sv(s.data() + i, 3);
                if (sv == "，" || sv == "。" || sv == "！" || sv == "？" || sv == "、" ||
                    sv == "～" || sv == "…" || sv == "“" || sv == "”" || sv == "‘" ||
                    sv == "’" || sv == "「" || sv == "」" || sv == "《" || sv == "》" ||
                    sv == "：" || sv == "；" || sv == "　") {
                    i += 3;
                    continue;
                }
            }
            out.push_back(static_cast<char>((c >= 'A' && c <= 'Z') ? (c + ('a' - 'A')) : c));
            ++i;
        }
        return out;
    }

    bool armed_ = false;
    bool completed_ = false;
    size_t accum_bytes_ = 0;
    std::string first_norm_;
};

} // namespace watch_audio
