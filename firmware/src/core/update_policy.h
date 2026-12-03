// Whether to install a firmware image the update server offered. Kept apart from the download so it can be tested on a PC.
#pragma once

#include <stdbool.h>
#include <stdint.h>

typedef enum {
    UPDATE_INSTALL,
    UPDATE_SKIP_SAME_VERSION,
    UPDATE_REFUSE_WRONG_PROJECT,
    UPDATE_REFUSE_FAILED_BEFORE,
} update_decision_t;

// failed_version is the version this device already tried and rolled back from, or an empty string. pinned means
// someone asked for that one release by id, which is how to try a build again on purpose.
update_decision_t update_decide(const char *our_project, const char *our_version,
                                const char *new_project, const char *new_version,
                                const char *failed_version, bool pinned);

// How long after the last rover left before an update may install. A rover that lost its WiFi for a moment connects
// again, and should not find the base restarting.
#define UPDATE_ROVER_QUIET_S 120

// Whether an install has to wait for the rovers that take corrections straight from this base. A restart drops their
// corrections for as long as it takes, and a mower in the middle of a run stops for it. rover_seen: a rover has been
// connected since the board started. seconds_since_rover: how long ago one last was. pinned: someone asked for this
// one release by id, which is how to install with a rover connected.
bool update_waits_for_rover(bool rover_seen, uint32_t seconds_since_rover, bool pinned);
