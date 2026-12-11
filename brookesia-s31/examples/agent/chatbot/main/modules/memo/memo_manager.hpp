/*
 * Persistent Voice Memo / Quick Note store (NVS internal-SRAM safe).
 * Shared across ScreenMemo, MinusOne, Notification Center, and XiaoZhi MCP.
 */
#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace watch_memo {

constexpr size_t kMaxMemos = 12;
constexpr size_t kMaxMemoTextBytes = 96;

struct MemoItem {
    uint16_t id = 0;
    bool done = false;
    int64_t created_epoch = 0;
    std::string text;
};

class MemoManager {
public:
    static MemoManager &get_instance();

    void init();

    std::vector<MemoItem> list() const;
    size_t undone_count() const;
    std::optional<MemoItem> latest_undone() const;

    /* Returns newly assigned memo id (0 on empty text / NVS failure). */
    uint16_t add(const std::string &text);
    bool set_done(uint16_t id, bool done);
    bool toggle_done(uint16_t id);
    bool remove(uint16_t id);
    size_t clear_done();
    uint32_t revision() const;

private:
    MemoManager() = default;
    void load_from_nvs();
    bool save_to_nvs_locked();
};

} // namespace watch_memo
