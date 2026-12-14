#include "base_station.h"

#include <ctype.h>
#include <stdio.h>
#include <string.h>

enum {
    PHASE_DETECT,
    PHASE_SET_BAUD,
    PHASE_CONFIGURE,
    PHASE_SETTLE,           // Before a survey: the navigation restarted, waiting for a steady 3D fix
    PHASE_START_SURVEY,
    PHASE_SURVEY,
    PHASE_ENABLE_RTCM,
    PHASE_RUN,
    PHASE_RETRY,
};

enum { ACK_IDLE, ACK_WAITING, ACK_DONE, ACK_REFUSED };

#define TARGET_BAUD 230400u
#define DETECT_WAIT_MS 300u
#define SET_BAUD_SETTLE_MS 150u
#define ACK_TIMEOUT_MS 1000u
#define ACK_ATTEMPTS 3
#define RETRY_DELAY_MS 5000u
#define STATUS_POLL_MS 1000u
#define GPS_SILENCE_MS 5000u
#define RTCM_STALL_MS 5000u
#define SKY_POLL_EVERY 5   // Status polls, so about every 5 seconds: it is long, and only for people looking at the page
#define SIGNALS_POLL_OFFSET 2          // The signal list is asked for between satellite lists, as often
#define SIGNAL_SETTINGS_POLL_EVERY 60  // About once a minute: they change only when someone changes them
#define SINGLE_BAND_MIN_FIRST 8        // First-band signals before the second band can be judged against them
#define SINGLE_BAND_READINGS 3         // In a row, about 15 seconds, so a second band still coming back is not a warning

// A fix steady enough to survey from: 3D, within these, its height moving less than SETTLE_SPREAD_MM over the hold
#define SETTLE_HOLD_MS 30000u
#define SETTLE_TIMEOUT_MS 180000u
#define SETTLE_IGNORE_MS 2000u         // After the restart, so a fix from before it does not count
#define SETTLE_MAX_HACC_MM 5000u
#define SETTLE_MAX_VACC_MM 10000u
#define SETTLE_SPREAD_MM 10000
// UBX-CFG-RST: a controlled restart of the GNSS part alone, so the port and the settings in RAM stay, forgetting the
// last position, so the new solution owes nothing to the one before. Ephemeris and time are kept, so it fixes fast.
#define RESET_GNSS_ONLY 0x02
#define RESET_CLEAR_POSITION 0x0010
#define FIX_TIME_ONLY 5                // NAV-PVT's fix type in time mode: the position is taken as given

// Checking the base's own position: the standalone fix used when it is this recent and this good
#define STANDALONE_FRESH_MS 3000u
#define STANDALONE_MAX_HACC_MM 10000u
#define STANDALONE_MAX_VACC_MM 15000u
#define MODULE_WARNING_MS 600000u      // The module's own "position seems incorrect" counts for 10 minutes after it was said

// Public casters count failed connections per IP and ban the address
#define BACKOFF_FIRST_MS 15000u
#define BACKOFF_MAX_MS 900000u
#define BANNED_DELAY_MS 3600000u
#define HEALTHY_CONNECTION_MS 60000u

static const uint32_t BAUD_RATES[] = { TARGET_BAUD, 38400, 115200, 460800, 9600 };
#define BAUD_RATE_COUNT (sizeof(BAUD_RATES) / sizeof(BAUD_RATES[0]))

// The module is set up with UBX-CFG-VALSET, one key and value at a time, the only way u-blox still documents for
// HPG 1.50 and later. Everything goes to RAM alone, so it is set again at every start, as before.
#define LAYER_RAM 0x01

#define KEY_UART1_BAUDRATE 0x40520001u
#define KEY_UART1INPROT_UBX 0x10730001u
#define KEY_UART1INPROT_NMEA 0x10730002u
#define KEY_UART1INPROT_RTCM3X 0x10730004u
#define KEY_UART1OUTPROT_UBX 0x10740001u
#define KEY_UART1OUTPROT_NMEA 0x10740002u
#define KEY_UART1OUTPROT_RTCM3X 0x10740004u
#define KEY_RATE_MEAS 0x30210001u
#define KEY_RATE_NAV 0x30210002u
#define KEY_RATE_TIMEREF 0x20210003u
#define KEY_TMODE_MODE 0x20030001u
#define KEY_TMODE_POS_TYPE 0x20030002u
#define KEY_TMODE_LAT 0x40030009u
#define KEY_TMODE_LON 0x4003000Au
#define KEY_TMODE_HEIGHT 0x4003000Bu
#define KEY_TMODE_LAT_HP 0x2003000Cu
#define KEY_TMODE_LON_HP 0x2003000Du
#define KEY_TMODE_HEIGHT_HP 0x2003000Eu
#define KEY_TMODE_SVIN_MIN_DUR 0x40030010u
#define KEY_TMODE_SVIN_ACC_LIMIT 0x40030011u
#define KEY_INFMSG_UBX_UART1 0x20920002u   // Which of the module's own messages go out as UBX-INF on UART1
#define KEY_NAV2_OUT_ENABLED 0x10170001u   // The secondary output: a standalone fix alongside time mode
#define INF_ERRORS_AND_WARNINGS 0x03

// MSM4 for each constellation, the station position, and the GLONASS biases every 10 seconds, all on UART1
static const struct { uint32_t key; uint8_t rate; } RTCM_MESSAGES[] = {
    { 0x209102BEu, 1 },     // 1005
    { 0x2091035Fu, 1 },     // 1074
    { 0x20910364u, 1 },     // 1084
    { 0x20910369u, 1 },     // 1094
    { 0x2091036Eu, 1 },     // 1124
    { 0x20910304u, 10 },    // 1230
};
#define RTCM_MESSAGE_COUNT 6

// The module's band settings that are read, for each constellation: the constellation itself, its first band and its
// second band. QZSS is shown but not judged, since it is seen only around Japan and Australia.
static const struct { uint8_t gnss; bool judged; uint32_t keys[3]; } SIGNAL_SETTINGS[] = {
    { 0, true, { 0x1031001F, 0x10310001, 0x10310003 } },     // GPS: L1C/A, L2C
    { 2, true, { 0x10310021, 0x10310007, 0x1031000A } },     // Galileo: E1, E5b
    { 3, true, { 0x10310022, 0x1031000D, 0x1031000E } },     // BeiDou: B1I, B2I
    { 6, true, { 0x10310025, 0x10310018, 0x1031001A } },     // GLONASS: L1, L2
    { 5, false, { 0x10310024, 0x10310012, 0x10310015 } },    // QZSS: L1C/A, L2C
};
#define SIGNAL_SETTINGS_COUNT 5

// Where turning the second band on is kept: battery-backed RAM and flash as well as RAM, so it lasts through a power
// cut, or failing that RAM alone, until the module loses power
static const uint8_t BANDS_LAYERS[] = { 0x07, 0x01 };
#define BANDS_LAYER_COUNT 2
#define LAYER_FLASH 0x04

static uint32_t u32_le(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void put_u32_le(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

static void send_ubx(base_station_t *base, uint8_t cls, uint8_t id, const uint8_t *payload, uint16_t length)
{
    uint8_t frame[128];
    size_t total = ubx_frame(frame, sizeof(frame), cls, id, payload, length);
    if (total > 0) base->hal.serial_write(base->hal.ctx, frame, total);
}

// A UBX-CFG-VALSET being built: version 0, the layers, two reserved bytes, then each key and its value
typedef struct {
    uint8_t payload[100];
    uint16_t length;
} valset_t;

static void valset_begin(valset_t *set, uint8_t layers)
{
    memset(set->payload, 0, 4);
    set->payload[1] = layers;
    set->length = 4;
}

// The value takes as many bytes as the key's size field says: one for on or off and for one byte, then two or four
static void valset_add(valset_t *set, uint32_t key, uint32_t value)
{
    static const uint8_t SIZES[] = { 0, 1, 1, 2, 4 };
    uint32_t size_field = (key >> 28) & 7u;
    uint8_t size = size_field < sizeof(SIZES) ? SIZES[size_field] : 0;
    if (size == 0 || set->length + 4u + size > sizeof(set->payload)) return;

    put_u32_le(set->payload + set->length, key);
    for (uint8_t i = 0; i < size; i++) set->payload[set->length + 4 + i] = (uint8_t)(value >> (8 * i));
    set->length = (uint16_t)(set->length + 4 + size);
}

static void valset_send(base_station_t *base, const valset_t *set)
{
    send_ubx(base, UBX_CLASS_CFG, UBX_CFG_VALSET, set->payload, set->length);
}

static void set_phase(base_station_t *base, int phase)
{
    base->phase = phase;
    base->phase_started_ms = base->now_ms;
    base->next_action_ms = base->now_ms;
    base->step = 0;
    base->ack_state = ACK_IDLE;
    base->attempts = 0;
}

static uint32_t next_backoff(base_station_t *base)
{
    uint32_t delay = base->backoff_ms;
    base->backoff_ms = (delay * 2 > BACKOFF_MAX_MS) ? BACKOFF_MAX_MS : delay * 2;
    return delay;
}

static void poll_status(base_station_t *base);
static void run_bands_request(base_station_t *base);

// ------------------------------------------------------------------------------------------------
// Whether the base's own position is right
// ------------------------------------------------------------------------------------------------

// Forgets what was found, as when the position changes or the module is found again
static void stop_position_check(base_station_t *base)
{
    position_check_reset(&base->position_check);
    base->last_fit_ok = false;
    base->module_says_far = false;
    base->errors &= ~BASE_ERROR_POSITION_FAR;
}

static void update_position_error(base_station_t *base)
{
    bool module_far = base->module_says_far && base->now_ms - base->module_far_at_ms < MODULE_WARNING_MS;
    if (module_far || position_check_state(&base->position_check, base->now_ms) == POSITION_CHECK_FAR) base->errors |= BASE_ERROR_POSITION_FAR;
    else base->errors &= ~BASE_ERROR_POSITION_FAR;
}

// The module's standalone fix, recent and good enough to judge a position by
static bool standalone_usable(const base_station_t *base)
{
    return base->have_standalone && base->now_ms - base->standalone_at_ms < STANDALONE_FRESH_MS && base->standalone_fix_type == 3
           && base->standalone_fix_ok && base->standalone_h_acc_mm <= STANDALONE_MAX_HACC_MM && base->standalone_v_acc_mm <= STANDALONE_MAX_VACC_MM;
}

// The position the module was given: as entered when fixed, or as it reports it after a survey
static void given_position(const base_station_t *base, int32_t *latitude_e7, int32_t *longitude_e7, int32_t *height_mm)
{
    if (base->mode.kind == BASE_MODE_FIXED) {
        const fixed_position_t *p = &base->mode.fixed;
        *latitude_e7 = p->latitude_e7;
        *longitude_e7 = p->longitude_e7;
        *height_mm = p->height_cm * 10 + p->height_hp / 10;
    } else {
        *latitude_e7 = base->latitude_e7;
        *longitude_e7 = base->longitude_e7;
        *height_mm = base->height_mm;
    }
}

// From each satellite list, while the base is running from a fixed or surveyed position. While the module is in time
// mode the residuals carry its position's error, and its standalone fix, when it has one, is compared with that position
// directly. A module that finds its position wrong may drop in and out of time mode, so that does not start it over.
static void check_position(base_station_t *base)
{
    if (base->phase != PHASE_RUN) {
        if (base->position_check.active) stop_position_check(base);
        return;
    }
    // A surveyed position is known only as the module reports it in time mode
    bool given_known = base->mode.kind == BASE_MODE_FIXED || (base->fix_type == FIX_TIME_ONLY && base->have_position);

    base->last_fit_ok = false;
    position_offset_t fit;
    position_offset_result_t fit_result = POSITION_OFFSET_TOO_FEW;
    if (base->fix_type == FIX_TIME_ONLY) {
        position_check_satellite_t satellites[BASE_MAX_SATELLITES];
        for (uint8_t i = 0; i < base->sky_count; i++) {
            const base_satellite_t *s = &base->sky[i];
            satellites[i] = (position_check_satellite_t){ .elevation = s->elevation, .azimuth = s->azimuth, .residual_dm = s->residual_dm, .used = s->used };
        }
        fit_result = position_offset_estimate(satellites, base->sky_count, &fit);
        if (fit_result == POSITION_OFFSET_OK) {
            base->last_fit = fit;
            base->last_fit_ok = true;
        }
    }

    if (given_known && standalone_usable(base)) {
        int32_t latitude, longitude, height;
        given_position(base, &latitude, &longitude, &height);
        position_offset_t offset;
        position_offset_between(latitude, longitude, height, base->standalone_latitude_e7, base->standalone_longitude_e7,
                                base->standalone_height_mm, &offset);
        offset.satellites = base->standalone_satellites;
        position_check_add(&base->position_check, POSITION_OFFSET_OK, &offset, base->now_ms);
    } else if (base->fix_type == FIX_TIME_ONLY) {
        position_check_add(&base->position_check, fit_result, &fit, base->now_ms);
    }

    update_position_error(base);
}

// The module's own warnings and errors. One of them, "Base station position seems incorrect", is its own check of a
// fixed position more than about 50 m out, which nothing used to read: NMEA, where it goes by default, is off here.
static bool contains_ignoring_case(const char *text, const char *part)
{
    for (; *text; text++) {
        size_t i = 0;
        while (part[i] && text[i] && tolower((unsigned char)text[i]) == part[i]) i++;
        if (!part[i]) return true;
    }
    return false;
}

static void read_module_message(base_station_t *base, const uint8_t *payload, uint16_t length)
{
    size_t used = 0;
    for (uint16_t i = 0; i < length && used + 1 < sizeof(base->module_message); i++) {
        char c = (char)payload[i];
        if (c == '\0') break;
        base->module_message[used++] = (c < 0x20 || c > 0x7E || c == '"' || c == '\\') ? ' ' : c;
    }
    base->module_message[used] = '\0';
    base->have_module_message = true;
    base->module_message_at_ms = base->now_ms;

    // Only of a position in use: during a survey there is none yet
    if (base->phase == PHASE_RUN && contains_ignoring_case(base->module_message, "position seems incorrect")) {
        base->module_says_far = true;
        base->module_far_at_ms = base->now_ms;
        update_position_error(base);
    }
}

// ------------------------------------------------------------------------------------------------
// Settling before a survey
// ------------------------------------------------------------------------------------------------

// A survey averages the module's positions from the moment it starts. Straight after time mode at a wrong position,
// the module's solution was still on its way from there: one survey on the real base ended 167 m too low, though it
// said it was good to 1.87 m. So the navigation is restarted without its last position, and the survey waits for this.
static void restart_navigation(base_station_t *base)
{
    uint8_t payload[4] = { (uint8_t)RESET_CLEAR_POSITION, (uint8_t)(RESET_CLEAR_POSITION >> 8), RESET_GNSS_ONLY, 0 };
    send_ubx(base, UBX_CLASS_CFG, UBX_CFG_RST, payload, sizeof(payload));   // Never acknowledged
    base->survey_restart_sent = true;
    base->restart_sent_ms = base->now_ms;
    base->last_ubx_ms = base->now_ms;   // A moment's quiet while it restarts is not the module going away
}

// Each NAV-PVT while settling: the steady run goes on, or starts again
static void settle_on_fix(base_station_t *base, const uint8_t *pvt)
{
    if (base->now_ms - base->restart_sent_ms < SETTLE_IGNORE_MS) return;

    int32_t height = (int32_t)u32_le(pvt + 32);
    bool good = pvt[20] == 3 && (pvt[21] & 0x01u) && u32_le(pvt + 40) <= SETTLE_MAX_HACC_MM && u32_le(pvt + 44) <= SETTLE_MAX_VACC_MM;
    if (!good) {
        base->settling = false;
        return;
    }

    if (base->settling) {
        if (height < base->settle_low_mm) base->settle_low_mm = height;
        if (height > base->settle_high_mm) base->settle_high_mm = height;
        if (base->settle_high_mm - base->settle_low_mm <= SETTLE_SPREAD_MM) return;
    }
    // Still moving, or only now good: the hold starts here
    base->settling = true;
    base->settled_since_ms = base->now_ms;
    base->settle_low_mm = base->settle_high_mm = height;
}

static void run_settle(base_station_t *base)
{
    if (base->step == 0) {
        base->step = 1;
        base->settling = false;
        // Once for each survey asked for, so a module that drops out and is found again is not restarted over and over
        if (!base->survey_restart_sent) restart_navigation(base);
    }

    poll_status(base);
    run_bands_request(base);

    bool steady = base->settling && base->now_ms - base->settled_since_ms >= base->settle_hold_ms;
    if (steady || base->now_ms - base->phase_started_ms >= SETTLE_TIMEOUT_MS) set_phase(base, PHASE_START_SURVEY);
}

static void start_detect(base_station_t *base)
{
    if (caster_is_open(&base->caster)) {
        // Not the caster's fault, but a module that keeps dropping out must not mean rapid reconnects
        if (base->now_ms - base->connected_at_ms >= HEALTHY_CONNECTION_MS) base->backoff_ms = BACKOFF_FIRST_MS;
        base->next_connect_ms = base->now_ms + next_backoff(base);
        caster_close(&base->caster);
    }

    gnss_stream_reset(&base->stream);
    base->rtcm_seen = false;
    stop_position_check(base);
    base->baud_index = 0;
    base->baud_replied = false;
    base->ubx_seen_since_detect = false;
    base->hal.serial_set_baud(base->hal.ctx, BAUD_RATES[0]);
    set_phase(base, PHASE_DETECT);
}

// ------------------------------------------------------------------------------------------------
// Bands
// ------------------------------------------------------------------------------------------------

// Which band a signal is on, from u-blox's signal numbers. SBAS and anything else is 0: none of it is in the corrections.
static uint8_t signal_band(uint8_t gnss, uint8_t signal)
{
    switch (gnss) {
    case 0: return signal == 0 ? 1 : (signal == 3 || signal == 4) ? 2 : 0;    // GPS: L1C/A; L2C
    case 2: return signal <= 1 ? 1 : (signal == 5 || signal == 6) ? 2 : 0;    // Galileo: E1; E5b
    case 3: return signal <= 1 ? 1 : (signal == 2 || signal == 3) ? 2 : 0;    // BeiDou: B1I; B2I
    case 5: return signal <= 1 ? 1 : (signal == 4 || signal == 5) ? 2 : 0;    // QZSS: L1C/A, L1S; L2C
    case 6: return signal == 0 ? 1 : signal == 2 ? 2 : 0;                     // GLONASS: L1; L2
    default: return 0;
    }
}

// The middle strength, from how many signals there are at each
static uint8_t median_strength(const uint8_t counts[64], unsigned total)
{
    unsigned seen = 0;
    for (uint8_t cno = 0; cno < 64 && total > 0; cno++) {
        seen += counts[cno];
        if (seen > total / 2u) return cno;
    }
    return 0;
}

static void read_signals(base_station_t *base, const uint8_t *payload)
{
    uint8_t count = payload[5];
    uint8_t strengths[2][64] = { { 0 } };
    base_band_t bands[2] = { { 0 } };

    base->signal_count = 0;
    for (unsigned i = 0; i < count && base->signal_count < BASE_MAX_SIGNALS; i++) {
        const uint8_t *entry = payload + 8 + 16 * i;
        if (entry[6] == 0) continue;    // Searched for, not heard
        base_signal_t *signal = &base->signals[base->signal_count++];
        signal->gnss = entry[0];
        signal->id = entry[1];
        signal->band = signal_band(entry[0], entry[2]);
        signal->cno = entry[6];
        signal->used = (entry[10] & 0x08u) != 0;
        if (signal->band == 0) continue;

        base_band_t *band = &bands[signal->band - 1];
        band->heard++;
        if (signal->used) band->used++;
        strengths[signal->band - 1][signal->cno < 63 ? signal->cno : 63]++;
    }
    for (int b = 0; b < 2; b++) bands[b].median_cno = median_strength(strengths[b], bands[b].heard);

    base->first_band = bands[0];
    base->second_band = bands[1];
    base->have_signals = true;
    base->signals_at_ms = base->now_ms;

    // A sky full of first-band signals and few or none on the second: corrections a rover can hardly fix with
    bool single = bands[0].heard >= SINGLE_BAND_MIN_FIRST && bands[1].heard * 2u < bands[0].heard;
    if (!single) {
        base->single_band_readings = 0;
        base->errors &= ~BASE_ERROR_SINGLE_BAND;
    } else if (++base->single_band_readings >= SINGLE_BAND_READINGS) {
        base->single_band_readings = SINGLE_BAND_READINGS;
        base->errors |= BASE_ERROR_SINGLE_BAND;
    }
}

static bool setting_on(const base_station_t *base, int constellation, int which)
{
    return (base->signal_settings >> (3 * constellation + which)) & 1u;
}

static void read_signal_settings(base_station_t *base, const uint8_t *payload, uint16_t length)
{
    // Version, layer and position, then each setting's key and value: one byte, as these are all on or off
    uint32_t settings = 0;
    int found = 0;
    for (uint16_t at = 4; at + 5u <= length; at += 5) {
        uint32_t key = u32_le(payload + at);
        if (((key >> 28) & 7u) != 1) return;   // Not an on or off setting, so not an answer to this firmware's question
        for (int i = 0; i < SIGNAL_SETTINGS_COUNT; i++) {
            for (int which = 0; which < 3; which++) {
                if (SIGNAL_SETTINGS[i].keys[which] != key) continue;
                found++;
                if (payload[at + 4]) settings |= 1u << (3 * i + which);
            }
        }
    }
    if (found != 3 * SIGNAL_SETTINGS_COUNT) return;

    base->signal_settings = settings;
    base->have_signal_settings = true;
    base->signal_settings_at_ms = base->now_ms;
}

static void poll_signal_settings(base_station_t *base)
{
    // Version 0, the settings in use, from the first; then the keys
    uint8_t payload[4 + 4 * 3 * SIGNAL_SETTINGS_COUNT] = { 0 };
    size_t at = 4;
    for (int i = 0; i < SIGNAL_SETTINGS_COUNT; i++) {
        for (int which = 0; which < 3; which++, at += 4) put_u32_le(payload + at, SIGNAL_SETTINGS[i].keys[which]);
    }
    send_ubx(base, UBX_CLASS_CFG, UBX_CFG_VALGET, payload, (uint16_t)at);
}

static void send_second_band(base_station_t *base)
{
    // Both bands of every constellation, since a second band is refused without its first, but the constellations
    // themselves left as they are
    valset_t set;
    valset_begin(&set, BANDS_LAYERS[base->bands_layer]);
    for (int i = 0; i < SIGNAL_SETTINGS_COUNT; i++) {
        for (int which = 1; which <= 2; which++) valset_add(&set, SIGNAL_SETTINGS[i].keys[which], 1);
    }
    valset_send(base, &set);
    base->bands_request = BASE_BANDS_WAITING;
    base->bands_deadline_ms = base->now_ms + ACK_TIMEOUT_MS;
}

static void bands_answered(base_station_t *base, bool accepted)
{
    if (accepted) {
        base->bands_request = (BANDS_LAYERS[base->bands_layer] & LAYER_FLASH) ? BASE_BANDS_SAVED : BASE_BANDS_ON_FOR_NOW;
        base->signal_settings_due = true;
    } else if (base->bands_layer + 1 < BANDS_LAYER_COUNT) {
        // A module that will not save it can still have it until it loses power
        base->bands_layer++;
        base->bands_attempts = 0;
        base->bands_request = BASE_BANDS_WANTED;
    } else {
        base->bands_request = BASE_BANDS_REFUSED;
    }
}

static void run_bands_request(base_station_t *base)
{
    if (base->bands_request == BASE_BANDS_WAITING && (int32_t)(base->now_ms - base->bands_deadline_ms) >= 0) {
        base->bands_request = ++base->bands_attempts >= ACK_ATTEMPTS ? BASE_BANDS_REFUSED : BASE_BANDS_WANTED;
    }
    if (base->bands_request == BASE_BANDS_WANTED) send_second_band(base);
}

// ------------------------------------------------------------------------------------------------
// Messages from the module
// ------------------------------------------------------------------------------------------------

static void on_ubx(void *ctx, uint8_t cls, uint8_t id, const uint8_t *payload, uint16_t length)
{
    base_station_t *base = ctx;
    base->last_ubx_ms = base->now_ms;
    base->ubx_seen_since_detect = true;
    base->errors &= ~BASE_ERROR_GPS_NO_DATA;

    if (cls == UBX_CLASS_CFG || cls == UBX_CLASS_ACK) base->baud_replied = true;

    if (cls == UBX_CLASS_ACK && length >= 2) {
        // Configuration and the second band both use CFG-VALSET. Configuration comes first: a second band request
        // still waiting when the module is configured again goes unanswered, and is sent again afterwards.
        if (base->ack_state == ACK_WAITING && payload[0] == base->ack_class && payload[1] == base->ack_id) {
            base->ack_state = (id == UBX_ACK_ACK) ? ACK_DONE : ACK_REFUSED;
        } else if (base->bands_request == BASE_BANDS_WAITING && payload[0] == UBX_CLASS_CFG && payload[1] == UBX_CFG_VALSET) {
            bands_answered(base, id == UBX_ACK_ACK);
        }
        return;
    }

    if (cls == UBX_CLASS_CFG && id == UBX_CFG_VALGET) {
        read_signal_settings(base, payload, length);
        return;
    }

    if (cls == UBX_CLASS_INF && (id == UBX_INF_ERROR || id == UBX_INF_WARNING)) {
        read_module_message(base, payload, length);
        return;
    }

    if (cls == UBX_CLASS_NAV2 && id == UBX_NAV_PVT && length == 92) {
        base->have_standalone = true;
        base->standalone_at_ms = base->now_ms;
        base->standalone_fix_type = payload[20];
        base->standalone_fix_ok = (payload[21] & 0x01u) != 0;
        base->standalone_satellites = payload[23];
        base->standalone_longitude_e7 = (int32_t)u32_le(payload + 24);
        base->standalone_latitude_e7 = (int32_t)u32_le(payload + 28);
        base->standalone_height_mm = (int32_t)u32_le(payload + 32);
        base->standalone_h_acc_mm = u32_le(payload + 40);
        base->standalone_v_acc_mm = u32_le(payload + 44);
        return;
    }

    if (cls != UBX_CLASS_NAV) return;

    if (id == UBX_NAV_PVT && length == 92) {
        base->fix_type = payload[20];
        gnss_clock_on_pvt(&base->clock, payload, length, base->now_ms);
        base->satellites = payload[23];
        if (base->phase == PHASE_SETTLE) settle_on_fix(base, payload);
    } else if (id == UBX_NAV_HPPOSLLH && length == 36) {
        base->longitude_e7 = (int32_t)u32_le(payload + 8);
        base->latitude_e7 = (int32_t)u32_le(payload + 12);
        base->height_mm = (int32_t)u32_le(payload + 16);
        base->height_msl_mm = (int32_t)u32_le(payload + 20);
        base->longitude_hp = (int8_t)payload[24];
        base->latitude_hp = (int8_t)payload[25];
        base->height_hp = (int8_t)payload[26];
        base->height_msl_hp = (int8_t)payload[27];
        base->horizontal_accuracy_tenth_mm = u32_le(payload + 28);
        base->have_position = true;
    } else if (id == UBX_NAV_SVIN && length == 40) {
        base->survey_elapsed_s = u32_le(payload + 8);
        base->survey_mean_accuracy_tenth_mm = u32_le(payload + 28);
        base->survey_valid = payload[36] != 0;
    } else if (id == UBX_NAV_SAT && length >= 8 && length >= 8u + 12u * payload[5]) {
        uint8_t count = payload[5];
        base->sky_count = 0;
        for (uint8_t i = 0; i < count && base->sky_count < BASE_MAX_SATELLITES; i++) {
            const uint8_t *entry = payload + 8 + 12 * i;
            base_satellite_t *satellite = &base->sky[base->sky_count++];
            satellite->gnss = entry[0];
            satellite->id = entry[1];
            satellite->cno = entry[2];
            satellite->elevation = (int8_t)entry[3];
            satellite->azimuth = (int16_t)(entry[4] | (entry[5] << 8));
            satellite->residual_dm = (int16_t)(entry[6] | (entry[7] << 8));
            satellite->used = (u32_le(entry + 8) & 0x08u) != 0;
        }
        base->have_sky = true;
        base->sky_at_ms = base->now_ms;
        check_position(base);
    } else if (id == UBX_NAV_SIG && length >= 8 && length >= 8u + 16u * payload[5]) {
        read_signals(base, payload);
    }
}

static void on_rtcm(void *ctx, const uint8_t *frame, uint16_t length)
{
    base_station_t *base = ctx;
    base->rtcm_seen = true;
    base->last_rtcm_ms = base->now_ms;

    // Whole frames go out as soon as they are complete, so corrections are as fresh as they can be.
    // Rovers first: sending to a slow caster can wait, and this cannot.
    direct_server_send(&base->direct, frame, length);

    if (caster_is_streaming(&base->caster) && caster_send(&base->caster, frame, length)) {
        base->frames_sent++;
        base->bytes_sent += length;
        base->sent_any = true;
        base->last_sent_ms = base->now_ms;
    }
}

// ------------------------------------------------------------------------------------------------
// Configuration steps
// ------------------------------------------------------------------------------------------------

// UART1 at this speed, reading UBX, NMEA and RTCM3, and sending UBX and RTCM3 with no NMEA noise
static void build_port_config(valset_t *set, uint32_t baud)
{
    valset_begin(set, LAYER_RAM);
    valset_add(set, KEY_UART1_BAUDRATE, baud);
    valset_add(set, KEY_UART1INPROT_UBX, 1);
    valset_add(set, KEY_UART1INPROT_NMEA, 1);
    valset_add(set, KEY_UART1INPROT_RTCM3X, 1);
    valset_add(set, KEY_UART1OUTPROT_UBX, 1);
    valset_add(set, KEY_UART1OUTPROT_NMEA, 0);
    valset_add(set, KEY_UART1OUTPROT_RTCM3X, 1);
}

static void build_mode(const base_station_t *base, valset_t *set, int mode)
{
    valset_begin(set, LAYER_RAM);
    valset_add(set, KEY_TMODE_MODE, (uint32_t)mode);

    if (mode == BASE_MODE_FIXED) {
        const fixed_position_t *p = &base->mode.fixed;
        valset_add(set, KEY_TMODE_POS_TYPE, 1);    // Latitude, longitude, height rather than ECEF
        valset_add(set, KEY_TMODE_LAT, (uint32_t)p->latitude_e7);
        valset_add(set, KEY_TMODE_LON, (uint32_t)p->longitude_e7);
        valset_add(set, KEY_TMODE_HEIGHT, (uint32_t)p->height_cm);
        valset_add(set, KEY_TMODE_LAT_HP, (uint32_t)(uint8_t)p->latitude_hp);
        valset_add(set, KEY_TMODE_LON_HP, (uint32_t)(uint8_t)p->longitude_hp);
        valset_add(set, KEY_TMODE_HEIGHT_HP, (uint32_t)(uint8_t)p->height_hp);
    } else if (mode == BASE_MODE_SURVEY) {
        valset_add(set, KEY_TMODE_SVIN_MIN_DUR, base->mode.survey_seconds);
        valset_add(set, KEY_TMODE_SVIN_ACC_LIMIT, base->mode.survey_accuracy_mm * 10);   // In 0.1 mm
    }
}

// Every correction message at the same rate, those given or none
static void build_rtcm_rates(valset_t *set, bool on)
{
    valset_begin(set, LAYER_RAM);
    for (int i = 0; i < RTCM_MESSAGE_COUNT; i++) valset_add(set, RTCM_MESSAGES[i].key, on ? RTCM_MESSAGES[i].rate : 0);
}

// The configuration steps, in order
enum {
    STEP_PORT,
    STEP_RATE,
    STEP_MESSAGES,      // The module's own warnings, optional
    STEP_STANDALONE,    // The secondary, standalone output, optional
    STEP_RTCM_OFF,
    STEP_MODE_OFF,
    STEP_MODE,
};

// A module that does not know these settings still works as a base, only with less checking
static bool optional_step(const base_station_t *base)
{
    return base->phase == PHASE_CONFIGURE && (base->step == STEP_MESSAGES || base->step == STEP_STANDALONE);
}

// Sends the given step of the current phase and returns true, or returns false when there are no more.
static bool send_step(base_station_t *base)
{
    valset_t set;

    if (base->phase == PHASE_ENABLE_RTCM) {
        if (base->step > 0) return false;
        build_rtcm_rates(&set, true);
    } else if (base->phase == PHASE_START_SURVEY) {
        if (base->step > 0) return false;
        build_mode(base, &set, BASE_MODE_SURVEY);
    } else {
        // Start from a known state: the module keeps its last mode for as long as it has power
        switch (base->step) {
        case STEP_PORT:
            build_port_config(&set, TARGET_BAUD);
            break;
        case STEP_RATE:
            // One measurement per 1000 ms, each solved, on GPS time: more would only multiply the upload
            valset_begin(&set, LAYER_RAM);
            valset_add(&set, KEY_RATE_MEAS, 1000);
            valset_add(&set, KEY_RATE_NAV, 1);
            valset_add(&set, KEY_RATE_TIMEREF, 1);
            break;
        case STEP_MESSAGES:
            // Errors and warnings as UBX-INF, among them its own "Base station position seems incorrect"
            valset_begin(&set, LAYER_RAM);
            valset_add(&set, KEY_INFMSG_UBX_UART1, INF_ERRORS_AND_WARNINGS);
            break;
        case STEP_STANDALONE:
            // A fix of its own alongside time mode, which a fixed position can be checked against
            valset_begin(&set, LAYER_RAM);
            valset_add(&set, KEY_NAV2_OUT_ENABLED, 1);
            break;
        case STEP_RTCM_OFF:
            build_rtcm_rates(&set, false);
            break;
        case STEP_MODE_OFF:
            // Off first, so setting the mode again restarts a survey
            build_mode(base, &set, 0);
            break;
        case STEP_MODE:
            // A survey is started later, from a settled fix
            if (base->mode.kind != BASE_MODE_FIXED) return false;
            build_mode(base, &set, base->mode.kind);
            break;
        default:
            return false;
        }
    }

    valset_send(base, &set);
    base->ack_class = UBX_CLASS_CFG;
    base->ack_id = UBX_CFG_VALSET;
    base->ack_state = ACK_WAITING;
    base->ack_deadline_ms = base->now_ms + ACK_TIMEOUT_MS;
    return true;
}

static void configuration_failed(base_station_t *base)
{
    base->errors |= BASE_ERROR_GPS_NOT_FOUND;
    set_phase(base, PHASE_RETRY);
}

// Runs the steps of the current phase. Returns true once they are all acknowledged.
static bool run_steps(base_station_t *base)
{
    if (base->ack_state == ACK_DONE || (base->ack_state == ACK_REFUSED && optional_step(base))) {
        if (base->phase == PHASE_CONFIGURE && base->step == STEP_STANDALONE) base->standalone_refused = base->ack_state == ACK_REFUSED;
        base->step++;
        base->attempts = 0;
        base->ack_state = ACK_IDLE;
    } else if (base->ack_state == ACK_REFUSED ||
               (base->ack_state == ACK_WAITING && (int32_t)(base->now_ms - base->ack_deadline_ms) >= 0)) {
        if (++base->attempts >= ACK_ATTEMPTS) {
            configuration_failed(base);
            return false;
        }
        base->ack_state = ACK_IDLE;
    }

    if (base->ack_state == ACK_IDLE) return !send_step(base);

    return false;
}

static void poll_nav(base_station_t *base, uint8_t id)
{
    send_ubx(base, UBX_CLASS_NAV, id, NULL, 0);
}

static void poll_status(base_station_t *base)
{
    if ((int32_t)(base->now_ms - base->next_action_ms) < 0) return;
    base->next_action_ms = base->now_ms + STATUS_POLL_MS;

    if (base->phase == PHASE_SURVEY) poll_nav(base, UBX_NAV_SVIN);
    poll_nav(base, UBX_NAV_HPPOSLLH);
    poll_nav(base, UBX_NAV_PVT);
    // Before the satellite list, so the check that follows it has a fresh standalone fix
    if (base->phase == PHASE_RUN && !base->standalone_refused) send_ubx(base, UBX_CLASS_NAV2, UBX_NAV_PVT, NULL, 0);

    uint32_t poll = base->status_polls++;
    if (poll % SKY_POLL_EVERY == 0) poll_nav(base, UBX_NAV_SAT);
    if (poll % SKY_POLL_EVERY == SIGNALS_POLL_OFFSET) poll_nav(base, UBX_NAV_SIG);
    if (base->signal_settings_due || poll % SIGNAL_SETTINGS_POLL_EVERY == 1) {
        base->signal_settings_due = false;
        poll_signal_settings(base);
    }
}

// ------------------------------------------------------------------------------------------------
// Caster connection
// ------------------------------------------------------------------------------------------------

static void maintain_caster(base_station_t *base)
{
    uint32_t now = base->now_ms;

    switch (caster_poll(&base->caster, now)) {
    case CASTER_EVENT_CONNECTED:
        base->errors &= ~(BASE_ERROR_CASTER | BASE_ERROR_BANNED);
        base->connected_at_ms = now;
        break;

    case CASTER_EVENT_FAILED:
        if (base->caster.reply == CASTER_REPLY_BANNED) {
            base->errors |= BASE_ERROR_BANNED;
            base->next_connect_ms = now + BANNED_DELAY_MS;
        } else {
            base->errors |= BASE_ERROR_CASTER;
            base->next_connect_ms = now + next_backoff(base);
        }
        break;

    case CASTER_EVENT_LOST:
        // Only a connection that lasted counts as a fresh start
        if (now - base->connected_at_ms >= HEALTHY_CONNECTION_MS) base->backoff_ms = BACKOFF_FIRST_MS;
        base->errors |= BASE_ERROR_CASTER;
        base->next_connect_ms = now + next_backoff(base);
        break;

    default:
        break;
    }

    bool rtcm_flowing = base->rtcm_seen && now - base->last_rtcm_ms < RTCM_STALL_MS;

    if (rtcm_flowing) base->errors &= ~BASE_ERROR_RTCM_STALLED;
    else if (now - base->phase_started_ms >= RTCM_STALL_MS) base->errors |= BASE_ERROR_RTCM_STALLED;

    bool network = base->hal.network_ready(base->hal.ctx);
    if (network) base->errors &= ~BASE_ERROR_NETWORK_DOWN;
    else base->errors |= BASE_ERROR_NETWORK_DOWN;

    // Only while corrections are flowing: a source that connects and sends nothing is dropped and counted against the IP
    if (base->caster_configured && !caster_is_open(&base->caster) && network && rtcm_flowing && (int32_t)(now - base->next_connect_ms) >= 0) {
        caster_open(&base->caster, base->settings.host, base->settings.port, base->settings.mountpoint, base->settings.password, now);
        // Reaching it or not, the next attempt waits until something reschedules it
        base->next_connect_ms = now + HEALTHY_CONNECTION_MS;
    }
}

// ------------------------------------------------------------------------------------------------
// State machine
// ------------------------------------------------------------------------------------------------

static void run_detect(base_station_t *base)
{
    uint32_t now = base->now_ms;

    if (base->baud_replied) {
        base->detected_baud = BAUD_RATES[base->baud_index];
        base->errors &= ~BASE_ERROR_GPS_NOT_FOUND;

        if (base->detected_baud == TARGET_BAUD) {
            base->last_ubx_ms = now;
            set_phase(base, PHASE_CONFIGURE);
        } else {
            valset_t set;
            build_port_config(&set, TARGET_BAUD);
            valset_send(base, &set);
            set_phase(base, PHASE_SET_BAUD);
        }
        return;
    }

    if ((int32_t)(now - base->next_action_ms) < 0) return;

    if (now != base->phase_started_ms && base->step > 0) {
        // That rate got no answer: try the next
        base->baud_index = (int)(((size_t)base->baud_index + 1) % BAUD_RATE_COUNT);
        if (base->baud_index == 0) base->errors |= BASE_ERROR_GPS_NOT_FOUND;
        base->hal.serial_set_baud(base->hal.ctx, BAUD_RATES[base->baud_index]);
        gnss_stream_reset(&base->stream);
    }

    // Any answer at all shows the speed is right: ask for one setting, the measurement rate
    uint8_t question[8] = { 0 };
    put_u32_le(question + 4, KEY_RATE_MEAS);
    base->step = 1;
    send_ubx(base, UBX_CLASS_CFG, UBX_CFG_VALGET, question, sizeof(question));
    base->next_action_ms = now + DETECT_WAIT_MS;
}

static void check_module_alive(base_station_t *base)
{
    if (base->now_ms - base->last_ubx_ms >= GPS_SILENCE_MS) {
        // Unplugged or power cycled. It may be back at its default speed, with its settings gone, so start over.
        base->errors |= BASE_ERROR_GPS_NO_DATA;
        start_detect(base);
    }
}

void base_tick(base_station_t *base, uint32_t now_ms)
{
    base->now_ms = now_ms;

    direct_server_poll(&base->direct, now_ms);
    gnss_clock_expire(&base->clock, now_ms);

    if (base->mode_change_pending) {
        base->mode_change_pending = false;
        caster_close(&base->caster);
        base->rtcm_seen = false;
        base->survey_valid = false;
        base->survey_elapsed_s = 0;
        base->last_ubx_ms = now_ms;
        stop_position_check(base);   // A new position, checked afresh
        // The new position changes every rover fix: reconnect promptly, this is not a failure
        base->next_connect_ms = now_ms;
        set_phase(base, PHASE_CONFIGURE);
    }

    switch (base->phase) {
    case PHASE_DETECT:
        run_detect(base);
        break;

    case PHASE_SET_BAUD:
        if (now_ms - base->phase_started_ms >= SET_BAUD_SETTLE_MS) {
            base->hal.serial_set_baud(base->hal.ctx, TARGET_BAUD);
            gnss_stream_reset(&base->stream);
            start_detect(base);
        }
        break;

    case PHASE_CONFIGURE:
        check_module_alive(base);
        if (base->phase == PHASE_CONFIGURE && run_steps(base)) {
            base->receiver_mode = (uint8_t)base->mode.kind;
            set_phase(base, base->mode.kind == BASE_MODE_SURVEY ? PHASE_SETTLE : PHASE_ENABLE_RTCM);
        }
        break;

    case PHASE_SETTLE:
        check_module_alive(base);
        if (base->phase == PHASE_SETTLE) run_settle(base);
        break;

    case PHASE_START_SURVEY:
        check_module_alive(base);
        if (base->phase == PHASE_START_SURVEY && run_steps(base)) set_phase(base, PHASE_SURVEY);
        break;

    case PHASE_SURVEY:
        check_module_alive(base);
        if (base->phase != PHASE_SURVEY) break;
        poll_status(base);
        run_bands_request(base);
        if (base->survey_valid) set_phase(base, PHASE_ENABLE_RTCM);
        break;

    case PHASE_ENABLE_RTCM:
        check_module_alive(base);
        if (base->phase == PHASE_ENABLE_RTCM && run_steps(base)) set_phase(base, PHASE_RUN);
        break;

    case PHASE_RUN:
        check_module_alive(base);
        if (base->phase != PHASE_RUN) break;
        poll_status(base);
        run_bands_request(base);
        maintain_caster(base);
        break;

    case PHASE_RETRY:
        if (now_ms - base->phase_started_ms >= RETRY_DELAY_MS) start_detect(base);
        break;

    default:
        break;
    }
}

void base_on_serial(base_station_t *base, const uint8_t *data, size_t length)
{
    gnss_stream_feed(&base->stream, data, length);
}

void base_init(base_station_t *base, const base_hal_t *hal, const base_caster_settings_t *settings, const base_mode_t *mode, uint16_t direct_port)
{
    memset(base, 0, sizeof(*base));
    base->hal = *hal;
    base->settings = *settings;
    base->mode = *mode;
    base->backoff_ms = BACKOFF_FIRST_MS;
    base->settle_hold_ms = SETTLE_HOLD_MS;

    gnss_stream_init(&base->stream, on_ubx, on_rtcm, base);
    caster_init(&base->caster);
    direct_server_init(&base->direct, direct_port);

    // Connecting with empty settings would only count as a bad connection against this IP on a public caster.
    // It is only the backup, so rovers on the network can still be served without it.
    base->caster_configured = settings->host[0] != '\0' && settings->mountpoint[0] != '\0' && settings->password[0] != '\0';
    if (!base->caster_configured) base->errors |= BASE_ERROR_NOT_CONFIGURED;

    start_detect(base);
}

void base_set_survey(base_station_t *base, uint32_t accuracy_mm, uint32_t seconds)
{
    base->mode.kind = BASE_MODE_SURVEY;
    base->mode.survey_accuracy_mm = accuracy_mm;
    base->mode.survey_seconds = seconds;
    base->survey_restart_sent = false;
    base->errors &= ~BASE_ERROR_INVALID_POSITION;
    base->mode_change_pending = true;
    if (base->hal.mode_changed) base->hal.mode_changed(base->hal.ctx, &base->mode);
}

bool base_set_fixed(base_station_t *base, const char *latitude, const char *longitude, const char *height, const char **error)
{
    fixed_position_t position;
    if (!fixed_position_parse(latitude, longitude, height, &position, error)) {
        base->errors |= BASE_ERROR_INVALID_POSITION;
        return false;
    }

    base->mode.kind = BASE_MODE_FIXED;
    base->mode.fixed = position;
    snprintf(base->mode.fixed_text, sizeof(base->mode.fixed_text), "%s:%s:%s", latitude, longitude, height);
    base->errors &= ~BASE_ERROR_INVALID_POSITION;
    base->mode_change_pending = true;
    if (base->hal.mode_changed) base->hal.mode_changed(base->hal.ctx, &base->mode);
    return true;
}

bool base_enable_second_band(base_station_t *base)
{
    // Only to a module that is configured and answering, and not twice at once
    if (base->phase != PHASE_RUN && base->phase != PHASE_SURVEY && base->phase != PHASE_SETTLE) return false;
    if (base->bands_request == BASE_BANDS_WANTED || base->bands_request == BASE_BANDS_WAITING) return false;

    base->bands_request = BASE_BANDS_WANTED;
    base->bands_layer = 0;
    base->bands_attempts = 0;
    return true;
}

// ------------------------------------------------------------------------------------------------
// Status
// ------------------------------------------------------------------------------------------------

static const char *phase_name(int phase)
{
    switch (phase) {
    case PHASE_DETECT:
    case PHASE_SET_BAUD: return "finding_module";
    case PHASE_CONFIGURE:
    case PHASE_START_SURVEY:
    case PHASE_ENABLE_RTCM: return "configuring";
    case PHASE_SETTLE: return "settling";
    case PHASE_SURVEY: return "surveying";
    case PHASE_RUN: return "running";
    default: return "retrying";
    }
}

static void json_safe(char *out, size_t capacity, const char *text)
{
    size_t used = 0;
    for (; *text && used + 1 < capacity; text++) {
        char c = *text;
        out[used++] = (c == '"' || c == '\\' || c < 0x20 || c > 0x7E) ? ' ' : c;
    }
    out[used] = '\0';
}

// An exact decimal of value / 10^decimals, with no floating point to lose digits of a surveyed position.
static void exact_decimal(char *out, size_t capacity, int64_t value, int decimals)
{
    uint64_t scale = 1;
    for (int i = 0; i < decimals; i++) scale *= 10;
    uint64_t magnitude = value < 0 ? (uint64_t)(-(value + 1)) + 1u : (uint64_t)value;
    snprintf(out, capacity, "%s%llu.%0*llu", value < 0 ? "-" : "",
             (unsigned long long)(magnitude / scale), decimals, (unsigned long long)(magnitude % scale));
}

// Whether the module tracks the second band of the constellations it uses
static const char *second_band_setting(const base_station_t *base)
{
    if (!base->have_signal_settings) return "unknown";

    int judged = 0, on = 0;
    for (int i = 0; i < SIGNAL_SETTINGS_COUNT; i++) {
        if (!SIGNAL_SETTINGS[i].judged || !setting_on(base, i, 0)) continue;
        judged++;
        if (setting_on(base, i, 2)) on++;
    }
    return judged > 0 && on == judged ? "on" : on > 0 ? "partly" : "off";
}

static const char *bands_request_name(base_bands_request_t request)
{
    switch (request) {
    case BASE_BANDS_WANTED:
    case BASE_BANDS_WAITING: return "working";
    case BASE_BANDS_SAVED: return "saved";
    case BASE_BANDS_ON_FOR_NOW: return "on_until_power_off";
    case BASE_BANDS_REFUSED: return "refused";
    default: return "none";
    }
}

// What the satellites say of the base's own position: the mean of the last minute's estimates, or the latest one
static void position_check_json(const base_station_t *base, char *out, size_t capacity)
{
    static const char *const STATES[] = { "off", "waiting", "no_residuals", "ok", "far" };
    const position_check_t *check = &base->position_check;
    position_check_state_t state = position_check_state(check, base->now_ms);

    float east = check->last.east_m, north = check->last.north_m, up = check->last.up_m;
    position_check_recent(check, base->now_ms, &east, &north, &up);
    if (!check->have_last) {
        snprintf(out, capacity, "{\"state\":\"%s\"}", STATES[state]);
        return;
    }

    // A survey's result is checked the same way once the base is in time mode at it
    char words[100];
    position_offset_words(east, north, up, base->mode.kind == BASE_MODE_FIXED ? "fixed position" : "surveyed position", words, sizeof(words));

    // The residuals' own answer as well, when the standalone fix is what counts, so the two can be compared on a real module
    char fit[64] = "";
    if (base->last_fit_ok && check->last.source != POSITION_SOURCE_RESIDUALS) {
        snprintf(fit, sizeof(fit), ",\"fit\":[%.1f,%.1f,%.1f]", base->last_fit.east_m, base->last_fit.north_m, base->last_fit.up_m);
    }

    snprintf(out, capacity, "{\"state\":\"%s\",\"source\":\"%s\",\"east_m\":%.1f,\"north_m\":%.1f,\"up_m\":%.1f,\"satellites\":%u,\"age_ms\":%d,\"words\":\"%s\"%s}",
             STATES[state], check->last.source == POSITION_SOURCE_STANDALONE ? "standalone" : "residuals", east, north, up,
             check->last.satellites, (int)(base->now_ms - check->last_at_ms), words, fit);
}

// The module's latest warning or error, while it is recent
static void module_message_json(const base_station_t *base, char *out, size_t capacity)
{
    out[0] = '\0';
    if (!base->have_module_message || base->now_ms - base->module_message_at_ms >= MODULE_WARNING_MS) return;
    // Already made safe as it was read
    snprintf(out, capacity, "\"module_message\":\"%s\",", base->module_message);
}

int base_status_json(const base_station_t *base, char *out, size_t capacity)
{
    static const struct { uint32_t flag; const char *name; } ERROR_NAMES[] = {
        { BASE_ERROR_NOT_CONFIGURED, "NTRIP_NOT_CONFIGURED" },
        { BASE_ERROR_GPS_NOT_FOUND, "GPS_NOT_CONNECTED" },
        { BASE_ERROR_GPS_NO_DATA, "GPS_NO_DATA" },
        { BASE_ERROR_NETWORK_DOWN, "NETWORK_DOWN" },
        { BASE_ERROR_CASTER, "NTRIP_CONNECTION_ERROR" },
        { BASE_ERROR_BANNED, "NTRIP_BANNED" },
        { BASE_ERROR_RTCM_STALLED, "RTCM_OUTPUT_STALLED" },
        { BASE_ERROR_INVALID_POSITION, "INVALID_FIXED_POSITION" },
        { BASE_ERROR_SINGLE_BAND, "SINGLE_BAND" },
        { BASE_ERROR_POSITION_FAR, "BASE_POSITION_FAR" },
    };

    char errors[240] = "";
    size_t used = 0;
    for (size_t i = 0; i < sizeof(ERROR_NAMES) / sizeof(ERROR_NAMES[0]); i++) {
        if (base->errors & ERROR_NAMES[i].flag) {
            used += (size_t)snprintf(errors + used, sizeof(errors) - used, "%s\"%s\"", used ? "," : "", ERROR_NAMES[i].name);
        }
    }

    char message[sizeof(base->caster.message)];
    json_safe(message, sizeof(message), base->caster.message);

    char fixed_text[sizeof(base->mode.fixed_text)];
    json_safe(fixed_text, sizeof(fixed_text), base->mode.fixed_text);

    // Room for the largest 64-bit value, which the compiler checks for, though a position never comes close
    char lat[48], lon[48], height[48], height_msl[48];
    exact_decimal(lat, sizeof(lat), (int64_t)base->latitude_e7 * 100 + base->latitude_hp, 9);
    exact_decimal(lon, sizeof(lon), (int64_t)base->longitude_e7 * 100 + base->longitude_hp, 9);
    exact_decimal(height, sizeof(height), (int64_t)base->height_mm * 10 + base->height_hp, 4);
    exact_decimal(height_msl, sizeof(height_msl), (int64_t)base->height_msl_mm * 10 + base->height_msl_hp, 4);

    char check[320];
    position_check_json(base, check, sizeof(check));
    char module_message[sizeof(base->module_message) + 24];
    module_message_json(base, module_message, sizeof(module_message));

    return snprintf(out, capacity,
        "{\"phase\":\"%s\",\"mode\":\"%s\",\"survey_setting_m\":%.3f,\"survey_setting_s\":%u,\"fixed_position\":\"%s\","
        "\"have_position\":%s,\"lat\":%s,\"lon\":%s,\"height_m\":%s,\"height_msl_m\":%s,\"accuracy_m\":%.4f,\"satellites\":%u,\"fix_type\":%u,"
        "\"survey_elapsed_s\":%u,\"survey_accuracy_m\":%.4f,\"survey_valid\":%s,"
        "\"direct_port\":%u,\"direct_rovers\":%d,"
        "\"caster_connected\":%s,\"caster_message\":\"%s\",\"sent_age_ms\":%d,\"frames_sent\":%u,\"bytes_sent\":%u,"
        "\"bands\":{\"second\":\"%s\",\"l1\":[%u,%u,%u],\"l2\":[%u,%u,%u]},\"position_check\":%s,%s"
        "\"rtcm_errors\":%u,\"errors\":[%s]}",
        phase_name(base->phase),
        base->mode.kind == BASE_MODE_FIXED ? "fixed" : "survey",
        base->mode.survey_accuracy_mm / 1000.0, (unsigned)base->mode.survey_seconds, fixed_text,
        base->have_position ? "true" : "false",
        lat, lon, height, height_msl,
        base->horizontal_accuracy_tenth_mm / 10000.0, base->satellites, base->fix_type,
        (unsigned)base->survey_elapsed_s, base->survey_mean_accuracy_tenth_mm / 10000.0, base->survey_valid ? "true" : "false",
        (unsigned)base->direct.port, direct_server_rover_count(&base->direct),
        caster_is_streaming(&base->caster) ? "true" : "false", message,
        base->sent_any ? (int)(base->now_ms - base->last_sent_ms) : -1,
        (unsigned)base->frames_sent, (unsigned)base->bytes_sent,
        second_band_setting(base),
        base->first_band.heard, base->first_band.used, base->first_band.median_cno,
        base->second_band.heard, base->second_band.used, base->second_band.median_cno, check, module_message,
        (unsigned)base->stream.rtcm_errors, errors);
}

int base_sky_json(const base_station_t *base, char *out, size_t capacity)
{
    int used = snprintf(out, capacity, "{\"age_ms\":%d,\"sats\":[",
                        base->have_sky ? (int)(base->now_ms - base->sky_at_ms) : -1);

    for (uint8_t i = 0; i < base->sky_count && used >= 0 && (size_t)used < capacity; i++) {
        const base_satellite_t *s = &base->sky[i];
        used += snprintf(out + used, capacity - (size_t)used, "%s[%u,%u,%u,%d,%d,%d]", i ? "," : "",
                         s->gnss, s->id, s->cno, s->elevation, s->azimuth, s->used ? 1 : 0);
    }

    if (used >= 0 && (size_t)used < capacity) used += snprintf(out + used, capacity - (size_t)used, "]}");
    return used;
}

int base_signals_json(const base_station_t *base, char *out, size_t capacity)
{
    int used = snprintf(out, capacity, "{\"age_ms\":%d,\"settings_age_ms\":%d,\"second_band\":\"%s\",\"request\":\"%s\",\"settings\":[",
                        base->have_signals ? (int)(base->now_ms - base->signals_at_ms) : -1,
                        base->have_signal_settings ? (int)(base->now_ms - base->signal_settings_at_ms) : -1,
                        second_band_setting(base), bands_request_name(base->bands_request));

    for (int i = 0; base->have_signal_settings && i < SIGNAL_SETTINGS_COUNT && used >= 0 && (size_t)used < capacity; i++) {
        used += snprintf(out + used, capacity - (size_t)used, "%s[%u,%d,%d,%d]", i ? "," : "", SIGNAL_SETTINGS[i].gnss,
                         setting_on(base, i, 0), setting_on(base, i, 1), setting_on(base, i, 2));
    }

    if (used >= 0 && (size_t)used < capacity) used += snprintf(out + used, capacity - (size_t)used, "],\"signals\":[");

    for (uint8_t i = 0; i < base->signal_count && used >= 0 && (size_t)used < capacity; i++) {
        const base_signal_t *s = &base->signals[i];
        used += snprintf(out + used, capacity - (size_t)used, "%s[%u,%u,%u,%u,%d]", i ? "," : "",
                         s->gnss, s->id, s->band, s->cno, s->used ? 1 : 0);
    }

    if (used >= 0 && (size_t)used < capacity) used += snprintf(out + used, capacity - (size_t)used, "]}");
    return used;
}
