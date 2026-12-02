/**
 * @file softap_web.h
 * @brief SoftAP 센서 웹 (펌웨어 2.1.0~) — 엔지니어가 센서 한 대를 직접 보는 읽기 전용 화면
 *
 * 설계: new-sht/design/진동펌웨어_2.0.0_설계.md 5절 (2026-12-02 결정: 대시보드 버튼 + 자동).
 *
 * 켜는 조건 (어느 하나)
 *  - 게이트웨이 대시보드 [센서 웹 켜기] → 구독 세션의 `AP` 명령 (1~60분)
 *  - 공유기 접속 실패 4분 이어짐                       (why "sta_fail") — 300초 미연결 재부팅보다 먼저
 *  - 공유기에는 붙었는데 게이트웨이 구독이 10분 동안 없음 (why "no_gateway", 서버 모드)
 * 끄는 조건: 켜 둔 시간 끝 + 자동 조건 없음 + 접속자 없음 60초. 대시보드 [끄기] 는 자동 조건이 없으면 바로.
 * 켜지 않는 경우: 현장 설정 NVS softap=0 (WIPS 현장 — 명령도 거절) · 비밀번호(NVS ap_pass) 없음.
 *
 * 웹(공유기 쪽 IP 와 192.168.4.1 양쪽): GET / · /api/status · /api/config · /api/cal (인증 없음, 비밀번호는 내보내지 않음)
 *  POST /api/identify · /api/reboot (Basic admin / ap_pass, 5회 틀리면 5분 잠금). 설정 변경 API 는 없다.
 */
#ifndef SOFTAP_WEB_H
#define SOFTAP_WEB_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    bool server_mode;                     /**< 서버 모드 (게이트웨이 구독 없음 조건을 본다) */
    bool (*subscribed)(void);             /**< 지금 게이트웨이가 구독 중인가 */
    void (*owner)(char *buf, size_t len); /**< 구독 중인 게이트웨이 "IP:포트" (없으면 빈 문자열) */
    void (*identify)(uint32_t seconds);   /**< LED 로 센서 찾기 */
} softap_web_cfg_t;

/** 정책 태스크(1초)와 웹 서버 시작. WiFi 초기화 뒤에 부른다 */
esp_err_t softap_web_start(const softap_web_cfg_t *cfg);

/**
 * `AP` 명령 (JSON {"op":"on","minutes":10,"pass":"…"} · {"op":"off"} · {"op":"status"}).
 * resp 에 상태 JSON 을 쓰고 code 를 돌려준다: 0 · -1 요청 오류 · -2 현장 설정 끔 · -7 비밀번호 없음
 */
int  softap_web_handle_cmd(const char *json, size_t len, char *resp, size_t resp_len);

/** 상태 JSON (명령 응답·HELLO 공용): {"on","clients","left_s","why","ssid","mode","pass_set"} */
void softap_web_status_json(char *buf, size_t len, bool compact);

/** SoftAP 가 켜져 있거나 접속자가 있다 (Wi-Fi 장기 미연결 재부팅을 미룰 때) */
bool softap_web_active(void);

#ifdef __cplusplus
}
#endif

#endif /* SOFTAP_WEB_H */
