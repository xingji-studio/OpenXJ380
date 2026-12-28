#pragma once
// SPDX-License-Identifier: Apache-2.0

#include <errno.h>
#include <krlibc.h>
#include <stdint.h>

// A bounded view of an executable. The caller owns the memory or pinned file
// for the whole load. A failed read stays failed, including during ABI probes.
class ElfImageReader
{
public:
    using Read = int (*)(void *context, uint64_t offset, void *output, size_t length);

    ElfImageReader(const void *bytes, uint64_t size) : size(size), bytes((const uint8_t *)bytes) {}

    ElfImageReader(uint64_t size, Read callback, void *context)
        : size(size), callback(callback), context(context) {}

    bool read(uint64_t offset, void *output, size_t length)
    {
        if (error != 0) return false;
        if (offset > size || length > size - offset)
        {
            error = -ENOEXEC;
            return false;
        }
        if (length == 0) return true;
        if (output == nullptr || (bytes == nullptr && callback == nullptr))
        {
            error = -EINVAL;
            return false;
        }
        if (bytes != nullptr) memcpy(output, bytes + offset, length);
        else error = callback(context, offset, output, length);
        return error == 0;
    }

    const uint64_t size;
    int error = 0;

private:
    const uint8_t *bytes = nullptr;
    Read callback = nullptr;
    void *context = nullptr;
};
