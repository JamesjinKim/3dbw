/**
 * @file main.c
 * @brief IIS3DWB Vibration Sensor Application for ESP32-S3
 *
 * This application reads vibration data from the IIS3DWB sensor
 * and monitors acceleration values with WiFi connectivity.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "driver/gpio.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_system.h"
#include "led_strip.h"
#include "wifi_manager.h"
#include "config_manager.h"
#include "serial_protocol.h"
#include "sensor_streamer.h"
#include "stream_link.h"
#include "ota_update.h"
#include "softap_web.h"
#include "iis3dwb.h"
#include "sdkconfig.h"

static const char *TAG = "MAIN";
static const char *TAG_WIFI = "WIFI_APP";
static const char *TAG_SENSOR = "IIS3DWB";

// IIS3DWB sensor handle
static iis3dwb_handle_t iis3dwb_handle;
static bool iis3dwb_initialized = false;

// ============================================================================
// 상태 LED (멀리서 육안 확인용)
// ----------------------------------------------------------------------------
// 하드웨어는 Kconfig(Status LED Configuration)로 선택:
//   · 기본  : 3핀 RGB LED GPIO 직결 (고객 센서 모듈, UV1 과 동일: R=8 G=3 B=46)
//             LOW 에서 켜짐(공통 애노드). GPIO46 은 리셋 시 풀다운이라 부팅 직후 파랑.
//   · WS2812: DevKitC 계열 RGB LED (GPIO48), led_strip 구동
//
// 상태 정의 — SHT 공통 LED 규약 (게이트웨이 설계 new-sht/SSD.md 3.7, 2026-11-09)
//   초록이면 정상, 빨강이 빠르면 센서, 느리면 네트워크. 색을 못 가려도 리듬으로 구분된다.
//   대기 BOOT      : 전원 ON, 아직 판정 전 (부팅·초기화·WiFi 연결 시도) → 파랑 0.5초 깜빡임
//   연결 중         : 정상이던 네트워크가 끊긴 뒤 10초 동안           → 파랑 0.5초 깜빡임
//   센서 이상       : 센서 초기화 실패, 읽기 오류 반복, 패킷 조립 3초 정지 → 빨강 0.25초 빠른 깜빡임
//   네트워크 이상   : WiFi 실패/끊김, 전송 오류, 전송 3초 정지 (조립은 되는데 못 보냄)
//                     → 빨강 1초 느린 깜빡임 (측정은 계속)
//   대기 IDLE      : 서버 모드 — WiFi·센서 정상, 수집기 구독을 기다리는 중 → 초록 2초마다 짧게 한 번
//   정상 OK        : 센서 정상 + 전송 정상                          → 초록 숨쉬기(2.5초 주기 페이드)
// 이전 규칙(이상 = 노랑 빠른 깜빡임 하나)과 달리 센서와 네트워크를 나눴다. WiFi 가 끊기면 전송이 멈춰
// "데이터 정지"로 보였는데, 이제 조립(packets_built)과 전송(packets_sent)을 따로 봐서 네트워크 이상으로 표시한다.
// ============================================================================
typedef enum { LED_STATE_BOOT = 0, LED_STATE_OK, LED_STATE_SENSOR_FAULT, LED_STATE_IDLE, LED_STATE_NET_FAULT,
               LED_STATE_CONNECTING, LED_STATE_OTA, LED_STATE_IDENTIFY } led_state_t;
// 2.1.0~: 센서 찾기(센서 웹·대시보드) → 흰색 깜빡임 30초 · SoftAP 켜짐 → 지금 상태에 1초마다 짧은 하늘색 한 번
static volatile TickType_t s_identify_until = 0;
static void led_identify(uint32_t seconds)
{
    s_identify_until = xTaskGetTickCount() + pdMS_TO_TICKS(seconds * 1000);
    ESP_LOGW("MAIN", "LED 로 센서 찾기 %lu초 (흰색 깜빡임)", (unsigned long)seconds);
}
// 2.0.0~: 펌웨어 업데이트 중 → 보라 빠른 깜빡임 (가장 높은 우선순위, 측정이 멈춘 이유를 보여 준다)

#define LED_BRIGHT        120   // WS2812 밝기 (0~255)
#define LED_DATA_STALE_MS 3000  // 이 시간 동안 새 데이터가 없으면 "정지"로 판정
#define LED_NET_GRACE_MS  10000 // 정상이던 네트워크가 끊긴 뒤 이 시간까지는 "연결 중"(파랑)

static bool s_led_ready = false;
static volatile led_state_t s_led_state = LED_STATE_BOOT;
static volatile bool     s_sensor_init_failed = false;
static volatile TickType_t s_last_data_tick = 0;
static volatile uint32_t s_sensor_err_streak = 0;
static volatile bool     s_led_monitor_started = false;   // true 가 되면 OK/FAULT 판정 시작
static volatile TickType_t s_monitor_start_tick = 0;      // 감시 시작 시각 (데이터 유예 계산용)
static volatile bool     s_streaming_mode = false;   // main loop 가 실행 중에 켤 수 있다 (WiFi 늦은 연결)
// USB 직결(시리얼) 모드에서는 WiFi를 의도적으로 띄우지 않는다. 이때 WiFi 미연결을
// "이상"으로 판정하면 정상 스트리밍 중에도 LED가 계속 빨강이 되어 고장으로 오인된다.
// 이 플래그가 true 면 건강 판정에서 WiFi 항목을 아예 제외한다.
static bool              s_serial_mode = false;
// 서버 모드: 수집기가 구독하기 전에는 패킷을 보내지 않는 것이 정상이다 (데이터 정지로 보지 않는다)
static bool              s_server_mode = false;
// 스트리밍 조건(센서·설정)은 갖췄지만 WiFi 가 아직 연결되지 않아 시작을 미뤄 둔 상태.
// 이때는 측정 태스크가 돌지 않으므로 '데이터 없음' 을 센서 이상으로 보지 않는다 (LED 는 네트워크 이상).
static volatile bool     s_stream_pending = false;
static char              s_wifi_ssid[33] = "";      // 설정 중지 안내에 쓰는 접속 대상 이름

#if CONFIG_STATUS_LED_WS2812
// ---------------- WS2812 (DevKit) ----------------
static led_strip_handle_t s_led_strip = NULL;
static void led_rgb(uint8_t r, uint8_t g, uint8_t b)
{
    if (!s_led_ready) return;
    // WS2812 는 매우 밝으므로 LED_BRIGHT 로 스케일
    led_strip_set_pixel(s_led_strip, 0, r * LED_BRIGHT / 255, g * LED_BRIGHT / 255, b * LED_BRIGHT / 255);
    led_strip_refresh(s_led_strip);
}
static bool led_hw_init(void)
{
    led_strip_config_t sc = { .strip_gpio_num = CONFIG_STATUS_LED_GPIO, .max_leds = 1 };
    led_strip_rmt_config_t rc = { .resolution_hz = 10 * 1000 * 1000 };
    if (led_strip_new_rmt_device(&sc, &rc, &s_led_strip) != ESP_OK) return false;
    s_led_ready = true;
    ESP_LOGI(TAG, "상태 LED: WS2812 (GPIO%d)", CONFIG_STATUS_LED_GPIO);
    return true;
}
#else
// ---------------- 3핀 RGB LED, GPIO 직결 + LEDC PWM (고객 모듈 · UV1 과 동일 핀) ----------------
// R=GPIO8, G=GPIO3, B=GPIO46 (기본). CONFIG_STATUS_LED_ACTIVE_LOW=y 면 LOW 가 켜짐.
// LEDC 로 밝기를 조절해 "숨쉬기(breathing)" 같은 부드러운 표현이 가능하다.
#include "driver/ledc.h"
#define LED_R CONFIG_STATUS_LED_RED_GPIO
#define LED_G CONFIG_STATUS_LED_GREEN_GPIO
#define LED_B CONFIG_STATUS_LED_BLUE_GPIO
#define LED_PWM_RES   LEDC_TIMER_10_BIT
// 100% duty 는 2^10 = 1024 다. 1023 으로 두면 active-low 에서 "꺼짐"이 매 주기 1틱씩
// LOW 가 되어 세 색이 모두 희미하게 빛난다 (암실 현장에서 발견, 2026-10-06).
#define LED_PWM_MAX   (1u << 10)
static const ledc_channel_t s_led_ch[3] = { LEDC_CHANNEL_0, LEDC_CHANNEL_1, LEDC_CHANNEL_2 };

/** 0~255 밝기 → LEDC duty (극성 반영) */
static uint32_t led_duty(uint8_t level)
{
    uint32_t d = ((uint32_t)level * LED_PWM_MAX) / 255;
#if CONFIG_STATUS_LED_ACTIVE_LOW
    return LED_PWM_MAX - d;
#else
    return d;
#endif
}
static void led_rgb(uint8_t r, uint8_t g, uint8_t b)
{
    if (!s_led_ready) return;
    const uint8_t v[3] = { r, g, b };
    for (int i = 0; i < 3; i++) {
        ledc_set_duty(LEDC_LOW_SPEED_MODE, s_led_ch[i], led_duty(v[i]));
        ledc_update_duty(LEDC_LOW_SPEED_MODE, s_led_ch[i]);
    }
}
static bool led_hw_init(void)
{
    ledc_timer_config_t tc = {
        .speed_mode = LEDC_LOW_SPEED_MODE, .timer_num = LEDC_TIMER_0,
        .duty_resolution = LED_PWM_RES, .freq_hz = 5000, .clk_cfg = LEDC_AUTO_CLK,
    };
    if (ledc_timer_config(&tc) != ESP_OK) return false;
    const int pins[3] = { LED_R, LED_G, LED_B };
    for (int i = 0; i < 3; i++) {
        gpio_reset_pin(pins[i]);
        ledc_channel_config_t cc = {
            .gpio_num = pins[i], .speed_mode = LEDC_LOW_SPEED_MODE,
            .channel = s_led_ch[i], .timer_sel = LEDC_TIMER_0,
            .duty = led_duty(0), .hpoint = 0,
        };
        if (ledc_channel_config(&cc) != ESP_OK) return false;
    }
    s_led_ready = true;
    led_rgb(0, 0, 0);
    ESP_LOGI(TAG, "상태 LED: 3핀 RGB(PWM)  R=GPIO%d G=GPIO%d B=GPIO%d (%s 에서 켜짐)",
             LED_R, LED_G, LED_B, CONFIG_STATUS_LED_ACTIVE_LOW ? "LOW" : "HIGH");
    return true;
}
/** LED 를 쓰지 않을 때 — PWM 없이 핀을 꺼지는 레벨로 고정한다 (빛이 새지 않게). */
static void led_hw_off(void)
{
    const int pins[3] = { LED_R, LED_G, LED_B };
    for (int i = 0; i < 3; i++) {
        gpio_reset_pin(pins[i]);
        gpio_set_direction(pins[i], GPIO_MODE_OUTPUT);
        gpio_set_level(pins[i], CONFIG_STATUS_LED_ACTIVE_LOW ? 1 : 0);
    }
}
#endif

/** 센서 데이터 정상 수신 보고 (읽기 태스크에서 호출). */
static inline void led_report_data_ok(void)
{
    s_last_data_tick = xTaskGetTickCount();
    s_sensor_err_streak = 0;
}
/** 센서 읽기 오류 보고. */
static inline void led_report_data_error(void) { s_sensor_err_streak++; }

/**
 * LED 상태 태스크 — 20ms 마다 표시를 갱신하고, 0.5초마다 상태를 판정한다 (SHT 공통 LED 규약).
 *   BOOT/연결 중 : 파랑 0.5초 깜빡임
 *   OK           : 초록 숨쉬기(2.5초 주기 페이드) — 펌웨어가 멈추면 숨쉬기도 멈춘다
 *   IDLE         : 초록 2초마다 짧게 한 번 (서버 모드 구독 대기)
 *   센서 이상     : 빨강 0.25초 빠른 깜빡임
 *   네트워크 이상 : 빨강 1초 느린 깜빡임
 */
#define LED_TICK_MS        20
#define LED_BREATH_MS      2500   // 정상: 숨쉬기 한 주기
#define LED_BREATH_MIN     12     // 숨쉬기 최저 밝기(0~255) — 완전히 꺼지지 않게
#define LED_WAIT_BLINK_MS  500    // 대기: 깜빡 반주기
#define LED_FAULT_BLINK_MS 250    // 센서 이상: 깜빡 반주기
#define LED_NET_BLINK_MS   1000   // 네트워크 이상: 깜빡 반주기

static void led_status_task(void *pv)
{
    led_state_t prev = LED_STATE_BOOT;
    uint32_t prev_built = 0, prev_sent = 0, prev_errors = 0;
    TickType_t last_built_tick = xTaskGetTickCount(), last_sent_tick = last_built_tick;
    TickType_t last_net_ok_tick = 0;
    bool ever_net_ok = false;
    uint32_t t_ms = 0;

    while (1) {
        // ---- 0.5초마다 판정 ----
        if (t_ms % 500 == 0) {
            led_state_t st = LED_STATE_BOOT;
            if (s_identify_until && (int32_t)(s_identify_until - xTaskGetTickCount()) > 0) {
                st = LED_STATE_IDENTIFY;
            } else if (ota_update_active()) {
                st = LED_STATE_OTA;
                if (prev != LED_STATE_OTA) {
                    ESP_LOGW(TAG, "LED 상태: 펌웨어 업데이트 중(보라 빠른 깜빡임) — 측정 정지");
                }
            } else if (s_led_monitor_started) {
                TickType_t now = xTaskGetTickCount();
                const TickType_t stale = pdMS_TO_TICKS(LED_DATA_STALE_MS);
                bool wifi_ok = wifi_manager_is_connected();
                bool sensor_ok, send_ok = true, tx_error = false;
                bool idle = false;
                if (s_streaming_mode) {
                    sensor_streamer_stats_t s;
                    sensor_streamer_get_stats(&s);
                    // 서버 모드 구독 전에는 보내지 않는 것이 정상이다
                    idle = s_server_mode && !sensor_streamer_has_dest();
                    if (s.packets_built != prev_built) last_built_tick = now;   // 센서가 살아 있음
                    if (s.packets_sent != prev_sent) last_sent_tick = now;      // 실제로 나가고 있음
                    tx_error = (s.send_errors != prev_errors);
                    prev_built = s.packets_built; prev_sent = s.packets_sent; prev_errors = s.send_errors;
                    sensor_ok = (now - last_built_tick) < stale;
                    send_ok = idle || (now - last_sent_tick) < stale;
                } else if (s_stream_pending) {
                    sensor_ok = true;            // WiFi 를 기다리느라 측정을 미뤄 둔 것 — 센서 탓이 아니다
                } else {
                    sensor_ok = (now - s_last_data_tick) < stale && s_sensor_err_streak < 3;
                }
                // 감시 시작 직후 유예: 첫 데이터가 도착하기 전에는 데이터 부재를 이상으로 보지 않음
                if ((now - s_monitor_start_tick) < stale) { sensor_ok = true; send_ok = true; }
                sensor_ok = sensor_ok && !s_sensor_init_failed;
                // 시리얼 모드는 WiFi를 쓰지 않으므로 WiFi 항목을 판정에서 제외한다.
                bool net_ok = (s_serial_mode || wifi_ok) && send_ok && !tx_error;
                if (net_ok) { ever_net_ok = true; last_net_ok_tick = now; }
                if (!sensor_ok) {
                    st = LED_STATE_SENSOR_FAULT;
                } else if (!net_ok) {
                    // 정상이던 연결이 끊긴 직후 10초는 "연결 중". 처음부터 연결이 안 됐으면(부팅 중 WiFi 시도는
                    // 이미 BOOT 로 보여 줬다) 바로 네트워크 이상.
                    bool grace = ever_net_ok && (now - last_net_ok_tick) < pdMS_TO_TICKS(LED_NET_GRACE_MS);
                    st = grace ? LED_STATE_CONNECTING : LED_STATE_NET_FAULT;
                } else {
                    st = idle ? LED_STATE_IDLE : LED_STATE_OK;
                }
                if (st != prev) {
                    switch (st) {
                    case LED_STATE_IDLE:
                        ESP_LOGI(TAG, "LED 상태: 대기(초록 짧은 깜빡임) — 서버 모드, 수집기 구독 대기");
                        break;
                    case LED_STATE_OK:
                        ESP_LOGI(TAG, "LED 상태: 정상(초록 숨쉬기) — %s진동 데이터 정상",
                                 s_serial_mode ? "USB 직결 + " : "WiFi 연결 + ");
                        break;
                    case LED_STATE_CONNECTING:
                        ESP_LOGW(TAG, "LED 상태: 연결 중(파랑 깜빡임) — 네트워크가 끊겨 다시 연결 중");
                        break;
                    case LED_STATE_NET_FAULT:
                        ESP_LOGW(TAG, "LED 상태: 네트워크 이상(빨강 느린 깜빡임) — WiFi=%d 전송=%d 전송오류=%d%s",
                                 s_serial_mode ? -1 : wifi_ok, send_ok, tx_error,
                                 s_serial_mode ? " (USB 직결 — WiFi 무관)" : "");
                        break;
                    default:
                        ESP_LOGW(TAG, "LED 상태: 센서 이상(빨강 빠른 깜빡임) — 센서초기화실패=%d 데이터=%d",
                                 s_sensor_init_failed, sensor_ok);
                        break;
                    }
                }
            }
            if (st != prev) { prev = st; t_ms = 0; }
            s_led_state = st;
        }

        // ---- 20ms 마다 렌더 ----
        switch (s_led_state) {
        case LED_STATE_OK: {
            // 코사인 숨쉬기 + 감마(제곱)로 눈에 자연스럽게
            float ph = (float)(t_ms % LED_BREATH_MS) / LED_BREATH_MS;
            float v  = 0.5f - 0.5f * cosf(2.0f * 3.14159265f * ph);   // 0..1
            v = v * v;
            uint8_t g = LED_BREATH_MIN + (uint8_t)(v * (255 - LED_BREATH_MIN));
            led_rgb(0, g, 0);
            break;
        }
        case LED_STATE_SENSOR_FAULT:
            if ((t_ms / LED_FAULT_BLINK_MS) & 1) led_rgb(0, 0, 0); else led_rgb(255, 0, 0);
            break;
        case LED_STATE_NET_FAULT:
            if ((t_ms / LED_NET_BLINK_MS) & 1) led_rgb(0, 0, 0); else led_rgb(255, 0, 0);
            break;
        case LED_STATE_IDLE:
            if ((t_ms % 2000) < 150) led_rgb(0, 255, 0); else led_rgb(0, 0, 0);
            break;
        case LED_STATE_OTA:
            if ((t_ms / LED_FAULT_BLINK_MS) & 1) led_rgb(0, 0, 0); else led_rgb(160, 0, 255);
            break;
        case LED_STATE_IDENTIFY:
            if ((t_ms / LED_FAULT_BLINK_MS) & 1) led_rgb(0, 0, 0); else led_rgb(255, 255, 255);
            break;
        default:
            if ((t_ms / LED_WAIT_BLINK_MS) & 1) led_rgb(0, 0, 0); else led_rgb(0, 0, 255);
            break;
        }
        if (s_led_state != LED_STATE_IDENTIFY && (t_ms % 1000) < 60 && softap_web_active()) {
            led_rgb(0, 180, 255);                 // SoftAP 켜짐 표시 (덧붙임)
        }
        vTaskDelay(pdMS_TO_TICKS(LED_TICK_MS));
        t_ms += LED_TICK_MS;
    }
}

/**
 * 상태 LED 초기화. 실패해도 앱은 계속.
 * enabled=false(설정툴 'LED 사용' 해제, 암실 현장)면 핀만 잡아 소등 상태로 두고 자가진단·상태 표시를 하지 않는다.
 * 기본은 켬이다 (NVS 키가 없으면 켬 — SHT 공통 LED 규약, 2026-11-09).
 */
static void led_init(bool enabled)
{
    if (!enabled) {
#if CONFIG_STATUS_LED_WS2812
        if (led_hw_init()) led_rgb(0, 0, 0);
#else
        led_hw_off();
#endif
        ESP_LOGI(TAG, "상태 LED: 꺼짐 (설정 'LED 사용' 해제 — 소등 유지)");
        return;
    }
    if (!led_hw_init()) {
        ESP_LOGW(TAG, "상태 LED 초기화 실패 — LED 없이 계속 진행");
        return;
    }
    ESP_LOGI(TAG, "LED 자가진단: 빨강 → 초록 → 파랑 → 꺼짐 (각 0.5초)");
    led_rgb(255, 0, 0); vTaskDelay(pdMS_TO_TICKS(500));
    led_rgb(0, 255, 0); vTaskDelay(pdMS_TO_TICKS(500));
    led_rgb(0, 0, 255); vTaskDelay(pdMS_TO_TICKS(500));
    led_rgb(0, 0, 0);   vTaskDelay(pdMS_TO_TICKS(500));
    ESP_LOGI(TAG, "LED 상태: 대기(파랑 깜빡임) — 전원 ON, 정상 동작 확인 전");
    xTaskCreate(led_status_task, "led_status", 3072, NULL, 3, NULL);
}

// ANSI Color codes for terminal output
#define COLOR_RESET   "\033[0m"
#define COLOR_RED     "\033[1;31m"
#define COLOR_GREEN   "\033[1;32m"
#define COLOR_YELLOW  "\033[1;33m"
#define COLOR_BLUE    "\033[1;34m"
#define COLOR_MAGENTA "\033[1;35m"
#define COLOR_CYAN    "\033[1;36m"
#define COLOR_WHITE   "\033[1;37m"
#define COLOR_BG_GREEN  "\033[42m"
#define COLOR_BG_RED    "\033[41m"


// ============================================================================
// IIS3DWB Sensor Functions
// ============================================================================

/**
 * @brief Get full-scale string for display
 */
static const char* get_fullscale_string(iis3dwb_fs_xl_t fs)
{
    switch (fs) {
        case IIS3DWB_FS_2G:  return "±2g";
        case IIS3DWB_FS_4G:  return "±4g";
        case IIS3DWB_FS_8G:  return "±8g";
        case IIS3DWB_FS_16G: return "±16g";
        default: return "Unknown";
    }
}

/* 사람이 읽는 g 값(2/4/8/16) → IIS3DWB 레지스터 코드값.
 * 코드값은 순서가 직관과 어긋나므로(±16g가 0x04) 변환은 이 한 곳에만 둔다. */
static iis3dwb_fs_xl_t fs_g_to_code(uint8_t g)
{
    switch (g) {
        case 2:  return IIS3DWB_FS_2G;
        case 4:  return IIS3DWB_FS_4G;
        case 8:  return IIS3DWB_FS_8G;
        case 16: return IIS3DWB_FS_16G;
        default: return IIS3DWB_FS_4G;   /* 알 수 없는 값은 기본 ±4g */
    }
}

/**
 * @brief Initialize IIS3DWB vibration sensor
 *
 * @param full_scale_g 측정 범위 (2/4/8/16 g). NVS 설정이 없으면 4를 넘긴다.
 */
static esp_err_t init_iis3dwb_sensor(uint8_t full_scale_g)
{
    ESP_LOGI(TAG_SENSOR, "Initializing IIS3DWB vibration sensor...");

    iis3dwb_config_t config = {
        .spi_host = CONFIG_IIS3DWB_SPI_HOST,
        .mosi_io_num = CONFIG_IIS3DWB_SPI_MOSI_GPIO,
        .miso_io_num = CONFIG_IIS3DWB_SPI_MISO_GPIO,
        .sclk_io_num = CONFIG_IIS3DWB_SPI_SCLK_GPIO,
        .cs_io_num = CONFIG_IIS3DWB_SPI_CS_GPIO,
        .clk_speed_hz = CONFIG_IIS3DWB_SPI_FREQ_HZ,
        .full_scale = fs_g_to_code(full_scale_g),
        .bandwidth = (iis3dwb_bw_xl_t)CONFIG_IIS3DWB_BANDWIDTH,
    };

    ESP_LOGI(TAG_SENSOR, "SPI Configuration:");
    ESP_LOGI(TAG_SENSOR, "  Host: SPI%d", config.spi_host);
    ESP_LOGI(TAG_SENSOR, "  MOSI: GPIO%d, MISO: GPIO%d", config.mosi_io_num, config.miso_io_num);
    ESP_LOGI(TAG_SENSOR, "  SCLK: GPIO%d, CS: GPIO%d", config.sclk_io_num, config.cs_io_num);
    ESP_LOGI(TAG_SENSOR, "  Clock: %d Hz", config.clk_speed_hz);
    ESP_LOGI(TAG_SENSOR, "  Full-scale: %s", get_fullscale_string(config.full_scale));

    esp_err_t ret = iis3dwb_init(&config, &iis3dwb_handle);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG_SENSOR, "Sensor initialization failed: %s", esp_err_to_name(ret));
        printf("\n");
        printf(COLOR_BG_RED COLOR_WHITE "  ✗ IIS3DWB Sensor Init Failed!  " COLOR_RESET "\n");
        printf(COLOR_RED "  Check SPI wiring and sensor connection" COLOR_RESET "\n");
        printf("\n");
        return ret;
    }

    // Enable accelerometer
    ret = iis3dwb_enable(&iis3dwb_handle, true);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG_SENSOR, "Failed to enable accelerometer: %s", esp_err_to_name(ret));
        return ret;
    }

    iis3dwb_initialized = true;

    // Display success message
    printf("\n");
    printf(COLOR_BG_GREEN COLOR_WHITE "  ★ IIS3DWB Sensor Ready!  " COLOR_RESET "\n");
    printf(COLOR_GREEN "  ┌─────────────────────────────────┐" COLOR_RESET "\n");
    printf(COLOR_GREEN "  │" COLOR_RESET " Full-scale: " COLOR_CYAN "%-19s" COLOR_RESET COLOR_GREEN " │" COLOR_RESET "\n",
           get_fullscale_string(config.full_scale));
    printf(COLOR_GREEN "  │" COLOR_RESET " ODR: " COLOR_YELLOW "26.667 kHz" COLOR_RESET "              " COLOR_GREEN " │" COLOR_RESET "\n");
    printf(COLOR_GREEN "  │" COLOR_RESET " Read interval: " COLOR_MAGENTA "%d ms" COLOR_RESET,
           CONFIG_IIS3DWB_READ_INTERVAL_MS);
    // Padding based on interval length
    int interval_len = (CONFIG_IIS3DWB_READ_INTERVAL_MS >= 1000) ? 4 :
                       (CONFIG_IIS3DWB_READ_INTERVAL_MS >= 100) ? 3 :
                       (CONFIG_IIS3DWB_READ_INTERVAL_MS >= 10) ? 2 : 1;
    for (int i = 0; i < (14 - interval_len); i++) printf(" ");
    printf(COLOR_GREEN "│" COLOR_RESET "\n");
    printf(COLOR_GREEN "  └─────────────────────────────────┘" COLOR_RESET "\n");
    printf("\n");

    return ESP_OK;
}

/**
 * @brief IIS3DWB sensor reading task
 */
static void iis3dwb_read_task(void *pvParameters)
{
    iis3dwb_accel_data_t accel;
    float temperature;
    uint32_t sample_count = 0;

    ESP_LOGI(TAG_SENSOR, "Starting vibration monitoring task...");
    ESP_LOGI(TAG_SENSOR, "============================================");

    while (1) {
        if (!iis3dwb_initialized) {
            vTaskDelay(pdMS_TO_TICKS(1000));
            continue;
        }

        sample_count++;

        // Read acceleration data
        esp_err_t ret = iis3dwb_read_accel_data(&iis3dwb_handle, &accel);
        if (ret == ESP_OK) {
            // Calculate total acceleration magnitude
            float magnitude = sqrtf(accel.x_mg * accel.x_mg +
                                    accel.y_mg * accel.y_mg +
                                    accel.z_mg * accel.z_mg);

            ESP_LOGI(TAG_SENSOR, "[%lu] Accel: X=%+8.2f mg, Y=%+8.2f mg, Z=%+8.2f mg | Mag=%.2f mg",
                     sample_count, accel.x_mg, accel.y_mg, accel.z_mg, magnitude);

            // 데이터 정상 수신 → LED 상태 감시 태스크에 보고 (정상이면 초록 상시 점등)
            led_report_data_ok();

            // Alert for high vibration (magnitude > 2000 mg = 2g)
            if (magnitude > 2000.0f) {
                ESP_LOGW(TAG_SENSOR, "  ⚠ High vibration detected! (%.2f mg)", magnitude);
            }
        } else {
            ESP_LOGE(TAG_SENSOR, "Failed to read acceleration data: %s", esp_err_to_name(ret));
            led_report_data_error();     // 반복되면 LED 빨강 빠른 깜빡임(센서 이상)
        }

        // Read temperature periodically (every 10 samples)
        if (sample_count % 10 == 0) {
            ret = iis3dwb_read_temperature(&iis3dwb_handle, &temperature);
            if (ret == ESP_OK) {
                ESP_LOGI(TAG_SENSOR, "  Temperature: %.1f °C", temperature);
            }
        }

        vTaskDelay(pdMS_TO_TICKS(CONFIG_IIS3DWB_READ_INTERVAL_MS));
    }
}

// ============================================================================
// WiFi Initialization (optional, for monitoring)
// ============================================================================

/**
 * @brief WiFi 초기화
 *
 * 제품화 구조: WiFi 자격증명은 NVS(ROM) 저장값을 우선 사용합니다.
 *
 *  - NVS 저장 설정 있음 → 해당 SSID로 연결 (파이썬 설정 툴 주입값)
 *  - NVS 저장 설정 없음 → menuconfig 값(CONFIG_WIFI_SSID/PASSWORD)으로 폴백
 *
 * @return ESP_OK 연결 성공, 그 외 연결 실패
 */
static esp_err_t init_wifi(void)
{
    // Always show MAC address first (available before WiFi connection)
    uint8_t mac[6];
    esp_read_mac(mac, ESP_MAC_WIFI_STA);
    printf("\n");
    printf(COLOR_CYAN "  ┌─────────────────────────────────┐" COLOR_RESET "\n");
    printf(COLOR_CYAN "  │" COLOR_RESET " MAC : " COLOR_MAGENTA "%02X:%02X:%02X:%02X:%02X:%02X" COLOR_RESET "         " COLOR_CYAN "│" COLOR_RESET "\n",
           mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    printf(COLOR_CYAN "  └─────────────────────────────────┘" COLOR_RESET "\n");

    // ────────────────────────────────────────────────────────────────
    // WiFi 자격증명 출처는 빌드 옵션(CONFIG_WIFI_PREFER_NVS)으로 결정한다.
    //
    //  · 기본(n) — flash/monitor 개발용:
    //      NVS를 보지 않고 Kconfig 값(CONFIG_WIFI_SSID/PASSWORD)으로 곧바로 연결.
    //      config-tool의 NVS 주입과 완전 독립 (UV1 스타일).
    //
    //  · CONFIG_WIFI_PREFER_NVS=y — 고객 배포용:
    //      NVS(devcfg)에 저장된 값이 있으면 그것으로, 없으면 Kconfig 값으로 폴백.
    //      운영: flash(배포툴) → NVS 주입 → 파워 온 시 자동 연결.
    // ────────────────────────────────────────────────────────────────
    const char *ssid = CONFIG_WIFI_SSID;
    const char *password = CONFIG_WIFI_PASSWORD;

#if CONFIG_WIFI_PREFER_NVS
    config_wifi_cred_t nvs_cred;
    if (config_manager_has_wifi() &&
        config_manager_load_wifi(&nvs_cred) == ESP_OK) {
        ssid = nvs_cred.ssid;
        password = nvs_cred.password;
        ESP_LOGI(TAG_WIFI, "WiFi 자격증명 출처: NVS(devcfg) — 설정 툴 주입값");
    } else {
        ESP_LOGI(TAG_WIFI, "WiFi 자격증명 출처: Kconfig 기본값 (NVS 미설정)");
    }
#else
    ESP_LOGI(TAG_WIFI, "WiFi 자격증명 출처: Kconfig (개발 빌드 — NVS 무시)");
#endif

    strncpy(s_wifi_ssid, ssid, sizeof(s_wifi_ssid) - 1);
    // 연결 시도 한도: NVS "wifi_retry"(설정툴, 1~10) → 없으면 CONFIG_WIFI_MAXIMUM_RETRY(10)
    uint8_t max_retry = config_manager_wifi_max_retry(CONFIG_WIFI_MAXIMUM_RETRY);

    wifi_manager_config_t wifi_config = {
        .ssid = ssid,
        .password = password,
        .max_retry = max_retry,
        .auth_mode_threshold = CONFIG_WIFI_SCAN_AUTH_MODE_THRESHOLD,
        .auto_connect = true,
    };

    ESP_LOGI(TAG_WIFI, "Connecting to: %s (연결 시도 최대 %d회)", ssid, max_retry);

    esp_err_t ret = wifi_manager_init(&wifi_config);
    if (ret != ESP_OK) {
        printf("\n");
        printf(COLOR_BG_RED COLOR_WHITE "  ✗ WiFi Init Failed!  " COLOR_RESET "\n");
        printf("\n");
        return ret;
    }

    // 성공하거나, 시도 한도를 다 써서 실패 신호가 올 때까지 기다린다.
    // (예전에는 30초만 기다리고 '없이 계속 진행' 해, 나중에 연결돼도 스트리밍을 영영 시작하지 않았다)
    // 시간 한도는 안전장치일 뿐이다 — 시도 1회는 길어야 수십 초.
    // 못 붙었어도 wifi_manager 는 배경에서 계속 시도한다 → ESP_ERR_TIMEOUT 은 'WiFi 기동됨, 아직 미연결'.
    ret = wifi_manager_wait_for_connection((uint32_t)max_retry * 30000u);
    if (ret != ESP_OK) {
        return ESP_ERR_TIMEOUT;
    }

    char ip_str[16];
    if (wifi_manager_get_ip_string(ip_str, sizeof(ip_str)) == ESP_OK) {
        // Green background for WiFi success - highly visible
        printf("\n");
        printf(COLOR_BG_GREEN COLOR_WHITE "  ★ WiFi Connected Successfully!  " COLOR_RESET "\n");
        printf(COLOR_GREEN "  ┌─────────────────────────────────┐" COLOR_RESET "\n");
        printf(COLOR_GREEN "  │" COLOR_RESET " SSID: " COLOR_CYAN "%-24s" COLOR_RESET COLOR_GREEN " │" COLOR_RESET "\n", ssid);
        printf(COLOR_GREEN "  │" COLOR_RESET " IP  : " COLOR_YELLOW "%-24s" COLOR_RESET COLOR_GREEN " │" COLOR_RESET "\n", ip_str);
        printf(COLOR_GREEN "  │" COLOR_RESET " MAC : " COLOR_MAGENTA "%02X:%02X:%02X:%02X:%02X:%02X" COLOR_RESET "         " COLOR_GREEN "│" COLOR_RESET "\n",
               mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
        printf(COLOR_GREEN "  └─────────────────────────────────┘" COLOR_RESET "\n");
        printf("\n");
    }

    return ESP_OK;
}

/**
 * WiFi 이상 판정 한도를 다 썼을 때 알린다. 멈추지 않는다.
 *
 * WiFi 연결은 모든 동작의 첫째 조건이다. 연결 없이 센서가 정상처럼 보이면 데이터는 어디에도
 * 도달하지 않는 조용한 고장이 된다. 그래서 크게 알리고 LED 를 네트워크 이상으로 두되,
 * 예전처럼 설정을 중지하지는 않는다 — 정지하면 AP 가 1분쯤 꺼졌다 켜지거나 정전 뒤 AP 가
 * 센서보다 늦게 올라올 때 모든 센서가 사람 손을 탈 때까지 멈춘다 (2026-11-27 검토).
 * wifi_manager 가 배경에서 계속 시도하고, 연결되면 main loop 가 측정·전송을 시작/재개한다.
 * 오래(CONFIG_WIFI_RESTART_IF_DOWN_SEC) 안 되면 재부팅해 처음부터 다시 시도한다.
 *
 * 배너 문구는 설정 도구가 실패 표지로 읽는다 (device.py / boot_log.py) — 바꾸면 도구도 같이.
 */
static void wifi_fail_notice(const char *phase)
{
    printf("\n");
    printf(COLOR_BG_RED COLOR_WHITE "  ✗ WiFi 연결 실패 — 계속 재시도 중  " COLOR_RESET "\n");
    printf(COLOR_RED "  %s: '%s' 에 %d회 연결을 시도했지만 모두 실패했습니다." COLOR_RESET "\n",
           phase, s_wifi_ssid, wifi_manager_get_max_retry());
    printf(COLOR_YELLOW "  간격을 늘려 계속 시도하고, 연결되는 순간 측정·전송을 시작(재개)합니다." COLOR_RESET "\n");
    printf(COLOR_YELLOW "  설치·설정 중이라면 WiFi 이름·비밀번호·AP 전원·거리를 확인하세요." COLOR_RESET "\n\n");
}

/**
 * Step 4 — 센서 데이터 스트리밍 시작 (부팅 때, 또는 WiFi 가 늦게 연결된 순간 main loop 에서).
 * @return sensor_streamer_start() 결과
 */
static sensor_streamer_config_t s_streamer_cfg;     // 업데이트 실패 뒤 같은 설정으로 다시 시작 (ota_resume)
static bool s_ota_paused = false;

/* 무선 업데이트 훅 (ota_update.c 태스크에서 부름). 플래시 쓰기 중 FIFO 가 넘치므로 측정을 멈춘다 */
static void ota_pause(void)
{
    if (s_streaming_mode) {
        ESP_LOGW(TAG, "펌웨어 업데이트 — 측정·전송을 멈춥니다");
        sensor_streamer_stop();
        s_ota_paused = true;
    }
}

static void ota_resume(void)
{
    if (!s_ota_paused) {
        return;
    }
    s_ota_paused = false;
    s_last_data_tick = xTaskGetTickCount();       // LED 판정 유예
    s_monitor_start_tick = s_last_data_tick;
    if (sensor_streamer_start(&s_streamer_cfg) == ESP_OK) {
        stream_link_reapply_dest();
        ESP_LOGW(TAG, "펌웨어 업데이트가 끝나지 않아 지금 펌웨어로 측정·전송을 다시 시작합니다");
    } else {
        ESP_LOGE(TAG, "측정 재시작 실패 — 재부팅");
        vTaskDelay(pdMS_TO_TICKS(200));
        esp_restart();
    }
}

static esp_err_t start_streaming(const config_stream_t *scfg, bool serial_mode, bool server_mode)
{
    /* 시리얼(USB 직결) 모드의 설정 복구는 PC 설정 툴이 esptool 경로로
     * 수행한다(NVS 바이너리를 직접 플래시). 이때 칩은 ROM 부트로더로
     * 진입하므로 앱이 무엇을 하고 있든 무관하며, 부팅 직후의 대기 창도
     * 필요 없다. 시리얼 프로토콜 명령에는 스트리밍 설정을 바꾸는 것이
     * 없으므로 여기서 시간을 벌어봐야 되돌릴 수 있는 것도 없다. */

    ESP_LOGI(TAG, "");
    ESP_LOGI(TAG, "Step 4: 센서 데이터 스트리밍 시작");
    sensor_streamer_config_t st = {
        .sensor       = &iis3dwb_handle,
        .server_ip    = scfg->server_ip,
        .server_port  = scfg->server_port,
        .rate_step    = scfg->rate_step,
        .transport    = (stream_transport_type_t)scfg->transport,
        .read_mode    = scfg->read_mode,
        .full_scale_g = scfg->full_scale_g,
        .wait_subscriber = server_mode,
    };
    s_streamer_cfg = st;
    esp_err_t sret = sensor_streamer_start(&st);
    if (sret == ESP_OK && !serial_mode) {
        // 센서 찾기 응답(두 모드) + 서버 모드 구독 처리
        char name[CONFIG_MGR_NAME_MAX_LEN + 1];
        config_manager_get_dev_name(name, sizeof(name));
        stream_link_config_t lc = {
            .server_mode  = server_mode,
            .name         = name,
            .port         = scfg->server_port,
            .dest_ip      = scfg->server_ip,
            .rate_step    = scfg->rate_step,
            .full_scale_g = scfg->full_scale_g,
        };
        if (stream_link_start(&lc) != ESP_OK) {
            ESP_LOGE(TAG, "연결 관리 시작 실패 — 대기 포트 %u", scfg->server_port);
        }
    }
    if (sret == ESP_OK && server_mode) {
        printf("\n");
        printf(COLOR_BG_GREEN COLOR_WHITE "  📡 서버 모드 대기 중 — 수집기 구독을 기다립니다  " COLOR_RESET "\n");
        printf(COLOR_GREEN "  ← 대기 포트 %u (%lu Hz) · 찾기 포트 %d" COLOR_RESET "\n",
               scfg->server_port, sensor_streamer_rate_hz(scfg->rate_step),
               STREAM_LINK_DISCOVERY_PORT);
        printf("\n");
    } else if (sret == ESP_OK) {
        /* 시리얼 모드에서는 printf 출력이 USB 패킷 스트림에 그대로 섞여
         * 앞쪽 패킷을 깨뜨린다(로그 레벨 NONE 은 printf 를 막지 못함).
         * 따라서 이 안내 배너는 WiFi 모드에서만 출력한다. */
        if (!serial_mode) {
            printf("\n");
            printf(COLOR_BG_GREEN COLOR_WHITE "  📡 센서 데이터 스트리밍 중!  " COLOR_RESET "\n");
            printf(COLOR_GREEN "  → %s:%u (%lu Hz)" COLOR_RESET "\n",
                   scfg->server_ip, scfg->server_port,
                   sensor_streamer_rate_hz(scfg->rate_step));
            printf("\n");
        }
    } else {
        ESP_LOGE(TAG, "스트리밍 시작 실패: %s", esp_err_to_name(sret));
    }
    return sret;
}

// ============================================================================
// Main Application
// ============================================================================

void app_main(void)
{
    ESP_LOGI(TAG, "========================================");
    ESP_LOGI(TAG, "IIS3DWB Vibration Sensor Application");
    ESP_LOGI(TAG, "========================================");
    ESP_LOGI(TAG, "");

    // ===== Config Manager Initialization (NVS) =====
    // WiFi 자격증명 등 영구 설정을 ROM에서 읽기 위해 가장 먼저 초기화
    ESP_LOGI(TAG, "Step 0: Config Manager (NVS) Initialization");
    esp_err_t ret = config_manager_init();
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Config manager 초기화 실패: %s", esp_err_to_name(ret));
    }

    // ===== 무선 업데이트 (2.0.0~) — 새 펌웨어 확정 대기면 120초 타이머 =====
    const ota_update_hooks_t ota_hooks = { .pause = ota_pause, .resume = ota_resume };
    ota_update_init(&ota_hooks);

    // ===== 상태 LED =====
    // 켤지 말지가 NVS 설정이라 설정 관리자 뒤에 둔다 (기본 소등 — 암실 현장).
    led_init(config_manager_led_enabled());

    // ===== Serial Protocol Task =====
    // PC 설정 툴 명령을 항상 수신할 수 있도록 백그라운드 태스크 시작
    // (WiFi 연결 여부와 무관하게 동작 — 동작 중 WiFi 재설정 가능)
    ESP_LOGI(TAG, "Step 0.5: Starting Serial Config Protocol");
    serial_protocol_start();

    // ===== 스트리밍 설정 선(先)판독 =====
    // 전송 방식을 먼저 확인한다. USB 직결이면 WiFi를 아예 띄우지 않아
    // 부팅이 빨라지고(최대 60초 연결 대기 제거) 소비전력도 준다.
    config_stream_t scfg = {0};
    bool has_stream = config_manager_has_stream();
    if (has_stream) {
        if (config_manager_load_stream(&scfg) != ESP_OK) {
            has_stream = false;
        }
    }
    bool serial_mode = (has_stream && scfg.transport == 2);
    // 서버 모드: 수집기가 구독해 올 때까지 대기 (USB 직결이면 의미 없음 — 무시)
    bool server_mode = (has_stream && !serial_mode && scfg.net_mode == CONFIG_NET_MODE_SERVER);

    // ===== WiFi Initialization =====
    // NVS에 저장된 설정으로 연결. 설정 없으면 설정 대기 모드.
    // 시리얼(USB 직결) 모드에서는 WiFi가 전혀 필요 없으므로 통째로 건너뛴다.
    // WiFi 가 기동되어 (연결됐든 아직이든) 배경에서 연결을 유지·시도하고 있는가.
    // true 면 장기 미연결 시 재부팅 안전장치가 돈다.
    bool wifi_running = false;
    if (!serial_mode) {
        ESP_LOGI(TAG, "Step 1: WiFi Initialization");
        ret = init_wifi();
        if (ret == ESP_ERR_NOT_FOUND) {
            ESP_LOGW(TAG_WIFI, "WiFi 미설정 — 설정 툴 대기 중 (센서 기능은 계속 동작)");
        } else if (ret == ESP_ERR_TIMEOUT) {
            wifi_running = true;
            wifi_fail_notice("부팅 연결");    // 멈추지 않는다 — 연결되면 main loop 가 전송을 시작
        } else if (ret != ESP_OK) {
            ESP_LOGE(TAG_WIFI, "WiFi 초기화 실패 — WiFi 없이 계속 진행 (%s)", esp_err_to_name(ret));
        } else {
            wifi_running = true;
            ESP_LOGI(TAG, "WiFi connected successfully!");
        }
    } else {
        ESP_LOGI(TAG, "Step 1: (USB 직결 모드 — WiFi 초기화 생략)");
    }

    // ===== 센서 웹 SoftAP (2.1.0~) — 대시보드 [켜기]·공유기 실패 5분·게이트웨이 구독 없음 10분 =====
    if (wifi_running) {
        const softap_web_cfg_t ap_cfg = { .server_mode = server_mode, .subscribed = stream_link_has_subscriber,
                                          .owner = stream_link_owner, .identify = led_identify };
        softap_web_start(&ap_cfg);
    }

    vTaskDelay(pdMS_TO_TICKS(1000));

    // ===== IIS3DWB Sensor Initialization =====
    ESP_LOGI(TAG, "");
    ESP_LOGI(TAG, "Step 2: IIS3DWB Sensor Initialization");
    // NVS 설정이 있으면 저장된 측정 범위를, 없으면 기본 ±4g 를 적용한다.
    ret = init_iis3dwb_sensor(has_stream ? scfg.full_scale_g : 4);
    if (ret != ESP_OK) {
        ESP_LOGW(TAG_SENSOR, "Sensor init failed, continuing without sensor...");
        s_sensor_init_failed = true;     // → LED 빨강 빠른 깜빡임(센서 이상)
    } else {
        ESP_LOGI(TAG, "IIS3DWB sensor initialized successfully!");
    }

    vTaskDelay(pdMS_TO_TICKS(500));

    // 스트리밍 활성 여부 미리 판단 (스트리밍이면 모니터링 태스크와 센서 경합 방지)
    // 시리얼 모드는 WiFi 연결이 필요 없다.
    bool streaming_active = (iis3dwb_initialized && has_stream
                             && (serial_mode || wifi_manager_is_connected()));
    // 스트리밍 조건은 갖췄는데 WiFi 만 아직 → 연결되는 순간 main loop 가 시작한다.
    // 그동안 모니터링 태스크를 돌리지 않는다 (나중에 스트리머와 센서를 두고 다투지 않게).
    // 지금 바로 스트리머를 띄우지 않는 이유: '스트리밍 시작' 표지가 미연결 상태에서 찍히면
    // 설정 도구가 비밀번호가 틀린 센서도 성공으로 판정한다.
    bool stream_pending = (!streaming_active && iis3dwb_initialized && has_stream
                           && wifi_running);

    // ===== Start IIS3DWB Sensor Reading Task =====
    if (stream_pending) {
        ESP_LOGW(TAG, "Step 3: 스트리밍 대기 — WiFi 가 연결되면 자동으로 시작 (→ %s:%u)",
                 scfg.server_ip, scfg.server_port);
    } else if (iis3dwb_initialized && !streaming_active) {
        // 스트리밍이 아닐 때만 모니터링 태스크 가동 (FIFO와 SPI/센서 경합 방지)
        ESP_LOGI(TAG, "");
        ESP_LOGI(TAG, "Step 3: Starting Vibration Monitoring");
        xTaskCreate(iis3dwb_read_task, "iis3dwb_read", 4096, NULL, 5, NULL);
    } else if (iis3dwb_initialized && streaming_active) {
        ESP_LOGI(TAG, "Step 3: (스트리밍 모드 — 모니터링 태스크 생략, 센서 경합 방지)");
    } else {
        // 센서 초기화 실패 → 대기(LED 빨강 빠른 깜빡임=센서 이상). GPIO 테스트로 빠지지 않고 원인을 알린다.
        printf("\n");
        printf(COLOR_BG_RED COLOR_WHITE "  ✗ 센서를 찾을 수 없습니다  " COLOR_RESET "\n");
        printf(COLOR_RED  "  IIS3DWB WHO_AM_I 응답 없음 — SPI 배선/전원/센서 실장을 확인하세요." COLOR_RESET "\n");
        printf(COLOR_YELLOW "  이 디바이스는 정상 동작할 수 없습니다. 하드웨어 점검이 필요합니다." COLOR_RESET "\n\n");
        ESP_LOGE(TAG_SENSOR, "센서 없음 — 진동 측정 불가 (LED 빨강 빠른 깜빡임으로 센서 이상 표시)");
    }

    // ===== LED 상태 감시 시작 (여기부터 파랑→초록/빨강으로 판정) =====
    s_streaming_mode = streaming_active;
    s_stream_pending = stream_pending;           // 측정 미룸을 센서 이상으로 보지 않게
    s_serial_mode = serial_mode;                 // WiFi 미연결을 이상으로 보지 않게
    s_server_mode = server_mode;                 // 구독 전 무전송을 이상으로 보지 않게
    s_last_data_tick = xTaskGetTickCount();      // 판정 유예(첫 데이터 대기)
    s_monitor_start_tick = s_last_data_tick;
    s_led_monitor_started = true;

    // ===== Step 4: 센서 데이터 스트리밍 =====
    // 조건: 센서 정상 + 스트리밍 설정 존재 + (시리얼 모드이거나 WiFi 연결됨).
    // WiFi 만 아직이면(stream_pending) main loop 가 연결되는 순간 시작한다.
    if (streaming_active) {
        start_streaming(&scfg, serial_mode, server_mode);
    } else if (!stream_pending) {
        ESP_LOGI(TAG, "스트리밍 비활성 (센서/WiFi/서버설정 중 하나 미충족)");
    }

    // ===== Main Loop (WiFi 감시 1초 · 스트리밍 통계 10초) =====
    // WiFi 이상이어도 멈추지 않는다. 연결되면 미뤄 둔 전송을 시작하고, 오래 안 되면 재부팅한다.
    // 재부팅은 WiFi 드라이버가 드물게 멈춘 경우의 안전장치다 — 정지가 아니라 처음부터 다시 시도하는
    // 것이라 사람 손이 필요 없다 (AP 가 오래 꺼져 있으면 이 주기로 반복). 베트남 현장판 3faf4b2 와 같은 방식.
    uint32_t loop_sec = 0;
    uint32_t wifi_down_sec = 0;
    bool fail_announced = wifi_manager_has_failed();    // 부팅 때 실패는 이미 알렸다
    while (1) {
        vTaskDelay(pdMS_TO_TICKS(1000));
        loop_sec++;

        // 새 펌웨어 확정 (2.0.0~): 진동 칩 정상 + 게이트웨이 구독(서버 모드) / 첫 전송(클라이언트·USB 직결)
        if (ota_update_pending() && iis3dwb_initialized && s_streaming_mode) {
            sensor_streamer_stats_t cs;
            sensor_streamer_get_stats(&cs);
            if (server_mode ? stream_link_has_subscriber() : cs.packets_sent > 0) {
                ota_update_confirm();
            }
        }

        if (!serial_mode && wifi_running) {             // USB 직결 모드는 WiFi 무관
            bool failed = wifi_manager_has_failed();
            if (failed && !fail_announced) {
                wifi_fail_notice("재연결");             // 실행 중 끊긴 뒤 한도를 다 씀 — 계속 시도
            }
            fail_announced = failed;

            if (wifi_manager_is_connected()) {
                wifi_down_sec = 0;
                if (s_stream_pending) {
                    ESP_LOGI(TAG_WIFI, "WiFi 연결됨 — 미뤄 둔 측정·전송을 시작");
                    s_last_data_tick = xTaskGetTickCount();   // LED 판정 유예(첫 데이터 대기)
                    s_monitor_start_tick = s_last_data_tick;
                    if (start_streaming(&scfg, serial_mode, server_mode) == ESP_OK) {
                        s_streaming_mode = true;
                    }
                    s_stream_pending = false;
                }
            } else {
                wifi_down_sec++;
                if (failed && (wifi_down_sec % 10) == 0) {
                    ESP_LOGE(TAG_WIFI, "WiFi 연결 실패 — 계속 재시도 중 (SSID: %s, 미연결 %lu초%s)",
                             s_wifi_ssid, wifi_down_sec,
                             s_stream_pending ? ", 연결되면 측정·전송 시작" : "");
                }
#if CONFIG_WIFI_RESTART_IF_DOWN_SEC > 0
                // 업데이트 중·센서 웹(SoftAP)이 켜져 있으면 미룬다 — SoftAP 는 공유기 실패 5분에 켜지므로 재부팅이 먼저 오면 안 된다
                if (wifi_down_sec >= CONFIG_WIFI_RESTART_IF_DOWN_SEC && !ota_update_active() && !softap_web_active()) {
                    ESP_LOGE(TAG_WIFI, "WiFi %lu초 동안 연결 안 됨 — 재부팅해 처음부터 다시 시도",
                             wifi_down_sec);
                    vTaskDelay(pdMS_TO_TICKS(200));     // 로그가 나갈 시간
                    esp_restart();
                }
#endif
            }
        }

        if (loop_sec % 10) {
            continue;
        }
        sensor_streamer_stats_t st;
        sensor_streamer_get_stats(&st);
        if (st.packets_sent > 0 || st.dropped > 0) {
            /* FIFO오버런: 센서가 오래된 샘플을 덮어쓴 횟수. 드롭(링버퍼 거부)과
             * 다른 경로의 유실이므로 함께 봐야 한다 — 이 값이 0 이 아니면
             * "드롭=0" 이어도 샘플을 잃고 있다. */
            ESP_LOGI(TAG, "[스트리밍] 패킷=%lu 샘플=%lu 드롭=%lu 에러=%lu INT=%lu FIFO오버런=%lu",
                     st.packets_sent, st.samples_sent, st.dropped, st.send_errors,
                     st.int_count, st.fifo_overrun);
        }
    }
}
