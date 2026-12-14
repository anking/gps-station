#include "gnss_clock.h"

#define PVT_LENGTH 92
#define VALID_DATE 0x01u
#define VALID_TIME 0x02u
#define FULLY_RESOLVED 0x04u

static uint32_t u32_le(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

// Days from 1970-01-01 to a date in the proleptic Gregorian calendar, after Howard Hinnant's days_from_civil
static int64_t days_from_civil(int year, int month, int day)
{
    year -= month <= 2;
    int64_t era = (year >= 0 ? year : year - 399) / 400;
    int64_t year_of_era = year - era * 400;
    int64_t day_of_year = (153 * (month + (month > 2 ? -3 : 9)) + 2) / 5 + day - 1;
    int64_t day_of_era = year_of_era * 365 + year_of_era / 4 - year_of_era / 100 + day_of_year;
    return era * 146097 + day_of_era - 719468;
}

static int days_in_month(int year, int month)
{
    static const int days[12] = { 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };
    bool leap = (year % 4 == 0 && year % 100 != 0) || year % 400 == 0;
    return month == 2 && leap ? 29 : days[month - 1];
}

int64_t gnss_clock_utc_ms(int year, int month, int day, int hour, int minute, int second, int32_t nanoseconds)
{
    if (year < 1970 || year > 9999 || month < 1 || month > 12 || day < 1 || day > days_in_month(year, month)) return -1;
    if (hour < 0 || hour > 23 || minute < 0 || minute > 59 || second < 0 || second > 60) return -1;
    if (nanoseconds < -1000000000 || nanoseconds > 1000000000) return -1;

    // nano is a correction to the rounded second, either way, so it is added as it is
    int64_t seconds = days_from_civil(year, month, day) * 86400 + hour * 3600 + minute * 60 + second;
    return seconds * 1000 + nanoseconds / 1000000;
}

bool gnss_clock_on_pvt(gnss_clock_t *clock, const uint8_t *payload, size_t length, uint32_t now_ms)
{
    if (length != PVT_LENGTH) return false;

    uint8_t valid = payload[11];
    uint8_t needed = VALID_DATE | VALID_TIME | FULLY_RESOLVED;
    if ((valid & needed) != needed) return false;

    int year = payload[4] | payload[5] << 8;
    int64_t utc = gnss_clock_utc_ms(year, payload[6], payload[7], payload[8], payload[9], payload[10], (int32_t)u32_le(payload + 16));
    if (utc < 0) return false;

    clock->have = true;
    clock->utc_ms = utc;
    clock->at_ms = now_ms;
    return true;
}

// How far a time read on another task can be ahead of that task's idea of now
#define AHEAD_MS 1000u

static uint32_t elapsed_since(const gnss_clock_t *clock, uint32_t now_ms)
{
    uint32_t elapsed = now_ms - clock->at_ms;
    return elapsed > UINT32_MAX - AHEAD_MS ? 0 : elapsed;
}

bool gnss_clock_now(const gnss_clock_t *clock, uint32_t now_ms, int64_t *utc_ms)
{
    if (!clock->have) return false;

    uint32_t elapsed = elapsed_since(clock, now_ms);
    if (elapsed >= GNSS_CLOCK_TRUST_MS) return false;

    *utc_ms = clock->utc_ms + elapsed;
    return true;
}

void gnss_clock_expire(gnss_clock_t *clock, uint32_t now_ms)
{
    if (clock->have && elapsed_since(clock, now_ms) >= GNSS_CLOCK_TRUST_MS) clock->have = false;
}
