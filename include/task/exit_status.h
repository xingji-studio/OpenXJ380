// SPDX-License-Identifier: Apache-2.0
#pragma once

// Private kernel representation, never a userspace exit-code encoding. Linux
// exit/exit_group mask user values to eight bits before requesting termination.
// Keep the termination reason in the same publication as its code.
inline bool process_exit_is_signal(int code)
{
    return code > 0x10000 && code <= 0x10040;
}

inline int process_signal_exit(int signal)
{
    return 0x10000 | signal;
}

inline int process_linux_wait_status(int code)
{
    return process_exit_is_signal(code) ? code & 0x7f : (code & 0xff) << 8;
}

inline int process_native_exit_code(int code)
{
    return process_exit_is_signal(code) ? 128 + (code & 0x7f) : code;
}
