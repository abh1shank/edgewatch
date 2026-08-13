#ifndef EDGEWATCH_UAPI_H
#define EDGEWATCH_UAPI_H

#include <stdint.h>

#define EDGEWATCH_ABI_VERSION 1u

enum edgewatch_edge {
    EDGEWATCH_EDGE_RISING = 1,
    EDGEWATCH_EDGE_FALLING = 2
};

enum edgewatch_event_flags {
    EDGEWATCH_EVENT_FLAG_NONE = 0,
    EDGEWATCH_EVENT_FLAG_OVERFLOW = 1u << 0,
    EDGEWATCH_EVENT_FLAG_SELFTEST = 1u << 1
};

struct edgewatch_event {
    uint16_t abi_version;
    uint16_t event_size;
    uint32_t flags;

    uint64_t sequence;
    uint64_t timestamp_ns;

    uint32_t edge;
    uint32_t value;
};

_Static_assert(sizeof(struct edgewatch_event) == 32,
               "edgewatch_event must remain 32 bytes");

#endif
