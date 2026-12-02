/**
 * @file stream_link.c
 * @brief 센서 찾기 응답 · 서버 모드 구독 처리 (설명은 stream_link.h)
 */
#include "stream_link.h"

#include <string.h>
#include <stdio.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "esp_app_desc.h"
#include "esp_wifi.h"
#include "sensor_streamer.h"
#include "wifi_manager.h"
#include "ota_update.h"
#include "softap_web.h"

static const char *TAG = "LINK";

#define MSG_PREFIX "WDAQ1 "
#define RX_BUF     512     /* OTA 명령 JSON (주소·sha256 포함 약 250자) */
#define TX_BUF     512

static struct {
    stream_link_config_t cfg;
    char name[32];
    char dest_ip[16];
    int disc_sock;
    int ctl_sock;
    /* 구독 상태 (이 태스크만 바꾼다) */
    bool subscribed;
    struct sockaddr_in owner;     /* 데이터를 받을 수집기 주소 (SUB 를 보낸 주소·포트) */
    uint16_t session;
    int64_t last_seen_us;
    int rssi;                     /* 마지막으로 읽은 WiFi 신호 세기 (dBm), 0 = 모름 */
} L = { .disc_sock = -1, .ctl_sock = -1 };

/* WiFi 신호 세기를 읽어 패킷 헤더·찾기 응답에 쓴다 (1초마다) */
static void update_rssi(void)
{
    int r = 0;
    if (!wifi_manager_is_connected() || esp_wifi_sta_get_rssi(&r) != ESP_OK || r >= 0 || r < -127) {
        r = 0;
    }
    L.rssi = r;
    sensor_streamer_set_rssi((int8_t)r);
}

static int open_udp(uint16_t port)
{
    int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sock < 0) return -1;
    int one = 1;
    setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(port),
                             .sin_addr.s_addr = htonl(INADDR_ANY) };
    if (bind(sock, (struct sockaddr *)&a, sizeof(a)) < 0) {
        ESP_LOGE(TAG, "포트 %u 를 열 수 없습니다 (bind 실패)", port);
        close(sock);
        return -1;
    }
    return sock;
}

static void reply(int sock, const struct sockaddr_in *to, const char *text)
{
    sendto(sock, text, strlen(text), 0, (const struct sockaddr *)to, sizeof(*to));
}

static void ip_of(const struct sockaddr_in *a, char *out, size_t len)
{
    inet_ntop(AF_INET, &a->sin_addr, out, len);
}

static void send_hello(const struct sockaddr_in *to)
{
    uint8_t mac[6];
    esp_read_mac(mac, ESP_MAC_WIFI_STA);
    char ip[16] = "", busy[32] = "null", dest[32] = "null";
    wifi_manager_get_ip_string(ip, sizeof(ip));
    if (L.subscribed) {
        char o[16];
        ip_of(&L.owner, o, sizeof(o));
        snprintf(busy, sizeof(busy), "\"%s:%u\"", o, ntohs(L.owner.sin_port));
    }
    if (!L.cfg.server_mode) {
        snprintf(dest, sizeof(dest), "\"%s:%u\"", L.dest_ip, L.cfg.port);
    }
    char ap[80];
    softap_web_status_json(ap, sizeof(ap), true);
    char buf[TX_BUF];
    snprintf(buf, sizeof(buf),
             MSG_PREFIX "HELLO {\"proto\":1,\"mac\":\"%02x:%02x:%02x:%02x:%02x:%02x\","
             "\"name\":\"%s\",\"ip\":\"%s\",\"mode\":\"%s\",\"port\":%u,\"dest\":%s,"
             "\"fw\":\"%s\",\"rate_step\":%u,\"fs\":%u,\"busy\":%s,\"rssi\":%d,"
             "\"slot\":\"%s\",\"pending\":%s,\"rollback_from\":%s%s%s,\"ota\":\"%s\",\"ap\":%s}",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5],
             L.name, ip, L.cfg.server_mode ? "server" : "client", L.cfg.port, dest,
             esp_app_get_description()->version, L.cfg.rate_step, L.cfg.full_scale_g, busy, L.rssi,
             ota_update_slot(), ota_update_pending() ? "true" : "false",
             ota_update_rollback_from()[0] ? "\"" : "", ota_update_rollback_from()[0] ? ota_update_rollback_from() : "null",
             ota_update_rollback_from()[0] ? "\"" : "", ota_update_state_name(), ap);
    reply(L.disc_sock, to, buf);
}

static void drop_subscription(const char *why)
{
    if (!L.subscribed) return;
    sensor_streamer_clear_dest();
    char o[16];
    ip_of(&L.owner, o, sizeof(o));
    L.subscribed = false;
    ESP_LOGI(TAG, "구독 종료 (%s, 수집기 %s, 세션 %04x) — 수집기 구독 대기", why, o, L.session);
}

/* 서버 모드 제어 메시지 */
static void handle_ctl(const char *msg, const struct sockaddr_in *from)
{
    char buf[96], from_ip[16];
    ip_of(from, from_ip, sizeof(from_ip));
    unsigned sess = 0;

    if (strncmp(msg, "SUB", 3) == 0 && (msg[3] == '\0' || msg[3] == ' ')) {
        /* 수집기는 "IP + 포트" 로 구분한다. 수신기는 늘 같은 포트(9001…)를 쓰므로 재시작해도
         * 같은 주소다 → 아래의 세션 유지로 이어진다. 다른 주소는 같은 PC 라도 거절한다
         * (예전 "같은 IP 면 넘겨받기" 는 같은 PC 의 두 프로그램이 세션을 서로 빼앗았다).
         * 넘겨받기는 관리용 "SUB FORCE" 로만 한다. */
        bool force = (strncmp(msg, "SUB FORCE", 9) == 0);
        bool same_addr = L.subscribed && L.owner.sin_addr.s_addr == from->sin_addr.s_addr
                         && L.owner.sin_port == from->sin_port;
        if (L.subscribed && !same_addr && !force) {
            char o[16];
            ip_of(&L.owner, o, sizeof(o));
            snprintf(buf, sizeof(buf), MSG_PREFIX "BUSY %s:%u", o, ntohs(L.owner.sin_port));
            reply(L.ctl_sock, from, buf);
            ESP_LOGW(TAG, "구독 거절: %s:%u (이미 %s:%u 가 수집 중)", from_ip, ntohs(from->sin_port),
                     o, ntohs(L.owner.sin_port));
            return;
        }
        if (L.subscribed && !same_addr && force) {
            char o[16];
            ip_of(&L.owner, o, sizeof(o));
            ESP_LOGW(TAG, "강제 구독: %s:%u 가 %s:%u 의 세션을 넘겨받음", from_ip, ntohs(from->sin_port),
                     o, ntohs(L.owner.sin_port));
        }
        /* 같은 수집기(주소·포트)가 다시 보낸 SUB = OK 가 유실됐다 → 세션을 유지하고 OK 만 다시 보낸다.
         * 새 세션을 만들면 seq 가 0 으로 돌아가 수집기 쪽에 가짜 끊김이 생긴다. */
        if (same_addr) {
            L.last_seen_us = esp_timer_get_time();
            snprintf(buf, sizeof(buf), MSG_PREFIX "OK %04x %d %d", L.session,
                     STREAM_LINK_KEEPALIVE_MS, STREAM_LINK_TIMEOUT_MS);
            reply(L.ctl_sock, from, buf);
            return;
        }
        do { L.session = (uint16_t)esp_random(); } while (L.session == 0);
        L.owner = *from;
        L.last_seen_us = esp_timer_get_time();
        L.subscribed = true;
        sensor_streamer_set_dest(&L.owner);
        snprintf(buf, sizeof(buf), MSG_PREFIX "OK %04x %d %d", L.session,
                 STREAM_LINK_KEEPALIVE_MS, STREAM_LINK_TIMEOUT_MS);
        reply(L.ctl_sock, from, buf);
        ESP_LOGI(TAG, "구독 시작 ← %s:%u (세션 %04x) — 전송 시작", from_ip, ntohs(from->sin_port), L.session);
    } else if (sscanf(msg, "KEEP %x", &sess) == 1) {
        if (L.subscribed && sess == L.session && L.owner.sin_addr.s_addr == from->sin_addr.s_addr
            && L.owner.sin_port == from->sin_port) {
            L.last_seen_us = esp_timer_get_time();
            snprintf(buf, sizeof(buf), MSG_PREFIX "OK %04x", L.session);
        } else {
            snprintf(buf, sizeof(buf), MSG_PREFIX "GONE");
        }
        reply(L.ctl_sock, from, buf);
    } else if (sscanf(msg, "UNSUB %x", &sess) == 1) {
        if (L.subscribed && sess == L.session && L.owner.sin_addr.s_addr == from->sin_addr.s_addr
            && L.owner.sin_port == from->sin_port) {
            drop_subscription("수집기 해지");
        }
        reply(L.ctl_sock, from, MSG_PREFIX "BYE");
    } else if (sscanf(msg, "OTA %x", &sess) == 1) {
        /* 무선 펌웨어 업데이트 (2.0.0~): 구독 중인 수집기(세션 주인)의 명령만 받는다 */
        static char ota_resp[256], out[TX_BUF];
        const char *js = strchr(msg, '{');
        if (!(L.subscribed && sess == L.session && L.owner.sin_addr.s_addr == from->sin_addr.s_addr
              && L.owner.sin_port == from->sin_port)) {
            snprintf(out, sizeof(out), MSG_PREFIX "OTA-ERR %04x -1 {\"ok\":false,\"error\":\"not the subscriber\"}", sess);
        } else if (!js) {
            snprintf(out, sizeof(out), MSG_PREFIX "OTA-ERR %04x -1 {\"ok\":false,\"error\":\"no json\"}", sess);
        } else {
            L.last_seen_us = esp_timer_get_time();       /* 명령도 유지 신호로 본다 */
            int code = ota_update_handle(js, strlen(js), ota_resp, sizeof(ota_resp));
            if (strstr(js, "\"status\"") && code == 0) {
                snprintf(out, sizeof(out), MSG_PREFIX "OTA-ST %s", ota_resp);
            } else if (code == 0) {
                snprintf(out, sizeof(out), MSG_PREFIX "OTA-OK %04x %s", sess, ota_resp);
            } else {
                snprintf(out, sizeof(out), MSG_PREFIX "OTA-ERR %04x %d %s", sess, code, ota_resp);
            }
        }
        reply(L.ctl_sock, from, out);
    } else if (sscanf(msg, "AP %x", &sess) == 1) {
        /* 센서 웹 SoftAP (2.1.0~): 대시보드 [켜기]·[끄기] — 구독 중인 수집기(세션 주인)의 명령만 */
        static char ap_resp[256], out[TX_BUF];
        const char *js = strchr(msg, '{');
        if (!(L.subscribed && sess == L.session && L.owner.sin_addr.s_addr == from->sin_addr.s_addr
              && L.owner.sin_port == from->sin_port) || !js) {
            snprintf(out, sizeof(out), MSG_PREFIX "AP-ERR %04x -1 {\"ok\":false,\"error\":\"not the subscriber\"}", sess);
        } else {
            L.last_seen_us = esp_timer_get_time();
            int code = softap_web_handle_cmd(js, strlen(js), ap_resp, sizeof(ap_resp));
            if (code == 0) {
                snprintf(out, sizeof(out), MSG_PREFIX "AP-ST %s", ap_resp);
            } else {
                snprintf(out, sizeof(out), MSG_PREFIX "AP-ERR %04x %d %s", sess, code, ap_resp);
            }
        }
        reply(L.ctl_sock, from, out);
    } else if (strncmp(msg, "DISCOVER", 8) == 0) {
        send_hello(from);                        /* 대기 포트로 직접 물어도 답한다 */
    }
}

/* 업데이트 진행이 바뀌었으면 구독 중인 수집기에 먼저 알린다 (UDP 라 잃을 수 있어 수집기는 status 도 묻는다) */
static void push_ota_status(void)
{
    static char js[256], out[TX_BUF];
    if (!ota_update_take_status(js, sizeof(js)) || !L.subscribed || L.ctl_sock < 0) {
        return;
    }
    snprintf(out, sizeof(out), MSG_PREFIX "OTA-ST %s", js);
    reply(L.ctl_sock, &L.owner, out);
}

static int recv_msg(int sock, char *buf, struct sockaddr_in *from)
{
    socklen_t fl = sizeof(*from);
    int n = recvfrom(sock, buf, RX_BUF - 1, 0, (struct sockaddr *)from, &fl);
    if (n <= 0) return -1;
    buf[n] = '\0';
    while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r' || buf[n - 1] == ' ')) buf[--n] = '\0';
    if (strncmp(buf, MSG_PREFIX, strlen(MSG_PREFIX)) != 0) return -1;
    return n;
}

static void link_task(void *arg)
{
    char buf[RX_BUF];
    struct sockaddr_in from;
    int64_t next_rssi_us = 0;
    while (1) {
        if (esp_timer_get_time() >= next_rssi_us) {
            update_rssi();
            next_rssi_us = esp_timer_get_time() + 1000000;
        }
        fd_set rf;
        FD_ZERO(&rf);
        int maxfd = -1;
        if (L.disc_sock >= 0) { FD_SET(L.disc_sock, &rf); maxfd = L.disc_sock; }
        if (L.ctl_sock >= 0) { FD_SET(L.ctl_sock, &rf); if (L.ctl_sock > maxfd) maxfd = L.ctl_sock; }
        struct timeval tv = { .tv_sec = 0, .tv_usec = 500000 };
        int r = select(maxfd + 1, &rf, NULL, NULL, &tv);
        if (r > 0 && L.disc_sock >= 0 && FD_ISSET(L.disc_sock, &rf)) {
            if (recv_msg(L.disc_sock, buf, &from) > 0
                && strncmp(buf + strlen(MSG_PREFIX), "DISCOVER", 8) == 0) {
                send_hello(&from);
            }
        }
        if (r > 0 && L.ctl_sock >= 0 && FD_ISSET(L.ctl_sock, &rf)) {
            if (recv_msg(L.ctl_sock, buf, &from) > 0) {
                handle_ctl(buf + strlen(MSG_PREFIX), &from);
            }
        }
        push_ota_status();
        /* 유지 신호가 끊긴 수집기 → 전송을 멈추고 다시 대기 */
        if (L.subscribed && esp_timer_get_time() - L.last_seen_us > (int64_t)STREAM_LINK_TIMEOUT_MS * 1000) {
            drop_subscription("유지 신호 없음 10초");
        }
        /* WiFi 가 끊기면 구독도 끝난다 (재연결 뒤 수집기가 다시 SUB) */
        if (L.subscribed && !wifi_manager_is_connected()) {
            drop_subscription("WiFi 끊김");
        }
    }
}

esp_err_t stream_link_start(const stream_link_config_t *cfg)
{
    if (!cfg) return ESP_ERR_INVALID_ARG;
    L.cfg = *cfg;
    strncpy(L.name, cfg->name ? cfg->name : "", sizeof(L.name) - 1);
    strncpy(L.dest_ip, cfg->dest_ip ? cfg->dest_ip : "", sizeof(L.dest_ip) - 1);
    L.cfg.name = L.name;
    L.cfg.dest_ip = L.dest_ip;

    /* WiFi 절전(modem sleep, 기본값)을 끈다. 절전 중에는 브로드캐스트를 놓쳐 센서 찾기에 답하지 못했다
     * (서버 모드 대기처럼 보낼 것이 없을 때 실측). 제어 응답 지연도 줄어든다. */
    esp_err_t pret = esp_wifi_set_ps(WIFI_PS_NONE);
    ESP_LOGI(TAG, "WiFi 절전 끔 (찾기 응답·구독 지연 방지)%s", pret == ESP_OK ? "" : " — 실패");

    L.disc_sock = open_udp(STREAM_LINK_DISCOVERY_PORT);
    if (cfg->server_mode) {
        L.ctl_sock = open_udp(cfg->port);
        if (L.ctl_sock < 0) {
            return ESP_FAIL;
        }
    }
    if (xTaskCreate(link_task, "strm_link", 4096, NULL, 4, NULL) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    ESP_LOGI(TAG, "찾기 응답 대기 (UDP %d)%s", STREAM_LINK_DISCOVERY_PORT,
             cfg->server_mode ? "" : " — 클라이언트 모드");
    if (cfg->server_mode) {
        ESP_LOGI(TAG, "서버 모드 대기 포트 %u — 수집기 구독(SUB) 대기", cfg->port);
    }
    return ESP_OK;
}

bool stream_link_has_subscriber(void)
{
    return L.subscribed;
}

void stream_link_owner(char *buf, size_t len)
{
    if (!buf || len == 0) return;
    buf[0] = '\0';
    if (L.subscribed) {
        char o[16];
        ip_of(&L.owner, o, sizeof(o));
        snprintf(buf, len, "%s:%u", o, ntohs(L.owner.sin_port));
    }
}

void stream_link_reapply_dest(void)
{
    if (L.subscribed) {
        sensor_streamer_set_dest(&L.owner);   /* 측정을 다시 시작한 뒤 (업데이트 실패) 같은 세션으로 이어 보냄 */
    }
}
