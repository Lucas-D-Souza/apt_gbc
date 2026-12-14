#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <dirent.h>
#include <string>
#include <strings.h>
#include <sys/stat.h>
#include <vector>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/ringbuf.h"
#include "freertos/task.h"
#include "lvgl.h"

#include "emu_hal.hpp"
#include "apt_splash.hpp"

extern "C" {
#include "gnuboy.h"
#include "minigb_apu.h"

static std::atomic<bool> s_apu_enabled{true};

uint8_t audio_read(uint16_t addr)
{
    return s_apu_enabled.load(std::memory_order_relaxed) ? minigb_audio_read(addr) : 0xFF;
}

void audio_write(uint16_t addr, uint8_t val)
{
    if (s_apu_enabled.load(std::memory_order_relaxed)) {
        minigb_audio_write(addr, val);
    }
}
} // extern "C"

namespace {

constexpr const char *kTag         = "AptGBC";
constexpr const char *kRomsDir     = "/sdcard/roms/gbc";
constexpr const char *kSavesDir    = "/sdcard/saves/gbc";
constexpr int         kVideoX      = 44;  // Par (CO5300)
constexpr int         kVideoY      = 44;  // Par (CO5300)
constexpr int         kVideoW      = 320; // 160 * 2
constexpr int         kVideoH      = 288; // 144 * 2
constexpr int         kChunkLines  = 16;  // 144 / 16 = 9 chunks
constexpr int         kScaledChunk = kChunkLines * 2;
constexpr int64_t     kFrameUs     = 16742; // 59.7275 Hz exato do Game Boy

// Estado da sessao
enum class AppMode { MENU, PLAYING, PAUSED };

struct RomEntry {
    std::string filename;
    std::string full_path;
};

std::atomic<int>      s_mode{static_cast<int>(AppMode::MENU)};
std::atomic<bool>     s_session_active{false};
std::atomic<bool>     s_pause_req{false};
std::atomic<bool>     s_exit_rom_req{false};
std::atomic<bool>     s_exit_factory_req{false};
std::atomic<bool>     s_save_state_req{false};
std::atomic<bool>     s_load_state_req{false};
std::atomic<bool>     s_save_sram_req{false};
std::atomic<uint32_t> s_pad_mask{0};
std::atomic<int>      s_volume_pct{40};
std::atomic<uint8_t>  s_battery_pct{100};

TaskHandle_t    s_emu_task   = nullptr;
TaskHandle_t    s_audio_task = nullptr;
TaskHandle_t    s_input_task = nullptr;
RingbufHandle_t s_audio_rb   = nullptr;

uint8_t  *s_rom_buf     = nullptr;
uint16_t *s_gnuboy_fb   = nullptr;
uint16_t *s_dma_buf[2]  = {nullptr, nullptr};

std::string           s_cur_rom_path;
std::string           s_cur_rom_name;
std::string           s_cur_sav_path;
std::string           s_cur_sta_path;
std::vector<RomEntry> s_rom_list;

// UI LVGL
lv_obj_t *s_scr_menu    = nullptr;
lv_obj_t *s_scr_play    = nullptr;
lv_obj_t *s_pause_ov    = nullptr;
lv_obj_t *s_lbl_vol     = nullptr;
lv_obj_t *s_lbl_pinfo   = nullptr;
int       s_pending_rom_idx = -1;

void ensure_dir(const char *path)
{
    struct stat st = {};
    if (stat(path, &st) != 0) {
        mkdir(path, 0777);
    }
}

bool has_gb_ext(const char *name)
{
    const char *dot = strrchr(name, '.');
    if (!dot) return false;
    return (strcasecmp(dot, ".gbc") == 0 || strcasecmp(dot, ".gb") == 0);
}

std::string strip_ext(const std::string &name)
{
    size_t pos = name.find_last_of('.');
    return (pos == std::string::npos) ? name : name.substr(0, pos);
}

void scan_roms(void)
{
    s_rom_list.clear();
    if (!emu_hal::sd_is_mounted()) return;

    ensure_dir("/sdcard/roms");
    ensure_dir(kRomsDir);
    ensure_dir("/sdcard/saves");
    ensure_dir(kSavesDir);

    DIR *dir = opendir(kRomsDir);
    if (!dir) return;

    struct dirent *ent = nullptr;
    while ((ent = readdir(dir)) != nullptr) {
        if (ent->d_name[0] == '.') continue;
        if (!has_gb_ext(ent->d_name)) continue;
        RomEntry r;
        r.filename  = ent->d_name;
        r.full_path = std::string(kRomsDir) + "/" + r.filename;
        s_rom_list.push_back(std::move(r));
    }
    closedir(dir);

    std::sort(s_rom_list.begin(), s_rom_list.end(),
              [](const RomEntry &a, const RomEntry &b) { return a.filename < b.filename; });
}

void save_sram_if_dirty(bool force = false)
{
    if (s_cur_sav_path.empty()) return;
    if (force || gnuboy_sram_dirty()) {
        int rc = gnuboy_save_sram(s_cur_sav_path.c_str(), false);
        ESP_LOGI(kTag, "SRAM salva em %s (rc=%d)", s_cur_sav_path.c_str(), rc);
    }
}

// ============================================================
// TASK DE AUDIO (CORE 0) - Drena RingBuffer para I2S 32.768 Hz
// ============================================================
void audio_drain_task(void *)
{
    while (s_session_active.load(std::memory_order_relaxed)) {
        if (s_mode.load(std::memory_order_relaxed) != static_cast<int>(AppMode::PLAYING)) {
            vTaskDelay(pdMS_TO_TICKS(15));
            continue;
        }
        size_t sz = 0;
        uint8_t *item = static_cast<uint8_t *>(
            xRingbufferReceiveUpTo(s_audio_rb, &sz, pdMS_TO_TICKS(40), 2048));
        if (item && sz > 0) {
            emu_hal::audio_write(reinterpret_cast<const int16_t *>(item), sz, 60);
            vRingbufferReturnItem(s_audio_rb, item);
        }
    }
    s_audio_task = nullptr;
    vTaskDelete(nullptr);
}

// ============================================================
// TASK DE MULTI-TOUCH + BOTAO FISICO + BATERIA (CORE 0)
// Centraliza todo acesso I2C em uma unica task durante o jogo
// ============================================================
void input_poll_task(void *)
{
    int64_t last_bat_us = 0;
    bool menu_latched = false;

    while (s_session_active.load(std::memory_order_relaxed)) {
        if (s_mode.load(std::memory_order_relaxed) != static_cast<int>(AppMode::PLAYING)) {
            s_pad_mask.store(0, std::memory_order_relaxed);
            menu_latched = false;
            vTaskDelay(pdMS_TO_TICKS(25));
            continue;
        }

        // Botao fisico PWR (toque curto) tambem abre o menu de pausa
        if (emu_hal::poll_menu_hw_button()) {
            s_pause_req.store(true, std::memory_order_relaxed);
        }

        EmuTouchPoint pts[5] = {};
        uint8_t n = emu_hal::touch_read_multi(pts, 5);
        uint32_t mask = 0;
        bool menu_hit = false;

        for (uint8_t i = 0; i < n; i++) {
            int tx = pts[i].x;
            int ty = pts[i].y;

            // Barra superior: SELECT | MENU | START (y < 44)
            if (ty < 44) {
                if (tx < 152) {
                    mask |= GB_PAD_SELECT;
                } else if (tx <= 258) {
                    menu_hit = true;
                } else {
                    mask |= GB_PAD_START;
                }
                continue;
            }

            // Area principal de controles abaixo do video (y >= 336)
            if (ty >= 336) {
                if (tx < 195) {
                    // D-Pad esquerdo centrado em (98, 418) com deadzone +-18px
                    int dx = tx - 98;
                    int dy = ty - 418;
                    if (dx < -18) mask |= GB_PAD_LEFT;
                    else if (dx > 18) mask |= GB_PAD_RIGHT;
                    if (dy < -18) mask |= GB_PAD_UP;
                    else if (dy > 18) mask |= GB_PAD_DOWN;
                } else {
                    // Botoes B (256, 444) e A (344, 392) - permite B+A simultaneos
                    int dbx = tx - 256, dby = ty - 444;
                    int dax = tx - 344, day = ty - 392;
                    bool hit_b = (dbx * dbx + dby * dby) <= (50 * 50);
                    bool hit_a = (dax * dax + day * day) <= (50 * 50);
                    if (hit_b) mask |= GB_PAD_B;
                    if (hit_a) mask |= GB_PAD_A;
                    if (!hit_b && !hit_a) {
                        if (tx >= 300) mask |= GB_PAD_A;
                        else           mask |= GB_PAD_B;
                    }
                }
            }
        }

        s_pad_mask.store(mask, std::memory_order_relaxed);
        if (menu_hit && !menu_latched) {
            menu_latched = true;
            s_pause_req.store(true, std::memory_order_relaxed);
        } else if (!menu_hit) {
            menu_latched = false;
        }

        int64_t now = esp_timer_get_time();
        if (now - last_bat_us >= 15000000LL) {
            last_bat_us = now;
            s_battery_pct.store(emu_hal::get_battery_percent(), std::memory_order_relaxed);
        }

        vTaskDelay(pdMS_TO_TICKS(8)); // ~125 Hz de leitura multi-touch
    }

    s_pad_mask.store(0, std::memory_order_relaxed);
    s_input_task = nullptr;
    vTaskDelete(nullptr);
}

// ============================================================
// TASK DE EMULACAO + DMA DIRETO (CORE 1) - 60 FPS REAIS
// ============================================================
void emulator_core_task(void *)
{
    static int16_t audio_tmp[AUDIO_SAMPLES_TOTAL + 16];
    const int audio_req_bytes = static_cast<int>(AUDIO_SAMPLES_TOTAL * sizeof(int16_t));

    uint8_t cur_dma = 0;
    int64_t next_frame_us = esp_timer_get_time();
    int64_t last_fps_us   = next_frame_us;
    int64_t last_save_us  = next_frame_us;
    uint32_t fps_logic = 0;
    uint32_t fps_draw  = 0;
    int consecutive_skips = 0;
    uint32_t yield_ctr = 0;
    bool low_bat_saved = false;

    while (s_session_active.load(std::memory_order_relaxed)) {
        // Trata pedidos vindos do menu de pausa na propria task dona do estado do gnuboy
        if (s_save_state_req.exchange(false)) {
            int rc = gnuboy_save_state(s_cur_sta_path.c_str());
            ESP_LOGI(kTag, "Save state %s (rc=%d)", s_cur_sta_path.c_str(), rc);
        }
        if (s_load_state_req.exchange(false)) {
            int rc = gnuboy_load_state(s_cur_sta_path.c_str());
            ESP_LOGI(kTag, "Load state %s (rc=%d)", s_cur_sta_path.c_str(), rc);
        }
        if (s_save_sram_req.exchange(false)) {
            save_sram_if_dirty(true);
        }

        if (s_mode.load(std::memory_order_relaxed) != static_cast<int>(AppMode::PLAYING)) {
            next_frame_us = esp_timer_get_time();
            vTaskDelay(pdMS_TO_TICKS(20));
            continue;
        }

        // 1. Aplica entrada multi-touch (leitura atomica, zero lock)
        gnuboy_set_pad(static_cast<int>(s_pad_mask.load(std::memory_order_relaxed)));

        // 2. Frameskip dinamico leve: desenha 60 FPS sempre que estiver no prazo
        int64_t now_us = esp_timer_get_time();
        bool draw_this_frame = true;
        if (now_us > next_frame_us + kFrameUs && consecutive_skips < 1) {
            draw_this_frame = false;
            consecutive_skips++;
        } else {
            consecutive_skips = 0;
        }

        // 3. Executa 1 quadro de CPU + PPU
        gnuboy_run(draw_this_frame);
        fps_logic++;

        // 4. Sintetiza 1 quadro de audio (32.768 Hz) com controle de volume por software
        int vol = s_volume_pct.load(std::memory_order_relaxed);
        if (vol > 0 && s_apu_enabled.load(std::memory_order_relaxed)) {
            audio_callback(nullptr, audio_tmp, audio_req_bytes);
            if (vol < 100) {
                int32_t scale = (vol * 256) / 100;
                for (unsigned i = 0; i < AUDIO_SAMPLES_TOTAL; i++) {
                    audio_tmp[i] = static_cast<int16_t>((static_cast<int32_t>(audio_tmp[i]) * scale) >> 8);
                }
            }
            if (s_audio_rb) {
                xRingbufferSend(s_audio_rb, audio_tmp, audio_req_bytes, pdMS_TO_TICKS(2));
            }
        }

        // 5. Escala 2x (160x144 -> 320x288) em faixas de 32 linhas direto via QSPI DMA
        if (draw_this_frame) {
            for (int chunk = 0; chunk < (GB_HEIGHT / kChunkLines); chunk++) {
                int src_y = chunk * kChunkLines;
                uint16_t *dst_base = s_dma_buf[cur_dma];

                for (int y = 0; y < kChunkLines; y++) {
                    const uint32_t *src32 = reinterpret_cast<const uint32_t *>(&s_gnuboy_fb[(src_y + y) * GB_WIDTH]);
                    uint32_t *dst1 = reinterpret_cast<uint32_t *>(dst_base) + (y * 2) * GB_WIDTH;
                    uint32_t *dst2 = dst1 + GB_WIDTH;

                    for (int x = 0; x < 80; x++) {
                        uint32_t dp = src32[x];
                        uint32_t p0 = dp & 0xFFFFU;
                        uint32_t p1 = dp >> 16;
                        uint32_t ca = (p0 << 16) | p0;
                        uint32_t cb = (p1 << 16) | p1;
                        int di = x * 2;
                        dst1[di]     = ca;
                        dst1[di + 1] = cb;
                        dst2[di]     = ca;
                        dst2[di + 1] = cb;
                    }
                }

                int y1 = kVideoY + (chunk * kScaledChunk);
                int y2 = y1 + kScaledChunk;
                emu_hal::display_draw_bitmap(kVideoX, y1, kVideoX + kVideoW, y2, dst_base);
                cur_dma ^= 1U;
            }
            fps_draw++;
        }

        // 6. Auto-save periodico (30s) e protecao de bateria baixa (<10%)
        int64_t after_us = esp_timer_get_time();
        if (after_us - last_save_us >= 30000000LL) {
            last_save_us = after_us;
            save_sram_if_dirty(false);
        }
        uint8_t bat = s_battery_pct.load(std::memory_order_relaxed);
        if (bat > 0 && bat <= 10 && !low_bat_saved) {
            low_bat_saved = true;
            save_sram_if_dirty(true);
            ESP_LOGW(kTag, "Bateria critica (%u%%) - SRAM salva automaticamente!", bat);
        }

        if (after_us - last_fps_us >= 2000000LL) {
            ESP_LOGI(kTag, "FPS: %.1f logico / %.1f visual | bat=%u%%",
                     fps_logic / 2.0, fps_draw / 2.0, (unsigned)bat);
            fps_logic = fps_draw = 0;
            last_fps_us = after_us;
        }

        // 7. Sincronizacao a 59,73 Hz com yield obrigatorio para saude do RTOS
        next_frame_us += kFrameUs;
        int64_t wait_us = next_frame_us - after_us;
        if (wait_us >= 1500) {
            vTaskDelay(pdMS_TO_TICKS(wait_us / 1000));
            yield_ctr = 0;
        } else {
            if (wait_us < -40000) next_frame_us = after_us; // Evita acumulo de atraso
            if ((++yield_ctr & 7U) == 0) {
                vTaskDelay(1);
            }
        }
    }

    emu_hal::display_wait_flush();
    s_emu_task = nullptr;
    vTaskDelete(nullptr);
}

// ============================================================
// TELAS LVGL: MENU DE ROMS, LAYOUT DE CONTROLES E PAUSA
// ============================================================
void build_menu_screen(void)
{
    if (!emu_hal::display_lock(500)) return;

    if (s_scr_menu) {
        lv_obj_delete(s_scr_menu);
        s_scr_menu = nullptr;
    }

    s_scr_menu = lv_obj_create(nullptr);
    lv_obj_set_style_bg_color(s_scr_menu, lv_color_black(), 0);
    lv_obj_clear_flag(s_scr_menu, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *hdr = lv_label_create(s_scr_menu);
    lv_label_set_text(hdr, LV_SYMBOL_PLAY " Game Boy Color");
    lv_obj_set_style_text_font(hdr, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(hdr, lv_color_hex(0x38BDF8), 0);
    lv_obj_align(hdr, LV_ALIGN_TOP_MID, 0, 14);

    lv_obj_t *sub = lv_label_create(s_scr_menu);
    char sbuf[80];
    snprintf(sbuf, sizeof(sbuf), "/sdcard/roms/gbc  |  Bat: %u%%",
             (unsigned)emu_hal::get_battery_percent());
    lv_label_set_text(sub, sbuf);
    lv_obj_set_style_text_font(sub, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(sub, lv_color_hex(0x94A3B8), 0);
    lv_obj_align(sub, LV_ALIGN_TOP_MID, 0, 42);

    lv_obj_t *list = lv_obj_create(s_scr_menu);
    lv_obj_set_size(list, 386, 366);
    lv_obj_align(list, LV_ALIGN_TOP_MID, 0, 68);
    lv_obj_set_style_bg_opa(list, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(list, 0, 0);
    lv_obj_set_style_pad_all(list, 4, 0);
    lv_obj_set_style_pad_row(list, 8, 0);
    lv_obj_set_flex_flow(list, LV_FLEX_FLOW_COLUMN);

    if (!emu_hal::sd_is_mounted()) {
        lv_obj_t *err = lv_label_create(list);
        lv_label_set_text(err, "SD Card nao montado!");
        lv_obj_set_style_text_color(err, lv_color_hex(0xF87171), 0);
        lv_obj_set_style_text_font(err, &lv_font_montserrat_16, 0);
    } else if (s_rom_list.empty()) {
        lv_obj_t *empty = lv_label_create(list);
        lv_label_set_text(empty,
            "Nenhuma ROM (.gb / .gbc) encontrada.\n"
            "Coloque os arquivos em:\n/sdcard/roms/gbc/");
        lv_obj_set_style_text_color(empty, lv_color_hex(0xCBD5E1), 0);
        lv_obj_set_style_text_font(empty, &lv_font_montserrat_16, 0);
        lv_label_set_long_mode(empty, LV_LABEL_LONG_WRAP);
        lv_obj_set_width(empty, 360);
    } else {
        for (size_t i = 0; i < s_rom_list.size(); i++) {
            lv_obj_t *btn = lv_button_create(list);
            lv_obj_set_size(btn, lv_pct(100), 48);
            lv_obj_set_style_radius(btn, 10, 0);
            lv_obj_set_style_bg_color(btn, lv_color_hex(0x111827), 0);
            lv_obj_set_style_border_color(btn, lv_color_hex(0x1E293B), 0);
            lv_obj_set_style_border_width(btn, 1, 0);
            lv_obj_set_user_data(btn, reinterpret_cast<void *>(i));
            lv_obj_add_event_cb(btn, [](lv_event_t *e) {
                auto idx = reinterpret_cast<size_t>(
                    lv_obj_get_user_data(static_cast<lv_obj_t *>(lv_event_get_target(e))));
                s_pending_rom_idx = static_cast<int>(idx);
            }, LV_EVENT_CLICKED, nullptr);

            lv_obj_t *lbl = lv_label_create(btn);
            lv_label_set_text(lbl, strip_ext(s_rom_list[i].filename).c_str());
            lv_obj_set_style_text_font(lbl, &lv_font_montserrat_16, 0);
            lv_obj_set_style_text_color(lbl, lv_color_white(), 0);
            lv_label_set_long_mode(lbl, LV_LABEL_LONG_DOT);
            lv_obj_set_width(lbl, 344);
            lv_obj_align(lbl, LV_ALIGN_LEFT_MID, 6, 0);
        }
    }

    // Botao Voltar ao Factory OS
    lv_obj_t *btn_exit = lv_button_create(s_scr_menu);
    lv_obj_set_size(btn_exit, 370, 44);
    lv_obj_align(btn_exit, LV_ALIGN_BOTTOM_MID, 0, -14);
    lv_obj_set_style_radius(btn_exit, 12, 0);
    lv_obj_set_style_bg_color(btn_exit, lv_color_hex(0x334155), 0);
    lv_obj_add_event_cb(btn_exit, [](lv_event_t *) {
        s_exit_factory_req.store(true, std::memory_order_relaxed);
    }, LV_EVENT_CLICKED, nullptr);

    lv_obj_t *el = lv_label_create(btn_exit);
    lv_label_set_text(el, LV_SYMBOL_LEFT " Voltar ao Factory OS");
    lv_obj_set_style_text_font(el, &lv_font_montserrat_16, 0);
    lv_obj_center(el);

    lv_screen_load(s_scr_menu);
    emu_hal::display_unlock();
}

lv_obj_t *make_pill_visual(lv_obj_t *parent, int x, int y, int w, int h,
                           const char *txt, uint32_t bg_hex)
{
    lv_obj_t *box = lv_obj_create(parent);
    lv_obj_set_pos(box, x, y);
    lv_obj_set_size(box, w, h);
    lv_obj_set_style_radius(box, 12, 0);
    lv_obj_set_style_bg_color(box, lv_color_hex(bg_hex), 0);
    lv_obj_set_style_border_color(box, lv_color_hex(0x475569), 0);
    lv_obj_set_style_border_width(box, 1, 0);
    lv_obj_set_style_pad_all(box, 0, 0);
    lv_obj_clear_flag(box, static_cast<lv_obj_flag_t>(LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE));

    lv_obj_t *lbl = lv_label_create(box);
    lv_label_set_text(lbl, txt);
    lv_obj_set_style_text_font(lbl, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(lbl, lv_color_hex(0xE2E8F0), 0);
    lv_obj_center(lbl);
    return box;
}

lv_obj_t *make_round_visual(lv_obj_t *parent, int cx, int cy, int diam,
                            const char *txt, uint32_t bg_hex)
{
    lv_obj_t *c = lv_obj_create(parent);
    lv_obj_set_pos(c, cx - diam / 2, cy - diam / 2);
    lv_obj_set_size(c, diam, diam);
    lv_obj_set_style_radius(c, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(c, lv_color_hex(bg_hex), 0);
    lv_obj_set_style_border_color(c, lv_color_hex(0x94A3B8), 0);
    lv_obj_set_style_border_width(c, 2, 0);
    lv_obj_set_style_pad_all(c, 0, 0);
    lv_obj_clear_flag(c, static_cast<lv_obj_flag_t>(LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE));

    lv_obj_t *lbl = lv_label_create(c);
    lv_label_set_text(lbl, txt);
    lv_obj_set_style_text_font(lbl, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(lbl, lv_color_white(), 0);
    lv_obj_center(lbl);
    return c;
}

void update_pause_labels(void)
{
    if (s_lbl_vol) {
        char vbuf[32];
        int v = s_volume_pct.load(std::memory_order_relaxed);
        snprintf(vbuf, sizeof(vbuf), "Vol: %d%%", v);
        lv_label_set_text(s_lbl_vol, vbuf);
    }
    if (s_lbl_pinfo) {
        char pbuf[96];
        snprintf(pbuf, sizeof(pbuf), "%s  |  Bat: %u%%",
                 s_cur_rom_name.c_str(),
                 (unsigned)emu_hal::get_battery_percent());
        lv_label_set_text(s_lbl_pinfo, pbuf);
    }
}

void build_play_screen(void)
{
    if (!emu_hal::display_lock(500)) return;

    if (s_scr_play) {
        lv_obj_delete(s_scr_play);
        s_scr_play = nullptr;
        s_pause_ov = nullptr;
        s_lbl_vol = nullptr;
        s_lbl_pinfo = nullptr;
    }

    s_scr_play = lv_obj_create(nullptr);
    lv_obj_set_style_bg_color(s_scr_play, lv_color_black(), 0);
    lv_obj_clear_flag(s_scr_play, LV_OBJ_FLAG_SCROLLABLE);

    // Moldura fina ao redor da janela de video (44, 16, 320x288)
    lv_obj_t *frame = lv_obj_create(s_scr_play);
    lv_obj_set_pos(frame, kVideoX - 2, kVideoY - 2);
    lv_obj_set_size(frame, kVideoW + 4, kVideoH + 4);
    lv_obj_set_style_bg_color(frame, lv_color_black(), 0);
    lv_obj_set_style_border_color(frame, lv_color_hex(0x334155), 0);
    lv_obj_set_style_border_width(frame, 1, 0);
    lv_obj_set_style_radius(frame, 2, 0);
    lv_obj_clear_flag(frame, static_cast<lv_obj_flag_t>(LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE));

    // Barra superior: SELECT | MENU | START (alinhada a largura do video)
    make_pill_visual(s_scr_play, 50,  10, 96, 28, "SELECT", 0x1E293B);
    make_pill_visual(s_scr_play, 157, 10, 96, 28, "MENU",   0x0369A1);
    make_pill_visual(s_scr_play, 264, 10, 96, 28, "START",  0x1E293B);

    // D-Pad visual ampliado (centro 98, 418)
    lv_obj_t *dp_h = lv_obj_create(s_scr_play);
    lv_obj_set_pos(dp_h, 98 - 66, 418 - 22);
    lv_obj_set_size(dp_h, 132, 44);
    lv_obj_set_style_radius(dp_h, 8, 0);
    lv_obj_set_style_bg_color(dp_h, lv_color_hex(0x1E293B), 0);
    lv_obj_set_style_border_color(dp_h, lv_color_hex(0x475569), 0);
    lv_obj_set_style_border_width(dp_h, 2, 0);
    lv_obj_clear_flag(dp_h, static_cast<lv_obj_flag_t>(LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE));

    lv_obj_t *dp_v = lv_obj_create(s_scr_play);
    lv_obj_set_pos(dp_v, 98 - 22, 418 - 66);
    lv_obj_set_size(dp_v, 44, 132);
    lv_obj_set_style_radius(dp_v, 8, 0);
    lv_obj_set_style_bg_color(dp_v, lv_color_hex(0x1E293B), 0);
    lv_obj_set_style_border_color(dp_v, lv_color_hex(0x475569), 0);
    lv_obj_set_style_border_width(dp_v, 2, 0);
    lv_obj_clear_flag(dp_v, static_cast<lv_obj_flag_t>(LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE));

    // Botoes B e A ampliados no rodape livre
    make_round_visual(s_scr_play, 256, 444, 70, "B", 0x9F1239);
    make_round_visual(s_scr_play, 344, 392, 70, "A", 0xBE123C);

    // Overlay do Menu de Pausa (oculto durante gameplay)
    s_pause_ov = lv_obj_create(s_scr_play);
    lv_obj_set_size(s_pause_ov, 376, 430);
    lv_obj_center(s_pause_ov);
    lv_obj_set_style_bg_color(s_pause_ov, lv_color_hex(0x0F172A), 0);
    lv_obj_set_style_border_color(s_pause_ov, lv_color_hex(0x38BDF8), 0);
    lv_obj_set_style_border_width(s_pause_ov, 2, 0);
    lv_obj_set_style_radius(s_pause_ov, 16, 0);
    lv_obj_set_style_pad_all(s_pause_ov, 12, 0);
    lv_obj_set_style_pad_row(s_pause_ov, 8, 0);
    lv_obj_set_flex_flow(s_pause_ov, LV_FLEX_FLOW_COLUMN);
    lv_obj_add_flag(s_pause_ov, LV_OBJ_FLAG_HIDDEN);

    lv_obj_t *pt = lv_label_create(s_pause_ov);
    lv_label_set_text(pt, LV_SYMBOL_PAUSE " Jogo Pausado");
    lv_obj_set_style_text_font(pt, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(pt, lv_color_white(), 0);

    s_lbl_pinfo = lv_label_create(s_pause_ov);
    lv_obj_set_style_text_font(s_lbl_pinfo, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(s_lbl_pinfo, lv_color_hex(0x94A3B8), 0);

    auto add_pbtn = [](lv_obj_t *parent, const char *txt, uint32_t col, lv_event_cb_t cb) {
        lv_obj_t *b = lv_button_create(parent);
        lv_obj_set_size(b, lv_pct(100), 42);
        lv_obj_set_style_radius(b, 10, 0);
        lv_obj_set_style_bg_color(b, lv_color_hex(col), 0);
        lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, nullptr);
        lv_obj_t *l = lv_label_create(b);
        lv_label_set_text(l, txt);
        lv_obj_set_style_text_font(l, &lv_font_montserrat_16, 0);
        lv_obj_center(l);
        return b;
    };

    add_pbtn(s_pause_ov, LV_SYMBOL_PLAY " Continuar", 0x10B981, [](lv_event_t *) {
        s_pause_req.store(false, std::memory_order_relaxed);
        lv_obj_add_flag(s_pause_ov, LV_OBJ_FLAG_HIDDEN);
        emu_hal::display_pause_lvgl(true);
        if (s_volume_pct.load() > 0) emu_hal::audio_start(AUDIO_SAMPLE_RATE);
        s_mode.store(static_cast<int>(AppMode::PLAYING), std::memory_order_relaxed);
    });

    // Linha Save State / Load State
    lv_obj_t *row_st = lv_obj_create(s_pause_ov);
    lv_obj_set_size(row_st, lv_pct(100), 42);
    lv_obj_set_style_bg_opa(row_st, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(row_st, 0, 0);
    lv_obj_set_style_pad_all(row_st, 0, 0);
    lv_obj_set_style_pad_column(row_st, 8, 0);
    lv_obj_set_flex_flow(row_st, LV_FLEX_FLOW_ROW);
    lv_obj_clear_flag(row_st, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *b_ss = lv_button_create(row_st);
    lv_obj_set_height(b_ss, 40);
    lv_obj_set_flex_grow(b_ss, 1);
    lv_obj_set_style_bg_color(b_ss, lv_color_hex(0x0284C7), 0);
    lv_obj_add_event_cb(b_ss, [](lv_event_t *) {
        s_save_state_req.store(true, std::memory_order_relaxed);
        emu_hal::haptic_click();
    }, LV_EVENT_CLICKED, nullptr);
    lv_obj_t *l_ss = lv_label_create(b_ss);
    lv_label_set_text(l_ss, "Salvar State");
    lv_obj_center(l_ss);

    lv_obj_t *b_ls = lv_button_create(row_st);
    lv_obj_set_height(b_ls, 40);
    lv_obj_set_flex_grow(b_ls, 1);
    lv_obj_set_style_bg_color(b_ls, lv_color_hex(0x6366F1), 0);
    lv_obj_add_event_cb(b_ls, [](lv_event_t *) {
        s_load_state_req.store(true, std::memory_order_relaxed);
        emu_hal::haptic_click();
    }, LV_EVENT_CLICKED, nullptr);
    lv_obj_t *l_ls = lv_label_create(b_ls);
    lv_label_set_text(l_ls, "Carregar State");
    lv_obj_center(l_ls);

    // Linha Volume (- | Vol: XX% | +)
    lv_obj_t *row_v = lv_obj_create(s_pause_ov);
    lv_obj_set_size(row_v, lv_pct(100), 42);
    lv_obj_set_style_bg_opa(row_v, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(row_v, 0, 0);
    lv_obj_set_style_pad_all(row_v, 0, 0);
    lv_obj_set_style_pad_column(row_v, 8, 0);
    lv_obj_set_flex_flow(row_v, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row_v, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_clear_flag(row_v, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *b_vm = lv_button_create(row_v);
    lv_obj_set_size(b_vm, 76, 38);
    lv_obj_set_style_bg_color(b_vm, lv_color_hex(0x334155), 0);
    lv_obj_add_event_cb(b_vm, [](lv_event_t *) {
        int v = std::max(0, s_volume_pct.load() - 20);
        s_volume_pct.store(v);
        update_pause_labels();
    }, LV_EVENT_CLICKED, nullptr);
    lv_obj_t *l_vm = lv_label_create(b_vm);
    lv_label_set_text(l_vm, "-");
    lv_obj_center(l_vm);

    s_lbl_vol = lv_label_create(row_v);
    lv_obj_set_flex_grow(s_lbl_vol, 1);
    lv_obj_set_style_text_align(s_lbl_vol, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(s_lbl_vol, &lv_font_montserrat_16, 0);
    lv_obj_set_style_text_color(s_lbl_vol, lv_color_white(), 0);

    lv_obj_t *b_vp = lv_button_create(row_v);
    lv_obj_set_size(b_vp, 76, 38);
    lv_obj_set_style_bg_color(b_vp, lv_color_hex(0x334155), 0);
    lv_obj_add_event_cb(b_vp, [](lv_event_t *) {
        int v = std::min(100, s_volume_pct.load() + 20);
        s_volume_pct.store(v);
        update_pause_labels();
    }, LV_EVENT_CLICKED, nullptr);
    lv_obj_t *l_vp = lv_label_create(b_vp);
    lv_label_set_text(l_vp, "+");
    lv_obj_center(l_vp);

    add_pbtn(s_pause_ov, LV_SYMBOL_SAVE " Salvar Cartucho (.sav)", 0xD97706, [](lv_event_t *) {
        s_save_sram_req.store(true, std::memory_order_relaxed);
        emu_hal::haptic_click();
    });

    add_pbtn(s_pause_ov, LV_SYMBOL_LIST " Trocar Jogo", 0x475569, [](lv_event_t *) {
        s_exit_rom_req.store(true, std::memory_order_relaxed);
    });

    add_pbtn(s_pause_ov, LV_SYMBOL_POWER " Voltar ao Factory OS", 0x991B1B, [](lv_event_t *) {
        s_exit_factory_req.store(true, std::memory_order_relaxed);
    });

    update_pause_labels();
    lv_screen_load(s_scr_play);
    emu_hal::display_unlock();
}

bool start_rom_session(const RomEntry &rom)
{
    struct stat st = {};
    if (stat(rom.full_path.c_str(), &st) != 0 || st.st_size <= 0 || st.st_size > 4 * 1024 * 1024) {
        ESP_LOGE(kTag, "ROM invalida ou > 4MB: %s", rom.full_path.c_str());
        return false;
    }

    size_t rom_size = static_cast<size_t>(st.st_size);
    s_rom_buf = static_cast<uint8_t *>(heap_caps_malloc(rom_size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (!s_rom_buf) {
        ESP_LOGE(kTag, "Sem PSRAM para ROM (%u bytes)", (unsigned)rom_size);
        return false;
    }

    FILE *f = fopen(rom.full_path.c_str(), "rb");
    if (!f || fread(s_rom_buf, 1, rom_size, f) != rom_size) {
        if (f) fclose(f);
        heap_caps_free(s_rom_buf);
        s_rom_buf = nullptr;
        return false;
    }
    fclose(f);

    s_gnuboy_fb  = static_cast<uint16_t *>(heap_caps_malloc(GB_WIDTH * GB_HEIGHT * 2, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    s_dma_buf[0] = static_cast<uint16_t *>(heap_caps_malloc(kVideoW * kScaledChunk * 2, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL));
    s_dma_buf[1] = static_cast<uint16_t *>(heap_caps_malloc(kVideoW * kScaledChunk * 2, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL));
    s_audio_rb   = xRingbufferCreate(16384, RINGBUF_TYPE_BYTEBUF);

    if (!s_gnuboy_fb || !s_dma_buf[0] || !s_dma_buf[1] || !s_audio_rb) {
        ESP_LOGE(kTag, "Sem SRAM interna para buffers do emulador");
        return false;
    }

    s_cur_rom_path = rom.full_path;
    s_cur_rom_name = strip_ext(rom.filename);
    s_cur_sav_path = std::string(kSavesDir) + "/" + s_cur_rom_name + ".sav";
    s_cur_sta_path = std::string(kSavesDir) + "/" + s_cur_rom_name + ".sta";

    // Inicializa gnuboy em RGB565 Big-Endian (nativo do CO5300) e 32.768 Hz
    if (gnuboy_init(AUDIO_SAMPLE_RATE, GB_AUDIO_STEREO_S16, GB_PIXEL_565_BE, nullptr, nullptr) != 0) {
        ESP_LOGE(kTag, "gnuboy_init falhou");
        return false;
    }
    gnuboy_set_framebuffer(s_gnuboy_fb);
    gnuboy_load_rom(s_rom_buf, rom_size);
    gnuboy_reset(true);
    audio_init();

    // Carrega .sav da pasta saves/gbc (ou importa da pasta roms/gbc se existir legado)
    struct stat sst = {};
    if (stat(s_cur_sav_path.c_str(), &sst) == 0) {
        gnuboy_load_sram(s_cur_sav_path.c_str());
    } else {
        std::string legacy_sav = std::string(kRomsDir) + "/" + s_cur_rom_name + ".sav";
        if (stat(legacy_sav.c_str(), &sst) == 0) {
            gnuboy_load_sram(legacy_sav.c_str());
            ESP_LOGI(kTag, "Importado save legado de %s", legacy_sav.c_str());
        }
    }

    // Desenha os botoes touch uma unica vez e pausa o LVGL antes de assumir o QSPI DMA
    build_play_screen();
    emu_hal::display_pause_lvgl(true);

    if (s_volume_pct.load() > 0) {
        emu_hal::audio_start(AUDIO_SAMPLE_RATE);
    }

    s_pause_req.store(false);
    s_exit_rom_req.store(false);
    s_session_active.store(true);
    s_mode.store(static_cast<int>(AppMode::PLAYING));

    xTaskCreatePinnedToCore(audio_drain_task,   "gbc_audio", 4096,  nullptr, 5, &s_audio_task, 0);
    xTaskCreatePinnedToCore(input_poll_task,    "gbc_input", 4096,  nullptr, 4, &s_input_task, 0);
    xTaskCreatePinnedToCore(emulator_core_task, "gbc_emu",   16384, nullptr, 4, &s_emu_task,   1);

    ESP_LOGI(kTag, "Sessao iniciada: %s (%u KB)", s_cur_rom_name.c_str(), (unsigned)(rom_size / 1024));
    return true;
}

void stop_rom_session(void)
{
    s_mode.store(static_cast<int>(AppMode::MENU));
    s_session_active.store(false);

    while (s_emu_task || s_audio_task || s_input_task) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }

    emu_hal::audio_stop();
    save_sram_if_dirty(false);
    gnuboy_free_rom();

    if (s_audio_rb)   { vRingbufferDelete(s_audio_rb); s_audio_rb = nullptr; }
    if (s_dma_buf[0]) { heap_caps_free(s_dma_buf[0]); s_dma_buf[0] = nullptr; }
    if (s_dma_buf[1]) { heap_caps_free(s_dma_buf[1]); s_dma_buf[1] = nullptr; }
    if (s_gnuboy_fb)  { heap_caps_free(s_gnuboy_fb);  s_gnuboy_fb = nullptr; }
    if (s_rom_buf)    { heap_caps_free(s_rom_buf);    s_rom_buf = nullptr; }

    emu_hal::display_pause_lvgl(false);
}

} // namespace

extern "C" void app_main(void)
{
    // 1. Garante que qualquer crash ou reset volte automaticamente ao apt_factory
    emu_hal::arm_factory_fallback_boot();

    ESP_LOGI(kTag, "Iniciando apt_gbc...");
    if (!emu_hal::init()) {
        ESP_LOGE(kTag, "Falha ao iniciar hardware!");
        emu_hal::reboot_to_factory();
    }

    apt_splash::SplashScreen splash;
    if (emu_hal::display_lock(500)) {
        splash.show({
            .app_id          = "gbc",
            .title           = "GBC Emu",
            .subtitle        = "Emulador Game Boy Color",
            .fallback_symbol = LV_SYMBOL_PLAY,
            .accent_hex      = 0x8B5CF6,
            .min_duration_ms = 1300,
        });
        emu_hal::display_unlock();
    }

    // Varre a pasta /sdcard/roms/gbc enquanto a splash e exibida
    scan_roms();

    splash.waitRemaining();
    build_menu_screen();
    if (emu_hal::display_lock(300)) {
        splash.cleanup();
        emu_hal::display_unlock();
    }

    // Loop supervisor no app_main (gerencia transicoes MENU <-> PLAYING <-> PAUSED)
    while (true) {
        if (s_exit_factory_req.load(std::memory_order_relaxed)) {
            if (s_session_active.load()) stop_rom_session();
            emu_hal::reboot_to_factory();
        }

        AppMode m = static_cast<AppMode>(s_mode.load(std::memory_order_relaxed));

        if (m == AppMode::MENU) {
            if (s_pending_rom_idx >= 0 && s_pending_rom_idx < static_cast<int>(s_rom_list.size())) {
                int idx = s_pending_rom_idx;
                s_pending_rom_idx = -1;
                if (!start_rom_session(s_rom_list[idx])) {
                    emu_hal::display_pause_lvgl(false);
                    build_menu_screen();
                }
            }
        } else if (m == AppMode::PLAYING) {
            if (s_pause_req.exchange(false)) {
                s_mode.store(static_cast<int>(AppMode::PAUSED), std::memory_order_relaxed);
                vTaskDelay(pdMS_TO_TICKS(25)); // Deixa a task de emulacao parar o frame atual
                emu_hal::display_wait_flush();
                emu_hal::audio_stop();
                save_sram_if_dirty(false);
                emu_hal::display_pause_lvgl(false);
                if (emu_hal::display_lock(300)) {
                    update_pause_labels();
                    if (s_pause_ov) lv_obj_clear_flag(s_pause_ov, LV_OBJ_FLAG_HIDDEN);
                    emu_hal::display_unlock();
                }
            }
        } else if (m == AppMode::PAUSED) {
            if (s_exit_rom_req.exchange(false)) {
                stop_rom_session();
                scan_roms();
                build_menu_screen();
            }
        }

        vTaskDelay(pdMS_TO_TICKS(20));
    }
}