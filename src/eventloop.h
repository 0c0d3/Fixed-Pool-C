#ifndef SP_EVENTLOOP_H
#define SP_EVENTLOOP_H

#include <stdint.h>

/* Thin epoll wrapper: edge-triggered registration, an eventfd to wake the
 * loop from other threads, and a fixed event batch. The caller owns the file
 * descriptors and the watch pointers; this module only multiplexes them. */

struct sp_ev_loop;

struct sp_ev_loop *sp_ev_loop_new(void);
void sp_ev_loop_free(struct sp_ev_loop *loop);

int sp_ev_add(struct sp_ev_loop *loop, int fd, uint32_t events, void *ptr);
int sp_ev_mod(struct sp_ev_loop *loop, int fd, uint32_t events, void *ptr);
void sp_ev_del(struct sp_ev_loop *loop, int fd);

/* Wait up to timeout_ms. Returns the number of ready events (0 on timeout,
 * -1 on error). Ready entries are read with sp_ev_events()/sp_ev_ptr(). */
int sp_ev_wait(struct sp_ev_loop *loop, int timeout_ms);
uint32_t sp_ev_events(const struct sp_ev_loop *loop, int idx);
void *sp_ev_ptr(const struct sp_ev_loop *loop, int idx);

/* Wake a loop blocked in sp_ev_wait from another thread. */
void sp_ev_wake(struct sp_ev_loop *loop);
void sp_ev_drain_wake(struct sp_ev_loop *loop);
int sp_ev_wake_fd(const struct sp_ev_loop *loop);

#endif /* SP_EVENTLOOP_H */
