// UTC from the GPS module. The board has no clock of its own, and takes no time from the network, so the module's
// UBX-NAV-PVT is the only time it has: enough to tell a command from the portal that is new from one recorded and sent
// again later (control.h).
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// The last time the module gave is trusted this long, counted on the board's own steady clock
#define GNSS_CLOCK_TRUST_MS (10u * 60u * 1000u)

typedef struct {
    bool have;
    int64_t utc_ms;         // Milliseconds since 1970 UTC, as the module gave it
    uint32_t at_ms;         // The board's steady clock when it arrived
} gnss_clock_t;

// Takes the time from a UBX-NAV-PVT payload that arrived at now_ms, only when the module says its date and time are
// valid and fully resolved. Returns whether it took it.
bool gnss_clock_on_pvt(gnss_clock_t *clock, const uint8_t *payload, size_t length, uint32_t now_ms);

// UTC now, in milliseconds since 1970, for 10 minutes after the last valid time. False when there is none.
bool gnss_clock_now(const gnss_clock_t *clock, uint32_t now_ms, int64_t *utc_ms);

// Forgets a time older than GNSS_CLOCK_TRUST_MS. Call it often, so the steady clock wrapping after 49 days cannot make a
// time that old look new.
void gnss_clock_expire(gnss_clock_t *clock, uint32_t now_ms);

// Milliseconds since 1970 for a UTC date and time, or -1 when they are not a real one. Second 60 is a leap second.
int64_t gnss_clock_utc_ms(int year, int month, int day, int hour, int minute, int second, int32_t nanoseconds);
