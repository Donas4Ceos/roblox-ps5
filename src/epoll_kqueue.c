// epoll_kqueue.c — Linux's epoll for the games, on the console's kqueue (FreeBSD's own way to wait
// on many descriptors). A game's network code built on epoll (Epic Online Services' HTTP and
// websocket threads, .NET's sockets, libuv, libwebsockets, curl's multi interface) was told
// "ENOSYS": it connected and then never sent or read a byte - Among Us could not make its guest
// account or get the server's time (2026-11-27); Dragon Ball Legends the same (2026-10-29).
//
// An epoll descriptor is a kqueue. epoll_ctl keeps what was asked for each (epoll, fd) - the
// events and the caller's 64-bit data - and registers kqueue's read / write filters with that
// record as their user data; epoll_wait turns what kqueue reports back into epoll's events.

#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <string.h>
#include <sys/types.h>
#include <sys/event.h>
#include <sys/time.h>
#include <unistd.h>

#include "android_shim.h"

// Linux's (arm64: struct epoll_event is not packed there - events, 4 bytes of padding, data)
#define L_EPOLLIN 0x001u
#define L_EPOLLPRI 0x002u
#define L_EPOLLOUT 0x004u
#define L_EPOLLERR 0x008u
#define L_EPOLLHUP 0x010u
#define L_EPOLLRDHUP 0x2000u
#define L_EPOLLONESHOT (1u << 30)
#define L_EPOLLET (1u << 31)
#define L_EPOLL_CTL_ADD 1
#define L_EPOLL_CTL_DEL 2
#define L_EPOLL_CTL_MOD 3
typedef struct {
    uint32_t events, pad;
    uint64_t data;
} l_epoll_event;

typedef struct {
    int used, epfd, fd;
    uint32_t events;
    uint64_t data;
} ep_reg;
#define MAX_REGS 2048
static ep_reg regs[MAX_REGS];
static pthread_mutex_t reg_lock = PTHREAD_MUTEX_INITIALIZER;

static ep_reg *reg_find(int epfd, int fd) {
    for (int i = 0; i < MAX_REGS; i++)
        if (regs[i].used && regs[i].epfd == epfd && regs[i].fd == fd) return &regs[i];
    return NULL;
}
static ep_reg *reg_new(void) {
    for (int i = 0; i < MAX_REGS; i++)
        if (!regs[i].used) return &regs[i];
    return NULL;
}

int droid_epoll_create1(int flags) {
    (void)flags;
    int kq = kqueue();
    static int told;
    if (!told++) droid_log("libc: epoll on the console's kqueue (the first epoll descriptor: %d)", kq);
    if (kq >= 0) { // a descriptor number used before: what was kept for it is gone with it
        pthread_mutex_lock(&reg_lock);
        for (int i = 0; i < MAX_REGS; i++)
            if (regs[i].used && regs[i].epfd == kq) regs[i].used = 0;
        pthread_mutex_unlock(&reg_lock);
    }
    return kq;
}
int droid_epoll_create(int size) {
    (void)size;
    return droid_epoll_create1(0);
}

static int kq_change(int kq, int fd, int filter, int flags, void *udata) {
    struct kevent ch;
    EV_SET(&ch, (uintptr_t)fd, filter, flags, 0, 0, udata);
    return kevent(kq, &ch, 1, NULL, 0, NULL);
}

int droid_epoll_ctl(int epfd, int op, int fd, const l_epoll_event *ev) {
    pthread_mutex_lock(&reg_lock);
    ep_reg *r = reg_find(epfd, fd);
    if (op == L_EPOLL_CTL_DEL) {
        if (r) r->used = 0;
        pthread_mutex_unlock(&reg_lock);
        (void)kq_change(epfd, fd, EVFILT_READ, EV_DELETE, NULL); // (gone already when the fd was closed)
        (void)kq_change(epfd, fd, EVFILT_WRITE, EV_DELETE, NULL);
        if (!r) {
            errno = ENOENT;
            return -1;
        }
        return 0;
    }
    if (op != L_EPOLL_CTL_ADD && op != L_EPOLL_CTL_MOD) {
        pthread_mutex_unlock(&reg_lock);
        errno = EINVAL;
        return -1;
    }
    if (!ev) {
        pthread_mutex_unlock(&reg_lock);
        errno = EFAULT;
        return -1;
    }
    if (!r) { // (ADD; or MOD of one we never saw. An fd closed and opened again is added afresh:
        r = reg_new(); // its close took it out of the kqueue without telling us.)
        if (!r) {
            pthread_mutex_unlock(&reg_lock);
            errno = ENOSPC;
            return -1;
        }
        r->used = 1, r->epfd = epfd, r->fd = fd;
    }
    r->events = ev->events;
    r->data = ev->data;
    const uint32_t e = ev->events;
    pthread_mutex_unlock(&reg_lock);

    const int flags = EV_ADD | EV_ENABLE | ((e & L_EPOLLET) ? EV_CLEAR : 0) | ((e & L_EPOLLONESHOT) ? EV_ONESHOT : 0);
    const int want_write = (e & L_EPOLLOUT) != 0;
    const int want_read = (e & (L_EPOLLIN | L_EPOLLPRI | L_EPOLLRDHUP)) != 0 || !want_write; // (hang-ups come by the read side)
    int rc = 0, err = 0;
    if (want_read) {
        if (kq_change(epfd, fd, EVFILT_READ, flags, r) != 0) rc = -1, err = errno;
    } else {
        (void)kq_change(epfd, fd, EVFILT_READ, EV_DELETE, NULL);
    }
    if (want_write) {
        if (kq_change(epfd, fd, EVFILT_WRITE, flags, r) != 0) rc = -1, err = errno;
    } else {
        (void)kq_change(epfd, fd, EVFILT_WRITE, EV_DELETE, NULL);
    }
    {
        static int shown;
        if (shown < 24) shown++, droid_log("libc: epoll_ctl(%d, %s, fd %d, events %#x) -> %d", epfd, op == L_EPOLL_CTL_ADD ? "add" : "mod", fd, e, rc);
    }
    if (rc != 0) {
        static int told;
        if (told++ < 8) droid_log("libc: epoll_ctl(%d, op %d, fd %d, events %#x) failed, errno %d", epfd, op, fd, e, err);
        pthread_mutex_lock(&reg_lock);
        if (op == L_EPOLL_CTL_ADD) r->used = 0;
        pthread_mutex_unlock(&reg_lock);
        errno = err;
    }
    return rc;
}

int droid_epoll_wait(int epfd, l_epoll_event *out, int max, int timeout_ms) {
    if (max <= 0 || !out) {
        errno = EINVAL;
        return -1;
    }
    struct kevent kev[64];
    const int room = max < 64 ? max : 64;
    struct timespec ts, *tsp = NULL;
    if (timeout_ms >= 0) {
        ts.tv_sec = timeout_ms / 1000;
        ts.tv_nsec = (long)(timeout_ms % 1000) * 1000000L;
        tsp = &ts;
    }
    const int n = kevent(epfd, NULL, 0, kev, room, tsp);
    {
        static int shown;
        if (n != 0 && shown < 24) shown++, droid_log("libc: epoll_wait(%d, %d ms) -> %d%s", epfd, timeout_ms, n, n < 0 ? " (error)" : "");
    }
    if (n < 0) return -1; // (EINTR as Linux's)
    int count = 0;
    for (int i = 0; i < n; i++) {
        ep_reg *r = kev[i].udata;
        if (r < regs || r >= regs + MAX_REGS || !r->used || r->epfd != epfd) continue; // (taken out meanwhile)
        uint32_t e = 0;
        const int eof = (kev[i].flags & EV_EOF) != 0;
        if (kev[i].filter == EVFILT_READ) {
            if (r->events & L_EPOLLIN) e |= L_EPOLLIN; // (at the end too: the read of 0 says so)
            if (eof) {
                e |= r->events & L_EPOLLRDHUP;
                if (kev[i].data == 0) e |= L_EPOLLHUP; // nothing left to read: the other end is gone
                if (kev[i].fflags) e |= L_EPOLLERR;    // (a socket's pending error)
            }
        } else if (kev[i].filter == EVFILT_WRITE) {
            e |= L_EPOLLOUT;
            if (eof) e |= L_EPOLLHUP | (kev[i].fflags ? L_EPOLLERR : 0);
        }
        if (kev[i].flags & EV_ERROR) e |= L_EPOLLERR;
        if (!e) continue;
        int merged = 0;
        for (int k = 0; k < count && !merged; k++) // a descriptor's read and write: one epoll event
            if (out[k].data == r->data) out[k].events |= e, merged = 1;
        if (!merged) {
            out[count].events = e;
            out[count].pad = 0;
            out[count].data = r->data;
            count++;
        }
    }
    return count;
}

int droid_epoll_pwait(int epfd, l_epoll_event *out, int max, int timeout_ms, const void *sigmask) {
    (void)sigmask; // (the games' signals are their own: arm_cpu.cpp)
    return droid_epoll_wait(epfd, out, max, timeout_ms);
}
