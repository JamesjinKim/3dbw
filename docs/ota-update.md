# Design: WiFi OTA 펌웨어 업데이트

- **Feature**: ota-update
- **작성일**: 2026-09-28
- **상태**: 검토 단계 (미구현) — **2026-12-01 대체됨**: 최신 계획은 `~/shinho/new-sht/design/OTA_펌웨어업데이트_기획.md` (진동·열화상 공통, 2026-11-16). 이 문서는 초기 검토 기록으로 남긴다.
- **관련 설계**: [[serial-streaming]], [[packet-protocol]]

## 1. 배경과 목표

지금은 펌웨어를 USB 시리얼로 유선 플래시한다. 센서를 여러 대 현장에 깔고 나면
업데이트 때마다 한 대씩 PC에 연결해야 하므로 운영이 어렵다.

**목표**: WiFi로 연결된 센서가 네트워크를 통해 새 펌웨어를 받아 스스로 교체하게 한다.
업데이트가 실패해도 센서가 먹통이 되지 않도록 이전 펌웨어로 자동 복귀하게 한다.

## 2. 현재 상태 (2026-09-28 확인)

| 항목 | 값 | OTA 관점 |
|------|----|----------|
| 칩 | ESP32-S3 (ESP-IDF) | OTA 기본 지원 (`esp_https_ota`, `esp_ota_ops`) |
| 파티션 | `CONFIG_PARTITION_TABLE_SINGLE_APP=y` | **펌웨어 자리가 1개라 OTA 불가** → 변경 필요 |
| 플래시 크기 (sdkconfig) | 2MB | 실제 모듈은 더 클 수 있음 → 확인 필요 |
| 배포 펌웨어 크기 | 약 850KB (`build-deploy/iis3dwb.bin`) | 2MB에서는 여유 약 110KB |
| 설정 저장 | NVS (0x9000) | 위치를 유지하면 설정 보존됨 |

## 3. OTA 동작 원리

### 3.1 두 개의 펌웨어 자리 (A/B 슬롯)

```
플래시
┌──────────────┬─────────┬──────────┬───────────────┬───────────────┐
│ bootloader   │ 파티션표 │ NVS/otadata │   ota_0 (A)   │   ota_1 (B)   │
└──────────────┴─────────┴──────────┴───────────────┴───────────────┘
                                         ▲ 지금 실행 중     ▲ 새 펌웨어를 여기에 씀
```

1. 센서는 지금 `ota_0`에서 돌고 있다.
2. 새 펌웨어를 WiFi로 받아 **실행 중이 아닌** `ota_1`에 쓴다. 실행 중인 펌웨어는 건드리지 않는다.
3. 다 받으면 검증(이미지 헤더·체크섬)한 후, `otadata`에 "다음 부팅은 ota_1"이라고 기록한다.
4. 재부팅 → 부트로더가 `otadata`를 보고 `ota_1`로 부팅한다.
5. 다음 업데이트는 반대로 `ota_0`에 쓴다. (A ↔ B 번갈아 사용)

다운로드 도중 전원이 꺼지거나 WiFi가 끊겨도 `otadata`가 바뀌기 전이므로
기존 펌웨어로 그대로 부팅된다.

### 3.2 롤백 (자동 복귀)

`CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE=y` 를 켜면:

1. 새 펌웨어는 처음 부팅될 때 **"검증 대기(PENDING_VERIFY)"** 상태다.
2. 새 펌웨어가 스스로 정상 동작을 확인한 후 `esp_ota_mark_app_valid_cancel_rollback()` 을 호출하면 확정된다.
3. 확정 전에 크래시·리셋되면 부트로더가 **이전 펌웨어로 되돌린다.**

**정상 판정 기준 (제안)**: WiFi 연결 성공 + IIS3DWB 센서 초기화 성공 + 첫 패킷 송신 성공.
조건을 못 채우면 `esp_ota_mark_app_invalid_rollback_and_reboot()` 으로 명시적으로 되돌린다.

## 4. 파티션 설계안

### 4.1 2MB 기준 (현재 sdkconfig)

기존 NVS 위치·크기(0x9000, 0x6000)를 **그대로 유지**해야 현장 센서의 설정이 보존된다.
ESP-IDF 기본 `partitions_two_ota.csv` 는 NVS를 0x4000으로 줄이므로 그대로 쓰지 않는다.

```csv
# Name,    Type, SubType, Offset,   Size
nvs,       data, nvs,     0x9000,   0x6000
phy_init,  data, phy,     0xf000,   0x1000
otadata,   data, ota,     0x10000,  0x2000
ota_0,     app,  ota_0,   0x20000,  0xF0000
ota_1,     app,  ota_1,   0x110000, 0xF0000
```

- 슬롯당 960KB. 현재 펌웨어 850KB → **여유 약 110KB로 빠듯함.**
- app 파티션은 64KB(0x10000) 정렬이 필요하다.

### 4.2 플래시가 4MB 이상인 경우

`esptool.py -p /dev/ttyACM0 flash_id` 로 실제 크기를 확인한다.
S3 모듈은 N8(8MB)·N16(16MB)이 흔하다. 4MB 이상이면 슬롯당 1.5MB 이상으로 잡을 수 있다.
이때 sdkconfig의 `CONFIG_ESPTOOLPY_FLASHSIZE` 도 실제 크기에 맞춰 바꾼다.

## 5. 업데이트 전달 방식

### 5.1 권장: 라즈베리파이가 배포, 센서가 받아감 (pull)

라즈베리파이는 이미 수집 서버로 같은 네트워크에 있으므로 펌웨어 서버 역할도 맡긴다.

```
[라즈베리파이]                          [센서들]
 HTTP 서버: /fw/iis3dwb.bin   ◀── GET ──  esp_https_ota()
            /fw/version.txt   ◀── GET ──  버전 비교
```

**업데이트 시작 방법 (택1 또는 병행)**

| 방식 | 설명 | 장단점 |
|------|------|--------|
| 부팅/주기 확인 | 부팅 시 또는 N시간마다 `version.txt` 확인, 새 버전이면 받음 | 구현 단순. 반영이 느림 |
| UDP 명령 | 라즈베리파이가 센서에 "업데이트" 명령 전송 | 원하는 시점·원하는 센서만 가능. 센서 쪽 명령 수신 코드 필요 |

### 5.2 대안: 센서가 HTTP 서버를 띄우고 PC에서 올림 (push)

`esp_http_server` 로 업로드 페이지를 제공. 센서마다 IP로 접속해야 해서 다수 운영에는 불리하다.

## 6. 구현 체크리스트

- [ ] 실제 플래시 크기 확인 (`esptool.py flash_id`)
- [ ] `partitions.csv` 작성 (4장), `CONFIG_PARTITION_TABLE_CUSTOM=y`
- [ ] `CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE=y`
- [ ] 펌웨어 버전 문자열 관리 (`PROJECT_VER` → `esp_app_get_description()->version`)
- [ ] OTA 수신 코드 (`esp_https_ota`) — 새 컴포넌트로 분리 (예: `components/ota_manager/`)
- [ ] 정상 판정 후 `esp_ota_mark_app_valid_cancel_rollback()` 호출
- [ ] OTA 중에는 스트리밍 중단 (메모리·WiFi 대역 충돌 방지)
- [ ] 라즈베리파이 쪽 펌웨어 배포 HTTP 서버 + (선택) 업데이트 명령 도구
- [ ] 설정툴의 유선 플래시 절차에 새 파티션 테이블·otadata 포함되도록 수정
- [ ] 시험: 정상 업데이트 / 다운로드 중 전원 차단 / 일부러 망가진 펌웨어로 롤백 확인

## 7. 주의사항

- **이미 배포된 센서는 한 번은 유선으로 다시 플래시해야 한다.**
  파티션 테이블은 OTA로 바꿀 수 없다. OTA 지원 펌웨어를 한 번 유선으로 넣은 뒤부터 무선 업데이트가 가능하다.
  → **대량 배포 전에 OTA를 넣는 것이 가장 좋다.**
- **NVS 위치·크기를 바꾸지 말 것.** 바꾸면 WiFi·서버IP 등 저장된 설정이 사라진다.
- **USB 시리얼 모드(`transport=2`) 센서**는 WiFi 설정이 없을 수 있어 WiFi OTA 대상이 아니다.
  대신 라즈베리파이에 USB로 연결돼 있으므로 **SSH로 라즈베리파이에 접속해 esptool로 원격 플래시**할 수 있다.
  (코드 변경 없이 지금도 가능)
- 보안: 내부망이면 초기엔 HTTP로 충분하다. 외부망이 섞이면 HTTPS + 펌웨어 서명
  (`CONFIG_SECURE_SIGNED_APPS_*`)을 검토한다.
- 펌웨어가 커지면 슬롯이 부족해진다. 2MB 구성이라면 빌드 크기를 주기적으로 확인한다
  (`idf.py size`).
