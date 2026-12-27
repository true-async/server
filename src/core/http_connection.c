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
#include "Zend/zend_async_API.h"
#include "Zend/zend_hrtime.h"
#include "php_http_server.h"
#include "http1/http_parser.h"
#include "http1/http1_stream.h"
#include "http_connection.h"
#include "http_connection_internal.h"
#include "http_body_stream.h"         /* body stream error on a peer gone mid-body */
#include "http_protocol_handlers.h"  /* handler pick, once the protocol is known */
#include "conn_arena.h"
#include "log/http_log.h"           /* http_logf_debug for absorbed-exception sites */
#include "http_protocol_strategy.h"
#ifdef HAVE_HTTP_SERVER_WEBSOCKET
# include "websocket/ws_dispatch.h"  /* ws_dispatch_try_upgrade — Upgrade short-circuit */
#endif
#include "static/static_handler.h"  /* issue #13 — dispatch hook */
#include "http_send_file.h"          /* issue #13 — Response::sendFile() */
#include "http_response_internal.h"  /* http_response_take_send_file */
#include "core/async_plain_event.h"
#include "core/bailout_guard.h"
#include "core/oom_guard.h"
#include "core/rate_limit_php.h"
#ifdef HAVE_HTTP_COMPRESSION
#include "compression/http_compression_request.h"   /* request body decode */
#endif

static bool h1_sendfile_arm(http_connection_t *conn,
                            http1_request_ctx_t *ctx,
                            http_send_file_request_t *req,
                            bool should_continue);

/* php_network.h (pulled in via http_connection.h) supplies socket
 * types and closesocket on both POSIX and Windows. No direct POSIX
 * headers are needed — the async reactor owns the socket lifecycle. */
#include <limits.h>
#include <stdint.h>
#ifdef _WIN32
#  include <windows.h>
#  include <winsock2.h>
#  include <ws2tcpip.h>
#else
#  include <sys/syscall.h>
#  include <unistd.h>
#  include <sys/socket.h>
#  include <netinet/in.h>
#  include <arpa/inet.h>          /* inet_ntop — not transitively pulled on macOS */
#endif
#ifdef HAVE_EXECINFO_H
#  include <execinfo.h>
#endif
#include <stdio.h>

#define DEFAULT_READ_BUFFER_SIZE 8192

extern zval* http_request_create_from_parsed(http_request_t *req);
extern zend_string *http_response_format(zend_object *obj);
extern void http_response_set_protocol_version(zend_object *obj, const char *version);
extern bool http_response_is_closed(zend_object *obj);
extern bool http_response_is_committed(zend_object *obj);
extern void http_response_set_committed(zend_object *obj);
extern void http_response_reset_to_error(zend_object *obj, int status_code, const char *message);
extern void http_response_force_connection_close(zend_object *obj);

/* Persistent read callback attached to conn->io->event. Its lifetime
 * matches the connection — not per-read — so the callback struct holds
 * the conn back-reference and is only disposed from
 * http_connection_destroy (or its own dispose hook if ref_count hits 0
 * earlier because the io handle was closed by the reactor). */
struct _http_connection_read_cb {
    zend_async_event_callback_t base;
    http_connection_t         *conn;
    zend_async_io_req_t       *active_req;  /* current outstanding read req, NULL when idle */
};

/* cancel-for-parse-error is declared in http_connection_internal.h —
 * it's also called from http_connection_tls.c. */
static bool http_connection_handle_read_completion(http_connection_t *conn,
                                                   bool *should_destroy_out);
static void http_connection_dispatch_request(http_connection_t *conn, http_request_t *req);
/* No longer static — the static-handler on_missing:Next rollback in
 * src/static/http_static.c spawns a coroutine bound to these two
 * functions. */
void http_handler_coroutine_entry(void);
void http_handler_coroutine_dispose(zend_coroutine_t *coroutine);
static void http_connection_alloc_cb(zend_async_io_t *io, size_t suggested, zend_async_buf_t *out);
static void http_connection_read_pause(http_connection_t *conn);
static void http_connection_read_callback_fn(
    zend_async_event_t *event,
    zend_async_event_callback_t *callback,
    void *result,
    zend_object *exception);
static void http_connection_read_callback_dispose(
    zend_async_event_callback_t *callback,
    zend_async_event_t *event);
static void http_write_timer_dispose(http_connection_t *conn);

/* Refuses a request parsed on a retired connection: its handler would run in
 * the server scope start() has cancelled, so no handler runs. Takes ownership
 * of req and frees it; the connection closes without an answer, as it would
 * had stop() come before the request arrived. The parser's pointer to req is
 * cleared first, because the parser may still be feeding a streamed body into
 * it. Plaintext is destroyed once the feed unwinds; TLS is marked CLOSING and
 * closed by its state machine after the feed. */
static void http_connection_refuse_request(http_connection_t *conn, http_request_t *req)
{
    if (conn->parser != NULL) {
        http_parser_clear_request(conn->parser);
    }

    http_request_destroy(req);
    conn->keep_alive = false;

#ifdef HAVE_OPENSSL
    if (conn->tls != NULL) {
        conn->state = CONN_STATE_CLOSING;
        return;
    }
#endif

    http_connection_destroy(conn);
}

/* {{{ http_connection_on_request_ready
 *
 * Dispatch callback. Fired synchronously from deep inside
 * llhttp_execute (via parser->dispatch_cb, set up in http_parser_attach)
 * once on_headers_complete has populated method/uri/headers on req.
 * The body has NOT yet been fully received at this point — parsing
 * continues after this call returns, and on_body keeps writing into
 * the same req struct. The handler coroutine we spawn here can either
 * call $req->awaitBody() to park on body_event, or work with the
 * partial body directly.
 */
/* Cross-TU: TLS coroutine wires this on its ALPN fast-path strategy. */
void http_connection_on_request_ready(http_connection_t *conn, http_request_t *req)
{
    conn->request_ready = true;

    /* Capture HTTP version + keep-alive BEFORE handing off — the handler
     * coroutine uses conn->http_version / conn->keep_alive after
     * dispatch runs. major/minor are 0..9 in HTTP/1.x, written directly
     * to skip libc format_converter on the hot path. */
    conn->http_version[0] = '0' + (char)req->http_major;
    conn->http_version[1] = '.';
    conn->http_version[2] = '0' + (char)req->http_minor;
    conn->http_version[3] = '\0';
    conn->keep_alive = req->keep_alive;

    if (UNEXPECTED(conn->retired)) {
        http_connection_refuse_request(conn, req);
        return;
    }

    /* CoDel enqueue point: parser finished, request about to be
     * dispatched. Stamping on req (not conn) so concurrent streams
     * (HTTP/2) don't overwrite each other. Skipped entirely when no
     * consumer (CoDel/telemetry) is active — see step 4.1 in PLAN.md. */
    if (http_server_sample_stamps_enabled(conn->view)) {
        req->enqueue_ns = zend_hrtime();
    }

#ifdef HAVE_HTTP_SERVER_WEBSOCKET
    /* WebSocket Upgrade short-circuit. Returns true when the request
     * carried Upgrade: websocket and we either accepted it (101 sent +
     * WS handler coroutine spawned) or rejected it (4xx/426). In both
     * cases the normal H1 dispatch must not run. The common no-Upgrade
     * case exits cheaply inside ws_dispatch_try_upgrade. */
    if (ws_dispatch_try_upgrade(conn, req)) {
        return;
    }
#endif

    http_connection_dispatch_request(conn, req);
}
/* }}} */

/* {{{ http_connection_create
 *
 * Wraps an accepted socket fd in a TrueAsync TCP IO handle. The handle takes
 * ownership of the fd: libuv's uv_tcp_open() attaches the native socket to
 * a uv_tcp_t and the final ZEND_ASYNC_IO_CLOSE call closes it asynchronously.
 *
 * libuv guarantees non-blocking mode on accepted TCP fds, so we don't have
 * to call fcntl(O_NONBLOCK) ourselves. TCP_NODELAY, however, is only set on
 * the listen socket inside libuv_socket_listen — we enable it per-client
 * via ZEND_ASYNC_IO_SET_OPTION for low-latency responses.
 */
http_connection_t *http_connection_create(const php_socket_t socket_fd,
                                          struct http_server_object *server)
{
    http_connection_t *conn = conn_arena_alloc(http_server_arena(server));

    if (UNEXPECTED(conn == NULL)) {
        closesocket(socket_fd);
        return NULL;
    }

    conn->server = server;
    conn->client_fd = socket_fd;

    /* Snapshot the peer while the socket is guaranteed live. One getpeername()
     * per connection (not per request), no formatting, no allocation. */
    conn->peer_len = (socklen_t)sizeof(conn->peer);

    if (getpeername(socket_fd, (struct sockaddr *)&conn->peer,
                    &conn->peer_len) != 0) {
        conn->peer_len = 0;
    }

    conn->io = ZEND_ASYNC_IO_CREATE(
        (zend_file_descriptor_t)socket_fd,
        ZEND_ASYNC_IO_TYPE_TCP,
        ZEND_ASYNC_IO_READABLE | ZEND_ASYNC_IO_WRITABLE
    );

    if (!conn->io) {
        conn_arena_free(http_server_arena(server), conn);
        closesocket(socket_fd);
        return NULL;
    }

    ZEND_ASYNC_IO_SET_OPTION(conn->io, ZEND_ASYNC_SOCKET_OPT_NODELAY, 1);

    /* Multishot read: a single submitted ZEND_ASYNC_IO_READ stays armed after
     * each chunk is delivered, instead of completing + requiring a new req per
     * chunk. Saves one req allocation and one uv_read_start per chunk for
     * body streaming and keep-alive pipelines. The req is only disposed on
     * a terminal event (EOF/error) or when read_buffer has no room for the
     * pipelined bytes behind a request in flight (http_connection_read_pause). */
    ZEND_ASYNC_IO_SET_MULTISHOT(conn->io);

    conn->state = CONN_STATE_READING_HEADERS;
    conn->protocol_type = HTTP_PROTOCOL_UNKNOWN;
    conn->strategy = NULL;
    conn->protocol_detected = false;

    conn->parser = NULL;

    conn->read_buffer_size = DEFAULT_READ_BUFFER_SIZE;
    conn->read_buffer = emalloc(conn->read_buffer_size);
    conn->read_buffer_len = 0;

    /* Wire up the per-chunk allocator: lets multishot stay armed across
     * back-to-back keep-alive requests and pipelined tails without a
     * uv_read_stop/start cycle. The reactor calls back into us with the
     * sliding offset on every chunk. */
    conn->io->alloc_cb  = http_connection_alloc_cb;
    conn->io->user_data = conn;

    conn->keep_alive = true;
    conn->headers_complete = false;
    conn->body_complete = false;
    conn->request_ready = false;

    /* Default to dummy counters / view; spawn() rebinds these to the
     * server's slices once the owning server is known. */
    conn->counters  = &http_server_counters_dummy;
    conn->view      = &http_server_view_default;
    conn->log_state = &http_log_state_default;
    conn->config    = NULL;  /* bound by http_server_bind_connection */

    return conn;
}
/* }}} */

/* {{{ http_connection_remote_address
 *
 * Bare peer IP (REMOTE_ADDR form — no port, no brackets) as a fresh
 * zend_string the caller owns, or NULL when the connection has no IP peer
 * (Unix-socket listener). Reads the address snapshotted at accept; the port
 * is a separate accessor, never glued into this string. */
zend_string *http_connection_remote_address(const http_connection_t *conn)
{
    if (conn == NULL || conn->peer_len == 0) {
        return NULL;
    }

    char         ip[INET6_ADDRSTRLEN];
    const size_t n = http_sockaddr_ip((const struct sockaddr *)&conn->peer,
                                      conn->peer_len, ip, sizeof ip);

    return n > 0 ? zend_string_init(ip, n, 0) : NULL;
}
/* }}} */

/* {{{ http_connection_remote_port — peer port in host order, 0 when none. */
uint16_t http_connection_remote_port(const http_connection_t *conn)
{
    if (conn == NULL || conn->peer_len == 0) {
        return 0;
    }

    return http_sockaddr_port((const struct sockaddr *)&conn->peer,
                              conn->peer_len);
}
/* }}} */

/* {{{ deferred-teardown microtask — destroy from inside nghttp2 callbacks
 * would free the session mid-send (UAF); microtask runs after stack unwinds. */
typedef struct {
    zend_async_microtask_t base;
    http_connection_t     *conn;
} conn_destroy_microtask_t;

static void conn_destroy_microtask_handler(zend_async_microtask_t *mt)
{

    conn_destroy_microtask_t *t = (conn_destroy_microtask_t *)mt;
    http_connection_t *conn = t->conn;

    conn->destroy_microtask = NULL;

    /* Re-check: a fresh handler may have been dispatched in the interim. */
    if (conn->handler_refcount == 0 && conn->destroy_pending) {
        conn->destroy_pending = false;
        http_connection_destroy(conn);
    }
}

static void conn_destroy_microtask_dtor(zend_async_microtask_t *mt)
{
    efree(mt);
}

void http_connection_destroy_if_idle_deferred(http_connection_t *conn)
{
    if (conn == NULL
        || conn->handler_refcount != 0
        || !conn->destroy_pending
        || conn->destroy_microtask != NULL) {
        return;
    }

    conn_destroy_microtask_t *t = ecalloc(1, sizeof(*t));
    t->base.handler = conn_destroy_microtask_handler;
    t->base.dtor    = conn_destroy_microtask_dtor;
    t->conn         = conn;
    conn->destroy_microtask = &t->base;

    ZEND_ASYNC_ADD_MICROTASK(&t->base);
}
/* }}} */

/* {{{ Lingering close.
 *
 * The peer of a refused request is usually still uploading, and a socket closed
 * with unread bytes in its receive buffer is reset rather than finished. The
 * reset discards what this side has written but the peer has not read yet — the
 * refusal itself — so the client of a 413 reads an empty reply and learns
 * nothing about why its upload ended. nginx answers this with lingering_close,
 * Apache with ap_lingering_close.
 *
 * A WebSocket peer flooding past the inbound FIFO cap reaches the same reset,
 * and loses its CLOSE 1013 to it.
 *
 * The drain is the read that is already armed: what arrives is thrown away, and
 * the destroy waits. HTTP_LINGER_IDLE_MS measures silence from the peer and
 * every chunk buys another window of it; HTTP_LINGER_MAX_MS caps the sum, so a
 * peer trickling one byte per window releases the connection all the same. Both
 * bounds reach the connection through deadline_ms, which the server's deadline
 * tick already sweeps, and the tick's own period is the resolution — the wait is
 * at least this long, not exactly.
 */
#define HTTP_LINGER_IDLE_MS 500
#define HTTP_LINGER_MAX_MS  5000

/* The next moment the drain may end: one idle window from now, never past the
 * cap the drain opened with. */
static uint64_t http_connection_linger_next_deadline(const http_connection_t *conn)
{
    const uint64_t idle_until = ZEND_ASYNC_NOW() + HTTP_LINGER_IDLE_MS;

    return idle_until < conn->linger_until_ms ? idle_until : conn->linger_until_ms;
}

void http_connection_linger_begin(http_connection_t *conn)
{
    if (conn->linger_close
        || conn->io == NULL || conn->write_failed || conn->write_timed_out) {
        return;
    }

#ifdef HAVE_OPENSSL
    /* A refusal that could not be encrypted or sent has nothing to protect. */
    if (conn->tls != NULL && conn->tls_write_error) {
        return;
    }
#endif

    conn->linger_close = 1;
    conn->read_buffer_len = 0;
    conn->keep_alive = false;
    conn->linger_until_ms = ZEND_ASYNC_NOW() + HTTP_LINGER_MAX_MS;
    conn->deferred_deadline_ms = 0;
    conn->deadline_ms = http_connection_linger_next_deadline(conn);

    /* The drain reads what the peer is still sending; a read paused on a full
     * buffer would leave it unread and the close would reset it. A read that
     * cannot start leaves the drain to its deadline. */
    (void)http_connection_read_resume(conn);
}

bool http_connection_linger_pending(const http_connection_t *conn)
{
    if (!conn->linger_close) {
        return false;
    }

    return ZEND_ASYNC_NOW() < conn->deadline_ms;
}

void http_connection_linger_note_inbound(http_connection_t *conn)
{
    conn->read_buffer_len = 0;
    conn->deadline_ms = http_connection_linger_next_deadline(conn);
}

/* The peer has gone, the wait is spent, or the server is going down: the close
 * can happen now. */
void http_connection_linger_end(http_connection_t *conn)
{
    conn->linger_close = 0;
    conn->linger_until_ms = 0;
}
/* }}} */

/* h2 retire — defined in src/http2/http2_strategy.c when HAVE_HTTP2 is set;
 * without HTTP/2 there is no session to wind down. */
#ifdef HAVE_HTTP2
extern bool http2_conn_retire(http_connection_t *conn);
#else
static inline bool http2_conn_retire(http_connection_t *conn) { (void)conn; return true; }
#endif

void http_connection_retire(http_connection_t *conn)
{
    conn->retired = true;
    conn->keep_alive = false;

    /* The tick that would end a lingering close is stopped along with the
     * server. */
    http_connection_linger_end(conn);

    const bool session_done = http2_conn_retire(conn);

    /* A handler closes its connection itself once its response is out, since
     * keep_alive is false; an HTTP/2 session with work left closes once its
     * streams are done. */
    if (conn->handler_refcount > 0 || !session_done) {
        return;
    }

#ifdef HAVE_OPENSSL
    if (conn->tls != NULL) {
        http_connection_tls_close(conn);
        return;
    }
#endif

    /* A write still in flight defers the destroy to its completion, which
     * sends whatever is still queued first. */
    http_connection_destroy(conn);
}

/* {{{ http_connection_destroy */
void http_connection_destroy(http_connection_t *conn)
{
    if (!conn) return;

    /* Re-entry guard: a sync write-completion deep inside tls_advance_state
     * can finalize+destroy us, then on stack-unwind the outer
     * tls_finalize_if_closing fires destroy a second time on the freed slot. */
    if (conn->destroying) {
        return;
    }

    /* Cancel any pending teardown microtask — direct destroy taking over. */
    if (conn->destroy_microtask != NULL) {
        conn->destroy_microtask->is_cancelled = true;
        conn->destroy_microtask = NULL;
    }

    /* Defer if a handler coroutine still holds the conn (last dispose re-enters). */
    if (conn->handler_refcount > 0) {
        conn->destroy_pending = true;
        return;
    }
#ifdef HAVE_OPENSSL
    /* Defer while a TLS FSM send is in flight (libuv owns our heap buf). */
    if (http_connection_tls_fsm_send_in_flight(conn)) {
        conn->destroy_pending = true;
        return;
    }
#endif
    /* Same deferral for the batched plaintext send (libuv owns our buf) —
     * except when the write deadline has fired, because then the completion
     * that would lift the deferral is what timed out. There the close below
     * cancels the write, and the completion finds user_data cleared. */
    if (conn->out_in_flight && !conn->write_timed_out) {
        conn->destroy_pending = true;
        return;
    }

    /* Deep inside http_parser_execute: a dispatch callback reached here
     * synchronously (handler coroutine spawn failure). Freeing the parser
     * now would leave llhttp iterating a dangling struct — defer until
     * http1_feed unwinds; handle_read_completion finalises the destroy. */
    if (conn->in_parser_feed) {
        conn->destroy_pending = true;
        return;
    }

    /* The refusal on the wire is discarded by the reset a close sends while
     * the peer is still uploading, so the close waits out the drain the parse
     * error opened. A wait that is spent falls through. */
    if (http_connection_linger_pending(conn)) {
        conn->destroy_pending = true;
        return;
    }

    http_connection_linger_end(conn);

    /* Past defer gates — arm the re-entry guard before any callback removal. */
    conn->destroying = 1;

    if (conn->out_pending_buf != NULL) {
        efree(conn->out_pending_buf);
        conn->out_pending_buf = NULL;
        conn->out_pending_len = 0;
        conn->out_pending_cap = 0;
    }

    if (conn->out_idle_event != NULL) {
        conn->out_idle_event->dispose(conn->out_idle_event);
        conn->out_idle_event = NULL;
    }

    if (conn->out_drain_event != NULL) {
        conn->out_drain_event->dispose(conn->out_drain_event);
        conn->out_drain_event = NULL;
    }


    /* Notify server of close so it can decrement active_connections and
     * maybe resume listeners. Per-request timing is already reported by
     * http_server_on_request_sample from the coroutine entry — no
     * timing carried on the connection itself. Safe with server == NULL. */
    http_server_on_connection_close(conn->server);

    /* Per-protocol gauge release, mirroring the inc at protocol detection.
     * A WebSocket connection was counted as h1 at ALPN, so map it back. */
    if (conn->protocol_detected) {
        const http_protocol_type_t gauge_proto =
            conn->protocol_type == HTTP_PROTOCOL_WEBSOCKET
                ? HTTP_PROTOCOL_HTTP1 : conn->protocol_type;
        http_server_conn_active_dec(conn->counters, gauge_proto);
    }

    /* Detach the persistent read callback first. If we let
     * ZEND_ASYNC_IO_CLOSE dispose the event with our callback still in
     * the list, a late read-completion notify could fire the callback
     * with a dangling conn pointer.
     *
     * zend_async_callbacks_remove() calls our dispose hook directly and
     * efrees the struct, regardless of ref_count — do NOT also call
     * RELEASE on the same pointer, it would be use-after-free.
     *
     * conn->read_cb stores either the plaintext or the TLS-FSM
     * variant; both are wired via base.dispose, so the fallback path
     * (conn->io already gone) routes through the stored function
     * pointer rather than hard-coding the plaintext one. */
    if (conn->read_cb) {
        zend_async_event_callback_t *base_cb = &conn->read_cb->base;

        if (conn->io) {
            zend_async_callbacks_remove(&conn->io->event, base_cb);
        } else if (base_cb->dispose != NULL) {
            base_cb->dispose(base_cb, NULL);
        }

        conn->read_cb = NULL;
    }
#ifdef HAVE_OPENSSL
    /* TLS-FSM async-send callback (separate slot from read_cb). Same
     * detach rules; same dispose-pointer fallback. */
    if (conn->tls_fsm_send_cb) {
        zend_async_event_callback_t *send_cb_base =
            (zend_async_event_callback_t *)conn->tls_fsm_send_cb;

        if (conn->io) {
            zend_async_callbacks_remove(&conn->io->event, send_cb_base);
        } else if (send_cb_base->dispose != NULL) {
            send_cb_base->dispose(send_cb_base, NULL);
        }

        conn->tls_fsm_send_cb = NULL;
    }
#endif

    /* Per-conn write timer must die before io: callback would
     * otherwise touch a dangling conn pointer if it fires during
     * io close. */
    http_write_timer_dispose(conn);

    /* The IO handle closes the underlying socket asynchronously via uv_close
     * and disposes its own event when the close callback fires. We also
     * release the ref handed to us by ZEND_ASYNC_IO_CREATE — otherwise
     * close_cb's own DEL_REF only brings the count back to 1 and the
     * async_io_t (plus its callbacks vector) leaks on server teardown. */
    if (conn->io) {
        zend_async_io_t *io = conn->io;

        /* A writev may still be in flight — the write deadline lets the destroy
         * run without waiting for it. Release what its completion would have
         * released, before the strategy that owns those references goes. */
        if (conn->out_writev_user_cb != NULL) {
            zend_async_io_write_free_cb_t user_cb = conn->out_writev_user_cb;
            void *user_data = conn->out_writev_user_data;

            conn->out_writev_user_cb   = NULL;
            conn->out_writev_user_data = NULL;
            conn->out_slices           = NULL;
            user_cb(user_data, io);
        }

        conn->io = NULL;
        /* Both completions read the connection back through this pointer, and
         * it is about to stop existing. */
        io->user_data = NULL;
        ZEND_ASYNC_IO_CLOSE(io);
        io->event.dispose(&io->event);
    }

    if (conn->strategy) {
        if (conn->strategy->cleanup) {
            conn->strategy->cleanup(conn);
        }

        http_protocol_strategy_destroy(conn->strategy);
        conn->strategy = NULL;
    }

    if (conn->parser) {
        parser_pool_return(conn->parser);
        conn->parser = NULL;
    }

    if (conn->read_buffer) {
        efree(conn->read_buffer);
    }

#ifdef HAVE_OPENSSL
    /* TLS session lives only as long as its connection. Free *after*
     * the IO handle is torn down so any in-flight write can still
     * reach drain_ciphertext — but before efree(conn) obviously. */
    if (conn->tls) {
        tls_session_free(conn->tls);
        conn->tls = NULL;
    }
    /* Plaintext queue + ring-space waiters. handler_refcount has
     * guaranteed no producer is mid-push, but a backpressured coroutine
     * may still be parked on the FIFO queue; resume them so their
     * waker_clean fires before the BIOs go away. */
    tls_release_waiters(conn);

    if (conn->tls_plaintext_bio) {
        BIO_free(conn->tls_plaintext_bio);
        conn->tls_plaintext_bio = NULL;
    }

    if (conn->tls_plaintext_bio_app) {
        BIO_free(conn->tls_plaintext_bio_app);
        conn->tls_plaintext_bio_app = NULL;
    }
#endif

    /* By here every h2 stream tied to this conn has gone through
     * stream_dtor (drains queue via h2_static_account_release_chunk)
     * and every h2 static FSM through finalize (releases pending_chunk
     * via h2_static_account_release_pending). Anything > 0 means a
     * release path was missed — catch it in debug. */
    ZEND_ASSERT(conn->static_conn_bytes_in_flight == 0);

    /* Capture server before returning the slot — conn is gone after
     * arena_free. release() drops our ref; if this was the last one,
     * http_server_state_finalize runs (arena cleanup + pefree). */
    http_server_object *owning_server = conn->server;
    conn_arena_free(http_server_arena(owning_server), conn);
    http_server_release(owning_server);
}
/* }}} */

/* {{{ http_io_req_event_t - per-await event for a single IO req.
 *
 * Problem we are solving:
 *   io->event is shared by every read AND write on this handle: libuv's
 *   io_pipe_read_cb and io_pipe_write_cb both fire NOTIFY on the same
 *   event. If the handler coroutine awaits directly on io->event, any
 *   unrelated completion (e.g. a read chunk arriving while we wait for a
 *   write, or vice-versa) would falsely wake it. Worse, zend_async_waker
 *   _clean → waker_events_dtor calls event->stop(io->event) when the
 *   coroutine resumes — and libuv_io_event_stop kills uv_read_start.
 *   For HTTP/2 streaming this means: every handler send() teardown
 *   disarms the persistent read callback, so subsequent WINDOW_UPDATE
 *   frames never reach nghttp2 and the stream deadlocks.
 *
 * Solution — an in-memory event private to one await:
 *   - Our own zend_async_event_t with no libuv backing. event->stop /
 *     dispose are self-contained; they don't touch io->event.
 *   - We register a one-shot filter callback on io->event that watches
 *     for a NOTIFY whose result matches our req. On a match it NOTIFIES
 *     our private event (waking just the expected coroutine) and
 *     detaches itself.
 *   - info() returns a human-readable description so the scheduler's
 *     deadlock / debug printout names what the coroutine is waiting on.
 *
 * Lifecycle:
 *   - Created in async_io_req_await.
 *   - Ownership transferred to the waker (trans_event=true in
 *     zend_async_resume_when). The waker disposes it after the coroutine
 *     resumes.
 *   - Our dispose detaches the filter callback from io->event if it was
 *     not already detached (i.e. if the coroutine was cancelled / timed
 *     out before the req completed). */
typedef struct http_io_req_event_s http_io_req_event_t;

typedef struct {
    zend_async_event_callback_t  base;
    http_io_req_event_t         *owner;
} http_io_req_filter_cb_t;

/* Direction is purely informational (for the info() method). The filter
 * matches by req pointer, not by direction. http_io_req_op_t lives in
 * http_connection_internal.h since http_connection_tls.c also passes
 * direction to async_io_req_await. */

struct http_io_req_event_s {
    zend_async_event_t            base;
    zend_async_io_req_t          *expected_req;
    zend_async_io_t              *io;
    http_io_req_filter_cb_t      *filter_cb;  /* NULL once detached */
    http_io_req_op_t              op;
};

static bool http_io_req_event_add_callback(
    zend_async_event_t *event, zend_async_event_callback_t *callback)
{
    return zend_async_callbacks_push(event, callback);
}

static bool http_io_req_event_del_callback(
    zend_async_event_t *event, zend_async_event_callback_t *callback)
{
    return zend_async_callbacks_remove(event, callback);
}

static bool http_io_req_event_start(zend_async_event_t *event)
{
    /* Purely in-memory — nothing to arm. */
    (void)event;
    return true;
}

static bool http_io_req_event_stop(zend_async_event_t *event)
{
    /* Purely in-memory — nothing to disarm. Crucially: we do NOT touch
     * the underlying io->event here, unlike libuv_io_event_stop which
     * would call uv_read_stop and kill our persistent read. */
    (void)event;
    return true;
}

static void http_io_req_event_detach_filter(http_io_req_event_t *ev)
{
    if (ev->filter_cb == NULL || ev->io == NULL) {
        return;
    }

    zend_async_event_t *io_event = &ev->io->event;
    (void)zend_async_callbacks_remove(io_event, &ev->filter_cb->base);
    ev->filter_cb = NULL;
}

static bool http_io_req_event_dispose(zend_async_event_t *event)
{
    if (ZEND_ASYNC_EVENT_REFCOUNT(event) > 1) {
        ZEND_ASYNC_EVENT_DEL_REF(event);
        return true;
    }

    http_io_req_event_t *ev = (http_io_req_event_t *)event;
    ZEND_ASYNC_EVENT_SET_CLOSED(&ev->base);
    http_io_req_event_detach_filter(ev);

    zend_async_callbacks_free(event);
    efree(ev);
    return true;
}

static zend_string *http_io_req_event_info(zend_async_event_t *event)
{
    http_io_req_event_t *ev = (http_io_req_event_t *)event;
    const zend_async_io_t *io = ev->io;
    const char *op = ev->op == HTTP_IO_REQ_WRITE ? "write" : "read";

    if (io == NULL) {
        return zend_strpprintf(0, "IOReq(op=%s, req=%p)", op,
                               (void *)ev->expected_req);
    }

    if (io->type == ZEND_ASYNC_IO_TYPE_TCP || io->type == ZEND_ASYNC_IO_TYPE_UDP) {
        return zend_strpprintf(0, "IOReq(op=%s, socket=" ZEND_LONG_FMT ", req=%p)",
                               op, (zend_long)io->descriptor.socket,
                               (void *)ev->expected_req);
    }

    return zend_strpprintf(0, "IOReq(op=%s, fd=" ZEND_LONG_FMT ", req=%p)",
                           op, (zend_long)io->descriptor.fd,
                           (void *)ev->expected_req);
}

/* Filter callback installed on io->event. io->event is notified for every
 * completion (read or write) on this handle; we forward only the one whose
 * result matches our expected_req. Handle-level exceptions propagate
 * unconditionally so no waiter hangs on a closed handle. */
static void http_io_req_filter_cb_fn(zend_async_event_t *io_event,
                                     zend_async_event_callback_t *callback,
                                     void *result,
                                     zend_object *exception)
{
    http_io_req_filter_cb_t *cb = (http_io_req_filter_cb_t *)callback;
    http_io_req_event_t *ev = cb->owner;

    if (ev == NULL) {
        return;
    }

    if (exception == NULL && result != ev->expected_req) {
        return;
    }

    /* One-shot: detach before notifying so dispose (which may run
     * synchronously from the waker) doesn't try to remove us twice. */
    (void)zend_async_callbacks_remove(io_event, &cb->base);
    ev->filter_cb = NULL;

    ZEND_ASYNC_CALLBACKS_NOTIFY(&ev->base, result, exception);
}

static void http_io_req_filter_cb_dispose(
    zend_async_event_callback_t *callback, zend_async_event_t *event)
{
    (void)event;
    efree(callback);
}

static http_io_req_event_t *http_io_req_event_new(
    zend_async_io_t *io, zend_async_io_req_t *req, http_io_req_op_t op)
{
    http_io_req_event_t *ev = ecalloc(1, sizeof(*ev));
    ev->base.ref_count      = 1;
    ev->base.add_callback   = http_io_req_event_add_callback;
    ev->base.del_callback   = http_io_req_event_del_callback;
    ev->base.start          = http_io_req_event_start;
    ev->base.stop           = http_io_req_event_stop;
    ev->base.dispose        = http_io_req_event_dispose;
    ev->base.info           = http_io_req_event_info;
    ev->expected_req        = req;
    ev->io                  = io;
    ev->op                  = op;

    http_io_req_filter_cb_t *cb = ecalloc(1, sizeof(*cb));
    cb->base.callback = http_io_req_filter_cb_fn;
    cb->base.dispose  = http_io_req_filter_cb_dispose;
    cb->owner         = ev;
    ev->filter_cb     = cb;

    if (!io->event.add_callback(&io->event, &cb->base)) {
        efree(cb);
        ev->filter_cb = NULL;
        efree(ev);
        return NULL;
    }

    return ev;
}
/* }}} */

/* {{{ async_io_req_await - Wait for a ZEND_ASYNC_IO_READ/WRITE request to
 *                          complete, with optional timeout in ms.
 *
 * The request returned by IO_READ/IO_WRITE may already be completed when we
 * get it (sync fast path — e.g. Windows _read fallback or EOF). Otherwise we
 * create a private http_io_req_event_t (see above), have the coroutine
 * suspend on THAT (not on the shared io->event), and let our filter
 * callback forward only the matching req completion. This keeps other
 * operations on the same io handle — notably the persistent read
 * callback — unaffected by this coroutine's wake/sleep cycle.
 *
 * Returns: true if req is completed normally, false on error/timeout. The
 * caller is always responsible for calling req->dispose(req).
 */
/* Cross-TU: also called from http_connection_tls_socket_read in
 * http_connection_tls.c. Declared in http_connection_internal.h. */
bool async_io_req_await(zend_async_io_req_t *req, zend_async_io_t *io,
                        const uint32_t timeout_ms, http_io_req_op_t op,
                        http_log_state_t *log_state)
{
    if (req->completed) {
        return true;
    }

    zend_coroutine_t *coroutine = ZEND_ASYNC_CURRENT_COROUTINE;

    if (ZEND_ASYNC_WAKER_NEW(coroutine) == NULL) {
        return false;
    }

    /* Skip per-call timeout timer for writes. libuv surfaces peer
     * RST/EOF/EPIPE through io_pipe_write_cb so a write either
     * completes or returns an exception on req — it never hangs
     * forever. Slowloris-write (peer keeps conn open but ACKs
     * slowly) is bounded by the OS TCP retransmit timeout (~30 s);
     * a per-conn rearmed write timer addresses that gap in a
     * follow-up. Reads still get the timer: a silent client could
     * hold an idle connection without triggering libuv. */
    if (timeout_ms > 0 && op == HTTP_IO_REQ_READ) {
        zend_async_resume_when(
            coroutine,
            &ZEND_ASYNC_NEW_TIMER_EVENT((zend_ulong)timeout_ms, false)->base,
            true,
            zend_async_waker_callback_timeout,
            NULL
        );
    }

    http_io_req_event_t *wait_ev = http_io_req_event_new(io, req, op);

    if (UNEXPECTED(wait_ev == NULL)) {
        return false;
    }

    /* trans_event=true → the waker takes ownership and disposes the event
     * after the coroutine resumes; dispose detaches our filter from
     * io->event. */
    zend_async_resume_when(coroutine, &wait_ev->base, true,
                           zend_async_waker_callback_resolve, NULL);

    ZEND_ASYNC_SUSPEND();
    zend_async_waker_clean(coroutine);

    if (EG(exception) != NULL) {
        /* Timeout exception — clear it if we can still use the req
         * (sometimes libuv completes just before the timer fires). */
        if (req->completed && instanceof_function(
                EG(exception)->ce,
                ZEND_ASYNC_GET_EXCEPTION_CE(ZEND_ASYNC_EXCEPTION_TIMEOUT))) {
            http_logf_debug(log_state,
                            "connection.io.timeout_race ce=%s",
                            ZSTR_VAL(EG(exception)->ce->name));
            zend_clear_exception();
            return true;
        }
        /* I/O exception from the reactor (io_pipe_write_cb etc.) is
         * delivered BOTH on req->exception and, via the waker resolve
         * path, into EG. The caller inspects req->exception as the
         * canonical signal; the EG copy would otherwise surface as an
         * uncaught top-level exception on the next handler suspend
         * — reproducible under concurrent h2+TLS load via h2load.
         *
         * Narrow the clear strictly to InputOutputException. Any other
         * exception here (cancellation from cb_on_stream_close on peer
         * RST, user-thrown via ZEND_ASYNC_CANCEL, deadlock signal,
         * etc.) is an external control-flow event the handler must
         * see — do NOT silence those. */
        if (instanceof_function(EG(exception)->ce,
                ZEND_ASYNC_GET_EXCEPTION_CE(ZEND_ASYNC_EXCEPTION_INPUT_OUTPUT))) {
            http_logf_debug(log_state,
                            "connection.io.absorbed ce=%s op=%d",
                            ZSTR_VAL(EG(exception)->ce->name), (int)op);
            zend_clear_exception();
        }

        return false;
    }

    return req->completed;
}
/* }}} */

/* {{{ Per-connection write deadline timer.
 *
 * One timer struct + one callback per conn (lazy-created). Each send
 * rearms it; successful completion stops it. Fire path force-closes
 * io which propagates an exception to the suspended writer's req.
 */
typedef struct {
    zend_async_event_callback_t  base;
    http_connection_t           *conn;
} http_write_timer_cb_t;

static void http_write_timer_cb_dispose(zend_async_event_callback_t *cb,
                                        zend_async_event_t *event)
{
    (void)event;
    efree(cb);
}

static void http_write_timer_cb_fn(zend_async_event_t *event,
                                   zend_async_event_callback_t *callback,
                                   void *result,
                                   zend_object *exception)
{
    (void)event; (void)result; (void)exception;
    http_write_timer_cb_t *cb = (http_write_timer_cb_t *)callback;

    if (cb->conn == NULL) {
        return;
    }

    http_connection_t *conn = cb->conn;

    conn->write_timed_out = true;
    conn->keep_alive = false;

    /* Wake whoever is parked on the outbound path: the write they are waiting
     * on is not coming, and every one of them re-reads write_timed_out. */
    async_plain_event_fire(conn->out_idle_event);
    async_plain_event_fire(conn->out_drain_event);

#ifdef HAVE_OPENSSL
    /* The ciphertext in flight sits in the session's own ring, so the destroy
     * below waits for its completion. */
    if (conn->tls != NULL) {
        http_connection_tls_abandon_send(conn);
    }
#endif

    /* The close belongs to the destroy, and only there: it is the one path that
     * pairs the close with the dispose the reactor needs to free the handle. It
     * force-fails the write in flight too — closing the io marks any pending
     * request with an error, which is what wakes a writer suspended in
     * async_io_req_await. */
    http_connection_destroy(conn);
}

static bool http_write_timer_arm(http_connection_t *conn, const uint32_t ms)
{
    if (conn->write_timer == NULL) {
        zend_async_timer_event_t *t =
            ZEND_ASYNC_NEW_TIMER_EVENT((zend_ulong)ms, false);

        if (UNEXPECTED(t == NULL)) {
            return false;
        }
        /* Mark MULTISHOT — required by ZEND_ASYNC_TIMER_REARM (libuv_timer_rearm
         * silently rejects non-multishot timers; the next arm would no-op,
         * leaving the timer stopped with rc=0, and the matching
         * http_write_timer_stop would call .stop() on a rc=0 event which
         * falls through EVENT_STOP_PROLOGUE and STEALS a count from the
         * shared active_event_count global → eventual false-positive
         * Async\DeadlockError. Surfaced under h2spec at test #73 as the
         * h2spec_server.php deadlock investigated 2026-04-28. */
        ZEND_ASYNC_TIMER_SET_MULTISHOT(t);
        http_write_timer_cb_t *cb = (http_write_timer_cb_t *)
            ZEND_ASYNC_EVENT_CALLBACK_EX(http_write_timer_cb_fn, sizeof(*cb));

        if (UNEXPECTED(cb == NULL)) {
            t->base.dispose(&t->base);
            return false;
        }

        cb->base.dispose = http_write_timer_cb_dispose;
        cb->conn = conn;

        if (!t->base.add_callback(&t->base, &cb->base)) {
            efree(cb);
            t->base.dispose(&t->base);
            return false;
        }

        conn->write_timer    = &t->base;
        conn->write_timer_cb = &cb->base;

        if (!t->base.start(&t->base)) {
            return false;
        }

        return true;
    }
    /* Reuse: rearm to (now + ms). */
    zend_async_timer_event_t *t = (zend_async_timer_event_t *)conn->write_timer;
    ZEND_ASYNC_TIMER_REARM(t, (zend_ulong)ms, 0);
    return true;
}

static void http_write_timer_stop(http_connection_t *conn)
{
    if (conn->write_timer == NULL) {
        return;
    }
    /* Skip if already stopped — calling .stop() on a timer with rc=0
     * falls through EVENT_STOP_PROLOGUE and the body's unconditional
     * DECREASE_EVENT_COUNT steals a count from another event. Belt-
     * and-braces guard alongside the MULTISHOT flag in arm(). */
    if (conn->write_timer->loop_ref_count == 0) {
        return;
    }

    conn->write_timer->stop(conn->write_timer);
}

void http_connection_stop_write_deadline(http_connection_t *conn)
{
    http_write_timer_stop(conn);
}

static void http_write_timer_dispose(http_connection_t *conn)
{
    if (conn->write_timer_cb != NULL) {
        http_write_timer_cb_t *cb = (http_write_timer_cb_t *)conn->write_timer_cb;
        cb->conn = NULL;  /* defensive: in-flight callback won't touch conn */
        if (conn->write_timer != NULL) {
            zend_async_callbacks_remove(conn->write_timer, conn->write_timer_cb);
        } else if (conn->write_timer_cb->dispose != NULL) {
            conn->write_timer_cb->dispose(conn->write_timer_cb, NULL);
        }

        conn->write_timer_cb = NULL;
    }

    if (conn->write_timer != NULL) {
        conn->write_timer->dispose(conn->write_timer);
        conn->write_timer = NULL;
    }
}
/* }}} */

/* h2 has no request boundary — push the read deadline on any inbound activity. */
static void http_connection_note_inbound_h2(http_connection_t *conn)
{
    if (conn->protocol_type == HTTP_PROTOCOL_HTTP2
        && conn->read_timeout_ms > 0) {
        conn->deadline_ms = ZEND_ASYNC_NOW() + conn->read_timeout_ms;
    }
}

/* {{{ HTTP/1 connection deadline.
 *
 * One timeout per phase, see deadline_ms. A deadline that ran while a response
 * was leaving would end the connection under it, so the start waits for the
 * output to run dry; what is stamped then is a whole timeout from that moment. */
static bool out_tail_idle(const http_connection_t *conn);

static bool http1_output_busy(const http_connection_t *conn)
{
#ifdef HAVE_OPENSSL
    if (conn->tls != NULL) {
        return http_connection_tls_output_busy(conn);
    }
#endif

    return !out_tail_idle(conn);
}

static void http1_deadline_start(http_connection_t *conn, const uint32_t timeout_ms)
{
    const bool deferred = timeout_ms > 0 && http1_output_busy(conn);

    conn->deferred_deadline_ms = deferred ? timeout_ms : 0;
    conn->deadline_ms = (deferred || timeout_ms == 0) ? 0 : ZEND_ASYNC_NOW() + timeout_ms;
}

/* A request is being handled. Called where the handler pins the connection and
 * nowhere earlier: until then the deadline is what ends a connection whose
 * dispatch came to nothing. */
static void http1_deadline_suspend(http_connection_t *conn)
{
    conn->awaiting_request = false;
    conn->deferred_deadline_ms = 0;
    conn->deadline_ms = 0;
}

void http1_deadline_note_request_bytes(http_connection_t *conn)
{
    if (EXPECTED(!conn->awaiting_request)) {
        return;
    }

    conn->awaiting_request = false;
    http1_deadline_start(conn, conn->read_timeout_ms);
}

bool http1_finish_draining(http_connection_t *conn)
{
    if (EXPECTED(!conn->request_draining)) {
        return false;
    }

    conn->request_draining = false;
    http_parser_clear_request(conn->parser);
    conn->awaiting_request = true;
    http1_deadline_start(conn, conn->keepalive_timeout_ms);

    return true;
}

bool http1_abandon_draining(http_connection_t *conn)
{
    if (EXPECTED(!conn->request_draining)) {
        return false;
    }

    conn->parse_error_handled = 1;
    conn->keep_alive = false;
    /* The answer may still be unread. */
    http_connection_linger_begin(conn);

    return true;
}

void http1_deadline_note_output_idle(http_connection_t *conn)
{
    if (conn->deferred_deadline_ms > 0) {
        http1_deadline_start(conn, conn->deferred_deadline_ms);
    }
}
/* }}} */

/* {{{ http_connection_handle_read_completion
 *
 * Process whatever just landed in conn->read_buffer (via either a
 * sync-complete ZEND_ASYNC_IO_READ or the async read callback) and
 * feed it into the protocol parser.
 *
 * Return value:
 *   true  → caller should re-arm another read (more bytes needed —
 *           either still parsing headers, or streaming body chunks
 *           into an already-dispatched request).
 *   false → the connection has been handed off or destroyed; caller
 *           must not touch it. Either:
 *             - parse error → destroyed
 *             - parser reached on_message_complete → the handler
 *               coroutine owns conn now, it re-arms for keep-alive
 *               itself.
 */
static bool http_connection_handle_read_completion(http_connection_t *conn,
                                                   bool *should_destroy_out)
{
    *should_destroy_out = false;

    if (UNEXPECTED(!conn->protocol_detected) && !detect_and_assign_protocol(conn)) {
        return true;  /* Need more data for detection — caller re-arms */
    }

    if (!conn->strategy || !conn->strategy->feed) {
        *should_destroy_out = true;
        return false;
    }

    /* Feed the buffered chunk into the protocol parser. feed() may
     * synchronously fire on_request_ready from inside llhttp's
     * on_headers_complete — at that point a handler coroutine is
     * enqueued. llhttp pauses at on_message_complete so any pipelined
     * bytes that follow stay in our buffer for the next request. */
    http1_deadline_note_request_bytes(conn);

    size_t consumed = 0;
    const int result = conn->strategy->feed(
        conn->strategy, conn, conn->read_buffer, conn->read_buffer_len, &consumed);

    /* A dispatch callback requested teardown mid-feed (handler coroutine
     * spawn failure). http_connection_destroy deferred on in_parser_feed;
     * now that feed has unwound, hand the destroy back to the caller. */
    if (UNEXPECTED(conn->destroy_pending) && conn->handler_refcount == 0) {
        *should_destroy_out = true;
        return false;
    }

    if (result < 0) {
        /* RFC 9112 §5.4 / 9110 §15.5: emit a 4xx before close so the
         * peer learns *why* its request was rejected (vs an opaque
         * TCP RST). Two sub-paths:
         *
         *   - Handler already dispatched (mid-stream body limit hit
         *     after on_headers_complete): cancel the handler coroutine
         *     via the helper. It decides Case A / Case B based on
         *     whether user PHP has begun running, and emits or
         *     suppresses our 4xx accordingly. Handler dispose owns
         *     destroy from there — we return should_destroy=false.
         *
         *   - No handler dispatched (URI / header limit hit before
         *     on_headers_complete, or Content-Length pre-checked in
         *     on_headers_complete): emit the 4xx ourselves and signal
         *     destroy via should_destroy=true. The drain the refusal
         *     opened holds that destroy back and keeps reading, so the
         *     read is disarmed and its req disposed when the drain
         *     ends, not here.
         */
        /* Multishot read may keep delivering chunks after the parser
         * latched its error — the kernel's recv buffer was already full
         * when feed() returned <0. Each subsequent tick re-feeds the
         * same parse error. Guard against double-counting telemetry +
         * double-emitting the 4xx by latching parse_error_handled on
         * the first tick. */
        if (conn->parse_error_handled) {
            *should_destroy_out = (conn->current_request == NULL);
            return false;
        }

        if (conn->current_request != NULL) {
            /* Handler was dispatched. Two sub-cases:
             *   - coroutine != NULL: this is the first parse-error tick
             *     for this request; cancel the handler so dispose can
             *     build the 4xx from the HttpException.
             *   - coroutine == NULL: a prior multishot tick already
             *     cancelled the handler. Dispose owns the response.
             *     Don't re-enter emit_parse_error — that path would
             *     double-count the parse-error telemetry counter for
             *     a single logical event. */
            if (conn->current_request->coroutine != NULL) {
                http_connection_cancel_handler_for_parse_error(conn);
            }
            *should_destroy_out = false;
            return false;
        }

        if (conn->parser != NULL && !http1_abandon_draining(conn)) {
            (void)http_connection_emit_parse_error(conn, conn->parser);
        }
        *should_destroy_out = true;
        return false;
    }

    http1_connection_send_continue(conn);

    /* Shift any unconsumed bytes (pipelined tail) down to the buffer
     * start so the next feed sees them at offset 0. */
    if (consumed < conn->read_buffer_len) {
        const size_t remaining = conn->read_buffer_len - consumed;
        memmove(conn->read_buffer, conn->read_buffer + consumed, remaining);
        conn->read_buffer_len = remaining;
    } else {
        conn->read_buffer_len = 0;
    }

    /* If the parser has reached on_message_complete, the body is
     * fully materialised. The handler coroutine (already queued or
     * running) will take over. Mark request_in_flight so the multishot
     * read callback buffers further bytes without parsing — handler
     * dispose drains the pipelined tail before clearing the flag. */
    if (conn->parser && http_parser_is_complete(conn->parser)) {
        if (http1_finish_draining(conn)) {
            return conn->read_buffer_len == 0
                || http_connection_handle_read_completion(conn, should_destroy_out);
        }

        conn->request_in_flight = true;
        return false;
    }

    /* Still need more data — either headers not done, or body chunks
     * still streaming. Caller re-arms. */
    return true;
}
/* }}} */

/* {{{ http_connection_read_callback_dispose
 *
 * Default dispose for the persistent read callback. Just efrees — the
 * connection owns conn->read_cb explicitly and has already nulled the
 * back-reference by the time this fires (either from the event's own
 * teardown after ZEND_ASYNC_IO_CLOSE or from our own RELEASE call).
 */
static void http_connection_read_callback_dispose(
    zend_async_event_callback_t *callback,
    zend_async_event_t *event)
{
    (void)event;
    efree(callback);
}
/* }}} */

/* {{{ http_connection_read_callback_fn
 *
 * Event-loop callback fired from io->event.notify when a read or any
 * other io-bound notification lands. We filter by active_req — if the
 * notify isn't for our outstanding read (e.g. a write completion that
 * fired during dispatch), we ignore it.
 */
static void http_connection_read_callback_run(
    zend_async_event_t *event,
    zend_async_event_callback_t *callback,
    void *result,
    zend_object *exception)
{
    (void)event;
    http_connection_read_cb_t *rcb = (http_connection_read_cb_t *)callback;
    http_connection_t *conn = rcb->conn;

    /* This callback is a persistent listener on io->event, which is
     * shared by ALL IO operations (both read and write) on this handle.
     * When a write completes (e.g. from http_connection_send in the
     * handler coroutine), ZEND_ASYNC_CALLBACKS_NOTIFY fires on the
     * same io->event, so we receive that notification too.
     *
     * We distinguish "our" read completion from other operations by
     * comparing the result pointer against active_req — each
     * ZEND_ASYNC_IO_READ/WRITE creates a unique io_req_t.
     *
     * active_req is set by http_connection_read and cleared here after processing.
     * Between http_connection_read calls it stays NULL, which also filters out
     * any write completions that arrive while no read is outstanding. */
    if (UNEXPECTED(conn == NULL || rcb->active_req == NULL)) {
        return;
    }

    if (UNEXPECTED(result != rcb->active_req)) {
        return;
    }

    zend_async_io_req_t *req = rcb->active_req;

    /* Multishot: req stays alive until a terminal event (EOF/error), each
     * chunk fires this callback with completed=false. One-shot / sync paths
     * arrive with completed=true and must dispose the req. */
    const bool terminal = req->completed;
    const bool err = (exception != NULL) || (req->exception != NULL);
    const ssize_t bytes_read = req->transferred;

    if (UNEXPECTED(req->exception != NULL)) {
        OBJ_RELEASE(req->exception);
        req->exception = NULL;
    }

    if (UNEXPECTED(terminal)) {
        rcb->active_req = NULL;
        req->dispose(req);
    }

    if (UNEXPECTED(err || bytes_read <= 0)) {
        if (!terminal) {
            rcb->active_req = NULL;
            conn->io->event.stop(&conn->io->event);
            req->dispose(req);
        }
#ifdef HAVE_HTTP_SERVER_WEBSOCKET
        /* WS peer-close: a handler may be suspended in recv() waiting on
         * the session. Mark the session peer-closed BEFORE the deferred-
         * destroy check below so recv() wakes, returns NULL (graceful
         * EOS), and the handler exits; its dispose drops handler_refcount
         * and the deferred destroy then fires. */
        if (conn->protocol_type == HTTP_PROTOCOL_WEBSOCKET && conn->strategy != NULL) {
            extern struct ws_session_t *ws_strategy_get_session(http_protocol_strategy_t *);
            extern void ws_session_mark_peer_closed(struct ws_session_t *);
            ws_session_mark_peer_closed(ws_strategy_get_session(conn->strategy));
        }
#endif
        /* A read error stands for a write failure the completion could not
         * report; a clean EOF does not — the peer that shut its write half down
         * goes on reading, and this flag means "output can no longer reach the
         * peer". The write side reports for itself, so this only latches. */
        if (err) {
            conn->write_failed = true;
        }

        http_connection_cancel_handler_for_peer_gone(conn, err, conn->request_in_flight);

        async_plain_event_fire(conn->out_idle_event);
        async_plain_event_fire(conn->out_drain_event);

        /* What the wait was waiting for: the peer has stopped, so the receive
         * buffer is empty and the close carries the response instead of a
         * reset. */
        http_connection_linger_end(conn);

        /* Defer destroy if a handler is in flight or the read_buffer holds
         * a pipelined tail — flagging keep_alive=false makes handler dispose
         * tear the conn down once it (and any pipelined chain) has finished
         * responding. Without this, an EOF from a peer that sent its last
         * request and shut down the write half kills mid-flight responses. */
        if (conn->request_in_flight || conn->read_buffer_len > 0
#ifdef HAVE_HTTP_SERVER_WEBSOCKET
            /* A committed WS connection keeps no request_in_flight (frames
             * must keep feeding the strategy), so defer on the live WS
             * handler instead — its dispose owns teardown. */
            || (conn->protocol_type == HTTP_PROTOCOL_WEBSOCKET
                && conn->handler_refcount > 0)
#endif
           ) {
            conn->keep_alive = false;
            return;
        }

        http_connection_destroy(conn);
        return;
    }

    conn->read_buffer_len += bytes_read;
    http_connection_note_inbound_h2(conn);

    /* Multishot keeps the reader armed, so dropping the chunk is the whole
     * drain; a terminal completion re-arms below. */
    if (UNEXPECTED(conn->linger_close)) {
        http_connection_linger_note_inbound(conn);

        if (terminal) {
            http_connection_read(conn);
        }

        return;
    }

    /* Re-entrancy guard: a handler coroutine is currently in flight (possibly
     * suspended at an await), so the parser must not run — feeding new bytes
     * could on_message_complete and dispatch a *second* handler on the same
     * conn while the first one's response slot is still live. Just buffer the
     * tail; handler dispose will pull it out via handle_read_completion.
     * A full buffer stops the read here, in the callback that filled it and
     * before libuv asks alloc_cb for room that is not there. */
    if (!terminal && conn->request_in_flight) {
        if (conn->read_buffer_len >= conn->read_buffer_size) {
            http_connection_read_pause(conn);
        }

        return;
    }

    bool should_destroy = false;

    if (!http_connection_handle_read_completion(conn, &should_destroy)) {
        if (should_destroy) {
            http_connection_destroy(conn);
        }
        /* Multishot reader stays armed on the same req; alloc_cb will
         * point libuv at the correct offset on the next chunk. */
        return;
    }

    /* Still need more data. In multishot the reader is already armed on the
     * same req — just wait for the next chunk. Only re-arm for the rare
     * terminal-but-need-more-data case (sync fast path on a non-EOF
     * completion is not expected, but defensive). */
    if (terminal) {
        http_connection_read(conn);
    }
}

static void http_connection_read_callback_fn(
    zend_async_event_t *event,
    zend_async_event_callback_t *callback,
    void *result,
    zend_object *exception)
{
    http_oom_scope_t oom_scope;
    http_oom_scope_begin(&oom_scope);
    http_connection_read_callback_run(event, callback, result, exception);
    http_oom_scope_forgive(&oom_scope);
}
/* }}} */

/* Stops the socket read: disposing the armed multishot request is the
 * reactor's own uv_read_stop, which libuv honours inside the read loop that
 * filled the buffer. Without it alloc_cb could only answer "no room" with an
 * empty buffer, which libuv reports as UV_ENOBUFS and the reactor as a read
 * error — the connection closed with every unread request. */
static void http_connection_read_pause(http_connection_t *conn)
{
    zend_async_io_req_t *const req = conn->read_cb != NULL ? conn->read_cb->active_req : NULL;

    if (req == NULL) {
        return;
    }

    conn->read_cb->active_req = NULL;
    conn->read_paused = true;
    req->dispose(req);
}

bool http_connection_read_resume(http_connection_t *conn)
{
    if (!conn->read_paused || conn->io == NULL || conn->read_cb == NULL) {
        return true;
    }

    /* Waiting for half the buffer rather than one free byte: the handler
     * behind each pipelined request frees only that request's bytes, and
     * resuming on those would stop and start the read once per request. */
    if (conn->request_in_flight && conn->read_buffer_len > conn->read_buffer_size / 2) {
        return true;
    }

    zend_async_io_req_t *const req = ZEND_ASYNC_IO_READ(
        conn->io,
        conn->read_buffer + conn->read_buffer_len,
        conn->read_buffer_size - conn->read_buffer_len);

    if (req == NULL) {
        return false;
    }

    conn->read_paused = false;

    /* Answered on the spot: the handle is at EOF, or the Windows sync read,
     * which a live listener rules out. No read is armed after it, so the
     * bytes join the buffer and the read stays paused for the next resume;
     * an end of input means the peer has stopped. */
    if (UNEXPECTED(req->completed)) {
        const ssize_t bytes_read = req->exception == NULL ? req->transferred : -1;

        if (req->exception != NULL) {
            OBJ_RELEASE(req->exception);
            req->exception = NULL;
        }

        req->dispose(req);

        if (bytes_read > 0) {
            conn->read_buffer_len += (size_t) bytes_read;
            conn->read_paused = true;
        } else {
            conn->keep_alive = false;
        }

        return true;
    }

    conn->read_cb->active_req = req;
    return true;
}

/* Per-chunk allocator wired into conn->io->alloc_cb. Hands the reactor
 * the next free slice of read_buffer so multishot keeps writing at the
 * correct offset across requests and pipelined tails. */
static void http_connection_alloc_cb(zend_async_io_t *io, size_t suggested, zend_async_buf_t *out)
{
    (void)suggested;
    http_connection_t *conn = (http_connection_t *) io->user_data;

    if (UNEXPECTED(conn == NULL || conn->read_buffer_len >= conn->read_buffer_size)) {
        out->base = NULL;
        out->len  = 0;
        return;
    }

    out->base = conn->read_buffer + conn->read_buffer_len;
    out->len  = conn->read_buffer_size - conn->read_buffer_len;
}

/* {{{ http_connection_read */
bool http_connection_read(http_connection_t *conn)
{
    zend_async_io_req_t *req = NULL;

    /* A sync completion arms the next read from here rather than through a
     * call back into this function: the drain empties read_buffer on every
     * pass, so a recursion would carry no bound of its own. */
    for (;;) {
        if (conn->read_buffer_len >= conn->read_buffer_size) {
            http_connection_destroy(conn);
            return false;
        }

        req = ZEND_ASYNC_IO_READ(
            conn->io,
            conn->read_buffer + conn->read_buffer_len,
            conn->read_buffer_size - conn->read_buffer_len);

        if (req == NULL) {
            http_connection_destroy(conn);
            return false;
        }

        /* Sync-complete fast path — no need to arm a callback. */
        if (req->completed) {
            const bool err = (req->exception != NULL);
            const ssize_t bytes_read = req->transferred;

            if (req->exception != NULL) {
                OBJ_RELEASE(req->exception);
                req->exception = NULL;
            }

            req->dispose(req);

            if (err || bytes_read <= 0) {
                http_connection_linger_end(conn);
                http_connection_destroy(conn);
                return false;
            }

            conn->read_buffer_len += bytes_read;
            http_connection_note_inbound_h2(conn);

            /* The drain lives on the armed read and this path has none: the
             * sync completion is one-shot, so the next pass carries it. */
            if (UNEXPECTED(conn->linger_close)) {
                http_connection_linger_note_inbound(conn);
                continue;
            }

            bool should_destroy = false;

            if (!http_connection_handle_read_completion(conn, &should_destroy)) {
                if (should_destroy) {
                    http_connection_destroy(conn);
                }

                return false;
            }

            /* Headers still incomplete — arm again. */
            continue;
        }

        break;
    }

    /* Async path: allocate the persistent read callback on first use
     * and attach it to io->event. Subsequent arms only update
     * active_req.
     *
     * NOTE: the `size` argument to ZEND_ASYNC_EVENT_CALLBACK_EX is the
     * TOTAL allocation size (the API asserts it >= sizeof base) — not
     * extra bytes beyond the base. Passing the wrong value here is a
     * heap-buffer overflow waiting to happen. */
    if (conn->read_cb == NULL) {
        http_connection_read_cb_t *rcb = (http_connection_read_cb_t *)
            ZEND_ASYNC_EVENT_CALLBACK_EX(http_connection_read_callback_fn,
                                          sizeof(http_connection_read_cb_t));

        if (rcb == NULL) {
            req->dispose(req);
            http_connection_destroy(conn);
            return false;
        }

        rcb->base.dispose = http_connection_read_callback_dispose;
        rcb->conn = conn;
        rcb->active_req = NULL;

        if (!conn->io->event.add_callback(&conn->io->event, &rcb->base)) {
            http_connection_read_callback_dispose(&rcb->base, NULL);
            req->dispose(req);
            http_connection_destroy(conn);
            return false;
        }

        conn->read_cb = rcb;
    }

    conn->read_cb->active_req = req;
    return true;
}
/* }}} */

/* Defined below, with the fire-and-forget writers that share it; forward-declared
 * here because the awaiting send path needs it on its submit-failure branch too. */
static void http_absorb_io_submission_exception(const http_connection_t *conn, const char *op);

static bool out_wait_for_tail(http_connection_t *conn);

/* {{{ http_connection_send_raw
 *
 * Synchronous socket-level send (from a coroutine — uses async_io_req_await).
 * One IO_WRITE for the whole buffer: libuv absorbs a partial write itself, so
 * the completion reports either @p len bytes or an error.
 *
 * Factored out of the public http_connection_send() so the TLS path can
 * produce ciphertext via tls_write_plaintext + tls_drain_ciphertext and
 * feed that ciphertext straight into the socket without reintroducing
 * the TLS branch on the inner loop. Internal — direct callers are the
 * plaintext path and the TLS encrypt path.
 */
bool http_connection_send_raw(http_connection_t *conn,
                                     const char *data, const size_t len)
{
    if (len == 0) {
        return true;
    }

    if (UNEXPECTED(conn->write_timed_out || conn->write_failed)) {
        return false;
    }

    const uint32_t write_timeout_ms = conn->write_timeout_ms;

    /* Arm the per-conn write deadline once for the whole send. The
     * timer fires only if the entire send (across multiple await
     * iterations) takes longer than write_timeout_ms. */
    if (write_timeout_ms > 0 && !http_write_timer_arm(conn, write_timeout_ms)) {
        return false;
    }

    if (UNEXPECTED(!out_wait_for_tail(conn))) {
        if (write_timeout_ms > 0) {
            http_write_timer_stop(conn);
        }

        return false;
    }

    /* Single-shot submit. uv_write is all-or-error from the caller's
     * perspective: io_pipe_write_cb sets transferred = max_size on
     * status==0 or transferred = -1 with an exception on failure. The
     * pre-existing while-loop iterating on partial-write was dead code:
     * partial absorption is handled internally by libuv (uv_try_write
     * + EPOLLOUT-driven drain). */
    bool ok_total = false;
    zend_async_io_req_t *req = ZEND_ASYNC_IO_WRITE(conn->io, data, len);

    if (req != NULL) {
        const bool ok = async_io_req_await(req, conn->io, write_timeout_ms,
                                           HTTP_IO_REQ_WRITE,
                                           conn->log_state);
        const bool had_exc = (req->exception != NULL);

        if (had_exc) {
            OBJ_RELEASE(req->exception);
            req->exception = NULL;
        }

        const ssize_t transferred = req->transferred;
        req->dispose(req);
        ok_total = ok && !had_exc && transferred == (ssize_t)len;
    } else {
        /* Submit failed synchronously: uv_write() returned an error (e.g. EPIPE
         * to a peer that's already gone), so ZEND_ASYNC_IO_WRITE left an
         * AsyncException in EG and returned NULL. Unlike a completion failure
         * — which async_io_req_await() absorbs — this awaiting path never went
         * through await, so the submit exception must be absorbed here too (the
         * fire-and-forget writers below already do). Reporting the failure
         * through the return value lets the caller raise the canonical,
         * CATCHABLE signal (HttpException 499 "stream closed by peer"); leaking
         * the reactor exception to the top level would take the whole server
         * down on a single dropped connection. */
        http_absorb_io_submission_exception(conn, __func__);
    }

    if (write_timeout_ms > 0) {
        http_write_timer_stop(conn);
    }

    if (UNEXPECTED(conn->write_timed_out)) {
        return false;
    }

    return ok_total;
}
/* }}} */

/* {{{ http_connection_send_strv_awaited
 *
 * Vectored plaintext send the caller waits for. Slots go out in array order;
 * every reference is consumed whatever happens, including a cancellation while
 * parked — the reactor holds them until libuv is done, which is exactly what
 * the awaited single-buffer write cannot promise. */
static void strv_release(zend_string *const *bufs, const unsigned nbufs)
{
    for (unsigned i = 0; i < nbufs; i++) {
        zend_string_release(bufs[i]);
    }
}

bool http_connection_send_strv_awaited(http_connection_t *conn,
                                       zend_string *const *bufs,
                                       const unsigned nbufs)
{
    /* The one refusal that neither throws nor consumes: unrecognisable after. */
    ZEND_ASSERT(nbufs > 0);

    if (UNEXPECTED(conn->write_timed_out)) {
        strv_release(bufs, nbufs);
        return false;
    }

    const uint32_t write_timeout_ms = conn->write_timeout_ms;

    if (write_timeout_ms > 0 && !http_write_timer_arm(conn, write_timeout_ms)) {
        strv_release(bufs, nbufs);
        return false;
    }

    if (UNEXPECTED(!out_wait_for_tail(conn))) {
        strv_release(bufs, nbufs);

        if (write_timeout_ms > 0) {
            http_write_timer_stop(conn);
        }

        return false;
    }

    size_t total = 0;

    for (unsigned i = 0; i < nbufs; i++) {
        total += ZSTR_LEN(bufs[i]);
    }

    bool ok_total = false;
    zend_async_io_req_t *req = ZEND_ASYNC_IO_WRITEV_AWAITED(conn->io, bufs, nbufs);

    if (req != NULL) {
        const bool ok = async_io_req_await(req, conn->io, write_timeout_ms,
                                           HTTP_IO_REQ_WRITE, conn->log_state);
        const bool had_exc = (req->exception != NULL);

        if (had_exc) {
            OBJ_RELEASE(req->exception);
            req->exception = NULL;
        }

        /* All-or-nothing is libuv's contract, not this comparison's: on success
         * the completion reports the sum the reactor was handed. The check is
         * an assertion against a reactor that ever reports less. */
        const ssize_t transferred = req->transferred;
        req->dispose(req);
        ok_total = ok && !had_exc && transferred == (ssize_t)total;
    } else {
        /* Past the guard every refusal has released the slots already. */
        http_absorb_io_submission_exception(conn, __func__);
    }

    if (write_timeout_ms > 0) {
        http_write_timer_stop(conn);
    }

    if (UNEXPECTED(conn->write_timed_out)) {
        return false;
    }

    return ok_total;
}
/* }}} */

/* {{{ http_connection_send_str_owned
 *
 * One-slot http_connection_send_strv_owned: transfer ownership of @p body and
 * return without parking the calling coroutine. On a kernel-level write error
 * libuv closes the io and the next read surfaces the failure to the read FSM,
 * which tears the connection down — the just-finished handler does not need to
 * know.
 */
/* Batched fire-and-forget: amortises N back-to-back writes to one
 * socket into a single in-flight uv_write + a growing pending buffer.
 *
 * Workaround for libuv 1.52's uv_write2 inline-write fast path: it
 * only kicks in when stream->write_queue_size == 0 at submit time, and
 * uv__write_req_finish does not zero the counter — that happens later
 * in uv__write_callbacks, fired from the loop's pending_queue. Back-
 * to-back writes from multiple stream coroutines (HTTP/2 multiplex)
 * force every write past the first into the slow EPOLLOUT-arming
 * path, which on the io_uring backend triggers uv__epoll_ctl_prep
 * and eventually io_uring_enter — orders of magnitude more syscalls
 * than necessary.
 *
 * Solution: only one uv_write is outstanding at a time. Subsequent
 * sends append into conn->out_pending_buf. The completion callback
 * (fired from inside uv__write_callbacks, where write_queue_size has
 * just been decremented) drains the pending buffer with one more
 * uv_write — that submit takes the fast path because the counter is
 * now zero. Chain continues until pending is empty.
 *
 * Plaintext only: TLS uses tls_cipher_inflight via the BIO ring path.
 * Caller transfers ownership of `buf` (emalloc'd); the reactor — or
 * the append-into-pending path here — owns it after this call. */
/* h2 emit re-drive — defined in src/http2/http2_strategy.c when HAVE_HTTP2
 * is set; falls back to a static no-op so no-HTTP/2 builds still link. */
#ifdef HAVE_HTTP2
extern void http2_conn_notify_emit(http_connection_t *conn);
#else
static inline void http2_conn_notify_emit(http_connection_t *conn) { (void)conn; }
#endif

/* Absorb the PHP exception left behind when a fire-and-forget IO submit
 * (ZEND_ASYNC_IO_WRITE_EX / WRITEV) returns NULL. The reactor throws on
 * submit failure — broken pipe, connection reset, write timeout — but a
 * fire-and-forget write has no coroutine to receive it, so it stays in
 * EG(exception) and surfaces later as a spurious failure on an unrelated
 * path (async_new_coroutine refuses to spawn while EG(exception) is set,
 * which is how a peer disconnect on response N crashed dispatch of the
 * pipelined request N+1). A submit failure is always a transport error
 * and the caller already treats the NULL return as "retire the
 * connection" — log the text and clear it. Mirrors the TLS-side
 * tls_absorb_io_submission_exception. */
static void http_absorb_io_submission_exception(const http_connection_t *conn,
                                                const char *op)
{
    if (EG(exception) == NULL) {
        return;
    }

    zend_object *exc = EG(exception);
    zval rv;
    zval *msg_zv = zend_read_property_ex(
        exc->ce, exc, ZSTR_KNOWN(ZEND_STR_MESSAGE), 1, &rv);
    const char *msg =
        (msg_zv != NULL && Z_TYPE_P(msg_zv) == IS_STRING && Z_STRLEN_P(msg_zv) > 0)
            ? Z_STRVAL_P(msg_zv) : "(no message)";

    http_logf_debug(conn->log_state,
        "connection.io.submission_absorbed op=%s ex=%s msg=%s",
        op, ZSTR_VAL(exc->ce->name), msg);

    zend_clear_exception();
}

/* Defined below, after the high/low-water helpers. */
static void out_signal_drain(http_connection_t *conn);
static void out_signal_idle(http_connection_t *conn);

/* Shared tail for batched-send completion callbacks: clears the in-flight flag,
 * re-drives the h2 emit, and finalises a deferred destroy once the emit has
 * nothing left to add. A connection whose write failed is not asked: the
 * re-drive would build frames for an io the peer has already left, and its own
 * submit failure would come straight back here. */
static void http_send_batched_finish(http_connection_t *conn)
{
    conn->out_in_flight = false;
    conn->out_in_flight_bytes = 0;
    http_write_timer_stop(conn);

    const bool destroying =
        conn->destroy_pending && conn->handler_refcount == 0;

    if (UNEXPECTED(destroying)) {
        /* Cleared before the emit: a submit that fails synchronously completes
         * from inside it and re-enters here, and that nested call must not run
         * the destroy under this frame. */
        conn->destroy_pending = false;
    } else {
        out_signal_idle(conn);
        out_signal_drain(conn);
    }

    if (EXPECTED(!conn->write_failed)) {
        http2_conn_notify_emit(conn);
    }

    if (UNEXPECTED(destroying)) {
        /* The emit may have queued this response's last frames — the one that
         * would have sent them skipped the write that just completed, and once
         * the connection is gone nothing comes back for them. */
        if (conn->out_in_flight || conn->out_pending_len > 0) {
            conn->destroy_pending = true;
            return;
        }

        http_connection_destroy(conn);
    }
}

/* A chained submit that never reached the reactor. The in-flight state ends
 * here or nothing ends it: a destroy deferred on out_in_flight is finalised by
 * the completion that will now never fire, and the connection then lives to its
 * read deadline. */
static void http_send_batched_submit_failed(http_connection_t *conn, const char *op)
{
    http_absorb_io_submission_exception(conn, op);
    conn->write_failed = true;
    http_send_batched_finish(conn);
}

/* Coalesce path: append `len` bytes into the pending buffer behind the
 * single in-flight write. Geometric growth from a 16K floor. */
static void out_pending_append(http_connection_t *conn,
                               const void *src, const size_t len)
{
    const size_t need = conn->out_pending_len + len;

    if (need > conn->out_pending_cap) {
        size_t new_cap = conn->out_pending_cap ? conn->out_pending_cap : 16384;

        while (new_cap < need) {
            new_cap *= 2;
        }

        conn->out_pending_buf = erealloc(conn->out_pending_buf, new_cap);
        conn->out_pending_cap = new_cap;
    }

    memcpy(conn->out_pending_buf + conn->out_pending_len, src, len);
    conn->out_pending_len += len;
}

size_t http_connection_outbound_pending_bytes(const http_connection_t *conn)
{
    return conn->out_pending_len;
}

size_t http_connection_outbound_depth_bytes(const http_connection_t *conn)
{
    return conn->out_pending_len + conn->out_in_flight_bytes;
}

/* The chunk being offered is not counted: a first chunk larger than the whole
 * mark would otherwise be refused forever. Overshoot is one chunk, as on H2. */
bool http_connection_outbound_over_highwater(const http_connection_t *conn)
{
    if (conn->server == NULL) {
        return false;
    }

    const uint32_t high = http_server_get_stream_write_buffer_bytes(conn->server);

    return high != 0
        && http_connection_outbound_depth_bytes(conn) >= (size_t)high;
}

/* Low-water mark = half the high-water (gated knob). Producers suspended
 * over the high-water resume once the coalesce tail falls to/below this. */
static bool out_below_lowwater(const http_connection_t *conn)
{
    if (conn->server == NULL) {
        return true;
    }

    const uint32_t high = http_server_get_stream_write_buffer_bytes(conn->server);
    return high == 0
        || http_connection_outbound_depth_bytes(conn) <= (size_t)(high / 2);
}

/* Wake a producer that suspended over the high-water mark, once the tail
 * has drained back below the low-water mark. No-op unless one is waiting. */
static void out_signal_drain(http_connection_t *conn)
{
    if (!out_below_lowwater(conn)) {
        return;
    }

    if (conn->on_outbound_drain != NULL) {
        conn->on_outbound_drain(conn);
    }

    async_plain_event_fire(conn->out_drain_event);
}

void http_connection_arm_write_deadline(http_connection_t *conn)
{
    if (conn->write_timeout_ms > 0) {
        (void)http_write_timer_arm(conn, conn->write_timeout_ms);
    }
}

bool http_connection_outbound_wait_drain(http_connection_t *conn,
                                         const uint32_t timeout_ms)
{
    while (http_connection_outbound_over_highwater(conn)) {
        if (UNEXPECTED(conn->write_failed || conn->write_timed_out || conn->io == NULL)) {
            return false;
        }

        zend_coroutine_t *const co = ZEND_ASYNC_CURRENT_COROUTINE;

        if (co == NULL || ZEND_ASYNC_IS_SCHEDULER_CONTEXT) {
            return false;
        }

        ZEND_ASSERT(conn->handler_refcount > 0);

        if (conn->out_drain_event == NULL) {
            conn->out_drain_event = async_plain_event_new();

            if (UNEXPECTED(conn->out_drain_event == NULL)) {
                return false;
            }
        }

        /* A peer that never reads would park this coroutine for good. */
        const uint32_t deadline = timeout_ms != 0 ? timeout_ms : conn->write_timeout_ms;

        if (UNEXPECTED(zend_async_waker_new_with_timeout(co, deadline, NULL) == NULL)) {
            return false;
        }

        zend_async_resume_when(co, conn->out_drain_event, false,
                               zend_async_waker_callback_resolve, NULL);
        ZEND_ASYNC_SUSPEND();
        zend_async_waker_clean(co);

        if (EG(exception) != NULL) {
            return false;
        }

        /* Still over the mark on a clean wake means the deadline fired. */
        if (http_connection_outbound_over_highwater(conn)) {
            return false;
        }
    }

    return true;
}

static bool out_tail_idle(const http_connection_t *conn)
{
    return !conn->out_in_flight && conn->out_pending_len == 0;
}

/* Called from every site that clears out_in_flight, a failed submit included.
 * Not out_signal_drain: that one fires at the low-water mark and mid-chain,
 * while the flag is still set. */
static void out_signal_idle(http_connection_t *conn)
{
    if (!out_tail_idle(conn)) {
        return;
    }

    http1_deadline_note_output_idle(conn);

    if (conn->out_idle_event != NULL) {
        async_plain_event_fire(conn->out_idle_event);
    }
}

/* Park until the tail is idle, so an awaited write cannot overtake it (#211).
 * False means a cancellation cut the wait short, its exception left in EG for
 * the caller to propagate once it has released what it owns; true means submit. */
static bool out_wait_for_tail(http_connection_t *conn)
{
#ifdef HAVE_OPENSSL
    /* TLS orders through the BIO ring: tls_push takes its bytes before
     * send_raw, and the batched senders are plaintext-only. */
    ZEND_ASSERT(conn->tls == NULL || out_tail_idle(conn));
#endif

    while (!out_tail_idle(conn)) {
        zend_coroutine_t *const co = ZEND_ASYNC_CURRENT_COROUTINE;

        if (co == NULL || ZEND_ASYNC_IS_SCHEDULER_CONTEXT) {
            return true;
        }

        /* The pin is what defers the destroy that disposes out_idle_event. */
        ZEND_ASSERT(conn->handler_refcount > 0);

        if (conn->out_idle_event == NULL) {
            conn->out_idle_event = async_plain_event_new();

            if (UNEXPECTED(conn->out_idle_event == NULL)) {
                return true;
            }
        }

        if (UNEXPECTED(ZEND_ASYNC_WAKER_NEW(co) == NULL)) {
            return true;
        }

        zend_async_resume_when(co, conn->out_idle_event, false,
                               zend_async_waker_callback_resolve, NULL);
        ZEND_ASYNC_SUSPEND();
        zend_async_waker_clean(co);

        if (EG(exception) != NULL) {
            return false;
        }

        /* The write timer closes the io instead of resuming this wait. */
        if (UNEXPECTED(conn->write_timed_out)) {
            return true;
        }
    }

    return true;
}

/* Read before the tail is queued: the peer that refused these bytes will refuse
 * the next ones, and the tail is released here so nothing chains another
 * refused write. Contract at the declaration. */
void http_connection_absorb_write_verdict(http_connection_t *conn, const zend_async_io_t *io)
{
    if (EXPECTED((io->state & ZEND_ASYNC_IO_WRITE_FAILED) == 0)) {
        return;
    }

    conn->write_failed = true;

    if (conn->out_pending_len > 0) {
        efree(conn->out_pending_buf);
        conn->out_pending_buf = NULL;
        conn->out_pending_len = 0;
        conn->out_pending_cap = 0;
    }
}

/* {{{ Sliced writes.
 *
 * One write completes when its last byte is in the kernel, so the write
 * deadline of a large body would time the whole transfer and cut a peer that
 * reads steadily but takes longer than write_timeout. A large HTTP/1 write goes
 * out in slices instead, each with a deadline of its own.
 *
 * The slice is small enough for a slow peer: 128 KiB in a 30 s timeout asks for
 * 4.4 KB/s. It costs one pass of the event loop. */
#define HTTP_OUT_SLICE_BYTES (128u * 1024u)
#define HTTP_OUT_SLICE_IOV   4

typedef struct http_out_slices_s {
    zend_async_io_write_free_cb_t free_cb;
    void                         *user_data;
    size_t                        slice_len;   /* the slice in flight */
    size_t                        offset;      /* into iov[index] */
    unsigned                      count;
    unsigned                      index;       /* first buffer not fully submitted */
    zend_async_buf_t              iov[1];      /* over-allocated to count */
} http_out_slices_t;

static void http_send_batched_writev_completion_cb(void *data, zend_async_io_t *io);

static bool out_wants_slices(const http_connection_t *conn, const size_t len)
{
    return UNEXPECTED(len > HTTP_OUT_SLICE_BYTES)
        && conn->protocol_type == HTTP_PROTOCOL_HTTP1 && conn->write_timeout_ms > 0;
}

static void out_slices_release(void *data, zend_async_io_t *io)
{
    http_out_slices_t *const slices = (http_out_slices_t *)data;

    if (slices->free_cb != NULL) {
        slices->free_cb(slices->user_data, io);
    }

    efree(slices);
}

/* Submits the next slice. False when nothing is left or the submit failed,
 * which latches write_failed; the caller then finishes the write. */
static bool out_slices_submit_next(http_connection_t *conn)
{
    http_out_slices_t *const slices = conn->out_slices;
    zend_async_buf_t iov[HTTP_OUT_SLICE_IOV];
    unsigned iov_count = 0;
    size_t room = HTTP_OUT_SLICE_BYTES;

    while (room > 0 && iov_count < HTTP_OUT_SLICE_IOV && slices->index < slices->count) {
        const zend_async_buf_t *const buf = &slices->iov[slices->index];
        const size_t rest = buf->len - slices->offset;
        const size_t taken = rest < room ? rest : room;

        if (taken > 0) {
            iov[iov_count].base = buf->base + slices->offset;
            iov[iov_count].len = taken;
            iov_count++;
            room -= taken;
            slices->offset += taken;
        }

        if (slices->offset == buf->len) {
            slices->index++;
            slices->offset = 0;
        }
    }

    if (iov_count == 0) {
        return false;
    }

    slices->slice_len = HTTP_OUT_SLICE_BYTES - room;
    http_connection_arm_write_deadline(conn);

    conn->out_slice_submitting = true;
    const zend_async_io_req_t *const req = ZEND_ASYNC_IO_WRITEV_EX(
        conn->io, iov, iov_count, http_send_batched_writev_completion_cb, conn);
    conn->out_slice_submitting = false;

    if (UNEXPECTED(req == NULL)) {
        http_absorb_io_submission_exception(conn, __func__);
        conn->write_failed = true;
        return false;
    }

    return true;
}

/* Starts a sliced write; out_in_flight and out_in_flight_bytes are set. As with
 * a submit the reactor refuses, a failure has run the completion, which may
 * have destroyed the connection. */
static bool out_slices_begin(http_connection_t *conn, const zend_async_buf_t *iov,
                             const unsigned iov_count, zend_async_io_write_free_cb_t free_cb,
                             void *user_data)
{
    http_out_slices_t *const slices =
        emalloc(offsetof(http_out_slices_t, iov) + iov_count * sizeof(*iov));

    slices->free_cb = free_cb;
    slices->user_data = user_data;
    slices->slice_len = 0;
    slices->offset = 0;
    slices->count = iov_count;
    slices->index = 0;
    memcpy(slices->iov, iov, iov_count * sizeof(*iov));

    conn->out_slices = slices;
    conn->out_writev_user_cb = out_slices_release;
    conn->out_writev_user_data = slices;

    if (EXPECTED(out_slices_submit_next(conn))) {
        return true;
    }

    http_send_batched_writev_completion_cb(conn, conn->io);
    return false;
}

static void out_tail_buf_free(void *data, zend_async_io_t *io)
{
    (void)io;
    efree(data);
}
/* }}} */

static void http_send_batched_completion_cb(void *data, zend_async_io_t *io);

/* Sends the coalesced tail behind the write that has just completed;
 * out_in_flight stays set, so the chain goes on. False when there is no tail.
 * True may mean the submit failed, and then the connection may be gone. */
static bool out_submit_tail(http_connection_t *conn)
{
    if (conn->out_pending_len == 0) {
        return false;
    }

    char *const tail_buf = conn->out_pending_buf;
    const size_t tail_len = conn->out_pending_len;
    conn->out_pending_buf = NULL;
    conn->out_pending_len = 0;
    conn->out_pending_cap = 0;
    conn->out_in_flight_bytes = tail_len;

    if (out_wants_slices(conn, tail_len)) {
        const zend_async_buf_t iov = { .base = tail_buf, .len = tail_len };

        if (EXPECTED(out_slices_begin(conn, &iov, 1, out_tail_buf_free, tail_buf))) {
            out_signal_drain(conn);
        }

        return true;
    }

    http_connection_arm_write_deadline(conn);
    const zend_async_io_req_t *const req = ZEND_ASYNC_IO_WRITE_EX(
        conn->io, tail_buf, tail_len, http_send_batched_completion_cb);

    if (UNEXPECTED(req == NULL)) {
        http_send_batched_submit_failed(conn, __func__);
    } else {
        out_signal_drain(conn);
    }

    return true;
}

static void http_send_batched_completion_cb(void *data, zend_async_io_t *io)
{
    efree(data);

    if (UNEXPECTED(io == NULL || io->user_data == NULL)) {
        return;
    }

    http_connection_t *conn = (http_connection_t *)io->user_data;

    http_connection_absorb_write_verdict(conn, io);

    if (out_submit_tail(conn)) {
        return;
    }

    http_send_batched_finish(conn);
}

static void http_send_batched_zstr_completion_cb(void *data, zend_async_io_t *io)
{
    zend_string *str = (zend_string *)((char *)data - offsetof(zend_string, val));
    zend_string_release(str);

    if (UNEXPECTED(io == NULL || io->user_data == NULL)) {
        return;
    }

    http_connection_t *conn = (http_connection_t *)io->user_data;

    http_connection_absorb_write_verdict(conn, io);

    if (out_submit_tail(conn)) {
        return;
    }

    http_send_batched_finish(conn);
}

bool http_connection_send_zstr_batched(http_connection_t *conn, zend_string *body)
{
    if (body == NULL) {
        return true;
    }

    if (ZSTR_LEN(body) == 0) {
        zend_string_release(body);
        return true;
    }

    if (UNEXPECTED(conn->write_timed_out)) {
        zend_string_release(body);
        return false;
    }

    if (conn->out_in_flight) {
        out_pending_append(conn, ZSTR_VAL(body), ZSTR_LEN(body));
        zend_string_release(body);
        return true;
    }

    conn->out_in_flight = true;
    conn->out_in_flight_bytes = ZSTR_LEN(body);
    http_connection_arm_write_deadline(conn);
    zend_async_io_req_t *req = ZEND_ASYNC_IO_WRITE_EX(
        conn->io, ZSTR_VAL(body), ZSTR_LEN(body),
        http_send_batched_zstr_completion_cb);

    if (UNEXPECTED(req == NULL)) {
        http_absorb_io_submission_exception(conn, __func__);
        return false;
    }

    return true;
}

bool http_connection_send_batched(http_connection_t *conn, void *buf, size_t len)
{
    if (buf == NULL || len == 0) {
        if (buf != NULL) { efree(buf); }
        return true;
    }

    if (UNEXPECTED(conn->write_timed_out)) {
        efree(buf);
        return false;
    }

    if (conn->out_in_flight) {
        out_pending_append(conn, buf, len);
        efree(buf);
        return true;
    }

    /* Mark in-flight BEFORE submit so sync-complete sees consistent state. */
    conn->out_in_flight = true;
    conn->out_in_flight_bytes = len;
    http_connection_arm_write_deadline(conn);
    zend_async_io_req_t *req = ZEND_ASYNC_IO_WRITE_EX(
        conn->io, buf, len, http_send_batched_completion_cb);

    if (UNEXPECTED(req == NULL)) {
        http_absorb_io_submission_exception(conn, __func__);
        return false;
    }

    return true;
}

/* Vectored variant of send_batched. Drains pending via the single-buf path. */
static void http_send_batched_writev_completion_cb(void *data, zend_async_io_t *io)
{
    /* Validated before the connection is read at all: a write deadline lets the
     * destroy run with this write still in flight, and it clears user_data and
     * releases the user callback itself so there is nothing here to do. */
    if (UNEXPECTED(io == NULL || io->user_data != data)) {
        return;
    }

    http_connection_t *conn = (http_connection_t *)data;

    /* A slice the reactor refused: out_slices_submit_next reports it. */
    if (UNEXPECTED(conn->out_slice_submitting)) {
        return;
    }

    http_connection_absorb_write_verdict(conn, io);

    if (conn->out_slices != NULL) {
        conn->out_in_flight_bytes -= conn->out_slices->slice_len;

        if (!conn->write_failed && out_slices_submit_next(conn)) {
            out_signal_drain(conn);
            return;
        }

        conn->out_slices = NULL;
    }

    /* User release first; pulled to a local so a re-entrant emit sees cleared slot. */
    zend_async_io_write_free_cb_t user_cb = conn->out_writev_user_cb;
    void *user_data = conn->out_writev_user_data;
    conn->out_writev_user_cb   = NULL;
    conn->out_writev_user_data = NULL;

    if (user_cb != NULL) {
        user_cb(user_data, io);
    }

    if (out_submit_tail(conn)) {
        return;
    }

    http_send_batched_finish(conn);
}

bool http_connection_send_batched_writev(http_connection_t *conn,
                                         const zend_async_buf_t *iov,
                                         const unsigned niov,
                                         zend_async_io_write_free_cb_t free_cb,
                                         void *user_data)
{
    if (iov == NULL || niov == 0) {
        if (free_cb != NULL) {
            free_cb(user_data, conn != NULL ? conn->io : NULL);
        }

        return true;
    }

    if (UNEXPECTED(conn->write_timed_out)) {
        if (free_cb != NULL) { free_cb(user_data, conn->io); }
        return false;
    }

    if (conn->out_in_flight) {
        /* Coalesce: copy iov bytes into out_pending_buf, fire user
         * free_cb immediately (data is no longer needed). */
        for (unsigned i = 0; i < niov; i++) {
            out_pending_append(conn, iov[i].base, iov[i].len);
        }

        if (free_cb != NULL) { free_cb(user_data, conn->io); }

        return true;
    }

    /* No write in flight — submit WRITEV_EX directly (zero-copy iov). */
    conn->out_in_flight = true;
    conn->out_in_flight_bytes = 0;

    for (unsigned i = 0; i < niov; i++) {
        conn->out_in_flight_bytes += iov[i].len;
    }

    if (out_wants_slices(conn, conn->out_in_flight_bytes)) {
        return out_slices_begin(conn, iov, niov, free_cb, user_data);
    }

    conn->out_writev_user_cb   = free_cb;
    conn->out_writev_user_data = user_data;

    http_connection_arm_write_deadline(conn);

    zend_async_io_req_t *req = ZEND_ASYNC_IO_WRITEV_EX(
        conn->io, iov, niov, http_send_batched_writev_completion_cb, conn);

    if (UNEXPECTED(req == NULL)) {
        /* Reactor invoked our completion already (user cb fired, state
         * cleared). out_in_flight was reset there. */
        http_absorb_io_submission_exception(conn, __func__);
        return false;
    }

    return true;
}

bool http_connection_send_str_owned(http_connection_t *conn, zend_string *body)
{
    if (body == NULL) {
        return true;
    }

    if (ZSTR_LEN(body) == 0) {
        zend_string_release(body);
        return true;
    }

    if (UNEXPECTED(conn->write_timed_out)) {
        zend_string_release(body);
        return false;
    }

    return http_connection_send_strv_owned(conn, &body, 1);
}
/* }}} */

/* {{{ http_connection_send_strv_owned
 *
 * Vectored fire-and-forget plaintext send. Each slot of @p bufs is an OWNED
 * zend_string reference, released once the write ends. Used for the HTTP/1
 * dispose hot path where headers and body live in two separate zend_strings —
 * saves one emalloc + memcpy that http_response_format would otherwise spend
 * concatenating them. TLS path stays on the single-buffer
 * http_connection_send (encryption ring needs a contiguous payload).
 *
 * Submitted through http_connection_send_batched_writev rather than at the io,
 * so it queues behind a write already in flight instead of overtaking it and
 * the tail waiting on it. A pipelined client reads responses in the order they
 * arrive (RFC 9112 §9.3.1), so an overtaking write hands it another request's
 * body.
 */
/* The slots an owned-buffer send holds until its write completes. Carried as
 * the writev user data so the release happens once, wherever the send ends:
 * the reactor's completion, a submit failure, or the coalesce path that copied
 * the bytes and no longer needs them. */
typedef struct {
    unsigned      count;
    zend_string  *slots[1];   /* over-allocated to count */
} h1_owned_slots_t;

static void h1_owned_slots_release(void *user_data, zend_async_io_t *io)
{
    (void)io;
    h1_owned_slots_t *const held = (h1_owned_slots_t *)user_data;

    for (unsigned i = 0; i < held->count; i++) {
        zend_string_release(held->slots[i]);
    }

    efree(held);
}

bool http_connection_send_strv_owned(http_connection_t *conn,
                                     zend_string * const *bufs, unsigned nbufs)
{
    if (UNEXPECTED(nbufs == 0)) {
        return true;
    }

    if (UNEXPECTED(conn->write_timed_out)) {
        for (unsigned i = 0; i < nbufs; i++) {
            zend_string_release(bufs[i]);
        }

        return false;
    }

    zend_async_buf_t *const iov = emalloc(nbufs * sizeof(*iov));
    h1_owned_slots_t *const held =
        emalloc(offsetof(h1_owned_slots_t, slots) + nbufs * sizeof(zend_string *));

    held->count = nbufs;

    for (unsigned i = 0; i < nbufs; i++) {
        held->slots[i] = bufs[i];
        iov[i].base    = ZSTR_VAL(bufs[i]);
        iov[i].len     = ZSTR_LEN(bufs[i]);
    }

    const bool sent = http_connection_send_batched_writev(
        conn, iov, nbufs, h1_owned_slots_release, held);

    efree(iov);
    return sent;
}
/* }}} */


/* {{{ http_connection_send
 *
 * Public send: plaintext in, plaintext or ciphertext out depending on
 * whether this connection has a TLS session attached. Callers above
 * the TLS layer (handler coroutine, error responder) stay oblivious
 * to encryption.
 */
bool http_connection_send(http_connection_t *conn, const char *data, const size_t len)
{
    if (!data || len == 0) {
        return true;
    }

#ifdef HAVE_OPENSSL
    if (conn->tls != NULL) {
        return tls_push(conn, data, len);
    }
#endif

    return http_connection_send_raw(conn, data, len);
}
/* }}} */

/* {{{ http1_connection_send_continue — contract in the internal header. */
void http1_connection_send_continue(http_connection_t *conn)
{
    static const char response[] = "HTTP/1.1 100 Continue\r\n\r\n";
    const size_t len = sizeof(response) - 1;

    if (EXPECTED(conn->parser == NULL || !conn->parser->continue_expected)) {
        return;
    }

    conn->parser->continue_expected = false;

    if (UNEXPECTED(conn->retired)) {
        return;
    }

    /* With a streamed body the request is dispatched already. Its coroutine has
     * not run yet, so the 100 still goes first; without one a static mount is
     * sending the file by now. */
    if (conn->current_request != NULL && conn->current_request->coroutine == NULL) {
        return;
    }

    /* A 100 that cannot be queued is left out: the client goes on without it. */
#ifdef HAVE_OPENSSL
    if (conn->tls != NULL) {
        (void)http_connection_tls_try_push(conn, response, len);
        return;
    }
#endif

    char *const owned = emalloc(len);
    memcpy(owned, response, len);
    (void)http_connection_send_batched(conn, owned, len);
}
/* }}} */

/* {{{ http_connection_cancel_handler_for_parse_error
 *
 * Called from plaintext and TLS feed-error paths when on_headers_complete
 * already dispatched a handler (req->coroutine != NULL) before the
 * parser hit its limit. Cancels the handler with an HttpException
 * carrying the precise HTTP status — dispose later reads code+message
 * from the exception and builds the response from them
 * Telemetry is bumped here so even Case B (handler already running)
 * shows up in parse_errors_*_total.
 *
 * Two sub-cases naturally handled by the same code:
 *   - Handler not yet started: the cancellation exception is delivered
 *     to dispose, which sees an empty (uncommitted) response, builds
 *     a precise 4xx from the HttpException's code/message, sends it,
 *     destroys conn. Peer gets the right status.
 *   - Handler partway through user PHP: the exception is thrown into
 *     user code at the next suspend point. User code may catch it or
 *     let it propagate. Dispose still gets a chance to send the
 *     response — either user's own (if they committed before/during)
 *     or the fallback HttpException-derived 4xx.
 *
 * Connection teardown stays asynchronous via dispose.
 */
/* Cross-TU: also called from http_connection_tls.c parse-error path. */
void http_connection_cancel_handler_for_parse_error(http_connection_t *conn)
{
    if (conn->current_request == NULL || conn->current_request->coroutine == NULL) {
        return;
    }

    zend_coroutine_t *h = conn->current_request->coroutine;
    conn->current_request->coroutine = NULL;

    const http_parse_error_t err = conn->parser ? conn->parser->parse_error
                                                : HTTP_PARSE_ERR_MALFORMED;
    const int   status = http_parse_error_to_status(err);
    const char *reason = http_parse_error_reason(err);

    /* Bump telemetry up front. The dispose-side response may or may
     * not actually go on the wire (socket may be dead by then), but
     * the parser-error event itself is what we want counted. */
    http_server_on_parse_error(conn->counters, status);
    conn->parse_error_handled = 1;
    conn->keep_alive = false;

    /* From here the parser is done with this connection, and what the peer is
     * still sending has to go somewhere: left in the read buffer it fills it,
     * and the next allocation hands the reactor nothing, which arrives as a
     * read error and takes the refusal down with the connection. The drain
     * throws those bytes away and holds the close open meanwhile. */
    http_connection_linger_begin(conn);

    /* Build HttpException(message=reason, code=status) directly
     * without EG(exception) side effects. Dispose reads both back
     * via zend_read_property to construct the response. */
    zval exception_zv, message_zv, code_zv;
    object_init_ex(&exception_zv, http_exception_ce);
    zend_object *exc = Z_OBJ(exception_zv);

    ZVAL_STRING(&message_zv, reason);
    zend_update_property_ex(http_exception_ce, exc,
                            ZSTR_KNOWN(ZEND_STR_MESSAGE), &message_zv);
    zval_ptr_dtor(&message_zv);

    ZVAL_LONG(&code_zv, status);
    zend_update_property_ex(http_exception_ce, exc,
                            ZSTR_KNOWN(ZEND_STR_CODE), &code_zv);

    ZEND_ASYNC_CANCEL(h, exc, true);
}
/* }}} */

/* {{{ http_connection_cancel_handler_for_peer_gone
 *
 * The peer has gone while a handler runs: cancel the handler with
 * HttpException 499, as HTTP/2 does on a peer reset, so its awaits throw and
 * its finally blocks run. Left alone it would learn of the departure only on
 * its next write, and a handler waiting for an event that never comes would
 * live as long as the worker.
 *
 * reset is a read error (RST, ECONNRESET); otherwise the peer sent a FIN.
 * request_complete is whether the parser has the whole request: a body that
 * stops short can never be read to its end, so its stream is errored even when
 * the handler is left running.
 *
 * A FIN after a complete request with more requests buffered behind it, or
 * after the last request of such a chain, is a half-close: that peer still
 * reads, and the chain is answered. A handler past
 * end() is not cancelled either: the client has its answer. Any other FIN
 * counts as a disconnect, as nginx and Go count it, and the connection takes
 * its output as lost (write_failed). setIgnoreUserAbort(true) leaves every
 * handler running, as PHP's ignore_user_abort() does; its writes still throw
 * 499. */
void http_connection_cancel_handler_for_peer_gone(http_connection_t *conn,
                                                  const bool reset,
                                                  const bool request_complete)
{
    http_request_t *req = conn->current_request;

    if (req == NULL || req->coroutine == NULL
        || conn->protocol_type != HTTP_PROTOCOL_HTTP1) {
        return;
    }

    if (!request_complete) {
        http_body_stream_error(req);
    }

    if (conn->view != NULL && conn->view->ignore_user_abort) {
        return;
    }

    /* The client has its whole answer: what the handler does after end() is
     * the server's own work, a framework's terminate step among it. */
    const http1_request_ctx_t *const ctx = (const http1_request_ctx_t *)req->coroutine->extended_data;
    if (ctx != NULL && (ctx->response_finishing
        || (Z_TYPE(ctx->response_zv) == IS_OBJECT
            && http_response_is_closed(Z_OBJ(ctx->response_zv))))) {
        return;
    }

    if (!reset && request_complete && (conn->read_buffer_len > 0 || conn->request_pipelined)) {
        return;
    }

    zend_coroutine_t *co = req->coroutine;
    req->coroutine = NULL;
    conn->write_failed = true;

    zval exception_zv, message_zv, code_zv;
    object_init_ex(&exception_zv, http_exception_ce);
    zend_object *exc = Z_OBJ(exception_zv);

    ZVAL_STRING(&message_zv, reset ? "connection reset by peer" : "connection closed by peer");
    zend_update_property_ex(http_exception_ce, exc,
                            ZSTR_KNOWN(ZEND_STR_MESSAGE), &message_zv);
    zval_ptr_dtor(&message_zv);

    ZVAL_LONG(&code_zv, 499);
    zend_update_property_ex(http_exception_ce, exc,
                            ZSTR_KNOWN(ZEND_STR_CODE), &code_zv);

    ZEND_ASYNC_CANCEL(co, exc, true);
}
/* }}} */

/* {{{ http_connection_emit_parse_error
 *
 * Build and send the RFC-compliant 4xx response for a parser failure.
 * Marks keep-alive=false and
 * bumps the parse-error telemetry counter unconditionally so DoS-
 * shaped traffic stays observable even when the socket is already
 * dead.
 *
 * Two call contexts:
 *   1. TLS coroutine — http_connection_send is safe; we encrypt and
 *      drain through the BIO pair, then the caller proceeds to
 *      graceful_close so the peer also sees close_notify.
 *   2. Plaintext read callback — runs outside any coroutine, so a
 *      suspending send would NPE on ZEND_ASYNC_CURRENT_COROUTINE. We
 *      fall back to a single sync-complete write (~80 bytes nearly
 *      always fit in the kernel send buffer); if the kernel can't
 *      take it all in one go we drop the rest. The peer then either
 *      gets the full response or no response — never a half-formed
 *      one — and the connection goes down right after.
 *
 * Best-effort either way. Returns true if the full response was
 * accepted by the transport.
 */
bool http_connection_emit_parse_error(http_connection_t *conn, http1_parser_t *parser)
{
    const http_parse_error_t err = parser ? parser->parse_error : HTTP_PARSE_ERR_MALFORMED;
    const int   status = http_parse_error_to_status(err);
    const char *reason = http_parse_error_reason(err);

    /* 256 B is plenty for the fixed status line + 4 headers + the
     * short reason body. The reason text doubles as the body
     * (matches envoy/nginx minimalism).
     *
     * Retry-After is emitted only on 503 (overload or OOM): clients and
     * load balancers honour it for back-off (AWS Builders' Library
     * "Using load shedding to avoid overload"). Other 4xx are permanent
     * for the given request, so retry would be pointless. */
    char response[256];
    const size_t reason_len = strlen(reason);
    const char *extra_hdr = (status == 503) ? "Retry-After: 1\r\n" : "";
    const int n = snprintf(response, sizeof(response),
        "HTTP/1.1 %d %s\r\n"
        "Content-Type: text/plain; charset=utf-8\r\n"
        "Content-Length: %zu\r\n"
        "Connection: close\r\n"
        "%s"
        "\r\n"
        "%s\r\n",
        status, reason, reason_len + 2, extra_hdr, reason);

    conn->keep_alive = false;
    http_server_on_parse_error(conn->counters, status);
    conn->parse_error_handled = 1;

    /* Same drain as the cancel path: the peer is still sending. */
    http_connection_linger_begin(conn);

    if (n <= 0 || (size_t)n >= sizeof(response)) {
        return false;  /* truncation guard — unreachable for current reasons */
    }

#ifdef HAVE_OPENSSL
    if (conn->tls != NULL) {
        /* Coroutine context — the awaited send encrypts through the BIO pair.
         * The scheduler-context check is the load-bearing one: in a libuv
         * callback ZEND_ASYNC_CURRENT_COROUTINE is the *scheduler* coroutine
         * (non-NULL) but suspending from there throws "cannot be stopped from
         * the Scheduler context". Outside one, the read FSM SSL_writes into the
         * cipher BIO and kicks the async-send path; a single SSL_write always
         * succeeds for a sub-256-byte response, the connection transitions to
         * CLOSING, and destroy waits on the in-flight FSM send so close_notify
         * lands too. */
        if (!ZEND_ASYNC_IS_SCHEDULER_CONTEXT && ZEND_ASYNC_CURRENT_COROUTINE != NULL) {
            return http_connection_send(conn, response, (size_t)n);
        }

        return http_connection_tls_fsm_send_plaintext_atomic(
            conn, response, (size_t)n);
    }
#endif

    /* Plaintext read-callback context — no coroutine to await a write, so the
     * batched sender carries it: it submits without suspending and queues
     * behind whatever is already in flight. Writing at the socket instead put
     * this response ahead of the pipelined ones still in the tail, and a peer
     * reads them in order (RFC 9112 §9.3.1). The destroy that follows defers on
     * out_in_flight, so the bytes still leave before the connection goes. */
    if (conn->io == NULL) {
        return false;
    }

    char *const owned = emalloc((size_t)n);
    memcpy(owned, response, (size_t)n);

    return http_connection_send_batched(conn, owned, (size_t)n);
}
/* }}} */

/* {{{ http_connection_send_error */
bool http_connection_send_error(http_connection_t *conn, const int status_code, const char *message)
{
    char response[512];
    const int len = snprintf(response, sizeof(response),
        "HTTP/1.1 %d %s\r\n"
        "Content-Type: text/plain\r\n"
        "Content-Length: %zu\r\n"
        "Connection: close\r\n"
        "\r\n"
        "%s",
        status_code, message, strlen(message), message);

    return http_connection_send(conn, response, (size_t)len);
}
/* }}} */

/* {{{ HTTP/1 static-handler dispatch callbacks. user is the
 * http1_request_ctx_t for the request; conn is ctx->conn. */
static void h1_static_on_hard_zero_armed(void *user)
{
    http1_request_ctx_t *ctx = (http1_request_ctx_t *)user;
    http_connection_t *conn = ctx->conn;
    /* Pin the conn for the duration of the static FSM — paired with
     * the drop in h1_static_on_static_done. Mirrors the bracket the
     * coroutine path puts around its handler invocation. */
    conn->handler_refcount++;
    http1_deadline_suspend(conn);
    conn->state = CONN_STATE_PROCESSING;
    http_server_on_request_dispatch(conn->counters);
}

/* The keep-alive verdict after a file body. A failed or short body has
 * promised the peer bytes it will not send, so the connection ends with it. */
static bool h1_file_body_continue(http1_request_ctx_t *ctx, const int status,
                                  const bool should_continue)
{
    if (status == 0) {
        return should_continue;
    }

    ctx->file_body_failed = true;
    return false;
}

static void h1_static_on_static_done(void *user, int status)
{
    http1_request_ctx_t *ctx = (http1_request_ctx_t *)user;
    http_connection_t *conn = ctx->conn;

    /* Pair the on_request_dispatch fired in on_hard_zero_armed. */
    http_server_on_request_dispose(conn->counters);

    if (ctx->request != NULL) {
        ctx->request->coroutine = NULL;
    }

    if (conn->current_request == ctx->request) {
        conn->current_request = NULL;
    }

    const bool should_continue = h1_file_body_continue(ctx, status, conn->keep_alive != 0);
    http_request_finalize(conn, ctx, should_continue);
}

static bool h1_static_keep_alive(void *user)
{
    const http1_request_ctx_t *ctx = (const http1_request_ctx_t *)user;
    return ctx->conn->keep_alive != 0;
}

const http_static_dispatch_cbs_t h1_static_dispatch_cbs = {
    .on_armed   = h1_static_on_hard_zero_armed,
    .on_done       = h1_static_on_static_done,
    .keep_alive           = h1_static_keep_alive,
};
/* }}} */

/* {{{ HttpResponse::sendFile() — H1 dispose hand-off (issue #13).
 *
 * Wraps http_send_file_dispatch with H1 lifecycle bookkeeping. The
 * dispatch pin (handler_refcount + on_request_dispatch) is already in
 * place from coroutine entry; we hand control to the sendfile FSM and
 * resume http_request_finalize once it fires on_done. */
typedef struct {
    http_connection_t   *conn;
    http1_request_ctx_t *ctx;
    bool                 should_continue;
} h1_sendfile_user_t;

static void h1_sendfile_on_done(void *user, int status)
{
    h1_sendfile_user_t *u = (h1_sendfile_user_t *)user;
    http_connection_t *conn = u->conn;
    http1_request_ctx_t *ctx = u->ctx;
    const bool should_continue = h1_file_body_continue(ctx, status, u->should_continue);
    efree(u);

    http_request_finalize(conn, ctx, should_continue);
}

bool h1_sendfile_arm(http_connection_t *conn,
                     http1_request_ctx_t *ctx,
                     http_send_file_request_t *req,
                     bool should_continue)
{
    h1_sendfile_user_t *u = ecalloc(1, sizeof(*u));
    u->conn = conn;
    u->ctx  = ctx;
    u->should_continue = should_continue;

    if (http_send_file_dispatch(ctx->request, Z_OBJ(ctx->response_zv),
                                 req, h1_sendfile_on_done, u)) {
        return true;
    }
    /* Dispatch failed; response_obj already carries a 500. Caller
     * falls through to the regular format+send path. */
    efree(u);
    return false;
}
/* }}} */

/* {{{ http_request_scope_new
 *
 * Mint a per-request scope as a child of the server scope. The handler
 * coroutine — and every coroutine it spawns — lives under this scope,
 * isolated from sibling requests. request_scope points at the scope
 * itself, so Async\request_context() resolves to a context shared by
 * the whole request subtree, while Async\current_context() stays the
 * per-coroutine view. Plain scope (no zend_object): it auto-disposes
 * once its last coroutine finishes, and detaches from server_scope.
 */
zend_async_scope_t *http_request_scope_new(zend_async_scope_t *server_scope)
{
    zend_async_scope_t *scope = ZEND_ASYNC_NEW_SCOPE(server_scope);

    if (scope != NULL) {
        scope->request_scope = scope;
    }

    return scope;
}
/* }}} */

/* {{{ http_connection_dispatch_request
 *
 * Called from on_request_ready (inside the read callback). Prepares
 * request + response PHP objects and spawns a handler coroutine that
 * will call the user's PHP handler. All cleanup (response sending,
 * keep-alive re-arm, object destruction) happens in the coroutine's
 * extended_dispose handler — http_handler_coroutine_dispose.
 */
static void http_connection_dispatch_request(http_connection_t *conn, http_request_t *req)
{
    /* Stash the live request pointer for cross-cutting paths (cancel,
     * parse-error). Per-request zvals live on the coroutine ctx, not
     * on conn — see http1_request_ctx_t. Cleared in dispose. */
    conn->current_request = req;

    /* Per-coroutine context. Carries request/response zvals so a
     * pipelined request N+1 dispatched while N's dispose is still
     * draining cannot clobber N's PHP objects. ecalloc zeroes both
     * zvals to IS_UNDEF. */
    http1_request_ctx_t *ctx = ecalloc(1, sizeof(*ctx));
    ctx->conn    = conn;
    ctx->request = req;

    zval *req_obj = http_request_create_from_parsed(req);
    ZVAL_COPY_VALUE(&ctx->request_zv, req_obj);
    efree(req_obj);

    /* Create HttpResponse PHP object */
    object_init_ex(&ctx->response_zv, http_response_ce);
    http_response_set_protocol_version(Z_OBJ(ctx->response_zv), conn->http_version);
    http_response_set_head(Z_OBJ(ctx->response_zv),
                           http_request_method_is_head(req));

    /* Install the HTTP/1 streaming vtable. send() on the response
     * activates chunked framing on first call; handlers that stick to
     * the buffered API (setBody / end) never touch stream_ops and the
     * regular http_response_format path runs in dispose. Opaque is
     * the per-coroutine ctx — h1_stream_ops needs response_zv +
     * h1_stream_headers_sent + a conn back-pointer, all on ctx. */
    extern const http_response_stream_ops_t h1_stream_ops;
    http_response_install_stream_ops(Z_OBJ(ctx->response_zv),
                                     &h1_stream_ops, ctx);

    http_request_prepare_dispatch(req, Z_OBJ(ctx->response_zv), conn->config,
                                  conn->view->telemetry_enabled);

    conn->state = CONN_STATE_PROCESSING;

    if (UNEXPECTED(req->rate_limit_retry_s != 0)) {
        /* Refused before its body was read; nothing else may answer it. */
        http_rate_limit_count_refusal(conn->server, req, conn->counters);
        http_rate_limit_refuse(Z_OBJ(ctx->response_zv), req->rate_limit_retry_s, false);
        ctx->skip_php_handler = true;
    } else if (UNEXPECTED(http_static_handler_count(conn->server) > 0)) {
        /* Static handler dispatch (issue #13). When any mount is
         * configured, give the C handler the first chance to claim the
         * request: it resolves the URL, opens + reads the file, and
         * populates ctx->response_zv. Falls through to the PHP handler on
         * PASSTHROUGH (no mount matched, non-GET method, on_missing: Next,
         * ...). The static handler is protocol-agnostic — H1 supplies the
         * lifecycle callbacks via http_static_dispatch_cbs_t. */
        extern const http_static_dispatch_cbs_t h1_static_dispatch_cbs;
        const http_static_result_t static_rc =
            http_static_try_serve(conn->server, req, Z_OBJ(ctx->response_zv),
                                  conn->counters,
                                  &h1_static_dispatch_cbs, ctx);
        /* HARD_ZERO → state machine has the request lifecycle and the
         *   on_hard_zero_armed callback has pinned conn / bumped the
         *   dispatch counter. We MUST NOT spawn a coroutine; on_static_
         *   done fires once delivery completes.
         * HANDLED → response is populated; flag skip_php_handler and
         *   fall through to spawn the dispose coroutine.
         * PASSTHROUGH → nothing was populated; coroutine + PHP
         *   handler runs as usual. */
        if (static_rc == HTTP_STATIC_HARD_ZERO) {
            return;
        }

        if (static_rc == HTTP_STATIC_HANDLED) {
            ctx->skip_php_handler = true;
        }
    }

    /* A request static did not serve counts against the rate limit, here
     * unless headers-complete already took the verdict. HTTP/1 answers a
     * gRPC-Web call with a plain 429 too. */
    if (!ctx->skip_php_handler && !req->rate_limit_checked) {
        const uint32_t retry_after = http_rate_limit_check(conn->server, req, conn->counters);

        if (UNEXPECTED(retry_after != 0)) {
            http_rate_limit_refuse(Z_OBJ(ctx->response_zv), retry_after, false);
            ctx->skip_php_handler = true;
        }
    }

    /* No PHP handler is registered (static-only deployment) and the
     * static path didn't claim the request: synthesise a 404 directly
     * on the response so dispose flushes it. Otherwise the coroutine
     * entry would dereference NULL conn->handler. */
    if (conn->handler == NULL && !ctx->skip_php_handler) {
        http_response_static_set_status(Z_OBJ(ctx->response_zv), 404);
        http_response_static_set_header(Z_OBJ(ctx->response_zv),
            "content-type", 12, "text/plain; charset=utf-8", 25);
        zend_string *msg = zend_string_init("Not Found", 9, 0);
        http_response_static_set_body_str(Z_OBJ(ctx->response_zv), msg);
        zend_string_release(msg);
        ctx->skip_php_handler = true;
    }

    /* Per-request scope + handler coroutine. See
     * http_request_handler_coroutine_new — gives the handler its own
     * request_context() subtree; the scope auto-disposes when the handler
     * (and its spawns) finish, or on spawn failure inside the helper. */
    zend_coroutine_t *coroutine = http_request_handler_coroutine_new(
        conn->scope, http_handler_coroutine_entry, ctx,
        http_handler_coroutine_dispose,
        conn->view != NULL ? conn->view->request_scope : true);

    if (coroutine == NULL) {
        /* Spawn failed. The usual cause is a stale EG(exception) — a
         * broken-pipe write submit earlier on this conn left one
         * pending and async_new_coroutine refuses to spawn while
         * EG(exception) is set. Absorb it so it can't poison anything
         * further; the IO-submit paths absorb their own now, so this
         * is a backstop for any other spawn-failure cause. */
        http_absorb_io_submission_exception(conn, __func__);

        zval_ptr_dtor(&ctx->request_zv);
        zval_ptr_dtor(&ctx->response_zv);
        efree(ctx);

        /* req was just freed with ctx->request_zv. The parser still
         * borrows it — on_message_complete re-reads parser->request
         * after the streaming dispatch at on_headers_complete — so
         * sever both dangling pointers before the parse continues.
         * http_connection_destroy defers here (in_parser_feed) and is
         * finalised once http1_feed unwinds. */
        if (conn->parser != NULL) {
            http_parser_clear_request(conn->parser);
        }

        conn->current_request = NULL;
        http_connection_destroy(conn);
        return;
    }

    /* Remember the in-flight handler ON THE REQUEST (not the conn) so
     * a parse-error path (mid-stream body limit hit) can cancel it
     * via ZEND_ASYNC_CANCEL. Cleared at the very start of dispose —
     * past that point the coroutine is teardown-bound and
     * re-cancelling is a no-op. Per-request because one TCP carries
     * many requests; HTTP/2 stream multiplex inherits this naturally. */
    req->coroutine = coroutine;

    /* Bracket the handler lifetime on the server's in-flight counter.
     * Paired with http_server_on_request_dispose in the dispose fn —
     * drives admission-reject (see http_server_should_shed_request). */
    http_server_on_request_dispatch(conn->counters);

    /* Pin conn for the duration of the handler. Mirrors the HTTP/2
     * pattern at src/http2/http2_strategy.c:165. Without this pin a
     * read-callback CLOSING transition (peer FIN, close_notify, parse
     * error) can free conn while this handler's dispose is mid-send,
     * yielding a SIGSEGV when dispose touches conn->io after the
     * memory has been reused (the 065-tls-pipelining flake).
     * Decrement is at the tail of http_handler_coroutine_dispose. */
    conn->handler_refcount++;
    http1_deadline_suspend(conn);

    ZEND_ASYNC_ENQUEUE_COROUTINE(coroutine);
}
/* }}} */

#ifdef PHP_WIN32
__declspec(thread) bool http_bailout_caught = false;
#else
__thread bool http_bailout_caught = false;
#endif

/* {{{ http_handler_log_bailout
 *
 * Shared bailout-firewall logger. Called from H1/H2/H3 handler-entry
 * zend_catch sites. See declaration in http_connection.h for contract.
 *
 * Three pieces of info we want at the catch site:
 *   1. The PHP-level cause — PG(last_error_message)/file/lineno are set
 *      by zend_error_cb on the way to zend_bailout and stay valid past
 *      the longjmp (they're pemalloc'd, persistent globals).
 *   2. The PHP user-stack at the moment of the fatal — already printed
 *      by SAPI's php_error_cb when log_errors=1 / display_errors=stderr.
 *      No need to duplicate; the line goes through PHP's error output, past
 *      the user's error handler. With both settings off PHP prints neither
 *      the fatal nor the line, so the line goes to stderr directly.
 *   3. The C-stack inside the server when the catch fired — nothing
 *      else captures this. Dump via backtrace(3) directly.
 */
void http_handler_log_bailout(const char *proto, const void *coroutine,
                              const char *method, const char *uri)
{
    /* The end of a pool worker unwinds the handlers that have not run since. They
     * did not fail: the error that ended the worker has been reported. */
    if (http_server_pool_worker_ended() && ZEND_COROUTINE_IS_BAILOUT((const zend_coroutine_t *) coroutine)) {
        return;
    }

    const zend_string *last_err = PG(last_error_message);
    const zend_string *err_file = PG(last_error_file);
    const int err_line = PG(last_error_lineno);
    const char *cause = (last_err != NULL) ? ZSTR_VAL(last_err) : "(no PG message)";
    const char *file  = (err_file != NULL) ? ZSTR_VAL(err_file) : "?";
    const char *m     = method ? method : "?";
    const char *u     = uri    ? uri    : "?";

#ifdef _WIN32
    const long tid = (long) GetCurrentThreadId();
#else
    const long tid = (long) syscall(SYS_gettid);
#endif
    http_oom_scope_t oom_scope;
    http_oom_scope_begin(&oom_scope);

    zend_string *const line = strpprintf(0,
        "[true-async-server] zend_bailout in %s handler: tid=%ld co=%p %s %s "
        "— %s (at %s:%d)",
        proto ? proto : "?", tid,
        coroutine, m, u, cause, file, err_line);

    http_handler_log_warning(line);

    if (!PG(log_errors) && !PG(display_errors)) {
        fprintf(stderr, "%s\n", ZSTR_VAL(line));
        fflush(stderr);
    }

    zend_string_release(line);
    http_oom_scope_forgive(&oom_scope);

#ifdef HAVE_EXECINFO_H
    /* execinfo.h is glibc-only. On musl (Alpine) and Windows the
     * C-frame dump is silently skipped — the PHP-level stack is already
     * on stderr via SAPI's php_error_cb above, which is what operators
     * actually act on. */
    void *bt[48];
    const int n = backtrace(bt, 48);
    fprintf(stderr, "[true-async-server] --- C backtrace (proto=%s) ---\n",
            proto ? proto : "?");
    backtrace_symbols_fd(bt, n, fileno(stderr));
    fprintf(stderr, "[true-async-server] --- end C backtrace ---\n");
    fflush(stderr);
#endif
}
/* }}} */

/* {{{ http_handler_coroutine_entry
 *
 * Coroutine body: calls the user's PHP handler with (request, response).
 * Nothing else — all cleanup is in http_handler_coroutine_dispose.
 */
void http_handler_coroutine_entry(void)
{
    const zend_coroutine_t *coroutine = ZEND_ASYNC_CURRENT_COROUTINE;
    http1_request_ctx_t *ctx = (http1_request_ctx_t *)coroutine->extended_data;
    http_connection_t *conn = ctx->conn;

    http_request_t *req = ctx->request;
    const bool stamps = http_server_sample_stamps_enabled(conn->view);

    if (req && stamps) {
        req->start_ns = zend_hrtime();
    }

    /* Static handler (issue #13) already populated the response in C
     * inside http_static_try_serve — skip the PHP handler call entirely.
     * Dispose still runs through the normal flush path so all the
     * counters / keepalive / drain / Alt-Svc work converges in one
     * place. */
    if (ctx->skip_php_handler) {
        if (req && stamps) {
            req->end_ns = zend_hrtime();
            http_server_on_request_sample(conn->server,
                                          req->start_ns - req->enqueue_ns,
                                          req->end_ns   - req->start_ns,
                                          req->end_ns);
        }

        return;
    }

#ifdef HAVE_HTTP_COMPRESSION
    /* Request body decode (Content-Encoding: gzip in). Failures emit
     * a canned error response and skip the handler. */
    if (req != NULL) {
        const int dec = http_compression_decode_request_body(req, conn->config);

        if (dec != 0) {
            http_response_set_error(Z_OBJ(ctx->response_zv), dec,
                http_compression_decode_status_text(dec));

            if (req && stamps) req->end_ns = zend_hrtime();
            return;  /* Skip handler call; dispose emits the response. */
        }
    }
#endif

    zval params[2], retval;
    ZVAL_COPY_VALUE(&params[0], &ctx->request_zv);
    ZVAL_COPY_VALUE(&params[1], &ctx->response_zv);
    ZVAL_UNDEF(&retval);

    /* Direct invoke via the cached fcall_info_cache — populated once
     * when addHttpHandler() ran Z_PARAM_FUNC. Skips the per-request
     * zend_is_callable_ex / zend_get_executed_filename_ex pair that
     * call_user_function (NULL fci_cache) would otherwise repeat for
     * every request on the hot path. */
    zend_fcall_info fci = {
        .size           = sizeof(zend_fcall_info),
        .function_name  = conn->handler->fci.function_name,
        .retval         = &retval,
        .params         = params,
        .object         = NULL,
        .param_count    = 2,
        .named_params   = NULL,
    };
    /* Bailout firewall at the request boundary.
     *
     * Without this, a zend_bailout inside the user handler (OOM,
     * max_execution_time, fatal error, internal corruption) propagates
     * via longjmp past this function into async_coroutine_execute's
     * outer zend_catch, which sets should_start_graceful_shutdown = true
     * and quietly retires the WHOLE worker thread. Under sustained load
     * even rare bailouts decimate worker count and throughput collapses
     * silently. With the catch here:
     *   1. The bailout is contained to one request.
     *   2. We log it via zend_error(E_WARNING, ...) — SAPI routes it to
     *      the configured error_log (or stderr when display_errors=stderr),
     *      so failure never goes silent regardless of operator config.
     *   3. We mark the ctx so dispose synthesizes a 500 response instead
     *      of touching the user's potentially-clobbered response zval.
     *   4. We MUST NOT call any further PHP API in this function: post-
     *      bailout EG state cannot sustain another emalloc/zval op
     *      (verified empirically — earlier attempts SIGSEGV'd on
     *      zval_ptr_dtor and the per-request sample). Jump straight to
     *      exit; OBJ_RELEASE on the coroutine and the rest of cleanup
     *      run in async_coroutine_finalize → extended_dispose, which has
     *      its own zend_try and treats this case via ctx->handler_bailout. */
    http_bailout_state_t bailout_state;
    http_bailout_state_save(&bailout_state);

    zend_try
    {
        zend_call_function(&fci, &conn->handler->fci_cache);
    }

    zend_catch
    {
        http_bailout_end_handler(&bailout_state);
        ctx->handler_bailout = true;
    }

    zend_end_try();

    /* A handler past memory_limit is unwound with an exit, not a bailout
     * (core/oom_guard.h); it fails this request alone, as a bailout does. The
     * unwinding may end in a bailout as well, by the time limit for one. */
    if (UNEXPECTED(http_oom_take_handler_fatal())) {
        ctx->handler_bailout = true;
    }

    if (UNEXPECTED(ctx->handler_bailout)) {
        const char *m = (req && req->method) ? ZSTR_VAL(req->method) : "?";
        const char *u = (req && req->uri)    ? ZSTR_VAL(req->uri)    : "?";
        http_handler_log_bailout("h1", coroutine, m, u);
        /* Skip retval dtor, sample, end_ns — every one of those touches
         * state that's untrustworthy after a bailout. The telemetry seam in
         * http_request_finalize skips bailouts too (ctx->handler_bailout). */
        return;
    }

    /* Stamp end_ns and fire the backpressure sample immediately after
     * the handler returned — BEFORE zval_ptr_dtor(retval) so destructor
     * time on the return value doesn't get counted as service time.
     * One sample per request: sojourn feeds CoDel, service feeds
     * telemetry. Fires even on handler exception (EG(exception) set) —
     * the measurement is still meaningful, work was done.
     * Skipped when no consumer is active (sample_stamps_enabled == false). */
    if (req && stamps) {
        req->end_ns = zend_hrtime();
        /* Pass req->end_ns so on_request_sample's CoDel-window logic
         * reuses the stamp instead of taking a fresh zend_hrtime —
         * one syscall less per request on the hot path. */
        http_server_on_request_sample(conn->server,
                                      req->start_ns - req->enqueue_ns,
                                      req->end_ns   - req->start_ns,
                                      req->end_ns);
    }

    zval_ptr_dtor(&retval);
}
/* }}} */

/* {{{ http_handler_coroutine_dispose
 *
 * Guaranteed cleanup — called on normal exit, exception, or cancellation.
 * Handles response sending, request/response destruction, and
 * keep-alive re-arming.
 */
static void http_handler_coroutine_dispose_run(zend_coroutine_t *coroutine)
{
    http1_request_ctx_t *ctx = (http1_request_ctx_t *)coroutine->extended_data;

    if (ctx == NULL) {
        return;
    }

    http_connection_t *conn = ctx->conn;
    coroutine->extended_data = NULL;

    /* Paired with http_server_on_request_dispatch in
     * http_connection_dispatch_request. Fires on every coroutine
     * teardown path (success, exception, cancellation). */
    http_server_on_request_dispose(conn->counters);

    /* Past this point the coroutine is teardown-bound; clear the
     * back-pointer on the request so a late parse-error path can't
     * ZEND_ASYNC_CANCEL us a second time. */
    if (ctx->request != NULL) {
        ctx->request->coroutine = NULL;
    }
    /* current_request is the conn-level "what's in flight" marker.
     * We are about to retire this dispatch, so clear it now — even
     * though the response is still being formatted/sent below, the
     * request object lifetime is already detached from conn. */
    if (conn->current_request == ctx->request) {
        conn->current_request = NULL;
    }

    /* A thrown handler exception becomes a response (derived 500 below, or
     * an aborted stream if already committed) — mark it consumed so neither
     * async_coroutine_finalize nor coroutine_object_destroy rethrows it into
     * EG and trips a premature graceful shutdown of the whole worker. The two
     * escalation paths gate on different flags (EXCEPTION_HANDLED vs
     * EXC_CAUGHT), so set both (#101). */
    if (coroutine->exception != NULL) {
        ZEND_COROUTINE_SET_EXCEPTION_HANDLED(coroutine);
        ZEND_ASYNC_EVENT_SET_EXC_CAUGHT(&coroutine->event);
    }

    /* The flag is raised by the firewall in http_handler_coroutine_entry. */
    http_response_reset_after_bailout(Z_OBJ(ctx->response_zv),
                                      ctx->handler_bailout);

    /* If the handler threw / was cancelled and the response isn't
     * already committed, derive the response from the exception: an
     * HttpException's code becomes the HTTP status (if it's a valid 4xx
     * /5xx) and its message the reason / body; anything else is 500
     * "Internal Server Error", its text logged instead.
     *
     * This is what the parse-error cancellation path relies on
     * (cancellation exception is HttpException with code/message
     * pre-filled), but it ALSO works for any user-thrown HttpException
     * — `throw new HttpException("Not Found", 404)` from a handler
     * Just Works without further plumbing. */
    bool should_continue = false;

    /* Read before the exception is turned into a status below, which consumes
     * nothing but reads better next to the branch that needs it. */
    const bool handler_failed =
        http_handler_failed(coroutine, ctx->handler_bailout);

    if (coroutine->exception != NULL) {
        http_handler_log_uncaught("http", coroutine->exception);
    }

    if (coroutine->exception != NULL
        && !http_response_is_committed(Z_OBJ(ctx->response_zv))) {
        http_response_reset_from_exception(Z_OBJ(ctx->response_zv), coroutine->exception);
    }

    if (!http_response_is_committed(Z_OBJ(ctx->response_zv))) {
        http_response_set_committed(Z_OBJ(ctx->response_zv));
    }

    /* Inject Alt-Svc (RFC 7838) before drain/format so it rides the
     * same writev as the rest of the headers. NULL when no H3 listener
     * is configured or the env opt-out is set; only set if the handler
     * hasn't supplied its own. */
    {
        zend_string *alt = http_server_get_alt_svc_value(conn->server);

        if (alt != NULL) {
            http_response_set_alt_svc_if_unset(
                Z_OBJ(ctx->response_zv), ZSTR_VAL(alt), ZSTR_LEN(alt));
        }
    }

    /* Graceful drain: append `Connection: close` and transition TCP
     * out of keep-alive (RFC 9112 §9.6, matches HAProxy/Envoy). Checked
     * AFTER set_committed so the formatter sees the final header set,
     * but BEFORE format() so the override actually lands on the wire.
     * A handler-supplied `Connection: keep-alive` is overridden — the
     * RFC grants the server that authority. */
    /* Reuse req->end_ns (already stamped at handler return) so the
     * drain decision skips its own zend_hrtime call. When stamps are
     * gated off (CoDel + telemetry both disabled, the minimal-config
     * fast path) end_ns == 0 and a fresh stamp is needed.
     *
     * Both end_ns (when set) and conn->created_at_ns/drain_not_before_ns
     * are zend_hrtime() values — on Linux that's CLOCK_MONOTONIC_RAW,
     * which is NOT comparable with CLOCK_MONOTONIC_COARSE (different
     * NTP correction state, can drift by minutes after suspend / boot).
     * The earlier coarse-clock fallback shaved ~20ns per request but
     * mis-fires drain on the first response when stamps are gated off.
     * Stay in the same clock domain — correctness over a one-clock
     * call's worth of cycles. */
    const uint64_t drain_now_ns =
        (ctx->request != NULL && ctx->request->end_ns != 0)
            ? ctx->request->end_ns : zend_hrtime();

    /* Whether the connection retires is asked here for every response, because
     * a stream can outlive the answer: its header block is built at the first
     * write(), and the connection may come of age while the body is still
     * going out. What a streaming response does not do here is touch the
     * header block, whose bytes may already have left; the telling and the
     * counter that records it belong to h1_streaming_headers_build, which asks
     * again and sees the same latched verdict. */
    const bool streaming = http_response_is_streaming(Z_OBJ(ctx->response_zv));

    /* A handler that asked for the connection to be retired is obeyed here,
     * before anything else reads keep_alive. The field it set was never stored,
     * so the peer is told by the same branches that tell it about a drain — and
     * the socket is actually closed, which a copied header would not have
     * done. */
    if (http_response_handler_wants_close(Z_OBJ(ctx->response_zv))) {
        conn->keep_alive = false;
    }

    if (http_server_should_drain_now(conn->server, conn, drain_now_ns)) {
        conn->keep_alive = false;

        if (!streaming) {
            http_response_force_connection_close(Z_OBJ(ctx->response_zv));
            http_server_on_h1_connection_close_sent(conn->counters);
        }
    } else if (!streaming) {
        if (!conn->keep_alive) {
            /* Request opted out of keep-alive (Connection: close in request,
             * or HTTP/1.0 default). RFC 9112 §9.6 — the response MUST advertise
             * `Connection: close` so the client knows not to reuse this TCP. */
            http_response_force_connection_close(Z_OBJ(ctx->response_zv));
        } else {
            h1_response_state_connection(Z_OBJ(ctx->response_zv), true);
        }
    }

    /* sendFile() handoff (issue #13): handler called $res->sendFile()
     * which sealed the response with a path + options snapshot. The
     * regular flush path is bypassed; a dedicated FSM opens the file,
     * stat's it, writes the head + body via send_static_response, and
     * runs http_request_finalize on completion. */
    {
        http_send_file_request_t *sf_req =
            http_response_take_send_file(Z_OBJ(ctx->response_zv));

        if (sf_req != NULL) {
            if (h1_sendfile_arm(conn, ctx, sf_req, conn->keep_alive != 0)) {
                return;
            }
            /* arm() failed and synthesized a 500 on response — fall through. */
        }
    }

    /* HTTP/1 format + send. HTTP/2 has its own dispatch path
     * (http2_strategy_dispatch spawns http2_handler_coroutine_*),
     * so this dispose is never reached on an H2 stream.
     *
     * Streaming mode: the handler already
     * wrote headers + chunks on the wire via h1_stream_ops. If they
     * didn't call end(), flush the terminal zero-chunk now; otherwise
     * it was emitted already by mark_ended(). Skip http_response_format
     * entirely — re-serialising would double-commit. */
    conn->state = CONN_STATE_SENDING;

    if (http_response_is_streaming(Z_OBJ(ctx->response_zv))) {
        if (UNEXPECTED(ctx->stream_dead)) {
            /* A cancellation can cut a frame in half, and the peer has been
             * promised the bytes its size line named. Sealing that with the
             * terminator would say the body ended cleanly and hand the
             * connection on, and the peer would read the terminator as the
             * first bytes of what it is still waiting for. mark_ended refuses
             * the same way; this is the path that skips mark_ended. */
            conn->keep_alive = 0;
        } else if (!http_response_finish_stream(Z_OBJ(ctx->response_zv),
                                                handler_failed, -1)) {
            /* Nothing could be finished, so the peer has been left waiting on
             * a size line with no chunk behind it. The connection cannot carry
             * another message after that. */
            conn->keep_alive = 0;
        }

        should_continue = conn->keep_alive != 0;
    } else if (ctx->request != NULL && ctx->request->method != NULL
               && zend_string_equals_literal(ctx->request->method, "HEAD")) {
        /* RFC 9110 §9.3.2: a HEAD response carries the same headers as the
         * GET would — including Content-Length of the would-be body — but
         * no message body. emit_headers_block already computes that
         * Content-Length, so send the headers block alone and drop body. */
        bool sent;
        zend_string *headers_str = NULL, *body_str = NULL;
        http_response_format_parts(Z_OBJ(ctx->response_zv), &headers_str, &body_str);

        if (body_str != NULL) {
            zend_string_release(body_str);
        }

        if (headers_str == NULL || ZSTR_LEN(headers_str) == 0) {
            if (headers_str != NULL) {
                zend_string_release(headers_str);
            }

            sent = false;
        }
#ifdef HAVE_OPENSSL
        else if (conn->tls != NULL) {
            sent = tls_push(conn, ZSTR_VAL(headers_str), ZSTR_LEN(headers_str));
            zend_string_release(headers_str);
        }
#endif
        else {
            sent = http_connection_send_zstr_batched(conn, headers_str);
        }

        should_continue = sent && conn->keep_alive != 0;
    } else {
        bool sent;
#ifdef HAVE_OPENSSL
        if (conn->tls != NULL) {
            /* Single-buffer formatter — encryption ring needs contiguous payload. */
            zend_string *response_str = http_response_format(Z_OBJ(ctx->response_zv));

            if (response_str) {
                sent = tls_push(conn, ZSTR_VAL(response_str),
                                ZSTR_LEN(response_str));
                zend_string_release(response_str);
            } else {
                sent = false;
            }
        } else
#endif
        {
            /* Threshold branch: writev submit costs ~150ns of fixed
             * overhead (pecalloc + slot loop + completion-cb release
             * loop). For tiny bodies the single-buffer concat formatter
             * is cheaper (memcpy of 2-byte body is essentially free).
             * The crossover sits around 0.5–1 KB; HTTP_WRITEV_THRESHOLD
             * is a conservative cutoff under it. body_len is already a
             * hot load (smart_str header), branch is one cmp + jmp. */
            const size_t body_len =
                    http_response_get_body_len(Z_OBJ(ctx->response_zv));

            if (body_len < HTTP_WRITEV_THRESHOLD) {
                zend_string *response_str =
                        http_response_format(Z_OBJ(ctx->response_zv));
                sent = response_str
                        ? http_connection_send_zstr_batched(conn, response_str)
                        : false;
            } else {
                /* Large body: skip the concat memcpy; reactor consumes
                 * both refs (headers + body) on completion. */
                zend_string *headers_str = NULL, *body_str = NULL;
                http_response_format_parts(Z_OBJ(ctx->response_zv),
                                           &headers_str, &body_str);
                zend_string *bufs[2];
                unsigned nbufs = 0;

                if (headers_str != NULL && ZSTR_LEN(headers_str) > 0) {
                    bufs[nbufs++] = headers_str;
                } else if (headers_str != NULL) {
                    zend_string_release(headers_str);
                }

                if (body_str != NULL) {
                    bufs[nbufs++] = body_str;
                }

                sent = http_connection_send_strv_owned(conn, bufs, nbufs);
            }
        }

        if (sent) {
            /* Keep-alive is purely a transport decision — it mirrors the
             * request's Connection header (and HTTP version default).
             * http_response_is_closed means "$res->end() was called",
             * which is the *expected* finalization path, not a signal
             * that the transport should close. */
            should_continue = conn->keep_alive != 0;
        }
    }

    http_request_finalize(conn, ctx, should_continue);
}

void http_handler_coroutine_dispose(zend_coroutine_t *coroutine)
{
    http_oom_scope_dispose(coroutine, http_handler_coroutine_dispose_run);
}
/* }}} */

/* {{{ http_request_finalize
 *
 * Shared cleanup tail. Called from http_handler_coroutine_dispose
 * after the coroutine path has formatted + sent the response, and
 * from the static-handler hard-zero state machine (issue #13) after
 * its callback chain has finished writing headers + body.
 */
void http_request_finalize(http_connection_t *conn, http1_request_ctx_t *ctx,
                           const bool should_continue)
{
    /* Every H1 completion converges here — handler, sendFile (after the engine
     * stamped the real status), static hard-zero — with request and response
     * still alive, so this is where the request is counted and access-logged.
     * A bailed-out handler is deliberately left out (see the entry). */
    if (EXPECTED(!ctx->handler_bailout && !Z_ISUNDEF(ctx->response_zv))) {
        http_request_telemetry(ctx->request, Z_OBJ(ctx->response_zv),
                             conn->counters, conn->log_state);
    }

    /* Three ways a connection is left with no boundary the peer can find, and
     * nothing more may be written to it in any. A chunked body that stopped
     * short of its terminator is one, and a file body short of its
     * Content-Length is its fixed-length twin. A body the close delimits is the
     * last: there the peer reads to EOF, so a second response would arrive as
     * the first one's last bytes. Read below, before ctx is freed. */
    const bool framing_lost = ctx->stream_dead || ctx->close_delimited || ctx->file_body_failed;
    const bool request_received = ctx->request == NULL || ctx->request->complete;

    conn->request_draining = !request_received && should_continue;

    /* Freed below; the parser would still ask it whether it is complete. A
     * connection that closes parses no more of the body, but it may linger,
     * and the parser's reference would keep the queue until the end of that. */
    if (EXPECTED(!conn->request_draining) && conn->parser != NULL) {
        http_parser_clear_request(conn->parser);
    }

    /* Tear down per-request state. Zvals + ctx are owned solely by
     * this finalize; no other path looks at them after the caller
     * cleared its own back-pointer. */
    zval_ptr_dtor(&ctx->request_zv);
    ZVAL_UNDEF(&ctx->request_zv);

    /* ctx dies below; a late call on a kept $response must answer, not UAF */
    if (!Z_ISUNDEF(ctx->response_zv)) {
        http_response_replace_stream_ops(Z_OBJ(ctx->response_zv), NULL, NULL);
    }

    zval_ptr_dtor(&ctx->response_zv);
    ZVAL_UNDEF(&ctx->response_zv);
    efree(ctx);

    if (UNEXPECTED(conn->request_draining)) {
        http_parser_drop_unread_body(conn->parser);
    }

    /* Reset per-request state. Do NOT clear read_buffer_len — any bytes
     * still sitting there belong to the next pipelined request (parser
     * paused at on_message_complete and we shifted the tail to offset
     * 0 in handle_read_completion). */
    conn->request_ready = false;
    conn->headers_complete = false;
    conn->body_complete = false;

    conn->state = should_continue
        ? CONN_STATE_KEEPALIVE_WAIT
        : CONN_STATE_CLOSING;

    /* Reset the conn deadline for the next phase. Going into keep-
     * alive idle wait → keepalive_timeout_ms once the response is out.
     * Going to close → 0 (the close path destroys this conn directly;
     * the watchdog doesn't need to revisit). ZEND_ASYNC_NOW() reads
     * cached loop time — no syscall on the hot path.
     *
     * After an answer that came before the end of the request, the bytes
     * that follow are the rest of its body and not the next request, so
     * they do not end the wait.
     *
     * A lingering close is the exception: there the field already carries the
     * drain's own deadline, and the watchdog is what ends the drain, so zeroing
     * it here would close the connection the moment this response is written —
     * which is the abrupt close the drain exists to avoid. */
    if (should_continue) {
        conn->awaiting_request = request_received;
        http1_deadline_start(conn, conn->keepalive_timeout_ms);
    } else if (!conn->linger_close) {
        conn->deadline_ms = 0;
    }

    /* Release the dispatch-time pin (see http_connection_dispatch_request).
     * If a competing path requested teardown while we ran (destroy_pending
     * set by the read-callback CLOSING transition under TLS pipelining),
     * finalise it now: skip the resume/keep-alive tail and free conn
     * directly — there is nothing more to do on a connection the peer or
     * a parse error has already retired. */
    ZEND_ASSERT(conn->handler_refcount > 0);
    conn->handler_refcount--;

    if (conn->handler_refcount == 0 && conn->destroy_pending) {
        conn->destroy_pending = false;
        http_connection_destroy(conn);
        return;
    }

#ifdef HAVE_OPENSSL
    /* TLS connections drive their I/O from an event-loop FSM in the
     * read callback (no per-connection coroutine). Hand control back
     * to that FSM: it will either feed a pipelined request out of
     * conn->read_buffer, re-arm the cipher read for the next request,
     * or transition to CLOSING + destroy on a non-keep-alive response. */
    if (conn->tls != NULL) {
        http_connection_tls_resume_after_handler(conn);
        return;
    }
#endif

    /* Drain any pipelined request before honouring a close decision: an
     * EOF observed in read_cb may have flipped keep_alive=false while a
     * pipelined chain is still in the buffer, and clients expect every
     * request they sent to get a response.
     *
     * Not when the framing is gone. The peer is still counting down the bytes
     * an unfinished chunk promised it, so the next response would be read as
     * that chunk's data — the very desynchronisation withholding the
     * terminator exists to prevent. */
    conn->request_in_flight = false;
    conn->request_pipelined = conn->read_buffer_len > 0;

    /* Nor on a retired connection: a pipelined request would only be refused,
     * and should_continue is false because retiring cleared keep_alive. */
    if (conn->read_buffer_len > 0 && !framing_lost && !conn->retired) {
        bool should_destroy = false;

        if (!http_connection_handle_read_completion(conn, &should_destroy)) {
            if (should_destroy) {
                http_connection_destroy(conn);
                return;
            }

            /* The next pipelined request is in flight and holds the
             * connection; a read that cannot start ends it after that one. */
            if (!http_connection_read_resume(conn)) {
                conn->keep_alive = false;
            }

            return;
        }
    }

    if (!should_continue) {
        http_connection_destroy(conn);
        return;
    }

    /* Multishot reader on conn->io is armed for the connection's lifetime;
     * the next request's bytes will arrive via the read callback — unless a
     * full buffer paused it, and then it starts again here. */
    if (!http_connection_read_resume(conn)) {
        http_connection_destroy(conn);
    }
}
/* }}} */


/* {{{ http_connection_spawn
 *
 * Lazy coroutine model: no coroutine is created at accept time. We set
 * up conn + scope and arm the first read via the event-loop callback;
 * a handler coroutine spawns only once a full request has been parsed
 * (see http_connection_dispatch_request).
 */
bool http_connection_spawn(const php_socket_t client_fd, zend_async_scope_t *server_scope,
                           zend_fcall_t *handler,
                           const uint32_t read_timeout_ms, const uint32_t write_timeout_ms,
                           const uint32_t keepalive_timeout_ms,
                           http_server_object *server,
                           tls_context_t *tls_ctx,
                           const uint32_t protocol_mask)
{
    http_connection_t *conn = http_connection_create(client_fd, server);

    if (!conn) {
        return false;
    }

    conn->protocol_mask = protocol_mask;
    http_server_bind_connection(server, conn);

#ifdef HAVE_OPENSSL
    if (tls_ctx != NULL) {
        conn->tls = tls_session_new(tls_ctx, http_server_get_tls_buffer_bytes(server));

        if (conn->tls == NULL) {
            http_connection_destroy(conn);
            return false;
        }
        /* Plaintext queue feeding the cooperative flusher. Freed in
         * http_connection_destroy — each half of the BIO pair must be
         * released independently (BIO_free on one does not free the
         * other). */
        if (BIO_new_bio_pair(&conn->tls_plaintext_bio,
                             HTTP_TLS_PLAINTEXT_RING_BYTES,
                             &conn->tls_plaintext_bio_app,
                             HTTP_TLS_PLAINTEXT_RING_BACK_BYTES) != 1) {
            ERR_clear_error();
            conn->tls_plaintext_bio = NULL;
            conn->tls_plaintext_bio_app = NULL;
            http_connection_destroy(conn);
            return false;
        }
        /* TLS records are up to 16 KiB of plaintext. Size read_buffer
         * so one full record lands without a realloc; the growth path
         * kicks in only for pathological pipelines where the parser
         * stalls on a partial message larger than that. */
        if (conn->read_buffer_size < TLS_BIO_RING_SIZE) {
            efree(conn->read_buffer);
            conn->read_buffer_size = TLS_BIO_RING_SIZE;
            conn->read_buffer = emalloc(conn->read_buffer_size);
        }

        conn->state = CONN_STATE_TLS_HANDSHAKE;
    }
#else
    (void)tls_ctx;
#endif

    /* Provisional: the accept path only needs to tell "a handler exists" from
     * "none at all". http_connection_bind_protocol_handler narrows it. */
    conn->handler = handler;
    conn->read_timeout_ms = read_timeout_ms;
    conn->write_timeout_ms = write_timeout_ms;
    conn->keepalive_timeout_ms = keepalive_timeout_ms;

    /* server back-pointer set inside http_connection_create. Take a
     * refcount on the C-state — keeps it (and the arena slab memory
     * we just allocated from) alive for late libuv callbacks that
     * may fire after the PHP wrapper goes away. Released in
     * http_connection_destroy. */
    http_server_addref(server);

    /* Initial deadline: waiting for the first request bytes. The
     * per-worker periodic deadline_tick walks the alive list and
     * force-closes any conn where this stamp has elapsed. Uses
     * cached reactor "now" — no syscall. */
    if (read_timeout_ms > 0) {
        conn->deadline_ms = ZEND_ASYNC_NOW() + read_timeout_ms;
    }

    /* Graceful drain state init. If proactive MAX_CONNECTION_AGE is
     * configured, precompute the drain time here (age + ±10% jitter);
     * should_drain_now() will notice on the first response that crosses
     * it. Jitter uses a deterministic hash of the connection pointer so
     * every conn spreads independently without rand() state. */
    conn->created_at_ns       = zend_hrtime();
    conn->drain_pending       = false;
    conn->drain_submitted     = false;
    /* Reactive-drain semantics: a brand-new connection should ignore
     * drain epochs that fired BEFORE it arrived. Otherwise the first
     * CoDel trip "sticks" forever — every future conn sees epoch_seen
     * (0) < epoch_current (N>0), gets drain_pending=true, and ships
     * `Connection: close` on its first response. Surfaced 2026-04-27
     * as a 7.5x H1 RPS regression vs. h2o under wrk t=4 c=100. */
    conn->drain_epoch_seen    = http_server_get_drain_epoch_current(server);
    conn->drain_not_before_ns   = UINT64_MAX;   /* sentinel: no pending drain */
    conn->grace_timer_reserved  = NULL;

    {
        /* Access server->max_connection_age_ns via the accessor —
         * http_server_object layout isn't visible in this TU. */
        const uint64_t base = http_server_get_max_connection_age_ns(server);

        if (base > 0) {
            /* ±10% jitter via deterministic hash of the connection
             * pointer — stable spread across connections without
             * rand() state. */
            const uint64_t h = (uintptr_t)conn * 2654435761ULL;    /* Knuth's multiplicative */
            const uint64_t twenty_pct = base / 5;                  /* 20% of base */
            const uint64_t jitter     = twenty_pct > 0 ? (h % twenty_pct) : 0;
            const uint64_t offset     = (base - twenty_pct / 2) + jitter;  /* [base-10%, base+10%] */
            conn->drain_not_before_ns = conn->created_at_ns + offset;
        }
    }

    /* Use the server scope directly. We previously minted a per-conn
     * child scope here so cancellation could be scoped per-connection,
     * but in the event-loop read model there's no coroutine alive in
     * the scope between requests, and the orphaned per-conn scopes
     * leaked across server start/stop cycles. The handler coroutine
     * still runs under server_scope so server stop still cancels it. */
    conn->scope = server_scope;

#ifdef HAVE_OPENSSL
    if (conn->tls != NULL) {
        /* Event-driven TLS: arm a one-shot ciphertext read; the first
         * chunk fires the read callback and the FSM drives the
         * handshake from CONN_STATE_TLS_HANDSHAKE. No per-connection
         * coroutine — handler coroutines spawn per request, exactly
         * like the plaintext path. Multishot is left disabled for
         * TLS so each chunk can land directly in a fresh BIO slot
         * without a staging buffer. alloc_cb must be cleared too:
         * libuv_io_alloc_cb honors alloc_cb unconditionally and
         * would route ciphertext into the plaintext read_buffer
         * while tls_commit_cipher_in advances the BIO write head as
         * if those bytes had landed in the ring — SSL_do_handshake
         * then reads zero-init garbage and alerts decode_error. */
        ZEND_ASYNC_IO_CLR_MULTISHOT(conn->io);
        conn->io->alloc_cb = NULL;
        return http_connection_tls_arm_read(conn);
    }
#endif

    /* Kick off the first read. http_connection_read handles its own cleanup on
     * failure. */
    (void)http_connection_read(conn);
    return true;
}
/* }}} */

void http_connection_bind_protocol_handler(http_connection_t *conn)
{
    if (conn == NULL || conn->server == NULL) {
        return;
    }

    HashTable *const handlers = http_server_get_protocol_handlers(conn->server);

    if (handlers == NULL) {
        return;
    }

    /* is_grpc is false here: a gRPC call is classified per request, and the
     * transports that carry one override this handler at dispatch. */
    conn->handler = http_protocol_pick_handler(handlers, conn->protocol_type, false);
}
