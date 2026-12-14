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
#include "../src/core/control.h"
#include "../src/core/crypto.h"
#include "../src/core/direct_server.h"
#include "../src/core/fixed_position.h"
#include "../src/core/gnss_clock.h"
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

// --- Hashing ---------------------------------------------------------------------------------------

static void hex_of(const uint8_t *data, size_t length, char *out)
{
    for (size_t i = 0; i < length; i++) sprintf(out + 2 * i, "%02x", data[i]);
}

static bool digest_is(const uint8_t digest[CRYPTO_SHA256_BYTES], const char *hex)
{
    char text[2 * CRYPTO_SHA256_BYTES + 1];
    hex_of(digest, CRYPTO_SHA256_BYTES, text);
    return strcmp(text, hex) == 0;
}

// The host's own SHA-256 and HMAC, which stand in for mbedtls's here, against the standards' own examples
static void test_sha256(void)
{
    uint8_t digest[CRYPTO_SHA256_BYTES];

    CHECK(crypto_sha256("", 0, digest));
    CHECK(digest_is(digest, "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"));
    CHECK(crypto_sha256("abc", 3, digest));
    CHECK(digest_is(digest, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"));
    const char *two_blocks = "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq";
    CHECK(crypto_sha256(two_blocks, strlen(two_blocks), digest));
    CHECK(digest_is(digest, "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1"));
    static uint8_t million[1000000];
    memset(million, 'a', sizeof(million));
    CHECK(crypto_sha256(million, sizeof(million), digest));
    CHECK(digest_is(digest, "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0"));

    // RFC 4231, test case 2, in two parts as a signature's topic and body are
    CHECK(crypto_hmac_sha256((const uint8_t *)"Jefe", 4, "what do ya", 10, " want for nothing?", 18, digest));
    CHECK(digest_is(digest, "5bdcc146bf60754e6a042426089575c75a003f089d2739839dec58b964ec3843"));

    // Test case 6: a key longer than a block is hashed first
    uint8_t long_key[131];
    memset(long_key, 0xaa, sizeof(long_key));
    const char *data = "Test Using Larger Than Block-Size Key - Hash Key First";
    CHECK(crypto_hmac_sha256(long_key, sizeof(long_key), data, strlen(data), NULL, 0, digest));
    CHECK(digest_is(digest, "60e431591ee0b67f0d8a26aacbf5b77f8e0bc6213728c5140546040f0ee37f54"));
}

// --- The portal's signed commands -----------------------------------------------------------------
//
// The vectors are the protocol's own (signing-vectors.json, kept in the aximetric and gps-rider repositories), which
// the portal and the mower reproduce too. Their master secret is for tests only.

#define VECTOR_MAC "aa-bb-cc-dd-ee-ff"
#define KEY1_TEXT "MvvgtBPYvC0w4xEf9y07yxSA6bJAp7p334jezxvOVx0"
#define KEY2_TEXT "F6LhegMv6Tc67xIf0WCS29QGLqjMBtK0TrIOlWEZHgk"
#define KEY1_CODE "rider-key:v1:1:" KEY1_TEXT
#define KEY2_CODE "rider-key:v1:2:" KEY2_TEXT
#define MOWER_CONTROL "riders/" VECTOR_MAC "/control"
#define BASE_CONTROL "bases/" VECTOR_MAC "/control"
#define BASE_RESPONSES "bases/" VECTOR_MAC "/responses"
#define NOW_UTC 1794100000000LL

static const char DRIVE_BODY[] = "{\"type\":\"drive\",\"mac\":\"aa-bb-cc-dd-ee-ff\",\"ts\":1794100000000,\"nonce\":\"AAAAAAAAAAAAAAAAAAAAAA\",\"session\":\"s1\",\"seq\":7,\"head\":0.25,\"side\":-0.1}";
static const char DRIVE_ENVELOPE[] = "{\"v\":1,\"kid\":1,\"body\":\"{\\\"type\\\":\\\"drive\\\",\\\"mac\\\":\\\"aa-bb-cc-dd-ee-ff\\\",\\\"ts\\\":1794100000000,\\\"nonce\\\":\\\"AAAAAAAAAAAAAAAAAAAAAA\\\",\\\"session\\\":\\\"s1\\\",\\\"seq\\\":7,\\\"head\\\":0.25,\\\"side\\\":-0.1}\",\"sig\":\"_A0ToHzPaFBDehxJLJYLkpj3n_i59dwCP8E8pPXbaKQ\"}";
static const char ZONE_BODY[] = "{\"type\":\"zone_put\",\"mac\":\"aa-bb-cc-dd-ee-ff\",\"ts\":1794100000500,\"nonce\":\"BBBBBBBBBBBBBBBBBBBBBB\",\"zone\":{\"id\":\"z1\",\"version\":3,\"name\":\"Задний двор – back lawn ✓\",\"outer\":[[40.1,-80.1],[40.1001,-80.1],[40.1001,-80.0999]],\"holes\":[]}}";
static const char RUN_BODY[] = "{\"type\":\"run\",\"mac\":\"aa-bb-cc-dd-ee-ff\",\"ts\":1794100001000,\"nonce\":\"CCCCCCCCCCCCCCCCCCCCCC\",\"run_id\":\"r1\",\"state\":\"running\",\"sub\":\"follow\",\"progress\":0.42}";

static control_key_t key_from(const char *code)
{
    control_key_t key = { 0 };
    CHECK(control_parse_pairing_code(code, &key));
    return key;
}

// A string as JSON.stringify writes one, which is how the portal and the mower put a body in its envelope
static void quoted(const char *text, char *out, size_t capacity)
{
    size_t n = 0;
    out[n++] = '"';
    for (const char *p = text; *p && n + 3 < capacity; p++) {
        if (*p == '"' || *p == '\\') out[n++] = '\\';
        out[n++] = *p;
    }
    out[n++] = '"';
    out[n] = '\0';
}

// A string as the portal's C# writer puts it, with every quote and everything not ASCII as \uXXXX, and what is past
// U+FFFF as a surrogate pair
static void quoted_escaped(const char *text, char *out, size_t capacity)
{
    size_t n = 0;
    out[n++] = '"';
    for (const unsigned char *p = (const unsigned char *)text; *p && n + 16 < capacity;) {
        uint32_t code;
        int extra;
        if (*p < 0x80) { code = *p; extra = 0; }
        else if (*p < 0xE0) { code = *p & 0x1F; extra = 1; }
        else if (*p < 0xF0) { code = *p & 0x0F; extra = 2; }
        else { code = *p & 0x07; extra = 3; }
        p++;
        for (int i = 0; i < extra; i++) code = code << 6 | (*p++ & 0x3F);

        if (code == '"' || code >= 0x80) {
            if (code >= 0x10000) {
                code -= 0x10000;
                n += (size_t)sprintf(out + n, "\\u%04x\\u%04x", 0xD800 + (code >> 10), 0xDC00 + (code & 0x3FF));
            } else {
                n += (size_t)sprintf(out + n, "\\u%04X", code);
            }
        } else {
            if (code == '\\') out[n++] = '\\';
            out[n++] = (char)code;
        }
    }
    out[n++] = '"';
    out[n] = '\0';
}

// An envelope as the portal seals one, with its body as JSON.stringify or C# writes it
static void seal_test(const control_key_t *key, const char *topic, uint32_t kid, const char *body, bool escaped, char *out, size_t capacity)
{
    char sig[CONTROL_SIGNATURE_CHARS + 1];
    CHECK(control_sign(key->key, topic, body, strlen(body), sig));
    char text[3000];
    if (escaped) quoted_escaped(body, text, sizeof(text));
    else quoted(body, text, sizeof(text));
    snprintf(out, capacity, "{\"v\":1,\"kid\":%u,\"body\":%s,\"sig\":\"%s\"}", kid, text, sig);
}

static void command_body(char *out, size_t capacity, const char *type, const char *mac, long long ts, const char *nonce)
{
    snprintf(out, capacity, "{\"type\":\"%s\",\"mac\":\"%s\",\"ts\":%lld,\"nonce\":\"%s\"}", type, mac, ts, nonce);
}

static control_error_t open_text(control_t *control, const char *text, bool have_utc, int64_t utc_ms, uint32_t now_ms, control_command_t *command)
{
    return control_open(control, text, strlen(text), have_utc, utc_ms, now_ms, command);
}

// A signed command for this base, as the portal sends it, checked at the time it was sent
static control_error_t open_command(control_t *control, const control_key_t *key, const char *type, const char *nonce, uint32_t now_ms,
                                    control_command_t *command)
{
    char body[300];
    char envelope[700];
    command_body(body, sizeof(body), type, VECTOR_MAC, NOW_UTC, nonce);
    seal_test(key, BASE_CONTROL, key->generation, body, false, envelope, sizeof(envelope));
    return open_text(control, envelope, true, NOW_UTC, now_ms, command);
}

static void test_signing_vectors(void)
{
    // The keys come from the master secret, with the mower's MAC and the generation
    const char *master = "test-only-master-secret-do-not-use-0123456789";
    const char *derive[] = { "rider-control|" VECTOR_MAC "|1", "rider-control|" VECTOR_MAC "|2" };
    const char *keys[] = { KEY1_TEXT, KEY2_TEXT };
    char text[64];
    for (int i = 0; i < 2; i++) {
        uint8_t derived[CONTROL_KEY_BYTES];
        CHECK(crypto_hmac_sha256((const uint8_t *)master, strlen(master), derive[i], strlen(derive[i]), NULL, 0, derived));
        CHECK(control_base64url(derived, sizeof(derived), text, sizeof(text)) == CONTROL_SIGNATURE_CHARS);
        CHECK(strcmp(text, keys[i]) == 0);
    }

    // The pairing codes, and the fingerprints both sides show
    control_key_t key1 = key_from(KEY1_CODE);
    CHECK(key1.paired && key1.generation == 1);
    CHECK(control_base64url(key1.key, sizeof(key1.key), text, sizeof(text)) == 43 && strcmp(text, KEY1_TEXT) == 0);
    char fingerprint[CONTROL_FINGERPRINT_CHARS + 1];
    control_fingerprint(key1.key, fingerprint);
    CHECK(strcmp(fingerprint, "5eab8a27a9c3b5f2") == 0);

    control_key_t key2 = key_from(KEY2_CODE);
    CHECK(key2.paired && key2.generation == 2);
    control_fingerprint(key2.key, fingerprint);
    CHECK(strcmp(fingerprint, "3fbf91bc37f01851") == 0);

    // As pasted, with spaces and a line break around it
    control_key_t pasted = { 0 };
    CHECK(control_parse_pairing_code("  " KEY1_CODE "\r\n", &pasted));
    CHECK(pasted.generation == 1 && memcmp(pasted.key, key1.key, sizeof(key1.key)) == 0);
    CHECK(control_parse_pairing_code("rider-key:v1:999999:" KEY1_TEXT, &pasted) && pasted.generation == 999999);

    // Too small a buffer for base64url writes nothing
    CHECK(control_base64url(key1.key, sizeof(key1.key), text, 43) == 0);

    const char *bad[] = {
        "",
        KEY1_TEXT,
        "rider-key:v2:1:" KEY1_TEXT,
        "rider-key:v1::" KEY1_TEXT,
        "rider-key:v1:0:" KEY1_TEXT,                                    // Generations start at 1
        "rider-key:v1:1000000:" KEY1_TEXT,
        "rider-key:v1:-1:" KEY1_TEXT,
        "rider-key:v1:1 " KEY1_TEXT,
        "rider-key:v1:1:MvvgtBPYvC0w4xEf9y07yxSA6bJAp7p334jezxvOVx",     // A character short
        "rider-key:v1:1:" KEY1_TEXT "0",
        "rider-key:v1:1:MvvgtBPYvC0w4xEf9y07yxSA6bJAp7p334jezxvOV+0",    // Standard base64, not base64url
        "rider-key:v1:1:MvvgtBPYvC0w4xEf9y07yxSA6bJAp7p334jezxvOVx=",
        "rider-key:v1:1:MvvgtBPYvC0w4xEf9y07yxSA6b Ap7p334jezxvOVx0",
        "Rider-key:v1:1:" KEY1_TEXT,
    };
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        control_key_t untouched = { .generation = 77 };
        CHECK(!control_parse_pairing_code(bad[i], &untouched));
        CHECK(!untouched.paired && untouched.generation == 77);
    }

    // Each case's signature, over its topic and body
    char sig[CONTROL_SIGNATURE_CHARS + 1];
    CHECK(control_sign(key1.key, MOWER_CONTROL, DRIVE_BODY, strlen(DRIVE_BODY), sig));
    CHECK(strcmp(sig, "_A0ToHzPaFBDehxJLJYLkpj3n_i59dwCP8E8pPXbaKQ") == 0);
    CHECK(control_sign(key1.key, MOWER_CONTROL, ZONE_BODY, strlen(ZONE_BODY), sig));
    CHECK(strcmp(sig, "iNBbsx1F2dwGCzAoOglzC2cLH23vgc3Ep4IeFL6TRxk") == 0);
    CHECK(control_sign(key2.key, "riders/" VECTOR_MAC "/run", RUN_BODY, strlen(RUN_BODY), sig));
    CHECK(strcmp(sig, "I-HtatY5eTJscWFWOyojdqBhsWZqylxV24aOCK7rkT8") == 0);
    // The same body for another topic is signed differently
    CHECK(control_sign(key1.key, "riders/" VECTOR_MAC "/run", DRIVE_BODY, strlen(DRIVE_BODY), sig));
    CHECK(strcmp(sig, "QnS72oiHvCSFc5f4HbikwG2pk0bBitXdMF6exIio24w") == 0);

    // The envelopes are read as the portal and the mower write them. This one is the vectors' own, character for
    // character, and the tests below seal theirs the same way.
    char envelope[3000];
    seal_test(&key1, MOWER_CONTROL, 1, DRIVE_BODY, false, envelope, sizeof(envelope));
    CHECK(strcmp(envelope, DRIVE_ENVELOPE) == 0);

    static control_t control;
    control_command_t command;
    control_init(&control, VECTOR_MAC, MOWER_CONTROL);
    control_set_key(&control, &key1);
    CHECK(open_text(&control, DRIVE_ENVELOPE, true, NOW_UTC, 1000, &command) == CONTROL_OK);
    CHECK(strcmp(control.body, DRIVE_BODY) == 0);
    CHECK(strcmp(command.type, "drive") == 0 && command.action == CONTROL_ACTION_UNKNOWN);
    CHECK(strcmp(command.nonce, "AAAAAAAAAAAAAAAAAAAAAA") == 0 && command.ts == NOW_UTC);

    // Text that is not ASCII, as it is in the vectors, and as the portal's C# writes it: every quote and every letter
    // as \uXXXX. Either way it is the same body, and the same signature.
    seal_test(&key1, MOWER_CONTROL, 1, ZONE_BODY, false, envelope, sizeof(envelope));
    CHECK(open_text(&control, envelope, true, NOW_UTC + 500, 1000, &command) == CONTROL_OK);
    CHECK(strcmp(control.body, ZONE_BODY) == 0);
    seal_test(&key1, MOWER_CONTROL, 1, ZONE_BODY, true, envelope, sizeof(envelope));
    CHECK(strstr(envelope, "\\u0022zone_put\\u0022") != NULL && strstr(envelope, "\\u0417\\u0430\\u0434") != NULL);
    CHECK(strstr(envelope, "\\u2013 back lawn \\u2713") != NULL);
    CHECK(open_text(&control, envelope, true, NOW_UTC + 500, 7000, &command) == CONTROL_OK);
    CHECK(strcmp(control.body, ZONE_BODY) == 0);

    // A second key generation, on another topic
    control_init(&control, VECTOR_MAC, "riders/" VECTOR_MAC "/run");
    control_set_key(&control, &key2);
    seal_test(&key2, "riders/" VECTOR_MAC "/run", 2, RUN_BODY, false, envelope, sizeof(envelope));
    CHECK(open_text(&control, envelope, true, NOW_UTC + 1000, 1000, &command) == CONTROL_OK);
    CHECK(strcmp(control.body, RUN_BODY) == 0);

    // Past U+FFFF, a surrogate pair in the envelope is the character's four bytes in the body
    control_init(&control, VECTOR_MAC, BASE_CONTROL);
    control_set_key(&control, &key1);
    const char *emoji = "{\"type\":\"restart\",\"mac\":\"aa-bb-cc-dd-ee-ff\",\"ts\":1794100000000,\"nonce\":\"emoji-nonce-0001\",\"note\":\"\xF0\x9F\x98\x80\"}";
    seal_test(&key1, BASE_CONTROL, 1, emoji, true, envelope, sizeof(envelope));
    CHECK(strstr(envelope, "\\ud83d\\ude00") != NULL);
    CHECK(open_text(&control, envelope, true, NOW_UTC, 1000, &command) == CONTROL_OK);
    CHECK(strcmp(control.body, emoji) == 0);

    // Half a pair on its own is U+FFFD, as Node writes it, so the base checks the bytes the portal signed
    const char *lone_signed = "{\"type\":\"restart\",\"mac\":\"aa-bb-cc-dd-ee-ff\",\"ts\":1794100000000,\"nonce\":\"lone-surrogate-01\",\"note\":\"\xEF\xBF\xBD\"}";
    CHECK(control_sign(key1.key, BASE_CONTROL, lone_signed, strlen(lone_signed), sig));
    snprintf(envelope, sizeof(envelope),
             "{\"v\":1,\"kid\":1,\"body\":\"{\\\"type\\\":\\\"restart\\\",\\\"mac\\\":\\\"aa-bb-cc-dd-ee-ff\\\",\\\"ts\\\":1794100000000,"
             "\\\"nonce\\\":\\\"lone-surrogate-01\\\",\\\"note\\\":\\\"\\ud800\\\"}\",\"sig\":\"%s\"}", sig);
    CHECK(open_text(&control, envelope, true, NOW_UTC, 1000, &command) == CONTROL_OK);
    CHECK(strcmp(control.body, lone_signed) == 0);
}

static void test_control_checks(void)
{
    control_key_t key1 = key_from(KEY1_CODE);
    control_key_t key2 = key_from(KEY2_CODE);
    static control_t control;
    control_init(&control, VECTOR_MAC, BASE_CONTROL);
    control_set_key(&control, &key1);
    control_command_t command;
    char body[1200];
    char envelope[3000];

    for (int error = CONTROL_OK; error <= CONTROL_REPLAY; error++) CHECK(control_error_name((control_error_t)error) != NULL);
    CHECK(strcmp(control_error_name(CONTROL_CLOCK_UNSYNCED), "CLOCK_UNSYNCED") == 0);
    CHECK(strcmp(control_error_name(CONTROL_KEY_GENERATION), "KEY_GENERATION") == 0);

    // Good: restart and bands_on, answered
    CHECK(open_command(&control, &key1, "restart", "good-restart-0001", 1000, &command) == CONTROL_OK);
    CHECK(command.error == CONTROL_OK && command.answer && command.action == CONTROL_ACTION_RESTART);
    CHECK(strcmp(command.type, "restart") == 0 && strcmp(command.nonce, "good-restart-0001") == 0);
    CHECK(command.have_ts && command.ts == NOW_UTC);
    CHECK(open_command(&control, &key1, "bands_on", "good-bands-on-001", 1000, &command) == CONTROL_OK);
    CHECK(command.answer && command.action == CONTROL_ACTION_BANDS_ON);

    // A type the base does not know passes the checks, and is answered UNKNOWN_TYPE by whoever acts on it
    CHECK(open_command(&control, &key1, "reboot", "good-unknown-0001", 1000, &command) == CONTROL_OK);
    CHECK(command.answer && command.action == CONTROL_ACTION_UNKNOWN && strcmp(command.type, "reboot") == 0);
    CHECK(open_command(&control, &key1, "restart_now_please_and_then_some_more", "good-unknown-0002", 1000, &command) == CONTROL_OK);
    CHECK(command.action == CONTROL_ACTION_UNKNOWN && strlen(command.type) == CONTROL_MAX_TYPE);
    CHECK(strncmp(command.type, "restart_now_please_and_then_some", CONTROL_MAX_TYPE) == 0);
    // Not a restart with something hidden after it, and nothing unprintable reaches the log
    CHECK(open_command(&control, &key1, "restart\\u0000", "good-unknown-0003", 1000, &command) == CONTROL_OK);
    CHECK(command.action == CONTROL_ACTION_UNKNOWN && strcmp(command.type, "restart?") == 0);
    CHECK(open_command(&control, &key1, "\\u0007bands_on", "good-unknown-0004", 1000, &command) == CONTROL_OK);
    CHECK(command.action == CONTROL_ACTION_UNKNOWN && strcmp(command.type, "?bands_on") == 0);

    // TOO_LARGE: more than the MQTT client's buffer. Exactly that much is still read.
    command_body(body, sizeof(body), "restart", VECTOR_MAC, NOW_UTC, "exactly-1024-bytes");
    seal_test(&key1, BASE_CONTROL, 1, body, false, envelope, sizeof(envelope));
    size_t length = strlen(envelope);
    memset(envelope + length, ' ', CONTROL_MAX_MESSAGE + 1 - length);
    envelope[CONTROL_MAX_MESSAGE + 1] = '\0';
    CHECK(control_open(&control, envelope, CONTROL_MAX_MESSAGE + 1, true, NOW_UTC, 1000, &command) == CONTROL_TOO_LARGE && !command.answer);
    CHECK(control_open(&control, envelope, CONTROL_MAX_MESSAGE, true, NOW_UTC, 1000, &command) == CONTROL_OK);

    // MALFORMED: not JSON, not an object, or no string body. Never answered.
    const char *malformed[] = {
        "",
        "not json",
        "[1]",
        "\"text\"",
        "{\"v\":1}",
        "{\"v\":1,\"body\":{}}",
        "{\"v\":1,\"body\":null}",
        "{\"v\":1,\"body\":\"{}\"} x",
        "{\"v\":1,\"body\":\"{}\"",
        "{\"v\":1,\"body\":\"a\tb\"}",            // A raw tab in a string
        "{\"v\":1,\"body\":\"\\x\"}",            // No such escape
        "{\"v\":1,\"body\":\"\\u12\"}",
        "{\"v\":01,\"body\":\"{}\"}",
        "{\"v\":1,,\"body\":\"{}\"}",
        "{\"v\":1,\"body\":\"{}\",}",
        "{'v':1,'body':'{}'}",
        "{\"v\":1,\"body\":\"{}\",\"x\":tru}",
        "{\"v\":1,\"body\":\"{}\",\"x\":-}",
        "{\"v\":1,\"body\":\"{}\",\"x\":1.}",
        "{\"v\":1,\"body\":\"{}\",\"x\":[1,]}",
    };
    for (size_t i = 0; i < sizeof(malformed) / sizeof(malformed[0]); i++) {
        CHECK(open_text(&control, malformed[i], true, NOW_UTC, 1000, &command) == CONTROL_MALFORMED);
        CHECK(!command.answer);
    }
    // A string cut short by a NUL is not taken as the end of the message
    const char with_nul[] = "{\"v\":1,\"body\":\"{}\0\"}";
    CHECK(control_open(&control, with_nul, sizeof(with_nul) - 1, true, NOW_UTC, 1000, &command) == CONTROL_MALFORMED);

    // Nesting is bounded, so a message cannot use up the stack. Anything a command needs is far shallower. (Unsigned,
    // so it gets as far as UNSIGNED once the envelope reads.)
    char quoted_body[600];
    command_body(body, sizeof(body), "restart", VECTOR_MAC, NOW_UTC, "deep-nesting-0001");
    quoted(body, quoted_body, sizeof(quoted_body));
    const struct { int depth; control_error_t expected; } nesting[] = { { 15, CONTROL_UNSIGNED }, { 16, CONTROL_MALFORMED }, { 200, CONTROL_MALFORMED } };
    for (size_t i = 0; i < sizeof(nesting) / sizeof(nesting[0]); i++) {
        int used = snprintf(envelope, sizeof(envelope), "{\"v\":1,\"body\":%s,\"x\":", quoted_body);
        for (int level = 0; level < nesting[i].depth; level++) envelope[used++] = '[';
        for (int level = 0; level < nesting[i].depth; level++) envelope[used++] = ']';
        strcpy(envelope + used, "}");
        CHECK(open_text(&control, envelope, true, NOW_UTC, 1000, &command) == nesting[i].expected);
    }

    // VERSION
    CHECK(open_text(&control, "{\"v\":2,\"body\":\"{}\"}", true, NOW_UTC, 1000, &command) == CONTROL_VERSION);
    CHECK(open_text(&control, "{\"body\":\"{}\"}", true, NOW_UTC, 1000, &command) == CONTROL_VERSION);
    CHECK(open_text(&control, "{\"v\":\"1\",\"body\":\"{}\"}", true, NOW_UTC, 1000, &command) == CONTROL_VERSION);
    CHECK(!command.answer);

    // NOT_PAIRED: signed, but this base holds no key
    static control_t unpaired;
    control_init(&unpaired, VECTOR_MAC, BASE_CONTROL);
    CHECK(open_command(&unpaired, &key1, "restart", "not-paired-00001", 1000, &command) == CONTROL_NOT_PAIRED && !command.answer);

    // KEY_GENERATION: an older or newer key, or none said
    CHECK(open_command(&control, &key2, "restart", "generation-00001", 1000, &command) == CONTROL_KEY_GENERATION && !command.answer);
    command_body(body, sizeof(body), "restart", VECTOR_MAC, NOW_UTC, "generation-00002");
    seal_test(&key1, BASE_CONTROL, 1, body, false, envelope, sizeof(envelope));
    char *kid = strstr(envelope, "\"kid\":1,");
    memmove(kid, kid + 8, strlen(kid + 8) + 1);
    CHECK(open_text(&control, envelope, true, NOW_UTC, 1000, &command) == CONTROL_KEY_GENERATION);

    // SIGNATURE: anything changed, or signed for another topic, or with another key
    command_body(body, sizeof(body), "restart", VECTOR_MAC, NOW_UTC, "signature-000001");
    seal_test(&key1, BASE_CONTROL, 1, body, false, envelope, sizeof(envelope));
    char *sig = strstr(envelope, "\"sig\":\"") + 7;
    sig[5] = sig[5] == 'A' ? 'B' : 'A';
    CHECK(open_text(&control, envelope, true, NOW_UTC, 1000, &command) == CONTROL_SIGNATURE && !command.answer);

    seal_test(&key1, BASE_CONTROL, 1, body, false, envelope, sizeof(envelope));
    char *type = strstr(envelope, "restart");
    memcpy(type, "rEstart", 7);
    CHECK(open_text(&control, envelope, true, NOW_UTC, 1000, &command) == CONTROL_SIGNATURE);

    // A command to the mower with the same MAC, sent on to the base
    seal_test(&key1, MOWER_CONTROL, 1, body, false, envelope, sizeof(envelope));
    CHECK(open_text(&control, envelope, true, NOW_UTC, 1000, &command) == CONTROL_SIGNATURE);
    // The base's own answer topic
    seal_test(&key1, BASE_RESPONSES, 1, body, false, envelope, sizeof(envelope));
    CHECK(open_text(&control, envelope, true, NOW_UTC, 1000, &command) == CONTROL_SIGNATURE);
    // Another key, claiming this one's generation
    seal_test(&key2, BASE_CONTROL, 1, body, false, envelope, sizeof(envelope));
    CHECK(open_text(&control, envelope, true, NOW_UTC, 1000, &command) == CONTROL_SIGNATURE);

    quoted(body, quoted_body, sizeof(quoted_body));
    const char *signatures[] = { "null", "123", "\"\"", "\"_A0ToHzPaFBDehxJLJYLkpj3n_i59dwCP8E8pPXbaK\"",
                                 "\"_A0ToHzPaFBDehxJLJYLkpj3n_i59dwCP8E8pPXbaKQQ\"", "[\"x\"]" };
    for (size_t i = 0; i < sizeof(signatures) / sizeof(signatures[0]); i++) {
        snprintf(envelope, sizeof(envelope), "{\"v\":1,\"kid\":1,\"body\":%s,\"sig\":%s}", quoted_body, signatures[i]);
        CHECK(open_text(&control, envelope, true, NOW_UTC, 1000, &command) == CONTROL_SIGNATURE);
    }

    // MALFORMED bodies, signed: not JSON, not an object, no type, or not a string one
    const char *bodies[] = {
        "not json",
        "[]",
        "{\"mac\":\"aa-bb-cc-dd-ee-ff\",\"ts\":1794100000000,\"nonce\":\"malformed-body-01\"}",
        "{\"type\":5,\"mac\":\"aa-bb-cc-dd-ee-ff\",\"ts\":1794100000000,\"nonce\":\"malformed-body-02\"}",
        "{\"type\":\"restart\",\"mac\":\"aa-bb-cc-dd-ee-ff\",\"ts\":1794100000000,\"nonce\":\"malformed-body-03\"",
    };
    for (size_t i = 0; i < sizeof(bodies) / sizeof(bodies[0]); i++) {
        seal_test(&key1, BASE_CONTROL, 1, bodies[i], false, envelope, sizeof(envelope));
        CHECK(open_text(&control, envelope, true, NOW_UTC, 1000, &command) == CONTROL_MALFORMED && !command.answer);
    }

    // WRONG_DEVICE: another base's, or none named. The type is read, for the log.
    const char *macs[] = { "aa-bb-cc-dd-ee-00", "AA-BB-CC-DD-EE-FF", "aa:bb:cc:dd:ee:ff", "aa-bb-cc-dd-ee-ff ", "" };
    for (size_t i = 0; i < sizeof(macs) / sizeof(macs[0]); i++) {
        command_body(body, sizeof(body), "restart", macs[i], NOW_UTC, "wrong-device-0001");
        seal_test(&key1, BASE_CONTROL, 1, body, false, envelope, sizeof(envelope));
        CHECK(open_text(&control, envelope, true, NOW_UTC, 1000, &command) == CONTROL_WRONG_DEVICE && !command.answer);
        CHECK(strcmp(command.type, "restart") == 0);
    }
    seal_test(&key1, BASE_CONTROL, 1, "{\"type\":\"restart\",\"ts\":1794100000000,\"nonce\":\"wrong-device-0002\"}", false, envelope, sizeof(envelope));
    CHECK(open_text(&control, envelope, true, NOW_UTC, 1000, &command) == CONTROL_WRONG_DEVICE);
    seal_test(&key1, BASE_CONTROL, 1, "{\"type\":\"restart\",\"mac\":7,\"ts\":1794100000000,\"nonce\":\"wrong-device-0003\"}", false, envelope, sizeof(envelope));
    CHECK(open_text(&control, envelope, true, NOW_UTC, 1000, &command) == CONTROL_WRONG_DEVICE);

    // UNSIGNED: a base takes nothing unsigned, and says nothing back, even to a stop
    const char *unsigned_types[] = { "restart", "stop", "live" };
    for (size_t i = 0; i < sizeof(unsigned_types) / sizeof(unsigned_types[0]); i++) {
        command_body(body, sizeof(body), unsigned_types[i], VECTOR_MAC, NOW_UTC, "unsigned-000001");
        quoted(body, quoted_body, sizeof(quoted_body));
        snprintf(envelope, sizeof(envelope), "{\"v\":1,\"body\":%s}", quoted_body);
        CHECK(open_text(&control, envelope, true, NOW_UTC, 1000, &command) == CONTROL_UNSIGNED && !command.answer);
        CHECK(open_text(&unpaired, envelope, true, NOW_UTC, 1000, &command) == CONTROL_UNSIGNED && !command.answer);
    }
    command_body(body, sizeof(body), "restart", "aa-bb-cc-dd-ee-00", NOW_UTC, "unsigned-000002");
    quoted(body, quoted_body, sizeof(quoted_body));
    snprintf(envelope, sizeof(envelope), "{\"v\":1,\"body\":%s}", quoted_body);
    CHECK(open_text(&control, envelope, true, NOW_UTC, 1000, &command) == CONTROL_WRONG_DEVICE);

    // CLOCK_UNSYNCED: no time from the GPS module, answered, as the portal signed it
    command_body(body, sizeof(body), "restart", VECTOR_MAC, NOW_UTC, "no-clock-0000001");
    seal_test(&key1, BASE_CONTROL, 1, body, false, envelope, sizeof(envelope));
    CHECK(open_text(&control, envelope, false, 0, 1000, &command) == CONTROL_CLOCK_UNSYNCED);
    CHECK(command.answer && strcmp(command.nonce, "no-clock-0000001") == 0 && command.have_ts && command.ts == NOW_UTC);
    // Not remembered: the same one goes through once there is a time
    CHECK(open_text(&control, envelope, true, NOW_UTC, 1100, &command) == CONTROL_OK);
    // Without a time of its own or a nonce to answer to, it is not answered
    seal_test(&key1, BASE_CONTROL, 1, "{\"type\":\"restart\",\"mac\":\"aa-bb-cc-dd-ee-ff\",\"nonce\":\"no-clock-000002\"}", false, envelope, sizeof(envelope));
    CHECK(open_text(&control, envelope, false, 0, 1000, &command) == CONTROL_CLOCK_UNSYNCED && !command.answer);
    command_body(body, sizeof(body), "restart", VECTOR_MAC, NOW_UTC, "short");
    seal_test(&key1, BASE_CONTROL, 1, body, false, envelope, sizeof(envelope));
    CHECK(open_text(&control, envelope, false, 0, 1000, &command) == CONTROL_CLOCK_UNSYNCED && !command.answer);

    // STALE: more than 3 s from the module's time, either way, answered with the base's time
    const struct { long long ts; control_error_t expected; } times[] = {
        { NOW_UTC - 3001, CONTROL_STALE },
        { NOW_UTC + 3001, CONTROL_STALE },
        { NOW_UTC - 3000, CONTROL_OK },
        { NOW_UTC + 3000, CONTROL_OK },
        { NOW_UTC - 86400000LL, CONTROL_STALE },
        { 0, CONTROL_STALE },
    };
    for (size_t i = 0; i < sizeof(times) / sizeof(times[0]); i++) {
        char nonce[32];
        snprintf(nonce, sizeof(nonce), "stale-check-%04d", (int)i);
        command_body(body, sizeof(body), "restart", VECTOR_MAC, times[i].ts, nonce);
        seal_test(&key1, BASE_CONTROL, 1, body, false, envelope, sizeof(envelope));
        CHECK(open_text(&control, envelope, true, NOW_UTC, 2000, &command) == times[i].expected);
        CHECK(command.answer);
    }
    const char *bad_times[] = { "\"1794100000000\"", "null", "1e400", "1794100000000.5e3" };
    for (size_t i = 0; i < sizeof(bad_times) / sizeof(bad_times[0]); i++) {
        snprintf(body, sizeof(body), "{\"type\":\"restart\",\"mac\":\"aa-bb-cc-dd-ee-ff\",\"ts\":%s,\"nonce\":\"stale-time-%05d\"}", bad_times[i], (int)i);
        seal_test(&key1, BASE_CONTROL, 1, body, false, envelope, sizeof(envelope));
        CHECK(open_text(&control, envelope, true, NOW_UTC, 2000, &command) == CONTROL_STALE && command.answer);
    }
    seal_test(&key1, BASE_CONTROL, 1, "{\"type\":\"restart\",\"mac\":\"aa-bb-cc-dd-ee-ff\",\"nonce\":\"stale-no-time-01\"}", false, envelope, sizeof(envelope));
    CHECK(open_text(&control, envelope, true, NOW_UTC, 2000, &command) == CONTROL_STALE && command.answer);
    // No nonce to answer to
    command_body(body, sizeof(body), "restart", VECTOR_MAC, NOW_UTC - 10000, "x");
    seal_test(&key1, BASE_CONTROL, 1, body, false, envelope, sizeof(envelope));
    CHECK(open_text(&control, envelope, true, NOW_UTC, 2000, &command) == CONTROL_STALE && !command.answer);

    // Nonces: 16 to 64 of [A-Za-z0-9_-], anything else MALFORMED, and not answered
    const struct { const char *nonce; control_error_t expected; } nonces[] = {
        { "0123456789abcdef", CONTROL_OK },
        { "0123456789ABCDEF0123456789abcdef0123456789-_0123456789abcdefghij", CONTROL_OK },
        { "0123456789abcde", CONTROL_MALFORMED },
        { "0123456789ABCDEF0123456789abcdef0123456789-_0123456789abcdefghijk", CONTROL_MALFORMED },
        { "0123456789 abcdef", CONTROL_MALFORMED },
        { "0123456789+abcdef", CONTROL_MALFORMED },
        { "0123456789/abcdef", CONTROL_MALFORMED },
        { "0123456789=abcdef", CONTROL_MALFORMED },
    };
    for (size_t i = 0; i < sizeof(nonces) / sizeof(nonces[0]); i++) {
        CHECK(open_command(&control, &key1, "restart", nonces[i].nonce, 3000, &command) == nonces[i].expected);
        CHECK(command.answer == (nonces[i].expected == CONTROL_OK));
    }
    seal_test(&key1, BASE_CONTROL, 1, "{\"type\":\"restart\",\"mac\":\"aa-bb-cc-dd-ee-ff\",\"ts\":1794100000000,\"nonce\":12345678901234567}", false, envelope, sizeof(envelope));
    CHECK(open_text(&control, envelope, true, NOW_UTC, 3000, &command) == CONTROL_MALFORMED && !command.answer);
    seal_test(&key1, BASE_CONTROL, 1, "{\"type\":\"restart\",\"mac\":\"aa-bb-cc-dd-ee-ff\",\"ts\":1794100000000}", false, envelope, sizeof(envelope));
    CHECK(open_text(&control, envelope, true, NOW_UTC, 3000, &command) == CONTROL_MALFORMED && !command.answer);

    // REPLAY: a nonce seen in the last 6 s, by the board's own steady clock. Not answered.
    static control_t fresh;
    control_init(&fresh, VECTOR_MAC, BASE_CONTROL);
    control_set_key(&fresh, &key1);
    command_body(body, sizeof(body), "restart", VECTOR_MAC, NOW_UTC, "replay-check-0001");
    seal_test(&key1, BASE_CONTROL, 1, body, false, envelope, sizeof(envelope));
    CHECK(open_text(&fresh, envelope, true, NOW_UTC, 10000, &command) == CONTROL_OK);
    CHECK(open_text(&fresh, envelope, true, NOW_UTC + 100, 10100, &command) == CONTROL_REPLAY && !command.answer);
    CHECK(open_text(&fresh, envelope, true, NOW_UTC + 2000, 10000 + CONTROL_NONCE_TTL_MS - 1, &command) == CONTROL_REPLAY);
    // By the time it is forgotten the message is too old anyway; here the module's time is held back to show it
    CHECK(open_text(&fresh, envelope, true, NOW_UTC, 10000 + CONTROL_NONCE_TTL_MS, &command) == CONTROL_OK);
    CHECK(open_text(&fresh, envelope, true, NOW_UTC + CONTROL_NONCE_TTL_MS, 10000 + 2 * CONTROL_NONCE_TTL_MS, &command) == CONTROL_STALE);
    // The same nonce in another message is a replay too
    CHECK(open_command(&fresh, &key1, "bands_on", "replay-check-0001", 16100, &command) == CONTROL_REPLAY);

    // The last CONTROL_NONCE_SLOTS nonces are all remembered, however fast they come
    control_init(&fresh, VECTOR_MAC, BASE_CONTROL);
    control_set_key(&fresh, &key1);
    for (int i = 0; i < CONTROL_NONCE_SLOTS + 8; i++) {
        char nonce[32];
        snprintf(nonce, sizeof(nonce), "replay-slot-%04d", i);
        CHECK(open_command(&fresh, &key1, "restart", nonce, 20000 + (uint32_t)i, &command) == CONTROL_OK);
    }
    for (int i = 8; i < CONTROL_NONCE_SLOTS + 8; i++) {
        char nonce[32];
        snprintf(nonce, sizeof(nonce), "replay-slot-%04d", i);
        CHECK(open_command(&fresh, &key1, "restart", nonce, 20100, &command) == CONTROL_REPLAY);
    }

    // Forgetting the key, or a new one
    control_set_key(&control, NULL);
    CHECK(open_command(&control, &key1, "restart", "forgotten-key-001", 30000, &command) == CONTROL_NOT_PAIRED);
    control_set_key(&control, &key2);
    CHECK(open_command(&control, &key1, "restart", "rekeyed-00000001", 30000, &command) == CONTROL_KEY_GENERATION);
    command_body(body, sizeof(body), "restart", VECTOR_MAC, NOW_UTC, "rekeyed-00000002");
    seal_test(&key1, BASE_CONTROL, 2, body, false, envelope, sizeof(envelope));
    CHECK(open_text(&control, envelope, true, NOW_UTC, 30000, &command) == CONTROL_SIGNATURE);
    CHECK(open_command(&control, &key2, "restart", "rekeyed-00000003", 30000, &command) == CONTROL_OK);
    control_key_t not_paired = key1;
    not_paired.paired = false;
    control_set_key(&control, &not_paired);
    CHECK(!control.key.paired && control.key.generation == 0);

    // Member names written with escapes are the names they spell, and the envelope's members may come in any order
    control_set_key(&control, &key1);
    command_body(body, sizeof(body), "restart", VECTOR_MAC, NOW_UTC, "escaped-names-01");
    char signature[CONTROL_SIGNATURE_CHARS + 1];
    CHECK(control_sign(key1.key, BASE_CONTROL, body, strlen(body), signature));
    quoted(body, quoted_body, sizeof(quoted_body));
    snprintf(envelope, sizeof(envelope), " { \"sig\" : \"%s\" ,\n \"\\u0062ody\": %s, \"kid\":1.0, \"v\":1 }\r\n", signature, quoted_body);
    CHECK(open_text(&control, envelope, true, NOW_UTC, 40000, &command) == CONTROL_OK && command.action == CONTROL_ACTION_RESTART);
}

// The answers a base sends back, read as the portal reads them: with the key, for the responses topic
static void test_control_answers(void)
{
    control_key_t key1 = key_from(KEY1_CODE);
    static control_t control;
    control_init(&control, VECTOR_MAC, BASE_CONTROL);
    control_set_key(&control, &key1);
    static control_t portal;
    control_init(&portal, VECTOR_MAC, BASE_RESPONSES);
    control_set_key(&portal, &key1);

    control_command_t command;
    control_command_t read;
    uint8_t random[CONTROL_NONCE_RANDOM_BYTES] = { 0 };
    char answer[1024];
    char expected[600];

    // restart, done
    CHECK(open_command(&control, &key1, "restart", "answer-restart-01", 1000, &command) == CONTROL_OK);
    int length = control_answer(&control, BASE_RESPONSES, &command, true, NULL, true, NOW_UTC + 20, random, answer, sizeof(answer));
    CHECK(length > 0 && (size_t)length == strlen(answer));
    const char *start = "{\"v\":1,\"kid\":1,\"body\":\"{\\\"type\\\":\\\"responses\\\",";
    CHECK(strncmp(answer, start, strlen(start)) == 0);
    CHECK(strstr(answer, "\",\"sig\":\"") != NULL && strcmp(answer + length - 2, "\"}") == 0);
    CHECK(open_text(&portal, answer, true, NOW_UTC + 20, 1000, &read) == CONTROL_OK);
    CHECK(strcmp(portal.body, "{\"type\":\"responses\",\"mac\":\"aa-bb-cc-dd-ee-ff\",\"ts\":1794100000020,"
                              "\"nonce\":\"AAAAAAAAAAAAAAAAAAAAAA\",\"re\":\"answer-restart-01\",\"ok\":true}") == 0);
    // Signed for responses, so it means nothing sent back on control
    CHECK(open_text(&control, answer, true, NOW_UTC + 20, 1000, &read) == CONTROL_SIGNATURE);

    // Each answer has a nonce of its own, from the randomness it is given
    char nonce[32];
    random[0] = 1 << 2;
    CHECK(control_base64url(random, sizeof(random), nonce, sizeof(nonce)) == 22 && strcmp(nonce, "BAAAAAAAAAAAAAAAAAAAAA") == 0);

    // bands_on refused, the module busy
    CHECK(open_command(&control, &key1, "bands_on", "answer-bands-on-1", 1000, &command) == CONTROL_OK);
    length = control_answer(&control, BASE_RESPONSES, &command, false, "BUSY", true, NOW_UTC, random, answer, sizeof(answer));
    CHECK(length > 0 && open_text(&portal, answer, true, NOW_UTC, 1000, &read) == CONTROL_OK);
    CHECK(strcmp(portal.body, "{\"type\":\"responses\",\"mac\":\"aa-bb-cc-dd-ee-ff\",\"ts\":1794100000000,"
                              "\"nonce\":\"BAAAAAAAAAAAAAAAAAAAAA\",\"re\":\"answer-bands-on-1\",\"ok\":false,\"error\":\"BUSY\"}") == 0);

    // A type the base does not know
    random[0] = 2 << 2;
    CHECK(open_command(&control, &key1, "set_wifi", "answer-unknown-01", 1000, &command) == CONTROL_OK);
    length = control_answer(&control, BASE_RESPONSES, &command, false, "UNKNOWN_TYPE", true, NOW_UTC, random, answer, sizeof(answer));
    CHECK(length > 0 && open_text(&portal, answer, true, NOW_UTC, 1000, &read) == CONTROL_OK);
    CHECK(strstr(portal.body, "\"re\":\"answer-unknown-01\",\"ok\":false,\"error\":\"UNKNOWN_TYPE\"}") != NULL);

    // No time from the module: the answer carries the command's own, which the portal signed moments ago, so it still
    // gets there
    random[0] = 3 << 2;
    char body[300];
    char envelope[700];
    command_body(body, sizeof(body), "restart", VECTOR_MAC, NOW_UTC - 400, "answer-no-clock-1");
    seal_test(&key1, BASE_CONTROL, 1, body, false, envelope, sizeof(envelope));
    CHECK(open_text(&control, envelope, false, 0, 1000, &command) == CONTROL_CLOCK_UNSYNCED && command.answer);
    length = control_answer(&control, BASE_RESPONSES, &command, false, control_error_name(command.error), false, 0, random, answer, sizeof(answer));
    CHECK(length > 0 && open_text(&portal, answer, true, NOW_UTC, 1000, &read) == CONTROL_OK);
    snprintf(expected, sizeof(expected), "{\"type\":\"responses\",\"mac\":\"aa-bb-cc-dd-ee-ff\",\"ts\":%lld,\"nonce\":\"DAAAAAAAAAAAAAAAAAAAAA\","
             "\"re\":\"answer-no-clock-1\",\"ok\":false,\"error\":\"CLOCK_UNSYNCED\"}", NOW_UTC - 400);
    CHECK(strcmp(portal.body, expected) == 0);

    // STALE: with the base's own time, which is what the portal can check
    random[0] = 4 << 2;
    command_body(body, sizeof(body), "restart", VECTOR_MAC, NOW_UTC - 60000, "answer-stale-0001");
    seal_test(&key1, BASE_CONTROL, 1, body, false, envelope, sizeof(envelope));
    CHECK(open_text(&control, envelope, true, NOW_UTC, 1000, &command) == CONTROL_STALE && command.answer);
    length = control_answer(&control, BASE_RESPONSES, &command, false, "STALE", true, NOW_UTC, random, answer, sizeof(answer));
    CHECK(length > 0 && open_text(&portal, answer, true, NOW_UTC, 1000, &read) == CONTROL_OK);
    CHECK(strstr(portal.body, "\"ts\":1794100000000,") != NULL && strstr(portal.body, "\"error\":\"STALE\"}") != NULL);

    // Nothing to answer: no nonce, no time at all, no key, or no room
    control_command_t nothing = { 0 };
    CHECK(control_answer(&control, BASE_RESPONSES, &nothing, true, NULL, true, NOW_UTC, random, answer, sizeof(answer)) == -1);
    command.have_ts = false;
    CHECK(control_answer(&control, BASE_RESPONSES, &command, false, "CLOCK_UNSYNCED", false, 0, random, answer, sizeof(answer)) == -1);
    command.have_ts = true;
    static control_t unpaired;
    control_init(&unpaired, VECTOR_MAC, BASE_CONTROL);
    CHECK(control_answer(&unpaired, BASE_RESPONSES, &command, true, NULL, true, NOW_UTC, random, answer, sizeof(answer)) == -1);
    CHECK(control_answer(&control, BASE_RESPONSES, &command, true, NULL, true, NOW_UTC, random, answer, 200) == -1);

    // The answer to update_firmware on cmd, signed once paired, with its id
    random[0] = 5 << 2;
    length = control_cmd_answer(&control, BASE_RESPONSES, "job \"7\"", false, "a check is already running", true, NOW_UTC, random, answer, sizeof(answer));
    CHECK(length > 0 && open_text(&portal, answer, true, NOW_UTC, 1000, &read) == CONTROL_OK);
    CHECK(strcmp(portal.body, "{\"type\":\"responses\",\"mac\":\"aa-bb-cc-dd-ee-ff\",\"ts\":1794100000000,\"nonce\":\"FAAAAAAAAAAAAAAAAAAAAA\","
                              "\"id\":\"job \\\"7\\\"\",\"ok\":false,\"error\":\"a check is already running\"}") == 0);
    random[0] = 6 << 2;
    length = control_cmd_answer(&control, BASE_RESPONSES, NULL, true, NULL, true, NOW_UTC, random, answer, sizeof(answer));
    CHECK(length > 0 && open_text(&portal, answer, true, NOW_UTC, 1000, &read) == CONTROL_OK);
    CHECK(strcmp(portal.body, "{\"type\":\"responses\",\"mac\":\"aa-bb-cc-dd-ee-ff\",\"ts\":1794100000000,\"nonce\":\"GAAAAAAAAAAAAAAAAAAAAA\",\"ok\":true}") == 0);
    // That command has no time of its own, so without the module's the answer says 0, which the portal refuses
    random[0] = 7 << 2;
    length = control_cmd_answer(&control, BASE_RESPONSES, "job-8", true, NULL, false, 0, random, answer, sizeof(answer));
    CHECK(length > 0 && open_text(&portal, answer, true, NOW_UTC, 1000, &read) == CONTROL_STALE);
    CHECK(strstr(portal.body, "\"ts\":0,") != NULL);
    // Unpaired, the link sends its plain answer as before
    CHECK(control_cmd_answer(&unpaired, BASE_RESPONSES, "job-9", true, NULL, true, NOW_UTC, random, answer, sizeof(answer)) == -1);
}

// --- Time from the GPS module ----------------------------------------------------------------------

static void make_pvt(uint8_t pvt[92], int year, int month, int day, int hour, int minute, int second, int32_t nano, uint8_t valid)
{
    memset(pvt, 0, 92);
    pvt[4] = (uint8_t)year;
    pvt[5] = (uint8_t)(year >> 8);
    pvt[6] = (uint8_t)month;
    pvt[7] = (uint8_t)day;
    pvt[8] = (uint8_t)hour;
    pvt[9] = (uint8_t)minute;
    pvt[10] = (uint8_t)second;
    pvt[11] = valid;
    put_le32(pvt + 16, nano);
    pvt[20] = 5;        // Time only, as a base in base mode reports
    pvt[21] = 0x01;
    pvt[23] = 20;
}

static void test_gnss_clock(void)
{
    const int64_t NOON = 1797249600000LL;   // 2026-12-14 12:00:00 UTC

    CHECK(gnss_clock_utc_ms(1970, 1, 1, 0, 0, 0, 0) == 0);
    CHECK(gnss_clock_utc_ms(2026, 12, 14, 12, 0, 0, 0) == NOON);
    CHECK(gnss_clock_utc_ms(2000, 2, 29, 0, 0, 0, 0) == 951782400000LL);
    CHECK(gnss_clock_utc_ms(2024, 2, 29, 23, 59, 59, 999999999) == 1709251199999LL);
    // A leap second is the next minute's first
    CHECK(gnss_clock_utc_ms(2016, 12, 31, 23, 59, 60, 0) == 1483228800000LL);
    // nano corrects the rounded second, either way
    CHECK(gnss_clock_utc_ms(2026, 12, 14, 12, 0, 1, -250000000) == NOON + 750);
    CHECK(gnss_clock_utc_ms(2026, 12, 14, 12, 0, 0, 250000000) == NOON + 250);

    // Not real times
    CHECK(gnss_clock_utc_ms(2026, 2, 29, 0, 0, 0, 0) == -1);
    CHECK(gnss_clock_utc_ms(2100, 2, 29, 0, 0, 0, 0) == -1);
    CHECK(gnss_clock_utc_ms(2026, 4, 31, 0, 0, 0, 0) == -1);
    CHECK(gnss_clock_utc_ms(2026, 0, 1, 0, 0, 0, 0) == -1);
    CHECK(gnss_clock_utc_ms(2026, 13, 1, 0, 0, 0, 0) == -1);
    CHECK(gnss_clock_utc_ms(2026, 1, 0, 0, 0, 0, 0) == -1);
    CHECK(gnss_clock_utc_ms(2026, 1, 1, 24, 0, 0, 0) == -1);
    CHECK(gnss_clock_utc_ms(2026, 1, 1, 0, 60, 0, 0) == -1);
    CHECK(gnss_clock_utc_ms(2026, 1, 1, 0, 0, 61, 0) == -1);
    CHECK(gnss_clock_utc_ms(1969, 12, 31, 0, 0, 0, 0) == -1);
    CHECK(gnss_clock_utc_ms(2026, 1, 1, 0, 0, 0, 1000000001) == -1);

    // From NAV-PVT, only with the date and the time valid and fully resolved
    gnss_clock_t clock = { 0 };
    uint8_t pvt[92];
    int64_t utc = 0;
    CHECK(!gnss_clock_now(&clock, 1000, &utc));
    const uint8_t partly[] = { 0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x08, 0x0B };
    for (size_t i = 0; i < sizeof(partly); i++) {
        make_pvt(pvt, 2026, 12, 14, 12, 0, 0, 0, partly[i]);
        CHECK(!gnss_clock_on_pvt(&clock, pvt, sizeof(pvt), 1000));
        CHECK(!clock.have && !gnss_clock_now(&clock, 1000, &utc));
    }
    make_pvt(pvt, 2026, 12, 14, 12, 0, 0, 0, 0x07);
    CHECK(!gnss_clock_on_pvt(&clock, pvt, 91, 1000));
    // validMag makes no difference
    make_pvt(pvt, 2026, 12, 14, 12, 0, 0, 0, 0x0F);
    CHECK(gnss_clock_on_pvt(&clock, pvt, sizeof(pvt), 1000));
    CHECK(gnss_clock_now(&clock, 1000, &utc) && utc == NOON);
    CHECK(gnss_clock_now(&clock, 6000, &utc) && utc == NOON + 5000);
    // Read on another task a moment before it arrived, by that task's clock
    CHECK(gnss_clock_now(&clock, 995, &utc) && utc == NOON);
    // Trusted for 10 minutes after the last one
    CHECK(gnss_clock_now(&clock, 1000 + GNSS_CLOCK_TRUST_MS - 1, &utc) && utc == NOON + GNSS_CLOCK_TRUST_MS - 1);
    CHECK(!gnss_clock_now(&clock, 1000 + GNSS_CLOCK_TRUST_MS, &utc));

    // A date the module calls valid but is not, is not taken, and leaves the last time as it was
    make_pvt(pvt, 2026, 2, 30, 12, 0, 0, 0, 0x07);
    CHECK(!gnss_clock_on_pvt(&clock, pvt, sizeof(pvt), 2000));
    CHECK(clock.at_ms == 1000 && clock.utc_ms == NOON);

    // Each new one starts the 10 minutes again
    make_pvt(pvt, 2026, 12, 14, 12, 5, 0, 0, 0x07);
    CHECK(gnss_clock_on_pvt(&clock, pvt, sizeof(pvt), 301000));
    CHECK(gnss_clock_now(&clock, 301000 + GNSS_CLOCK_TRUST_MS - 1, &utc) && utc == NOON + 300000 + GNSS_CLOCK_TRUST_MS - 1);

    // Forgotten once 10 minutes old, which the base checks every tick, so the steady clock wrapping after 49 days
    // cannot make an old time look new
    gnss_clock_expire(&clock, 301000 + GNSS_CLOCK_TRUST_MS - 1);
    CHECK(clock.have);
    gnss_clock_expire(&clock, 301000 + GNSS_CLOCK_TRUST_MS);
    CHECK(!clock.have);
    CHECK(!gnss_clock_now(&clock, 301000, &utc));

    // Across the steady clock's wrap
    CHECK(gnss_clock_on_pvt(&clock, pvt, sizeof(pvt), 0xFFFFF000u));
    CHECK(gnss_clock_now(&clock, 0x00000FFFu, &utc) && utc == NOON + 300000 + 0x1FFF);

    // The base takes it from the NAV-PVT it polls, not from the standalone NAV2-PVT, and forgets it 10 minutes after
    // the module last gave one
    static base_station_t base;
    base_hal_t hal = { .serial_write = no_write, .serial_set_baud = no_baud, .network_ready = no_network };
    base_caster_settings_t settings = { .port = 2101 };
    base_mode_t mode = { .kind = BASE_MODE_SURVEY, .survey_accuracy_mm = 3000, .survey_seconds = 60 };
    base_init(&base, &hal, &settings, &mode, 0);
    base_tick(&base, 1000);
    make_pvt(pvt, 2026, 12, 14, 12, 0, 0, 0, 0x07);
    feed_message(&base, UBX_CLASS_NAV2, UBX_NAV_PVT, pvt, sizeof(pvt));
    CHECK(!base.clock.have);
    feed_ubx(&base, UBX_NAV_PVT, pvt, sizeof(pvt));
    CHECK(gnss_clock_now(&base.clock, 1500, &utc) && utc == NOON + 500);
    // One without a resolved time does not replace it
    base_tick(&base, 2000);
    make_pvt(pvt, 2026, 12, 14, 12, 0, 1, 0, 0x03);
    feed_ubx(&base, UBX_NAV_PVT, pvt, sizeof(pvt));
    CHECK(base.clock.at_ms == 1000);
    base_tick(&base, 1000 + GNSS_CLOCK_TRUST_MS - 1);
    CHECK(base.clock.have);
    base_tick(&base, 1000 + GNSS_CLOCK_TRUST_MS);
    CHECK(!base.clock.have);
}

int main(void)
{
    test_sha256();
    test_signing_vectors();
    test_control_checks();
    test_control_answers();
    test_gnss_clock();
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
