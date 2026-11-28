#include <stdint.h>

#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

/* Classic ESP32 DevKit. GPIO0 is the BOOT button. GPIO1 is the serial TX
 * pin and idles high, so the gates use two free outputs instead. */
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

static const char *TAG = "ads1115";

static i2c_master_dev_handle_t s_dev;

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

/* Hold one gate high for 0.5 s and log AIN0-AIN1 for the whole pulse. */
static esp_err_t pulse_gate(gpio_num_t gate, const char *name)
{
    gates_off();
    ESP_LOGI(TAG, "%s gate GPIO%d on", name, gate);
    gpio_set_level(gate, 1);

    int64_t start_us = esp_timer_get_time();
    int64_t sum_uv = 0;
    int samples = 0;
    esp_err_t err = ESP_OK;

    while (esp_timer_get_time() - start_us < PULSE_US) {
        int32_t microvolts = 0;
        int16_t counts = 0;
        err = read_shunt_uv(&microvolts, &counts);
        if (err != ESP_OK) {
            break;
        }
        sum_uv += microvolts;
        samples++;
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
    if (samples == 0) {
        return ESP_ERR_TIMEOUT;
    }
    int32_t avg_uv = (int32_t)(sum_uv / samples);
    int32_t tenths = shunt_milliamps_tenths(avg_uv);
    ESP_LOGI(TAG, "%s average %ld.%ld mA (%ld uV) over %d samples", name,
             (long)(tenths / 10), (long)(tenths < 0 ? -(tenths % 10) : tenths % 10),
             (long)avg_uv, samples);
    return ESP_OK;
}

static esp_err_t run_load_sequence(void)
{
    esp_err_t err = pulse_gate(GATE_10_OHM_GPIO, "10 ohm");
    if (err != ESP_OK) {
        return err;
    }
    vTaskDelay(pdMS_TO_TICKS(PULSE_GAP_MS));
    return pulse_gate(GATE_0R5_OHM_GPIO, "0.5 ohm");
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
    while (1) {
        if (s_dev == NULL && open_ads1115(bus, &addr) != ESP_OK) {
            blink_times(3);
            vTaskDelay(pdMS_TO_TICKS(VIN_PERIOD_MS));
            continue;
        }

        if (button_pressed()) {
            if (run_load_sequence() != ESP_OK) {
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
