// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "linux_credentials.h"

enum class LinuxIdMapFileKind
{
    UidMap,
    GidMap,
    Setgroups
};

struct LinuxIdMapFile;

// Internal open description. The VFS caller must derive target from the
// opened task and opener/writer from the calling TCB. An open description
// retains its opening credential and therefore its exact target namespace.
int linux_id_map_file_open(LinuxUserNamespace *target, LinuxIdMapFileKind kind, LinuxCredential *opener,
                           LinuxIdMapFile *&file);
// Input is a single complete kernel buffer. The caller retains the file and
// writer for the whole call and serializes the open description's position.
int linux_id_map_file_write(const LinuxIdMapFile *file, const LinuxCredential *writer, uint64_t offset,
                            const char *bytes, size_t count);
void linux_id_map_file_close(LinuxIdMapFile *file);
