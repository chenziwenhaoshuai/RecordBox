#include "portal.h"
#include "cloud.h"
#include "lisa_kv.h"
#include "sys/chip_id.h"
#include "lisa_wifi.h"
#include "ls_event.h"
#include "ls_wifi_type.h"
#include "wifi_api.h"
#include "net_al.h"
#include "net_ip.h"
#include "lwip/sockets.h"
#include "lwip/apps/dhcps.h"
#include <strings.h>
#include "mbedtls/ssl.h"
#include "cJSON.h"
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include "FreeRTOS.h"
#include "task.h"
#include "lsfs.h"
#include "app_state.h"
#include "page.h"
#include "mbedtls/entropy_poll.h"
#include "shell.h"

#define SETTINGS "/SD:/RB.CFG"
#define WAIT(ms) vTaskDelay(pdMS_TO_TICKS(ms))
static volatile bool visible, ready, active, connected, online, busy;
static const char *volatile status = "热点待开启";
static char pass[13];
static uint32_t base_time = 0, base_ms;
static forecast_t forecast;
static portal_progress_t progress;
static uint32_t last_access;
#define PORTAL_IDLE_MS 120000u
static char request[4096];
static char chunk[4096];
static wifi_connect_cfg_t station;
static volatile unsigned pending;
typedef struct {
    char ssid[sizeof(station.ssid)];
    char password[sizeof(station.key)];
} profile_t;
#define PROFILE_COUNT 4
static profile_t profiles[PROFILE_COUNT], temporary;
static const char *keys[PROFILE_COUNT] = {"rb.wifi1", "rb.wifi2", "rb.wifi3", "rb.wifi4"};
static const char *network_result[PROFILE_COUNT];
static int current_profile, preferred = -1;
static volatile bool boot_sync, connect_failed, dhcp_failed;
static volatile unsigned wifi_error;

static void load_profile(int index)
{
    uint8_t *data = NULL;
    int length = 0;
    if (!lisa_kv_get_blob(keys[index], &data, &length) && data) {
        if (length == sizeof(profile_t)) memcpy(&profiles[index], data, length);
        profiles[index].ssid[sizeof(station.ssid)-1] = 0;
        profiles[index].password[sizeof(station.key)-1] = 0;
        memset(data, 0, length);
        lisa_kv_free(data);
    }
}

uint32_t portal_time(void)
{
    return base_time ? base_time + (rb_now_ms() - base_ms) / 1000 : 0;
}

bool portal_forecast(forecast_t *out)
{
    taskENTER_CRITICAL();
    *out = forecast;
    taskEXIT_CRITICAL();
    return out->days[0].day != 0;
}

bool portal_busy(void) { return busy; }
portal_progress_t portal_progress(void)
{
    taskENTER_CRITICAL();
    portal_progress_t snapshot = progress;
    taskEXIT_CRITICAL();
    return snapshot;
}

void portal_stage(const char *text)
{
    taskENTER_CRITICAL();
    progress = (portal_progress_t){.title = text, .started = rb_now_ms()};
    taskEXIT_CRITICAL();
}

void portal_upload(unsigned sent, unsigned total)
{
    taskENTER_CRITICAL();
    if (!progress.total) progress.started = rb_now_ms();
    progress.title = "上传完整录音";
    progress.sent = sent;
    progress.total = total;
    taskEXIT_CRITICAL();
}

const char *portal_status(void) { return status; }
const char *portal_password(void) { return pass; }
bool portal_visible(void) { return visible; }

void portal_toggle(void)
{
    if (!busy || boot_sync) visible = !visible;
}

static int8_t device_mac(uint8_t mac[6])
{
    const char *id = sys_chip_id_get();
    mac[0] = 0x02;
    for (unsigned index=1; index<6; index++) {
        char pair[] = {id[4+2*index], id[5+2*index], 0};
        mac[index] = strtoul(pair, NULL, 16);
    }
    return 0;
}

static void wifi_ready(void) { ready = true; }

static int net_event(void *arg, event_module_t module, int event, void *data)
{
    if (event == EVENT_WIFI_AP_STARTED) active = true;
    if (event == EVENT_WIFI_AP_STOPPED) active = false;
    if (event == EVENT_WIFI_CONNECTED) connected = true;
    if (event == EVENT_WIFI_STA_CONNECT_FAIL) {
        const event_connect_fail_param_t *failure = data;
        wifi_error = failure ? failure->erro_code : 1;
        connect_failed = !failure || failure->max_retry_reach;
    }
    if (event == EVENT_WIFI_STA_DHCP_FAIL) dhcp_failed = true;
    if (event == EVENT_WIFI_GOT_IP) online = true;
    if (event == EVENT_WIFI_DISCONNECT) {
        const event_disconnect_param_t *failure = data;
        if (failure && failure->max_retry_reach) {
            wifi_error = failure->erro_code;
            connect_failed = true;
        }
        online = connected = false;
    }
    return 0;
}

static bool transmit(int client, const char *data, size_t length)
{
    while (length && visible) {
        int sent = lwip_send(client, data, length, 0);
        if (sent <= 0) return false;
        data += sent;
        length -= sent;
    }
    return !length;
}

static bool header(int client, int code, const char *type, unsigned size)
{
    char head[288];
    int length = snprintf(head, sizeof(head), "HTTP/1.1 %d %s\r\nContent-Type: %s\r\nContent-Length: %u\r\nCache-Control: no-store\r\nX-Frame-Options: DENY\r\nX-Content-Type-Options: nosniff\r\nConnection: close\r\n\r\n", code, code == 200 ? "OK" : "Error", type, size);
    return transmit(client, head, length);
}

static void reply(int client, int code, const char *body)
{
    if (header(client, code, "application/json", strlen(body))) transmit(client, body, strlen(body));
}

static void recordings(int client)
{
    struct lsfs_dir_t dir;
    struct lsfs_dirent entry;
    lsfs_dir_t_init(&dir);
    cJSON *list = cJSON_CreateArray();
    if (g_rb.sd_ok && !lsfs_opendir(&dir, "/SD:/REC")) {
        while (!lsfs_readdir(&dir, &entry) && entry.name[0]) {
            unsigned number;
            char name[20];
            bool video = sscanf(entry.name, "VID_%4u", &number) == 1;
            if (entry.type != LSFS_DIR_ENTRY_FILE || entry.size <= 44) continue;
            if (video) {
                snprintf(name, sizeof(name), "VID_%04u.AVI", number);
                if (strcmp(entry.name, name)) continue;
            } else if (!(number = rb_audio_id(entry.name))) continue;
            cJSON *item = cJSON_CreateObject();
            cJSON_AddStringToObject(item, "name", entry.name);
            cJSON_AddNumberToObject(item, "id", number);
            cJSON_AddBoolToObject(item, "video", video);
            cJSON_AddNumberToObject(item, "bytes", video ? entry.size : entry.size - 44);
            cJSON_AddItemToArray(list, item);
            if (cJSON_GetArraySize(list) >= 512) break;
        }
        lsfs_closedir(&dir);
    }
    char *body = cJSON_PrintUnformatted(list);
    reply(client, body ? 200 : 500, body ? body : "[]");
    cJSON_free(body);
    cJSON_Delete(list);
}

enum media_kind { AUDIO, VIDEO, RESULT };

static const char *formats[] = {"/SD:/REC/REC_%04u.WAV", "/SD:/REC/VID_%04u.AVI", "/SD:/REC/REC_%04u.JSN"};

static bool delete_media(cJSON *data)
{
    cJSON *id = cJSON_GetObjectItem(data, "id");
    cJSON *video = cJSON_GetObjectItem(data, "video");
    cJSON *size = cJSON_GetObjectItem(data, "bytes");
    if (!g_rb.sd_ok || g_rb.state != RB_STATE_IDLE || busy || !visible ||
        !cJSON_IsBool(video) || !cJSON_IsNumber(size) || !cJSON_IsNumber(id) ||
        id->valuedouble != id->valueint || id->valueint < 1 || id->valueint > 9999) return false;
    unsigned number = id->valueint;
    bool is_video = cJSON_IsTrue(video);
    char path[64], results[48];
    struct lsfs_dirent entry;
    if (is_video) snprintf(path, sizeof(path), formats[VIDEO], number);
    else if (!rb_audio_path(number, path)) return false;
    if (lsfs_stat(path, &entry) || entry.type != LSFS_DIR_ENTRY_FILE ||
        entry.size != size->valuedouble + (is_video ? 0 : 44)) return false;
    if (!is_video) {
        snprintf(results, sizeof(results), formats[RESULT], number);
        if (!lsfs_stat(results, &entry) && lsfs_unlink(results)) return false;
    }
    return lsfs_unlink(path) == 0;
}

static void download(int client, unsigned number, enum media_kind kind, bool export)
{
    char path[64];
    struct lsfs_file_t file;
    struct lsfs_dirent entry;
    lsfs_file_t_init(&file);
    static const char *types[] = {"audio/wav", "video/x-msvideo", "application/json"};
    if (kind != AUDIO) snprintf(path, sizeof(path), formats[kind], number);
    if (!number || number > 9999 || !g_rb.sd_ok || (kind == AUDIO && !rb_audio_path(number, path)) || lsfs_stat(path, &entry) || lsfs_open(&file, path, LSFS_O_READ)) {
        reply(client, 404, "{}");
        return;
    }
    bool sent;
    if (export) {
        char head[256];
        int length = snprintf(head, sizeof(head), "HTTP/1.1 200 OK\r\nContent-Type: application/octet-stream\r\nContent-Disposition: attachment; filename=\"%s\"\r\nContent-Length: %u\r\nCache-Control: no-store\r\nConnection: close\r\n\r\n", strrchr(path, '/')+1, (unsigned)entry.size);
        sent = transmit(client, head, length);
    } else sent = header(client, 200, types[kind], entry.size);
    if (sent) {
        int count;
        while ((count = lsfs_read(&file, chunk, sizeof(chunk))) > 0 && transmit(client, chunk, count)) {}
    }
    lsfs_close(&file);
}

static bool valid_timeout(int seconds)
{
    return seconds == 0 || seconds == 15 || seconds == 30 || seconds == 60 || seconds == 120 || seconds == 300;
}

static bool settings(cJSON *data)
{
    cJSON *seconds = cJSON_GetObjectItem(data, "timeout");
    cJSON *segment = cJSON_GetObjectItem(data, "segment");
    cJSON *phone = cJSON_GetObjectItem(data, "epoch");
    if (!base_time && cJSON_IsNumber(phone) && phone->valuedouble > 1735689600 && phone->valuedouble < 2147454847) {
        taskENTER_CRITICAL();
        base_ms = rb_now_ms();
        base_time = (uint32_t)phone->valuedouble + 28800;
        taskEXIT_CRITICAL();
    }
    if (!seconds && !segment) return true;
    if (g_rb.state != RB_STATE_IDLE) return false;
    if (seconds && (!cJSON_IsNumber(seconds) || seconds->valuedouble != seconds->valueint ||
                    !valid_timeout(seconds->valueint))) return false;
    if (segment && (!cJSON_IsNumber(segment) || segment->valuedouble != segment->valueint ||
                    segment->valueint < 1 || segment->valueint > 120)) return false;
    uint32_t values[] = {seconds ? seconds->valueint : g_rb.timeout_sec,
                         segment ? segment->valueint : g_rb.segment_min};
    if (g_rb.sd_ok) {
        struct lsfs_file_t file;
        lsfs_file_t_init(&file);
        if (lsfs_open(&file, SETTINGS, LSFS_O_WRITE | LSFS_O_CREATE | LSFS_O_TRUNC)) return false;
        int written = lsfs_write(&file, values, sizeof(values));
        if (lsfs_close(&file) || written != sizeof(values)) return false;
    }
    g_rb.timeout_sec = values[0];
    g_rb.segment_min = values[1];
    g_rb.last_input_ms = rb_now_ms();
    g_rb.sleeping = false;
    return true;
}

static unsigned city;
static const char *message = "";

static bool has_network(void)
{
    for (int slot = 0; slot < PROFILE_COUNT; slot++) {
        if (profiles[slot].ssid[0]) return true;
    }
    return false;
}

static bool store_profile(int slot, profile_t *profile)
{
    if (slot < 0 || slot >= PROFILE_COUNT) return false;
    if (lisa_kv_set_blob(keys[slot], (uint8_t *)profile, sizeof(*profile))) return false;
    load_profile(slot);
    return !memcmp(&profiles[slot], profile, sizeof(*profile));
}

static bool read_profile(cJSON *data, profile_t *profile)
{
    cJSON *name = cJSON_GetObjectItem(data, "ssid");
    cJSON *password = cJSON_GetObjectItem(data, "password");
    if (!cJSON_IsString(name) || !name->valuestring[0] || !cJSON_IsString(password) ||
        strlen(name->valuestring) >= sizeof(profile->ssid) || strlen(password->valuestring) >= sizeof(profile->password)) return false;
    strcpy(profile->ssid, name->valuestring);
    strcpy(profile->password, password->valuestring);
    return true;
}

static bool change_network(cJSON *data)
{
    cJSON *target = cJSON_GetObjectItem(data, "slot");
    if (!target) return true;
    if (!cJSON_IsNumber(target) || target->valuedouble != target->valueint || target->valueint < 1 ||
        target->valueint > PROFILE_COUNT || busy || !visible) return false;
    int slot = target->valueint - 1;
    if (cJSON_IsTrue(cJSON_GetObjectItem(data, "forget"))) {
        if (!profiles[slot].ssid[0] || lisa_kv_del(keys[slot])) return false;
        memset(&profiles[slot], 0, sizeof(profile_t));
        network_result[slot] = NULL;
        if (preferred == slot) {
            preferred = -1;
            lisa_kv_del("rb.lastwifi");
        }
        return true;
    }
    profile_t profile = {0};
    if (!read_profile(data, &profile)) return false;
    for (int other = 0; other < PROFILE_COUNT; other++) {
        if (other != slot && !strcmp(profile.ssid, profiles[other].ssid)) return false;
    }
    bool ok = store_profile(slot, &profile);
    memset(&profile, 0, sizeof(profile));
    if (ok) network_result[slot] = NULL;
    return ok;
}

static void networks_reply(int client, cJSON *data)
{
    if (!change_network(data)) {
        reply(client, 400, "{}");
        return;
    }
    cJSON *list = cJSON_CreateArray();
    for (int slot = 0; slot < PROFILE_COUNT; slot++) {
        cJSON *item = cJSON_CreateObject();
        cJSON_AddItemToArray(list, item);
        cJSON_AddStringToObject(item, "ssid", profiles[slot].ssid);
        cJSON_AddBoolToObject(item, "preferred", preferred == slot);
        cJSON_AddStringToObject(item, "status", network_result[slot] ? network_result[slot] : "");
    }
    char *json = cJSON_PrintUnformatted(list);
    reply(client, json ? 200 : 500, json ? json : "[]");
    cJSON_free(json);
    cJSON_Delete(list);
}

static bool queue_job(cJSON *data)
{
    cJSON *name = cJSON_GetObjectItem(data, "ssid");
    cJSON *location = cJSON_GetObjectItem(data, "city");
    cJSON *index = cJSON_GetObjectItem(data, "id");
    if (!cJSON_IsNumber(index) || index->valueint < 0 || index->valueint > 9999 ||
        !cJSON_IsNumber(location) || location->valueint < 0 || location->valueint > 12) return false;
    if (busy || g_rb.state != RB_STATE_IDLE) return false;
    memset(&temporary, 0, sizeof(temporary));
    if (cJSON_IsString(name) && name->valuestring[0] && !read_profile(data, &temporary)) return false;
    if (!temporary.ssid[0] && !has_network()) return false;
    if (city != location->valueint && !lisa_kv_set_int("rb.city", location->valueint)) city = location->valueint;
    portal_stage("准备联网");
    busy = true;
    pending = index->valueint + 1;
    return true;
}

static bool process_job(void)
{
    portal_stage("网络校时");
    message = "校时失败，请重试";
    uint32_t now = network_clock();
    if (!now) return false;
    taskENTER_CRITICAL();
    base_time = now + 28800;
    base_ms = rb_now_ms();
    taskEXIT_CRITICAL();
    if (pending > 1) {
        portal_stage("准备转写");
        int result = transcribe(pending - 1);
        message = result == 0 ? "转写和总结已完成" : result == 1 ? "已转写，总结失败" :
                  result == -1 ? "录音格式错误或不可读" : result == -2 ? transcription_error() : "保存失败";
    } else {
        portal_stage(city ? "更新天气" : "定位与天气");
        forecast_t next = {0};
        int result = fetch_weather(city, &next);
        if (!result) {
            taskENTER_CRITICAL();
            forecast = next;
            taskEXIT_CRITICAL();
            message = "时间和天气已更新";
        } else message = result == -2 ? "定位失败，请手动选城市" : "已校时，天气获取失败";
    }
    return true;
}

static bool interrupted(void)
{
    return boot_sync && (visible || g_rb.state != RB_STATE_IDLE || g_rb.shutdown);
}

static const char *connection_error(void)
{
    if (wifi_error == WIFI_ERROR_STA_CONNECT_NO_TARGET_AP) return "未找到热点";
    if (wifi_error == WIFI_ERROR_STA_AUTH_FAIL || wifi_error == WIFI_ERROR_WPA3_PWD_OR_AUTH_FAIL) return "网络认证失败";
    if (wifi_error == WIFI_ERROR_STA_ASSOC_FAIL) return "热点拒绝连接";
    return wifi_error ? "无线连接失败" : "连接超时";
}

static bool try_network(int index, const profile_t *profile)
{
    current_profile = index + 1;
    portal_stage(index <= 0 ? "连接网络" : "连接备用网络");
    bool handled = false;
    message = "无线启动失败";
    memset(&station, 0, sizeof(station));
    strcpy((char *)station.ssid, profile->ssid);
    strcpy((char *)station.key, profile->password);
    station.sec = WIFI_SEC_AUTO;
    station.dhcp_mode = DHCP_CLIENT;
    station.failure_retry_cnt = 3;
    connected = online = false;
    if (wifi_sta_mode_enable()) {
        memset(&station, 0, sizeof(station));
        return false;
    }
    net_if_t *iface = net_if_get(WIFI_VIF_STA_IDX);
    wifi_error = 0;
    connect_failed = dhcp_failed = false;
    if (iface && !wifi_sta_connect(&station)) {
        for (int retry=0; retry<240 && !connected && !connect_failed && !interrupted(); retry++) WAIT(100);
        message = connection_error();
        if (connected && !interrupted()) {
            portal_stage("获取网络地址");
            net_if_up(iface);
            if (ls_dhcpc_start(WIFI_VIF_STA_IDX)) dhcp_failed = true;
            for (int retry=0; retry<150 && connected && !online && !dhcp_failed && !interrupted(); retry++) WAIT(100);
            message = !connected ? "无线连接中断" : dhcp_failed ? "获取地址失败" : "获取地址超时";
            if (connected && online && !interrupted()) handled = process_job();
            ls_dhcpc_stop(WIFI_VIF_STA_IDX);
        }
        wifi_sta_disconnect();
        for (int retry=0; retry<15 && connected; retry++) WAIT(100);
        net_if_down(iface);
    }
    wifi_sta_mode_disable();
    WAIT(500);
    memset(&station, 0, sizeof(station));
    return handled;
}

static void run_job(void)
{
    int order[PROFILE_COUNT];
    int count = 0;
    if (preferred >= 0) order[count++] = preferred;
    for (int index = 0; index < PROFILE_COUNT; index++) {
        if (index != preferred && profiles[index].ssid[0]) order[count++] = index;
    }
    bool handled = temporary.ssid[0] && try_network(-1, &temporary);
    for (int index = 0; !handled && index < count && !interrupted(); index++) {
        int slot = order[index];
        const profile_t *profile = &profiles[slot];
        if (!profile->ssid[0] || (!strcmp(profile->ssid, temporary.ssid) && !strcmp(profile->password, temporary.password))) continue;
        handled = try_network(slot, profile);
        network_result[slot] = handled ? "联网成功" : message;
        if (handled) {
            if (preferred != slot && !lisa_kv_set_int("rb.lastwifi", slot)) preferred = slot;
            break;
        }
    }
    memset(&temporary, 0, sizeof(temporary));
}

static void answer_dns(int socket)
{
    unsigned char packet[528];
    struct sockaddr_in peer;
    socklen_t peer_size = sizeof(peer);
    int bytes = lwip_recvfrom(socket, packet, 512, 0, (struct sockaddr *)&peer, &peer_size);
    if (bytes < 17 || (packet[2] & 0xf8) || packet[4] || packet[5] != 1) return;
    int end = 12;
    while (end < bytes && packet[end]) {
        if (packet[end] > 63) return;
        end += 1 + packet[end];
    }
    if (end > 266 || end + 5 > bytes || packet[end+3] || packet[end+4] != 1) return;
    bool ipv4 = !packet[end+1] && packet[end+2] == 1;
    packet[2] = 0x84 | (packet[2] & 1);
    packet[3] = 0;
    memset(packet + 6, 0, 6);
    end += 5;
    if (ipv4) {
        static const unsigned char record[] = {0xc0,12, 0,1, 0,1, 0,0,0,0, 0,4, 192,168,4,1};
        packet[7] = 1;
        memcpy(packet + end, record, sizeof(record));
        end += sizeof(record);
    }
    lwip_sendto(socket, packet, end, 0, (struct sockaddr *)&peer, peer_size);
}

static void redirect(int client)
{
    const char response[] = "HTTP/1.1 302 Found\r\nLocation: http://192.168.4.1/setup\r\n"
                            "Cache-Control: no-store\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
    transmit(client, response, sizeof(response)-1);
}

static const char *field_value(const char *name, const char *end)
{
    size_t length = strlen(name);
    const char *line = request;
    while ((line = strstr(line, "\r\n")) && line+2 < end) {
        line += 2;
        if (!strncasecmp(line, name, length) && line[length] == ':') {
            line += length+1;
            return line + strspn(line, " \t");
        }
    }
    return "";
}

static void handle(int client)
{
    unsigned used = 0;
    char *body = NULL;
    int length = 0;
    while (used < sizeof(request) - 1) {
        int got = lwip_recv(client, request + used, sizeof(request) - used - 1, 0);
        if (got <= 0) return;
        used += got;
        request[used] = 0;
        body = strstr(request, "\r\n\r\n");
        if (!body) continue;
        body += 4;
        length = atoi(field_value("Content-Length", body));
        if (length < 0 || length > 2048) return;
        if (request + used >= body + length) break;
    }
    if (!body || request + used < body + length) return;
    unsigned number;
    const char *host = field_value("Host", body);
    bool local = !strncmp(host, "192.168.4.1\r\n", 13) || !strncmp(host, "192.168.4.1:80\r\n", 16);
    if (!local && (!strncmp(request, "GET ", 4) || !strncmp(request, "HEAD ", 5))) {
        redirect(client);
        return;
    }
    if (!local) return;
    last_access = rb_now_ms();
    if (!strncmp(request, "GET / ", 6) || !strncmp(request, "GET /setup ", 11)) {
        if (header(client, 200, "text/html; charset=utf-8", sizeof(page_html)-1)) transmit(client, page_html, sizeof(page_html)-1);
    } else if (!strncmp(request, "GET /list ", 10)) recordings(client);
    else if (sscanf(request, "GET /audio/%u", &number) == 1) download(client, number, AUDIO, false);
    else if (sscanf(request, "GET /export/audio/%u", &number) == 1) download(client, number, AUDIO, true);
    else if (sscanf(request, "GET /video/%u", &number) == 1) download(client, number, VIDEO, true);
    else if (sscanf(request, "GET /result/%u", &number) == 1) download(client, number, RESULT, false);
    else if (!strncmp(request, "POST /", 6) && !strncmp(field_value("Origin", body), "http://192.168.4.1\r\n", 20) && length) {
        cJSON *data = cJSON_Parse(body);
        if (data && !strncmp(request, "POST /networks ", 15)) {
            networks_reply(client, data);
            cJSON_Delete(data);
            return;
        }
        bool ok = data && !strncmp(request, "POST /settings ", 15) && settings(data);
        if (data && !strncmp(request, "POST /job ", 10)) ok = queue_job(data);
        if (data && !strncmp(request, "POST /delete ", 13)) ok = delete_media(data);
        char answer[256];
        snprintf(answer, sizeof(answer), "{\"timeout\":%u,\"segment\":%u,\"sd\":%d,\"city\":%u,\"message\":\"%s\",\"wifi\":%d}", (unsigned)g_rb.timeout_sec, (unsigned)g_rb.segment_min, g_rb.sd_ok, city, message, has_network());
        reply(client, ok ? 200 : 400, answer);
        cJSON_Delete(data);
    } else reply(client, 404, "{}");
}

static void server(void)
{
    int listener = lwip_socket(AF_INET, SOCK_STREAM, 0);
    if (listener < 0) return;
    struct sockaddr_in address = {.sin_family=AF_INET, .sin_port=htons(80), .sin_addr.s_addr=inet_addr("192.168.4.1")};
    int enable = 1;
    lwip_setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &enable, sizeof(enable));
    if (lwip_bind(listener, (struct sockaddr *)&address, sizeof(address)) || lwip_listen(listener, 3)) {
        lwip_close(listener);
        return;
    }
    int dns = lwip_socket(AF_INET, SOCK_DGRAM, 0);
    address.sin_port = htons(53);
    if (dns < 0 || lwip_bind(dns, (struct sockaddr *)&address, sizeof(address))) {
        if (dns >= 0) lwip_close(dns);
        lwip_close(listener);
        return;
    }
    status = message[0] ? message : "扫码连接 RecordBox";
    last_access = rb_now_ms();
    while (visible && !pending) {
        if (rb_now_ms() - last_access >= PORTAL_IDLE_MS) {
            visible = false;
            break;
        }
        fd_set reads;
        FD_ZERO(&reads);
        FD_SET(listener, &reads);
        FD_SET(dns, &reads);
        struct timeval wait = {.tv_usec = 200000};
        if (lwip_select((dns > listener ? dns : listener)+1, &reads, NULL, NULL, &wait) <= 0) continue;
        if (FD_ISSET(dns, &reads)) answer_dns(dns);
        if (!FD_ISSET(listener, &reads)) continue;
        int client = lwip_accept(listener, NULL, NULL);
        if (client < 0) continue;
        struct timeval timeout = {.tv_sec = 3};
        lwip_setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
        lwip_setsockopt(client, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
        uint32_t before = last_access;
        handle(client);
        if (before != last_access) last_access = rb_now_ms();
        memset(request, 0, sizeof(request));
        lwip_close(client);
    }
    lwip_close(dns);
    lwip_close(listener);
}

static void network_task(void *arg)
{
    bool auto_sync = has_network();
    if (auto_sync) WAIT(1500);
    while (!auto_sync && !visible) WAIT(100);
    int disabled = 0;
    while (lisa_kv_get_int("user.disable_app_update", &disabled) || disabled != 1) {
        status = "等待本机配置";
        WAIT(3000);
    }
    status = "正在启动无线网络";
    lisa_wifi_ops_t ops = {.init_done = wifi_ready, .custom_mac = device_mac};
    if (lisa_wifi_init(&ops) || ls_event_register_cb(EVENT_WIFI, EVENT_ID_ALL, net_event, NULL)) {
        status = "无线网络启动失败";
        vTaskDelete(NULL);
        return;
    }
    for (int retry = 0; !ready && retry < 200; retry++) WAIT(50);
    if (!ready) {
        status = "无线启动超时";
        vTaskDelete(NULL);
        return;
    }
    if (auto_sync && !visible && g_rb.state == RB_STATE_IDLE) {
        boot_sync = true;
        portal_stage("开机同步");
        busy = true;
        run_job();
        if (interrupted()) message = "已停止开机同步";
        busy = false;
        boot_sync = false;
    }
    unsigned char random[12];
    size_t got = 0;
    if (mbedtls_hardware_poll(NULL, random, sizeof(random), &got) || got != sizeof(random)) {
        status = "密码生成失败";
        vTaskDelete(NULL);
        return;
    }
    for (unsigned index=0; index<sizeof(random); index++) pass[index] = "ABCDEFGHJKLMNPQRSTUVWXYZ23456789"[random[index] & 31];
    wifi_ap_cfg_params_t ap = {.ssid="RecordBox", .sec=WIFI_SEC_WPA2_PSK, .channel=6};
    strcpy((char *)ap.pwd, pass);
    for (;;) {
        while (!visible) WAIT(100);
        status = "正在开启热点";
        if (!pending && !wifi_ap_start(&ap)) {
            for (int retry=0; !active && retry<100; retry++) WAIT(100);
            if (active) {
                net_if_t *iface = net_if_get(WIFI_VIF_AP_IDX);
                uint32_t ip = inet_addr("192.168.4.1");
                net_if_set_ip(iface, ip, inet_addr("255.255.255.0"), ip);
                net_if_up(iface);
                net_if_set_default(iface);
                dhcps_set_dns_server(&iface->ip_addr);
                dhcps_init(iface);
                server();
                dhcps_stop();
                net_if_down(iface);
            }
            wifi_ap_stop();
            for (int retry=0; active && retry<50; retry++) WAIT(100);
        }
        if (pending) {
            run_job();
            portal_stage("任务结束");
            pending = 0;
            busy = false;
            visible = false;
            rb_set_transient(strstr(message, "已完成") || strstr(message, "已更新") ? "已完成" : "请查看结果");
        } else if (visible) {
            status = "正在重试";
            WAIT(3000);
        }
    }
}

static int portal_probe(int argc, char **argv)
{
    if (!active || !visible) return -1;
    struct sockaddr_in address = {.sin_family=AF_INET, .sin_addr.s_addr=inet_addr("192.168.4.1")};
    struct timeval timeout = {.tv_sec=2};
    static const uint8_t query[] = {1,2,1,0,0,1,0,0,0,0,0,0,4,'t','e','s','t',3,'c','o','m',0,0,1,0,1};
    static const char *checks[] = {
        "GET /generate_204 HTTP/1.1\r\nHost: connectivitycheck.gstatic.com\r\n\r\n",
        "GET /hotspot-detect.html HTTP/1.1\r\nHost: captive.apple.com\r\n\r\n",
        "GET /setup HTTP/1.1\r\nHost: 192.168.4.1\r\n\r\n",
        "POST /settings HTTP/1.1\r\nHost: 192.168.4.1\r\nOrigin: http://192.168.4.1\r\nContent-Length: 2\r\n\r\n{}",
        "GET /list HTTP/1.1\r\nHost: 192.168.4.1\r\n\r\n"
    };
    char response[512];
    for (int index=-1; index<5; index++) {
        address.sin_port = htons(index < 0 ? 53 : 80);
        int sock = lwip_socket(AF_INET, index < 0 ? SOCK_DGRAM : SOCK_STREAM, 0);
        if (sock < 0) return -1;
        lwip_setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
        bool ok = false;
        if (!lwip_connect(sock, (struct sockaddr *)&address, sizeof(address))) {
            if (index < 0) lwip_send(sock, query, sizeof(query), 0);
            else lwip_send(sock, checks[index], strlen(checks[index]), 0);
            int count = lwip_recv(sock, response, sizeof(response)-1, 0);
            if (count > 0) {
                response[count] = 0;
                if (index < 0) ok = count == sizeof(query)+16 && !memcmp(response+count-4, &address.sin_addr, 4);
                else if (index < 2) ok = strstr(response, "Location: http://192.168.4.1/setup") != NULL;
                else ok = !strncmp(response, "HTTP/1.1 200", 12);
                if (index == 3 && ok) {
                    int more;
                    while (count < sizeof(response)-1 && (more = lwip_recv(sock, response+count, sizeof(response)-1-count, 0)) > 0) count += more;
                    response[count] = 0;
                    char *body = strstr(response, "\r\n\r\n");
                    cJSON *settings = body ? cJSON_Parse(body+4) : NULL;
                    cJSON *segment = cJSON_GetObjectItem(settings, "segment");
                    ok = cJSON_IsNumber(segment) && segment->valueint == g_rb.segment_min;
                    cJSON_Delete(settings);
                }
                while (index >= 0 && lwip_recv(sock, response, sizeof(response), 0) > 0) {}
            }
        }
        lwip_close(sock);
        shellPrint(shellGetCurrent(), "probe %d: %s\r\n", index, ok ? "ok" : "failed");
    }
    return 0;
}
SHELL_EXPORT_CMD(SHELL_CMD_PERMISSION(0) | SHELL_CMD_TYPE(SHELL_TYPE_CMD_MAIN),
                 portalcheck, portal_probe, test captive portal);

static int kv_command(int argc, char **argv)
{
    if (argc == 2 && !strcmp(argv[1], "network")) {
        portal_progress_t task = portal_progress();
        shellPrint(shellGetCurrent(), "primary=%d backup=%d profile=%d busy=%d status=%s bytes=%u/%u\r\n",
            !!profiles[0].ssid[0], !!profiles[1].ssid[0], current_profile, busy,
            busy && task.title ? task.title : message, task.sent, task.total);
        return 0;
    }
    if (argc == 5 && !strcmp(argv[1], "network") && !visible && !busy) {
        int slot = strlen(argv[2]) == 1 ? argv[2][0] - '1' : -1;
        if (slot < 0 || slot >= PROFILE_COUNT || strlen(argv[3]) >= sizeof(station.ssid) || strlen(argv[4]) >= sizeof(station.key)) return -1;
        profile_t profile = {0};
        strcpy(profile.ssid, argv[3]);
        strcpy(profile.password, argv[4]);
        memset(argv[4], 0, strlen(argv[4]));
        int result = store_profile(slot, &profile) ? 0 : -1;
        memset(&profile, 0, sizeof(profile));
        shellPrint(shellGetCurrent(), result ? "failed\r\n" : "verified\r\n");
        return result;
    }
    if (argc == 3 && !strcmp(argv[1], "job") && !visible && !busy && g_rb.state == RB_STATE_IDLE && has_network()) {
        unsigned number;
        if (sscanf(argv[2], "%u", &number) != 1 || number > 9999) return -1;
        portal_stage("准备联网");
        busy = true;
        pending = number + 1;
        visible = true;
        return 0;
    }
    int value = -1;
    if (argc == 2 && !strcmp(argv[1], "check")) {
        char *key = NULL;
        bool found = !lisa_kv_get_string("rb.bailian", &key) && key && strlen(key) > 32;
        if (key) lisa_kv_free(key);
        shellPrint(shellGetCurrent(), found ? "configured\r\n" : "missing\r\n");
        return 0;
    }
    if (argc == 3 && !strcmp(argv[1], "provision") && !strncmp(argv[2], "sk-", 3)) {
        int result = lisa_kv_set_string("rb.bailian", argv[2]);
        memset(argv[2], 0, strlen(argv[2]));
        shellPrint(shellGetCurrent(), result ? "failed\r\n" : "stored\r\n");
        return result;
    }
    if (argc < 4 || strcmp(argv[2], "int") || strcmp(argv[3], "user.disable_app_update")) return -1;
    if (argc == 5 && !strcmp(argv[1], "set") && (!strcmp(argv[4], "1") || !strcmp(argv[4], "0"))) {
        if (lisa_kv_set_int(argv[3], atoi(argv[4]))) return -1;
    } else if (strcmp(argv[1], "get")) return -1;
    int result = lisa_kv_get_int(argv[3], &value);
    shellPrint(shellGetCurrent(), "user.disable_app_update=%d\r\n", value);
    return result;
}

SHELL_EXPORT_CMD(SHELL_CMD_PERMISSION(0) | SHELL_CMD_TYPE(SHELL_TYPE_CMD_MAIN),
                 kv, kv_command, RecordBox local settings);

void portal_init(void)
{
    lisa_kv_init();
    for (int slot = 0; slot < PROFILE_COUNT; slot++) load_profile(slot);
    int saved;
    if (!lisa_kv_get_int("rb.lastwifi", &saved) && saved >= 0 && saved < PROFILE_COUNT && profiles[saved].ssid[0]) preferred = saved;
    if (!lisa_kv_get_int("rb.city", &saved) && saved >= 0 && saved <= 12) city = saved;
    struct lsfs_file_t file;
    lsfs_file_t_init(&file);
    if (g_rb.sd_ok && !lsfs_open(&file, SETTINGS, LSFS_O_READ)) {
        uint32_t values[2];
        int count = lsfs_read(&file, values, sizeof(values));
        if (count >= 4 && valid_timeout(values[0])) g_rb.timeout_sec = values[0];
        if (count == 8 && values[1] >= 1 && values[1] <= 120) g_rb.segment_min = values[1];
        lsfs_close(&file);
    }
    if (xTaskCreate(network_task, "portal", 8192, NULL, 4, NULL) != pdPASS) status = "内存不足";
}
