#pragma once

#include <stdint.h>
#ifdef XJ380_SECCOMP_HOST_TEST
#include <stddef.h>
#endif

// Linux classic-BPF seccomp ABI. Keep these layouts identical to the x86-64
// Linux UAPI structures so user programs can pass their native sock_fprog.
struct linux_sock_filter
{
    uint16_t code;
    uint8_t jt;
    uint8_t jf;
    uint32_t k;
};

struct linux_sock_fprog
{
    uint16_t len;
    const linux_sock_filter *filter;
};

struct linux_seccomp_data
{
    int32_t nr;
    uint32_t arch;
    uint64_t instruction_pointer;
    uint64_t args[6];
};

struct linux_seccomp_filter;

enum LinuxSeccompAction : uint32_t
{
    LINUX_SECCOMP_ALLOW = 0x7fff0000U,
    LINUX_SECCOMP_ERRNO = 0x00050000U,
    LINUX_SECCOMP_TRAP = 0x00030000U,
    LINUX_SECCOMP_KILL_THREAD = 0x00000000U,
    LINUX_SECCOMP_KILL_PROCESS = 0x80000000U,
};

struct LinuxSeccompDecision
{
    uint32_t action;
    uint16_t data;
};

int seccomp_validate_program(const linux_sock_filter *instructions, size_t count);
bool seccomp_action_available(uint32_t action);
linux_seccomp_filter *seccomp_filter_create(const linux_sock_filter *instructions, size_t count,
                                            linux_seccomp_filter *previous, int *error);
void seccomp_filter_ref(linux_seccomp_filter *filter);
void seccomp_filter_unref(linux_seccomp_filter *filter);
LinuxSeccompDecision seccomp_filter_evaluate(const linux_seccomp_filter *filter,
                                             const linux_seccomp_data *data);
LinuxSeccompDecision seccomp_chain_evaluate(const linux_seccomp_filter *filter,
                                             const linux_seccomp_data *data);

