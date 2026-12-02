/**
 * @file wifi_manager.c
 * @brief WiFi Manager Component Implementation
 *
 * NOTE: Event handlers must NOT block (no vTaskDelay).
 * Retry logic uses a dedicated FreeRTOS timer instead.
 *
 * 재시도 정책 (WiFi 연결은 모든 동작의 첫째 조건이다 — 그래서 포기하지 않는다):
 *  - 처음 max_retry 회(처음 시도 포함)는 원인별 짧은 간격(1~2초)으로 시도한다.
 *  - 다 실패하면 '이상' 으로 판정한다: 상태 FAILED + WIFI_FAIL_BIT. 호출자(main)가 에러를 알리고
 *    LED 를 네트워크 이상으로 둔다. 그러나 재시도는 멈추지 않고 간격을 늘려(5→10→20→30초) 계속한다.
 *    (예전에는 여기서 멈춰, AP 가 1분쯤 꺼졌다 켜지거나 정전 뒤 AP 가 센서보다 늦게 올라오면
 *     센서가 사람 손을 탈 때까지 영구 정지했다)
 *  - 연결되면 FAILED 를 풀고 시도 횟수를 0 으로. 연결됐다가 끊기면 같은 순서로 처음부터 다시 센다.
 *  - 재시도는 '끊김 이벤트' 에만 의존하지 않는다. esp_wifi_connect() 자체가 실패해
 *    이벤트가 오지 않아도 그 시도를 실패로 세고 다음 시도를 예약한다.
 *    (예전에는 이 경우 재시도 사슬이 조용히 끊겨, 장치가 살아 있는데 영원히 미연결로 남을 수 있었다)
 */

#include "wifi_manager.h"
#include "esp_wifi.h"
#include "esp_log.h"
#include "esp_event.h"
#include "nvs_flash.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/timers.h"
#include "lwip/inet.h"
#include <string.h>

static const char *TAG = "WIFI_MGR";

/* FreeRTOS event group to signal when we are connected */
static EventGroupHandle_t s_wifi_event_group;

/* Event bits */
#define WIFI_CONNECTED_BIT BIT0
#define WIFI_FAIL_BIT      BIT1

/* Retry timer */
static TimerHandle_t s_retry_timer;

/* 상태·시도 횟수는 이벤트 태스크와 타이머 태스크가 함께 고치므로 이 잠금 안에서만 바꾼다 */
static portMUX_TYPE s_state_lock = portMUX_INITIALIZER_UNLOCKED;

/* 한도를 넘긴 뒤의 재시도 간격 (초) — 마지막 값에서 머문다 */
static const uint8_t k_backoff_sec[] = {5, 10, 20, 30};

/* WiFi manager state */
static struct {
    wifi_status_t status;
    uint32_t retry_count;  /* 연속 실패 횟수 (연결되면 0). 한도 뒤에도 계속 시도하므로 u8 은 넘친다 */
    uint8_t max_retry;
    bool auto_connect;     /* false면 자동 연결/재시도 안 함 (미설정 대기 모드) */
    esp_netif_t *netif;
    char ip_address[16];
    /* 2.1.0~ SoftAP (센서 웹) — APSTA. 공유기 접속은 그대로 계속한다 */
    esp_netif_t *ap_netif;
    bool ap_on;
    uint8_t ap_clients;
    int last_reason;       /* 마지막 끊김 원인 (센서 웹 표시) */
} s_wifi_mgr = {
    .status = WIFI_STATUS_DISCONNECTED,
    .retry_count = 0,
    .max_retry = 5,
    .auto_connect = true,
    .netif = NULL,
    .ip_address = {0}
};

/**
 * @brief 한도 안에서의 재시도 간격 (끊김 원인별).
 *
 * 번호 대신 ESP-IDF 이름을 쓴다 — 예전 코드는 204/205 의 뜻을 바꿔 적어, 재연결 때 흔한
 * CONNECTION_FAIL(205)에 5초를 쉬었다 (베트남 현장 분석 2026-10-16, 현장판 3faf4b2 와 같은 수정).
 * 센서를 다시 꽂으면 AP 가 이전 접속을 정리하는 동안 1~2번 거절하므로 이런 일시적 거절은 1초 뒤 다시 시도한다.
 */
static uint32_t retry_delay_for_reason(int reason)
{
    switch (reason) {
        case WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT:
        case WIFI_REASON_HANDSHAKE_TIMEOUT:
        case WIFI_REASON_AUTH_EXPIRE:
        case WIFI_REASON_ASSOC_EXPIRE:
        case WIFI_REASON_CONNECTION_FAIL:
        case WIFI_REASON_ASSOC_COMEBACK_TIME_TOO_LONG:
            return 1;
        default:   /* NO_AP_FOUND(AP 꺼짐) 등 — 스캔 자체가 수 초 걸린다 */
            return 2;
    }
}

/**
 * @brief 시도 1회 실패를 기록하고 다음 시도를 예약한다. 멈추지 않는다.
 *        한도에 처음 닿는 순간 FAILED + WIFI_FAIL_BIT 를 올리고(이상 판정), 그 뒤로는 간격을 늘려 계속 시도한다.
 *        (이벤트 핸들러·타이머 태스크 공용, 블로킹 없음)
 */
static void wifi_note_failure(int reason)
{
    uint32_t count, delay_sec;
    bool just_failed = false;

    portENTER_CRITICAL(&s_state_lock);
    count = ++s_wifi_mgr.retry_count;
    if (count >= s_wifi_mgr.max_retry) {
        if (s_wifi_mgr.status != WIFI_STATUS_FAILED) {
            s_wifi_mgr.status = WIFI_STATUS_FAILED;
            just_failed = true;
        }
        uint32_t over = count - s_wifi_mgr.max_retry;     /* 한도 뒤 몇 번째 재시도인가 (0부터) */
        size_t n = sizeof(k_backoff_sec) / sizeof(k_backoff_sec[0]);
        delay_sec = k_backoff_sec[over < n ? over : n - 1];
    } else {
        s_wifi_mgr.status = WIFI_STATUS_CONNECTING;
        delay_sec = retry_delay_for_reason(reason);
    }
    /* SoftAP 에 접속자가 있으면 재시도를 늦춘다 — 공유기를 찾는 채널 검색이 SoftAP 채널을 흔들어 접속자가 끊긴다 */
    if (s_wifi_mgr.ap_on && s_wifi_mgr.ap_clients > 0 && delay_sec < 60) {
        delay_sec = 60;
    }
    if (reason > 0) {
        s_wifi_mgr.last_reason = reason;
    }
    portEXIT_CRITICAL(&s_state_lock);

    if (just_failed) {
        xEventGroupClearBits(s_wifi_event_group, WIFI_CONNECTED_BIT);
        xEventGroupSetBits(s_wifi_event_group, WIFI_FAIL_BIT);
        /* 이 줄의 앞부분은 설정 도구가 정규식으로 읽는다 (device.py WIFI_ATTEMPT_RE) — 바꾸지 말 것 */
        ESP_LOGE(TAG, "WiFi 연결 실패: %lu/%d회 시도 모두 실패 (마지막 원인 reason=%d) — 간격을 늘려 계속 재시도",
                 count, s_wifi_mgr.max_retry, reason);
    }
    if (count >= s_wifi_mgr.max_retry) {
        ESP_LOGW(TAG, "Will retry in %lu seconds (attempt %lu, 한도 %d회 초과 — 계속 시도)...",
                 delay_sec, count + 1, s_wifi_mgr.max_retry);
    } else {
        ESP_LOGW(TAG, "Will retry in %lu seconds (attempt %lu/%d)...",
                 delay_sec, count + 1, s_wifi_mgr.max_retry);
    }
    /* 타이머 1개를 재사용한다 — 겹쳐 예약돼도 1회만 돈다 */
    xTimerChangePeriod(s_retry_timer, pdMS_TO_TICKS(delay_sec * 1000), 0);
    xTimerStart(s_retry_timer, 0);
}

/**
 * @brief Timer callback for WiFi retry (runs in timer task, safe to call esp_wifi_connect)
 */
static void wifi_retry_timer_cb(TimerHandle_t xTimer)
{
    /* FAILED(한도 초과)여도 계속 시도한다. 상태는 FAILED 로 둔다 — 연결될 때까지 이상 표시를 유지 */
    ESP_LOGI(TAG, "Retrying connection (attempt %lu)...", s_wifi_mgr.retry_count + 1);
    esp_err_t err = esp_wifi_connect();
    if (err != ESP_OK) {
        /* 끊김 이벤트가 오지 않으므로 여기서 실패로 세고 다음 시도를 예약한다 */
        ESP_LOGW(TAG, "esp_wifi_connect 실패: %s", esp_err_to_name(err));
        wifi_note_failure(-1);
    }
}

/**
 * @brief WiFi event handler - must NOT block
 */
static void wifi_event_handler(void *arg, esp_event_base_t event_base,
                                int32_t event_id, void *event_data)
{
    if (event_base == WIFI_EVENT) {
        switch (event_id) {
            case WIFI_EVENT_STA_START:
                if (!s_wifi_mgr.auto_connect) {
                    /* 미설정 대기 모드: 자동 연결하지 않음 (스캔만 가능) */
                    ESP_LOGI(TAG, "WiFi started (대기 모드 — 자동 연결 안 함)");
                    break;
                }
                ESP_LOGI(TAG, "WiFi started, connecting... (attempt 1/%d)", s_wifi_mgr.max_retry);
                s_wifi_mgr.status = WIFI_STATUS_CONNECTING;
                if (esp_wifi_connect() != ESP_OK) {
                    wifi_note_failure(-1);
                }
                break;

            case WIFI_EVENT_STA_DISCONNECTED:
                {
                    wifi_event_sta_disconnected_t *event =
                        (wifi_event_sta_disconnected_t *)event_data;
                    ESP_LOGW(TAG, "Disconnected (reason: %d)", event->reason);

                    /* 자동 연결 모드가 아니면 재시도하지 않음 */
                    if (!s_wifi_mgr.auto_connect) {
                        s_wifi_mgr.status = WIFI_STATUS_DISCONNECTED;
                        break;
                    }
                    bool was_connected;
                    portENTER_CRITICAL(&s_state_lock);
                    was_connected = (s_wifi_mgr.status == WIFI_STATUS_CONNECTED);
                    if (was_connected) {
                        /* 연결돼 있다가 끊김: 처음부터 다시 센다. 상태를 내려야 is_connected() 가 거짓이 된다 */
                        s_wifi_mgr.retry_count = 0;
                        s_wifi_mgr.status = WIFI_STATUS_CONNECTING;
                    }
                    portEXIT_CRITICAL(&s_state_lock);
                    if (was_connected) {
                        ESP_LOGW(TAG, "WiFi 연결 끊김 — 재연결 시작 (짧은 간격 %d회, 그 뒤로도 계속)",
                                 s_wifi_mgr.max_retry);
                        s_wifi_mgr.ip_address[0] = '\0';
                        xEventGroupClearBits(s_wifi_event_group, WIFI_CONNECTED_BIT);
                    }
                    wifi_note_failure(event->reason);
                }
                break;

            case WIFI_EVENT_STA_CONNECTED:
                {
                    wifi_event_sta_connected_t *event =
                        (wifi_event_sta_connected_t *)event_data;
                    ESP_LOGI(TAG, "Connected to AP (SSID: %s, Channel: %d)",
                             event->ssid, event->channel);

                    wifi_ap_record_t ap_info;
                    if (esp_wifi_sta_get_ap_info(&ap_info) == ESP_OK) {
                        ESP_LOGI(TAG, "  RSSI: %d dBm", ap_info.rssi);
                    }
                }
                break;

            case WIFI_EVENT_AP_STACONNECTED:
                portENTER_CRITICAL(&s_state_lock);
                s_wifi_mgr.ap_clients++;
                portEXIT_CRITICAL(&s_state_lock);
                ESP_LOGW(TAG, "SoftAP 접속 (접속자 %u)", s_wifi_mgr.ap_clients);
                break;

            case WIFI_EVENT_AP_STADISCONNECTED:
                portENTER_CRITICAL(&s_state_lock);
                if (s_wifi_mgr.ap_clients > 0) s_wifi_mgr.ap_clients--;
                portEXIT_CRITICAL(&s_state_lock);
                ESP_LOGW(TAG, "SoftAP 접속 끊김 (접속자 %u)", s_wifi_mgr.ap_clients);
                break;

            default:
                break;
        }
    } else if (event_base == IP_EVENT) {
        if (event_id == IP_EVENT_STA_GOT_IP) {
            ip_event_got_ip_t *event = (ip_event_got_ip_t *)event_data;
            snprintf(s_wifi_mgr.ip_address, sizeof(s_wifi_mgr.ip_address),
                     IPSTR, IP2STR(&event->ip_info.ip));
            ESP_LOGI(TAG, "Got IP address: %s", s_wifi_mgr.ip_address);
            bool was_failed;
            uint32_t tries;
            portENTER_CRITICAL(&s_state_lock);
            was_failed = (s_wifi_mgr.status == WIFI_STATUS_FAILED);
            tries = s_wifi_mgr.retry_count;
            s_wifi_mgr.retry_count = 0;
            s_wifi_mgr.status = WIFI_STATUS_CONNECTED;
            portEXIT_CRITICAL(&s_state_lock);
            if (was_failed) {
                ESP_LOGW(TAG, "WiFi 연결 복구 — 이상 판정 뒤 계속 시도해 연결됨 (연속 실패 %lu회)", tries);
            }
            xTimerStop(s_retry_timer, 0);  // Cancel any pending retry
            xEventGroupClearBits(s_wifi_event_group, WIFI_FAIL_BIT);
            xEventGroupSetBits(s_wifi_event_group, WIFI_CONNECTED_BIT);
        }
    }
}

esp_err_t wifi_manager_init(const wifi_manager_config_t *config)
{
    if (!config || !config->ssid) {
        ESP_LOGE(TAG, "Invalid configuration");
        return ESP_ERR_INVALID_ARG;
    }

    ESP_LOGI(TAG, "Initializing WiFi manager...");

    /* Initialize NVS */
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_LOGW(TAG, "Erasing NVS flash...");
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Failed to initialize NVS: %s", esp_err_to_name(ret));
        return ret;
    }

    /* Initialize TCP/IP stack */
    ESP_ERROR_CHECK(esp_netif_init());

    /* Create default event loop */
    ESP_ERROR_CHECK(esp_event_loop_create_default());

    /* Create WiFi event group */
    s_wifi_event_group = xEventGroupCreate();
    if (!s_wifi_event_group) {
        ESP_LOGE(TAG, "Failed to create event group");
        return ESP_FAIL;
    }

    /* Create retry timer (one-shot) */
    s_retry_timer = xTimerCreate("wifi_retry", pdMS_TO_TICKS(1000),
                                  pdFALSE, NULL, wifi_retry_timer_cb);
    if (!s_retry_timer) {
        ESP_LOGE(TAG, "Failed to create retry timer");
        return ESP_FAIL;
    }

    /* Create default WiFi STA interface */
    s_wifi_mgr.netif = esp_netif_create_default_wifi_sta();
    if (!s_wifi_mgr.netif) {
        ESP_LOGE(TAG, "Failed to create netif");
        return ESP_FAIL;
    }

    /* Initialize WiFi with default config */
    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));

    /* Register event handlers */
    esp_event_handler_instance_t instance_any_id;
    esp_event_handler_instance_t instance_got_ip;
    ESP_ERROR_CHECK(esp_event_handler_instance_register(WIFI_EVENT,
                                                         ESP_EVENT_ANY_ID,
                                                         &wifi_event_handler,
                                                         NULL,
                                                         &instance_any_id));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(IP_EVENT,
                                                         IP_EVENT_STA_GOT_IP,
                                                         &wifi_event_handler,
                                                         NULL,
                                                         &instance_got_ip));

    /* Configure WiFi - follows ESP-IDF example order: mode -> config -> start */
    wifi_config_t wifi_config = {0};
    strncpy((char *)wifi_config.sta.ssid, config->ssid, sizeof(wifi_config.sta.ssid) - 1);
    if (config->password) {
        strncpy((char *)wifi_config.sta.password, config->password, sizeof(wifi_config.sta.password) - 1);
    }
    wifi_config.sta.threshold.authmode = WIFI_AUTH_WPA2_PSK;
    wifi_config.sta.sae_pwe_h2e = WPA3_SAE_PWE_BOTH;
    wifi_config.sta.sae_h2e_identifier[0] = '\0';
    wifi_config.sta.pmf_cfg.capable = true;
    wifi_config.sta.pmf_cfg.required = false;

    /* 이상 판정 한도 (처음 시도 포함, 1~10 — config_manager·Kconfig 와 같은 범위).
     * 한도를 넘겨도 재시도는 계속한다. 한도는 '언제 이상으로 알릴지' 만 정한다. */
    s_wifi_mgr.max_retry = (config->max_retry >= 1 && config->max_retry <= 10)
                           ? config->max_retry : 10;
    s_wifi_mgr.retry_count = 0;
    /* 자동 연결 여부 (미설정 대기 모드면 false로 들어옴) */
    s_wifi_mgr.auto_connect = config->auto_connect;

    /* ESP-IDF example order: set_mode -> set_config -> start */
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifi_config));
    ESP_ERROR_CHECK(esp_wifi_start());
    /* esp_wifi_connect() is called from STA_START event handler */

    /* Set TX power to maximum (20.5 dBm) for weak signal environments */
    int8_t tx_power = 84;  // 84 = 20.5 dBm (unit: 0.25 dBm)
    esp_wifi_set_max_tx_power(tx_power);
    esp_wifi_get_max_tx_power(&tx_power);
    ESP_LOGI(TAG, "WiFi TX power: %.2f dBm", tx_power * 0.25);

    ESP_LOGI(TAG, "WiFi manager initialized");
    ESP_LOGI(TAG, "Connecting to SSID: %s", config->ssid);

    return ESP_OK;
}

esp_err_t wifi_manager_deinit(void)
{
    ESP_LOGI(TAG, "Deinitializing WiFi manager...");

    if (s_retry_timer) {
        xTimerStop(s_retry_timer, 0);
        xTimerDelete(s_retry_timer, 0);
        s_retry_timer = NULL;
    }

    esp_err_t ret = esp_wifi_stop();
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Failed to stop WiFi: %s", esp_err_to_name(ret));
        return ret;
    }

    ret = esp_wifi_deinit();
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Failed to deinit WiFi: %s", esp_err_to_name(ret));
        return ret;
    }

    if (s_wifi_event_group) {
        vEventGroupDelete(s_wifi_event_group);
        s_wifi_event_group = NULL;
    }

    s_wifi_mgr.status = WIFI_STATUS_DISCONNECTED;
    ESP_LOGI(TAG, "WiFi manager deinitialized");

    return ESP_OK;
}

wifi_status_t wifi_manager_get_status(void)
{
    return s_wifi_mgr.status;
}

bool wifi_manager_is_connected(void)
{
    return (s_wifi_mgr.status == WIFI_STATUS_CONNECTED);
}

bool wifi_manager_has_failed(void)
{
    return (s_wifi_mgr.status == WIFI_STATUS_FAILED);
}

uint8_t wifi_manager_get_max_retry(void)
{
    return s_wifi_mgr.max_retry;
}

esp_err_t wifi_manager_get_ip_string(char *ip_str, size_t max_len)
{
    if (!ip_str || max_len < 16) {
        return ESP_ERR_INVALID_ARG;
    }

    if (!wifi_manager_is_connected()) {
        return ESP_ERR_INVALID_STATE;
    }

    strncpy(ip_str, s_wifi_mgr.ip_address, max_len - 1);
    ip_str[max_len - 1] = '\0';

    return ESP_OK;
}

esp_err_t wifi_manager_wait_for_connection(uint32_t timeout_ms)
{
    if (!s_wifi_event_group) {
        ESP_LOGE(TAG, "WiFi manager not initialized");
        return ESP_ERR_INVALID_STATE;
    }

    TickType_t timeout_ticks = (timeout_ms == 0) ? portMAX_DELAY : pdMS_TO_TICKS(timeout_ms);

    /* Wait for connection or failure */
    EventBits_t bits = xEventGroupWaitBits(s_wifi_event_group,
                                            WIFI_CONNECTED_BIT | WIFI_FAIL_BIT,
                                            pdFALSE,
                                            pdFALSE,
                                            timeout_ticks);

    if (bits & WIFI_CONNECTED_BIT) {
        ESP_LOGI(TAG, "Connected to AP successfully");
        return ESP_OK;
    } else if (bits & WIFI_FAIL_BIT) {
        ESP_LOGE(TAG, "Failed to connect to AP");
        return ESP_FAIL;
    } else {
        ESP_LOGW(TAG, "Connection timeout");
        return ESP_ERR_TIMEOUT;
    }
}

esp_err_t wifi_manager_scan_networks(uint16_t max_aps)
{
    ESP_LOGI(TAG, "Scanning for WiFi networks...");

    wifi_scan_config_t scan_config = {
        .ssid = NULL,
        .bssid = NULL,
        .channel = 0,
        .show_hidden = true
    };

    esp_err_t ret = esp_wifi_scan_start(&scan_config, true);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "WiFi scan failed: %s", esp_err_to_name(ret));
        return ret;
    }

    uint16_t ap_count = 0;
    esp_wifi_scan_get_ap_num(&ap_count);

    if (ap_count == 0) {
        ESP_LOGW(TAG, "No WiFi networks found!");
        ESP_LOGW(TAG, "Possible causes:");
        ESP_LOGW(TAG, "  1. No antenna connected");
        ESP_LOGW(TAG, "  2. Antenna switch set to wrong position");
        ESP_LOGW(TAG, "  3. WiFi hardware issue");
        return ESP_FAIL;
    }

    ESP_LOGI(TAG, "Found %d WiFi networks:", ap_count);

    if (max_aps > 0 && ap_count > max_aps) {
        ap_count = max_aps;
    }

    wifi_ap_record_t *ap_list = malloc(sizeof(wifi_ap_record_t) * ap_count);
    if (!ap_list) {
        ESP_LOGE(TAG, "Failed to allocate memory for AP list");
        return ESP_ERR_NO_MEM;
    }

    esp_wifi_scan_get_ap_records(&ap_count, ap_list);

    ESP_LOGI(TAG, "------------------------------------------------------------");
    ESP_LOGI(TAG, "%-32s  Channel  RSSI  Auth", "SSID");
    ESP_LOGI(TAG, "------------------------------------------------------------");

    for (int i = 0; i < ap_count; i++) {
        const char *auth_mode;
        switch (ap_list[i].authmode) {
            case WIFI_AUTH_OPEN: auth_mode = "OPEN"; break;
            case WIFI_AUTH_WEP: auth_mode = "WEP"; break;
            case WIFI_AUTH_WPA_PSK: auth_mode = "WPA"; break;
            case WIFI_AUTH_WPA2_PSK: auth_mode = "WPA2"; break;
            case WIFI_AUTH_WPA_WPA2_PSK: auth_mode = "WPA/WPA2"; break;
            case WIFI_AUTH_WPA3_PSK: auth_mode = "WPA3"; break;
            default: auth_mode = "Unknown"; break;
        }

        ESP_LOGI(TAG, "%-32s  %7d  %4d  %s",
                 (char *)ap_list[i].ssid,
                 ap_list[i].primary,
                 ap_list[i].rssi,
                 auth_mode);
    }

    ESP_LOGI(TAG, "------------------------------------------------------------");

    free(ap_list);
    return ESP_OK;
}

esp_err_t wifi_manager_scan_results(wifi_scan_result_t *results,
                                    uint16_t max_count, uint16_t *out_count)
{
    if (!results || max_count == 0 || !out_count) {
        return ESP_ERR_INVALID_ARG;
    }
    *out_count = 0;

    wifi_scan_config_t scan_config = {
        .ssid = NULL,
        .bssid = NULL,
        .channel = 0,
        .show_hidden = false
    };

    esp_err_t ret = esp_wifi_scan_start(&scan_config, true);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "스캔 실패: %s", esp_err_to_name(ret));
        return ret;
    }

    uint16_t ap_count = 0;
    esp_wifi_scan_get_ap_num(&ap_count);
    if (ap_count == 0) {
        return ESP_OK;  // 결과 0개 (정상)
    }

    wifi_ap_record_t *ap_list = malloc(sizeof(wifi_ap_record_t) * ap_count);
    if (!ap_list) {
        esp_wifi_clear_ap_list();
        return ESP_ERR_NO_MEM;
    }

    esp_wifi_scan_get_ap_records(&ap_count, ap_list);

    uint16_t n = (ap_count < max_count) ? ap_count : max_count;
    for (uint16_t i = 0; i < n; i++) {
        strncpy(results[i].ssid, (char *)ap_list[i].ssid, sizeof(results[i].ssid) - 1);
        results[i].ssid[sizeof(results[i].ssid) - 1] = '\0';
        results[i].rssi = ap_list[i].rssi;
        results[i].channel = ap_list[i].primary;
        results[i].authmode = (uint8_t)ap_list[i].authmode;
    }
    *out_count = n;

    free(ap_list);
    return ESP_OK;
}

esp_err_t wifi_manager_connect(const char *ssid, const char *password)
{
    if (!ssid || strlen(ssid) == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!s_wifi_event_group) {
        ESP_LOGE(TAG, "WiFi 매니저가 초기화되지 않음");
        return ESP_ERR_INVALID_STATE;
    }

    ESP_LOGI(TAG, "새 자격증명으로 재연결 시도 (SSID: %s)", ssid);

    /* 사용자가 실제 WiFi를 설정하므로 이제부터 자동 연결/재시도 활성화 */
    s_wifi_mgr.auto_connect = true;

    /* 진행 중인 재시도 타이머 중지 및 상태 초기화 */
    xTimerStop(s_retry_timer, 0);
    s_wifi_mgr.retry_count = 0;
    s_wifi_mgr.ip_address[0] = '\0';
    xEventGroupClearBits(s_wifi_event_group, WIFI_CONNECTED_BIT | WIFI_FAIL_BIT);

    /* 기존 연결 해제 (연결되어 있을 수 있음) */
    esp_wifi_disconnect();

    /* 새 설정 적용 */
    wifi_config_t wifi_config = {0};
    strncpy((char *)wifi_config.sta.ssid, ssid, sizeof(wifi_config.sta.ssid) - 1);
    if (password) {
        strncpy((char *)wifi_config.sta.password, password, sizeof(wifi_config.sta.password) - 1);
    }
    wifi_config.sta.threshold.authmode = WIFI_AUTH_OPEN;  // 오픈/암호화 모두 허용
    wifi_config.sta.sae_pwe_h2e = WPA3_SAE_PWE_BOTH;
    wifi_config.sta.pmf_cfg.capable = true;
    wifi_config.sta.pmf_cfg.required = false;

    esp_err_t ret = esp_wifi_set_config(WIFI_IF_STA, &wifi_config);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "WiFi 설정 적용 실패: %s", esp_err_to_name(ret));
        return ret;
    }

    s_wifi_mgr.status = WIFI_STATUS_CONNECTING;
    ret = esp_wifi_connect();
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "esp_wifi_connect 실패: %s", esp_err_to_name(ret));
        return ret;
    }

    return ESP_OK;
}

esp_err_t wifi_manager_get_rssi(int8_t *out_rssi)
{
    if (!out_rssi) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!wifi_manager_is_connected()) {
        return ESP_ERR_INVALID_STATE;
    }
    wifi_ap_record_t ap_info;
    esp_err_t ret = esp_wifi_sta_get_ap_info(&ap_info);
    if (ret == ESP_OK) {
        *out_rssi = ap_info.rssi;
    }
    return ret;
}

/* ---------------------------------------------------------------- SoftAP (2.1.0~, 센서 웹) */

esp_err_t wifi_manager_ap_start(const char *ssid, const char *password)
{
    if (!ssid || !password || strlen(password) < 8 || strlen(password) > 63) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!s_wifi_mgr.ap_netif) {
        s_wifi_mgr.ap_netif = esp_netif_create_default_wifi_ap();      /* 192.168.4.1, DHCP 서버 */
        if (!s_wifi_mgr.ap_netif) {
            return ESP_FAIL;
        }
    }
    wifi_config_t ap = { 0 };
    strlcpy((char *)ap.ap.ssid, ssid, sizeof(ap.ap.ssid));
    ap.ap.ssid_len = strlen(ssid);
    strlcpy((char *)ap.ap.password, password, sizeof(ap.ap.password));
    ap.ap.authmode = WIFI_AUTH_WPA2_PSK;
    ap.ap.max_connection = 2;
    ap.ap.pmf_cfg.required = false;
    wifi_ap_record_t cur;
    ap.ap.channel = (esp_wifi_sta_get_ap_info(&cur) == ESP_OK) ? cur.primary : 1;   /* 공유기와 같은 채널 */
    esp_err_t e = esp_wifi_set_mode(WIFI_MODE_APSTA);
    if (e == ESP_OK) {
        e = esp_wifi_set_config(WIFI_IF_AP, &ap);
    }
    if (e == ESP_OK) {
        portENTER_CRITICAL(&s_state_lock);
        s_wifi_mgr.ap_on = true;
        s_wifi_mgr.ap_clients = 0;
        portEXIT_CRITICAL(&s_state_lock);
        ESP_LOGW(TAG, "SoftAP 켬: %s (채널 %u, 192.168.4.1)", ssid, ap.ap.channel);
    }
    return e;
}

esp_err_t wifi_manager_ap_stop(void)
{
    if (!s_wifi_mgr.ap_on) {
        return ESP_OK;
    }
    esp_err_t e = esp_wifi_set_mode(WIFI_MODE_STA);
    portENTER_CRITICAL(&s_state_lock);
    s_wifi_mgr.ap_on = false;
    s_wifi_mgr.ap_clients = 0;
    portEXIT_CRITICAL(&s_state_lock);
    ESP_LOGW(TAG, "SoftAP 끔");
    return e;
}

bool wifi_manager_ap_on(void) { return s_wifi_mgr.ap_on; }
uint8_t wifi_manager_ap_clients(void) { return s_wifi_mgr.ap_on ? s_wifi_mgr.ap_clients : 0; }
int wifi_manager_last_reason(void) { return s_wifi_mgr.last_reason; }
