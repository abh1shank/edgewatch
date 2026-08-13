#define _POSIX_C_SOURCE 200809L

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

#include "edgewatch_uapi.h"

#define DEFAULT_DEVICE "/dev/edgewatch0"

static void usage(const char *prog)
{
    fprintf(
        stderr,
        "usage:\n"
        "  %s stats\n"
        "  %s clear\n"
        "  %s selftest 0|1\n"
        "  %s pulse [count] [delay_ms]\n",
        prog,
        prog,
        prog,
        prog);
}

static unsigned long parse_ul(
    const char *text,
    const char *name)
{
    char *end = NULL;
    unsigned long value;

    errno = 0;

    value = strtoul(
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

static int set_selftest(
    int fd,
    __u32 value)
{
    if (ioctl(
            fd,
            EDGEWATCH_IOC_SET_SELFTEST,
            &value) < 0) {

        perror(
            "EDGEWATCH_IOC_SET_SELFTEST");

        return -1;
    }

    return 0;
}

static void sleep_ms(
    unsigned long delay_ms)
{
    struct timespec req = {
        .tv_sec =
            (time_t)(delay_ms / 1000UL),

        .tv_nsec =
            (long)(
                (delay_ms % 1000UL) *
                1000000UL),
    };

    while (nanosleep(
            &req,
            &req) != 0) {

        if (errno != EINTR) {
            perror("nanosleep");
            exit(EXIT_FAILURE);
        }
    }
}

int main(int argc, char **argv)
{
    int fd;

    if (argc < 2) {
        usage(argv[0]);
        return EXIT_FAILURE;
    }

    fd = open(
        DEFAULT_DEVICE,
        O_RDWR | O_CLOEXEC);

    if (fd < 0) {
        perror(DEFAULT_DEVICE);
        return EXIT_FAILURE;
    }

    /*
     * edgewatch_ctl stats
     */
    if (strcmp(argv[1], "stats") == 0 &&
        argc == 2) {

        struct edgewatch_ioc_stats stats;

        memset(
            &stats,
            0,
            sizeof(stats));

        if (ioctl(
                fd,
                EDGEWATCH_IOC_GET_STATS,
                &stats) < 0) {

            perror(
                "EDGEWATCH_IOC_GET_STATS");

            close(fd);
            return EXIT_FAILURE;
        }

        printf(
            "abi_version=%u\n",
            stats.abi_version);

        printf(
            "struct_size=%u\n",
            stats.struct_size);

        printf(
            "fifo_depth=%u\n",
            stats.fifo_depth);

        printf(
            "fifo_fill=%u\n",
            stats.fifo_fill);

        printf(
            "events_queued=%" PRIu64 "\n",
            (uint64_t)stats.events_queued);

        printf(
            "events_dropped=%" PRIu64 "\n",
            (uint64_t)stats.events_dropped);

        printf(
            "gpio_read_errors=%" PRIu64 "\n",
            (uint64_t)stats.gpio_read_errors);

        printf(
            "last_sequence=%" PRIu64 "\n",
            (uint64_t)stats.last_sequence);

        printf(
            "fifo_high_watermark=%" PRIu64 "\n",
            (uint64_t)
                stats.fifo_high_watermark);

    /*
     * edgewatch_ctl clear
     */
    } else if (
        strcmp(argv[1], "clear") == 0 &&
        argc == 2) {

        if (ioctl(
                fd,
                EDGEWATCH_IOC_CLEAR_STATS) < 0) {

            perror(
                "EDGEWATCH_IOC_CLEAR_STATS");

            close(fd);
            return EXIT_FAILURE;
        }

        puts("statistics cleared");

    /*
     * edgewatch_ctl selftest 1
     */
    } else if (
        strcmp(argv[1], "selftest") == 0 &&
        argc == 3) {

        unsigned long parsed =
            parse_ul(
                argv[2],
                "selftest value");

        if (parsed > 1UL) {

            fprintf(
                stderr,
                "selftest must be 0 or 1\n");

            close(fd);
            return EXIT_FAILURE;
        }

        if (set_selftest(
                fd,
                (__u32)parsed) != 0) {

            close(fd);
            return EXIT_FAILURE;
        }

    /*
     * edgewatch_ctl pulse 10 100
     */
    } else if (
        strcmp(argv[1], "pulse") == 0) {

        unsigned long count = 1;
        unsigned long delay_ms = 100;

        if (argc >= 3)
            count =
                parse_ul(
                    argv[2],
                    "pulse count");

        if (argc >= 4)
            delay_ms =
                parse_ul(
                    argv[3],
                    "delay_ms");

        if (argc > 4 ||
            count == 0UL) {

            usage(argv[0]);

            close(fd);
            return EXIT_FAILURE;
        }

        /*
         * Establish a known initial LOW state.
         */
        if (set_selftest(fd, 0U) != 0) {
            close(fd);
            return EXIT_FAILURE;
        }

        sleep_ms(delay_ms);

        for (unsigned long i = 0;
             i < count;
             i++) {

            if (set_selftest(
                    fd,
                    1U) != 0)
                goto pulse_fail;

            sleep_ms(delay_ms);

            if (set_selftest(
                    fd,
                    0U) != 0)
                goto pulse_fail;

            sleep_ms(delay_ms);
        }

        printf(
            "generated %lu pulse(s), "
            "%lu ms half-period\n",
            count,
            delay_ms);

    } else {

        usage(argv[0]);

        close(fd);
        return EXIT_FAILURE;
    }

    close(fd);

    return EXIT_SUCCESS;

pulse_fail:

    (void)set_selftest(fd, 0U);

    close(fd);

    return EXIT_FAILURE;
}
