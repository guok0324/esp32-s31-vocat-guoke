#pragma once

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "lvgl.h"

namespace ime {

using Stroke = std::vector<std::pair<int16_t, int16_t>>;

std::vector<std::string> query_pinyin(const std::string &pinyin, const lv_font_t *filter_font = nullptr);
std::vector<std::string> query_handwriting(const std::vector<Stroke> &strokes, int w, int h,
                                           const lv_font_t *filter_font = nullptr);

}  // namespace ime
