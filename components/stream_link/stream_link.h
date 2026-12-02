/**
 * @file stream_link.h
 * @brief 수집기와의 연결 관리 — 센서 찾기(브로드캐스트) 응답과 서버 모드 구독
 *
 * 두 연결 방식
 *   · 클라이언트 모드: 센서가 설정된 수집기 주소로 계속 보낸다 (sensor_streamer 가 처리).
 *                      이 모듈은 찾기 응답만 한다.
 *   · 서버 모드      : 센서는 대기 포트에서 기다리고, 수집기가 SUB 를 보내면 그 주소로
 *                      보낸다. 수집기는 KEEP 을 2초마다 보내고, 10초 동안 없거나 UNSUB 이
 *                      오면 전송을 멈추고 다시 대기한다. 수집기는 한 번에 한 대이며
 *                      "IP + 포트" 로 구분한다 (같은 주소의 재구독 = 세션 유지,
 *                      다른 주소 = 같은 PC 라도 BUSY, 넘겨받기는 SUB FORCE 로만).
 *
 * 메시지 (UDP, ASCII 한 줄, 앞머리 "WDAQ1 ")
 *   찾기  (브로드캐스트 → 포트 STREAM_LINK_DISCOVERY_PORT, 두 모드 모두 응답)
 *     → WDAQ1 DISCOVER
 *     ← WDAQ1 HELLO {"mac":..,"name":..,"ip":..,"mode":"server"|"client","port":..,
 *                     "dest":..,"fw":..,"rate_step":..,"fs":..,"busy":..,"proto":1}
 *   구독  (서버 모드, 센서의 대기 포트로. 데이터는 이 요청을 보낸 주소·포트로 간다)
 *     → WDAQ1 SUB              ← WDAQ1 OK <세션> <유지주기ms> <시간초과ms>
 *                              ← WDAQ1 BUSY <사용 중인 수집기 IP:포트>
 *     → WDAQ1 SUB FORCE        (관리용) 다른 수집기의 세션을 넘겨받는다
 *     → WDAQ1 KEEP <세션>      ← WDAQ1 OK <세션>  |  WDAQ1 GONE (세션 없음 → 다시 SUB)
 *     → WDAQ1 UNSUB <세션>     ← WDAQ1 BYE
 *   무선 펌웨어 업데이트 (2.0.0~, 세션 주인만 — ota_update.h)
 *     → WDAQ1 OTA <세션> {"op":"start"|"status"|"abort", ...}
 *     ← WDAQ1 OTA-OK <세션> {..}  |  WDAQ1 OTA-ERR <세션> <code> {..}  |  WDAQ1 OTA-ST {상태}
 *     ← WDAQ1 OTA-ST {상태}       (진행이 바뀔 때마다 먼저 보냄 — 잃을 수 있어 수집기가 status 도 묻는다)
 *   HELLO 에 더한 항목 (2.0.0~): "slot", "pending", "rollback_from", "ota" · (2.1.0~) "ap":{"on","clients","left_s"}
 *   센서 웹 SoftAP (2.1.0~, 세션 주인만 — softap_web.h)
 *     → WDAQ1 AP <세션> {"op":"on","minutes":10,"pass":"…"} | {"op":"off"} | {"op":"status"}
 *     ← WDAQ1 AP-ST {상태}  |  WDAQ1 AP-ERR <세션> <code> {상태}   (-1 요청 오류 · -2 현장 설정 끔 · -7 비밀번호 없음)
 *
 * 데이터 패킷은 클라이언트 모드와 똑같은 v2 형식이다. 세션마다 seq 는 0 부터 시작한다.
 */
#ifndef STREAM_LINK_H
#define STREAM_LINK_H

#include <stdint.h>
#include <stdbool.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define STREAM_LINK_DISCOVERY_PORT 9000
#define STREAM_LINK_KEEPALIVE_MS   2000
#define STREAM_LINK_TIMEOUT_MS     10000

typedef struct {
    bool     server_mode;     /**< true=서버 모드 (구독 처리), false=클라이언트 (찾기 응답만) */
    const char *name;         /**< 센서 이름 (NVS dev_name, 없으면 빈 문자열) */
    uint16_t port;            /**< 서버: 대기 포트 / 클라이언트: 보내는 수집기 포트 */
    const char *dest_ip;      /**< 클라이언트: 보내는 수집기 IP (찾기 응답용) */
    uint8_t  rate_step;
    uint8_t  full_scale_g;
} stream_link_config_t;

/** 링크 태스크 시작 (WiFi 연결 후, sensor_streamer_start() 다음에 부른다) */
esp_err_t stream_link_start(const stream_link_config_t *cfg);

/** 지금 구독 중인 수집기가 있는가 (서버 모드) */
bool stream_link_has_subscriber(void);

/** 구독 중인 수집기 "IP:포트" (없으면 빈 문자열) — 센서 웹 표시 */
void stream_link_owner(char *buf, size_t len);

/** 스트리머를 다시 시작한 뒤 구독 중이면 같은 수집기로 보내게 한다 (OTA 실패 뒤 측정 재개) */
void stream_link_reapply_dest(void);

#ifdef __cplusplus
}
#endif

#endif /* STREAM_LINK_H */
