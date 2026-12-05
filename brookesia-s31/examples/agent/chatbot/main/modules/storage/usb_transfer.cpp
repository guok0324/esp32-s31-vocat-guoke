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
#include "modules/display/display.hpp"
#include "modules/media/music_session.hpp"
#include "modules/storage/storage_manager.hpp"

namespace {
constexpr size_t kBlock = 16 * 1024;
constexpr size_t kUsbPacket = 64;
constexpr unsigned kPacketGapUs = 150;
constexpr TickType_t kIoWait = pdMS_TO_TICKS(4000);
constexpr TickType_t kControlWait = pdMS_TO_TICKS(30000);
constexpr const char *kTag = "VoCatUSB";
TaskHandle_t s_worker = nullptr;
std::atomic_bool s_worker_finished{false};
constexpr char kHello[] = "VOCAT-SD/1";

int mute_console(const char *, va_list)
{
    return 0;
}

template<class Ready>
bool wait_fifo(Ready ready, TickType_t start, TickType_t timeout)
{
    // Catch packets in the same USB frame before yielding to other tasks.
    const auto spin_until = esp_timer_get_time() + 320;
    do {
        if (ready()) return true;
        esp_rom_delay_us(10);
    } while (esp_timer_get_time() < spin_until);
    if (!usb_serial_jtag_is_connected() || xTaskGetTickCount() - start >= timeout) return false;
    vTaskDelay(1);
    return true;
}

bool send(const void *data, size_t size)
{
    const auto *bytes = static_cast<const uint8_t *>(data);
    auto last_write = xTaskGetTickCount();
    while (size) {
        if (const int n = usb_serial_jtag_ll_write_txfifo(bytes, std::min(size, kUsbPacket)); n > 0) {
            bytes += n;
            size -= n;
            last_write = xTaskGetTickCount();
            if (size && n == static_cast<int>(kUsbPacket)) esp_rom_delay_us(kPacketGapUs);
        } else {
            if (!wait_fifo(usb_serial_jtag_ll_txfifo_writable, last_write, kIoWait)) return false;
        }
    }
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
    const auto start = xTaskGetTickCount();
    do {
        const int got = usb_serial_jtag_ll_read_rxfifo(static_cast<uint8_t *>(data), std::min(size, kUsbPacket));
        if (got > 0) {
            // Pace bulk reads without making the host wait a scheduler tick per USB packet.
            if (got == static_cast<int>(kUsbPacket)) esp_rom_delay_us(kPacketGapUs);
            return got;
        }
        if (wait == kControlWait) vTaskDelay(pdMS_TO_TICKS(10));
        else if (!wait_fifo(usb_serial_jtag_ll_rxfifo_data_available, start, wait)) break;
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
        if (!send_json(item)) return false;
    }
    return reply("done");
}

bool download(const std::string &path, uint8_t *buffer)
{
    struct stat st{};
    if (stat(path.c_str(), &st) || !S_ISREG(st.st_mode)) return reply("File unavailable", false);
    using File = std::unique_ptr<FILE, decltype(&fclose)>;
    File file(fopen(path.c_str(), "rb"), fclose);
    if (!file) return reply("File unavailable", false);
    auto *header = cJSON_CreateObject();
    if (!header) return false;
    cJSON_AddStringToObject(header, "event", "download");
    cJSON_AddNumberToObject(header, "size", st.st_size);
    if (!send_json(header)) return false;
    auto remaining = static_cast<size_t>(st.st_size);
    uint32_t crc = 0;
    while (remaining && storage::sd_ready()) {
        const size_t count = fread(buffer, 1, std::min(remaining, kBlock), file.get());
        if (!count || !send(buffer, count)) return false;
        crc = esp_crc32_le(crc, buffer, count);
        remaining -= count;
        taskYIELD();
    }
    if (remaining) return false;
    auto *footer = cJSON_CreateObject();
    if (!footer) return false;
    cJSON_AddStringToObject(footer, "event", "done");
    cJSON_AddNumberToObject(footer, "crc", crc);
    return send_json(footer);
}

bool upload(const std::string &path, const cJSON *request, uint8_t *buffer)
{
    const auto *amount = cJSON_GetObjectItemCaseSensitive(request, "size");
    const auto *checksum = cJSON_GetObjectItemCaseSensitive(request, "crc");
    if (!cJSON_IsNumber(amount) || !std::isfinite(amount->valuedouble) || amount->valuedouble < 1 || amount->valuedouble > INT32_MAX ||
            !cJSON_IsNumber(checksum) || !std::isfinite(checksum->valuedouble) || checksum->valuedouble < 0 || checksum->valuedouble > UINT32_MAX) {
        return reply("Invalid file size or checksum", false);
    }
    const auto total = static_cast<size_t>(amount->valuedouble);
    const auto expected_crc = static_cast<uint32_t>(checksum->valuedouble);
    if (total != amount->valuedouble || expected_crc != checksum->valuedouble) return reply("Invalid file size or checksum", false);
    if (static_cast<uint64_t>(storage::free_kb()) * 1024 < total) return reply("Not enough SD space", false);
    struct stat exists{};
    if (!stat(path.c_str(), &exists)) return reply("File already exists", false);
    const auto slash = path.rfind('/');
    const std::string temporary = path.substr(0, slash + 1) + ".vocat-usb-" + std::to_string(esp_timer_get_time()) + ".upload.part";
    const int file = open(temporary.c_str(), O_WRONLY | O_CREAT | O_EXCL, 0600);
    if (file < 0) return reply("Cannot create temporary file", false);
    bool connected = reply("ready");
    const char *failure = nullptr;
    auto remaining = total;
    uint32_t crc = 0;
    while (connected && remaining && storage::sd_ready()) {
        size_t count = 0;
        const auto want = std::min(remaining, kBlock);
        while (count < want) {
            const int got = read_usb(buffer + count, want - count, kIoWait);
            if (got <= 0) break;
            count += got;
        }
        if (count != want) {
            failure = "USB receiver did not get the complete block";
            break;
        }
        if (write(file, buffer, count) != static_cast<ssize_t>(count)) {
            failure = "SD card rejected the write";
            break;
        }
        crc = esp_crc32_le(crc, buffer, count);
        remaining -= count;
        connected = remaining == 0 || reply("block");
        taskYIELD();
    }
    const bool closed = close(file) == 0;
    if (!failure && (!closed || !storage::sd_ready())) failure = "SD card became unavailable";
    if (!failure && remaining) failure = "USB upload incomplete";
    if (!failure && crc != expected_crc) failure = "USB upload checksum mismatch";
    if (!connected || failure) {
        unlink(temporary.c_str());
        if (connected) reply(failure, false);
        return false;
    }
    const auto saved = storage::publish_new_file(temporary, path, total);
    if (saved != storage::PublishResult::Saved) {
        unlink(temporary.c_str());
        return reply(saved == storage::PublishResult::Exists ? "File already exists" : "Cannot finalize SD file", false);
    }
    Display::get_instance().send_storage_task([] { media::MusicSession::get_instance().scan_local_tracks(); });
    return reply("done");
}

void run_session()
{
    std::unique_ptr<uint8_t, decltype(&heap_caps_free)> buffer(
        static_cast<uint8_t *>(heap_caps_malloc(kBlock, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)), heap_caps_free);
    if (!buffer) {
        reply("Not enough memory to start USB transfer", false);
        return;
    }
    if (!reply("vocat-sd-1")) return;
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
            if (!reply("SD card not mounted", false)) return;
        } else if (!strcmp(operation, "list")) {
            if (!list_files(path)) return;
        } else if (!strcmp(operation, "get")) {
            if (!download(path, buffer.get())) return;
        } else if (!strcmp(operation, "put") && path != "/sdcard") {
            if (!upload(path, request.get(), buffer.get())) return;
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
        if (xTaskCreatePinnedToCoreWithCaps(transfer_task, "vocat_usb", 6144, nullptr, 2, &s_worker,
                                           tskNO_AFFINITY, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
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
