/*
  +----------------------------------------------------------------------+
  | Copyright (c) TrueAsync                                              |
  +----------------------------------------------------------------------+
  | Licensed under the Apache License, Version 2.0                       |
  +----------------------------------------------------------------------+
*/

#ifdef HAVE_CONFIG_H
# include <config.h>
#endif

#include "php.h"
#include "zend_exceptions.h"
#include "zend_interfaces.h"
#include "zend_closures.h"
#include "ext/standard/basic_functions.h" /* php_getenv */
#include "main/php_network.h"           /* php_socket_t, SOCK_ERR, closesocket, php_socket_errno */
#include "Zend/zend_async_API.h"
#include "core/bailout_guard.h"
#include "core/oom_guard.h"
#include "fiu-local.h"
#include "Zend/zend_hrtime.h"
#include "Zend/zend_enum.h"
#include "php_http_server.h"
#include "core/http_connection.h"
#include "core/http_connection_internal.h"
#include "core/body_pool.h"
#ifdef HAVE_HTTP_COMPRESSION
# include "compression/http_compression_pool.h"
#endif
#include "core/conn_arena.h"
#include "core/http_protocol_handlers.h"
#include "core/http_protocol_strategy.h"
#include "core/tls_layer.h"
#include "core/reactor_pool.h"
#include "core/worker_inbox.h"
#include "core/worker_registry.h"
#include "room/php_room.h"
#include "room/room_hub.h"
#ifdef HAVE_HTTP_SERVER_WEBSOCKET
# include "websocket/php_websocket.h"
#endif
#include "core/stats_registry.h"
#include "core/response_wire.h"
#include "core/response_delivery.h"
#include "core/stream_credit.h"
#include "core/server_scope.h"
#include "core/async_plain_event.h"   /* async_coroutine_sleep_ms */
#include "log/http_log.h"
#ifndef PHP_WIN32
#include <dirent.h>
#include <sys/stat.h>
#endif
#include "static/static_handler.h"
#include "static/http_static_cache.h"
#include "core/rate_limit_php.h"
#ifdef HAVE_HTTP_SERVER_HTTP3
# include "http3/http3_listener.h"
# include "http3/http3_steer.h"
/* Defined in http3_listener.c. Not in http3_listener.h — that header must stay
 * free of php_http_server.h (circular). A reactor-spawned listener counts the
 * requests it serves end to end on the transport thread into this slice; no
 * worker slab slot exists for them, so getStats() folds it into the totals.
 * Read cross-thread: advisory uint64s, a torn read is benign (same discipline
 * as http3_listener_stats_ptr). */
extern http_server_counters_t *http3_listener_local_counters(http3_listener_t *l);
#endif

/* Backpressure tunables. Hard-cap hysteresis ratio: pause_low = ratio *
 * pause_high. CoDel interval is the RFC 8289 constant — not tunable.
 * CoDel target is read from HttpServerConfig::backpressure_target_ms at
 * start() and can be overridden via env CODEL_TARGET_MS. */
#define BACKPRESSURE_PAUSE_LOW_RATIO   80   /* percent */
#define CODEL_INTERVAL_NS              (100ULL * 1000000ULL)  /* 100 ms */

/* php_network.h supplies sys/socket.h / winsock. The listen socket is
 * owned by the reactor, and closesocket / SOCK_ERR / php_socket_errno are
 * cross-platform shims. */
#include <stdint.h>

/* AF_UNIX listener support needs filesystem headers for the stale-socket
 * probe and teardown unlink. POSIX only — on Windows uv_pipe maps to a
 * named pipe with no filesystem entry to clean up. */
#ifndef PHP_WIN32
# include <sys/un.h>
# include <sys/stat.h>
# include <fcntl.h>
# include <unistd.h>
# include <netdb.h>
# include <netinet/in.h>
# include <arpa/inet.h>
#endif

/* See http_connection.c for rationale. */
#ifndef MSG_NOSIGNAL
# define MSG_NOSIGNAL 0
#endif

/* Include generated arginfo */
#include "../stubs/HttpServer.php_arginfo.h"

/* Feature-detect kernel-level load-balanced REUSEPORT (h2o-style):
 * Linux has it since 3.9, FreeBSD 12+ as SO_REUSEPORT_LB. Plain
 * SO_REUSEPORT on macOS/older BSD/OpenBSD/NetBSD/Solaris is
 * NOT load-balanced — it has the BSD multicast meaning. On those
 * the workers share a single fd via dup(). */
/* The worker pool shares one pre-bound listen fd (parent binds, each
 * worker dups) wherever the kernel has no load-balanced SO_REUSEPORT to
 * let every worker bind the same port itself. Linux (3.9+) and FreeBSD
 * (SO_REUSEPORT_LB, 12+) have it; everyone else (macOS, other BSD,
 * Solaris) takes the shared-fd default. */
#if defined(__linux__) || defined(SO_REUSEPORT_LB)
# define HTTP_SHARED_FD_DEFAULT false
#else
# define HTTP_SHARED_FD_DEFAULT true
#endif

/* TRUE_ASYNC_SERVER_SHARED_LISTEN_FD=1/0 overrides the default so the
 * shared path can be exercised on Linux CI without a macOS runner. */
static bool http_server_use_shared_listen_fd(void)
{
    const char *env = getenv("TRUE_ASYNC_SERVER_SHARED_LISTEN_FD");
    if (env != NULL && (env[0] == '0' || env[0] == '1')) {
        return env[0] == '1';
    }

    return HTTP_SHARED_FD_DEFAULT;
}

/* Whether to ask the reactor for SO_REUSEPORT on each listener. This is a
 * kernel capability, not a preference: Winsock has none, and libuv's
 * uv_tcp_bind() answers UV_ENOTSUP if UV_TCP_REUSEPORT is set on Windows,
 * so it must never be requested there. Two camps remain — kernels that
 * load-balance REUSEPORT (Linux, FreeBSD) and everyone else, who share one
 * bound socket instead. */
static bool http_server_use_reuseport(void)
{
#ifdef PHP_WIN32
    return false;
#else
    return !http_server_use_shared_listen_fd();
#endif
}

/* Max listeners */
#define MAX_LISTENERS 16

/* Listener info. The listen_event owns the socket fd and the libuv handle;
 * we just store the handle plus any per-listener flags. protocol_mask is
 * the per-listener HTTP_PROTO_MASK_* set; carried onto each spawned
 * http_connection_t and consulted by detect_and_assign_protocol. */
typedef struct {
    zend_async_listen_event_t   *listen_event;
    bool                         tls;
    bool                         unlink_on_close;  /* AF_UNIX — unlink le->host on teardown */
    uint32_t                     protocol_mask;
} http_listener_t;

/* An AF_UNIX socket bound once and shared with every thread serving the
 * server — AF_UNIX has no SO_REUSEPORT, so N independent binds on one path
 * is impossible. path is retained so the last owner can unlink it. */
typedef struct {
    char          path[108];   /* fits sockaddr_un.sun_path (Linux) */
    zend_socket_t fd;
} http_pool_unix_fd_t;

/* A TCP listener bound once and shared the same way, for every platform
 * whose kernel has no load-balanced SO_REUSEPORT. The entry is identified by
 * the listener's position in the configuration, which every thread walks in
 * the same order: host and port cannot identify it, because two listeners
 * asking for port 0 look alike until the kernel has answered. */
typedef struct {
    char          host[64];
    int           requested_port;   /* what the configuration asked for; 0 means "the kernel picks" */
    int           bound_port;       /* what the socket is bound to — the answer for a requested 0 */
    size_t        listener_index;
    zend_socket_t fd;
} http_pool_tcp_fd_t;

/* The listening sockets one server shares across its threads.
 *
 * Bound lazily: whichever thread reaches start() first binds under the lock
 * and publishes the descriptor, the rest find it and adopt a duplicate of
 * their own. Duplicates are mandatory rather than cosmetic — the reactor
 * takes ownership of an adopted descriptor and closes it on dispose, so a
 * descriptor shared verbatim would die with the first thread to stop.
 *
 * Lifetime is a reference count because the set outlives any single object:
 * the parent, every transfer shell and every worker clone hold a reference,
 * and the last one out closes the master descriptors. Scoping the set to
 * one server keeps two independent servers on one port in honest conflict.
 *
 * Allocated with malloc, not emalloc: it crosses threads and outlives the
 * request that created it. */
typedef struct {
    uint32_t             refcount;       /* guarded by lock */
    MUTEX_T              lock;
    size_t               tcp_count;
    http_pool_tcp_fd_t   tcp[MAX_LISTENERS];
#ifndef PHP_WIN32
    size_t               unix_count;
    http_pool_unix_fd_t  unix_paths[MAX_LISTENERS];
#endif
} http_listen_set_t;

/* Open a socket for a listener. No child process inherits it, nor a duplicate: a program a handler
 * runs would hold the address, and the workers of a reload could not bind it. */
static zend_socket_t http_socket_open(int family, int type, int protocol)
{
#ifdef PHP_WIN32
    return (zend_socket_t) WSASocketW(family, type, protocol, NULL, 0,
        WSA_FLAG_OVERLAPPED | WSA_FLAG_NO_HANDLE_INHERIT);
#elif defined(SOCK_CLOEXEC)
    return socket(family, type | SOCK_CLOEXEC, protocol);
#else
    const int fd = socket(family, type, protocol);

    if (fd >= 0) {
        (void) fcntl(fd, F_SETFD, FD_CLOEXEC);
    }

    return fd;
#endif
}

/* Duplicate a listening descriptor so the caller can own and close its copy
 * independently. On Windows WSADuplicateSocketW is the supported same-process
 * mechanism — DuplicateHandle is not, once a layered provider is installed.
 * Returns the duplicate, or the platform's invalid-socket value on failure. */
static zend_socket_t http_socket_dup(zend_socket_t fd)
{
#ifdef PHP_WIN32
    WSAPROTOCOL_INFOW info;

    if (WSADuplicateSocketW((SOCKET) fd, GetCurrentProcessId(), &info) != 0) {
        return (zend_socket_t) INVALID_SOCKET;
    }

    return (zend_socket_t) WSASocketW(FROM_PROTOCOL_INFO, FROM_PROTOCOL_INFO,
        FROM_PROTOCOL_INFO, &info, 0, WSA_FLAG_OVERLAPPED | WSA_FLAG_NO_HANDLE_INHERIT);
#else
    return fcntl(fd, F_DUPFD_CLOEXEC, 0);
#endif
}

/* Whether a descriptor returned by http_socket_dup or a bind is usable. */
static inline bool http_socket_valid(zend_socket_t fd)
{
#ifdef PHP_WIN32
    return fd != (zend_socket_t) INVALID_SOCKET;
#else
    return fd >= 0;
#endif
}

static http_listen_set_t *http_listen_set_create(void)
{
    http_listen_set_t *set = calloc(1, sizeof(http_listen_set_t));

    if (UNEXPECTED(set == NULL)) {
        return NULL;
    }

    set->lock     = tsrm_mutex_alloc();
    set->refcount = 1;

    return set;
}

static void http_listen_set_addref(http_listen_set_t *set)
{
    if (set == NULL) {
        return;
    }

    tsrm_mutex_lock(set->lock);
    set->refcount++;
    tsrm_mutex_unlock(set->lock);
}

/* Close every master descriptor and forget it. The caller holds no lock;
 * this takes it. Leaves the set usable — a later start() re-binds. */
static void http_listen_set_clear_tcp(http_listen_set_t *set)
{
    if (set == NULL) {
        return;
    }

    tsrm_mutex_lock(set->lock);

    for (size_t i = 0; i < set->tcp_count; i++) {
        closesocket(set->tcp[i].fd);
    }
    set->tcp_count = 0;

    tsrm_mutex_unlock(set->lock);
}

static void http_listen_set_clear_unix(http_listen_set_t *set)
{
#ifndef PHP_WIN32
    if (set == NULL) {
        return;
    }

    tsrm_mutex_lock(set->lock);

    for (size_t i = 0; i < set->unix_count; i++) {
        closesocket(set->unix_paths[i].fd);
        unlink(set->unix_paths[i].path);
    }
    set->unix_count = 0;

    tsrm_mutex_unlock(set->lock);
#endif
}

/* Drop one reference. The last one closes the listening sockets and frees
 * the set, so a server that never reached stop() no longer holds its ports
 * until the process exits. */
static void http_listen_set_release(http_listen_set_t *set)
{
    if (set == NULL) {
        return;
    }

    tsrm_mutex_lock(set->lock);
    const bool last = (--set->refcount == 0);
    tsrm_mutex_unlock(set->lock);

    if (!last) {
        return;
    }

    http_listen_set_clear_tcp(set);
    http_listen_set_clear_unix(set);
    tsrm_mutex_free(set->lock);
    free(set);
}

/* AF_UNIX bind() fails with EADDRINUSE on a socket file left behind by a
 * crashed previous run. Probe it: a stale socket refuses connect() with
 * ECONNREFUSED and is safe to unlink; a live one accepts the probe, so we
 * leave it and let bind() report the genuine conflict. */
#ifndef PHP_WIN32
static void http_server_unix_unlink_if_stale(const char *path)
{
    struct stat st;
    if (lstat(path, &st) != 0 || !S_ISSOCK(st.st_mode)) {
        return;
    }

    struct sockaddr_un addr;
    size_t path_len = strlen(path);
    if (path_len >= sizeof(addr.sun_path)) {
        return;  /* over-long — let bind() surface the error */
    }

    int probe = socket(AF_UNIX, SOCK_STREAM, 0);
    if (probe < 0) {
        return;
    }

    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    memcpy(addr.sun_path, path, path_len + 1);

    if (connect(probe, (struct sockaddr *)&addr, sizeof(addr)) != 0
        && (errno == ECONNREFUSED || errno == ENOENT)) {
        unlink(path);
    }

    closesocket(probe);
}
#endif

/* Stop, dispose and (AF_UNIX) unlink one listener row. The socket-file
 * unlink must run before dispose(): libuv never removes the path, and
 * dispose() frees the listen_event that owns the path string. */
static void http_server_listener_release(http_listener_t *listener)
{
    zend_async_listen_event_t *le = listener->listen_event;
    if (le == NULL) {
        return;
    }

    le->base.stop(&le->base);

#ifndef PHP_WIN32
    if (listener->unlink_on_close && le->host != NULL) {
        unlink(le->host);
    }
#endif

    le->base.dispose(&le->base);
    listener->listen_event = NULL;
}

typedef struct pool_ctl_s pool_ctl_t;   /* pool control channel (#117), defined below */

/* How far the retire of a worker clone's request inbox has got. */
typedef enum {
    WORKER_INBOX_LIVE = 0,
    WORKER_INBOX_RETIRING,   /* unpublished; the fence or the drain is in flight */
    WORKER_INBOX_RETIRED,    /* no reactor can post into it any more */
} worker_inbox_state_t;

/* Server object structure.
 * Field order grouped by alignment to minimise padding. zend_object must
 * remain last per PHP object layout contract.
 *
 * Struct is tagged (not anonymous) so a forward declaration in
 * php_http_server.h can let http_connection carry a typed pointer without
 * seeing the layout. Only http_server_class.c dereferences these fields. */
/*
 * Lifetime separation: the C-state struct (http_server_object) is split
 * from the PHP wrapper (http_server_php). The PHP wrapper holds the
 * zend_object handle that Zend's GC manages; the C-state is refcounted
 * and can outlive the wrapper. A live connection holds one ref on the
 * C-state, so reactor/libuv shutdown drains that fire late callbacks
 * post-wrapper-free still see valid memory. The last release frees the
 * C-state (including the embedded conn arena slab).
 */
struct http_server_object {
    /* Refcount. PHP wrapper holds 1, each live conn holds 1. */
    int32_t                  refcount;

    zval                     config;             /* HttpServerConfig object */
    HashTable                protocol_handlers;  /* Protocol handlers (type -> callback) */
    /* Read-mostly config snapshot. Layout-public via php_http_server.h.
     * Connections cache &server->view at create time so config getters
     * are a single load, no NULL check. Source-of-truth for protocol_mask,
     * write_timeout_s, stream_write_buffer_bytes, drain_epoch_current, h3 knobs. */
    http_server_view_t       view;

    /* TrueAsync structures */
    zend_async_scope_t      *server_scope;
    zend_object             *scope_object;      /* Owned ref on server_scope's zend object.
                                                 * Stored separately because the scope's own
                                                 * pointer (server_scope->scope_object) gets
                                                 * nulled during scope_destroy, which runs in
                                                 * the dtor phase before our http_server_free. */
    zend_async_event_t      *wait_event;        /* Event to block start() */

    /* Slab allocator for live http_connection_t instances. Owns both
     * the chunk memory AND the intrusive doubly-linked alive list
     * (arena.alive_head). Lifetime is tied to the refcounted C-state:
     * each live conn holds one ref on the C-state, so the arena's
     * memory stays valid until the last conn returns its slot.
     * Walked by the per-worker periodic deadline_tick + future
     * broadcast / admission paths. */
    conn_arena_t             conn_arena;

    /* Per-worker deadline watchdog. Single periodic libuv timer that
     * fires every tick_ms milliseconds. The callback walks
     * conn_arena.alive_head and force-closes any conn whose
     * deadline_ns has elapsed. tick_ms = max(250, min(read, write,
     * keepalive) / 2) — set at start(). Replaces the per-conn
     * write_timer arm/stop dance that used to run on every send. */
    zend_async_event_t          *deadline_tick;
    zend_async_event_callback_t *deadline_tick_cb;

    /* Inline listener array */
    http_listener_t          listeners[MAX_LISTENERS];
    size_t                   listener_count;

    /* Listening sockets shared with every thread serving this server.
     * Refcounted and bound lazily; NULL until the first
     * thread needs it. Each transfer shell and worker clone holds a
     * reference, so the sockets die with the last of them. */
    http_listen_set_t       *listen_set;

    /* Pure-C transport reactor pool. Parent-only, brought up when an H3
     * listener is configured and the opt-in env gate is set; NULL otherwise.
     * Owns no PHP state. */
    reactor_pool_t          *reactor_pool;

    /* This worker clone's request inbox. Non-NULL only on a worker clone
     * running under the reactor-pool gate; the reactor posts parsed requests
     * here and the drain dispatches them on this thread. */
    worker_inbox_t          *worker_inbox;

    /* A stop through the pool retires the inbox on its own coroutine, and
     * start() retires it after its wait; the second retire waits for the
     * first instead of running again. */
    worker_inbox_state_t     worker_inbox_state;

#ifdef HAVE_HTTP_SERVER_HTTP3
    /* HTTP/3 UDP listeners — parallel to TCP listeners[] because they have
     * different transport semantics (no accept(), no per-connection fd) and
     * are teardown-driven by http3_listener_destroy(). */
    http3_listener_t        *http3_listeners[MAX_LISTENERS];
    size_t                   http3_listener_count;

    /* Reactor-owned H3 listeners. Parent-only, under the gate: one per
     * (reactor x configured udp_h3 listener), spawned ON the reactor thread so
     * its uv socket lives on the right loop. The parent owns these + their
     * thread-clean contexts + a shared SSL_CTX; all torn down with the reactor
     * pool. Each entry remembers which reactor it runs on so teardown can run
     * on that thread. */
    struct { http3_listener_t *listener; int reactor_id; }
                             reactor_h3_listeners[MAX_LISTENERS];
    size_t                   reactor_h3_listener_count;
    http3_reactor_ctx_t     *reactor_h3_ctx;          /* [reactor count] */
    tls_context_t           *reactor_tls_ctx;         /* parent-built shared SSL_CTX */

    /* CID steering groups, one per H3 endpoint. Each groups that endpoint's
     * per-reactor listeners by reactor id so any reactor can forward a stray
     * (migrated) datagram to the owner. Built after the listeners spawn, freed
     * after they tear down. */
    http3_steer_group_t     *reactor_h3_steer[MAX_LISTENERS];
    size_t                   reactor_h3_steer_count;

    /* Pre-rendered "h3=\":<port>\"; ma=86400" string, refreshed
     * at start() when an H3 listener is configured. NULL when H3 is
     * disabled or env-var opt-out is set. Lifetime: refcounted zend_string,
     * released on stop / object destruction. */
    zend_string             *alt_svc_header_value;
#endif

    /* Shared per-server TLS context. Built lazily in start() when any
     * listener has tls=true; NULL otherwise. A single cert/key is used
     * for every TLS listener on this server — SNI multi-cert lives
     * behind tlsext_servername_cb. */
#ifdef HAVE_OPENSSL
    tls_context_t           *tls_ctx;
#endif

    /* Backpressure — hard cap (operator-facing knob). pause_high =
     * max_connections, pause_low = 0.8 * max_connections. Hysteresis
     * keeps listeners from flapping at the boundary. */
    size_t                   pause_high;
    size_t                   pause_low;

    /* Backpressure — adaptive (CoDel, RFC 8289). All units nanoseconds,
     * all state per-worker (shared-nothing, no atomics). Driven by
     * sojourn samples delivered from http_handler_coroutine_entry.
     * codel_target_ns is the threshold: if min sojourn stays above this
     * value for one full interval, listeners pause. Sourced once at
     * start() from HttpServerConfig::setBackpressureTargetMs() (default
     * 0 = off — sojourn misfires on HTTP/2 mux), with env
     * CODEL_TARGET_MS as ops-time override. */
    uint64_t                 codel_target_ns;
    uint64_t                 codel_window_start_ns;
    uint64_t                 codel_min_sojourn_ns;
    uint64_t                 codel_first_above_target_ns;

    uint64_t                 paused_since_ns;     /* 0 while accepting */

    /* Read by the cooldown that refuses a second sweep too soon after the last. */
    uint64_t                 drain_last_fired_ns;

    /* Config cache — nanoseconds, 0 = feature disabled per knob. */
    uint64_t                 max_connection_age_ns;
    uint64_t                 max_connection_age_grace_ns;
    uint64_t                 drain_spread_ns;
    uint64_t                 drain_cooldown_ns;

    /* Hot-path counters slice. Layout-public via php_http_server.h so
     * other TUs can bump fields directly via the inline helpers — one
     * load + one inc/add at the call site, no function call, no NULL
     * check. Connections cache counters_live (below) at create time. */
    http_server_counters_t   counters;

    /* Live counter target (issue #5, A2). &counters for a standalone/parent
     * server; the shared stats-slab slot for a pool worker. Everything that is
     * not already reaching through a cached conn->counters pointer goes via
     * this, so the telemetry API can sum each worker's slot. stats_slot is the
     * claimed slab index, -1 when the server owns no slot. */
    http_server_counters_t  *counters_live;
    int                      stats_slot;

    /* Config values (cached). Timeouts are in seconds; 0 = disabled.
     * Unsigned gives non-negative semantics without sentinel confusion.
     * write_timeout_s, stream_write_buffer_bytes, http3_*, protocol_mask,
     * drain_epoch_current moved to view. */
    int                      backlog;            /* passed to listen(2) as int */
    int                      max_connections;    /* 0 = unlimited */
    size_t                   max_inflight_requests; /* 0 = disabled, admission-reject cap */
    uint32_t                 read_timeout_s;
    uint32_t                 keepalive_timeout_s;
    uint32_t                 shutdown_timeout_s;

    http_log_state_t         log_state;

    /* State flags (clustered) */
    bool                     running;
    bool                     stopping;
    /* True while start() opens the log sinks, before it sets `running`: a TCP
     * sink connects there and suspends start(), and a stop() in that window
     * only sets `stopping`, which start() carries out before it waits. */
    bool                     starting;
    /* True from start()'s entry to its return, the drain after stop() included:
     * a start() from a handler of that run is refused while it holds. */
    bool                     start_active;
    bool                     listeners_paused;
    /* Set once start()'s post-wakeup drain has emptied server_scope, so the
     * http_server_free fallback drain is skipped on the normal stop() path
     * (issue #74). Belongs to one run: start() clears it with each new
     * server_scope, or a restarted server skips its drain. */
    bool                     scope_drained;
    /* The scope around start() was cancelled during this run, and start() with it. */
    bool                     cancelled_with_scope;
    /* Set before start() or a pool worker tears the server down after a
     * bailout: the teardown then neither suspends nor calls PHP. */
    bool                     after_bailout;
    /* Set by http_server_teardown. A pool worker tears its clone down before
     * its task completes, whether or not the object is freed then. */
    bool                     torn_down;
    /* Set in transfer_obj LOAD when this object was constructed by the
     * built-in worker pool (issue #11) — start() skips re-spawning the
     * pool and runs the standalone event loop. */
    bool                     is_worker_clone;
    /* True only while the parent server is awaiting its child worker pool. The
     * parent has no listen events of its own, so stop() consults this to drive
     * the cohort through the control channel instead (issue #117). */
    bool                     in_pool_mode;

    /* Pool-mode worker ctx array (issue #11). pemalloc'd block of N
     * pool_worker_ctx_t entries; each holds an independent persistent
     * shell of the parent HttpServer zval (one transfer per worker —
     * snapshot deep-copy is not safe under concurrent LOAD). Lifetime
     * is the parent server's: alloced in start_pool, freed in
     * http_server_free; reload() replaces it with a fresh array per
     * rotation. NULL outside pool mode. */
    void                    *pool_worker_ctx;
    int                      pool_worker_ctx_count;

    /* Cohorts reload() replaced while a completion of their tasks was still on
     * its way to this thread (a pool_retired_cohort_t chain). Their shells are
     * released; their done_event futures stay subscribed until they resolve.
     * Freed by the next reload() once resolved, and by start_pool's cleanup. */
    void                    *pool_retired;

    /* The built-in worker pool handle (issue #93 hot reload). Retained on the
     * parent so HttpServer::reload() can drive ThreadPool::reload() — swap the
     * task channel, drain the old worker cohort, and resubmit fresh start()
     * tasks. NULL outside pool mode; owned ref released in start_pool cleanup. */
    zend_async_thread_pool_t *worker_pool;

    /* Cross-worker rooms (room/room_hub.h, issue #2). The pointer is fanned out
     * to the worker clones through the transfer shells; every copy holds a
     * reference of its own, and this server's is dropped in free_obj. */
    void                    *topic_hub;

    /* Pool control channel (issue #117), created by start_pool and fanned out to
     * the clones through the transfer shells. */
    pool_ctl_t              *pool_ctl;
    int                      pool_ctl_slot;      /* worker clone: its wakeup slot, -1 = none */
    bool                     pool_retire_queued; /* worker clone: retire coroutine enqueued */
    bool                     reload_in_progress; /* parent: one rotation at a time */
    bool                     reload_retired;     /* parent: the last rotation told the workers to leave */
    void                    *pool_await_state;   /* parent: st of the active pool run */
    /* Parent: notified once the cohort has drained and the pool is down — what a
     * pool-mode stop() suspends on. Multi-subscriber. */
    zend_async_event_t      *pool_stopped_event;

    /* Hot-reload triggers (issue #93), pool parent only. Watcher objects are
     * closed and released by http_server_hot_reload_down; the SIGHUP event is
     * owned by its orchestrator coroutine (the pointer here only lets teardown
     * wake it). */
    zval                     hot_reload_watchers; /* array of Async\FileSystemWatcher */
    void                    *sighup_event;        /* zend_async_signal_event_t* */
    bool                     sighup_pending;      /* a SIGHUP came that no reload has answered yet */
    bool                     hot_reload_stopping; /* orchestrators must exit */
    uint32_t                 hot_reload_run;      /* counts start(): an orchestrator of an earlier one must exit too */

    /* Transit sidecar — non-NULL only in the persistent shell created by
     * transfer_obj(TRANSFER). Holds pemalloc-copied closures so the LOAD
     * side can rebuild fcall_t entries in the destination thread's heap.
     * Always NULL in the source thread's emalloc object. */
    void                    *transit_handlers;

    /* Pemalloc'd http_server_transit_static_t side-car (issue #13).
     * Holds pre-addref'd shared mount pointers from TRANSFER; the LOAD
     * path addrefs once more into the worker's emalloc array. NULL
     * outside the worker-pool fan-out. */
    void                    *transit_static_mounts;

    /* Request rate limit rules and, on a serving instance, their buckets
     * (core/rate_limit_php.h). NULL without rules. The transit copy lives in
     * a worker shell only, like transit_static_mounts. */
    http_rate_limits_t      *rate_limits;
    void                    *transit_rate_limits;

    /* Built-in static file mounts (issue #13). Each entry references a
     * locked TrueAsync\StaticHandler PHP object whose embedded
     * descriptor we read on the dispatch fast path. The array is
     * append-only, sized by static_handler_capacity. We hold a strong
     * ref on each handler PHP object via static_handler_objects so the
     * descriptors stay alive while requests are in flight. The mount
     * pointers are read-mostly after start() — no atomics needed. */
    http_static_handler_t  **static_handler_mounts;
    zend_object            **static_handler_objects;
    size_t                   static_handler_count;
    size_t                   static_handler_capacity;

    /* Open file cache (LRU, TTL-bound) — populated lazily on the
     * first http_static_try_serve hit, when at least one StaticHandler
     * has called setOpenFileCache. NULL when no mount opts in.
     * static_cache_resolved disambiguates "still uninitialised" from
     * "intentionally disabled". Freed at server destroy. See
     * include/static/http_static_cache.h. */
    http_static_cache_t     *static_cache;
    uint8_t                  static_cache_resolved;
};

/* PHP wrapper. The std handle is what Zend hands out to userland; the
 * server pointer reaches into the refcounted C-state. */
struct http_server_php {
    http_server_object *server;
    zend_object         std;
};

/* Class entry */
zend_class_entry *http_server_ce;
static zend_object_handlers http_server_handlers;

/* Thread-local current server (for accept callback) */
#ifdef PHP_WIN32
static __declspec(thread) http_server_object *current_server = NULL;
#else
static __thread http_server_object *current_server = NULL;
#endif

static inline struct http_server_php *http_server_php_from_obj(zend_object *obj) {
    return (struct http_server_php *)((char *)(obj) - offsetof(struct http_server_php, std));
}

static inline http_server_object *http_server_from_obj(zend_object *obj) {
    return http_server_php_from_obj(obj)->server;
}
#define Z_HTTP_SERVER_P(zv) http_server_from_obj(Z_OBJ_P(zv))

http_server_object *http_server_object_from_zend(zend_object *obj) {
    return http_server_from_obj(obj);
}

bool http_server_is_running(const http_server_object *server) {
    return server != NULL && server->running;
}

/* Single-thread per worker — no atomics needed. */
static void http_server_state_finalize(http_server_object *server);

void http_server_addref(http_server_object *server) {
    if (server == NULL) return;
    server->refcount++;
}

void http_server_release(http_server_object *server) {
    if (server == NULL) return;

    if (--server->refcount == 0) {
        http_server_state_finalize(server);
        pefree(server, /*persistent*/ 0);
    }
}

static HashTable *http_server_get_gc(zend_object *obj, zval **table, int *n);
static void http_server_accept_callback(
    zend_async_event_t *event,
    zend_async_event_callback_t *callback,
    void *result,
    zend_object *exception);

/* Pool control channel (issue #117) — the parent's only path to its workers: a
 * command plus one uv_async wakeup per worker (the one libuv call safe from a
 * foreign thread). The command is state, not an edge, so a worker that comes up
 * after it was published still sees it. */
typedef enum {
    POOL_CMD_NONE = 0,
    POOL_CMD_RELOAD,   /* drain, exit; the parent submits a replacement */
    POOL_CMD_STOP,     /* drain, exit for good */
} pool_cmd_t;

struct pool_ctl_s {
    zend_atomic_int              command;
    /* The channel outlives the parent: Async\graceful_shutdown() cancels the
     * parent's await while its workers are still serving, and they keep reading
     * the command until they retire. One ref for the parent, one per transit
     * shell, one per clone the shell loads into. */
    zend_atomic_int              refcount;
    MUTEX_T                      lock;
    int                          slots;
    zend_async_trigger_event_t **wake;   /* [slots], NULL where unpublished */
};

static pool_ctl_t *pool_ctl_create(const int slots)
{
    pool_ctl_t *const ctl = pecalloc(1, sizeof(*ctl), 1);

    ctl->slots = slots;
    ctl->wake  = pecalloc((size_t) slots, sizeof(*ctl->wake), 1);
    ctl->lock  = tsrm_mutex_alloc();
    ZEND_ATOMIC_INT_INIT(&ctl->command, (int) POOL_CMD_NONE);
    ZEND_ATOMIC_INT_INIT(&ctl->refcount, 1);

    return ctl;
}

static void pool_ctl_addref(pool_ctl_t *ctl)
{
    if (ctl != NULL) {
        zend_atomic_int_fetch_add(&ctl->refcount, 1);
    }
}

/* A slot still published on the last release belongs to a thread that died
 * without retiring; its handle is left alone — disposing a libuv handle from a
 * foreign loop is worse than the leak. */
static void pool_ctl_release(pool_ctl_t *ctl)
{
    if (ctl == NULL || zend_atomic_int_fetch_sub(&ctl->refcount, 1) != 1) {
        return;
    }

    tsrm_mutex_free(ctl->lock);
    pefree(ctl->wake, 1);
    pefree(ctl, 1);
}

static pool_cmd_t pool_ctl_current(const pool_ctl_t *ctl)
{
    return ctl == NULL
        ? POOL_CMD_NONE
        : (pool_cmd_t) zend_atomic_int_load_ex((zend_atomic_int *) &ctl->command);
}

/* Stored before any wake, so a worker woken by this broadcast — or one that
 * starts after it — reads the command that caused it. */
static void pool_ctl_command(pool_ctl_t *ctl, const pool_cmd_t cmd)
{
    if (UNEXPECTED(ctl == NULL)) {
        return;
    }

    zend_atomic_int_store_ex(&ctl->command, (int) cmd);

    if (cmd == POOL_CMD_NONE) {
        return;
    }

    tsrm_mutex_lock(ctl->lock);

    for (int i = 0; i < ctl->slots; i++) {
        if (ctl->wake[i] != NULL) {
            ctl->wake[i]->trigger(ctl->wake[i]);
        }
    }

    tsrm_mutex_unlock(ctl->lock);
}

static void http_server_do_stop(http_server_object *server, const char *reason);
static void http_server_retire_connections(http_server_object *server);
static void http_server_hot_reload_up(http_server_object *server, zval *this_zv,
                                      http_server_config_t *cfg);
static void http_server_hot_reload_down(http_server_object *server);
static void http_server_worker_inbox_retire(http_server_object *server);
static void http_server_worker_inbox_unpublish(http_server_object *server);

/* Runs on a fresh coroutine, not on the control wakeup's own callback: the stop
 * below disposes libuv handles, which must not happen from inside a handle's
 * callback. */
static void http_server_pool_retire_entry(void)
{
    http_server_object *server =
        (http_server_object *) ZEND_ASYNC_CURRENT_COROUTINE->extended_data;

    if (UNEXPECTED(server == NULL || !server->running || server->stopping)) {
        return;
    }

    const char *const reason =
        pool_ctl_current(server->pool_ctl) == POOL_CMD_STOP ? "stop" : "reload";

    /* Reactor-pool mode: unpublish our inbox and fence the reactors BEFORE the
     * stop — a producer must never post into a dying worker's inbox (#93). */
    http_server_worker_inbox_retire(server);

    /* The retire suspends, and a handler's stop() may have stopped us meanwhile. */
    if (!server->running || server->stopping) {
        return;
    }

    server->stopping = true;
    http_server_do_stop(server, reason);   /* logs server.stop reason=... */
}

/* Worker thread. Queues the retire coroutine when a command is published and
 * this running worker has not queued one yet. Both commands mean "retire";
 * only reload() submits a replacement afterwards. */
static void http_server_pool_retire_queue(http_server_object *server)
{
    if (server->pool_retire_queued || !server->running || server->stopping
        || pool_ctl_current(server->pool_ctl) == POOL_CMD_NONE) {
        return;
    }

    /* Main scope, not server_scope: the retire coroutine must survive the scope
     * drain it triggers. */
    zend_coroutine_t *const co = ZEND_ASYNC_NEW_COROUTINE(ZEND_ASYNC_MAIN_SCOPE);

    if (EXPECTED(co != NULL)) {
        server->pool_retire_queued = true;
        co->internal_entry = http_server_pool_retire_entry;
        co->extended_data  = server;
        ZEND_ASYNC_ENQUEUE_COROUTINE(co);
    }
}

static void http_server_pool_ctl_wake(zend_async_event_t *event,
                                      zend_async_event_callback_t *callback,
                                      void *result, zend_object *exception)
{
    (void)callback; (void)result; (void)exception;

    http_server_pool_retire_queue(
        *(http_server_object **) ((char *) event + event->extra_offset));
}

/* Worker-clone thread only: the wakeup is a libuv handle on this thread's
 * reactor. Returns the claimed slot, or -1 — a worker the parent cannot reach
 * must not run, it would never retire and the parent awaits every worker.
 * Deliberately not start()ed: the wakeup must not hold this loop alive. */
static int http_server_pool_ctl_join(http_server_object *server)
{
    pool_ctl_t *const ctl = server->pool_ctl;

    zend_async_trigger_event_t *const t =
        ZEND_ASYNC_NEW_TRIGGER_EVENT_EX(sizeof(http_server_object *));

    if (UNEXPECTED(t == NULL)) {
        return -1;
    }

    *(http_server_object **) ((char *) &t->base + t->base.extra_offset) = server;
    t->base.add_callback(&t->base, ZEND_ASYNC_EVENT_CALLBACK(http_server_pool_ctl_wake));

    int slot = -1;

    tsrm_mutex_lock(ctl->lock);

    for (int i = 0; i < ctl->slots; i++) {
        if (ctl->wake[i] == NULL) {
            ctl->wake[i] = t;
            slot = i;
            break;
        }
    }

    tsrm_mutex_unlock(ctl->lock);

    if (UNEXPECTED(slot < 0)) {
        ZEND_ASYNC_EVENT_SET_CLOSED(&t->base);
        t->base.dispose(&t->base);
    }

    return slot;
}

/* Worker-clone thread only. Run from every exit the deadline tick is stopped
 * from (normal, bailout, free). Closing under the lock is what fences the
 * parent: a concurrent broadcast either rang this handle and has already left
 * uv_async_send, or it finds the slot empty. */
static void http_server_pool_ctl_leave(http_server_object *server)
{
    if (server->pool_ctl == NULL || server->pool_ctl_slot < 0) {
        return;
    }

    pool_ctl_t *const ctl = server->pool_ctl;

    tsrm_mutex_lock(ctl->lock);

    zend_async_trigger_event_t *const t = ctl->wake[server->pool_ctl_slot];
    ctl->wake[server->pool_ctl_slot] = NULL;

    if (t != NULL) {
        ZEND_ASYNC_EVENT_SET_CLOSED(&t->base);
    }

    tsrm_mutex_unlock(ctl->lock);

    if (t != NULL) {
        t->base.dispose(&t->base);
    }

    server->pool_ctl_slot = -1;
}

/* ==========================================================================
 * Deadline watchdog — one periodic libuv timer per worker, walks the
 * conn arena's alive list each tick and force-closes conns whose
 * deadline_ns has elapsed. Replaces per-conn / per-await timers.
 * ========================================================================== */

typedef struct {
    zend_async_event_callback_t  base;
    http_server_object          *server;
} http_server_deadline_cb_t;

static void http_server_deadline_cb_dispose(zend_async_event_callback_t *cb,
                                            zend_async_event_t *event)
{
    (void)event;
    efree(cb);
}

static void http_server_deadline_tick_fn(zend_async_event_t *event,
                                         zend_async_event_callback_t *callback,
                                         void *result,
                                         zend_object *exception)
{
    (void)event; (void)result; (void)exception;
    http_server_deadline_cb_t *cb = (http_server_deadline_cb_t *)callback;
    http_server_object *server = cb->server;

    if (UNEXPECTED(server == NULL)) {
        return;
    }

    const uint64_t now = ZEND_ASYNC_NOW();
    http_connection_t *c = server->conn_arena.alive_head;
    while (c != NULL) {
        /* `next` captured before destroy: arena_free unlinks `c`. */
        http_connection_t *next = c->next_conn;

        if (c->deadline_ms != 0 && now >= c->deadline_ms) {
            http_connection_destroy(c);
        }

        c = next;
    }
}

/* tick_ms = max(250, min(read, write, keepalive) / 2). */
static uint32_t http_server_deadline_tick_ms(const http_server_object *server)
{
    uint32_t r = server->read_timeout_s ? server->read_timeout_s * 1000 : UINT32_MAX;
    uint32_t w = server->view.write_timeout_s ? server->view.write_timeout_s * 1000 : UINT32_MAX;
    uint32_t k = server->keepalive_timeout_s ? server->keepalive_timeout_s * 1000 : UINT32_MAX;
    uint32_t m = r;

    if (w < m) m = w;

    if (k < m) m = k;

    if (m == UINT32_MAX) {
        /* All timeouts disabled — still tick at a slow cadence so a
         * broadcast / future graceful-shutdown walker has a heartbeat. */
        m = 120000;
    }

    uint32_t tick = m / 2;

    if (tick < 250) tick = 250;

    return tick;
}

/* Lazy start: armed the first time start() runs. Failure is non-fatal —
 * the server still serves requests, just without idle-conn reaping. */
static void http_server_deadline_tick_start(http_server_object *server)
{
    if (server->deadline_tick != NULL) {
        return;
    }

    const uint32_t tick_ms = http_server_deadline_tick_ms(server);
    zend_async_timer_event_t *t = ZEND_ASYNC_NEW_TIMER_EVENT((zend_ulong)tick_ms, /*periodic*/ true);

    if (UNEXPECTED(t == NULL)) {
        return;
    }
    /* Multishot ensures the event survives across periodic fires —
     * libuv_timer_rearm rejects non-multishot timers. */
    ZEND_ASYNC_TIMER_SET_MULTISHOT(t);

    http_server_deadline_cb_t *cb = (http_server_deadline_cb_t *)
        ZEND_ASYNC_EVENT_CALLBACK_EX(http_server_deadline_tick_fn, sizeof(*cb));

    if (UNEXPECTED(cb == NULL)) {
        t->base.dispose(&t->base);
        return;
    }

    cb->base.dispose = http_server_deadline_cb_dispose;
    cb->server = server;

    if (!t->base.add_callback(&t->base, &cb->base)) {
        efree(cb);
        t->base.dispose(&t->base);
        return;
    }

    server->deadline_tick    = &t->base;
    server->deadline_tick_cb = &cb->base;

    if (!t->base.start(&t->base)) {
        zend_async_callbacks_remove(&t->base, &cb->base);
        t->base.dispose(&t->base);
        server->deadline_tick    = NULL;
        server->deadline_tick_cb = NULL;
    }
}

static void http_server_deadline_tick_stop(http_server_object *server)
{
    if (server->deadline_tick_cb != NULL) {
        http_server_deadline_cb_t *cb = (http_server_deadline_cb_t *)server->deadline_tick_cb;
        cb->server = NULL;  /* defensive: in-flight tick won't deref */
        if (server->deadline_tick != NULL) {
            zend_async_callbacks_remove(server->deadline_tick, server->deadline_tick_cb);
        } else if (server->deadline_tick_cb->dispose != NULL) {
            server->deadline_tick_cb->dispose(server->deadline_tick_cb, NULL);
        }

        server->deadline_tick_cb = NULL;
    }

    if (server->deadline_tick != NULL) {
        if (server->deadline_tick->loop_ref_count > 0) {
            server->deadline_tick->stop(server->deadline_tick);
        }

        server->deadline_tick->dispose(server->deadline_tick);
        server->deadline_tick = NULL;
    }
}

/* Backpressure primitives. stop() on a zend_async listen event pauses it:
 * no fd is closed, the reactor stops accepting, and new connections wait in
 * the kernel backlog until start(). The reactor itself holds the one it had
 * already taken when the pause began (on Windows an AF_UNIX listener holds
 * its pending pipe instances, four by default) and delivers it first on
 * resume. Under SO_REUSEPORT the kernel keeps hashing a paused worker's share
 * of new connections to its socket: they wait for this worker, or are
 * dropped once its backlog is full, and other workers do not take them.
 * Hard cap and CoDel share the same pause/resume plumbing; they differ only
 * in their trigger. */
static void http_server_pause_listeners(http_server_object *server, bool drain_connections);
static void http_server_resume_listeners(http_server_object *server);

/* http_server_on_request_sample / http_server_on_connection_close are
 * declared in php_http_server.h and called directly from
 * http_connection.c — no callback indirection. */

/* Hot-path counter aggregation. Always-inlined so the sample callback
 * emits the three writes + one branch directly at the call site — no
 * function call, no stack frame. The four fields it writes are adjacent in the
 * counter slab, which is what keeps the block inside a cache line or two. */
static zend_always_inline void
http_server_aggregate_sample(http_server_object *s,
                             const uint64_t sojourn_ns,
                             const uint64_t service_ns)
{
    http_server_counters_t *const c = s->counters_live;

    c->sojourn_sum_ns += sojourn_ns;
    c->service_sum_ns += service_ns;
    c->sojourn_samples++;

    if (sojourn_ns > c->sojourn_max_ns) {
        c->sojourn_max_ns = sojourn_ns;
    }
}

/* Pauses accept (see the backpressure note above: under REUSEPORT the
 * kernel still sends this worker its share) and, if the
 * caller is an overload trigger (drain_connections=true), also bumps
 * the drain epoch so already-accepted connections get a migration
 * signal on their next response. The bool lets future maintenance-
 * pause callers pause without kicking users off. */
static void http_server_pause_listeners(http_server_object *server,
                                        const bool drain_connections)
{
    if (server->listeners_paused) {
        return;
    }

    for (size_t i = 0; i < server->listener_count; i++) {
        zend_async_listen_event_t *le = server->listeners[i].listen_event;

        if (le) {
            le->base.stop(&le->base);
        }
    }

    server->listeners_paused = true;
    server->counters_live->pause_count_total++;
    server->paused_since_ns = zend_hrtime();

    if (drain_connections) {
        http_server_trigger_drain(server);
    }
}

static void http_server_resume_listeners(http_server_object *server)
{
    if (!server->listeners_paused) {
        return;
    }

    for (size_t i = 0; i < server->listener_count; i++) {
        zend_async_listen_event_t *le = server->listeners[i].listen_event;

        if (le) {
            le->base.start(&le->base);
        }
    }

    if (server->paused_since_ns) {
        server->counters_live->paused_total_ns += zend_hrtime() - server->paused_since_ns;
        server->paused_since_ns = 0;
    }

    server->listeners_paused = false;
    /* Reset CoDel state so the next window starts clean — otherwise a
     * stale first_above_target deadline could trip pause on the very
     * next sample after resume. */
    server->codel_window_start_ns = 0;
    server->codel_min_sojourn_ns = 0;
    server->codel_first_above_target_ns = 0;
}

/* CoDel sample handler (RFC 8289 simplified for pause/resume rather than
 * per-packet drop scheduling). Track min sojourn in a sliding 100 ms
 * window; if the minimum stays above 5 ms for one full window, the
 * queue is persistent and we pause the listeners. Resume is driven
 * separately by the hard-cap hysteresis (active_connections <= pause_low)
 * — CoDel cannot self-resume because paused listeners produce no new
 * samples. */
void http_server_on_request_sample(http_server_object *server,
                                   const uint64_t sojourn_ns,
                                   const uint64_t service_ns,
                                   const uint64_t now_ns)
{
    if (!server) {
        return;
    }

    /* Aggregate sojourn/service samples for telemetry. total_requests is
     * bumped separately by http_server_count_request — hot-path callers
     * count requests even when stamps are gated off. */
    http_server_aggregate_sample(server, sojourn_ns, service_ns);

    /* Target = 0 disables CoDel entirely. */
    if (server->codel_target_ns == 0) {
        return;
    }

    /* CoDel: track min sojourn in 100ms window. `now_ns` is reused
     * from the caller's already-taken stamp (req->end_ns) — no fresh
     * zend_hrtime on the hot path. */
    const uint64_t now = now_ns;

    if (server->codel_window_start_ns == 0
        || now - server->codel_window_start_ns >= CODEL_INTERVAL_NS) {
        server->codel_window_start_ns = now;
        server->codel_min_sojourn_ns = sojourn_ns;
    } else if (sojourn_ns < server->codel_min_sojourn_ns) {
        server->codel_min_sojourn_ns = sojourn_ns;
    }

    if (server->codel_min_sojourn_ns < server->codel_target_ns) {
        /* Good queue (or burst that drained at least once in the window).
         * Clear the overrun deadline; nothing to do. */
        server->codel_first_above_target_ns = 0;
        return;
    }

    if (server->codel_first_above_target_ns == 0) {
        server->codel_first_above_target_ns = now + CODEL_INTERVAL_NS;
    } else if (now >= server->codel_first_above_target_ns
               && !server->listeners_paused) {
        server->counters_live->codel_trips_total++;
        /* Overload trigger — also drains existing connections. */
        http_server_pause_listeners(server, /*drain_connections=*/true);
    }
}

/* {{{ TLS telemetry hooks.
 *
 * Everything is in its own bucket — CoDel's signal is strictly request
 * sojourn, and handshake cost / record bytes don't belong in that
 * number. Callers in http_connection.c feed these on:
 *   - handshake_done: measured from TLS coroutine entry to TLS_IO_OK.
 *   - handshake_failed: any TLS_IO_ERROR exit before TLS_ESTABLISHED.
 *   - io: per-loop-iteration deltas (plaintext in/out, ciphertext in/out).
 *
 * All three are safe with server == NULL (tests, unsupervised connections).
 */
void http_server_on_tls_handshake_done(http_server_counters_t *counters,
                                       const uint64_t duration_ns,
                                       const bool resumed)
{
    if (counters == NULL) {
        return;
    }

    counters->tls_handshakes_total++;
    counters->tls_handshake_ns_sum   += duration_ns;
    counters->tls_handshake_ns_count += 1;

    if (resumed) {
        counters->tls_resumed_total++;
    }
}

void http_server_on_tls_handshake_failed(http_server_counters_t *counters)
{
    if (counters == NULL) {
        return;
    }

    counters->tls_handshake_failures_total++;
}

/* http_server_on_tls_io migrated to inline in php_http_server.h —
 * callers pass conn->counters directly. */

void http_server_on_tls_ktls(http_server_counters_t *counters,
                             const bool tx_active, const bool rx_active)
{
    if (counters == NULL) {
        return;
    }

    if (tx_active) counters->tls_ktls_tx_total++;

    if (rx_active) counters->tls_ktls_rx_total++;
}
/* }}} */

/* {{{ http_server_on_parse_error
 *
 * Bump per-status + aggregate parse-error counters. Caller (the
 * connection layer) maps the parser's enum to the wire status before
 * calling so the counters here are the same numbers ops will see in
 * dashboards and access logs. Unknown status codes still bump the
 * aggregate so we don't silently miss anything.
 */
void http_server_on_parse_error(http_server_counters_t *counters, const int status_code)
{
    if (counters == NULL) {
        return;
    }

    counters->parse_errors_4xx_total++;
    switch (status_code) {
        case 400: counters->parse_errors_400_total++; break;
        case 413: counters->parse_errors_413_total++; break;
        case 414: counters->parse_errors_414_total++; break;
        case 431: counters->parse_errors_431_total++; break;
        case 503: counters->parse_errors_503_total++; break;
        default:  /* aggregate-only */ break;
    }
}
/* }}} */

/* {{{ Request-lifetime tracking + admission reject.
 *
 * `active_requests` brackets every dispatched handler coroutine.
 * `http_server_should_shed_request` is the fast-path predicate checked
 * in H1 on_headers_complete and H2 cb_on_begin_headers before any
 * per-request allocation: when the server is paused (CoDel/hard-cap)
 * or the in-flight cap is hit, we short-circuit — H1 with 503
 * Service Unavailable + Retry-After, H2 with RST_STREAM
 * (REFUSED_STREAM), which is retry-safe per RFC 7540 §8.1.4.
 */
/* http_server_on_request_dispatch / _dispose migrated to inline in
 * php_http_server.h — callers pass conn->counters directly. */

bool http_server_should_shed_request(const http_server_object *server)
{
    if (server == NULL) {
        return false;
    }
    /* Operator-facing cap on concurrent handler coroutines. 0 =
     * feature disabled. Crossing the cap is cheap to detect (one load
     * + cmp) and semantically says "event-loop can't handle more,
     * shed right now".
     *
     * We deliberately do NOT key admission on listeners_paused:
     * pause_listeners stops accepting NEW connections, but requests
     * arriving on ALREADY-accepted connections (HTTP/1 keep-alive
     * pipelining, HTTP/2 streams on live sessions) must still be
     * served so the drain cycle completes cleanly — drain
     * writes its Connection: close / GOAWAY on the normal response
     * path. If the real overload signal is needed, the in-flight cap
     * catches it: once max_inflight_requests is hit, those same
     * existing connections also get 503 / REFUSED_STREAM. */
    if (server->max_inflight_requests > 0
        && server->counters_live->active_requests >= server->max_inflight_requests) {
        return true;
    }

    return false;
}

/* http_server_on_request_shed migrated to inline. */
/* }}} */

/* {{{ Drain helpers.
 *
 * Two entry points, one state machine. trigger_drain bumps the epoch
 * with cooldown gating; should_drain_now is the single predicate
 * consulted at every response-commit point (HTTP/1 dispose + HTTP/2
 * stream commit).
 *
 * Pull-model rationale: no server-side list of connections, no O(N)
 * walk on trigger. Each connection discovers the new epoch lazily on
 * its next commit, computes its own spread-jitter offset, and drains
 * itself when the offset elapses. Idle keep-alive connections that
 * never make another request get reaped by keepalive_timeout_s — not
 * our problem (they're not contributing to overload anyway).
 */

/* Alt-Svc value pre-rendered at start(). NULL when no H3
 * listener is up or PHP_HTTP3_DISABLE_ALT_SVC is set. Returned
 * pointer is owned by the server object; do not release. */
zend_string *http_server_get_alt_svc_value(const http_server_object *server)
{
#ifdef HAVE_HTTP_SERVER_HTTP3
    return server != NULL ? server->alt_svc_header_value : NULL;
#else
    (void)server;
    return NULL;
#endif
}

uint64_t http_server_get_max_connection_age_ns(const http_server_object *server)
{
    return server != NULL ? server->max_connection_age_ns : 0;
}

int http_server_get_max_connections(const http_server_object *server)
{
    return server != NULL ? server->max_connections : 0;
}

/* Process-wide fallback counters / view. Used for unsupervised
 * connections (server == NULL) and after http_server_free clears
 * conn->server back-pointers. The dummy counters is write-mostly garbage
 * — nothing reads its fields. The default view holds the same defaults
 * a freshly object_new'd server exposes pre-start(). */
http_server_counters_t http_server_counters_dummy = {0};
const http_server_view_t http_server_view_default = {
    .protocol_mask = HTTP_PROTO_MASK_ALL,
    .write_timeout_s = 0,
    .stream_write_buffer_bytes = 0,
    .drain_epoch_current = 0,
    .http3_idle_timeout_ms = 0,
    .http3_stream_window_bytes = 0,
    .http3_max_concurrent_streams = 0,
    .http3_peer_connection_budget = 0,
    .http3_socket_buffer_bytes = 0,
    .tls_buffer_bytes = 0,
    .http3_alt_svc_enabled = true,
    .http3_pacing = false,
    .request_scope = true,
};

/* Counters / view accessors. Always return a non-NULL pointer; callers
 * cache once at create time. */
http_server_counters_t *http_server_counters(http_server_object *server)
{
    return server != NULL ? server->counters_live : &http_server_counters_dummy;
}

const http_server_view_t *http_server_view(const http_server_object *server)
{
    return server != NULL ? &server->view : &http_server_view_default;
}

size_t http_static_handler_count(const http_server_object *server)
{
    return server != NULL ? server->static_handler_count : 0;
}

const http_static_handler_t *
http_static_handler_get(const http_server_object *server, size_t index)
{
    if (server == NULL || index >= server->static_handler_count) {
        return NULL;
    }

    return server->static_handler_mounts[index];
}

const http_static_handler_t *const *
http_static_handler_mounts(const http_server_object *server)
{
    if (server == NULL || server->static_handler_count == 0) {
        return NULL;
    }

    return (const http_static_handler_t *const *)server->static_handler_mounts;
}

/* Open-file cache accessor. The cache instance is per-server (per-worker
 * after worker-pool transfer — no cross-worker sharing, no locking).
 *
 * Effective settings derive from the registered StaticHandlers:
 *   max_entries = max(mount->cache_max_entries) over enabled mounts
 *   ttl_seconds = min(mount->cache_ttl_seconds) over enabled mounts
 *
 * Disabled (returns NULL) when no mount opts in via
 * StaticHandler::setOpenFileCache(). Mount config is append-only after
 * start() so the merge runs once and is cached via static_cache_resolved
 * — subsequent calls hit the EXPECTED branch. */
http_static_cache_t *http_static_cache_acquire(http_server_object *server)
{
    if (UNEXPECTED(server == NULL)) {
        return NULL;
    }

    if (EXPECTED(server->static_cache != NULL)) {
        return server->static_cache;
    }

    if (server->static_cache_resolved) {
        return NULL;
    }

    int32_t max_entries = 0;
    int32_t ttl_seconds = 0;
    const size_t mount_count = http_static_handler_count(server);
    for (size_t i = 0; i < mount_count; i++) {
        const http_static_handler_t *m = http_static_handler_get(server, i);

        if (m == NULL || m->cache_max_entries <= 0 || m->cache_ttl_seconds <= 0) {
            continue;
        }

        if (m->cache_max_entries > max_entries) {
            max_entries = m->cache_max_entries;
        }

        if (ttl_seconds == 0 || m->cache_ttl_seconds < ttl_seconds) {
            ttl_seconds = m->cache_ttl_seconds;
        }
    }

    server->static_cache_resolved = 1;

    if (max_entries > 0 && ttl_seconds > 0) {
        server->static_cache = http_static_cache_create(
            (size_t) max_entries, (time_t) ttl_seconds);
    }

    return server->static_cache;
}

HashTable *http_server_get_protocol_handlers(http_server_object *server)
{
    return server != NULL ? &server->protocol_handlers : NULL;
}

zend_async_scope_t *http_server_get_scope(http_server_object *server)
{
    return server != NULL ? server->server_scope : NULL;
}

http_server_config_t *http_server_get_config(http_server_object *server)
{
    if (server == NULL) return NULL;

    if (Z_TYPE(server->config) != IS_OBJECT) return NULL;
    return http_server_config_from_obj(Z_OBJ(server->config));
}

struct http_rate_limits_s *http_server_rate_limits(const http_server_object *server)
{
    return server != NULL ? server->rate_limits : NULL;
}

void *http_server_get_topic_hub(http_server_object *server)
{
    return server != NULL ? server->topic_hub : NULL;
}

/* The reliable-send drainer's cadence for this server's hub, read once when the
 * hub is created: the drainer is one timer per worker, so a per-send interval
 * could only ever be honoured for whoever armed it first. 0 means "unset" and is
 * passed on as such — room_hub_create() owns the default, so the number lives in
 * one place rather than in every caller. */
static uint32_t http_server_retry_interval_ms(http_server_object *server)
{
    const http_server_config_t *const cfg = http_server_get_config(server);

    return cfg != NULL ? cfg->ws_publish_retry_interval_ms : 0u;
}

/* The shared listen set, created on first need. Called on the thread that
 * owns the server before any worker can reach it, so no lock is needed to
 * publish the pointer itself. Returns NULL only on allocation failure. */
static http_listen_set_t *http_server_listen_set_ensure(http_server_object *server)
{
    if (server == NULL) {
        return NULL;
    }

    if (server->listen_set == NULL) {
        server->listen_set = http_listen_set_create();
    }

    return server->listen_set;
}

/* The hub is the server's: it is created through this function, fanned out to
 * the worker clones through the transfer shells and released in free_obj. The
 * room layer (room/php_room.h) asks for it rather than reaching into the struct —
 * creating it on demand is what lets a room be minted before start().
 *
 * A worker clone never mints one: it inherits the parent's through its shell, and
 * a hub created on a clone would be attached by nobody, so every publish through
 * it would report served=0 with no error to show for it. */
void *http_server_topic_hub_ensure(http_server_object *server)
{
    if (server == NULL || server->is_worker_clone) {
        return server != NULL ? server->topic_hub : NULL;
    }

    if (server->topic_hub == NULL) {
        server->topic_hub = room_hub_create(http_server_retry_interval_ms(server));
    }

    return server->topic_hub;
}

http_log_state_t *http_server_get_log_state(http_server_object *server)
{
    return server != NULL ? &server->log_state : &http_log_state_default;
}

/* Translate the config's log sinks (or the log_severity/log_stream sugar) into
 * http_log_sink_spec_t and activate the logger. Specs are validated at
 * setLogSinks() time, so reads here are unchecked; each sink's transport and
 * formatter come from the sink-type / formatter registry (http_log.c). opened[]
 * holds the per-sink stream ref only until start_sinks takes its own. */
static void http_server_start_logging(http_server_object *server,
                                      http_server_config_t *cfg)
{
    if (cfg == NULL) {
        return;
    }

    http_log_sink_spec_t specs[HTTP_LOG_MAX_SINKS];
    zval                 opened[HTTP_LOG_MAX_SINKS];
    int                  n = 0;

    for (int i = 0; i < HTTP_LOG_MAX_SINKS; i++) {
        ZVAL_UNDEF(&opened[i]);
    }

    if (Z_TYPE(cfg->log_sinks) == IS_ARRAY
        && zend_hash_num_elements(Z_ARRVAL(cfg->log_sinks)) > 0) {

        zval *elem;
        ZEND_HASH_FOREACH_VAL(Z_ARRVAL(cfg->log_sinks), elem) {
            if (n >= HTTP_LOG_MAX_SINKS) {
                break;
            }

            HashTable *spec  = Z_ARRVAL_P(elem);
            zval      *ztype = zend_hash_str_find(spec, "type", sizeof("type") - 1);

            const http_log_sink_type_t *type =
                http_log_sink_type_by_name(Z_STRVAL_P(ztype), Z_STRLEN_P(ztype));
            http_log_write_mode_t mode = HTTP_LOG_WRITE_STREAM;

            if (type == NULL) {
                continue;
            }

            /* Parenthesized to keep win32_compat.h's `open` macro (Windows only)
             * from rewriting this struct member into php_win32_ioutil_open(). */
            if (!(type->open)(spec, &opened[n], &mode)) {
                /* Unreachable target, or a parent-opened 'stream' resource
                 * that cannot cross into this worker thread (use 'file'). */
                fprintf(stderr,
                        "http_server: log sink type '%s' skipped (open failed)\n",
                        Z_STRVAL_P(ztype));
                continue;
            }

            const http_log_formatter_def_t *fdef = type->pinned_formatter;

            if (fdef == NULL) {
                zval *zfmt = zend_hash_str_find(spec, "format", sizeof("format") - 1);

                if (zfmt != NULL) {
                    fdef = http_log_formatter_by_name(Z_STRVAL_P(zfmt),
                                                      Z_STRLEN_P(zfmt));
                }
                if (fdef == NULL) {
                    fdef = http_log_formatter_by_name("plain", sizeof("plain") - 1);
                }
            }

            zval *zlvl    = zend_hash_str_find(spec, "level", sizeof("level") - 1);
            zval *backing = zend_enum_fetch_case_value(Z_OBJ_P(zlvl));
            zval *zcat    = zend_hash_str_find(spec, "category", sizeof("category") - 1);

            specs[n].category_mask = zcat != NULL
                ? http_log_category_mask(Z_STRVAL_P(zcat), Z_STRLEN_P(zcat))
                : HTTP_LOG_CAT_APP;
            specs[n].level        = (http_log_severity_t)Z_LVAL_P(backing);
            specs[n].formatter    = fdef != NULL ? fdef->fn : http_log_format_plain;
            specs[n].formatter_ud = (fdef != NULL && fdef->make_ud != NULL)
                                  ? fdef->make_ud(spec, &opened[n]) : NULL;
            specs[n].formatter_ud_free = fdef != NULL ? fdef->free_ud : NULL;
            specs[n].stream_zv    = &opened[n];
            specs[n].write_mode   = mode;
            n++;
        } ZEND_HASH_FOREACH_END();

    } else if (cfg->log_severity != 0 && Z_TYPE(cfg->log_stream) != IS_UNDEF) {
        specs[0].level             = (http_log_severity_t)cfg->log_severity;
        specs[0].category_mask     = HTTP_LOG_CAT_APP;
        specs[0].formatter         = http_log_format_plain;
        specs[0].formatter_ud      = NULL;
        specs[0].formatter_ud_free = NULL;
        specs[0].stream_zv         = &cfg->log_stream;
        specs[0].write_mode        = HTTP_LOG_WRITE_STREAM;
        n = 1;
    }

    http_log_server_start_sinks(&server->log_state, specs, n);

    /* Emits on this thread charge their drops to this server's counters — the
     * worker clone's slab slot, or the parent's own slice. */
    http_log_set_thread_drop_counter(&server->counters_live->log_records_dropped_total);

    /* The access record's duration comes from the request stamps that CoDel/
     * telemetry normally gate; an access sink is a third consumer. */
    if (server->log_state.has_access) {
        server->view.sample_stamps_enabled = true;
    }

    for (int i = 0; i < HTTP_LOG_MAX_SINKS; i++) {
        if (Z_TYPE(opened[i]) != IS_UNDEF) {
            zval_ptr_dtor(&opened[i]);
        }
    }
}

void http_server_trigger_drain(http_server_object *server)
{
    if (server == NULL) {
        return;
    }
    /* Cooldown window is in seconds (default 10s); drain_last_fired_ns
     * was stamped with the same coarse clock — apples-to-apples. Saves
     * one vdso_clock_gettime per CoDel trip. */
    const uint64_t now = http_now_coarse_ns();

    /* Cooldown: prevent oscillation when CoDel / hard-cap flap. The
     * blocked counter stays observable so operators can tune down a
     * too-aggressive cooldown that's swallowing legitimate triggers. */
    if (server->drain_cooldown_ns > 0
        && server->drain_last_fired_ns != 0
        && now - server->drain_last_fired_ns < server->drain_cooldown_ns) {
        server->counters_live->drain_events_cooldown_blocked_total++;
        return;
    }

    server->view.drain_epoch_current++;
    server->drain_last_fired_ns = now;
    server->counters_live->drain_events_reactive_total++;
}

/* Generic pull-model drain decision. Takes state by value, returns
 * updated state in a struct so callers whose flags live in bit-fields
 * (cannot have addresses taken) can write the updated values back
 * field-by-field. The proactive + reactive logic is identical to the
 * original should_drain_now — just unwound from struct access. */
http_server_drain_eval_t http_server_drain_evaluate(http_server_object *server,
                                                    bool drain_pending,
                                                    uint64_t drain_not_before_ns,
                                                    uint64_t drain_epoch_seen,
                                                    uint64_t now_ns)
{
    http_server_drain_eval_t r = {
        .should_drain        = false,
        .drain_pending       = drain_pending,
        .drain_not_before_ns = drain_not_before_ns,
        .drain_epoch_seen    = drain_epoch_seen,
    };

    if (server == NULL) {
        return r;
    }
    /* now_ns reused from caller's stamp (req->end_ns at dispose) —
     * skips a fresh zend_hrtime on the hot path. */
    const uint64_t now = now_ns;

    if (!r.drain_pending
        && server->max_connection_age_ns > 0
        && r.drain_not_before_ns != UINT64_MAX
        && now >= r.drain_not_before_ns) {
        r.drain_pending = true;
        server->counters_live->connections_drained_proactive_total++;
    }

    if (r.drain_epoch_seen < server->view.drain_epoch_current) {
        r.drain_epoch_seen = server->view.drain_epoch_current;

        if (!r.drain_pending) {
            r.drain_pending       = true;
            r.drain_not_before_ns = now;   /* immediate */
            server->counters_live->connections_drained_reactive_total++;
        }
    }

    r.should_drain = r.drain_pending
        && r.drain_not_before_ns != UINT64_MAX
        && now >= r.drain_not_before_ns;
    return r;
}

bool http_server_should_drain_now(http_server_object *server,
                                  http_connection_t *conn,
                                  uint64_t now_ns)
{
    if (conn == NULL) {
        return false;
    }

    const http_server_drain_eval_t r = http_server_drain_evaluate(server,
        conn->drain_pending != 0,
        conn->drain_not_before_ns,
        conn->drain_epoch_seen,
        now_ns);
    conn->drain_pending       = r.drain_pending;
    conn->drain_not_before_ns = r.drain_not_before_ns;
    conn->drain_epoch_seen    = r.drain_epoch_seen;
    return r.should_drain;
}
/* }}} */

/* Intrusive connection-list maintenance. Prepend on register, walk + unlink
 * on unregister. O(N) unregister is fine — N is small in practice (matches
 * active_connections counter, which is bounded by max_connections). The
 * list exists solely so http_server_free can clear conn->server back-
 * pointers before the server struct is freed. */
/* Public arena accessor — http_connection.c uses it to allocate /
 * free conn slots without seeing the http_server_object internals. */
conn_arena_t *http_server_arena(http_server_object *server)
{
    return &server->conn_arena;
}

/* Bind a freshly-allocated conn to its owning server's hot-path
 * slices. Called by http_connection_spawn after http_connection_create
 * has obtained a slot from the arena. */
void http_server_bind_connection(http_server_object *server,
                                 struct _http_connection_t *conn)
{
    if (server == NULL || conn == NULL) {
        return;
    }

    http_connection_t *real = (http_connection_t *)conn;
    real->counters  = server->counters_live;
    real->view      = &server->view;
    real->log_state = &server->log_state;
    /* Live config pointer for hot-path readers (compression, future
     * inline accessors). Same NULL-on-server-free discipline as the
     * other cached pointers. */
    if (Z_TYPE(server->config) == IS_OBJECT) {
        real->config = http_server_config_from_obj(Z_OBJ(server->config));
    } else {
        real->config = NULL;
    }
}

/* Connection close hook. Drives active_connections-- and the hysteresis
 * resume trigger. Timings are not reported here — each request already
 * reported its full timing via http_server_on_request_sample. */
void http_server_on_connection_close(http_server_object *server)
{
    if (!server) {
        return;
    }

    if (server->counters_live->active_connections > 0) {
        server->counters_live->active_connections--;
    }

    if (server->listeners_paused
        && server->counters_live->active_connections <= server->pause_low) {
        http_server_resume_listeners(server);
    }
}

/* {{{ proto HttpServer::__construct(HttpServerConfig $config) */
ZEND_METHOD(TrueAsync_HttpServer, __construct)
{
    (void)return_value;
    zval *config_zval;

    ZEND_PARSE_PARAMETERS_START(1, 1)
        Z_PARAM_OBJECT_OF_CLASS(config_zval, http_server_config_ce)
    ZEND_PARSE_PARAMETERS_END();

    http_server_object *server = Z_HTTP_SERVER_P(ZEND_THIS);

    /* Store config reference */
    ZVAL_COPY(&server->config, config_zval);

    /* Lock config to prevent modifications after server creation */
    http_server_config_lock(Z_OBJ_P(config_zval));
}
/* }}} */

static void http_server_teardown(http_server_object *server);

/* Throws when the object was torn down while still referenced (a pool
 * worker's clone after its run): its config and handlers are gone. */
static bool http_server_refuse_torn_down(const http_server_object *server)
{
    if (EXPECTED(!server->torn_down)) {
        return false;
    }

    zend_throw_exception(http_server_runtime_exception_ce,
        "Server is torn down: its pool worker has finished", 0);
    return true;
}

/* {{{ proto HttpServer::addHttpHandler(callable $handler): static */
ZEND_METHOD(TrueAsync_HttpServer, addHttpHandler)
{
    http_server_object *server = Z_HTTP_SERVER_P(ZEND_THIS);

    if (http_server_refuse_torn_down(server)) {
        return;
    }

    if (server->running) {
        zend_throw_exception(http_server_runtime_exception_ce,
            "Cannot add handler while server is running", 0);
        return;
    }

    http_protocol_add_handler_internal(
        INTERNAL_FUNCTION_PARAM_PASSTHRU,
        &server->protocol_handlers,
        HTTP_PROTOCOL_HTTP1,
        Z_OBJ_P(ZEND_THIS)
    );
    /* addHttpHandler registers a handler for plain HTTP requests.
     * Historically this serves both HTTP/1 and HTTP/2 on the same port
     * (curl --http1.1 and curl --http2 both end up in the same PHP
     * callback); h2-only deployments use addHttp2Handler exclusively. */
    server->view.protocol_mask |= http_protocol_registration_mask(HTTP_PROTOCOL_HTTP1);
}
/* }}} */

/* {{{ proto HttpServer::addStaticHandler(StaticHandler $handler): static */
ZEND_METHOD(TrueAsync_HttpServer, addStaticHandler)
{
    zval *handler_zv = NULL;

    ZEND_PARSE_PARAMETERS_START(1, 1)
        Z_PARAM_OBJECT_OF_CLASS(handler_zv, http_static_handler_ce)
    ZEND_PARSE_PARAMETERS_END();

    http_server_object *server = Z_HTTP_SERVER_P(ZEND_THIS);

    if (http_server_refuse_torn_down(server)) {
        return;
    }

    if (server->running) {
        zend_throw_exception(http_server_runtime_exception_ce,
            "Cannot add static handler while server is running", 0);
        return;
    }

    zend_object *handler_obj = Z_OBJ_P(handler_zv);
    http_static_handler_t *mount = http_static_handler_from_obj(handler_obj);

    if (UNEXPECTED(mount == NULL || mount->url_prefix == NULL)) {
        zend_throw_exception(http_server_invalid_argument_exception_ce,
            "StaticHandler is not initialised", 0);
        return;
    }

    if (server->static_handler_count >= server->static_handler_capacity) {
        const size_t new_cap = server->static_handler_capacity == 0
            ? 4
            : server->static_handler_capacity * 2;
        server->static_handler_mounts = server->static_handler_mounts
            ? erealloc(server->static_handler_mounts,
                       sizeof(http_static_handler_t *) * new_cap)
            : emalloc(sizeof(http_static_handler_t *) * new_cap);
        server->static_handler_objects = server->static_handler_objects
            ? erealloc(server->static_handler_objects,
                       sizeof(zend_object *) * new_cap)
            : emalloc(sizeof(zend_object *) * new_cap);
        server->static_handler_capacity = new_cap;
    }

    /* Lock the draft, then freeze it into a refcounted persistent
     * shared snapshot. The server stores the snapshot pointer; worker-
     * pool TRANSFER then becomes pointer-copy + addref (issue #13). The
     * userland StaticHandler PHP object is pinned solely so callers can
     * keep a handle without invalidating the snapshot it produced. */
    http_static_handler_lock(mount);

    http_static_handler_t *frozen = http_static_handler_freeze(mount);

    if (UNEXPECTED(frozen == NULL)) {
        zend_throw_exception(http_server_runtime_exception_ce,
            "StaticHandler freeze failed (out of memory)", 0);
        return;
    }

    GC_ADDREF(handler_obj);
    server->static_handler_objects[server->static_handler_count] = handler_obj;
    server->static_handler_mounts[server->static_handler_count]  = frozen;
    server->static_handler_count++;

    /* Mark H1 + H2 as protocols this server speaks — symmetric with
     * the addHttpHandler convention. With the H2 static fast-path
     * landed (issue #13 step 2), a static-only deployment now serves
     * the same mount uniformly over both versions on the same port.
     * (H3 lands in PR #3.) start() preflight uses static_handler_count
     * separately. */
    server->view.protocol_mask |= HTTP_PROTO_MASK_HTTP1 | HTTP_PROTO_MASK_HTTP2;

    RETURN_OBJ_COPY(Z_OBJ_P(ZEND_THIS));
}
/* }}} */

/* {{{ proto HttpServer::addRateLimit(RateLimit $rule): static */
ZEND_METHOD(TrueAsync_HttpServer, addRateLimit)
{
    zval *rule_zv = NULL;

    ZEND_PARSE_PARAMETERS_START(1, 1)
        Z_PARAM_OBJECT_OF_CLASS(rule_zv, http_rate_limit_ce)
    ZEND_PARSE_PARAMETERS_END();

    http_server_object *server = Z_HTTP_SERVER_P(ZEND_THIS);

    if (http_server_refuse_torn_down(server)) {
        return;
    }

    if (server->running) {
        zend_throw_exception(http_server_runtime_exception_ce,
            "Cannot add a rate limit while server is running", 0);
        RETURN_THROWS();
    }

    if (!http_rate_limits_add(&server->rate_limits, Z_OBJ_P(rule_zv))) {
        RETURN_THROWS();
    }

    RETURN_OBJ_COPY(Z_OBJ_P(ZEND_THIS));
}
/* }}} */

/* {{{ proto HttpServer::addWebSocketHandler(callable $handler): static */
ZEND_METHOD(TrueAsync_HttpServer, addWebSocketHandler)
{
    http_server_object *server = Z_HTTP_SERVER_P(ZEND_THIS);

    if (http_server_refuse_torn_down(server)) {
        return;
    }

    if (server->running) {
        zend_throw_exception(http_server_runtime_exception_ce,
            "Cannot add handler while server is running", 0);
        return;
    }

    /* Registering the handler is what enables WebSocket — there is no
     * separate flag to set (enableWebSocket() is a legacy no-op). */
    http_protocol_add_handler_internal(
        INTERNAL_FUNCTION_PARAM_PASSTHRU,
        &server->protocol_handlers,
        HTTP_PROTOCOL_WEBSOCKET,
        Z_OBJ_P(ZEND_THIS)
    );
    server->view.protocol_mask |= http_protocol_registration_mask(HTTP_PROTOCOL_WEBSOCKET);
}
/* }}} */

/* {{{ proto HttpServer::addHttp2Handler(callable $handler): static */
ZEND_METHOD(TrueAsync_HttpServer, addHttp2Handler)
{
    http_server_object *server = Z_HTTP_SERVER_P(ZEND_THIS);

    if (http_server_refuse_torn_down(server)) {
        return;
    }

    if (server->running) {
        zend_throw_exception(http_server_runtime_exception_ce,
            "Cannot add handler while server is running", 0);
        return;
    }

    /* Store handler - will be used when HTTP/2 support is implemented */
    http_protocol_add_handler_internal(
        INTERNAL_FUNCTION_PARAM_PASSTHRU,
        &server->protocol_handlers,
        HTTP_PROTOCOL_HTTP2,
        Z_OBJ_P(ZEND_THIS)
    );
    server->view.protocol_mask |= http_protocol_registration_mask(HTTP_PROTOCOL_HTTP2);
}
/* }}} */

/* {{{ proto HttpServer::addGrpcHandler(callable $handler): static */
ZEND_METHOD(TrueAsync_HttpServer, addGrpcHandler)
{
    http_server_object *server = Z_HTTP_SERVER_P(ZEND_THIS);

    if (http_server_refuse_torn_down(server)) {
        return;
    }

    if (server->running) {
        zend_throw_exception(http_server_runtime_exception_ce,
            "Cannot add handler while server is running", 0);
        return;
    }

    http_protocol_add_handler_internal(
        INTERNAL_FUNCTION_PARAM_PASSTHRU,
        &server->protocol_handlers,
        HTTP_PROTOCOL_GRPC,
        Z_OBJ_P(ZEND_THIS)
    );

    server->view.protocol_mask |= http_protocol_registration_mask(HTTP_PROTOCOL_GRPC);
}
/* }}} */

/* Wait event handlers — used to block start() until stop() is called.
 * The signatures are fixed by zend_async's event-vtable contract.
 *
 * start/stop must participate in TrueAsync's active_event_count: the
 * scheduler's deadlock detector fires when (a) a coroutine is parked,
 * (b) libuv has zero active handles, and (c) active_event_count == 0.
 * Under heavy QUIC load, libuv's recv multishot can transiently report
 * zero ready handles between batches; if our park event isn't counted,
 * the detector sees count==0 and aborts the process with
 * Async\DeadlockError even though new datagrams are about to arrive.
 *
 * Pattern mirrors libuv_trigger_event_start/stop (which counts loop_ref).
 * loop_ref_count guards against re-entry from add_callback paths that
 * may call start a second time before stop. */
static bool server_wait_event_start(zend_async_event_t *event)
{
    if (UNEXPECTED(ZEND_ASYNC_EVENT_IS_CLOSED(event))) {
        return true;
    }

    if (event->loop_ref_count > 0) {
        event->loop_ref_count++;
        return true;
    }

    event->loop_ref_count = 1;
    ZEND_ASYNC_INCREASE_EVENT_COUNT(event);
    return true;
}

static bool server_wait_event_stop(zend_async_event_t *event)
{
    if (event->loop_ref_count == 0) {
        return true;
    }

    if (event->loop_ref_count > 1) {
        event->loop_ref_count--;
        return true;
    }

    event->loop_ref_count = 0;
    ZEND_ASYNC_DECREASE_EVENT_COUNT(event);
    return true;
}

static bool server_wait_event_add_callback(zend_async_event_t *event, zend_async_event_callback_t *callback) {
    return zend_async_callbacks_push(event, callback);
}

static bool server_wait_event_del_callback(zend_async_event_t *event, zend_async_event_callback_t *callback) {
    return zend_async_callbacks_remove(event, callback);
}

static bool server_wait_event_replay(zend_async_event_t *event, zend_async_event_callback_t *callback, zval *result, zend_object **exception) {
    (void)event; (void)callback; (void)result; (void)exception;
    return false;
}

static zend_string *server_wait_event_info(zend_async_event_t *event) {
    (void)event;
    return zend_string_init("HttpServer waiting", sizeof("HttpServer waiting") - 1, 0);
}

static bool server_wait_event_dispose(zend_async_event_t *event) {
    if (ZEND_ASYNC_EVENT_REFCOUNT(event) > 1) {
        ZEND_ASYNC_EVENT_DEL_REF(event);
        return true;
    }

    if (ZEND_ASYNC_EVENT_REFCOUNT(event) == 1) {
        ZEND_ASYNC_EVENT_DEL_REF(event);
    }

    zend_async_callbacks_free(event);
    efree(event);
    return true;
}

/* Create wait event for server blocking */
static zend_async_event_t *create_server_wait_event(void)
{
    zend_async_event_t *event = ecalloc(1, sizeof(zend_async_event_t));
    event->ref_count = 1;
    event->start = server_wait_event_start;
    event->stop = server_wait_event_stop;
    event->add_callback = server_wait_event_add_callback;
    event->del_callback = server_wait_event_del_callback;
    event->replay = server_wait_event_replay;
    event->info = server_wait_event_info;
    event->dispose = server_wait_event_dispose;
    return event;
}

/* Suspends `co` until `scope` completes or `grace_ms` passes. The timer and the
 * subscription belong to the coroutine's waker, so a bailout out of the wait
 * leaves nothing armed once the waker is cleaned. Returns false when an exception
 * or a cancellation of `co` ended the wait. */
static bool http_server_scope_await_completion(zend_async_scope_t *scope, zend_coroutine_t *co,
                                               const zend_ulong grace_ms)
{
    if (zend_async_waker_new_with_timeout(co, grace_ms, NULL) == NULL) {
        zend_clear_exception();
        return false;
    }

    if (zend_async_resume_when(co, &scope->event, false, zend_async_waker_callback_resolve, NULL)) {
        ZEND_ASYNC_SUSPEND();
    }

    zend_async_waker_clean(co);

    if (EG(exception)) {
        zend_clear_exception(); /* a handler threw, or start() was cancelled */
        return false;
    }

    return true;
}

/* A request that runs in a scope of its own, and that scope has not been cancelled: a cancelled one
 * counts as done. */
static zend_async_scope_t *http_server_scope_live_request(const zend_async_scope_t *scope)
{
    for (uint32_t i = 0; i < scope->scopes.length; i++) {
        if (false == ZEND_ASYNC_SCOPE_IS_COMPLETELY_DONE(scope->scopes.data[i])) {
            return scope->scopes.data[i];
        }
    }

    return NULL;
}

/* Lets the requests that began after `scope` was cancelled end within `grace_ms`. The completion of a
 * cancelled scope cannot be awaited, but it notifies each time one of its requests ends. */
static void http_server_scope_await_late_requests(zend_async_scope_t *scope, zend_coroutine_t *co,
                                                  const zend_ulong grace_ms)
{
    const uint64_t deadline = zend_hrtime() + (uint64_t) grace_ms * 1000000u;

    while (http_server_scope_live_request(scope) != NULL) {
        const uint64_t now = zend_hrtime();

        if (now >= deadline
            || !http_server_scope_await_completion(scope, co, (zend_ulong) ((deadline - now) / 1000000u) + 1)) {
            return;
        }
    }
}

/* Cancels those requests: cancelling the scope again does not reach them. The handlers that were
 * cancelled with the scope are left to finish their finally blocks. */
static void http_server_scope_cancel_late_requests(zend_async_scope_t *scope)
{
    for (uint32_t i = 0; i < scope->scopes.length; i++) {
        zend_async_scope_t *const request_scope = scope->scopes.data[i];

        if (false == ZEND_ASYNC_SCOPE_IS_COMPLETELY_DONE(request_scope)) {
            request_scope->catch_or_cancel(request_scope, NULL, scope, NULL, false, false, true);

            if (EG(exception)) {
                zend_clear_exception();
            }
        }
    }
}

/* Gives up server_scope and the reference on its object. The scope is freed at once when it is empty;
 * otherwise its coroutines are cancelled and it goes with the last of them. */
static void http_server_release_scope(http_server_object *server)
{
    zend_async_scope_t *const scope = server->server_scope;
    zend_object *const scope_object = server->scope_object;

    server->server_scope = NULL;
    server->scope_object = NULL;

    if (scope == NULL) {
        return;
    }

    ZEND_ASYNC_SCOPE_CLR_OWNER_PINNED(scope);

    /* At request shutdown the destructor of the object may have run before this: it cancelled the
     * coroutines, but the pin kept the scope. */
    const bool object_destroyed = scope->scope_object == NULL;

    OBJ_RELEASE(scope_object);

    if (object_destroyed) {
        scope->try_to_dispose(scope);
    }
}

/* Graceful-shutdown drain (issue #74): empty server_scope before it is
 * disposed. Runs on the start() coroutine after stop() wakes it — not inside
 * stop(), which may be called from a handler that lives in server_scope. Waits
 * for the scope within the grace window, then cancels it and awaits the
 * cancellation, all through the C scope API: no PHP frame holds the Scope
 * object, so a bailout inside the wait leaves no reference to it behind. */
static void http_server_drain_scope(http_server_object *server)
{
    zend_async_scope_t *const scope = server->server_scope;

    if (scope == NULL || server->scope_drained) {
        return;
    }

    /* Need a real coroutine to suspend on. In scheduler/teardown context we
     * cannot await — leave scope_drained unset so a later call may retry. */
    zend_coroutine_t *const co = ZEND_ASYNC_CURRENT_COROUTINE;

    if (co == NULL || ZEND_ASYNC_IS_SCHEDULER_CONTEXT || false == ZEND_ASYNC_ON) {
        return;
    }

    /* After a bailout the teardown neither suspends nor calls PHP; the scope is
     * left undrained and its release cancels the handlers. */
    if (server->after_bailout) {
        return;
    }

    const zend_ulong grace_ms = (zend_ulong) server->shutdown_timeout_s * 1000u;

    /* The scope may be cancelled while the server goes on: a scope around start() that lets its
     * coroutines go on was cancelled. The requests since then are owed the same as without that. Only a
     * request with a scope of its own can be told from the cancelled ones. When a cancellation of
     * the scope around start() has ended the server, there is no timeout. A graceful shutdown cancels every
     * coroutine itself, also when it begins during the wait. */
    const bool late_requests = ZEND_ASYNC_SCOPE_IS_CANCELLED(scope) && server->view.request_scope
        && false == ZEND_ASYNC_SCOPE_IS_CLOSED(scope) && false == ZEND_ASYNC_GRACEFUL_SHUTDOWN;

    if (grace_ms > 0 && false == ZEND_ASYNC_SCOPE_IS_COMPLETED(scope)) {
        http_server_scope_await_completion(scope, co, grace_ms);
    } else if (grace_ms > 0 && late_requests && false == server->cancelled_with_scope) {
        http_server_scope_await_late_requests(scope, co, grace_ms);
    }

    if (late_requests && false == ZEND_ASYNC_GRACEFUL_SHUTDOWN) {
        http_server_scope_cancel_late_requests(scope);
    }

    /* server_scope is non-dispose-safely (see start()), so the cancel hard-
     * terminates the handlers rather than zombifying them. A scope that an
     * exception nobody caught has cancelled counts as completed while its
     * handlers still end, and while requests that came later still run. */
    if (false == ZEND_ASYNC_SCOPE_IS_COMPLETED(scope) || ZEND_ASYNC_SCOPE_IS_CANCELLED(scope)) {
        ZEND_ASYNC_SCOPE_CANCEL(scope, NULL, false, ZEND_ASYNC_SCOPE_IS_DISPOSE_SAFELY(scope));
        ZEND_ASYNC_SCOPE_AWAIT_AFTER_CANCELLATION(scope, co, NULL, NULL, NULL);

        if (EG(exception)) {
            zend_clear_exception();
        }
    }

    server->scope_drained = true;
}

/* Accept callback — fired once per accepted connection by the reactor.
 * `result` points to the accepted client socket fd (zend_socket_t) the
 * reactor extracted from libuv; `exception` is set on accept failures.
 * No manual accept() loop here — libuv's uv_listen drains the backlog
 * and notifies us per connection. */
static void http_server_accept_callback_run(
    zend_async_event_t *event,
    zend_async_event_callback_t *callback,
    void *result,
    zend_object *exception)
{
    (void)callback;

    http_server_object *server = current_server;

    if (!server || server->stopping) {
        return;
    }

    if (UNEXPECTED(exception != NULL)) {
        /* Accept error — reactor already attached the exception; drop it
         * here to avoid stopping the loop for a transient per-connection
         * failure. */
        server->counters_live->accept_errors_total++;
        return;
    }

    if (UNEXPECTED(result == NULL)) {
        return;
    }

    php_socket_t client_fd = *(const zend_socket_t *)result;

    if (client_fd == SOCK_ERR) {
        return;
    }

    /* Hard-cap safety net. Under normal operation listeners_paused will
     * already be true here (either CoDel or hysteresis flipped it), so
     * we rarely take this path. But the pause transition can race with
     * an accept already in flight — reject such strays cheaply with
     * 503 rather than spawning a connection we can't serve. */
    if (server->max_connections > 0 &&
        server->counters_live->active_connections >= (uint64_t)server->max_connections) {
        const char *response = "HTTP/1.1 503 Service Unavailable\r\n"
                               "Content-Length: 19\r\n"
                               "Connection: close\r\n\r\n"
                               "Service Unavailable";
        send(client_fd, response, (int)strlen(response), MSG_NOSIGNAL);
        closesocket(client_fd);
        server->counters_live->accepts_refused_at_cap_total++;
        /* Make sure listeners are paused so we stop accepting new ones. */
        if (!server->listeners_paused) {
            /* Race fallback — still counts as overload, drain existing. */
            http_server_pause_listeners(server, /*drain_connections=*/true);
        }

        return;
    }

    /* Pre-accept sanity check: at least one HTTP-family handler must be
     * registered, OR at least one static mount (issue #13). Actual
     * handler selection happens later, after protocol detection
     * matches the connection to a specific strategy. */
    zend_fcall_t *handler =
        http_protocol_get_handler(&server->protocol_handlers, HTTP_PROTOCOL_HTTP1);

    if (handler == NULL) {
        handler = http_protocol_get_handler(&server->protocol_handlers, HTTP_PROTOCOL_HTTP2);
    }

    /* gRPC-only servers register no h1/h2 handler — accept anyway */
    const bool accept_grpc =
        http_protocol_has_handler(&server->protocol_handlers, HTTP_PROTOCOL_GRPC);

    if (UNEXPECTED(handler == NULL && server->static_handler_count == 0
                   && !accept_grpc)) {
        closesocket(client_fd);
        return;
    }

    /* Match the firing listen_event back to its row so we know whether
     * this accept belongs to a TLS listener AND which protocol mask it
     * carries. MAX_LISTENERS is tiny (16), the scan is effectively free. */
    tls_context_t *conn_tls_ctx = NULL;
    uint32_t conn_protocol_mask = server->view.protocol_mask;
    for (size_t i = 0; i < server->listener_count; i++) {
        if (server->listeners[i].listen_event != NULL
            && &server->listeners[i].listen_event->base == event) {
            conn_protocol_mask = server->listeners[i].protocol_mask;
#ifdef HAVE_OPENSSL
            if (server->listeners[i].tls) {
                conn_tls_ctx = server->tls_ctx;
            }
#endif
            break;
        }
    }

    if (!http_connection_spawn(
            client_fd,
            server->server_scope,
            handler,
            seconds_to_ms_clamped(server->read_timeout_s),
            seconds_to_ms_clamped(server->view.write_timeout_s),
            seconds_to_ms_clamped(server->keepalive_timeout_s),
            server,
            conn_tls_ctx,
            conn_protocol_mask)) {
        /* spawn() closed the fd itself; nothing to undo since we bump
         * active_connections only after success. */
        return;
    }

    server->counters_live->active_connections++;
    /* total_requests is NOT bumped here — accept counts connections, not
     * requests. It lives in http_server_on_request_sample, fired once per
     * completed request (including each keep-alive request). */

    /* Hard-cap trigger: at or above pause_high, stop polling the listen
     * fd so new SYNs pile up in the kernel backlog rather than in us.
     * Overload → drain existing connections too. */
    if (!server->listeners_paused
        && server->pause_high > 0
        && server->counters_live->active_connections >= server->pause_high) {
        http_server_pause_listeners(server, /*drain_connections=*/true);
    }
}

static void http_server_accept_callback(
    zend_async_event_t *event,
    zend_async_event_callback_t *callback,
    void *result,
    zend_object *exception)
{
    http_oom_scope_t oom_scope;
    http_oom_scope_begin(&oom_scope);
    http_server_accept_callback_run(event, callback, result, exception);
    http_oom_scope_forgive(&oom_scope);
}

/* {{{ Built-in worker pool — issue #11.
 *
 * Each worker runs a C handler on a thread spawned via the C-level
 * pool->submit_internal API. One persistent shell per worker (the
 * snapshot deep-copy machinery is not concurrency-safe, so workers
 * cannot share). All shells live in a single pemalloc'd array on the
 * parent server; lifetime equals the parent's — http_server_free
 * releases the array. */

typedef struct {
    zval                server_transit;   /* per-worker persistent shell */
    zend_async_event_t *done_event;       /* completion future from submit_internal — owned here */
} pool_worker_ctx_t;

/* A cohort reload() replaced with some of its task futures still unresolved. */
typedef struct pool_retired_cohort_s {
    struct pool_retired_cohort_s *next;
    pool_worker_ctx_t            *ctxs;   /* shells released; done_event NULL once released */
    int                           count;
} pool_retired_cohort_t;

static void http_server_release_worker_shell(zval *transit);

/* Releases the futures of `ctxs` that have resolved and returns how many have
 * not. A resolved future has already run pool_worker_done_cb; releasing one that
 * has not would drop its completion and leave pool_await_state->pending above
 * zero for good. */
static int pool_cohort_release_resolved(pool_worker_ctx_t *ctxs, const int count)
{
    int unresolved = 0;

    for (int i = 0; i < count; i++) {
        zend_async_event_t *const ev = ctxs[i].done_event;

        if (ev == NULL) {
            continue;
        }

        if (!ZEND_ASYNC_EVENT_IS_CLOSED(ev)) {
            unresolved++;
            continue;
        }

        ctxs[i].done_event = NULL;
        ZEND_ASYNC_EVENT_RELEASE(ev);
    }

    return unresolved;
}

/* Frees every retired cohort whose futures have all resolved. */
static void pool_retired_sweep(http_server_object *server)
{
    pool_retired_cohort_t **link = (pool_retired_cohort_t **) &server->pool_retired;

    while (*link != NULL) {
        pool_retired_cohort_t *const cohort = *link;

        if (pool_cohort_release_resolved(cohort->ctxs, cohort->count) > 0) {
            link = &cohort->next;
            continue;
        }

        *link = cohort->next;
        pefree(cohort->ctxs, 1);
        pefree(cohort, 1);
    }
}

/* Frees every retired cohort, resolved or not. For start_pool's cleanup only:
 * after its drain pending is zero, so every future has resolved, and the
 * pool_await_state their callback points into is still alive. */
static void pool_retired_release_all(http_server_object *server)
{
    pool_retired_cohort_t *cohort = server->pool_retired;

    server->pool_retired = NULL;

    while (cohort != NULL) {
        pool_retired_cohort_t *const next = cohort->next;

        for (int i = 0; i < cohort->count; i++) {
            if (cohort->ctxs[i].done_event != NULL) {
                ZEND_ASYNC_EVENT_RELEASE(cohort->ctxs[i].done_event);
            }
        }

        pefree(cohort->ctxs, 1);
        pefree(cohort, 1);
        cohort = next;
    }
}

typedef struct {
    int                          pending;     /* workers not yet done */
    int                          failed;      /* workers whose submission was rejected */
    int                          fatal;       /* of those, workers ended by a fatal error */
    zend_async_event_t          *all_done;    /* fires when pending == 0 */
    zend_async_event_callback_t  cb;          /* embedded — recovered via offsetof */
    zend_function              *protect;
    zval                        drain_closure;
    zend_object                *shutdown_exception; /* owned; rethrown after the join */
    bool                        shutdown_was_graceful;
    bool                        bailout;
} pool_await_state_t;

/* False once the engine refuses every call (memory exhausted, or the request is
 * no longer active): a zend_call_* then fails with a fatal of its own. */
static zend_always_inline bool http_server_engine_takes_calls(void)
{
    return EG(active) && !ZEND_HAS_OOM();
}

static void pool_notify_quiesced(http_server_object *server, pool_await_state_t *st)
{
    if (st->pending == 0 && !server->reload_in_progress && st->all_done != NULL) {
        ZEND_ASYNC_CALLBACKS_NOTIFY(st->all_done, NULL, NULL);
    }
}

/* Called directly for an already protected coroutine, otherwise by Async\protect.
 * The parent owns all_done throughout the join; cancellation retracts only its
 * subscription. Never retire shared transport from a cancelled wait alone. */
static void http_server_pool_drain(http_server_object *server)
{
    pool_await_state_t *const st = server->pool_await_state;
    zend_coroutine_t *const co = ZEND_ASYNC_CURRENT_COROUTINE;

    while (st->pending != 0 || server->reload_in_progress) {
        http_bailout_state_t state;
        http_bailout_state_save(&state);
        zend_try {
            ZEND_ASYNC_WAKER_NEW(co);
            zend_async_resume_when(co, st->all_done, false,
                                   zend_async_waker_callback_resolve, NULL);
            if (st->pending != 0 || server->reload_in_progress) {
                ZEND_ASYNC_SUSPEND();
            }
        } zend_catch {
            http_bailout_state_restore(&state);
            st->bailout = true;
        } zend_end_try();
        zend_async_waker_clean(co);

        /* The scheduler unwinds each coroutine once and never resumes it: a
         * second suspend would park this one for good. The caller joins the
         * threads instead. */
        if (st->bailout) {
            return;
        }

        /* Protection defers ordinary cancellation. A forced scheduler unwind
         * can still wake us: preserve the join condition, not the wake reason. */
        if (EG(exception) != NULL) zend_clear_exception();
    }
}

static ZEND_NAMED_FUNCTION(http_server_pool_drain_closure)
{
    ZEND_PARSE_PARAMETERS_NONE();
    http_server_pool_drain(Z_HTTP_SERVER_P(ZEND_THIS));
    RETURN_NULL();
}

static bool http_server_pool_prepare_drain(pool_await_state_t *st, zval *this_zv)
{
    st->protect = zend_hash_str_find_ptr(EG(function_table),
                                       ZEND_STRL("async\\protect"));
    if (st->protect == NULL || ZEND_ASYNC_CURRENT_COROUTINE == NULL
        || ZEND_ASYNC_WAKER_NEW(ZEND_ASYNC_CURRENT_COROUTINE) == NULL) {
        zend_throw_exception(http_server_runtime_exception_ce,
                             "Cannot prepare worker pool shutdown", 0);
        return false;
    }

    zend_internal_function fn = {0};
    fn.type = ZEND_INTERNAL_FUNCTION;
    fn.function_name = zend_string_init(ZEND_STRL("http_server_pool_drain"), 0);
    fn.scope = http_server_ce;
    fn.handler = http_server_pool_drain_closure;
    zend_create_closure(&st->drain_closure, (zend_function *)&fn,
                        http_server_ce, http_server_ce, Z_OBJ_P(this_zv));
    zend_string_release(fn.function_name);
    return EG(exception) == NULL;
}

/* Code of the exception pool_worker_handler rejects its task with when a fatal
 * error ended the worker's run, so the parent tells it from a worker that never
 * started. */
#define POOL_WORKER_FATAL_CODE 0x7a5f

static void pool_worker_handler(zend_async_event_t *event, void *vctx)
{
    (void)event;
    pool_worker_ctx_t *wctx = (pool_worker_ctx_t *)vctx;

    volatile zval server_slot;
    zval *const server_zv = (zval *)&server_slot;
    volatile bool bailout = false;
    http_bailout_state_t state;
    http_bailout_state_save(&state);
    ZVAL_UNDEF(server_zv);
    zend_try {
        ZEND_ASYNC_THREAD_LOAD_ZVAL_TOPLEVEL(server_zv, &wctx->server_transit);

        if (EXPECTED(Z_TYPE_P(server_zv) == IS_OBJECT)) {
            fiu_do_on("server/pool/worker_start_bailout", zend_bailout());
            zend_call_method_with_0_params(Z_OBJ_P(server_zv), NULL, NULL, "start", NULL);
            /* Exception in worker is captured by the future state via the
             * ext/async dispatcher — clear locally so the handler returns
             * cleanly. Log loudly first: a silently-cleared worker exception
             * means one whole thread's worth of accept capacity is gone for
             * the rest of the process lifetime, and we'd otherwise have no
             * visibility into the loss. */
            if (UNEXPECTED(EG(exception))) {
                zend_object  *ex      = EG(exception);
                const char   *cls     = ZSTR_VAL(ex->ce->name);
                zval         *msg_zv  = zend_read_property(ex->ce, ex,
                                            "message", sizeof("message") - 1,
                                            /*silent=*/1, NULL);
                const char   *msg     = (msg_zv != NULL && Z_TYPE_P(msg_zv) == IS_STRING)
                                            ? Z_STRVAL_P(msg_zv) : "";
                fprintf(stderr,
                    "[true-async-server] worker thread died: %s: %s\n",
                    cls, msg);
                fflush(stderr);
                zend_clear_exception();
            } else {
                /* normal on reload/stop; while running points at a swallowed bailout */
                fprintf(stderr,
                    "[true-async-server] worker exited\n");
                fflush(stderr);
            }
        } else {
            fprintf(stderr,
                "[true-async-server] worker thread: server transfer failed\n");
            fflush(stderr);
        }

    } zend_catch {
        http_bailout_state_restore(&state);
        bailout = true;
    } zend_end_try();

    /* A bailout out of a suspended start() leaves its waker's events armed,
     * the drain's grace timer among them, and that timer keeps the worker's
     * loop alive past its end. */
    if (bailout && ZEND_ASYNC_CURRENT_COROUTINE != NULL) {
        zend_async_waker_clean(ZEND_ASYNC_CURRENT_COROUTINE);
    }

    /* Tear the clone down before the dispatcher can resolve this task: the
     * parent destroys the reactor pool once every task is done, and the
     * clone's delivery owner still points at it. Do not catch-and-return from
     * a bailout inside the teardown: that would acknowledge quiescence with
     * live gates/producers.
     *
     * The release below does not always free the clone: a bailout skips
     * zend_call_function's unpin of $this, and a handler that captured the
     * server makes a cycle. A clone that lives on to request shutdown would
     * keep this thread's loop running with an armed listener, and request
     * shutdown waits for that loop. On a clean exit the run has released
     * nearly everything already. */
    if (Z_TYPE_P(server_zv) == IS_OBJECT) {
        Z_HTTP_SERVER_P(server_zv)->after_bailout = bailout;
        http_server_teardown(Z_HTTP_SERVER_P(server_zv));
    }

    zval_ptr_dtor(server_zv);
    if (bailout) {
        zend_throw_exception(http_server_runtime_exception_ce,
                             "Worker ended by a fatal error", POOL_WORKER_FATAL_CODE);
    }
    /* ctx is part of a cohort array the parent owns and frees (reload(),
     * start_pool's cleanup, http_server_free); nothing here reads it after the
     * LOAD above. */
}

/* No-op: st->cb is embedded in pool_await_state and shared, so a disposed
 * future's callbacks_free() must not free it (a NULL dispose would also crash). */
static void pool_worker_cb_dispose(zend_async_event_callback_t *cb,
                                   zend_async_event_t *event)
{
    (void)cb; (void)event;
}

static void pool_worker_done_cb(zend_async_event_t *event,
                                zend_async_event_callback_t *cb,
                                void *result, zend_object *exception)
{
    (void)event; (void)result;
    /* Callbacks fire on the parent thread (cross-thread wakeup is
     * already serialized by the reactor) — no atomicity needed. */
    pool_await_state_t *st = (pool_await_state_t *)
        ((char *)cb - offsetof(pool_await_state_t, cb));

    /* A rejected submission means either that pool_worker_handler never ran (the
     * pool failed the task before any worker could take it: a bootloader that
     * threw, a shell that would not transfer) or that it ran and a fatal error
     * ended it (POOL_WORKER_FATAL_CODE). The worker-side report cannot cover the
     * first — there is no worker — so the count is what keeps start() from
     * reporting a server that never accepted a connection as started. */
    if (UNEXPECTED(exception != NULL)) {
        st->failed++;

        /* The fatal itself is already printed by the worker thread. */
        zval *code_zv = zend_read_property(exception->ce, exception, "code", sizeof("code") - 1,
                                           /*silent=*/1, NULL);

        if (code_zv != NULL && Z_TYPE_P(code_zv) == IS_LONG
            && Z_LVAL_P(code_zv) == POOL_WORKER_FATAL_CODE) {
            st->fatal++;
            fprintf(stderr, "[true-async-server] worker ended by a fatal error\n");
            fflush(stderr);
        } else if (st->failed - st->fatal == 1) {
            /* One line per run: N workers of the same pool fail for the same
             * reason, and the reason itself is already printed by the worker. */
            zval *msg_zv = zend_read_property(exception->ce, exception,
                                              "message", sizeof("message") - 1,
                                              /*silent=*/1, NULL);
            fprintf(stderr,
                "[true-async-server] worker did not start: %s: %s\n",
                ZSTR_VAL(exception->ce->name),
                (msg_zv != NULL && Z_TYPE_P(msg_zv) == IS_STRING) ? Z_STRVAL_P(msg_zv) : "");
            fflush(stderr);
        }
    }

    --st->pending;
    /* A reload reservation keeps pending positive until its cleanup. It sends
     * the final notification after releasing its replacement shells. */
    if (st->pending == 0 && st->all_done != NULL) {
        ZEND_ASYNC_CALLBACKS_NOTIFY(st->all_done, NULL, NULL);
    }
}

#ifndef PHP_WIN32
/* Close every pre-bound AF_UNIX socket and unlink its path. Run by the pool
 * parent after the pool has fully drained: each worker held its own dup, so
 * this is the final close that releases the socket. Idempotent. */
static void http_server_close_pool_unix_fds(http_server_object *server)
{
    http_listen_set_clear_unix(server->listen_set);
}

/* Bind an AF_UNIX path once for the whole set, then hand the caller a
 * duplicate to adopt — the TCP story of http_listen_set_acquire_tcp, with
 * the stale-socket probe AF_UNIX needs before it may bind. */
static zend_socket_t http_listen_set_acquire_unix(http_listen_set_t *set,
                                                  const char *path, size_t path_len,
                                                  int backlog,
                                                  const char **error_out)
{
    *error_out = NULL;

    struct sockaddr_un addr;
    if (path_len >= sizeof(addr.sun_path)) {
        *error_out = "path too long";
        return (zend_socket_t) -1;
    }

    tsrm_mutex_lock(set->lock);

    zend_socket_t master = (zend_socket_t) -1;
    bool found = false;

    for (size_t i = 0; i < set->unix_count; i++) {
        if (strcmp(set->unix_paths[i].path, path) == 0) {
            master = set->unix_paths[i].fd;
            found  = true;
            break;
        }
    }

    if (!found) {
        if (set->unix_count >= MAX_LISTENERS) {
            tsrm_mutex_unlock(set->lock);
            *error_out = "too many listeners";
            return (zend_socket_t) -1;
        }

        http_server_unix_unlink_if_stale(path);

        const zend_socket_t fd = http_socket_open(AF_UNIX, SOCK_STREAM, 0);
        if (!http_socket_valid(fd)) {
            tsrm_mutex_unlock(set->lock);
            *error_out = "socket";
            return (zend_socket_t) -1;
        }

        memset(&addr, 0, sizeof(addr));
        addr.sun_family = AF_UNIX;
        memcpy(addr.sun_path, path, path_len + 1);

        if (bind(fd, (struct sockaddr *) &addr, sizeof(addr)) != 0
            || listen(fd, backlog) != 0) {
            closesocket(fd);
            tsrm_mutex_unlock(set->lock);
            *error_out = "bind";
            return (zend_socket_t) -1;
        }

        http_pool_unix_fd_t *slot = &set->unix_paths[set->unix_count++];
        memcpy(slot->path, path, path_len + 1);
        slot->fd = fd;
        master   = fd;
    }

    const zend_socket_t copy = http_socket_dup(master);

    tsrm_mutex_unlock(set->lock);

    if (!http_socket_valid(copy)) {
        *error_out = "duplicate";
        return (zend_socket_t) -1;
    }

    return copy;
}

/* Bind every AF_UNIX listener of the configuration into the shared set, so a
 * bind error surfaces on the thread that called start(). Idempotent — the
 * same lazy path the workers take, reached early. */
static int http_server_prebind_unix(http_server_object *server)
{
    http_server_config_t *cfg = http_server_get_config(server);

    if (cfg == NULL || server->listen_set == NULL) {
        return SUCCESS;
    }

    for (size_t i = 0; i < cfg->listener_count; i++) {
        http_listener_config_t *lc = &cfg->listeners[i];

        if (lc->type != LISTENER_TYPE_UNIX || lc->host == NULL) {
            continue;
        }

        const char *error = NULL;
        const zend_socket_t copy = http_listen_set_acquire_unix(
            server->listen_set, ZSTR_VAL(lc->host), ZSTR_LEN(lc->host),
            cfg->backlog, &error);

        if (!http_socket_valid(copy)) {
            http_listen_set_clear_unix(server->listen_set);
            zend_throw_exception_ex(http_server_runtime_exception_ce, 0,
                "Failed to bind AF_UNIX socket %s (%s)",
                ZSTR_VAL(lc->host), error != NULL ? error : "unknown");
            return FAILURE;
        }

        closesocket(copy);
    }

    return SUCCESS;
}
#endif  /* !PHP_WIN32 */

/* The TCP shared listener path. Compiled on every target: Windows needs it
 * most, having no SO_REUSEPORT at all, and Linux reaches it when
 * TRUE_ASYNC_SERVER_SHARED_LISTEN_FD forces sharing on for testing. */

/* Bind host:port once for the whole set, then hand the caller a duplicate to
 * adopt. Idempotent: the first caller binds, later ones find the entry. Both
 * steps happen under the lock so two threads racing on start() cannot both
 * bind. Returns the duplicate, or an invalid socket with an exception thrown.
 *
 * error_out receives a short reason for the caller to phrase; the lock is
 * never held across a throw. */
/* The port under a bound socket. `fallback` is answered when the address
 * cannot be read, which leaves the caller with what it asked for rather than
 * with a zero that reads like a valid answer. */
static int http_socket_local_port(zend_socket_t fd, int fallback)
{
    struct sockaddr_storage addr;
    socklen_t len = sizeof(addr);

    if (getsockname(fd, (struct sockaddr *) &addr, &len) != 0) {
        return fallback;
    }

    if (addr.ss_family == AF_INET) {
        return ntohs(((struct sockaddr_in *) &addr)->sin_port);
    }

    if (addr.ss_family == AF_INET6) {
        return ntohs(((struct sockaddr_in6 *) &addr)->sin6_port);
    }

    return fallback;
}

/* The port the shared set holds for one listener, or 0 when the set has no
 * entry for it. A pool parent binds through the set and never builds a listen
 * event of its own, so this is the only place its answer lives. */
static int http_listen_set_bound_port(http_listen_set_t *set, size_t listener_index)
{
    if (set == NULL) {
        return 0;
    }

    int port = 0;

    tsrm_mutex_lock(set->lock);

    for (size_t i = 0; i < set->tcp_count; i++) {
        if (set->tcp[i].listener_index == listener_index) {
            port = set->tcp[i].bound_port;
            break;
        }
    }

    tsrm_mutex_unlock(set->lock);

    return port;
}

static zend_socket_t http_listen_set_acquire_tcp(http_listen_set_t *set,
                                                 const char *host, int port,
                                                 size_t listener_index,
                                                 int backlog,
                                                 const char **error_out)
{
    *error_out = NULL;

    tsrm_mutex_lock(set->lock);

    zend_socket_t master = (zend_socket_t) -1;
    bool found = false;

    for (size_t i = 0; i < set->tcp_count; i++) {
        const bool same_listener = set->tcp[i].listener_index == listener_index;
        const bool same_address  = port != 0 && set->tcp[i].requested_port == port
                                   && strcmp(set->tcp[i].host, host) == 0;

        if (same_listener || same_address) {
            master = set->tcp[i].fd;
            found  = true;
            break;
        }
    }

    if (!found) {
        if (set->tcp_count >= MAX_LISTENERS) {
            tsrm_mutex_unlock(set->lock);
            *error_out = "too many listeners";
            return (zend_socket_t) -1;
        }

        char port_str[8];
        snprintf(port_str, sizeof(port_str), "%d", port);

        struct addrinfo hints = {0};
        hints.ai_family   = AF_UNSPEC;
        hints.ai_socktype = SOCK_STREAM;
        hints.ai_flags    = AI_PASSIVE;

        struct addrinfo *res = NULL;
        if (getaddrinfo(host, port_str, &hints, &res) != 0 || res == NULL) {
            tsrm_mutex_unlock(set->lock);
            *error_out = "resolve";
            return (zend_socket_t) -1;
        }

        const zend_socket_t fd = http_socket_open(res->ai_family, res->ai_socktype, res->ai_protocol);

        if (!http_socket_valid(fd)) {
            freeaddrinfo(res);
            tsrm_mutex_unlock(set->lock);
            *error_out = "socket";
            return (zend_socket_t) -1;
        }

        int one = 1;
#ifdef PHP_WIN32
        /* Winsock's SO_REUSEADDR lets an unrelated process bind over a live
         * listener and steal its connections. SO_EXCLUSIVEADDRUSE is the
         * option that means here what SO_REUSEADDR means on POSIX. */
        (void) setsockopt((SOCKET) fd, SOL_SOCKET, SO_EXCLUSIVEADDRUSE,
            (const char *) &one, sizeof(one));
#else
        (void) setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
#endif

        if (bind(fd, res->ai_addr, (int) res->ai_addrlen) != 0
            || listen(fd, backlog) != 0) {
            closesocket(fd);
            freeaddrinfo(res);
            tsrm_mutex_unlock(set->lock);
            *error_out = "bind";
            return (zend_socket_t) -1;
        }
        freeaddrinfo(res);

        http_pool_tcp_fd_t *slot = &set->tcp[set->tcp_count++];
        size_t host_len = strlen(host);
        if (host_len >= sizeof(slot->host)) host_len = sizeof(slot->host) - 1;
        memcpy(slot->host, host, host_len);
        slot->host[host_len] = '\0';
        slot->requested_port = port;
        slot->bound_port     = http_socket_local_port(fd, port);
        slot->listener_index = listener_index;
        slot->fd             = fd;
        master               = fd;
    }

    const zend_socket_t copy = http_socket_dup(master);

    tsrm_mutex_unlock(set->lock);

    if (!http_socket_valid(copy)) {
        *error_out = "duplicate";
        return (zend_socket_t) -1;
    }

    return copy;
}

static void http_server_close_pool_tcp_fds(http_server_object *server)
{
    http_listen_set_clear_tcp(server->listen_set);
}

/* Bind every TCP listener of the configuration into the shared set, so a bind
 * error surfaces on the thread that called start() rather than inside a
 * worker. Idempotent — the same lazy path the workers take, reached early.
 * Throws and returns FAILURE on the first error. */
static int http_server_prebind_tcp(http_server_object *server)
{
    http_server_config_t *cfg = http_server_get_config(server);

    if (cfg == NULL || server->listen_set == NULL) {
        return SUCCESS;
    }

    for (size_t i = 0; i < cfg->listener_count; i++) {
        http_listener_config_t *lc = &cfg->listeners[i];

        if (lc->type != LISTENER_TYPE_TCP || lc->host == NULL) {
            continue;
        }

        const char *error = NULL;
        const zend_socket_t copy = http_listen_set_acquire_tcp(
            server->listen_set, ZSTR_VAL(lc->host), lc->port, i, cfg->backlog, &error);

        if (!http_socket_valid(copy)) {
            http_listen_set_clear_tcp(server->listen_set);
            zend_throw_exception_ex(http_server_runtime_exception_ce, 0,
                "Failed to bind TCP listener on %s:%d (%s)",
                ZSTR_VAL(lc->host), lc->port, error != NULL ? error : "unknown");
            return FAILURE;
        }

        /* The set keeps the master; this copy has done its job of proving the
         * address is ours. */
        closesocket(copy);
    }

    return SUCCESS;
}

/* Process-wide registry of worker inboxes. The pool parent creates it; worker
 * clones publish their inbox into it; reactor threads read it to pick a worker.
 * One per process, shared across all threads. */
static worker_registry_t *g_worker_registry = NULL;

/* Process-wide per-worker statistics slab (issue #5, A1). Created by the pool
 * parent sized to the worker count; each worker claims a slot (A2); the
 * telemetry API walks it lock-free. NULL outside pool mode — a single-worker
 * server reads its own embedded counters instead. Gating on setStatsEnabled
 * lands in A3; A1 always allocates it. */
static http_stats_registry_t *g_stats_registry = NULL;

/* Process-wide reactor pool handle. The pool itself is owned by the parent's
 * http_server_object; this global lets a worker thread reach it to post
 * responses back over the reverse channel (reactor_pool_post_exec), addressed by
 * the reactor_id carried on each request/response. One pool per process. */
static reactor_pool_t *g_reactor_pool = NULL;

/* Reactor pool opt-in gate. While the H3-listener-on-reactor wiring is
 * incomplete the pool is brought up only when TRUE_ASYNC_SERVER_REACTOR_POOL=1
 * so the default server behaves exactly as before. */
static bool http_server_reactor_pool_enabled(void)
{
    const char *env = getenv("TRUE_ASYNC_SERVER_REACTOR_POOL");
    return env != NULL && env[0] == '1';
}

/* Online CPU count, floor 1 — caps the reactor pool at the core count. */
static int http_server_online_cpus(void)
{
#ifdef PHP_WIN32
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    return si.dwNumberOfProcessors > 0 ? (int)si.dwNumberOfProcessors : 1;
#else
    const long n = sysconf(_SC_NPROCESSORS_ONLN);
    return n > 0 ? (int)n : 1;
#endif
}

/* True when the server config declares at least one HTTP/3 (QUIC) listener —
 * the reactor pool's only client today (the kernel ACKs TCP independently). */
static bool http_server_config_has_h3(http_server_object *server)
{
    http_server_config_t *const cfg = http_server_get_config(server);

    if (cfg == NULL) {
        return false;
    }

    for (size_t i = 0; i < cfg->listener_count; i++) {
        if (cfg->listeners[i].type == LISTENER_TYPE_UDP_H3) {
            return true;
        }
    }

    return false;
}

#ifdef HAVE_HTTP_SERVER_HTTP3
/* Exec payload: spawn one reactor-mode H3 listener ON the reactor thread — its
 * uv socket must be created on the loop that owns it (run via reactor_pool_exec).
 * server_obj is NULL (the reactor must not touch the parent's PHP object); the
 * thread-clean ctx drives config + worker routing. */
typedef struct {
    const char                *host;
    int                        port;
    void                      *ssl_ctx;
    const http3_reactor_ctx_t *ctx;
    http3_steer_group_t       *steer; /* endpoint's steering group, or NULL */
    http3_listener_t          *out;   /* result, NULL on failure */
} reactor_h3_spawn_arg_t;

static void reactor_h3_spawn_fn(void *arg)
{
    reactor_h3_spawn_arg_t *const spawn = (reactor_h3_spawn_arg_t *)arg;
    spawn->out = http3_listener_spawn(spawn->host, spawn->port, spawn->ssl_ctx, NULL, spawn->ctx);

    if (spawn->out == NULL && EG(exception)) {
        zend_clear_exception();   /* don't dangle on the reactor's EG */
    }

    /* Arm steering on the reactor's own thread before it processes traffic —
     * the listener already polls here, so this store happens-before any read in
     * try_steer on the same thread. */
    if (spawn->out != NULL && spawn->steer != NULL) {
        http3_listener_set_steer(spawn->out, spawn->steer);
    }
}

static void reactor_h3_destroy_fn(void *arg)
{
    http3_listener_destroy((http3_listener_t *)arg);
}

/* Spawn one reactor-mode H3 listener per (reactor x configured udp_h3 listener),
 * each on its reactor's own thread. Builds the parent-shared SSL_CTX + the
 * per-reactor thread-clean contexts (config scalars resolved here on the parent
 * where the server object is valid). Non-fatal: on failure the gated server just
 * doesn't serve H3. Returns the number spawned. */
static size_t http_server_reactor_h3_spawn(http_server_object *server, const int reactors)
{
    http_server_config_t *const cfg = http_server_get_config(server);

    if (cfg == NULL) {
        return 0;
    }

    /* QUIC mandates TLS — build the SSL_CTX on the parent (shared across reactor
     * threads; OpenSSL SSL_CTX is safe for concurrent per-connection SSL use). */
    char tls_err[TLS_ERR_BUF_SIZE];
    tls_err[0] = '\0';
    server->reactor_tls_ctx = tls_context_new(
        cfg->tls_cert_path ? ZSTR_VAL(cfg->tls_cert_path) : NULL,
        cfg->tls_key_path  ? ZSTR_VAL(cfg->tls_key_path)  : NULL,
        tls_err, sizeof(tls_err));

    if (server->reactor_tls_ctx == NULL) {
        fprintf(stderr, "[true-async-server] reactor H3 TLS context failed: %s\n",
                tls_err[0] != '\0' ? tls_err : "(no detail)");
        fflush(stderr);
        return 0;
    }

    server->reactor_h3_ctx =
        pecalloc((size_t)reactors, sizeof(http3_reactor_ctx_t), 1);

    const uint32_t socket_buffer_bytes = http_server_get_http3_socket_buffer_bytes(server);
    const uint32_t peer_budget         = http_server_get_http3_peer_connection_budget(server);
    const int      max_conns           = http_server_get_max_connections(server);
    const http_static_handler_t *const *const mounts = http_static_handler_mounts(server);
    const size_t   mount_count   = http_static_handler_count(server);

    /* Merge the open-file cache settings across mounts (max of max_entries,
     * min of non-zero ttl), same policy as http_static_cache_acquire. Each
     * reactor gets its own cache instance below. */
    int32_t cache_max = 0;
    int32_t cache_ttl = 0;
    for (size_t mi = 0; mi < mount_count; mi++) {
        const http_static_handler_t *const m = mounts[mi];

        if (m == NULL || m->cache_max_entries <= 0 || m->cache_ttl_seconds <= 0) {
            continue;
        }

        if (m->cache_max_entries > cache_max) {
            cache_max = m->cache_max_entries;
        }

        if (cache_ttl == 0 || m->cache_ttl_seconds < cache_ttl) {
            cache_ttl = m->cache_ttl_seconds;
        }
    }

    for (int r = 0; r < reactors; r++) {
        server->reactor_h3_ctx[r].registry            = g_worker_registry;
        server->reactor_h3_ctx[r].pool                = server->reactor_pool;
        server->reactor_h3_ctx[r].reactor_id          = r;
        server->reactor_h3_ctx[r].n_reactors          = reactors;
        server->reactor_h3_ctx[r].socket_buffer_bytes = socket_buffer_bytes;
        server->reactor_h3_ctx[r].peer_budget         = peer_budget;
        server->reactor_h3_ctx[r].max_conns           = max_conns > 0 ? (uint32_t)max_conns : 0;
        server->reactor_h3_ctx[r].max_body_size       = cfg->max_body_size;
        server->reactor_h3_ctx[r].static_mounts       = (const void *)mounts;
        server->reactor_h3_ctx[r].static_mount_count  = mount_count;
        server->reactor_h3_ctx[r].static_cache        =
            (cache_max > 0 && cache_ttl > 0)
                ? http_static_cache_create((size_t)cache_max, (time_t)cache_ttl)
                : NULL;
        server->reactor_h3_ctx[r].log_state           = &server->log_state;
    }

    void *const ssl_ctx = server->reactor_tls_ctx->ctx;
    size_t spawned = 0;

    /* Steering engages only with >1 reactor (a single reactor owns every
     * connection — nothing to forward). Set process-wide before any listener
     * starts minting CIDs. */
    const bool steer_active = http3_steer_active();

    for (size_t i = 0; i < cfg->listener_count; i++) {
        if (cfg->listeners[i].type != LISTENER_TYPE_UDP_H3
            || cfg->listeners[i].host == NULL) {
            continue;
        }

        /* One steering group per endpoint, grouping its per-reactor listeners
         * by reactor id. Created up front so each listener can be armed with it
         * on its own reactor thread at spawn. */
        http3_steer_group_t *group =
            steer_active ? http3_steer_group_create(server->reactor_pool, reactors)
                         : NULL;
        size_t group_listeners = 0;

        for (int r = 0; r < reactors; r++) {
            if (server->reactor_h3_listener_count >= MAX_LISTENERS) {
                break;
            }

            reactor_h3_spawn_arg_t arg = {
                .host    = ZSTR_VAL(cfg->listeners[i].host),
                .port    = cfg->listeners[i].port,
                .ssl_ctx = ssl_ctx,
                .ctx     = &server->reactor_h3_ctx[r],
                .steer   = group,
                .out     = NULL,
            };

            if (!reactor_pool_exec(server->reactor_pool, r, reactor_h3_spawn_fn, &arg)
                || arg.out == NULL) {
                fprintf(stderr,
                    "[true-async-server] reactor H3 listener spawn failed "
                    "(reactor %d, %s:%d)\n", r, arg.host, arg.port);
                fflush(stderr);
                continue;
            }

            /* Publish the listener into its endpoint's steering table so sibling
             * reactors can forward to it (atomic — read lock-free on the
             * forward path). */
            http3_steer_group_publish(group, r, arg.out);
            group_listeners++;

            const size_t n = server->reactor_h3_listener_count++;
            server->reactor_h3_listeners[n].listener   = arg.out;
            server->reactor_h3_listeners[n].reactor_id = r;
            spawned++;
        }

        if (group != NULL && group_listeners > 0
            && server->reactor_h3_steer_count < MAX_LISTENERS) {
            server->reactor_h3_steer[server->reactor_h3_steer_count++] = group;
        } else {
            http3_steer_group_free(group);   /* no listeners, or no slot — drop it */
        }
    }

    return spawned;
}

/* Tear down every reactor-owned H3 listener on its own reactor thread (libuv
 * handles + ZMM allocated there), then free the contexts + shared SSL_CTX. Runs
 * before reactor_pool_destroy stops the reactors. */
static void http_server_reactor_h3_teardown(http_server_object *server)
{
    for (size_t i = 0; i < server->reactor_h3_listener_count; i++) {
        if (server->reactor_pool != NULL
            && server->reactor_h3_listeners[i].listener != NULL) {
            reactor_pool_control_exec(server->reactor_pool,
                              server->reactor_h3_listeners[i].reactor_id,
                              reactor_h3_destroy_fn,
                              server->reactor_h3_listeners[i].listener);
        }

        server->reactor_h3_listeners[i].listener = NULL;
    }

    server->reactor_h3_listener_count = 0;

    if (server->reactor_h3_ctx != NULL) {
        /* Destroy the per-reactor open-file caches. Listeners are already torn
         * down above (synchronously, on their reactors), so no reactor is still
         * serving; the caches are persistent (malloc), freed here on the parent. */
        const int rc = server->reactor_pool != NULL
            ? reactor_pool_count(server->reactor_pool) : 0;

        for (int r = 0; r < rc; r++) {
            if (server->reactor_h3_ctx[r].static_cache != NULL) {
                http_static_cache_destroy(server->reactor_h3_ctx[r].static_cache);
                server->reactor_h3_ctx[r].static_cache = NULL;
            }
        }

        pefree(server->reactor_h3_ctx, 1);
        server->reactor_h3_ctx = NULL;
    }

    if (server->reactor_tls_ctx != NULL) {
        tls_context_free(server->reactor_tls_ctx);
        server->reactor_tls_ctx = NULL;
    }
}
#endif /* HAVE_HTTP_SERVER_HTTP3 */

/* Bring up the transport reactor pool on the parent before workers run.
 * reactors = min(workers, cores) per the accepted R:W topology. No-op (and
 * leaves reactor_pool NULL) when the gate is off or no H3 listener is
 * configured. Non-fatal: a failed bring-up logs and the server runs without
 * it. */
static void http_server_reactor_pool_up(http_server_object *server, const int workers)
{
    server->reactor_pool = NULL;

    if (!http_server_reactor_pool_enabled() || !http_server_config_has_h3(server)) {
        return;
    }

    const int cores    = http_server_online_cpus();
    const int reactors = workers < cores ? workers : cores;

    const http_server_config_t *const cfg = http_server_get_config(server);
    const size_t mailbox_cap = cfg != NULL ? (size_t)cfg->reactor_mailbox_capacity : 0;

#ifdef HAVE_HTTP_SERVER_HTTP3
    /* H3 output marked inside a reactor drain (response wires, forwarded
     * datagrams) is flushed once at the drain's end, not per command, so a
     * burst sends like a recvmmsg tick instead of fragmenting a connection's
     * output. Installed before the reactors start, so no drain sees half of
     * the pair. */
    reactor_pool_set_drain_scope(http3_flush_scope_enter, http3_flush_scope_exit);
#endif

    server->reactor_pool = reactor_pool_create(reactors, mailbox_cap);

    if (server->reactor_pool == NULL) {
        /* reactor_pool_create may set a PHP error on hard failures; clear it
         * so the (non-fatal) gate does not poison the parent coroutine. */
        if (EG(exception)) {
            zend_clear_exception();
        }

        fprintf(stderr,
            "[true-async-server] reactor pool bring-up failed (reactors=%d) — "
            "continuing without it\n", reactors);
        fflush(stderr);
        return;
    }

    /* One inbox slot per worker — workers publish into it as they come up. */
    g_worker_registry = worker_registry_create(workers);
    g_reactor_pool    = server->reactor_pool;

    size_t h3_spawned = 0;
#ifdef HAVE_HTTP_SERVER_HTTP3
    /* Arm CID steering before any reactor mints a CID: encode the owner
     * reactor's id into every server CID so a migrated client rehashed by
     * SO_REUSEPORT onto another reactor routes back to its owner. Active only
     * with >1 reactor (the id is one byte, so cap at 256). */
    const int real_reactors = reactor_pool_count(server->reactor_pool);

    if (http3_steer_init()) {
        http3_steer_set_active(real_reactors > 1 && real_reactors <= 256);
    }

    /* Spawn the H3 listeners ON the reactor threads now. From here the workers
     * stop spawning their own H3 listener (gated, in start()); the reactor owns
     * the transport and routes parsed requests to workers via the registry. */
    h3_spawned = http_server_reactor_h3_spawn(server, reactors);
#endif

    fprintf(stderr,
        "[true-async-server] reactor pool up: %d reactor(s), worker registry: %d slot(s), "
        "%zu H3 listener(s) on reactors\n",
        reactor_pool_count(server->reactor_pool),
        worker_registry_capacity(g_worker_registry),
        h3_spawned);
    fflush(stderr);
}

/* Tear the reactor pool down on the parent after workers have quiesced.
 * Idempotent; safe when the pool was never brought up. */
static void http_server_reactor_pool_down(http_server_object *server)
{
    /* Parent-only: a worker clone dying mid-run (hot reload rotation, #93)
     * must not tear down the GLOBAL registry/pool the live reactors and the
     * other workers are using. */
    if (server->is_worker_clone) {
        return;
    }

#ifdef HAVE_HTTP_SERVER_HTTP3
    /* Reactor-owned H3 listeners first, on their own threads, while the reactors
     * still run — then stop the pool. */
    http_server_reactor_h3_teardown(server);
#endif

    g_reactor_pool = NULL;

    if (g_worker_registry != NULL) {
        worker_registry_free(g_worker_registry);
        g_worker_registry = NULL;
    }

    if (server->reactor_pool != NULL) {
        reactor_pool_destroy(server->reactor_pool);
        server->reactor_pool = NULL;
    }

#ifdef HAVE_HTTP_SERVER_HTTP3
    /* Steering groups last: only safe once every reactor has stopped, since a
     * forward still queued on a reactor's mailbox reads the group's slots. */
    for (size_t i = 0; i < server->reactor_h3_steer_count; i++) {
        http3_steer_group_free(server->reactor_h3_steer[i]);
        server->reactor_h3_steer[i] = NULL;
    }

    server->reactor_h3_steer_count = 0;
#endif
}

/* Legacy/test sink. Live pool requests use response_delivery_post, whose
 * sender coroutine waits for capacity before handing ownership to the reactor. */
static bool http_server_worker_response_sink(response_wire_t *rw, void *arg)
{
    (void)arg;
#ifdef HAVE_HTTP_SERVER_HTTP3
    if (g_reactor_pool != NULL
        && reactor_pool_post_exec(g_reactor_pool, (int)response_wire_reactor_id(rw),
                                   http3_reactor_apply_response, rw)) return true;
#endif
    response_wire_discard(rw);
    return false;
}

/* Suspend the current coroutine for `ms` on a one-shot timer; lets the worker
 * loop keep draining (mailbox, scheduler) while we wait. */
static void hot_reload_sleep_ms(zend_coroutine_t *co, const zend_ulong ms)
{
    async_coroutine_sleep_ms(co, ms);

    if (EG(exception)) {
        zend_clear_exception();
    }
}

/* Reliable admission fence: completion means the reactor passed the callback,
 * never merely that its data mailbox refused a post. Cold shutdown only. */
static void http_server_inbox_fence_cb(void *arg) { (void)arg; }

static void http_server_worker_inbox_retire(http_server_object *server)
{
    if (server->worker_inbox == NULL || g_worker_registry == NULL
        || server->worker_inbox_state == WORKER_INBOX_RETIRED) {
        return;
    }

    zend_coroutine_t *const co = server->after_bailout ? NULL : ZEND_ASYNC_CURRENT_COROUTINE;

    /* start() woken by a handler's stop() while the pool's retire is still
     * fencing: returning now would let start() free the server under it. */
    if (server->worker_inbox_state == WORKER_INBOX_RETIRING) {
        while (co != NULL && server->worker_inbox_state == WORKER_INBOX_RETIRING) {
            hot_reload_sleep_ms(co, 5);
        }

        return;
    }

    http_server_worker_inbox_unpublish(server);
    server->worker_inbox_state = WORKER_INBOX_RETIRING;

    const int n = g_reactor_pool != NULL ? reactor_pool_count(g_reactor_pool) : 0;

    for (int i = 0; i < n; i++) {
        (void)reactor_pool_control_exec(g_reactor_pool, i,
                                        http_server_inbox_fence_cb, NULL);
    }

    /* Residual items already in the mailbox drain on our loop while we sleep;
     * bounded so a wedged reactor cannot park the rotation forever. */
    if (co != NULL) {
        for (int spin = 0; spin < 400 && worker_inbox_depth(server->worker_inbox) > 0; spin++) {
            hot_reload_sleep_ms(co, 5);
        }
    }

    /* land reverse posts those residual requests deferred (esp. slot releases) */


    http_logf_info(&server->log_state, "reload.inbox retired depth=%zu",
                   worker_inbox_depth(server->worker_inbox));
    server->worker_inbox_state = WORKER_INBOX_RETIRED;
}

/* Step 1 of the retire alone: no reactor picks this worker from now on. It
 * does not suspend, so do_stop runs it on every stop, whichever way the stop
 * came; without it a clone stopped by its own handler takes requests until
 * start() resumes, and runs them after the stop. Idempotent. */
static void http_server_worker_inbox_unpublish(http_server_object *server)
{
    if (server->worker_inbox != NULL && g_worker_registry != NULL) {
        (void)worker_registry_retire(g_worker_registry, server->worker_inbox);
    }
}

/* Claim this worker clone's stats slab slot and point its live counters at it,
 * so the telemetry API can sum every worker's counters. Idempotent — a reload
 * keeps the same slot — and a no-op for a standalone/parent server or when no
 * slab exists (manual ThreadPool mode). Runs on the worker thread at start,
 * before any connection caches the counters pointer. */
static void http_server_stats_up(http_server_object *server)
{
    if (server->stats_slot >= 0
        || g_stats_registry == NULL
        || !server->is_worker_clone) {
        return;
    }

    const int slot = http_stats_registry_claim(g_stats_registry);

    if (slot < 0) {
        return;
    }

    server->stats_slot    = slot;
    server->counters_live = &http_stats_registry_at(g_stats_registry, slot)->counters;
}

/* Release this worker's slab slot on teardown and drop its live counters back
 * to the embedded slice. Safe after the pool parent already freed the slab —
 * retire NULL-guards on the (now-cleared) registry. */
static void http_server_stats_down(http_server_object *server)
{
    if (server->stats_slot < 0) {
        return;
    }

    http_stats_registry_retire(g_stats_registry, server->stats_slot);
    server->stats_slot    = -1;
    server->counters_live = &server->counters;
}

#ifdef HTTP_SERVER_TEST_HOOKS
/* Test-only: snapshot each active slab slot's total_requests into out[] (up to
 * max), returning the active-slot count. Proves pool workers bump their own
 * slot rather than an embedded counter. Any thread (lock-free read). */
int http_server_stats_slab_snapshot(uint64_t *out, const int max)
{
    if (g_stats_registry == NULL) {
        return 0;
    }

    int n = 0;
    const int cap = http_stats_registry_capacity(g_stats_registry);

    for (int i = 0; i < cap; i++) {
        const http_stats_slot_t *const slot = http_stats_registry_at(g_stats_registry, i);

        if (!http_stats_slot_active(slot)) {
            continue;
        }

        if (out != NULL && n < max) {
            out[n] = slot->counters.total_requests;
        }

        n++;
    }

    return n;
}
#endif

/* Stand up this worker clone's request inbox and publish it to the shared
 * registry so a reactor can route requests to it. Gated + H3-only + clone-only;
 * a no-op otherwise. Runs on the worker thread after its server scope exists. */
static void http_server_worker_inbox_up(http_server_object *server)
{
    if (server->worker_inbox != NULL
        || g_worker_registry == NULL
        || !server->is_worker_clone
        || !http_server_reactor_pool_enabled()
        || !http_server_config_has_h3(server)
        || server->server_scope == NULL) {
        return;
    }

    server->worker_inbox = worker_inbox_create(server, server->server_scope,
                                               /*own_scope=*/true,
                                               http_server_worker_response_sink, NULL);

    if (server->worker_inbox == NULL) {
        return;
    }

    response_delivery_owner_t *owner = response_delivery_owner_create(server, g_reactor_pool);
    if (owner == NULL) {
        worker_inbox_free(server->worker_inbox);
        server->worker_inbox = NULL;
        return;
    }
    worker_inbox_set_delivery_owner(server->worker_inbox, owner);

    const int slot = worker_registry_add(g_worker_registry, server->worker_inbox);

    if (slot < 0) {
        response_delivery_owner_close(owner);
        worker_inbox_free(server->worker_inbox);
        server->worker_inbox = NULL;
        return;
    }

    fprintf(stderr,
        "[true-async-server] worker inbox published: slot %d of %d\n",
        slot, worker_registry_capacity(g_worker_registry));
    fflush(stderr);
}

/* A worker gets setShutdownTimeout() to finish its requests after STOP, then
 * its handlers are cancelled; past that and this margin the join gives up. */
#define POOL_JOIN_MARGIN_MS 10000

/* Blocks this thread, with no event loop and no PHP, until every worker thread
 * of the pool has left. After a bailout the parent can do neither, and the
 * teardown after this frees what a worker still reads: its shell, the reactor
 * pool, the registry. Each thread holds one pool reference from before its
 * spawn until its last act; the pool object holds the remaining one.
 *
 * A thread can outlive the bound: a bootloader waiting on the blocked parent, a
 * handler that ignores its cancellation. Freeing under it is no option and
 * waiting for good turns the fatal into a hang, so the process ends with
 * _exit(255), the exit status of a fatal error. */
static void http_server_pool_join_threads(http_server_object *server,
                                          zend_async_thread_pool_t *pool)
{
    server->stopping = true;
    pool_ctl_command(server->pool_ctl, POOL_CMD_STOP);
    (pool->close)(pool); /* parenthesised: win32_compat.h defines close(fd) */

    const http_server_config_t *const cfg = http_server_get_config(server);
    const uint64_t bound_ms = (cfg != NULL ? (uint64_t)cfg->shutdown_timeout_s * 1000 : 0)
                              + POOL_JOIN_MARGIN_MS;
    /* Clock time, not sleep count: a 1 ms sleep lasts longer on some
     * platforms (several ms on macOS). */
    const zend_hrtime_t start_ns = zend_hrtime();
    uint64_t reported_periods = 0; /* 5 s periods already reported */

    while (zend_atomic_int_load_ex(&pool->ref_count) > 1) {
        reactor_pool_msleep();

        const uint64_t waited_ms = (uint64_t)((zend_hrtime() - start_ns) / 1000000);

        if (waited_ms >= bound_ms) {
            fprintf(stderr,
                "[true-async-server] pool parent: fatal error, %d worker thread(s) still running "
                "after %llu ms, exiting\n",
                zend_atomic_int_load_ex(&pool->ref_count) - 1, (unsigned long long)bound_ms);
            fflush(stderr);
            _exit(255);
        }

        if (waited_ms / 5000 > reported_periods) {
            reported_periods = waited_ms / 5000;
            fprintf(stderr,
                "[true-async-server] pool parent: fatal error, waiting for %d worker thread(s)\n",
                zend_atomic_int_load_ex(&pool->ref_count) - 1);
            fflush(stderr);
        }
    }

    fprintf(stderr, "[true-async-server] pool parent: fatal error, worker threads joined\n");
    fflush(stderr);
}

/* Runs a started pool: submits one start() task per worker, waits until they
 * are done and, on the way out, stops the cohort and drains it. Returns SUCCESS
 * when every worker served. A bailout leaves it by longjmp, including one the
 * drain caught; http_server_start_pool() catches it and joins the threads. */
static int http_server_pool_serve(http_server_object *server, zval *this_zv,
                                  pool_await_state_t *st,
                                  zend_async_thread_pool_t *pool,
                                  pool_worker_ctx_t *ctxs, const int workers,
                                  http_server_config_t *boot_cfg)
{
    pool_ctl_t *const pool_ctl = server->pool_ctl;
    bool submitted_all = true;
    st->pending = workers;
    for (int i = 0; i < workers; i++) {
        zend_async_event_t *worker_evt = NULL;
        if (i == 0 || !fiu_fail("server/pool/partial_submit")) {
            worker_evt = pool->submit_internal(pool, pool_worker_handler, &ctxs[i]);
        }

        if (UNEXPECTED(worker_evt == NULL)) {
            /* submit_internal failed mid-loop. Already-submitted workers
             * still hold &st->cb — we cannot free st right away without
             * a UAF. Mark remaining as already-done so the running
             * workers' callbacks fire NOTIFY on a still-valid st, then
             * fall through to the normal suspend/await path. */
            st->pending -= (workers - i);
            submitted_all = false;
            break;
        }

        zend_async_callbacks_push(worker_evt, &st->cb);
        ctxs[i].done_event = worker_evt;
    }

    server->in_pool_mode = true;
    server->running = true;

    /* Arm hot-reload triggers (issue #93) on the parent before it suspends. */
    if (boot_cfg != NULL
        && (Z_TYPE(boot_cfg->hot_reload_paths) == IS_ARRAY || boot_cfg->reload_on_sighup)) {
        http_server_hot_reload_up(server, this_zv, boot_cfg);
    }

    /* Suspend until all submitted workers report done. Skip the suspend
     * entirely when nothing got submitted — there is no callback to
     * notify all_done, so awaiting on it would deadlock. */
    if (submitted_all && st->pending > 0) {
        zend_coroutine_t *const coroutine = ZEND_ASYNC_CURRENT_COROUTINE;
        zend_async_resume_when(coroutine, st->all_done, false,
                               zend_async_waker_callback_resolve, NULL);
        ZEND_ASYNC_SUSPEND();
        zend_async_waker_clean(coroutine);
    }

    if (EG(exception) != NULL) {
        st->shutdown_exception = EG(exception);
        st->shutdown_was_graceful = ZEND_ASYNC_GRACEFUL_SHUTDOWN;
        EG(exception) = NULL;
    }

    /* start() answers "did this server serve": a run where every worker was
     * rejected before it reached accept() is a failure, however cleanly the
     * parent's await resolved. */
    const int rc = (submitted_all && st->pending == 0 && st->failed == 0) ? SUCCESS : FAILURE;

    if (st->failed > 0) {
        http_logf_error(&server->log_state, "server.start.failed mode=pool workers=%d fatal=%d",
                        st->failed, st->fatal);
    }

    /* Admission closes before any cleanup wait. An in-flight reload keeps its
     * reservation until its own cleanup and cannot submit a replacement. */
    server->stopping = true;
    http_server_hot_reload_down(server);
    if (st->pending > 0) {
        http_logf_info(&server->log_state, "server.stop mode=pool reason=shutdown");
        pool_ctl_command(pool_ctl, POOL_CMD_STOP);
    }

    if (st->pending != 0 || server->reload_in_progress) {
        /* An engine that refuses calls cannot run Async\protect; the drain
         * keeps waiting through a cancellation on its own. */
        if (ZEND_COROUTINE_IS_PROTECTED(ZEND_ASYNC_CURRENT_COROUTINE)
            || !http_server_engine_takes_calls()) {
            http_server_pool_drain(server);
        } else {
            zval result;
            ZVAL_UNDEF(&result);
            zend_call_known_function(st->protect, NULL, NULL, &result,
                                     1, &st->drain_closure, NULL);
            zval_ptr_dtor(&result);
        }

        /* The drain caught a bailout and returned; carry it to the caller. */
        if (st->bailout) {
            zend_bailout();
        }

        if (EG(exception) != NULL) {
            if (st->shutdown_exception == NULL) {
                st->shutdown_exception = EG(exception);
                st->shutdown_was_graceful = ZEND_ASYNC_GRACEFUL_SHUTDOWN;
                EG(exception) = NULL;
            } else {
                zend_clear_exception();
            }
        }
    }

    return rc;
}

/* *unjoined holds the pool while its threads run and no code below joins them
 * on a bailout; http_server_start_pool() joins them then. */
static int http_server_start_pool_body(http_server_object *server,
                                       zval *this_zv,
                                       const int workers,
                                       zend_async_thread_pool_t *volatile *unjoined)
{
    if (UNEXPECTED(zend_async_new_thread_pool_fn == NULL)) {
        zend_throw_exception(http_server_runtime_exception_ce,
            "ThreadPool API is not registered — load true_async first", 0);
        return FAILURE;
    }

    /* Pull bootloader off the config (if any) and assemble a zend_fcall_t
     * for the pool factory. The factory deep-copies once into the
     * pool's snapshot, so the on-stack fcall has no lifetime beyond the
     * call itself. */
    http_server_config_t *boot_cfg = http_server_get_config(server);
    zend_fcall_t boot, *boot_ptr = NULL;
    if (boot_cfg != NULL
        && Z_TYPE(boot_cfg->bootloader) != IS_UNDEF
        && zend_fcall_info_init(&boot_cfg->bootloader, 0,
                                &boot.fci, &boot.fci_cache,
                                NULL, NULL) == SUCCESS) {
        boot_ptr = &boot;
    }

    /* The pool parent gets its own log lifecycle: reload() reports through it
     * (issue #93), and pool-mode start/stop become visible like worker ones. */
    if (boot_cfg != NULL) {
        http_server_start_logging(server, boot_cfg);
        http_logf_info(&server->log_state, "server.start mode=pool workers=%d",
                       workers);
    }

    /* queue_size = workers so submit doesn't block before workers reach
     * the receive loop — fresh-pool boot-up is otherwise faster on the
     * parent than on worker threads. */
    zend_async_thread_pool_t *pool =
        ZEND_ASYNC_NEW_THREAD_POOL_EX((int32_t)workers, (int32_t)workers,
                                      boot_ptr, /*coroutine_mode=*/false,
                                      /*concurrency=*/0);

    *unjoined = pool;

    if (UNEXPECTED(pool == NULL || pool->submit_internal == NULL)) {
        if (pool != NULL) {
            ZEND_THREAD_POOL_DELREF(pool);
        }

        zend_throw_exception(http_server_runtime_exception_ce,
            "ThreadPool->submit_internal not available — true_async too old", 0);
        return FAILURE;
    }

    /* The prebinds fill the set, so it has to exist first — otherwise they
     * bind nothing and a bad address is only discovered inside a worker. */
    if (UNEXPECTED(http_server_listen_set_ensure(server) == NULL)) {
        ZEND_THREAD_POOL_DELREF(pool);
        zend_throw_exception(http_server_runtime_exception_ce,
            "Failed to allocate the shared listener set", 0);
        return FAILURE;
    }

#ifndef PHP_WIN32
    if (http_server_prebind_unix(server) != SUCCESS) {
        ZEND_THREAD_POOL_DELREF(pool);
        return FAILURE;
    }
#endif

    /* Bind each TCP listener once here so an unusable address is reported on
     * this thread; the workers then adopt duplicates of it. */
    if (http_server_use_shared_listen_fd()
        && http_server_prebind_tcp(server) != SUCCESS) {
#ifndef PHP_WIN32
        http_server_close_pool_unix_fds(server);
#endif
        ZEND_THREAD_POOL_DELREF(pool);
        return FAILURE;
    }

    /* Control channel (issue #117): allocated BEFORE the transfer loop so every
     * worker shell fans the pointer out to its clone. */
    pool_ctl_t *pool_ctl = pool_ctl_create(workers);

    if (UNEXPECTED(pool_ctl == NULL)) {
        ZEND_THREAD_POOL_DELREF(pool);
#ifndef PHP_WIN32
        http_server_close_pool_unix_fds(server);
        http_server_close_pool_tcp_fds(server);
#endif
        zend_throw_exception(http_server_runtime_exception_ce,
            "Failed to create the worker pool control channel", 0);
        return FAILURE;
    }

    server->pool_ctl = pool_ctl;

    http_server_topic_hub_ensure(server);

    /* Needed on every platform: TCP shares it outside the REUSEPORT camp,
     * and AF_UNIX always does — no kernel load-balances a unix path. */
    http_server_listen_set_ensure(server);

    /* One persistent shell per worker. Allocate the whole array up
     * front so cleanup is a single pefree in http_server_free. */
    pool_worker_ctx_t *ctxs = pemalloc(sizeof(*ctxs) * (size_t)workers, 1);
    for (int i = 0; i < workers; i++) {
        ZVAL_UNDEF(&ctxs[i].server_transit);
        ctxs[i].done_event = NULL;
        ZEND_ASYNC_THREAD_TRANSFER_ZVAL_TOPLEVEL(&ctxs[i].server_transit, this_zv);

        if (UNEXPECTED(EG(exception))) {
            /* Roll back transfers we already did. */
            for (int j = 0; j <= i; j++) {
                http_server_release_worker_shell(&ctxs[j].server_transit);
            }

            pefree(ctxs, 1);
            server->pool_ctl = NULL;
            pool_ctl_release(pool_ctl);
            ZEND_THREAD_POOL_DELREF(pool);
#ifndef PHP_WIN32
            http_server_close_pool_unix_fds(server);
#endif
#ifndef PHP_WIN32
            http_server_close_pool_tcp_fds(server);
#endif
            return FAILURE;
        }
    }

    server->pool_worker_ctx       = ctxs;
    server->pool_worker_ctx_count = workers;

    /* Stand up the transport reactor pool + worker registry BEFORE submitting
     * workers, so a worker that comes up fast finds the registry ready to
     * publish into. */
    http_server_reactor_pool_up(server, workers);
    fiu_do_on("server/pool/setup_bailout", zend_bailout());

    /* Per-worker stats slab (issue #5): one slot per worker, ready before any
     * worker claims one. Opt-in via setStatsEnabled; not gated behind the
     * reactor pool — telemetry applies to plain pool mode too. */
    const http_server_config_t *const stats_cfg = http_server_get_config(server);
    if (stats_cfg != NULL && stats_cfg->stats_enabled) {
        g_stats_registry = http_stats_registry_create(workers);

        /* Don't let a failed slab masquerade as a one-worker server: getStats()
         * falls back to the parent's own counters when the registry is NULL, so
         * say so rather than report a silently wrong aggregate. */
        if (g_stats_registry == NULL) {
            fprintf(stderr, "http_server: stats slab allocation failed for %d "
                            "workers; getStats() will report the parent only\n",
                    workers);
        }
    }

    pool_await_state_t *st = ecalloc(1, sizeof(*st));
    st->pending = 0;
    ZVAL_UNDEF(&st->drain_closure);
    st->all_done = create_server_wait_event();
    st->cb.callback = pool_worker_done_cb;
    st->cb.dispose  = pool_worker_cb_dispose;

    /* Retained for HttpServer::reload() (issue #93): it rotates worker_pool and
     * balances pool_await_state->pending for the fresh cohort. Cleared below
     * before the pool ref is dropped. */
    server->worker_pool      = pool;
    server->pool_await_state = st;

    volatile int rc = FAILURE;

    {
        http_bailout_state_t state;
        http_bailout_state_save(&state);
        *unjoined = NULL;
        zend_try {
            if (http_server_pool_prepare_drain(st, this_zv)) {
                rc = http_server_pool_serve(server, this_zv, st, pool, ctxs, workers, boot_cfg);
            }
        } zend_catch {
            http_bailout_state_restore(&state);
            st->bailout = true;
        } zend_end_try();
    }

    /* After a bailout this coroutine may neither suspend nor call PHP again:
     * the threads are joined by blocking, then the teardown runs as usual. */
    if (st->bailout) {
        zend_async_waker_clean(ZEND_ASYNC_CURRENT_COROUTINE);
        http_server_pool_join_threads(server, pool);
    }

    const bool bailout = st->bailout;

    /* Dispose the completion futures we own, else their cross-thread triggers
     * linger armed on our reactor. Live cohort, not `ctxs` — reload() swaps it. */
    {
        pool_worker_ctx_t *cur = (pool_worker_ctx_t *) server->pool_worker_ctx;
        for (int i = 0; cur != NULL && i < server->pool_worker_ctx_count; i++) {
            zend_async_event_t *ev = cur[i].done_event;

            if (ev == NULL) {
                continue;
            }

            cur[i].done_event = NULL;
            ZEND_ASYNC_EVENT_RELEASE(ev);
        }
    }

    pool_retired_release_all(server);

    server->running = false;
    server->stopping = false;
    server->in_pool_mode = false;
    server->worker_pool = NULL;
    server->pool_await_state = NULL;

    /* A reload() unwound by the same bailout finds pool_await_state cleared and
     * leaves the reservation alone. */
    if (bailout) {
        server->reload_in_progress = false;
    }

    /* Retire the hot-reload orchestrators before the pool machinery goes. */
    http_server_hot_reload_down(server);

    ZEND_ASSERT(bailout || (st->pending == 0 && !server->reload_in_progress));

    /* Worker task completions, not cancellation, prove quiescence. Tear down the transport
     * reactor pool: this releases the H3 listeners the gated reactors own,
     * frees the worker registry, and stops the reactor loops. */
    http_server_reactor_pool_down(server);

    /* Workers have quiesced — free the stats slab after them (no claim/retire
     * can race the free now). */
    if (g_stats_registry != NULL) {
        http_stats_registry_free(g_stats_registry);
        g_stats_registry = NULL;
    }

    if (st->all_done != NULL) {
        st->all_done->dispose(st->all_done);
    }

    zend_object *const shutdown_exception = st->shutdown_exception;
    const bool shutdown_was_graceful = st->shutdown_was_graceful;
    zval_ptr_dtor(&st->drain_closure);
    efree(st);
    ZEND_THREAD_POOL_DELREF(pool);

    /* Every worker task has completed; release the parent control reference. */
    server->pool_ctl = NULL;
    pool_ctl_release(pool_ctl);

    http_logf_info(&server->log_state, "server.stop mode=pool");

    if (bailout) {
        http_log_server_stop_nowait(&server->log_state);
    } else {
        http_log_server_stop(&server->log_state);
    }

    /* Every worker has drained and closed its own duplicate; this final
     * close releases the shared sockets and removes their unix paths. */
#ifndef PHP_WIN32
    http_server_close_pool_unix_fds(server);
#endif
    http_server_close_pool_tcp_fds(server);

    /* Last, because stop() promises the server is fully down when it returns. */
    if (server->pool_stopped_event != NULL) {
        zend_async_event_t *const stopped = server->pool_stopped_event;
        server->pool_stopped_event = NULL;
        ZEND_ASYNC_CALLBACKS_NOTIFY(stopped, NULL, NULL);
        stopped->dispose(stopped);
    }

    if (shutdown_exception != NULL && bailout) {
        OBJ_RELEASE(shutdown_exception);
    } else if (shutdown_exception != NULL) {
        /* graceful_shutdown historically lets start() return after stopping.
         * Keep that contract, but consume its cancellation only after join. */
        if (shutdown_was_graceful
            && instanceof_function(shutdown_exception->ce,
                    ZEND_ASYNC_GET_CE(ZEND_ASYNC_EXCEPTION_CANCELLATION))) {
            OBJ_RELEASE(shutdown_exception);
        } else {
            zend_throw_exception_internal(shutdown_exception);
        }
    }
    if (bailout) zend_bailout();
    return rc;
}
/* }}} */

/* Runs a pool to its end. A bailout after the threads exist and before the
 * body guards its own run would leave them blocked on an open task channel,
 * and module shutdown would wait for them for good: close the pool and join
 * them, then re-raise. The rest of the setup is left to the process exit. */
static int http_server_start_pool(http_server_object *server,
                                  zval *this_zv,
                                  const int workers)
{
    zend_async_thread_pool_t *volatile unjoined = NULL;
    volatile int rc = FAILURE;
    volatile bool bailout = false;
    http_bailout_state_t state;
    http_bailout_state_save(&state);
    zend_try {
        rc = http_server_start_pool_body(server, this_zv, workers, &unjoined);
    } zend_catch {
        http_bailout_state_restore(&state);
        bailout = true;
    } zend_end_try();

    /* start() clears start_active only on return; a shutdown function that
     * calls start() after the fatal would read a run still stopping. */
    if (bailout) {
        if (unjoined != NULL) {
            http_server_pool_join_threads(server, unjoined);
        }

        server->start_active = false;
        zend_bailout();
    }

    return rc;
}

/* Suspends start() until stop() resolves the server's wait event, or until the
 * coroutine is cancelled. Returns false with an exception set when no waker can
 * be made; *bailout is set when the suspend unwound by a bailout, which the
 * caller rethrows after its own teardown. */
static bool http_server_await_stop(http_server_object *server, bool *bailout)
{
    /* Create wait event and suspend until stop() is called */
    zend_coroutine_t *coroutine = ZEND_ASYNC_CURRENT_COROUTINE;

    server->wait_event = create_server_wait_event();

    /* Create waker for coroutine */
    if (ZEND_ASYNC_WAKER_NEW(coroutine) == NULL) {
        server->wait_event->dispose(server->wait_event);
        server->wait_event = NULL;
        zend_throw_exception(http_server_runtime_exception_ce,
            "Failed to create waker for server", 0);
        return false;
    }

    /* The waker gets a reference and drops it as soon as something wakes start(); this one keeps the
     * event for a stop() that comes before start() runs again. */
    zend_async_event_t *const wait_event = server->wait_event;
    ZEND_ASYNC_EVENT_ADD_REF(wait_event);

    /* start() may run in a scope that was cancelled before it. */
    const zend_async_scope_t *const around = coroutine->scope;
    const bool around_was_cancelled = ZEND_ASYNC_SCOPE_IS_CANCELLED(around);

    /* Attach coroutine to wait event - will suspend until stop() resolves it */
    zend_async_resume_when(coroutine, server->wait_event, true,
                           zend_async_waker_callback_resolve, NULL);

    /* Suspend coroutine - control returns to event loop. zend_try is
     * the only way to run deadline_tick_stop on a bailout exit too —
     * otherwise longjmp skips it and the periodic timer keeps libuv
     * loop alive past worker shutdown (scheduler.c:1964 asserts). */
    volatile bool bailed = false;
    http_bailout_state_t bailout_state;
    http_bailout_state_save(&bailout_state);

    zend_try {
        if (server->is_worker_clone) {
            fiu_do_on("server/pool/worker_wait_bailout", zend_bailout());
        }
        ZEND_ASYNC_SUSPEND();
        if (EG(exception)) {
            /* A scope that lets its coroutines go on when it is cancelled makes them zombies: what woke
             * a zombie is a cancellation of its own. */
            server->cancelled_with_scope = false == around_was_cancelled && ZEND_ASYNC_SCOPE_IS_CANCELLED(around)
                && false == ZEND_COROUTINE_IS_ZOMBIE(coroutine);
            zend_clear_exception();
        }
    } zend_catch {
        http_bailout_state_restore(&bailout_state);
        bailed = true;
    } zend_end_try();

    /* Retire the owning subscription on normal and bailout exits alike. The
     * clone destructor must never notify an event left in an abandoned waker. */
    server->wait_event = NULL;
    zend_async_waker_clean(coroutine);
    wait_event->dispose(wait_event);
    *bailout = bailed;
    return true;
}

/* CODEL_TARGET_MS, the ops override of the CoDel target: a whole number of
 * milliseconds in 0..10000, 0 turning CoDel off. Sets *set to false when the
 * variable is unset or empty. Anything else throws, naming the variable and
 * its value: a value read as 0 would switch CoDel off without a word.
 * Read as PHP's getenv() reads it: on Windows ZTS, putenv() sets only the
 * process environment, which the CRT's getenv() does not see. */
static bool http_server_codel_env_target(bool *set, uint64_t *ms)
{
    zend_string *const env = php_getenv(ZEND_STRL("CODEL_TARGET_MS"));

    *set = false;

    if (env == NULL) {
        return true;
    }

    uint64_t value = 0;
    const char *p = ZSTR_VAL(env);

    for (; *p >= '0' && *p <= '9' && value <= 10000; p++) {
        value = value * 10 + (uint64_t)(*p - '0');
    }

    const bool valid = *p == '\0' && value <= 10000;

    if (!valid) {
        zend_throw_exception_ex(http_server_invalid_argument_exception_ce, 0,
            "CODEL_TARGET_MS must be a whole number of milliseconds from 0 to "
            "10000, got \"%s\"", ZSTR_VAL(env));
    } else if (ZSTR_LEN(env) > 0) {
        *set = true;
        *ms  = value;
    }

    zend_string_release(env);
    return valid;
}

/* One run of the server, from binding the listeners to the drain after stop(). */
static void http_server_start_run(INTERNAL_FUNCTION_PARAMETERS)
{
    http_server_object *server = Z_HTTP_SERVER_P(ZEND_THIS);

    if (server->running) {
        zend_throw_exception(http_server_runtime_exception_ce,
            "Server is already running", 0);
        RETURN_FALSE;
    }

    if (!http_protocol_has_handler(&server->protocol_handlers, HTTP_PROTOCOL_HTTP1) &&
        !http_protocol_has_handler(&server->protocol_handlers, HTTP_PROTOCOL_HTTP2) &&
        !http_protocol_has_handler(&server->protocol_handlers, HTTP_PROTOCOL_GRPC) &&
        server->static_handler_count == 0) {
        zend_throw_exception(http_server_runtime_exception_ce,
            "No HTTP handler registered. Call addHttpHandler(), "
            "addHttp2Handler(), addGrpcHandler(), or addStaticHandler() first", 0);
        RETURN_FALSE;
    }

    /* Check if TrueAsync scheduler is available */
    if (!zend_scheduler_is_enabled()) {
        zend_throw_exception(http_server_runtime_exception_ce,
            "TrueAsync scheduler is not available. Make sure async extension is loaded", 0);
        RETURN_FALSE;
    }

    /* Launch scheduler if not already active */
    if (!ZEND_ASYNC_IS_ACTIVE) {
        if (!ZEND_ASYNC_SCHEDULER_LAUNCH()) {
            zend_throw_exception(http_server_runtime_exception_ce,
                "Failed to launch TrueAsync scheduler", 0);
            RETURN_FALSE;
        }
    }

    /* Built-in worker pool dispatch (issue #11). When workers > 1 AND
     * we are not ourselves a worker clone constructed by transfer_obj,
     * delegate to http_server_start_pool which spawns Async\ThreadPool
     * and awaits every worker's standalone start(). Worker clones fall
     * through to the standalone path below. The scheduler must already
     * be active at this point — ThreadPool::__construct registers
     * worker threads with the reactor, and Future::await suspends the
     * calling coroutine. */
    /* Checked on the caller's thread, before any worker starts. */
    {
        bool codel_env_set;
        uint64_t codel_env_ms;

        if (!http_server_codel_env_target(&codel_env_set, &codel_env_ms)) {
            RETURN_FALSE;
        }
    }

    if (!server->is_worker_clone) {
        zval workers_zv;
        ZVAL_UNDEF(&workers_zv);
        zend_call_method_with_0_params(Z_OBJ(server->config), NULL, NULL,
                                       "getWorkers", &workers_zv);
        const int workers_n = (Z_TYPE(workers_zv) == IS_LONG) ? (int)Z_LVAL(workers_zv) : 1;
        zval_ptr_dtor(&workers_zv);

        if (workers_n > 1) {
            if (http_server_start_pool(server, ZEND_THIS, workers_n) == SUCCESS) {
                RETURN_TRUE;
            }

            RETURN_FALSE;
        }
    }

    /* Join the channel before binding anything: a thread slow enough to get here
     * only after the parent published a command missed the broadcast that woke
     * its cohort, and would otherwise outlive it — with the parent waiting. */
    if (server->is_worker_clone && server->pool_ctl != NULL) {
        if (pool_ctl_current(server->pool_ctl) != POOL_CMD_NONE) {
            RETURN_TRUE;
        }

        server->pool_ctl_slot = http_server_pool_ctl_join(server);

        if (UNEXPECTED(server->pool_ctl_slot < 0)) {
            zend_throw_exception(http_server_runtime_exception_ce,
                "Failed to join the worker pool control channel", 0);
            RETURN_THROWS();
        }
    }

    /* A pool worker claims its stats slab slot before any counter is touched,
     * so every subsequent read/write (and every conn that caches the pointer)
     * lands in the worker's own slot. */
    http_server_stats_up(server);

    /* Buckets belong to the instance that serves; before any listener, so no
     * request arrives ahead of them. A pool parent never gets here. */
    http_rate_limits_prepare(server->rate_limits);

    /* Get config values - call PHP methods */
    zval retval;

    /* getBacklog */
    zend_call_method_with_0_params(Z_OBJ(server->config), NULL, NULL, "getBacklog", &retval);
    server->backlog = (int)Z_LVAL(retval);

    /* getMaxConnections */
    zend_call_method_with_0_params(Z_OBJ(server->config), NULL, NULL, "getMaxConnections", &retval);
    server->max_connections = (int)Z_LVAL(retval);

    /* getMaxInflightRequests — admission-reject cap. 0 from config =
     * "derive from max_connections": ×10 is a reasonable default (one
     * accepted conn on average keeps 10 requests alive on H2). When
     * max_connections is also 0 (unlimited), admission stays disabled
     * and the server falls back on CoDel/hard-cap only. */
    zend_call_method_with_0_params(Z_OBJ(server->config), NULL, NULL,
                                   "getMaxInflightRequests", &retval);
    size_t cfg_inflight = (size_t)Z_LVAL(retval);

    if (cfg_inflight == 0 && server->max_connections > 0) {
        cfg_inflight = (size_t)server->max_connections * 10u;
    }

    server->max_inflight_requests = cfg_inflight;
    server->counters_live->active_requests = 0;

    /* Derive backpressure thresholds from max_connections. pause_high = cap,
     * pause_low = 80% of cap (floor 1 below high). When max_connections=0
     * (unlimited) CoDel still runs as the adaptive trigger; hard-cap path
     * is disabled by its own pause_high > 0 guard. */
    if (server->max_connections > 0) {
        server->pause_high = (size_t)server->max_connections;
        server->pause_low  = (server->pause_high * BACKPRESSURE_PAUSE_LOW_RATIO) / 100;

        if (server->pause_low >= server->pause_high) {
            server->pause_low = server->pause_high > 0 ? server->pause_high - 1 : 0;
        }
    } else {
        server->pause_high = 0;
        server->pause_low  = 0;
    }

    server->listeners_paused = false;
    server->codel_window_start_ns = 0;
    server->codel_min_sojourn_ns = 0;
    server->codel_first_above_target_ns = 0;

    /* CoDel target from config (default 0 = off; sojourn-based AQM misfires
     * on HTTP/2 mux). CODEL_TARGET_MS env var still honoured as an
     * ops-friendly override — no rebuild needed to tune a running
     * deployment. 0 (either source) disables CoDel; hard-cap hysteresis
     * keeps working. */
    zend_call_method_with_0_params(Z_OBJ(server->config), NULL, NULL,
                                   "getBackpressureTargetMs", &retval);
    uint64_t codel_target_ms = (uint64_t)Z_LVAL(retval);
    bool codel_env_set;
    uint64_t codel_env_ms;

    /* Valid here: start() checked it before the pool branch. */
    if (http_server_codel_env_target(&codel_env_set, &codel_env_ms) && codel_env_set) {
        codel_target_ms = codel_env_ms;
    }

    server->codel_target_ns = codel_target_ms * 1000000ULL;

    /* Timeouts: config setters validate range, so zend_long fits into uint32_t here. */
    zend_call_method_with_0_params(Z_OBJ(server->config), NULL, NULL, "getReadTimeout", &retval);
    server->read_timeout_s = (uint32_t)Z_LVAL(retval);

    zend_call_method_with_0_params(Z_OBJ(server->config), NULL, NULL, "getWriteTimeout", &retval);
    server->view.write_timeout_s = (uint32_t)Z_LVAL(retval);

    zend_call_method_with_0_params(Z_OBJ(server->config), NULL, NULL, "getKeepAliveTimeout", &retval);
    server->keepalive_timeout_s = (uint32_t)Z_LVAL(retval);

    zend_call_method_with_0_params(Z_OBJ(server->config), NULL, NULL, "getShutdownTimeout", &retval);
    server->shutdown_timeout_s = (uint32_t)Z_LVAL(retval);

    /* Drain knobs from config, converted to ns. 0 remains 0
     * (disabled per knob semantics). */
    zend_call_method_with_0_params(Z_OBJ(server->config), NULL, NULL, "getMaxConnectionAgeMs", &retval);
    server->max_connection_age_ns       = (uint64_t)Z_LVAL(retval) * 1000000ULL;

    zend_call_method_with_0_params(Z_OBJ(server->config), NULL, NULL, "getMaxConnectionAgeGraceMs", &retval);
    server->max_connection_age_grace_ns = (uint64_t)Z_LVAL(retval) * 1000000ULL;

    zend_call_method_with_0_params(Z_OBJ(server->config), NULL, NULL, "getDrainSpreadMs", &retval);
    server->drain_spread_ns             = (uint64_t)Z_LVAL(retval) * 1000000ULL;

    zend_call_method_with_0_params(Z_OBJ(server->config), NULL, NULL, "getDrainCooldownMs", &retval);
    server->drain_cooldown_ns           = (uint64_t)Z_LVAL(retval) * 1000000ULL;

    zend_call_method_with_0_params(Z_OBJ(server->config), NULL, NULL, "getStreamWriteBufferBytes", &retval);
    server->view.stream_write_buffer_bytes   = (uint32_t)Z_LVAL(retval);

    /* H3 knobs (NEXT_STEPS.md §5). Cached now so listener-spawn / connection-
     * accept paths can read without bouncing back through the userland
     * config object. */
    zend_call_method_with_0_params(Z_OBJ(server->config), NULL, NULL, "getHttp3IdleTimeoutMs", &retval);
    server->view.http3_idle_timeout_ms        = (uint32_t)Z_LVAL(retval);

    zend_call_method_with_0_params(Z_OBJ(server->config), NULL, NULL, "getHttp3StreamWindowBytes", &retval);
    server->view.http3_stream_window_bytes    = (uint32_t)Z_LVAL(retval);

    zend_call_method_with_0_params(Z_OBJ(server->config), NULL, NULL, "getHttp3MaxConcurrentStreams", &retval);
    server->view.http3_max_concurrent_streams = (uint32_t)Z_LVAL(retval);

    zend_call_method_with_0_params(Z_OBJ(server->config), NULL, NULL, "getHttp3PeerConnectionBudget", &retval);
    server->view.http3_peer_connection_budget = (uint32_t)Z_LVAL(retval);

    zend_call_method_with_0_params(Z_OBJ(server->config), NULL, NULL, "getHttp3SocketBufferBytes", &retval);
    server->view.http3_socket_buffer_bytes = (uint32_t)Z_LVAL(retval);

    zend_call_method_with_0_params(Z_OBJ(server->config), NULL, NULL, "getTlsBufferBytes", &retval);
    server->view.tls_buffer_bytes = (uint32_t)Z_LVAL(retval);

    zend_call_method_with_0_params(Z_OBJ(server->config), NULL, NULL, "isHttp3AltSvcEnabled", &retval);
    server->view.http3_alt_svc_enabled = (Z_TYPE(retval) == IS_TRUE);

    zend_call_method_with_0_params(Z_OBJ(server->config), NULL, NULL, "isHttp3Pacing", &retval);
    server->view.http3_pacing = (Z_TYPE(retval) == IS_TRUE);

    zend_call_method_with_0_params(Z_OBJ(server->config), NULL, NULL, "isRequestScope", &retval);
    server->view.request_scope = (Z_TYPE(retval) == IS_TRUE);

    zend_call_method_with_0_params(Z_OBJ(server->config), NULL, NULL, "isTelemetryEnabled", &retval);
    server->view.telemetry_enabled = (Z_TYPE(retval) == IS_TRUE);

    zend_call_method_with_0_params(Z_OBJ(server->config), NULL, NULL, "isBodyStreamingEnabled", &retval);
    server->view.body_streaming_enabled = (Z_TYPE(retval) == IS_TRUE);

    zend_call_method_with_0_params(Z_OBJ(server->config), NULL, NULL, "getIgnoreUserAbort", &retval);
    server->view.ignore_user_abort = (Z_TYPE(retval) == IS_TRUE);

    /* Stamps drive CoDel sojourn samples, the telemetry aggregate
     * (sojourn_sum / service_sum / sojourn_max) and the access-log duration.
     * Drain falls back to a fresh hrtime when end_ns is 0, so it does not
     * require stamps. */
    server->view.sample_stamps_enabled =
        (server->codel_target_ns != 0) || server->view.telemetry_enabled
        || server->log_state.has_access;

    /* Mirror configured max_body_size into the global parser pool.
     * Both the H1 parser (via http_parser_create on checkout) and the
     * H2 DATA-frame guard read from this global. Existing pooled parsers
     * carry the older limit, but pool starts empty at server construction
     * so this is a clean cutover. */
    zend_call_method_with_0_params(Z_OBJ(server->config), NULL, NULL, "getMaxBodySize", &retval);

    if (Z_LVAL(retval) > 0) {
        HTTP_SERVER_G(parser_pool).max_body_size = (size_t)Z_LVAL(retval);
    }

    server->view.drain_epoch_current  = 0;
    server->drain_last_fired_ns  = 0;

    /* Get listeners */
    /* Bound addresses live in the shared set even for a lone start(): a
     * server transferred while running must hand its clones the socket it
     * bound itself, not leave them to collide with it. */
    if (UNEXPECTED(http_server_listen_set_ensure(server) == NULL)) {
        zend_throw_exception(http_server_runtime_exception_ce,
            "Failed to allocate the shared listener set", 0);
        RETURN_THROWS();
    }

    zval listeners_zval;
    zend_call_method_with_0_params(Z_OBJ(server->config), NULL, NULL, "getListeners", &listeners_zval);

    if (Z_TYPE(listeners_zval) != IS_ARRAY || zend_hash_num_elements(Z_ARRVAL(listeners_zval)) == 0) {
        zval_ptr_dtor(&listeners_zval);
        zend_throw_exception(http_server_runtime_exception_ce,
            "No listeners configured. Use HttpServerConfig::addListener()", 0);
        RETURN_FALSE;
    }

    /* Create server scope WITH a zend_object.
     *
     * Each completed handler coroutine calls async_scope_notify_coroutine_finished
     * -> scope->try_to_dispose, and try_to_dispose consults scope_can_be_disposed
     * to decide whether to invoke scope_dispose. For a plain NEW_SCOPE (no
     * scope_object) and no CANCELLED flag, the check
     *
     *     can_be_disposed && !(CANCELLED || scope_object == NULL)  →  return false
     *
     * collapses to !(false || true) == false — i.e. dispose is NOT blocked,
     * and the scope gets freed as soon as it goes empty. For us that means:
     * first request finishes → scope freed → server->server_scope dangles →
     * second request's dispatch_request wild-jumps through the freed struct's
     * before_coroutine_enqueue pointer.
     *
     * Creating the scope WITH a zend_object makes scope_object non-NULL, so
     * the check above fires (return false) and try_to_dispose bails without
     * calling scope_dispose. The scope then stays alive for the whole server
     * lifetime, regardless of how many handler coroutines complete.
     *
     * An exception nobody catches beside start() cancels the scope with its
     * parent, and a cancelled scope is freed once it is empty even so, while
     * start() is yet to drain it: the owner pin keeps it until
     * http_server_release_scope(). */
    /* A restart makes a fresh scope, so the one the previous run left behind
     * has to go first — overwriting the field would strand it, and nothing
     * else would ever release it. */
    http_server_release_scope(server);

    server->server_scope = ZEND_ASYNC_NEW_SCOPE_WITH_OBJECT(ZEND_ASYNC_CURRENT_SCOPE);

    if (!server->server_scope) {
        zval_ptr_dtor(&listeners_zval);
        zend_throw_exception(http_server_runtime_exception_ce,
            "Failed to create server scope", 0);
        RETURN_FALSE;
    }

    server->scope_drained = false;
    server->cancelled_with_scope = false;

    /* Hard-terminate handler coroutines at shutdown instead of zombifying them:
     * clear DISPOSE_SAFELY (inherited from the main scope), else cancel() leaves
     * zombies and the shutdown drain's awaitAfterCancellation waits forever
     * (issue #74). Child request scopes inherit this non-safe mode. */
    ZEND_ASYNC_SCOPE_CLR_DISPOSE_SAFELY(server->server_scope);
    ZEND_ASYNC_SCOPE_SET_OWNER_PINNED(server->server_scope);

    /* Keep our own pointer to the scope's zend_object. scope_destroy (the
     * dtor_obj handler) runs during request shutdown's dtor phase BEFORE
     * our http_server_free (the free_obj handler) runs — and it nulls
     * scope->scope_object, so we can't reach the object via server_scope
     * at that point. Stashing our own ref keeps it reachable until we
     * explicitly release it. */
    server->scope_object = server->server_scope->scope_object;

    if (UNEXPECTED(!http_server_scope_catch_uncaught(server->scope_object))) {
        zval_ptr_dtor(&listeners_zval);
        RETURN_THROWS();
    }

    /* Build TLS context up-front if any listener declared tls=true.
     * Doing this *before* binding sockets keeps the failure path cheap:
     * a bad cert means no listen_event allocation at all, and the
     * exception we throw carries OpenSSL's own diagnostic string. */
#ifdef HAVE_OPENSSL
    {
        bool any_tls_listener = false;
        zval *tls_probe;
        ZEND_HASH_FOREACH_VAL(Z_ARRVAL(listeners_zval), tls_probe) {
            if (Z_TYPE_P(tls_probe) != IS_ARRAY) {
                continue;
            }

            zval *tls_flag =
                zend_hash_str_find(Z_ARRVAL_P(tls_probe), "tls", 3);

            if (tls_flag != NULL && zend_is_true(tls_flag)) {
                any_tls_listener = true;
                break;
            }
        } ZEND_HASH_FOREACH_END();

        if (any_tls_listener) {
            zval cert_zv, key_zv;
            zend_call_method_with_0_params(Z_OBJ(server->config), NULL, NULL,
                                           "getCertificate", &cert_zv);
            zend_call_method_with_0_params(Z_OBJ(server->config), NULL, NULL,
                                           "getPrivateKey", &key_zv);

            const char *cert_path =
                (Z_TYPE(cert_zv) == IS_STRING) ? Z_STRVAL(cert_zv) : NULL;
            const char *key_path =
                (Z_TYPE(key_zv)  == IS_STRING) ? Z_STRVAL(key_zv)  : NULL;

            char tls_err[TLS_ERR_BUF_SIZE];
            tls_err[0] = '\0';
            server->tls_ctx = tls_context_new(cert_path, key_path,
                                              tls_err, sizeof(tls_err));

            zval_ptr_dtor(&cert_zv);
            zval_ptr_dtor(&key_zv);

            if (server->tls_ctx == NULL) {
                zval_ptr_dtor(&listeners_zval);
                zend_throw_exception(http_server_runtime_exception_ce,
                    tls_err[0] != '\0'
                        ? tls_err
                        : "Failed to initialise TLS context",
                    0);
                RETURN_FALSE;
            }
        }
    }
#else
    /* Built without OpenSSL — refuse TLS at start() rather than
     * silently falling back to plaintext on a listener that asked for
     * encryption. Mirrors the pre-step-2 behaviour of enableTls(). */
    {
        zval *tls_probe;
        ZEND_HASH_FOREACH_VAL(Z_ARRVAL(listeners_zval), tls_probe) {
            if (Z_TYPE_P(tls_probe) != IS_ARRAY) {
                continue;
            }

            zval *tls_flag =
                zend_hash_str_find(Z_ARRVAL_P(tls_probe), "tls", 3);

            if (tls_flag != NULL && zend_is_true(tls_flag)) {
                zval_ptr_dtor(&listeners_zval);
                zend_throw_exception(http_server_runtime_exception_ce,
                    "TLS listener requested but extension was built "
                    "without OpenSSL support", 0);
                RETURN_FALSE;
            }
        } ZEND_HASH_FOREACH_END();
    }
#endif

    /* Create listen sockets for each listener */
    zval *listener;
    zend_ulong listener_index;
    server->listener_count = 0;

    ZEND_HASH_FOREACH_NUM_KEY_VAL(Z_ARRVAL(listeners_zval), listener_index, listener) {
        if (server->listener_count >= MAX_LISTENERS) {
            break;
        }

        if (Z_TYPE_P(listener) != IS_ARRAY) {
            continue;
        }

        zval *type_zv = zend_hash_str_find(Z_ARRVAL_P(listener), "type", 4);

        if (!type_zv || Z_TYPE_P(type_zv) != IS_STRING) {
            continue;
        }

        if (strcmp(Z_STRVAL_P(type_zv), "tcp") == 0) {
            zval *host_zv = zend_hash_str_find(Z_ARRVAL_P(listener), "host", 4);
            zval *port_zv = zend_hash_str_find(Z_ARRVAL_P(listener), "port", 4);
            zval *tls_zv = zend_hash_str_find(Z_ARRVAL_P(listener), "tls", 3);
            zval *mask_zv = zend_hash_str_find(Z_ARRVAL_P(listener), "protocol_mask", sizeof("protocol_mask") - 1);

            if (!host_zv || !port_zv) continue;

            const char *host = Z_STRVAL_P(host_zv);
            int port = (int)Z_LVAL_P(port_zv);
            bool tls = tls_zv && zend_is_true(tls_zv);
            uint32_t protocol_mask = (mask_zv && Z_TYPE_P(mask_zv) == IS_LONG)
                ? (uint32_t)Z_LVAL_P(mask_zv)
                : (HTTP_PROTO_MASK_HTTP1 | HTTP_PROTO_MASK_HTTP2);

            unsigned int listen_flags = 0;
            zend_async_listen_event_t *listen_event = NULL;

            /* Two strategies for several threads on one host:port. Where the
             * kernel load-balances SO_REUSEPORT (Linux, FreeBSD) each thread
             * binds for itself. Everywhere else — macOS, the other BSDs,
             * Solaris and Windows, which has no SO_REUSEPORT at all — the
             * address is bound once into the shared set and every thread
             * adopts a duplicate of that one socket. The duplicate is not
             * cosmetic: the reactor closes what it adopts, so a descriptor
             * handed out verbatim would die with the first thread to stop. */
            if (http_server_use_reuseport() && port != 0) {
                listen_flags |= ZEND_ASYNC_LISTEN_F_REUSEPORT;
            } else if (server->listen_set != NULL) {
                /* Port 0 always comes here, REUSEPORT or not: the address is
                 * bound once and every thread adopts a duplicate, so the whole
                 * server answers on the one port the kernel gave. */
                const char *error = NULL;
                const zend_socket_t adopted = http_listen_set_acquire_tcp(
                    server->listen_set, host, port, listener_index, server->backlog, &error);

                if (!http_socket_valid(adopted)) {
                    zend_throw_exception_ex(http_server_runtime_exception_ce, 0,
                        "Failed to acquire TCP listener for %s:%d (%s)",
                        host, port, error != NULL ? error : "unknown");
                } else {
                    listen_event = ZEND_ASYNC_SOCKET_LISTEN_FD(
                        adopted, server->backlog, listen_flags, 0);
                }
            }

            if (listen_event == NULL && !EG(exception)) {
                listen_event = ZEND_ASYNC_SOCKET_LISTEN_EX(
                    host, port, server->backlog, listen_flags, 0);
            }

            if (!listen_event) {
                /* Cleanup already-created listen events */
                for (size_t i = 0; i < server->listener_count; i++) {
                    http_server_listener_release(&server->listeners[i]);
                }

                server->listener_count = 0;
#ifdef HAVE_OPENSSL
                /* Drop the TLS context so a subsequent start() rebuilds
                 * it instead of leaking the partially-wired one. */
                if (server->tls_ctx != NULL) {
                    tls_context_free(server->tls_ctx);
                    server->tls_ctx = NULL;
                }
#endif
                zval_ptr_dtor(&listeners_zval);
                if (!EG(exception)) {
                    zend_throw_exception_ex(http_server_runtime_exception_ce, 0,
                        "Failed to bind listener on %s:%d", host, port);
                }
                RETURN_THROWS();
            }

            server->listeners[server->listener_count].listen_event = listen_event;
            server->listeners[server->listener_count].tls = tls;
            server->listeners[server->listener_count].protocol_mask = protocol_mask;
            server->listener_count++;

            listen_event->base.add_callback(&listen_event->base,
                ZEND_ASYNC_EVENT_CALLBACK(http_server_accept_callback));

            /* uv_listen refuses on every platform — a backlog the kernel
             * will not grant, a descriptor limit — and on Windows an address
             * conflict is reported here rather than at bind(), so a listener
             * that bound cleanly still fails at this point. Dropping the
             * answer left the server in its accept loop with nothing bound
             * and no exception reaching the caller. */
            if (UNEXPECTED(!listen_event->base.start(&listen_event->base))) {
                for (size_t i = 0; i < server->listener_count; i++) {
                    http_server_listener_release(&server->listeners[i]);
                }

                server->listener_count = 0;
#ifdef HAVE_OPENSSL
                if (server->tls_ctx != NULL) {
                    tls_context_free(server->tls_ctx);
                    server->tls_ctx = NULL;
                }
#endif
                zval_ptr_dtor(&listeners_zval);
                if (!EG(exception)) {
                    zend_throw_exception_ex(http_server_runtime_exception_ce, 0,
                        "Failed to listen on %s:%d", host, port);
                }
                RETURN_THROWS();
            }
        }
#ifdef HAVE_HTTP_SERVER_HTTP3
        else if (strcmp(Z_STRVAL_P(type_zv), "udp_h3") == 0) {
            /* Under the reactor-pool gate the transport reactor owns the H3
             * listener (spawned by the parent in http_server_reactor_pool_up);
             * a worker clone must NOT spawn its own, or two listeners would
             * REUSEPORT-share the socket and the reactor split would not hold.
             * The worker still publishes its request inbox for the reactor to
             * route to. */
            if (http_server_reactor_pool_enabled() && server->is_worker_clone) {
                continue;
            }

            if (server->http3_listener_count >= MAX_LISTENERS) {
                continue;
            }

            zval *host_zv = zend_hash_str_find(Z_ARRVAL_P(listener), "host", 4);
            zval *port_zv = zend_hash_str_find(Z_ARRVAL_P(listener), "port", 4);

            if (!host_zv || !port_zv) continue;

            /* QUIC mandates TLS — we asserted any_tls_listener above and
             * server->tls_ctx was built. Hand the SSL_CTX* to the listener
             * so it can spin per-connection SSLs via ngtcp2_crypto_ossl. */
# ifdef HAVE_OPENSSL
            void *ssl_ctx = (server->tls_ctx != NULL) ? server->tls_ctx->ctx : NULL;
# else
            void *ssl_ctx = NULL;
# endif
            http3_listener_t *h3 = http3_listener_spawn(
                Z_STRVAL_P(host_zv), (int)Z_LVAL_P(port_zv), ssl_ctx,
                /* server_obj: */ server, /* reactor_ctx: */ NULL);
            if (!h3) {
                /* Unwind both TCP and H3 listeners — start() is all-or-nothing. */
                for (size_t i = 0; i < server->listener_count; i++) {
                    http_server_listener_release(&server->listeners[i]);
                }

                server->listener_count = 0;
                for (size_t i = 0; i < server->http3_listener_count; i++) {
                    http3_listener_destroy(server->http3_listeners[i]);
                    server->http3_listeners[i] = NULL;
                }

                server->http3_listener_count = 0;
# ifdef HAVE_OPENSSL
                if (server->tls_ctx != NULL) {
                    tls_context_free(server->tls_ctx);
                    server->tls_ctx = NULL;
                }
# endif
                zval_ptr_dtor(&listeners_zval);
                RETURN_FALSE;
            }

            server->http3_listeners[server->http3_listener_count++] = h3;
        }
#else
        else if (strcmp(Z_STRVAL_P(type_zv), "udp_h3") == 0) {
            zval_ptr_dtor(&listeners_zval);
            zend_throw_exception(http_server_runtime_exception_ce,
                "HTTP/3 listener requested but extension was built without "
                "--enable-http3 support", 0);
            RETURN_FALSE;
        }
#endif
        else if (strcmp(Z_STRVAL_P(type_zv), "unix") == 0) {
            if (server->listener_count >= MAX_LISTENERS) {
                continue;
            }

            zval *path_zv = zend_hash_str_find(Z_ARRVAL_P(listener), "path", 4);
            zval *mask_zv = zend_hash_str_find(Z_ARRVAL_P(listener), "protocol_mask", sizeof("protocol_mask") - 1);

            if (!path_zv || Z_TYPE_P(path_zv) != IS_STRING) continue;

            uint32_t protocol_mask = (mask_zv && Z_TYPE_P(mask_zv) == IS_LONG)
                ? (uint32_t)Z_LVAL_P(mask_zv)
                : (HTTP_PROTO_MASK_HTTP1 | HTTP_PROTO_MASK_HTTP2);

            zend_async_listen_event_t *listen_event = NULL;
            bool unlink_on_close = false;

#ifndef PHP_WIN32
            /* AF_UNIX has no SO_REUSEPORT under any kernel, so the path is
             * always bound once into the shared set and adopted per thread.
             * The set owns the path and unlinks it with the last reference. */
            if (server->listen_set != NULL) {
                const char *error = NULL;
                const zend_socket_t adopted = http_listen_set_acquire_unix(
                    server->listen_set, Z_STRVAL_P(path_zv), Z_STRLEN_P(path_zv),
                    server->backlog, &error);

                if (!http_socket_valid(adopted)) {
                    zend_throw_exception_ex(http_server_runtime_exception_ce, 0,
                        "Failed to acquire AF_UNIX listener for %s (%s)",
                        Z_STRVAL_P(path_zv), error != NULL ? error : "unknown");
                } else {
                    listen_event = ZEND_ASYNC_SOCKET_LISTEN_FD(
                        adopted, server->backlog, ZEND_ASYNC_LISTEN_F_UNIX, 0);
                }
            }
#endif

            if (listen_event == NULL && !EG(exception)) {
                /* Single-worker server: bind the path directly and own it.
                 * The reactor binds a uv_pipe_t; accepted connections flow
                 * through http_server_accept_callback exactly like TCP. */
#ifndef PHP_WIN32
                /* Drop a leftover socket file from a crashed prior run so
                 * bind() does not fail with EADDRINUSE on our own stale path. */
                http_server_unix_unlink_if_stale(Z_STRVAL_P(path_zv));
#endif
                listen_event = ZEND_ASYNC_SOCKET_LISTEN_EX(
                    Z_STRVAL_P(path_zv), 0, server->backlog, ZEND_ASYNC_LISTEN_F_UNIX, 0);
                unlink_on_close = true;
            }

            if (!listen_event) {
                /* Unwind every listener created so far — start() is
                 * all-or-nothing. */
                for (size_t i = 0; i < server->listener_count; i++) {
                    http_server_listener_release(&server->listeners[i]);
                }

                server->listener_count = 0;
#ifdef HAVE_HTTP_SERVER_HTTP3
                for (size_t i = 0; i < server->http3_listener_count; i++) {
                    http3_listener_destroy(server->http3_listeners[i]);
                    server->http3_listeners[i] = NULL;
                }

                server->http3_listener_count = 0;
#endif
#ifdef HAVE_OPENSSL
                if (server->tls_ctx != NULL) {
                    tls_context_free(server->tls_ctx);
                    server->tls_ctx = NULL;
                }
#endif
                zval_ptr_dtor(&listeners_zval);
                /* An exception is already pending — from the dup() failure
                 * above, or thrown by the reactor with the uv_strerror. */
                RETURN_FALSE;
            }

            server->listeners[server->listener_count].listen_event = listen_event;
            server->listeners[server->listener_count].tls = false;
            server->listeners[server->listener_count].unlink_on_close = unlink_on_close;
            server->listeners[server->listener_count].protocol_mask = protocol_mask;
            server->listener_count++;

            listen_event->base.add_callback(&listen_event->base,
                ZEND_ASYNC_EVENT_CALLBACK(http_server_accept_callback));

            if (UNEXPECTED(!listen_event->base.start(&listen_event->base))) {
                for (size_t i = 0; i < server->listener_count; i++) {
                    http_server_listener_release(&server->listeners[i]);
                }

                server->listener_count = 0;
                zval_ptr_dtor(&listeners_zval);
                if (!EG(exception)) {
                    zend_throw_exception_ex(http_server_runtime_exception_ce, 0,
                        "Failed to listen on unix socket %s", Z_STRVAL_P(path_zv));
                }
                RETURN_FALSE;
            }
        }
    } ZEND_HASH_FOREACH_END();

    zval_ptr_dtor(&listeners_zval);

    size_t total_listeners = server->listener_count;
#ifdef HAVE_HTTP_SERVER_HTTP3
    total_listeners += server->http3_listener_count;
#endif
    if (total_listeners == 0) {
        zend_throw_exception(http_server_runtime_exception_ce,
            "No valid listeners could be created", 0);
        RETURN_FALSE;
    }

#ifdef HAVE_HTTP_SERVER_HTTP3
    /* Pre-compute the Alt-Svc header value once, while we
     * have visibility into the H3 listener set. Format per RFC 7838:
     *   Alt-Svc: h3=":<port>"; ma=86400
     * Multiple H3 listeners → first one wins (clients almost never act
     * on the second alternative anyway; chaining is a future polish).
     * PHP_HTTP3_DISABLE_ALT_SVC=1 disables emission for operators who
     * are still rolling H3 out and don't want clients migrating yet. */
    if (server->alt_svc_header_value != NULL) {
        zend_string_release(server->alt_svc_header_value);
        server->alt_svc_header_value = NULL;
    }

    if (server->http3_listener_count > 0
        && http_server_get_http3_alt_svc_enabled(server)
        && getenv("PHP_HTTP3_DISABLE_ALT_SVC") == NULL) {
        const int port = http3_listener_port(server->http3_listeners[0]);
        char buf[64];
        const int n = snprintf(buf, sizeof(buf),
            "h3=\":%d\"; ma=86400", port);

        if (n > 0 && n < (int)sizeof(buf)) {
            server->alt_svc_header_value = zend_string_init(buf, (size_t)n, 0);
        }
    }
#endif

    server->stopping = false;
    server->starting = true;

    {
        http_server_config_t *cfg = http_server_config_from_obj(Z_OBJ(server->config));
        http_server_start_logging(server, cfg);
        http_logf_info(&server->log_state,
                       "server.start backlog=%d max_connections=%d",
                       server->backlog, server->max_connections);
        http_rate_limits_log_start(server->rate_limits, cfg, &server->log_state);
    }

    /* The listeners are armed and `running` is not set yet. */
    if (server->is_worker_clone) {
        fiu_do_on("server/pool/worker_bound_bailout", zend_bailout());
    }

    server->starting = false;
    server->running = true;
    current_server = server;

    /* Per-worker deadline watchdog: one periodic timer that walks the
     * conn arena's alive list each tick and force-closes idle conns
     * whose deadline_ns has elapsed. Replaces per-conn write_timer +
     * per-await read-timeout creation. Failure here is non-fatal. */
    http_server_deadline_tick_start(server);

    /* Topics (issue #2). Attach needs a live reactor on this thread, which we
     * have here — the mailbox handle is created on it. */
    http_server_topic_hub_ensure(server);

    /* A worker that fails to attach gets no topic tree, and then every
     * subscribe() on it throws while every publish() quietly does nothing. That
     * is worse than not starting, so it is fatal rather than a degradation. */
    const bool room_hub_attached = server->topic_hub != NULL
        && room_hub_attach(server->topic_hub) >= 0;

    if (server->topic_hub != NULL && !room_hub_attached) {
        zend_throw_exception_ex(http_server_runtime_exception_ce, 0,
            "Failed to attach this worker to the room hub: all %d slots "
            "are taken, or this thread is still attached",
            ROOM_HUB_MAX_WORKERS);
        RETURN_FALSE;
    }

    /* Worker-pool clone under the reactor-pool gate: publish a request inbox so
     * a reactor can route parsed requests to this worker. No-op otherwise.
     * Not when a stop() already waits: the inbox would take requests until the
     * do_stop below unpublished it, and run them after the stop. */
    if (!server->stopping) {
        http_server_worker_inbox_up(server);
    }

    /* A command published before this worker joined the control channel rang
     * none of its slots, and a wake that came before `running` was set was
     * dropped: nothing else would retire this worker, and reload() waits for
     * its exit. The retire coroutine runs once await_stop suspends. */
    if (server->pool_ctl_slot >= 0) {
        http_server_pool_retire_queue(server);
    }

    bool bailout = false;

    if (UNEXPECTED(server->stopping)) {
        /* A stop() that ran while the log sinks were opening found the server
         * not yet running and left the stop to start(). The wait event does not
         * exist yet, so do_stop has nothing to wake and there is nothing to
         * wait for. */
        http_server_do_stop(server, NULL);
    } else if (!http_server_await_stop(server, &bailout)) {
        /* This path never reaches the exits below, so the slot and the hub
         * reference are dropped here instead. */
        http_server_worker_inbox_unpublish(server);

        if (room_hub_attached) {
            room_hub_detach(server->topic_hub);
        }

        RETURN_FALSE;
    }

    /* Pair to deadline_tick_start above — same lifecycle, runs on every
     * exit (normal, cancellation, bailout). Without this the periodic
     * timer keeps libuv loop alive past worker shutdown and
     * scheduler.c:1964 asserts ("The event loop must be stopped"). */
    http_server_deadline_tick_stop(server);
    http_server_pool_ctl_leave(server);

    if (UNEXPECTED(bailout)) {
        /* Nothing drains here — the sessions are torn down below, with the tree
         * already gone. room_topic_unsubscribe_all copes with that; it is the
         * one path where it has to. */
        if (room_hub_attached) {
            /* The request is over — this teardown wakes nobody, because whoever
             * was parked on a room here unwinds with us. */
            room_hub_detach_request_over(server->topic_hub);
        }

        /* No fence on this path: unpublishing at least keeps new picks off an
         * inbox that http_server_free frees. */
        http_server_worker_inbox_unpublish(server);

        /* The scheduler is ending every coroutine. A listener or a connection
         * left armed would go on feeding requests to it, and at request shutdown
         * the last loop run would read from a client after the object store is
         * gone. */
        http_log_server_stop_nowait(&server->log_state);
        server->after_bailout = true;
        http_server_teardown(server);

        /* zend_bailout() does not return to the wrapper that set it. */
        server->start_active = false;
        zend_bailout();
    }

    /* Still running means cancellation woke us, not stop(): a listener left
     * armed on the loop keeps uv_run from ever returning (issue #146). */
    if (server->running) {
        http_server_do_stop(server, "shutdown");
    }

    /* do_stop unpublished the inbox but cannot suspend for the fence; a stop
     * through the pool has run the whole retire before it already. The
     * requests still in the inbox drain into server_scope with the rest. */
    http_server_worker_inbox_retire(server);

    /* Drain in-flight per-request handler coroutines now, while we are still
     * on the start() coroutine and can suspend, so server_scope is empty when
     * the object is freed (issue #74). On bailout we already longjmp'd above. */
    http_server_drain_scope(server);
    response_delivery_owner_close(worker_inbox_delivery_owner(server->worker_inbox));
    http_log_server_stop(&server->log_state);

    /* do_stop retired the connections already; one it left busy may be idle
     * now that the drain has ended the handlers, and closes here. */
    http_server_retire_connections(server);

    /* Only now: a WebSocket session unsubscribes itself as it is destroyed, and
     * the drain above is what destroys them. Detaching first frees the topic
     * tree out from under that teardown, which walks it — SIGSEGV on any stop()
     * with a subscriber still connected. */
    if (room_hub_attached) {
        room_hub_detach(server->topic_hub);
    }

    /* The finally handlers of a scope start() was called in wait for this one to go, and the server
     * object may live on. The connections that are left are retired: none starts a handler in it. */
    if (server->scope_drained) {
        http_server_release_scope(server);
    }

    RETURN_TRUE;
}

/* {{{ proto HttpServer::start(): bool */
ZEND_METHOD(TrueAsync_HttpServer, start)
{
    ZEND_PARSE_PARAMETERS_NONE();

    http_server_object *const server = Z_HTTP_SERVER_P(ZEND_THIS);

    if (http_server_refuse_torn_down(server)) {
        return;
    }

    /* stop() has cleared `running`, and the run it ended is still draining the
     * scope a handler calling this runs in: a second run would release that
     * scope under it. */
    if (server->start_active && !server->running) {
        zend_throw_exception(http_server_runtime_exception_ce,
            "Server is still stopping: start() was called before the previous "
            "start() returned", 0);
        RETURN_FALSE;
    }

    /* Set on a running server too: the run below refuses it at once and must
     * not clear the flag of the run that is still on the stack. */
    const bool outer = !server->start_active;
    server->start_active = true;

    http_server_start_run(INTERNAL_FUNCTION_PARAM_PASSTHRU);

    if (outer) {
        server->start_active = false;
    }
}
/* }}} */

/* Retires every live connection of a stopped server: none starts a request,
 * each finishes what it is running and closes, and one with nothing in flight
 * closes now. A second call closes the connections the first left busy. */
static void http_server_retire_connections(http_server_object *server)
{
    http_connection_t *c = server->conn_arena.alive_head;

    while (c != NULL) {
        /* `next` captured first: a connection that closes unlinks itself. */
        http_connection_t *next = c->next_conn;
        http_connection_retire(c);
        c = next;
    }
}

/* stop() core, shared by the PHP method and the hot-reload self-stop coroutine
 * (issue #93). Never suspends. `reason` != NULL tags the log line. */
static void http_server_do_stop(http_server_object *server, const char *reason)
{
    /* Stop the deadline watchdog FIRST so the periodic timer no longer
     * keeps the libuv loop alive past server stop. Without this, the
     * loop drains forever and stop() never lets the script exit. */
    http_server_deadline_tick_stop(server);

    /* The parent must not hold a wakeup into a loop that is about to close. */
    http_server_pool_ctl_leave(server);

    /* Stop all listen events. dispose() closes the underlying uv handle
     * and frees the fd; AF_UNIX rows also unlink the socket file. */
    for (size_t i = 0; i < server->listener_count; i++) {
        http_server_listener_release(&server->listeners[i]);
    }

    /* Releasing the listeners closed this thread's duplicates only. The
     * master sockets live in the shared set, and holding them past stop()
     * would keep the ports occupied by a server nobody is running. */
    http_listen_set_clear_tcp(server->listen_set);
#ifndef PHP_WIN32
    http_listen_set_clear_unix(server->listen_set);
#endif

#ifdef HAVE_HTTP_SERVER_HTTP3
    for (size_t i = 0; i < server->http3_listener_count; i++) {
        if (server->http3_listeners[i]) {
            http3_listener_destroy(server->http3_listeners[i]);
            server->http3_listeners[i] = NULL;
        }
    }

    server->http3_listener_count = 0;
#endif

    http_server_retire_connections(server);
    http_server_worker_inbox_unpublish(server);

    /* Logger teardown must precede the wait_event notify: waking
     * start() can let the scheduler tear down before our async write
     * completes, leaving the spawn coroutine here stuck mid-await. */
    if (reason != NULL) {
        http_logf_info(&server->log_state, "server.stop reason=%s", reason);
    } else {
        http_logf_info(&server->log_state, "server.stop");
    }

    if (worker_inbox_delivery_owner(server->worker_inbox) == NULL)
        http_log_server_stop(&server->log_state);

    /* Resolve wait event to wake up start(). Not disposed here: the waker of
     * start() and http_server_await_stop() hold it. */
    if (server->wait_event) {
        zend_async_event_t *wait = server->wait_event;
        server->wait_event = NULL;
        ZEND_ASYNC_CALLBACKS_NOTIFY(wait, NULL, NULL);
    }

    /* TODO: Wait for active connections with timeout
     * Then cancel server scope to terminate all connection coroutines */

    server->running = false;
    server->stopping = false;
    current_server = NULL;

    /* Release pooled body buffers held by this thread back to zend_mm.
     * Workers that don't accept further requests don't need their pool
     * any more; keeping it would just inflate RSS until module shutdown. */
    body_pool_shutdown();
#ifdef HAVE_HTTP_COMPRESSION
    http_compression_pool_shutdown();
#endif
}

/* Throws rather than returning early: the cohort has already been told to go, so
 * a caller that cannot wait must not hear "stopped" — the pool is still up. */
static void http_server_await_pool_stopped(http_server_object *server)
{
    zend_coroutine_t *const coroutine = ZEND_ASYNC_CURRENT_COROUTINE;

    if (UNEXPECTED(coroutine == NULL || ZEND_ASYNC_WAKER_NEW(coroutine) == NULL)) {
        zend_throw_exception(http_server_runtime_exception_ce,
            "stop(): cannot await the worker pool from here — call it from a coroutine",
            0);
        return;
    }

    if (server->pool_stopped_event == NULL) {
        server->pool_stopped_event = create_server_wait_event();
    }

    /* One ref per waiter: resume_when(..., true) hands ownership to the waker,
     * and start_pool drops the ref it holds itself. */
    ZEND_ASYNC_EVENT_ADD_REF(server->pool_stopped_event);
    zend_async_resume_when(coroutine, server->pool_stopped_event, true,
                           zend_async_waker_callback_resolve, NULL);
    ZEND_ASYNC_SUSPEND();
    zend_async_waker_clean(coroutine);
}

/* {{{ proto HttpServer::stop(): bool
 * Pool parent (issue #117): retires the cohort and suspends until the pool is
 * down, so stop() returns only once the server is really gone. A standalone
 * server does NOT suspend — stop() there is typically called from a request
 * handler, which the shutdown drain waits on: it would wait for itself. */
ZEND_METHOD(TrueAsync_HttpServer, stop)
{
    ZEND_PARSE_PARAMETERS_NONE();

    http_server_object *server = Z_HTTP_SERVER_P(ZEND_THIS);

    if (!server->running) {
        if (server->starting) {
            server->stopping = true;
        }

        RETURN_TRUE;
    }

    if (server->in_pool_mode) {
        if (!server->stopping) {
            server->stopping = true;
            http_logf_info(&server->log_state, "server.stop mode=pool reason=stop");
            pool_ctl_command(server->pool_ctl, POOL_CMD_STOP);
        }

        http_server_await_pool_stopped(server);

        if (EG(exception)) {
            RETURN_THROWS();
        }

        RETURN_TRUE;
    }

    server->stopping = true;
    http_server_do_stop(server, NULL);
    RETURN_TRUE;
}
/* }}} */

static void http_server_retire_workers(zend_async_thread_pool_t *pool, void *arg)
{
    http_server_object *server = arg;

    server->reload_retired = true;

    /* A stop() that landed meanwhile has told them already, and its command must stand. The
     * closed pool starts no more replacements. Parenthesised for win32_compat.h. */
    if (UNEXPECTED(server->stopping)) {
        (pool->close)(pool);
        return;
    }

    pool_ctl_command(server->pool_ctl, POOL_CMD_RELOAD);
}

/* Replaces the workers. They are told to leave once the first replacement is through the
 * bootloader; a pool without reload_ex() cannot say when that is, so there they leave first. */
static void http_server_rotate_workers(http_server_object *server)
{
    zend_async_thread_pool_t *pool = server->worker_pool;
    server->reload_retired = false;

#if ZEND_ASYNC_API_VERSION_NUMBER >= ((0 << 16) | (29 << 8))
    if (EXPECTED(pool->reload_ex != NULL)) {
        pool->reload_ex(pool, http_server_retire_workers, server);
        return;
    }
#endif

    http_server_retire_workers(pool, server);
    pool->reload(pool);
}

/* {{{ proto HttpServer::reload(): bool
 * Hot reload (issue #93), pool parent only. Rotates the pool via ThreadPool ABI
 * reload_ex() — replacement threads re-run the bootloader, picking up changed
 * code. When the first of them is through it, publishes RELOAD on the control
 * channel and rings the cohort (workers self-stop: drain #74 + stop + exit to
 * the closed pool channel); when it fails, throws and leaves the cohort as it
 * is. Then resubmits one start() task per worker onto the fresh channel. Suspends until
 * the old cohort has fully drained. */
ZEND_METHOD(TrueAsync_HttpServer, reload)
{
    ZEND_PARSE_PARAMETERS_NONE();

    http_server_object *server = Z_HTTP_SERVER_P(ZEND_THIS);

    if (UNEXPECTED(!server->in_pool_mode || server->worker_pool == NULL
                   || server->pool_await_state == NULL)) {
        zend_throw_exception(http_server_runtime_exception_ce,
            "reload() requires the built-in worker pool "
            "(config->setWorkers(N) and a running start())", 0);
        RETURN_THROWS();
    }

    if (UNEXPECTED(server->worker_pool->reload == NULL)) {
        zend_throw_exception(http_server_runtime_exception_ce,
            "true_async is too old for hot reload (ThreadPool ABI < 0.22)", 0);
        RETURN_THROWS();
    }


    if (server->reload_in_progress) {
        RETURN_FALSE; /* one rotation at a time — call again after it returns */
    }

    if (server->stopping) {
        RETURN_FALSE; /* a stop() is draining the cohort — no new one */
    }

    pool_retired_sweep(server);

    server->reload_in_progress = true;

    const int workers = server->pool_worker_ctx_count;
    pool_await_state_t *st = server->pool_await_state;
    const uint64_t t0 = ZEND_ASYNC_NOW();

    http_logf_info(&server->log_state, "reload.start workers=%d", workers);

    /* Transit shells are single-load (the clone consumes the persistent closure
     * copies), so every replacement cohort needs a fresh transfer. Done BEFORE
     * anything is disrupted — a transfer failure aborts the reload cleanly. */
    pool_worker_ctx_t *fresh = pemalloc(sizeof(*fresh) * (size_t)workers, 1);

    for (int i = 0; i < workers; i++) {
        ZVAL_UNDEF(&fresh[i].server_transit);
        fresh[i].done_event = NULL;
        ZEND_ASYNC_THREAD_TRANSFER_ZVAL_TOPLEVEL(&fresh[i].server_transit, ZEND_THIS);

        if (UNEXPECTED(EG(exception))) {
            for (int j = 0; j <= i; j++) {
                http_server_release_worker_shell(&fresh[j].server_transit);
            }

            pefree(fresh, 1);
            http_logf_info(&server->log_state, "reload.failed stage=transfer");
            server->reload_in_progress = false;
            pool_notify_quiesced(server, st);
            RETURN_THROWS();
        }
    }

    /* Reserve completion slots for the fresh cohort BEFORE any old handler can
     * finish, or all_done fires mid-rotation and start_pool tears the pool
     * down under us. */
    st->pending += workers;

    /* Rotate: suspends until every old worker exited; the engine spawns the
     * replacement threads 1:1, each re-running the bootloader. */
    volatile bool bailout = false;
    http_bailout_state_t state;
    http_bailout_state_save(&state);
    zend_try {
        http_server_rotate_workers(server);
    } zend_catch {
        http_bailout_state_restore(&state);
        bailout = true;
    } zend_end_try();

    /* A bailout unwound the rotation; start() joins the threads. Undo only
     * what is ours: st is gone if start() was unwound first. */
    if (UNEXPECTED(bailout)) {
        if (server->pool_await_state == st) {
            st->pending -= workers;
        }

        for (int i = 0; i < workers; i++) {
            http_server_release_worker_shell(&fresh[i].server_transit);
        }

        pefree(fresh, 1);
        server->reload_in_progress = false;
        zend_bailout();
    }

    if (UNEXPECTED(EG(exception))) {
        /* The bootloader failed, and the cohort goes on, or the rotation was aborted
         * (cancellation) — drop the reservation and the fresh shells; a follow-up
         * reload() builds new ones and heals the cohort. */
        st->pending -= workers;

        for (int i = 0; i < workers; i++) {
            http_server_release_worker_shell(&fresh[i].server_transit);
        }

        pefree(fresh, 1);
        http_logf_info(&server->log_state, "reload.failed workers=%s duration_ms=%lu",
                       server->reload_retired || server->stopping ? "retired" : "kept",
                       (unsigned long)(ZEND_ASYNC_NOW() - t0));
        server->reload_in_progress = false;
        pool_notify_quiesced(server, st);
        RETURN_THROWS();
    }

    /* A stop() landed while the rotation was in flight: the old cohort is gone
     * and must stay gone. Drop the reservation and the shells we will not
     * submit — start_pool is now free to finish the teardown. */
    if (UNEXPECTED(server->stopping)) {
        st->pending -= workers;

        for (int i = 0; i < workers; i++) {
            http_server_release_worker_shell(&fresh[i].server_transit);
        }

        pefree(fresh, 1);
        http_logf_info(&server->log_state, "reload.aborted reason=stop");
        server->reload_in_progress = false;
        pool_notify_quiesced(server, st);
        RETURN_FALSE;
    }

    /* Old cohort is gone; clear the command before the replacements can read it,
     * or they would retire the moment they start. Ordered: a replacement only
     * reads the channel from pool_worker_handler, i.e. strictly after submit. */
    pool_ctl_command(server->pool_ctl, POOL_CMD_NONE);

    /* The old cohort has exited: its consumed shells can be released now. The
     * fresh array takes their slot on the server before any submit, so a
     * bailout in the submit loop leaves its futures to start()'s teardown and
     * its shells to http_server_free, which releases the current array. */
    pool_worker_ctx_t *old_ctxs = server->pool_worker_ctx;

    for (int i = 0; i < workers; i++) {
        http_server_release_worker_shell(&old_ctxs[i].server_transit);
        ZVAL_UNDEF(&old_ctxs[i].server_transit);
    }

    /* Dispose the retired cohort's completion futures per rotation, so they
     * don't accumulate on the parent reactor across reloads. Only resolved ones:
     * worker_pool->reload() returns once every old worker has posted its exit
     * token, and it takes buffered tokens without a reactor tick, so a task's
     * completion can still be on its way here. Releasing that future would drop
     * the completion with it; its cohort waits on pool_retired instead. */
    const int retired = pool_cohort_release_resolved(old_ctxs, workers);

    if (retired == 0) {
        pefree(old_ctxs, 1);
    } else {
        pool_retired_cohort_t *const cohort = pemalloc(sizeof(*cohort), 1);

        cohort->next = server->pool_retired;
        cohort->ctxs = old_ctxs;
        cohort->count = workers;
        server->pool_retired = cohort;
    }

    server->pool_worker_ctx = fresh;

    /* Replacement threads are parked on the new task channel — hand each one
     * its start() task from the fresh shells. */
    int submitted = 0;

    for (int i = 0; i < workers; i++) {
        if (i > 0) {
            fiu_do_on("server/reload/submit_bailout", zend_bailout());
        }

        zend_async_event_t *worker_evt =
            server->worker_pool->submit_internal(server->worker_pool,
                                                 pool_worker_handler, &fresh[i]);

        if (UNEXPECTED(worker_evt == NULL)) {
            if (EG(exception)) {
                zend_clear_exception();
            }

            st->pending--;
            http_logf_info(&server->log_state, "reload.degraded worker=%d of %d",
                           i + 1, workers);
            continue;
        }

        zend_async_callbacks_push(worker_evt, &st->cb);
        fresh[i].done_event = worker_evt;
        submitted++;
    }

    http_logf_info(&server->log_state, "reload.done workers=%d/%d retired=%d duration_ms=%lu",
                   submitted, workers, retired, (unsigned long)(ZEND_ASYNC_NOW() - t0));
    server->reload_in_progress = false;
    pool_notify_quiesced(server, st);
    RETURN_BOOL(submitted == workers);
}
/* }}} */

/* ==========================================================================
 * Hot-reload triggers (issue #93) — pool-parent orchestrators.
 * ========================================================================== */

/* How often a trigger looks whether the rotation of another caller is over, in ms. */
#define HOT_RELOAD_BUSY_CHECK_MS 50

typedef struct {
    zend_object *server_obj;   /* addref'd parent HttpServer */
    uint32_t     run;          /* hot_reload_run it was armed in */
    zval         watcher;      /* owned Async\FileSystemWatcher */
} hot_reload_watch_ctx_t;

typedef struct {
    zend_object *server_obj;
    uint32_t     run;          /* hot_reload_run it was armed in */
} hot_reload_sighup_ctx_t;

/* Whether an orchestrator armed in `run` is to exit. A start() that follows a stop() at once lifts
 * hot_reload_stopping before a waiting orchestrator has seen it. */
static inline bool hot_reload_is_over(const http_server_object *server, uint32_t run)
{
    return server->hot_reload_stopping || server->hot_reload_run != run;
}

static void hot_reload_watch_ctx_dispose(zend_coroutine_t *co)
{
    hot_reload_watch_ctx_t *ctx = co->extended_data;

    if (ctx == NULL) {
        return;
    }

    co->extended_data = NULL;
    zval_ptr_dtor(&ctx->watcher);
    OBJ_RELEASE(ctx->server_obj);
    efree(ctx);
}

static void hot_reload_sighup_ctx_dispose(zend_coroutine_t *co)
{
    hot_reload_sighup_ctx_t *ctx = co->extended_data;

    if (ctx == NULL) {
        return;
    }

    co->extended_data = NULL;
    OBJ_RELEASE(ctx->server_obj);
    efree(ctx);
}

#ifndef PHP_WIN32
/* Case-insensitive extension allow-list check; NULL/empty list = every file. */
static bool hot_reload_ext_matches(const HashTable *exts, const char *name)
{
    if (exts == NULL || zend_hash_num_elements((HashTable *)exts) == 0) {
        return true;
    }

    const char *dot = strrchr(name, '.');

    if (dot == NULL || dot[1] == '\0') {
        return false;
    }

    const zval *entry;
    ZEND_HASH_FOREACH_VAL((HashTable *)exts, entry)
    {
        if (Z_TYPE_P(entry) != IS_STRING) {
            continue;
        }

        const char *e = Z_STRVAL_P(entry);

        if (e[0] == '.') {
            e++;
        }

        if (strcasecmp(dot + 1, e) == 0) {
            return true;
        }
    }
    ZEND_HASH_FOREACH_END();

    return false;
}

/* opcache_invalidate($file, true) for every matching file under `dir`.
 * `fname` is the pre-resolved "opcache_invalidate" callable zval. */
static void hot_reload_invalidate_tree(const char *dir, const HashTable *exts,
                                       zval *fname, const int depth)
{
    if (depth > 16) {
        return;
    }

    DIR *d = opendir(dir);

    if (d == NULL) {
        return;
    }

    const struct dirent *ent;

    while ((ent = readdir(d)) != NULL) {
        if (ent->d_name[0] == '.'
            && (ent->d_name[1] == '\0' || (ent->d_name[1] == '.' && ent->d_name[2] == '\0'))) {
            continue;
        }

        char full[MAXPATHLEN];

        if ((size_t)snprintf(full, sizeof(full), "%s/%s", dir, ent->d_name) >= sizeof(full)) {
            continue;
        }

        struct stat st;

        if (lstat(full, &st) != 0) {
            continue;
        }

        if (S_ISDIR(st.st_mode)) {
            hot_reload_invalidate_tree(full, exts, fname, depth + 1);
            continue;
        }

        if (!S_ISREG(st.st_mode) || !hot_reload_ext_matches(exts, ent->d_name)) {
            continue;
        }

        zval rv, params[2];
        ZVAL_UNDEF(&rv);
        ZVAL_STRING(&params[0], full);
        ZVAL_TRUE(&params[1]);
        call_user_function(NULL, NULL, fname, &rv, 2, params);
        zval_ptr_dtor(&params[0]);
        zval_ptr_dtor(&rv);

        if (EG(exception)) {
            zend_clear_exception();
        }
    }

    closedir(d);
}
#endif /* !PHP_WIN32 */

/* One trigger firing: invalidate the watched trees in opcache (so replacement
 * bootloaders recompile the changed files) and rotate via HttpServer::reload(). */
static void http_server_hot_reload_fire(zend_object *server_obj, uint32_t run, const char *trigger)
{
    http_server_object *server = http_server_from_obj(server_obj);

    /* A rotation of another caller may have read the code before this trigger, and reload()
     * refuses a second one meanwhile. */
    while (server->reload_in_progress && !hot_reload_is_over(server, run)) {
        zend_coroutine_t *const co = ZEND_ASYNC_CURRENT_COROUTINE;

        if (UNEXPECTED(zend_async_waker_new_with_timeout(co, HOT_RELOAD_BUSY_CHECK_MS, NULL) == NULL)) {
            return;
        }

        ZEND_ASYNC_SUSPEND();
        ZEND_ASYNC_WAKER_DESTROY(co);

        if (UNEXPECTED(EG(exception))) {
            return;
        }
    }

    if (hot_reload_is_over(server, run) || !server->in_pool_mode) {
        return;
    }

    http_logf_info(&server->log_state, "reload.trigger source=%s", trigger);

#ifndef PHP_WIN32
    http_server_config_t *cfg = http_server_get_config(server);

    if (cfg != NULL && Z_TYPE(cfg->hot_reload_paths) == IS_ARRAY) {
        zval fname;
        ZVAL_STRING(&fname, "opcache_invalidate");

        if (zend_is_callable(&fname, 0, NULL)) {
            const HashTable *exts = (Z_TYPE(cfg->hot_reload_extensions) == IS_ARRAY)
                                  ? Z_ARRVAL(cfg->hot_reload_extensions) : NULL;
            const zval *path;
            ZEND_HASH_FOREACH_VAL(Z_ARRVAL(cfg->hot_reload_paths), path)
            {
                hot_reload_invalidate_tree(Z_STRVAL_P(path), exts, &fname, 0);
            }
            ZEND_HASH_FOREACH_END();
        }

        zval_ptr_dtor(&fname);
    }
#endif

    zval rv;
    ZVAL_UNDEF(&rv);
    zend_call_method_with_0_params(server_obj, NULL, NULL, "reload", &rv);
    zval_ptr_dtor(&rv);

    if (EG(exception)) {
        zend_object *const ex = EG(exception);
        zval rv_message;
        const zval *const message =
            zend_read_property_ex(ex->ce, ex, ZSTR_KNOWN(ZEND_STR_MESSAGE), /*silent=*/1, &rv_message);

        http_logf_info(&server->log_state, "reload.trigger source=%s failed", trigger);
        fprintf(stderr, "[true-async-server] reload failed%s: %s: %s\n",
                server->reload_retired || server->stopping ? "" : ", the workers go on as they are",
                ZSTR_VAL(ex->ce->name), Z_TYPE_P(message) == IS_STRING ? Z_STRVAL_P(message) : "");
        fflush(stderr);
        zend_clear_exception();
    }
}

/* Coroutine: drive one watcher's iterator; every delivered (debounced) event
 * is one reload. Ends when the watcher is closed by teardown. */
static void http_server_hot_reload_watch_entry(void)
{
    zend_coroutine_t *co = ZEND_ASYNC_CURRENT_COROUTINE;
    hot_reload_watch_ctx_t *ctx = co->extended_data;
    http_server_object *server = http_server_from_obj(ctx->server_obj);
    zend_class_entry *const ce = Z_OBJCE(ctx->watcher);

    /* The C iterator, not getIterator() and its methods: a bailout through a
     * method call keeps the reference to $this the call holds, so the iterator
     * and the watcher with its loop handles would never be freed. */
    zend_object_iterator *const it =
        ce->get_iterator != NULL ? ce->get_iterator(ce, &ctx->watcher, 0) : NULL;

    if (it == NULL || EG(exception)) {
        zend_clear_exception();

        if (it != NULL) {
            zend_iterator_dtor(it);
        }

        return;
    }

    volatile bool bailout = false;
    http_bailout_state_t state;
    http_bailout_state_save(&state);
    zend_try {
        if (it->funcs->rewind != NULL) {
            it->funcs->rewind(it);
        }

        while (!EG(exception) && !hot_reload_is_over(server, ctx->run)
               && it->funcs->valid(it) == SUCCESS) {
            http_server_hot_reload_fire(ctx->server_obj, ctx->run, "watcher");

            if (hot_reload_is_over(server, ctx->run)) {
                break;
            }

            it->funcs->move_forward(it);
        }
    } zend_catch {
        http_bailout_state_restore(&state);
        ZEND_ASYNC_WAKER_DESTROY(co);
        bailout = true;
    } zend_end_try();

    if (EG(exception)) {
        zend_clear_exception();
    }

    zend_iterator_dtor(it);

    /* The watcher goes too: the coroutine, which owns it, is disposed only
     * after the scheduler has checked that the loop is stopped. close() may not
     * be callable; Async\FileSystemWatcher is final with no PHP destructor, so
     * its dtor handler closes the watch in C, as the object store would. Run
     * here, with the waker gone, the close wakes no coroutine. */
    if (bailout) {
        zend_object *const watcher = Z_OBJ(ctx->watcher);

        if (!(OBJ_FLAGS(watcher) & IS_OBJ_DESTRUCTOR_CALLED)) {
            GC_ADD_FLAGS(watcher, IS_OBJ_DESTRUCTOR_CALLED);
            watcher->handlers->dtor_obj(watcher);
        }

        zval_ptr_dtor(&ctx->watcher);
        ZVAL_UNDEF(&ctx->watcher);
        zend_bailout();
    }
}

#ifndef PHP_WIN32
typedef struct {
    zend_async_event_callback_t base;
    http_server_object         *server;
} hot_reload_sighup_cb_t;

static void hot_reload_sighup_cb(zend_async_event_t *event, zend_async_event_callback_t *callback,
                                 void *result, zend_object *exception)
{
    ((hot_reload_sighup_cb_t *) callback)->server->sighup_pending = true;
}

/* Coroutine: persistent SIGHUP handler — one signal event armed for the whole
 * pool run (no unarmed window). Each delivery is answered by a reload that began
 * after it; those that come during one reload share the next. */
static void http_server_hot_reload_sighup_entry(void)
{
    zend_coroutine_t *co = ZEND_ASYNC_CURRENT_COROUTINE;
    hot_reload_sighup_ctx_t *ctx = co->extended_data;
    http_server_object *server = http_server_from_obj(ctx->server_obj);

    zend_async_signal_event_t *sig = ZEND_ASYNC_NEW_SIGNAL_EVENT(SIGHUP);

    if (UNEXPECTED(sig == NULL)) {
        zend_clear_exception();
        return;
    }

    if (UNEXPECTED(!sig->base.start(&sig->base))) {
        zend_clear_exception();
        sig->base.dispose(&sig->base);
        return;
    }

    hot_reload_sighup_cb_t *const pending_cb = (hot_reload_sighup_cb_t *)
        ZEND_ASYNC_EVENT_CALLBACK_EX(hot_reload_sighup_cb, sizeof(hot_reload_sighup_cb_t));

    pending_cb->server = server;
    server->sighup_pending = false;

    if (UNEXPECTED(!sig->base.add_callback(&sig->base, &pending_cb->base))) {
        zend_clear_exception();
        ZEND_ASYNC_EVENT_CALLBACK_RELEASE(&pending_cb->base);
        sig->base.stop(&sig->base);
        sig->base.dispose(&sig->base);
        return;
    }

    server->sighup_event = sig;
    http_logf_info(&server->log_state, "reload.signal armed signal=SIGHUP");

    /* A started signal event keeps the loop alive: a bailout through the wait
     * must still stop it, or the scheduler finds the loop running at exit. */
    volatile bool bailout = false;
    http_bailout_state_t state;
    http_bailout_state_save(&state);
    zend_try {
        while (!hot_reload_is_over(server, ctx->run)) {
            if (server->sighup_pending) {
                server->sighup_pending = false;
                http_server_hot_reload_fire(ctx->server_obj, ctx->run, "sighup");
            } else {
                zend_async_resume_when(co, &sig->base, false, zend_async_waker_callback_resolve, NULL);
                ZEND_ASYNC_SUSPEND();
                ZEND_ASYNC_WAKER_DESTROY(co);
            }

            if (EG(exception)) {
                zend_clear_exception();
                break;
            }
        }
    } zend_catch {
        http_bailout_state_restore(&state);
        ZEND_ASYNC_WAKER_DESTROY(co);
        bailout = true;
    } zend_end_try();

    if (server->sighup_event == sig) {
        server->sighup_event = NULL;
    }

    sig->base.stop(&sig->base);
    sig->base.dispose(&sig->base);

    if (bailout) {
        zend_bailout();
    }
}
#endif /* !PHP_WIN32 */

/* Arm the configured triggers on the pool parent (called from start_pool just
 * before it suspends). Failures degrade to "trigger off" with a log line. */
static void http_server_hot_reload_up(http_server_object *server, zval *this_zv,
                                      http_server_config_t *cfg)
{
    server->hot_reload_stopping = false;
    server->hot_reload_run++;

    if (Z_TYPE(cfg->hot_reload_paths) == IS_ARRAY) {
        zend_string *cls = zend_string_init("Async\\FileSystemWatcher",
                                            sizeof("Async\\FileSystemWatcher") - 1, 0);
        zend_class_entry *ce = zend_lookup_class(cls);
        zend_string_release(cls);

        if (UNEXPECTED(ce == NULL)) {
            zend_clear_exception();
            http_logf_info(&server->log_state,
                           "reload.watch unavailable (Async\\FileSystemWatcher missing)");
            return;
        }

        array_init(&server->hot_reload_watchers);

        const zval *path;
        ZEND_HASH_FOREACH_VAL(Z_ARRVAL(cfg->hot_reload_paths), path)
        {
            zval watcher;

            if (object_init_ex(&watcher, ce) != SUCCESS) {
                zend_clear_exception();
                continue;
            }

            zval args[6], rv;
            ZVAL_COPY(&args[0], path);
            ZVAL_TRUE(&args[1]);                                /* recursive */
            ZVAL_TRUE(&args[2]);                                /* coalesce  */
            ZVAL_LONG(&args[3], cfg->hot_reload_debounce_ms);
            ZVAL_LONG(&args[4], cfg->hot_reload_max_hold_ms);

            if (Z_TYPE(cfg->hot_reload_extensions) == IS_ARRAY) {
                ZVAL_COPY(&args[5], &cfg->hot_reload_extensions);
            } else {
                array_init(&args[5]);
            }

            ZVAL_UNDEF(&rv);
            zend_call_known_function(ce->constructor, Z_OBJ(watcher), ce, &rv,
                                     6, args, NULL);
            zval_ptr_dtor(&rv);
            zval_ptr_dtor(&args[0]);
            zval_ptr_dtor(&args[5]);

            if (EG(exception)) {
                http_logf_info(&server->log_state, "reload.watch failed path=%s",
                               Z_STRVAL_P(path));
                zend_clear_exception();
                zval_ptr_dtor(&watcher);
                continue;
            }

            hot_reload_watch_ctx_t *wctx = emalloc(sizeof(*wctx));
            wctx->server_obj = Z_OBJ_P(this_zv);
            wctx->run = server->hot_reload_run;
            GC_ADDREF(wctx->server_obj);
            ZVAL_COPY(&wctx->watcher, &watcher);

            zend_coroutine_t *co = ZEND_ASYNC_NEW_COROUTINE(ZEND_ASYNC_MAIN_SCOPE);

            if (UNEXPECTED(co == NULL)) {
                zend_clear_exception();
                zval_ptr_dtor(&wctx->watcher);
                OBJ_RELEASE(wctx->server_obj);
                efree(wctx);
                zval_ptr_dtor(&watcher);
                continue;
            }

            co->internal_entry   = http_server_hot_reload_watch_entry;
            co->extended_data    = wctx;
            co->extended_dispose = hot_reload_watch_ctx_dispose;
            ZEND_ASYNC_ENQUEUE_COROUTINE(co);

            add_next_index_zval(&server->hot_reload_watchers, &watcher);
            http_logf_info(&server->log_state,
                           "reload.watch armed path=%s debounce_ms=%u max_hold_ms=%u",
                           Z_STRVAL_P(path), cfg->hot_reload_debounce_ms,
                           cfg->hot_reload_max_hold_ms);
        }
        ZEND_HASH_FOREACH_END();
    }

#ifndef PHP_WIN32
    if (cfg->reload_on_sighup) {
        hot_reload_sighup_ctx_t *sctx = emalloc(sizeof(*sctx));
        sctx->server_obj = Z_OBJ_P(this_zv);
        sctx->run = server->hot_reload_run;
        GC_ADDREF(sctx->server_obj);

        zend_coroutine_t *co = ZEND_ASYNC_NEW_COROUTINE(ZEND_ASYNC_MAIN_SCOPE);

        if (UNEXPECTED(co == NULL)) {
            zend_clear_exception();
            OBJ_RELEASE(sctx->server_obj);
            efree(sctx);
            return;
        }

        co->internal_entry   = http_server_hot_reload_sighup_entry;
        co->extended_data    = sctx;
        co->extended_dispose = hot_reload_sighup_ctx_dispose;
        ZEND_ASYNC_ENQUEUE_COROUTINE(co);
    }
#endif
}

/* Retire the triggers: closing a watcher ends its iterator (the orchestrator
 * sees valid()=false); notifying the signal event wakes its waiter, which
 * observes hot_reload_stopping and disposes the event itself. */
static void http_server_hot_reload_down(http_server_object *server)
{
    server->hot_reload_stopping = true;

    /* Under exhausted memory close() cannot run: the watch coroutine closes
     * its watcher in C as the bailout unwinds it, and the array is dropped. */
    if (Z_TYPE(server->hot_reload_watchers) == IS_ARRAY && http_server_engine_takes_calls()) {
        const zval *w;
        ZEND_HASH_FOREACH_VAL(Z_ARRVAL(server->hot_reload_watchers), w)
        {
            zval rv;
            ZVAL_UNDEF(&rv);
            zend_call_method_with_0_params(Z_OBJ_P(w), NULL, NULL, "close", &rv);
            zval_ptr_dtor(&rv);

            if (EG(exception)) {
                zend_clear_exception();
            }
        }
        ZEND_HASH_FOREACH_END();
    }

    if (Z_TYPE(server->hot_reload_watchers) == IS_ARRAY) {
        zval_ptr_dtor(&server->hot_reload_watchers);
        ZVAL_UNDEF(&server->hot_reload_watchers);
    }

    if (server->sighup_event != NULL) {
        ZEND_ASYNC_CALLBACKS_NOTIFY((zend_async_event_t *) server->sighup_event, NULL, NULL);
    }
}

/* {{{ proto HttpServer::isRunning(): bool */
ZEND_METHOD(TrueAsync_HttpServer, isRunning)
{
    ZEND_PARSE_PARAMETERS_NONE();

    http_server_object *server = Z_HTTP_SERVER_P(ZEND_THIS);
    RETURN_BOOL(server->running);
}
/* }}} */

/* {{{ proto HttpServer::isHttp2(): bool — compile-time --enable-http2 probe */
ZEND_METHOD(TrueAsync_HttpServer, isHttp2)
{
    ZEND_PARSE_PARAMETERS_NONE();
#ifdef HAVE_HTTP2
    RETURN_TRUE;
#else
    RETURN_FALSE;
#endif
}
/* }}} */

/* {{{ proto HttpServer::isHttp3(): bool — compile-time --enable-http3 probe */
ZEND_METHOD(TrueAsync_HttpServer, isHttp3)
{
    ZEND_PARSE_PARAMETERS_NONE();
#ifdef HAVE_HTTP_SERVER_HTTP3
    RETURN_TRUE;
#else
    RETURN_FALSE;
#endif
}
/* }}} */

/* {{{ proto HttpServer::getTelemetry(): array */
ZEND_METHOD(TrueAsync_HttpServer, getTelemetry)
{
    ZEND_PARSE_PARAMETERS_NONE();

    http_server_object *server = Z_HTTP_SERVER_P(ZEND_THIS);

    array_init(return_value);
    add_assoc_long(return_value, "total_requests", (zend_long)server->counters_live->total_requests);
    add_assoc_long(return_value, "active_connections",
                   (zend_long)server->counters_live->active_connections);
    add_assoc_long(return_value, "active_requests", (zend_long)server->counters_live->active_requests);
    add_assoc_long(return_value, "max_inflight_requests", (zend_long)server->max_inflight_requests);
    add_assoc_long(return_value, "requests_shed_total", (zend_long)server->counters_live->requests_shed_total);
    add_assoc_long(return_value, "requests_rate_limited_total",
                   (zend_long)server->counters_live->requests_rate_limited_total);
    add_assoc_long(return_value, "requests_rate_limit_evictions_total",
                   (zend_long)server->counters_live->requests_rate_limit_evictions_total);

    /* Backpressure telemetry. All durations exposed in milliseconds
     * (float) so PHP callers can graph without extra conversion. */
    const double ns_to_ms = 1.0 / 1000000.0;
    add_assoc_bool (return_value, "listeners_paused",     server->listeners_paused);
    add_assoc_long (return_value, "pause_high",           (zend_long)server->pause_high);
    add_assoc_long (return_value, "pause_low",            (zend_long)server->pause_low);
    add_assoc_long (return_value, "pause_count_total",    (zend_long)server->counters_live->pause_count_total);
    add_assoc_long (return_value, "codel_trips_total",    (zend_long)server->counters_live->codel_trips_total);
    add_assoc_double(return_value, "paused_total_ms",
                     (double)server->counters_live->paused_total_ns * ns_to_ms);
    add_assoc_long (return_value, "accepts_refused_at_cap_total",
                    (zend_long)server->counters_live->accepts_refused_at_cap_total);
    add_assoc_long (return_value, "accept_errors_total", (zend_long)server->counters_live->accept_errors_total);
    /* This worker's slot — getStats() is what sums them across the pool. */
    const http_server_counters_t *const tc = server->counters_live;

    add_assoc_long (return_value, "sojourn_samples",      (zend_long)tc->sojourn_samples);
    add_assoc_double(return_value, "sojourn_avg_ms",
                     tc->sojourn_samples
                       ? (double)tc->sojourn_sum_ns / (double)tc->sojourn_samples * ns_to_ms
                       : 0.0);
    add_assoc_double(return_value, "sojourn_max_ms",
                     (double)tc->sojourn_max_ns * ns_to_ms);
    add_assoc_double(return_value, "service_avg_ms",
                     tc->sojourn_samples
                       ? (double)tc->service_sum_ns / (double)tc->sojourn_samples * ns_to_ms
                       : 0.0);

    /* TLS telemetry. Zero-valued on builds without OpenSSL (fields are
     * always present for a stable ABI to PHP callers / dashboards). */
    add_assoc_long  (return_value, "tls_handshakes_total",           (zend_long)server->counters_live->tls_handshakes_total);
    add_assoc_long  (return_value, "tls_handshake_failures_total",   (zend_long)server->counters_live->tls_handshake_failures_total);
    add_assoc_double(return_value, "tls_handshake_avg_ms",
                     server->counters_live->tls_handshake_ns_count
                       ? (double)server->counters_live->tls_handshake_ns_sum / (double)server->counters_live->tls_handshake_ns_count * ns_to_ms
                       : 0.0);
    add_assoc_long  (return_value, "tls_resumed_total",              (zend_long)server->counters_live->tls_resumed_total);
    add_assoc_long  (return_value, "tls_bytes_plaintext_in_total",   (zend_long)server->counters_live->tls_bytes_plaintext_in_total);
    add_assoc_long  (return_value, "tls_bytes_plaintext_out_total",  (zend_long)server->counters_live->tls_bytes_plaintext_out_total);
    add_assoc_long  (return_value, "tls_bytes_ciphertext_in_total",  (zend_long)server->counters_live->tls_bytes_ciphertext_in_total);
    add_assoc_long  (return_value, "tls_bytes_ciphertext_out_total", (zend_long)server->counters_live->tls_bytes_ciphertext_out_total);
    add_assoc_long  (return_value, "tls_ktls_tx_total",              (zend_long)server->counters_live->tls_ktls_tx_total);
    add_assoc_long  (return_value, "tls_ktls_rx_total",              (zend_long)server->counters_live->tls_ktls_rx_total);

    /* Parser-error counters. Always present
     * even if zero so dashboards have a stable schema. */
    add_assoc_long  (return_value, "parse_errors_4xx_total", (zend_long)server->counters_live->parse_errors_4xx_total);
    add_assoc_long  (return_value, "parse_errors_400_total", (zend_long)server->counters_live->parse_errors_400_total);
    add_assoc_long  (return_value, "parse_errors_413_total", (zend_long)server->counters_live->parse_errors_413_total);
    add_assoc_long  (return_value, "parse_errors_414_total", (zend_long)server->counters_live->parse_errors_414_total);
    add_assoc_long  (return_value, "parse_errors_431_total", (zend_long)server->counters_live->parse_errors_431_total);
    add_assoc_long  (return_value, "parse_errors_503_total", (zend_long)server->counters_live->parse_errors_503_total);

    /* Connection-drain telemetry. */
    add_assoc_long(return_value, "drain_epoch_current",
                   (zend_long)server->view.drain_epoch_current);
    add_assoc_long(return_value, "drain_events_reactive_total",
                   (zend_long)server->counters_live->drain_events_reactive_total);
    add_assoc_long(return_value, "drain_events_cooldown_blocked_total",
                   (zend_long)server->counters_live->drain_events_cooldown_blocked_total);
    add_assoc_long(return_value, "connections_drained_reactive_total",
                   (zend_long)server->counters_live->connections_drained_reactive_total);
    add_assoc_long(return_value, "connections_drained_proactive_total",
                   (zend_long)server->counters_live->connections_drained_proactive_total);
    add_assoc_long(return_value, "h2_goaway_sent_total",
                   (zend_long)server->counters_live->h2_goaway_sent_total);
    add_assoc_long(return_value, "h3_goaway_sent_total",
                   (zend_long)server->counters_live->h3_goaway_sent_total);
    add_assoc_long(return_value, "h1_connection_close_sent_total",
                   (zend_long)server->counters_live->h1_connection_close_sent_total);
    add_assoc_long(return_value, "connections_force_closed_total",
                   (zend_long)server->counters_live->connections_force_closed_total);

    /* Streaming-response telemetry. */
    add_assoc_long(return_value, "streaming_responses_total",
                   (zend_long)server->counters_live->streaming_responses_total);
    add_assoc_long(return_value, "stream_send_calls_total",
                   (zend_long)server->counters_live->stream_send_calls_total);
    add_assoc_long(return_value, "stream_send_backpressure_events_total",
                   (zend_long)server->counters_live->stream_send_backpressure_events_total);
    add_assoc_long(return_value, "stream_bytes_sent_total",
                   (zend_long)server->counters_live->stream_bytes_sent_total);

    /* StaticHandler hard-zero hit counter (issue #13). */
    add_assoc_long(return_value, "static_zero_coroutine_total",
                   (zend_long)server->counters_live->static_zero_coroutine_total);
    add_assoc_long(return_value, "static_cache_hits_total",
                   (zend_long)server->counters_live->static_cache_hits_total);
    add_assoc_long(return_value, "static_cache_misses_total",
                   (zend_long)server->counters_live->static_cache_misses_total);

    /* HTTP/2 stream-level telemetry. */
    add_assoc_long(return_value, "h2_streams_active",
                   (zend_long)server->counters_live->h2_streams_active);
    add_assoc_long(return_value, "h2_streams_opened_total",
                   (zend_long)server->counters_live->h2_streams_opened_total);
    add_assoc_long(return_value, "h2_streams_reset_by_peer_total",
                   (zend_long)server->counters_live->h2_streams_reset_by_peer_total);
    add_assoc_long(return_value, "h2_streams_refused_total",
                   (zend_long)server->counters_live->h2_streams_refused_total);
    add_assoc_long(return_value, "h2_goaway_recv_total",
                   (zend_long)server->counters_live->h2_goaway_recv_total);
    add_assoc_long(return_value, "h2_data_recv_bytes_total",
                   (zend_long)server->counters_live->h2_data_recv_bytes_total);
    add_assoc_long(return_value, "h2_data_sent_bytes_total",
                   (zend_long)server->counters_live->h2_data_sent_bytes_total);
    add_assoc_long(return_value, "h2_ping_rtt_ns",
                   (zend_long)server->counters_live->h2_ping_rtt_ns);

    /* Per rule, this instance: name => [limited, evictions]. */
    http_rate_limits_telemetry(server->rate_limits, return_value);
}
/* }}} */

/* {{{ proto HttpServer::resetTelemetry(): bool */
ZEND_METHOD(TrueAsync_HttpServer, resetTelemetry)
{
    ZEND_PARSE_PARAMETERS_NONE();

    http_server_object *server = Z_HTTP_SERVER_P(ZEND_THIS);

    server->counters_live->total_requests = 0;
    server->counters_live->static_zero_coroutine_total = 0;
    server->counters_live->static_cache_hits_total     = 0;
    server->counters_live->static_cache_misses_total   = 0;
    server->counters_live->sojourn_sum_ns  = 0;
    server->counters_live->service_sum_ns  = 0;
    server->counters_live->sojourn_max_ns  = 0;
    server->counters_live->sojourn_samples = 0;
    server->counters_live->pause_count_total    = 0;
    server->counters_live->codel_trips_total    = 0;
    server->counters_live->paused_total_ns      = 0;
    server->counters_live->accepts_refused_at_cap_total = 0;
    server->counters_live->accept_errors_total          = 0;
    server->counters_live->tls_handshakes_total           = 0;
    server->counters_live->tls_handshake_failures_total   = 0;
    server->counters_live->tls_handshake_ns_sum           = 0;
    server->counters_live->tls_handshake_ns_count         = 0;
    server->counters_live->tls_resumed_total              = 0;
    server->counters_live->tls_bytes_plaintext_in_total   = 0;
    server->counters_live->tls_bytes_plaintext_out_total  = 0;
    server->counters_live->tls_bytes_ciphertext_in_total  = 0;
    server->counters_live->tls_bytes_ciphertext_out_total = 0;
    server->counters_live->tls_ktls_tx_total              = 0;
    server->counters_live->tls_ktls_rx_total              = 0;
    server->counters_live->parse_errors_4xx_total         = 0;
    server->counters_live->parse_errors_400_total         = 0;
    server->counters_live->parse_errors_413_total         = 0;
    server->counters_live->parse_errors_414_total         = 0;
    server->counters_live->parse_errors_431_total         = 0;
    server->counters_live->parse_errors_503_total         = 0;
    server->counters_live->requests_shed_total            = 0;
    server->counters_live->requests_rate_limited_total         = 0;
    server->counters_live->requests_rate_limit_evictions_total = 0;
    http_rate_limits_telemetry_reset(server->rate_limits);
    server->counters_live->h2_streams_refused_total       = 0;

    /* Drain counters. drain_epoch_current / drain_last_fired_ns are
     * runtime state, NOT cleared (same rationale as paused_since_ns). */
    server->counters_live->connections_drained_reactive_total   = 0;
    server->counters_live->connections_drained_proactive_total  = 0;
    server->counters_live->h2_goaway_sent_total                 = 0;
    server->counters_live->h3_goaway_sent_total                 = 0;
    server->counters_live->h1_connection_close_sent_total       = 0;
    server->counters_live->connections_force_closed_total       = 0;
    server->counters_live->drain_events_reactive_total          = 0;
    server->counters_live->drain_events_cooldown_blocked_total  = 0;
    /* Blanket-reset the counters, but carry the live occupancy gauges across:
     * active_requests, conns_active_* and h2_streams_active are current state,
     * and zeroing them mid-flight would make the next close decrement underflow
     * a uint64. */
    const uint64_t live_active_requests  = server->counters_live->active_requests;
    const uint64_t live_conns_h1         = server->counters_live->conns_active_h1;
    const uint64_t live_conns_h2         = server->counters_live->conns_active_h2;
    const uint64_t live_conns_h3         = server->counters_live->conns_active_h3;
    const uint64_t live_h2_streams       = server->counters_live->h2_streams_active;

    memset(server->counters_live, 0, sizeof(*server->counters_live));

    server->counters_live->active_requests  = live_active_requests;
    server->counters_live->conns_active_h1  = live_conns_h1;
    server->counters_live->conns_active_h2  = live_conns_h2;
    server->counters_live->conns_active_h3  = live_conns_h3;
    server->counters_live->h2_streams_active = live_h2_streams;
    /* Don't reset paused_since_ns or CoDel runtime state — those track
     * live pause and would confuse the control loop if cleared mid-flight. */

    RETURN_TRUE;
}
/* }}} */

/* Emit one counters slice as assoc entries (issue #5, A4). Shared by every
 * worker entry and the summed totals block. */
/* The counter field table, materialised. Name, byte offset and how the value
 * combines across workers — see HTTP_SERVER_COUNTER_TABLE in php_http_server.h. */
static void stats_counters_to_zval(zval *arr, const http_server_counters_t *c)
{
    for (size_t i = 0, n = http_stats_field_count(); i < n; i++) {
        add_assoc_long(arr, http_stats_field_name(i),
                       (zend_long)http_stats_field_get(c, i));
    }
}

/* {{{ proto HttpServer::getStats(): array
 *
 * Cross-worker statistics aggregate (issue #5). Opt-in: throws when
 * setStatsEnabled(true) was not set. Returns
 *   { enabled: true, workers: { <id>: {..counters..}, ... }, totals: {..} }
 * In pool mode it walks the shared slab, reading each worker's slot lock-free
 * (no CAS); a slot mid-retire is skipped, so the aggregate can be stale by one
 * worker — acceptable for statistics. A single-worker server reports its own
 * counters as the sole worker. */
static void stats_worker_slot_to_zval(const int worker_id,
                                      const http_server_counters_t *counters,
                                      void *ctx)
{
    zval w;
    array_init(&w);
    stats_counters_to_zval(&w, counters);
    add_index_zval((zval *)ctx, (zend_long)worker_id, &w);
}

ZEND_METHOD(TrueAsync_HttpServer, getStats)
{
    ZEND_PARSE_PARAMETERS_NONE();

    http_server_object *const server = Z_HTTP_SERVER_P(ZEND_THIS);
    const http_server_config_t *const cfg = http_server_get_config(server);

    if (cfg == NULL || !cfg->stats_enabled) {
        zend_throw_exception(http_server_runtime_exception_ce,
            "Statistics are not enabled — call HttpServerConfig::setStatsEnabled(true)", 0);
        RETURN_THROWS();
    }

    http_server_counters_t totals;
    memset(&totals, 0, sizeof(totals));

    zval workers;
    array_init(&workers);

    if (g_stats_registry != NULL) {
        /* 'workers' lists the live slots; 'totals' also inherits the monotonic
         * counts of workers that have already exited, so a pool reload does not
         * make a total run backwards. */
        http_stats_registry_totals_ex(g_stats_registry, &totals,
                                      stats_worker_slot_to_zval, &workers);
    } else {
        /* Single-worker / non-pool: the server's own counters are the one slot. */
        zval w;
        array_init(&w);
        stats_counters_to_zval(&w, server->counters_live);
        add_index_zval(&workers, 0, &w);
        http_stats_counters_add(&totals, server->counters_live);
    }

    /* Reactor-owned counters. A request the transport thread serves end to end
     * (static hard-zero, the reactor half of a marshalled sendFile) never
     * touches a worker slot, so without this it would be missing from totals.
     * Listed separately because a reactor is not a worker, and folded in so
     * `totals` stays the sum of everything reported here. */
    zval reactors;
    array_init(&reactors);

#ifdef HAVE_HTTP_SERVER_HTTP3
    /* One reactor can own several listeners (one per UDP endpoint) and their
     * counters belong to the same thread, so sum per reactor id before
     * emitting. reactor_h3_listeners is MAX_LISTENERS-bounded, so a reactor id
     * indexes this scratch array directly. */
    http_server_counters_t per_reactor[MAX_LISTENERS];
    bool                   reactor_seen[MAX_LISTENERS] = { false };

    for (size_t i = 0; i < server->reactor_h3_listener_count; i++) {
        http3_listener_t *const l = server->reactor_h3_listeners[i].listener;
        const int rid = server->reactor_h3_listeners[i].reactor_id;

        if (l == NULL || rid < 0 || rid >= MAX_LISTENERS) {
            continue;
        }

        const http_server_counters_t *const c = http3_listener_local_counters(l);

        if (!reactor_seen[rid]) {
            memset(&per_reactor[rid], 0, sizeof(per_reactor[rid]));
            reactor_seen[rid] = true;
        }

        http_stats_counters_add(&per_reactor[rid], c);
        http_stats_counters_add(&totals, c);
    }

    for (int rid = 0; rid < MAX_LISTENERS; rid++) {
        if (!reactor_seen[rid]) {
            continue;
        }

        zval r;
        array_init(&r);
        stats_counters_to_zval(&r, &per_reactor[rid]);
        add_index_zval(&reactors, (zend_long)rid, &r);
    }
#endif

    array_init(return_value);
    add_assoc_bool(return_value, "enabled", true);
    add_assoc_zval(return_value, "workers", &workers);
    add_assoc_zval(return_value, "reactors", &reactors);

    zval totals_zv;
    array_init(&totals_zv);
    stats_counters_to_zval(&totals_zv, &totals);
    add_assoc_zval(return_value, "totals", &totals_zv);
}
/* }}} */

/* {{{ proto HttpServer::getConfig(): HttpServerConfig */
ZEND_METHOD(TrueAsync_HttpServer, getConfig)
{
    ZEND_PARSE_PARAMETERS_NONE();

    http_server_object *server = Z_HTTP_SERVER_P(ZEND_THIS);

    if (http_server_refuse_torn_down(server)) {
        return;
    }

    RETURN_ZVAL(&server->config, 1, 0);
}
/* }}} */

/* {{{ proto HttpServer::getBoundListeners(): array
 *
 * The addresses the server holds, one entry per configured listener and in
 * configuration order. A TCP entry carries what the socket is bound to, which
 * is the only place the answer exists when the listener asked for port 0. */
ZEND_METHOD(TrueAsync_HttpServer, getBoundListeners)
{
    ZEND_PARSE_PARAMETERS_NONE();

    const http_server_object *const server = Z_HTTP_SERVER_P(ZEND_THIS);

    array_init(return_value);

    if (!server->running) {
        return;
    }

    const http_server_config_t *const cfg = http_server_get_config((http_server_object *)server);

    if (UNEXPECTED(cfg == NULL)) {
        return;
    }

    /* server->listeners holds the TCP and AF_UNIX listen events in config
     * order; the HTTP/3 ones live in http3_listeners and are skipped here. */
    size_t socket_index = 0;

    for (size_t i = 0; i < cfg->listener_count; i++) {
        const http_listener_config_t *const lc = &cfg->listeners[i];
        zval entry;

        array_init(&entry);

        if (lc->type == LISTENER_TYPE_UNIX) {
            add_assoc_string(&entry, "type", "unix");
            add_assoc_str(&entry, "path", zend_string_copy(lc->host));
            socket_index++;
        } else if (lc->type == LISTENER_TYPE_UDP_H3) {
            /* A UDP bind reports no local address through the async API, so an
             * HTTP/3 listener answers with the port it was given —
             * addHttp3Listener refuses 0 for that reason. */
            add_assoc_string(&entry, "type", "udp_h3");
            add_assoc_str(&entry, "host", zend_string_copy(lc->host));
            add_assoc_long(&entry, "port", lc->port);
            add_assoc_bool(&entry, "tls", lc->tls);
        } else {
            char host[64];
            int port = lc->port;
            bool from_socket = false;

            if (socket_index < server->listener_count) {
                zend_async_listen_event_t *const listen_event =
                    server->listeners[socket_index].listen_event;

                if (listen_event != NULL && listen_event->get_local_address != NULL
                    && listen_event->get_local_address(listen_event, host, sizeof(host), &port)
                       == SUCCESS) {
                    from_socket = true;
                }
            }

            if (!from_socket) {
                /* A pool parent holds no listen event of its own: its threads
                 * do, and what they adopted was bound through the shared set. */
                const int shared_port = http_listen_set_bound_port(server->listen_set, i);

                if (shared_port != 0) {
                    port = shared_port;
                }
            }

            add_assoc_string(&entry, "type", "tcp");
            add_assoc_str(&entry, "host",
                          from_socket ? zend_string_init(host, strlen(host), 0)
                                      : zend_string_copy(lc->host));
            add_assoc_long(&entry, "port", port);
            add_assoc_bool(&entry, "tls", lc->tls);
            socket_index++;
        }

        add_next_index_zval(return_value, &entry);
    }
}
/* }}} */

#ifdef HAVE_HTTP_SERVER_HTTP3
/* Append one listener's stats snapshot to the result array. Factored out so
 * both the single-thread listeners (server->http3_listeners) and the reactor-
 * owned listeners (server->reactor_h3_listeners) report identically.
 * The reactor-owned read is cross-thread (the reactor writes these counters on
 * its own thread); they are advisory uint64s, so a torn read is benign. */
static void http3_emit_listener_stats(zval *return_value, http3_listener_t *listener)
{
    const http3_listener_stats_t *const s = http3_listener_stats_ptr(listener);

    if (s == NULL) {
        return;
    }

    zval entry;
    array_init(&entry);
    add_assoc_string(&entry, "host", (char *)http3_listener_host(listener));
    add_assoc_long  (&entry, "port", http3_listener_port(listener));
    add_assoc_long  (&entry, "datagrams_received", (zend_long)http_relaxed_load_u64(&s->datagrams_received));
    add_assoc_long  (&entry, "bytes_received",     (zend_long)http_relaxed_load_u64(&s->bytes_received));
    add_assoc_long  (&entry, "datagrams_errored",  (zend_long)http_relaxed_load_u64(&s->datagrams_errored));
    add_assoc_long  (&entry, "poll_rearms",        (zend_long)http_relaxed_load_u64(&s->poll_rearms));
    add_assoc_long  (&entry, "last_datagram_size", (zend_long)s->last_datagram_size);
    add_assoc_string(&entry, "last_peer",          (char *)s->last_peer);

    /* Every QUIC counter, straight off the field table — no hand-kept list to
     * fall out of step with the struct, and each field is loaded on its own so
     * the reactor cannot hand back a mix of two moments. */
    for (size_t i = 0, n = http3_stat_count(); i < n; i++) {
        add_assoc_long(&entry, http3_stat_name(i),
                       (zend_long)http3_stat_get(&s->packet, i));
    }

    zval hist;
    array_init(&hist);
    for (size_t b = 0; b < HTTP3_LAT_BUCKETS; b++) {
        add_next_index_long(&hist, (zend_long)http3_stat_bucket(&s->packet, b));
    }
    add_assoc_zval(&entry, "reactor_lat_bucket", &hist);

    add_next_index_zval(return_value, &entry);
}
#endif

/* {{{ proto HttpServer::getHttp3Stats(): array
 *
 * Per-listener observability for the HTTP/3 path. In single-thread / worker
 * mode the listeners live on this server; in the reactor-pool split the
 * transport reactors own them (server->reactor_h3_listeners) — report both so
 * a pooled server is observable too. Counters let tests confirm the UDP pipe
 * is live end-to-end. */
ZEND_METHOD(TrueAsync_HttpServer, getHttp3Stats)
{
    ZEND_PARSE_PARAMETERS_NONE();

    array_init(return_value);

#ifdef HAVE_HTTP_SERVER_HTTP3
    http_server_object *server = Z_HTTP_SERVER_P(ZEND_THIS);

    for (size_t i = 0; i < server->http3_listener_count; i++) {
        if (server->http3_listeners[i] != NULL) {
            http3_emit_listener_stats(return_value, server->http3_listeners[i]);
        }
    }

    /* Reactor-pool split: the transport reactors own the H3 listeners. */
    for (size_t i = 0; i < server->reactor_h3_listener_count; i++) {
        if (server->reactor_h3_listeners[i].listener != NULL) {
            http3_emit_listener_stats(return_value, server->reactor_h3_listeners[i].listener);
        }
    }
#endif
}
/* }}} */

/* {{{ HttpServer::getRuntimeStats — snapshot of internal allocators. */
ZEND_METHOD(TrueAsync_HttpServer, getRuntimeStats)
{
    ZEND_PARSE_PARAMETERS_NONE();

    http_server_object *server = Z_HTTP_SERVER_P(ZEND_THIS);

    array_init(return_value);

    conn_arena_stats_t cstat;
    conn_arena_get_stats(&server->conn_arena, &cstat);

    add_assoc_long(return_value, "conn_arena_live",   (zend_long)cstat.live);
    add_assoc_long(return_value, "conn_arena_slots",  (zend_long)cstat.slots);
    add_assoc_long(return_value, "conn_arena_chunks", (zend_long)cstat.chunks);
    add_assoc_long(return_value, "conn_arena_bytes",
                   (zend_long)(cstat.chunks * CONN_ARENA_CHUNK_SLOTS * cstat.slot_bytes));

    body_pool_class_stats_t pstats[BODY_POOL_NUM_CLASSES];
    body_pool_get_stats(pstats);

    zval body_pool_zv;
    array_init(&body_pool_zv);
    size_t total_pool_bytes = 0;

    for (int i = 0; i < BODY_POOL_NUM_CLASSES; i++) {
        zval entry;
        array_init(&entry);
        add_assoc_long(&entry, "slot_bytes", (zend_long)pstats[i].slot_bytes);
        add_assoc_long(&entry, "count",      (zend_long)pstats[i].count);
        add_assoc_long(&entry, "bytes",      (zend_long)pstats[i].bytes);
        add_next_index_zval(&body_pool_zv, &entry);
        total_pool_bytes += pstats[i].bytes;
    }

    add_assoc_zval(return_value, "body_pool", &body_pool_zv);
    add_assoc_long(return_value, "body_pool_total_bytes",
                   (zend_long)total_pool_bytes);

    /* The room counters are the core's, so they are reported by every build.
     * The ws_* key names are a contract php-claw and the tests read. */
    room_hub_stats_t ws;
    room_hub_get_stats(server->topic_hub, &ws);

    add_assoc_long(return_value, "ws_topic_posted",  (zend_long)ws.posted);
    add_assoc_long(return_value, "ws_topic_skipped", (zend_long)ws.skipped);
    add_assoc_long(return_value, "ws_topic_dropped", (zend_long)ws.dropped);

    add_assoc_long(return_value, "ws_retry_queued",    (zend_long)ws.retry_queued);
    add_assoc_long(return_value, "ws_retry_delivered", (zend_long)ws.retry_delivered);
    add_assoc_long(return_value, "ws_retry_expired",   (zend_long)ws.retry_expired);
    add_assoc_long(return_value, "ws_retry_rejected",  (zend_long)ws.retry_rejected);
    add_assoc_long(return_value, "ws_retry_gone",      (zend_long)ws.retry_gone);
    add_assoc_long(return_value, "ws_retry_shutdown",  (zend_long)ws.retry_shutdown);
    add_assoc_long(return_value, "ws_bodies",          (zend_long)ws.bodies);
    add_assoc_long(return_value, "ws_bodies_freed",    (zend_long)ws.bodies_freed);
    add_assoc_long(return_value, "ws_sub_overflow",    (zend_long)ws.sub_overflow);
}
/* }}} */

/* Object handlers */

static zend_object *http_server_create(zend_class_entry *ce)
{
    /* PHP wrapper — holds zend_object handle + ref to C-state.
     * std must remain the LAST field of http_server_php so Zend can
     * lay properties out after it (zend_object_alloc semantics). */
    struct http_server_php *php =
        zend_object_alloc(sizeof(struct http_server_php), ce);

    /* C-state — pemalloc'd because it can outlive the PHP wrapper:
     * a live conn that fires a late libuv callback after wrapper
     * free still needs valid memory (its own ref keeps the C-state
     * alive). Last release in http_server_release frees it. */
    http_server_object *server = pecalloc(1, sizeof(*server), /*persistent*/ 0);
    server->refcount = 1;   /* held by the wrapper */

    ZVAL_UNDEF(&server->config);
    http_protocol_handlers_init(&server->protocol_handlers);
    http_log_state_init(&server->log_state);
    conn_arena_init(&server->conn_arena);

    /* Counters live in the embedded slice until a pool worker claims a slab
     * slot (A2); stats_slot < 0 means "no slot owned". Same for the control
     * channel's wakeup slot (#117) — 0 is a valid slot, so zero won't do. */
    server->counters_live = &server->counters;
    server->stats_slot    = -1;
    server->pool_ctl_slot = -1;
    /* All other fields are pecalloc-zeroed: running=false, stopping=false,
     * server_scope/scope_object/wait_event=NULL, counters/view zeroed,
     * listeners[] zeroed, transit_handlers=NULL, etc. */

    php->server = server;
    zend_object_std_init(&php->std, ce);
    object_properties_init(&php->std, ce);
    php->std.handlers = &http_server_handlers;

    return &php->std;
}

/* get_gc: expose registered handler closures so the cycle collector can
 * break cycles like `closure use ($server) → server->protocol_handlers →
 * closure`. Without this the HttpServer object is unreachable but not
 * freeable, leaking the closure + everything it captures. */
static HashTable *http_server_get_gc(zend_object *obj, zval **table, int *n)
{
    http_server_object *server = http_server_from_obj(obj);
    zend_get_gc_buffer *gc_buffer = zend_get_gc_buffer_create();

    zval *entry;
    ZEND_HASH_FOREACH_VAL(&server->protocol_handlers, entry) {
        if (Z_TYPE_P(entry) == IS_PTR) {
            const zend_fcall_t *fcall = (zend_fcall_t *)Z_PTR_P(entry);
            zend_get_gc_buffer_add_zval(gc_buffer, (zval *)&fcall->fci.function_name);
        }
    } ZEND_HASH_FOREACH_END();

    zend_get_gc_buffer_use(gc_buffer, table, n);
    return zend_std_get_properties(obj);
}

/* Forward decls for the static-handler transit side-car (definition is
 * in the transfer_obj section below — it's logically grouped with
 * TRANSFER/LOAD but http_server_free needs to release it on destruction
 * paths that never went through the pool). */
typedef struct http_server_transit_static http_server_transit_static_t;
static void http_server_transit_static_release(http_server_transit_static_t *t);

/* Everything http_server_free does short of freeing the wrapper: stops the
 * run, closes the transport, drains and releases the scope, frees the C-side
 * resources. A second call is a no-op; the flag is set first, so a bailout
 * part-way through leaks the rest instead of letting the free handler free it
 * twice. It runs from the free handler, or earlier from a start() that a
 * bailout ended or from a pool worker once its start() returns or bails out,
 * on the coroutine the run was on, so the drain and the delivery owner close
 * can still suspend. The object may outlive it: its fields are left empty, not
 * dangling; start(), getConfig() and the add*
 * methods refuse it, the others read the empty state. Nothing may allocate
 * into a torn-down object: the free handler will not run this again. */
static void http_server_teardown(http_server_object *server)
{
    if (server->torn_down) {
        return;
    }

    server->torn_down = true;

    if (server->running) {
        server->stopping = true;
    }

    /* Stop the deadline watchdog before tearing down listeners — a tick firing
     * during shutdown could try to force-close a conn whose io has already
     * been disposed. A worker clone also leaves the control channel here, so
     * the parent holds no wakeup into a loop that is about to close; the
     * channel ref itself is dropped below (#117). */
    http_server_deadline_tick_stop(server);
    http_server_pool_ctl_leave(server);

    /* Not under `running`: start() binds the listeners before it sets it, and
     * a bailout in between leaves them armed. A released slot is a no-op. */
    for (size_t i = 0; i < server->listener_count; i++) {
        http_server_listener_release(&server->listeners[i]);
    }

#ifdef HAVE_HTTP_SERVER_HTTP3
    for (size_t i = 0; i < server->http3_listener_count; i++) {
        if (server->http3_listeners[i]) {
            http3_listener_destroy(server->http3_listeners[i]);
            server->http3_listeners[i] = NULL;
        }
    }

    server->http3_listener_count = 0;
#endif

    server->running = false;

    /* Worker clone: drop our channel ref (#117). The parent's ref is dropped in
     * start_pool, so when a cohort outlives a cancelled parent the last worker
     * to go frees the channel. */
    pool_ctl_release(server->pool_ctl);
    server->pool_ctl = NULL;

    if (server->worker_inbox != NULL) http_server_worker_inbox_retire(server);

    /* Pool delivery logging is drained after cancellation of the scope below. */
    if (worker_inbox_delivery_owner(server->worker_inbox) == NULL)
        http_log_server_stop(&server->log_state);

#ifdef HAVE_HTTP_SERVER_HTTP3
    /* alt_svc_header_value is allocated in start() and normally released
     * in stop(). The release used to live inside the `if (running)`
     * branch above, which leaks it when the user calls $server->stop()
     * explicitly: stop() flips running=false, then free_obj sees running
     * already cleared and skips the cleanup. Move it out so the release
     * fires once on whichever path tears the object down — release(NULL)
     * is a documented no-op so double-free isn't possible. */
    if (server->alt_svc_header_value != NULL) {
        zend_string_release(server->alt_svc_header_value);
        server->alt_svc_header_value = NULL;
    }
#endif

    /* Force-close any conn still on the alive list. With multishot
     * armed for the connection lifetime, an idle conn (no handler in
     * flight, peer hasn't FIN'd yet) holds io_t + the outstanding
     * read req — which in turn keep a ref on the C-state. Without an
     * explicit sweep here those refs never drop and the whole
     * conn/io/parser/strategy chain leaks at script shutdown. Conns
     * with a handler mid-flight set destroy_pending and finalise when
     * the scope release below cancels the handler coroutine. */
    {
        http_connection_t *c = server->conn_arena.alive_head;
        while (c != NULL) {
            http_connection_t *next = c->next_conn;
            /* A lingering close holds the destroy back for the deadline tick,
             * and the tick is stopped by now: the drain has to end here or the
             * connection outlives the server that owns it. */
            http_connection_linger_end(c);
            http_connection_destroy(c);
            c = next;
        }
    }

    /* Fallback drain (issue #74): if start()'s drain never ran (freed mid-flight,
     * or stop() never called) and we can still suspend, empty the scope here.
     * No-op in teardown/scheduler context — the release below cancels the rest. */
    http_server_drain_scope(server);

    /* Cancels the handler coroutines that are still alive. */
    http_server_release_scope(server);

#ifdef HAVE_OPENSSL
    /* Tear down shared TLS context after all listeners (and therefore
     * any per-connection sessions that hold SSL* referencing this ctx)
     * have been disposed above. */
    if (server->tls_ctx != NULL) {
        tls_context_free(server->tls_ctx);
        server->tls_ctx = NULL;
    }
#endif

    worker_inbox_cancel_pending(server->worker_inbox);
    response_delivery_owner_close(worker_inbox_delivery_owner(server->worker_inbox));
    http_log_server_stop(&server->log_state);

    /* A connection whose handler is still unwinding outlives the config. */
    for (http_connection_t *c = server->conn_arena.alive_head; c != NULL; c = c->next_conn) {
        c->config = NULL;
    }

    zval_ptr_dtor(&server->config);
    /* http_server_get_config tests the type: left IS_OBJECT, the freed config
     * would reach every reader of an object that outlives its teardown. */
    ZVAL_UNDEF(&server->config);

    /* Reactor pool. Normally torn down in the start_pool cleanup path; this is
     * the defensive catch-all if the server is freed without a clean pool
     * exit. */
    http_server_reactor_pool_down(server);

    /* This worker clone's request inbox. Producers (reactors) have quiesced by
     * the time a worker is freed, unless start() left by a bailout or a failed
     * wait: those paths do not fence, and only the unpublish keeps a reactor
     * from picking an inbox freed here. */
    if (server->worker_inbox != NULL) {
        http_server_worker_inbox_unpublish(server);
        worker_inbox_free(server->worker_inbox);
        server->worker_inbox = NULL;
    }

    /* A server object holds at most one reference, from create() or from the
     * clone load, so the release is unconditional. */
    room_hub_release(server->topic_hub);
    server->topic_hub = NULL;

    http_listen_set_release(server->listen_set);
    server->listen_set = NULL;

    /* Release this worker's stats slab slot (no-op for a standalone/parent
     * server, or if the pool parent already freed the slab). */
    http_server_stats_down(server);

    /* Pool-mode worker ctx array (issue #11). NULL outside pool mode;
     * non-NULL only for parent servers that ran with workers > 1.
     * Each entry's persistent zval shell is released here. */
    if (server->pool_worker_ctx != NULL) {
        pool_worker_ctx_t *ctxs = server->pool_worker_ctx;
        for (int i = 0; i < server->pool_worker_ctx_count; i++) {
            http_server_release_worker_shell(&ctxs[i].server_transit);
        }

        pefree(ctxs, 1);
        server->pool_worker_ctx = NULL;
        server->pool_worker_ctx_count = 0;
    }

    /* start_pool's cleanup empties it while pool_await_state is alive. */
    ZEND_ASSERT(server->pool_retired == NULL);

    /* Destroy protocol handlers; an empty table again, for get_gc on an object
     * that outlives its teardown. */
    http_protocol_handlers_destroy(&server->protocol_handlers);
    http_protocol_handlers_init(&server->protocol_handlers);

    /* Release static handler refs (issue #13). Each entry in
     * static_handler_mounts is a refcounted persistent shared snapshot;
     * we hold one ref per slot. static_handler_objects holds the
     * userland StaticHandler (one per slot, NULL on workers since they
     * have no PHP-side handle). */
    if (server->static_handler_mounts != NULL) {
        for (size_t i = 0; i < server->static_handler_count; i++) {
            if (server->static_handler_mounts[i] != NULL) {
                http_static_handler_shared_release(server->static_handler_mounts[i]);
            }

            if (server->static_handler_objects != NULL
                && server->static_handler_objects[i] != NULL) {
                OBJ_RELEASE(server->static_handler_objects[i]);
            }
        }

        efree(server->static_handler_mounts);
        server->static_handler_mounts = NULL;
    }

    if (server->static_handler_objects != NULL) {
        efree(server->static_handler_objects);
        server->static_handler_objects = NULL;
    }

    if (server->transit_static_mounts != NULL) {
        http_server_transit_static_release(
            (http_server_transit_static_t *) server->transit_static_mounts);
        server->transit_static_mounts = NULL;
    }

    server->static_handler_count    = 0;
    server->static_handler_capacity = 0;

    http_rate_limits_free(server->rate_limits);
    server->rate_limits = NULL;
    http_rate_limits_transit_release(server->transit_rate_limits);
    server->transit_rate_limits = NULL;

    /* Open file cache — persistent allocations, must be freed
     * before the request-context arenas drop. */
    if (server->static_cache != NULL) {
        http_static_cache_destroy(server->static_cache);
        server->static_cache = NULL;
    }
}

static void http_server_free(zend_object *obj)
{
    struct http_server_php *php = http_server_php_from_obj(obj);
    http_server_object *server = php->server;

    /* Live conns still hold refs on the C-state, which outlives this call
     * until the last of them releases; the libuv shutdown drain that fires
     * after the wrapper is gone sees a valid C-state. The listeners, scope,
     * config and TLS ctx go in this call, not with the last conn: that is the
     * user-facing "destroy the server" semantic. */
    http_server_teardown(server);

    /* Destroy the std object — the PHP-side resources die with the
     * wrapper. The C-state stays alive until the last conn releases. */
    zend_object_std_dtor(&php->std);

    /* Drop the wrapper's ref on the C-state. If no live conns remain
     * the C-state finalizes and is freed right here; otherwise the
     * last conn release will finalize. */
    http_server_release(server);
}

/* Final cleanup of the C-state, called from http_server_release when
 * the refcount reaches zero. Anything that depends on C-state-only
 * memory (counters, conn arena, view) is freed here. PHP-facing
 * resources (config zval, std) were already torn down by
 * http_server_free; by the time this runs they were dropped long
 * ago. */
static void http_server_state_finalize(http_server_object *server)
{
    /* Last ref dropped — every live conn has returned its slot to
     * the arena, which means alive_head is empty and the slab can be
     * released. C-state memory itself is freed by the caller (pefree). */
    conn_arena_cleanup(&server->conn_arena);
}

/* ==========================================================================
 * Cross-thread transfer
 *
 * Splitting HttpServer state into two categories makes transfer tractable:
 *   - Blueprint: config zval + protocol-handler closures. Immutable after
 *     __construct locks the config, safely moved to another PHP thread.
 *   - Runtime: server_scope, wait_event, listen_events, counters, flags.
 *     Strictly per-thread — each worker builds its own by calling start().
 *
 * Because listeners are bound with SO_REUSEPORT, each worker thread opens its
 * own socket on the same host:port and the kernel load-balances accept()s.
 * The blueprint carries no sockets; the runtime does, and the runtime is
 * recreated in each thread.
 *
 * Transfer is only valid before start(): once listen_events are live the
 * shell is no longer a pure blueprint. Rejecting the call early keeps the
 * invariant simple.
 * ========================================================================== */

typedef struct {
    http_protocol_type_t protocol;
    zval                 closure;  /* IS_OBJECT, persistent-transferred Closure */
} http_server_transit_handler_t;

/* Four protocol slots matches http_protocol_type_t (excluding UNKNOWN). */
#define HTTP_SERVER_TRANSIT_MAX 4

typedef struct {
    http_server_transit_handler_t entries[HTTP_SERVER_TRANSIT_MAX];
    size_t                        count;
} http_server_transit_handlers_t;

/* Persistent side-car for static-handler fan-out across worker threads
 * (issue #13). Each entry is a pointer into a refcounted persistent
 * snapshot built at addStaticHandler-time; TRANSFER addrefs once per
 * shell, LOAD addrefs once per worker. */
struct http_server_transit_static {
    http_static_handler_t **mounts;   /* pemalloc array */
    size_t                  count;
};

static void http_server_transit_static_release(http_server_transit_static_t *t)
{
    if (t == NULL) return;

    if (t->mounts != NULL) {
        for (size_t i = 0; i < t->count; i++) {
            if (t->mounts[i] != NULL) {
                http_static_handler_shared_release(t->mounts[i]);
            }
        }

        pefree(t->mounts, 1);
    }

    pefree(t, 1);
}

/* Release one worker transit shell INCLUDING the pemalloc'd C-state that
 * transfer_obj(TRANSFER) hung off the wrapper — the engine's generic release
 * frees only the wrapper graph, so the C-state and its side-cars leaked one
 * set per shell (#93 found it: ~10KB per reload rotation). Safe both before
 * and after LOAD (consumed closures release as empty skeletons). */
static void http_server_release_worker_shell(zval *transit)
{
    if (Z_TYPE_P(transit) != IS_OBJECT) {
        ZEND_ASYNC_THREAD_RELEASE_TRANSFERRED_ZVAL(transit);

        return;
    }

    http_server_object *shell = http_server_from_obj(Z_OBJ_P(transit));

    pool_ctl_release(shell->pool_ctl);
    shell->pool_ctl = NULL;

    room_hub_release(shell->topic_hub);
    shell->topic_hub = NULL;

    http_listen_set_release(shell->listen_set);
    shell->listen_set = NULL;

    http_server_transit_handlers_t *th = shell->transit_handlers;

    /* Release every transferred root of this shell — config, each handler closure,
     * and the shell object itself — under ONE visited set. A handler that captured
     * $server carries a bound var pointing at the SAME transferred object as
     * `transit` (xlat-deduped when the shell was transferred); releasing the roots
     * a call each — a fresh visited set per call — freed that shared object twice
     * (the shutdown-while-un-LOADed double-free). Roots are gathered before the
     * release and `th`/`shell` freed after, since the release reads them. */
    zval  *roots[HTTP_SERVER_TRANSIT_MAX + 2];
    size_t n = 0;

    if (Z_TYPE(shell->config) == IS_OBJECT) {
        roots[n++] = &shell->config;
    }

    if (th != NULL) {
        for (size_t i = 0; i < th->count; i++) {
            roots[n++] = &th->entries[i].closure;
        }
    }

    roots[n++] = transit;

    ZEND_ASYNC_THREAD_RELEASE_TRANSFERRED_ZVALS(roots, n);

    if (th != NULL) {
        pefree(th, 1);
    }

    http_server_transit_static_release(
        (http_server_transit_static_t *) shell->transit_static_mounts);
    http_rate_limits_transit_release(shell->transit_rate_limits);

    pefree(shell, 1);
}

static zend_object *http_server_transfer_obj(
    zend_object *object,
    zend_async_thread_transfer_ctx_t *ctx,
    zend_object_transfer_kind_t kind,
    zend_object_transfer_default_fn default_fn)
{
    if (kind == ZEND_OBJECT_TRANSFER_RELEASE) {
        /* The server owns its shells and frees them in
         * http_server_release_worker_shell; releasing here would double-free. */
        return NULL;
    }

    if (kind == ZEND_OBJECT_TRANSFER) {
        http_server_object *src = http_server_from_obj(object);

        if (src->torn_down) {
            ctx->error = "Cannot transfer HttpServer: it is torn down";
            return NULL;
        }

        /* The pool parent is exempt: it owns no live listeners — `running` only
         * means it awaits its workers — and reload() re-transfers fresh shells
         * for every replacement cohort (transit closures are single-load). */
        if (src->running && !src->in_pool_mode) {
            ctx->error = "Cannot transfer HttpServer while running; "
                         "transfer the server before any thread calls start()";
            return NULL;
        }

        /* default_fn pemallocs a raw shell sized for our wrapper. We
         * then pemalloc a fresh C-state and link it into the wrapper.
         * Post-split: the wrapper holds only `server*` + `std`, the
         * full server fields live in the separately-allocated core. */
        zend_object *dst = default_fn(object, ctx, sizeof(struct http_server_php));

        if (UNEXPECTED(dst == NULL)) {
            return NULL;
        }

        struct http_server_php *dst_php = http_server_php_from_obj(dst);
        http_server_object *dst_shell = pecalloc(1, sizeof(*dst_shell), /*persistent*/ 1);
        dst_shell->refcount = 1;
        dst_php->server = dst_shell;

        /* Recursive zval transfer dispatches to HttpServerConfig's transfer_obj,
         * which just addrefs the frozen shared snapshot — cheap. */
        if (Z_TYPE(src->config) == IS_OBJECT) {
            ZEND_ASYNC_THREAD_TRANSFER_ZVAL(ctx, &dst_shell->config, &src->config);

            if (UNEXPECTED(ctx->error)) {
                return NULL;
            }
        }

        http_server_transit_handlers_t *transit =
            pecalloc(1, sizeof(*transit), 1);

        zend_string *key;
        zval *entry;
        ZEND_HASH_MAP_FOREACH_STR_KEY_VAL(&src->protocol_handlers, key, entry) {
            if (Z_TYPE_P(entry) != IS_PTR) {
                continue;
            }

            if (transit->count >= HTTP_SERVER_TRANSIT_MAX) {
                break;
            }

            const zend_fcall_t *fcall = (const zend_fcall_t *) Z_PTR_P(entry);

            zval transferred;
            ZVAL_UNDEF(&transferred);
            ZEND_ASYNC_THREAD_TRANSFER_ZVAL(ctx, &transferred, &fcall->fci.function_name);

            if (UNEXPECTED(ctx->error)) {
                /* Sidecar + partial transfers leak on this path. Rare: only
                 * happens on deep-transfer errors (depth, resource, ref). */
                return NULL;
            }

            transit->entries[transit->count].protocol =
                http_protocol_string_to_type(ZSTR_VAL(key));
            ZVAL_COPY_VALUE(&transit->entries[transit->count].closure, &transferred);
            transit->count++;
        } ZEND_HASH_FOREACH_END();

        dst_shell->transit_handlers = transit;

        /* Static handlers (issue #13). Mounts are persistent +
         * atomic-refcounted shared snapshots: the side-car owns one ref
         * per shell, LOAD addrefs once more into each worker. */
        if (src->static_handler_count > 0) {
            http_server_transit_static_t *st_transit =
                pecalloc(1, sizeof(*st_transit), 1);
            st_transit->mounts = pemalloc(sizeof(http_static_handler_t *)
                                          * src->static_handler_count, 1);
            st_transit->count  = src->static_handler_count;
            for (size_t i = 0; i < src->static_handler_count; i++) {
                st_transit->mounts[i] = src->static_handler_mounts[i];
                http_static_handler_shared_addref(st_transit->mounts[i]);
            }

            dst_shell->transit_static_mounts = st_transit;
        }

        /* Rate limit rules: frozen snapshots, shared by reference like the
         * mounts. Each clone allocates its own buckets when it serves. */
        dst_shell->transit_rate_limits = http_rate_limits_transit_create(src->rate_limits);

        /* The set must exist before the shell can reference it: the worker
         * threads loaded from this shell have no other way to reach it. */
        http_server_listen_set_ensure(src);

        /* The listening sockets are shared, not copied: the shell takes a
         * reference so they outlive the parent, and the clone loaded from it
         * takes its own. */
        dst_shell->listen_set = src->listen_set;
        http_listen_set_addref(dst_shell->listen_set);

        /* Topic hub (issue #2). The shell outlives this call and the parent may
         * be freed meanwhile, so the reference is taken here, from the live one. */
        dst_shell->topic_hub        = src->topic_hub;
        room_hub_addref(dst_shell->topic_hub);

        /* Control channel (issue #117). The shell holds a ref; the clone it
         * loads into takes its own. */
        dst_shell->pool_ctl      = src->pool_ctl;
        dst_shell->pool_ctl_slot = -1;
        pool_ctl_addref(dst_shell->pool_ctl);

        return dst;
    }

    /* LOAD */
    http_server_object *src_shell = http_server_from_obj(object);
    /* Pass sizeof(struct http_server_php) so default_fn allocates a
     * properly-sized wrapper. The destination thread's create_object
     * pathway (called by default_fn under LOAD) wires up its own core
     * via emalloc, so we don't need to allocate one here. */
    zend_object *dst = default_fn(object, ctx, 0);

    if (UNEXPECTED(dst == NULL)) {
        return NULL;
    }

    http_server_object *dst_obj = http_server_from_obj(dst);
    /* Worker-clone marker (issue #11). The C-state was just constructed
     * by the destination thread's create_object — when start() runs on
     * this object it must skip the pool-spawn branch and go straight to
     * the standalone event loop, otherwise we'd recursively spawn a
     * fresh ThreadPool on every worker. */
    dst_obj->is_worker_clone = true;

    /* Topic hub (issue #2). Derived from the shell's reference, live for the whole
     * of this load, and held for the clone's lifetime. */
    dst_obj->topic_hub = src_shell->topic_hub;
    room_hub_addref(dst_obj->topic_hub);

    /* Control channel (issue #117): the clone joins it from start() on its own
     * thread — the wakeup is a libuv handle and can only be created there. The
     * shell's ref is what keeps the channel alive for this load. */
    dst_obj->pool_ctl      = src_shell->pool_ctl;
    dst_obj->pool_ctl_slot = -1;
    pool_ctl_addref(dst_obj->pool_ctl);

    if (Z_TYPE(src_shell->config) == IS_OBJECT) {
        /* create_object zeroed dst->config; drop the UNDEF and install loaded. */
        zval loaded_config;
        ZEND_ASYNC_THREAD_LOAD_ZVAL(ctx, &loaded_config, &src_shell->config);
        zval_ptr_dtor(&dst_obj->config);
        ZVAL_COPY_VALUE(&dst_obj->config, &loaded_config);
    }

    http_server_transit_handlers_t *transit =
        (http_server_transit_handlers_t *) src_shell->transit_handlers;

    if (transit) {
        for (size_t i = 0; i < transit->count; i++) {
            zval closure_zv;
            ZEND_ASYNC_THREAD_LOAD_ZVAL(ctx, &closure_zv, &transit->entries[i].closure);

            if (Z_TYPE(closure_zv) != IS_OBJECT) {
                zval_ptr_dtor(&closure_zv);
                continue;
            }

            zend_fcall_t *fcall = ecalloc(1, sizeof(*fcall));
            fcall->fci.size = sizeof(fcall->fci);
            ZVAL_COPY_VALUE(&fcall->fci.function_name, &closure_zv);

            /* zend_is_callable_ex populates fci_cache from the closure so
             * later http_protocol_get_handler + zend_call_function works. */
            char *error_str = NULL;

            if (!zend_is_callable_ex(&fcall->fci.function_name, NULL, 0, NULL,
                                     &fcall->fci_cache, &error_str)) {
                if (error_str) {
                    efree(error_str);
                }

                zval_ptr_dtor(&fcall->fci.function_name);
                efree(fcall);
                continue;
            }

            if (error_str) {
                efree(error_str);
            }

            /* add_handler addrefs function_name (one ref = HashTable ownership).
             * We then drop our local ref so the closure is owned solely by the
             * HashTable entry; its handler_entry_dtor releases it on cleanup. */
            http_protocol_add_handler(&dst_obj->protocol_handlers,
                transit->entries[i].protocol, fcall);
            zval_ptr_dtor(&closure_zv);

            /* Mirror the protocol_mask bookkeeping that the addXHandler
             * methods do at registration time. The mask is what
             * detect_and_assign_protocol() consults to decide whether to
             * dispatch a parsed request to user code; without this, the
             * loaded handler sits in the HashTable but plain HTTP/1
             * requests are silently dropped on each worker thread. */
            dst_obj->view.protocol_mask |=
                http_protocol_registration_mask(transit->entries[i].protocol);
        }
    }

    /* Static handlers (issue #13). Worker addrefs each shared mount
     * into its own emalloc'd array; the side-car keeps its own refs
     * until the shell is freed. Workers don't materialise PHP
     * StaticHandler objects — userland on a worker has no path to one. */
    http_server_transit_static_t *st_transit =
        (http_server_transit_static_t *) src_shell->transit_static_mounts;

    if (st_transit != NULL && st_transit->count > 0) {
        const size_t n = st_transit->count;
        dst_obj->static_handler_mounts  = emalloc(sizeof(http_static_handler_t *) * n);
        dst_obj->static_handler_objects = ecalloc(n, sizeof(zend_object *));
        for (size_t i = 0; i < n; i++) {
            dst_obj->static_handler_mounts[i] = st_transit->mounts[i];
            http_static_handler_shared_addref(dst_obj->static_handler_mounts[i]);
        }

        dst_obj->static_handler_count    = n;
        dst_obj->static_handler_capacity = n;
        /* Mirror addStaticHandler's protocol-mask side effect so the
         * dispatcher actually routes H1 traffic on the worker. */
        dst_obj->view.protocol_mask |= HTTP_PROTO_MASK_HTTP1;
    }

    dst_obj->rate_limits = http_rate_limits_load(src_shell->transit_rate_limits);

    /* The clone takes its own reference to the listening sockets — see the
     * TRANSFER side above. Its start() acquires duplicates from the set. */
    dst_obj->listen_set = src_shell->listen_set;
    http_listen_set_addref(dst_obj->listen_set);

    return dst;
}

/* {{{ http_server_class_register */
void http_server_class_register(void)
{
    http_server_ce = register_class_TrueAsync_HttpServer();
    http_server_ce->create_object = http_server_create;

    memcpy(&http_server_handlers, &std_object_handlers, sizeof(zend_object_handlers));
    http_server_handlers.offset = offsetof(struct http_server_php, std);
    http_server_handlers.free_obj = http_server_free;
    http_server_handlers.get_gc = http_server_get_gc;
    http_server_handlers.clone_obj = NULL;
    http_server_handlers.transfer_obj = http_server_transfer_obj;

    /* Expose handlers via the class entry so cross-thread LOAD can resolve
     * transfer_obj by class name. TRANSFER dispatches through src->handlers
     * (still live in the source thread), but LOAD has no live source object
     * — it re-enters through ce->default_object_handlers. */
    http_server_ce->default_object_handlers = &http_server_handlers;

    php_room_minit();
}
/* }}} */
