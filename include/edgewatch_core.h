#ifndef EDGEWATCH_CORE_H
#define EDGEWATCH_CORE_H

#include <stdint.h>

#include "edgewatch_uapi.h"

enum edgewatch_door_state {
    EDGEWATCH_DOOR_UNKNOWN = 0,
    EDGEWATCH_DOOR_CLOSED,
    EDGEWATCH_DOOR_OPEN,
    EDGEWATCH_DOOR_HELD_OPEN,
};

struct edgewatch_profile_config {
    uint64_t debounce_ns;
    uint64_t held_open_ns;
};

struct edgewatch_profile_stats {
    enum edgewatch_door_state state;

    uint64_t events_seen;
    uint64_t events_accepted;
    uint64_t events_rejected;

    uint64_t bounce_events;
    uint64_t duplicate_events;
    uint64_t sequence_gaps;

    uint64_t open_count;
    uint64_t total_open_ns;
    uint64_t longest_open_ns;

    uint64_t last_sequence;
    uint64_t last_timestamp_ns;

    uint64_t last_accepted_timestamp_ns;
    uint64_t opened_at_ns;

    int have_sequence;
    int have_timestamp;
    int have_accepted_timestamp;
};

void edgewatch_profile_init(
    struct edgewatch_profile_stats *stats);

int edgewatch_process_event(
    struct edgewatch_profile_stats *stats,
    const struct edgewatch_profile_config *config,
    const struct edgewatch_event *event);

int edgewatch_update_time(
    struct edgewatch_profile_stats *stats,
    const struct edgewatch_profile_config *config,
    uint64_t now_ns);

const char *edgewatch_door_state_name(
    enum edgewatch_door_state state);

#endif
