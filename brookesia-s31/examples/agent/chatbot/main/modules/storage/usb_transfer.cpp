#include "usb_transfer.hpp"
#include "sdkconfig.h"

#if CONFIG_ESP_BOARD_ESP32_S31_VOCAT
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <cmath>
#include <memory>
#include <string>
#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include "cJSON.h"
#include "driver/usb_serial_jtag.h"
#include "esp_crc.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_rom_sys.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "hal/usb_serial_jtag_ll.h"
#include "modules/alarm/alarm_manager.hpp"
#include "modules/display/display.hpp"
#include "modules/media/music_session.hpp"
#include "modules/storage/storage_manager.hpp"

namespace {
constexpr size_t kLegacyBlock = 16 * 1024;
constexpr size_t kMaxBlock = 64 * 1024;
constexpr size_t kUsbPacket = 64;
constexpr TickType_t kIoWait = pdMS_TO_TICKS(4000);
constexpr TickType_t kControlWait = pdMS_TO_TICKS(30000);
constexpr const char *kTag = "VoCatUSB";
TaskHandle_t s_worker = nullptr;
std::atomic_bool s_worker_finished{false};
constexpr char kHello[] = "VOCAT-SD/1";

struct TransferTiming {
    const int64_t started_us = esp_timer_get_time();
    int64_t usb_us = 0;
    int64_t sd_us = 0;
    int64_t finish_us = 0;

    void append(cJSON *item) const
    {
        cJSON_AddNumberToObject(item, "usb_ms", usb_us / 1000.0);
        cJSON_AddNumberToObject(item, "sd_ms", sd_us / 1000.0);
        cJSON_AddNumberToObject(item, "finish_ms", finish_us / 1000.0);
        cJSON_AddNumberToObject(item, "elapsed_ms", (esp_timer_get_time() - started_us) / 1000.0);
    }
};

int mute_console(const char *, va_list)
{
    return 0;
}

template<class Ready>
bool wait_fifo(Ready ready, TickType_t start, TickType_t timeout)
{
    // Spin across one 1 ms USB Full-Speed frame so consecutive bulk packets never stall on a scheduler tick.
    const auto spin_until = esp_timer_get_time() + 1200;
    do {
        if (ready()) return true;
        esp_rom_delay_us(2);
    } while (esp_timer_get_time() < spin_until);
    if (!usb_serial_jtag_is_connected() || xTaskGetTickCount() - start >= timeout) return false;
    vTaskDelay(1);
    return true;
}

bool send(const void *data, size_t size, bool flush = true)
{
    const auto *bytes = static_cast<const uint8_t *>(data);
    auto last_write = xTaskGetTickCount();
    int64_t last_yield_us = esp_timer_get_time();
    while (size) {
        if (const int n = usb_serial_jtag_ll_write_txfifo(bytes, std::min(size, kUsbPacket)); n > 0) {
            bytes += n;
            size -= n;
            last_write = xTaskGetTickCount();
            const int64_t now_us = esp_timer_get_time();
            if (now_us - last_yield_us >= 4000) {
                last_yield_us = now_us;
                vTaskDelay(1);
            }
        } else {
            if (!wait_fifo(usb_serial_jtag_ll_txfifo_writable, last_write, kIoWait)) return false;
            last_yield_us = esp_timer_get_time();
        }
    }
    if (!flush) return true;
    usb_serial_jtag_ll_txfifo_flush();
    while (!usb_serial_jtag_ll_txfifo_writable()) {
        if (!wait_fifo(usb_serial_jtag_ll_txfifo_writable, last_write, kIoWait)) return false;
    }
    // Terminate a full USB packet as well as a short one so the host receives it promptly.
    usb_serial_jtag_ll_txfifo_flush();
    return true;
}

bool send_json(cJSON *item)
{
    if (!item) return false;
    char *line = cJSON_PrintUnformatted(item);
    cJSON_Delete(item);
    if (!line) return false;
    std::string message(line);
    cJSON_free(line);
    message.push_back('\n');
    return send(message.data(), message.size());
}

bool reply(const char *event, bool ok = true)
{
    auto *item = cJSON_CreateObject();
    if (!item) return false;
    cJSON_AddBoolToObject(item, "ok", ok);
    cJSON_AddStringToObject(item, ok ? "event" : "error", event);
    return send_json(item);
}

int read_usb(void *data, size_t size, TickType_t wait)
{
    auto *out = static_cast<uint8_t *>(data);
    const auto start = xTaskGetTickCount();
    size_t total = 0;
    int64_t last_yield_us = esp_timer_get_time();
    do {
        while (total < size) {
            const int got = usb_serial_jtag_ll_read_rxfifo(out + total, std::min(size - total, kUsbPacket));
            if (got <= 0) break;
            total += static_cast<size_t>(got);
            if (size == 1) return 1;
            const int64_t now_us = esp_timer_get_time();
            if (now_us - last_yield_us >= 4000) {
                last_yield_us = now_us;
                vTaskDelay(1);
            }
        }
        if (total > 0) return static_cast<int>(total);
        if (wait == kControlWait) vTaskDelay(pdMS_TO_TICKS(10));
        else if (!wait_fifo(usb_serial_jtag_ll_rxfifo_data_available, start, wait)) break;
        last_yield_us = esp_timer_get_time();
    } while (usb_serial_jtag_is_connected() && xTaskGetTickCount() - start < wait);
    return 0;
}

const char *field(const cJSON *value, const char *name)
{
    return cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(value, name));
}

bool list_files(const std::string &path)
{
    using Directory = std::unique_ptr<DIR, decltype(&closedir)>;
    Directory dir(opendir(path.c_str()), closedir);
    if (!dir) return reply("Directory unavailable", false);
    while (const auto *entry = readdir(dir.get())) {
        if (entry->d_name[0] == '.') continue;
        const std::string full = path + '/' + entry->d_name;
        struct stat st{};
        if (stat(full.c_str(), &st) != 0) return reply("Cannot read directory entry", false);
        auto *item = cJSON_CreateObject();
        if (!item) return false;
        cJSON_AddStringToObject(item, "name", entry->d_name);
        cJSON_AddBoolToObject(item, "directory", S_ISDIR(st.st_mode));
        cJSON_AddNumberToObject(item, "size", st.st_size);
        cJSON_AddNumberToObject(item, "mtime", static_cast<double>(st.st_mtime));
        if (!send_json(item)) return false;
    }
    return reply("done");
}

bool download(const std::string &path, uint8_t *buffer, size_t buf_size)
{
    TransferTiming timing;
    struct File {
        int fd;
        ~File() { if (fd >= 0) close(fd); }
    } file{open(path.c_str(), O_RDONLY)};
    struct stat st{};
    if (file.fd < 0 || fstat(file.fd, &st) || !S_ISREG(st.st_mode)) return reply("File unavailable", false);
    auto *header = cJSON_CreateObject();
    if (!header) return false;
    cJSON_AddStringToObject(header, "event", "download");
    cJSON_AddNumberToObject(header, "size", st.st_size);
    if (!send_json(header)) return false;
    const size_t total = static_cast<size_t>(st.st_size);
    const size_t slash = path.rfind('/');
    const std::string fname = (slash != std::string::npos) ? path.substr(slash + 1) : path;
    auto &am = watch_alarm::AlarmManager::get_instance();
    if (total >= 32 * 1024) {
        am.update_activity("usb_xfer", "USB 下载", fname, 0, 0);
    }
    struct ClearUsbAct {
        watch_alarm::AlarmManager &am;
        ~ClearUsbAct() { am.finish_activity("usb_xfer"); }
    } clear_act{am};
    int64_t last_ui_us = timing.started_us;
    auto remaining = total;
    uint32_t crc = 0;
    while (remaining && storage::sd_ready()) {
        const auto read_started = esp_timer_get_time();
        const ssize_t count = read(file.fd, buffer, std::min(remaining, buf_size));
        timing.sd_us += esp_timer_get_time() - read_started;
        if (count <= 0) return false;
        remaining -= count;
        const auto send_started = esp_timer_get_time();
        if (!send(buffer, count, remaining == 0)) return false;
        timing.usb_us += esp_timer_get_time() - send_started;
        crc = esp_crc32_le(crc, buffer, count);
        const int64_t now_us = esp_timer_get_time();
        if (total >= 32 * 1024 && now_us - last_ui_us >= 250000LL) {
            last_ui_us = now_us;
            const size_t done = total - remaining;
            const int pct = static_cast<int>((static_cast<uint64_t>(done) * 100ULL) / std::max<size_t>(1, total));
            const int kbps = static_cast<int>((static_cast<uint64_t>(done) * 1000000ULL) /
                                              (1024ULL * std::max<int64_t>(1, now_us - timing.started_us)));
            am.update_activity("usb_xfer", "USB 下载", fname, pct, kbps);
        }
        taskYIELD();
    }
    if (remaining) return false;
    auto *footer = cJSON_CreateObject();
    if (!footer) return false;
    cJSON_AddStringToObject(footer, "event", "done");
    cJSON_AddNumberToObject(footer, "crc", crc);
    timing.append(footer);
    return send_json(footer);
}

bool upload(const std::string &path, const cJSON *request, uint8_t *buffer, size_t buf_size)
{
    TransferTiming timing;
    const auto *amount = cJSON_GetObjectItemCaseSensitive(request, "size");
    const auto *checksum = cJSON_GetObjectItemCaseSensitive(request, "crc");
    const auto *req_block = cJSON_GetObjectItemCaseSensitive(request, "block");
    if (!cJSON_IsNumber(amount) || !std::isfinite(amount->valuedouble) || amount->valuedouble < 1 || amount->valuedouble > INT32_MAX ||
            !cJSON_IsNumber(checksum) || !std::isfinite(checksum->valuedouble) || checksum->valuedouble < 0 || checksum->valuedouble > UINT32_MAX) {
        return reply("Invalid file size or checksum", false);
    }
    size_t block_size = kLegacyBlock;
    if (cJSON_IsNumber(req_block) && std::isfinite(req_block->valuedouble)) {
        const auto requested = static_cast<size_t>(req_block->valuedouble);
        if (requested >= kLegacyBlock && requested <= buf_size && requested == req_block->valuedouble) {
            block_size = requested;
        }
    }
    const auto total = static_cast<size_t>(amount->valuedouble);
    const auto expected_crc = static_cast<uint32_t>(checksum->valuedouble);
    if (total != amount->valuedouble || expected_crc != checksum->valuedouble) return reply("Invalid file size or checksum", false);
    const auto space = storage::check_sd_space(total);
    if (space != storage::SdSpace::Ready) {
        return reply(space == storage::SdSpace::Insufficient ? "Not enough SD space (4 MiB reserve required)" :
                     storage::sd_space_message(space), false);
    }
    struct stat exists{};
    if (!stat(path.c_str(), &exists)) return reply("File already exists", false);
    const auto slash = path.rfind('/');
    const std::string temporary = storage::kUsbUploadTemp;
    const int file = open(temporary.c_str(), O_WRONLY | O_CREAT | O_EXCL, 0600);
    if (file < 0) return reply("Cannot create temporary file", false);
    const std::string fname = (slash != std::string::npos) ? path.substr(slash + 1) : path;
    auto &am = watch_alarm::AlarmManager::get_instance();
    am.update_activity("usb_xfer", "USB 上传", fname, 0, 0);
    struct ClearUsbUpAct {
        watch_alarm::AlarmManager &am;
        ~ClearUsbUpAct() { am.finish_activity("usb_xfer"); }
    } clear_act{am};
    int64_t last_ui_us = timing.started_us;
    bool connected = reply("ready");
    const char *failure = nullptr;
    auto remaining = total;
    uint32_t crc = 0;
    while (connected && remaining && storage::sd_ready()) {
        size_t count = 0;
        const auto want = std::min(remaining, block_size);
        const auto receive_started = esp_timer_get_time();
        while (count < want) {
            const int got = read_usb(buffer + count, want - count, kIoWait);
            if (got <= 0) break;
            count += got;
        }
        timing.usb_us += esp_timer_get_time() - receive_started;
        if (count != want) {
            failure = "USB receiver did not get the complete block";
            break;
        }
        const auto write_started = esp_timer_get_time();
        const auto written = write(file, buffer, count);
        timing.sd_us += esp_timer_get_time() - write_started;
        if (written != static_cast<ssize_t>(count)) {
            failure = "SD card rejected the write";
            break;
        }
        crc = esp_crc32_le(crc, buffer, count);
        remaining -= count;
        const int64_t now_us = esp_timer_get_time();
        if (now_us - last_ui_us >= 250000LL || remaining == 0) {
            last_ui_us = now_us;
            const size_t done = total - remaining;
            const int pct = static_cast<int>((static_cast<uint64_t>(done) * 100ULL) / std::max<size_t>(1, total));
            const int kbps = static_cast<int>((static_cast<uint64_t>(done) * 1000000ULL) /
                                              (1024ULL * std::max<int64_t>(1, now_us - timing.started_us)));
            am.update_activity("usb_xfer", "USB 上传", fname, pct, kbps);
        }
        if (remaining) {
            const auto acknowledge_started = esp_timer_get_time();
            connected = reply("block");
            timing.usb_us += esp_timer_get_time() - acknowledge_started;
        }
        taskYIELD();
    }
    const auto finish_started = esp_timer_get_time();
    const bool closed = close(file) == 0;
    if (!failure && !storage::sd_ready()) failure = storage::sd_unavailable_message();
    if (!failure && !closed) failure = "Cannot close SD file";
    if (!failure && remaining) failure = "USB upload incomplete";
    if (!failure && crc != expected_crc) failure = "USB upload checksum mismatch";
    if (connected && !failure) {
        const auto final_space = storage::check_sd_space(0);
        if (final_space != storage::SdSpace::Ready) failure = storage::sd_space_message(final_space);
    }
    if (!connected || failure) {
        if (storage::sd_ready()) unlink(temporary.c_str());
        am.push_notification("USB 上传失败", storage::sd_ready() ? fname : storage::sd_unavailable_message(), "USB传输");
        if (!connected) return false;
        // The browser reconnects after this legacy error because unread payload may still be queued.
        if (remaining) {
            reply("Upload incomplete or checksum mismatch", false);
            return false;
        }
        return reply(failure, false);
    }
    const auto saved = storage::publish_new_file(temporary, path, total);
    timing.finish_us = esp_timer_get_time() - finish_started;
    if (saved != storage::PublishResult::Saved) {
        if (storage::sd_ready()) unlink(temporary.c_str());
        return reply(saved == storage::PublishResult::Exists ? "File already exists" : "Cannot finalize SD file", false);
    }
    if (media::MusicSession::is_indexed_sd_track(path)) {
        Display::get_instance().send_storage_task([] { media::MusicSession::get_instance().scan_local_tracks(); });
    }
    auto *footer = cJSON_CreateObject();
    if (!footer) return false;
    cJSON_AddBoolToObject(footer, "ok", true);
    cJSON_AddStringToObject(footer, "event", "done");
    timing.append(footer);
    return send_json(footer);
}

void run_session()
{
    size_t buf_size = kMaxBlock;
    std::unique_ptr<uint8_t, decltype(&heap_caps_free)> buffer(
        storage::allocate_sd_io_buffer(buf_size), heap_caps_free);
    if (!buffer) {
        buf_size = kLegacyBlock;
        buffer.reset(storage::allocate_sd_io_buffer(buf_size));
    }
    if (!buffer) {
        reply("Not enough memory to start USB transfer", false);
        return;
    }
    auto *hello_obj = cJSON_CreateObject();
    if (!hello_obj) return;
    cJSON_AddBoolToObject(hello_obj, "ok", true);
    cJSON_AddStringToObject(hello_obj, "event", "vocat-sd-1");
    cJSON_AddNumberToObject(hello_obj, "block", static_cast<double>(buf_size));
    if (!send_json(hello_obj)) return;
    char line[448]{};
    while (true) {
        size_t length = 0;
        for (; length + 1 < sizeof(line); ++length) {
            if (read_usb(&line[length], 1, length ? kIoWait : kControlWait) != 1) return;
            if (line[length] == '\n') break;
        }
        if (length + 1 == sizeof(line)) return;
        line[length] = '\0';
        using Command = std::unique_ptr<cJSON, decltype(&cJSON_Delete)>;
        Command request(cJSON_ParseWithOpts(line, nullptr, true), cJSON_Delete);
        const auto *operation = field(request.get(), "op");
        if (!operation) return;
        if (!strcmp(operation, "quit")) return;
        const auto *raw_path = field(request.get(), "path");
        std::string path;
        if (!raw_path || !storage::normalize_user_sd_path(raw_path, path) || path.find_first_of("*?\"<>|") != std::string::npos) {
            if (!reply("Use a path inside /sdcard", false)) return;
            continue;
        }
        storage::SdAccess sd;
        if (!sd) {
            if (!reply(storage::sd_unavailable_message(), false)) return;
        } else if (!strcmp(operation, "list")) {
            if (!list_files(path)) return;
        } else if (!strcmp(operation, "get")) {
            if (!download(path, buffer.get(), buf_size)) return;
        } else if (!strcmp(operation, "put") && path != "/sdcard") {
            if (!upload(path, request.get(), buffer.get(), buf_size)) return;
        } else if (!strcmp(operation, "rename")) {
            const auto *name = field(request.get(), "name");
            std::string error;
            const int status = storage::rename_user_path(path, name ? name : "", error);
            if (!reply(status == 200 ? "done" : error.c_str(), status == 200)) return;
        } else if (!reply("Unsupported operation", false)) return;
    }
}

void transfer_task(void *)
{
    ESP_LOGI(kTag, "PC requested SD transfer");
    auto previous_logger = esp_log_set_vprintf(mute_console);
    run_session();
    esp_log_set_vprintf(previous_logger);
    ESP_LOGI(kTag, "SD transfer ended");
    s_worker_finished.store(true);
    vTaskSuspend(nullptr);
}

void poll_hello(void *)
{
    if (s_worker && s_worker_finished.load() && eTaskGetState(s_worker) == eSuspended) {
        vTaskDeleteWithCaps(s_worker);
        s_worker = nullptr;
        s_worker_finished.store(false);
    }
    if (s_worker || !usb_serial_jtag_is_connected()) return;
    static char line[sizeof(kHello)]{};
    static size_t length = 0;
    uint8_t bytes[32];
    const int count = usb_serial_jtag_ll_read_rxfifo(bytes, sizeof(bytes));
    for (int i = 0; i < count; ++i) {
        const char c = static_cast<char>(bytes[i]);
        if (c == '\r') continue;
        if (c != '\n') {
            if (length < sizeof(line)) line[length++] = c;
            continue;
        }
        const bool hello = length == sizeof(kHello) - 1 && !memcmp(line, kHello, length);
        length = 0;
        if (!hello) continue;
        if (xTaskCreatePinnedToCoreWithCaps(transfer_task, "vocat_usb", 6144, nullptr, 4, &s_worker,
                                           0, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
            ESP_LOGW(kTag, "Could not allocate USB transfer task");
        }
        break;
    }
}
} // namespace

namespace usb_transfer {
void start_detection()
{
    if (usb_serial_jtag_is_driver_installed()) {
        ESP_LOGW(kTag, "USB console already uses a buffered driver");
        return;
    }
    esp_timer_create_args_t args{};
    args.callback = poll_hello;
    args.name = "usb_sd_detect";
    args.skip_unhandled_events = true;
    esp_timer_handle_t timer;
    auto err = esp_timer_create(&args, &timer);
    if (err == ESP_OK) {
        err = esp_timer_start_periodic(timer, 100000);
        if (err != ESP_OK) esp_timer_delete(timer);
    }
    if (err != ESP_OK) ESP_LOGW(kTag, "USB detection could not start: %s", esp_err_to_name(err));
}
}
#endif
