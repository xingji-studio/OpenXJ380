#pragma once

#include <errno.h>
#include <stdint.h>
#include <syscall/native_launch_constraints.h>
#include <syscall/pxapi.h>

inline bool native_launch_denied_result(uint64_t number, int &error)
{
    switch (number)
    {
    case XAPI_RUN:
    case XAPI_RUN_ARGS:
    case XAPI_RUN_ENV:
    case XAPI_SPAWN_INHERITED:
    case XAPI_FILE_DIALOG:
    case XAPI_NOTIFY_SET_PROCOR:
        error = -EPERM;
        return true;
    case XAPI_SET_MSH_PROCOR:
        error = 0; // Native window callback registration returns a Boolean.
        return true;
    default:
        return false;
    }
}
