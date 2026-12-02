/**
 * @file config_manager.h
 * @brief 디바이스 설정(WiFi 자격증명 등) 영구 저장 관리자
 *
 * NVS(Non-Volatile Storage, Flash ROM)에 WiFi SSID/비밀번호를
 * 저장/로드/초기화하는 기능을 제공합니다.
 *
 * 제품화 목적: 사용자가 PC 설정 툴로 WiFi를 입력하면 이 모듈을 통해
 * ROM에 저장되고, 재부팅 후에도 저장된 값으로 자동 연결됩니다.
 */

#ifndef CONFIG_MANAGER_H
#define CONFIG_MANAGER_H

#include "esp_err.h"
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* WiFi SSID/비밀번호 최대 길이 (802.11 규격 기준) */
#define CONFIG_MGR_SSID_MAX_LEN     32
#define CONFIG_MGR_PASSWORD_MAX_LEN 64

/**
 * @brief 저장된 WiFi 자격증명
 */
typedef struct {
    char ssid[CONFIG_MGR_SSID_MAX_LEN + 1];          /**< SSID (NULL 종료) */
    char password[CONFIG_MGR_PASSWORD_MAX_LEN + 1];  /**< 비밀번호 (NULL 종료) */
} config_wifi_cred_t;

/**
 * @brief 설정 관리자 초기화 (NVS 초기화)
 *
 * app_main 시작 시 1회 호출. wifi_manager가 별도로 nvs_flash_init을
 * 호출하더라도 중복 초기화는 안전하게 처리됩니다.
 *
 * @return ESP_OK 성공, 그 외 NVS 초기화 실패
 */
esp_err_t config_manager_init(void);

/**
 * @brief 저장된 WiFi 설정이 존재하는지 확인
 *
 * 첫 부팅(설정 없음) vs 정상 동작(설정 있음)을 판별하는 데 사용합니다.
 *
 * @return true: 저장된 SSID 있음, false: 없음
 */
bool config_manager_has_wifi(void);

/**
 * @brief WiFi 자격증명을 NVS(ROM)에 저장
 *
 * @param ssid     WiFi SSID (NULL 불가, 1~32바이트)
 * @param password WiFi 비밀번호 (NULL 가능=빈 문자열 처리, 0~64바이트)
 * @return ESP_OK 성공, ESP_ERR_INVALID_ARG 잘못된 인자, 그 외 NVS 오류
 */
esp_err_t config_manager_save_wifi(const char *ssid, const char *password);

/**
 * @brief NVS(ROM)에서 WiFi 자격증명을 로드
 *
 * @param cred 결과를 담을 구조체 포인터 (NULL 불가)
 * @return ESP_OK 성공, ESP_ERR_NVS_NOT_FOUND 저장된 값 없음, 그 외 NVS 오류
 */
esp_err_t config_manager_load_wifi(config_wifi_cred_t *cred);

/* ===================== 스트리밍 설정 ===================== */

#define CONFIG_MGR_IP_MAX_LEN  15   /* "255.255.255.255" */

/**
 * @brief 센서 데이터 무선 스트리밍 설정
 */
typedef struct {
    char     server_ip[CONFIG_MGR_IP_MAX_LEN + 1]; /**< 라즈베리파이 IP */
    uint16_t server_port;                          /**< 수신 포트 (기본 9001 — 센서 N = 900N) */
    uint8_t  rate_step;                            /**< 샘플레이트 단계 0~4 */
    uint8_t  transport;                            /**< 0=UDP, 1=TCP, 2=USB시리얼 */
    uint8_t  read_mode;                            /**< 0=폴링(자동), 1=인터럽트 */
    uint8_t  full_scale_g;                         /**< 측정 범위 2/4/8/16 (g) */
    uint8_t  net_mode;                             /**< 연결 방식 0=클라이언트(센서가 server_ip 로 보냄),
                                                    *   1=서버(server_port 에서 대기, 구독한 수집기에게 보냄) */
} config_stream_t;

#define CONFIG_NET_MODE_CLIENT  0
#define CONFIG_NET_MODE_SERVER  1
#define CONFIG_MGR_NAME_MAX_LEN 31

/**
 * @brief 스트리밍 설정이 저장되어 있는지 확인
 * @return true: server_ip 있음, false: 없음
 */
bool config_manager_has_stream(void);

/**
 * @brief 스트리밍 설정을 NVS에 저장
 * @param cfg 저장할 설정 (server_ip 필수)
 * @return ESP_OK 성공, ESP_ERR_INVALID_ARG 잘못된 인자, 그 외 NVS 오류
 */
esp_err_t config_manager_save_stream(const config_stream_t *cfg);

/**
 * @brief NVS에서 스트리밍 설정 로드
 * @param cfg 결과를 담을 구조체 (NULL 불가)
 * @return ESP_OK 성공, ESP_ERR_NVS_NOT_FOUND 없음, 그 외 NVS 오류
 */
esp_err_t config_manager_load_stream(config_stream_t *cfg);

/**
 * @brief 센서 이름 (NVS "dev_name", 설정툴이 넣는다 — 수집기 찾기 응답에 쓴다)
 * @return 이름이 있으면 true (out 에 복사), 없으면 false (out 은 빈 문자열)
 */
bool config_manager_get_dev_name(char *out, size_t len);

/* ===================== 상태 LED ===================== */

/**
 * @brief 상태 LED 를 켜도 되는지 (NVS "led_on")
 *
 * 키가 없으면 true — 엔지니어가 현장에서 상태를 바로 알 수 있게 기본은 켬이다 (SHT 공통 LED 규약).
 * 키가 0 이면 false: 암실 현장에서는 설정툴의 'LED 사용' 을 해제해 끈다.
 */
bool config_manager_led_enabled(void);

/**
 * @brief WiFi 연결 시도 한도 (NVS "wifi_retry", 처음 시도 포함)
 *
 * 1~10 이면 그 값, 키가 없거나 범위 밖이면 def(보통 CONFIG_WIFI_MAXIMUM_RETRY=10).
 * 한도까지 모두 실패하면 장치는 에러를 띄우고 설정을 중지한다.
 */
uint8_t config_manager_wifi_max_retry(uint8_t def);

/** @brief SoftAP 비밀번호 (NVS "ap_pass", 8~63자). 없거나 길이가 맞지 않으면 false — 2.1.0~ */
bool config_manager_get_ap_pass(char *out, size_t len);

/** @brief SoftAP 비밀번호 저장 (게이트웨이가 명령에 실어 보낸 것) */
esp_err_t config_manager_set_ap_pass(const char *pass);

/** @brief 현장 설정 NVS "softap" (1 자동·기본 / 0 끔 — WIPS 현장) */
bool config_manager_softap_allowed(void);

/** @brief 출하 보정 문자열 (NVS "cal", 게이트웨이가 넣음). 없으면 false */
bool config_manager_get_cal(char *out, size_t len);

/**
 * @brief 저장된 모든 설정 삭제 (공장 초기화)
 *
 * @return ESP_OK 성공, 그 외 NVS 오류
 */
esp_err_t config_manager_factory_reset(void);

#ifdef __cplusplus
}
#endif

#endif /* CONFIG_MANAGER_H */
