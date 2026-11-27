#include <Arduino.h>
#include <WiFi.h>
#include "driver/spi_master.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_panel_vendor.h"
#include "esp_lcd_st7789.h"
#include "esp_heap_caps.h"
#include "lvgl.h"
#include <ArduinoJson.h>
#include "espMqttClient.h"
#include "agentmon_mqtt_config.h"

// AgentMon MQTT firmware: subscribes to agentmon/v1/# on the shared broker
// over eduroam (WPA2-Enterprise) and renders up to 4 agent cards.
//
//   status: agentmon/v1/status/<host>/<sid>  retained JSON v1
//   will:   agentmon/v1/will/<host>          host's reporter daemon died
//
// Per-card staleness: the daemon republishes every 25s, so a card silent
// for 90s is shown as OFFLINE. The will topic does it instantly.
// USB CDC still accepts JSON v1 lines for local testing.

// T-Display-C5 V1.1 LCD pins (include/board_config.h)
#define LCD_RST_PIN 23
#define LCD_SCK_PIN 7
#define LCD_CS_PIN 26
#define LCD_DC_PIN 8
#define LCD_MOSI_PIN 9
#define LCD_BLK_PIN 25

#define LCD_SPI_CLOCK 40000000
#define SCREEN_WIDTH 320
#define SCREEN_HEIGHT 170

#define WIFI_CONNECT_TIMEOUT_MS 30000UL
#define SLOT_COUNT 4
#define STALE_AFTER_MS 90000UL     // no message for 90s -> OFFLINE
#define GHOST_AFTER_MS 600000UL    // OFFLINE and dead for 10min -> free slot
#define RX_LINE_MAX 512
#define MSG_BUF_MAX 512

// GitHub-dark palette
#define COL_BG 0x0D1117
#define COL_CARD 0x161B22
#define COL_TEXT 0xFFFFFF
#define COL_DIM 0x8B949E
#define COL_BORDER 0x30363D

esp_lcd_panel_handle_t panel_handle = nullptr;
espMqttClient mqtt_client;
bool mqtt_up = false;

struct AgentSlot {
    char key[28];      // "host/sid"
    char agent[16];
    char sid[12];
    char state[16];
    char detail[64];
    unsigned long last_rx_ms;
    bool used;
};
AgentSlot slots[SLOT_COUNT];

struct RowUi {
    lv_obj_t *card;
    lv_obj_t *bar;
    lv_obj_t *title;
    lv_obj_t *state;
    lv_obj_t *detail;
};
RowUi rows[SLOT_COUNT];
lv_obj_t *link_label;
lv_obj_t *count_label;

unsigned long msg_count = 0;
unsigned long last_any_rx_ms = 0; // any MQTT traffic (heartbeats count)
volatile uint8_t slots_dirty = 0; // set from MQTT task, rendered in loop()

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

    // Strip render buffers: a full-screen buffer makes every big redraw one
    // huge SPI transfer, whose DMA private buffer allocation fails once the
    // Wi-Fi/EAP stack owns the internal heap (panel keeps stale pixels).
    // 32-row strips match the size of row updates that always succeed.
    const size_t buffer_size = SCREEN_WIDTH * 32 * sizeof(lv_color_t);
    void *buffer_a = heap_caps_malloc(buffer_size, MALLOC_CAP_SPIRAM);
    void *buffer_b = heap_caps_malloc(buffer_size, MALLOC_CAP_SPIRAM);
    assert(buffer_a != nullptr && buffer_b != nullptr);
    lv_display_set_buffers(display, buffer_a, buffer_b, buffer_size,
                           LV_DISPLAY_RENDER_MODE_PARTIAL);
    lv_display_set_flush_cb(display, display_flush_cb);
}

void ui_init()
{
    lv_obj_t *screen = lv_screen_active();
    lv_obj_set_style_bg_color(screen, lv_color_hex(COL_BG), 0);

    lv_obj_t *title = lv_label_create(screen);
    lv_obj_set_pos(title, 12, 6);
    lv_obj_set_style_text_font(title, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(title, lv_color_hex(COL_TEXT), 0);
    lv_label_set_text(title, "AgentMon");

    link_label = lv_label_create(screen);
    lv_obj_set_pos(link_label, 130, 12);
    lv_obj_set_width(link_label, 100);
    lv_obj_set_style_text_font(link_label, &lv_font_montserrat_12, 0);
    lv_obj_set_style_text_color(link_label, lv_color_hex(0xFF1744), 0);
    lv_label_set_text(link_label, "MQTT: connecting");

    count_label = lv_label_create(screen);
    lv_obj_set_pos(count_label, 232, 12);
    lv_obj_set_width(count_label, 76);
    lv_obj_set_style_text_font(count_label, &lv_font_montserrat_12, 0);
    lv_obj_set_style_text_color(count_label, lv_color_hex(COL_DIM), 0);
    lv_obj_set_style_text_align(count_label, LV_TEXT_ALIGN_RIGHT, 0);
    lv_label_set_text(count_label, "0 agents");

    for (int i = 0; i < SLOT_COUNT; ++i) {
        const int y = 30 + i * 36;

        lv_obj_t *card = lv_obj_create(screen);
        lv_obj_set_pos(card, 8, y);
        lv_obj_set_size(card, 304, 32);
        lv_obj_set_style_bg_color(card, lv_color_hex(COL_CARD), 0);
        lv_obj_set_style_border_color(card, lv_color_hex(COL_BORDER), 0);
        lv_obj_set_style_border_width(card, 1, 0);
        lv_obj_set_style_radius(card, 6, 0);
        lv_obj_set_style_pad_all(card, 4, 0);
        lv_obj_clear_flag(card, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_flag(card, LV_OBJ_FLAG_HIDDEN); // shown when a slot is used
        rows[i].card = card;

        rows[i].bar = lv_obj_create(card);
        lv_obj_set_pos(rows[i].bar, -4, -4);
        lv_obj_set_size(rows[i].bar, 4, 32);
        lv_obj_set_style_bg_color(rows[i].bar, lv_color_hex(COL_BORDER), 0);
        lv_obj_set_style_border_width(rows[i].bar, 0, 0);
        lv_obj_set_style_radius(rows[i].bar, 0, 0);

        rows[i].title = lv_label_create(card);
        lv_obj_set_pos(rows[i].title, 6, 0);
        lv_obj_set_width(rows[i].title, 170);
        lv_obj_set_style_text_font(rows[i].title, &lv_font_montserrat_14, 0);
        lv_obj_set_style_text_color(rows[i].title, lv_color_hex(COL_TEXT), 0);
        lv_label_set_long_mode(rows[i].title, LV_LABEL_LONG_DOT);
        lv_label_set_text(rows[i].title, "-");

        rows[i].state = lv_label_create(card);
        lv_obj_set_pos(rows[i].state, 178, 0);
        lv_obj_set_width(rows[i].state, 118);
        lv_obj_set_style_text_font(rows[i].state, &lv_font_montserrat_14, 0);
        lv_obj_set_style_text_color(rows[i].state, lv_color_hex(COL_DIM), 0);
        lv_obj_set_style_text_align(rows[i].state, LV_TEXT_ALIGN_RIGHT, 0);
        lv_label_set_long_mode(rows[i].state, LV_LABEL_LONG_DOT);
        lv_label_set_text(rows[i].state, "");

        rows[i].detail = lv_label_create(card);
        lv_obj_set_pos(rows[i].detail, 6, 17);
        lv_obj_set_width(rows[i].detail, 290);
        lv_obj_set_style_text_font(rows[i].detail, &lv_font_montserrat_12, 0);
        lv_obj_set_style_text_color(rows[i].detail, lv_color_hex(COL_DIM), 0);
        lv_label_set_long_mode(rows[i].detail, LV_LABEL_LONG_DOT);
        lv_label_set_text(rows[i].detail, "");
    }
}

uint32_t state_color(const char *state)
{
    if (!strcmp(state, "RUNNING")) return 0x00E676;
    if (!strcmp(state, "TOOLING")) return 0x00BCD4;
    if (!strcmp(state, "WAITING")) return 0xFFD600;
    if (!strcmp(state, "COMPLETED")) return 0x64B5F6;
    if (!strcmp(state, "ERROR")) return 0xFF1744;
    if (!strcmp(state, "OFFLINE")) return 0x62707D;
    return 0x8B949E;
}

void render_row(int i)
{
    if (!slots[i].used) {
        lv_obj_add_flag(rows[i].card, LV_OBJ_FLAG_HIDDEN);
        return;
    }
    lv_obj_clear_flag(rows[i].card, LV_OBJ_FLAG_HIDDEN);
    lv_obj_set_style_bg_color(rows[i].bar,
                              lv_color_hex(state_color(slots[i].state)), 0);
    lv_label_set_text_fmt(rows[i].title, "%s %s",
                          slots[i].agent, slots[i].sid);
    lv_label_set_text(rows[i].state, slots[i].state);
    lv_obj_set_style_text_color(
        rows[i].state, lv_color_hex(state_color(slots[i].state)), 0);
    lv_label_set_text(rows[i].detail, slots[i].detail);
}

int find_or_alloc_slot(const char *host, const char *sid)
{
    char key[28];
    snprintf(key, sizeof(key), "%.12s/%.8s", host, sid);
    for (int i = 0; i < SLOT_COUNT; ++i) {
        if (slots[i].used && !strcmp(slots[i].key, key)) return i;
    }
    for (int i = 0; i < SLOT_COUNT; ++i) {
        if (!slots[i].used) {
            strlcpy(slots[i].key, key, sizeof(slots[i].key));
            slots[i].used = true;
            return i;
        }
    }
    // All busy: replace the stalest entry
    int victim = 0;
    for (int i = 1; i < SLOT_COUNT; ++i) {
        if (slots[i].last_rx_ms < slots[victim].last_rx_ms) victim = i;
    }
    strlcpy(slots[victim].key, key, sizeof(slots[victim].key));
    return victim;
}

void apply_status(const char *host, const char *sid, const char *agent,
                  const char *state, const char *detail)
{
    int i = find_or_alloc_slot(host, sid);
    strlcpy(slots[i].agent, agent, sizeof(slots[i].agent));
    strlcpy(slots[i].sid, sid, sizeof(slots[i].sid));
    strlcpy(slots[i].state, state, sizeof(slots[i].state));
    strlcpy(slots[i].detail, detail, sizeof(slots[i].detail));
    slots[i].last_rx_ms = millis();
    slots_dirty |= (1u << i); // rendered later from the LVGL thread
}

void handle_payload(const char *topic, const char *payload)
{
    JsonDocument doc;
    if (deserializeJson(doc, payload, strlen(payload))) {
        Serial.println("[mqtt] JSON parse failed");
        return;
    }
    const char *host = doc["host"] | "?";
    const char *sid = doc["sid"] | "-";
    const char *agent = doc["agent"] | "agent";
    const char *state = doc["state"] | "UNKNOWN";
    const char *detail = doc["detail"] | "";

    if (strstr(topic, "/will/")) {
        // Reporter daemon died: mark every card of that host OFFLINE
        for (int i = 0; i < SLOT_COUNT; ++i) {
            if (slots[i].used && strncmp(slots[i].key, host, strlen(host)) == 0) {
                strlcpy(slots[i].state, "OFFLINE", sizeof(slots[i].state));
                strlcpy(slots[i].detail, "reporter daemon died",
                        sizeof(slots[i].detail));
                slots_dirty |= (1u << i);
            }
        }
        Serial.printf("[mqtt] will: host %s down\n", host);
        return;
    }

    apply_status(host, sid, agent, state, detail);
}

// MQTT message payloads can arrive in fragments; reassemble by total/index.
char msg_buf[MSG_BUF_MAX];
size_t msg_total = 0;

void on_mqtt_message(const espMqttClientTypes::MessageProperties &properties,
                     const char *topic, const uint8_t *payload, size_t len,
                     size_t index, size_t total)
{
    (void)properties;
    if (total > MSG_BUF_MAX - 1) return;
    if (index == 0) msg_total = 0;
    if (msg_total != index) return; // fragment mismatch, drop message
    memcpy(msg_buf + index, payload, len);
    msg_total = index + len;
    if (msg_total < total) return;

    msg_buf[msg_total] = '\0';
    last_any_rx_ms = millis();
    msg_count++;
    if (Serial) { // never block the MQTT task on an undrained USB console
        Serial.printf("[mqtt] %s %s\n", topic, msg_buf);
    }
    handle_payload(topic, msg_buf);
}

void on_mqtt_connect(bool session_present)
{
    (void)session_present;
    mqtt_up = true; // link_label is rendered from loop() (update_header)
    mqtt_client.subscribe("agentmon/v1/#", 1);
    Serial.println("[mqtt] connected, subscribed agentmon/v1/#");
}

void on_mqtt_disconnect(espMqttClientTypes::DisconnectReason reason)
{
    mqtt_up = false;
    Serial.printf("[mqtt] disconnected, reason=%d\n", (int)reason);
}

bool connect_to_eduroam()
{
    WiFi.mode(WIFI_STA);
    WiFi.setHostname(AM_WIFI_HOSTNAME);
    WiFi.setSleep(false);
    WiFi.setAutoReconnect(true);
    WiFi.begin(AM_WIFI_SSID, AM_EAP_METHOD, AM_EAP_IDENTITY,
               AM_EAP_USERNAME, AM_EAP_PASSWORD, AM_EAP_CA_CERT);

    const unsigned long deadline = millis() + WIFI_CONNECT_TIMEOUT_MS;
    while (WiFi.status() != WL_CONNECTED && millis() < deadline) {
        lv_timer_handler();
        delay(500);
        Serial.print(".");
    }
    Serial.println();
    if (WiFi.status() != WL_CONNECTED) {
        Serial.printf("WiFi failed, status=%d\n", WiFi.status());
        return false;
    }
    Serial.printf("WiFi ok: %s rssi=%d\n",
                  WiFi.localIP().toString().c_str(), WiFi.RSSI());
    return true;
}

// USB CDC accepts the same JSON v1 lines for bench testing.
void process_serial_line(char *line)
{
    JsonDocument doc;
    if (deserializeJson(doc, line, strlen(line))) return;
    if (doc["v"].isNull() || doc["v"].as<int>() != 1) return;
    msg_count++;
    apply_status(doc["host"] | "serial", doc["sid"] | "-",
                 doc["agent"] | "agent", doc["state"] | "UNKNOWN",
                 doc["detail"] | "");
}

void poll_serial()
{
    static char line[RX_LINE_MAX];
    static size_t pos = 0;
    while (Serial.available()) {
        char c = (char)Serial.read();
        if (c == '\n') {
            line[pos] = '\0';
            if (pos) process_serial_line(line);
            pos = 0;
        } else if (pos < RX_LINE_MAX - 1) {
            line[pos++] = c;
        }
    }
}

void check_stale()
{
    for (int i = 0; i < SLOT_COUNT; ++i) {
        if (!slots[i].used) continue;
        if (millis() - slots[i].last_rx_ms > STALE_AFTER_MS
            && strcmp(slots[i].state, "OFFLINE") != 0) {
            strlcpy(slots[i].state, "OFFLINE", sizeof(slots[i].state));
            strlcpy(slots[i].detail, "silent >90s", sizeof(slots[i].detail));
            slots_dirty |= (1u << i);
        }
        // Ghost eviction: a session that has been OFFLINE for 10+ minutes
        // (daemon dead / test leftover) frees its slot so the card hides.
        // Live sessions keep last_rx_ms fresh via the daemon's 25s heartbeat.
        if (strcmp(slots[i].state, "OFFLINE") == 0
            && millis() - slots[i].last_rx_ms > GHOST_AFTER_MS) {
            slots[i].used = false;
            slots_dirty |= (1u << i);
            Serial.printf("[slot] freed %s (dead >10min)\n", slots[i].key);
        }
    }
}

void render_dirty()
{
    // All LVGL calls live here, in the same thread as lv_timer_handler().
    for (int i = 0; i < SLOT_COUNT; ++i) {
        if (slots_dirty & (1u << i)) {
            slots_dirty &= ~(1u << i);
            render_row(i);
        }
    }
}

void update_header()
{
    int used = 0;
    for (int i = 0; i < SLOT_COUNT; ++i) used += slots[i].used ? 1 : 0;
    lv_label_set_text_fmt(count_label, "%d agents", used);
    lv_label_set_text(link_label, mqtt_up ? "MQTT: up" : "MQTT: down");
    lv_obj_set_style_text_color(link_label,
        lv_color_hex(mqtt_up ? 0x00E676 : 0xFF1744), 0);
}

void setup()
{
    Serial.begin(115200);
    delay(300);
    Serial.println("\n=== AgentMon MQTT monitor v3 ===");

    lcd_init();
    lvgl_init();
    ui_init();
    // No synchronous first render here on purpose: a full-screen flush at
    // this point grabs the SPI DMA private buffer and leaves too little
    // internal RAM for esp_wifi_init (ESP_ERR_NO_MEM). Ghost pixels from a
    // failed boot flush are healed by the periodic full redraw in loop().

    connect_to_eduroam();

    mqtt_client.onConnect(on_mqtt_connect);
    mqtt_client.onDisconnect(on_mqtt_disconnect);
    mqtt_client.onMessage(on_mqtt_message);
    mqtt_client.setServer(AM_MQTT_HOST, AM_MQTT_PORT);
    mqtt_client.setClientId(AM_WIFI_HOSTNAME);
    mqtt_client.setKeepAlive(30);
    mqtt_client.connect();
    last_any_rx_ms = millis(); // if the first link works, retained msgs refresh it
    Serial.println("ready");
}

void loop()
{
    poll_serial();
    check_stale();
    render_dirty();
    static unsigned long last_header_ms = 0;
    if (millis() - last_header_ms > 1000) {
        last_header_ms = millis();
        update_header();
    }

    // Observability: periodic link status + slot table so failures are visible.
    static unsigned long last_log_ms = 0;
    if (millis() - last_log_ms > 10000) {
        last_log_ms = millis();
        Serial.printf("[stat] wifi=%d rssi=%ddBm mqtt=%d msgs=%lu slots:",
                      WiFi.status(), WiFi.RSSI(), mqtt_up ? 1 : 0, msg_count);
        int used = 0;
        for (int i = 0; i < SLOT_COUNT; ++i) {
            if (!slots[i].used) continue;
            used++;
            Serial.printf(" [%d]%s=%s", i, slots[i].key, slots[i].state);
        }
        Serial.printf(" (%d/%d)\n", used, SLOT_COUNT);
    }

    // Self-heal: heartbeats arrive every 25s; silence over 60s with Wi-Fi up
    // means the MQTT session is dead without having fired onDisconnect.
    if (WiFi.status() == WL_CONNECTED && last_any_rx_ms != 0
        && millis() - last_any_rx_ms > 60000UL) {
        last_any_rx_ms = millis(); // grace period for the next attempt
        Serial.println("[heal] no MQTT traffic for 60s, forcing reconnect");
        mqtt_client.disconnect(true);
        delay(500);
        mqtt_client.connect();
    }

    // Panel heal: if any flush ever failed, LVGL will not revisit regions it
    // considers clean, so the panel keeps stale pixels. Force a full-screen
    // redraw periodically; strip render buffers keep each flush small.
    static unsigned long last_full_refr_ms = 0;
    if (millis() - last_full_refr_ms > 20000UL) {
        last_full_refr_ms = millis();
        lv_obj_invalidate(lv_screen_active());
    }

    // Wi-Fi retry: enterprise auth can fail transiently (RADIUS throttling,
    // AP roaming); keep retrying association every 30s until it sticks.
    static unsigned long last_wifi_try_ms = 0;
    static unsigned wifi_fail_streak = 0;
    static bool wifi_was_up = false;
    const bool wifi_now_up = WiFi.status() == WL_CONNECTED;
    if (wifi_now_up) {
        wifi_fail_streak = 0;
        if (!wifi_was_up) { // link came back: reconnect MQTT immediately
            Serial.println("[mqtt] wifi back, reconnecting");
            mqtt_client.connect();
        }
    } else if (millis() - last_wifi_try_ms > 30000UL) {
        last_wifi_try_ms = millis();
        if (++wifi_fail_streak >= 10) { // ~5 min dead: reboot the monitor
            Serial.println("[wifi] 10 failed associations, rebooting");
            delay(100);
            ESP.restart();
        }
        Serial.println("[wifi] retrying enterprise association");
        WiFi.disconnect();
        delay(100);
        WiFi.begin(AM_WIFI_SSID, AM_EAP_METHOD, AM_EAP_IDENTITY,
                   AM_EAP_USERNAME, AM_EAP_PASSWORD, AM_EAP_CA_CERT);
    }
    wifi_was_up = wifi_now_up;

    lv_timer_handler();
    delay(5);
}
