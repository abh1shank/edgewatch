#include <string.h>

#include "edgewatch_core.h"

void edgewatch_profile_init(
    struct edgewatch_profile_stats *stats)
{
    memset(stats, 0, sizeof(*stats));

    stats->state = EDGEWATCH_DOOR_UNKNOWN;
}

static int edgewatch_event_valid(
    const struct edgewatch_event *event)
{
    if (event->abi_version != EDGEWATCH_ABI_VERSION)
        return 0;

    if (event->event_size != sizeof(*event))
        return 0;

    if (event->value > 1U)
        return 0;

    if (event->edge != EDGEWATCH_EDGE_RISING &&
        event->edge != EDGEWATCH_EDGE_FALLING)
        return 0;

    if (event->edge == EDGEWATCH_EDGE_RISING &&
        event->value != 1U)
        return 0;

    if (event->edge == EDGEWATCH_EDGE_FALLING &&
        event->value != 0U)
        return 0;

    return 1;
}

int edgewatch_process_event(
    struct edgewatch_profile_stats *stats,
    const struct edgewatch_profile_config *config,
    const struct edgewatch_event *event)
{
    uint64_t duration;

    stats->events_seen++;

    /*
     * First validate the kernel/userspace ABI record.
     */
    if (!edgewatch_event_valid(event)) {
        stats->events_rejected++;
        return -1;
    }

    /*
     * Detect missing or reordered events.
     */
    if (stats->have_sequence) {

        if (event->sequence <= stats->last_sequence) {
            stats->events_rejected++;
            return -1;
        }

        if (event->sequence > stats->last_sequence + 1U) {
            stats->sequence_gaps +=
                event->sequence -
                stats->last_sequence -
                1U;
        }
    }

    /*
     * Monotonic timestamps should never move backwards.
     */
    if (stats->have_timestamp &&
        event->timestamp_ns < stats->last_timestamp_ns) {
        stats->events_rejected++;
        return -1;
    }

    stats->last_sequence = event->sequence;
    stats->last_timestamp_ns = event->timestamp_ns;

    stats->have_sequence = 1;
    stats->have_timestamp = 1;

    /*
     * Simple minimum-inter-event debounce filter.
     */
    if (stats->have_accepted_timestamp &&
        config->debounce_ns != 0U &&
        event->timestamp_ns -
            stats->last_accepted_timestamp_ns <
            config->debounce_ns) {

        stats->bounce_events++;

        return 0;
    }

    stats->last_accepted_timestamp_ns =
        event->timestamp_ns;

    stats->have_accepted_timestamp = 1;

    stats->events_accepted++;

    /*
     * Initial state.
     *
     * We don't increment open_count here because we didn't
     * necessarily observe the actual opening transition.
     */
    if (stats->state == EDGEWATCH_DOOR_UNKNOWN) {

        if (event->value != 0U) {
            stats->state = EDGEWATCH_DOOR_OPEN;
            stats->opened_at_ns =
                event->timestamp_ns;
        } else {
            stats->state =
                EDGEWATCH_DOOR_CLOSED;
        }

        return 1;
    }

    /*
     * HIGH means door open for our reference profile.
     */
    if (event->value != 0U) {

        if (stats->state ==
            EDGEWATCH_DOOR_CLOSED) {

            stats->state =
                EDGEWATCH_DOOR_OPEN;

            stats->opened_at_ns =
                event->timestamp_ns;

            stats->open_count++;

            return 1;
        }

        /*
         * Already OPEN/HELD_OPEN and another HIGH arrived.
         */
        stats->duplicate_events++;

        return 0;
    }

    /*
     * LOW after OPEN/HELD_OPEN means the door closed.
     */
    if (stats->state == EDGEWATCH_DOOR_OPEN ||
        stats->state == EDGEWATCH_DOOR_HELD_OPEN) {

        if (event->timestamp_ns >=
            stats->opened_at_ns) {

            duration =
                event->timestamp_ns -
                stats->opened_at_ns;

            stats->total_open_ns += duration;

            if (duration >
                stats->longest_open_ns) {
                stats->longest_open_ns =
                    duration;
            }
        }

        stats->state =
            EDGEWATCH_DOOR_CLOSED;

        return 1;
    }

    /*
     * Already CLOSED and received another LOW.
     */
    stats->duplicate_events++;

    return 0;
}

int edgewatch_update_time(
    struct edgewatch_profile_stats *stats,
    const struct edgewatch_profile_config *config,
    uint64_t now_ns)
{
    if (stats->state != EDGEWATCH_DOOR_OPEN)
        return 0;

    if (config->held_open_ns == 0U)
        return 0;

    if (now_ns < stats->opened_at_ns)
        return 0;

    if (now_ns - stats->opened_at_ns <
        config->held_open_ns)
        return 0;

    stats->state =
        EDGEWATCH_DOOR_HELD_OPEN;

    return 1;
}

const char *edgewatch_door_state_name(
    enum edgewatch_door_state state)
{
    switch (state) {

    case EDGEWATCH_DOOR_UNKNOWN:
        return "UNKNOWN";

    case EDGEWATCH_DOOR_CLOSED:
        return "CLOSED";

    case EDGEWATCH_DOOR_OPEN:
        return "OPEN";

    case EDGEWATCH_DOOR_HELD_OPEN:
        return "HELD_OPEN";

    default:
        return "INVALID";
    }
}
