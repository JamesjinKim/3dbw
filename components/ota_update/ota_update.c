/**
 * @file ota_update.c
 * @brief 무선 펌웨어 업데이트 — ota_update.h 참고. 새 코드는 모두 플래시에서 실행한다 (전용 IRAM 이 가득 참).
 */
#include "ota_update.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "cJSON.h"
#include "esp_app_desc.h"
#include "esp_app_format.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "mbedtls/sha256.h"

static const char *TAG = "OTA";

#define OTA_TASK_STACK      8192
#define OTA_TASK_PRIO       3
#define OTA_CHUNK           4096
#define OTA_HTTP_TIMEOUT_MS 15000
#define OTA_HEAD_LEN        (sizeof(esp_image_header_t) + sizeof(esp_image_segment_header_t) + sizeof(esp_app_desc_t))

typedef enum { ST_IDLE, ST_DOWNLOADING, ST_VERIFYING, ST_REBOOTING, ST_FAILED } ota_st_t;
static const char *const ST_NAME[] = { "idle", "downloading", "verifying", "rebooting", "failed" };

static SemaphoreHandle_t s_lock;
static ota_update_hooks_t s_hooks;
static struct {
    ota_st_t state;
    int      pct;               /* 10% 단위, 없으면 -1 */
    char     error[24];         /* download_failed · sha256_mismatch · image_mismatch · write_failed · aborted */
    char     detail[64];
    uint32_t gen;
    uint32_t taken;
    bool     busy;
    bool     abort;
} s = { .pct = -1 };

static bool s_pending;
static char s_rollback_from[32];
static char s_slot[17] = "?";
static esp_timer_handle_t s_confirm_timer;

typedef struct {
    char url[256];
    uint32_t size;
    uint8_t sha[32];
    char version[32];
} job_t;

static void lock(void)   { xSemaphoreTake(s_lock, portMAX_DELAY); }
static void unlock(void) { xSemaphoreGive(s_lock); }

static void ensure_init(void)
{
    if (!s_lock) {
        s_lock = xSemaphoreCreateMutex();
    }
}

static void set_state(ota_st_t st, int pct, const char *err, const char *detail)
{
    lock();
    s.state = st;
    s.pct = pct;
    strlcpy(s.error, err ? err : "", sizeof(s.error));
    strlcpy(s.detail, detail ? detail : "", sizeof(s.detail));
    s.gen++;
    unlock();
}

/* "2.0.1" 또는 "2.0.1+abc1234" → 번호 세 칸 */
static bool parse_ver(const char *v, int out[3])
{
    return v && sscanf(v, "%d.%d.%d", &out[0], &out[1], &out[2]) == 3;
}

static int ver_cmp(const int a[3], const int b[3])
{
    for (int i = 0; i < 3; i++) {
        if (a[i] != b[i]) {
            return a[i] < b[i] ? -1 : 1;
        }
    }
    return 0;
}

static bool hex32(const char *hex, uint8_t out[32])
{
    if (!hex || strlen(hex) != 64) {
        return false;
    }
    for (int i = 0; i < 32; i++) {
        unsigned v;
        if (sscanf(hex + 2 * i, "%2x", &v) != 1) {
            return false;
        }
        out[i] = (uint8_t)v;
    }
    return true;
}

static bool image_ok(const uint8_t *head, char *why, size_t why_len)
{
    const esp_image_header_t *ih = (const esp_image_header_t *)head;
    const esp_app_desc_t *ad = (const esp_app_desc_t *)(head + sizeof(esp_image_header_t) + sizeof(esp_image_segment_header_t));
    if (ih->magic != ESP_IMAGE_HEADER_MAGIC) {
        snprintf(why, why_len, "not an ESP image");
        return false;
    }
    if (ih->chip_id != ESP_CHIP_ID_ESP32S3) {
        snprintf(why, why_len, "chip id %d", (int)ih->chip_id);
        return false;
    }
    if (ad->magic_word != ESP_APP_DESC_MAGIC_WORD) {
        snprintf(why, why_len, "no app description");
        return false;
    }
    const esp_app_desc_t *me = esp_app_get_description();
    if (strncmp(ad->project_name, me->project_name, sizeof(ad->project_name)) != 0) {
        snprintf(why, why_len, "project %.24s", ad->project_name);   /* 열화상 펌웨어 등 */
        return false;
    }
    return true;
}

static void ota_task(void *arg)
{
    job_t *j = (job_t *)arg;
    const esp_partition_t *part = esp_ota_get_next_update_partition(NULL);
    esp_ota_handle_t oh = 0;
    bool began = false;
    char why[64] = "";
    const char *err = NULL;
    uint8_t *buf = malloc(OTA_CHUNK);
    uint8_t head[OTA_HEAD_LEN];
    size_t head_len = 0;
    esp_http_client_handle_t cli = NULL;
    mbedtls_sha256_context sha;
    mbedtls_sha256_init(&sha);
    mbedtls_sha256_starts(&sha, 0);

    if (s_hooks.pause) {
        s_hooks.pause();                               /* 측정·전송 정지 (플래시 쓰기 중 FIFO 넘침 방지) */
    }
    esp_http_client_config_t hc = { .url = j->url, .timeout_ms = OTA_HTTP_TIMEOUT_MS, .buffer_size = 2048,
                                    .keep_alive_enable = false };
    cli = esp_http_client_init(&hc);
    if (!buf || !cli || esp_http_client_open(cli, 0) != ESP_OK) {
        err = "download_failed";
        snprintf(why, sizeof(why), "connect");
        goto done;
    }
    int64_t clen = esp_http_client_fetch_headers(cli);
    int status = esp_http_client_get_status_code(cli);
    if (status != 200 || clen != (int64_t)j->size) {
        err = "download_failed";
        snprintf(why, sizeof(why), "HTTP %d, length %lld", status, (long long)clen);
        goto done;
    }
    ESP_LOGW(TAG, "업데이트 %s → %s (%lu B) → %s", esp_app_get_description()->version, j->version,
             (unsigned long)j->size, part->label);

    uint32_t got = 0;
    int last_pct = 0;
    while (got < j->size) {
        lock();
        bool ab = s.abort;
        unlock();
        if (ab) {
            err = "aborted";
            goto done;
        }
        int n = esp_http_client_read(cli, (char *)buf, OTA_CHUNK);
        if (n <= 0) {
            err = "download_failed";
            snprintf(why, sizeof(why), "read %d at %lu", n, (unsigned long)got);
            goto done;
        }
        if (got + n > j->size) {
            err = "download_failed";
            snprintf(why, sizeof(why), "more data than size");
            goto done;
        }
        mbedtls_sha256_update(&sha, buf, n);
        if (head_len < OTA_HEAD_LEN) {                 /* 앞부분이 모이면 이미지 종류부터 확인하고 쓰기 시작 */
            size_t take = OTA_HEAD_LEN - head_len < (size_t)n ? OTA_HEAD_LEN - head_len : (size_t)n;
            memcpy(head + head_len, buf, take);
            head_len += take;
            if (head_len == OTA_HEAD_LEN) {
                if (!image_ok(head, why, sizeof(why))) {
                    err = "image_mismatch";
                    goto done;
                }
                if (esp_ota_begin(part, OTA_WITH_SEQUENTIAL_WRITES, &oh) != ESP_OK) {
                    err = "write_failed";
                    snprintf(why, sizeof(why), "ota_begin");
                    goto done;
                }
                began = true;
                if (esp_ota_write(oh, head, OTA_HEAD_LEN) != ESP_OK ||
                    ((size_t)n > take && esp_ota_write(oh, buf + take, n - take) != ESP_OK)) {
                    err = "write_failed";
                    goto done;
                }
            }
        } else if (esp_ota_write(oh, buf, n) != ESP_OK) {
            err = "write_failed";
            goto done;
        }
        got += n;
        int pct = (int)((uint64_t)got * 100 / j->size) / 10 * 10;
        if (pct > last_pct) {
            last_pct = pct;
            set_state(ST_DOWNLOADING, pct, NULL, NULL);
        }
    }

    set_state(ST_VERIFYING, 100, NULL, NULL);
    uint8_t digest[32];
    mbedtls_sha256_finish(&sha, digest);
    if (memcmp(digest, j->sha, 32) != 0) {
        err = "sha256_mismatch";
        goto done;
    }
    esp_err_t e = esp_ota_end(oh);
    began = false;
    if (e != ESP_OK) {
        err = e == ESP_ERR_OTA_VALIDATE_FAILED ? "image_mismatch" : "write_failed";
        snprintf(why, sizeof(why), "%s", esp_err_to_name(e));
        goto done;
    }
    if (esp_ota_set_boot_partition(part) != ESP_OK) {
        err = "write_failed";
        snprintf(why, sizeof(why), "set_boot_partition");
        goto done;
    }

done:
    if (began) {
        esp_ota_abort(oh);
    }
    mbedtls_sha256_free(&sha);
    if (cli) {
        esp_http_client_close(cli);
        esp_http_client_cleanup(cli);
    }
    free(buf);
    if (err) {
        ESP_LOGE(TAG, "업데이트 실패: %s %s — 지금 펌웨어로 측정을 다시 시작", err, why);
        set_state(ST_FAILED, -1, err, why);
        if (s_hooks.resume) {
            s_hooks.resume();
        }
    } else {
        ESP_LOGW(TAG, "새 펌웨어 %s 를 썼습니다 — 재부팅", j->version);
        set_state(ST_REBOOTING, 100, NULL, NULL);
        vTaskDelay(pdMS_TO_TICKS(1500));               /* 게이트웨이에 rebooting 을 알릴 시간 */
        esp_restart();
    }
    free(j);
    lock();
    s.busy = false;
    s.abort = false;
    unlock();
    vTaskDelete(NULL);
}

static void confirm_timeout(void *arg)
{
    if (s_pending) {
        ESP_LOGE(TAG, "새 펌웨어가 %d초 안에 확정되지 못했습니다 (진동 칩 + 게이트웨이 SUB) — 이전 펌웨어로 되돌림",
                 OTA_UPDATE_CONFIRM_S);
        esp_ota_mark_app_invalid_rollback_and_reboot();
    }
}

void ota_update_init(const ota_update_hooks_t *hooks)
{
    ensure_init();
    if (hooks) {
        s_hooks = *hooks;
    }
    const esp_partition_t *run = esp_ota_get_running_partition();
    if (run) {
        strlcpy(s_slot, run->label, sizeof(s_slot));
    }
    esp_ota_img_states_t st;
    if (run && esp_ota_get_state_partition(run, &st) == ESP_OK && st == ESP_OTA_IMG_PENDING_VERIFY) {
        s_pending = true;
        const esp_timer_create_args_t ta = { .callback = confirm_timeout, .name = "ota_confirm" };
        if (esp_timer_create(&ta, &s_confirm_timer) == ESP_OK) {
            esp_timer_start_once(s_confirm_timer, (uint64_t)OTA_UPDATE_CONFIRM_S * 1000000ULL);
        }
        ESP_LOGW(TAG, "새 펌웨어 %s (%s) 확정 대기 — 진동 칩 + 게이트웨이 SUB 를 %d초 안에",
                 esp_app_get_description()->version, run->label, OTA_UPDATE_CONFIRM_S);
    }
    const esp_partition_t *bad = esp_ota_get_last_invalid_partition();
    esp_app_desc_t d;
    if (bad && esp_ota_get_partition_description(bad, &d) == ESP_OK &&
        strcmp(d.version, esp_app_get_description()->version) != 0) {
        strlcpy(s_rollback_from, d.version, sizeof(s_rollback_from));
        ESP_LOGW(TAG, "직전 업데이트 %s 가 확정되지 못해 되돌아왔습니다 (지금 %s)", s_rollback_from,
                 esp_app_get_description()->version);
    }
    ESP_LOGI(TAG, "펌웨어 %s · 실행 칸 %s", esp_app_get_description()->version, s_slot);
}

void ota_update_confirm(void)
{
    if (!s_pending) {
        return;
    }
    if (esp_ota_mark_app_valid_cancel_rollback() == ESP_OK) {
        s_pending = false;
        if (s_confirm_timer) {
            esp_timer_stop(s_confirm_timer);
        }
        s_rollback_from[0] = 0;
        ESP_LOGW(TAG, "새 펌웨어 %s 확정", esp_app_get_description()->version);
        lock();
        s.gen++;
        unlock();
    }
}

bool ota_update_pending(void) { return s_pending; }

bool ota_update_active(void)
{
    ensure_init();
    lock();
    bool a = s.busy || s.state == ST_REBOOTING;
    unlock();
    return a;
}

const char *ota_update_slot(void) { return s_slot; }
const char *ota_update_rollback_from(void) { return s_rollback_from; }

const char *ota_update_state_name(void)
{
    ensure_init();
    lock();
    ota_st_t st = s.state;
    unlock();
    return s_pending && st == ST_IDLE ? "pending_verify" : ST_NAME[st];
}

static void status_obj(cJSON *o)
{
    lock();
    cJSON_AddStringToObject(o, "state", s_pending && s.state == ST_IDLE ? "pending_verify" : ST_NAME[s.state]);
    if (s.pct >= 0) {
        cJSON_AddNumberToObject(o, "pct", s.pct);
    }
    if (s.error[0]) {
        cJSON_AddStringToObject(o, "error", s.error);
    }
    if (s.detail[0]) {
        cJSON_AddStringToObject(o, "detail", s.detail);
    }
    unlock();
    cJSON_AddStringToObject(o, "running", s_slot);
    cJSON_AddStringToObject(o, "version", esp_app_get_description()->version);
    cJSON_AddBoolToObject(o, "pending_verify", s_pending);
    if (s_rollback_from[0]) {
        cJSON_AddStringToObject(o, "rollback_from", s_rollback_from);
    } else {
        cJSON_AddNullToObject(o, "rollback_from");
    }
}

static void print_obj(cJSON *o, char *buf, size_t len)
{
    char *t = cJSON_PrintUnformatted(o);
    strlcpy(buf, t ? t : "{}", len);
    free(t);
    cJSON_Delete(o);
}

void ota_update_status_json(char *buf, size_t len)
{
    ensure_init();
    cJSON *o = cJSON_CreateObject();
    status_obj(o);
    print_obj(o, buf, len);
}

bool ota_update_take_status(char *buf, size_t len)
{
    ensure_init();
    lock();
    bool changed = s.gen != s.taken;
    s.taken = s.gen;
    unlock();
    if (changed) {
        ota_update_status_json(buf, len);
    }
    return changed;
}

static int reject(char *resp, size_t resp_len, int code, const char *msg)
{
    cJSON *o = cJSON_CreateObject();
    cJSON_AddBoolToObject(o, "ok", false);
    cJSON_AddStringToObject(o, "error", msg);
    print_obj(o, resp, resp_len);
    return code;
}

int ota_update_handle(const char *json, size_t len, char *resp, size_t resp_len)
{
    ensure_init();
    cJSON *req = cJSON_ParseWithLength(json, len);
    if (!req) {
        return reject(resp, resp_len, -1, "invalid json");
    }
    const cJSON *op = cJSON_GetObjectItem(req, "op");
    if (cJSON_IsString(op) && strcmp(op->valuestring, "status") == 0) {
        cJSON_Delete(req);
        cJSON *o = cJSON_CreateObject();
        cJSON_AddBoolToObject(o, "ok", true);
        status_obj(o);
        print_obj(o, resp, resp_len);
        return 0;
    }
    if (cJSON_IsString(op) && strcmp(op->valuestring, "abort") == 0) {
        lock();
        if (s.busy) {
            s.abort = true;
        }
        unlock();
        cJSON_Delete(req);
        strlcpy(resp, "{\"ok\":true}", resp_len);
        return 0;
    }
    if (!cJSON_IsString(op) || strcmp(op->valuestring, "start") != 0) {
        cJSON_Delete(req);
        return reject(resp, resp_len, -1, "op must be start, status or abort");
    }

    const cJSON *url = cJSON_GetObjectItem(req, "url");
    const cJSON *size = cJSON_GetObjectItem(req, "size");
    const cJSON *sha = cJSON_GetObjectItem(req, "sha256");
    const cJSON *ver = cJSON_GetObjectItem(req, "version");
    bool allow_down = cJSON_IsTrue(cJSON_GetObjectItem(req, "allow_downgrade"));
    job_t *j = calloc(1, sizeof(*j));
    int want[3], have[3] = { 0, 0, 0 };
    parse_ver(esp_app_get_description()->version, have);
    int code = 0;
    const char *msg = NULL;
    if (!j) {
        code = -1, msg = "no memory";
    } else if (!cJSON_IsString(url) || strncmp(url->valuestring, "http://", 7) != 0 ||
               strlen(url->valuestring) >= sizeof(j->url) || !cJSON_IsNumber(size) || size->valuedouble <= 0 ||
               !cJSON_IsString(sha) || !hex32(sha->valuestring, j->sha) ||
               !cJSON_IsString(ver) || !parse_ver(ver->valuestring, want)) {
        code = -1, msg = "need url(http://), size, sha256(64 hex), version(x.y.z)";
    } else if (ver_cmp(want, have) == 0) {
        code = -4, msg = "same version";
    } else if (ver_cmp(want, have) < 0 && !allow_down) {
        code = -5, msg = "downgrade not allowed";
    } else {
        const esp_partition_t *part = esp_ota_get_next_update_partition(NULL);
        if (!part) {
            code = -6, msg = "no ota partition";
        } else if ((uint32_t)size->valuedouble > part->size) {
            code = -1, msg = "image larger than partition (no_space)";
        }
    }
    if (code == 0) {
        lock();
        if (s.busy) {
            code = -3, msg = "busy";
        } else {
            s.busy = true;
            s.abort = false;
        }
        unlock();
    }
    if (code != 0) {
        free(j);
        cJSON_Delete(req);
        return reject(resp, resp_len, code, msg);
    }
    strlcpy(j->url, url->valuestring, sizeof(j->url));
    j->size = (uint32_t)size->valuedouble;
    strlcpy(j->version, ver->valuestring, sizeof(j->version));
    cJSON_Delete(req);
    set_state(ST_DOWNLOADING, 0, NULL, NULL);
    if (xTaskCreate(ota_task, "ota", OTA_TASK_STACK, j, OTA_TASK_PRIO, NULL) != pdPASS) {
        free(j);
        lock();
        s.busy = false;
        unlock();
        set_state(ST_FAILED, -1, "write_failed", "task");
        return reject(resp, resp_len, -1, "cannot start task");
    }
    strlcpy(resp, "{\"ok\":true}", resp_len);
    return 0;
}
