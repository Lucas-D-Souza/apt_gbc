#pragma once

#include <cstddef>
#include <cstdint>

struct EmuTouchPoint {
    int16_t x;
    int16_t y;
};

namespace emu_hal {

// Garante que qualquer reset/crash volte ao apt_factory
void arm_factory_fallback_boot(void);
void reboot_to_factory(void);

// Inicializacao do hardware
bool init(void);
bool sd_is_mounted(void);

// Display / LVGL
int  screen_width(void);
int  screen_height(void);
bool display_lock(uint32_t timeout_ms);
void display_unlock(void);
void display_set_brightness(uint8_t percent);
void display_pause_lvgl(bool pause);
bool display_draw_bitmap(int x_start, int y_start, int x_end, int y_end, const void *rgb565_be);
void display_wait_flush(void);

// Multi-touch bruto e botao fisico
uint8_t touch_read_multi(EmuTouchPoint *pts, uint8_t max_pts);
bool    poll_menu_hw_button(void);

// Audio I2S
bool audio_start(uint32_t sample_rate_hz);
bool audio_write(const int16_t *samples, size_t bytes, uint32_t timeout_ms);
void audio_stop(void);

// Bateria e feedback haptico
uint8_t get_battery_percent(void);
void    haptic_click(void);

} // namespace emu_hal