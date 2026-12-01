/**
 * @file ota_update.h
 * @brief 무선 펌웨어 업데이트 (OTA) · 자동 되돌림 — 펌웨어 2.0.0~
 *
 * 설계: new-sht/design/진동펌웨어_2.0.0_설계.md 4절. 열화상(SHT-TIC 0.5.0 src/ota.c)과 같은 구조다.
 *
 *  - 게이트웨이(sht-gw)가 구독 세션으로 `OTA <세션> {"op":"start", url, size, sha256, version}` 를 보내면
 *    (stream_link.c) 별도 태스크가 측정을 멈추고(pause 훅) HTTP 로 내려받아 안 쓰는 앱 칸에 쓴다.
 *    진동은 플래시 쓰기 중 캐시가 꺼져 26.7 kHz FIFO(19 ms)가 넘치므로 측정을 반드시 멈춘다.
 *  - 받은 바이트의 sha256 · 이미지 머리말(ESP 표지, ESP32-S3, 프로젝트 이름) · esp_ota_end 검증.
 *    하나라도 틀리면 부팅 칸을 바꾸지 않고 측정을 다시 시작한다(resume 훅).
 *  - 새 펌웨어로 처음 부팅하면 확정 대기. 호출자(main)가 조건(진동 칩 정상 + 게이트웨이 SUB)을 보고
 *    ota_update_confirm() 을 부른다. OTA_UPDATE_CONFIRM_S 안에 못 하면 이전 칸으로 되돌려 재부팅한다.
 */
#ifndef OTA_UPDATE_H
#define OTA_UPDATE_H

#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define OTA_UPDATE_CONFIRM_S 120

typedef struct {
    void (*pause)(void);    /**< 내려받기 전에: 측정·전송 정지 */
    void (*resume)(void);   /**< 실패·중단 뒤: 측정·전송 재개 (성공이면 재부팅하므로 부르지 않음) */
} ota_update_hooks_t;

/** 부팅 직후 1회: 확정 대기면 제한 시간 타이머, 직전 업데이트가 되돌려졌는지 확인 */
void ota_update_init(const ota_update_hooks_t *hooks);

/**
 * `OTA` 명령 처리 (JSON {"op":"start"|"status"|"abort", ...}).
 * resp 에 응답 JSON 을 쓰고 code 를 돌려준다: 0 받아들임 / -1 요청 오류 / -3 업데이트 중 /
 * -4 같은 버전 / -5 다운그레이드(allow_downgrade 필요) / -6 OTA 칸 없음. (열화상 규약과 같음)
 */
int  ota_update_handle(const char *json, size_t len, char *resp, size_t resp_len);

/** 마지막으로 가져간 뒤 상태가 바뀌었으면 상태 JSON 을 buf 에 쓰고 true (게이트웨이에 먼저 알림) */
bool ota_update_take_status(char *buf, size_t len);

/** 지금 상태 JSON (status 응답과 같은 내용) */
void ota_update_status_json(char *buf, size_t len);

/** 확정 조건을 만족했을 때 (main). 확정 대기가 아니면 아무것도 하지 않는다 */
void ota_update_confirm(void);

bool ota_update_pending(void);          /**< 새 펌웨어 확정 대기 중 */
bool ota_update_active(void);           /**< 내려받는 중·검증 중·재부팅 직전 (LED·측정 판정용) */
const char *ota_update_slot(void);      /**< 실행 중인 칸 "ota_0" / "ota_1" */
const char *ota_update_rollback_from(void); /**< 되돌려진 버전, 없으면 "" */
const char *ota_update_state_name(void);

#ifdef __cplusplus
}
#endif

#endif /* OTA_UPDATE_H */
