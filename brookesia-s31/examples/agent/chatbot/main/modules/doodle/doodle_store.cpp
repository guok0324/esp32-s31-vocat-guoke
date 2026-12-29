/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: CC0-1.0
 */
#include "modules/doodle/doodle_store.hpp"

#include <algorithm>
#include <cerrno>
#include <iterator>
#include <utility>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <mutex>
#include <sys/stat.h>
#include <unistd.h>

#include "cJSON.h"
#include "esp_log.h"
#include "esp_random.h"
#include "mbedtls/base64.h"

#include "modules/display/display.hpp"
#include "modules/storage/storage_manager.hpp"

namespace watch_doodle {
namespace {

constexpr const char *TAG = "DoodleStore";
constexpr const char *kDirPath = "/sdcard/.mailbox";
constexpr const char *kIndexPath = "/sdcard/.mailbox/index.json";
constexpr const char *kIndexTmp = "/sdcard/.mailbox/index.tmp";
constexpr size_t kRamFallbackMax = 8;
constexpr size_t kMaxIndexEntries = 2 * kMaxLetters; // visible letters + deferred deletes
constexpr size_t kMaxIndexBytes = 32768;
constexpr uint64_t kLocalBase = 9000000000ULL;
constexpr int64_t kAckTimeoutUs = 30000000LL;

struct Entry {
    LetterMeta meta;
    int64_t sent_us = 0;
    bool send_ready = false;  // wait for a durable draft before a network attempt when SD is present
    bool ram_only = false;    // created without a card; retain until a complete snapshot succeeds
    std::vector<uint8_t> ram_raw; /* populated when SD unavailable or recently received */
};

std::mutex s_mu;
std::vector<Entry> s_entries;
int32_t s_confirmed_generation = -1;
bool s_loaded = false;
bool s_dirty = false;
bool s_saving = false;
uint64_t s_next_local_id = 0;
uint32_t s_card_generation = 0;
bool s_had_card = false;
bool s_index_ok = false;
std::vector<uint64_t> s_retired; // unlink only after committing the replacement index
bool same_card_locked()
{
    return s_had_card && s_index_ok && storage::sd_ready() && storage::sd_generation() == s_card_generation;
}

uint32_t now_epoch()
{
    const time_t t = std::time(nullptr);
    return (t > 1700000000) ? static_cast<uint32_t>(t) : 0u;
}

uint16_t rd_le16(const uint8_t *p)
{
    return static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8);
}

void wr_le16(std::vector<uint8_t> &buf, uint16_t v)
{
    buf.push_back(static_cast<uint8_t>(v & 0xFF));
    buf.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
}

bool decode_b64_to_raw(const std::string &b64, std::vector<uint8_t> &raw_out)
{
    if (b64.empty() || b64.size() > 6400) return false;
    size_t out_len = 0;
    const size_t cap = (b64.size() * 3) / 4 + 4;
    raw_out.resize(cap);
    const int rc = mbedtls_base64_decode(raw_out.data(), raw_out.size(), &out_len,
                                         reinterpret_cast<const unsigned char *>(b64.data()), b64.size());
    if (rc != 0 || out_len < 10 || out_len > kMaxRawBytes) {
        raw_out.clear();
        return false;
    }
    raw_out.resize(out_len);
    return true;
}

bool validate_raw_header(const uint8_t *raw, size_t len, uint8_t &sc_out, uint16_t &dur_out)
{
    if (!raw || len < 10 || len > kMaxRawBytes) return false;
    if (raw[0] != 'V' || raw[1] != 'D' || raw[2] != 'L' || raw[3] != '1') return false;
    const uint8_t sc = raw[5];
    const uint16_t dur = rd_le16(raw + 6);
    if (sc < 1 || sc > kMaxStrokes || dur > 20000) return false;
    size_t off = 10;
    size_t total_pts = 0;
    for (uint8_t i = 0; i < sc; ++i) {
        if (off + 5 > len) return false;
        const uint16_t n = rd_le16(raw + off + 3);
        off += 5;
        if (n < 1 || n > kMaxStrokePoints || off + static_cast<size_t>(n) * 3 > len) return false;
        total_pts += n;
        off += static_cast<size_t>(n) * 3;
    }
    if (total_pts < 1 || total_pts > 900) return false;
    sc_out = sc;
    dur_out = std::max<uint16_t>(300, dur);
    return true;
}

void letter_file_path(uint64_t id, char *buf, size_t cap)
{
    std::snprintf(buf, cap, "%s/%llu.vdl", kDirPath, static_cast<unsigned long long>(id));
}

// Caller holds SdAccess for the whole read. Never promote a partial read to a new ID.
bool read_payload_file(uint64_t id, std::vector<uint8_t> &out)
{
    char path[64];
    letter_file_path(id, path, sizeof(path));
    FILE *f = std::fopen(path, "rb");
    if (!f) return false;
    const long size = std::fseek(f, 0, SEEK_END) == 0 ? std::ftell(f) : -1;
    bool ok = size >= 10 && size <= static_cast<long>(kMaxRawBytes) && std::fseek(f, 0, SEEK_SET) == 0;
    if (ok) {
        out.resize(static_cast<size_t>(size));
        ok = std::fread(out.data(), 1, out.size(), f) == out.size();
    }
    std::fclose(f);
    if (!ok) out.clear();
    return ok;
}

// FAT does not replace an existing name with rename(). Never unlink the last
// good index on a failed write. A reset between the renames leaves index.bak.
constexpr const char *kBackup = "/sdcard/.mailbox/index.bak";

bool write_file_atomic(const char *final_path, const char *tmp_path, const void *data, size_t len,
                       bool index = false)
{
    FILE *f = std::fopen(tmp_path, "wb");
    if (!f) return false;
    const bool ok = std::fwrite(data, 1, len, f) == len;
    const bool closed = std::fclose(f) == 0;
    if (ok && closed) {
        if (std::rename(tmp_path, final_path) == 0) return true;
        if (index && (errno == EEXIST || errno == EACCES)) {
            if ((::unlink(kBackup) == 0 || errno == ENOENT) && std::rename(final_path, kBackup) == 0) {
                if (std::rename(tmp_path, final_path) == 0) return true;
                std::rename(kBackup, final_path);
            }
        }
    }
    ::unlink(tmp_path);
    return false;
}

bool store_snapshot(const std::vector<LetterMeta> &meta,
                    const std::vector<std::pair<uint64_t, std::vector<uint8_t>>> &payloads)
{
    if (meta.size() > kMaxIndexEntries) return false;
    if (mkdir(kDirPath, 0775) != 0 && errno != EEXIST) return false;
    for (const auto &kv : payloads) {
        char path[64], tmp[68];
        letter_file_path(kv.first, path, sizeof(path));
        struct stat st{};
        if (stat(path, &st) == 0) {
            if (static_cast<size_t>(st.st_size) != kv.second.size()) return false;
            continue; // IDs are immutable; never replace a different letter's file.
        }
        if (errno != ENOENT) return false;
        std::snprintf(tmp, sizeof(tmp), "%s.t", path);
        if (!write_file_atomic(path, tmp, kv.second.data(), kv.second.size())) return false;
    }
    auto *arr = cJSON_CreateArray();
    if (!arr) return false;
    bool ok = true;
    for (const auto &m : meta) {
        auto *o = cJSON_CreateObject();
        if (!o || !cJSON_AddItemToArray(arr, o)) {
            cJSON_Delete(o);
            ok = false;
            break;
        }
        // On restart never guess that a missing ACK means a failed delivery.
        ok = cJSON_AddNumberToObject(o, "id", static_cast<double>(m.id)) &&
             cJSON_AddNumberToObject(o, "ts", m.ts) &&
             cJSON_AddNumberToObject(o, "dur", m.duration_ms) &&
             cJSON_AddNumberToObject(o, "sc", m.stroke_count) &&
             cJSON_AddBoolToObject(o, "in", m.from_cloud) &&
             cJSON_AddBoolToObject(o, "rd", m.read) &&
             cJSON_AddStringToObject(o, "s", m.sender.c_str()) &&
             cJSON_AddNumberToObject(o, "gen", m.binding_generation) &&
             cJSON_AddBoolToObject(o, "failed", m.send_failed) &&
             cJSON_AddBoolToObject(o, "uncertain", m.pending_send || m.send_uncertain) &&
             cJSON_AddBoolToObject(o, "read_pending", m.read_pending) &&
             cJSON_AddBoolToObject(o, "delete_pending", m.delete_pending);
        if (!ok) break;
    }
    char *txt = ok ? cJSON_PrintUnformatted(arr) : nullptr;
    cJSON_Delete(arr);
    if (!txt) return false;
    const size_t length = std::strlen(txt);
    ok = length <= kMaxIndexBytes && write_file_atomic(kIndexPath, kIndexTmp, txt, length, true);
    cJSON_free(txt);
    return ok;
}

bool fail_unprepared_locked()
{
    bool changed = false;
    for (auto &e : s_entries) {
        if (e.meta.pending_send && !e.send_ready && !e.sent_us) {
            e.meta.pending_send = false;
            e.meta.send_failed = true;
            changed = true;
        }
    }
    return changed;
}

void schedule_persist()
{
    {
        std::lock_guard<std::mutex> lk(s_mu);
        // Mutation and dirty marking are atomic under s_mu. In particular an older
        // save must not retire a path before the ACK's replacement index commits.
        if (!s_dirty || s_saving || !same_card_locked() || s_entries.size() > kMaxIndexEntries) return;
        s_saving = true;
    }
    if (Display::get_instance().post_backend_task([]() {
        for (;;) {
            std::vector<LetterMeta> meta;
            std::vector<std::pair<uint64_t, std::vector<uint8_t>>> payloads;
            uint32_t generation;
            storage::SdAccess sd;
            {
                std::lock_guard<std::mutex> lk(s_mu);
                if (!sd || !same_card_locked() || !s_dirty) { s_saving = false; return; }
                generation = s_card_generation;
                for (const auto &e : s_entries) {
                    meta.push_back(e.meta);
                    if (!e.meta.delete_pending && !e.ram_raw.empty()) {
                        payloads.emplace_back(e.meta.id, e.ram_raw);
                    }
                }
                s_dirty = false;
            }
            const bool ok = store_snapshot(meta, payloads);
            std::unique_lock<std::mutex> lk(s_mu);
            if (generation != s_card_generation || !same_card_locked()) { s_saving = false; return; }
            if (s_dirty) continue; // new entries must not be evicted before their own save
            if (!ok) {
                ESP_LOGW(TAG, "Mailbox save failed; retaining in-memory letters");
                const bool changed = fail_unprepared_locked();
                s_dirty = true;
                s_saving = false;
                lk.unlock();
                if (changed) Display::get_instance().on_doodle_list_changed();
                return;
            } else {
                for (const auto id : s_retired) {
                    // Re-delivery can reintroduce an ID while the old snapshot is saving.
                    if (std::any_of(s_entries.begin(), s_entries.end(),
                                    [id](const Entry &e) { return e.meta.id == id; })) continue;
                    char path[64];
                    letter_file_path(id, path, sizeof(path));
                    ::unlink(path);
                }
                s_retired.clear();
                size_t cached = 0;
                for (auto &e : s_entries) {
                    e.ram_only = false;
                    if (e.meta.pending_send) e.send_ready = true;
                    if (e.ram_raw.empty() || e.meta.pending_send || e.meta.send_failed || e.meta.send_uncertain) continue;
                    if (++cached > kRamFallbackMax) std::vector<uint8_t>().swap(e.ram_raw);
                }
            }
            s_saving = false;
            return;
        }
    })) return;
    bool changed;
    {
        std::lock_guard<std::mutex> lk(s_mu);
        changed = fail_unprepared_locked();
        s_saving = false;
    }
    if (changed) Display::get_instance().on_doodle_list_changed();
}

bool load_index_locked(std::vector<Entry> &disk)
{
    FILE *f = std::fopen(kIndexPath, "rb");
    if (!f) {
        if (errno != ENOENT) return false;
        f = std::fopen(kBackup, "rb");
        if (!f) return errno == ENOENT;
    }
    if (std::fseek(f, 0, SEEK_END) != 0) { std::fclose(f); return false; }
    const long sz = std::ftell(f);
    if (sz <= 0 || sz > static_cast<long>(kMaxIndexBytes) || std::fseek(f, 0, SEEK_SET) != 0) { std::fclose(f); return false; }
    std::string raw(static_cast<size_t>(sz), '\0');
    const auto rd = std::fread(raw.data(), 1, raw.size(), f);
    std::fclose(f);
    if (rd != raw.size()) return false;
    cJSON *arr = cJSON_ParseWithOpts(raw.c_str(), nullptr, true);
    bool ok = cJSON_IsArray(arr);
    cJSON *it = nullptr;
    cJSON_ArrayForEach(it, arr) {
        auto field = [&](const char *key) { return cJSON_GetObjectItemCaseSensitive(it, key); };
        auto num = [&](const char *key) { return cJSON_GetNumberValue(field(key)); };
        if (!cJSON_IsObject(it) || disk.size() >= kMaxIndexEntries ||
            !(num("id") > 0 && num("id") <= 9007199254740991.0) ||
            !(num("ts") >= 0 && num("ts") <= UINT32_MAX) ||
            !(num("dur") >= 0 && num("dur") <= UINT16_MAX) ||
            !(num("sc") > 0 && num("sc") <= kMaxStrokes) ||
            !cJSON_IsBool(field("in")) || !cJSON_IsBool(field("rd"))) { ok = false; break; }
        Entry e{};
        auto &m = e.meta;
        m.id = static_cast<uint64_t>(num("id"));
        m.ts = static_cast<uint32_t>(num("ts"));
        m.duration_ms = static_cast<uint16_t>(num("dur"));
        m.stroke_count = static_cast<uint8_t>(num("sc"));
        m.from_cloud = cJSON_IsTrue(field("in"));
        m.read = cJSON_IsTrue(field("rd"));
        m.binding_generation = cJSON_IsNumber(field("gen")) ? field("gen")->valueint : -1;
        m.read_pending = m.binding_generation >= 0 && cJSON_IsTrue(field("read_pending"));
        m.delete_pending = cJSON_IsTrue(field("delete_pending"));
        m.send_failed = cJSON_IsTrue(field("failed"));
        m.send_uncertain = !m.from_cloud && m.id >= kLocalBase && !m.send_failed;
        const char *sender = cJSON_GetStringValue(field("s"));
        m.sender = sender && *sender ? sender : (m.from_cloud ? "来自云端" : "发往云端");
        if (std::any_of(disk.begin(), disk.end(), [&](const Entry &d) { return d.meta.id == m.id; })) {
            ok = false; break;
        }
        disk.push_back(std::move(e));
    }
    cJSON_Delete(arr);
    return ok;
}

// True only on the first successful mount that merged unsaved RAM letters.
bool ensure_loaded_locked()
{
    const auto gen = storage::sd_generation();
    const bool ready = storage::sd_ready();
    if (s_loaded && s_card_generation == gen && s_had_card == ready) return false;
    if (s_had_card) {
        // Never copy the removed card's cached letters into its replacement.
        // If the first write after insertion was rejected, interrupted or failed,
        // only keep letters that were originally created *without* any card.
        s_entries.erase(std::remove_if(s_entries.begin(), s_entries.end(),
                                      [](const Entry &e) { return !e.ram_only; }), s_entries.end());
        s_retired.clear();
        s_dirty = !s_entries.empty();
    }
    s_card_generation = gen;
    s_had_card = ready;
    s_loaded = true;
    s_index_ok = false;
    if (!ready) return false;
    storage::SdAccess sd;
    std::vector<Entry> disk;
    if (!sd || !load_index_locked(disk) || storage::sd_generation() != gen || !storage::sd_ready()) {
        ESP_LOGW(TAG, "Mailbox index unavailable; refusing to overwrite");
        return false;
    }
    // Keep new RAM-only letters from a no-card boot, merging before any write.
    for (auto &d : disk) {
        auto it = std::find_if(s_entries.begin(), s_entries.end(), [&](const Entry &e) { return e.meta.id == d.meta.id; });
        if (it == s_entries.end()) s_entries.push_back(std::move(d));
        else if (d.meta.delete_pending || d.meta.read) *it = std::move(d);
    }
    // Overflow stays in memory; never replace a full card's index with a
    // truncated list. Successful tombstone syncs can free space for the merge.
    if (s_entries.size() > kMaxIndexEntries) ESP_LOGW(TAG, "Mailbox merge exceeds index capacity");
    s_index_ok = true;
    return s_dirty;
}

// Any caller (including cloud polling) can be first to observe a card change.
// Schedule after releasing the lock, even for early returns. A failed save does
// not turn subsequent read-only polls into a retry loop.
class MailboxLock {
    std::unique_lock<std::mutex> lock_{s_mu};
    bool flush_ = ensure_loaded_locked();

public:
    void changed() { s_dirty = flush_ = true; }
    ~MailboxLock()
    {
        if (!flush_) return;
        lock_.unlock();
        schedule_persist();
    }
};

void stop_pending_send(Entry &e)
{
    e.meta.pending_send = false;
    e.meta.send_uncertain = e.sent_us != 0;
    e.meta.send_failed = !e.meta.send_uncertain;
    e.sent_us = 0;
    e.send_ready = false;
}

// Retain old letters locally, including failed drafts. A new owner must neither
// receive the previous owner's work nor be blocked by unflushable tombstones.
bool reconcile_locked(int32_t generation)
{
    if (generation < 0 || generation != s_confirmed_generation) return false;
    bool changed = false;
    for (auto &e : s_entries) {
        auto &m = e.meta;
        if (m.binding_generation == generation) continue;
        if (m.delete_pending) {
            if (same_card_locked()) s_retired.push_back(m.id);
            changed = true;
            continue;
        }
        if (m.read_pending) {
            m.read_pending = false;
            changed = true;
        }
        if (m.pending_send) {
            stop_pending_send(e);
            changed = true;
        }
    }
    if (changed) {
        std::erase_if(s_entries, [generation](const Entry &e) {
            return e.meta.delete_pending && e.meta.binding_generation != generation;
        });
    }
    return changed;
}

// Never evict unsent work or unresolved sync operations just to create space.
bool make_room_locked()
{
    if (s_entries.size() >= kMaxIndexEntries) return false;
    const auto visible = std::count_if(s_entries.begin(), s_entries.end(), [](const Entry &e) { return !e.meta.delete_pending; });
    if (visible < static_cast<int>(kMaxLetters)) return true;
    auto it = std::find_if(s_entries.rbegin(), s_entries.rend(), [](const Entry &e) {
        const auto &m = e.meta;
        return !m.pending_send && !m.send_failed && !m.send_uncertain && !m.read_pending && !m.delete_pending;
    });
    if (it == s_entries.rend()) return false;
    if (same_card_locked()) s_retired.push_back(it->meta.id);
    s_entries.erase(std::next(it).base());
    return true;
}

} // namespace

bool decode_vdl(const uint8_t *raw, size_t len, std::vector<Stroke> &out, uint16_t *dur_out)
{
    out.clear();
    uint8_t sc = 0;
    uint16_t dur = 0;
    if (!validate_raw_header(raw, len, sc, dur)) return false;
    out.reserve(sc);
    size_t off = 10;
    for (uint8_t i = 0; i < sc; ++i) {
        Stroke s{};
        const uint8_t style = raw[off++];
        s.color = style & 0x07u;
        s.width = std::min<uint8_t>(2, (style >> 4) & 0x03u);
        s.start_ms = rd_le16(raw + off);
        off += 2;
        const uint16_t n = rd_le16(raw + off);
        off += 2;
        s.pts.resize(n);
        for (uint16_t k = 0; k < n; ++k) {
            s.pts[k].x = raw[off++];
            s.pts[k].y = raw[off++];
            s.pts[k].dt4 = raw[off++];
        }
        out.push_back(std::move(s));
    }
    if (dur_out) *dur_out = dur;
    return !out.empty();
}

bool decode_vdl_b64(const std::string &b64, std::vector<Stroke> &out, uint16_t *dur_out)
{
    std::vector<uint8_t> raw;
    if (!decode_b64_to_raw(b64, raw)) return false;
    return decode_vdl(raw.data(), raw.size(), out, dur_out);
}

bool encode_vdl_raw(const std::vector<Stroke> &strokes, std::vector<uint8_t> &raw_out,
                    uint16_t &dur_out, uint8_t &sc_out)
{
    raw_out.clear();
    size_t valid_sc = 0;
    size_t total_pts = 0;
    uint32_t max_t = 0;
    for (const auto &s : strokes) {
        if (s.pts.empty() || valid_sc >= kMaxStrokes) continue;
        if (s.pts.size() > kMaxStrokePoints || total_pts + s.pts.size() > kMaxPoints) return false;
        ++valid_sc;
        total_pts += s.pts.size();
        uint32_t t = s.start_ms;
        for (const auto &p : s.pts) t += static_cast<uint32_t>(p.dt4) * 4u;
        if (t > max_t) max_t = t;
    }
    if (valid_sc == 0 || total_pts == 0) return false;
    const uint16_t dur = static_cast<uint16_t>(std::clamp<uint32_t>(max_t, 300, 18000));
    raw_out.reserve(10 + valid_sc * 5 + total_pts * 3);
    raw_out.push_back('V');
    raw_out.push_back('D');
    raw_out.push_back('L');
    raw_out.push_back('1');
    raw_out.push_back(1);
    raw_out.push_back(static_cast<uint8_t>(valid_sc));
    wr_le16(raw_out, dur);
    wr_le16(raw_out, 0);

    size_t written_sc = 0;
    size_t written_pts = 0;
    for (const auto &s : strokes) {
        if (s.pts.empty() || written_sc >= valid_sc) continue;
        if (written_pts + s.pts.size() > kMaxPoints) break;
        ++written_sc;
        written_pts += s.pts.size();
        const uint8_t style = static_cast<uint8_t>(((s.width & 0x03u) << 4) | (s.color & 0x07u));
        raw_out.push_back(style);
        wr_le16(raw_out, s.start_ms);
        wr_le16(raw_out, static_cast<uint16_t>(s.pts.size()));
        for (const auto &p : s.pts) {
            raw_out.push_back(p.x);
            raw_out.push_back(p.y);
            raw_out.push_back(p.dt4);
        }
    }
    dur_out = dur;
    sc_out = static_cast<uint8_t>(written_sc);
    return true;
}

bool encode_vdl_b64(const std::vector<Stroke> &strokes, std::string &b64_out,
                    uint16_t &dur_out, uint8_t &sc_out)
{
    std::vector<uint8_t> raw;
    if (!encode_vdl_raw(strokes, raw, dur_out, sc_out)) return false;
    size_t olen = 0;
    const size_t cap = ((raw.size() + 2) / 3) * 4 + 4;
    b64_out.resize(cap);
    if (mbedtls_base64_encode(reinterpret_cast<unsigned char *>(b64_out.data()), b64_out.size(), &olen,
                              raw.data(), raw.size()) != 0) {
        b64_out.clear();
        return false;
    }
    b64_out.resize(olen);
    return true;
}

void init()
{
    MailboxLock lk;
}

std::vector<LetterMeta> list()
{
    MailboxLock lk;
    std::vector<LetterMeta> out;
    out.reserve(s_entries.size());
    for (const auto &e : s_entries) if (!e.meta.delete_pending) out.push_back(e.meta);
    return out;
}

uint32_t unread_count()
{
    MailboxLock lk;
    uint32_t c = 0;
    for (const auto &e : s_entries) {
        if (e.meta.from_cloud && !e.meta.read && !e.meta.delete_pending) ++c;
    }
    return c;
}

bool get_meta(uint64_t id, LetterMeta &out)
{
    MailboxLock lk;
    for (const auto &e : s_entries) {
        if (e.meta.id == id && !e.meta.delete_pending) {
            out = e.meta;
            return true;
        }
    }
    return false;
}

bool load_payload_raw(uint64_t id, std::vector<uint8_t> &raw_out)
{
    raw_out.clear();
    storage::SdAccess sd;
    {
        MailboxLock lk;
        const auto it = std::find_if(s_entries.begin(), s_entries.end(), [&](const Entry &e) {
            return e.meta.id == id && !e.meta.delete_pending;
        });
        if (it == s_entries.end()) return false;
        if (!it->ram_raw.empty()) { raw_out = it->ram_raw; return true; }
        if (!sd || !same_card_locked()) return false;
    }
    return read_payload_file(id, raw_out);
}

bool add_incoming(uint64_t id, uint32_t ts, const std::string &sender, const std::string &b64,
                  int32_t binding_generation)
{
    std::vector<uint8_t> raw;
    if (!decode_b64_to_raw(b64, raw)) return false;
    uint8_t sc = 0;
    uint16_t dur = 0;
    if (!validate_raw_header(raw.data(), raw.size(), sc, dur)) return false;

    {
        MailboxLock lk;
        for (const auto &e : s_entries) {
            if (e.meta.id == id) return false; /* duplicate */
        }
        if (!make_room_locked()) return false;
        Entry e{};
        e.meta.binding_generation = binding_generation;
        e.meta.id = id;
        e.meta.ts = ts > 0 ? ts : now_epoch();
        e.meta.duration_ms = dur;
        e.meta.stroke_count = sc;
        e.meta.from_cloud = true;
        e.meta.read = false;
        e.meta.sender = sender.empty() ? "来自云端" : sender;
        e.ram_only = !s_had_card;
        e.ram_raw = std::move(raw);
        s_entries.insert(s_entries.begin(), std::move(e));
        lk.changed();
    }
    ESP_LOGI(TAG, "Stored incoming doodle id=%llu strokes=%u dur=%ums",
             static_cast<unsigned long long>(id), static_cast<unsigned>(sc), static_cast<unsigned>(dur));
    return true;
}

uint64_t add_outgoing(const std::vector<uint8_t> &raw, uint16_t dur_ms, uint8_t sc,
                      int32_t binding_generation)
{
    if (binding_generation < 0) return 0;
    uint8_t vsc = 0;
    uint16_t vdur = 0;
    if (!validate_raw_header(raw.data(), raw.size(), vsc, vdur)) return 0;
    uint64_t lid = 0;
    {
        MailboxLock lk;
        if (!make_room_locked()) return 0;
        if (s_next_local_id == 0) s_next_local_id = kLocalBase + 1 + esp_random();
        do { lid = s_next_local_id++; } while (std::any_of(s_entries.begin(), s_entries.end(),
            [lid](const Entry &e) { return e.meta.id == lid; }));
        Entry e{};
        e.meta.id = lid;
        e.meta.binding_generation = binding_generation;
        e.meta.ts = now_epoch();
        e.meta.duration_ms = dur_ms > 0 ? dur_ms : vdur;
        e.meta.stroke_count = sc > 0 ? sc : vsc;
        e.meta.from_cloud = false;
        e.meta.read = true;
        e.meta.send_failed = true; // draft until explicitly queued
        e.meta.sender = "发往云端";
        e.ram_only = !s_had_card;
        e.ram_raw = raw;
        s_entries.insert(s_entries.begin(), std::move(e));
        lk.changed();
    }
    return lid;
}

bool queue_outgoing(uint64_t id, int32_t binding_generation)
{
    if (id < kLocalBase || binding_generation < 0) return false;
    std::vector<uint8_t> raw;
    uint8_t sc = 0;
    uint16_t dur = 0;
    if (!load_payload_raw(id, raw) || !validate_raw_header(raw.data(), raw.size(), sc, dur)) return false;
    {
        MailboxLock lk;
        auto it = std::find_if(s_entries.begin(), s_entries.end(), [id](const Entry &e) { return e.meta.id == id; });
        if (it == s_entries.end() || it->meta.from_cloud || it->meta.pending_send || it->meta.delete_pending ||
            it->meta.binding_generation != binding_generation) return false;
        if (s_confirmed_generation >= 0 && binding_generation != s_confirmed_generation) return false;
        if (s_had_card && (!same_card_locked() || s_entries.size() > kMaxIndexEntries)) return false;
        auto &m = it->meta;
        m.pending_send = true;
        m.send_failed = m.send_uncertain = false;
        it->sent_us = 0;
        it->send_ready = !s_had_card;
        it->ram_raw = std::move(raw);
        lk.changed();
    }
    return true;
}

bool reconcile_binding(int32_t confirmed_generation)
{
    if (confirmed_generation < 0) {
        std::lock_guard<std::mutex> lk(s_mu);
        s_confirmed_generation = -1;
        return false;
    }
    MailboxLock lk;
    s_confirmed_generation = confirmed_generation;
    if (!reconcile_locked(confirmed_generation)) return false;
    lk.changed();
    return true;
}

bool next_sync(int32_t binding_generation, int64_t now_us, SyncItem &item)
{
    if (binding_generation < 0) return false;
    MailboxLock lk;
    if (s_confirmed_generation >= 0 && binding_generation != s_confirmed_generation) return false;
    // A card may have been inserted since the authenticated welcome.
    if (reconcile_locked(binding_generation)) lk.changed();
    for (auto it = s_entries.rbegin(); it != s_entries.rend(); ++it) {
        auto &e = *it;
        auto &m = e.meta;
        if (m.binding_generation != binding_generation) continue;
        item.id = m.id;
        item.binding_generation = binding_generation;
        if (m.delete_pending || m.read_pending) {
            item.kind = m.delete_pending ? SyncKind::Delete : SyncKind::Read;
            return true;
        }
        if (!m.pending_send || !e.send_ready || e.sent_us || e.ram_raw.empty()) continue;
        item.kind = SyncKind::Send;
        item.b64.resize(((e.ram_raw.size() + 2) / 3) * 4 + 4);
        size_t n = 0;
        if (mbedtls_base64_encode(reinterpret_cast<unsigned char *>(item.b64.data()), item.b64.size(), &n,
                                  e.ram_raw.data(), e.ram_raw.size()) != 0) return false;
        item.b64.resize(n);
        e.sent_us = now_us;
        return true;
    }
    return false;
}

void sync_transmitted(const SyncItem &item)
{
    if (item.kind == SyncKind::Send) return; // wait for doodle_sent, not transport success
    if (item.kind == SyncKind::Delete) {
        remove(item.id, true, item.binding_generation);
        return;
    }
    {
        MailboxLock lk;
        for (auto &e : s_entries) {
            if (e.meta.id != item.id || e.meta.binding_generation != item.binding_generation) continue;
            e.meta.read_pending = false;
            lk.changed();
            break;
        }
    }
}

bool expire_outgoing(int64_t now_us, bool disconnected)
{
    bool changed = false;
    {
        std::lock_guard<std::mutex> lk(s_mu);
        for (auto &e : s_entries) {
            if (!e.meta.pending_send) continue;
            if (!disconnected && (!e.sent_us || now_us - e.sent_us < kAckTimeoutUs)) continue;
            stop_pending_send(e);
            s_dirty = true;
            changed = true;
        }
    }
    if (changed) schedule_persist();
    return changed;
}

bool confirm_outgoing(uint64_t local_id, uint64_t server_id, uint32_t ts, bool ok,
                      int32_t binding_generation)
{
    if (local_id < kLocalBase || binding_generation < 0) return false;
    {
        MailboxLock lk;
        auto it = std::find_if(s_entries.begin(), s_entries.end(),
            [local_id](const Entry &e) { return e.meta.id == local_id; });
        if (it == s_entries.end() || it->meta.from_cloud || it->meta.delete_pending) return false;
        auto &m = it->meta;
        if (m.binding_generation != binding_generation || (!m.pending_send && !m.send_uncertain)) return false;
        const bool accepted = ok && server_id && server_id < kLocalBase;
        if (accepted) {
            if (std::any_of(s_entries.begin(), s_entries.end(),
                            [server_id](const Entry &e) { return e.meta.id == server_id; })) return false;
            if (it->ram_raw.empty()) {
                // A late ACK can arrive after remount loaded only index metadata.
                storage::SdAccess sd;
                std::vector<uint8_t> raw;
                uint8_t sc;
                uint16_t dur;
                if (!sd || !same_card_locked() || !read_payload_file(local_id, raw) ||
                    !validate_raw_header(raw.data(), raw.size(), sc, dur)) return false;
                it->ram_raw = std::move(raw);
            }
        }
        it->sent_us = 0;
        it->send_ready = false;
        m.pending_send = m.send_uncertain = false;
        m.send_failed = !accepted;
        lk.changed();
        if (!m.send_failed) {
            if (same_card_locked()) s_retired.push_back(m.id);
            m.id = server_id;
            if (ts) m.ts = ts;
        }
    }
    return true;
}

bool mark_read(uint64_t id)
{
    bool changed = false;
    {
        MailboxLock lk;
        for (auto &e : s_entries) {
            if (e.meta.id == id && !e.meta.read && !e.meta.delete_pending) {
                e.meta.read = true;
                e.meta.read_pending = e.meta.binding_generation >= 0 && e.meta.from_cloud && id < kLocalBase &&
                    (s_confirmed_generation < 0 || e.meta.binding_generation == s_confirmed_generation);
                lk.changed();
                changed = true;
                break;
            }
        }
    }
    return changed;
}

bool remove(uint64_t id, bool from_server, int32_t binding_generation)
{
    bool found = false;
    {
        MailboxLock lk;
        for (auto it = s_entries.begin(); it != s_entries.end(); ++it) {
            if (it->meta.id != id) continue;
            if (it->meta.pending_send) return false;
            if (from_server && (binding_generation < 0 || it->meta.binding_generation != binding_generation)) return false;
            if (from_server || id >= kLocalBase || it->meta.binding_generation < 0 ||
                (s_confirmed_generation >= 0 && it->meta.binding_generation != s_confirmed_generation)) {
                if (same_card_locked()) s_retired.push_back(id);
                s_entries.erase(it);
            } else {
                it->meta.read_pending = false;
                it->meta.delete_pending = true;
                it->ram_raw.clear();
            }
            lk.changed();
            found = true;
            break;
        }
    }
    return found;
}

} // namespace watch_doodle
