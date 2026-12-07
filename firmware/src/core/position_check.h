// Notices when the base's own position is badly wrong, and says by how much.
//
// In time mode the module takes its position as given and solves only for its clock. Each satellite's pseudorange
// residual, the range it measured less the range the given position predicts, then carries the position's error. If
// the antenna is really d away from the given position (d = where it is - where it is said to be), it is nearer each
// satellite by u.d, u being the unit vector towards that satellite, so the residual is about -u.d plus a part every
// satellite shares, the clock's. A least-squares fit over satellites spread across the sky gives d: east, north and up.
//
// A position 250 m too low leaves residuals of up to about 250 m, far above the metre or two of noise, which is how a
// base sat at the wrong height for weeks with no warning: nothing looked at them.
//
// u-blox's documents do not say whether the module fills the residuals in while in time mode, nor which way round they
// are, so the size of an offset found from them is sure but its direction is not. They do document a second, standalone
// solution the module keeps alongside time mode (UBX-NAV2-PVT), which is a plain comparison with no such doubt. The base
// uses that where the module gives it, and the residuals where it does not.
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// One satellite from UBX-NAV-SAT
typedef struct {
    int8_t elevation;       // Degrees, or -91 when not known
    int16_t azimuth;        // Degrees
    int16_t residual_dm;    // prRes, 0.1 m
    bool used;              // In the module's solution
} position_check_satellite_t;

typedef enum {
    POSITION_SOURCE_RESIDUALS = 1,  // A fit to the residuals of the satellites in use
    POSITION_SOURCE_STANDALONE = 2, // The module's standalone fix, against the position given
} position_source_t;

// Where the antenna is from the position given, in metres
typedef struct {
    float east_m;
    float north_m;
    float up_m;
    float clock_m;          // The part all residuals share
    float rms_m;            // What is left of the residuals once the offset is taken out
    float dop;              // How well these satellites' spread pins the position down: under about 3 is good
    uint8_t satellites;     // Used in the fit, or in the standalone fix
    uint8_t source;         // position_source_t
} position_offset_t;

typedef enum {
    POSITION_OFFSET_OK,
    POSITION_OFFSET_TOO_FEW,        // Fewer than POSITION_CHECK_MIN_SATELLITES with a residual
    POSITION_OFFSET_POOR_SPREAD,    // Too bunched in the sky, often all at one elevation, to tell height from clock
    POSITION_OFFSET_INCONSISTENT,   // The residuals do not fit any one offset, so they say nothing reliable
    POSITION_OFFSET_NO_RESIDUALS,   // Every one is zero: the module does not fill them in
} position_offset_result_t;

#define POSITION_CHECK_MIN_SATELLITES 6
#define POSITION_CHECK_MIN_ELEVATION 5      // Degrees
#define POSITION_CHECK_MAX_DOP 6.0f
#define POSITION_CHECK_MAX_RMS_M 8.0f

// Fits the offset to the satellites the module uses. Returns why not when it cannot; *offset is then left alone.
position_offset_result_t position_offset_estimate(const position_check_satellite_t *satellites, size_t count, position_offset_t *offset);

// The offset of a standalone fix from the position given: latitudes and longitudes in 1e-7 degrees, heights above the
// ellipsoid in millimetres. On the WGS84 ellipsoid, good to a fraction of a percent over the kilometres that matter.
void position_offset_between(int32_t given_latitude_e7, int32_t given_longitude_e7, int32_t given_height_mm,
                             int32_t fix_latitude_e7, int32_t fix_longitude_e7, int32_t fix_height_mm, position_offset_t *offset);

// The offset in words, of the position given against where the antenna is: "the fixed position looks about 250 m too
// low", "... about 13 m south-west of the antenna", or "... right, to within a few meters". noun names the position,
// such as "fixed position". Returns the length, as snprintf does.
int position_offset_words(float east_m, float north_m, float up_m, const char *noun, char *out, size_t capacity);

// --- Watching it over time ------------------------------------------------------------------------

#define POSITION_CHECK_FAR_M 30.0f          // An offset over this for HOLD raises the warning
#define POSITION_CHECK_CLEAR_M 20.0f        // and under this for HOLD clears it
#define POSITION_CHECK_HOLD_MS 60000u
#define POSITION_CHECK_RECENT_MS 60000u     // The estimates averaged for showing
#define POSITION_CHECK_WINDOW 16            // Kept, at most: about 80 seconds of them, one every 5

typedef enum {
    POSITION_CHECK_OFF,             // Not in time mode, so there is nothing to check
    POSITION_CHECK_WAITING,         // In time mode, with no usable estimate in the last minute
    POSITION_CHECK_NO_RESIDUALS,    // The module does not report residuals, so it cannot be checked this way
    POSITION_CHECK_OK,
    POSITION_CHECK_FAR,
} position_check_state_t;

typedef struct {
    uint32_t at_ms;
    float east_m;
    float north_m;
    float up_m;
} position_check_sample_t;

typedef struct {
    bool active;
    position_check_sample_t samples[POSITION_CHECK_WINDOW];
    uint8_t sample_count;
    uint8_t next_sample;
    uint8_t samples_source;         // Samples from one source only are averaged, should the two ever disagree
    position_offset_result_t last_result;
    position_offset_t last;         // The latest good estimate
    bool have_last;
    uint32_t last_at_ms;
    bool far;
    bool crossing;                  // Estimates have been on the other side of the line since crossing_since_ms
    uint32_t crossing_since_ms;
} position_check_t;

// Forgets everything, as when the position in use changes or time mode ends
void position_check_reset(position_check_t *check);

// One estimate, good or not, at now_ms. Starts the check if it was off.
void position_check_add(position_check_t *check, position_offset_result_t result, const position_offset_t *offset, uint32_t now_ms);

position_check_state_t position_check_state(const position_check_t *check, uint32_t now_ms);

// The mean of the good estimates of the last minute. Returns how many there were, 0 if none.
unsigned position_check_recent(const position_check_t *check, uint32_t now_ms, float *east_m, float *north_m, float *up_m);
