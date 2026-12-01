/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: CC0-1.0
 */
#include "ambient_bg.hpp"

#include <cstring>
#include "modules/display/ui/ui_theme.hpp"

namespace watch_ui {

lv_obj_t *attach_ambient_blue_bg(lv_obj_t *parent)
{
    if (parent == nullptr) {
        return nullptr;
    }
    /* Solid RGB565-exact background from active theme: completely eliminates
     * 16-bit dark-gradient banding and unlocks LVGL's fastest solid-fill path. */
    const auto &t = theme();
    lv_obj_set_style_bg_grad_dir(parent, LV_GRAD_DIR_NONE, 0);
    lv_obj_set_style_bg_color(parent, lv_color_hex(t.bg), 0);
    lv_obj_set_style_bg_opa(parent, LV_OPA_COVER, 0);
    return parent;
}

void apply_weather_sky_bg(lv_obj_t *parent, const char *skycon)
{
    if (parent == nullptr) {
        return;
    }
    /* Solid zero-banding RGB565 weather sky adapted to the active theme & skycon */
    const auto &t = theme();
    uint32_t bg_col = t.weather_day;

    if (skycon != nullptr && skycon[0] != '\0') {
        if (std::strstr(skycon, "NIGHT") != nullptr) {
            bg_col = t.weather_night;
        } else if (std::strstr(skycon, "RAIN") != nullptr || std::strstr(skycon, "STORM") != nullptr ||
                   std::strstr(skycon, "HAZE") != nullptr || std::strstr(skycon, "FOG") != nullptr) {
            bg_col = t.weather_rain;
        }
    }

    lv_obj_set_style_bg_grad_dir(parent, LV_GRAD_DIR_NONE, 0);
    lv_obj_set_style_bg_color(parent, lv_color_hex(bg_col), 0);
    lv_obj_set_style_bg_opa(parent, LV_OPA_COVER, 0);
}

} // namespace watch_ui
