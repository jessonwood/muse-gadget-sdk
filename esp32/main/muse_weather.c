/*
 * Open-Meteo background weather service with NVS city persistence and
 * IP geolocation fallback.
 */
#include "muse_weather.h"

#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "cJSON.h"
#include "esp_crt_bundle.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs.h"

#include "network_proxy_tls.h"
#include "sntp_sync.h"
#include "wifi_mgr.h"

#if CONFIG_MUSE_ENABLED

static const char *TAG = "link.weather";

#define WEATHER_NVS_NS "weather"
#define REFRESH_INTERVAL_MS (30 * 60 * 1000)
#define RETRY_INTERVAL_MS (60 * 1000)
#define MANUAL_DEBOUNCE_US (10LL * 1000 * 1000)
#define HTTP_TIMEOUT_MS 12000
#define MAX_RESP_BYTES 8192

static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;
static muse_weather_info_t s_info;
static bool s_need_geocode = false;
static bool s_dirty_nvs = false;
static int64_t s_last_manual_us = 0;
static TaskHandle_t s_task = NULL;

typedef struct {
    char *buf;
    size_t len;
    size_t cap;
} w_buf_t;

static esp_err_t http_ev(esp_http_client_event_t *evt) {
    w_buf_t *b = (w_buf_t *)evt->user_data;
    if (!b) return ESP_OK;
    if (evt->event_id == HTTP_EVENT_ON_DATA && evt->data_len > 0) {
        if (b->len + evt->data_len + 1 > MAX_RESP_BYTES) return ESP_OK;
        if (b->len + evt->data_len + 1 > b->cap) {
            size_t ncap = b->cap ? b->cap * 2 : 1024;
            while (ncap < b->len + evt->data_len + 1) ncap *= 2;
            if (ncap > MAX_RESP_BYTES) ncap = MAX_RESP_BYTES;
            char *nb = realloc(b->buf, ncap);
            if (!nb) return ESP_ERR_NO_MEM;
            b->buf = nb;
            b->cap = ncap;
        }
        memcpy(b->buf + b->len, evt->data, evt->data_len);
        b->len += evt->data_len;
        b->buf[b->len] = '\0';
    }
    return ESP_OK;
}

static bool http_get_json(const char *url, cJSON **out_json) {
    *out_json = NULL;
    w_buf_t resp = {0};
    esp_http_client_config_t cfg = {
        .url = url,
        .method = HTTP_METHOD_GET,
        .timeout_ms = HTTP_TIMEOUT_MS,
        .buffer_size = 2048,
        .buffer_size_tx = 1024,
        .event_handler = http_ev,
        .user_data = &resp,
        .crt_bundle_attach = esp_crt_bundle_attach,
    };

    network_proxy_config_t proxy;
    network_proxy_get_active(&proxy);
    bool use_proxy = proxy.type != NETWORK_PROXY_OFF;
    network_proxy_wipe(&proxy, sizeof(proxy));
    esp_transport_handle_t transport = use_proxy
        ? network_proxy_http_transport(strncasecmp(url, "https://", 8) == 0)
        : NULL;
    if (use_proxy && !transport) {
        return false;
    }
#if CONFIG_ESP_HTTP_CLIENT_ENABLE_CUSTOM_TRANSPORT
    cfg.transport = transport;
#else
    if (transport) {
        esp_transport_destroy(transport);
        return false;
    }
#endif

    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (!client) {
        if (transport) esp_transport_destroy(transport);
        return false;
    }
    esp_http_client_set_header(client, "User-Agent", "MuseGadget/1.0");
    esp_err_t err = esp_http_client_perform(client);
    int status = esp_http_client_get_status_code(client);
    esp_http_client_cleanup(client);
    if (transport) esp_transport_destroy(transport);

    if (err != ESP_OK || status != 200 || !resp.buf || !resp.len) {
        ESP_LOGW(TAG, "GET %s failed: err=%s status=%d", url, esp_err_to_name(err), status);
        free(resp.buf);
        return false;
    }
    cJSON *root = cJSON_Parse(resp.buf);
    free(resp.buf);
    if (!root) {
        ESP_LOGW(TAG, "JSON parse failed for %s", url);
        return false;
    }
    *out_json = root;
    return true;
}

static void url_encode(const char *src, char *dst, size_t cap) {
    static const char hex[] = "0123456789ABCDEF";
    size_t j = 0;
    for (size_t i = 0; src[i] && j + 4 < cap; i++) {
        unsigned char c = (unsigned char)src[i];
        if (isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
            dst[j++] = (char)c;
        } else {
            dst[j++] = '%';
            dst[j++] = hex[c >> 4];
            dst[j++] = hex[c & 0x0F];
        }
    }
    dst[j] = '\0';
}

static void load_nvs(void) {
    muse_weather_info_t info = {0};
    nvs_handle_t h;
    if (nvs_open(WEATHER_NVS_NS, NVS_READONLY, &h) == ESP_OK) {
        size_t len = sizeof(info.config_city);
        if (nvs_get_str(h, "city", info.config_city, &len) != ESP_OK) info.config_city[0] = '\0';
        len = sizeof(info.city);
        if (nvs_get_str(h, "name", info.city, &len) != ESP_OK) info.city[0] = '\0';
        uint8_t has_loc = 0;
        if (nvs_get_u8(h, "has_loc", &has_loc) == ESP_OK && has_loc) {
            char lat_s[24] = {0}, lon_s[24] = {0};
            len = sizeof(lat_s);
            bool ok1 = nvs_get_str(h, "lat", lat_s, &len) == ESP_OK;
            len = sizeof(lon_s);
            bool ok2 = nvs_get_str(h, "lon", lon_s, &len) == ESP_OK;
            if (ok1 && ok2) {
                info.lat = strtod(lat_s, NULL);
                info.lon = strtod(lon_s, NULL);
                info.has_coords = true;
            }
        }
        nvs_close(h);
    }
    portENTER_CRITICAL(&s_lock);
    s_info = info;
    s_need_geocode = info.config_city[0] != '\0' && !info.has_coords;
    portEXIT_CRITICAL(&s_lock);
}

static void save_nvs(const muse_weather_info_t *info) {
    nvs_handle_t h;
    if (nvs_open(WEATHER_NVS_NS, NVS_READWRITE, &h) != ESP_OK) return;
    nvs_set_str(h, "city", info->config_city);
    nvs_set_str(h, "name", info->city);
    nvs_set_u8(h, "has_loc", info->has_coords ? 1 : 0);
    if (info->has_coords) {
        char buf[24];
        snprintf(buf, sizeof(buf), "%.5f", info->lat);
        nvs_set_str(h, "lat", buf);
        snprintf(buf, sizeof(buf), "%.5f", info->lon);
        nvs_set_str(h, "lon", buf);
    }
    nvs_commit(h);
    nvs_close(h);
}

static void set_status(const char *msg, bool fetching) {
    portENTER_CRITICAL(&s_lock);
    s_info.fetching = fetching;
    if (msg) strlcpy(s_info.status, msg, sizeof(s_info.status));
    portEXIT_CRITICAL(&s_lock);
}

static bool resolve_city_geocode(const char *city, double *lat, double *lon, char *name_out, size_t name_cap) {
    char enc[144];
    url_encode(city, enc, sizeof(enc));
    char url[256];
    snprintf(url, sizeof(url),
             "https://geocoding-api.open-meteo.com/v1/search?name=%s&count=1&language=zh", enc);
    cJSON *root = NULL;
    if (!http_get_json(url, &root)) return false;
    cJSON *results = cJSON_GetObjectItemCaseSensitive(root, "results");
    bool ok = false;
    if (cJSON_IsArray(results) && cJSON_GetArraySize(results) > 0) {
        cJSON *first = cJSON_GetArrayItem(results, 0);
        cJSON *jlat = cJSON_GetObjectItemCaseSensitive(first, "latitude");
        cJSON *jlon = cJSON_GetObjectItemCaseSensitive(first, "longitude");
        cJSON *jname = cJSON_GetObjectItemCaseSensitive(first, "name");
        if (cJSON_IsNumber(jlat) && cJSON_IsNumber(jlon)) {
            *lat = jlat->valuedouble;
            *lon = jlon->valuedouble;
            if (cJSON_IsString(jname) && jname->valuestring[0]) {
                strlcpy(name_out, jname->valuestring, name_cap);
            } else {
                strlcpy(name_out, city, name_cap);
            }
            ok = true;
        }
    }
    cJSON_Delete(root);
    return ok;
}

static bool resolve_ip_location(double *lat, double *lon, char *name_out, size_t name_cap) {
    cJSON *root = NULL;
    if (!http_get_json("http://ip-api.com/json/?lang=zh-CN&fields=status,city,lat,lon", &root)) {
        return false;
    }
    cJSON *st = cJSON_GetObjectItemCaseSensitive(root, "status");
    cJSON *jlat = cJSON_GetObjectItemCaseSensitive(root, "lat");
    cJSON *jlon = cJSON_GetObjectItemCaseSensitive(root, "lon");
    cJSON *jcity = cJSON_GetObjectItemCaseSensitive(root, "city");
    bool ok = false;
    if (cJSON_IsString(st) && !strcmp(st->valuestring, "success")
        && cJSON_IsNumber(jlat) && cJSON_IsNumber(jlon)) {
        *lat = jlat->valuedouble;
        *lon = jlon->valuedouble;
        strlcpy(name_out, (cJSON_IsString(jcity) && jcity->valuestring[0]) ? jcity->valuestring : "本地", name_cap);
        ok = true;
    }
    cJSON_Delete(root);
    return ok;
}

static bool do_fetch_cycle(void) {
    muse_weather_info_t snap;
    bool need_geo = false;
    bool dirty = false;
    portENTER_CRITICAL(&s_lock);
    snap = s_info;
    need_geo = s_need_geocode;
    dirty = s_dirty_nvs;
    s_dirty_nvs = false;
    s_info.fetching = true;
    strlcpy(s_info.status, "Updating...", sizeof(s_info.status));
    portEXIT_CRITICAL(&s_lock);

    if (dirty) {
        save_nvs(&snap);
    }

    if (need_geo && snap.config_city[0]) {
        double lat = 0, lon = 0;
        char name[48] = {0};
        if (!resolve_city_geocode(snap.config_city, &lat, &lon, name, sizeof(name))) {
            set_status("City not found", false);
            return false;
        }
        snap.lat = lat;
        snap.lon = lon;
        snap.has_coords = true;
        strlcpy(snap.city, name, sizeof(snap.city));
        save_nvs(&snap);
        portENTER_CRITICAL(&s_lock);
        s_info.lat = lat;
        s_info.lon = lon;
        s_info.has_coords = true;
        strlcpy(s_info.city, name, sizeof(s_info.city));
        s_need_geocode = false;
        portEXIT_CRITICAL(&s_lock);
        ESP_LOGI(TAG, "geocoded '%s' -> %s (%.4f, %.4f)", snap.config_city, name, lat, lon);
    } else if (!snap.has_coords) {
        double lat = 0, lon = 0;
        char name[48] = {0};
        if (!resolve_ip_location(&lat, &lon, name, sizeof(name))) {
            set_status("Location failed", false);
            return false;
        }
        snap.lat = lat;
        snap.lon = lon;
        snap.has_coords = true;
        strlcpy(snap.city, name, sizeof(snap.city));
        portENTER_CRITICAL(&s_lock);
        s_info.lat = lat;
        s_info.lon = lon;
        s_info.has_coords = true;
        strlcpy(s_info.city, name, sizeof(s_info.city));
        portEXIT_CRITICAL(&s_lock);
        ESP_LOGI(TAG, "IP location -> %s (%.4f, %.4f)", name, lat, lon);
    }

    char url[256];
    snprintf(url, sizeof(url),
             "https://api.open-meteo.com/v1/forecast?latitude=%.4f&longitude=%.4f"
             "&current=temperature_2m,weather_code&timezone=auto",
             snap.lat, snap.lon);
    cJSON *root = NULL;
    if (!http_get_json(url, &root)) {
        set_status("Fetch failed", false);
        return false;
    }

    bool ok = false;
    cJSON *cur = cJSON_GetObjectItemCaseSensitive(root, "current");
    cJSON *jtemp = cur ? cJSON_GetObjectItemCaseSensitive(cur, "temperature_2m") : NULL;
    cJSON *jcode = cur ? cJSON_GetObjectItemCaseSensitive(cur, "weather_code") : NULL;
    cJSON *jtz = cJSON_GetObjectItemCaseSensitive(root, "utc_offset_seconds");
    if (cJSON_IsNumber(jtemp) && cJSON_IsNumber(jcode)) {
        float temp_c = (float)jtemp->valuedouble;
        int code = jcode->valueint;
        int tz_min = cJSON_IsNumber(jtz) ? (jtz->valueint / 60) : 480;
        sntp_sync_update_tz((int16_t)tz_min);
        portENTER_CRITICAL(&s_lock);
        s_info.valid = true;
        s_info.fetching = false;
        s_info.temp_c = temp_c;
        s_info.weather_code = code;
        s_info.utc_offset_min = tz_min;
        s_info.updated_us = esp_timer_get_time();
        strlcpy(s_info.status, "OK", sizeof(s_info.status));
        portEXIT_CRITICAL(&s_lock);
        ESP_LOGI(TAG, "weather updated: %s %.1fC wmo=%d tz=%+d", snap.city, temp_c, code, tz_min);
        ok = true;
    } else {
        set_status("Bad response", false);
    }
    cJSON_Delete(root);
    return ok;
}

static void weather_task(void *arg) {
    (void)arg;
    load_nvs();

    /* Let Wi-Fi + Muse Noise session connect first before issuing weather TLS. */
    while (!wifi_mgr_is_connected()) {
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(1000));
    }
    ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(6000));

    int retries = 0;
    for (;;) {
        if (!wifi_mgr_is_connected()) {
            ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(3000));
            continue;
        }
        bool ok = do_fetch_cycle();
        uint32_t wait_ms;
        if (ok) {
            retries = 0;
            wait_ms = REFRESH_INTERVAL_MS;
        } else {
            retries++;
            wait_ms = retries <= 3 ? RETRY_INTERVAL_MS : REFRESH_INTERVAL_MS;
        }
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(wait_ms));
    }
}

void muse_weather_get(muse_weather_info_t *out) {
    if (!out) return;
    portENTER_CRITICAL(&s_lock);
    *out = s_info;
    portEXIT_CRITICAL(&s_lock);
}

bool muse_weather_set_city(const char *city) {
    if (!city) city = "";
    while (*city == ' ') city++;
    portENTER_CRITICAL(&s_lock);
    strlcpy(s_info.config_city, city, sizeof(s_info.config_city));
    s_info.has_coords = false;
    s_info.valid = false;
    if (city[0]) {
        strlcpy(s_info.city, city, sizeof(s_info.city));
        s_need_geocode = true;
    } else {
        s_info.city[0] = '\0';
        s_need_geocode = false;
    }
    s_dirty_nvs = true;
    strlcpy(s_info.status, "Updating...", sizeof(s_info.status));
    portEXIT_CRITICAL(&s_lock);
    if (s_task) xTaskNotifyGive(s_task);
    return true;
}

bool muse_weather_set_coords(double lat, double lon, const char *name) {
    if (!isfinite(lat) || !isfinite(lon) || lat < -90.0 || lat > 90.0 || lon < -180.0 || lon > 180.0) {
        return false;
    }
    portENTER_CRITICAL(&s_lock);
    s_info.lat = lat;
    s_info.lon = lon;
    s_info.has_coords = true;
    s_info.valid = false;
    s_need_geocode = false;
    if (name && name[0]) {
        strlcpy(s_info.city, name, sizeof(s_info.city));
        strlcpy(s_info.config_city, name, sizeof(s_info.config_city));
    } else {
        snprintf(s_info.city, sizeof(s_info.city), "%.2f,%.2f", lat, lon);
        s_info.config_city[0] = '\0';
    }
    s_dirty_nvs = true;
    strlcpy(s_info.status, "Updating...", sizeof(s_info.status));
    portEXIT_CRITICAL(&s_lock);
    if (s_task) xTaskNotifyGive(s_task);
    return true;
}

void muse_weather_refresh(void) {
    int64_t now = esp_timer_get_time();
    if (now - s_last_manual_us < MANUAL_DEBOUNCE_US) return;
    s_last_manual_us = now;
    if (s_task) xTaskNotifyGive(s_task);
}

void muse_weather_start(void) {
    if (s_task) return;
    xTaskCreate(weather_task, "muse_weather", 5120, NULL, 2, &s_task);
}

#else
void muse_weather_start(void) {}
#endif
