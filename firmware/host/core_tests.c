// Tests of the portable firmware core, run on a PC with: make -C firmware/host test
#include <assert.h>
#include <fcntl.h>
#include <math.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "../src/core/base_station.h"
#include "../src/core/caster.h"
#include "../src/core/direct_server.h"
#include "../src/core/fixed_position.h"
#include "../src/core/gnss_stream.h"
#include "../src/core/position_check.h"
#include "../src/core/update_policy.h"

static int failures = 0;

#define CHECK(condition) do { \
        if (!(condition)) { printf("FAILED %s:%d: %s\n", __FILE__, __LINE__, #condition); failures++; } \
    } while (0)

// --- Fixed position ---------------------------------------------------------------------------

static void test_fixed_position(void)
{
    fixed_position_t p;
    const char *error = NULL;

    // A trailing zero that used to move the latitude by a factor of ten
    CHECK(fixed_position_parse("40.123456", "-80.1234567", "300", &p, &error));
    CHECK(p.latitude_e7 == 401234560);
    CHECK(p.latitude_hp == 0);
    CHECK(p.longitude_e7 == -801234567);
    CHECK(p.height_cm == 30000);

    CHECK(fixed_position_parse("40.123456789", "-80.123456789", "300.2567", &p, &error));
    CHECK(p.latitude_e7 == 401234567);
    CHECK(p.latitude_hp == 89);
    CHECK(p.longitude_e7 == -801234567);
    CHECK(p.longitude_hp == -89);
    CHECK(p.height_cm == 30025);
    CHECK(p.height_hp == 67);

    // More digits than the receiver holds are rounded
    CHECK(fixed_position_parse("1.0000000019", "1", "1.00005", &p, &error));
    CHECK(p.latitude_e7 == 10000000);
    CHECK(p.latitude_hp == 2);
    CHECK(p.height_hp == 1);

    CHECK(fixed_position_parse("-0.5", "10", "-12.5", &p, &error));
    CHECK(p.latitude_e7 == -5000000);
    CHECK(p.height_cm == -1250);

    CHECK(fixed_position_parse_combined("-33.8688:151.2093:58.5", &p, &error));
    CHECK(p.latitude_e7 == -338688000);
    CHECK(p.height_cm == 5850);

    const char *bad[][3] = {
        { "91", "0", "0" }, { "-91", "0", "0" }, { "0", "181", "0" }, { "10", "10", "10000" }, { "0", "0", "100" },
        { "abc", "10", "10" }, { "10", "", "10" }, { "10,5", "10", "10" }, { "1e1", "10", "10" }, { "1.", "10", "10" },
        { "--1", "10", "10" }, { ".5", "10", "10" }, { "1234567890", "10", "10" },
    };
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        CHECK(!fixed_position_parse(bad[i][0], bad[i][1], bad[i][2], &p, &error));
    }
    CHECK(!fixed_position_parse(NULL, "1", "1", &p, &error));

    CHECK(!fixed_position_parse_combined("1:2", &p, &error));
    CHECK(!fixed_position_parse_combined("1:2:3:4", &p, &error));
    CHECK(!fixed_position_parse_combined("", &p, &error));
}

// --- Stream ----------------------------------------------------------------------------------

static int ubx_count;
static uint8_t ubx_cls, ubx_id;
static uint16_t ubx_length;
static uint8_t ubx_first;
static int rtcm_count;
static uint16_t rtcm_length;

static void count_ubx(void *ctx, uint8_t cls, uint8_t id, const uint8_t *payload, uint16_t length)
{
    (void)ctx;
    ubx_count++;
    ubx_cls = cls;
    ubx_id = id;
    ubx_length = length;
    ubx_first = length ? payload[0] : 0;
}

static void count_rtcm(void *ctx, const uint8_t *frame, uint16_t length)
{
    (void)ctx;
    (void)frame;
    rtcm_count++;
    rtcm_length = length;
}

static size_t make_rtcm(uint8_t *out, uint16_t payload_length)
{
    out[0] = 0xD3;
    out[1] = (uint8_t)(payload_length >> 8);
    out[2] = (uint8_t)payload_length;
    memset(out + 3, 0x5A, payload_length);
    uint32_t crc = rtcm_crc24q(out, (size_t)payload_length + 3);
    out[payload_length + 3] = (uint8_t)(crc >> 16);
    out[payload_length + 4] = (uint8_t)(crc >> 8);
    out[payload_length + 5] = (uint8_t)crc;
    return (size_t)payload_length + 6;
}

static void reset_counts(gnss_stream_t *stream)
{
    gnss_stream_init(stream, count_ubx, count_rtcm, NULL);
    ubx_count = rtcm_count = 0;
}

static void test_stream(void)
{
    gnss_stream_t stream;
    uint8_t frame[RTCM_MAX_FRAME + 32];

    // The CRC of the published example vector for CRC-24Q
    const uint8_t vector[] = "123456789";
    CHECK(rtcm_crc24q(vector, 9) == 0xCDE703);

    // A frame built here parses back
    reset_counts(&stream);
    uint8_t payload[] = { 7, 8, 9 };
    size_t length = ubx_frame(frame, sizeof(frame), 0x06, 0x08, payload, 3);
    CHECK(length == 11);
    gnss_stream_feed(&stream, frame, length);
    CHECK(ubx_count == 1 && ubx_cls == 0x06 && ubx_id == 0x08 && ubx_length == 3 && ubx_first == 7);

    // The published checksum of a UBX-CFG-RATE poll
    length = ubx_frame(frame, sizeof(frame), 0x06, 0x08, NULL, 0);
    CHECK(frame[6] == 0x0E && frame[7] == 0x30);

    // A frame that does not fit is refused
    CHECK(ubx_frame(frame, 5, 0x06, 0x08, NULL, 0) == 0);

    // One byte at a time, with noise before and between
    reset_counts(&stream);
    uint8_t noise[] = { 0x00, 0xB5, 0x00, 0x62, 0xFF, 0xD3, 0xFF };
    gnss_stream_feed(&stream, noise, sizeof(noise));
    length = make_rtcm(frame, 100);
    for (size_t i = 0; i < length; i++) gnss_stream_feed(&stream, frame + i, 1);
    CHECK(rtcm_count == 1 && rtcm_length == 106);

    // The longest frame
    reset_counts(&stream);
    length = make_rtcm(frame, 1023);
    gnss_stream_feed(&stream, frame, length);
    CHECK(rtcm_count == 1 && rtcm_length == 1029);

    // Damage is never passed on, and the next frame still gets through
    reset_counts(&stream);
    length = make_rtcm(frame, 50);
    frame[10] ^= 0x01;
    gnss_stream_feed(&stream, frame, length);
    CHECK(rtcm_count == 0 && stream.rtcm_errors == 1);
    length = make_rtcm(frame, 50);
    gnss_stream_feed(&stream, frame, length);
    CHECK(rtcm_count == 1);

    reset_counts(&stream);
    length = ubx_frame(frame, sizeof(frame), 0x06, 0x08, payload, 3);
    frame[length - 1] ^= 0x01;
    gnss_stream_feed(&stream, frame, length);
    CHECK(ubx_count == 0 && stream.ubx_errors == 1);

    // A message too long to keep is stepped over and the stream stays in step
    reset_counts(&stream);
    uint8_t header[] = { 0xB5, 0x62, 0x0A, 0x04, 0x00, 0x10 }; // 4096 bytes, more than the longest signal list
    gnss_stream_feed(&stream, header, sizeof(header));
    static uint8_t filler[4096 + 2];
    gnss_stream_feed(&stream, filler, sizeof(filler));
    length = ubx_frame(frame, sizeof(frame), 0x01, 0x07, payload, 3);
    gnss_stream_feed(&stream, frame, length);
    CHECK(ubx_count == 1 && ubx_cls == 0x01);
}

// --- Caster protocol ---------------------------------------------------------------------------

static void test_caster_protocol(void)
{
    char request[128];
    caster_build_source_request(request, sizeof(request), "MOUNT", "secret");
    CHECK(strncmp(request, "SOURCE secret /MOUNT\r\n", 22) == 0);
    CHECK(strlen(request) >= 4 && strcmp(request + strlen(request) - 4, "\r\n\r\n") == 0);

    CHECK(caster_classify_reply("ICY 200 OK\r\n") == CASTER_REPLY_OK);
    CHECK(caster_classify_reply("HTTP/1.1 200 OK\r\n\r\n") == CASTER_REPLY_OK);
    CHECK(caster_classify_reply("SOURCETABLE 200 OK\r\n") == CASTER_REPLY_SOURCETABLE);
    CHECK(caster_classify_reply("HTTP/1.1 403 Forbidden\r\n\r\nYour IP is BANNED") == CASTER_REPLY_BANNED);
    CHECK(caster_classify_reply("ERROR - Bad Password\r\n") == CASTER_REPLY_REJECTED);
    CHECK(caster_classify_reply("HTTP/1.1 401 Unauthorized\r\n") == CASTER_REPLY_REJECTED);
    CHECK(caster_classify_reply("") == CASTER_REPLY_REJECTED);
}

// --- Status ------------------------------------------------------------------------------------

static void no_write(void *ctx, const uint8_t *data, size_t length) { (void)ctx; (void)data; (void)length; }
static void no_baud(void *ctx, uint32_t baud) { (void)ctx; (void)baud; }
static bool no_network(void *ctx) { (void)ctx; return false; }

static void test_not_configured(void)
{
    static base_station_t base;
    base_hal_t hal = { .serial_write = no_write, .serial_set_baud = no_baud, .network_ready = no_network };
    base_caster_settings_t settings = { .port = 2101 };
    base_mode_t mode = { .kind = BASE_MODE_SURVEY, .survey_accuracy_mm = 3000, .survey_seconds = 60 };

    base_init(&base, &hal, &settings, &mode, 0);
    base_tick(&base, 1000);

    char json[1024];
    int length = base_status_json(&base, json, sizeof(json));
    CHECK(length > 0 && (size_t)length < sizeof(json));
    // The caster is only the backup, so the base still gets on with its job
    CHECK(strstr(json, "\"phase\":\"finding_module\"") != NULL);
    CHECK(strstr(json, "NTRIP_NOT_CONFIGURED") != NULL);

    // Text from a caster cannot break the JSON
    strcpy(base.caster.message, "bad \"quote\" \\ here");
    base_status_json(&base, json, sizeof(json));
    CHECK(strstr(json, "\"caster_message\":\"bad  quote    here\"") != NULL);
}

// --- What the page shows --------------------------------------------------------------------------

static void feed_message(base_station_t *base, uint8_t cls, uint8_t id, const uint8_t *payload, uint16_t length)
{
    static uint8_t frame[UBX_MAX_PAYLOAD + UBX_OVERHEAD];
    size_t total = ubx_frame(frame, sizeof(frame), cls, id, payload, length);
    CHECK(total > 0);
    base_on_serial(base, frame, total);
}

static void feed_ubx(base_station_t *base, uint8_t id, const uint8_t *payload, uint16_t length)
{
    feed_message(base, UBX_CLASS_NAV, id, payload, length);
}

static void put_le32(uint8_t *p, int32_t value)
{
    uint32_t v = (uint32_t)value;
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}

static void test_page_data(void)
{
    static base_station_t base;
    base_hal_t hal = { .serial_write = no_write, .serial_set_baud = no_baud, .network_ready = no_network };
    base_caster_settings_t settings = { .port = 2101 };
    base_mode_t mode = { .kind = BASE_MODE_SURVEY, .survey_accuracy_mm = 3000, .survey_seconds = 60 };
    base_init(&base, &hal, &settings, &mode, 0);
    base_tick(&base, 1000);

    char json[1700];
    CHECK(base_sky_json(&base, json, sizeof(json)) > 0);
    CHECK(strcmp(json, "{\"age_ms\":-1,\"sats\":[]}") == 0);

    // The exact position, with the extra digits the module sends separately, and negative ones too
    uint8_t position[36] = { 0 };
    put_le32(position + 8, 1512093000);     // longitude, 1e-7 degrees
    put_le32(position + 12, -338688000);    // latitude
    put_le32(position + 16, 58500);         // height above the ellipsoid, mm
    put_le32(position + 20, 36400);         // above sea level, mm: the geoid is 22 m above the ellipsoid in Sydney
    position[24] = 7;                       // longitude, 1e-9
    position[25] = (uint8_t)(int8_t)-12;    // latitude, 1e-9
    position[26] = 3;                       // height, 0.1 mm
    position[27] = (uint8_t)(int8_t)-2;     // above sea level, 0.1 mm
    feed_ubx(&base, UBX_NAV_HPPOSLLH, position, sizeof(position));

    int length = base_status_json(&base, json, sizeof(json));
    CHECK(strstr(json, "\"lat\":-33.868800012,") != NULL);
    CHECK(strstr(json, "\"lon\":151.209300007,") != NULL);
    CHECK(strstr(json, "\"height_m\":58.5003,") != NULL);
    CHECK(strstr(json, "\"height_msl_m\":36.3998,") != NULL);

    // The web page and MQTT each keep a margin after the status for what they add
    CHECK(length > 0 && length < 1100);

    // A position just south of the equator still has its sign
    memset(position + 8, 0, 8);
    position[25] = (uint8_t)(int8_t)-5;
    position[24] = 0;
    feed_ubx(&base, UBX_NAV_HPPOSLLH, position, sizeof(position));
    base_status_json(&base, json, sizeof(json));
    CHECK(strstr(json, "\"lat\":-0.000000005,") != NULL);

    // The satellite list: 40 satellites is more than the old limit on a message's length
    uint8_t sky[8 + 12 * 40] = { 0 };
    sky[5] = 40;
    for (int i = 0; i < 40; i++) {
        uint8_t *entry = sky + 8 + 12 * i;
        entry[0] = (uint8_t)(i % 4 == 3 ? 6 : i % 4);
        entry[1] = (uint8_t)(i + 1);
        entry[2] = (uint8_t)(20 + i);
        entry[3] = (uint8_t)(int8_t)(i == 39 ? -91 : 5 + i);
        entry[4] = (uint8_t)((i * 9) & 0xFF);
        entry[5] = (uint8_t)((i * 9) >> 8);
        entry[8] = i % 2 == 0 ? 0x08 : 0x00;
    }
    base_tick(&base, 1500);
    feed_ubx(&base, UBX_NAV_SAT, sky, sizeof(sky));
    base_tick(&base, 1700);

    length = base_sky_json(&base, json, sizeof(json));
    CHECK(length > 0 && (size_t)length < sizeof(json));
    CHECK(strncmp(json, "{\"age_ms\":200,\"sats\":[[0,1,20,5,0,1],[1,2,21,6,9,0],", 47) == 0);
    CHECK(strstr(json, "[6,40,59,-91,351,0]]}") != NULL);

    // The whole list from a full sky fits the page's buffer
    uint8_t full[8 + 12 * BASE_MAX_SATELLITES];
    memset(full, 0xFF, sizeof(full));
    full[5] = BASE_MAX_SATELLITES;
    feed_ubx(&base, UBX_NAV_SAT, full, sizeof(full));
    length = base_sky_json(&base, json, sizeof(json));
    CHECK(length > 0 && (size_t)length < sizeof(json));
}

// --- Bands -------------------------------------------------------------------------------------

static void put_signal(uint8_t *message, int index, uint8_t gnss, uint8_t id, uint8_t signal, uint8_t cno, bool used)
{
    uint8_t *entry = message + 8 + 16 * index;
    memset(entry, 0, 16);
    entry[0] = gnss;
    entry[1] = id;
    entry[2] = signal;
    entry[6] = cno;
    entry[10] = used ? 0x08 : 0x00;
    message[5] = (uint8_t)(index + 1);
}

// A sky with this many GPS satellites heard on L1, and the first of them on L2 as well
static void feed_sky_bands(base_station_t *base, int first, int second)
{
    static uint8_t message[8 + 16 * 64];
    memset(message, 0, sizeof(message));
    int index = 0;
    for (int i = 0; i < first; i++) put_signal(message, index++, 0, (uint8_t)(i + 1), 0, 40, true);
    for (int i = 0; i < second; i++) put_signal(message, index++, 0, (uint8_t)(i + 1), 3, 35, false);
    feed_ubx(base, UBX_NAV_SIG, message, (uint16_t)(8 + 16 * index));
}

// The module's answer to the band settings asked for, with the second band of the constellations given switched off
static void feed_band_settings(base_station_t *base, bool gps_second, bool others_second, bool qzss_second, int leave_out)
{
    static const uint32_t KEYS[][3] = {
        { 0x1031001F, 0x10310001, 0x10310003 }, { 0x10310021, 0x10310007, 0x1031000A }, { 0x10310022, 0x1031000D, 0x1031000E },
        { 0x10310025, 0x10310018, 0x1031001A }, { 0x10310024, 0x10310012, 0x10310015 },
    };
    uint8_t payload[4 + 5 * 15] = { 1, 0, 0, 0 };
    size_t at = 4;
    for (int i = 0; i < 5; i++) {
        for (int which = 0; which < 3; which++) {
            if (3 * i + which == leave_out) continue;
            put_le32(payload + at, (int32_t)KEYS[i][which]);
            payload[at + 4] = which < 2 ? 1 : i == 0 ? gps_second : i == 4 ? qzss_second : others_second;
            at += 5;
        }
    }
    feed_message(base, UBX_CLASS_CFG, UBX_CFG_VALGET, payload, (uint16_t)at);
}

static void test_bands(void)
{
    static base_station_t base;
    base_hal_t hal = { .serial_write = no_write, .serial_set_baud = no_baud, .network_ready = no_network };
    base_caster_settings_t settings = { .port = 2101 };
    base_mode_t mode = { .kind = BASE_MODE_SURVEY, .survey_accuracy_mm = 3000, .survey_seconds = 60 };
    base_init(&base, &hal, &settings, &mode, 0);
    base_tick(&base, 1000);

    static char json[3400];
    CHECK(base_signals_json(&base, json, sizeof(json)) > 0);
    CHECK(strcmp(json, "{\"age_ms\":-1,\"settings_age_ms\":-1,\"second_band\":\"unknown\",\"request\":\"none\",\"settings\":[],\"signals\":[]}") == 0);

    // Not until the module is found and configured
    CHECK(!base_enable_second_band(&base));
    CHECK(base.bands_request == BASE_BANDS_IDLE);

    // Each band of each constellation, one signal searched for but not heard, and signals that are in no band
    static uint8_t message[8 + 16 * 16];
    memset(message, 0, sizeof(message));
    put_signal(message, 0, 0, 1, 0, 40, true);      // GPS L1C/A
    put_signal(message, 1, 0, 1, 3, 30, false);     // GPS L2C
    put_signal(message, 2, 2, 5, 0, 44, true);      // Galileo E1
    put_signal(message, 3, 2, 5, 5, 38, false);     // Galileo E5b
    put_signal(message, 4, 3, 20, 0, 35, false);    // BeiDou B1I
    put_signal(message, 5, 3, 20, 2, 0, false);     // BeiDou B2I, not heard
    put_signal(message, 6, 6, 3, 0, 33, false);     // GLONASS L1
    put_signal(message, 7, 6, 3, 2, 25, false);     // GLONASS L2
    put_signal(message, 8, 1, 133, 0, 30, false);   // SBAS
    put_signal(message, 9, 2, 5, 3, 30, false);     // Galileo E5a, which this module does not have
    base_tick(&base, 2000);
    feed_ubx(&base, UBX_NAV_SIG, message, 8 + 16 * 10);
    base_tick(&base, 2300);

    base_signals_json(&base, json, sizeof(json));
    CHECK(strstr(json, "{\"age_ms\":300,") == json);
    CHECK(strstr(json, "\"signals\":[[0,1,1,40,1],[0,1,2,30,0],[2,5,1,44,1],[2,5,2,38,0],[3,20,1,35,0],[6,3,1,33,0],[6,3,2,25,0],"
                       "[1,133,0,30,0],[2,5,0,30,0]]}") != NULL);

    base_status_json(&base, json, sizeof(json));
    CHECK(strstr(json, "\"bands\":{\"second\":\"unknown\",\"l1\":[4,2,40],\"l2\":[3,0,30]}") != NULL);

    // L1 only, as from an antenna made for it: a warning once it has lasted, so not while the second band comes back
    feed_sky_bands(&base, 12, 0);
    feed_sky_bands(&base, 12, 0);
    base_status_json(&base, json, sizeof(json));
    CHECK(strstr(json, "SINGLE_BAND") == NULL);
    feed_sky_bands(&base, 12, 0);
    base_status_json(&base, json, sizeof(json));
    CHECK(strstr(json, "\"errors\":[\"NTRIP_NOT_CONFIGURED\",\"SINGLE_BAND\"]") != NULL);
    CHECK(strstr(json, "\"l1\":[12,12,40],\"l2\":[0,0,0]") != NULL);

    // Gone as soon as the second band is heard
    feed_sky_bands(&base, 12, 9);
    base_status_json(&base, json, sizeof(json));
    CHECK(strstr(json, "SINGLE_BAND") == NULL);

    // A weak second band is a warning too, but a sky with few satellites is not judged
    for (int i = 0; i < 3; i++) feed_sky_bands(&base, 12, 5);
    CHECK(base.errors & BASE_ERROR_SINGLE_BAND);
    for (int i = 0; i < 3; i++) feed_sky_bands(&base, 7, 0);
    CHECK(!(base.errors & BASE_ERROR_SINGLE_BAND));

    // The module's settings: the second band off everywhere, as found on a base that sent L1 only
    feed_band_settings(&base, false, false, false, -1);
    base_signals_json(&base, json, sizeof(json));
    CHECK(strstr(json, "\"second_band\":\"off\"") != NULL);
    CHECK(strstr(json, "\"settings\":[[0,1,1,0],[2,1,1,0],[3,1,1,0],[6,1,1,0],[5,1,1,0]]") != NULL);
    base_status_json(&base, json, sizeof(json));
    CHECK(strstr(json, "\"bands\":{\"second\":\"off\",") != NULL);

    feed_band_settings(&base, true, false, false, -1);
    base_signals_json(&base, json, sizeof(json));
    CHECK(strstr(json, "\"second_band\":\"partly\"") != NULL);

    // QZSS is not seen here, so its second band does not count
    feed_band_settings(&base, true, true, false, -1);
    base_signals_json(&base, json, sizeof(json));
    CHECK(strstr(json, "\"second_band\":\"on\"") != NULL);

    // An answer missing a setting changes nothing
    feed_band_settings(&base, false, false, false, 5);
    base_signals_json(&base, json, sizeof(json));
    CHECK(strstr(json, "\"second_band\":\"on\"") != NULL);

    // The longest signal list the module can send, of the longest numbers, still fits the page's buffer
    static uint8_t full[8 + 16 * 255];
    memset(full, 0xFF, sizeof(full));
    full[5] = 255;
    feed_ubx(&base, UBX_NAV_SIG, full, sizeof(full));
    CHECK(base.signal_count == BASE_MAX_SIGNALS);
    base.bands_request = BASE_BANDS_ON_FOR_NOW;
    int length = base_signals_json(&base, json, sizeof(json));
    CHECK(length > 0 && (size_t)length < sizeof(json));

    // The status still leaves the web page and MQTT their margin
    length = base_status_json(&base, json, sizeof(json));
    CHECK(length > 0 && length < 1100);
}

// --- Setting up the module -----------------------------------------------------------------------

static uint8_t sent[64][128];
static size_t sent_length[64];
static int sent_count;

static void record_write(void *ctx, const uint8_t *data, size_t length)
{
    (void)ctx;
    if (sent_count < 64 && length <= sizeof(sent[0])) {
        memcpy(sent[sent_count], data, length);
        sent_length[sent_count++] = length;
    }
}

// The value given for this key in a CFG-VALSET frame, or -1 when the key is not in it
static int64_t valset_value(const uint8_t *frame, size_t length, uint32_t key)
{
    if (length < 12 || frame[2] != UBX_CLASS_CFG || frame[3] != UBX_CFG_VALSET) return -1;
    static const uint8_t SIZES[] = { 0, 1, 1, 2, 4 };
    size_t end = length - 2;
    for (size_t at = 6 + 4; at + 4 <= end;) {
        uint32_t k = (uint32_t)frame[at] | ((uint32_t)frame[at + 1] << 8) | ((uint32_t)frame[at + 2] << 16) | ((uint32_t)frame[at + 3] << 24);
        uint8_t size = SIZES[(k >> 28) & 7u];
        if (k == key) {
            int64_t value = 0;
            for (uint8_t i = 0; i < size; i++) value |= (int64_t)frame[at + 4 + i] << (8 * i);
            return value;
        }
        at += 4u + size;
    }
    return -1;
}

static void feed_ack(base_station_t *base, uint8_t id)
{
    uint8_t ack[2] = { UBX_CLASS_CFG, id };
    feed_message(base, UBX_CLASS_ACK, UBX_ACK_ACK, ack, 2);
}

static void test_configuration_messages(void)
{
    static base_station_t base;
    base_hal_t hal = { .serial_write = record_write, .serial_set_baud = no_baud, .network_ready = no_network };
    base_caster_settings_t settings = { .port = 2101 };
    base_mode_t mode = { .kind = BASE_MODE_FIXED };
    const char *error = NULL;
    CHECK(fixed_position_parse("40.602809870", "-80.073553310", "293.0042", &mode.fixed, &error));
    sent_count = 0;
    base_init(&base, &hal, &settings, &mode, 0);

    // Looking for the module: it asks for one setting, the measurement rate, at the first speed tried
    base_tick(&base, 1000);
    CHECK(sent_count == 1 && sent[0][2] == UBX_CLASS_CFG && sent[0][3] == UBX_CFG_VALGET);
    CHECK(sent_length[0] == 8 + 8 && sent[0][10] == 0x01 && sent[0][13] == 0x30);

    // Any answer finds it. Each step is a CFG-VALSET to RAM, sent once the one before is acknowledged.
    uint8_t answer[10] = { 1, 0, 0, 0, 0x01, 0x00, 0x21, 0x30, 0xE8, 0x03 };
    feed_message(&base, UBX_CLASS_CFG, UBX_CFG_VALGET, answer, sizeof(answer));
    static char json[1500];
    int before = sent_count;
    for (int i = 0; i < 20; i++) {
        base_tick(&base, 1100 + 10 * i);
        if (sent_count > before) {
            before = sent_count;
            feed_ack(&base, UBX_CFG_VALSET);
        }
        base_status_json(&base, json, sizeof(json));
        if (strstr(json, "\"phase\":\"running\"") != NULL) break;
    }
    CHECK(strstr(json, "\"phase\":\"running\"") != NULL);
    CHECK(sent_count == 1 + 7 + 1);

    for (int i = 1; i < sent_count; i++) {
        CHECK(sent[i][2] == UBX_CLASS_CFG && sent[i][3] == UBX_CFG_VALSET);
        CHECK(sent[i][7] == 0x01);    // RAM
    }

    // The port: UART1 at 230400, UBX, NMEA and RTCM3 in, and UBX and RTCM3 out with no NMEA
    CHECK(valset_value(sent[1], sent_length[1], 0x40520001) == 230400);
    CHECK(valset_value(sent[1], sent_length[1], 0x10730002) == 1);
    CHECK(valset_value(sent[1], sent_length[1], 0x10740001) == 1);
    CHECK(valset_value(sent[1], sent_length[1], 0x10740002) == 0);
    CHECK(valset_value(sent[1], sent_length[1], 0x10740004) == 1);

    // One measurement a second, on GPS time
    CHECK(valset_value(sent[2], sent_length[2], 0x30210001) == 1000);
    CHECK(valset_value(sent[2], sent_length[2], 0x30210002) == 1);
    CHECK(valset_value(sent[2], sent_length[2], 0x20210003) == 1);

    // The module's errors and warnings as UBX-INF, and its standalone fix alongside time mode
    CHECK(valset_value(sent[3], sent_length[3], 0x20920002) == 0x03);
    CHECK(valset_value(sent[4], sent_length[4], 0x10170001) == 1);

    // Every correction message off, then the mode off, then fixed at the position, to the last digit
    CHECK(valset_value(sent[5], sent_length[5], 0x2091035F) == 0);
    CHECK(valset_value(sent[5], sent_length[5], 0x20910304) == 0);
    CHECK(valset_value(sent[6], sent_length[6], 0x20030001) == 0);
    CHECK(valset_value(sent[7], sent_length[7], 0x20030001) == 2);
    CHECK(valset_value(sent[7], sent_length[7], 0x20030002) == 1);
    CHECK(valset_value(sent[7], sent_length[7], 0x40030009) == 406028098);
    CHECK(valset_value(sent[7], sent_length[7], 0x4003000A) == (uint32_t)-800735533);
    CHECK(valset_value(sent[7], sent_length[7], 0x4003000B) == 29300);
    CHECK(valset_value(sent[7], sent_length[7], 0x2003000C) == 70);
    CHECK(valset_value(sent[7], sent_length[7], 0x2003000D) == (uint8_t)(int8_t)-10);
    CHECK(valset_value(sent[7], sent_length[7], 0x2003000E) == 42);

    // Then the corrections on: MSM4 for each constellation and the position every second, the GLONASS biases every 10
    const uint32_t ONCE_A_SECOND[] = { 0x209102BE, 0x2091035F, 0x20910364, 0x20910369, 0x2091036E };
    for (size_t i = 0; i < 5; i++) CHECK(valset_value(sent[8], sent_length[8], ONCE_A_SECOND[i]) == 1);
    CHECK(valset_value(sent[8], sent_length[8], 0x20910304) == 10);

    // Running, it asks for the standalone fix with the rest of its status
    sent_count = 0;
    base_tick(&base, 5000);
    bool standalone_polled = false;
    for (int i = 0; i < sent_count; i++) standalone_polled |= sent[i][2] == UBX_CLASS_NAV2 && sent[i][3] == UBX_NAV_PVT;
    CHECK(standalone_polled);
}

static void feed_nak(base_station_t *base, uint8_t id)
{
    uint8_t nak[2] = { UBX_CLASS_CFG, id };
    feed_message(base, UBX_CLASS_ACK, UBX_ACK_NAK, nak, 2);
}

// An older module refuses the new settings: it is still configured and runs, and the standalone fix is not asked for
static void test_optional_settings_refused(void)
{
    static base_station_t base;
    base_hal_t hal = { .serial_write = record_write, .serial_set_baud = no_baud, .network_ready = no_network };
    base_caster_settings_t settings = { .port = 2101 };
    base_mode_t mode = { .kind = BASE_MODE_FIXED };
    const char *error = NULL;
    CHECK(fixed_position_parse("40.602809870", "-80.073553310", "293.0042", &mode.fixed, &error));
    sent_count = 0;
    base_init(&base, &hal, &settings, &mode, 0);
    base_tick(&base, 1000);
    uint8_t answer[10] = { 1, 0, 0, 0, 0x01, 0x00, 0x21, 0x30, 0xE8, 0x03 };
    feed_message(&base, UBX_CLASS_CFG, UBX_CFG_VALGET, answer, sizeof(answer));

    static char json[1500];
    int before = sent_count;
    for (int i = 0; i < 20; i++) {
        base_tick(&base, 1100 + 10 * i);
        if (sent_count > before) {
            before = sent_count;
            const uint8_t *last = sent[sent_count - 1];
            bool optional = valset_value(last, sent_length[sent_count - 1], 0x20920002) != -1
                            || valset_value(last, sent_length[sent_count - 1], 0x10170001) != -1;
            if (optional) feed_nak(&base, UBX_CFG_VALSET);
            else feed_ack(&base, UBX_CFG_VALSET);
        }
        base_status_json(&base, json, sizeof(json));
        if (strstr(json, "\"phase\":\"running\"") != NULL) break;
    }
    CHECK(strstr(json, "\"phase\":\"running\"") != NULL);
    CHECK(sent_count == 1 + 7 + 1);    // Each refused once, and not sent again
    CHECK(strstr(json, "GPS_NOT_CONNECTED") == NULL);

    sent_count = 0;
    base_tick(&base, 5000);
    CHECK(sent_count > 0);
    for (int i = 0; i < sent_count; i++) CHECK(sent[i][2] != UBX_CLASS_NAV2);
}

// --- Direct link -------------------------------------------------------------------------------

static void test_direct_requests(void)
{
    CHECK(direct_is_stream_request("GET /base HTTP/1.0\r\n\r\n"));
    CHECK(direct_is_stream_request("GET /anything HTTP/1.1\r\n\r\n"));
    CHECK(!direct_is_stream_request("GET / HTTP/1.0\r\n\r\n"));
    CHECK(!direct_is_stream_request("GET /"));
    CHECK(!direct_is_stream_request("SOURCE secret /base\r\n\r\n"));
    CHECK(!direct_is_stream_request("POST /base HTTP/1.0\r\n\r\n"));
    CHECK(!direct_is_stream_request(""));
}

static void test_direct_drops_a_stuck_rover(void)
{
    int ends[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, ends) == 0);
    fcntl(ends[0], F_SETFL, fcntl(ends[0], F_GETFL, 0) | O_NONBLOCK);

    static direct_server_t server;
    direct_server_init(&server, 0);
    server.rovers[0].fd = ends[0];
    server.rovers[0].streaming = true;
    CHECK(direct_server_rover_count(&server) == 1);

    // Nothing reads the other end, so this fills up. It must never wait for it, or the GPS module would be held up.
    static const uint8_t frame[1000];
    for (int i = 0; i < 100000 && direct_server_rover_count(&server) == 1; i++) direct_server_send(&server, frame, sizeof(frame));

    CHECK(direct_server_rover_count(&server) == 0);
    CHECK(server.rovers[0].fd == -1);
    close(ends[1]);
}

// --- Position check ----------------------------------------------------------------------------

// A sky of satellites spread over elevation and azimuth, each with the residual a base whose antenna is (east, north,
// up) metres from its configured position would see: -u.d, a clock part every satellite shares, and up to a metre of
// noise either way, rounded to the 0.1 m the module reports
static unsigned noise_state = 12345;
static double noise(void)
{
    noise_state = noise_state * 1103515245u + 12345u;
    return ((noise_state >> 8) & 0xFFFF) / 32767.5 - 1.0;
}

static size_t make_sky(position_check_satellite_t *sky, size_t count, double east, double north, double up, double clock)
{
    const double rad = 3.14159265358979323846 / 180.0;
    for (size_t i = 0; i < count; i++) {
        int elevation = 10 + (int)((i * 37) % 76), azimuth = (int)((i * 83) % 360);
        double e = cos(elevation * rad) * sin(azimuth * rad), n = cos(elevation * rad) * cos(azimuth * rad), u = sin(elevation * rad);
        double residual = -(e * east + n * north + u * up) + clock + noise();
        sky[i] = (position_check_satellite_t){ .elevation = (int8_t)elevation, .azimuth = (int16_t)azimuth,
                                               .residual_dm = (int16_t)lround(residual * 10), .used = true };
    }
    return count;
}

static bool near(double value, double wanted, double within) { return fabs(value - wanted) <= within; }

static void test_position_offset(void)
{
    position_check_satellite_t sky[40];
    position_offset_t offset;
    char words[120];

    // The base of 2026-12-06: its fixed height 251 m below the antenna, with the clock far off as well
    size_t count = make_sky(sky, 24, 0, 0, 251, 3000);
    CHECK(position_offset_estimate(sky, count, &offset) == POSITION_OFFSET_OK);
    CHECK(near(offset.up_m, 251, 2) && near(offset.east_m, 0, 1.5) && near(offset.north_m, 0, 1.5));
    CHECK(near(offset.clock_m, 3000, 2));
    CHECK(offset.satellites == 24 && offset.rms_m < 1.0f && offset.dop < 3.0f);
    position_offset_words(offset.east_m, offset.north_m, offset.up_m, "fixed position", words, sizeof(words));
    CHECK(strcmp(words, "the fixed position looks about 250 m too low") == 0);

    // A survey that ended 13 m south-west of the antenna: the antenna is 13 m north-east of where the base says
    count = make_sky(sky, 24, 9.19, 9.19, 0, -40);
    CHECK(position_offset_estimate(sky, count, &offset) == POSITION_OFFSET_OK);
    CHECK(near(offset.east_m, 9.19, 1.5) && near(offset.north_m, 9.19, 1.5) && near(offset.up_m, 0, 2.5));
    position_offset_words(offset.east_m, offset.north_m, offset.up_m, "surveyed position", words, sizeof(words));
    CHECK(strcmp(words, "the surveyed position looks about 13 m south-west of the antenna") == 0);

    // The same with as few satellites as it takes
    count = make_sky(sky, POSITION_CHECK_MIN_SATELLITES, 9.19, 9.19, 0, 0);
    CHECK(position_offset_estimate(sky, count, &offset) == POSITION_OFFSET_OK);
    CHECK(near(hypot(offset.east_m, offset.north_m), 13, 4));

    // That survey's height, 167 m low, is what matters next to its 7.8 m sideways
    count = make_sky(sky, 24, 5.5, 5.5, 167, 0);
    CHECK(position_offset_estimate(sky, count, &offset) == POSITION_OFFSET_OK);
    position_offset_words(offset.east_m, offset.north_m, offset.up_m, "surveyed position", words, sizeof(words));
    CHECK(strcmp(words, "the surveyed position looks about 170 m too low") == 0);

    // Right, apart from the noise
    count = make_sky(sky, 24, 0, 0, 0, 12);
    CHECK(position_offset_estimate(sky, count, &offset) == POSITION_OFFSET_OK);
    CHECK(sqrt(offset.east_m * offset.east_m + offset.north_m * offset.north_m + offset.up_m * offset.up_m) < 3);
    position_offset_words(offset.east_m, offset.north_m, offset.up_m, "fixed position", words, sizeof(words));
    CHECK(strcmp(words, "the fixed position looks right, to within a few meters") == 0);

    // One satellite 80 m out, as from a reflection, is left out and changes nothing
    count = make_sky(sky, 20, 9.19, 9.19, 0, 0);
    sky[7].residual_dm = (int16_t)(sky[7].residual_dm + 800);
    CHECK(position_offset_estimate(sky, count, &offset) == POSITION_OFFSET_OK);
    CHECK(offset.satellites == 19);
    CHECK(near(offset.east_m, 9.19, 1.5) && near(offset.north_m, 9.19, 1.5) && near(offset.up_m, 0, 2.5));

    // Satellites the module does not use, and those too low or with no elevation, are not counted
    count = make_sky(sky, 24, 0, 0, 251, 0);
    for (size_t i = 0; i < count; i += 2) sky[i].residual_dm = 30000, sky[i].used = false;
    sky[1].elevation = -91;
    sky[3].elevation = 2;
    CHECK(position_offset_estimate(sky, count, &offset) == POSITION_OFFSET_OK);
    CHECK(offset.satellites == 10 && near(offset.up_m, 251, 3));

    // Too few
    count = make_sky(sky, POSITION_CHECK_MIN_SATELLITES - 1, 0, 0, 251, 0);
    CHECK(position_offset_estimate(sky, count, &offset) == POSITION_OFFSET_TOO_FEW);

    // All at one elevation: height and clock cannot be told apart
    count = make_sky(sky, 12, 0, 0, 251, 0);
    for (size_t i = 0; i < count; i++) sky[i].elevation = 45;
    CHECK(position_offset_estimate(sky, count, &offset) == POSITION_OFFSET_POOR_SPREAD);

    // A module that leaves every residual at zero
    count = make_sky(sky, 24, 0, 0, 0, 0);
    for (size_t i = 0; i < count; i++) sky[i].residual_dm = 0;
    CHECK(position_offset_estimate(sky, count, &offset) == POSITION_OFFSET_NO_RESIDUALS);

    // Residuals that no one offset explains
    count = make_sky(sky, 24, 0, 0, 0, 0);
    for (size_t i = 0; i < count; i++) sky[i].residual_dm = (int16_t)((i % 2 ? 1 : -1) * (150 + 37 * (int)i));
    CHECK(position_offset_estimate(sky, count, &offset) == POSITION_OFFSET_INCONSISTENT);

    // The rest of the words
    position_offset_words(0, 0, -42, "fixed position", words, sizeof(words));
    CHECK(strcmp(words, "the fixed position looks about 42 m too high") == 0);
    position_offset_words(-30, 0, 40, "fixed position", words, sizeof(words));
    CHECK(strcmp(words, "the fixed position looks about 40 m too low and 30 m east of the antenna") == 0);
    position_offset_words(0, -1234, 0, "fixed position", words, sizeof(words));
    CHECK(strcmp(words, "the fixed position looks about 1230 m north of the antenna") == 0);
}

static void test_position_watch(void)
{
    static position_check_t check;
    position_check_reset(&check);
    position_offset_t far = { .up_m = 251, .satellites = 20 }, close = { .east_m = 2, .satellites = 20 };
    float east, north, up;

    CHECK(position_check_state(&check, 0) == POSITION_CHECK_OFF);
    position_check_add(&check, POSITION_OFFSET_TOO_FEW, NULL, 1000);
    CHECK(position_check_state(&check, 1000) == POSITION_CHECK_WAITING);

    // Over the line, every 5 seconds: raised once that has lasted a minute, not before
    uint32_t t = 10000;
    for (; t < 10000 + POSITION_CHECK_HOLD_MS; t += 5000) {
        position_check_add(&check, POSITION_OFFSET_OK, &far, t);
        CHECK(position_check_state(&check, t) == POSITION_CHECK_OK);
    }
    // A sky too poor for one estimate does not start it again
    position_check_add(&check, POSITION_OFFSET_POOR_SPREAD, NULL, t - 2000);
    position_check_add(&check, POSITION_OFFSET_OK, &far, t);
    CHECK(position_check_state(&check, t) == POSITION_CHECK_FAR);
    CHECK(position_check_recent(&check, t, &east, &north, &up) == 12 && near(up, 251, 0.01));

    // It stays raised, with nothing new, until estimates under the lower line have lasted a minute
    CHECK(position_check_state(&check, t + 600000) == POSITION_CHECK_FAR);
    position_offset_t middle = { .up_m = 25 };
    position_check_add(&check, POSITION_OFFSET_OK, &middle, t += 5000);
    CHECK(position_check_state(&check, t) == POSITION_CHECK_FAR);
    uint32_t cleared_from = t + 5000;
    for (t = cleared_from; t < cleared_from + POSITION_CHECK_HOLD_MS; t += 5000) {
        position_check_add(&check, POSITION_OFFSET_OK, &close, t);
        CHECK(position_check_state(&check, t) == POSITION_CHECK_FAR);
    }
    position_check_add(&check, POSITION_OFFSET_OK, &close, t);
    CHECK(position_check_state(&check, t) == POSITION_CHECK_OK);
    CHECK(position_check_recent(&check, t, &east, &north, &up) == 12 && near(east, 2, 0.01) && near(up, 0, 0.01));

    // One estimate under the line on the way up starts the minute again
    position_check_reset(&check);
    position_check_add(&check, POSITION_OFFSET_OK, &far, 0);
    position_check_add(&check, POSITION_OFFSET_OK, &close, 30000);
    position_check_add(&check, POSITION_OFFSET_OK, &far, 35000);
    position_check_add(&check, POSITION_OFFSET_OK, &far, 70000);
    CHECK(position_check_state(&check, 70000) == POSITION_CHECK_OK);
    position_check_add(&check, POSITION_OFFSET_OK, &far, 95000);
    CHECK(position_check_state(&check, 95000) == POSITION_CHECK_FAR);

    // Long without an estimate, it says so, and why when the module gives no residuals
    position_check_reset(&check);
    position_check_add(&check, POSITION_OFFSET_OK, &close, 0);
    position_check_add(&check, POSITION_OFFSET_NO_RESIDUALS, NULL, 70000);
    CHECK(position_check_state(&check, 70000) == POSITION_CHECK_NO_RESIDUALS);
    CHECK(position_check_recent(&check, 70000, &east, &north, &up) == 0);
}

// --- The position check in the base ----------------------------------------------------------------

// Finds the module and acknowledges each setting until the base reaches the phase named, or gives up after 200 ticks
static uint32_t bring_up(base_station_t *base, uint32_t now, const char *phase)
{
    uint8_t answer[10] = { 1, 0, 0, 0, 0x01, 0x00, 0x21, 0x30, 0xE8, 0x03 };
    base_tick(base, now);
    feed_message(base, UBX_CLASS_CFG, UBX_CFG_VALGET, answer, sizeof(answer));
    char wanted[48], json[1500];
    snprintf(wanted, sizeof(wanted), "\"phase\":\"%s\"", phase);
    int before = sent_count;
    for (int i = 0; i < 200; i++) {
        base_tick(base, now += 10);
        if (sent_count > before) {
            before = sent_count;
            if (sent[sent_count - 1][3] == UBX_CFG_VALSET) feed_ack(base, UBX_CFG_VALSET);
        }
        base_status_json(base, json, sizeof(json));
        if (strstr(json, wanted) != NULL) break;
    }
    CHECK(strstr(json, wanted) != NULL);
    return now;
}

static void feed_pvt(base_station_t *base, uint8_t fix_type, int32_t height_mm, uint32_t h_acc_mm, uint32_t v_acc_mm)
{
    uint8_t pvt[92] = { 0 };
    pvt[20] = fix_type;
    pvt[21] = fix_type ? 0x01 : 0x00;    // gnssFixOK
    pvt[23] = 20;
    put_le32(pvt + 32, height_mm);
    put_le32(pvt + 40, (int32_t)h_acc_mm);
    put_le32(pvt + 44, (int32_t)v_acc_mm);
    feed_ubx(base, UBX_NAV_PVT, pvt, sizeof(pvt));
}

// A UBX-NAV-SAT of these satellites, each with its residual
static void feed_residuals(base_station_t *base, const position_check_satellite_t *sky, size_t count)
{
    static uint8_t message[8 + 12 * 40];
    memset(message, 0, sizeof(message));
    message[4] = 1;
    message[5] = (uint8_t)count;
    for (size_t i = 0; i < count; i++) {
        uint8_t *entry = message + 8 + 12 * i;
        entry[0] = (uint8_t)(i % 4 == 3 ? 6 : i % 4);
        entry[1] = (uint8_t)(i + 1);
        entry[2] = 42;
        entry[3] = (uint8_t)sky[i].elevation;
        entry[4] = (uint8_t)sky[i].azimuth;
        entry[5] = (uint8_t)(sky[i].azimuth >> 8);
        entry[6] = (uint8_t)sky[i].residual_dm;
        entry[7] = (uint8_t)((uint16_t)sky[i].residual_dm >> 8);
        entry[8] = sky[i].used ? 0x08 : 0x00;
    }
    feed_ubx(base, UBX_NAV_SAT, message, (uint16_t)(8 + 12 * count));
}

// Seconds of a base in time mode: a NAV-PVT each second, as it is polled, and every 5 a satellite list with the
// residuals the antenna being (east, north, up) from the position given leaves
static uint32_t time_mode_for(base_station_t *base, uint32_t now, int seconds, double east, double north, double up)
{
    position_check_satellite_t sky[24];
    for (int s = 0; s < seconds; s++) {
        base_tick(base, now += 1000);
        feed_pvt(base, 5, 34400, 0, 0);
        if (s % 5 == 0) feed_residuals(base, sky, make_sky(sky, 24, east, north, up, 150));
    }
    return now;
}

static void test_base_position_check(void)
{
    static base_station_t base;
    base_hal_t hal = { .serial_write = record_write, .serial_set_baud = no_baud, .network_ready = no_network };
    base_caster_settings_t settings = { .port = 2101 };
    base_mode_t mode = { .kind = BASE_MODE_FIXED };
    const char *error = NULL;
    // The real base's position, with the height it had for weeks: 34.4 m above the ellipsoid, 251 m too low
    CHECK(fixed_position_parse("40.60288940", "-80.07347971", "34.4", &mode.fixed, &error));
    sent_count = 0;
    base_init(&base, &hal, &settings, &mode, 0);
    uint32_t now = bring_up(&base, 1000, "running");

    static char json[1500];
    base_status_json(&base, json, sizeof(json));
    CHECK(strstr(json, "\"position_check\":{\"state\":\"off\"}") != NULL);

    // In time mode, a module that reports no residuals is said to
    position_check_satellite_t sky[24];
    feed_pvt(&base, 5, 34400, 0, 0);
    make_sky(sky, 24, 0, 0, 0, 0);
    for (int i = 0; i < 24; i++) sky[i].residual_dm = 0;
    feed_residuals(&base, sky, 24);
    base_status_json(&base, json, sizeof(json));
    CHECK(strstr(json, "\"position_check\":{\"state\":\"no_residuals\"}") != NULL);

    // A satellite list every 5 seconds with the residuals a wrong height leaves, in time mode: the first 55 seconds
    // of them are not yet enough
    now = time_mode_for(&base, now, 60, 0, 0, 251);
    CHECK(!(base.errors & BASE_ERROR_POSITION_FAR));
    base_status_json(&base, json, sizeof(json));
    CHECK(strstr(json, "\"position_check\":{\"state\":\"ok\",") != NULL);
    now = time_mode_for(&base, now, 1, 0, 0, 251);
    CHECK(base.errors & BASE_ERROR_POSITION_FAR);

    int length = base_status_json(&base, json, sizeof(json));
    CHECK(strstr(json, "\"position_check\":{\"state\":\"far\",\"source\":\"residuals\",") != NULL);
    CHECK(strstr(json, "\"satellites\":24,") != NULL);
    CHECK(strstr(json, "\"words\":\"the fixed position looks about 250 m too low\"}") != NULL);
    CHECK(strstr(json, ",\"BASE_POSITION_FAR\"]}") != NULL);
    // Still within the margin the web page and MQTT keep
    CHECK(length > 0 && length < 1100);

    // A module that doubts its position may drop out of time mode for a while: the warning stays
    feed_pvt(&base, 3, 285000, 1500, 2500);
    feed_residuals(&base, sky, make_sky(sky, 24, 0, 0, 0, 0));
    CHECK(base.errors & BASE_ERROR_POSITION_FAR);

    // A new position is checked afresh, and the warning goes with the old one
    now = time_mode_for(&base, now, 10, 0, 0, 251);
    CHECK(base.errors & BASE_ERROR_POSITION_FAR);
    CHECK(base_set_fixed(&base, "40.60288940", "-80.07347971", "285.474", &error));
    base_tick(&base, now += 10);
    CHECK(!(base.errors & BASE_ERROR_POSITION_FAR));
    base_status_json(&base, json, sizeof(json));
    CHECK(strstr(json, "\"position_check\":{\"state\":\"off\"}") != NULL);
}

// The module's standalone fix (UBX-NAV2-PVT): 3D, gnssFixOK, at this position
static void feed_standalone(base_station_t *base, int32_t latitude_e7, int32_t longitude_e7, int32_t height_mm)
{
    uint8_t pvt[92] = { 0 };
    pvt[20] = 3;
    pvt[21] = 0x01;
    pvt[23] = 18;
    put_le32(pvt + 24, longitude_e7);
    put_le32(pvt + 28, latitude_e7);
    put_le32(pvt + 32, height_mm);
    put_le32(pvt + 40, 1500);
    put_le32(pvt + 44, 2500);
    feed_message(base, UBX_CLASS_NAV2, UBX_NAV_PVT, pvt, sizeof(pvt));
}

// Seconds in time mode with a standalone fix each second: the antenna at (latitude, longitude, height), and the
// residuals a position (east, north, up) away from it leaves
static uint32_t standalone_for(base_station_t *base, uint32_t now, int seconds, int32_t latitude_e7, int32_t longitude_e7,
                               int32_t height_mm, double east, double north, double up)
{
    position_check_satellite_t sky[24];
    for (int s = 0; s < seconds; s++) {
        base_tick(base, now += 1000);
        feed_pvt(base, 5, 34400, 0, 0);
        feed_standalone(base, latitude_e7, longitude_e7, height_mm);
        if (s % 5 == 0) feed_residuals(base, sky, make_sky(sky, 24, east, north, up, 150));
    }
    return now;
}

static void test_base_standalone_check(void)
{
    static base_station_t base;
    base_hal_t hal = { .serial_write = record_write, .serial_set_baud = no_baud, .network_ready = no_network };
    base_caster_settings_t settings = { .port = 2101 };
    base_mode_t mode = { .kind = BASE_MODE_FIXED };
    const char *error = NULL;
    static char json[1500];

    // The right position, with the antenna 13 m off it to the north-east, as the survey midway was: shown, but under the
    // line for a warning
    CHECK(fixed_position_parse("40.60288940", "-80.07347971", "285.474", &mode.fixed, &error));
    sent_count = 0;
    base_init(&base, &hal, &settings, &mode, 0);
    uint32_t now = bring_up(&base, 1000, "running");
    // 9.19 m north is 828e-7 degrees here, and 9.19 m east 1087e-7
    now = standalone_for(&base, now, 90, 406028894 + 828, -800734797 + 1087, 285474 + 400, 9.19, 9.19, 0.4);
    CHECK(!(base.errors & BASE_ERROR_POSITION_FAR));
    base_status_json(&base, json, sizeof(json));
    CHECK(strstr(json, "\"position_check\":{\"state\":\"ok\",\"source\":\"standalone\",") != NULL);
    CHECK(strstr(json, "\"satellites\":18,") != NULL);
    CHECK(strstr(json, "\"words\":\"the fixed position looks about 13 m south-west of the antenna\"") != NULL);
    // The residuals' answer alongside, for comparing the two on a real module
    const char *fit = strstr(json, ",\"fit\":[");
    double fit_east = 0, fit_north = 0, fit_up = 0;
    CHECK(fit != NULL && sscanf(fit, ",\"fit\":[%lf,%lf,%lf]}", &fit_east, &fit_north, &fit_up) == 3);
    CHECK(near(fit_east, 9.19, 1.0) && near(fit_north, 9.19, 1.0) && near(fit_up, 0.4, 1.5));

    // The height entered 251 m too low: the standalone fix says so within a minute
    CHECK(base_set_fixed(&base, "40.60288940", "-80.07347971", "34.4", &error));
    sent_count = 0;
    now = bring_up(&base, now, "running");
    now = standalone_for(&base, now, 60, 406028894, -800734797, 285474, 0, 0, 251);
    CHECK(!(base.errors & BASE_ERROR_POSITION_FAR));
    now = standalone_for(&base, now, 2, 406028894, -800734797, 285474, 0, 0, 251);
    CHECK(base.errors & BASE_ERROR_POSITION_FAR);
    int length = base_status_json(&base, json, sizeof(json));
    CHECK(strstr(json, "\"position_check\":{\"state\":\"far\",\"source\":\"standalone\",") != NULL);
    CHECK(strstr(json, "\"words\":\"the fixed position looks about 250 m too low\"") != NULL);
    CHECK(length > 0 && length < 1100);

    // Without the standalone fix, the residuals take over, and still find it far
    now = time_mode_for(&base, now, 10, 0, 0, 251);
    CHECK(base.errors & BASE_ERROR_POSITION_FAR);
    base_status_json(&base, json, sizeof(json));
    CHECK(strstr(json, "\"source\":\"residuals\"") != NULL);
}

// The module's own check of a fixed position, passed on as soon as it says so, and for 10 minutes after
static void test_module_warning(void)
{
    static base_station_t base;
    base_hal_t hal = { .serial_write = record_write, .serial_set_baud = no_baud, .network_ready = no_network };
    base_caster_settings_t settings = { .port = 2101 };
    base_mode_t mode = { .kind = BASE_MODE_FIXED };
    const char *error = NULL;
    static char json[1500];
    CHECK(fixed_position_parse("40.60288940", "-80.07347971", "34.4", &mode.fixed, &error));
    sent_count = 0;
    base_init(&base, &hal, &settings, &mode, 0);
    uint32_t now = bring_up(&base, 1000, "running");

    const char text[] = "Base station position seems incorrect\"\x01";
    feed_message(&base, UBX_CLASS_INF, UBX_INF_WARNING, (const uint8_t *)text, (uint16_t)(sizeof(text) - 1));
    CHECK(base.errors & BASE_ERROR_POSITION_FAR);
    base_status_json(&base, json, sizeof(json));
    // Made safe for JSON as it was read
    CHECK(strstr(json, "\"module_message\":\"Base station position seems incorrect  \",") != NULL);

    // The longest the status gets: every error, the longest message, and the check with both answers
    static char longest[1500];
    char long_text[100];
    memset(long_text, 'x', sizeof(long_text));
    feed_message(&base, UBX_CLASS_INF, UBX_INF_ERROR, (const uint8_t *)long_text, sizeof(long_text));
    now = standalone_for(&base, now, 6, 406028894, -800734797, 285474, 0, 0, 251);
    base.errors = 0x3FF;
    int length = base_status_json(&base, longest, sizeof(longest));
    CHECK(strstr(longest, "\"fit\":[") != NULL && strstr(longest, "\"module_message\":\"xxx") != NULL);
    CHECK(length > 0 && length < 1100);
    base.errors = BASE_ERROR_POSITION_FAR;

    // Other messages are shown, and do not raise it
    now = time_mode_for(&base, now, 610, 0, 0, 0);
    CHECK(!(base.errors & BASE_ERROR_POSITION_FAR));
    base_status_json(&base, json, sizeof(json));
    CHECK(strstr(json, "module_message") == NULL);
    const char other[] = "Antenna short";
    feed_message(&base, UBX_CLASS_INF, UBX_INF_ERROR, (const uint8_t *)other, (uint16_t)(sizeof(other) - 1));
    CHECK(!(base.errors & BASE_ERROR_POSITION_FAR));
    base_status_json(&base, json, sizeof(json));
    CHECK(strstr(json, "\"module_message\":\"Antenna short\",") != NULL);
}

static void test_survey_starts_from_a_settled_fix(void)
{
    static base_station_t base;
    base_hal_t hal = { .serial_write = record_write, .serial_set_baud = no_baud, .network_ready = no_network };
    base_caster_settings_t settings = { .port = 2101 };
    base_mode_t mode = { .kind = BASE_MODE_SURVEY, .survey_accuracy_mm = 2000, .survey_seconds = 300 };
    sent_count = 0;
    base_init(&base, &hal, &settings, &mode, 0);
    uint32_t now = bring_up(&base, 1000, "settling");
    base_tick(&base, now += 10);

    // The mode off, then the navigation restarted without its last position, and no survey yet
    int restarts = 0, surveys = 0;
    for (int i = 0; i < sent_count; i++) {
        if (sent[i][2] == UBX_CLASS_CFG && sent[i][3] == 0x04) {
            restarts++;
            CHECK(sent_length[i] == 8 + 4 && sent[i][6] == 0x10 && sent[i][7] == 0x00 && sent[i][8] == 0x02);
        }
        if (valset_value(sent[i], sent_length[i], 0x20030001) == 0) CHECK(restarts == 0);
        if (valset_value(sent[i], sent_length[i], 0x20030001) == 1) surveys++;
    }
    CHECK(restarts == 1 && surveys == 0);

    // A fix from before the restart takes effect does not count
    feed_pvt(&base, 3, 285000, 1500, 2500);
    CHECK(!base.settling);

    // Then a fix that is not good enough, and one whose height is still on its way
    uint32_t t = now + 3000;
    base_tick(&base, t);
    feed_pvt(&base, 3, 285000, 12000, 20000);
    CHECK(!base.settling);
    for (int i = 0; i < 20; i++) {
        base_tick(&base, t += 1000);
        feed_pvt(&base, 3, 120000 + 8000 * i, 1500, 2500);
    }
    CHECK(base.settling && t - base.settled_since_ms < 2000);

    // Steady: the survey starts once that has held for 30 seconds, not before
    uint32_t steady_from = t + 1000;
    for (t = steady_from; t - steady_from < base.settle_hold_ms; t += 1000) {
        sent_count = 0;
        base_tick(&base, t);
        feed_pvt(&base, 3, 285400 + (int32_t)(t % 3000), 1500, 2500);
        for (int i = 0; i < sent_count; i++) CHECK(valset_value(sent[i], sent_length[i], 0x20030001) == -1);
    }
    char json[1500];
    base_status_json(&base, json, sizeof(json));
    CHECK(strstr(json, "\"phase\":\"settling\"") != NULL);
    int survey_at = -1;
    sent_count = 0;
    for (int i = 0; i < 10 && survey_at < 0; i++) {
        base_tick(&base, t += 10);
        for (int j = 0; j < sent_count; j++) {
            if (valset_value(sent[j], sent_length[j], 0x20030001) == 1) survey_at = j;
        }
    }
    CHECK(survey_at >= 0 && valset_value(sent[survey_at], sent_length[survey_at], 0x40030010) == 300);
    feed_ack(&base, UBX_CFG_VALSET);
    base_tick(&base, t += 10);
    base_status_json(&base, json, sizeof(json));
    CHECK(strstr(json, "\"phase\":\"surveying\"") != NULL);

    // A module found again needs no second restart, and a survey never waits more than 3 minutes
    sent_count = 0;
    base_tick(&base, t += 6000);    // Silence: it is looked for again
    t = bring_up(&base, t, "settling");
    for (int i = 0; i < sent_count; i++) CHECK(!(sent[i][2] == UBX_CLASS_CFG && sent[i][3] == 0x04));
    uint32_t settle_start = t;
    while (t - settle_start < 180000) {
        base_tick(&base, t += 1000);
        feed_pvt(&base, 0, 0, 0, 0);
        base_status_json(&base, json, sizeof(json));
        if (strstr(json, "\"phase\":\"settling\"") == NULL) break;
    }
    CHECK(t - settle_start >= 179000);
    CHECK(strstr(json, "\"phase\":\"configuring\"") != NULL);

    // Asking for a survey again restarts the navigation again
    sent_count = 0;
    base_set_survey(&base, 2000, 300);
    base_tick(&base, t += 10);
    t = bring_up(&base, t, "settling");
    base_tick(&base, t += 10);
    restarts = 0;
    for (int i = 0; i < sent_count; i++) restarts += sent[i][2] == UBX_CLASS_CFG && sent[i][3] == 0x04;
    CHECK(restarts == 1);
}

// --- Updates -----------------------------------------------------------------------------------

static void test_update_policy(void)
{
    const char *us = "gps-base-station";

    CHECK(update_decide(us, "1.1.0", us, "1.2.0", "", false) == UPDATE_INSTALL);

    // The server can offer an older build, when someone pins it or activates it to roll back
    CHECK(update_decide(us, "1.2.0", us, "1.1.0", "", true) == UPDATE_INSTALL);

    CHECK(update_decide(us, "1.1.0", us, "1.1.0", "", false) == UPDATE_SKIP_SAME_VERSION);
    CHECK(update_decide(us, "1.1.0", us, "1.1.0", "", true) == UPDATE_SKIP_SAME_VERSION);

    // Never another device's firmware, even when asked for by id
    CHECK(update_decide(us, "1.1.0", "SolarControlV2", "9.9.9", "", false) == UPDATE_REFUSE_WRONG_PROJECT);
    CHECK(update_decide(us, "1.1.0", "SolarControlV2", "9.9.9", "", true) == UPDATE_REFUSE_WRONG_PROJECT);

    // A release that rolled back is not installed again by itself, but a later one is, and it can be retried on purpose
    CHECK(update_decide(us, "1.1.0", us, "1.2.0", "1.2.0", false) == UPDATE_REFUSE_FAILED_BEFORE);
    CHECK(update_decide(us, "1.1.0", us, "1.2.1", "1.2.0", false) == UPDATE_INSTALL);
    CHECK(update_decide(us, "1.1.0", us, "1.2.0", "1.2.0", true) == UPDATE_INSTALL);

    // An install waits while a rover takes corrections from here, and for 2 minutes after the last one left
    CHECK(!update_waits_for_rover(false, 0, false));
    CHECK(update_waits_for_rover(true, 0, false));
    CHECK(update_waits_for_rover(true, UPDATE_ROVER_QUIET_S - 1, false));
    CHECK(!update_waits_for_rover(true, UPDATE_ROVER_QUIET_S, false));
    CHECK(!update_waits_for_rover(true, 3600, false));

    // Asked for by id, it installs with a rover connected
    CHECK(!update_waits_for_rover(true, 0, true));
}

int main(void)
{
    test_fixed_position();
    test_stream();
    test_caster_protocol();
    test_not_configured();
    test_page_data();
    test_bands();
    test_configuration_messages();
    test_optional_settings_refused();
    test_direct_requests();
    test_direct_drops_a_stuck_rover();
    test_update_policy();
    test_position_offset();
    test_position_watch();
    test_base_position_check();
    test_base_standalone_check();
    test_module_warning();
    test_survey_starts_from_a_settled_fix();

    printf(failures ? "%d FAILED\n" : "all core tests passed\n", failures);
    return failures ? 1 : 0;
}
