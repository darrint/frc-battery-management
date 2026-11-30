#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "lwip/sockets.h"
#include "nvs_flash.h"

#include "wifi_local.h"

/* Classic ESP32 DevKit. GPIO0 is the BOOT button. GPIO1 is the serial TX
 * pin and idles high, so the gates use two free outputs instead.
 * The ESP32 radio is 2.4 GHz only. WIFI_SSID must have a 2.4 GHz network. */
#define LED_GPIO GPIO_NUM_2
#define BUTTON_GPIO GPIO_NUM_0
#define GATE_10_OHM_GPIO GPIO_NUM_25
#define GATE_0R5_OHM_GPIO GPIO_NUM_26
#define I2C_SDA_GPIO GPIO_NUM_21
#define I2C_SCL_GPIO GPIO_NUM_22
#define I2C_FREQ_HZ 100000
#define I2C_TIMEOUT_MS 100

#define ADS1115_ADDR_MIN 0x48
#define ADS1115_ADDR_MAX 0x4B
#define ADS1115_REG_CONVERSION 0x00
#define ADS1115_REG_CONFIG 0x01

/*
 * Battery voltage, single-ended on AIN2 against GND:
 * Vin -- 100k -- AIN2 -- 10k -- GND. AIN3 is tied to GND and is not measured.
 * OS=1, MUX=110 (AIN2 to GND), PGA=010 (±2.048 V), MODE=1, DR=100, COMP_QUE=11.
 */
#define ADS1115_CFG_AIN2 0xE583
/*
 * Shunt voltage, AIN0 minus AIN1. PGA ±0.256 V is 7.8125 µV/count.
 * The shunt is a NOYITO 30 A / 75 mV part: 2.5 mΩ, so 1 count is 3.125 mA.
 * 30 A is 75 mV, inside this range. OS=1, MUX=000, PGA=101, MODE=1, DR=100, COMP_QUE=11.
 */
#define ADS1115_CFG_SHUNT 0x8B83
#define SHUNT_RATED_MV 75
#define SHUNT_RATED_MA 30000
#define ADS1115_OS_MASK 0x8000
#define ADS1115_FULL_SCALE_COUNT 32000
#define DIVIDER_TOP_OHMS 100000
#define DIVIDER_BOT_OHMS 10000
/* 62.5 µV per count at the ±2.048 V range, in tenths of a microvolt. */
#define PIN_TENTH_UV_PER_COUNT 625
/* 7.8125 µV per count at the ±0.256 V range. */
#define SHUNT_UV_NUM 125
#define SHUNT_UV_DEN 16

#define BLINK_ON_MS 80
#define BLINK_GAP_MS 120
#define POLL_MS 10
#define BUTTON_HOLD_MS 30
#define VIN_PERIOD_MS 1000
#define PULSE_US 500000
#define PULSE_GAP_MS 200
#define MAX_SAMPLES 96
#define TEST_ID_LEN 40
#define WIFI_CONNECTED_BIT BIT0

#define REQUEST_SUBJECT "battery.test.request"
#define RESULT_SUBJECT "battery.test.result"

static const char *TAG = "ads1115";

typedef struct {
    int32_t t_ms;
    int32_t uv;
} shunt_sample_t;

static i2c_master_dev_handle_t s_dev;
static EventGroupHandle_t s_wifi_events;
static QueueHandle_t s_tests;
static SemaphoreHandle_t s_tx_lock;
static int s_nats_fd = -1;
static shunt_sample_t s_samples_10[MAX_SAMPLES];
static shunt_sample_t s_samples_05[MAX_SAMPLES];
static char s_json[8192];

static void blink_times(int count)
{
    for (int i = 0; i < count; i++) {
        gpio_set_level(LED_GPIO, 1);
        vTaskDelay(pdMS_TO_TICKS(BLINK_ON_MS));
        gpio_set_level(LED_GPIO, 0);
        if (i + 1 < count) {
            vTaskDelay(pdMS_TO_TICKS(BLINK_GAP_MS));
        }
    }
}

static void gates_off(void)
{
    gpio_set_level(GATE_10_OHM_GPIO, 0);
    gpio_set_level(GATE_0R5_OHM_GPIO, 0);
}

static esp_err_t write_reg(uint8_t reg, uint16_t value)
{
    uint8_t buf[3] = {reg, (uint8_t)(value >> 8), (uint8_t)value};
    return i2c_master_transmit(s_dev, buf, sizeof(buf), I2C_TIMEOUT_MS);
}

static esp_err_t read_reg(uint8_t reg, uint16_t *value)
{
    uint8_t data[2] = {0};
    esp_err_t err = i2c_master_transmit_receive(s_dev, &reg, 1, data, sizeof(data), I2C_TIMEOUT_MS);
    if (err == ESP_OK) {
        *value = ((uint16_t)data[0] << 8) | data[1];
    }
    return err;
}

static esp_err_t open_ads1115(i2c_master_bus_handle_t bus, uint8_t *addr_out)
{
    for (uint8_t addr = ADS1115_ADDR_MIN; addr <= ADS1115_ADDR_MAX; addr++) {
        esp_err_t err = i2c_master_probe(bus, addr, I2C_TIMEOUT_MS);
        if (err == ESP_ERR_NOT_FOUND) {
            continue;
        }
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "0x%02X: %s", addr, esp_err_to_name(err));
            continue;
        }

        i2c_device_config_t dev_cfg = {
            .dev_addr_length = I2C_ADDR_BIT_LEN_7,
            .device_address = addr,
            .scl_speed_hz = I2C_FREQ_HZ,
        };
        err = i2c_master_bus_add_device(bus, &dev_cfg, &s_dev);
        if (err != ESP_OK) {
            return err;
        }

        uint16_t config = 0;
        err = read_reg(ADS1115_REG_CONFIG, &config);
        if (err != ESP_OK) {
            i2c_master_bus_rm_device(s_dev);
            s_dev = NULL;
            return err;
        }

        *addr_out = addr;
        ESP_LOGI(TAG, "ADS1115 at 0x%02X, config=0x%04X", addr, config);
        return ESP_OK;
    }

    ESP_LOGW(TAG, "no ADS1115 answered on 0x48-0x4B");
    return ESP_ERR_NOT_FOUND;
}

/* Block until the single-shot conversion finishes. OS reads 0 while busy. */
static esp_err_t wait_for_conversion(void)
{
    bool saw_busy = false;
    for (int i = 0; i < 20; i++) {
        uint16_t config = 0;
        esp_err_t err = read_reg(ADS1115_REG_CONFIG, &config);
        if (err != ESP_OK) {
            return err;
        }
        bool busy = (config & ADS1115_OS_MASK) == 0;
        if (busy) {
            saw_busy = true;
        } else if (saw_busy) {
            return ESP_OK;
        }
        vTaskDelay(pdMS_TO_TICKS(1));
    }
    return ESP_ERR_TIMEOUT;
}

/* Round counts * numerator / denominator to the nearest integer. */
static int32_t scale_counts(int16_t counts, int64_t numerator, int64_t denominator)
{
    int64_t scaled = (int64_t)counts * numerator;
    if (scaled >= 0) {
        scaled += denominator / 2;
    } else {
        scaled -= denominator / 2;
    }
    return (int32_t)(scaled / denominator);
}

static esp_err_t read_conversion(uint16_t config, int16_t *counts)
{
    esp_err_t err = write_reg(ADS1115_REG_CONFIG, config);
    if (err != ESP_OK) {
        return err;
    }
    err = wait_for_conversion();
    if (err != ESP_OK) {
        return err;
    }

    uint16_t raw = 0;
    err = read_reg(ADS1115_REG_CONVERSION, &raw);
    if (err == ESP_OK) {
        *counts = (int16_t)raw;
    }
    return err;
}

static esp_err_t read_divider_mv(int32_t *vin_mv, int32_t *pin_mv, int16_t *counts)
{
    esp_err_t err = read_conversion(ADS1115_CFG_AIN2, counts);
    if (err != ESP_OK) {
        return err;
    }

    *pin_mv = scale_counts(*counts, PIN_TENTH_UV_PER_COUNT, 10000);
    *vin_mv = scale_counts(*counts,
                           PIN_TENTH_UV_PER_COUNT * (DIVIDER_TOP_OHMS + DIVIDER_BOT_OHMS),
                           10000 * DIVIDER_BOT_OHMS);
    return ESP_OK;
}

static esp_err_t read_shunt_uv(int32_t *microvolts, int16_t *counts)
{
    esp_err_t err = read_conversion(ADS1115_CFG_SHUNT, counts);
    if (err != ESP_OK) {
        return err;
    }
    *microvolts = scale_counts(*counts, SHUNT_UV_NUM, SHUNT_UV_DEN);
    return ESP_OK;
}

/* 75 mV at 30 A. Result is milliamps in tenths, so 824 means 82.4 mA. */
static int32_t shunt_milliamps_tenths(int32_t microvolts)
{
    return scale_counts(1, (int64_t)microvolts * SHUNT_RATED_MA, (int64_t)SHUNT_RATED_MV * 100);
}

static int32_t tenths_to_ma(int32_t tenths)
{
    if (tenths >= 0) {
        return (tenths + 5) / 10;
    }
    return -(((-tenths) + 5) / 10);
}

/* True after a fresh press. A button held from boot does not count. */
static bool button_pressed(void)
{
    static bool armed = false;
    static int held_ms = 0;

    if (gpio_get_level(BUTTON_GPIO) != 0) {
        held_ms = 0;
        armed = true;
        return false;
    }
    if (!armed) {
        return false;
    }
    held_ms += POLL_MS;
    if (held_ms < BUTTON_HOLD_MS) {
        return false;
    }
    armed = false;
    held_ms = 0;
    return true;
}

static void drop_ads1115(void)
{
    if (s_dev != NULL) {
        i2c_master_bus_rm_device(s_dev);
        s_dev = NULL;
    }
}

/* Hold one gate high for 0.5 s and record AIN0-AIN1 for the whole pulse. */
static esp_err_t pulse_gate(gpio_num_t gate, const char *name, shunt_sample_t *samples, int *count_out,
                            int32_t *avg_ma)
{
    gates_off();
    *count_out = 0;
    *avg_ma = 0;
    ESP_LOGI(TAG, "%s gate GPIO%d on", name, gate);
    gpio_set_level(gate, 1);

    int64_t start_us = esp_timer_get_time();
    int64_t sum_uv = 0;
    int samples_seen = 0;
    esp_err_t err = ESP_OK;

    while (esp_timer_get_time() - start_us < PULSE_US) {
        int32_t microvolts = 0;
        int16_t counts = 0;
        err = read_shunt_uv(&microvolts, &counts);
        if (err != ESP_OK) {
            break;
        }
        int32_t t_ms = (int32_t)((esp_timer_get_time() - start_us) / 1000);
        if (*count_out < MAX_SAMPLES) {
            samples[*count_out].t_ms = t_ms;
            samples[*count_out].uv = microvolts;
            (*count_out)++;
        }
        sum_uv += microvolts;
        samples_seen++;
        int32_t tenths = shunt_milliamps_tenths(microvolts);
        ESP_LOGI(TAG, "%s shunt %ld.%ld mA (%ld uV, %d counts)", name,
                 (long)(tenths / 10), (long)(tenths < 0 ? -(tenths % 10) : tenths % 10),
                 (long)microvolts, counts);
        if (counts > ADS1115_FULL_SCALE_COUNT || counts < -ADS1115_FULL_SCALE_COUNT) {
            ESP_LOGW(TAG, "%s shunt is at the ±256 mV limit", name);
        }
    }

    gates_off();
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "%s shunt read failed: %s", name, esp_err_to_name(err));
        return err;
    }
    if (samples_seen == 0) {
        return ESP_ERR_TIMEOUT;
    }
    int32_t avg_uv = (int32_t)(sum_uv / samples_seen);
    int32_t tenths = shunt_milliamps_tenths(avg_uv);
    *avg_ma = tenths_to_ma(tenths);
    ESP_LOGI(TAG, "%s average %ld.%ld mA (%ld uV) over %d samples", name,
             (long)(tenths / 10), (long)(tenths < 0 ? -(tenths % 10) : tenths % 10),
             (long)avg_uv, samples_seen);
    return ESP_OK;
}

static esp_err_t run_load_sequence(int *n10, int32_t *ma10, int *n05, int32_t *ma05)
{
    esp_err_t err = pulse_gate(GATE_10_OHM_GPIO, "10 ohm", s_samples_10, n10, ma10);
    if (err != ESP_OK) {
        return err;
    }
    vTaskDelay(pdMS_TO_TICKS(PULSE_GAP_MS));
    return pulse_gate(GATE_0R5_OHM_GPIO, "0.5 ohm", s_samples_05, n05, ma05);
}

static bool append_fmt(int *used, const char *fmt, ...)
{
    va_list args;
    va_start(args, fmt);
    int wrote = vsnprintf(s_json + *used, sizeof(s_json) - (size_t)*used, fmt, args);
    va_end(args);
    if (wrote < 0 || *used + wrote >= (int)sizeof(s_json)) {
        return false;
    }
    *used += wrote;
    return true;
}

static bool append_samples(int *used, const shunt_sample_t *samples, int count)
{
    if (!append_fmt(used, "[")) {
        return false;
    }
    for (int i = 0; i < count; i++) {
        if (!append_fmt(used, "%s{\"t_ms\":%ld,\"uv\":%ld}", i == 0 ? "" : ",",
                        (long)samples[i].t_ms, (long)samples[i].uv)) {
            return false;
        }
    }
    return append_fmt(used, "]");
}

static bool send_all(const char *data, int len)
{
    if (s_nats_fd < 0) {
        return false;
    }
    if (xSemaphoreTake(s_tx_lock, pdMS_TO_TICKS(2000)) != pdTRUE) {
        return false;
    }
    int sent = 0;
    bool ok = true;
    while (sent < len) {
        int n = send(s_nats_fd, data + sent, (size_t)(len - sent), 0);
        if (n <= 0) {
            ok = false;
            break;
        }
        sent += n;
    }
    xSemaphoreGive(s_tx_lock);
    return ok;
}

static void publish_result(const char *test_id, bool failed, bool have_vin, int32_t vin_mv, int n10,
                           int32_t ma10, int n05, int32_t ma05)
{
    int used = 0;
    bool fit = append_fmt(&used, "{\"test_id\":\"%s\"", test_id);
    if (have_vin) {
        fit = fit && append_fmt(&used, ",\"open_circuit_mv\":%ld", (long)vin_mv);
    }
    if (n10 > 0) {
        fit = fit && append_fmt(&used, ",\"load_10_ohm_ma\":%ld", (long)ma10);
    }
    if (n05 > 0) {
        fit = fit && append_fmt(&used, ",\"load_05_ohm_ma\":%ld", (long)ma05);
    }
    if (failed) {
        fit = fit && append_fmt(&used, ",\"ok\":false");
    }
    fit = fit && append_fmt(&used, ",\"load_10_ohm\":");
    fit = fit && append_samples(&used, s_samples_10, n10);
    fit = fit && append_fmt(&used, ",\"load_05_ohm\":");
    fit = fit && append_samples(&used, s_samples_05, n05);
    fit = fit && append_fmt(&used, "}");
    if (!fit) {
        ESP_LOGE(TAG, "result for %s did not fit", test_id);
        return;
    }

    char header[64];
    int header_len = snprintf(header, sizeof(header), "PUB %s %d\r\n", RESULT_SUBJECT, used);
    if (header_len < 0 || !send_all(header, header_len) || !send_all(s_json, used) || !send_all("\r\n", 2)) {
        ESP_LOGW(TAG, "NATS publish failed for %s", test_id);
        return;
    }
    ESP_LOGI(TAG, "published %s (%d bytes, %d and %d samples)", test_id, used, n10, n05);
}

static void run_and_publish(const char *test_id)
{
    gates_off();
    int32_t vin_mv = 0;
    int32_t pin_mv = 0;
    int16_t counts = 0;
    bool have_vin = read_divider_mv(&vin_mv, &pin_mv, &counts) == ESP_OK;
    if (have_vin) {
        ESP_LOGI(TAG, "Vin %ld mV (AIN2 %ld mV, %d counts)", (long)vin_mv, (long)pin_mv, counts);
    }

    int n10 = 0;
    int n05 = 0;
    int32_t ma10 = 0;
    int32_t ma05 = 0;
    esp_err_t err = have_vin ? run_load_sequence(&n10, &ma10, &n05, &ma05) : ESP_FAIL;
    gates_off();
    if (err != ESP_OK) {
        drop_ads1115();
        blink_times(3);
    }
    publish_result(test_id, err != ESP_OK, have_vin, vin_mv, n10, ma10, n05, ma05);
}

static void queue_test_id(const char *payload, int len)
{
    char copy[256];
    int n = len < (int)sizeof(copy) - 1 ? len : (int)sizeof(copy) - 1;
    memcpy(copy, payload, (size_t)n);
    copy[n] = '\0';

    char *key = strstr(copy, "\"test_id\"");
    if (key == NULL) {
        ESP_LOGW(TAG, "request has no test_id");
        return;
    }
    char *quote = strchr(key + 9, '"');
    if (quote == NULL) {
        return;
    }
    quote++;
    char *end = strchr(quote, '"');
    if (end == NULL || end - quote <= 0 || end - quote >= TEST_ID_LEN) {
        return;
    }

    char test_id[TEST_ID_LEN] = {0};
    memcpy(test_id, quote, (size_t)(end - quote));
    if (xQueueSend(s_tests, test_id, 0) != pdTRUE) {
        ESP_LOGW(TAG, "ignored %s because a test is already waiting", test_id);
        return;
    }
    ESP_LOGI(TAG, "queued test %s", test_id);
}

static int last_number(const char *line)
{
    int value = -1;
    for (const char *p = line; *p != '\0'; p++) {
        if (*p >= '0' && *p <= '9') {
            value = 0;
            while (*p >= '0' && *p <= '9') {
                value = value * 10 + (*p - '0');
                p++;
            }
            p--;
        }
    }
    return value;
}

static bool nats_open(void)
{
    struct sockaddr_in dest = {
        .sin_family = AF_INET,
        .sin_port = htons(NATS_PORT),
    };
    if (inet_pton(AF_INET, NATS_HOST, &dest.sin_addr) != 1) {
        return false;
    }
    int fd = socket(AF_INET, SOCK_STREAM, IPPROTO_IP);
    if (fd < 0) {
        return false;
    }
    if (connect(fd, (struct sockaddr *)&dest, sizeof(dest)) != 0) {
        close(fd);
        return false;
    }
    struct timeval wait = {.tv_sec = 2, .tv_usec = 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &wait, sizeof(wait));
    s_nats_fd = fd;
    ESP_LOGI(TAG, "NATS connected %s:%d", NATS_HOST, NATS_PORT);
    return true;
}

static void nats_task(void *arg)
{
    (void)arg;
    char rx[2048];
    int rx_len = 0;
    xEventGroupWaitBits(s_wifi_events, WIFI_CONNECTED_BIT, pdFALSE, pdTRUE, portMAX_DELAY);

    while (1) {
        if (!nats_open()) {
            ESP_LOGW(TAG, "NATS connect failed, retrying");
            vTaskDelay(pdMS_TO_TICKS(2000));
            continue;
        }
        bool greeted = false;
        bool dead = false;
        rx_len = 0;
        while (!dead) {
            char *newline = memchr(rx, '\n', (size_t)rx_len);
            if (newline == NULL) {
                if (rx_len >= (int)sizeof(rx)) {
                    dead = true;
                    break;
                }
                int n = recv(s_nats_fd, rx + rx_len, sizeof(rx) - (size_t)rx_len, 0);
                if (n == 0) {
                    dead = true;
                } else if (n < 0) {
                    if (errno != EAGAIN && errno != EWOULDBLOCK) {
                        dead = true;
                    }
                } else {
                    rx_len += n;
                }
                continue;
            }

            int line_len = (int)(newline - rx);
            char line[192];
            int copy_len = line_len < (int)sizeof(line) - 1 ? line_len : (int)sizeof(line) - 1;
            memcpy(line, rx, (size_t)copy_len);
            line[copy_len] = '\0';
            if (copy_len > 0 && line[copy_len - 1] == '\r') {
                line[copy_len - 1] = '\0';
            }
            int header = line_len + 1;
            memmove(rx, rx + header, (size_t)(rx_len - header));
            rx_len -= header;

            if (!greeted && strncmp(line, "INFO", 4) == 0) {
                const char *hello =
                    "CONNECT {\"verbose\":false,\"pedantic\":false,\"tls_required\":false,"
                    "\"protocol\":1,\"name\":\"battery-tester\"}\r\n"
                    "SUB " REQUEST_SUBJECT " 1\r\n"
                    "PING\r\n";
                if (!send_all(hello, (int)strlen(hello))) {
                    dead = true;
                }
                greeted = true;
            } else if (strcmp(line, "PING") == 0) {
                if (!send_all("PONG\r\n", 6)) {
                    dead = true;
                }
            } else if (strncmp(line, "MSG ", 4) == 0) {
                int size = last_number(line);
                if (size < 0 || size > 1024) {
                    dead = true;
                    break;
                }
                while (rx_len < size + 2 && !dead) {
                    int n = recv(s_nats_fd, rx + rx_len, sizeof(rx) - (size_t)rx_len, 0);
                    if (n <= 0) {
                        dead = true;
                    } else {
                        rx_len += n;
                    }
                }
                if (!dead) {
                    queue_test_id(rx, size);
                    int used = size + 2;
                    memmove(rx, rx + used, (size_t)(rx_len - used));
                    rx_len -= used;
                }
            }
        }
        ESP_LOGW(TAG, "NATS connection closed");
        close(s_nats_fd);
        s_nats_fd = -1;
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}

static void wifi_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        esp_wifi_connect();
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        ESP_LOGW(TAG, "wifi disconnected, retrying");
        xEventGroupClearBits(s_wifi_events, WIFI_CONNECTED_BIT);
        esp_wifi_connect();
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *event = data;
        ESP_LOGI(TAG, "wifi " IPSTR, IP2STR(&event->ip_info.ip));
        xEventGroupSetBits(s_wifi_events, WIFI_CONNECTED_BIT);
    }
}

static void wifi_start(void)
{
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_sta();

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));
    s_wifi_events = xEventGroupCreate();
    ESP_ERROR_CHECK(esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID, wifi_event, NULL, NULL));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP, wifi_event, NULL, NULL));

    wifi_config_t wifi = {0};
    strncpy((char *)wifi.sta.ssid, WIFI_SSID, sizeof(wifi.sta.ssid) - 1);
    strncpy((char *)wifi.sta.password, WIFI_PASS, sizeof(wifi.sta.password) - 1);
    wifi.sta.threshold.authmode = WIFI_AUTH_WPA2_PSK;
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifi));
    ESP_ERROR_CHECK(esp_wifi_start());
}

static void configure_pins(void)
{
    gpio_config_t outputs = {
        .pin_bit_mask = (1ULL << LED_GPIO) | (1ULL << GATE_10_OHM_GPIO) | (1ULL << GATE_0R5_OHM_GPIO),
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_ENABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    ESP_ERROR_CHECK(gpio_config(&outputs));
    gates_off();
    gpio_set_level(LED_GPIO, 0);

    gpio_config_t button = {
        .pin_bit_mask = 1ULL << BUTTON_GPIO,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    ESP_ERROR_CHECK(gpio_config(&button));
}

void app_main(void)
{
    configure_pins();
    s_tests = xQueueCreate(1, TEST_ID_LEN);
    s_tx_lock = xSemaphoreCreateMutex();
    wifi_start();
    xTaskCreate(nats_task, "nats", 8192, NULL, 4, NULL);

    i2c_master_bus_config_t bus_cfg = {
        .i2c_port = I2C_NUM_0,
        .sda_io_num = I2C_SDA_GPIO,
        .scl_io_num = I2C_SCL_GPIO,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = true,
    };
    i2c_master_bus_handle_t bus = NULL;
    ESP_ERROR_CHECK(i2c_new_master_bus(&bus_cfg, &bus));
    ESP_LOGI(TAG, "I2C SDA GPIO%d SCL GPIO%d, button GPIO%d", I2C_SDA_GPIO, I2C_SCL_GPIO, BUTTON_GPIO);
    ESP_LOGI(TAG, "gates: GPIO%d is 10 ohm, GPIO%d is 0.5 ohm", GATE_10_OHM_GPIO, GATE_0R5_OHM_GPIO);

    uint8_t addr = 0;
    int idle_ms = VIN_PERIOD_MS;
    char test_id[TEST_ID_LEN];
    while (1) {
        if (s_dev == NULL && open_ads1115(bus, &addr) != ESP_OK) {
            blink_times(3);
            vTaskDelay(pdMS_TO_TICKS(VIN_PERIOD_MS));
            continue;
        }

        if (xQueueReceive(s_tests, test_id, 0) == pdTRUE) {
            run_and_publish(test_id);
            idle_ms = VIN_PERIOD_MS;
            continue;
        }

        if (button_pressed()) {
            int n10 = 0;
            int n05 = 0;
            int32_t ma10 = 0;
            int32_t ma05 = 0;
            if (run_load_sequence(&n10, &ma10, &n05, &ma05) != ESP_OK) {
                gates_off();
                drop_ads1115();
                blink_times(3);
            }
            idle_ms = VIN_PERIOD_MS;
            continue;
        }

        if (idle_ms >= VIN_PERIOD_MS) {
            int32_t vin_mv = 0;
            int32_t pin_mv = 0;
            int16_t counts = 0;
            if (read_divider_mv(&vin_mv, &pin_mv, &counts) != ESP_OK) {
                drop_ads1115();
                blink_times(3);
            } else {
                ESP_LOGI(TAG, "Vin %ld mV (AIN2 %ld mV, %d counts)", (long)vin_mv, (long)pin_mv, counts);
            }
            idle_ms = 0;
        }

        vTaskDelay(pdMS_TO_TICKS(POLL_MS));
        idle_ms += POLL_MS;
    }
}
