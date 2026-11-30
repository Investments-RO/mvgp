#ifndef MGEN_ENGINE_H
#define MGEN_ENGINE_H

#include <string.h>

enum { MGEN_ENGINE_COUNT = 5, MVGP_ENGINE_SLOT = 4, MVGP_WIRE_ENGINE = 6 };

static inline int mgen_engine_slot(const char *name)
{
    if (!name) return -1;
    if (!strcmp(name, "mvgp")) return MVGP_ENGINE_SLOT;
    if (strlen(name) == 5 && !memcmp(name, "mgen", 4) && name[4] >= '1' && name[4] <= '4')
        return name[4] - '1';
    return -1;
}

static inline unsigned mgen_engine_wire(unsigned slot)
{
    return slot == MVGP_ENGINE_SLOT ? MVGP_WIRE_ENGINE : slot + 1;
}

static inline unsigned char mgen_engine_reference(const char *name)
{
    return (unsigned char)('0' + mgen_engine_wire((unsigned)mgen_engine_slot(name)));
}

#endif
