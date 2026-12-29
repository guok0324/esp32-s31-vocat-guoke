/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: CC0-1.0
 */
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace watch_doodle {

constexpr size_t kMaxStrokes = 48;
constexpr size_t kMaxPoints = 720;
constexpr size_t kMaxStrokePoints = 600;
constexpr size_t kMaxLetters = 24;
constexpr size_t kMaxRawBytes = 4096;

/* 8 curated luminous RGB888 colors on pure #000000 glass (zero RGB565 banding). */
inline constexpr uint32_t kPaletteHex[8] = {
    0xFF4D8D, /* Rose */
    0xFF9F1C, /* Amber */
    0xFFE047, /* Gold */
    0x34E58C, /* Mint */
    0x29D3FF, /* Cyan */
    0x7C8CFF, /* Periwinkle */
    0xD36BFF, /* Violet */
    0xF5F6FA, /* Ivory */
};

/* Core brush radii in 360x360 pixels for width_idx 0..2 (fine / medium / bold). */
inline constexpr int kBrushRadius[3] = {2, 4, 6};

struct Point {
    uint8_t x = 0;   /* 0..255 mapped to 0..359 */
    uint8_t y = 0;   /* 0..255 mapped to 0..359 */
    uint8_t dt4 = 0; /* delta ms / 4 (0..1020 ms) */
};

struct Stroke {
    uint8_t color = 0;
    uint8_t width = 1;
    uint16_t start_ms = 0;
    std::vector<Point> pts;
};

struct LetterMeta {
    uint64_t id = 0;
    uint32_t ts = 0;
    uint16_t duration_ms = 0;
    uint8_t stroke_count = 0;
    bool from_cloud = true;
    bool read = false;
    bool pending_send = false;
    bool send_failed = false;
    bool send_uncertain = false;
    bool read_pending = false;
    bool delete_pending = false;
    int32_t binding_generation = -1;
    std::string sender;
};

bool decode_vdl(const uint8_t *raw, size_t len, std::vector<Stroke> &out, uint16_t *dur_out = nullptr);
bool decode_vdl_b64(const std::string &b64, std::vector<Stroke> &out, uint16_t *dur_out = nullptr);
bool encode_vdl_raw(const std::vector<Stroke> &strokes, std::vector<uint8_t> &raw_out,
                    uint16_t &dur_out, uint8_t &sc_out);
bool encode_vdl_b64(const std::vector<Stroke> &strokes, std::string &b64_out,
                    uint16_t &dur_out, uint8_t &sc_out);

void init();
std::vector<LetterMeta> list();
uint32_t unread_count();
bool get_meta(uint64_t id, LetterMeta &out);
bool load_payload_raw(uint64_t id, std::vector<uint8_t> &raw_out);

/** Returns true if newly added (false if duplicate or invalid). */
bool add_incoming(uint64_t id, uint32_t ts, const std::string &sender, const std::string &b64,
                  int32_t binding_generation = -1);

/** Stores an outgoing Watch->Cloud letter locally and returns its local_id (0 on error). */
uint64_t add_outgoing(const std::vector<uint8_t> &raw, uint16_t dur_ms, uint8_t sc,
                      int32_t binding_generation);

/** Updates local_id to server_id once cloud confirms receipt. */
bool confirm_outgoing(uint64_t local_id, uint64_t server_id, uint32_t ts, bool ok,
                      int32_t binding_generation);

// The outbox is independent of the best-effort cloud telemetry queue.
enum class SyncKind { Send, Read, Delete };
struct SyncItem {
    SyncKind kind = SyncKind::Read;
    uint64_t id = 0;
    int32_t binding_generation = -1;
    std::string b64;
};
bool queue_outgoing(uint64_t id, int32_t binding_generation);
// Only an authenticated binding can retire old sync work. -1 forgets that
// confirmation without changing any letters. True means the UI needs a refresh.
bool reconcile_binding(int32_t confirmed_generation);
bool next_sync(int32_t binding_generation, int64_t now_us, SyncItem &item);
void sync_transmitted(const SyncItem &item);
bool expire_outgoing(int64_t now_us, bool disconnected);

/** Marks a letter read locally (returns true if transitioned unread -> read). */
bool mark_read(uint64_t id);

/** Refuses in-flight sends. Server deletes apply only to the matching binding. */
bool remove(uint64_t id, bool from_server = false, int32_t binding_generation = -1);

} // namespace watch_doodle
