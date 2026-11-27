#include <Arduino.h>
#include "driver/spi_master.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_panel_vendor.h"
#include "esp_lcd_st7789.h"
#include "esp_heap_caps.h"
#include "lvgl.h"
#include <ArduinoJson.h>

// AgentMon USB verification firmware: renders one status card driven by
// JSON lines arriving on the USB CDC console (see reporter/agentmon_reporter.py).
//
//   {"v":1,"agent":"claude-code","sid":"a1b2c3d4","state":"RUNNING","detail":"..."}
//
// No Wi-Fi in this stage - pure USB serial, per the AgentMon phase plan.

// T-Display-C5 V1.1 LCD pins (include/board_config.h)
#define LCD_RST_PIN 23
#define LCD_SCK_PIN 7
#define LCD_CS_PIN 26
#define LCD_DC_PIN 8
#define LCD_MOSI_PIN 9
#define LCD_BLK_PIN 25

#define LCD_SPI_CLOCK 40000000
#define PANEL_WIDTH 170
#define PANEL_HEIGHT 320
#define SCREEN_WIDTH 320
#define SCREEN_HEIGHT 170

#define RX_LINE_MAX 512
#define OFFLINE_AFTER_MS 120000UL // reporter silent -> OFFLINE

// GitHub-dark palette
#define COL_BG 0x0D1117
#define COL_CARD 0x161B22
#define COL_TEXT 0xFFFFFF
#define COL_DIM 0x8B949E
#define COL_BORDER 0x30363D

esp_lcd_panel_handle_t panel_handle = nullptr;

lv_obj_t *agent_label;
lv_obj_t *state_label;
lv_obj_t *detail_label;
lv_obj_t *meta_label;

char current_state[24] = "BOOT";
char current_detail[80] = "waiting for reporter";
char current_sid[12] = "-";
unsigned long last_msg_ms = 0;
unsigned long msg_count = 0;

static uint32_t lvgl_tick()
{
    return millis();
}

void display_flush_cb(lv_display_t *display, const lv_area_t *area,
                      uint8_t *px_map)
{
    auto panel = (esp_lcd_panel_handle_t)lv_display_get_user_data(display);
    const int width = area->x2 - area->x1 + 1;
    const int height = area->y2 - area->y1 + 1;
    lv_draw_sw_rgb565_swap(px_map, width * height);
    esp_lcd_panel_draw_bitmap(panel, area->x1, area->y1,
                              area->x2 + 1, area->y2 + 1, px_map);
    lv_display_flush_ready(display);
}

void lcd_init()
{
    spi_bus_config_t bus_config = {
        .mosi_io_num = LCD_MOSI_PIN,
        .miso_io_num = -1,
        .sclk_io_num = LCD_SCK_PIN,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
        .max_transfer_sz = SCREEN_WIDTH * SCREEN_HEIGHT * 2 + 8,
    };
    ESP_ERROR_CHECK(spi_bus_initialize(SPI2_HOST, &bus_config, SPI_DMA_CH_AUTO));

    esp_lcd_panel_io_spi_config_t io_config = {
        .cs_gpio_num = (gpio_num_t)LCD_CS_PIN,
        .dc_gpio_num = (gpio_num_t)LCD_DC_PIN,
        .spi_mode = 0,
        .pclk_hz = LCD_SPI_CLOCK,
        .trans_queue_depth = 10,
        .on_color_trans_done = nullptr,
        .user_ctx = nullptr,
        .lcd_cmd_bits = 8,
        .lcd_param_bits = 8,
    };
    esp_lcd_panel_io_handle_t io_handle = nullptr;
    ESP_ERROR_CHECK(esp_lcd_new_panel_io_spi(
        (esp_lcd_spi_bus_handle_t)SPI2_HOST, &io_config, &io_handle));

    // ESP-IDF 5.5: rgb_endian was split into rgb_ele_order + data_endian
    esp_lcd_panel_dev_config_t panel_config = {
        .rgb_ele_order = LCD_RGB_ELEMENT_ORDER_BGR,
        .data_endian = LCD_RGB_DATA_ENDIAN_LITTLE,
        .bits_per_pixel = 16,
        .reset_gpio_num = (gpio_num_t)-1,
    };
    ESP_ERROR_CHECK(esp_lcd_new_panel_st7789(io_handle, &panel_config,
                                             &panel_handle));

    pinMode(LCD_RST_PIN, OUTPUT);
    digitalWrite(LCD_RST_PIN, HIGH);
    delay(25);
    digitalWrite(LCD_RST_PIN, LOW);
    delay(25);
    digitalWrite(LCD_RST_PIN, HIGH);
    delay(125);

    ESP_ERROR_CHECK(esp_lcd_panel_init(panel_handle));
    // Landscape orientation, matches the factory firmware
    ESP_ERROR_CHECK(esp_lcd_panel_mirror(panel_handle, true, false));
    ESP_ERROR_CHECK(esp_lcd_panel_swap_xy(panel_handle, true));
    ESP_ERROR_CHECK(esp_lcd_panel_invert_color(panel_handle, true));
    ESP_ERROR_CHECK(esp_lcd_panel_set_gap(panel_handle, 0, 35));
    ESP_ERROR_CHECK(esp_lcd_panel_disp_on_off(panel_handle, true));

    pinMode(LCD_BLK_PIN, OUTPUT);
    digitalWrite(LCD_BLK_PIN, HIGH);
}

void lvgl_init()
{
    lv_init();
    lv_tick_set_cb(lvgl_tick);

    lv_display_t *display = lv_display_create(SCREEN_WIDTH, SCREEN_HEIGHT);
    lv_display_set_user_data(display, panel_handle);
    lv_display_set_color_format(display, LV_COLOR_FORMAT_RGB565);

    const size_t buffer_size = SCREEN_WIDTH * SCREEN_HEIGHT * sizeof(lv_color_t);
    void *buffer_a = heap_caps_malloc(buffer_size, MALLOC_CAP_SPIRAM);
    void *buffer_b = heap_caps_malloc(buffer_size, MALLOC_CAP_SPIRAM);
    assert(buffer_a != nullptr && buffer_b != nullptr);
    lv_display_set_buffers(display, buffer_a, buffer_b, buffer_size,
                           LV_DISPLAY_RENDER_MODE_PARTIAL);
    lv_display_set_flush_cb(display, display_flush_cb);
}

lv_obj_t *make_label(lv_obj_t *parent, int x, int y, int width,
                     const lv_font_t *font, lv_color_t color,
                     lv_text_align_t align = LV_TEXT_ALIGN_LEFT)
{
    lv_obj_t *label = lv_label_create(parent);
    lv_obj_set_pos(label, x, y);
    lv_obj_set_width(label, width);
    lv_obj_set_style_text_font(label, font, 0);
    lv_obj_set_style_text_color(label, color, 0);
    lv_label_set_long_mode(label, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_align(label, align, 0);
    return label;
}

void ui_init()
{
    lv_obj_t *screen = lv_screen_active();
    lv_obj_set_style_bg_color(screen, lv_color_hex(COL_BG), 0);

    lv_obj_t *header = make_label(screen, 12, 8, 200,
                                  &lv_font_montserrat_20,
                                  lv_color_hex(COL_TEXT));
    lv_label_set_text(header, "AgentMon");

    agent_label = make_label(screen, 212, 14, 96, &lv_font_montserrat_14,
                             lv_color_hex(COL_DIM), LV_TEXT_ALIGN_RIGHT);
    lv_label_set_text(agent_label, "no agent");

    lv_obj_t *card = lv_obj_create(screen);
    lv_obj_set_pos(card, 12, 38);
    lv_obj_set_size(card, 296, 112);
    lv_obj_set_style_bg_color(card, lv_color_hex(COL_CARD), 0);
    lv_obj_set_style_border_color(card, lv_color_hex(COL_BORDER), 0);
    lv_obj_set_style_border_width(card, 1, 0);
    lv_obj_set_style_radius(card, 10, 0);
    lv_obj_set_style_pad_all(card, 10, 0);
    lv_obj_clear_flag(card, LV_OBJ_FLAG_SCROLLABLE);

    state_label = lv_label_create(card);
    lv_obj_set_pos(state_label, 0, 4);
    lv_obj_set_width(state_label, 276);
    lv_obj_set_style_text_font(state_label, &lv_font_montserrat_24, 0);
    lv_obj_set_style_text_color(state_label, lv_color_hex(COL_DIM), 0);
    lv_label_set_long_mode(state_label, LV_LABEL_LONG_DOT);
    lv_label_set_text(state_label, current_state);

    detail_label = lv_label_create(card);
    lv_obj_set_pos(detail_label, 0, 42);
    lv_obj_set_width(detail_label, 276);
    lv_obj_set_style_text_font(detail_label, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(detail_label, lv_color_hex(COL_TEXT), 0);
    lv_label_set_long_mode(detail_label, LV_LABEL_LONG_DOT);
    lv_label_set_text(detail_label, current_detail);

    meta_label = lv_label_create(card);
    lv_obj_set_pos(meta_label, 0, 72);
    lv_obj_set_width(meta_label, 276);
    lv_obj_set_style_text_font(meta_label, &lv_font_montserrat_12, 0);
    lv_obj_set_style_text_color(meta_label, lv_color_hex(COL_DIM), 0);
    lv_label_set_long_mode(meta_label, LV_LABEL_LONG_DOT);

    lv_obj_t *footer = make_label(screen, 12, 156, 296,
                                  &lv_font_montserrat_12,
                                  lv_color_hex(COL_DIM));
    lv_label_set_text(footer, "USB CDC 115200 | JSON v1");
}

uint32_t state_color(const char *state)
{
    if (!strcmp(state, "RUNNING")) return 0x00E676; // green - working
    if (!strcmp(state, "TOOLING")) return 0x00BCD4; // cyan - tool call
    if (!strcmp(state, "WAITING")) return 0xFFD600; // yellow - user input
    if (!strcmp(state, "COMPLETED")) return 0x64B5F6; // blue - done
    if (!strcmp(state, "ERROR")) return 0xFF1744;   // red - failed
    if (!strcmp(state, "OFFLINE")) return 0x62707D; // dark gray - gone
    return 0x8B949E;                                // gray - idle/unknown
}

void apply_state(const char *state, const char *detail, const char *sid,
                 const char *agent)
{
    strlcpy(current_state, state, sizeof(current_state));
    strlcpy(current_detail, detail, sizeof(current_detail));
    strlcpy(current_sid, sid, sizeof(current_sid));
    if (agent && agent[0]) lv_label_set_text(agent_label, agent);

    lv_label_set_text(state_label, current_state);
    lv_obj_set_style_text_color(state_label, lv_color_hex(state_color(state)), 0);
    lv_label_set_text(detail_label, current_detail);
}

void process_line(char *line)
{
    while (*line == ' ' || *line == '\r') ++line;
    if (!*line) return;

    Serial.printf("[recv] %s\n", line);
    JsonDocument doc;
    if (deserializeJson(doc, line, strlen(line))) {
        Serial.println("[recv] JSON parse failed");
        return;
    }
    if (doc["v"].isNull() || doc["v"].as<int>() != 1) {
        Serial.println("[recv] unsupported version");
        return;
    }

    const char *state = doc["state"] | "UNKNOWN";
    const char *detail = doc["detail"] | "";
    const char *sid = doc["sid"] | "-";
    const char *agent = doc["agent"] | "";

    msg_count++;
    last_msg_ms = millis();
    apply_state(state, detail, sid, agent);
}

void poll_serial()
{
    static char line[RX_LINE_MAX];
    static size_t pos = 0;

    while (Serial.available()) {
        char c = (char)Serial.read();
        if (c == '\n') {
            line[pos] = '\0';
            process_line(line);
            pos = 0;
        } else if (pos < RX_LINE_MAX - 1) {
            line[pos++] = c;
        }
    }
}

void check_offline()
{
    if (last_msg_ms != 0 && millis() - last_msg_ms > OFFLINE_AFTER_MS
        && strcmp(current_state, "OFFLINE") != 0) {
        apply_state("OFFLINE", "reporter silent >120s", current_sid, nullptr);
    }
}

void update_meta()
{
    unsigned long since = last_msg_ms ? (millis() - last_msg_ms) / 1000 : 0;
    lv_label_set_text_fmt(meta_label, "sid %s | %lus ago | %lu msgs",
                          current_sid, since, msg_count);
}

void setup()
{
    Serial.begin(115200);
    delay(300);
    Serial.println("\n=== AgentMon USB monitor (no Wi-Fi stage) ===");

    lcd_init();
    lvgl_init();
    ui_init();
    Serial.println("ready: send JSON v1 lines on USB CDC");
}

void loop()
{
    poll_serial();
    check_offline();
    static unsigned long last_meta_ms = 0;
    if (millis() - last_meta_ms > 1000) {
        last_meta_ms = millis();
        update_meta();
    }
    lv_timer_handler();
    delay(5);
}
