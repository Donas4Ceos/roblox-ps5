// net_shim.c — sockets for the games' ARM code: Android's (Linux numbers and layouts)
// on the host's. The PS5's are FreeBSD's: address families, sockaddr (a length byte
// first), socket options, message flags, poll bits, msghdr and getaddrinfo's list all
// differ, so each call converts on the way in and out. The PC test runner's host is
// Linux: the same numbers (the same code converts nothing), only getaddrinfo's list
// differs (glibc's field order). DNS on the PS5: libc's getaddrinfo, else the console's
// own resolver (sceNetResolver). No SIGPIPE: a closed connection is an error, not a kill.

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/stat.h>
#include <stddef.h>
#include <unistd.h>

#include "android_shim.h"
#include "game_settings.h"

// ---- Linux's numbers (what the game's code uses) ---------------------------------------
#define L_AF_UNSPEC 0
#define L_AF_UNIX 1
#define L_AF_INET 2
#define L_AF_INET6 10
#define L_SOCK_NONBLOCK 0x800
#define L_SOCK_CLOEXEC 0x80000

static int host_family(int f) {
    switch (f) {
    case L_AF_UNSPEC: return AF_UNSPEC;
    case L_AF_UNIX: return AF_UNIX;
    case L_AF_INET: return AF_INET;
    case L_AF_INET6: return AF_INET6;
    }
    return -1;
}

static int linux_family(int f) {
    if (f == AF_INET) return L_AF_INET;
    if (f == AF_INET6) return L_AF_INET6;
    if (f == AF_UNIX) return L_AF_UNIX;
    return L_AF_UNSPEC;
}

// A Linux abstract UNIX socket name (sun_path starting with a 0 byte: Android's LocalSocket and
// LocalServerSocket default to them; the console has none) -> a socket file in the game's folder,
// s/<name>, the same for whoever binds and whoever connects. 0 when it fits.
int droid_abstract_socket_path(const char *name, size_t len, char *out, size_t room) {
    char clean[96];
    size_t k = 0;
    for (size_t i = 0; i < len && k + 1 < sizeof(clean); i++) {
        const char c = name[i];
        clean[k++] = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' || c == '-' ? c : '_';
    }
    clean[k] = 0;
    char dir[300];
    game_path(dir, sizeof(dir), "s");
    mkdir(dir, 0777);
    const int n = snprintf(out, room, "%s/%s", dir, clean);
    return n > 0 && (size_t)n < room && (size_t)n < sizeof(((struct sockaddr_un *)0)->sun_path) ? 0 : -1;
}

// ---- local UNIX servers answered here -------------------------------------------------------
// The console takes no UNIX socket of an app (bind: errno 45, EOPNOTSUPP), so a local server a
// game's Java side runs on Android (Unreal's GameActivity: "ue.earlyconfigrules") is answered by
// us: a connect to one of these abstract names succeeds, and the fd reads its bytes, then the end.
#define SERVED_NAMES 8
#define SERVED_FDS 4096
static struct { char name[64]; size_t name_len; unsigned char *data; size_t len; } served_names[SERVED_NAMES];
static int n_served_names;
typedef struct { unsigned char *data; size_t len, pos; } served_stream;
static served_stream *served[SERVED_FDS];
static pthread_mutex_t served_lock = PTHREAD_MUTEX_INITIALIZER;

void droid_serve_unix(const char *name, const void *data, size_t len) {
    pthread_mutex_lock(&served_lock);
    if (n_served_names < SERVED_NAMES && strlen(name) < sizeof(served_names[0].name)) {
        snprintf(served_names[n_served_names].name, sizeof(served_names[0].name), "%s", name);
        served_names[n_served_names].name_len = strlen(name);
        served_names[n_served_names].data = len ? malloc(len) : NULL;
        if (served_names[n_served_names].data) memcpy(served_names[n_served_names].data, data, len);
        served_names[n_served_names].len = served_names[n_served_names].data ? len : 0;
        n_served_names++;
    }
    pthread_mutex_unlock(&served_lock);
}
int droid_served_owns(int fd) { return fd >= 0 && fd < SERVED_FDS && __atomic_load_n(&served[fd], __ATOMIC_ACQUIRE) != NULL; }
// Does one of our served descriptors have bytes waiting right now? (poll only skips its wait when
// the answer is yes; before, any served fd in the set zeroed the timeout and the caller spun)
int droid_served_readable(int fd) {
    if (!droid_served_owns(fd)) return 0;
    pthread_mutex_lock(&served_lock);
    served_stream *s = fd >= 0 && fd < SERVED_FDS ? served[fd] : NULL;
    const int has = s && s->pos < s->len; // bytes still to read
    pthread_mutex_unlock(&served_lock);
    return has;
}
ssize_t droid_served_read(int fd, void *buf, size_t n) {
    pthread_mutex_lock(&served_lock);
    served_stream *s = fd >= 0 && fd < SERVED_FDS ? served[fd] : NULL;
    size_t k = 0;
    if (s) {
        k = s->len - s->pos < n ? s->len - s->pos : n;
        if (k) memcpy(buf, s->data + s->pos, k);
        s->pos += k;
    }
    pthread_mutex_unlock(&served_lock);
    return (ssize_t)k; // (0: the end, as the server closed it)
}
void droid_served_close(int fd) {
    pthread_mutex_lock(&served_lock);
    served_stream *s = fd >= 0 && fd < SERVED_FDS ? served[fd] : NULL;
    if (s) {
        served[fd] = NULL;
        free(s->data);
        free(s);
    }
    pthread_mutex_unlock(&served_lock);
}
// a connect to an abstract name we serve: 1 (the fd now reads its bytes)
static int served_connect(int fd, const void *la, socklen_t llen) {
    if (fd < 0 || fd >= SERVED_FDS || !la || llen < 4) return 0;
    uint16_t fam;
    memcpy(&fam, la, 2);
    const char *name = (const char *)la + 3;
    size_t nl = llen - 3;
    while (nl && name[nl - 1] == 0) nl--;
    if (fam != L_AF_UNIX || ((const char *)la)[2] != 0) return 0;
    int found = 0;
    pthread_mutex_lock(&served_lock);
    for (int i = 0; i < n_served_names && !found; i++) {
        if (served_names[i].name_len != nl || memcmp(served_names[i].name, name, nl)) continue;
        served_stream *s = calloc(1, sizeof(*s));
        if (!s) break;
        s->len = served_names[i].len;
        s->data = s->len ? malloc(s->len) : NULL;
        if (s->data) memcpy(s->data, served_names[i].data, s->len);
        else s->len = 0;
        free(served[fd]);
        served[fd] = s;
        found = 1;
    }
    pthread_mutex_unlock(&served_lock);
    if (found) {
        static int told;
        if (told++ < 5) droid_log("net: @%.*s answered here (no UNIX sockets on the console): connected", (int)nl, name);
    }
    return found;
}

// A Linux sockaddr (a 16-bit family first) -> the host's (FreeBSD: length byte, family byte)
static int to_host_addr(const void *la, socklen_t llen, struct sockaddr_storage *h, socklen_t *hlen) {
    if (!la || llen < 2) {
        errno = EINVAL;
        return -1;
    }
    uint16_t fam;
    memcpy(&fam, la, 2);
    memset(h, 0, sizeof(*h));
    size_t n = llen < sizeof(*h) ? llen : sizeof(*h);
    memcpy(h, la, n);
    int hf = host_family(fam);
    if (hf < 0) {
        errno = EAFNOSUPPORT;
        return -1;
    }
    if (fam == L_AF_UNIX && llen > 3 && ((const char *)la)[2] == 0) { // an abstract name: its socket file
        struct sockaddr_un *u = (struct sockaddr_un *)h;
        memset(h, 0, sizeof(*h));
        char path[sizeof(u->sun_path)];
        if (droid_abstract_socket_path((const char *)la + 3, llen - 3, path, sizeof(path)) != 0) {
            errno = ENAMETOOLONG;
            return -1;
        }
        u->sun_family = AF_UNIX;
        snprintf(u->sun_path, sizeof(u->sun_path), "%s", path);
        const size_t ul = offsetof(struct sockaddr_un, sun_path) + strlen(u->sun_path) + 1;
#ifndef __linux__
        u->sun_len = (uint8_t)ul;
#endif
        *hlen = (socklen_t)ul;
        static int told;
        if (told++ < 10) droid_log("net: UNIX socket @%.*s -> %s", (int)(llen - 3), (const char *)la + 3, path);
        return 0;
    }
    ((struct sockaddr *)h)->sa_family = (sa_family_t)hf;
    if (hf == AF_INET) n = sizeof(struct sockaddr_in);
    else if (hf == AF_INET6) n = sizeof(struct sockaddr_in6);
#ifndef __linux__
    ((struct sockaddr *)h)->sa_len = (uint8_t)n;
#endif
    *hlen = (socklen_t)n;
    return 0;
}

// The host's sockaddr -> Linux's, into the game's buffer (len: its size in, the real size out)
static void to_linux_addr(const struct sockaddr *h, socklen_t hlen, void *la, socklen_t *llen) {
    if (!la || !llen) return;
    unsigned char tmp[sizeof(struct sockaddr_storage)];
    size_t n = hlen < sizeof(tmp) ? hlen : sizeof(tmp);
    memcpy(tmp, h, n);
    uint16_t lf = (uint16_t)linux_family(h->sa_family);
    memcpy(tmp, &lf, 2); // FreeBSD's length + family bytes -> Linux's 16-bit family
    memcpy(la, tmp, n < *llen ? n : *llen);
    *llen = (socklen_t)n;
}

static int linux_msg_flags(int f) { // Linux MSG_* -> the host's; never a SIGPIPE
    int h = 0;
    if (f & 0x1) h |= MSG_OOB;
    if (f & 0x2) h |= MSG_PEEK;
    if (f & 0x4) h |= MSG_DONTROUTE;
    if (f & 0x40) h |= MSG_DONTWAIT;
    if (f & 0x100) h |= MSG_WAITALL;
#ifdef MSG_NOSIGNAL
    h |= MSG_NOSIGNAL;
#endif
    return h;
}

static int net_logged;
#define NET_LOG(...) do { if (net_logged < 300) { net_logged++; droid_log(__VA_ARGS__); } } while (0)
// sockets made, connections, names resolved: a budget of their own (setsockopt's and the traffic's
// lines used the shared 300 up before Genshin Impact reached its game server, 2026-11-29)
static int net_conn_logged, net_udp_logged;
#define NET_LOG_CONN(...) do { if (net_conn_logged < 3000) { net_conn_logged++; droid_log(__VA_ARGS__); } } while (0)
static int net_fail_logged;
#define NET_LOG_FAIL(...) do { if (net_fail_logged < 400) { net_fail_logged++; droid_log(__VA_ARGS__); } } while (0)
// a call that failed: its name and errno (the host's number), in the log
#define NET_FAIL(rc, ...) do { if ((rc) < 0) { int e_ = errno; NET_LOG_FAIL(__VA_ARGS__); errno = e_; } } while (0)

// The console's network library, started once before the first socket (Chrome on the
// PS5 does the same)
#ifndef __linux__
int sceNetInit(void);
static void net_init_once(void) { droid_log("net: sceNetInit %#x", sceNetInit()); }
#endif
static void net_init(void) {
#ifndef __linux__
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    pthread_once(&once, net_init_once);
#endif
}

// ---- sockets ---------------------------------------------------------------------------

static void no_sigpipe(int fd) {
#ifdef SO_NOSIGPIPE
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#else
    (void)fd;
#endif
}

// Non-blocking, as the game asked, per fd: the console doesn't keep it reliably (FIONBIO
// on, then an F_GETFL / F_SETFL pair that doesn't see it turns it off). Shadow Fight 2's
// HTTP thread then blocked for good in curl's connection check (recv on a kept connection),
// and its put.php answer was never read. Each recv / send of such a socket: MSG_DONTWAIT.
#define NB_FDS 4096
static unsigned char udp_own_addr[NB_FDS]; // a socket the game bound or connected itself (the UDP shadows below)
static unsigned char nb_fd[NB_FDS];
// read() / write() on a socket the game made non-blocking: as recv / send with MSG_DONTWAIT - the
// console's own non-blocking mode isn't taken on every socket (FIONBIO refused on UDP), and a
// read there waited for ever: Fortnite's HTTP thread on libcurl's eventfd (2026-11-29). 1 when done.
int net_nonblock(int fd);
int net_nb_read(int fd, void *buf, size_t n, ssize_t *out) {
    if (!net_nonblock(fd)) return 0;
    const ssize_t r = recv(fd, buf, n, MSG_DONTWAIT);
    if (r < 0 && errno == ENOTSOCK) return 0;
    *out = r;
    return 1;
}
int net_nb_write(int fd, const void *buf, size_t n, ssize_t *out) {
    if (!net_nonblock(fd)) return 0;
#ifdef MSG_NOSIGNAL
    const ssize_t r = send(fd, buf, n, MSG_DONTWAIT | MSG_NOSIGNAL);
#else
    const ssize_t r = send(fd, buf, n, MSG_DONTWAIT);
#endif
    if (r < 0 && errno == ENOTSOCK) return 0;
    *out = r;
    return 1;
}
void net_nonblock_set(int fd, int on) {
    if (fd >= 0 && fd < NB_FDS) nb_fd[fd] = on ? 1 : 0;
}
int net_nonblock(int fd) { return fd >= 0 && fd < NB_FDS && nb_fd[fd]; }
static int with_nb(int fd, int host_flags) { return net_nonblock(fd) ? host_flags | MSG_DONTWAIT : host_flags; }

// ---- connect sin bloquear (el de un socket no bloqueante) ----------------------------------------
// El connect() de la consola bloquea tambien con el socket no bloqueante (hasta que el servidor contesta;
// 75 s si nadie contesta). Roblox lleva todas sus descargas en un hilo de curl, y al arrancar conecta a
// una direccion de pruebas que nadie contesta (10.110.101.222:5052): 75 s sin un byte de la red. Como
// en Android: el connect sigue en un hilo propio y el juego recibe EINPROGRESS; curl espera con poll
// (POLLOUT) y lee SO_ERROR (ac_so_error). Si el servidor contesta en 50 ms, el resultado al momento.
typedef struct { unsigned gen; int state, err; } aconn; // state: 0 nada, 1 en curso, 2 terminado
static aconn ac_tab[NB_FDS];
static pthread_mutex_t ac_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t ac_cv = PTHREAD_COND_INITIALIZER;
typedef struct { int fd; unsigned gen; struct sockaddr_storage h; socklen_t hl; char where[64]; } ac_job;
static void ac_reset(int fd) { // (un socket nuevo con este numero: nada del anterior)
    if (fd < 0 || fd >= NB_FDS) return;
    pthread_mutex_lock(&ac_lock);
    ac_tab[fd].gen++;
    ac_tab[fd].state = 0;
    ac_tab[fd].err = 0;
    pthread_mutex_unlock(&ac_lock);
}
static void *ac_thread(void *p) {
    ac_job *j = (ac_job *)p;
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    const int rc = connect(j->fd, (struct sockaddr *)&j->h, j->hl);
    int e = rc == 0 ? 0 : errno;
    if (e == EINTR || e == EINPROGRESS || e == EALREADY) { // a signal cut the wait: the connection goes on
        struct pollfd w = { .fd = j->fd, .events = POLLOUT };
        for (int k = 0; k < 750; k++) { // (75 s, as the console's own connect)
            const int pr = poll(&w, 1, 100);
            if (pr > 0) break;
            if (pr < 0 && errno != EINTR) break;
        }
        socklen_t el = sizeof e;
        if (getsockopt(j->fd, SOL_SOCKET, SO_ERROR, &e, &el) != 0) e = errno;
        else if (!e && !(w.revents & POLLOUT)) e = ETIMEDOUT;
    }
    if (e == EISCONN) e = 0;
    clock_gettime(CLOCK_MONOTONIC, &t1);
    const double ms = (t1.tv_sec - t0.tv_sec) * 1e3 + (t1.tv_nsec - t0.tv_nsec) / 1e6;
    pthread_mutex_lock(&ac_lock);
    if (ac_tab[j->fd].gen == j->gen) {
        ac_tab[j->fd].state = 2;
        ac_tab[j->fd].err = e;
    }
    pthread_cond_broadcast(&ac_cv);
    pthread_mutex_unlock(&ac_lock);
    if (e || ms > 1000)
        NET_LOG_CONN("net: connect(%d, %s) en segundo plano: %s tras %.0f ms (el juego no espero)", j->fd, j->where,
                     e ? strerror(e) : "conectado", ms);
    free(j);
    return NULL;
}
// 1: hecho aqui (*rc y errno puestos); 0: el connect de siempre (socket bloqueante, o sin hilo)
static int ac_connect(int fd, const struct sockaddr_storage *h, socklen_t hl, const char *where, int *rc) {
    if (fd < 0 || fd >= NB_FDS || !net_nonblock(fd)) return 0;
    int ty = 0;
    socklen_t tl = sizeof ty;
    if (getsockopt(fd, SOL_SOCKET, SO_TYPE, &ty, &tl) != 0 || ty != SOCK_STREAM) return 0;
    pthread_mutex_lock(&ac_lock);
    aconn *a = &ac_tab[fd];
    if (a->state == 1) { // (otra vez, mientras sigue)
        pthread_mutex_unlock(&ac_lock);
        errno = EALREADY;
        *rc = -1;
        return 1;
    }
    if (a->state == 2) { // (otra vez, ya terminado: como Linux, EISCONN o su error)
        const int e = a->err;
        a->state = 0;
        pthread_mutex_unlock(&ac_lock);
        errno = e ? e : EISCONN;
        *rc = -1;
        return 1;
    }
    ac_job *j = (ac_job *)calloc(1, sizeof *j);
    if (!j) {
        pthread_mutex_unlock(&ac_lock);
        return 0;
    }
    j->fd = fd;
    j->gen = ++a->gen;
    j->h = *h;
    j->hl = hl;
    snprintf(j->where, sizeof j->where, "%s", where);
    a->state = 1;
    a->err = 0;
    pthread_t t;
    pthread_attr_t at;
    pthread_attr_init(&at);
    pthread_attr_setstacksize(&at, 64 << 10);
    pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
    const int pe = pthread_create(&t, &at, ac_thread, j);
    pthread_attr_destroy(&at);
    if (pe != 0) {
        a->state = 0;
        pthread_mutex_unlock(&ac_lock);
        free(j);
        return 0;
    }
    const unsigned gen = a->gen;
    struct timespec until;
    clock_gettime(CLOCK_REALTIME, &until);
    until.tv_nsec += 50 * 1000000L;
    if (until.tv_nsec >= 1000000000L) {
        until.tv_sec++;
        until.tv_nsec -= 1000000000L;
    }
    while (a->state == 1 && a->gen == gen)
        if (pthread_cond_timedwait(&ac_cv, &ac_lock, &until) != 0) break;
    if (a->state == 2 && a->gen == gen) { // (contesto enseguida: su resultado, como antes)
        const int e = a->err;
        a->state = 0;
        pthread_mutex_unlock(&ac_lock);
        *rc = e ? -1 : 0;
        errno = e;
        return 1;
    }
    pthread_mutex_unlock(&ac_lock);
    static int told;
    if (told++ < 20) NET_LOG_CONN("net: connect(%d, %s): sigue en segundo plano (EINPROGRESS)", fd, where);
    errno = EINPROGRESS;
    *rc = -1;
    return 1;
}
// SO_ERROR de un socket conectado en segundo plano: su resultado (el hilo ya lo recogio del sistema)
static int ac_so_error(int fd, int *err) {
    if (fd < 0 || fd >= NB_FDS) return 0;
    pthread_mutex_lock(&ac_lock);
    aconn *a = &ac_tab[fd];
    int had = 0;
    if (a->state == 2) {
        *err = a->err;
        a->state = 0;
        had = 1;
    }
    pthread_mutex_unlock(&ac_lock);
    return had;
}

static void type_flags(int fd, int type) {
    net_nonblock_set(fd, type & L_SOCK_NONBLOCK);
    if (type & L_SOCK_NONBLOCK) {
        fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
        int nb = 1;
        ioctl(fd, FIONBIO, &nb); // the console's sockets: fcntl's O_NONBLOCK isn't enough
    }
    if (type & L_SOCK_CLOEXEC) fcntl(fd, F_SETFD, FD_CLOEXEC);
}

static int n_socket(int domain, int type, int proto) {
    int hf = host_family(domain);
    if (hf < 0) {
        errno = EAFNOSUPPORT;
        return -1;
    }
    net_init();
    int fd = socket(hf, type & 0xf, proto);
    NET_LOG_CONN("net: socket(%d, %#x, %d) -> %d%s", domain, type, proto, fd, fd < 0 ? " (failed)" : "");
    if (fd < 0) return -1;
    ac_reset(fd);
    { // tools.txt "UdpTrace": a UDP socket's maker, where from and all it calls the next 8 s
        int droid_tool(const char *name); // game_settings.c
        static int traced;
        if ((type & 0xf) == 2 && traced < 12 && droid_tool("UdpTrace")) {
            traced++;
            void arm_guest_fp_chain(const char *why);
            void arm_ring_dump_later(int ms, const char *why);
            char why[96];
            snprintf(why, sizeof why, "UDP socket %d made", fd);
            arm_guest_fp_chain(why);
            void arm_trace_live(int n); // arm_cpu.cpp: this thread's next calls, as they happen
            arm_trace_live(3000);
        }
    }
    type_flags(fd, type);
    no_sigpipe(fd);
    if ((type & 0xf) == 1) { // TCP: big buffers, as a downloader sets them - the console's own are
        // small, a cap on the data under way to a far server (Shadow Fight 3 downloaded ~3 MB/s)
        int rcv = 2 << 20, snd = 512 << 10;
        setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rcv, sizeof(rcv));
        setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &snd, sizeof(snd));
        static int told;
        if (!told++) {
            int r = 0, s = 0;
            socklen_t l = sizeof(r);
            getsockopt(fd, SOL_SOCKET, SO_RCVBUF, &r, &l);
            l = sizeof(s);
            getsockopt(fd, SOL_SOCKET, SO_SNDBUF, &s, &l);
            droid_log("net: TCP buffers %d KB in, %d KB out (asked 2048 / 512)", r >> 10, s >> 10);
        }
    }
    return fd;
}

// A connected pair over the console's own loopback (the console gives an app no UNIX sockets:
// socketpair refused). Stream: a listener on 127.0.0.1, one end connects, the other is accepted;
// datagram: two UDP sockets connected to each other. (libcurl's resolver thread wakes its owner
// through one: refused, every name lookup failed - "getaddrinfo() thread failed to start" -
// Fortnite's download never began, 2026-11-29.)
static int loopback_pair(int type, int sv[2]) {
    struct sockaddr_in a;
    socklen_t al = sizeof a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (type == SOCK_DGRAM) {
        int x = socket(AF_INET, SOCK_DGRAM, 0), y = socket(AF_INET, SOCK_DGRAM, 0);
        struct sockaddr_in ax = a, ay = a;
        socklen_t lx = sizeof ax, ly = sizeof ay;
        if (x < 0 || y < 0 || bind(x, (struct sockaddr *)&ax, sizeof ax) || bind(y, (struct sockaddr *)&ay, sizeof ay) ||
            getsockname(x, (struct sockaddr *)&ax, &lx) || getsockname(y, (struct sockaddr *)&ay, &ly) ||
            connect(x, (struct sockaddr *)&ay, ly) || connect(y, (struct sockaddr *)&ax, lx)) {
            if (x >= 0) close(x);
            if (y >= 0) close(y);
            return -1;
        }
        sv[0] = x;
        sv[1] = y;
        return 0;
    }
    int l = socket(AF_INET, SOCK_STREAM, 0);
    if (l < 0) return -1;
    if (bind(l, (struct sockaddr *)&a, sizeof a) || listen(l, 1) || getsockname(l, (struct sockaddr *)&a, &al)) {
        close(l);
        return -1;
    }
    int c = socket(AF_INET, SOCK_STREAM, 0);
    if (c < 0 || connect(c, (struct sockaddr *)&a, al) != 0) {
        if (c >= 0) close(c);
        close(l);
        return -1;
    }
    int d = accept(l, NULL, NULL);
    close(l);
    if (d < 0) {
        close(c);
        return -1;
    }
    int one = 1;
    setsockopt(c, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    setsockopt(d, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    sv[0] = c;
    sv[1] = d;
    return 0;
}

static int n_socketpair(int domain, int type, int proto, int sv[2]) {
    int hf = host_family(domain);
    if (hf < 0) {
        errno = EAFNOSUPPORT;
        return -1;
    }
    if (socketpair(hf, type & 0xf, proto, sv) != 0) {
        const int e = errno;
        if (hf != AF_UNIX || loopback_pair(type & 0xf, sv) != 0) {
            NET_LOG_CONN("net: socketpair(%d, %#x) failed, errno %d", domain, type, e);
            errno = e;
            return -1;
        }
        static int told;
        if (told++ < 5) NET_LOG_CONN("net: socketpair refused by the console (errno %d): a loopback pair instead (%d, %d)", e, sv[0], sv[1]);
    }
    for (int i = 0; i < 2; i++) {
        type_flags(sv[i], type);
        no_sigpipe(sv[i]);
    }
    return 0;
}

static void spy_open(int fd, const char *where); // NetSpy, below
static void spy_received(int fd, const uint8_t *b, ssize_t n);

static int n_connect(int fd, const void *addr, socklen_t len) {
    struct sockaddr_storage h;
    socklen_t hl;
    if (settings.offline && addr && len >= 8) { // offline: only this console itself
        unsigned short fam;
        memcpy(&fam, addr, 2);
        const unsigned char *ip = (const unsigned char *)addr + 4;
        if (!(fam == 2 && ip[0] == 127)) {
            errno = ENETUNREACH;
            return -1;
        }
    }
    if (served_connect(fd, addr, len)) return 0;
    if (to_host_addr(addr, len, &h, &hl) != 0) {
        unsigned short fam = 0;
        if (addr && len >= 2) memcpy(&fam, addr, 2);
        NET_LOG_CONN("net: connect(%d): address not usable (family %u, %u bytes), errno %d", fd, fam, (unsigned)len, errno);
        return -1;
    }
    char ac_where[64] = "?";
    if (h.ss_family == AF_INET) {
        char ip4[48];
        inet_ntop(AF_INET, &((struct sockaddr_in *)&h)->sin_addr, ip4, sizeof ip4);
        snprintf(ac_where, sizeof ac_where, "%s:%d", ip4, ntohs(((struct sockaddr_in *)&h)->sin_port));
    }
    int rc;
    if (!ac_connect(fd, &h, hl, ac_where, &rc)) rc = connect(fd, (struct sockaddr *)&h, hl);
    if (fd >= 0 && fd < NB_FDS) udp_own_addr[fd] = 1;
    if (h.ss_family != AF_INET) {
        NET_LOG_CONN("net: connect(%d, family %d) -> %d (errno %d)", fd, h.ss_family, rc, rc ? errno : 0);
    } else {
        char ip[64];
        inet_ntop(AF_INET, &((struct sockaddr_in *)&h)->sin_addr, ip, sizeof(ip));
        int e = errno;
        NET_LOG_CONN("net: connect(%d, %s:%d) -> %d (errno %d)", fd, ip, ntohs(((struct sockaddr_in *)&h)->sin_port),
                rc, rc ? errno : 0);
        if (rc == 0 || e == EINPROGRESS) {
            char where[64];
            snprintf(where, sizeof(where), "%s:%d", ip, ntohs(((struct sockaddr_in *)&h)->sin_port));
            spy_open(fd, where);
        }
        errno = e;
    }
    return rc;
}

static int n_bind(int fd, const void *addr, socklen_t len) {
    if (addr && len > 3) { // an abstract name's socket file left by an earlier run: gone, as abstract names go
        uint16_t fam;
        memcpy(&fam, addr, 2);
        char path[200];
        if (fam == L_AF_UNIX && ((const char *)addr)[2] == 0 &&
            droid_abstract_socket_path((const char *)addr + 3, len - 3, path, sizeof(path)) == 0)
            unlink(path);
    }
    struct sockaddr_storage h;
    socklen_t hl;
    if (to_host_addr(addr, len, &h, &hl) != 0) return -1;
    int rc = bind(fd, (struct sockaddr *)&h, hl);
    if (rc == 0 && fd >= 0 && fd < NB_FDS) udp_own_addr[fd] = 1; // (its own port: no sockets of ours for it)
    if (rc != 0) {
        int e = errno;
        int port = 0, any = 0;
        if (h.ss_family == AF_INET) {
            port = ntohs(((struct sockaddr_in *)&h)->sin_port);
            any = ((struct sockaddr_in *)&h)->sin_addr.s_addr == htonl(INADDR_ANY);
        } else if (h.ss_family == AF_INET6) {
            port = ntohs(((struct sockaddr_in6 *)&h)->sin6_port);
            any = !memcmp(&((struct sockaddr_in6 *)&h)->sin6_addr, &in6addr_any, sizeof(in6addr_any));
        }
        // "any address, any port" (Mono binds so before it connects): the system picks
        // both at connect anyway. A title may not bind (EACCES): it's done all the same.
        if (e == EACCES && any && port == 0) {
            NET_LOG_CONN("net: bind(%d, any:0) refused by the console: left to connect", fd);
            return 0;
        }
        char ip[48] = "?";
        if (h.ss_family == AF_INET) inet_ntop(AF_INET, &((struct sockaddr_in *)&h)->sin_addr, ip, sizeof(ip));
        else if (h.ss_family == AF_INET6) inet_ntop(AF_INET6, &((struct sockaddr_in6 *)&h)->sin6_addr, ip, sizeof(ip));
        // A UDP bind to a real port refused with EACCES: a LAN-discovery socket (Among Us binds
        // UDP 47777, a broadcast listener) that the console lets bind only with broadcast and
        // address reuse on. Turn them on and bind once more. (2026-11-27)
        if (e == EACCES && port != 0) {
            int t = 0;
            socklen_t tl = sizeof(t);
            getsockopt(fd, SOL_SOCKET, SO_TYPE, &t, &tl);
            if (t == SOCK_DGRAM) {
                int on = 1;
                setsockopt(fd, SOL_SOCKET, SO_BROADCAST, &on, sizeof(on));
                setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));
#ifdef SO_REUSEPORT
                setsockopt(fd, SOL_SOCKET, SO_REUSEPORT, &on, sizeof(on));
#endif
                rc = bind(fd, (struct sockaddr *)&h, hl);
                if (rc == 0) {
                    NET_LOG_CONN("net: bind(%d, %s:%d) ok after broadcast + reuse (LAN listener)", fd, ip, port);
                    return 0;
                }
                e = errno;
            }
        }
        NET_LOG_CONN("net: bind(%d, %s:%d) failed, errno %d", fd, ip, port, e);
        errno = e;
    }
    return rc;
}

static int n_listen(int fd, int backlog) { return listen(fd, backlog); }

static int n_accept4(int fd, void *addr, socklen_t *len, int flags) {
    struct sockaddr_storage h;
    socklen_t hl = sizeof(h);
    int c = accept(fd, (struct sockaddr *)&h, &hl);
    if (c < 0) return -1;
    type_flags(c, flags);
    no_sigpipe(c);
    to_linux_addr((struct sockaddr *)&h, hl, addr, len);
    return c;
}
static int n_accept(int fd, void *addr, socklen_t *len) { return n_accept4(fd, addr, len, 0); }

static int n_getsockname(int fd, void *addr, socklen_t *len) {
    struct sockaddr_storage h;
    socklen_t hl = sizeof(h);
    if (getsockname(fd, (struct sockaddr *)&h, &hl) != 0) return -1;
    to_linux_addr((struct sockaddr *)&h, hl, addr, len);
    return 0;
}

static int n_getpeername(int fd, void *addr, socklen_t *len) {
    struct sockaddr_storage h;
    socklen_t hl = sizeof(h);
    if (getpeername(fd, (struct sockaddr *)&h, &hl) != 0) return -1;
    to_linux_addr((struct sockaddr *)&h, hl, addr, len);
    return 0;
}

// a socket's traffic (a request that never finished: did its data go out, did an answer come
// back?): every send and every recv that got something or failed, up to 600 lines; the
// "nothing yet" recvs (EAGAIN) counted per socket and said every 5000
static int traffic_lines;
static unsigned again_count[1024];
// ---- NetSpy (the debug tool): every connection, readable ----------------------------------
// tools.txt "NetSpy": a line when a connection opens (the server's address, its name from the
// TLS hello - that part isn't encrypted - or the HTTP Host), an HTTP request's first line when
// it's plain, and a summary when it ends (bytes each way, how long, who closed it). And an
// alarm: an answer that arrived but sits unread for 3 s (Shadow Fight 2's put.php answer did,
// for days: its HTTP thread was stuck elsewhere).
#define SPY_FDS 1024
// (DROID_NETSPY_ALWAYS: a test build's NetSpy without tools.txt. Off: every packet of every
// connection was a log line with a hex dump - ~60% of Roblox's log - formatted on its network threads)
static struct {
    int on;
    char where[64], name[96];
    int64_t opened, last_in, last_out;
    unsigned long long out, in;
    int stall_told;
    unsigned long long dumps_out, dumps_in; // (test) how many payload dumps done
    int keep; // its last bytes are kept whole (a session the server closed)
} spy[SPY_FDS];
static int spy_on = -1;
static pthread_mutex_t spy_lock = PTHREAD_MUTEX_INITIALIZER;
static int64_t spy_now(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000000000LL + t.tv_nsec;
}
static void *spy_watch(void *arg);
static int netspy(void) {
    if (spy_on < 0) {
#ifdef DROID_NETSPY_ALWAYS
        spy_on = 1;
#else
        spy_on = droid_tool("NetSpy");
#endif
        if (spy_on) {
            pthread_t t;
            if (pthread_create(&t, NULL, spy_watch, NULL) == 0) pthread_detach(t);
            droid_log("NetSpy: on (connections, requests, answers left unread)");
        }
    }
    return spy_on;
}
// memmem (not in the console's libc)
static const char *spy_find(const uint8_t *h, size_t hn, const char *n, size_t nn) {
    for (size_t i = 0; i + nn <= hn; i++)
        if (!memcmp(h + i, n, nn)) return (const char *)h + i;
    return NULL;
}
static const char *spy_label(int fd) { return spy[fd].name[0] ? spy[fd].name : spy[fd].where; }
// (test) the first bytes of a packet as text, so a payload's strings show up in the log
// Easy Anti-Cheat's report to publickey-service-live.ecosec.on.epicgames.com is 24 bytes right
// after its TLS handshake, and the server closes on it without an answer: the first bytes go out
// as hex too, so what that message holds can be read (a ClientHello's SNI/ALPN are in the clear).
static void spy_dump(int fd, const char *what, const uint8_t *b, size_t n) {
    char buf[129];
    size_t k = n < 128 ? n : 128;
    for (size_t i = 0; i < k; i++) buf[i] = (b[i] >= 0x20 && b[i] < 0x7f) ? (char)b[i] : '.';
    buf[k] = 0;
    // Easy Anti-Cheat's channel: its 5,253-byte report and the records after it go out whole, as
    // hex, to a file of their own - with SSLKEYLOGFILE (tools.txt "TlsKeys") they can be decrypted.
    // Only the traffic that matters is kept: the anti-cheat's channel and any connection that
    // receives and never sends (the session the server closes at 120 s, which is what gets the
    // player removed). Written through a 1 MB buffer: a flush per packet stalled Roblox's
    // rendering and its asset loads (FPS fell and stories stopped loading).
    if (strstr(spy_label(fd), "ecosec") || strstr(spy_label(fd), "mcp-gc") ||
        strstr(spy_label(fd), "gc.svc") || spy[fd].keep) {
        static pthread_mutex_t fm = PTHREAD_MUTEX_INITIALIZER;
        static FILE *f;
        static char *buf;
        static size_t blen;
        static int tried;
        pthread_mutex_lock(&fm);
        if (!tried) {
            tried = 1;
            extern char game_dir[256];
            char p[400];
            snprintf(p, sizeof(p), "%s/tls-capture.txt", game_dir);
            f = fopen(p, "w");
            if (f) {
                buf = malloc(1 << 20);
                setvbuf(f, buf, _IOFBF, 1 << 20);
                droid_log("NetSpy: tls capture -> %s", p);
            }
        }
        if (f && blen < (1u << 30)) { // (1 GB cap: a runaway is stopped, the log stays readable)
            fprintf(f, "#%d %s %zu\n", fd, what, n);
            for (size_t i = 0; i < n; i++) fprintf(f, "%02x", b[i]);
            fprintf(f, "\n");
            blen += n * 2 + 24;
            // a flush every 64 KB, not every packet
            static size_t since_flush;
            since_flush += n;
            if (since_flush > 65536) { since_flush = 0; fflush(f); }
        }
        pthread_mutex_unlock(&fm);
    }
    droid_log("NetSpy: #%d %s %s (%zu): %s", fd, spy_label(fd), what, n, buf);
}
static void spy_open(int fd, const char *where) {
    if (!netspy() || fd < 0 || fd >= SPY_FDS) return;
    pthread_mutex_lock(&spy_lock);
    memset(&spy[fd], 0, sizeof(spy[fd]));
    spy[fd].on = 1;
    snprintf(spy[fd].where, sizeof(spy[fd].where), "%s", where);
    spy[fd].opened = spy[fd].last_in = spy_now();
    pthread_mutex_unlock(&spy_lock);
    droid_log("NetSpy: #%d connect %s", fd, where);
}
// the TLS ClientHello's server name, or a plain HTTP request's first line and Host
static void spy_sent(int fd, const uint8_t *b, ssize_t n) {
    if (!netspy() || fd < 0 || fd >= SPY_FDS || !spy[fd].on || n <= 0) return;
    if (!spy[fd].out && n > 43 && b[0] == 0x16 && b[5] == 0x01) { // TLS hello: walk to its extensions
        size_t at = 43;
        if (at < (size_t)n) at += 1 + b[at];                          // session id
        if (at + 2 <= (size_t)n) at += 2 + ((size_t)b[at] << 8 | b[at + 1]); // cipher suites
        if (at < (size_t)n) at += 1 + b[at];                          // compression
        size_t end = at + 2 <= (size_t)n ? at + 2 + ((size_t)b[at] << 8 | b[at + 1]) : 0;
        for (at += 2; end && at + 4 <= end && at + 4 <= (size_t)n;) {
            unsigned type = (unsigned)b[at] << 8 | b[at + 1], len = (unsigned)b[at + 2] << 8 | b[at + 3];
            if (type == 0 && at + 9 <= (size_t)n) { // server_name: list, type, length, the name
                unsigned nl = (unsigned)b[at + 7] << 8 | b[at + 8];
                if (at + 9 + nl <= (size_t)n && nl < sizeof(spy[fd].name)) {
                    memcpy(spy[fd].name, b + at + 9, nl);
                    spy[fd].name[nl] = 0;
                    droid_log("NetSpy: #%d is %s (TLS)", fd, spy[fd].name);
                }
                break;
            }
            at += 4 + len;
        }
    } else if (!spy[fd].out && n > 8 && (!memcmp(b, "GET ", 4) || !memcmp(b, "POST ", 5) || !memcmp(b, "PUT ", 4) ||
                                         !memcmp(b, "HEAD ", 5))) {
        size_t line = strcspn((const char *)b, "\r\n");
        const char *host = spy_find(b, (size_t)n, "\nHost: ", 7);
        if (host) {
            size_t hl = strcspn(host + 7, "\r\n");
            snprintf(spy[fd].name, sizeof(spy[fd].name), "%.*s", (int)(hl < 90 ? hl : 90), host + 7);
        }
        droid_log("NetSpy: #%d %s: %.*s", fd, spy_label(fd), (int)(line < 200 ? line : 200), (const char *)b);
    }
    if (!spy[fd].out && !spy[fd].name[0]) { // not TLS with a name, not HTTP: its first bytes
        char hex[3 * 48 + 1];
        int k = 0;
        for (ssize_t i = 0; i < n && i < 48; i++) k += snprintf(hex + k, sizeof(hex) - (size_t)k, "%02x ", b[i]);
        droid_log("NetSpy: #%d %s first bytes (%zd): %s", fd, spy_label(fd), n, hex);
    }
    if (spy[fd].dumps_out < 16 || strstr(spy_label(fd), "ecosec") ||
        strstr(spy_label(fd), "mcp-gc") || strstr(spy_label(fd), "gc.svc")) {
        spy[fd].dumps_out++; spy_dump(fd, "sent", b, (size_t)n);
    } // (ecosec: every record, whole)
    spy[fd].out += (unsigned long long)n;
    spy[fd].last_out = spy_now();
}
static void spy_received(int fd, const uint8_t *b, ssize_t n) {
    if (!netspy() || fd < 0 || fd >= SPY_FDS || !spy[fd].on) return;
    if (n > 0) {
        if (!spy[fd].in && n > 12 && !memcmp(b, "HTTP/1.", 7)) {
            size_t line = strcspn((const char *)b, "\r\n");
            droid_log("NetSpy: #%d %s answers: %.*s", fd, spy_label(fd), (int)(line < 120 ? line : 120), (const char *)b);
        }
        if (spy[fd].dumps_in < 16 || strstr(spy_label(fd), "ecosec") ||
            strstr(spy_label(fd), "mcp-gc") || strstr(spy_label(fd), "gc.svc")) {
            spy[fd].dumps_in++; spy_dump(fd, "recv", b, (size_t)n);
        } // (ecosec: every record, whole)
        spy[fd].in += (unsigned long long)n;
        spy[fd].last_in = spy_now();
        spy[fd].stall_told = 0;
    } else if (n == 0) {
        droid_log("NetSpy: #%d %s: closed by the server (%llu B out, %llu B in, %.1f s)", fd, spy_label(fd),
                  spy[fd].out, spy[fd].in, (spy_now() - spy[fd].opened) / 1e9);
        // A session that received but never sent: that is the one that gets the player removed
        // (Roblox: 7 KB in, 0 B out, closed at 120 s). Its last bytes are kept, printed as hex,
        // so what the server told it before closing can be read.
        if (spy[fd].out == 0 && spy[fd].in > 0 && spy[fd].in < 65536) {
            droid_log("NetSpy: #%d %s: never sent, %llu B in - kept for reading", fd, spy_label(fd), spy[fd].in);
            spy[fd].keep = 1;
        }
        spy[fd].on = 0;
    }
}
static void udp_closed(int fd); // (below: its UDP counters)
void netspy_closed(int fd) { // the game closed it (bionic_shim's close)
    udp_closed(fd);
    if (spy_on <= 0 || fd < 0 || fd >= SPY_FDS || !spy[fd].on) return;
    droid_log("NetSpy: #%d %s: closed by the game (%llu B out, %llu B in, %.1f s)", fd, spy_label(fd), spy[fd].out,
              spy[fd].in, (spy_now() - spy[fd].opened) / 1e9);
    spy[fd].on = 0;
}
// the alarm: an answer waiting, unread, for 3 s. And every 15 s the open connections: bytes
// each way, how long since data came in, what waits unread (a download that stalls shows)
static void *spy_watch(void *arg) {
    (void)arg;
    for (int tick = 1;; tick++) {
        sleep(1);
        int64_t t = spy_now();
        if (tick % 15 == 0) {
            for (int fd = 0; fd < SPY_FDS; fd++) {
                if (!spy[fd].on) continue;
                int waiting = 0;
                ioctl(fd, FIONREAD, &waiting);
                droid_log("NetSpy: #%d %s open %.0f s: %llu B out, %llu B in, last data %.0f s ago, %d B unread", fd,
                          spy_label(fd), (t - spy[fd].opened) / 1e9, spy[fd].out, spy[fd].in,
                          (t - spy[fd].last_in) / 1e9, waiting);
            }
        }
        for (int fd = 0; fd < SPY_FDS; fd++) {
            // a request sent since the last read: its answer waiting is a stall (a kept
            // connection the server talks on while it's idle is not)
            if (!spy[fd].on || spy[fd].stall_told) continue;
            int waiting = 0;
            if (ioctl(fd, FIONREAD, &waiting) != 0 || waiting <= 0) continue;
            double idle = (t - spy[fd].last_in) / 1e9;
            // a kept connection the server talks on while idle sends a little: a real stall is
            // an answer left there (a request since the last read) or a lot of data
            if (idle < 3 || (spy[fd].last_out <= spy[fd].last_in && waiting < 65536)) continue;
            spy[fd].stall_told = 1;
            droid_log("NetSpy: #%d %s: %d bytes arrived and wait unread for %.0f s - the game's network thread is "
                      "stuck somewhere (ThreadScope: what it does)", fd, spy_label(fd), waiting, idle);
        }
    }
    return NULL;
}

static void traffic(const char *what, int fd, size_t n, ssize_t r, int e) {
    if (r < 0 && (e == EAGAIN || e == EWOULDBLOCK)) {
        if (fd >= 0 && fd < 1024 && ++again_count[fd] % 5000 == 0 && traffic_lines < 600) {
            traffic_lines++;
            droid_log("net: %s(%d): nothing yet, %u times", what, fd, again_count[fd]);
        }
        return;
    }
    if (traffic_lines++ < 600)
        if (r < 0) droid_log("net: %s(%d, %zu) -> %zd errno %d", what, fd, n, r, e);
        else droid_log("net: %s(%d, %zu) -> %zd", what, fd, n, r);
}
static void udp_note(const char *what, int fd, const struct sockaddr_storage *to, size_t n, ssize_t r, int e);
static ssize_t n_send(int fd, const void *buf, size_t n, int flags) {
    ssize_t r = send(fd, buf, n, with_nb(fd, linux_msg_flags(flags)));
    int e = errno;
    udp_note("send", fd, NULL, n, r, e);
    spy_sent(fd, buf, r);
    traffic("send", fd, n, r, e);
    errno = e;
    return r;
}
size_t droid_lazy_step(const void *addr, size_t len); // linux_abi.c
static ssize_t shadow_recv(int fd, void *buf, size_t n, int flags, struct sockaddr_storage *from, socklen_t *fl,
                           int *done); // (below: a UDP socket's replies on our connected sockets)
static ssize_t n_recv(int fd, void *buf, size_t n, int flags) {
    if (droid_served_owns(fd)) return droid_served_read(fd, buf, n);
    n = droid_lazy_step(buf, n); // (lazy memory: a megabyte at most a call, as a short read)
    int took = 0;
    ssize_t r = shadow_recv(fd, buf, n, flags, NULL, NULL, &took);
    if (!took) r = recv(fd, buf, n, with_nb(fd, linux_msg_flags(flags)));
    int e = errno;
    if (!(r < 0 && (e == EAGAIN || e == EWOULDBLOCK))) udp_note("recv", fd, NULL, n, r, e);
    if (!(flags & 2)) spy_received(fd, buf, r); // not a MSG_PEEK
    traffic("recv", fd, n, r, e);
    errno = e;
    return r;
}

// UDP traffic per socket, said every 5 s (droid_udp_report): packets and bytes each way, errors -
// whether a game server's connection still flows when the game says it was cut (Genshin Impact)
static unsigned char udp_fd[NB_FDS]; // 1: a UDP socket (n_socket), 2: not
static struct { long sent, recvd, sbytes, rbytes, errs, empty; int last_err; } udp_stat[NB_FDS]; // empty: reads that found none
static int udp_is(int fd) {
    if (fd < 0 || fd >= NB_FDS) return 0;
    if (!udp_fd[fd]) {
        int type = 0;
        socklen_t tl = sizeof type;
        udp_fd[fd] = getsockopt(fd, SOL_SOCKET, SO_TYPE, &type, &tl) == 0 && type == SOCK_DGRAM ? 1 : 2;
    }
    return udp_fd[fd] == 1;
}
void droid_udp_report(void) {
    for (int fd = 0; fd < NB_FDS; fd++) {
        if (udp_fd[fd] != 1) continue;
        if (!udp_stat[fd].sent && !udp_stat[fd].recvd && !udp_stat[fd].errs) continue;
        droid_log("net: udp fd %d, last 5 s: sent %ld (%ld KB), received %ld (%ld KB), reads with nothing there %ld, errors %ld (last errno %d)", fd,
                  udp_stat[fd].sent, udp_stat[fd].sbytes >> 10, udp_stat[fd].recvd, udp_stat[fd].rbytes >> 10, udp_stat[fd].empty,
                  udp_stat[fd].errs, udp_stat[fd].last_err);
        memset(&udp_stat[fd], 0, sizeof udp_stat[fd]);
    }
}

// ---- UDP to many hosts from one unconnected socket (pings) ---------------------------------
// The console drops the replies to an app's unconnected UDP socket: Fortnite's region pings (one
// socket, sendto ~100 datacenters on port 22222) got no answer at all - "unavailable region" - while
// the very same datagram from a PC on the same network is answered in ~100 ms, and a connected UDP
// socket (Genshin Impact's game server) gets its replies (2026-11-29). So a datagram the game sends
// from an unconnected socket it never bound goes out through a connected socket of ours for that
// address (one per address), and what comes back on those is read through the game's socket:
// recvfrom gives the address it came from, select / poll see it. tools.txt "NoUdpShadow": off.
#define UDP_SHADOWS 320
typedef struct { int fd; struct sockaddr_storage peer; socklen_t len; } udp_shadow;
static udp_shadow *shadows[NB_FDS];
static unsigned short shadow_n[NB_FDS]; // up to UDP_SHADOWS (320): an unsigned char wrapped at 256
static pthread_mutex_t shadow_lock = PTHREAD_MUTEX_INITIALIZER;
static int shadow_for(int fd, const struct sockaddr_storage *h, socklen_t hl) { // its fd, or -1
    pthread_mutex_lock(&shadow_lock);
    if (!shadows[fd]) shadows[fd] = calloc(UDP_SHADOWS, sizeof(udp_shadow));
    int s = -1;
    if (shadows[fd]) {
        for (int i = 0; i < shadow_n[fd]; i++)
            if (shadows[fd][i].len == hl && !memcmp(&shadows[fd][i].peer, h, hl)) {
                s = shadows[fd][i].fd;
                break;
            }
        if (s < 0 && shadow_n[fd] < UDP_SHADOWS) {
            s = socket(h->ss_family, SOCK_DGRAM, 0);
            if (s >= 0 && connect(s, (const struct sockaddr *)h, hl) == 0) {
                udp_shadow *u = &shadows[fd][shadow_n[fd]++];
                u->fd = s;
                memcpy(&u->peer, h, hl);
                u->len = hl;
                static int told;
                if (!told++) droid_log("net: udp fd %d sends to many addresses unconnected: through connected sockets of ours (replies come back so)", fd);
            } else if (s >= 0) {
                close(s);
                s = -1;
            }
        }
    }
    pthread_mutex_unlock(&shadow_lock);
    return s;
}
// a datagram waiting on one of fd's sockets of ours: read (or only looked at: peek). -1: none
static ssize_t shadow_read(int fd, void *buf, size_t n, int peek, struct sockaddr_storage *from, socklen_t *fl) {
    if (fd < 0 || fd >= NB_FDS || !shadow_n[fd]) return -1;
    pthread_mutex_lock(&shadow_lock);
    ssize_t r = -1;
    for (int i = 0; i < shadow_n[fd] && r < 0; i++) {
        r = recv(shadows[fd][i].fd, buf, n, MSG_DONTWAIT | (peek ? MSG_PEEK : 0));
        if (r >= 0 && from) {
            memcpy(from, &shadows[fd][i].peer, shadows[fd][i].len);
            *fl = shadows[fd][i].len;
        }
    }
    pthread_mutex_unlock(&shadow_lock);
    return r;
}
// a read on a UDP socket that has connected sockets of ours: the socket's own datagrams first, then
// theirs; a blocking read waits for either. *done 0: no shadows, the caller reads as usual
static ssize_t shadow_recv(int fd, void *buf, size_t n, int flags, struct sockaddr_storage *from, socklen_t *fl,
                           int *done) {
    *done = 0;
    if (fd < 0 || fd >= NB_FDS || !shadow_n[fd]) return -1;
    *done = 1;
    const int hf = with_nb(fd, linux_msg_flags(flags)), nonblock = (hf & MSG_DONTWAIT) != 0;
    struct sockaddr_storage tmp;
    socklen_t tl = sizeof tmp;
    for (;;) {
        tl = sizeof tmp;
        ssize_t r = recvfrom(fd, buf, n, hf | MSG_DONTWAIT, (struct sockaddr *)&tmp, &tl);
        if (r >= 0 || (errno != EAGAIN && errno != EWOULDBLOCK)) {
            if (r >= 0 && from) memcpy(from, &tmp, tl), *fl = tl;
            return r;
        }
        r = shadow_read(fd, buf, n, (flags & 2) != 0, from ? from : &tmp, from ? fl : &tl);
        if (r >= 0) return r;
        if (nonblock) {
            errno = EAGAIN;
            return -1;
        }
        usleep(2000);
    }
}
// a UDP socket's connected sockets of ours (select / poll wait on them too: a reply that came there
// ended the wait at once, not only at its timeout - Fortnite's game traffic came late, 2026-11-29)
int net_udp_shadow_list(int fd, int *out, int max) {
    if (fd < 0 || fd >= NB_FDS || !shadow_n[fd]) return 0;
    pthread_mutex_lock(&shadow_lock);
    int n = 0;
    for (int i = 0; i < shadow_n[fd] && n < max; i++) out[n++] = shadows[fd][i].fd;
    pthread_mutex_unlock(&shadow_lock);
    return n;
}
int net_udp_shadow_ready(int fd) { // (bionic_shim.c's select)
    char c;
    return shadow_read(fd, &c, 1, 1, NULL, NULL) >= 0;
}
static void shadows_close(int fd) {
    if (fd < 0 || fd >= NB_FDS) return;
    pthread_mutex_lock(&shadow_lock);
    for (int i = 0; i < shadow_n[fd]; i++) close(shadows[fd][i].fd);
    shadow_n[fd] = 0;
    udp_own_addr[fd] = 0;
    free(shadows[fd]);
    shadows[fd] = NULL;
    pthread_mutex_unlock(&shadow_lock);
}
// tools.txt "UdpEcho <ip:port> [<ip:port> ...]" (a test): a datagram (Fortnite's region ping) sent to
// each from an unconnected and from a connected socket, the reply waited for 1.5 s, said in the log -
// which UDP replies reach this process at all
static void *udp_echo_test(void *arg) {
    (void)arg;
    sleep(3);
    static const unsigned char ping[22] = { 0x00, 0x01, 0x00, 0x00, 0xd6, 0x59, 0x00, 0x00, 0x00, 0x01, 0xa3,
                                            0xd4, 0x35, 0x86, 0xaa, 0xaa, 0xaa, 0xaa, 0xbb, 0xbb, 0xbb, 0xbb };
    char list[400];
    snprintf(list, sizeof list, "%s", droid_tool_args("UdpEcho"));
    for (char *t = strtok(list, " ,"); t; t = strtok(NULL, " ,")) {
        char ip[64] = "";
        int port = 0;
        if (sscanf(t, "%63[^:]:%d", ip, &port) != 2) continue;
        struct sockaddr_in to;
        memset(&to, 0, sizeof to);
        to.sin_family = AF_INET;
        to.sin_port = htons((uint16_t)port);
        inet_pton(AF_INET, ip, &to.sin_addr);
        for (int connected = 0; connected < 2; connected++) {
            const int s = socket(AF_INET, SOCK_DGRAM, 0);
            if (s < 0) continue;
            // (port 53: a DNS question for example.com instead, the control: a server sure to answer)
            static const unsigned char dns[29] = { 0x12, 0x34, 0x01, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
                                                   7, 'e', 'x', 'a', 'm', 'p', 'l', 'e', 3, 'c', 'o', 'm', 0, 0x00, 0x01, 0x00, 0x01 };
            const void *pkt = port == 53 ? (const void *)dns : (const void *)ping;
            const size_t pl = port == 53 ? sizeof dns : sizeof ping;
            ssize_t w;
            if (connected) {
                connect(s, (struct sockaddr *)&to, sizeof to);
                w = send(s, pkt, pl, 0);
            } else {
                w = sendto(s, pkt, pl, 0, (struct sockaddr *)&to, sizeof to);
            }
            struct sockaddr_in me;
            socklen_t ml = sizeof me;
            getsockname(s, (struct sockaddr *)&me, &ml);
            struct pollfd pf = { s, POLLIN, 0 };
            const int pr = poll(&pf, 1, 1500);
            char buf[64];
            const ssize_t r = recv(s, buf, sizeof buf, MSG_DONTWAIT);
            droid_log("net: UdpEcho %s:%d %s (from port %d): sent %zd, poll %d, reply %zd byte(s)%s", ip, port,
                      connected ? "connected" : "unconnected", ntohs(me.sin_port), w, pr, r, r < 0 ? " - none" : "");
            close(s);
        }
    }
    return NULL;
}
void net_udp_echo_test(void) { // (app_main.c at the start, when tools.txt has UdpEcho)
    if (!droid_tool("UdpEcho")) return;
    pthread_t t;
    if (pthread_create(&t, NULL, udp_echo_test, NULL) == 0) pthread_detach(t);
}
static void udp_closed(int fd) {
    shadows_close(fd);
    if (fd < 0 || fd >= NB_FDS) return;
    if (udp_fd[fd] == 1 && (udp_stat[fd].sent || udp_stat[fd].recvd)) droid_udp_report();
    udp_fd[fd] = 0;
    memset(&udp_stat[fd], 0, sizeof udp_stat[fd]);
}
// a UDP socket's first calls, with where to and the answer (a game server over UDP: KCP)
static void udp_note(const char *what, int fd, const struct sockaddr_storage *to, size_t n, ssize_t r, int e) {
    if (!udp_is(fd)) return;
    if (r >= 0) {
        if (what[0] == 's') udp_stat[fd].sent++, udp_stat[fd].sbytes += r;
        else udp_stat[fd].recvd++, udp_stat[fd].rbytes += r;
    } else {
        udp_stat[fd].errs++;
        udp_stat[fd].last_err = e;
        static int err_told;
        if (err_told++ < 60) droid_log("net: udp %s(%d) failed: errno %d", what, fd, e);
    }
    if (net_udp_logged >= 120) return;
    net_udp_logged++;
    char ip[64] = "-";
    int port = 0;
    if (to && to->ss_family == AF_INET) {
        inet_ntop(AF_INET, &((const struct sockaddr_in *)to)->sin_addr, ip, sizeof ip);
        port = ntohs(((const struct sockaddr_in *)to)->sin_port);
    }
    droid_log("net: udp %s(%d, %s:%d, %zu) -> %zd%s%d", what, fd, ip, port, n, r, r < 0 ? " errno " : "", r < 0 ? e : 0);
}
static ssize_t n_sendto(int fd, const void *buf, size_t n, int flags, const void *addr, socklen_t len) {
    if (!addr) {
        const ssize_t r0 = send(fd, buf, n, with_nb(fd, linux_msg_flags(flags)));
        const int e0 = errno;
        udp_note("send", fd, NULL, n, r0, e0);
        spy_sent(fd, buf, r0); // (NetSpy said "0 B out" on every connection: this path did not count)
        errno = e0;
        return r0;
    }
    struct sockaddr_storage h;
    socklen_t hl;
    if (to_host_addr(addr, len, &h, &hl) != 0) {
        NET_LOG_CONN("net: sendto(%d): address not usable", fd);
        return -1;
    }
    if (fd >= 0 && fd < NB_FDS && !udp_own_addr[fd] && h.ss_family == AF_INET && udp_is(fd)) {
        static int off = -1;
        if (off < 0) off = droid_tool("NoUdpShadow") != 0;
        const int s = off ? -1 : shadow_for(fd, &h, hl);
        if (s >= 0) {
            const ssize_t rs = send(s, buf, n, MSG_DONTWAIT);
            const int es = errno;
            udp_note("sendto", fd, &h, n, rs, es);
            errno = es;
            return rs;
        }
    }
    ssize_t r = sendto(fd, buf, n, with_nb(fd, linux_msg_flags(flags)), (struct sockaddr *)&h, hl);
    int e = errno;
    if (r < 0 && e == EISCONN) { // (a connected socket given its address again: as on Linux, sent)
        r = send(fd, buf, n, with_nb(fd, linux_msg_flags(flags)));
        e = errno;
    }
    udp_note("sendto", fd, &h, n, r, e);
    { // the first few UDP datagrams' bytes (small ones: pings), to replay them from a PC
        static int dumped;
        if (dumped < 3 && n <= 64 && r > 0) {
            dumped++;
            char hex[160];
            for (size_t i = 0; i < n; i++) snprintf(hex + 2 * i, 3, "%02x", ((const unsigned char *)buf)[i]);
            droid_log("net: udp datagram %zu bytes: %s", n, hex);
        }
    }
    errno = e;
    return r;
}

static ssize_t n_recvfrom(int fd, void *buf, size_t n, int flags, void *addr, socklen_t *len) {
    if (droid_served_owns(fd)) {
        if (len) *len = 0;
        return droid_served_read(fd, buf, n);
    }
    struct sockaddr_storage h;
    socklen_t hl = sizeof(h);
    n = droid_lazy_step(buf, n);
    ssize_t r;
    if (fd >= 0 && fd < NB_FDS && shadow_n[fd]) { // (replies on our connected sockets for it too)
        const int hf = with_nb(fd, linux_msg_flags(flags)), nonblock = (hf & MSG_DONTWAIT) != 0;
        for (;;) {
            hl = sizeof(h);
            r = recvfrom(fd, buf, n, hf | MSG_DONTWAIT, (struct sockaddr *)&h, &hl);
            if (r >= 0 || (errno != EAGAIN && errno != EWOULDBLOCK)) break;
            r = shadow_read(fd, buf, n, (flags & 2) != 0, &h, &hl);
            if (r >= 0 || nonblock) {
                if (r < 0) errno = EAGAIN;
                break;
            }
            usleep(2000); // (a blocking read: both looked at again)
        }
    } else {
        r = recvfrom(fd, buf, n, with_nb(fd, linux_msg_flags(flags)), (struct sockaddr *)&h, &hl);
    }
    {
        const int e = errno;
        if (!(r < 0 && (e == EAGAIN || e == EWOULDBLOCK))) udp_note("recvfrom", fd, r >= 0 ? &h : NULL, n, r, e);
        else if (fd >= 0 && fd < NB_FDS && udp_fd[fd] == 1) udp_stat[fd].empty++;
        errno = e;
    }
    if (!(flags & 2)) { // NetSpy: what comes in through recvfrom too (C#'s Socket reads so)
        int e = errno;
        spy_received(fd, buf, r);
        errno = e;
    }
    if (r >= 0 && addr && len) to_linux_addr((struct sockaddr *)&h, hl, addr, len);
    return r;
}

// Linux's (arm64) struct msghdr
typedef struct {
    void *name;
    uint32_t namelen;
    struct iovec *iov;
    size_t iovlen;
    void *control;
    size_t controllen;
    int flags;
} l_msghdr;

static ssize_t n_sendmsg(int fd, const l_msghdr *m, int flags) {
    struct msghdr h;
    memset(&h, 0, sizeof(h));
    struct sockaddr_storage a;
    socklen_t al = 0;
    if (m->name && to_host_addr(m->name, m->namelen, &a, &al) != 0) return -1;
    h.msg_name = m->name ? &a : NULL;
    h.msg_namelen = al;
    h.msg_iov = m->iov;
    h.msg_iovlen = (int)m->iovlen;
    // The control data goes through now: a UDP socket with IP_PKTINFO needs it to leave by the
    // right interface, and dropping it left the packet's metadata behind. If the console refuses
    // it, the send is repeated without it rather than failing.
    if (m->controllen) {
        h.msg_control = m->control;
        h.msg_controllen = m->controllen;
    }
    size_t total = 0;
    for (size_t i = 0; i < (size_t)h.msg_iovlen; i++) total += m->iov[i].iov_len;
    ssize_t r = sendmsg(fd, &h, with_nb(fd, linux_msg_flags(flags)));
    int e = errno;
    if (r < 0 && m->controllen) {
        NET_LOG("net: sendmsg with control data refused (errno %d): repeating without it", e);
        h.msg_control = NULL;
        h.msg_controllen = 0;
        r = sendmsg(fd, &h, with_nb(fd, linux_msg_flags(flags)));
        e = errno;
    }
    // a connected UDP socket given its address again: Linux sends it, the console refuses it
    // (EISCONN: Genshin Impact's KCP handshake to its game server, 2026-11-29) - sent without
    if (r < 0 && e == EISCONN && h.msg_name) {
        h.msg_name = NULL;
        h.msg_namelen = 0;
        r = sendmsg(fd, &h, with_nb(fd, linux_msg_flags(flags)));
        e = errno;
    }
    udp_note("sendmsg", fd, m->name ? &a : NULL, total, r, e);
    errno = e;
    return r;
}

static ssize_t n_recvmsg(int fd, l_msghdr *m, int flags) {
    struct msghdr h;
    memset(&h, 0, sizeof(h));
    struct sockaddr_storage a;
    h.msg_name = m->name ? &a : NULL;
    h.msg_namelen = m->name ? sizeof(a) : 0;
    h.msg_iov = m->iov;
    h.msg_iovlen = (int)m->iovlen;
    ssize_t r;
    int took = 0;
    if (m->iovlen >= 1 && m->iov) { // (a UDP socket's replies on our connected sockets: into the first buffer)
        socklen_t al = sizeof(a);
        r = shadow_recv(fd, m->iov[0].iov_base, m->iov[0].iov_len, flags, &a, &al, &took);
        if (took) h.msg_namelen = al;
    }
    if (!took) r = recvmsg(fd, &h, with_nb(fd, linux_msg_flags(flags)));
    {
        const int e = errno;
        if (!(r < 0 && (e == EAGAIN || e == EWOULDBLOCK))) udp_note("recvmsg", fd, r >= 0 && m->name ? &a : NULL, 0, r, e);
        errno = e;
    }
    if (r < 0) return r;
    if (m->name) {
        socklen_t ll = m->namelen;
        to_linux_addr((struct sockaddr *)&a, h.msg_namelen, m->name, &ll);
        m->namelen = ll;
    }
    m->controllen = 0;
    m->flags = (h.msg_flags & MSG_TRUNC) ? 0x20 : 0;
    return r;
}

static int n_shutdown(int fd, int how) { return shutdown(fd, how); }

// Socket options: (Linux level, Linux name) -> the host's. Unknown ones: accepted, ignored.
static int sockopt(int level, int name, int *hl, int *hn) {
    static const struct { int ll, ln, hl, hn; } map[] = {
        { 1, 2, SOL_SOCKET, SO_REUSEADDR }, { 1, 3, SOL_SOCKET, SO_TYPE }, { 1, 4, SOL_SOCKET, SO_ERROR },
        { 1, 5, SOL_SOCKET, SO_DONTROUTE }, { 1, 6, SOL_SOCKET, SO_BROADCAST }, { 1, 7, SOL_SOCKET, SO_SNDBUF },
        { 1, 8, SOL_SOCKET, SO_RCVBUF }, { 1, 9, SOL_SOCKET, SO_KEEPALIVE }, { 1, 10, SOL_SOCKET, SO_OOBINLINE },
        { 1, 13, SOL_SOCKET, SO_LINGER }, { 1, 18, SOL_SOCKET, SO_RCVLOWAT }, { 1, 19, SOL_SOCKET, SO_SNDLOWAT },
        { 1, 20, SOL_SOCKET, SO_RCVTIMEO }, { 1, 21, SOL_SOCKET, SO_SNDTIMEO }, { 1, 30, SOL_SOCKET, SO_ACCEPTCONN },
#ifdef SO_REUSEPORT
        { 1, 15, SOL_SOCKET, SO_REUSEPORT },
#endif
        { 6, 1, IPPROTO_TCP, TCP_NODELAY }, { 6, 2, IPPROTO_TCP, TCP_MAXSEG },
#ifdef TCP_KEEPIDLE
        { 6, 4, IPPROTO_TCP, TCP_KEEPIDLE }, { 6, 5, IPPROTO_TCP, TCP_KEEPINTVL }, { 6, 6, IPPROTO_TCP, TCP_KEEPCNT },
#endif
        { 0, 1, IPPROTO_IP, IP_TOS }, { 0, 2, IPPROTO_IP, IP_TTL },
        { 0, 32, IPPROTO_IP, IP_MULTICAST_IF }, { 0, 33, IPPROTO_IP, IP_MULTICAST_TTL },
        { 0, 34, IPPROTO_IP, IP_MULTICAST_LOOP }, { 0, 35, IPPROTO_IP, IP_ADD_MEMBERSHIP },
        { 0, 36, IPPROTO_IP, IP_DROP_MEMBERSHIP },
        { 41, 26, IPPROTO_IPV6, IPV6_V6ONLY }, { 41, 16, IPPROTO_IPV6, IPV6_UNICAST_HOPS },
        { 41, 17, IPPROTO_IPV6, IPV6_MULTICAST_IF }, { 41, 18, IPPROTO_IPV6, IPV6_MULTICAST_HOPS },
        { 41, 19, IPPROTO_IPV6, IPV6_MULTICAST_LOOP },
    };
    for (size_t i = 0; i < sizeof(map) / sizeof(map[0]); i++)
        if (map[i].ll == level && map[i].ln == name) {
            *hl = map[i].hl;
            *hn = map[i].hn;
            return 1;
        }
    return 0;
}

static int n_setsockopt(int fd, int level, int name, const void *val, socklen_t len) {
    int hl, hn;
    if (!sockopt(level, name, &hl, &hn)) {
        NET_LOG("net: setsockopt(level %d, option %d): not mapped, ignored", level, name);
        return 0;
    }
    int rc = setsockopt(fd, hl, hn, val, len);
    NET_FAIL(rc, "net: setsockopt(%d, level %d, option %d) failed, errno %d", fd, level, name, errno);
    return rc;
}

static int n_getsockopt(int fd, int level, int name, void *val, socklen_t *len) {
    int hl, hn;
    if (!sockopt(level, name, &hl, &hn)) {
        if (val && len && *len >= sizeof(int)) memset(val, 0, sizeof(int));
        return 0;
    }
    if (hl == SOL_SOCKET && hn == SO_ERROR && val && len && *len >= sizeof(int)) {
        int ae;
        if (ac_so_error(fd, &ae)) { // (conectado en segundo plano: su resultado)
            extern int droid_linux_errno(int e);
            if (ae) NET_LOG_CONN("net: socket %d error %d (connect's result, en segundo plano)", fd, ae);
            *(int *)val = ae ? droid_linux_errno(ae) : 0;
            *len = sizeof(int);
            return 0;
        }
    }
    int rc = getsockopt(fd, hl, hn, val, len);
    NET_FAIL(rc, "net: getsockopt(%d, level %d, option %d) failed, errno %d", fd, level, name, errno);
    if (rc == 0 && hl == SOL_SOCKET && hn == SO_ERROR && val && *(int *)val)
        NET_LOG_CONN("net: socket %d error %d (connect's result)", fd, *(int *)val);
    if (rc == 0 && hl == SOL_SOCKET && hn == SO_ERROR && val) { // an errno: Linux's number
        extern int droid_linux_errno(int e);
        *(int *)val = droid_linux_errno(*(int *)val);
    }
    return rc;
}

// poll: Linux's bits -> the host's and back (POLLWRNORM / WRBAND differ on FreeBSD)
static short poll_to_host(short e) {
    short h = 0;
    if (e & 0x1) h |= POLLIN;
    if (e & 0x2) h |= POLLPRI;
    if (e & 0x4) h |= POLLOUT;
    if (e & 0x8) h |= POLLERR;
    if (e & 0x10) h |= POLLHUP;
    if (e & 0x20) h |= POLLNVAL;
    if (e & 0x40) h |= POLLRDNORM;
    if (e & 0x80) h |= POLLRDBAND;
    if (e & 0x100) h |= POLLWRNORM;
    if (e & 0x200) h |= POLLWRBAND;
    return h;
}
static short poll_to_linux(short h) {
    short e = 0;
    if (h & POLLIN) e |= 0x1;
    if (h & POLLPRI) e |= 0x2;
    if (h & POLLOUT) e |= 0x4;
    if (h & POLLERR) e |= 0x8;
    if (h & POLLHUP) e |= 0x10;
    if (h & POLLNVAL) e |= 0x20;
    if (h & POLLRDNORM) e |= 0x40;
    if (h & POLLRDBAND) e |= 0x80;
    if (h & POLLWRNORM) e |= 0x100;
    if (h & POLLWRBAND) e |= 0x200;
    return e;
}

#ifndef __linux__
// The console's poll misses sockets becoming readable, the peer closing above all: curl waited
// forever on Google's connection after its last bytes (Shadow Fight 2's internet check), and
// every request after it queued behind. So the sockets asked for POLLIN are also looked at
// ourselves (a peek that doesn't block): before poll waits, and between its 100 ms slices.
static int peek_ready(struct pollfd *fds, nfds_t n) {
    int ready = 0;
    for (nfds_t i = 0; i < n; i++) {
        if (fds[i].fd < 0 || !(fds[i].events & (POLLIN | POLLRDNORM))) continue;
        int type = 0;
        socklen_t tl = sizeof(type);
        if (getsockopt(fds[i].fd, SOL_SOCKET, SO_TYPE, &type, &tl) != 0 || type != SOCK_STREAM) continue;
        char c;
        ssize_t r = recv(fds[i].fd, &c, 1, MSG_PEEK | MSG_DONTWAIT);
        if (r > 0) fds[i].revents |= fds[i].events & (POLLIN | POLLRDNORM);
        else if (r == 0) fds[i].revents |= (fds[i].events & (POLLIN | POLLRDNORM)) | POLLHUP; // closed
        else continue;
        ready++;
    }
    return ready;
}
int arm_sig_waiting(void);           // arm_cpu.cpp: a signal this thread should take now
int droid_game_in(const char *list); // game_settings.c
#define SIGNAL_SAFE_WAIT_GAMES "com.nekki.vector" // (the same list as arm_imports.c's futex waits)
static int signal_safe_waits(void) {
    static int on = -1;
    if (on < 0) on = droid_game_in(SIGNAL_SAFE_WAIT_GAMES) != 0;
    return on;
}
// poll, and our peeks: what's ready (the host's bits), or 0 when the time ran out
static int signal_safe_waits(void);
static int poll_sockets(struct pollfd *fds, nfds_t n, int timeout) {
    int64_t left = timeout;
    for (;;) {
        for (nfds_t i = 0; i < n; i++) fds[i].revents = 0;
        // The whole timeout in one wait unless a signal could be lost meanwhile: the 100 ms
        // slices were for the GC's pause signal (SIGNAL_SAFE_WAIT_GAMES), and paying them for
        // every game turned a 69 s wait into 690 wake-ups per call (Roblox's HttpClient:
        // 140,709 polls in one session, the render thread starved, the screen black).
        const int sliced = signal_safe_waits();
        int slice = !sliced ? (int)left : (timeout < 0 ? 100 : (int)(left < 100 ? left : 100));
        struct timespec p0, p1;
        clock_gettime(CLOCK_MONOTONIC, &p0);
        int r = poll(fds, n, peek_ready(fds, n) ? 0 : slice);
        if (r < 0 && errno == EINTR && !(signal_safe_waits() && arm_sig_waiting())) {
            // a signal of no concern to the game (X86Prof's SIGPROF, a stall dump's SIGXCPU): the wait
            // goes on for what is left of it, as Linux restarts it (stage 29: 346-1925 EINTRs a run)
            if (timeout >= 0) {
                clock_gettime(CLOCK_MONOTONIC, &p1);
                left -= (p1.tv_sec - p0.tv_sec) * 1000 + (p1.tv_nsec - p0.tv_nsec) / 1000000;
                if (left <= 0) return 0;
            }
            continue;
        }
        if (r < 0) return r;
        int peeked = peek_ready(fds, n); // after the wait too: a close poll didn't say
        if (r > 0 || peeked) {
            int count = 0;
            for (nfds_t i = 0; i < n; i++) count += fds[i].revents != 0;
            return count;
        }
        // SIGNAL_SAFE_WAIT_GAMES: a signal for this thread (a GC's pause) ends the wait, as
        // Linux's EINTR - the SIGUSR2 that should have stopped it may have come between two
        // slices and been lost. Vector's story download: the download thread sat in poll(-1)
        // with the GC's pause pending, the GC waited for it for ever (2026-11-01).
        if (signal_safe_waits() && arm_sig_waiting()) {
            static int told;
            if (told++ < 30) droid_log("sig: a poll wait saw its pending signal (EINTR)");
            errno = EINTR;
            return -1;
        }
        if (timeout >= 0 && (left -= slice) <= 0) return 0;
    }
}
#endif

static int n_poll_plain(struct pollfd *fds, nfds_t n, int timeout);
static int n_poll(struct pollfd *fds, nfds_t n, int timeout) {
    int extra = 0;
    for (nfds_t i = 0; i < n; i++)
        if ((fds[i].events & 0x1) && fds[i].fd >= 0 && fds[i].fd < NB_FDS && shadow_n[fds[i].fd]) extra += shadow_n[fds[i].fd];
    if (!extra || n + (nfds_t)extra > 256) return n_poll_plain(fds, n, timeout);
    // (the game's descriptors first, then each UDP one's connected sockets of ours, for their input)
    struct pollfd all[256];
    int owner[256];
    nfds_t m = 0;
    for (nfds_t i = 0; i < n; i++) all[m] = fds[i], owner[m++] = -1;
    for (nfds_t i = 0; i < n; i++) {
        if (!(fds[i].events & 0x1) || fds[i].fd < 0 || fds[i].fd >= NB_FDS || !shadow_n[fds[i].fd]) continue;
        int list[UDP_SHADOWS];
        const int k = net_udp_shadow_list(fds[i].fd, list, UDP_SHADOWS);
        for (int j = 0; j < k && m < 256; j++) all[m].fd = list[j], all[m].events = 0x1, all[m].revents = 0, owner[m++] = (int)i;
    }
    int r = n_poll_plain(all, m, timeout);
    if (r < 0) return r;
    for (nfds_t i = 0; i < n; i++) fds[i].revents = all[i].revents;
    for (nfds_t i = n; i < m; i++)
        if (all[i].revents & 0x1) fds[owner[i]].revents |= 0x1;
    r = 0;
    for (nfds_t i = 0; i < n; i++) r += fds[i].revents != 0;
    return r;
}
static int n_poll_plain(struct pollfd *fds, nfds_t n, int timeout) {
    short keep[64];
    short *ev = n <= 64 ? keep : malloc(n * sizeof(short));
    if (!ev) {
        errno = ENOMEM;
        return -1;
    }
    int n_served = 0;
    for (nfds_t i = 0; i < n; i++) {
        ev[i] = fds[i].events;
        fds[i].events = poll_to_host(fds[i].events);
        if (droid_served_owns(fds[i].fd)) n_served++, fds[i].events = 0; // (ours: readable, below)
    }
    // Only skip the wait when one of our served descriptors has something to give RIGHT NOW.
    // Before this the timeout was zeroed whenever any such fd was in the set, so a caller waiting
    // 69 s on a socket got an immediate 0 and spun (Roblox's HttpClient: 139,349 polls in 70 s,
    // burning the CPU, never reaching its send, and the game was removed for it).
    if (n_served) {
        int ready_now = 0;
        for (nfds_t i = 0; i < n && !ready_now; i++)
            if ((ev[i] & 0x1) && droid_served_owns(fds[i].fd) && droid_served_readable(fds[i].fd)) ready_now = 1;
        if (ready_now) timeout = 0;
    }
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
#ifdef __linux__
    int r = poll(fds, n, timeout);
#else
    int r = poll_sockets(fds, n, timeout);
#endif
    int pe = errno;
    clock_gettime(CLOCK_MONOTONIC, &t1);
    long took = (long)((t1.tv_sec - t0.tv_sec) * 1000 + (t1.tv_nsec - t0.tv_nsec) / 1000000);
    for (nfds_t i = 0; i < n; i++) {
        fds[i].events = ev[i];
        fds[i].revents = r > 0 ? poll_to_linux(fds[i].revents) : 0;
    }
    for (nfds_t i = 0; i < n; i++) // replies on a UDP socket's connected sockets of ours: readable
        if ((ev[i] & 0x1) && !(fds[i].revents & 0x1) && fds[i].fd >= 0 && fds[i].fd < NB_FDS && shadow_n[fds[i].fd] &&
            net_udp_shadow_ready(fds[i].fd)) {
            if (r < 0) r = 0;
            if (!fds[i].revents) r++;
            fds[i].revents |= 0x1;
        }
    if (n_served) { // ours: readable (its bytes, or the end), the writer gone
        if (r < 0) r = 0;
        for (nfds_t i = 0; i < n; i++)
            if (droid_served_owns(fds[i].fd)) {
                fds[i].revents = (short)((ev[i] & 0x1) | 0x10); // POLLIN | POLLHUP (Linux)
                r++;
            }
    }
    // what a waiting request polls for, and gets: the first ones, then every one that waited
    // long (over 500 ms) or failed (where a request that never finishes sits)
    static int poll_lines, udp_lines;
    int has_udp = 0; // (a UDP socket in it: its first 40 polls said, a game's pings answered or not)
    for (nfds_t i = 0; i < n && !has_udp; i++) has_udp = fds[i].fd >= 0 && fds[i].fd < NB_FDS && udp_fd[fds[i].fd] == 1;
    if (has_udp && udp_lines < 40) udp_lines++, poll_lines = poll_lines < 60 ? poll_lines : 59;
    if (n <= 6 && ((poll_lines < 60) || ((took > 500 || r < 0) && poll_lines < 400))) {
        poll_lines++;
        char t[320];
        int at = r < 0 ? snprintf(t, sizeof(t), "net: poll(%d ms, took %ld) -> %d (error, errno %d):", timeout, took, r, pe)
                       : snprintf(t, sizeof(t), "net: poll(%d ms, took %ld) -> %d:", timeout, took, r);
        for (nfds_t i = 0; i < n && at < (int)sizeof(t) - 30; i++)
            at += snprintf(t + at, sizeof(t) - at, " fd %d %#x->%#x", fds[i].fd, ev[i], fds[i].revents);
        droid_log("%s", t);
    }
    errno = pe;
    if (ev != keep) free(ev);
    return r;
}

// bionic's FORTIFY poll (_FORTIFY_SOURCE on a fixed-size pollfd array): the same call, the size
// check left out. Unreal's own HTTP client (IoStore on-demand latency tests) waits on its sockets
// through it: the missing-import stub answered 0 ("timed out") for ever, no socket ever became
// writable, every request ended "FailTimeout hit" (Fortnite, 2026-11-29).
static int n_poll_chk(struct pollfd *fds, nfds_t n, int timeout, size_t fds_size) {
    (void)fds_size;
    return n_poll(fds, n, timeout);
}
// ppoll: a timespec timeout (NULL: no limit), rounded up to ms; the signal mask isn't applied
static int n_ppoll(struct pollfd *fds, nfds_t n, const struct timespec *ts, const void *sigmask) {
    (void)sigmask;
    int ms = -1;
    if (ts) {
        const int64_t v = (int64_t)ts->tv_sec * 1000 + (ts->tv_nsec + 999999) / 1000000;
        ms = v < 0 ? 0 : v > INT32_MAX ? INT32_MAX : (int)v;
    }
    return n_poll(fds, n, ms);
}
static int n_ppoll_chk(struct pollfd *fds, nfds_t n, const struct timespec *ts, const void *sigmask, size_t fds_size) {
    (void)fds_size;
    return n_ppoll(fds, n, ts, sigmask);
}

// The network interfaces, as a phone on Wi-Fi lists them (SIOCGIF*: Linux's struct ifreq, 40
// bytes: the name, then the answer): lo 127.0.0.1 and wlan0. Genshin Impact took "not
// supported" for an empty list it never checked and wrote through it (BAD write at 0x51).
typedef struct {
    char name[16];
    union {
        struct { uint16_t family, port; uint8_t addr[4]; uint8_t zero[8]; } in; // sockaddr_in
        int16_t flags;
        int32_t index;
        struct { uint16_t family; uint8_t data[14]; } hw;
        uint8_t pad[24];
    } u;
} linux_ifreq;
static const struct { const char *name; uint8_t ip[4], mask[4]; int16_t flags; } ifaces[] = {
    { "lo", { 127, 0, 0, 1 }, { 255, 0, 0, 0 }, 0x49 },         // UP | LOOPBACK | RUNNING
    { "wlan0", { 192, 168, 1, 50 }, { 255, 255, 255, 0 }, 0x1043 }, // UP | BROADCAST | RUNNING | MULTICAST
};
static int iface_answer(unsigned long req, linux_ifreq *r) {
    for (int i = 0; i < 2; i++) {
        if (strncmp(r->name, ifaces[i].name, 16)) continue;
        memset(&r->u, 0, sizeof(r->u));
        switch (req) {
        case 0x8913: r->u.flags = ifaces[i].flags; return 0;                     // SIOCGIFFLAGS
        case 0x8915: r->u.in.family = 2; memcpy(r->u.in.addr, ifaces[i].ip, 4); return 0; // SIOCGIFADDR
        case 0x891b: r->u.in.family = 2; memcpy(r->u.in.addr, ifaces[i].mask, 4); return 0; // SIOCGIFNETMASK
        case 0x8919: r->u.in.family = 2; memcpy(r->u.in.addr, ifaces[i].ip, 3); r->u.in.addr[3] = 255; return 0; // BRDADDR
        case 0x8921: r->u.index = 1500; return 0;                                 // SIOCGIFMTU
        case 0x8933: r->u.index = i + 1; return 0;                                // SIOCGIFINDEX
        case 0x8927: r->u.hw.family = i ? 1 : 772; // SIOCGIFHWADDR: ether / loopback
            if (i) { static const uint8_t mac[6] = { 0x02, 0x00, 0x5e, 0x10, 0x20, 0x30 }; memcpy(r->u.hw.data, mac, 6); }
            return 0;
        }
    }
    errno = ENODEV;
    return -1;
}

static int n_ioctl(int fd, unsigned long req, void *arg) {
    if (req == 0x8912 && arg) { // SIOCGIFCONF: struct ifconf { int len; (pad) char *buf; }
        int *len = arg;
        linux_ifreq *buf = *(linux_ifreq **)((char *)arg + 8);
        int room = *len / (int)sizeof(linux_ifreq), n = 0;
        for (int i = 0; i < 2 && (!buf || n < room); i++, n++) {
            if (!buf) continue; // the size asked: all of them
            memset(&buf[n], 0, sizeof(buf[n]));
            snprintf(buf[n].name, 16, "%s", ifaces[i].name);
            buf[n].u.in.family = 2;
            memcpy(buf[n].u.in.addr, ifaces[i].ip, 4);
        }
        *len = n * (int)sizeof(linux_ifreq);
        return 0;
    }
    if ((req & 0xff00) == 0x8900 && arg) return iface_answer(req, arg); // the other SIOCGIF* of one name
    if (req == 0x541B) { // FIONREAD (a UDP socket's replies on our connected sockets counted too: Unreal
        // asks for the pending bytes before it reads - its region pings were never read, 2026-11-29)
        int rc = ioctl(fd, FIONREAD, arg);
        // (the console may refuse FIONREAD on a UDP socket, as it does FIONBIO: the size of the next
        // datagram then, looked at - MSG_PEEK - on it and on its connected sockets of ours)
        if (arg && (rc != 0 || *(int *)arg == 0) && udp_is(fd)) {
            static char peekbuf[65536];
            static pthread_mutex_t peek_lock = PTHREAD_MUTEX_INITIALIZER;
            pthread_mutex_lock(&peek_lock);
            ssize_t k = recv(fd, peekbuf, sizeof peekbuf, MSG_PEEK | MSG_DONTWAIT);
            if (k < 0 && fd < NB_FDS && shadow_n[fd]) {
                pthread_mutex_lock(&shadow_lock);
                for (int i = 0; i < shadow_n[fd] && k < 0; i++) k = recv(shadows[fd][i].fd, peekbuf, sizeof peekbuf, MSG_PEEK | MSG_DONTWAIT);
                pthread_mutex_unlock(&shadow_lock);
            }
            pthread_mutex_unlock(&peek_lock);
            *(int *)arg = k > 0 ? (int)k : 0;
            static int told;
            if (rc != 0 && !told++) droid_log("net: FIONREAD refused on UDP socket %d (errno %d): the next datagram's size given instead", fd, errno);
            rc = 0;
        }
        return rc;
    }
    if (req == 0x5421) { // FIONBIO: ours (each send / receive then MSG_DONTWAIT), the console's when it lets us
        // (the console refused it on a UDP socket - EACCES: Genshin Impact's game-server socket,
        // its SocketException ended the login with "failed to connect to the server", 2026-11-29)
        if (!arg) {
            errno = EFAULT;
            return -1;
        }
        const int on = *(int *)arg != 0;
        net_nonblock_set(fd, on);
        int v = on;
        if (ioctl(fd, FIONBIO, &v) != 0) {
            const int fl = fcntl(fd, F_GETFL);
            if (fl >= 0) fcntl(fd, F_SETFL, on ? fl | O_NONBLOCK : fl & ~O_NONBLOCK);
            static int told;
            if (told++ < 5) NET_LOG_CONN("net: ioctl(%d, FIONBIO) refused by the console (errno %d): non-blocking kept by us", fd, errno);
        }
        return 0;
    }
    NET_LOG("net: ioctl(%d, %#lx): not supported", fd, req);
    errno = ENOTTY;
    return -1;
}

// ---- names: getaddrinfo & co ------------------------------------------------------------

// bionic's struct addrinfo (BSD's field order, Linux's sockaddr inside)
typedef struct b_addrinfo {
    int ai_flags, ai_family, ai_socktype, ai_protocol;
    uint32_t ai_addrlen;
    char *ai_canonname;
    void *ai_addr;
    struct b_addrinfo *ai_next;
} b_addrinfo;

// bionic's EAI_* (BSD's numbers)
enum { B_EAI_AGAIN = 2, B_EAI_BADFLAGS = 3, B_EAI_FAIL = 4, B_EAI_FAMILY = 5, B_EAI_MEMORY = 6,
       B_EAI_NONAME = 8, B_EAI_SERVICE = 9, B_EAI_SOCKTYPE = 10, B_EAI_SYSTEM = 11 };

#ifdef __linux__ // the PC test runner: glibc's getaddrinfo answers
static int bionic_eai(int e) {
    switch (e) {
    case 0: return 0;
    case EAI_AGAIN: return B_EAI_AGAIN;
    case EAI_BADFLAGS: return B_EAI_BADFLAGS;
    case EAI_FAIL: return B_EAI_FAIL;
    case EAI_FAMILY: return B_EAI_FAMILY;
    case EAI_MEMORY: return B_EAI_MEMORY;
    case EAI_NONAME: return B_EAI_NONAME;
    case EAI_SERVICE: return B_EAI_SERVICE;
    case EAI_SOCKTYPE: return B_EAI_SOCKTYPE;
    case EAI_SYSTEM: return B_EAI_SYSTEM;
    }
    return B_EAI_FAIL;
}

static int host_ai_flags(int f) { // bionic AI_* -> the host's
    int h = 0;
    if (f & 0x1) h |= AI_PASSIVE;
    if (f & 0x2) h |= AI_CANONNAME;
    if (f & 0x4) h |= AI_NUMERICHOST;
    if (f & 0x8) h |= AI_NUMERICSERV;
    if (f & 0x400) h |= AI_ADDRCONFIG;
    return h;
}
#endif

static b_addrinfo *new_node(const struct sockaddr *a, socklen_t alen, int socktype, int proto, const char *canon) {
    b_addrinfo *b = calloc(1, sizeof(b_addrinfo) + sizeof(struct sockaddr_storage));
    if (!b) return NULL;
    b->ai_family = linux_family(a->sa_family);
    b->ai_socktype = socktype;
    b->ai_protocol = proto;
    b->ai_addr = b + 1;
    socklen_t ll = sizeof(struct sockaddr_storage);
    to_linux_addr(a, alen, b->ai_addr, &ll);
    b->ai_addrlen = ll;
    if (canon) b->ai_canonname = strdup(canon);
    return b;
}

static void n_freeaddrinfo(b_addrinfo *b) {
    while (b) {
        b_addrinfo *next = b->ai_next;
        free(b->ai_canonname);
        free(b);
        b = next;
    }
}

#ifndef __linux__
// The console's resolver (libc's getaddrinfo may have no DNS servers in a title)
int sceNetPoolCreate(const char *name, int size, int flags);
int sceNetResolverCreate(const char *name, int pool, int flags);
int sceNetResolverStartNtoa(int rid, const char *host, struct in_addr *addr, int timeout, int retry, int flags);
int sceNetResolverDestroy(int rid);

static int console_resolve(const char *host, struct in_addr *out) {
    static int pool = -1;
    static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&lock);
    if (pool < 0) pool = sceNetPoolCreate("droid_dns", 16 * 1024, 0);
    pthread_mutex_unlock(&lock);
    if (pool < 0) return -1;
    int rid = sceNetResolverCreate("droid_dns", pool, 0);
    if (rid < 0) return -1;
    int rc = sceNetResolverStartNtoa(rid, host, out, 0, 0, 0);
    sceNetResolverDestroy(rid);
    // A DNS server that blocks a name by answering 0.0.0.0 (the console's, or one set to stop
    // Sony's update servers: nanoDNS & co) counts as "not found", so the caller asks the public
    // DNS servers itself (own_resolve) - Google's image hosts (play-lh, firebasestorage) and any
    // game's server behind such a DNS (2026-11-27).
    if (rc == 0 && out->s_addr == 0) return -1;
    return rc;
}
#endif

// The console's DNS server may not answer (some point at one that blocks Sony's update
// servers; then the resolver fails for every name). Then the name is asked of public DNS
// servers directly, over UDP (Chrome-PS5 does the same): Cloudflare's, then Google's.
static int dns_ask(const char *server, const char *name, struct in_addr *out) {
    unsigned char q[300], r[1500];
    int n = 0;
    uint16_t id = (uint16_t)(rand() & 0xffff);
    q[n++] = id >> 8; q[n++] = id & 0xff;
    q[n++] = 0x01; q[n++] = 0x00; // a standard query, recursion wanted
    q[n++] = 0; q[n++] = 1;       // one question
    memset(q + n, 0, 6); n += 6;  // no answers, authorities, extras
    for (const char *p = name; *p;) {
        const char *dot = strchr(p, '.');
        size_t len = dot ? (size_t)(dot - p) : strlen(p);
        if (len == 0 || len > 63 || n + (int)len + 6 > (int)sizeof(q)) return -1;
        q[n++] = (unsigned char)len;
        memcpy(q + n, p, len);
        n += (int)len;
        p += len;
        if (*p == '.') p++;
    }
    q[n++] = 0;
    q[n++] = 0; q[n++] = 1; // type A
    q[n++] = 0; q[n++] = 1; // class IN
    int s = socket(AF_INET, SOCK_DGRAM, 0);
    if (s < 0) return -1;
    struct sockaddr_in to;
    memset(&to, 0, sizeof(to));
#ifndef __linux__
    to.sin_len = sizeof(to);
#endif
    to.sin_family = AF_INET;
    to.sin_port = htons(53);
    inet_pton(AF_INET, server, &to.sin_addr);
    int found = -1;
    for (int attempt = 0; attempt < 2 && found != 0; attempt++) {
        if (sendto(s, q, (size_t)n, 0, (struct sockaddr *)&to, sizeof(to)) != n) break;
        struct pollfd pf = { s, POLLIN, 0 };
        if (poll(&pf, 1, 1500) <= 0) continue;
        ssize_t got = recv(s, r, sizeof(r), 0);
        if (got < 12 || r[0] != q[0] || r[1] != q[1] || (r[3] & 0x0f) != 0) continue;
        int answers = (r[6] << 8) | r[7];
        int at = n; // the answers follow our question, echoed
        for (int i = 0; i < answers && at + 12 <= got; i++) {
            if ((r[at] & 0xc0) == 0xc0) at += 2; // a name: a pointer, or labels
            else {
                while (at < got && r[at]) at += r[at] + 1;
                at++;
            }
            if (at + 10 > got) break;
            int type = (r[at] << 8) | r[at + 1], rdlen = (r[at + 8] << 8) | r[at + 9];
            at += 10;
            if (type == 1 && rdlen == 4 && at + 4 <= got) {
                memcpy(out, r + at, 4);
                found = 0;
                break;
            }
            at += rdlen; // a CNAME first: its target's A follows
        }
    }
    close(s);
    return found;
}

// Names already looked up (a game asks the same few again and again)
static struct { char name[128]; struct in_addr ip; } dns_cache[64];
static int dns_cached;
static pthread_mutex_t dns_lock = PTHREAD_MUTEX_INITIALIZER;

static int own_resolve(const char *name, struct in_addr *out) {
    static const char *const servers[] = { "1.1.1.1", "8.8.8.8", "1.0.0.1" };
    for (size_t i = 0; i < sizeof(servers) / sizeof(servers[0]); i++)
        if (dns_ask(servers[i], name, out) == 0) {
            char shown[64];
            inet_ntop(AF_INET, out, shown, sizeof(shown));
            NET_LOG_CONN("net: resolve %s -> %s (DNS server %s)", name, shown, servers[i]);
            return 0;
        }
    return -1;
}

static int service_port(const char *service, int numeric_only) {
    if (!service || !*service) return 0;
    char *end;
    long p = strtol(service, &end, 10);
    if (*end == 0) return (int)p;
    if (numeric_only) return -1;
    if (!strcmp(service, "http")) return 80;
    if (!strcmp(service, "https")) return 443;
    if (!strcmp(service, "ftp")) return 21;
    return -1;
}

#ifndef __linux__
// The PS5: the SDK's libc getaddrinfo is a stub that always fails, so it's all here:
// no name (a server's "any", else loopback), a number (IPv4 / IPv6), or the console's
// resolver for a name (IPv4).
static int n_getaddrinfo(const char *node, const char *service, const b_addrinfo *hints, b_addrinfo **res) {
    int flags = hints ? hints->ai_flags : 0;
    int want = hints ? hints->ai_family : L_AF_UNSPEC;
    *res = NULL;
    if (want != L_AF_UNSPEC && want != L_AF_INET && want != L_AF_INET6) return B_EAI_FAMILY;
    int port = service_port(service, flags & 0x8);
    if (port < 0) return B_EAI_SERVICE;
    struct sockaddr_storage ss;
    memset(&ss, 0, sizeof(ss));
    struct sockaddr_in *v4 = (struct sockaddr_in *)&ss;
    struct sockaddr_in6 *v6 = (struct sockaddr_in6 *)&ss;
    socklen_t len = sizeof(*v4);
    v4->sin_family = AF_INET;
    if (!node || !*node) {
        if (want == L_AF_INET6) {
            v6->sin6_family = AF_INET6;
            len = sizeof(*v6);
            if (!(flags & 0x1)) v6->sin6_addr = in6addr_loopback;
        } else {
            v4->sin_addr.s_addr = htonl((flags & 0x1) ? INADDR_ANY : INADDR_LOOPBACK);
        }
    } else if (want != L_AF_INET6 && inet_pton(AF_INET, node, &v4->sin_addr) == 1) {
        // a number
    } else if (want != L_AF_INET && inet_pton(AF_INET6, node, &v6->sin6_addr) == 1) {
        v6->sin6_family = AF_INET6;
        len = sizeof(*v6);
    } else if (flags & 0x4) { // AI_NUMERICHOST, and not a number
        return B_EAI_NONAME;
    } else if (want == L_AF_INET6) {
        return B_EAI_NONAME; // the resolver: IPv4 only
    } else {
        int r = -1;
        pthread_mutex_lock(&dns_lock);
        for (int i = 0; i < dns_cached && r != 0; i++)
            if (!strcmp(dns_cache[i].name, node)) {
                v4->sin_addr = dns_cache[i].ip;
                r = 0;
            }
        pthread_mutex_unlock(&dns_lock);
        if (r != 0) {
            // the console's resolver, until it fails once: then straight to the DNS servers
            // (it fails only after its timeout, seconds: Shadow Fight 2's requests gave up
            // first, "Cannot resolve destination host", and the game quit)
            static volatile int console_dns_bad;
            r = console_dns_bad ? -1 : console_resolve(node, &v4->sin_addr);
            if (r == 0) {
                char shown[64];
                inet_ntop(AF_INET, &v4->sin_addr, shown, sizeof(shown));
                NET_LOG_CONN("net: resolve %s -> %s", node, shown);
            } else {
                if (!console_dns_bad)
                    NET_LOG_CONN("net: resolve %s: the console's resolver failed (%#x): DNS servers from now on", node, r);
                console_dns_bad = 1;
                r = own_resolve(node, &v4->sin_addr);
            }
            if (r == 0 && strlen(node) < sizeof(dns_cache[0].name)) {
                pthread_mutex_lock(&dns_lock);
                int slot = dns_cached < 64 ? dns_cached++ : rand() % 64;
                snprintf(dns_cache[slot].name, sizeof(dns_cache[slot].name), "%s", node);
                dns_cache[slot].ip = v4->sin_addr;
                pthread_mutex_unlock(&dns_lock);
            }
        }
        if (r != 0) {
            NET_LOG_CONN("net: resolve %s failed", node);
            return B_EAI_NONAME;
        }
    }
    ((struct sockaddr *)&ss)->sa_len = (uint8_t)len;
    if (ss.ss_family == AF_INET) v4->sin_port = htons((uint16_t)port);
    else v6->sin6_port = htons((uint16_t)port);
    int types[2] = { SOCK_STREAM, SOCK_DGRAM };
    int nt = 2;
    if (hints && hints->ai_socktype) {
        types[0] = hints->ai_socktype;
        nt = 1;
    }
    b_addrinfo *head = NULL, **tail = &head;
    for (int i = 0; i < nt; i++) {
        b_addrinfo *b = new_node((struct sockaddr *)&ss, len, types[i],
                                 types[i] == SOCK_DGRAM ? IPPROTO_UDP : IPPROTO_TCP, (flags & 0x2) && i == 0 ? node : NULL);
        if (!b) break;
        *tail = b;
        tail = &b->ai_next;
    }
    *res = head;
    return head ? 0 : B_EAI_MEMORY;
}
#else
// The PC test runner: glibc's getaddrinfo, its list rewritten in bionic's layout.
// DROID_OWN_DNS=1: names through our own DNS client instead (the console's fallback, tested).
static int n_getaddrinfo(const char *node, const char *service, const b_addrinfo *hints, b_addrinfo **res) {
    struct in_addr own;
    if (getenv("DROID_OWN_DNS") && node && inet_pton(AF_INET, node, &own) != 1 &&
        (!hints || hints->ai_family != L_AF_INET6) && own_resolve(node, &own) == 0) {
        int port = service_port(service, 0);
        struct sockaddr_in sa;
        memset(&sa, 0, sizeof(sa));
        sa.sin_family = AF_INET;
        sa.sin_port = htons((uint16_t)(port < 0 ? 0 : port));
        sa.sin_addr = own;
        int type = hints && hints->ai_socktype ? hints->ai_socktype : SOCK_STREAM;
        *res = new_node((struct sockaddr *)&sa, sizeof(sa), type, type == SOCK_DGRAM ? IPPROTO_UDP : IPPROTO_TCP, NULL);
        return *res ? 0 : B_EAI_MEMORY;
    }
    struct addrinfo h, *list = NULL;
    memset(&h, 0, sizeof(h));
    if (hints) {
        h.ai_flags = host_ai_flags(hints->ai_flags);
        h.ai_family = host_family(hints->ai_family);
        if (h.ai_family < 0) return B_EAI_FAMILY;
        h.ai_socktype = hints->ai_socktype;
        h.ai_protocol = hints->ai_protocol;
    }
    *res = NULL;
    int rc = getaddrinfo(node, service, hints ? &h : NULL, &list);
    if (rc != 0) {
        NET_LOG_CONN("net: getaddrinfo(%s, %s) failed: %d", node ? node : "-", service ? service : "-", rc);
        return bionic_eai(rc);
    }
    b_addrinfo *head = NULL, **tail = &head;
    for (struct addrinfo *a = list; a; a = a->ai_next) {
        if (a->ai_family != AF_INET && a->ai_family != AF_INET6) continue;
        b_addrinfo *b = new_node(a->ai_addr, a->ai_addrlen, a->ai_socktype, a->ai_protocol,
                                 a == list ? a->ai_canonname : NULL);
        if (!b) break;
        *tail = b;
        tail = &b->ai_next;
    }
    freeaddrinfo(list);
    *res = head;
    NET_LOG_CONN("net: getaddrinfo(%s, %s) -> %s", node ? node : "-", service ? service : "-", head ? "found" : "nothing usable");
    return head ? 0 : B_EAI_NONAME;
}
#endif

static const char *n_gai_strerror(int e) {
    switch (e) {
    case B_EAI_AGAIN: return "Temporary failure in name resolution";
    case B_EAI_FAIL: return "Non-recoverable failure in name resolution";
    case B_EAI_FAMILY: return "ai_family not supported";
    case B_EAI_MEMORY: return "Memory allocation failure";
    case B_EAI_NONAME: return "No address associated with hostname";
    case B_EAI_SERVICE: return "Service not supported for socket type";
    case B_EAI_SOCKTYPE: return "Socket type not supported";
    }
    return "Unknown error";
}

// getnameinfo: numbers only (no reverse lookups: they could hang a game)
static int n_getnameinfo(const void *sa, socklen_t salen, char *host, socklen_t hostlen, char *serv,
                         socklen_t servlen, int flags) {
    (void)flags;
    struct sockaddr_storage h;
    socklen_t hl;
    if (to_host_addr(sa, salen, &h, &hl) != 0) return B_EAI_FAMILY;
    const void *addr;
    int port;
    if (h.ss_family == AF_INET) {
        addr = &((struct sockaddr_in *)&h)->sin_addr;
        port = ntohs(((struct sockaddr_in *)&h)->sin_port);
    } else if (h.ss_family == AF_INET6) {
        addr = &((struct sockaddr_in6 *)&h)->sin6_addr;
        port = ntohs(((struct sockaddr_in6 *)&h)->sin6_port);
    } else {
        return B_EAI_FAMILY;
    }
    if (host && hostlen && !inet_ntop(h.ss_family, addr, host, hostlen)) return B_EAI_SYSTEM;
    if (serv && servlen) snprintf(serv, servlen, "%d", port);
    return 0;
}

static int n_inet_pton(int af, const char *src, void *dst) {
    int hf = host_family(af);
    if (hf != AF_INET && hf != AF_INET6) {
        errno = EAFNOSUPPORT;
        return -1;
    }
    return inet_pton(hf, src, dst);
}

static const char *n_inet_ntop(int af, const void *src, char *dst, socklen_t n) {
    int hf = host_family(af);
    if (hf != AF_INET && hf != AF_INET6) {
        errno = EAFNOSUPPORT;
        return NULL;
    }
    return inet_ntop(hf, src, dst, n);
}

// gethostbyname: through getaddrinfo, IPv4 (struct hostent: the same on both)
static struct hostent *n_gethostbyname(const char *name) {
    static __thread struct hostent he;
    static __thread struct in_addr ip;
    static __thread char *list[2];
    static __thread char hname[256];
    b_addrinfo hints, *res = NULL;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = L_AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    if (n_getaddrinfo(name, NULL, &hints, &res) != 0 || !res) return NULL;
    memcpy(&ip, (char *)res->ai_addr + 4, 4); // Linux sockaddr_in: family, port, address
    n_freeaddrinfo(res);
    snprintf(hname, sizeof(hname), "%s", name);
    list[0] = (char *)&ip;
    list[1] = NULL;
    he.h_name = hname;
    he.h_aliases = list + 1;
    he.h_addrtype = L_AF_INET;
    he.h_length = 4;
    he.h_addr_list = list;
    return &he;
}

#define N(name, fn) { name, (void *)fn }
// every name the game looks up, its hints and the answer (a game that never got a server:
// which call failed, and why)
static int logged_getaddrinfo(const char *node, const char *service, const b_addrinfo *hints, b_addrinfo **res) {
    if (settings.offline && node && strcmp(node, "localhost") && strcmp(node, "127.0.0.1")) { // offline
        *res = NULL;
        return B_EAI_NONAME;
    }
    static int shown;
    int log = shown < 60;
    if (log) {
        shown++;
    }
    struct timespec a, b;
    clock_gettime(CLOCK_MONOTONIC, &a);
    if (log)
        NET_LOG_CONN("net: getaddrinfo(%s, %s, family %d, type %d, flags %#x)... (t=%lld ms)", node ? node : "(null)",
                service ? service : "(null)", hints ? hints->ai_family : -1, hints ? hints->ai_socktype : -1,
                hints ? hints->ai_flags : 0, (long long)a.tv_sec * 1000 + a.tv_nsec / 1000000);
    int r = n_getaddrinfo(node, service, hints, res);
    clock_gettime(CLOCK_MONOTONIC, &b);
    if (log)
        NET_LOG_CONN("net: getaddrinfo(%s) -> %d in %ld ms", node ? node : "(null)", r,
                (long)((b.tv_sec - a.tv_sec) * 1000 + (b.tv_nsec - a.tv_nsec) / 1000000));
    return r;
}

static const struct { const char *name; void *fn; } table[] = {
    N("socket", n_socket), N("socketpair", n_socketpair), N("connect", n_connect), N("bind", n_bind),
    N("listen", n_listen), N("accept", n_accept), N("accept4", n_accept4), N("getsockname", n_getsockname),
    N("getpeername", n_getpeername), N("send", n_send), N("recv", n_recv), N("sendto", n_sendto),
    N("recvfrom", n_recvfrom), N("sendmsg", n_sendmsg), N("recvmsg", n_recvmsg), N("shutdown", n_shutdown),
    N("setsockopt", n_setsockopt), N("getsockopt", n_getsockopt), N("poll", n_poll), N("ioctl", n_ioctl),
    N("__poll_chk", n_poll_chk), N("ppoll", n_ppoll), N("ppoll64", n_ppoll), N("__ppoll_chk", n_ppoll_chk), N("__ppoll64_chk", n_ppoll_chk),
    N("getaddrinfo", logged_getaddrinfo), N("freeaddrinfo", n_freeaddrinfo), N("gai_strerror", n_gai_strerror),
    N("getnameinfo", n_getnameinfo), N("inet_pton", n_inet_pton), N("inet_ntop", n_inet_ntop),
    N("gethostbyname", n_gethostbyname),
};

void *net_resolve(const char *name) {
    for (size_t i = 0; i < sizeof(table) / sizeof(table[0]); i++)
        if (strcmp(table[i].name, name) == 0) return table[i].fn;
    return NULL;
}

// A name's IPv4 address for Hydroid's own code (https.c): the console's resolver, then public
// DNS servers directly; the PC's libc there
int net_host_lookup(const char *name, struct in_addr *out) {
#ifndef __linux__
    if (console_resolve(name, out) == 0) return 0;
    return own_resolve(name, out);
#else
    struct addrinfo hints, *res = NULL;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    if (getaddrinfo(name, NULL, &hints, &res) != 0 || !res) return -1;
    *out = ((struct sockaddr_in *)res->ai_addr)->sin_addr;
    freeaddrinfo(res);
    return 0;
#endif
}
