/**
 * @file softap_web.c
 * @brief SoftAP 센서 웹 — softap_web.h 참고. 새 코드는 모두 플래시에서 실행한다 (전용 IRAM 이 가득 참).
 */
#include "softap_web.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "cJSON.h"
#include "config_manager.h"
#include "esp_app_desc.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "mbedtls/base64.h"
#include "ota_update.h"
#include "sensor_streamer.h"
#include "wifi_manager.h"

static const char *TAG = "SOFTAP";

#define STA_FAIL_S        240      /* 공유기 접속 실패가 이만큼 이어지면 켬 — Wi-Fi 장기 미연결 재부팅(300초,
                                    * CONFIG_WIFI_RESTART_IF_DOWN_SEC)보다 먼저 켜야 한다. 켜지면 그 재부팅은 미뤄진다 */
#define NO_GATEWAY_S      600      /* 공유기는 됐는데 게이트웨이 구독이 이만큼 없으면 켬 (서버 모드) */
#define IDLE_OFF_S        60       /* 켤 이유가 없고 접속자도 없는 채로 이만큼 지나면 끔 */
#define AUTH_FAIL_MAX     5
#define AUTH_LOCK_S       300

extern const char index_html_start[] asm("_binary_index_html_start");
extern const char index_html_end[]   asm("_binary_index_html_end");

static softap_web_cfg_t s_cfg;
static SemaphoreHandle_t s_lock;
static char s_ssid[33];
static int64_t s_force_until_us;          /* 대시보드로 켠 시간의 끝 */
static const char *s_why;                 /* 지금 켜 둔 이유 (없으면 NULL) */
static uint32_t s_sta_down_s, s_no_gw_s, s_idle_s;
static uint32_t s_auth_fails;
static int64_t s_auth_locked_until_us;

static void lock(void)   { xSemaphoreTake(s_lock, portMAX_DELAY); }
static void unlock(void) { xSemaphoreGive(s_lock); }

/* lock 안에서 부른다: 지금 켜야 할 이유 */
static const char *reason_now(int64_t now)
{
    if (s_force_until_us > now) return "dashboard";
    if (s_sta_down_s >= STA_FAIL_S) return "sta_fail";
    if (s_cfg.server_mode && s_no_gw_s >= NO_GATEWAY_S) return "no_gateway";
    return NULL;
}

/* lock 안에서 부른다: 켜기·끄기 판단을 적용 */
static void apply(int64_t now, bool off_now)
{
    char pass[65];
    const char *why = reason_now(now);
    bool allowed = config_manager_softap_allowed();
    bool have_pass = config_manager_get_ap_pass(pass, sizeof(pass));
    bool on = wifi_manager_ap_on();
    uint8_t clients = wifi_manager_ap_clients();

    if (on && (!allowed || !have_pass)) {
        wifi_manager_ap_stop();
        s_why = NULL;
        return;
    }
    if (why && allowed && have_pass) {
        if (!on) {
            if (wifi_manager_ap_start(s_ssid, pass) == ESP_OK) {
                ESP_LOGW(TAG, "센서 웹 켬 (%s) — SSID %s, http://192.168.4.1", why, s_ssid);
            }
        }
        s_why = why;
        s_idle_s = 0;
        return;
    }
    if (!on) {
        s_why = NULL;
        return;
    }
    /* 켜져 있는데 이유가 없음: [끄기] 면 바로, 아니면 접속자가 없는 채로 60초 뒤 */
    if (off_now) {
        wifi_manager_ap_stop();
        s_why = NULL;
        ESP_LOGW(TAG, "센서 웹 끔 (대시보드)");
        return;
    }
    if (clients > 0) {
        s_idle_s = 0;
        return;
    }
    if (++s_idle_s >= IDLE_OFF_S) {
        wifi_manager_ap_stop();
        s_why = NULL;
        ESP_LOGW(TAG, "센서 웹 끔 (켜 둘 이유·접속자 없음 %d초)", IDLE_OFF_S);
    }
}

static void policy_task(void *arg)
{
    while (1) {
        vTaskDelay(pdMS_TO_TICKS(1000));
        bool sta = wifi_manager_is_connected();
        bool sub = s_cfg.subscribed ? s_cfg.subscribed() : false;
        lock();
        s_sta_down_s = sta ? 0 : s_sta_down_s + 1;
        s_no_gw_s = (!sta || sub) ? 0 : s_no_gw_s + 1;
        apply(esp_timer_get_time(), false);
        unlock();
    }
}

bool softap_web_active(void)
{
    return wifi_manager_ap_on() || wifi_manager_ap_clients() > 0;
}

void softap_web_status_json(char *buf, size_t len, bool compact)
{
    if (!s_lock) {                                   /* 시작 전 (USB 직결 모드 등) */
        snprintf(buf, len, compact ? "{\"on\":false,\"clients\":0,\"left_s\":0}" : "{\"on\":false,\"mode\":\"none\"}");
        return;
    }
    int64_t now = esp_timer_get_time();
    lock();
    bool on = wifi_manager_ap_on();
    int64_t left = s_force_until_us > now ? (s_force_until_us - now) / 1000000 : 0;
    const char *why = on ? s_why : NULL;
    unlock();
    char pass[65];
    bool pass_set = config_manager_get_ap_pass(pass, sizeof(pass));
    memset(pass, 0, sizeof(pass));
    if (compact) {                                   /* HELLO 용 — 짧게 */
        snprintf(buf, len, "{\"on\":%s,\"clients\":%u,\"left_s\":%lld}", on ? "true" : "false",
                 wifi_manager_ap_clients(), (long long)left);
        return;
    }
    snprintf(buf, len, "{\"on\":%s,\"clients\":%u,\"left_s\":%lld,\"why\":%s%s%s,\"ssid\":\"%s\",\"mode\":\"%s\","
             "\"pass_set\":%s}", on ? "true" : "false", wifi_manager_ap_clients(), (long long)left,
             why ? "\"" : "", why ? why : "null", why ? "\"" : "", s_ssid,
             config_manager_softap_allowed() ? "auto" : "off", pass_set ? "true" : "false");
}

int softap_web_handle_cmd(const char *json, size_t len, char *resp, size_t resp_len)
{
    if (!s_lock) {
        softap_web_status_json(resp, resp_len, false);
        return -1;
    }
    cJSON *req = cJSON_ParseWithLength(json, len);
    const cJSON *op = req ? cJSON_GetObjectItem(req, "op") : NULL;
    int code = 0;
    if (!cJSON_IsString(op)) {
        code = -1;
    } else if (strcmp(op->valuestring, "status") == 0) {
        code = 0;
    } else if (strcmp(op->valuestring, "on") == 0) {
        const cJSON *mins = cJSON_GetObjectItem(req, "minutes");
        const cJSON *pw = cJSON_GetObjectItem(req, "pass");
        int m = cJSON_IsNumber(mins) ? (int)mins->valuedouble : 10;
        char cur[65];
        if (m < 1 || m > 60) {
            code = -1;
        } else if (!config_manager_softap_allowed()) {
            code = -2;                                /* 현장 설정 끔 (WIPS) */
        } else {
            if (cJSON_IsString(pw)) {                 /* 게이트웨이가 만든 센서 비밀번호 — 없거나 바뀌었으면 저장 */
                size_t pl = strlen(pw->valuestring);
                if (pl < 8 || pl > 63) {
                    code = -1;
                } else if (!config_manager_get_ap_pass(cur, sizeof(cur)) || strcmp(cur, pw->valuestring) != 0) {
                    if (config_manager_set_ap_pass(pw->valuestring) == ESP_OK) {
                        ESP_LOGW(TAG, "SoftAP 비밀번호를 게이트웨이에서 받아 저장했습니다");
                        if (wifi_manager_ap_on()) {
                            wifi_manager_ap_stop();   /* 새 비밀번호로 다시 켠다 */
                        }
                    }
                }
                memset(cur, 0, sizeof(cur));
            }
            if (code == 0 && !config_manager_get_ap_pass(cur, sizeof(cur))) {
                code = -7;                            /* 비밀번호 없음 — 공통 기본값은 쓰지 않는다 */
            }
            memset(cur, 0, sizeof(cur));
            if (code == 0) {
                lock();
                s_force_until_us = esp_timer_get_time() + (int64_t)m * 60 * 1000000;
                apply(esp_timer_get_time(), false);
                unlock();
                ESP_LOGW(TAG, "대시보드에서 센서 웹 켜기 (%d분)", m);
            }
        }
    } else if (strcmp(op->valuestring, "off") == 0) {
        lock();
        s_force_until_us = 0;
        apply(esp_timer_get_time(), true);
        unlock();
    } else {
        code = -1;
    }
    cJSON_Delete(req);
    softap_web_status_json(resp, resp_len, false);
    return code;
}

/* ---------------------------------------------------------------- 웹 서버 */

static esp_err_t send_json(httpd_req_t *req, cJSON *o)
{
    char *t = cJSON_PrintUnformatted(o);
    cJSON_Delete(o);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    esp_err_t e = httpd_resp_sendstr(req, t ? t : "{}");
    free(t);
    return e;
}

static esp_err_t h_index(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    return httpd_resp_send(req, index_html_start, index_html_end - index_html_start - 1);
}

static const char *reset_text(esp_reset_reason_t r)
{
    switch (r) {
    case ESP_RST_POWERON: return "power-on";
    case ESP_RST_SW: return "software";
    case ESP_RST_PANIC: return "panic";
    case ESP_RST_INT_WDT: case ESP_RST_TASK_WDT: case ESP_RST_WDT: return "watchdog";
    case ESP_RST_BROWNOUT: return "brownout";
    case ESP_RST_DEEPSLEEP: return "deep-sleep";
    default: return "other";
    }
}

static esp_err_t h_status(httpd_req_t *req)
{
    cJSON *o = cJSON_CreateObject();
    uint8_t mac[6];
    esp_read_mac(mac, ESP_MAC_WIFI_STA);
    char macs[18], ip[16] = "", owner[32] = "", name[33] = "", ap[256];
    snprintf(macs, sizeof(macs), "%02x:%02x:%02x:%02x:%02x:%02x", mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    wifi_manager_get_ip_string(ip, sizeof(ip));
    config_manager_get_dev_name(name, sizeof(name));
    if (s_cfg.owner) s_cfg.owner(owner, sizeof(owner));

    cJSON *fw = cJSON_AddObjectToObject(o, "firmware");
    cJSON_AddStringToObject(fw, "version", esp_app_get_description()->version);
    cJSON_AddStringToObject(fw, "slot", ota_update_slot());
    cJSON_AddStringToObject(fw, "ota", ota_update_state_name());
    cJSON_AddStringToObject(o, "mac", macs);
    cJSON_AddStringToObject(o, "name", name);
    cJSON_AddNumberToObject(o, "uptime_s", (double)(esp_timer_get_time() / 1000000));
    cJSON_AddStringToObject(o, "reset_reason", reset_text(esp_reset_reason()));

    cJSON *w = cJSON_AddObjectToObject(o, "wifi");
    config_wifi_cred_t cred;
    if (config_manager_load_wifi(&cred) == ESP_OK) {
        cJSON_AddStringToObject(w, "ssid", cred.ssid);
        memset(cred.password, 0, sizeof(cred.password));
    }
    cJSON_AddBoolToObject(w, "connected", wifi_manager_is_connected());
    cJSON_AddStringToObject(w, "ip", ip);
    int8_t rssi = 0;
    if (wifi_manager_get_rssi(&rssi) == ESP_OK) cJSON_AddNumberToObject(w, "rssi", rssi);
    wifi_ap_record_t apr;
    if (esp_wifi_sta_get_ap_info(&apr) == ESP_OK) cJSON_AddNumberToObject(w, "channel", apr.primary);
    cJSON_AddNumberToObject(w, "last_reason", wifi_manager_last_reason());

    cJSON *g = cJSON_AddObjectToObject(o, "gateway");
    cJSON_AddBoolToObject(g, "subscribed", s_cfg.subscribed ? s_cfg.subscribed() : false);
    cJSON_AddStringToObject(g, "owner", owner);
    cJSON_AddStringToObject(g, "mode", s_cfg.server_mode ? "server" : "client");

    sensor_streamer_stats_t st;
    sensor_streamer_get_stats(&st);
    cJSON *t = cJSON_AddObjectToObject(o, "stream");
    cJSON_AddNumberToObject(t, "packets_built", st.packets_built);
    cJSON_AddNumberToObject(t, "packets_sent", st.packets_sent);
    cJSON_AddNumberToObject(t, "dropped", st.dropped);
    cJSON_AddNumberToObject(t, "send_errors", st.send_errors);
    cJSON_AddNumberToObject(t, "fifo_overrun", st.fifo_overrun);

    sensor_streamer_summary_t sm;
    if (sensor_streamer_get_summary(&sm)) {
        cJSON *m = cJSON_AddObjectToObject(o, "summary");
        static const char *ax[3] = { "x", "y", "z" };
        for (int a = 0; a < 3; a++) {
            cJSON *e = cJSON_AddObjectToObject(m, ax[a]);
            cJSON_AddNumberToObject(e, "rms_mg", (int)(sm.rms_mg[a] * 10) / 10.0);
            cJSON_AddNumberToObject(e, "peak_mg", (int)(sm.peak_mg[a] * 10) / 10.0);
        }
        cJSON_AddNumberToObject(m, "age_ms", sm.age_ms);
    }
    softap_web_status_json(ap, sizeof(ap), false);
    cJSON_AddItemToObject(o, "softap", cJSON_Parse(ap));
    return send_json(req, o);
}

static esp_err_t h_config(httpd_req_t *req)
{
    cJSON *o = cJSON_CreateObject();
    config_stream_t c;
    if (config_manager_load_stream(&c) == ESP_OK) {
        cJSON_AddNumberToObject(o, "rate_step", c.rate_step);
        cJSON_AddNumberToObject(o, "rate_hz", sensor_streamer_rate_hz(c.rate_step));
        cJSON_AddNumberToObject(o, "full_scale_g", c.full_scale_g);
        cJSON_AddStringToObject(o, "net_mode", c.net_mode == CONFIG_NET_MODE_SERVER ? "server" : "client");
        cJSON_AddNumberToObject(o, "port", c.server_port);
        cJSON_AddNumberToObject(o, "transport", c.transport);
        cJSON_AddNumberToObject(o, "read_mode", c.read_mode);
    }
    cJSON_AddBoolToObject(o, "led_on", config_manager_led_enabled());
    cJSON_AddStringToObject(o, "softap", config_manager_softap_allowed() ? "auto" : "off");
    return send_json(req, o);                         /* 비밀번호는 넣지 않는다 */
}

static esp_err_t h_cal(httpd_req_t *req)
{
    char cal[1024];
    cJSON *o = cJSON_CreateObject();
    if (config_manager_get_cal(cal, sizeof(cal))) {
        cJSON *c = cJSON_Parse(cal);
        if (c) cJSON_AddItemToObject(o, "cal", c);
        else cJSON_AddStringToObject(o, "cal", cal);
    } else {
        cJSON_AddNullToObject(o, "cal");
    }
    return send_json(req, o);
}

/* Basic admin:<ap_pass>. 5회 틀리면 5분 잠금 */
static bool authorized(httpd_req_t *req)
{
    int64_t now = esp_timer_get_time();
    lock();
    bool locked = s_auth_locked_until_us > now;
    unlock();
    if (locked) {
        httpd_resp_set_status(req, "429 Too Many Requests");
        httpd_resp_sendstr(req, "{\"error\":\"locked\"}");
        return false;
    }
    char hdr[160] = "", dec[100] = "", pass[65], want[80];
    size_t olen = 0;
    bool ok = false;
    if (httpd_req_get_hdr_value_str(req, "Authorization", hdr, sizeof(hdr)) == ESP_OK &&
        strncmp(hdr, "Basic ", 6) == 0 &&
        mbedtls_base64_decode((unsigned char *)dec, sizeof(dec) - 1, &olen, (const unsigned char *)hdr + 6,
                              strlen(hdr + 6)) == 0 &&
        config_manager_get_ap_pass(pass, sizeof(pass))) {
        dec[olen] = 0;
        snprintf(want, sizeof(want), "admin:%s", pass);
        ok = strcmp(dec, want) == 0;
        memset(pass, 0, sizeof(pass));
        memset(want, 0, sizeof(want));
    }
    memset(dec, 0, sizeof(dec));
    lock();
    if (ok) {
        s_auth_fails = 0;
    } else if (++s_auth_fails >= AUTH_FAIL_MAX) {
        s_auth_fails = 0;
        s_auth_locked_until_us = now + (int64_t)AUTH_LOCK_S * 1000000;
        ESP_LOGW(TAG, "센서 웹 인증 %d회 실패 — %d초 잠금", AUTH_FAIL_MAX, AUTH_LOCK_S);
    }
    unlock();
    if (!ok) {
        httpd_resp_set_status(req, "401 Unauthorized");
        httpd_resp_set_hdr(req, "WWW-Authenticate", "Basic realm=\"SHT-WVBS\"");
        httpd_resp_sendstr(req, "{\"error\":\"auth\"}");
    }
    return ok;
}

static esp_err_t h_identify(httpd_req_t *req)
{
    if (!authorized(req)) return ESP_OK;
    if (s_cfg.identify) s_cfg.identify(30);
    return httpd_resp_sendstr(req, "{\"ok\":true}");
}

static void reboot_later(void *arg)
{
    vTaskDelay(pdMS_TO_TICKS(500));
    esp_restart();
}

static esp_err_t h_reboot(httpd_req_t *req)
{
    if (!authorized(req)) return ESP_OK;
    httpd_resp_sendstr(req, "{\"ok\":true}");
    ESP_LOGW(TAG, "센서 웹에서 재시작");
    xTaskCreate(reboot_later, "reboot", 2048, NULL, 5, NULL);
    return ESP_OK;
}

esp_err_t softap_web_start(const softap_web_cfg_t *cfg)
{
    if (!cfg) return ESP_ERR_INVALID_ARG;
    s_cfg = *cfg;
    s_lock = xSemaphoreCreateMutex();
    uint8_t mac[6];
    esp_read_mac(mac, ESP_MAC_WIFI_STA);
    snprintf(s_ssid, sizeof(s_ssid), "SHT-WVBS-%02X%02X", mac[4], mac[5]);   /* 열화상 SHT-TIC-F0E938 과 같은 꼴 */

    httpd_config_t hc = HTTPD_DEFAULT_CONFIG();
    hc.max_open_sockets = 3;                          /* 소켓 10개 중 UDP·스트리머 몫을 남긴다 */
    hc.lru_purge_enable = true;
    hc.stack_size = 6144;
    hc.task_priority = 2;                             /* 측정·전송보다 낮게 */
    httpd_handle_t h = NULL;
    esp_err_t e = httpd_start(&h, &hc);
    if (e == ESP_OK) {
        const httpd_uri_t uris[] = {
            { .uri = "/",             .method = HTTP_GET,  .handler = h_index },
            { .uri = "/api/status",   .method = HTTP_GET,  .handler = h_status },
            { .uri = "/api/config",   .method = HTTP_GET,  .handler = h_config },
            { .uri = "/api/cal",      .method = HTTP_GET,  .handler = h_cal },
            { .uri = "/api/identify", .method = HTTP_POST, .handler = h_identify },
            { .uri = "/api/reboot",   .method = HTTP_POST, .handler = h_reboot },
        };
        for (size_t i = 0; i < sizeof(uris) / sizeof(uris[0]); i++) {
            httpd_register_uri_handler(h, &uris[i]);
        }
    } else {
        ESP_LOGE(TAG, "웹 서버 시작 실패: %s", esp_err_to_name(e));
    }
    if (xTaskCreate(policy_task, "softap", 3584, NULL, 2, NULL) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    char pass[65];
    bool have = config_manager_get_ap_pass(pass, sizeof(pass));
    memset(pass, 0, sizeof(pass));
    ESP_LOGI(TAG, "센서 웹 준비 — SoftAP %s (%s, 비밀번호 %s) · 공유기 쪽 http://<센서 IP>/", s_ssid,
             config_manager_softap_allowed() ? "자동" : "현장 설정으로 끔", have ? "있음" : "없음 — 게이트웨이가 넣을 때까지 켜지 않음");
    return e;
}
