#include "mqtt_link.h"

#include <stdio.h>
#include <string.h>

#include "cJSON.h"
#include "esp_app_desc.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "freertos/task.h"
#include "mqtt_client.h"
#include "net.h"
#include "ota.h"
#include "sdkconfig.h"
#include "web.h"

#define TELEMETRY_PERIOD_MS 5000
#define TELEMETRY_RESERVE 160
#define OUTGOING_BUFFER 1600
#define INCOMING_BUFFER CONTROL_MAX_MESSAGE
#define ANSWER_BUFFER 1024
#define TASK_STACK 6144
#define TASK_PRIORITY 4
#define REMOTE_RESTART_DELAY_MS 1000    // Time for the answer to go out first

static const char *TAG = "mqtt";

static base_station_t *base;
static SemaphoreHandle_t lock;
static esp_mqtt_client_handle_t client;
static volatile bool connected;

// Held for the life of the client, which keeps pointers to its settings
static settings_t config;

static char mac[18];
static char client_id[32];
static char topic_status[48];
static char topic_info[48];
static char topic_telemetry[48];
static char topic_cmd[48];
static char topic_control[48];
static char topic_responses[48];

// The portal key and the commands' nonces. Taken by the MQTT task and by the page, so behind a lock of its own. Where
// both locks are needed, this one is taken first.
static SemaphoreHandle_t control_lock;
static control_t control;
static char answer[ANSWER_BUFFER];   // Only used holding control_lock

static uint32_t now_ms(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000);
}

// The GPS module's time now, if it has given one in the last 10 minutes
static bool utc_now(int64_t *utc_ms)
{
    xSemaphoreTake(lock, portMAX_DELAY);
    bool have = gnss_clock_now(&base->clock, now_ms(), utc_ms);
    xSemaphoreGive(lock);
    return have;
}

static void publish_info(void)
{
    char address[16];
    net_address(address, sizeof(address));
    char name[32];
    net_local_name(name, sizeof(name));

    char fingerprint[CONTROL_FINGERPRINT_CHARS + 1] = "";
    xSemaphoreTake(control_lock, portMAX_DELAY);
    if (control.key.paired) control_fingerprint(control.key.key, fingerprint);
    xSemaphoreGive(control_lock);

    char key_field[48] = "";
    if (fingerprint[0]) snprintf(key_field, sizeof(key_field), ",\"key_fingerprint\":\"%s\"", fingerprint);

    const esp_app_desc_t *app = esp_app_get_description();
    char json[320];
    snprintf(json, sizeof(json),
             "{\"model\":\"%s\",\"firmware\":\"%s\",\"project\":\"%s\",\"ui_url\":\"http://%s\",\"hostname\":\"%s\"%s}",
             CONFIG_IDF_TARGET, app->version, app->project_name, address, name, key_field);

    esp_mqtt_client_publish(client, topic_info, json, 0, 1, 1);
}

// --- The cmd topic: update_firmware ---------------------------------------------------------------

// Plain JSON until the base is paired, as before. Once it is, the portal takes only signed answers from it.
static void respond(const char *id, bool ok, const char *error)
{
    int64_t utc_ms = 0;
    bool have_utc = utc_now(&utc_ms);

    xSemaphoreTake(control_lock, portMAX_DELAY);
    if (control.key.paired) {
        uint8_t random[CONTROL_NONCE_RANDOM_BYTES];
        esp_fill_random(random, sizeof(random));
        int length = control_cmd_answer(&control, topic_responses, id, ok, error, have_utc, utc_ms, random, answer, sizeof(answer));
        if (length > 0) {
            esp_mqtt_client_publish(client, topic_responses, answer, length, 1, 0);
        } else {
            ESP_LOGE(TAG, "The answer to a command does not fit");
        }
        xSemaphoreGive(control_lock);
        return;
    }
    xSemaphoreGive(control_lock);

    cJSON *root = cJSON_CreateObject();
    if (root == NULL) return;

    if (id != NULL) cJSON_AddStringToObject(root, "id", id);
    cJSON_AddBoolToObject(root, "ok", ok);
    if (error != NULL) cJSON_AddStringToObject(root, "error", error);

    char *json = cJSON_PrintUnformatted(root);
    if (json != NULL) {
        esp_mqtt_client_publish(client, topic_responses, json, 0, 1, 0);
        cJSON_free(json);
    }
    cJSON_Delete(root);
}

static void handle_command(const char *data, size_t length)
{
    cJSON *root = cJSON_ParseWithLength(data, length);
    if (root == NULL) {
        ESP_LOGW(TAG, "Ignoring a command that is not JSON");
        return;
    }

    const char *id = cJSON_GetStringValue(cJSON_GetObjectItem(root, "id"));
    const char *action = cJSON_GetStringValue(cJSON_GetObjectItem(root, "action"));

    if (action == NULL || strcmp(action, "update_firmware") != 0) {
        respond(id, false, "unknown action");
    } else {
        const cJSON *target = cJSON_GetObjectItem(cJSON_GetObjectItem(root, "params"), "firmware_id");
        int firmware_id = cJSON_IsNumber(target) ? target->valueint : 0;

        if (ota_request_check(firmware_id)) {
            respond(id, true, NULL);
        } else {
            respond(id, false, "a check is already running");
        }
    }

    cJSON_Delete(root);
}

// --- The control topic: the portal's signed commands ---------------------------------------------

// Holding control_lock
static void answer_command(const control_command_t *command, bool ok, const char *error, bool have_utc, int64_t utc_ms)
{
    uint8_t random[CONTROL_NONCE_RANDOM_BYTES];
    esp_fill_random(random, sizeof(random));
    int length = control_answer(&control, topic_responses, command, ok, error, have_utc, utc_ms, random, answer, sizeof(answer));
    if (length > 0) esp_mqtt_client_publish(client, topic_responses, answer, length, 1, 0);
}

static void handle_control(const char *data, size_t length)
{
    int64_t utc_ms = 0;
    bool have_utc = utc_now(&utc_ms);

    xSemaphoreTake(control_lock, portMAX_DELAY);

    control_command_t command;
    control_error_t refused = control_open(&control, data, length, have_utc, utc_ms, now_ms(), &command);
    if (refused != CONTROL_OK) {
        // Never the message itself: anyone can send one
        ESP_LOGW(TAG, "Refused a command on control%s%s: %s%s", command.type[0] ? ", " : "", command.type,
                 control_error_name(refused), command.answer ? ", answered" : "");
        if (command.answer) answer_command(&command, false, control_error_name(refused), have_utc, utc_ms);
        xSemaphoreGive(control_lock);
        return;
    }

    bool ok = false;
    const char *error = NULL;
    switch (command.action) {
    case CONTROL_ACTION_RESTART:
        ok = true;
        break;
    case CONTROL_ACTION_BANDS_ON:
        // As the page's Turn the second band on does
        xSemaphoreTake(lock, portMAX_DELAY);
        ok = base_enable_second_band(base);
        xSemaphoreGive(lock);
        if (!ok) error = "BUSY";
        break;
    default:
        error = "UNKNOWN_TYPE";
        break;
    }

    ESP_LOGI(TAG, "The portal asked: %s, %s", command.type, ok ? "done" : error);
    answer_command(&command, ok, error, have_utc, utc_ms);
    xSemaphoreGive(control_lock);

    if (ok && command.action == CONTROL_ACTION_RESTART) {
        ESP_LOGW(TAG, "Restarting, as the portal asked");
        web_restart_soon(REMOTE_RESTART_DELAY_MS);
    }
}

void mqtt_link_key_changed(const control_key_t *key)
{
    if (control_lock == NULL) return;

    xSemaphoreTake(control_lock, portMAX_DELAY);
    control_set_key(&control, key);
    xSemaphoreGive(control_lock);

    if (connected) publish_info();
}

// --- Connection -----------------------------------------------------------------------------------

static bool is_topic(const esp_mqtt_event_handle_t event, const char *topic)
{
    return event->topic_len == (int)strlen(topic) && memcmp(event->topic, topic, (size_t)event->topic_len) == 0;
}

static void on_event(void *arg, esp_event_base_t event_base, int32_t event_id, void *event_data)
{
    (void)arg;
    (void)event_base;
    esp_mqtt_event_handle_t event = event_data;

    switch ((esp_mqtt_event_id_t)event_id) {
    case MQTT_EVENT_CONNECTED:
        connected = true;
        ESP_LOGI(TAG, "Connected to the broker");
        esp_mqtt_client_publish(client, topic_status, "{\"online\":true}", 0, 1, 1);
        publish_info();
        esp_mqtt_client_subscribe(client, topic_cmd, 1);
        esp_mqtt_client_subscribe(client, topic_control, 1);
        break;

    case MQTT_EVENT_DISCONNECTED:
        connected = false;
        ESP_LOGW(TAG, "Disconnected from the broker");
        break;

    case MQTT_EVENT_DATA: {
        // A real command is tiny. Part of a larger message could only parse by accident. Only the first part names
        // its topic.
        if (event->total_data_len != event->data_len) {
            if (event->current_data_offset == 0 && is_topic(event, topic_control)) {
                ESP_LOGW(TAG, "Refused a command on control: %s", control_error_name(CONTROL_TOO_LARGE));
            }
            break;
        }

        bool command = is_topic(event, topic_cmd);
        if (!command && !is_topic(event, topic_control)) break;

        // A retained command is an old one the broker replays at every connect. It must not fire again, so it
        // is removed rather than obeyed. Empty and retained is how MQTT deletes one, and it comes back here empty.
        if (event->retain) {
            if (event->data_len > 0) {
                ESP_LOGW(TAG, "Ignoring and clearing a retained command");
                esp_mqtt_client_publish(client, command ? topic_cmd : topic_control, "", 0, 1, 1);
            }
            break;
        }

        if (command) {
            handle_command(event->data, (size_t)event->data_len);
        } else {
            handle_control(event->data, (size_t)event->data_len);
        }
        break;
    }

    default:
        break;
    }
}

static void telemetry_task(void *arg)
{
    (void)arg;
    static char json[OUTGOING_BUFFER];

    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(TELEMETRY_PERIOD_MS));
        if (!connected) continue;

        xSemaphoreTake(lock, portMAX_DELAY);
        int length = base_status_json(base, json, sizeof(json) - TELEMETRY_RESERVE);
        xSemaphoreGive(lock);

        if (length <= 0 || length >= (int)sizeof(json) - TELEMETRY_RESERVE) {
            ESP_LOGE(TAG, "The status does not fit");
            continue;
        }

        char update[80];
        ota_status(update, sizeof(update));

        // Add what only this layer knows, before the closing brace
        snprintf(json + length - 1, sizeof(json) - (size_t)length + 1, ",\"rssi\":%d,\"uptime_s\":%lld,\"update_status\":\"%s\"}",
                 net_rssi(), esp_timer_get_time() / 1000000, update);

        // QoS 0: a report that was missed is replaced by the next one 5 seconds later
        esp_mqtt_client_publish(client, topic_telemetry, json, 0, 0, 0);
    }
}

void mqtt_link_start(base_station_t *base_station, SemaphoreHandle_t base_lock, const settings_t *settings)
{
    if (settings->mqtt_host[0] == '\0') {
        ESP_LOGI(TAG, "No broker set, not reporting");
        return;
    }

    base = base_station;
    lock = base_lock;
    config = *settings;

    net_device_id(mac, sizeof(mac));

    snprintf(client_id, sizeof(client_id), "base-%s", mac);
    snprintf(topic_status, sizeof(topic_status), "bases/%s/status", mac);
    snprintf(topic_info, sizeof(topic_info), "bases/%s/info", mac);
    snprintf(topic_telemetry, sizeof(topic_telemetry), "bases/%s/telemetry", mac);
    snprintf(topic_cmd, sizeof(topic_cmd), "bases/%s/cmd", mac);
    snprintf(topic_control, sizeof(topic_control), "bases/%s/control", mac);
    snprintf(topic_responses, sizeof(topic_responses), "bases/%s/responses", mac);

    control_init(&control, mac, topic_control);
    control_set_key(&control, &settings->control_key);
    control_lock = xSemaphoreCreateMutex();

    esp_mqtt_client_config_t mqtt = {
        .broker.address.hostname = config.mqtt_host,
        .broker.address.port = config.mqtt_port,
        .broker.address.transport = MQTT_TRANSPORT_OVER_TCP,
        .credentials.client_id = client_id,
        .credentials.username = config.mqtt_user[0] ? config.mqtt_user : NULL,
        .credentials.authentication.password = config.mqtt_password[0] ? config.mqtt_password : NULL,
        .session.keepalive = 30,
        .session.last_will.topic = topic_status,
        .session.last_will.msg = "{\"online\":false}",
        .session.last_will.qos = 1,
        .session.last_will.retain = true,
        .buffer.size = INCOMING_BUFFER,
        .buffer.out_size = OUTGOING_BUFFER,
    };

    client = esp_mqtt_client_init(&mqtt);
    if (client == NULL) {
        ESP_LOGE(TAG, "Could not create the MQTT client");
        return;
    }

    esp_mqtt_client_register_event(client, ESP_EVENT_ANY_ID, on_event, NULL);
    esp_mqtt_client_start(client);

    xTaskCreate(telemetry_task, "telemetry", TASK_STACK, NULL, TASK_PRIORITY, NULL);
}
