#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <dirent.h>
#include <string>
#include <strings.h>
#include <sys/stat.h>
#include <vector>

#include "esp_attr.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/ringbuf.h"
#include "freertos/task.h"
#include "lvgl.h"

#include "apt_splash.hpp"
#include "emu_hal.hpp"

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
constexpr int64_t     kFrameUs     = 16742; // 59.7275 Hz exato do Game Boy

// Geometria Retrato 2x (160x144 -> 320x288) - coordenadas pares (CO5300)
constexpr int         kVideoX      = 44;
constexpr int         kVideoY      = 44;
constexpr int         kVideoW      = 320; // 160 * 2
constexpr int         kVideoH      = 288; // 144 * 2
constexpr int         kChunkLines  = 16;  // 144 / 16 = 9 chunks
constexpr int         kScaledChunk = kChunkLines * 2;

// Geometria Paisagem 2,75x (160x144 -> 440x396, 90° anti-horario, botoes no topo)
// Reaproveita s_dma_buf[2] (396 * 22 = 8712 px <= 320 * 32 = 10240 px)
constexpr int         kLandW       = 440; // 160 * 11 / 4 (ao longo de py fisico)
constexpr int         kLandH       = 396; // 144 * 11 / 4 (ao longo de px fisico)
constexpr int         kLandPxStart = 6;   // 6..402 (par)
constexpr int         kLandPyStart = 30;  // 30..470 (par)
constexpr int         kLandSlicePy = 22;  // 2 grupos de 11 linhas fisicas (par)
constexpr int         kLandSlices  = kLandW / kLandSlicePy; // 20 fatias

static constexpr uint8_t kMap11to4[11] = {0, 0, 0, 1, 1, 2, 2, 2, 3, 3, 3};

// Estado da sessao
enum class AppMode { MENU, PLAYING, PAUSED };

struct RomEntry {
    std::string filename;
    std::string full_path;
};

std::atomic<int>      s_mode{static_cast<int>(AppMode::MENU)};
std::atomic<bool>     s_session_active{false};
std::atomic<bool>     s_landscape{false};
std::atomic<bool>     s_emu_is_paused{false};
std::atomic<bool>     s_clear_screen_req{false};
std::atomic<bool>     s_audio_flush_req{false};
std::atomic<bool>     s_menu_req{false};
std::atomic<bool>     s_resume_req{false};
std::atomic<bool>     s_exit_rom_req{false};
std::atomic<bool>     s_exit_factory_req{false};
std::atomic<bool>     s_save_state_req{false};
std::atomic<bool>     s_load_state_req{false};
std::atomic<bool>     s_save_sram_req{false};
std::atomic<int>      s_pending_rom_idx{-1};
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
DRAM_ATTR uint16_t s_land_cols[8][GB_HEIGHT] = {};

std::string           s_cur_rom_path;
std::string           s_cur_rom_name;
std::string           s_cur_sav_path;
std::string           s_cur_sta_path;
std::vector<RomEntry> s_rom_list;

// UI LVGL
lv_obj_t *s_scr_menu       = nullptr;
lv_obj_t *s_scr_play       = nullptr;
lv_obj_t *s_pause_ov       = nullptr;
lv_obj_t *s_lbl_menu_sub   = nullptr;
lv_obj_t *s_lbl_menu_ctrl  = nullptr;
lv_obj_t *s_lbl_menu_pair  = nullptr;
lv_obj_t *s_lbl_vol        = nullptr;
lv_obj_t *s_lbl_pinfo      = nullptr;
lv_obj_t *s_lbl_pause_ctrl = nullptr;

// ============================================================
// UTILITARIOS DE ARQUIVOS E LABELS
// ============================================================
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

void update_menu_ctrl_labels(void)
{
    bool en   = emu_hal::ext_pad_is_enabled();
    bool conn = emu_hal::ext_pad_is_connected();
    bool pair = emu_hal::ext_pad_is_pairing();

    if (s_lbl_menu_sub) {
        const char *cst = pair ? "Pareando..." : (conn ? "Ctrl OK" : (en ? "Aguard. Ctrl" : "Touch"));
        lv_label_set_text_fmt(s_lbl_menu_sub, "%s  |  Bat: %u%%",
                              cst, (unsigned)emu_hal::get_battery_percent());
    }
    if (s_lbl_menu_ctrl) {
        lv_label_set_text(s_lbl_menu_ctrl, en ? "Ctrl Ext: ON" : "Ctrl Ext: OFF");
    }
    if (s_lbl_menu_pair) {
        lv_label_set_text(s_lbl_menu_pair, pair ? "Pareando..." : "Parear");
    }
}

void update_pause_labels(const char *status_override = nullptr)
{
    if (s_lbl_vol) {
        lv_label_set_text_fmt(s_lbl_vol, "Vol: %d%%", s_volume_pct.load(std::memory_order_relaxed));
    }
    if (s_lbl_pinfo) {
        if (status_override) {
            lv_label_set_text(s_lbl_pinfo, status_override);
        } else {
            lv_label_set_text_fmt(s_lbl_pinfo, "%s  |  Bat: %u%%",
                                  s_cur_rom_name.c_str(),
                                  (unsigned)emu_hal::get_battery_percent());
        }
    }
    if (s_lbl_pause_ctrl) {
        const char *st = emu_hal::ext_pad_is_pairing() ? "Pareando..."
                       : (emu_hal::ext_pad_is_connected() ? "OK"
                       : (emu_hal::ext_pad_is_enabled() ? "ON" : "OFF"));
        lv_label_set_text_fmt(s_lbl_pause_ctrl, "Ctrl Ext: %s (Toque p/ Parear)", st);
    }
}

// ============================================================
// PIPELINE DE VIDEO: RETRATO 2x (320x288) E PAISAGEM 2,75x (440x396)
// ============================================================
void IRAM_ATTR gbc_blit_portrait(const uint16_t *fb, uint8_t &cur_dma)
{
    for (int chunk = 0; chunk < (GB_HEIGHT / kChunkLines); chunk++) {
        int src_y = chunk * kChunkLines;
        uint16_t *dst_base = s_dma_buf[cur_dma];

        for (int y = 0; y < kChunkLines; y++) {
            const uint32_t *src32 = reinterpret_cast<const uint32_t *>(&fb[(src_y + y) * GB_WIDTH]);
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
        emu_hal::display_draw_bitmap(kVideoX, y1, kVideoX + kVideoW, y1 + kScaledChunk, dst_base);
        cur_dma ^= 1U;
    }
}

void IRAM_ATTR gbc_blit_landscape(const uint16_t *fb, uint8_t &cur_dma)
{
    // 20 fatias ao longo de py fisico (cada fatia = 22 linhas fisicas x 396 colunas fisicas)
    for (int slice = 0; slice < kLandSlices; slice++) {
        uint16_t *out = s_dma_buf[cur_dma];
        cur_dma ^= 1U;

        int py_off  = slice * kLandSlicePy;
        int sx_base = (kLandSlices - 1 - slice) * 8;

        // Transpoe 8 colunas contiguas da PSRAM para DRAM em leitura sequencial por linha
        const uint16_t *row_ptr = fb + sx_base;
        for (int y = 0; y < GB_HEIGHT; y++) {
            const uint32_t *r32 = reinterpret_cast<const uint32_t *>(row_ptr);
            uint32_t w0 = r32[0];
            uint32_t w1 = r32[1];
            uint32_t w2 = r32[2];
            uint32_t w3 = r32[3];
            s_land_cols[0][y] = static_cast<uint16_t>(w0);
            s_land_cols[1][y] = static_cast<uint16_t>(w0 >> 16);
            s_land_cols[2][y] = static_cast<uint16_t>(w1);
            s_land_cols[3][y] = static_cast<uint16_t>(w1 >> 16);
            s_land_cols[4][y] = static_cast<uint16_t>(w2);
            s_land_cols[5][y] = static_cast<uint16_t>(w2 >> 16);
            s_land_cols[6][y] = static_cast<uint16_t>(w3);
            s_land_cols[7][y] = static_cast<uint16_t>(w3 >> 16);
            row_ptr += GB_WIDTH;
        }

        int prev_sx = -1;
        uint16_t *dst_row = out;

        for (int r = 0; r < kLandSlicePy; r++) {
            // Rotacao 90° anti-horaria (botoes fisicos no topo)
            int lx = (kLandW - 1) - (py_off + r);
            int sx = (lx / 11) * 4 + kMap11to4[lx % 11];

            if (sx == prev_sx && r > 0) {
                memcpy(dst_row, dst_row - kLandH, kLandH * sizeof(uint16_t));
            } else {
                const uint16_t *col = s_land_cols[sx - sx_base];
                uint16_t *d = dst_row;
                for (int i = 0; i < GB_HEIGHT; i += 4) {
                    uint16_t p0 = col[i + 0];
                    uint16_t p1 = col[i + 1];
                    uint16_t p2 = col[i + 2];
                    uint16_t p3 = col[i + 3];
                    d[0]  = p0; d[1]  = p0; d[2]  = p0;
                    d[3]  = p1; d[4]  = p1;
                    d[5]  = p2; d[6]  = p2; d[7]  = p2;
                    d[8]  = p3; d[9]  = p3; d[10] = p3;
                    d += 11;
                }
                prev_sx = sx;
            }
            dst_row += kLandH;
        }

        int py0 = kLandPyStart + py_off;
        emu_hal::display_draw_bitmap(kLandPxStart, py0,
                                     kLandPxStart + kLandH, py0 + kLandSlicePy, out);
    }
}

// ============================================================
// TASK DE AUDIO (CORE 0) - Drena RingBuffer para I2S 32.768 Hz
// ============================================================
void audio_drain_task(void *)
{
    while (s_session_active.load(std::memory_order_relaxed)) {
        if (s_audio_flush_req.exchange(false, std::memory_order_acq_rel)) {
            size_t sz = 0;
            while (void *item = xRingbufferReceiveUpTo(s_audio_rb, &sz, 0, 2048)) {
                vRingbufferReturnItem(s_audio_rb, item);
            }
        }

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
// TASK DE INPUT: MULTI-TOUCH + ESP-NOW + BOTAO FISICO + BATERIA (CORE 0)
// ============================================================
void input_poll_task(void *)
{
    int64_t last_bat_us = 0;
    bool menu_latched   = false;
    bool prev_ext_menu  = false;

    while (s_session_active.load(std::memory_order_relaxed)) {
        // Botao fisico PWR e tecla MENU (BACKSPACE) funcionam tambem na pausa
        if (emu_hal::poll_menu_hw_button()) {
            s_menu_req.store(true, std::memory_order_relaxed);
        }

        uint16_t ext = emu_hal::ext_pad_get_buttons();
        bool ext_menu = (ext & APT_BTN_MENU) != 0;
        if (ext_menu && !prev_ext_menu) {
            s_menu_req.store(true, std::memory_order_relaxed);
        }
        prev_ext_menu = ext_menu;

        if (s_mode.load(std::memory_order_relaxed) != static_cast<int>(AppMode::PLAYING)) {
            s_pad_mask.store(0, std::memory_order_relaxed);
            menu_latched = false;
            vTaskDelay(pdMS_TO_TICKS(25));
            continue;
        }

        uint32_t mask = 0;
        if (ext & APT_BTN_UP)     mask |= GB_PAD_UP;
        if (ext & APT_BTN_DOWN)   mask |= GB_PAD_DOWN;
        if (ext & APT_BTN_LEFT)   mask |= GB_PAD_LEFT;
        if (ext & APT_BTN_RIGHT)  mask |= GB_PAD_RIGHT;
        if (ext & APT_BTN_A)      mask |= GB_PAD_A;
        if (ext & APT_BTN_B)      mask |= GB_PAD_B;
        if (ext & APT_BTN_START)  mask |= GB_PAD_START;
        if (ext & APT_BTN_SELECT) mask |= GB_PAD_SELECT;

        bool menu_hit = false;

        // No modo retrato, soma tambem os controles multi-touch na tela
        if (!s_landscape.load(std::memory_order_relaxed)) {
            EmuTouchPoint pts[5] = {};
            uint8_t n = emu_hal::touch_read_multi(pts, 5);

            for (uint8_t i = 0; i < n; i++) {
                int tx = pts[i].x;
                int ty = pts[i].y;

                if (ty < 44) {
                    if (tx < 152)       mask |= GB_PAD_SELECT;
                    else if (tx <= 258) menu_hit = true;
                    else                mask |= GB_PAD_START;
                    continue;
                }

                if (ty >= 336) {
                    if (tx < 195) {
                        int dx = tx - 98;
                        int dy = ty - 418;
                        if (dx < -18) mask |= GB_PAD_LEFT;
                        else if (dx > 18) mask |= GB_PAD_RIGHT;
                        if (dy < -18) mask |= GB_PAD_UP;
                        else if (dy > 18) mask |= GB_PAD_DOWN;
                    } else {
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
        }

        s_pad_mask.store(mask, std::memory_order_relaxed);
        if (menu_hit && !menu_latched) {
            menu_latched = true;
            s_menu_req.store(true, std::memory_order_relaxed);
        } else if (!menu_hit) {
            menu_latched = false;
        }

        int64_t now = esp_timer_get_time();
        if (now - last_bat_us >= 15000000LL) {
            last_bat_us = now;
            s_battery_pct.store(emu_hal::get_battery_percent(), std::memory_order_relaxed);
        }

        vTaskDelay(pdMS_TO_TICKS(8));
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
    int64_t last_save_us  = next_frame_us;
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

        if (s_mode.load(std::memory_order_acquire) != static_cast<int>(AppMode::PLAYING)) {
            s_emu_is_paused.store(true, std::memory_order_release);
            next_frame_us = esp_timer_get_time();
            vTaskDelay(pdMS_TO_TICKS(15));
            continue;
        }
        s_emu_is_paused.store(false, std::memory_order_release);

        // Limpa bordas em preto no Core 1 (mesmo core do QSPI DMA) ao entrar em paisagem
        if (s_clear_screen_req.exchange(false, std::memory_order_acq_rel)) {
            emu_hal::display_clear_black();
        }

        // 1. Aplica entrada (touch + controle externo)
        gnuboy_set_pad(static_cast<int>(s_pad_mask.load(std::memory_order_relaxed)));

        // 2. Frameskip dinamico leve
        int64_t now_us = esp_timer_get_time();
        bool draw_this_frame = true;
        if (now_us > next_frame_us + kFrameUs && consecutive_skips < 3) {
            draw_this_frame = false;
            consecutive_skips++;
        } else {
            consecutive_skips = 0;
        }

        // 3. Executa 1 quadro de CPU + PPU
        gnuboy_run(draw_this_frame);

        // 4. Sintetiza 1 quadro de audio (32.768 Hz)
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

        // 5. Blit direto via QSPI DMA (Retrato 2x ou Paisagem 2,75x)
        if (draw_this_frame && s_gnuboy_fb && s_dma_buf[0] && s_dma_buf[1]) {
            if (s_landscape.load(std::memory_order_relaxed)) {
                gbc_blit_landscape(s_gnuboy_fb, cur_dma);
            } else {
                gbc_blit_portrait(s_gnuboy_fb, cur_dma);
            }
        }

        // 6. Auto-save periodico (30s) e protecao de bateria baixa (<=10%)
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

        // 7. Sincronizacao a 59,73 Hz
        next_frame_us += kFrameUs;
        int64_t wait_us = next_frame_us - after_us;
        if (wait_us >= 1500) {
            vTaskDelay(pdMS_TO_TICKS(static_cast<uint32_t>(wait_us / 1000)));
            yield_ctr = 0;
        } else {
            if (wait_us < -40000) next_frame_us = after_us;
            if ((++yield_ctr & 7U) == 0) {
                vTaskDelay(1);
            }
        }
    }

    s_emu_is_paused.store(true, std::memory_order_release);
    emu_hal::display_wait_flush();
    s_emu_task = nullptr;
    vTaskDelete(nullptr);
}

// ============================================================
// SINCRONIZACAO DE PAUSA E ORIENTACAO (SEM CORRIDA ENTRE CORES)
// ============================================================
void pause_emu_sync(void)
{
    s_mode.store(static_cast<int>(AppMode::PAUSED), std::memory_order_release);
    if (s_emu_task) {
        int waited = 0;
        while (!s_emu_is_paused.load(std::memory_order_acquire) && waited < 500) {
            vTaskDelay(pdMS_TO_TICKS(5));
            waited += 5;
        }
        if (waited >= 500) {
            ESP_LOGW(kTag, "Timeout aguardando emu_task pausar");
        }
    }
    emu_hal::display_wait_flush();
}

void apply_orientation_surface(bool landscape, bool lvgl_already_paused)
{
    s_landscape.store(landscape, std::memory_order_relaxed);
    if (landscape) {
        if (!lvgl_already_paused) {
            emu_hal::display_pause_lvgl(true);
        }
        s_clear_screen_req.store(true, std::memory_order_release);
    } else {
        if (emu_hal::display_lock(300)) {
            if (s_pause_ov) lv_obj_add_flag(s_pause_ov, LV_OBJ_FLAG_HIDDEN);
            if (s_scr_play) lv_obj_invalidate(s_scr_play);
            emu_hal::display_unlock();
        }
        emu_hal::display_pause_lvgl(true);
    }
}

void open_pause_menu(void)
{
    pause_emu_sync();
    s_audio_flush_req.store(true, std::memory_order_release);
    save_sram_if_dirty(false);
    emu_hal::ext_pad_set_status("GBC", true);

    emu_hal::display_pause_lvgl(false);
    if (emu_hal::display_lock(300)) {
        update_pause_labels();
        if (s_pause_ov) lv_obj_remove_flag(s_pause_ov, LV_OBJ_FLAG_HIDDEN);
        if (s_scr_play) lv_obj_invalidate(s_scr_play);
        emu_hal::display_unlock();
    }
}

void resume_game_from_pause(void)
{
    if (!emu_hal::display_lock(300)) return;
    if (s_pause_ov) lv_obj_add_flag(s_pause_ov, LV_OBJ_FLAG_HIDDEN);
    emu_hal::display_unlock();

    apply_orientation_surface(emu_hal::ext_pad_is_connected(), false);
    emu_hal::ext_pad_set_status("GBC", false);
    s_mode.store(static_cast<int>(AppMode::PLAYING), std::memory_order_release);
}

// ============================================================
// TELAS LVGL: MENU DE ROMS, LAYOUT DE CONTROLES E PAUSA
// ============================================================
void build_menu_screen(void)
{
    if (!emu_hal::display_lock(500)) return;

    lv_obj_t *old = s_scr_menu;
    s_scr_menu = lv_obj_create(nullptr);
    lv_obj_set_style_bg_color(s_scr_menu, lv_color_black(), 0);
    lv_obj_clear_flag(s_scr_menu, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *hdr = lv_label_create(s_scr_menu);
    lv_label_set_text(hdr, LV_SYMBOL_PLAY " Game Boy Color");
    lv_obj_set_style_text_font(hdr, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(hdr, lv_color_hex(0x38BDF8), 0);
    lv_obj_align(hdr, LV_ALIGN_TOP_MID, 0, 12);

    s_lbl_menu_sub = lv_label_create(s_scr_menu);
    lv_obj_set_style_text_font(s_lbl_menu_sub, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(s_lbl_menu_sub, lv_color_hex(0x94A3B8), 0);
    lv_obj_align(s_lbl_menu_sub, LV_ALIGN_TOP_MID, 0, 38);

    // Barra compacta de controle externo (ESP-NOW)
    lv_obj_t *b_ctrl = lv_button_create(s_scr_menu);
    lv_obj_set_pos(b_ctrl, 24, 62);
    lv_obj_set_size(b_ctrl, 186, 36);
    lv_obj_set_style_radius(b_ctrl, 10, 0);
    lv_obj_set_style_bg_color(b_ctrl, lv_color_hex(0x1E293B), 0);
    lv_obj_set_style_shadow_width(b_ctrl, 0, 0);
    lv_obj_add_event_cb(b_ctrl, [](lv_event_t *) {
        emu_hal::haptic_click();
        emu_hal::ext_pad_set_enabled(!emu_hal::ext_pad_is_enabled());
        update_menu_ctrl_labels();
    }, LV_EVENT_CLICKED, nullptr);
    s_lbl_menu_ctrl = lv_label_create(b_ctrl);
    lv_obj_set_style_text_font(s_lbl_menu_ctrl, &lv_font_montserrat_14, 0);
    lv_obj_center(s_lbl_menu_ctrl);

    lv_obj_t *b_pair = lv_button_create(s_scr_menu);
    lv_obj_set_pos(b_pair, 220, 62);
    lv_obj_set_size(b_pair, 166, 36);
    lv_obj_set_style_radius(b_pair, 10, 0);
    lv_obj_set_style_bg_color(b_pair, lv_color_hex(0x0284C7), 0);
    lv_obj_set_style_shadow_width(b_pair, 0, 0);
    lv_obj_add_event_cb(b_pair, [](lv_event_t *) {
        emu_hal::haptic_click();
        emu_hal::ext_pad_start_pairing(15000);
        update_menu_ctrl_labels();
    }, LV_EVENT_CLICKED, nullptr);
    s_lbl_menu_pair = lv_label_create(b_pair);
    lv_obj_set_style_text_font(s_lbl_menu_pair, &lv_font_montserrat_14, 0);
    lv_obj_center(s_lbl_menu_pair);

    update_menu_ctrl_labels();

    lv_obj_t *list = lv_obj_create(s_scr_menu);
    lv_obj_set_size(list, 376, 326);
    lv_obj_align(list, LV_ALIGN_TOP_MID, 0, 106);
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
        lv_obj_set_width(empty, 352);
    } else {
        for (size_t i = 0; i < s_rom_list.size(); i++) {
            lv_obj_t *btn = lv_button_create(list);
            lv_obj_set_size(btn, lv_pct(100), 48);
            lv_obj_set_style_radius(btn, 12, 0);
            lv_obj_set_style_bg_color(btn, lv_color_hex(0x111827), 0);
            lv_obj_set_style_border_color(btn, lv_color_hex(0x1E293B), 0);
            lv_obj_set_style_border_width(btn, 1, 0);
            lv_obj_set_user_data(btn, reinterpret_cast<void *>(i));
            lv_obj_add_event_cb(btn, [](lv_event_t *e) {
                auto idx = reinterpret_cast<size_t>(
                    lv_obj_get_user_data(static_cast<lv_obj_t *>(lv_event_get_target(e))));
                emu_hal::haptic_click();
                s_pending_rom_idx.store(static_cast<int>(idx), std::memory_order_relaxed);
            }, LV_EVENT_CLICKED, nullptr);

            lv_obj_t *lbl = lv_label_create(btn);
            lv_label_set_text(lbl, strip_ext(s_rom_list[i].filename).c_str());
            lv_obj_set_style_text_font(lbl, &lv_font_montserrat_16, 0);
            lv_obj_set_style_text_color(lbl, lv_color_white(), 0);
            lv_label_set_long_mode(lbl, LV_LABEL_LONG_DOT);
            lv_obj_set_width(lbl, 336);
            lv_obj_align(lbl, LV_ALIGN_LEFT_MID, 6, 0);
        }
    }

    lv_obj_t *btn_exit = lv_button_create(s_scr_menu);
    lv_obj_set_size(btn_exit, 316, 44);
    lv_obj_align(btn_exit, LV_ALIGN_BOTTOM_MID, 0, -24);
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
    if (old) lv_obj_delete(old);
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

void build_play_screen(void)
{
    if (!emu_hal::display_lock(500)) return;

    lv_obj_t *old = s_scr_play;
    s_scr_play = lv_obj_create(nullptr);
    lv_obj_set_style_bg_color(s_scr_play, lv_color_black(), 0);
    lv_obj_clear_flag(s_scr_play, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *frame = lv_obj_create(s_scr_play);
    lv_obj_set_pos(frame, kVideoX - 2, kVideoY - 2);
    lv_obj_set_size(frame, kVideoW + 4, kVideoH + 4);
    lv_obj_set_style_bg_color(frame, lv_color_black(), 0);
    lv_obj_set_style_border_color(frame, lv_color_hex(0x334155), 0);
    lv_obj_set_style_border_width(frame, 1, 0);
    lv_obj_set_style_radius(frame, 2, 0);
    lv_obj_clear_flag(frame, static_cast<lv_obj_flag_t>(LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE));

    make_pill_visual(s_scr_play, 50,  10, 96, 28, "SELECT", 0x1E293B);
    make_pill_visual(s_scr_play, 157, 10, 96, 28, "MENU",   0x0369A1);
    make_pill_visual(s_scr_play, 264, 10, 96, 28, "START",  0x1E293B);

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

    make_round_visual(s_scr_play, 256, 444, 70, "B", 0x9F1239);
    make_round_visual(s_scr_play, 344, 392, 70, "A", 0xBE123C);

    // Overlay do Menu de Pausa (oculto durante gameplay)
    s_pause_ov = lv_obj_create(s_scr_play);
    lv_obj_set_size(s_pause_ov, 360, 442);
    lv_obj_center(s_pause_ov);
    lv_obj_set_style_bg_color(s_pause_ov, lv_color_hex(0x0F172A), 0);
    lv_obj_set_style_border_color(s_pause_ov, lv_color_hex(0x38BDF8), 0);
    lv_obj_set_style_border_width(s_pause_ov, 2, 0);
    lv_obj_set_style_radius(s_pause_ov, 16, 0);
    lv_obj_set_style_pad_all(s_pause_ov, 10, 0);
    lv_obj_set_style_pad_row(s_pause_ov, 6, 0);
    lv_obj_set_flex_flow(s_pause_ov, LV_FLEX_FLOW_COLUMN);
    lv_obj_add_flag(s_pause_ov, LV_OBJ_FLAG_HIDDEN);

    lv_obj_t *pt = lv_label_create(s_pause_ov);
    lv_label_set_text(pt, LV_SYMBOL_PAUSE " Jogo Pausado");
    lv_obj_set_style_text_font(pt, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(pt, lv_color_white(), 0);

    s_lbl_pinfo = lv_label_create(s_pause_ov);
    lv_obj_set_style_text_font(s_lbl_pinfo, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(s_lbl_pinfo, lv_color_hex(0x94A3B8), 0);

    auto add_pbtn = [](lv_obj_t *parent, const char *txt, uint32_t col, lv_event_cb_t cb) -> lv_obj_t * {
        lv_obj_t *b = lv_button_create(parent);
        lv_obj_set_size(b, lv_pct(100), 38);
        lv_obj_set_style_radius(b, 10, 0);
        lv_obj_set_style_bg_color(b, lv_color_hex(col), 0);
        lv_obj_set_style_shadow_width(b, 0, 0);
        lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, nullptr);
        lv_obj_t *l = lv_label_create(b);
        lv_label_set_text(l, txt);
        lv_obj_set_style_text_font(l, &lv_font_montserrat_14, 0);
        lv_obj_center(l);
        return l;
    };

    add_pbtn(s_pause_ov, LV_SYMBOL_PLAY " Continuar", 0x10B981, [](lv_event_t *) {
        s_resume_req.store(true, std::memory_order_relaxed);
    });

    // Linha Save State / Load State
    lv_obj_t *row_st = lv_obj_create(s_pause_ov);
    lv_obj_set_size(row_st, lv_pct(100), 38);
    lv_obj_set_style_bg_opa(row_st, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(row_st, 0, 0);
    lv_obj_set_style_pad_all(row_st, 0, 0);
    lv_obj_set_style_pad_column(row_st, 8, 0);
    lv_obj_set_flex_flow(row_st, LV_FLEX_FLOW_ROW);
    lv_obj_clear_flag(row_st, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *b_ss = lv_button_create(row_st);
    lv_obj_set_height(b_ss, 36);
    lv_obj_set_flex_grow(b_ss, 1);
    lv_obj_set_style_bg_color(b_ss, lv_color_hex(0x0284C7), 0);
    lv_obj_set_style_shadow_width(b_ss, 0, 0);
    lv_obj_add_event_cb(b_ss, [](lv_event_t *) {
        s_save_state_req.store(true, std::memory_order_relaxed);
        emu_hal::haptic_click();
        update_pause_labels("Estado salvo!");
    }, LV_EVENT_CLICKED, nullptr);
    lv_obj_t *l_ss = lv_label_create(b_ss);
    lv_label_set_text(l_ss, "Salvar State");
    lv_obj_set_style_text_font(l_ss, &lv_font_montserrat_14, 0);
    lv_obj_center(l_ss);

    lv_obj_t *b_ls = lv_button_create(row_st);
    lv_obj_set_height(b_ls, 36);
    lv_obj_set_flex_grow(b_ls, 1);
    lv_obj_set_style_bg_color(b_ls, lv_color_hex(0x6366F1), 0);
    lv_obj_set_style_shadow_width(b_ls, 0, 0);
    lv_obj_add_event_cb(b_ls, [](lv_event_t *) {
        s_load_state_req.store(true, std::memory_order_relaxed);
        emu_hal::haptic_click();
        update_pause_labels("Estado carregado!");
    }, LV_EVENT_CLICKED, nullptr);
    lv_obj_t *l_ls = lv_label_create(b_ls);
    lv_label_set_text(l_ls, "Carregar State");
    lv_obj_set_style_text_font(l_ls, &lv_font_montserrat_14, 0);
    lv_obj_center(l_ls);

    // Linha Volume (- | Vol: XX% | +)
    lv_obj_t *row_v = lv_obj_create(s_pause_ov);
    lv_obj_set_size(row_v, lv_pct(100), 38);
    lv_obj_set_style_bg_opa(row_v, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(row_v, 0, 0);
    lv_obj_set_style_pad_all(row_v, 0, 0);
    lv_obj_set_style_pad_column(row_v, 8, 0);
    lv_obj_set_flex_flow(row_v, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row_v, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_clear_flag(row_v, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *b_vm = lv_button_create(row_v);
    lv_obj_set_size(b_vm, 72, 36);
    lv_obj_set_style_bg_color(b_vm, lv_color_hex(0x334155), 0);
    lv_obj_set_style_shadow_width(b_vm, 0, 0);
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
    lv_obj_set_size(b_vp, 72, 36);
    lv_obj_set_style_bg_color(b_vp, lv_color_hex(0x334155), 0);
    lv_obj_set_style_shadow_width(b_vp, 0, 0);
    lv_obj_add_event_cb(b_vp, [](lv_event_t *) {
        int v = std::min(100, s_volume_pct.load() + 20);
        s_volume_pct.store(v);
        update_pause_labels();
    }, LV_EVENT_CLICKED, nullptr);
    lv_obj_t *l_vp = lv_label_create(b_vp);
    lv_label_set_text(l_vp, "+");
    lv_obj_center(l_vp);

    s_lbl_pause_ctrl = add_pbtn(s_pause_ov, "Ctrl Ext: Parear", 0x0369A1, [](lv_event_t *) {
        emu_hal::ext_pad_start_pairing(15000);
        update_pause_labels("Aguardando controle (15s)...");
    });

    add_pbtn(s_pause_ov, LV_SYMBOL_SAVE " Salvar Cartucho (.sav)", 0xD97706, [](lv_event_t *) {
        s_save_sram_req.store(true, std::memory_order_relaxed);
        emu_hal::haptic_click();
        update_pause_labels("Cartucho (.sav) salvo!");
    });

    add_pbtn(s_pause_ov, LV_SYMBOL_LIST " Trocar Jogo", 0x475569, [](lv_event_t *) {
        s_exit_rom_req.store(true, std::memory_order_relaxed);
    });

    add_pbtn(s_pause_ov, LV_SYMBOL_POWER " Voltar ao Factory OS", 0x991B1B, [](lv_event_t *) {
        s_exit_factory_req.store(true, std::memory_order_relaxed);
    });

    update_pause_labels();
    lv_screen_load(s_scr_play);
    if (old) lv_obj_delete(old);
    emu_hal::display_unlock();
}

// ============================================================
// CICLO DE VIDA DA SESSAO DE JOGO
// ============================================================
void stop_rom_session(void)
{
    s_mode.store(static_cast<int>(AppMode::MENU), std::memory_order_release);
    s_session_active.store(false, std::memory_order_release);

    while (s_emu_task || s_audio_task || s_input_task) {
        vTaskDelay(pdMS_TO_TICKS(15));
    }

    emu_hal::audio_stop();
    save_sram_if_dirty(false);
    gnuboy_free_rom();

    if (s_audio_rb)   { vRingbufferDelete(s_audio_rb); s_audio_rb = nullptr; }
    if (s_dma_buf[0]) { heap_caps_free(s_dma_buf[0]); s_dma_buf[0] = nullptr; }
    if (s_dma_buf[1]) { heap_caps_free(s_dma_buf[1]); s_dma_buf[1] = nullptr; }
    if (s_gnuboy_fb)  { heap_caps_free(s_gnuboy_fb);  s_gnuboy_fb = nullptr; }
    if (s_rom_buf)    { heap_caps_free(s_rom_buf);    s_rom_buf = nullptr; }

    s_landscape.store(false, std::memory_order_relaxed);
    emu_hal::display_pause_lvgl(false);
    emu_hal::ext_pad_set_status("GBC", true);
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

    s_gnuboy_fb = static_cast<uint16_t *>(
        heap_caps_calloc(GB_WIDTH * GB_HEIGHT, sizeof(uint16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (!s_gnuboy_fb) {
        s_gnuboy_fb = static_cast<uint16_t *>(
            heap_caps_calloc(GB_WIDTH * GB_HEIGHT, sizeof(uint16_t), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    }

    s_dma_buf[0] = static_cast<uint16_t *>(
        heap_caps_calloc(kVideoW * kScaledChunk, sizeof(uint16_t), MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL));
    s_dma_buf[1] = static_cast<uint16_t *>(
        heap_caps_calloc(kVideoW * kScaledChunk, sizeof(uint16_t), MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL));
    s_audio_rb   = xRingbufferCreate(16384, RINGBUF_TYPE_BYTEBUF);

    if (!s_gnuboy_fb || !s_dma_buf[0] || !s_dma_buf[1] || !s_audio_rb) {
        ESP_LOGE(kTag, "Sem memoria para buffers do emulador");
        stop_rom_session();
        return false;
    }

    s_cur_rom_path = rom.full_path;
    s_cur_rom_name = strip_ext(rom.filename);
    s_cur_sav_path = std::string(kSavesDir) + "/" + s_cur_rom_name + ".sav";
    s_cur_sta_path = std::string(kSavesDir) + "/" + s_cur_rom_name + ".sta";

    if (gnuboy_init(AUDIO_SAMPLE_RATE, GB_AUDIO_STEREO_S16, GB_PIXEL_565_BE, nullptr, nullptr) != 0) {
        ESP_LOGE(kTag, "gnuboy_init falhou");
        stop_rom_session();
        return false;
    }
    gnuboy_set_framebuffer(s_gnuboy_fb);
    gnuboy_load_rom(s_rom_buf, rom_size);
    gnuboy_reset(true);
    audio_init();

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

    s_menu_req.store(false);
    s_resume_req.store(false);
    s_exit_rom_req.store(false);
    s_clear_screen_req.store(false);
    s_audio_flush_req.store(false);
    s_emu_is_paused.store(false);
    s_pad_mask.store(0);

    build_play_screen();
    apply_orientation_surface(emu_hal::ext_pad_is_connected(), false);
    emu_hal::audio_start(AUDIO_SAMPLE_RATE);
    emu_hal::ext_pad_set_status("GBC", false);

    s_session_active.store(true, std::memory_order_release);
    s_mode.store(static_cast<int>(AppMode::PLAYING), std::memory_order_release);

    BaseType_t ok_aud = xTaskCreatePinnedToCore(audio_drain_task,   "gbc_audio", 4096,  nullptr, 5, &s_audio_task, 0);
    BaseType_t ok_inp = xTaskCreatePinnedToCore(input_poll_task,    "gbc_input", 3072,  nullptr, 4, &s_input_task, 0);
    BaseType_t ok_emu = xTaskCreatePinnedToCore(emulator_core_task, "gbc_emu",   16384, nullptr, 5, &s_emu_task,   1);

    if (ok_aud != pdPASS || ok_inp != pdPASS || ok_emu != pdPASS) {
        ESP_LOGE(kTag, "Falha ao criar tasks (aud=%d inp=%d emu=%d, livre=%u B)",
                 (int)ok_aud, (int)ok_inp, (int)ok_emu,
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
        stop_rom_session();
        return false;
    }

    ESP_LOGI(kTag, "GBC rodando: %s (%u KB, land=%d, interno_livre=%u B)",
             s_cur_rom_name.c_str(), (unsigned)(rom_size / 1024),
             s_landscape.load() ? 1 : 0,
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
    return true;
}

} // namespace

extern "C" void app_main(void)
{
    emu_hal::arm_factory_fallback_boot();

    ESP_LOGI(kTag, "Iniciando apt_gbc...");
    if (!emu_hal::init()) {
        ESP_LOGE(kTag, "Falha ao iniciar hardware!");
        emu_hal::reboot_to_factory();
    }
    emu_hal::ext_pad_set_status("GBC", true);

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

    scan_roms();
    splash.waitRemaining();
    build_menu_screen();
    if (emu_hal::display_lock(300)) {
        splash.cleanup();
        emu_hal::display_unlock();
    }

    int ui_ticks = 0;

    while (true) {
        if (s_exit_factory_req.load(std::memory_order_relaxed)) {
            if (s_session_active.load()) stop_rom_session();
            emu_hal::reboot_to_factory();
        }

        AppMode m = static_cast<AppMode>(s_mode.load(std::memory_order_relaxed));

        if (m == AppMode::MENU) {
            int idx = s_pending_rom_idx.exchange(-1);
            if (idx >= 0 && idx < static_cast<int>(s_rom_list.size())) {
                if (!start_rom_session(s_rom_list[idx])) {
                    emu_hal::display_pause_lvgl(false);
                    build_menu_screen();
                }
            } else if ((++ui_ticks % 20) == 0) {
                if (emu_hal::display_lock(50)) {
                    update_menu_ctrl_labels();
                    emu_hal::display_unlock();
                }
                emu_hal::ext_pad_set_status("GBC", true);
            }
        } else if (m == AppMode::PLAYING) {
            if (s_menu_req.exchange(false)) {
                open_pause_menu();
            } else {
                // Alternancia automatica Retrato <-> Paisagem conforme conexao do controle externo
                bool want_land = emu_hal::ext_pad_is_connected();
                if (want_land != s_landscape.load(std::memory_order_relaxed)) {
                    ESP_LOGI(kTag, "Alternando orientacao -> land=%d", want_land ? 1 : 0);
                    pause_emu_sync();
                    apply_orientation_surface(want_land, true);
                    s_mode.store(static_cast<int>(AppMode::PLAYING), std::memory_order_release);
                }
            }
        } else if (m == AppMode::PAUSED) {
            if (s_menu_req.exchange(false) || s_resume_req.exchange(false)) {
                resume_game_from_pause();
            } else if (s_exit_rom_req.exchange(false)) {
                stop_rom_session();
                scan_roms();
                build_menu_screen();
            }
        }

        vTaskDelay(pdMS_TO_TICKS(25));
    }
}
