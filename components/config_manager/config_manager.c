/**
 * @file config_manager.c
 * @brief 디바이스 설정 영구 저장 관리자 구현 (NVS 기반)
 */

#include "config_manager.h"
#include <string.h>
#include "nvs_flash.h"
#include "nvs.h"
#include "esp_log.h"

static const char *TAG = "CONFIG_MGR";

/* NVS 네임스페이스 및 키 */
#define NVS_NAMESPACE   "devcfg"
#define NVS_KEY_SSID    "wifi_ssid"
#define NVS_KEY_PASS    "wifi_pass"
/* 스트리밍 설정 키 */
#define NVS_KEY_SRV_IP   "srv_ip"
#define NVS_KEY_SRV_PORT "srv_port"
#define NVS_KEY_RATE     "stream_rate"
#define NVS_KEY_TRANSP   "transport"
#define NVS_KEY_READMODE "read_mode"
#define NVS_KEY_FULLSCALE "full_scale_g"
/* 상태 LED 사용 여부 — 없으면 켬 (SHT 공통 LED 규약, 2026-11-09). 암실 현장은 설정툴에서 0 으로 끈다 */
#define NVS_KEY_LED      "led_on"
#define NVS_KEY_WIFI_RETRY "wifi_retry"
/* 연결 방식 0=클라이언트 1=서버 — 없으면 클라이언트 (기존 장치 그대로) */
#define NVS_KEY_NET_MODE "net_mode"
#define NVS_KEY_DEV_NAME "dev_name"
/* 2.1.0~ SoftAP 센서 웹: 센서별 비밀번호(게이트웨이가 만들어 넣음) · 현장 설정(1 자동, 0 끔) · 출하 보정(게이트웨이가 넣은 문자열) */
#define NVS_KEY_AP_PASS  "ap_pass"
#define NVS_KEY_SOFTAP   "softap"
#define NVS_KEY_CAL      "cal"

esp_err_t config_manager_init(void)
{
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        // NVS 파티션이 손상되었거나 버전이 바뀐 경우 → 지우고 재초기화
        ESP_LOGW(TAG, "NVS 파티션 재초기화 필요 (%s)", esp_err_to_name(ret));
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "NVS 초기화 실패: %s", esp_err_to_name(ret));
        return ret;
    }
    ESP_LOGI(TAG, "설정 관리자 초기화 완료");
    return ESP_OK;
}

bool config_manager_has_wifi(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &h) != ESP_OK) {
        return false;  // 네임스페이스 자체가 없으면 저장된 설정 없음
    }

    size_t len = 0;
    esp_err_t ret = nvs_get_str(h, NVS_KEY_SSID, NULL, &len);
    nvs_close(h);

    // SSID 키가 존재하고 길이가 1 이상(빈 문자열 제외)이면 설정 있음
    return (ret == ESP_OK && len > 1);
}

esp_err_t config_manager_save_wifi(const char *ssid, const char *password)
{
    if (ssid == NULL || strlen(ssid) == 0 || strlen(ssid) > CONFIG_MGR_SSID_MAX_LEN) {
        ESP_LOGE(TAG, "잘못된 SSID");
        return ESP_ERR_INVALID_ARG;
    }
    if (password == NULL) {
        password = "";  // 오픈 네트워크 허용
    }
    if (strlen(password) > CONFIG_MGR_PASSWORD_MAX_LEN) {
        ESP_LOGE(TAG, "비밀번호가 너무 깁니다");
        return ESP_ERR_INVALID_ARG;
    }

    nvs_handle_t h;
    esp_err_t ret = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "NVS 열기 실패: %s", esp_err_to_name(ret));
        return ret;
    }

    ret = nvs_set_str(h, NVS_KEY_SSID, ssid);
    if (ret == ESP_OK) {
        ret = nvs_set_str(h, NVS_KEY_PASS, password);
    }
    if (ret == ESP_OK) {
        ret = nvs_commit(h);  // 실제 Flash에 기록 (커밋 필수)
    }
    nvs_close(h);

    if (ret == ESP_OK) {
        ESP_LOGI(TAG, "WiFi 설정 저장 완료 (SSID: %s)", ssid);
    } else {
        ESP_LOGE(TAG, "WiFi 설정 저장 실패: %s", esp_err_to_name(ret));
    }
    return ret;
}

esp_err_t config_manager_load_wifi(config_wifi_cred_t *cred)
{
    if (cred == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    nvs_handle_t h;
    esp_err_t ret = nvs_open(NVS_NAMESPACE, NVS_READONLY, &h);
    if (ret != ESP_OK) {
        return ESP_ERR_NVS_NOT_FOUND;  // 저장된 설정 없음
    }

    size_t ssid_len = sizeof(cred->ssid);
    ret = nvs_get_str(h, NVS_KEY_SSID, cred->ssid, &ssid_len);
    if (ret != ESP_OK) {
        nvs_close(h);
        return ret;
    }

    size_t pass_len = sizeof(cred->password);
    ret = nvs_get_str(h, NVS_KEY_PASS, cred->password, &pass_len);
    if (ret == ESP_ERR_NVS_NOT_FOUND) {
        // 비밀번호 키가 없으면 오픈 네트워크로 간주
        cred->password[0] = '\0';
        ret = ESP_OK;
    }
    nvs_close(h);

    if (ret == ESP_OK) {
        ESP_LOGI(TAG, "WiFi 설정 로드 완료 (SSID: %s)", cred->ssid);
    }
    return ret;
}

/* ===================== 스트리밍 설정 ===================== */

bool config_manager_has_stream(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &h) != ESP_OK) {
        return false;
    }
    /* 시리얼(USB 직결) 모드는 서버 IP를 쓰지 않으므로 IP 유무로 판단하면 안 된다.
     * PC 툴이 빈 IP를 기록하면 1바이트(NUL)로 저장되어 설정이 없다고 오판한다. */
    uint8_t transport = 0, net_mode = 0;
    bool serial = (nvs_get_u8(h, NVS_KEY_TRANSP, &transport) == ESP_OK && transport == 2);
    /* 서버 모드도 수신 IP 를 쓰지 않는다 (수집기가 구독해 올 때 주소를 안다) */
    bool server = (nvs_get_u8(h, NVS_KEY_NET_MODE, &net_mode) == ESP_OK
                   && net_mode == CONFIG_NET_MODE_SERVER);

    size_t len = 0;
    esp_err_t ret = nvs_get_str(h, NVS_KEY_SRV_IP, NULL, &len);
    nvs_close(h);

    if (serial || server) {
        return true;  // 시리얼·서버 모드는 IP와 무관하게 설정됨
    }
    return (ret == ESP_OK && len > 1);  // WiFi 모드/구형 디바이스: IP 문자열이 있어야 설정됨
}

esp_err_t config_manager_save_stream(const config_stream_t *cfg)
{
    if (cfg == NULL) {
        ESP_LOGE(TAG, "잘못된 스트리밍 설정 (NULL)");
        return ESP_ERR_INVALID_ARG;
    }
    /* 시리얼(USB 직결, transport==2) 모드는 서버 IP가 없는 것이 정상이다.
     * has_stream 판정과 같은 규칙을 써서, 빈 IP를 거부하지 않는다. */
    if ((cfg->transport != 2 && cfg->net_mode != CONFIG_NET_MODE_SERVER && strlen(cfg->server_ip) == 0) ||
        strlen(cfg->server_ip) > CONFIG_MGR_IP_MAX_LEN) {
        ESP_LOGE(TAG, "잘못된 스트리밍 설정 (server_ip)");
        return ESP_ERR_INVALID_ARG;
    }
    if (cfg->rate_step > 4) {
        ESP_LOGE(TAG, "rate_step 범위 초과 (0~4)");
        return ESP_ERR_INVALID_ARG;
    }

    nvs_handle_t h;
    esp_err_t ret = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h);
    if (ret != ESP_OK) {
        return ret;
    }

    ret = nvs_set_str(h, NVS_KEY_SRV_IP, cfg->server_ip);
    if (ret == ESP_OK) ret = nvs_set_u16(h, NVS_KEY_SRV_PORT, cfg->server_port);
    if (ret == ESP_OK) ret = nvs_set_u8(h, NVS_KEY_RATE, cfg->rate_step);
    if (ret == ESP_OK) ret = nvs_set_u8(h, NVS_KEY_TRANSP, cfg->transport);
    if (ret == ESP_OK) ret = nvs_set_u8(h, NVS_KEY_READMODE, cfg->read_mode);
    if (ret == ESP_OK) ret = nvs_set_u8(h, NVS_KEY_FULLSCALE, cfg->full_scale_g);
    if (ret == ESP_OK) ret = nvs_set_u8(h, NVS_KEY_NET_MODE, cfg->net_mode);
    if (ret == ESP_OK) ret = nvs_commit(h);
    nvs_close(h);

    if (ret == ESP_OK) {
        ESP_LOGI(TAG, "스트리밍 설정 저장 (서버 %s:%u, rate=%u, %s)",
                 cfg->server_ip, cfg->server_port, cfg->rate_step,
                 cfg->transport ? "TCP" : "UDP");
    } else {
        ESP_LOGE(TAG, "스트리밍 설정 저장 실패: %s", esp_err_to_name(ret));
    }
    return ret;
}

esp_err_t config_manager_load_stream(config_stream_t *cfg)
{
    if (cfg == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    nvs_handle_t h;
    esp_err_t ret = nvs_open(NVS_NAMESPACE, NVS_READONLY, &h);
    if (ret != ESP_OK) {
        return ESP_ERR_NVS_NOT_FOUND;
    }

    if (nvs_get_u8(h, NVS_KEY_NET_MODE, &cfg->net_mode) != ESP_OK
        || cfg->net_mode > CONFIG_NET_MODE_SERVER) {
        cfg->net_mode = CONFIG_NET_MODE_CLIENT;  // 키가 없는 기존 장치는 클라이언트
    }
    size_t ip_len = sizeof(cfg->server_ip);
    ret = nvs_get_str(h, NVS_KEY_SRV_IP, cfg->server_ip, &ip_len);
    if (ret != ESP_OK) {
        if (cfg->net_mode != CONFIG_NET_MODE_SERVER) {
            nvs_close(h);
            return ret;
        }
        cfg->server_ip[0] = '\0';               // 서버 모드는 수신 IP 가 없어도 된다
    }
    /* 나머지 값은 없으면 기본값 적용 */
    if (nvs_get_u16(h, NVS_KEY_SRV_PORT, &cfg->server_port) != ESP_OK) {
        cfg->server_port = 9001;  // 센서 1 = 9001 (설정툴·수집기 기본값과 같게)
    }
    if (nvs_get_u8(h, NVS_KEY_RATE, &cfg->rate_step) != ESP_OK) {
        cfg->rate_step = 0;  // 기본 1kHz
    }
    if (nvs_get_u8(h, NVS_KEY_TRANSP, &cfg->transport) != ESP_OK) {
        cfg->transport = 0;  // 기본 UDP
    }
    if (nvs_get_u8(h, NVS_KEY_READMODE, &cfg->read_mode) != ESP_OK) {
        cfg->read_mode = 0;  // 기본 폴링(자동)
    }
    /* 구형 디바이스 NVS에는 이 키가 없다. 없으면 기존 빌드타임 기본값과
     * 같은 ±4g로 채워 동작이 바뀌지 않게 한다. 0으로 두면 감도 계산이 깨진다. */
    if (nvs_get_u8(h, NVS_KEY_FULLSCALE, &cfg->full_scale_g) != ESP_OK) {
        cfg->full_scale_g = 4;
    }
    nvs_close(h);

    /* 이 줄의 형식은 설정툴이 정규식으로 읽는다 — 바꾸지 말 것. 연결 방식은 따로 찍는다. */
    ESP_LOGI(TAG, "스트리밍 설정 로드 (서버 %s:%u, rate=%u, transport=%u, fs=±%ug)",
             cfg->server_ip[0] ? cfg->server_ip : "-", cfg->server_port, cfg->rate_step,
             cfg->transport, cfg->full_scale_g);
    ESP_LOGI(TAG, "연결 방식 로드 (net_mode=%u: %s)", cfg->net_mode,
             cfg->net_mode == CONFIG_NET_MODE_SERVER ? "서버 — 수집기 구독 대기" : "클라이언트 — 센서가 보냄");
    return ESP_OK;
}

bool config_manager_get_dev_name(char *out, size_t len)
{
    if (!out || len == 0) return false;
    out[0] = '\0';
    nvs_handle_t h;
    if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &h) != ESP_OK) return false;
    size_t n = len;
    esp_err_t ret = nvs_get_str(h, NVS_KEY_DEV_NAME, out, &n);
    nvs_close(h);
    if (ret != ESP_OK) {
        out[0] = '\0';
        return false;
    }
    return out[0] != '\0';
}

/* ===================== 상태 LED ===================== */

bool config_manager_led_enabled(void)
{
    uint8_t on = 1;
    nvs_handle_t h;
    if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &h) == ESP_OK) {
        if (nvs_get_u8(h, NVS_KEY_LED, &on) != ESP_OK) on = 1;
        nvs_close(h);
    }
    return on != 0;
}

uint8_t config_manager_wifi_max_retry(uint8_t def)
{
    uint8_t v = 0;
    nvs_handle_t h;
    if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &h) == ESP_OK) {
        if (nvs_get_u8(h, NVS_KEY_WIFI_RETRY, &v) != ESP_OK) v = 0;
        nvs_close(h);
    }
    if (v >= 1 && v <= 10) return v;
    return (def >= 1 && def <= 10) ? def : 10;
}

static bool get_str(const char *key, char *out, size_t len)
{
    nvs_handle_t h;
    if (!out || len == 0 || nvs_open(NVS_NAMESPACE, NVS_READONLY, &h) != ESP_OK) {
        return false;
    }
    size_t l = len;
    esp_err_t e = nvs_get_str(h, key, out, &l);
    nvs_close(h);
    if (e != ESP_OK) {
        out[0] = '\0';
        return false;
    }
    return out[0] != '\0';
}

bool config_manager_get_ap_pass(char *out, size_t len)
{
    if (!get_str(NVS_KEY_AP_PASS, out, len)) {
        return false;
    }
    size_t n = strlen(out);
    return n >= 8 && n <= 63;                     /* WPA2 비밀번호 길이 */
}

esp_err_t config_manager_set_ap_pass(const char *pass)
{
    size_t n = pass ? strlen(pass) : 0;
    if (n < 8 || n > 63) {
        return ESP_ERR_INVALID_ARG;
    }
    nvs_handle_t h;
    esp_err_t e = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h);
    if (e != ESP_OK) {
        return e;
    }
    e = nvs_set_str(h, NVS_KEY_AP_PASS, pass);
    if (e == ESP_OK) {
        e = nvs_commit(h);
    }
    nvs_close(h);
    return e;
}

bool config_manager_softap_allowed(void)
{
    uint8_t v = 1;
    nvs_handle_t h;
    if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &h) == ESP_OK) {
        if (nvs_get_u8(h, NVS_KEY_SOFTAP, &v) != ESP_OK) v = 1;
        nvs_close(h);
    }
    return v != 0;
}

bool config_manager_get_cal(char *out, size_t len)
{
    return get_str(NVS_KEY_CAL, out, len);
}

esp_err_t config_manager_factory_reset(void)
{
    nvs_handle_t h;
    esp_err_t ret = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h);
    if (ret != ESP_OK) {
        // 네임스페이스가 없으면 이미 초기 상태
        return ESP_OK;
    }

    ret = nvs_erase_all(h);  // devcfg 네임스페이스 전체 삭제
    if (ret == ESP_OK) {
        ret = nvs_commit(h);
    }
    nvs_close(h);

    if (ret == ESP_OK) {
        ESP_LOGW(TAG, "공장 초기화 완료 — 모든 설정 삭제됨");
    } else {
        ESP_LOGE(TAG, "공장 초기화 실패: %s", esp_err_to_name(ret));
    }
    return ret;
}
