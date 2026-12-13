#include "emu_hal.hpp"

#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_partition.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "bsp_twatch_ultra.hpp"

namespace {
constexpr const char *kTag = "EmuHalTW";
}

namespace emu_hal {

void arm_factory_fallback_boot(void)
{
    const esp_partition_t *fpart = esp_partition_find_first(
        ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_APP_FACTORY, nullptr);
    if (fpart) {
        esp_err_t err = esp_ota_set_boot_partition(fpart);
        ESP_LOGI(kTag, "Fallback de boot -> factory (%s)", esp_err_to_name(err));
    }
}

void reboot_to_factory(void)
{
    arm_factory_fallback_boot();
    vTaskDelay(pdMS_TO_TICKS(150));
    esp_restart();
}

bool init(void)
{
    if (!bsp_init()) return false;
    bsp_display_set_brightness(80);
    return true;
}

bool sd_is_mounted(void)
{
    return bsp_sd_is_mounted();
}

int screen_width(void)  { return 410; }
int screen_height(void) { return 502; }

bool display_lock(uint32_t timeout_ms) { return bsp_display_lock(timeout_ms); }
void display_unlock(void)              { bsp_display_unlock(); }

void display_set_brightness(uint8_t percent)
{
    bsp_display_set_brightness(percent);
}

void display_pause_lvgl(bool pause)
{
    bsp_display_set_lvgl_paused(pause);
}

bool display_draw_bitmap(int x_start, int y_start, int x_end, int y_end, const void *rgb565_be)
{
    return bsp_display_draw_bitmap_direct(x_start, y_start, x_end, y_end, rgb565_be);
}

void display_wait_flush(void)
{
    bsp_display_wait_direct_flush();
}

uint8_t touch_read_multi(EmuTouchPoint *pts, uint8_t max_pts)
{
    BspTouchPoint raw[5] = {};
    uint8_t cap = (max_pts > 5) ? 5 : max_pts;
    uint8_t n = bsp_touch_read_multi(raw, cap);
    for (uint8_t i = 0; i < n; i++) {
        pts[i].x = raw[i].x;
        pts[i].y = raw[i].y;
    }
    return n;
}

bool poll_menu_hw_button(void)
{
    return bsp_poll_pmu_short_press();
}

bool audio_start(uint32_t sample_rate_hz)
{
    return bsp_audio_start(sample_rate_hz);
}

bool audio_write(const int16_t *samples, size_t bytes, uint32_t timeout_ms)
{
    size_t written = 0;
    return bsp_audio_write(samples, bytes, &written, timeout_ms);
}

void audio_stop(void)
{
    bsp_audio_stop();
}

uint8_t get_battery_percent(void)
{
    BspBatteryInfo info = {};
    if (bsp_get_battery_info(info)) {
        return info.percent;
    }
    return 100;
}

void haptic_click(void)
{
    bsp_haptic_play(BspHapticEffect::CLICK_LIGHT);
}

} // namespace emu_hal