#include "modules/memo/memo_manager.hpp"

#include <algorithm>
#include <cstring>
#include <ctime>
#include <mutex>

#include "esp_log.h"
#include "nvs.h"

#include "modules/config/watch_config.hpp"

namespace watch_memo {
namespace {

constexpr const char *TAG = "WatchMemo";
constexpr const char *kNvsNamespace = "watch_memo";
constexpr const char *kNvsBlobKey = "memos_v1";
constexpr uint32_t kBlobMagic = 0x564D454DU; /* "VMEM" */

struct StoredRecord {
    uint16_t id = 0;
    uint8_t valid = 0;
    uint8_t done = 0;
    int64_t created_epoch = 0;
    char text[kMaxMemoTextBytes]{};
};

struct StoredBlob {
    uint32_t magic = kBlobMagic;
    uint16_t next_id = 1;
    uint16_t count = 0;
    StoredRecord items[kMaxMemos]{};
};

std::mutex s_mu;
std::vector<MemoItem> s_memos;
uint16_t s_next_id = 1;
uint32_t s_revision = 1;
bool s_initialized = false;

std::string clean_memo_text(const std::string &raw)
{
    size_t b = 0;
    while (b < raw.size() && static_cast<unsigned char>(raw[b]) <= ' ') ++b;
    size_t e = raw.size();
    while (e > b && static_cast<unsigned char>(raw[e - 1]) <= ' ') --e;
    std::string out;
    out.reserve(std::min(e - b, kMaxMemoTextBytes - 1));
    bool prev_sp = false;
    for (size_t i = b; i < e; ++i) {
        const unsigned char c = static_cast<unsigned char>(raw[i]);
        if (c == '\r' || c == '\n' || c == '\t') {
            if (!prev_sp && !out.empty()) {
                out.push_back(' ');
                prev_sp = true;
            }
            continue;
        }
        if (c < 0x20) continue;
        if (c == ' ') {
            if (prev_sp) continue;
            prev_sp = true;
        } else {
            prev_sp = false;
        }
        out.push_back(static_cast<char>(c));
    }
    while (!out.empty() && out.back() == ' ') out.pop_back();
    if (out.size() >= kMaxMemoTextBytes) {
        size_t lim = kMaxMemoTextBytes - 1;
        while (lim > 0 && (static_cast<unsigned char>(out[lim]) & 0xC0) == 0x80) --lim;
        out.resize(lim);
    }
    return out;
}

} // namespace

MemoManager &MemoManager::get_instance()
{
    static MemoManager inst;
    return inst;
}

void MemoManager::init()
{
    {
        std::lock_guard<std::mutex> lock(s_mu);
        if (s_initialized) return;
        s_initialized = true;
    }
    load_from_nvs();
    ESP_LOGI(TAG, "MemoManager initialized (%u memos)", static_cast<unsigned>(list().size()));
}

void MemoManager::load_from_nvs()
{
    StoredBlob blob{};
    const bool loaded = watch_config::run_on_internal_stack([&blob]() {
        nvs_handle_t h = 0;
        if (nvs_open(kNvsNamespace, NVS_READONLY, &h) != ESP_OK) return false;
        size_t len = sizeof(blob);
        const esp_err_t err = nvs_get_blob(h, kNvsBlobKey, &blob, &len);
        nvs_close(h);
        return err == ESP_OK && len == sizeof(blob) && blob.magic == kBlobMagic;
    });
    if (!loaded) return;

    std::lock_guard<std::mutex> lock(s_mu);
    s_memos.clear();
    uint16_t max_id = 0;
    const size_t n = std::min<size_t>(blob.count, kMaxMemos);
    for (size_t i = 0; i < n; ++i) {
        const auto &r = blob.items[i];
        if (!r.valid || r.id == 0) continue;
        char safe[kMaxMemoTextBytes]{};
        std::memcpy(safe, r.text, kMaxMemoTextBytes - 1);
        safe[kMaxMemoTextBytes - 1] = '\0';
        std::string txt = clean_memo_text(safe);
        if (txt.empty()) continue;
        MemoItem item{};
        item.id = r.id;
        item.done = (r.done != 0);
        item.created_epoch = r.created_epoch;
        item.text = std::move(txt);
        if (item.id > max_id) max_id = item.id;
        s_memos.push_back(std::move(item));
    }
    s_next_id = std::max<uint16_t>(blob.next_id, static_cast<uint16_t>(max_id + 1));
    if (s_next_id == 0) s_next_id = 1;
    ++s_revision;
}

bool MemoManager::save_to_nvs_locked()
{
    StoredBlob blob{};
    blob.magic = kBlobMagic;
    blob.next_id = s_next_id;
    blob.count = static_cast<uint16_t>(std::min(s_memos.size(), kMaxMemos));
    for (size_t i = 0; i < blob.count; ++i) {
        const auto &m = s_memos[i];
        auto &r = blob.items[i];
        r.id = m.id;
        r.valid = 1;
        r.done = m.done ? 1 : 0;
        r.created_epoch = m.created_epoch;
        std::snprintf(r.text, sizeof(r.text), "%s", m.text.c_str());
    }
    return watch_config::run_on_internal_stack([&blob]() {
        nvs_handle_t h = 0;
        if (nvs_open(kNvsNamespace, NVS_READWRITE, &h) != ESP_OK) return false;
        const bool ok = nvs_set_blob(h, kNvsBlobKey, &blob, sizeof(blob)) == ESP_OK &&
                        nvs_commit(h) == ESP_OK;
        nvs_close(h);
        return ok;
    });
}

std::vector<MemoItem> MemoManager::list() const
{
    std::lock_guard<std::mutex> lock(s_mu);
    return s_memos;
}

size_t MemoManager::undone_count() const
{
    std::lock_guard<std::mutex> lock(s_mu);
    size_t c = 0;
    for (const auto &m : s_memos) {
        if (!m.done) ++c;
    }
    return c;
}

std::optional<MemoItem> MemoManager::latest_undone() const
{
    std::lock_guard<std::mutex> lock(s_mu);
    for (const auto &m : s_memos) {
        if (!m.done) return m;
    }
    return std::nullopt;
}

uint16_t MemoManager::add(const std::string &raw_text)
{
    std::string text = clean_memo_text(raw_text);
    if (text.empty()) return 0;

    std::lock_guard<std::mutex> lock(s_mu);
    const auto backup = s_memos;
    const uint16_t backup_next = s_next_id;

    MemoItem item{};
    item.id = s_next_id++;
    if (s_next_id == 0) s_next_id = 1;
    item.done = false;
    item.created_epoch = static_cast<int64_t>(std::time(nullptr));
    item.text = std::move(text);

    s_memos.insert(s_memos.begin(), std::move(item));
    if (s_memos.size() > kMaxMemos) {
        /* Prefer evicting the oldest completed memo before evicting an active one. */
        auto it = s_memos.end();
        for (auto rit = s_memos.rbegin(); rit != s_memos.rend(); ++rit) {
            if (rit->done) {
                it = std::prev(rit.base());
                break;
            }
        }
        if (it != s_memos.end()) s_memos.erase(it);
        else s_memos.pop_back();
    }
    if (!save_to_nvs_locked()) {
        s_memos = backup;
        s_next_id = backup_next;
        return 0;
    }
    ++s_revision;
    return s_memos.front().id;
}

bool MemoManager::set_done(uint16_t id, bool done)
{
    std::lock_guard<std::mutex> lock(s_mu);
    for (auto &m : s_memos) {
        if (m.id == id) {
            if (m.done == done) return true;
            const bool prev = m.done;
            m.done = done;
            if (!save_to_nvs_locked()) {
                m.done = prev;
                return false;
            }
            ++s_revision;
            return true;
        }
    }
    return false;
}

bool MemoManager::toggle_done(uint16_t id)
{
    std::lock_guard<std::mutex> lock(s_mu);
    for (auto &m : s_memos) {
        if (m.id == id) {
            m.done = !m.done;
            if (!save_to_nvs_locked()) {
                m.done = !m.done;
                return false;
            }
            ++s_revision;
            return true;
        }
    }
    return false;
}

bool MemoManager::remove(uint16_t id)
{
    std::lock_guard<std::mutex> lock(s_mu);
    auto it = std::find_if(s_memos.begin(), s_memos.end(), [id](const MemoItem &m) { return m.id == id; });
    if (it == s_memos.end()) return false;
    const auto backup = s_memos;
    s_memos.erase(it);
    if (!save_to_nvs_locked()) {
        s_memos = backup;
        return false;
    }
    ++s_revision;
    return true;
}

size_t MemoManager::clear_done()
{
    std::lock_guard<std::mutex> lock(s_mu);
    const auto backup = s_memos;
    const size_t before = s_memos.size();
    s_memos.erase(std::remove_if(s_memos.begin(), s_memos.end(),
                                 [](const MemoItem &m) { return m.done; }),
                  s_memos.end());
    const size_t removed = before - s_memos.size();
    if (removed == 0) return 0;
    if (!save_to_nvs_locked()) {
        s_memos = backup;
        return 0;
    }
    ++s_revision;
    return removed;
}

uint32_t MemoManager::revision() const
{
    std::lock_guard<std::mutex> lock(s_mu);
    return s_revision;
}

} // namespace watch_memo
