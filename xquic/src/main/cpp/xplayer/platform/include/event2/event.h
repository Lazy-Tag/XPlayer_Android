#ifndef XPLAYER_LIBEV_EVENT2_COMPAT_H
#define XPLAYER_LIBEV_EVENT2_COMPAT_H

/*
 * The player only needs libevent's core event API.  The Android project
 * already builds libev's event.c compatibility implementation; these four
 * helpers are the small portion present in libevent2 but absent from the
 * bundled compatibility header.
 */
#include <event.h>

#include <stdlib.h>

static inline struct event *
event_new(struct event_base *base, int fd, short events,
          event_callback_fn callback, void *arg)
{
    struct event *ev = (struct event *)calloc(1, sizeof(*ev));
    if (!ev) {
        return NULL;
    }

    event_set(ev, fd, events, callback, arg);
    if (event_base_set(base, ev) != 0) {
        free(ev);
        return NULL;
    }
    return ev;
}

static inline void
event_free(struct event *ev)
{
    if (!ev) {
        return;
    }
    if (event_initialized(ev)) {
        (void)event_del(ev);
    }
    free(ev);
}

static inline struct event *
xplayer_evtimer_new(struct event_base *base, event_callback_fn callback,
                    void *arg)
{
    return event_new(base, -1, 0, callback, arg);
}

#ifndef evtimer_new
#define evtimer_new(base, callback, arg) \
    xplayer_evtimer_new((base), (callback), (arg))
#endif

static inline int
event_base_loopbreak(struct event_base *base)
{
    return event_base_loopexit(base, NULL);
}

#endif /* XPLAYER_LIBEV_EVENT2_COMPAT_H */
