// Commands from the Rider portal over MQTT, signed with a key the two share. The protocol is the portal's, in the
// aximetric repository at rider/docs/control-protocol.md ("Base stations"); this is the base's side of it, in portable
// C so the tests can run it on a PC against the protocol's shared vectors.
//
// The portal shows a key once, as a pairing code, and someone pastes it into the base's own page. Each command is an
// envelope, {"v":1,"kid":<key generation>,"body":"<the command as a JSON string>","sig":"..."}, where sig is
// base64url(HMAC-SHA256(key, topic + "\n" + body)). The base acts on one only when it is signed with the key it holds,
// is meant for this base, is within 3 s of the GPS module's time, and has not been seen before. Once paired, the base
// signs its answers the same way.
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define CONTROL_KEY_BYTES 32
#define CONTROL_FINGERPRINT_CHARS 16
#define CONTROL_SIGNATURE_CHARS 43          // base64url of 32 bytes, with no padding
#define CONTROL_NONCE_RANDOM_BYTES 16       // Of an answer's own nonce, which makes it 22 characters
#define CONTROL_MAX_MESSAGE 1024            // The MQTT client's incoming buffer: anything longer arrives in parts
#define CONTROL_MAX_SKEW_MS 3000
#define CONTROL_NONCE_TTL_MS 6000
#define CONTROL_NONCE_SLOTS 32              // The portal sends a base a few commands a minute at most
#define CONTROL_MAX_NONCE 64
#define CONTROL_MAX_TYPE 32                 // Kept for the log. A longer type is no command a base knows.
#define CONTROL_GENERATION_MAX 999999u      // Six digits, as the pairing code has room for

typedef struct {
    bool paired;
    uint32_t generation;
    uint8_t key[CONTROL_KEY_BYTES];
} control_key_t;

// Why a command was refused, in the protocol's order of checking
typedef enum {
    CONTROL_OK,
    CONTROL_TOO_LARGE,
    CONTROL_MALFORMED,
    CONTROL_VERSION,
    CONTROL_NOT_PAIRED,
    CONTROL_KEY_GENERATION,
    CONTROL_SIGNATURE,
    CONTROL_WRONG_DEVICE,
    CONTROL_UNSIGNED,           // A base takes no command unsigned
    CONTROL_CLOCK_UNSYNCED,     // No time from the GPS module in the last 10 minutes
    CONTROL_STALE,
    CONTROL_REPLAY,
} control_error_t;

// What an accepted command asks for
typedef enum {
    CONTROL_ACTION_UNKNOWN,     // Answered UNKNOWN_TYPE
    CONTROL_ACTION_RESTART,     // "restart": answer, then restart about a second later
    CONTROL_ACTION_BANDS_ON,    // "bands_on": turn the module's second band on, or answer BUSY
} control_action_t;

typedef struct {
    char nonce[CONTROL_MAX_NONCE + 1];
    uint32_t at_ms;
    bool used;
} control_nonce_t;

typedef struct {
    char mac[18];               // This base's id, as in its topics: aa-bb-cc-dd-ee-ff
    char topic[64];             // bases/<mac>/control, which every signature covers
    control_key_t key;
    control_nonce_t nonces[CONTROL_NONCE_SLOTS];
    char body[CONTROL_MAX_MESSAGE];     // The last command's body, as it came out of its envelope
} control_t;

// One message on the control topic, as control_open read it
typedef struct {
    control_error_t error;
    // Whether it gets an answer on responses: when it was accepted, and when it was refused for the time alone, which
    // only a message the portal signed gets to. Nothing a stranger sends is answered.
    bool answer;
    control_action_t action;
    char type[CONTROL_MAX_TYPE + 1];    // For the log, with anything unprintable as ?. Empty when not read.
    char nonce[CONTROL_MAX_NONCE + 1];  // The command's own, which the answer carries as re
    bool have_ts;
    int64_t ts;                         // The command's own time, in milliseconds since 1970
} control_command_t;

void control_init(control_t *control, const char *mac, const char *topic);

// A new key, or NULL or one not paired to forget it
void control_set_key(control_t *control, const control_key_t *key);

// SIGNATURE, STALE and so on, as the protocol spells them. Empty for CONTROL_OK.
const char *control_error_name(control_error_t error);

// Reads "rider-key:v1:<generation>:<the key, 43 characters of base64url>", with any spaces or line breaks around it.
// The generation is 1 to 999999. Returns false, and leaves out alone, for anything else.
bool control_parse_pairing_code(const char *text, control_key_t *out);

// The first 16 hex digits of SHA-256(key), which the portal shows too, so a person can see both hold the same key
void control_fingerprint(const uint8_t key[CONTROL_KEY_BYTES], char out[CONTROL_FINGERPRINT_CHARS + 1]);

// base64url(HMAC-SHA256(key, topic + "\n" + body)), with no padding. False only when out of memory.
bool control_sign(const uint8_t key[CONTROL_KEY_BYTES], const char *topic, const char *body, size_t body_length,
                  char out[CONTROL_SIGNATURE_CHARS + 1]);

// base64url with no padding. Returns the length written, or 0 if it does not fit with its terminator.
size_t control_base64url(const uint8_t *data, size_t length, char *out, size_t capacity);

// Checks one message from the control topic, in the protocol's order. have_utc and utc_ms are the GPS module's time now
// (gnss_clock.h), and now_ms the board's steady clock, which times the nonces. Fills command in, and returns its error.
control_error_t control_open(control_t *control, const char *payload, size_t length, bool have_utc, int64_t utc_ms,
                             uint32_t now_ms, control_command_t *command);

// The answer to a command control_open read, signed, for bases/<mac>/responses:
//   {"type":"responses","mac":...,"ts":...,"nonce":...,"re":<the command's nonce>,"ok":true|false,"error"?:...}
// ts is the GPS module's time; without one it is the command's own, which the portal signed moments ago, so a refusal
// for having no time still reaches it. random is CONTROL_NONCE_RANDOM_BYTES of new randomness, for the answer's nonce.
// Returns the length written, or -1 when there is no key or it does not fit.
int control_answer(const control_t *control, const char *topic, const control_command_t *command, bool ok, const char *error,
                   bool have_utc, int64_t utc_ms, const uint8_t *random, char *out, size_t capacity);

// The answer on responses to update_firmware on the cmd topic, signed the same way, with that command's id:
//   {"type":"responses","mac":...,"ts":...,"nonce":...,"id"?:...,"ok":true|false,"error"?:...}
// That command carries no time, so without the GPS module's ts is 0, which the portal refuses as STALE.
// Same return as control_answer.
int control_cmd_answer(const control_t *control, const char *topic, const char *id, bool ok, const char *error,
                       bool have_utc, int64_t utc_ms, const uint8_t *random, char *out, size_t capacity);
