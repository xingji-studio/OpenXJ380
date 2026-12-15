#include "task/poll.h"
#include "proto.hpp"
#include <task/futex.h>
#include <task/scheduler.h>
#include <dlinker.h>
#include <errno.h>

static uint32_t readiness_generation;
static constexpr uint32_t kPipeReadiness = 1U;
static constexpr uint32_t kOtherReadiness = 2U;

uint32_t poll_readiness_snapshot()
{
    return __atomic_load_n(&readiness_generation, __ATOMIC_ACQUIRE);
}

void poll_notify_readiness()
{
    futex_notify_kernel(&readiness_generation);
}
EXPORT_SYMBOL(poll_notify_readiness);

void poll_notify_pipe_readiness()
{
    // A pipe request can hand work to a remote reader sleeping in poll/epoll.
    // Keep socket-only and other unrelated sleepers off their CPU run queues.
    futex_notify_kernel_masked(&readiness_generation, kPipeReadiness, true);
}

void poll_wait_readiness(uint32_t observed, uint64_t deadline, bool notifying, bool watch_pipes)
{
    if (notifying && scheduler_is_enabled())
    {
        int result = futex_wait_kernel_masked(&readiness_generation, observed, deadline,
                                              watch_pipes ? ~0U : kOtherReadiness);
        // EAGAIN is a normal raced notification. On Linux EWOULDBLOCK has
        // that same value, so test scheduling availability before the call.
        if (result != -ENOMEM) return;
    }
    // Recheck the original absolute deadline after any descheduling/allocation.
    // Unknown providers preserve bounded polling without extending that limit.
    uint64_t now = bootNanoTime();
    if (deadline != ~0ULL && now >= deadline) return;
    uint64_t remaining = deadline == ~0ULL ? 1000000ULL : deadline - now;
    scheduler_sleep_ns(remaining < 1000000ULL ? remaining : 1000000ULL);
}

uint32_t epoll_to_poll_comp(uint32_t epoll_events) {
    uint32_t poll_events = 0;

    if (epoll_events & EPOLLIN) { poll_events |= POLLIN; }
    if (epoll_events & EPOLLOUT) { poll_events |= POLLOUT; }
    if (epoll_events & EPOLLPRI) { poll_events |= POLLPRI; }
    if (epoll_events & EPOLLERR) { poll_events |= POLLERR; }
    if (epoll_events & EPOLLHUP) { poll_events |= POLLHUP; }

    return poll_events;
}

uint32_t poll_to_epoll_comp(uint32_t poll_events) {
    uint32_t epoll_events = 0;

    if (poll_events & POLLIN) { epoll_events |= EPOLLIN; }
    if (poll_events & POLLOUT) { epoll_events |= EPOLLOUT; }
    if (poll_events & POLLPRI) { epoll_events |= EPOLLPRI; }
    if (poll_events & POLLERR) { epoll_events |= EPOLLERR; }
    if (poll_events & POLLHUP) { epoll_events |= EPOLLHUP; }

    return epoll_events;
}

struct pollfd *select_add(struct pollfd **comp, size_t *compIndex, size_t *complength, int fd,
                          int events) {
    if ((*compIndex + 1) * sizeof(struct pollfd) >= *complength) {
        *complength *= 2;
        *comp        = (struct pollfd*)realloc(*comp, *complength);
    }

    (*comp)[*compIndex].fd      = fd;
    (*comp)[*compIndex].events  = events;
    (*comp)[*compIndex].revents = 0;

    return &(*comp)[(*compIndex)++];
}

bool select_bitmap(const uint8_t *map, int index) {
    int div = index / 8;
    int mod = index % 8;
    return map[div] & (1 << mod);
}

void select_bitmap_set(uint8_t *map, int index) {
    int div   = index / 8;
    int mod   = index % 8;
    map[div] |= 1 << mod;
}
