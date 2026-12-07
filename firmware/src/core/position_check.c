#include "position_check.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

// prRes is taken to be the range measured less the range predicted, the usual way round for a residual. Were u-blox's
// the other way, every direction would come out reversed, though never the size.
#define RESIDUAL_SIGN 1.0

#define DEGREES (3.14159265358979323846 / 180.0)
#define MAX_FIT_SATELLITES 64
#define OUTLIER_FLOOR_M 10.0        // A satellite this far off the fit, and well past the others, is left out
#define OUTLIER_RATIO 4.0
#define MIN_WEIGHT 0.067            // sin^2(15 degrees): low satellites count for less, but still count

// Solves a x = b for four unknowns by elimination. False if a is singular.
static bool solve4(const double a[4][4], const double b[4], double x[4])
{
    double m[4][5];
    for (int i = 0; i < 4; i++) {
        for (int j = 0; j < 4; j++) m[i][j] = a[i][j];
        m[i][4] = b[i];
    }

    for (int col = 0; col < 4; col++) {
        int pivot = col;
        for (int row = col + 1; row < 4; row++) {
            if (fabs(m[row][col]) > fabs(m[pivot][col])) pivot = row;
        }
        if (fabs(m[pivot][col]) < 1e-9) return false;
        if (pivot != col) {
            for (int j = 0; j < 5; j++) {
                double t = m[col][j];
                m[col][j] = m[pivot][j];
                m[pivot][j] = t;
            }
        }
        for (int row = 0; row < 4; row++) {
            if (row == col) continue;
            double factor = m[row][col] / m[col][col];
            for (int j = col; j < 5; j++) m[row][j] -= factor * m[col][j];
        }
    }

    for (int i = 0; i < 4; i++) x[i] = m[i][4] / m[i][i];
    return true;
}

// One satellite's line of the fit: how its residual changes with east, north, up and the clock, its residual in
// metres, and its weight
static void fit_row(const position_check_satellite_t *s, double row[4], double *residual, double *weight)
{
    double elevation = s->elevation * DEGREES, azimuth = s->azimuth * DEGREES;
    double up = sin(elevation), across = cos(elevation);
    // The residual is -u.d + clock, u pointing at the satellite
    row[0] = -across * sin(azimuth);
    row[1] = -across * cos(azimuth);
    row[2] = -up;
    row[3] = 1.0;
    *residual = RESIDUAL_SIGN * s->residual_dm / 10.0;
    *weight = up * up > MIN_WEIGHT ? up * up : MIN_WEIGHT;
}

position_offset_result_t position_offset_estimate(const position_check_satellite_t *satellites, size_t count, position_offset_t *offset)
{
    // The satellites taking part, as places in the list, so this needs little stack on the board
    uint8_t taking_part[MAX_FIT_SATELLITES];
    size_t n = 0;
    bool any_residual = false;

    for (size_t i = 0; i < count && i <= UINT8_MAX && n < MAX_FIT_SATELLITES; i++) {
        const position_check_satellite_t *s = &satellites[i];
        if (!s->used || s->elevation < POSITION_CHECK_MIN_ELEVATION || s->elevation > 90) continue;
        taking_part[n++] = (uint8_t)i;
        if (s->residual_dm != 0) any_residual = true;
    }

    if (n < POSITION_CHECK_MIN_SATELLITES) return POSITION_OFFSET_TOO_FEW;
    if (!any_residual) return POSITION_OFFSET_NO_RESIDUALS;

    for (;;) {
        double normal[4][4] = { { 0 } }, plain[4][4] = { { 0 } }, rhs[4] = { 0 };
        for (size_t i = 0; i < n; i++) {
            double row[4], residual, weight;
            fit_row(&satellites[taking_part[i]], row, &residual, &weight);
            for (int a = 0; a < 4; a++) {
                rhs[a] += weight * row[a] * residual;
                for (int b = 0; b < 4; b++) {
                    normal[a][b] += weight * row[a] * row[b];
                    plain[a][b] += row[a] * row[b];
                }
            }
        }

        double x[4];
        if (!solve4(normal, rhs, x)) return POSITION_OFFSET_POOR_SPREAD;

        // The position dilution of precision, from the spread alone
        double dop2 = 0;
        for (int k = 0; k < 3; k++) {
            double unit[4] = { 0 }, column[4];
            unit[k] = 1.0;
            if (!solve4(plain, unit, column)) return POSITION_OFFSET_POOR_SPREAD;
            dop2 += column[k];
        }
        double dop = sqrt(dop2 > 0 ? dop2 : 0);
        if (dop > POSITION_CHECK_MAX_DOP) return POSITION_OFFSET_POOR_SPREAD;

        // What the fit leaves, and the satellite furthest from it
        double sum2 = 0, worst = 0;
        size_t worst_at = 0;
        for (size_t i = 0; i < n; i++) {
            double row[4], v, weight;
            fit_row(&satellites[taking_part[i]], row, &v, &weight);
            for (int a = 0; a < 4; a++) v -= row[a] * x[a];
            sum2 += v * v;
            if (fabs(v) > worst) {
                worst = fabs(v);
                worst_at = i;
            }
        }
        // At least six satellites for four unknowns, so both have something to divide by
        double rms = sqrt(sum2 / (double)(n - 4));
        double rest = sum2 - worst * worst;
        double others = sqrt((rest > 0 ? rest : 0) / (double)(n - 5));

        // One satellite with a reflected or bad signal must not move the whole answer
        if (n > POSITION_CHECK_MIN_SATELLITES && worst > OUTLIER_FLOOR_M && worst > OUTLIER_RATIO * others) {
            taking_part[worst_at] = taking_part[--n];
            continue;
        }
        if (rms > POSITION_CHECK_MAX_RMS_M) return POSITION_OFFSET_INCONSISTENT;

        offset->east_m = (float)x[0];
        offset->north_m = (float)x[1];
        offset->up_m = (float)x[2];
        offset->clock_m = (float)x[3];
        offset->rms_m = (float)rms;
        offset->dop = (float)dop;
        offset->satellites = (uint8_t)n;
        offset->source = POSITION_SOURCE_RESIDUALS;
        return POSITION_OFFSET_OK;
    }
}

void position_offset_between(int32_t given_latitude_e7, int32_t given_longitude_e7, int32_t given_height_mm,
                             int32_t fix_latitude_e7, int32_t fix_longitude_e7, int32_t fix_height_mm, position_offset_t *offset)
{
    // The radii of curvature north-south and east-west at the given latitude
    const double a = 6378137.0, e2 = 6.69437999014e-3;
    double latitude = given_latitude_e7 * 1e-7 * DEGREES;
    double s = sin(latitude), w = sqrt(1.0 - e2 * s * s);
    double height = given_height_mm / 1000.0;
    double meridian = a * (1.0 - e2) / (w * w * w) + height, normal = a / w + height;

    // The difference first, as integers, so nothing is lost; longitude across the date line the short way
    int64_t dlon = (int64_t)fix_longitude_e7 - given_longitude_e7;
    if (dlon > 1800000000LL) dlon -= 3600000000LL;
    if (dlon < -1800000000LL) dlon += 3600000000LL;

    memset(offset, 0, sizeof(*offset));
    offset->north_m = (float)(((int64_t)fix_latitude_e7 - given_latitude_e7) * 1e-7 * DEGREES * meridian);
    offset->east_m = (float)(dlon * 1e-7 * DEGREES * normal * cos(latitude));
    offset->up_m = (float)(((int64_t)fix_height_mm - given_height_mm) / 1000.0);
    offset->source = POSITION_SOURCE_STANDALONE;
}

// Rounded as a person would say it: to 10 m from 100 m
static double about(double meters)
{
    return meters >= 100 ? 10.0 * floor(meters / 10.0 + 0.5) : floor(meters + 0.5);
}

int position_offset_words(float east_m, float north_m, float up_m, const char *noun, char *out, size_t capacity)
{
    static const char *const DIRECTIONS[] = { "north", "north-east", "east", "south-east", "south", "south-west", "west", "north-west" };

    double horizontal = hypot(east_m, north_m), vertical = fabs(up_m);
    double largest = horizontal > vertical ? horizontal : vertical;
    if (largest < 5.0) return snprintf(out, capacity, "the %s looks right, to within a few meters", noun);

    // Only what matters next to the largest part, so 250 m too low is not muddied by a few meters sideways
    bool say_vertical = vertical >= 5.0 && vertical >= 0.25 * largest;
    bool say_horizontal = horizontal >= 5.0 && horizontal >= 0.25 * largest;

    char vertical_text[32] = "", horizontal_text[48] = "";
    if (say_vertical) {
        // The antenna above the position given means that position is too low
        snprintf(vertical_text, sizeof(vertical_text), "%.0f m too %s", about(vertical), up_m > 0 ? "low" : "high");
    }
    if (say_horizontal) {
        // Where the position given lies, seen from the antenna
        double bearing = atan2(-east_m, -north_m) / DEGREES;
        if (bearing < 0) bearing += 360.0;
        int direction = (int)floor((bearing + 22.5) / 45.0) % 8;
        snprintf(horizontal_text, sizeof(horizontal_text), "%.0f m %s of the antenna", about(horizontal), DIRECTIONS[direction]);
    }

    return snprintf(out, capacity, "the %s looks about %s%s%s", noun, vertical_text, say_vertical && say_horizontal ? " and " : "",
                    horizontal_text);
}

// --- Watching it over time ------------------------------------------------------------------------

void position_check_reset(position_check_t *check)
{
    memset(check, 0, sizeof(*check));
}

void position_check_add(position_check_t *check, position_offset_result_t result, const position_offset_t *offset, uint32_t now_ms)
{
    check->active = true;
    check->last_result = result;
    if (result != POSITION_OFFSET_OK) return;

    check->last = *offset;
    check->have_last = true;
    check->last_at_ms = now_ms;

    if (offset->source != check->samples_source) {
        check->sample_count = 0;
        check->next_sample = 0;
        check->samples_source = offset->source;
    }
    position_check_sample_t *sample = &check->samples[check->next_sample];
    sample->at_ms = now_ms;
    sample->east_m = offset->east_m;
    sample->north_m = offset->north_m;
    sample->up_m = offset->up_m;
    check->next_sample = (uint8_t)((check->next_sample + 1) % POSITION_CHECK_WINDOW);
    if (check->sample_count < POSITION_CHECK_WINDOW) check->sample_count++;

    // Raised once every estimate for a minute is over the line, and cleared the same way under a lower one, so an
    // offset near the line does not come and go
    float size = sqrtf(offset->east_m * offset->east_m + offset->north_m * offset->north_m + offset->up_m * offset->up_m);
    bool other_side = check->far ? size < POSITION_CHECK_CLEAR_M : size > POSITION_CHECK_FAR_M;
    if (!other_side) {
        check->crossing = false;
        return;
    }
    if (!check->crossing) {
        check->crossing = true;
        check->crossing_since_ms = now_ms;
    }
    if (now_ms - check->crossing_since_ms >= POSITION_CHECK_HOLD_MS) {
        check->far = !check->far;
        check->crossing = false;
    }
}

position_check_state_t position_check_state(const position_check_t *check, uint32_t now_ms)
{
    if (!check->active) return POSITION_CHECK_OFF;
    if (check->far) return POSITION_CHECK_FAR;
    if (check->have_last && now_ms - check->last_at_ms < POSITION_CHECK_RECENT_MS) return POSITION_CHECK_OK;
    if (check->last_result == POSITION_OFFSET_NO_RESIDUALS) return POSITION_CHECK_NO_RESIDUALS;
    return POSITION_CHECK_WAITING;
}

unsigned position_check_recent(const position_check_t *check, uint32_t now_ms, float *east_m, float *north_m, float *up_m)
{
    double east = 0, north = 0, up = 0;
    unsigned count = 0;
    for (unsigned i = 0; i < check->sample_count; i++) {
        const position_check_sample_t *s = &check->samples[i];
        if (now_ms - s->at_ms >= POSITION_CHECK_RECENT_MS) continue;
        east += s->east_m;
        north += s->north_m;
        up += s->up_m;
        count++;
    }
    if (count) {
        *east_m = (float)(east / count);
        *north_m = (float)(north / count);
        *up_m = (float)(up / count);
    }
    return count;
}
