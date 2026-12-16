#include "eventloop.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <unistd.h>

#define SP_EV_BATCH 256

struct sp_ev_loop {
    int epfd;
    int wakefd;
    struct epoll_event events[SP_EV_BATCH];
};

struct sp_ev_loop *sp_ev_loop_new(void)
{
    struct sp_ev_loop *loop = calloc(1, sizeof(*loop));

    if (loop == NULL) {
        return NULL;
    }
    loop->epfd = epoll_create1(EPOLL_CLOEXEC);
    loop->wakefd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (loop->epfd < 0 || loop->wakefd < 0) {
        sp_ev_loop_free(loop);
        return NULL;
    }
    return loop;
}

void sp_ev_loop_free(struct sp_ev_loop *loop)
{
    if (loop == NULL) {
        return;
    }
    if (loop->wakefd >= 0) {
        close(loop->wakefd);
    }
    if (loop->epfd >= 0) {
        close(loop->epfd);
    }
    free(loop);
}

int sp_ev_add(struct sp_ev_loop *loop, int fd, uint32_t events, void *ptr)
{
    struct epoll_event ev;

    if (loop == NULL || fd < 0) {
        return -1;
    }
    memset(&ev, 0, sizeof(ev));
    ev.events = events;
    ev.data.ptr = ptr;
    return epoll_ctl(loop->epfd, EPOLL_CTL_ADD, fd, &ev);
}

int sp_ev_mod(struct sp_ev_loop *loop, int fd, uint32_t events, void *ptr)
{
    struct epoll_event ev;

    if (loop == NULL || fd < 0) {
        return -1;
    }
    memset(&ev, 0, sizeof(ev));
    ev.events = events;
    ev.data.ptr = ptr;
    return epoll_ctl(loop->epfd, EPOLL_CTL_MOD, fd, &ev);
}

void sp_ev_del(struct sp_ev_loop *loop, int fd)
{
    if (loop != NULL && fd >= 0) {
        (void)epoll_ctl(loop->epfd, EPOLL_CTL_DEL, fd, NULL);
    }
}

int sp_ev_wait(struct sp_ev_loop *loop, int timeout_ms)
{
    int n;

    if (loop == NULL) {
        return -1;
    }
    do {
        n = epoll_wait(loop->epfd, loop->events, SP_EV_BATCH, timeout_ms);
    } while (n < 0 && errno == EINTR);
    return n;
}

uint32_t sp_ev_events(const struct sp_ev_loop *loop, int idx)
{
    if (loop == NULL || idx < 0 || idx >= SP_EV_BATCH) {
        return 0;
    }
    return loop->events[idx].events;
}

void *sp_ev_ptr(const struct sp_ev_loop *loop, int idx)
{
    if (loop == NULL || idx < 0 || idx >= SP_EV_BATCH) {
        return NULL;
    }
    return loop->events[idx].data.ptr;
}

void sp_ev_wake(struct sp_ev_loop *loop)
{
    uint64_t one = 1;
    ssize_t rc;

    if (loop == NULL || loop->wakefd < 0) {
        return;
    }
    /* EAGAIN only means the counter is saturated: the loop is already awake
     * or will read it, so the wake is not lost. */
    rc = write(loop->wakefd, &one, sizeof(one));
    (void)rc;
}

void sp_ev_drain_wake(struct sp_ev_loop *loop)
{
    uint64_t v;

    if (loop == NULL || loop->wakefd < 0) {
        return;
    }
    while (read(loop->wakefd, &v, sizeof(v)) > 0) {
    }
}

int sp_ev_wake_fd(const struct sp_ev_loop *loop)
{
    return loop != NULL ? loop->wakefd : -1;
}
