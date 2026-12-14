#include "web.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_app_desc.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_ota_ops.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "mbedtls/base64.h"
#include "mbedtls/md.h"
#include "mbedtls/platform_util.h"
#include "mqtt_link.h"
#include "net.h"
#include "ota.h"

extern const char index_html_start[] asm("_binary_index_html_start");
extern const char index_html_end[] asm("_binary_index_html_end");
extern const char leaflet_js_start[] asm("_binary_leaflet_js_gz_start");
extern const char leaflet_js_end[] asm("_binary_leaflet_js_gz_end");
extern const char leaflet_css_start[] asm("_binary_leaflet_css_gz_start");
extern const char leaflet_css_end[] asm("_binary_leaflet_css_gz_end");

#define MAX_FORM_LENGTH 1100
#define MIN_UI_PASSWORD_LENGTH 8
#define OTA_CHUNK_SIZE 2048
#define SESSION_COOKIE "base_session"
#define SESSION_MAX_AGE_S (30 * 24 * 60 * 60)
#define FAILED_SIGN_IN_DELAY_MS 1000
#define PAGE_RESTART_DELAY_MS 500

static const char *TAG = "web";

static base_station_t *base;
static SemaphoreHandle_t lock;
static settings_t settings;
static bool settings_were_complete;
static char session_token[65];

// --- Access ---------------------------------------------------------------------------------

static bool equal_in_constant_time(const char *a, const char *b)
{
    size_t length_a = strlen(a), length_b = strlen(b);
    unsigned char difference = (unsigned char)(length_a != length_b);
    for (size_t i = 0; i < length_a; i++) {
        difference |= (unsigned char)(a[i] ^ b[length_b ? i % length_b : 0]);
    }
    return difference == 0;
}

// The sign-in page's cookie: a keyed hash of the page password and this board's MAC. It outlasts a restart or an update,
// and a new password signs every browser out. The board keeps no time, so the cookie's 30 days in the browser are the
// only expiry.
static void make_session_token(void)
{
    session_token[0] = '\0';
    if (settings.ui_password[0] == '\0') return;

    uint8_t mac[6] = { 0 };
    esp_read_mac(mac, ESP_MAC_WIFI_STA);
    char message[40];
    snprintf(message, sizeof(message), "gps-base session %02x%02x%02x%02x%02x%02x", mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);

    unsigned char digest[32];
    if (mbedtls_md_hmac(mbedtls_md_info_from_type(MBEDTLS_MD_SHA256), (const unsigned char *)settings.ui_password,
                        strlen(settings.ui_password), (const unsigned char *)message, strlen(message), digest) != 0) {
        return;
    }
    for (size_t i = 0; i < sizeof(digest); i++) snprintf(session_token + 2 * i, 3, "%02x", digest[i]);
}

static bool has_session(httpd_req_t *req)
{
    if (session_token[0] == '\0') return false;

    char value[80];
    size_t size = sizeof(value);
    return httpd_req_get_cookie_val(req, SESSION_COOKIE, value, &size) == ESP_OK && equal_in_constant_time(value, session_token);
}

// The password in a Basic header, as scripts send it
static bool has_basic_password(httpd_req_t *req)
{
    char header[192];
    if (httpd_req_get_hdr_value_str(req, "Authorization", header, sizeof(header)) != ESP_OK || strncmp(header, "Basic ", 6) != 0) return false;

    unsigned char decoded[140];
    size_t length = 0;
    if (mbedtls_base64_decode(decoded, sizeof(decoded) - 1, &length, (const unsigned char *)header + 6, strlen(header + 6)) != 0) return false;
    decoded[length] = '\0';
    const char *colon = strchr((const char *)decoded, ':');
    return colon != NULL && equal_in_constant_time(colon + 1, settings.ui_password);
}

// Until the UI has a password the device is only reachable on its own setup network.
static bool authorized(httpd_req_t *req)
{
    if (!settings_were_complete || has_session(req) || has_basic_password(req)) return true;

    // No WWW-Authenticate header, which is what made browsers show their own password box. The page asks instead.
    httpd_resp_set_status(req, "401 Unauthorized");
    httpd_resp_sendstr(req, "Password required");
    return false;
}

// A page from another site cannot add this header without the browser asking first, which this server never allows.
static bool from_our_page(httpd_req_t *req)
{
    if (httpd_req_get_hdr_value_len(req, "X-Requested-With") > 0) return true;

    httpd_resp_set_status(req, "403 Forbidden");
    httpd_resp_sendstr(req, "Forbidden");
    return false;
}

// --- Forms ----------------------------------------------------------------------------------

static void url_decode(char *text)
{
    char *out = text;
    for (char *in = text; *in; in++) {
        if (*in == '+') {
            *out++ = ' ';
        } else if (*in == '%' && isxdigit((unsigned char)in[1]) && isxdigit((unsigned char)in[2])) {
            char hex[3] = { in[1], in[2], '\0' };
            *out++ = (char)strtol(hex, NULL, 16);
            in += 2;
        } else {
            *out++ = *in;
        }
    }
    *out = '\0';
}

static bool read_form(httpd_req_t *req, char *body, size_t capacity)
{
    if (req->content_len == 0 || req->content_len >= capacity) return false;

    size_t received = 0;
    while (received < req->content_len) {
        int count = httpd_req_recv(req, body + received, req->content_len - received);
        if (count <= 0) return false;
        received += (size_t)count;
    }
    body[received] = '\0';
    return true;
}

static bool form_value(const char *body, const char *key, char *out, size_t capacity)
{
    if (httpd_query_key_value(body, key, out, capacity) != ESP_OK) {
        out[0] = '\0';
        return false;
    }
    url_decode(out);
    return true;
}

static bool set_text(char *out, size_t capacity, const char *value)
{
    size_t length = strlen(value);
    if (length >= capacity) return false;
    memcpy(out, value, length + 1);
    return true;
}

static esp_err_t reply(httpd_req_t *req, const char *status, const char *message)
{
    httpd_resp_set_status(req, status);
    httpd_resp_set_type(req, "application/json");
    char json[200];
    snprintf(json, sizeof(json), "{\"message\":\"%s\"}", message);
    return httpd_resp_sendstr(req, json);
}

// --- Signing in ------------------------------------------------------------------------------

static esp_err_t redirect(httpd_req_t *req, const char *location)
{
    httpd_resp_set_status(req, "303 See Other");
    httpd_resp_set_hdr(req, "Location", location);
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, NULL, 0);
}

// The page's sign-in form posts here, and the browser comes back to the page either way
static esp_err_t post_login(httpd_req_t *req)
{
    char body[400];
    char password[3 * sizeof(settings.ui_password)]; // Room for it encoded, before it is decoded
    bool right = session_token[0] && read_form(req, body, sizeof(body)) && form_value(body, "password", password, sizeof(password))
                 && equal_in_constant_time(password, settings.ui_password);

    if (!right) {
        vTaskDelay(pdMS_TO_TICKS(FAILED_SIGN_IN_DELAY_MS)); // Slows guessing down
        return redirect(req, "/?signin=wrong");
    }

    // Lax, so following a link to the page finds the session, while other sites' forms and scripts do not carry it
    char cookie[160];
    snprintf(cookie, sizeof(cookie), SESSION_COOKIE "=%s; Max-Age=%d; Path=/; HttpOnly; SameSite=Lax", session_token, SESSION_MAX_AGE_S);
    httpd_resp_set_hdr(req, "Set-Cookie", cookie);
    return redirect(req, "/");
}

static esp_err_t post_logout(httpd_req_t *req)
{
    httpd_resp_set_hdr(req, "Set-Cookie", SESSION_COOKIE "=; Max-Age=0; Path=/; HttpOnly; SameSite=Lax");
    return redirect(req, "/");
}

// --- Handlers --------------------------------------------------------------------------------

// Who answers at this address, for the Rider app finding bases on the home network. Open, like the page, and before
// the board is set up too: it says nothing the network does not already show.
static esp_err_t get_hello(httpd_req_t *req)
{
    char id[18];
    net_device_id(id, sizeof(id));

    char json[160];
    snprintf(json, sizeof(json), "{\"kind\":\"base\",\"id\":\"%s\",\"name\":\"GPS base station\",\"version\":\"%s\"}", id,
             esp_app_get_description()->version);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_sendstr(req, json);
}

// The page holds nothing secret, and shows its sign-in form when the device asks for the password
static esp_err_t get_index(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html");
    httpd_resp_set_hdr(req, "Cache-Control", "no-cache");
    return httpd_resp_send(req, index_html_start, index_html_end - index_html_start - 1);
}

// The map library, stored compressed and sent straight from flash, so it costs no RAM. Its name carries its version,
// so a browser can keep it. It is public, as the page is, so the page has it when it signs in.
static esp_err_t send_stored(httpd_req_t *req, const char *type, const char *start, const char *end)
{
    httpd_resp_set_type(req, type);
    httpd_resp_set_hdr(req, "Content-Encoding", "gzip");
    httpd_resp_set_hdr(req, "Cache-Control", "max-age=31536000, immutable");
    return httpd_resp_send(req, start, end - start);
}

static esp_err_t get_leaflet_js(httpd_req_t *req)
{
    return send_stored(req, "application/javascript", leaflet_js_start, leaflet_js_end);
}

static esp_err_t get_leaflet_css(httpd_req_t *req)
{
    return send_stored(req, "text/css", leaflet_css_start, leaflet_css_end);
}

static esp_err_t get_sky(httpd_req_t *req)
{
    if (!authorized(req)) return ESP_OK;

    static char json[1700];
    xSemaphoreTake(lock, portMAX_DELAY);
    int length = base_sky_json(base, json, sizeof(json));
    xSemaphoreGive(lock);

    if (length <= 0 || length >= (int)sizeof(json)) return httpd_resp_send_500(req);

    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, json, length);
}

static esp_err_t get_signals(httpd_req_t *req)
{
    if (!authorized(req)) return ESP_OK;

    // Up to 160 signals of at most 18 characters each, and the settings
    static char json[3400];
    xSemaphoreTake(lock, portMAX_DELAY);
    int length = base_signals_json(base, json, sizeof(json));
    xSemaphoreGive(lock);

    if (length <= 0 || length >= (int)sizeof(json)) return httpd_resp_send_500(req);

    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, json, length);
}

static esp_err_t post_bands(httpd_req_t *req)
{
    if (!authorized(req) || !from_our_page(req)) return ESP_OK;

    xSemaphoreTake(lock, portMAX_DELAY);
    bool asked = base_enable_second_band(base);
    xSemaphoreGive(lock);

    return asked ? reply(req, "200 OK", "Turning the second band on. Corrections pause for a few seconds.")
                 : reply(req, "409 Conflict", "Not now: the GPS module is starting, or already being changed.");
}

static esp_err_t get_status(httpd_req_t *req)
{
    if (!authorized(req)) return ESP_OK;

    static char json[1500];
    xSemaphoreTake(lock, portMAX_DELAY);
    int length = base_status_json(base, json, sizeof(json) - 300);
    xSemaphoreGive(lock);

    if (length <= 0 || length >= (int)sizeof(json) - 300) return httpd_resp_send_500(req);

    // Add what only this layer knows, before the closing brace
    char address[16];
    net_address(address, sizeof(address));
    char name[32];
    net_local_name(name, sizeof(name));
    char update[80];
    ota_status(update, sizeof(update));
    snprintf(json + length - 1, sizeof(json) - (size_t)length + 1,
             ",\"setup_needed\":%s,\"setup_ssid\":\"%s\",\"address\":\"%s\",\"hostname\":\"%s\",\"rssi\":%d,\"uptime_s\":%lld,\"version\":\"%s\",\"update_status\":\"%s\"}",
             settings_were_complete ? "false" : "true", net_setup_ssid(), address, name, net_rssi(),
             esp_timer_get_time() / 1000000, esp_app_get_description()->version, update);

    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, json);
}

static esp_err_t get_settings(httpd_req_t *req)
{
    if (!authorized(req)) return ESP_OK;

    // Passwords are write-only, and of the portal key only its generation and fingerprint are shown
    char portal_key[80] = "null";
    if (settings.control_key.paired) {
        char fingerprint[CONTROL_FINGERPRINT_CHARS + 1];
        control_fingerprint(settings.control_key.key, fingerprint);
        snprintf(portal_key, sizeof(portal_key), "{\"generation\":%lu,\"fingerprint\":\"%s\"}",
                 (unsigned long)settings.control_key.generation, fingerprint);
    }

    char json[560];
    snprintf(json, sizeof(json),
             "{\"wifi_ssid\":\"%s\",\"ntrip_host\":\"%s\",\"ntrip_port\":%u,\"ntrip_mount\":\"%s\",\"has_password\":%s,"
             "\"mqtt_host\":\"%s\",\"mqtt_port\":%u,\"mqtt_user\":\"%s\",\"auto_update\":%s,\"portal_key\":%s}",
             settings.wifi_ssid, settings.caster.host, settings.caster.port, settings.caster.mountpoint,
             settings.ui_password[0] ? "true" : "false",
             settings.mqtt_host, settings.mqtt_port, settings.mqtt_user, settings.auto_update ? "true" : "false", portal_key);
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, json);
}

static esp_err_t post_mode(httpd_req_t *req)
{
    if (!authorized(req) || !from_our_page(req)) return ESP_OK;

    char body[MAX_FORM_LENGTH];
    if (!read_form(req, body, sizeof(body))) return reply(req, "400 Bad Request", "Bad request");

    char mode[12], a[32], b[32], c[32];
    form_value(body, "mode", mode, sizeof(mode));

    if (strcmp(mode, "survey") == 0) {
        form_value(body, "accuracy", a, sizeof(a));
        form_value(body, "time", b, sizeof(b));
        double accuracy_m = atof(a);
        int seconds = atoi(b);
        if (accuracy_m <= 0 || accuracy_m > 100 || seconds <= 0 || seconds > 86400) {
            return reply(req, "400 Bad Request", "Accuracy must be above 0 m and the time 1 to 86400 s");
        }

        xSemaphoreTake(lock, portMAX_DELAY);
        base_set_survey(base, (uint32_t)(accuracy_m * 1000.0), (uint32_t)seconds);
        xSemaphoreGive(lock);
        return reply(req, "200 OK", "Survey started");
    }

    if (strcmp(mode, "fixed") == 0) {
        form_value(body, "lat", a, sizeof(a));
        form_value(body, "lon", b, sizeof(b));
        form_value(body, "height", c, sizeof(c));

        const char *error = NULL;
        xSemaphoreTake(lock, portMAX_DELAY);
        bool accepted = base_set_fixed(base, a, b, c, &error);
        xSemaphoreGive(lock);
        return accepted ? reply(req, "200 OK", "Fixed position set") : reply(req, "400 Bad Request", error);
    }

    return reply(req, "400 Bad Request", "Unknown mode");
}

static void restart_task(void *arg)
{
    vTaskDelay(pdMS_TO_TICKS((uint32_t)(uintptr_t)arg));
    esp_restart();
}

void web_restart_soon(uint32_t delay_ms)
{
    xTaskCreate(restart_task, "restart", 2048, (void *)(uintptr_t)delay_ms, 5, NULL);
}

static void schedule_restart(void)
{
    web_restart_soon(PAGE_RESTART_DELAY_MS);
}

static esp_err_t post_settings(httpd_req_t *req)
{
    if (!authorized(req) || !from_our_page(req)) return ESP_OK;

    char body[MAX_FORM_LENGTH];
    if (!read_form(req, body, sizeof(body))) return reply(req, "400 Bad Request", "Bad request");

    settings_t updated = settings;
    char text[80];
    bool fits = true;

    if (form_value(body, "wifi_ssid", text, sizeof(text))) fits &= set_text(updated.wifi_ssid, sizeof(updated.wifi_ssid), text);
    if (form_value(body, "ntrip_host", text, sizeof(text)) && text[0]) fits &= set_text(updated.caster.host, sizeof(updated.caster.host), text);
    if (form_value(body, "ntrip_mount", text, sizeof(text))) fits &= set_text(updated.caster.mountpoint, sizeof(updated.caster.mountpoint), text);
    if (form_value(body, "ntrip_port", text, sizeof(text)) && text[0]) updated.caster.port = (uint16_t)atoi(text);

    // Empty is allowed for the broker: it turns reporting off
    if (form_value(body, "mqtt_host", text, sizeof(text))) fits &= set_text(updated.mqtt_host, sizeof(updated.mqtt_host), text);
    if (form_value(body, "mqtt_port", text, sizeof(text)) && text[0]) updated.mqtt_port = (uint16_t)atoi(text);
    if (form_value(body, "mqtt_user", text, sizeof(text))) fits &= set_text(updated.mqtt_user, sizeof(updated.mqtt_user), text);

    // A browser leaves an unticked box out of the form
    updated.auto_update = form_value(body, "auto_update", text, sizeof(text));

    // A blank password field means "keep the current one"
    if (form_value(body, "mqtt_password", text, sizeof(text)) && text[0]) fits &= set_text(updated.mqtt_password, sizeof(updated.mqtt_password), text);
    if (form_value(body, "wifi_password", text, sizeof(text)) && text[0]) fits &= set_text(updated.wifi_password, sizeof(updated.wifi_password), text);
    if (form_value(body, "ntrip_password", text, sizeof(text)) && text[0]) fits &= set_text(updated.caster.password, sizeof(updated.caster.password), text);
    if (form_value(body, "ui_password", text, sizeof(text)) && text[0]) {
        if (strlen(text) < MIN_UI_PASSWORD_LENGTH) return reply(req, "400 Bad Request", "The UI password needs at least 8 characters");
        fits &= set_text(updated.ui_password, sizeof(updated.ui_password), text);
    }

    // A value cut short would fail later in a confusing way, such as a WiFi password that never works
    if (!fits) return reply(req, "400 Bad Request", "One of the values is too long");

    if (updated.wifi_ssid[0] == '\0') return reply(req, "400 Bad Request", "The WiFi network name is required");
    if (updated.ui_password[0] == '\0') return reply(req, "400 Bad Request", "A UI password is required before this goes on your network");
    if (updated.caster.port == 0) return reply(req, "400 Bad Request", "The caster port is not valid");
    if (updated.mqtt_port == 0) return reply(req, "400 Bad Request", "The broker port is not valid");

    if (!settings_save(&updated)) return reply(req, "500 Internal Server Error", "Could not save the settings");

    esp_err_t result = reply(req, "200 OK", "Saved. Restarting.");
    schedule_restart();
    return result;
}

static esp_err_t post_restart(httpd_req_t *req)
{
    if (!authorized(req) || !from_our_page(req)) return ESP_OK;

    esp_err_t result = reply(req, "200 OK", "Restarting.");
    schedule_restart();
    return result;
}

// The portal's pairing code, pasted in. The key it holds is kept, and then only its fingerprint is ever shown.
static esp_err_t post_portal_key(httpd_req_t *req)
{
    if (!authorized(req) || !from_our_page(req)) return ESP_OK;

    char body[200];
    char code[100];
    control_key_t key;
    bool parsed = read_form(req, body, sizeof(body)) && form_value(body, "code", code, sizeof(code))
                  && control_parse_pairing_code(code, &key);
    // Both held the key. A plain memset of them could be left out by the compiler.
    mbedtls_platform_zeroize(body, sizeof(body));
    mbedtls_platform_zeroize(code, sizeof(code));

    if (!parsed) {
        return reply(req, "400 Bad Request", "That is not a pairing code. Copy all of it from the portal: it starts with rider-key:v1:");
    }

    bool saved = settings_save_control_key(&key);
    if (saved) {
        settings.control_key = key;
        mqtt_link_key_changed(&key);
    }
    char fingerprint[CONTROL_FINGERPRINT_CHARS + 1];
    control_fingerprint(key.key, fingerprint);
    uint32_t generation = key.generation;
    mbedtls_platform_zeroize(&key, sizeof(key));
    if (!saved) return reply(req, "500 Internal Server Error", "Could not save the key");

    ESP_LOGI(TAG, "Paired with the portal, key generation %lu, fingerprint %s", (unsigned long)generation, fingerprint);
    char message[120];
    snprintf(message, sizeof(message), "Paired, key generation %lu, fingerprint %s", (unsigned long)generation, fingerprint);
    return reply(req, "200 OK", message);
}

static esp_err_t post_portal_key_forget(httpd_req_t *req)
{
    if (!authorized(req) || !from_our_page(req)) return ESP_OK;

    control_key_t none = { 0 };
    if (!settings_save_control_key(&none)) return reply(req, "500 Internal Server Error", "Could not forget the key");
    settings.control_key = none;
    mqtt_link_key_changed(&none);

    ESP_LOGI(TAG, "Forgot the portal key");
    return reply(req, "200 OK", "Forgot the key. The portal can no longer restart this base or turn its second band on.");
}

static esp_err_t post_update_check(httpd_req_t *req)
{
    if (!authorized(req) || !from_our_page(req)) return ESP_OK;

    return ota_request_check(0)
        ? reply(req, "200 OK", "Checking for an update.")
        : reply(req, "409 Conflict", "Already checking, or not on a network yet.");
}

static esp_err_t post_firmware(httpd_req_t *req)
{
    if (!authorized(req) || !from_our_page(req)) return ESP_OK;

    const esp_partition_t *partition = esp_ota_get_next_update_partition(NULL);
    esp_ota_handle_t handle;
    if (partition == NULL || esp_ota_begin(partition, OTA_SIZE_UNKNOWN, &handle) != ESP_OK) {
        return reply(req, "500 Internal Server Error", "Could not start the update");
    }

    char *chunk = malloc(OTA_CHUNK_SIZE);
    if (chunk == NULL) {
        esp_ota_abort(handle);
        return reply(req, "500 Internal Server Error", "Out of memory");
    }

    size_t remaining = req->content_len;
    bool ok = remaining > 0;
    while (ok && remaining > 0) {
        int count = httpd_req_recv(req, chunk, remaining < OTA_CHUNK_SIZE ? remaining : OTA_CHUNK_SIZE);
        if (count == HTTPD_SOCK_ERR_TIMEOUT) continue;
        ok = count > 0 && esp_ota_write(handle, chunk, (size_t)count) == ESP_OK;
        if (ok) remaining -= (size_t)count;
    }
    free(chunk);

    if (!ok) {
        esp_ota_abort(handle);
        return reply(req, "400 Bad Request", "The upload failed");
    }

    // esp_ota_end checks the image, so a wrong file is refused here
    if (esp_ota_end(handle) != ESP_OK || esp_ota_set_boot_partition(partition) != ESP_OK) {
        return reply(req, "400 Bad Request", "That is not a valid firmware image");
    }

    ESP_LOGI(TAG, "Firmware updated, restarting");
    esp_err_t result = reply(req, "200 OK", "Updated. Restarting.");
    schedule_restart();
    return result;
}

void web_start(base_station_t *base_station, SemaphoreHandle_t base_lock, const settings_t *current)
{
    base = base_station;
    lock = base_lock;
    settings = *current;
    settings_were_complete = settings_complete(current);
    make_session_token();

    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.stack_size = 8192;
    config.max_uri_handlers = 20;
    config.lru_purge_enable = true;

    httpd_handle_t server = NULL;
    ESP_ERROR_CHECK(httpd_start(&server, &config));

    const httpd_uri_t routes[] = {
        { .uri = "/", .method = HTTP_GET, .handler = get_index },
        { .uri = "/api/hello", .method = HTTP_GET, .handler = get_hello },
        { .uri = "/api/status", .method = HTTP_GET, .handler = get_status },
        { .uri = "/api/sky", .method = HTTP_GET, .handler = get_sky },
        { .uri = "/api/signals", .method = HTTP_GET, .handler = get_signals },
        { .uri = "/api/bands", .method = HTTP_POST, .handler = post_bands },
        { .uri = "/leaflet-1.9.4.js", .method = HTTP_GET, .handler = get_leaflet_js },
        { .uri = "/leaflet-1.9.4.css", .method = HTTP_GET, .handler = get_leaflet_css },
        { .uri = "/api/settings", .method = HTTP_GET, .handler = get_settings },
        { .uri = "/api/mode", .method = HTTP_POST, .handler = post_mode },
        { .uri = "/api/settings", .method = HTTP_POST, .handler = post_settings },
        { .uri = "/api/restart", .method = HTTP_POST, .handler = post_restart },
        { .uri = "/api/firmware", .method = HTTP_POST, .handler = post_firmware },
        { .uri = "/api/update/check", .method = HTTP_POST, .handler = post_update_check },
        { .uri = "/api/portal-key", .method = HTTP_POST, .handler = post_portal_key },
        { .uri = "/api/portal-key/forget", .method = HTTP_POST, .handler = post_portal_key_forget },
        { .uri = "/api/login", .method = HTTP_POST, .handler = post_login },
        { .uri = "/api/logout", .method = HTTP_POST, .handler = post_logout },
    };
    for (size_t i = 0; i < sizeof(routes) / sizeof(routes[0]); i++) {
        ESP_ERROR_CHECK(httpd_register_uri_handler(server, &routes[i]));
    }
}
