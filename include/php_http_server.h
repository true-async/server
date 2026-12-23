/*
  +----------------------------------------------------------------------+
  | Copyright (c) TrueAsync                                              |
  +----------------------------------------------------------------------+
  | This source file is subject to version 3.01 of the PHP license,      |
  | that is bundled with this package in the file LICENSE, and is        |
  | available through the world-wide-web at the following url:           |
  | https://www.php.net/license/3_01.txt                                 |
  | If you did not receive a copy of the PHP license and are unable to   |
  | obtain it through the world-wide-web, please send a note to          |
  | license@php.net so we can mail you a copy immediately.               |
  +----------------------------------------------------------------------+
  | Licensed under the Apache License, Version 2.0                       |
  +----------------------------------------------------------------------+
*/

#ifndef PHP_HTTP_SERVER_H
#define PHP_HTTP_SERVER_H

#ifdef HAVE_CONFIG_H
# include <config.h>
#endif

#include <php.h>
#include <Zend/zend_API.h>
#include <Zend/zend_async_API.h>
#include <main/php_network.h>   /* php_socket_t, SOCK_ERR */

#include <stdbool.h>
#include <Zend/zend_virtual_cwd.h>   /* IS_ABSOLUTE_PATH, IS_SLASH */

/* Whether a path is independent of the current working directory.
 *
 * This is the property the file-serving entry points require, and the reason
 * they require it: a server resolves paths on many threads, and the process
 * cwd is one mutable value shared by all of them, so a cwd-relative path
 * names different files depending on when it is read.
 *
 * A leading slash qualifies on every platform. Windows also accepts a drive
 * letter and a UNC prefix — but NOT a bare `C:foo`, which IS_ABSOLUTE_PATH
 * admits and which resolves against that drive's own current directory. */
static zend_always_inline bool http_path_is_cwd_independent(const char *path, size_t len)
{
	if (len == 0) {
		return false;
	}

	if (IS_SLASH(path[0])) {
		return true;
	}

#ifdef PHP_WIN32
	return len >= 3 && IS_ABSOLUTE_PATH(path, len) && IS_SLASH(path[2]);
#else
	return false;
#endif
}
#include <stdint.h>
#if defined(__linux__)
# include <time.h>
#endif

/* Windows portability shims (ssize_t, O_CLOEXEC/O_NOFOLLOW, S_IS*,
 * lstat, MAXPATHLEN, realpath).  Must come after <php.h> so PHP_WIN32
 * and BaseTsd.h / MAX_PATH are already visible. */
#include "win32_compat.h"

/* Module entry declaration lives in the flat root header so php-src's
 * static-build codegen (genif.sh) can discover it; see the comment there. */
#include "php_true_async_server.h"
#include "core/rate_limit.h"          /* http_rl_trusted_t */

#define PHP_HTTP_SERVER_VERSION "1.1.2"

/*
 * ==========================================================================
 * Forward declarations
 * ==========================================================================
 */

typedef struct http1_parser_t http1_parser_t;
typedef struct http_request_t http_request_t;
typedef struct _http_server_t http_server_t;
typedef struct _http_server_config_t http_server_config_t;
typedef struct _http_connection_t http_connection_t;
typedef struct _http_listen_event_t http_listen_event_t;
typedef struct _http_protocol_strategy_t http_protocol_strategy_t;

/* Backpressure-owning server object (defined in http_server_class.c as
 * file-static). Connections hold a typed pointer to their owning server
 * and call the two hooks below directly — no callback indirection. */
typedef struct http_server_object http_server_object;

/* Persistent (pemalloc) refcounted snapshot of a locked HttpServerConfig.
 * Populated once by http_server_config_lock(); shared across PHP threads
 * via the Config transfer_obj handler. Opaque to everything outside
 * http_server_config.c. */
typedef struct _http_server_shared_config_t http_server_shared_config_t;

/*
 * ==========================================================================
 * Protocol types — single source of truth for the whole project. Other
 * headers must `#include "php_http_server.h"` rather than redefining.
 * ==========================================================================
 */

typedef enum {
    HTTP_PROTOCOL_HTTP1,
    HTTP_PROTOCOL_HTTP2,
    HTTP_PROTOCOL_HTTP3,
    HTTP_PROTOCOL_WEBSOCKET,
    HTTP_PROTOCOL_SSE,
    HTTP_PROTOCOL_GRPC,
    HTTP_PROTOCOL_UNKNOWN
} http_protocol_type_t;

/*
 * ==========================================================================
 * Listener configuration
 * ==========================================================================
 */

/* Listener types */
typedef enum {
    LISTENER_TYPE_TCP,
    LISTENER_TYPE_UNIX,
    LISTENER_TYPE_UDP_H3      /* UDP datagram listener for HTTP/3 (QUIC) */
} http_listener_type_t;

/* Maximum number of listeners per server */
#define HTTP_SERVER_MAX_LISTENERS 16

/* Listener configuration entry */
typedef struct {
    http_listener_type_t type;
    zend_string *host;  /* IP address for TCP, path for Unix socket */
    int port;           /* Port (0 for Unix sockets) */
    bool tls;           /* TLS enabled */
    /* HTTP protocols this listener accepts. HTTP_PROTO_MASK_HTTP1|HTTP2 for
     * a default TCP listener; H1-only for addHttp1Listener; H2-only (h2c on
     * plaintext, h2 negotiated via ALPN on TLS) for addHttp2Listener; H3 for
     * UDP/QUIC. Read by detect_and_assign_protocol via the connection — a
     * protocol absent from this mask is rejected at the byte stream level. */
    uint32_t protocol_mask;
} http_listener_config_t;

/*
 * ==========================================================================
 * HTTP Server Config Structure
 * ==========================================================================
 */

/*
 * Field order: listener array pointer + size_t first (largest), then
 * TLS path pointers, then write buffer, then 32-bit ints (int/uint32_t),
 * then bool flags clustered at the end. zend_object must remain last per
 * PHP object layout contract.
 */
struct _http_server_config_t {
    /* Listeners configuration */
    http_listener_config_t *listeners;
    size_t listener_count;
    size_t listener_capacity;

    /* TLS paths */
    zend_string *tls_cert_path;
    zend_string *tls_key_path;

    /* hq-interop (HTTP/0.9-over-QUIC) document root.
     * NULL = hq serves no files. No effect on h3. */
    zend_string *http3_hq_docroot;

    /* Buffer sizes */

    /* Connection settings */
    int backlog;            /* Listen backlog (default: 128); passed to listen(2) as int */
    int max_connections;    /* Max concurrent connections (0 = unlimited) */

    /* Built-in worker pool (issue #11). 1 (default) = single-threaded —
     * start() runs the event loop on the calling thread, identical to
     * pre-#11 behaviour. > 1 = HttpServer::start() spawns an internal
     * Async\ThreadPool of this size, replicates config + handlers to each
     * worker via transfer_obj, and awaits all workers' completion. 0 is
     * reserved for "auto = available_parallelism" — set at start() if
     * the runtime exposes it; until then 0 collapses to 1. */
    int workers;

    /* Admission reject (overload shedding).
     * Maximum in-flight handler coroutines before new H1 requests get 503
     * and new H2 streams get RST_STREAM(REFUSED_STREAM). 0 = disabled,
     * derived at start() to max_connections*10 when config leaves it 0. */
    size_t max_inflight_requests;

    /* Timeouts in seconds (`_s` suffix mirrors the `_ms` suffix used by
     * the per-connection runtime fields, so the unit is always
     * unambiguous at the call site). 0 = disabled. */
    uint32_t read_timeout_s;       /* Read timeout (default: 30) */
    uint32_t write_timeout_s;      /* Write timeout (default: 30) */
    uint32_t keepalive_timeout_s;  /* Keep-alive timeout (default: 5) */
    uint32_t shutdown_timeout_s;   /* Graceful shutdown timeout (default: 5) */

    /* CoDel (accept-side backpressure) target sojourn in milliseconds.
     * Default 5 (RFC 8289). 0 disables CoDel; hard-cap hysteresis still
     * runs when max_connections > 0. See docs/BACKPRESSURE.md. */
    uint32_t backpressure_target_ms;

    /* Connection-drain knobs. All four in milliseconds. Semantics:
     *   max_connection_age_ms        — proactive per-connection drain
     *                                  (gRPC MAX_CONNECTION_AGE). 0 = off.
     *   max_connection_age_grace_ms  — hard-close grace after drain
     *                                  signal. 0 = infinite (no timer).
     *   drain_spread_ms              — reactive-drain spread window
     *                                  (HAProxy close-spread-time).
     *                                  Default 5000.
     *   drain_cooldown_ms            — minimum gap between reactive
     *                                  drain events. Default 10000. */
    uint32_t max_connection_age_ms;
    uint32_t max_connection_age_grace_ms;
    uint32_t drain_spread_ms;
    uint32_t drain_cooldown_ms;

    /* HTTP/2 streaming response per-stream queue cap.
     * When handler's chunk queue exceeds this, write() suspends
     * the coroutine until drain brings it back under. HTTP/1 chunked
     * path ignores this — the kernel send buffer IS the queue. */
    uint32_t stream_write_buffer_bytes;

    /* HTTP/2 static-file global memory cap (bytes, per worker).
     * 0 = auto: memory_limit/4 (25%). Whatever the source, the actual
     * budget is clamped to keep ≥ memory_limit/8 reserved for PHP heap
     * + nghttp2/TLS overhead, so it cannot starve the rest of the
     * worker. Drives the throttle in src/http2/http2_static_response.c. */
    size_t h2_static_budget_max;

    /* Maximum request body size accepted by both H1 parser and H2 session
     * (bytes). Default 10 MiB. At server start the value is mirrored into
     * the global parser pool and read by the H2 DATA-frame guard. */
    size_t max_body_size;

    /* HTTP/3 production knobs (PLAN: NEXT_STEPS.md §5).
     *
     *   http3_idle_timeout_ms        — QUIC max_idle_timeout (RFC 9000
     *                                   §10.1). Default 30000. 0 keeps
     *                                   the default; otherwise the value
     *                                   is honoured directly with no
     *                                   artificial ceiling.
     *   http3_stream_window_bytes    — initial_max_stream_data_{bidi_local,
     *                                   bidi_remote,uni}. Single knob, h2o
     *                                   `http3-input-window-size` style.
     *                                   Default 262144 (256 KiB).
     *   http3_max_concurrent_streams — initial_max_streams_bidi. Default
     *                                   100. nginx `http3_max_concurrent_streams`
     *                                   equivalent.
     *   http3_peer_connection_budget — concurrent QUIC connections per
     *                                   peer IP cap. Default 16.
     *   http3_alt_svc_enabled        — RFC 7838 `Alt-Svc: h3=":<port>"`
     *                                   advertisement on H1/H2 responses
     *                                   when an H3 listener is up. Default
     *                                   true. Set false during phased H3
     *                                   rollout. PHP_HTTP3_DISABLE_ALT_SVC
     *                                   env var still wins (legacy
     *                                   override) when present.
     *
     * `initial_max_data` is derived as window × streams (nginx pattern);
     * no direct setter. Env-var overrides (`PHP_HTTP3_IDLE_TIMEOUT_MS`,
     * `PHP_HTTP3_PEER_BUDGET`, `PHP_HTTP3_BENCH_FC`) keep working as ops
     * escape hatches. */
    uint32_t http3_idle_timeout_ms;
    uint32_t http3_stream_window_bytes;
    uint32_t http3_max_concurrent_streams;
    uint32_t http3_peer_connection_budget;
    uint32_t http3_socket_buffer_bytes;
    uint32_t tls_buffer_bytes;        /* CT-out BIO ring size, record-aligned (#29) */
    uint32_t reactor_mailbox_capacity; /* per-reactor inbound depth; 0 = default (#106) */
    bool     http3_alt_svc_enabled;
    bool     http3_pacing;            /* QUIC send pacing — opt-in (#59 Phase 2) */
    bool     request_scope;           /* Per-request child scope (default on) */
    bool     stats_enabled;           /* issue #5: opt-in getStats() aggregate */
    bool     ignore_user_abort;       /* #454: a peer that leaves does not cancel the handler */

    /* setTrustedProxies(): peers whose X-Forwarded-For names the client
     * a rate limit counts. Plain data, copied by value through the frozen
     * snapshot; count 0 and unix_trusted false when unset. */
    http_rl_trusted_t trusted_proxies;

    /* WebSocket knobs: message/frame caps + ping
     * cadence + pong deadline. See HttpServerConfig::setWs* setters. */
    uint32_t ws_max_message_size;
    uint32_t ws_max_frame_size;
    uint32_t ws_ping_interval_ms;
    uint32_t ws_pong_timeout_ms;
    bool     ws_permessage_deflate;   /* RFC 7692 permessage-deflate; default off */

    /* Distinct topic filters one connection may hold. 0 = no limit, and that is
     * the default: every self-hosted broker defaults to unlimited (EMQX
     * max_subscriptions, NATS max_subs), because only the application knows how
     * many topics it needs. The knob exists for the application that pipes client
     * input into subscribe() and wants a ceiling. */
    uint32_t ws_max_subscriptions;

    /* Token bucket over publish(), per connection (issue #120). 0 = off, the
     * default — same as EMQX's messages_rate, which also ships as `infinity`.
     * `burst` is the bucket depth in messages; 0 means one second's worth. */
    uint32_t ws_publish_rate;
    uint32_t ws_publish_burst;

    /* Reliable room-send (Room::send/trySend) knobs. The hub holds no config of
     * its own — these are read at call time and passed down to
     * room_hub_send/try_send.
     *   ws_publish_retry_interval_ms — drainer cadence (default 50).
     *   ws_publish_retry_timeout_ms  — default deadline; a per-call timeoutMs
     *                                  overrides (default 5000).
     *   ws_publish_retry_queue_max   — per-worker outbound queue cap, in ENTRIES
     *                                  (default 4096). */
    uint32_t ws_publish_retry_interval_ms;
    uint32_t ws_publish_retry_timeout_ms;
    uint32_t ws_publish_retry_queue_max;

    /* HTTP body compression (issues #8, #9). Phase 1 ships gzip via zlib-ng;
     * phase 2 adds Brotli + zstd through the same vtable.
     *   compression_enabled         — master switch (default true).
     *   compression_level           — gzip 1..9 (default 6, zlib semantics).
     *   brotli_level                — brotli 0..11 (default 4).
     *   zstd_level                  — zstd 1..22 (default 3).
     *   compression_min_size        — body below this is left identity
     *                                 (overhead beats win on tiny bodies).
     *   compression_mime_types      — set of `type/subtype` strings (lowercase,
     *                                 stripped of params) eligible for compression.
     *                                 Materialised at object init from the
     *                                 default whitelist so getters always
     *                                 return the live policy. setter REPLACES
     *                                 wholesale (nginx semantics).
     *   request_max_decompressed_size — anti-zip-bomb cap on decoded request
     *                                 bodies. 0 = no cap (must be explicit).
     */
    bool     compression_enabled;
    uint8_t  compression_level;
    uint8_t  brotli_level;
    uint8_t  zstd_level;
    size_t   compression_min_size;
    HashTable *compression_mime_types;
    size_t   request_max_decompressed_size;

    /* JSON encoding defaults applied by HttpResponse::json(). Bitmask of
     * PHP's JSON_* constants (UNESCAPED_UNICODE, UNESCAPED_SLASHES, etc.).
     * Per-call $flags = 0 → this value is used; non-zero overrides.
     * Default: JSON_UNESCAPED_UNICODE | JSON_UNESCAPED_SLASHES — the
     * combo nearly every API benefits from (smaller wire size + readable
     * URLs without superfluous backslashes). JSON_THROW_ON_ERROR is
     * silently stripped at call time — it bypasses the response's
     * error-handling contract (encode failure should yield a 500 JSON
     * error body, not propagate an exception out of the handler). */
    uint32_t json_encode_flags;

    /* Optional Closure deep-copied once per worker by the built-in pool and
     * executed before the worker's task loop. NULL/IS_UNDEF when unset.
     * Held as a zval (IS_OBJECT, instanceof Closure) so transfer through
     * setBootloader is a single addref; converted to zend_fcall_t on the
     * fly inside http_server_start_pool. */
    zval bootloader;

    /* Log + telemetry. log_severity is an http_log_severity_t int value
     * (0/5/9/13/17), set via setLogSeverity(LogSeverity). log_stream is
     * an IS_RESOURCE zval pointing at any
     * php_stream the user supplied; IS_UNDEF if not set. telemetry_enabled
     * gates traceparent/tracestate ingestion (Step 5). */
    int      log_severity;
    zval     log_stream;
    /* setLogSinks() spec array (#5, B4): a validated, normalized PHP array of
     * [type_int, format_int, level_int, stream_resource|null]. IS_UNDEF when
     * unset — the logger then falls back to the log_severity/log_stream sugar.
     * Not frozen into the worker snapshot; applied at start on parent/standalone
     * like log_stream. */
    zval     log_sinks;
    bool     telemetry_enabled;

    /* Hot-reload triggers (issue #93) — consumed by the pool parent only
     * (the orchestrator coroutines run there), never snapshotted.
     * hot_reload_paths IS_UNDEF = watcher trigger off. */
    zval     hot_reload_paths;       /* array of directories to watch */
    zval     hot_reload_extensions;  /* array of extensions; empty = all */
    uint32_t hot_reload_debounce_ms;
    uint32_t hot_reload_max_hold_ms;
    bool     reload_on_sighup;

    /* Frozen persistent snapshot — populated at lock time, shared refcounted
     * across threads. NULL until the owning HttpServer constructs (which calls
     * http_server_config_lock) or the Config is transferred directly via a
     * ThreadChannel (lazy freeze). */
    http_server_shared_config_t *frozen;

    /* Boolean flags (clustered) */
    bool body_streaming_enabled;     /* Issue #26 — push parser DATA chunks
                                      * into per-request queue instead of
                                      * accumulating into req->body. Handlers
                                      * must consume via HttpRequest::readBody(). */
    bool is_locked;                  /* Locked after server start */

    /* Zend object (must be last for PHP object layout) */
    zend_object std;
};

/* Pointer arithmetic from zend_object* to enclosing http_server_config_t.
 * Inline so call-sites don't pay an indirection — the offset is stable
 * by zend object layout (std is the last field). */
static zend_always_inline http_server_config_t *
http_server_config_from_obj(zend_object *obj) {
    return (http_server_config_t *)((char *)obj
                                    - offsetof(http_server_config_t, std));
}

/*
 * ==========================================================================
 * Listen Event Structure (extends TrueAsync event)
 * ==========================================================================
 */

struct _http_listen_event_t {
    zend_async_listen_event_t base;  /* TrueAsync listen event */
    http_server_t *server;           /* Back-reference to server */
    size_t listener_index;           /* Index in server's listeners array */
};

/*
 * ==========================================================================
 * HTTP Server Structure
 * ==========================================================================
 */

struct _http_server_t {
    /* Configuration (owned reference) */
    http_server_config_t *config;

    /* Listeners (TrueAsync events) */
    http_listen_event_t *listen_events[HTTP_SERVER_MAX_LISTENERS];
    size_t listen_event_count;

    /* Protocol handlers HashTable (protocol_type_str -> handler entry) */
    HashTable protocol_handlers;

    /* Server state */
    bool is_running;
    bool is_stopping;

    /* TrueAsync scope for server coroutines */
    zend_async_scope_t *server_scope;

    /* Event to block start() until stop() is called */
    zend_async_event_t *wait_event;

    /* Statistics */
    size_t active_connections;
    size_t total_requests;

    /* Zend object (must be last for PHP object layout) */
    zend_object std;
};

/*
 * ==========================================================================
 * Module globals
 * ==========================================================================
 */

ZEND_BEGIN_MODULE_GLOBALS(http_server)
    struct {
        http1_parser_t **parsers;
        size_t              count;
        size_t              capacity;
        size_t              max_body_size;
    } parser_pool;
    /* What core/server_scope.c has replaced in the scope of a server. */
    bool (*scope_catch_or_cancel)(zend_async_scope_t *scope, zend_coroutine_t *coroutine,
                                  zend_async_scope_t *from_scope, zend_object *exception,
                                  bool transfer_error, const bool is_safely,
                                  const bool is_cancellation);
ZEND_END_MODULE_GLOBALS(http_server)

/* Accessor macro for module globals (works with both ZTS and NTS) */
ZEND_EXTERN_MODULE_GLOBALS(http_server)
#ifdef ZTS
#define HTTP_SERVER_G(v) TSRMG(http_server_globals_id, zend_http_server_globals *, v)
#else
#define HTTP_SERVER_G(v) (http_server_globals.v)
#endif

/* Compiler hints for branch prediction */
#if defined(__GNUC__) && __GNUC__ >= 3
# define EXPECTED(condition)   __builtin_expect(!!(condition), 1)
# define UNEXPECTED(condition) __builtin_expect(!!(condition), 0)
#else
# define EXPECTED(condition)   (condition)
# define UNEXPECTED(condition) (condition)
#endif

/*
 * ==========================================================================
 * Module functions
 * ==========================================================================
 */

PHP_MINIT_FUNCTION(http_server);
PHP_MSHUTDOWN_FUNCTION(http_server);
PHP_RINIT_FUNCTION(http_server);
PHP_RSHUTDOWN_FUNCTION(http_server);
PHP_MINFO_FUNCTION(http_server);

/*
 * ==========================================================================
 * Class registration functions
 * ==========================================================================
 */

void http_request_class_register(void);
void uploaded_file_class_register(void);
void http_server_exceptions_register(void);
void http_server_config_class_register(void);
void http_response_class_register(void);
void http_server_class_register(void);

/*
 * ==========================================================================
 * HttpRequest helpers — operate on the parsed http_request_t directly,
 * no PHP-object dance. Used by static handler, send_file, compression,
 * and anywhere else that needs cheap method/header inspection.
 * ==========================================================================
 */

bool http_request_method_is_get (const http_request_t *req);
bool http_request_method_is_head(const http_request_t *req);

/* Lookup first value of a request header by lowercase name. Returns
 * NULL when absent. Multi-value headers may be stored as a single
 * comma-joined string or as an array of strings — both forms supported,
 * the array form returns the first element. */
const zend_string *http_request_find_header(const http_request_t *req,
                                            const char *name, size_t name_len);

/*
 * ==========================================================================
 * Internal API
 * ==========================================================================
 */

/* Config API */
void http_server_config_lock(zend_object *obj);
bool http_server_config_is_locked(zend_object *obj);

/* Backpressure hooks — called from http_connection on every request
 * completion (sample) and connection close. Implemented in
 * http_server_class.c where the server_object struct is defined.
 * Safe to call with server == NULL (no-op). */
void http_server_on_request_sample(http_server_object *server,
                                   uint64_t sojourn_ns, uint64_t service_ns,
                                   uint64_t now_ns);
void http_server_on_connection_close(http_server_object *server);

/* Conn slab arena. Owns http_connection_t slot memory for every live
 * conn AND the doubly-linked alive list. Lifetime tied to the
 * refcounted C-state — slot memory stays valid until the last conn
 * destroy returns its slot. Defined in http_server_class.c. */
struct conn_arena_s;
typedef struct conn_arena_s conn_arena_t;
conn_arena_t *http_server_arena(http_server_object *server);

/* Hot-path slices binder. Called by http_connection_spawn after
 * http_connection_create has obtained a slot via http_server_arena —
 * wires up counter/view/log_state pointers so subsequent inline
 * bumps in http_connection.c don't need NULL checks. */
struct _http_connection_t;   /* fwd from src/core/http_connection.h */
void http_server_bind_connection(http_server_object *server,
                                 struct _http_connection_t *conn);

/* Refcount on the C-state. PHP wrapper holds 1; each live conn that
 * stores a back-pointer in conn->server holds 1. Last release frees
 * the C-state struct itself (pemalloc-backed). Per-worker, no atomics. */
void http_server_addref(http_server_object *server);
void http_server_release(http_server_object *server);

typedef struct http_server_counters_s http_server_counters_t;

/* TLS handshake telemetry hooks. Out-of-line because a handshake happens
 * once per connection and none of this is on the per-request path;
 * on_tls_io is inline for the opposite reason. All three are safe with
 * counters == NULL. */
void http_server_on_tls_handshake_done(http_server_counters_t *counters,
                                       uint64_t duration_ns,
                                       bool resumed);
void http_server_on_tls_handshake_failed(http_server_counters_t *counters);

/* Post-handshake kTLS probe. tx / rx are independent — the kernel may
 * offload one direction but not the other. */
void http_server_on_tls_ktls(http_server_counters_t *counters,
                             bool tx_active, bool rx_active);

/* Parser-error hook. Called once per RFC-compliant 4xx parse-error
 * response built in http_connection_emit_parse_error. */
void http_server_on_parse_error(http_server_counters_t *counters, int status_code);

/* H3 dispatch needs the handler fcall + the server scope but lives in
 * src/http3/ where http_server_object's layout is opaque. Two pinpoint
 * getters are clearer than exposing the whole struct. */
HashTable          *http_server_get_protocol_handlers(http_server_object *server);
zend_async_scope_t *http_server_get_scope            (http_server_object *server);

/* Resolve the core server object from its PHP wrapper (the create_object stash).
 * The wrapper layout is private to http_server_class.c, so this is the public
 * way to reach the core from another TU. */
http_server_object *http_server_object_from_zend(zend_object *obj);

/* Live HttpServerConfig the server was constructed with. The returned
 * pointer is non-owning and stays valid for the server's lifetime —
 * the config object's zval is held inside http_server_object. */
http_server_config_t *http_server_get_config         (http_server_object *server);
/* The server's rate limit rules and buckets, NULL when it has none
 * (core/rate_limit_php.h). */
struct http_rate_limits_s *http_server_rate_limits(const http_server_object *server);

/* This server's room hub (room_hub_t*, void so this header need not pull in
 * room/room_hub.h). Non-owning. NULL until something asks for one — start(), or
 * an explicit enableRooms()/room() before it. */
void *http_server_get_topic_hub(http_server_object *server);

/* The same hub, created on demand — what lets a room be minted before start().
 * A worker clone never mints one: it returns whatever it inherited from the
 * parent, NULL included. */
void *http_server_topic_hub_ensure(http_server_object *server);

/* Between start() and stop(). The room layer refuses to create a hub on a
 * running server, where the workers would never see it. */
bool http_server_is_running(const http_server_object *server);

/* Embedded per-server log_state (PLAN_LOG.md). Long-lived structures
 * (http_connection_t, http3_connection_t, mp_processor_t) cache the
 * result at create time. Returns &http_log_state_default for NULL. */
struct http_log_state *http_server_get_log_state(http_server_object *server);

/* Post a non-wire reactor op (H3 stream-slot release) onto the worker's ordered
 * reverse-path retry FIFO — shared with response wires so it can never overtake
 * a still-parked wire of the same stream, and never busy-spins the worker.
 * Retries until accepted or the pool is gone. Returns false only if no retry
 * timer can be armed, so the caller can fall back. Worker thread only. */
bool http_worker_reactor_post_release(int reactor, void (*fn)(void *arg), void *arg);

/* Admission-reject predicate. True when the server is overloaded and
 * the caller should short-circuit the request (H1: 503, H2:
 * RST_STREAM REFUSED_STREAM). Returns false if server is NULL or
 * admission is disabled (max_inflight_requests == 0). Hot-path —
 * memory-load only, no locks, no syscalls. */
bool http_server_should_shed_request(const http_server_object *server);

/* http_server_on_request_shed migrated to inline (counters slice). */

/*
 * Graceful connection-drain hooks. Implemented in http_server_class.c
 * where the server_object struct is visible; called from the HTTP/1
 * response-dispose + HTTP/2 commit paths. Both are safe with
 * server == NULL (return false / no-op).
 */

/* Central predicate. Returns true if the connection must close after
 * its current response / stream commit. Implements the pull-model
 * drain logic end-to-end:
 *   1. Proactive: if max_connection_age configured and the connection
 *      has crossed its stamped drain_not_before_ns, flip drain_pending
 *      and bump connections_drained_proactive_total.
 *   2. Reactive: if server->drain_epoch_current advanced past
 *      conn->drain_epoch_seen, flip drain_pending with per-connection
 *      spread-jitter offset (tightening earlier proactive time if the
 *      reactive candidate is sooner) and bump
 *      connections_drained_reactive_total.
 *   3. Return drain_pending && now >= drain_not_before_ns — honours
 *      the spread window.
 *
 * Called at every response-commit point; must be O(1) and inlined-
 * friendly (plain field reads, one hrtime call). */
bool http_server_should_drain_now(http_server_object *server,
                                  http_connection_t *conn,
                                  uint64_t now_ns);

/* Generic pull-model drain decision. Same semantics as
 * should_drain_now but takes drain state by value and returns the
 * updated state in a struct, so callers whose flags live in bit-fields
 * (cannot have addresses taken) can write the updated values back
 * field-by-field. HTTP/3 reuses this from its own http3_connection_t. */
typedef struct {
    bool     should_drain;        /* return: caller must drain now */
    bool     drain_pending;       /* updated: write back to caller's field */
    uint64_t drain_not_before_ns; /* updated */
    uint64_t drain_epoch_seen;    /* updated */
} http_server_drain_eval_t;

http_server_drain_eval_t http_server_drain_evaluate(http_server_object *server,
                                                    bool drain_pending,
                                                    uint64_t drain_not_before_ns,
                                                    uint64_t drain_epoch_seen,
                                                    uint64_t now_ns);

/* Fired from inside http_server_pause_listeners when its
 * drain_connections argument is true (CoDel trip / hard-cap
 * transition). Bumps drain_epoch_current modulo the cooldown window;
 * if suppressed by cooldown, increments
 * drain_events_cooldown_blocked_total instead so operators can tune. */
void http_server_trigger_drain(http_server_object *server);

/* Accessor — lets http_connection.c stamp drain_not_before_ns at
 * accept time without seeing the http_server_object layout. Returns 0
 * when proactive age-drain is disabled or server is NULL. */
uint64_t http_server_get_max_connection_age_ns(const http_server_object *server);

/* Configured max concurrent connections (0 = unlimited). The HTTP/3
 * listener uses it as a per-listener admission cap, the QUIC analogue of
 * the TCP active_connections hard-cap. */
int http_server_get_max_connections(const http_server_object *server);

/* Pre-rendered Alt-Svc header value (RFC 7838). NULL when no
 * H3 listener is configured or PHP_HTTP3_DISABLE_ALT_SVC is set.
 * Returned string is owned by the server, not refcount-borrowed. */
zend_string *http_server_get_alt_svc_value(const http_server_object *server);

/* Set the Alt-Svc header on the response zval iff the handler
 * has not already set one. Called from H1 dispose + H2 commit; H3
 * itself does not advertise Alt-Svc (the client is already on H3). */
void http_response_set_alt_svc_if_unset(zend_object *obj,
                                        const char *value, size_t valuelen);

/* Per-wire-event drain counter bumps migrated to inline (counters slice). */

/*
 * Streaming response — binary interface (vtable) that protocol
 * strategies install on an HttpResponse object so HttpResponse::write()
 * can route chunks without either side seeing the other's layout.
 *
 * HTTP/2 + HTTP/3 plug in stream-aware impls at dispatch time; HTTP/1
 * could later plug in a chunked-transfer-encoder. response.c stays
 * protocol-agnostic — it just consults these hooks.
 */
typedef enum {
    HTTP_STREAM_APPEND_OK             =  0,  /* enqueued, under threshold */
    HTTP_STREAM_APPEND_BACKPRESSURE   =  1,  /* enqueued, over cap — suspend */
    HTTP_STREAM_APPEND_STREAM_DEAD    = -1   /* peer RST / conn closed */
} http_stream_append_result_t;

typedef struct http_response_stream_ops_t http_response_stream_ops_t;
struct http_response_stream_ops_t {
    /* Append a chunk (caller already bumped its refcount). Returns
     * one of http_stream_append_result_t. The op itself knows the
     * threshold (it lives in the context), so write() doesn't need
     * to see server config.
     *
     * `nonblocking` forbids suspending the calling coroutine: a transport
     * that would have parked returns HTTP_STREAM_APPEND_BACKPRESSURE
     * INSTEAD, having queued nothing and committed nothing, so the caller
     * may offer the same chunk again. Deciding inside the op is what makes
     * that atomic — a predicate consulted beforehand answers about a moment
     * that has already passed. */
    int     (*append_chunk)(void *ctx, zend_string *chunk, bool nonblocking);

    /* Advisory, non-blocking: true when append_chunk would accept a
     * chunk without suspending the handler (the per-stream staging
     * buffer has room). Backs HttpResponse::sendable(). MAY be NULL —
     * protocols without a userspace staging ring (HTTP/1, paced by the
     * kernel socket buffer) leave it NULL and sendable() reports true. */
    bool    (*sendable)(void *ctx);
    /* REQUIRED of any op whose append_chunk can answer
     * HTTP_STREAM_APPEND_BACKPRESSURE: the compressing wrapper reads it to
     * decide whether it may feed the encoder, and an encoder cannot be
     * un-fed. A NULL slot therefore promises "this transport never refuses",
     * and a transport that refuses anyway loses the bytes of a flushed
     * block on every refusal. */

    /* True while output is still possible: the peer has not gone and the
     * transport can still carry bytes. Every input is a one-way latch, so a
     * false answer never turns true again — which is what separates this from
     * sendable(), whose answer swings with queue depth. Backs
     * HttpResponse::isWritable(). MAY be NULL — the response state alone then
     * decides. */
    bool    (*is_alive)(void *ctx);

    /* Mark stream ended. After all queued chunks drain, the data
     * provider emits EOF (plus trailer HEADERS frame if set).
     * Idempotent. */
    void    (*mark_ended)(void *ctx);

    /* End the stream as FAILED, so the peer can tell a body that stopped from
     * a body that finished. HTTP/1 writes no terminating chunk and drops
     * keep-alive, HTTP/2 sends RST_STREAM, HTTP/3 resets the write side, the
     * pool worker posts an abort down its wire.
     *
     * `error_code` is the protocol's own reset code and is not portable
     * between them: the HTTP/2 and HTTP/3 registries number the same
     * conditions differently, and HTTP/1 has no field to put one in. A
     * negative value asks for the transport's own default, which is its
     * INTERNAL_ERROR.
     *
     * Emits no body bytes, no terminator and no trailers. Idempotent, and a
     * no-op once mark_ended has run — whichever finisher comes first decides
     * what the peer sees.
     *
     * Answers false when the transport has not put a byte of this response on
     * the wire yet, and has therefore failed nothing: sseStart() commits the
     * response object without committing the stream, and every transport
     * commits an empty one lazily instead. The caller then owes the peer that
     * empty response rather than a connection that merely stops.
     *
     * After a true answer append_chunk gives HTTP_STREAM_APPEND_STREAM_DEAD,
     * is_alive and sendable answer false, and mark_ended does nothing.
     *
     * MAY be NULL — the transport cannot fail a stream in protocol, and the
     * caller is left with the clean end as the closest thing to the truth its
     * wire can carry. Every transport here implements it; a NULL slot is a
     * claim that some future one cannot, not a shortcut. */
    bool    (*abort)(void *ctx, int64_t error_code);

    /* Wait until append_chunk would accept a chunk, and report whether it
     * would. `timeout_ms` of 0 means the transport's own write deadline.
     * Each transport keeps what its internal wait already does — its
     * deadline, its re-pump of the drain, its wake source — which a wait
     * assembled at the PHP boundary would drop. MAY be NULL: the caller
     * then falls back to get_wait_event, and a transport with neither
     * cannot be waited on at all. */
    bool    (*wait_writable)(void *ctx, uint32_t timeout_ms);

    /* Lazily-created trigger event the handler awaits on under
     * backpressure. Fired by the drain side when the queue drops
     * below threshold. Returns NULL only on alloc failure — callers
     * must NULL-check. */
    zend_async_event_t *(*get_wait_event)(void *ctx);
    /* Optional: whether a first nonblocking offer has handed headers to the
     * transport. False permits rolling back an unaccepted first commit. */
    bool (*is_started)(void *ctx);

    /* Protocol-owned static-file body delivery.
     *
     * Preconditions:
     *  - response_obj already has status code and headers set
     *    (Content-Type, Content-Length, ETag, Last-Modified,
     *    Content-Range, Content-Encoding, Vary, Cache-Control,
     *    extra headers, Connection — caller's responsibility). The
     *    op MUST NOT auto-add Content-Length; whatever the caller
     *    placed on response_obj is what goes on the wire.
     *  - file_io, when non-NULL, is an ALREADY-OPEN async file io
     *    handle (post-OPEN, post-STAT). Ownership transfers to the
     *    op: it disposes file_io on completion (success or failure).
     *  - body_offset / body_length define the slice to send. For
     *    HEAD, 304 and small error responses the caller passes
     *    head_only=true; the op writes only the head. file_io is
     *    still owned and disposed in that case.
     *  - file_io == NULL is allowed and means "no separate body
     *    source". Any inline body the caller put on response_obj
     *    (small 4xx/5xx text, etc.) is emitted as part of the head
     *    write. body_offset / body_length / head_only are then
     *    ignored. This is how short error pages travel through the
     *    same path without re-introducing H1 specifics in the
     *    static handler.
     *
     * The op fires on_done(user, status) exactly once after the head
     * (and body, if any) has been pushed onto the wire and any
     * underlying drain has settled. status==0 means success; non-zero
     * means abort (peer reset / write error). Returns 0 on synchronous
     * accept of the request. Non-zero return means the op could not
     * be initiated and on_done WILL NOT fire — in that case the
     * caller still owns file_io and must dispose it.
     *
     * Implemented by HTTP/1 today. H2 / H3 strategies leave this NULL
     * pending follow-up plumbing through their stream machinery. */
    int     (*send_static_response)(void *ctx,
                                    zend_object *response_obj,
                                    zend_async_io_t *file_io,
                                    uint64_t body_offset,
                                    uint64_t body_length,
                                    bool head_only,
                                    void (*on_done)(void *user, int status),
                                    void *user);
};

/* Install the streaming vtable + ctx on a response object. The
 * protocol strategy calls this once at dispatch; write() reads it. */
void  http_response_install_stream_ops(zend_object *response_obj,
                                       const http_response_stream_ops_t *ops,
                                       void *ctx);

/* Public counters sub-struct — every write-mostly hot-path counter the
 * server tracks. Embedded inside http_server_object (which stays opaque)
 * so call sites in other TUs can bump fields directly via the inline
 * helpers below — no function call, no NULL check.
 *
 * Connections cache &server->counters (or &http_server_counters_dummy
 * for unsupervised conns) at create time, so the hot path is one load +
 * one inc/add. Adding a new counter here breaks ABI for dependent TUs
 * (rebuild required) — the tradeoff for inline access on hot paths.
 *
 * NOT for stateful counters with side-effects (CoDel sample aggregator,
 * parse-error switch) — those stay behind opaque fns. The request-timing group
 * is here because a pool has to sum it (#169). */
typedef struct http_server_counters_s {
    /* Streaming response */
    uint64_t streaming_responses_total;
    uint64_t stream_send_calls_total;
    uint64_t stream_bytes_sent_total;
    uint64_t stream_send_backpressure_events_total;

    /* STREAM_* wires dropped after the sink's bounded retry (stream aborted) */
    uint64_t worker_wire_dropped_total;

    /* HTTP/2 stream-level. h2_streams_active is a gauge (++/--);
     * h2_ping_rtt_ns is the latest sample (overwrite). */
    uint64_t h2_streams_active;
    uint64_t h2_streams_opened_total;
    uint64_t h2_streams_reset_by_peer_total;
    uint64_t h2_streams_refused_total;
    uint64_t h2_goaway_recv_total;
    uint64_t h2_goaway_sent_total;
    uint64_t h2_data_recv_bytes_total;
    uint64_t h2_data_sent_bytes_total;
    uint64_t h2_ping_rtt_ns;

    /* H1 / H3 wire-event drain bumps */
    uint64_t h1_connection_close_sent_total;
    uint64_t h3_goaway_sent_total;

    /* Admission-reject (overload shedding) */
    uint64_t requests_shed_total;

    /* Request lifetime gauge (++ on dispatch, -- on dispose). uint64_t, not
     * size_t: the cross-worker aggregate walks this struct as 64-bit words, and
     * a 4-byte field on a 32-bit target would shift every counter after it. */
    uint64_t active_requests;

    /* TLS bytes — fed per IO-iter from the TLS state machine */
    uint64_t tls_bytes_plaintext_in_total;
    uint64_t tls_bytes_plaintext_out_total;
    uint64_t tls_bytes_ciphertext_in_total;
    uint64_t tls_bytes_ciphertext_out_total;

    /* Per-request bump kept on the write-mostly slice so the inline
     * http_server_count_request() helper hits one cache line shared with
     * the rest of the hot counters. Read by getStats / __debugInfo. */
    uint64_t total_requests;

    /* Final response status class, bumped exactly once per served request
     * alongside total_requests (see http_server_count_request). Every
     * request lands in one status/no-status bucket; the five sum to total_requests. */
    uint64_t responses_2xx_total;
    uint64_t responses_3xx_total;
    uint64_t responses_4xx_total;
    uint64_t responses_5xx_total;

    /* Responses disowned mid-body by abort() or by an uncaught exception.
     * Overlaps the four buckets rather than joining them: the status counted
     * above is the one the peer was told. */
    uint64_t responses_aborted_total;
    /* A pooled request ended before any HTTP status was confirmed. The five
     * disjoint status/no-status buckets reconcile with total_requests. */
    uint64_t responses_undelivered_total;

    /* Active-connection gauge split by negotiated protocol (++ once the
     * protocol is detected / on H3 conn open, -- at conn close). Sum of
     * the three tracks the protocol-agnostic active_connections. */
    uint64_t conns_active_h1;
    uint64_t conns_active_h2;
    uint64_t conns_active_h3;

    /* Log records this thread could not hand to a sink — its ring was full (a
     * burst outran the writer) or the write failed. Counted per producer thread
     * so a dropped record is attributed to whoever produced it. Silently losing
     * log lines is exactly what an operator must be able to see. */
    uint64_t log_records_dropped_total;

    /* StaticHandler hard-zero hits — bumped on every successful
     * dispatch into the no-coroutine FSM (open → stat → headers →
     * sendfile → close, bypassing the PHP coroutine entirely). The
     * counter shows the cache-friendly fast path's hit rate. */
    uint64_t static_zero_coroutine_total;

    /* Open-file cache hit/miss (issue #13 §5a follow-up). Bumped from
     * http_static_cache_lookup — hits skip the realpath() walk in the
     * static pre-flight; misses go on to validate via realpath and
     * (on success) insert the resolved entry. Both freshly-loaded
     * paths and TTL-evicted re-lookups count as misses. */
    uint64_t static_cache_hits_total;
    uint64_t static_cache_misses_total;

    /* Request timings — keep these four adjacent so the hot sample aggregator
     * writes within a few cache lines. One group: every sample updates
     * sojourn_sum + service_sum + sojourn_samples, and may raise sojourn_max.
     * service_samples is collapsed into sojourn_samples — each sample carries
     * both sojourn and service, so the counts are identical. */
    uint64_t sojourn_sum_ns;
    uint64_t service_sum_ns;
    uint64_t sojourn_samples;
    uint64_t sojourn_max_ns;

    /* Connection gauge (++ at accept, -- at close). The protocol split above
     * starts only once ALPN or the preface has answered, so this is the count
     * the hard cap and the pause hysteresis read. */
    uint64_t active_connections;

    /* Backpressure. pause_count_total counts every pause, whatever raised it;
     * codel_trips_total counts the subset CoDel raised. paused_total_ns is the
     * time already spent paused — the current pause is added at resume, so a
     * reader sees it only once the listeners are back. */
    uint64_t pause_count_total;
    uint64_t codel_trips_total;
    uint64_t paused_total_ns;
    /* Connections answered 503 by the hard-cap safety net in the accept
     * callback. A paused listener accepts nothing, so a nonzero count is a
     * pause that did not hold. accept_errors_total counts accepts the reactor
     * reported as failed. */
    uint64_t accepts_refused_at_cap_total;
    uint64_t accept_errors_total;

    /* The sum and the count are separate fields because the mean is taken after
     * the pool is summed: averaging per-worker averages weights a quiet worker
     * like a busy one. */
    uint64_t tls_handshakes_total;
    uint64_t tls_handshake_failures_total;
    uint64_t tls_handshake_ns_sum;
    uint64_t tls_handshake_ns_count;
    uint64_t tls_resumed_total;
    uint64_t tls_ktls_tx_total;   /* handshakes where kTLS TX engaged */
    uint64_t tls_ktls_rx_total;   /* handshakes where kTLS RX engaged */

    /* parse_errors_4xx_total is the sum of the per-status fields beside it. */
    uint64_t parse_errors_4xx_total;
    uint64_t parse_errors_400_total;
    uint64_t parse_errors_413_total;
    uint64_t parse_errors_414_total;
    uint64_t parse_errors_431_total;
    uint64_t parse_errors_503_total;

    /* Request rate limit. rate_limited counts requests refused (each is also a
     * response: 429, or a gRPC 200 with grpc-status 8); evictions counts
     * buckets a new client took from another when its four slots were full. */
    uint64_t requests_rate_limited_total;
    uint64_t requests_rate_limit_evictions_total;

    /* Connection drain. The two events count sweeps, the two connections count
     * what the sweeps closed, and force_closed counts a deadline that ran out
     * with the connection still open. */
    uint64_t drain_events_reactive_total;
    uint64_t drain_events_cooldown_blocked_total;
    uint64_t connections_drained_reactive_total;
    uint64_t connections_drained_proactive_total;
    uint64_t connections_force_closed_total;
} http_server_counters_t;

/* Counter field table. One row per field of http_server_counters_t; it drives
 * getStats()'s array, the cross-worker aggregate and the reset, so a new
 * counter is declared above and listed here — not hand-copied into three
 * more switch/append blocks that quietly drift apart.
 *
 * `kind` is how the value combines across workers, and — the part that is easy
 * to get wrong — what happens to it when a worker dies:
 *
 *   SUM   — a monotonic total. Sums across workers, and a retiring worker's
 *           value is folded into the registry's retired accumulator: a total
 *           must never go backwards just because the pool reloaded.
 *   GAUGE — a currently-active count. Sums across LIVE workers only; a dead
 *           worker holds no open connections and no in-flight requests, so
 *           carrying its last value forward would strand a phantom.
 *   MAX    — a peak that happened. Summing it is meaningless, so it is the
 *           maximum across workers, and a retiring worker's peak is folded
 *           into the retired accumulator the way a total is: the event did
 *           occur, and a peak that drops on a reload never happened.
 *   LATEST — the most recent sample of something that varies, an RTT. Also
 *           taken as a maximum across live workers, because summing is
 *           meaningless, but a dead worker's sample is stale and is dropped
 *           with it.
 *
 * A _Static_assert in stats_registry.c fails the build if the struct grows a
 * field this table misses, or if a field stops being a 64-bit word. */
#define HTTP_COUNTER_SUM    0
#define HTTP_COUNTER_GAUGE  1
#define HTTP_COUNTER_MAX    2
#define HTTP_COUNTER_LATEST 3

#define HTTP_SERVER_COUNTER_TABLE(X)                        \
    X(streaming_responses_total,             SUM)           \
    X(stream_send_calls_total,               SUM)           \
    X(stream_bytes_sent_total,               SUM)           \
    X(stream_send_backpressure_events_total, SUM)           \
    X(worker_wire_dropped_total,             SUM)           \
    X(h2_streams_active,                     GAUGE)         \
    X(h2_streams_opened_total,               SUM)           \
    X(h2_streams_reset_by_peer_total,        SUM)           \
    X(h2_streams_refused_total,              SUM)           \
    X(h2_goaway_recv_total,                  SUM)           \
    X(h2_goaway_sent_total,                  SUM)           \
    X(h2_data_recv_bytes_total,              SUM)           \
    X(h2_data_sent_bytes_total,              SUM)           \
    X(h2_ping_rtt_ns,                        LATEST)        \
    X(h1_connection_close_sent_total,        SUM)           \
    X(h3_goaway_sent_total,                  SUM)           \
    X(requests_shed_total,                   SUM)           \
    X(active_requests,                       GAUGE)         \
    X(tls_bytes_plaintext_in_total,          SUM)           \
    X(tls_bytes_plaintext_out_total,         SUM)           \
    X(tls_bytes_ciphertext_in_total,         SUM)           \
    X(tls_bytes_ciphertext_out_total,        SUM)           \
    X(total_requests,                        SUM)           \
    X(responses_2xx_total,                   SUM)           \
    X(responses_undelivered_total,           SUM)           \
    X(responses_3xx_total,                   SUM)           \
    X(responses_4xx_total,                   SUM)           \
    X(responses_5xx_total,                   SUM)           \
    X(responses_aborted_total,               SUM)           \
    X(conns_active_h1,                       GAUGE)         \
    X(conns_active_h2,                       GAUGE)         \
    X(conns_active_h3,                       GAUGE)         \
    X(log_records_dropped_total,             SUM)           \
    X(static_zero_coroutine_total,           SUM)           \
    X(static_cache_hits_total,               SUM)           \
    X(static_cache_misses_total,             SUM)           \
    X(sojourn_sum_ns,                        SUM)           \
    X(service_sum_ns,                        SUM)           \
    X(sojourn_samples,                       SUM)           \
    X(sojourn_max_ns,                        MAX)            \
    X(active_connections,                    GAUGE)          \
    X(pause_count_total,                     SUM)            \
    X(codel_trips_total,                     SUM)            \
    X(paused_total_ns,                       SUM)            \
    X(accepts_refused_at_cap_total,          SUM)            \
    X(accept_errors_total,                   SUM)            \
    X(tls_handshakes_total,                  SUM)            \
    X(tls_handshake_failures_total,          SUM)            \
    X(tls_handshake_ns_sum,                  SUM)            \
    X(tls_handshake_ns_count,                SUM)            \
    X(tls_resumed_total,                     SUM)            \
    X(tls_ktls_tx_total,                     SUM)            \
    X(tls_ktls_rx_total,                     SUM)            \
    X(parse_errors_4xx_total,                SUM)            \
    X(parse_errors_400_total,                SUM)            \
    X(parse_errors_413_total,                SUM)            \
    X(parse_errors_414_total,                SUM)            \
    X(parse_errors_431_total,                SUM)            \
    X(parse_errors_503_total,                SUM)            \
    X(requests_rate_limited_total,           SUM)            \
    X(requests_rate_limit_evictions_total,   SUM)            \
    X(drain_events_reactive_total,           SUM)            \
    X(drain_events_cooldown_blocked_total,   SUM)            \
    X(connections_drained_reactive_total,    SUM)            \
    X(connections_drained_proactive_total,   SUM)            \
    X(connections_force_closed_total,        SUM)

/* Read-mostly config snapshot. Same embedded-pointer pattern: each conn
 * caches &server->view (or &http_server_view_default) at create time.
 * Fields are populated at server start() — getter calls become a single
 * load with no branches. */
typedef struct {
    uint32_t protocol_mask;              /* HTTP_PROTO_MASK_ALL by default */
    uint32_t write_timeout_s;            /* seconds; 0 = disabled */
    uint32_t stream_write_buffer_bytes;  /* per-stream queue cap */
    uint64_t drain_epoch_current;        /* read on every conn create */
    uint32_t http3_idle_timeout_ms;
    uint32_t http3_stream_window_bytes;
    uint32_t http3_max_concurrent_streams;
    uint32_t http3_peer_connection_budget;
    uint32_t http3_socket_buffer_bytes;
    uint32_t tls_buffer_bytes;           /* CT-out BIO ring size (#29) */
    bool     http3_alt_svc_enabled;
    bool     http3_pacing;               /* QUIC send pacing — opt-in (#59) */
    bool     request_scope;              /* Per-request child scope (default on) */
    bool     telemetry_enabled;          /* W3C trace context ingestion */
    bool     body_streaming_enabled;     /* Issue #26 */
    bool     ignore_user_abort;          /* #454: setIgnoreUserAbort() */
    /* Hot-path gate: true iff per-request hrtime stamps (enqueue_ns /
     * start_ns / end_ns) are needed by an active consumer (CoDel or
     * telemetry). Set once at start(); the H1/H2/H3 hot paths read it
     * via the inline http_server_sample_stamps_enabled() below. */
    bool     sample_stamps_enabled;
} http_server_view_t;

/* Process-wide fallback objects. Used when a connection has no owning
 * server (unsupervised conn in tests, or after http_server_free clears
 * the back-pointer). Defined in http_server_class.c. The dummy counters
 * is write-mostly garbage; the default view holds the same defaults
 * a fresh server would expose pre-start(). */
extern http_server_counters_t http_server_counters_dummy;
extern const http_server_view_t http_server_view_default;

/* Pointer into the embedded counters slice. Retained for callers that
 * still reach through the server pointer; new code should use
 * conn->counters / session->counters directly. Both fall back to
 * the dummy / default object when server is NULL. */
http_server_counters_t *http_server_counters(http_server_object *server);
const http_server_view_t *http_server_view(const http_server_object *server);

/* Legacy config getters — thin inlines over http_server_view() so old
 * callers compile without churn. New code should pass conn->view. */
static inline uint32_t http_server_get_protocol_mask(const http_server_object *server) {
    return http_server_view(server)->protocol_mask;
}

static inline uint32_t http_server_get_write_timeout_s(const http_server_object *server) {
    return http_server_view(server)->write_timeout_s;
}

static inline uint32_t http_server_get_stream_write_buffer_bytes(const http_server_object *server) {
    return http_server_view(server)->stream_write_buffer_bytes;
}

static inline uint64_t http_server_get_drain_epoch_current(const http_server_object *server) {
    return http_server_view(server)->drain_epoch_current;
}

static inline uint32_t http_server_get_http3_idle_timeout_ms(const http_server_object *server) {
    return http_server_view(server)->http3_idle_timeout_ms;
}

static inline uint32_t http_server_get_http3_stream_window_bytes(const http_server_object *server) {
    return http_server_view(server)->http3_stream_window_bytes;
}

static inline uint32_t http_server_get_http3_max_concurrent_streams(const http_server_object *server) {
    return http_server_view(server)->http3_max_concurrent_streams;
}

static inline uint32_t http_server_get_http3_peer_connection_budget(const http_server_object *server) {
    return http_server_view(server)->http3_peer_connection_budget;
}

static inline uint32_t http_server_get_http3_socket_buffer_bytes(const http_server_object *server) {
    return http_server_view(server)->http3_socket_buffer_bytes;
}

static inline uint32_t http_server_get_tls_buffer_bytes(const http_server_object *server) {
    return http_server_view(server)->tls_buffer_bytes;
}

static inline bool http_server_get_http3_alt_svc_enabled(const http_server_object *server) {
    return http_server_view(server)->http3_alt_svc_enabled;
}

static inline bool http_server_get_http3_pacing(const http_server_object *server) {
    return http_server_view(server)->http3_pacing;
}

/* Hot-path increments, inlined at the call site. The pointer is never
 * NULL: callers cache it from conn->counters (which falls back to the
 * dummy) at create time. */
static zend_always_inline void http_server_on_streaming_response_started(http_server_counters_t *c)
{
    c->streaming_responses_total++;
}

static zend_always_inline void http_server_on_stream_send(http_server_counters_t *c, size_t bytes)
{
    c->stream_send_calls_total++;
    c->stream_bytes_sent_total += bytes;
}

static zend_always_inline void http_server_on_stream_backpressure(http_server_counters_t *c)
{
    c->stream_send_backpressure_events_total++;
}

static zend_always_inline void http_server_on_worker_wire_dropped(http_server_counters_t *c)
{
    c->worker_wire_dropped_total++;
}

static zend_always_inline void http_server_on_static_zero_coroutine(http_server_counters_t *c)
{
    c->static_zero_coroutine_total++;
}

static zend_always_inline void http_server_on_static_cache_hit(http_server_counters_t *c)
{
    c->static_cache_hits_total++;
}

static zend_always_inline void http_server_on_static_cache_miss(http_server_counters_t *c)
{
    c->static_cache_misses_total++;
}

static zend_always_inline void http_server_on_h2_stream_opened(http_server_counters_t *c)
{
    c->h2_streams_active++;
    c->h2_streams_opened_total++;
}

static zend_always_inline void http_server_on_h2_stream_closed(http_server_counters_t *c)
{
    if (c->h2_streams_active > 0) c->h2_streams_active--;
}

static zend_always_inline void http_server_on_h2_ping_rtt(http_server_counters_t *c, uint64_t rtt_ns)
{
    c->h2_ping_rtt_ns = rtt_ns;
}

static zend_always_inline void http_server_on_h2_stream_reset_by_peer(http_server_counters_t *c)
{
    c->h2_streams_reset_by_peer_total++;
}

static zend_always_inline void http_server_on_h2_goaway_recv(http_server_counters_t *c)
{
    c->h2_goaway_recv_total++;
}

static zend_always_inline void http_server_on_h2_goaway_sent(http_server_counters_t *c)
{
    c->h2_goaway_sent_total++;
}

static zend_always_inline void http_server_on_h2_data_recv(http_server_counters_t *c, size_t bytes)
{
    c->h2_data_recv_bytes_total += bytes;
}

static zend_always_inline void http_server_on_h2_data_sent(http_server_counters_t *c, size_t bytes)
{
    c->h2_data_sent_bytes_total += bytes;
}

static zend_always_inline void http_server_on_h1_connection_close_sent(http_server_counters_t *c)
{
    c->h1_connection_close_sent_total++;
}

static zend_always_inline void http_server_on_h3_goaway_sent(http_server_counters_t *c)
{
    c->h3_goaway_sent_total++;
}

static zend_always_inline void http_server_on_request_dispatch(http_server_counters_t *c)
{
    c->active_requests++;
}

static zend_always_inline void http_server_on_request_dispose(http_server_counters_t *c)
{
    if (c->active_requests > 0) c->active_requests--;
}

static zend_always_inline void http_server_on_request_shed(http_server_counters_t *c, bool is_h2)
{
    c->requests_shed_total++;

    if (is_h2) c->h2_streams_refused_total++;
}

static zend_always_inline void http_server_on_tls_io(http_server_counters_t *c,
        size_t plaintext_in, size_t plaintext_out,
        size_t ciphertext_in, size_t ciphertext_out)
{
    c->tls_bytes_plaintext_in_total   += plaintext_in;
    c->tls_bytes_plaintext_out_total  += plaintext_out;
    c->tls_bytes_ciphertext_in_total  += ciphertext_in;
    c->tls_bytes_ciphertext_out_total += ciphertext_out;
}

/* Relaxed 64-bit load (one writer per counter): bars a compiler tear/reload of
 * a cross-thread read. MSVC lacks __atomic_*; an aligned volatile load is one MOV. */
static zend_always_inline uint64_t http_relaxed_load_u64(const uint64_t *p)
{
#if defined(_MSC_VER)
    return *(const volatile uint64_t *)p;
#else
    return __atomic_load_n(p, __ATOMIC_RELAXED);
#endif
}

/* Cheap per-request counter bump. Split out of on_request_sample so the
 * H1/H2/H3 hot paths can keep counting requests even when
 * sample_stamps_enabled is false and the full sojourn/service sample is
 * skipped. Caller passes its cached counters slice (conn->counters) —
 * never NULL, falls back to http_server_counters_dummy. */
static zend_always_inline void http_server_count_request(http_server_counters_t *c, int status)
{
    c->total_requests++;

    /* Classify into exactly one bucket so the four reconcile with
     * total_requests. Anything below 300 (incl. an unset/0 status, which
     * the wire normalises to 200) counts as 2xx. */
    if (status >= 500) {
        c->responses_5xx_total++;
    } else if (status >= 400) {
        c->responses_4xx_total++;
    } else if (status >= 300) {
        c->responses_3xx_total++;
    } else {
        c->responses_2xx_total++;
    }
}

/* Active-connection gauge, split by negotiated protocol. inc fires once
 * the protocol is known (ALPN / H3 open); dec fires at connection close.
 * The caller passes the SAME protocol to both — an H1 connection that
 * upgrades to WebSocket maps back to h1 so the gauge stays balanced. */
static zend_always_inline void http_server_conn_active_inc(http_server_counters_t *c,
                                                           http_protocol_type_t proto)
{
    switch (proto) {
        case HTTP_PROTOCOL_HTTP1: c->conns_active_h1++; break;
        case HTTP_PROTOCOL_HTTP2: c->conns_active_h2++; break;
        case HTTP_PROTOCOL_HTTP3: c->conns_active_h3++; break;
        default: break;
    }
}

static zend_always_inline void http_server_conn_active_dec(http_server_counters_t *c,
                                                           http_protocol_type_t proto)
{
    switch (proto) {
        case HTTP_PROTOCOL_HTTP1: if (c->conns_active_h1) { c->conns_active_h1--; } break;
        case HTTP_PROTOCOL_HTTP2: if (c->conns_active_h2) { c->conns_active_h2--; } break;
        case HTTP_PROTOCOL_HTTP3: if (c->conns_active_h3) { c->conns_active_h3--; } break;
        default: break;
    }
}

/* Classify a completed request exactly once: bump the counters with the
 * response's FINAL status and, when an access sink admits it, emit the access
 * record. Every H1/H2/H3/pool teardown routes through this instead of counting
 * at its handler-coroutine entry tail, which is why a sendFile is reported
 * with the status the engine stamped (206/304/416/...) and not the handler's
 * default 200. `counters` is never NULL (dummy fallback); `log_state` may be
 * NULL or the OFF default a reactor thread carries, and then it only counts. */
void http_request_telemetry(http_request_t *request, zend_object *response_obj,
                          http_server_counters_t *counters,
                          struct http_log_state *log_state);

/* True iff per-request hrtime stamps (enqueue_ns/start_ns/end_ns) are
 * needed by an active consumer (CoDel or telemetry). Hot-path stamp
 * sites gate on this — false skips three zend_hrtime() calls per
 * request. Caller passes its cached view slice (conn->view) — never
 * NULL, falls back to http_server_view_default. */
static zend_always_inline bool http_server_sample_stamps_enabled(const http_server_view_t *v)
{
    return v->sample_stamps_enabled;
}

/* Coarse monotonic clock for long-window decisions (drain age,
 * watchdog deadline, pause duration). ~5ns vs ~25ns for the high-res
 * zend_hrtime path because CLOCK_MONOTONIC_COARSE skips the hardware
 * timer read and reads the kernel-cached jiffies value. Granularity
 * is 4-10ms (depends on CONFIG_HZ); fine for any decision measured
 * in seconds. NOT safe for CoDel sojourn samples (needs ns precision)
 * — those still call zend_hrtime(). Windows + non-Linux fall back to
 * zend_hrtime so the API works everywhere; the optimisation only
 * fires on Linux. */
static zend_always_inline uint64_t http_now_coarse_ns(void)
{
#if defined(__linux__) && defined(CLOCK_MONOTONIC_COARSE)
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC_COARSE, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
#else
    return (uint64_t)zend_hrtime();
#endif
}

/*
 * TODO: http_server_config_from_obj() is currently defined locally
 * in http_server_config.c with a different structure type.
 * Full refactoring needed to use http_server_config_t from this header.
 */

/*
 * TODO: http_server_from_obj() is currently defined locally
 * in http_server_class.c with a different structure type (http_server_object).
 * Full refactoring needed to use http_server_t from this header.
 */

/*
 * ==========================================================================
 * Class entries
 * ==========================================================================
 */

extern zend_class_entry *uploaded_file_ce;

/* Exception class entries */
extern zend_class_entry *http_server_exception_ce;
extern zend_class_entry *http_server_runtime_exception_ce;
extern zend_class_entry *http_server_invalid_argument_exception_ce;
extern zend_class_entry *http_server_connection_exception_ce;
extern zend_class_entry *http_server_protocol_exception_ce;
extern zend_class_entry *http_server_timeout_exception_ce;
extern zend_class_entry *http_exception_ce;

/* HttpException a multiplexed stream's handler is cancelled with (HTTP/2 and
 * HTTP/3): the refusal's HTTP status, or 499 when `refused_status` is 0 and the
 * peer reset the stream. Shared so both transports word it the same. */
zend_object *http_stream_exception_new(uint16_t refused_status);

/* The message of that exception, also the body of an answer written without a
 * handler. Static storage. */
const char *http_stream_refusal_message(uint16_t refused_status);

/* Turn an uncommitted response into the answer a handler's exception stands
 * for, the one policy of every protocol's dispose path: an HttpException's code
 * is the status when it is 400-599 and 500 otherwise, its message the reason and
 * the body. Any other Throwable is answered 500 "Internal Server Error": its text
 * may hold SQL or paths, and its code may be another service's status. */
void http_response_reset_from_exception(zend_object *response, zend_object *exc);
/* The status an uncaught handler exception answers with: an HttpException's
 * code when it is 400..599, otherwise 500. */
int http_handler_exception_status(const zend_object *exc);
/* An E_WARNING naming an uncaught handler exception's class, message, file and
 * line; `where` names the handler kind ("http", "grpc", "websocket"). It does
 * not go through a user error handler. An HttpException is a deliberate answer
 * and a cancellation is not a failure: neither is logged. */
void http_handler_log_uncaught(const char *where, zend_object *exc);
/* The same for an exception that nobody caught in a coroutine a handler started. An
 * Async\CompositeException is logged as the exceptions it holds. */
void http_background_log_uncaught(zend_object *exc);

/* Config class entry */
extern zend_class_entry *http_server_config_ce;

/* Response class entry */
extern zend_class_entry *http_response_ce;

/* Server class entry */
extern zend_class_entry *http_server_ce;

/*
 * ==========================================================================
 * Response API
 * ==========================================================================
 */

zend_string *http_response_format(zend_object *obj);

/* Vectored HTTP/1 formatter for the WRITEV hot path. Returns the headers
 * block (status line + Content-Length + headers + CRLF terminator) as
 * *headers_out and a refcount-bumped reference to the body string as
 * *body_out (NULL when body is empty). Caller owns both refs and is
 * expected to consume them via ZEND_ASYNC_IO_WRITEV (which releases
 * each on completion). Saves one emalloc + memcpy per response vs.
 * http_response_format. */
void http_response_format_parts(zend_object *obj,
                                zend_string **headers_out,
                                zend_string **body_out);

size_t http_response_get_body_len(zend_object *obj);

/* Threshold (bytes) under which the legacy concat formatter wins over
 * vectored writev. Set conservatively at 1 KiB based on the A/B
 * matrix in docs/PERF_2026_05_02_STEP_10.md: writev is at-worst-wash
 * for /4k–/16k bodies and clearly wins at /64k (+18% rps, −5% p99) and
 * /256k (+24% rps, −10% p99). 1 KiB keeps every "hello"/JSON-stub
 * response on the legacy fast path with zero risk of regression while
 * still cashing in the win on real payload-sized responses. */
#define HTTP_WRITEV_THRESHOLD 1024
zend_string *http_response_format_streaming_headers(zend_object *obj);

/* Static-handler (issue #13) head builder. Status line + verbatim
 * headers + CRLF terminator + (optional) inline body, into a single
 * zend_string the caller owns. Differs from http_response_format:
 *   - NO auto-Content-Length insertion (static handler sets it from
 *     file size, omits it on 304);
 *   - NO compression hook (the file body rides separately via
 *     sendfile / TLS chunked-encrypt);
 * include_inline_body=true bundles the response object's small inline
 * body (4xx text, 416 sentinel) onto the wire with the head; the file-
 * body path passes false and ships the body via sendfile/IO_READ. */
zend_string *http_response_format_static_head(zend_object *obj,
                                              bool include_inline_body);
void http_response_set_socket(zend_object *obj, php_socket_t fd);

/* Peer address rendering — one canonical pair for every protocol. H1/H2 keep
 * the accepted socket's peer, H3 the datagram peer; both render through here.
 *
 * http_sockaddr_ip writes the BARE IP: no port, and no brackets around an
 * IPv6 literal. That is the REMOTE_ADDR form (RFC 3875 §4.1.8) and what every
 * mainstream server API returns — PHP's own $_SERVER['REMOTE_ADDR'], Servlet's
 * getRemoteAddr(), Swoole's remote_addr, node's socket.remoteAddress. An
 * "ip:port" string is deliberately NOT offered: it is Go's documented wart,
 * and it makes IPv6 unsplittable for callers. Ports travel separately.
 *
 * Returns the length written; writes "" and returns 0 when the peer carries no
 * IP (AF_UNIX listener, address never captured). `out` needs INET6_ADDRSTRLEN.
 * http_sockaddr_port returns the port in host order, or 0 when there is none. */
size_t   http_sockaddr_ip(const struct sockaddr *addr, socklen_t addr_len,
                          char *out, size_t out_len);
uint16_t http_sockaddr_port(const struct sockaddr *addr, socklen_t addr_len);
void http_response_set_protocol_version(zend_object *obj, const char *version);
/* RFC 9110 §9.3.2 — HEAD responses must not carry a body; write() drops
 * chunks silently when set. Stamped at dispatch wherever the request is
 * known. */
void http_response_set_head(zend_object *obj, bool is_head);
/* The JSON flags HttpResponse::json() uses when its $flags is 0: the server's
 * setJsonEncodeFlags(), stamped at dispatch. */
void http_response_set_default_json_flags(zend_object *obj, uint32_t flags);
/* Status and plain-text body for a request refused before its handler runs;
 * the response is emitted as if the handler had built it. */
void http_response_set_error(zend_object *obj, int status, const char *message);
bool http_response_is_closed(zend_object *obj);

/* Whether the body was disowned mid-flight — abort(), or the dispose path
 * answering an uncaught exception. The status it had already committed stands:
 * that is what the peer was told. False for an abort() the transport had
 * nothing on the wire to fail: the peer gets a whole empty response, and a
 * record saying the body stopped short would describe a request that did not
 * happen. */
bool http_response_is_aborted(zend_object *obj);

/* Octets of the body that reached the peer: what a transport reported through
 * http_response_add_sent_bytes, else what a stream wrote, else a buffered body
 * where the message carries one. */
uint64_t http_response_get_sent_body_size(zend_object *obj);

/* Report octets this response put on the wire, for a transport whose count the
 * response cannot derive: a codec re-sizes every chunk, a file pump never
 * passes its bytes through the object. Additive, and the first call is what
 * switches the access log onto the reported number. */
void http_response_add_sent_bytes(zend_object *obj, uint64_t bytes);

/* HTTP/2 strategy uses these to build frames without going through
 * the HTTP/1 text formatter. Headers HashTable is name → array(zval
 * IS_STRING); body pointer is owned by the response object and is
 * valid until the object is destroyed. */
int            http_response_get_status  (zend_object *obj);
HashTable     *http_response_get_headers (zend_object *obj);
HashTable     *http_response_get_trailers(zend_object *obj);

/* Underlying http_request_t of an HttpRequest object — for contexts that
 * only hold the zval (worker dispatch access-log emit). */
struct http_request_t *http_request_from_zobj(zend_object *obj);
/* The buffered body as the peer may receive it: NULL with a zero length when
 * the message carries none — a 1xx, a 204, a 304, or any response to HEAD.
 * The buffer itself is untouched, so a length taken from it still describes
 * the representation. */
const char    *http_response_get_body    (zend_object *obj, size_t *len_out);

/* Default the grpc-status trailer to `status` unless one is already set.
 * Used by the gRPC dispose path (grpc-status is mandatory on the wire). */
void           http_response_ensure_grpc_status(zend_object *obj, int status);

/* Fold response trailers into headers (then clear trailers). Used to build a
 * gRPC Trailers-Only reply when the handler streamed no messages. */
void           http_response_promote_trailers_to_headers(zend_object *obj);

/* Clear the response trailer table (headers untouched). Used by the grpc-web
 * dispose path, which emits trailers as an in-body frame instead. */
void           http_response_clear_trailers(zend_object *obj);

/* Borrow the body's underlying zend_string. Returns NULL when the body is
 * empty, and when the message carries none — a 1xx, a 204, a 304, or any
 * response to HEAD. The string is owned by the response object — addref it if
 * you need to outlive the response. Avoids a full body memcpy on the
 * H3 submit path where the response object lives only for the duration
 * of the submit call but the data_reader walks the bytes asynchronously. */
zend_string   *http_response_get_body_str(zend_object *obj);

/* Static-handler (issue #13) direct field setters. Used by
 * http_static_try_serve to populate a freshly-init'd response without
 * paying the PHP-facing setter validation cost. Call site is
 * single-writer (no PHP handler ever ran on the response). */
void http_response_static_set_status   (zend_object *obj, int status_code);
void http_response_static_set_header   (zend_object *obj,
                                        const char *name, size_t name_len,
                                        const char *value, size_t value_len);
/* Sets a trailer, replacing one of the same name. `name` is lower case. */
void http_response_static_set_trailer  (zend_object *obj,
                                        const char *name, size_t name_len,
                                        const char *value, size_t value_len);
void http_response_static_set_body_str (zend_object *obj, zend_string *body);
void http_response_static_set_body_cstr(zend_object *obj,
                                        const char *body, size_t body_len);
/* Zero-copy body: takes a ref on `body`; send-path emits it as a
 * separate iov entry — no smart_str copy. Caller may release its
 * own ref immediately after. Empty bodies are stored as no-body. */
void http_response_static_set_body_view (zend_object *obj, zend_string *body);

/* High-level response builders. Wrappers over the static_set_* primitives
 * for patterns that recurred in static handler / send_file / compression
 * with subtle drift between copies. */

/* Set Content-Length from a uint64 and mark the count as the server's own:
 * http_response_length_action keeps it where it replaces a handler's.
 * Hand-rolled decimal format to avoid snprintf overhead — Content-Length is on
 * the hot path of every response. */
void http_response_set_content_length(zend_object *obj, uint64_t length);

/* Push a HashTable of operator-supplied headers (name → string) onto the
 * response via http_response_static_set_header. With include_content_headers
 * == false skips name starting with `content-` case-insensitively, matching
 * RFC 9110 §15.4.5 for 304 Not Modified responses. NULL keys, non-string
 * values, and an entirely NULL `extra` are tolerated and simply skipped. */
void http_response_apply_extra_headers(zend_object *obj, const HashTable *extra,
                                       bool include_content_headers);

/* Set Connection: keep-alive | close. Multiplex protocols (H2/H3) filter
 * Connection at submit time, so it is harmless to call on any response. */
void http_response_set_connection(zend_object *obj, bool keep_alive);

/* Whether the handler asked for the connection to be retired after this
 * response, through setHeader('Connection', 'close'). The field itself is
 * never stored, because the server states the connection, so this is the
 * request it left behind. Only the two HTTP/1 paths answer it: on HTTP/2 and HTTP/3 one
 * response cannot retire a multiplexed connection, so the flag is recorded and
 * unread there. */
bool http_response_handler_wants_close(zend_object *obj);

/* H2/H3 forbidden response-header filter (RFC 9113 §8.2.2 / RFC 9114
 * §4.2). Returns false for hop-by-hop names (connection, keep-alive,
 * transfer-encoding, upgrade). H1 has its own framing rules and uses none of
 * this.
 *
 * @p keep_content_length is the `keep_table_field` of http_response_wire_length_t:
 * a count the server audited goes out, an unaudited one is malformed under
 * RFC 9113 §8.1.1. */
bool http_response_header_allowed_h2h3(const char *name, size_t len,
                                       bool keep_content_length);

/* What a response does about its Content-Length, shared by all three
 * transports. A count that disagrees with the body desyncs an HTTP/1
 * connection and is malformed under RFC 9113 §8.1.1. */
typedef enum {
    HTTP_RESPONSE_LENGTH_FROM_BODY, /* state http_response_get_body_len(), drop the table's */
    HTTP_RESPONSE_LENGTH_ZERO,      /* state 0, drop the table's */
    HTTP_RESPONSE_LENGTH_KEEP,      /* the field already in the table goes out unchanged */
    HTTP_RESPONSE_LENGTH_OMIT,      /* no field goes out, whoever set one */
} http_response_length_action_t;

/* What a response knows about its own length. The fields below are the whole
 * input to the rule that follows; it asks the object for nothing else. */
typedef struct {
    int      status;
    bool     streaming;        /* write() has been called */
    bool     is_head;          /* the request was a HEAD */
    bool     head_streamed;    /* a HEAD whose handler offered chunks, dropped unmeasured */
    bool     length_stated;    /* the count in the table is the server's own, not the handler's */
    bool     table_has_length; /* the header table holds a Content-Length, whoever set it */
    int64_t  declared_length;  /* what the handler promised before streaming, or -1 */
} http_response_length_inputs_t;

/* The rule over nothing but @p in. Separate from the accessor below so the unit
 * suite can put a table of responses through it without building one. */
http_response_length_action_t
http_response_length_action_for(const http_response_length_inputs_t *in);

/* Which of the four @p obj falls under, from its status, its mode and who set
 * the field. */
http_response_length_action_t http_response_length_action(zend_object *obj);

/* 20 digits hold UINT64_MAX, plus the terminator. */
#define HTTP_CONTENT_LENGTH_DIGITS 21

/* Write into @p digits the count @p obj states as a header entry of its own and
 * answer how many digits it took, or 0 where the response states none; @p
 * keep_table_field then says whether the table's own field is copied instead.
 * The header table is left alone, so a buffered response pays no hash insert for
 * a field no PHP code reads back. @p digits is the caller's and must outlive the
 * submit call: nghttp2 and nghttp3 copy the value there, not when the slot is
 * filled. HTTP/1 orders its own block and reads the action instead. */
size_t http_response_wire_content_length(zend_object *obj, char *digits,
                                         bool *keep_table_field);

/* Resolve effective keep-alive for a request. Reads req->keep_alive,
 * which the parser populated according to HTTP/1.x semantics. */
bool http_response_should_keep_alive(const http_request_t *req);

/* Emit a synthetic plain-text response: set status, Content-Type:
 * text/plain; charset=utf-8, body. Does NOT set Content-Length or
 * Connection — caller layers those if needed. */
void http_response_emit_status_body(zend_object *obj, int status_code,
                                    const char *body, size_t body_len);

/* Convenience wrapper around emit_status_body for short C-string messages
 * (e.g. 5xx error pages). */
void http_response_synth_error(zend_object *obj, int status_code,
                               const char *message);

/* Borrow a pre-rendered "HTTP/1.1 <code> <reason>\r\n" status line.
 * Returns NULL when the code is outside the known table — the caller
 * is expected to fall back to the piecewise builder. The returned
 * pointer + length live in static const memory; do not free. */
const char *http_response_status_line_http11(int code, size_t *out_len);

/* Response-state helpers used by handler-dispose paths (HTTP/1 in
 * http_connection.c, HTTP/2 in src/http2/http2_strategy.c). */
bool  http_response_is_committed   (zend_object *obj);
void  http_response_set_committed  (zend_object *obj);
bool  http_response_is_streaming   (zend_object *obj);  /* write() activated streaming */
/* Finish a started stream, as failed when @p failed and cleanly otherwise, and
 * through the response's own ops rather than at transport level — so a wrapper
 * installed above the transport, the compressing one, closes its stream before
 * the transport writes its terminator.
 *
 * A response already finished is left alone; a failed finish that the
 * transport cannot deliver falls back to the clean one, which is the closest
 * thing to the truth available on that wire. The fallback changes what the
 * peer receives and not what the response is labelled: @p failed decides that,
 * so a later call is still refused as one after abort(). False means the
 * response had no started stream to finish at all, and the caller still owes
 * the peer whatever its protocol allows. Backs HttpResponse::end() and
 * abort().
 *
 * @p error_code reaches the transport's abort op unchanged; negative asks for
 * that transport's default, and it is what every caller but abort($code)
 * passes. */
bool  http_response_finish_stream  (zend_object *obj, bool failed,
                                    int64_t error_code);

/* The Content-Length the handler set before this response started streaming,
 * or -1 when it set none. A transport reads it to choose its framing: the
 * declared length goes to the peer and the body is framed by it rather than by
 * chunks or by the end of the stream. The server holds the body to that number
 * — a stream that does not reach it is finished as failed — so a transport may
 * treat it as the length it will actually carry. */
int64_t http_response_get_declared_length(zend_object *obj);

/* True when this response declared a length — the question a transport asks to
 * pick its framing, spelled once so the -1 convention lives in one place. */
bool http_response_has_declared_length(zend_object *obj);

/* Whether a streamed response keeps its declared length on the wire. False
 * once trailers are set — the rule the buffered commit applies. */
bool http_response_keeps_declared_length(zend_object *obj);

/* The handler did not reach its end, and a committed streaming response cannot
 * be given the status that says so — it has to be failed on the wire.
 *
 * One cancellation does not count, and it is identified by the exception's
 * class rather than by the cancelled flag. The server has three cancel
 * sources and only the scheduler's own is benign: a graceful shutdown cuts a
 * feed that has produced every byte it promised. The other two — a parse error
 * on the next pipelined request, and a peer reset — arrive as HttpException
 * through the same door and both mean the body stopped short, so the flag
 * alone would seal exactly the truncations this exists to prevent. */
static zend_always_inline bool http_handler_failed(const zend_coroutine_t *coroutine,
                                                   const bool bailout)
{
    if (bailout) {
        return true;
    }

    if (coroutine->exception == NULL) {
        return false;
    }

    if (!ZEND_COROUTINE_IS_CANCELLED(coroutine)) {
        return true;
    }

    zend_class_entry *const cancellation_ce =
        ZEND_ASYNC_GET_EXCEPTION_CE(ZEND_ASYNC_EXCEPTION_CANCELLATION);

    return cancellation_ce == NULL
           || !instanceof_function(coroutine->exception->ce, cancellation_ce);
}

void  http_response_reset_to_error (zend_object *obj, int status_code,
                                    const char *message);

/* Replace what a bailed-out handler left behind with a 500. Called from the
 * dispose path of every transport.
 *
 * A zend_bailout longjmps out of the handler without unwinding it, so the
 * response object keeps the status and the part-written body it held at that
 * instant. Committing those tells the peer that a truncated answer is complete.
 *
 * @p bailout is the transport's own firewall flag: a bailout leaves
 * `coroutine->exception` NULL, so the exception-derived status cannot see it.
 * Does nothing to a response already committed — its headers have left, and the
 * streaming abort is what disowns that body. A gRPC response is excluded by its
 * caller, because a gRPC outcome is a grpc-status over a 200 and
 * grpc_call_ensure_status is what sets it.
 *
 * The response struct is the only state touched here. Nothing else is safe:
 * post-bailout EG cannot sustain a PHP call. */
static zend_always_inline void http_response_reset_after_bailout(zend_object *obj,
                                                                 const bool bailout)
{
    if (UNEXPECTED(bailout) && !http_response_is_committed(obj)) {
        http_response_reset_to_error(obj, 500, "Internal Server Error");
    }
}

/* HttpResponse class entry — the HTTP/2 strategy object-inits a
 * fresh response per stream. HTTP/1 does the same from
 * http_connection_dispatch_request. */
extern zend_class_entry *http_response_ce;

/* The HTTP/2 commit path is fully internal to src/http2/ — the
 * strategy's dispatch spawns a per-stream handler coroutine whose own
 * dispose finalises the response. No
 * HTTP/2-aware hook leaks out of the module. */

/*
 * ==========================================================================
 * Parser pool API
 * ==========================================================================
 */

http1_parser_t* parser_pool_acquire(void);
void parser_pool_return(http1_parser_t *ctx);
void parser_pool_clear(void);

#endif	/* PHP_HTTP_SERVER_H */
