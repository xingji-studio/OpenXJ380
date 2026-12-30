// SPDX-License-Identifier: Apache-2.0
#include "jitterentropy.h"

// The kernel serializes access to the startup tests and global timer calibration.
// Force continuous health checks even on systems without a FIPS mode switch.
int rng_collect_jitter(unsigned char *output, size_t bytes)
{
    const unsigned flags = JENT_DISABLE_INTERNAL_TIMER | JENT_FORCE_FIPS;
    const unsigned osr = 3;
    static int initialized;
    if (!initialized)
    {
        int error = jent_entropy_init_ex(osr, flags);
        if (error) return error;
        initialized = 1;
    }
    struct rand_data *collector = jent_entropy_collector_alloc(osr, flags);
    if (!collector) return -ENOMEM;
    ssize_t result = jent_read_entropy(collector, (char *)output, bytes);
    jent_entropy_collector_free(collector);
    return result == (ssize_t)bytes ? 0 : -EIO;
}
