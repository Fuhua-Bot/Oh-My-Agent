#include <Arduino.h>
#include <WiFi.h>
#include <WiFiClient.h>
#include "driver/spi_master.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_panel_vendor.h"
#include "esp_lcd_st7789.h"
#include "eduroam_test_config.h"

// Minimal WPA2-Enterprise (eduroam) connectivity verification for the
// T-Display-C5. The LCD is used only as a pass/fail indicator color:
//   blue  = connecting
//   green = associated + authenticated + got IP + data path verified
//   red   = association or EAP authentication failed
// All diagnostics go to the USB-Serial-JTAG console at 115200 baud.

// T-Display-C5 V1.1 LCD pins (see include/board_config.h)
#define LCD_RST_PIN 23
#define LCD_SCK_PIN 7
#define LCD_CS_PIN 26
#define LCD_DC_PIN 8
#define LCD_MOSI_PIN 9
#define LCD_BLK_PIN 25

#define LCD_SPI_CLOCK 40000000
#define LCD_WIDTH 170
#define LCD_HEIGHT 320

#define CONNECT_TIMEOUT_MS 45000UL   // EAP auth can be slow on busy networks
#define RETRY_INTERVAL_MS 15000UL
#define STATUS_INTERVAL_MS 5000UL

// RGB565 colors (byteswap applied in fill_color)
#define COLOR_CONNECTING 0x1F00 // blue
#define COLOR_OK 0x0700        // green
#define COLOR_FAIL 0x00F8      // red

esp_lcd_panel_handle_t panel_handle = nullptr;

int attempt_count = 0;
bool link_verified = false;    // DNS + TCP probes passed at least once
bool ever_connected = false;
unsigned long last_attempt_ms = 0;
unsigned long last_status_ms = 0;

const char *disconnect_reason(uint8_t reason)
{
    switch (reason) {
    case 1: return "UNSPECIFIED";
    case 2: return "AUTH_EXPIRE (EAP/802.1X failure or timeout)";
    case 3: return "AUTH_LEAVE";
    case 4: return "ASSOC_EXPIRE";
    case 8: return "ASSOC_NOT_AUTHED";
    case 15: return "4WAY_HANDSHAKE_TIMEOUT (wrong PSK)";
    case 200: return "BEACON_TIMEOUT (AP out of range)";
    case 201: return "NO_AP_FOUND (SSID not visible)";
    case 202: return "AUTH_FAIL (AP rejected auth)";
    case 203: return "ASSOC_FAIL (AP rejected association)";
    case 204: return "HANDSHAKE_TIMEOUT";
    case 205: return "CONNECTION_FAIL";
    default: return "see IEEE 802.11 / esp_wifi reason codes";
    }
}

void wifi_event(WiFiEvent_t event, WiFiEventInfo_t info)
{
    switch (event) {
    case ARDUINO_EVENT_WIFI_STA_START:
        Serial.println("[event] STA started");
        break;
    case ARDUINO_EVENT_WIFI_STA_CONNECTED:
        Serial.printf("[event] Associated with BSSID %s (802.11 done, EAP starting)\n",
                      WiFi.BSSIDstr().c_str());
        break;
    case ARDUINO_EVENT_WIFI_STA_DISCONNECTED: {
        uint8_t reason = info.wifi_sta_disconnected.reason;
        Serial.printf("[event] Disconnected, reason=%u: %s\n",
                      reason, disconnect_reason(reason));
        break;
    }
    case ARDUINO_EVENT_WIFI_STA_GOT_IP:
        Serial.printf("[event] Got IP %s GW %s mask %s DNS %s\n",
                      WiFi.localIP().toString().c_str(),
                      WiFi.gatewayIP().toString().c_str(),
                      WiFi.subnetMask().toString().c_str(),
                      WiFi.dnsIP().toString().c_str());
        break;
    case ARDUINO_EVENT_WIFI_STA_LOST_IP:
        Serial.println("[event] Lost IP");
        break;
    default:
        break;
    }
}

void lcd_init()
{
    spi_bus_config_t bus_config = {
        .mosi_io_num = LCD_MOSI_PIN,
        .miso_io_num = -1,
        .sclk_io_num = LCD_SCK_PIN,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
        .max_transfer_sz = LCD_WIDTH * 2,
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
    ESP_ERROR_CHECK(esp_lcd_new_panel_st7789(io_handle, &panel_config, &panel_handle));

    pinMode(LCD_RST_PIN, OUTPUT);
    digitalWrite(LCD_RST_PIN, HIGH);
    delay(25);
    digitalWrite(LCD_RST_PIN, LOW);
    delay(25);
    digitalWrite(LCD_RST_PIN, HIGH);
    delay(125);

    ESP_ERROR_CHECK(esp_lcd_panel_init(panel_handle));
    ESP_ERROR_CHECK(esp_lcd_panel_mirror(panel_handle, true, false));
    ESP_ERROR_CHECK(esp_lcd_panel_invert_color(panel_handle, true));
    ESP_ERROR_CHECK(esp_lcd_panel_set_gap(panel_handle, 35, 0));
    ESP_ERROR_CHECK(esp_lcd_panel_disp_on_off(panel_handle, true));

    pinMode(LCD_BLK_PIN, OUTPUT);
    digitalWrite(LCD_BLK_PIN, HIGH);
}

void fill_color(uint8_t r, uint8_t g, uint8_t b)
{
    static uint16_t line[LCD_WIDTH];
    uint16_t rgb = ((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3);
    uint16_t swapped = (rgb << 8) | (rgb >> 8); // SPI byte order
    for (int x = 0; x < LCD_WIDTH; ++x) line[x] = swapped;
    for (int y = 0; y < LCD_HEIGHT; ++y) {
        esp_lcd_panel_draw_bitmap(panel_handle, 0, y, LCD_WIDTH, y + 1, line);
    }
}

void show_connecting()
{
    fill_color(0, 64, 255);
}

void show_ok()
{
    fill_color(0, 200, 40);
}

void show_fail()
{
    fill_color(224, 16, 32);
}

void start_attempt()
{
    attempt_count++;
    last_attempt_ms = millis();
    link_verified = false;
    show_connecting();
    Serial.printf("\n=== Attempt %d: connecting to \"%s\" (method PEAP) ===\n",
                  attempt_count, EDUROAM_TEST_SSID);
    Serial.printf("identity=%s username=%s ca_cert=%s\n",
                  EDUROAM_TEST_EAP_IDENTITY, EDUROAM_TEST_EAP_USERNAME,
                  EDUROAM_TEST_EAP_CA_CERT ? "set" : "none (server not verified)");

    WiFi.enableSTA(true);
    WiFi.disconnect();
    WiFi.begin(EDUROAM_TEST_SSID, EDUROAM_TEST_EAP_METHOD,
               EDUROAM_TEST_EAP_IDENTITY, EDUROAM_TEST_EAP_USERNAME,
               EDUROAM_TEST_EAP_PASSWORD, EDUROAM_TEST_EAP_CA_CERT);
}

bool wait_for_ip()
{
    const unsigned long deadline = millis() + CONNECT_TIMEOUT_MS;
    while (millis() < deadline) {
        if (WiFi.status() == WL_CONNECTED) return true;
        delay(1000);
        Serial.printf("  waiting... %lus elapsed, status=%d\n",
                      (unsigned long)((millis() + CONNECT_TIMEOUT_MS - deadline) / 1000),
                      WiFi.status());
    }
    return WiFi.status() == WL_CONNECTED;
}

void verify_data_path()
{
    static const char *const dns_hosts[] = EDUROAM_TEST_DNS_HOSTS;
    IPAddress resolved;
    for (uint8_t i = 0; i < EDUROAM_TEST_DNS_HOST_COUNT; ++i) {
        const char *host = dns_hosts[i];
        if (WiFi.hostByName(host, resolved)) {
            Serial.printf("[DNS] %-28s -> %s OK\n", host, resolved.toString().c_str());
        } else {
            Serial.printf("[DNS] %-28s -> FAILED\n", host);
        }
    }

    if (WiFi.hostByName(EDUROAM_TEST_TCP_HOST, resolved)) {
        WiFiClient client;
        const unsigned long t0 = millis();
        Serial.printf("[TCP] connecting %s:%u ... ", EDUROAM_TEST_TCP_HOST,
                      EDUROAM_TEST_TCP_PORT);
        if (client.connect(resolved, EDUROAM_TEST_TCP_PORT, 8000)) {
            Serial.printf("OK in %lums\n", millis() - t0);
            client.stop();
            link_verified = true;
        } else {
            Serial.println("FAILED (connect timeout/refused)");
        }
    } else {
        Serial.println("[TCP] skipped: DNS failed");
    }

    if (link_verified) {
        Serial.println(">>> DATA PATH VERIFIED: eduroam link is fully usable <<<");
    } else {
        Serial.println(">>> WARNING: associated but no data path (portal/firewall?) <<<");
    }
}

void print_status()
{
    Serial.printf("[status] up=%lus rssi=%ddBm ch=%u ip=%s attempt=%d verified=%d\n",
                  millis() / 1000, WiFi.RSSI(), WiFi.channel(),
                  WiFi.localIP().toString().c_str(), attempt_count, link_verified);
}

void setup()
{
    Serial.begin(115200);
    delay(300);
    Serial.println("\n=== T-Display-C5 eduroam connectivity test ===");

    lcd_init();
    show_connecting();

    WiFi.onEvent(wifi_event);
    WiFi.setHostname(EDUROAM_TEST_HOSTNAME);
    WiFi.mode(WIFI_STA);
    WiFi.setSleep(false);
    WiFi.setAutoReconnect(true);

    start_attempt();
    if (wait_for_ip()) {
        ever_connected = true;
        show_ok();
        Serial.printf("CONNECTED: ip=%s rssi=%ddBm\n",
                      WiFi.localIP().toString().c_str(), WiFi.RSSI());
        verify_data_path();
    } else {
        show_fail();
        Serial.printf("FAILED: no IP after %lus, status=%d (see reason codes above)\n",
                      CONNECT_TIMEOUT_MS / 1000, WiFi.status());
    }
}

void loop()
{
    if (WiFi.status() == WL_CONNECTED) {
        if (!ever_connected) {
            ever_connected = true;
            show_ok();
            verify_data_path();
        }
        if (millis() - last_status_ms > STATUS_INTERVAL_MS) {
            last_status_ms = millis();
            print_status();
        }
    } else {
        if (ever_connected) {
            ever_connected = false;
            link_verified = false;
            show_connecting();
            Serial.println("[status] connection lost, waiting for reconnect/retry");
        }
        if (millis() - last_attempt_ms > RETRY_INTERVAL_MS) {
            start_attempt();
            if (wait_for_ip()) {
                ever_connected = true;
                show_ok();
                Serial.printf("RECONNECTED: ip=%s\n", WiFi.localIP().toString().c_str());
                verify_data_path();
            } else {
                show_fail();
            }
        }
    }
    delay(100);
}
