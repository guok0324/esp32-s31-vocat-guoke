#include "modules/audio/wake_word_model.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <mutex>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_partition.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "psa/crypto.h"

struct srmodel_list_t;
extern "C" {
srmodel_list_t *get_static_srmodels(void);
void esp_srmodel_deinit(srmodel_list_t *models);
}

namespace watch_audio::wake_model {
namespace {

constexpr const char *TAG = "WakeModel";
constexpr size_t kStrLen = 32;

std::mutex s_mu;
Info s_info;

uint32_t rd_u32(const uint8_t *p)
{
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

std::string read_fixed_ascii(const uint8_t *p)
{
    size_t n = 0;
    while (n < kStrLen && p[n] != 0) {
        if (p[n] < 0x20 || p[n] > 0x7E) return {};
        ++n;
    }
    return std::string(reinterpret_cast<const char *>(p), n);
}

void extract_words_from_info(const char *raw, size_t len, std::vector<std::string> &out)
{
    std::string line;
    size_t i = 0;
    while (i < len) {
        size_t eol = i;
        while (eol < len && raw[eol] != '\n' && raw[eol] != '\r') ++eol;
        size_t s = i;
        while (s < eol && (raw[s] == ' ' || raw[s] == '\t')) ++s;
        if (s < eol && raw[s] != '#') {
            line.assign(raw + s, eol - s);
            break;
        }
        i = eol + 1;
    }
    if (line.empty()) return;

    /* Match ESP-SR get_wake_words_from_info(): split by '_', take 1-based token i % 4 == 3 */
    size_t tok_idx = 0;
    size_t pos = 0;
    while (pos <= line.size()) {
        size_t next = line.find('_', pos);
        if (next == std::string::npos) next = line.size();
        ++tok_idx;
        if (tok_idx % 4 == 3 && next > pos) {
            std::string tok = line.substr(pos, next - pos);
            while (!tok.empty() && (tok.front() == ' ' || tok.front() == '\t')) tok.erase(tok.begin());
            while (!tok.empty() && (tok.back() == ' ' || tok.back() == '\t')) tok.pop_back();
            if (!tok.empty()) out.push_back(std::move(tok));
        }
        if (next == line.size()) break;
        pos = next + 1;
    }
}

struct FlashJob {
    const esp_partition_t *part = nullptr;
    const uint8_t *src = nullptr;
    size_t len = 0;
    const std::string *expected_sha = nullptr;
    std::string *err_out = nullptr;
    SemaphoreHandle_t done = nullptr;
    bool ok = false;
};

void write_model(FlashJob *job)
{
    constexpr size_t kChunk = 4096;
    auto *bounce = static_cast<uint8_t *>(heap_caps_malloc(kChunk, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    if (!bounce) {
        *job->err_out = "内部内存不足，无法写入 Flash";
        return;
    }

    if (srmodel_list_t *m = get_static_srmodels(); m != nullptr) {
        ESP_LOGI(TAG, "Unmapping static srmodels before flashing model partition");
        esp_srmodel_deinit(m);
    }

    esp_err_t err = esp_partition_erase_range(job->part, 0, job->part->size);
    if (err != ESP_OK) {
        *job->err_out = "擦除 model 分区失败";
        ESP_LOGE(TAG, "esp_partition_erase_range failed: %s", esp_err_to_name(err));
        free(bounce);
        return;
    }

    auto erase_header_sector = [&]() {
        const esp_err_t e = esp_partition_erase_range(job->part, 0, kChunk);
        if (e != ESP_OK) {
            ESP_LOGW(TAG, "Failed to invalidate model header sector: %s", esp_err_to_name(e));
        }
    };

    /* Commit tail sectors [kChunk..len) first, then write header sector 0 LAST so
     * power loss or abort mid-write never leaves a valid-looking header pointing at 0xFF data. */
    for (size_t off = kChunk; off < job->len; off += kChunk) {
        const size_t n = std::min(kChunk, job->len - off);
        std::memcpy(bounce, job->src + off, n);
        err = esp_partition_write(job->part, off, bounce, n);
        if (err != ESP_OK) {
            *job->err_out = "写入 model 分区失败";
            ESP_LOGE(TAG, "esp_partition_write failed @ %u: %s", static_cast<unsigned>(off), esp_err_to_name(err));
            free(bounce);
            return;
        }
    }
    {
        const size_t first_n = std::min(kChunk, job->len);
        std::memcpy(bounce, job->src, first_n);
        err = esp_partition_write(job->part, 0, bounce, first_n);
        if (err != ESP_OK) {
            *job->err_out = "写入 model 头部扇区失败";
            ESP_LOGE(TAG, "esp_partition_write failed @ 0: %s", esp_err_to_name(err));
            erase_header_sector();
            free(bounce);
            return;
        }
    }

    psa_hash_operation_t op = PSA_HASH_OPERATION_INIT;
    if (psa_crypto_init() != PSA_SUCCESS || psa_hash_setup(&op, PSA_ALG_SHA_256) != PSA_SUCCESS) {
        *job->err_out = "校验初始化失败";
        erase_header_sector();
        free(bounce);
        return;
    }
    for (size_t off = 0; off < job->len; off += kChunk) {
        const size_t n = std::min(kChunk, job->len - off);
        err = esp_partition_read(job->part, off, bounce, n);
        if (err != ESP_OK) {
            psa_hash_abort(&op);
            *job->err_out = "回读校验失败";
            erase_header_sector();
            free(bounce);
            return;
        }
        if (psa_hash_update(&op, bounce, n) != PSA_SUCCESS) {
            psa_hash_abort(&op);
            erase_header_sector();
            free(bounce);
            *job->err_out = "回读摘要计算失败";
            return;
        }
    }
    uint8_t digest[32] = {};
    size_t dig_len = 0;
    const auto hr = psa_hash_finish(&op, digest, sizeof(digest), &dig_len);
    free(bounce);

    if (hr != PSA_SUCCESS || dig_len != sizeof(digest)) {
        erase_header_sector();
        *job->err_out = "回读摘要计算失败";
        return;
    }
    char hex[65] = {};
    for (int i = 0; i < 32; ++i) snprintf(hex + i * 2, 3, "%02x", digest[i]);
    if (*job->expected_sha != hex) {
        ESP_LOGE(TAG, "Read-back SHA256 mismatch! exp=%s act=%s", job->expected_sha->c_str(), hex);
        erase_header_sector();
        *job->err_out = "写入后校验不一致，请重试";
        return;
    }

    ESP_LOGI(TAG, "Flashed and verified model partition (%u B, sha=%.12s)",
             static_cast<unsigned>(job->len), hex);
    job->ok = true;
}

void flash_task(void *arg)
{
    auto *job = static_cast<FlashJob *>(arg);
    write_model(job);
    xSemaphoreGive(job->done);
    vTaskSuspend(nullptr);
}

} // namespace

bool validate_buffer(const uint8_t *data, size_t len,
                     std::vector<std::string> *out_models,
                     std::vector<std::string> *out_words)
{
    if (!data || len < 44 || len > kPartitionMaxBytes) return false;
    const uint32_t model_num = rd_u32(data);
    if (model_num < 1 || model_num > 3) return false;

    std::vector<std::string> models;
    std::vector<std::string> words;
    size_t pos = 4;
    for (uint32_t i = 0; i < model_num; ++i) {
        if (pos + kStrLen + 4 > len) return false;
        const std::string mname = read_fixed_ascii(data + pos);
        if (mname.size() < 3 || mname.rfind("wn", 0) != 0) return false;
        pos += kStrLen;
        const uint32_t file_num = rd_u32(data + pos);
        pos += 4;
        if (file_num < 1 || file_num > 12) return false;
        bool has_info = false;
        for (uint32_t j = 0; j < file_num; ++j) {
            if (pos + kStrLen + 8 > len) return false;
            const std::string fname = read_fixed_ascii(data + pos);
            if (fname.empty()) return false;
            pos += kStrLen;
            const uint32_t fstart = rd_u32(data + pos);
            const uint32_t flen = rd_u32(data + pos + 4);
            pos += 8;
            if (flen == 0 || fstart < 4 || fstart > len || flen > len - fstart) return false;
            if (fname == "_MODEL_INFO_") {
                has_info = true;
                if (out_words && flen > 0) {
                    extract_words_from_info(reinterpret_cast<const char *>(data + fstart), flen, words);
                }
            }
        }
        if (!has_info) return false;
        models.push_back(mname);
    }

    if (out_models) *out_models = std::move(models);
    if (out_words) *out_words = std::move(words);
    return true;
}

void init_from_flash()
{
    Info parsed{};
    const esp_partition_t *part = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_ANY, "model");
    if (part && part->size >= 64) {
        uint8_t hdr[1024] = {};
        const size_t read_len = std::min(sizeof(hdr), static_cast<size_t>(part->size));
        if (esp_partition_read(part, 0, hdr, read_len) == ESP_OK) {
            const uint32_t model_num = rd_u32(hdr);
            if (model_num >= 1 && model_num <= 3) {
                bool ok = true;
                size_t pos = 4;
                struct SubFileSpan { uint32_t start; uint32_t len; };
                std::vector<SubFileSpan> spans;
                for (uint32_t i = 0; i < model_num && ok; ++i) {
                    if (pos + kStrLen + 4 > read_len) { ok = false; break; }
                    const std::string mname = read_fixed_ascii(hdr + pos);
                    if (mname.size() < 3 || mname.rfind("wn", 0) != 0) { ok = false; break; }
                    pos += kStrLen;
                    const uint32_t file_num = rd_u32(hdr + pos);
                    pos += 4;
                    if (file_num < 1 || file_num > 12) { ok = false; break; }
                    bool has_info = false;
                    uint32_t info_off = 0;
                    uint32_t info_len = 0;
                    for (uint32_t j = 0; j < file_num; ++j) {
                        if (pos + kStrLen + 8 > read_len) { ok = false; break; }
                        const std::string fname = read_fixed_ascii(hdr + pos);
                        if (fname.empty()) { ok = false; break; }
                        pos += kStrLen;
                        const uint32_t fstart = rd_u32(hdr + pos);
                        const uint32_t flen = rd_u32(hdr + pos + 4);
                        pos += 8;
                        if (flen == 0 || fstart < 4 || fstart > part->size || flen > part->size - fstart) {
                            ok = false;
                            break;
                        }
                        spans.push_back({fstart, flen});
                        if (fname == "_MODEL_INFO_") {
                            has_info = true;
                            info_off = fstart;
                            info_len = flen;
                        }
                    }
                    if (!ok || !has_info) { ok = false; break; }
                    parsed.models.push_back(mname);
                    if (info_len > 0) {
                        char ibuf[256] = {};
                        const size_t n = std::min(sizeof(ibuf) - 1, static_cast<size_t>(info_len));
                        if (esp_partition_read(part, info_off, ibuf, n) == ESP_OK) {
                            extract_words_from_info(ibuf, n, parsed.words);
                        }
                    }
                }
                if (ok) {
                    const size_t header_end = pos;
                    uint8_t tail[32] = {};
                    for (const auto &sp : spans) {
                        if (sp.start < header_end) { ok = false; break; }
                        const size_t tn = std::min<size_t>(sizeof(tail), sp.len);
                        const size_t toff = static_cast<size_t>(sp.start) + sp.len - tn;
                        if (esp_partition_read(part, toff, tail, tn) != ESP_OK) { ok = false; break; }
                        const bool all_ff = std::all_of(tail, tail + tn, [](uint8_t b) { return b == 0xFF; });
                        if (all_ff) {
                            ESP_LOGW(TAG, "Model sub-file @ %u (%u B) ends in erased 0xFF; rejecting half-written pack",
                                     static_cast<unsigned>(sp.start), static_cast<unsigned>(sp.len));
                            ok = false;
                            break;
                        }
                    }
                }
                parsed.valid = ok && !parsed.models.empty();
            }
        }
    }

    if (parsed.valid) {
        ESP_LOGI(TAG, "Model partition valid: %u model(s), primary=%s",
                 static_cast<unsigned>(parsed.models.size()), parsed.models[0].c_str());
    } else {
        ESP_LOGW(TAG, "Model partition invalid or empty! Skipping WakeNet load so device boots safely.");
        parsed.models.clear();
        parsed.words.clear();
    }

    std::lock_guard<std::mutex> lock(s_mu);
    s_info = std::move(parsed);
}

Info cached_info()
{
    std::lock_guard<std::mutex> lock(s_mu);
    return s_info;
}

bool is_valid()
{
    std::lock_guard<std::mutex> lock(s_mu);
    return s_info.valid;
}

bool flash_partition_cache_safe(const uint8_t *psram_data, size_t len,
                                const std::string &expected_sha_lower,
                                std::string &err_out)
{
    const esp_partition_t *part = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_ANY, "model");
    if (!part) {
        err_out = "未找到 model 分区";
        return false;
    }
    if (len < 44 || len > part->size) {
        err_out = "唤醒词包体积超出分区上限";
        return false;
    }
    if (!validate_buffer(psram_data, len)) {
        err_out = "唤醒词包结构无效";
        return false;
    }

    FlashJob job{};
    job.part = part;
    job.src = psram_data;
    job.len = len;
    job.expected_sha = &expected_sha_lower;
    job.err_out = &err_out;
    job.done = xSemaphoreCreateBinary();
    if (!job.done) {
        err_out = "创建同步信号失败";
        return false;
    }

    TaskHandle_t h = nullptr;
    if (xTaskCreatePinnedToCoreWithCaps(flash_task, "ww_flash", 6 * 1024, &job, 5, &h, 0,
                                        MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) != pdPASS) {
        vSemaphoreDelete(job.done);
        err_out = "创建写入任务失败（内部内存不足）";
        return false;
    }
    xSemaphoreTake(job.done, portMAX_DELAY);
    // Reap the WithCaps worker from its owner without allocating a cleanup task.
    while (eTaskGetState(h) != eSuspended) vTaskDelay(1);
    vTaskDeleteWithCaps(h);
    vSemaphoreDelete(job.done);
    return job.ok;
}

} // namespace watch_audio::wake_model
