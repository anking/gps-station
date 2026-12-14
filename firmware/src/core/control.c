#include "control.h"

#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "crypto.h"

#define VERSION 1
#define PAIRING_PREFIX "rider-key:v1:"
#define KEY_CHARS 43                // base64url of the 32-byte key
#define GENERATION_DIGITS 6
#define NONCE_MIN 16
#define JSON_MAX_DEPTH 16           // Deep enough for any command, and bounded, so a message cannot use up the stack
#define MAX_SAFE_INTEGER 9007199254740992.0

static const char BASE64URL[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";

// ------------------------------------------------------------------------------------------------
// Reading JSON
//
// Only as much as the envelope and a command's body need: a whole document checked as JSON, and the values of some of
// its top-level members. Strings are taken as JSON.parse takes them, escapes and all, since the signature is over the
// body exactly as the portal wrote it, and the portal's own JSON writer escapes quotes and anything not ASCII.
// ------------------------------------------------------------------------------------------------

// The raw text of a value, or start NULL when the member is not there
typedef struct {
    const char *start;
    const char *end;
} span_t;

static const char *skip_space(const char *p, const char *end)
{
    while (p < end && (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')) p++;
    return p;
}

static int hex_digit(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static uint32_t hex4(const char *p)
{
    return (uint32_t)(hex_digit(p[0]) << 12 | hex_digit(p[1]) << 8 | hex_digit(p[2]) << 4 | hex_digit(p[3]));
}

// Each of these returns where the value that starts at p ends, or NULL if it is not valid JSON
static const char *skip_string(const char *p, const char *end)
{
    if (p >= end || *p != '"') return NULL;
    for (p++; p < end; p++) {
        unsigned char c = (unsigned char)*p;
        if (c == '"') return p + 1;
        if (c < 0x20) return NULL;
        if (c != '\\') continue;
        if (++p >= end) return NULL;
        if (*p == 'u') {
            if (end - p < 5) return NULL;
            for (int i = 1; i <= 4; i++) {
                if (hex_digit(p[i]) < 0) return NULL;
            }
            p += 4;
        } else if (strchr("\"\\/bfnrt", *p) == NULL || *p == '\0') {
            return NULL;
        }
    }
    return NULL;
}

static const char *skip_digits(const char *p, const char *end)
{
    if (p >= end || !isdigit((unsigned char)*p)) return NULL;
    while (p < end && isdigit((unsigned char)*p)) p++;
    return p;
}

static const char *skip_number(const char *p, const char *end)
{
    if (p < end && *p == '-') p++;
    if (p < end && *p == '0') {
        p++;
    } else if ((p = skip_digits(p, end)) == NULL) {
        return NULL;
    }
    if (p < end && *p == '.' && (p = skip_digits(p + 1, end)) == NULL) return NULL;
    if (p < end && (*p == 'e' || *p == 'E')) {
        p++;
        if (p < end && (*p == '+' || *p == '-')) p++;
        if ((p = skip_digits(p, end)) == NULL) return NULL;
    }
    return p;
}

static const char *skip_word(const char *p, const char *end, const char *word)
{
    size_t length = strlen(word);
    return (size_t)(end - p) >= length && memcmp(p, word, length) == 0 ? p + length : NULL;
}

static const char *skip_value(const char *p, const char *end, int depth)
{
    if (p >= end) return NULL;

    switch (*p) {
    case '"':
        return skip_string(p, end);
    case 't':
        return skip_word(p, end, "true");
    case 'f':
        return skip_word(p, end, "false");
    case 'n':
        return skip_word(p, end, "null");
    case '{':
    case '[': {
        if (depth >= JSON_MAX_DEPTH) return NULL;
        bool object = *p == '{';
        char close = object ? '}' : ']';
        p = skip_space(p + 1, end);
        if (p < end && *p == close) return p + 1;
        for (;;) {
            if (object) {
                if ((p = skip_string(p, end)) == NULL) return NULL;
                p = skip_space(p, end);
                if (p >= end || *p != ':') return NULL;
                p = skip_space(p + 1, end);
            }
            if ((p = skip_value(p, end, depth + 1)) == NULL) return NULL;
            p = skip_space(p, end);
            if (p >= end) return NULL;
            if (*p == close) return p + 1;
            if (*p != ',') return NULL;
            p = skip_space(p + 1, end);
        }
    }
    default:
        return skip_number(p, end);
    }
}

static size_t put_utf8(uint32_t code, char *out)
{
    if (code < 0x80) {
        out[0] = (char)code;
        return 1;
    }
    if (code < 0x800) {
        out[0] = (char)(0xC0 | code >> 6);
        out[1] = (char)(0x80 | (code & 0x3F));
        return 2;
    }
    if (code < 0x10000) {
        out[0] = (char)(0xE0 | code >> 12);
        out[1] = (char)(0x80 | (code >> 6 & 0x3F));
        out[2] = (char)(0x80 | (code & 0x3F));
        return 3;
    }
    out[0] = (char)(0xF0 | code >> 18);
    out[1] = (char)(0x80 | (code >> 12 & 0x3F));
    out[2] = (char)(0x80 | (code >> 6 & 0x3F));
    out[3] = (char)(0x80 | (code & 0x3F));
    return 4;
}

static bool is_string(span_t value)
{
    return value.start != NULL && *value.start == '"';
}

// The text of a string value that skip_string accepted, without its quotes and with its escapes undone, in UTF-8. A lone
// half of a surrogate pair becomes U+FFFD, as Node writes it. Writes as much as fits in capacity, sets *length to that,
// and returns false if that was not all of it. Adds no terminator.
static bool decode_string(span_t value, char *out, size_t capacity, size_t *length)
{
    const char *p = value.start + 1;
    const char *end = value.end - 1;
    size_t n = 0;
    bool whole = true;

    while (p < end) {
        uint32_t code;
        if (*p != '\\') {
            code = (unsigned char)*p++;
            if (n >= capacity) {
                whole = false;
                break;
            }
            out[n++] = (char)code;   // A byte of the text's own UTF-8, as it came
            continue;
        }

        p++;
        char escape = *p++;
        switch (escape) {
        case 'b': code = '\b'; break;
        case 'f': code = '\f'; break;
        case 'n': code = '\n'; break;
        case 'r': code = '\r'; break;
        case 't': code = '\t'; break;
        case 'u':
            code = hex4(p);
            p += 4;
            if (code >= 0xD800 && code <= 0xDBFF && end - p >= 6 && p[0] == '\\' && p[1] == 'u') {
                uint32_t low = hex4(p + 2);
                if (low >= 0xDC00 && low <= 0xDFFF) {
                    code = 0x10000 + ((code - 0xD800) << 10) + (low - 0xDC00);
                    p += 6;
                }
            }
            if (code >= 0xD800 && code <= 0xDFFF) code = 0xFFFD;
            break;
        default:
            code = (unsigned char)escape;   // " \ /
            break;
        }

        char bytes[4];
        size_t count = put_utf8(code, bytes);
        if (n + count > capacity) {
            whole = false;
            break;
        }
        memcpy(out + n, bytes, count);
        n += count;
    }

    *length = n;
    return whole;
}

// A number value, or false if the value is not one
static bool read_number(span_t value, double *out)
{
    if (value.start == NULL || (*value.start != '-' && !isdigit((unsigned char)*value.start))) return false;

    char text[40];
    size_t length = (size_t)(value.end - value.start);
    if (length >= sizeof(text)) return false;
    memcpy(text, value.start, length);
    text[length] = '\0';
    *out = strtod(text, NULL);
    return true;
}

// Checks that text is one JSON object and nothing more, and finds the values of the members named. When a name comes
// twice the last one counts, as with JSON.parse. Names written with escapes count as the names they spell.
static bool read_object(const char *text, size_t length, const char *const names[], span_t values[], size_t count)
{
    const char *end = text + length;
    for (size_t i = 0; i < count; i++) values[i].start = values[i].end = NULL;

    const char *p = skip_space(text, end);
    if (p >= end || *p != '{') return false;
    p = skip_space(p + 1, end);
    if (p < end && *p == '}') return skip_space(p + 1, end) == end;

    for (;;) {
        span_t name = { p, skip_string(p, end) };
        if (name.end == NULL) return false;
        p = skip_space(name.end, end);
        if (p >= end || *p != ':') return false;

        span_t value;
        value.start = skip_space(p + 1, end);
        value.end = skip_value(value.start, end, 1);
        if (value.end == NULL) return false;

        char decoded[16];
        size_t decoded_length;
        if (decode_string(name, decoded, sizeof(decoded), &decoded_length)) {
            for (size_t i = 0; i < count; i++) {
                if (strlen(names[i]) == decoded_length && memcmp(names[i], decoded, decoded_length) == 0) values[i] = value;
            }
        }

        p = skip_space(value.end, end);
        if (p >= end) return false;
        if (*p == '}') return skip_space(p + 1, end) == end;
        if (*p != ',') return false;
        p = skip_space(p + 1, end);
    }
}

// Writes text as a JSON string, quotes and all. Returns its length, or -1 if it does not fit with its terminator.
static int write_string(const char *text, size_t length, char *out, size_t capacity)
{
    size_t n = 0;
    if (capacity < 3) return -1;
    out[n++] = '"';
    for (size_t i = 0; i < length; i++) {
        unsigned char c = (unsigned char)text[i];
        if (n + 7 >= capacity) return -1;
        if (c == '"' || c == '\\') {
            out[n++] = '\\';
            out[n++] = (char)c;
        } else if (c < 0x20) {
            n += (size_t)snprintf(out + n, capacity - n, "\\u%04x", c);
        } else {
            out[n++] = (char)c;
        }
    }
    if (n + 2 > capacity) return -1;
    out[n++] = '"';
    out[n] = '\0';
    return (int)n;
}

// ------------------------------------------------------------------------------------------------
// Keys and signatures
// ------------------------------------------------------------------------------------------------

size_t control_base64url(const uint8_t *data, size_t length, char *out, size_t capacity)
{
    size_t needed = (length * 8 + 5) / 6;
    if (needed + 1 > capacity) return 0;

    size_t n = 0;
    uint32_t bits = 0;
    int count = 0;
    for (size_t i = 0; i < length; i++) {
        bits = bits << 8 | data[i];
        count += 8;
        while (count >= 6) {
            count -= 6;
            out[n++] = BASE64URL[bits >> count & 0x3F];
        }
    }
    if (count > 0) out[n++] = BASE64URL[bits << (6 - count) & 0x3F];
    out[n] = '\0';
    return n;
}

static int base64url_digit(char c)
{
    const char *at = c ? strchr(BASE64URL, c) : NULL;
    return at ? (int)(at - BASE64URL) : -1;
}

// The 43 characters of a key. The last one carries two bits more than the key has, which are not looked at, as Node
// does not look at them either.
static bool decode_key(const char *text, uint8_t out[CONTROL_KEY_BYTES])
{
    uint32_t bits = 0;
    int count = 0;
    size_t n = 0;
    for (size_t i = 0; i < KEY_CHARS; i++) {
        int digit = base64url_digit(text[i]);
        if (digit < 0) return false;
        bits = bits << 6 | (uint32_t)digit;
        count += 6;
        if (count >= 8) {
            count -= 8;
            if (n < CONTROL_KEY_BYTES) out[n++] = (uint8_t)(bits >> count);
        }
    }
    return n == CONTROL_KEY_BYTES;
}

bool control_parse_pairing_code(const char *text, control_key_t *out)
{
    // A paste can bring spaces and a line break with it
    while (isspace((unsigned char)*text)) text++;
    size_t length = strlen(text);
    while (length > 0 && isspace((unsigned char)text[length - 1])) length--;

    size_t prefix = strlen(PAIRING_PREFIX);
    if (length < prefix || memcmp(text, PAIRING_PREFIX, prefix) != 0) return false;
    const char *p = text + prefix;
    const char *end = text + length;

    uint32_t generation = 0;
    int digits = 0;
    while (p < end && isdigit((unsigned char)*p)) {
        if (++digits > GENERATION_DIGITS) return false;
        generation = generation * 10 + (uint32_t)(*p++ - '0');
    }
    // Generations start at 1
    if (digits == 0 || generation == 0 || p >= end || *p++ != ':' || end - p != KEY_CHARS) return false;

    control_key_t key = { .paired = true, .generation = generation };
    if (!decode_key(p, key.key)) return false;
    *out = key;
    return true;
}

void control_fingerprint(const uint8_t key[CONTROL_KEY_BYTES], char out[CONTROL_FINGERPRINT_CHARS + 1])
{
    uint8_t digest[CRYPTO_SHA256_BYTES];
    out[0] = '\0';
    if (!crypto_sha256(key, CONTROL_KEY_BYTES, digest)) return;
    for (int i = 0; i < CONTROL_FINGERPRINT_CHARS / 2; i++) snprintf(out + 2 * i, 3, "%02x", digest[i]);
}

bool control_sign(const uint8_t key[CONTROL_KEY_BYTES], const char *topic, const char *body, size_t body_length,
                  char out[CONTROL_SIGNATURE_CHARS + 1])
{
    out[0] = '\0';

    char head[96];
    size_t topic_length = strlen(topic);
    if (topic_length + 1 > sizeof(head)) return false;
    memcpy(head, topic, topic_length);
    head[topic_length] = '\n';

    uint8_t digest[CRYPTO_SHA256_BYTES];
    if (!crypto_hmac_sha256(key, CONTROL_KEY_BYTES, head, topic_length + 1, body, body_length, digest)) return false;
    return control_base64url(digest, sizeof(digest), out, CONTROL_SIGNATURE_CHARS + 1) == CONTROL_SIGNATURE_CHARS;
}

// Takes as long whatever the difference, so the time it takes says nothing about how much of a signature was right
static bool same_signature(const char *expected, const char *received, size_t received_length)
{
    if (received_length != CONTROL_SIGNATURE_CHARS) return false;
    unsigned char difference = 0;
    for (size_t i = 0; i < CONTROL_SIGNATURE_CHARS; i++) difference |= (unsigned char)(expected[i] ^ received[i]);
    return difference == 0;
}

// ------------------------------------------------------------------------------------------------
// Checking a command
// ------------------------------------------------------------------------------------------------

void control_init(control_t *control, const char *mac, const char *topic)
{
    memset(control, 0, sizeof(*control));
    snprintf(control->mac, sizeof(control->mac), "%s", mac);
    snprintf(control->topic, sizeof(control->topic), "%s", topic);
}

void control_set_key(control_t *control, const control_key_t *key)
{
    if (key != NULL && key->paired) {
        control->key = *key;
    } else {
        memset(&control->key, 0, sizeof(control->key));
    }
}

const char *control_error_name(control_error_t error)
{
    static const char *const NAMES[] = {
        [CONTROL_OK] = "",
        [CONTROL_TOO_LARGE] = "TOO_LARGE",
        [CONTROL_MALFORMED] = "MALFORMED",
        [CONTROL_VERSION] = "VERSION",
        [CONTROL_NOT_PAIRED] = "NOT_PAIRED",
        [CONTROL_KEY_GENERATION] = "KEY_GENERATION",
        [CONTROL_SIGNATURE] = "SIGNATURE",
        [CONTROL_WRONG_DEVICE] = "WRONG_DEVICE",
        [CONTROL_UNSIGNED] = "UNSIGNED",
        [CONTROL_CLOCK_UNSYNCED] = "CLOCK_UNSYNCED",
        [CONTROL_STALE] = "STALE",
        [CONTROL_REPLAY] = "REPLAY",
    };
    return (unsigned)error < sizeof(NAMES) / sizeof(NAMES[0]) ? NAMES[error] : "";
}

static bool nonce_valid(const char *nonce, size_t length)
{
    if (length < NONCE_MIN || length > CONTROL_MAX_NONCE) return false;
    for (size_t i = 0; i < length; i++) {
        char c = nonce[i];
        if (!isalnum((unsigned char)c) && c != '-' && c != '_') return false;
    }
    return true;
}

// False when the nonce was seen in the last CONTROL_NONCE_TTL_MS. Otherwise remembers it, in a free place or, failing
// that, in place of the oldest.
static bool remember_nonce(control_t *control, const char *nonce, uint32_t now_ms)
{
    control_nonce_t *free_slot = NULL;
    control_nonce_t *oldest = NULL;
    uint32_t oldest_age = 0;

    for (size_t i = 0; i < CONTROL_NONCE_SLOTS; i++) {
        control_nonce_t *slot = &control->nonces[i];
        uint32_t age = now_ms - slot->at_ms;
        bool live = slot->used && age < CONTROL_NONCE_TTL_MS;
        if (live && strcmp(slot->nonce, nonce) == 0) return false;
        if (!live) {
            if (free_slot == NULL) free_slot = slot;
        } else if (oldest == NULL || age > oldest_age) {
            oldest = slot;
            oldest_age = age;
        }
    }

    control_nonce_t *slot = free_slot ? free_slot : oldest;
    snprintf(slot->nonce, sizeof(slot->nonce), "%s", nonce);
    slot->at_ms = now_ms;
    slot->used = true;
    return true;
}

static control_action_t action_of(const char *type, size_t length)
{
    if (length == 7 && memcmp(type, "restart", 7) == 0) return CONTROL_ACTION_RESTART;
    if (length == 8 && memcmp(type, "bands_on", 8) == 0) return CONTROL_ACTION_BANDS_ON;
    return CONTROL_ACTION_UNKNOWN;
}

static control_error_t check(control_t *control, const char *payload, size_t length, bool have_utc, int64_t utc_ms,
                             uint32_t now_ms, control_command_t *command)
{
    if (length > CONTROL_MAX_MESSAGE) return CONTROL_TOO_LARGE;

    // The envelope: JSON, with the body as a string, which is what the signature covers
    static const char *const ENVELOPE[] = { "v", "kid", "body", "sig" };
    span_t envelope[4];
    if (!read_object(payload, length, ENVELOPE, envelope, 4)) return CONTROL_MALFORMED;
    span_t version = envelope[0], kid = envelope[1], body = envelope[2], sig = envelope[3];

    size_t body_length;
    if (!is_string(body) || !decode_string(body, control->body, sizeof(control->body) - 1, &body_length)) return CONTROL_MALFORMED;
    control->body[body_length] = '\0';

    double number;
    if (!read_number(version, &number) || number != VERSION) return CONTROL_VERSION;

    // Signed: with the key this base holds, its generation, and over this topic. A message with a sig member at all is
    // taken as signed, whatever that member holds.
    bool is_signed = sig.start != NULL;
    if (is_signed) {
        if (!control->key.paired) return CONTROL_NOT_PAIRED;
        if (!read_number(kid, &number) || number != (double)control->key.generation) return CONTROL_KEY_GENERATION;

        char expected[CONTROL_SIGNATURE_CHARS + 1];
        char received[CONTROL_SIGNATURE_CHARS + 1];
        size_t received_length = 0;
        bool computed = control_sign(control->key.key, control->topic, control->body, body_length, expected);
        bool readable = is_string(sig) && decode_string(sig, received, sizeof(received) - 1, &received_length);
        if (!computed || !readable || !same_signature(expected, received, received_length)) return CONTROL_SIGNATURE;
    }

    // The body: an object with a type, for this base
    static const char *const BODY[] = { "type", "mac", "ts", "nonce" };
    span_t fields[4];
    if (!read_object(control->body, body_length, BODY, fields, 4) || !is_string(fields[0])) return CONTROL_MALFORMED;

    char type[CONTROL_MAX_TYPE];
    size_t type_length;
    bool whole_type = decode_string(fields[0], type, sizeof(type), &type_length);
    command->action = whole_type ? action_of(type, type_length) : CONTROL_ACTION_UNKNOWN;
    for (size_t i = 0; i < type_length; i++) {
        unsigned char c = (unsigned char)type[i];
        command->type[i] = c >= 0x20 && c < 0x7F ? (char)c : '?';
    }
    command->type[type_length] = '\0';

    char mac[sizeof(control->mac)];
    size_t mac_length;
    if (!is_string(fields[1]) || !decode_string(fields[1], mac, sizeof(mac) - 1, &mac_length)
        || mac_length != strlen(control->mac) || memcmp(mac, control->mac, mac_length) != 0) {
        return CONTROL_WRONG_DEVICE;
    }

    // A base has no command a stranger may send
    if (!is_signed) return CONTROL_UNSIGNED;

    // From here on it is the portal's own, and a refusal for its time is worth telling it about: one of the clocks is
    // wrong. That needs the nonce to answer to.
    size_t nonce_length = 0;
    bool good_nonce = is_string(fields[3]) && decode_string(fields[3], command->nonce, CONTROL_MAX_NONCE, &nonce_length)
                      && nonce_valid(command->nonce, nonce_length);
    command->nonce[good_nonce ? nonce_length : 0] = '\0';

    double ts;
    command->have_ts = read_number(fields[2], &ts) && fabs(ts) < MAX_SAFE_INTEGER;
    command->ts = command->have_ts ? (int64_t)ts : 0;

    if (!have_utc) {
        command->answer = good_nonce && command->have_ts;
        return CONTROL_CLOCK_UNSYNCED;
    }
    if (!command->have_ts || !(fabs((double)utc_ms - ts) <= CONTROL_MAX_SKEW_MS)) {
        command->answer = good_nonce;
        return CONTROL_STALE;
    }

    if (!good_nonce) return CONTROL_MALFORMED;
    if (!remember_nonce(control, command->nonce, now_ms)) return CONTROL_REPLAY;

    command->answer = true;
    return CONTROL_OK;
}

control_error_t control_open(control_t *control, const char *payload, size_t length, bool have_utc, int64_t utc_ms,
                             uint32_t now_ms, control_command_t *command)
{
    memset(command, 0, sizeof(*command));
    command->error = check(control, payload, length, have_utc, utc_ms, now_ms, command);
    return command->error;
}

// ------------------------------------------------------------------------------------------------
// Answers
// ------------------------------------------------------------------------------------------------

// {"v":1,"kid":N,"body":"<the body as a JSON string>","sig":"..."}, around the body
// {"type":"responses","mac":...,"ts":...,"nonce":...,<fields>}
static int seal(const control_t *control, const char *topic, const char *fields, int64_t ts, const uint8_t *random,
                char *out, size_t capacity)
{
    if (!control->key.paired) return -1;

    char nonce[32];
    control_base64url(random, CONTROL_NONCE_RANDOM_BYTES, nonce, sizeof(nonce));

    char body[512];
    int body_length = snprintf(body, sizeof(body), "{\"type\":\"responses\",\"mac\":\"%s\",\"ts\":%lld,\"nonce\":\"%s\",%s}",
                               control->mac, (long long)ts, nonce, fields);
    if (body_length < 0 || (size_t)body_length >= sizeof(body)) return -1;

    char sig[CONTROL_SIGNATURE_CHARS + 1];
    if (!control_sign(control->key.key, topic, body, (size_t)body_length, sig)) return -1;

    int head = snprintf(out, capacity, "{\"v\":%d,\"kid\":%lu,\"body\":", VERSION, (unsigned long)control->key.generation);
    if (head < 0 || (size_t)head >= capacity) return -1;
    int quoted = write_string(body, (size_t)body_length, out + head, capacity - (size_t)head);
    if (quoted < 0) return -1;
    size_t used = (size_t)head + (size_t)quoted;
    int tail = snprintf(out + used, capacity - used, ",\"sig\":\"%s\"}", sig);
    if (tail < 0 || (size_t)tail >= capacity - used) return -1;
    return (int)(used + (size_t)tail);
}

int control_answer(const control_t *control, const char *topic, const control_command_t *command, bool ok, const char *error,
                   bool have_utc, int64_t utc_ms, const uint8_t *random, char *out, size_t capacity)
{
    if (command->nonce[0] == '\0' || (!have_utc && !command->have_ts)) return -1;

    char fields[200];
    int length = ok || error == NULL
        ? snprintf(fields, sizeof(fields), "\"re\":\"%s\",\"ok\":%s", command->nonce, ok ? "true" : "false")
        : snprintf(fields, sizeof(fields), "\"re\":\"%s\",\"ok\":false,\"error\":\"%s\"", command->nonce, error);
    if (length < 0 || (size_t)length >= sizeof(fields)) return -1;

    return seal(control, topic, fields, have_utc ? utc_ms : command->ts, random, out, capacity);
}

int control_cmd_answer(const control_t *control, const char *topic, const char *id, bool ok, const char *error,
                       bool have_utc, int64_t utc_ms, const uint8_t *random, char *out, size_t capacity)
{
    char fields[400];
    size_t used = 0;

    if (id != NULL) {
        memcpy(fields, "\"id\":", 5);
        used = 5;
        int length = write_string(id, strlen(id), fields + used, sizeof(fields) - used);
        if (length < 0) return -1;
        used += (size_t)length;
        fields[used++] = ',';
    }

    int length = snprintf(fields + used, sizeof(fields) - used, "\"ok\":%s", ok ? "true" : "false");
    if (length < 0 || (size_t)length >= sizeof(fields) - used) return -1;
    used += (size_t)length;

    if (!ok && error != NULL) {
        const char *name = ",\"error\":";
        if (used + strlen(name) >= sizeof(fields)) return -1;
        memcpy(fields + used, name, strlen(name));
        used += strlen(name);
        length = write_string(error, strlen(error), fields + used, sizeof(fields) - used);
        if (length < 0) return -1;
    }

    return seal(control, topic, fields, have_utc ? utc_ms : 0, random, out, capacity);
}
