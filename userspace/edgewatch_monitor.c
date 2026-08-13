#define _POSIX_C_SOURCE 200809L

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "edgewatch_core.h"

#define DEFAULT_DEVICE "/dev/edgewatch0"

#define NS_PER_MS 1000000ULL
#define NS_PER_S  1000000000ULL

#define READ_BATCH 32U

static uint64_t monotonic_ns(void)
{
    struct timespec ts;

    if (clock_gettime(
            CLOCK_MONOTONIC,
            &ts) != 0) {

        perror("clock_gettime");
        exit(EXIT_FAILURE);
    }

    return
        (uint64_t)ts.tv_sec * NS_PER_S +
        (uint64_t)ts.tv_nsec;
}

static unsigned long long parse_ull(
    const char *text,
    const char *name)
{
    char *end = NULL;
    unsigned long long value;

    errno = 0;

    value = strtoull(
        text,
        &end,
        10);

    if (errno != 0 ||
        end == text ||
        *end != '\0') {

        fprintf(
            stderr,
            "invalid %s: %s\n",
            name,
            text);

        exit(EXIT_FAILURE);
    }

    return value;
}

static void usage(const char *prog)
{
    fprintf(
        stderr,
        "usage: %s "
        "[--device PATH] "
        "[--count N] "
        "[--debounce-ms N] "
        "[--held-open-ms N]\n",
        prog);
}

static void print_summary(
    const struct edgewatch_profile_stats *stats)
{
    printf(
        "\nsummary:\n"
        "  state=%s\n"
        "  openings=%" PRIu64 "\n"
        "  accepted=%" PRIu64 "\n"
        "  rejected=%" PRIu64 "\n"
        "  bounce=%" PRIu64 "\n"
        "  sequence_gaps=%" PRIu64 "\n"
        "  longest_open_ms=%.3f\n",
        edgewatch_door_state_name(
            stats->state),
        stats->open_count,
        stats->events_accepted,
        stats->events_rejected,
        stats->bounce_events,
        stats->sequence_gaps,
        (double)stats->longest_open_ns /
            (double)NS_PER_MS);
}

int main(int argc, char **argv)
{
    const char *device =
        DEFAULT_DEVICE;

    unsigned long long event_limit = 0;
    unsigned long long seen = 0;

    struct edgewatch_profile_config config = {
        .debounce_ns =
            50ULL * NS_PER_MS,

        .held_open_ns =
            60ULL * NS_PER_S,
    };

    struct edgewatch_profile_stats stats;

    struct edgewatch_event
        events[READ_BATCH];

    struct pollfd pfd;

    int fd;
    int i;

    for (i = 1; i < argc; i++) {

        if (strcmp(
                argv[i],
                "--device") == 0 &&
            i + 1 < argc) {

            device = argv[++i];

        } else if (
            strcmp(
                argv[i],
                "--count") == 0 &&
            i + 1 < argc) {

            event_limit =
                parse_ull(
                    argv[++i],
                    "count");

        } else if (
            strcmp(
                argv[i],
                "--debounce-ms") == 0 &&
            i + 1 < argc) {

            config.debounce_ns =
                parse_ull(
                    argv[++i],
                    "debounce-ms") *
                NS_PER_MS;

        } else if (
            strcmp(
                argv[i],
                "--held-open-ms") == 0 &&
            i + 1 < argc) {

            config.held_open_ns =
                parse_ull(
                    argv[++i],
                    "held-open-ms") *
                NS_PER_MS;

        } else {

            usage(argv[0]);
            return EXIT_FAILURE;
        }
    }

    fd = open(
        device,
        O_RDONLY |
        O_NONBLOCK |
        O_CLOEXEC);

    if (fd < 0) {
        perror(device);
        return EXIT_FAILURE;
    }

    edgewatch_profile_init(&stats);

    pfd.fd = fd;
    pfd.events =
        POLLIN | POLLHUP;

    for (;;) {

        int poll_ret =
            poll(&pfd, 1, 250);

        if (poll_ret < 0) {

            if (errno == EINTR)
                continue;

            perror("poll");
            break;
        }

        /*
         * Nothing arrived for 250 ms.
         *
         * This lets the door become HELD_OPEN even though
         * no new GPIO transition occurs.
         */
        if (poll_ret == 0) {

            if (edgewatch_update_time(
                    &stats,
                    &config,
                    monotonic_ns())) {

                printf(
                    "state=%s "
                    "warning=door-held-open\n",
                    edgewatch_door_state_name(
                        stats.state));

                fflush(stdout);
            }

            continue;
        }

        if (pfd.revents &
            (POLLERR | POLLNVAL)) {

            fprintf(
                stderr,
                "device poll error: "
                "revents=0x%x\n",
                pfd.revents);

            break;
        }

        if (pfd.revents & POLLIN) {

            ssize_t bytes =
                read(
                    fd,
                    events,
                    sizeof(events));

            if (bytes < 0) {

                if (errno == EAGAIN ||
                    errno == EINTR)
                    continue;

                perror("read");
                break;
            }

            if (bytes == 0) {
                printf(
                    "device reached EOF\n");
                break;
            }

            if ((size_t)bytes %
                    sizeof(events[0]) != 0U) {

                fprintf(
                    stderr,
                    "protocol error: "
                    "read %zd bytes\n",
                    bytes);

                break;
            }

            size_t count =
                (size_t)bytes /
                sizeof(events[0]);

            for (size_t j = 0;
                 j < count;
                 j++) {

                enum edgewatch_door_state
                    before = stats.state;

                int rc =
                    edgewatch_process_event(
                        &stats,
                        &config,
                        &events[j]);

                printf(
                    "seq=%" PRIu64
                    " ts_ns=%" PRIu64
                    " edge=%s"
                    " value=%u"
                    " flags=0x%x",
                    (uint64_t)events[j].sequence,
                    (uint64_t)events[j].timestamp_ns,

                    events[j].edge ==
                        EDGEWATCH_EDGE_RISING
                        ? "RISING"
                        : "FALLING",

                    events[j].value,
                    events[j].flags);

                if (rc < 0) {

                    printf(
                        " result=REJECTED\n");

                } else if (rc == 0) {

                    printf(
                        " result=FILTERED"
                        " state=%s\n",
                        edgewatch_door_state_name(
                            stats.state));

                } else {

                    printf(
                        " result=ACCEPTED"
                        " state=%s",
                        edgewatch_door_state_name(
                            stats.state));

                    if ((before ==
                            EDGEWATCH_DOOR_OPEN ||
                         before ==
                            EDGEWATCH_DOOR_HELD_OPEN) &&
                        stats.state ==
                            EDGEWATCH_DOOR_CLOSED) {

                        uint64_t duration =
                            events[j].timestamp_ns -
                            stats.opened_at_ns;

                        printf(
                            " open_ms=%.3f",
                            (double)duration /
                            (double)NS_PER_MS);
                    }

                    printf("\n");
                }

                if ((events[j].flags &
                    EDGEWATCH_EVENT_FLAG_OVERFLOW)
                    != 0U) {

                    printf(
                        "warning: driver "
                        "reported FIFO overflow\n");
                }

                fflush(stdout);

                seen++;

                if (event_limit != 0U &&
                    seen >= event_limit)
                    goto done;
            }
        }

        if (pfd.revents & POLLHUP) {

            printf("device hangup\n");
            break;
        }
    }

done:

    print_summary(&stats);

    close(fd);

    return EXIT_SUCCESS;
}
