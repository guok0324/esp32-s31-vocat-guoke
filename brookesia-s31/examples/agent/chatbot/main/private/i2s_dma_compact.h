#pragma once

#include "driver/i2s_common.h"

/* Compact full-duplex I2S DMA ring on ESP32-S31 VoCat: 4 x 240 frames = 20 ms hardware
   buffer @ 48 kHz (32-bit stereo), reclaiming 7.68 KiB of internal DMA SRAM across TX+RX
   while keeping ample margin under prio-20 audio_mixer and IRAM-safe I2S ISRs. */
#undef I2S_CHANNEL_DEFAULT_CONFIG
#define I2S_CHANNEL_DEFAULT_CONFIG(i2s_num, i2s_role) { \
    .id = i2s_num, \
    .role = i2s_role, \
    .dma_desc_num = 4, \
    .dma_frame_num = 240, \
    .auto_clear_after_cb = false, \
    .auto_clear_before_cb = false, \
    .allow_pd = false, \
    .intr_priority = 0, \
    .tx_destination = I2S_DESTINATION_DMA, \
    .rx_destination = I2S_DESTINATION_DMA, \
}
