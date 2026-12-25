#include "status_led.h"

#include "driver/rmt_tx.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "guardian_state.h"
#include "settings.h"
#include "usb_monitor.h"

static const char *TAG = "status_led";
static rmt_channel_handle_t channel;
static rmt_encoder_handle_t encoder;
static uint32_t test_color;
static bool test_blink;
static int64_t test_until_ms;
static portMUX_TYPE test_mux = portMUX_INITIALIZER_UNLOCKED;

struct LedEncoder {
    rmt_encoder_t base;
    rmt_encoder_handle_t bytes;
    rmt_encoder_handle_t copy;
    int phase;
    rmt_symbol_word_t reset;
};

static size_t encode_led(rmt_encoder_t *base, rmt_channel_handle_t ch,
                         const void *data, size_t size,
                         rmt_encode_state_t *ret_state) {
    auto *led = reinterpret_cast<LedEncoder *>(base);
    rmt_encode_state_t state = RMT_ENCODING_RESET;
    size_t symbols = 0;
    if (led->phase == 0) {
        symbols += led->bytes->encode(led->bytes, ch, data, size, &state);
        if (state & RMT_ENCODING_COMPLETE) led->phase = 1;
        if (state & RMT_ENCODING_MEM_FULL) {
            *ret_state = RMT_ENCODING_MEM_FULL;
            return symbols;
        }
    }
    symbols += led->copy->encode(led->copy, ch, &led->reset, sizeof(led->reset), &state);
    if (state & RMT_ENCODING_COMPLETE) {
        led->phase = 0;
        *ret_state = RMT_ENCODING_COMPLETE;
    } else {
        *ret_state = RMT_ENCODING_MEM_FULL;
    }
    return symbols;
}

static esp_err_t reset_led_encoder(rmt_encoder_t *base) {
    auto *led = reinterpret_cast<LedEncoder *>(base);
    rmt_encoder_reset(led->bytes);
    rmt_encoder_reset(led->copy);
    led->phase = 0;
    return ESP_OK;
}

static esp_err_t delete_led_encoder(rmt_encoder_t *base) {
    auto *led = reinterpret_cast<LedEncoder *>(base);
    rmt_del_encoder(led->bytes);
    rmt_del_encoder(led->copy);
    delete led;
    return ESP_OK;
}

static esp_err_t make_encoder(rmt_encoder_handle_t *out) {
    auto *led = new LedEncoder{};
    led->base.encode = encode_led;
    led->base.reset = reset_led_encoder;
    led->base.del = delete_led_encoder;
    led->reset = {.duration0 = 1000, .level0 = 0, .duration1 = 1000, .level1 = 0};
    rmt_bytes_encoder_config_t bytes_cfg = {
        .bit0 = {.duration0 = 4, .level0 = 1, .duration1 = 9, .level1 = 0},
        .bit1 = {.duration0 = 8, .level0 = 1, .duration1 = 5, .level1 = 0},
        .flags = {.msb_first = 1},
    };
    ESP_ERROR_CHECK(rmt_new_bytes_encoder(&bytes_cfg, &led->bytes));
    rmt_copy_encoder_config_t copy_config = {};
    ESP_ERROR_CHECK(rmt_new_copy_encoder(&copy_config, &led->copy));
    *out = &led->base;
    return ESP_OK;
}

static uint32_t color_for(PowerCondition condition, const LedPalette &p) {
    switch (condition) {
        case PowerCondition::Starting: return p.starting;
        case PowerCondition::Online: return p.online;
        case PowerCondition::OnBattery: return p.on_battery;
        case PowerCondition::LowBattery: return p.low_battery;
        case PowerCondition::Fault: return p.fault;
        case PowerCondition::CommunicationLost: return 0x9900ff;
        case PowerCondition::Recovering: return 0x0000ff;
        case PowerCondition::Disconnected: return p.disconnected;
    }
    return 0;
}

static bool blink_for(PowerCondition condition, const LedPalette &p) {
    switch (condition) {
        case PowerCondition::Starting: return p.blink_starting;
        case PowerCondition::Online: return p.blink_online;
        case PowerCondition::OnBattery: return p.blink_on_battery;
        case PowerCondition::LowBattery: return p.blink_low_battery;
        case PowerCondition::Fault: return p.blink_fault;
        case PowerCondition::CommunicationLost:
        case PowerCondition::Recovering: return true;
        case PowerCondition::Disconnected: return p.blink_disconnected;
    }
    return false;
}

static void led_task(void *) {
    uint64_t previous_signature = UINT64_MAX;
    const int64_t boot_blue_until_ms = esp_timer_get_time() / 1000 + 5000;
    while (true) {
        LedPalette p = settings_led_palette();
        PowerCondition condition = guardian_state_get().condition;
        const int64_t now_ms = esp_timer_get_time() / 1000;
        portENTER_CRITICAL(&test_mux);
        const int64_t until_ms = test_until_ms;
        const uint32_t preview_color = test_color;
        const bool preview_blink = test_blink;
        portEXIT_CRITICAL(&test_mux);
        const bool testing = now_ms < until_ms;
        const bool showing_boot = now_ms < boot_blue_until_ms;
        uint32_t rgb = showing_boot ? 0x0000ff :
                       testing ? preview_color : color_for(condition, p);
        const bool blinking = showing_boot ? false :
                              testing ? preview_blink : blink_for(condition, p);
        if (blinking && !testing && condition==PowerCondition::Fault) {
            const auto phase=now_ms%1500;
            if (phase>=450 || (phase>=150 && phase<300)) rgb=0;
        } else if (blinking && ((now_ms / 500) % 2 != 0)) rgb = 0;
        if (usb_ota_active()) rgb=(now_ms/250)%2 ? 0 : 0x00ffff;
        uint64_t signature = (static_cast<uint64_t>(rgb) << 8) | p.brightness;
        if (signature != previous_signature) {
            uint8_t scale = p.brightness;
            uint8_t grb[3] = {
                static_cast<uint8_t>((((rgb >> 8) & 0xff) * scale) / 255),
                static_cast<uint8_t>((((rgb >> 16) & 0xff) * scale) / 255),
                static_cast<uint8_t>(((rgb & 0xff) * scale) / 255),
            };
            rmt_transmit_config_t cfg = {
                .loop_count = 0,
                .flags = {.eot_level = 0, .queue_nonblocking = 0},
            };
            if (rmt_transmit(channel, encoder, grb, sizeof(grb), &cfg)==ESP_OK &&
                rmt_tx_wait_all_done(channel, -1)==ESP_OK) previous_signature = signature;
        }
        vTaskDelay(pdMS_TO_TICKS(50));
    }
}

void status_led_test(uint32_t color, bool blink, uint32_t duration_ms) {
    portENTER_CRITICAL(&test_mux);
    test_color = color & 0xffffff;
    test_blink = blink;
    test_until_ms = esp_timer_get_time() / 1000 + duration_ms;
    portEXIT_CRITICAL(&test_mux);
}

void status_led_start() {
    rmt_tx_channel_config_t cfg = {
        .gpio_num = GPIO_NUM_48,
        .clk_src = RMT_CLK_SRC_DEFAULT,
        .resolution_hz = 10000000,
        .mem_block_symbols = 64,
        .trans_queue_depth = 4,
        .intr_priority = 0,
        .flags = {.invert_out = 0, .with_dma = 0, .io_loop_back = 0, .io_od_mode = 0},
    };
    ESP_ERROR_CHECK(rmt_new_tx_channel(&cfg, &channel));
    ESP_ERROR_CHECK(make_encoder(&encoder));
    ESP_ERROR_CHECK(rmt_enable(channel));
    xTaskCreate(led_task, "status_led", 3072, nullptr, 4, nullptr);
    ESP_LOGI(TAG, "WS2818 iniciado en GPIO48");
}
