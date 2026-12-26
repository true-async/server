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
#include "zend_exceptions.h"     /* zend_clear_exception — not transitive on macOS */
#include "Zend/zend_hrtime.h"
#include "Zend/zend_async_API.h"
#include "php_http_server.h"     /* http_response_get_* + http_connection_send */
#include "http_protocol_strategy.h"
#include "http_connection.h"
#include "core/http_connection_internal.h"
#include "http2/http2_session.h"
#include "http2/http2_stream.h"
#include "http2/http2_static_response.h"
#include "core/async_plain_event.h"
#include "log/http_log.h"          /* access-log emit */
#ifdef HAVE_HTTP_SERVER_WEBSOCKET
# include "core/http_protocol_handlers.h"  /* http_protocol_get_handler */
# include "websocket/php_websocket.h"      /* websocket_object + http2_ws_accept */
# include "websocket/ws_session.h"         /* ws_session_init_ex / feed / mark_peer_closed */
#endif

#ifdef HAVE_OPENSSL
#include <openssl/bio.h>
#endif
#include "http1/http_parser.h"   /* http_request_t */
#include "grpc/grpc.h"           /* grpc_classify */
#include "grpc/grpc_call.h"      /* gRPC call lifecycle policy */
#include "core/http_protocol_handlers.h"  /* http_protocol_get_handler */
#include "core/bailout_guard.h"
#include "core/oom_guard.h"
#ifdef HAVE_HTTP_COMPRESSION
#include "compression/http_compression_request.h"   /* request body decode */
#endif
#include "static/static_handler.h"
#include "http_send_file.h"
#include "http_response_internal.h"
#include "core/rate_limit_php.h"

#include <string.h>

/* Defined in src/http_request.c — builds a PHP HttpRequest zval from
 * a parsed http_request_t. Declared extern here (not in the public
 * header) to mirror the HTTP/1 dispatch path in http_connection.c. */
extern zval *http_request_create_from_parsed(http_request_t *req);

/*
 * HTTP/2 strategy — bridge between the connection layer's vtable and
 * the nghttp2-backed session in http2_session.c.
 *
 * Design invariants:
 *  - Strategy owns its http2_session_t. Session is lazy on first
 *    feed() and freed in cleanup(). No HTTP/2 concept leaks outside
 *    src/http2/: the connection layer only sees http_protocol_strategy_t*.
 *  - Dispatch spawns a per-stream handler coroutine whose
 *    extended_data is the http2_stream_t*. Concurrent streams keep
 *    their own request_zv/response_zv — multiplex stays safe.
 *  - http2_strategy_commit_response is called directly from the
 *    connection's handler-dispose path (via the HAVE_HTTP2 branch in
 *    http_handler_coroutine_dispose). It serialises the PHP
 *    $response into HEADERS + DATA frames and drains them into the
 *    socket through http_connection_send.
 */

/* Per-strategy state. Kept file-local so nothing outside this TU can
 * reach it; the connection layer only keeps a http_protocol_strategy_t*. */
typedef struct {
    http_protocol_strategy_t base;
    http2_session_t         *session;   /* lazy — created on first feed() */
    http_connection_t       *conn;      /* captured at session creation for the trampoline */
} http2_strategy_t;

/* Forward declarations for the H2 handler coroutine lifecycle — the
 * full bodies live below, strategy code refers to them by name. */
static void http2_handler_coroutine_entry(void);
static void http2_handler_coroutine_dispose(zend_coroutine_t *coroutine);

/* Commit a stream's response once its handler finished. Lives here
 * instead of being reachable from http_connection.c because the
 * dispatch is now fully H2-internal. */
static bool http2_commit_stream_response(http_connection_t *conn,
                                         http2_stream_t *stream);

/* Streaming vtable exported via http_response_install_stream_ops.
 * Forward-declared so dispatch can take its address. */
extern const http_response_stream_ops_t h2_stream_ops;

/* Forward decl so dispose can call mark_ended on a stream whose
 * handler skipped $res->end(). Defined further down. */
static void h2_stream_mark_ended(void *ctx);

static int  h2_stream_append_chunk(void *ctx, zend_string *chunk, bool nonblocking);
static bool h2_stream_sendable(void *ctx);
static void h2_grpc_append_frame_and_end(void *ctx, zend_string *frame);
static void h2_grpc_commit(void *ctx);

static const grpc_finish_ops_t h2_grpc_finish_ops = {
    .append_frame_and_end = h2_grpc_append_frame_and_end,
    .end_stream           = h2_stream_mark_ended,
    .commit               = h2_grpc_commit,
};

/* Suspend the current handler coroutine until either
 *  - stream->write_event fires (cb_on_frame_recv saw WINDOW_UPDATE
 *    and opened the flow-control window for us), or
 *  - write_timeout elapses (peer stuck — connection tear-down
 *    follows).
 * Returns true on woken-by-event, false on timeout / cancellation
 * (PHP exception is set in the latter case). @p timeout_ms is the caller's
 * own deadline; 0 leaves the connection's write timeout as the only bound. */
static bool h2_wait_for_drain_event(http2_stream_t *stream,
                                    http_connection_t *conn,
                                    uint32_t timeout_ms);

/* Ownership ctx for send_batched_writev — free_cb releases body refs +
 * iov + emit_buf + ctx. */
typedef struct {
    char             *emit_buf;
    zend_async_buf_t *iov;
    zend_refcounted **body_refs;
    unsigned          body_refs_cnt;
} h2_writev_ctx_t;

static void h2c_writev_free_cb(void *user_data, zend_async_io_t *io);

/* === Static-handler dispatch callbacks ============================
 *
 * The protocol-agnostic static FSM in src/static/http_static.c calls
 * back through these to manage protocol-side bookkeeping (refcounts,
 * counters, eventual cleanup). Mirrors h1_static_dispatch_cbs in
 * src/core/http_connection.c, but the user pointer is the
 * http2_stream_t and the lifecycle hooks differ:
 *   - HARD_ZERO arms by pinning conn->handler_refcount + bumping the
 *     stream refcount so the close hook can run after dispose.
 *   - on_static_done releases the conn pin and lets the stream clean
 *     up via http2_stream_release; no PHP-side coroutine to dispose. */
static void h2_static_on_hard_zero_armed(void *user)
{
    http2_stream_t *stream = (http2_stream_t *)user;
    http_connection_t *conn = http2_session_get_conn(stream->session);

    conn->handler_refcount++;
    http_server_on_request_dispatch(conn->counters);

    /* The FSM answers without a handler, so the response is decided from here:
     * a refused request body must not cut it. */
    stream->static_owned = true;

    /* Pin the stream itself so cb_on_stream_close + the static FSM
     * close hook can fire after the dispatch frame returns. Released
     * in h2_static_on_static_done. */
    stream->refcount++;
}

static void h2_static_on_static_done(void *user, int status)
{
    (void)status;
    http2_stream_t *stream = (http2_stream_t *)user;
    http_connection_t *conn = http2_session_get_conn(stream->session);

    /* The H2 static hard-zero path has no coroutine, so it reaches neither the
     * dispose nor the dispose_tail seam — this is its only telemetry point. */
    if (!Z_ISUNDEF(stream->response_zv)) {
        http_request_telemetry(stream->request, Z_OBJ(stream->response_zv),
                             conn->counters, conn->log_state);
    }

    http_server_on_request_dispose(conn->counters);

    if (conn->handler_refcount > 0) {
        conn->handler_refcount--;
    }

    http_connection_destroy_if_idle_deferred(conn);

    /* Released by stream_close — drop the dispatch-side ref taken in on_hard_zero_armed. */
    http2_stream_release(stream);
}

/* H2 multiplexes on one TCP connection; Connection / Keep-Alive are
 * filtered out of every response anyway. Always keep-alive. */
static bool h2_static_keep_alive(void *user)
{
    (void)user;
    return true;
}

static const http_static_dispatch_cbs_t h2_static_dispatch_cbs = {
    .on_armed    = h2_static_on_hard_zero_armed,
    .on_done        = h2_static_on_static_done,
    .keep_alive            = h2_static_keep_alive,
};

/* Session calls this on HEADERS + END_HEADERS for each new stream.
 * Per plan §3.6 this fires regardless of END_STREAM so gRPC bidi
 * handlers start running before the body arrives.
 *
 * Spawns a per-stream handler coroutine whose extended_data is the
 * http2_stream_t*. Each stream's request_zv / response_zv live on
 * the stream, so concurrent streams can't trample each other —
 * unlike HTTP/1's one-request-per-connection generic on_request_ready
 * path. */
#ifdef HAVE_HTTP_SERVER_WEBSOCKET
static bool h2_request_is_ws_connect(http_request_t *req);
static void http2_ws_dispatch(http2_strategy_t *self, http2_stream_t *stream);
#endif

static void http2_strategy_dispatch(struct http_request_t *request,
                                    const uint32_t stream_id,
                                    void *user_data)
{
    (void)request;      /* Reachable via stream->request; we use that path. */
    http2_strategy_t *self = (http2_strategy_t *)user_data;

    http2_stream_t *stream = http2_session_find_stream(self->session,
                                                             stream_id);

    if (stream == NULL || self->conn == NULL) {
        return;
    }

    /* A stream the peer opened before it read the GOAWAY a stopping server
     * sent: its handler would run in the scope start() has cancelled.
     * REFUSED_STREAM tells the peer nothing was processed, so it may retry
     * the request elsewhere. The inbound path emits the frame after feed. */
    if (UNEXPECTED(self->conn->retired)) {
        (void)http2_session_submit_rst_stream(self->session, stream_id,
                                              NGHTTP2_REFUSED_STREAM);
        return;
    }

    /* Retry-After of a refusal taken before the static path (an extended
     * CONNECT, or a request nothing would take), 0 otherwise. */
    uint32_t rate_limit_retry = 0;

#ifdef HAVE_HTTP_SERVER_WEBSOCKET
    /* RFC 8441 Extended CONNECT → WebSocket. Detected before the normal
     * request / static / handler-null checks below (a WS-only server has
     * no conn->handler). Routes to the registered WS handler, unless the rate
     * limit refuses it: then it takes the normal path, and a non-2xx answer
     * rejects the CONNECT (RFC 8441 §5). */
    if (h2_request_is_ws_connect(stream->request)
        && http_protocol_has_handler(
               http_server_get_protocol_handlers(self->conn->server),
               HTTP_PROTOCOL_WEBSOCKET)) {
        rate_limit_retry = http_rate_limit_check(self->conn->server, stream->request,
                                                 self->conn->counters);

        if (EXPECTED(rate_limit_retry == 0)) {
            http2_ws_dispatch(self, stream);
            return;
        }
    }
#endif

    const grpc_mode_t grpc_mode = grpc_classify(
        stream->request,
        http_server_get_protocol_handlers(self->conn->server));
    const bool is_grpc = grpc_mode != GRPC_MODE_NONE;
    stream->is_grpc = is_grpc;

    /* Static-only deployments register a static mount but no PHP
     * handler — the static dispatch path below claims the request
     * before we ever check conn->handler. The PHP-handler-required
     * branches are guarded individually further down. */
    const bool has_static_mount =
        http_static_handler_count(self->conn->server) > 0;

    /* No handler, mount or gRPC handler takes the request. It counts against
     * the rate limit, and once refused it is answered 429 on the path below.
     * An admitted one is still dropped unanswered: an existing gap, not
     * intent. */
    if (self->conn->handler == NULL && !has_static_mount && !is_grpc
        && rate_limit_retry == 0) {
        rate_limit_retry = http_rate_limit_check(self->conn->server, stream->request,
                                                 self->conn->counters);

        if (EXPECTED(rate_limit_retry == 0)) {
            return;
        }
    }

    /* OOM-bailout protection for this read-path is provided by the
     * outer tls_fsm_io_callback_fn firewall (see http_connection_tls.c).
     * Wrapping dispatch in its own zend_try adds a setjmp on every
     * request (~50% perf regression measured); the outer firewall
     * catches with same emergency-abort semantics. */

    /* Build the PHP HttpRequest object from the parsed request. The
     * object takes ownership of the http_request_t — stream_free's
     * `request_dispatched` guard already knows not to free it again. */
    zval *req_obj = http_request_create_from_parsed(stream->request);
    ZVAL_COPY_VALUE(&stream->request_zv, req_obj);
    efree(req_obj);

    object_init_ex(&stream->response_zv, http_response_ce);
    http_response_set_protocol_version(Z_OBJ(stream->response_zv),
                                       self->conn->http_version);
    http_response_set_head(Z_OBJ(stream->response_zv),
                           http_request_method_is_head(stream->request));

    /* Let HttpResponse::write() reach this stream's chunk queue via
     * the vtable. Ops installed once at dispatch;
     * streaming mode is a handler opt-in (only activated when write()
     * is actually called). */
    http_response_install_stream_ops(Z_OBJ(stream->response_zv),
                                     &h2_stream_ops, stream);

    http_request_prepare_dispatch(stream->request, Z_OBJ(stream->response_zv),
                                  self->conn->config,
                                  self->conn->view->telemetry_enabled);

    if (is_grpc) {
        grpc_call_init_response(Z_OBJ(stream->response_zv), grpc_mode);
    }

    /* Static-handler dispatch (issue #13). Identical policy to the
     * H1 site in http_connection_dispatch_request:
     *   HARD_ZERO   — FSM owns the request; on_hard_zero_armed has
     *                 pinned conn + stream. Return without spawning a
     *                 coroutine; on_static_done eventually unpins.
     *   HANDLED     — response_obj populated synchronously (small
     *                 4xx body / soft skip). Mark stream->skip_handler
     *                 so http2_handler_coroutine_entry skips the user
     *                 handler; dispose still runs the regular
     *                 buffered-commit path so the wire frames go out.
     *   PASSTHROUGH — no mount matched; spawn the user handler. */
    if (UNEXPECTED(rate_limit_retry != 0)) {
        http_rate_limit_refuse(Z_OBJ(stream->response_zv), rate_limit_retry, false);
        stream->skip_handler = true;
    } else if (UNEXPECTED(has_static_mount)) {
        const http_static_result_t static_rc =
            http_static_try_serve(self->conn->server, stream->request,
                                  Z_OBJ(stream->response_zv),
                                  self->conn->counters,
                                  &h2_static_dispatch_cbs, stream);

        if (static_rc == HTTP_STATIC_HARD_ZERO) {
            return;
        }

        if (static_rc == HTTP_STATIC_HANDLED) {
            stream->skip_handler = true;
        }
    }

    /* A request static did not serve counts against the rate limit. */
    if (!stream->skip_handler) {
        rate_limit_retry = http_rate_limit_check(self->conn->server, stream->request,
                                                 self->conn->counters);

        if (UNEXPECTED(rate_limit_retry != 0)) {
            http_rate_limit_refuse(Z_OBJ(stream->response_zv), rate_limit_retry, is_grpc);
            stream->skip_handler = true;
        }
    }

    /* No PHP handler and the static path didn't claim the request:
     * synthesise a 404 on the response so the dispose-side commit
     * sends one. Otherwise the coroutine entry's handler==NULL
     * guard would silently return and the stream would hang until
     * the client times out. Mirrors the H1 path in
     * http_connection_dispatch_request. */
    if (self->conn->handler == NULL && !stream->skip_handler && !is_grpc) {
        http_response_static_set_status(Z_OBJ(stream->response_zv), 404);
        http_response_static_set_header(Z_OBJ(stream->response_zv),
            "content-type", 12, "text/plain; charset=utf-8", 25);
        zend_string *msg = zend_string_init("Not Found", 9, 0);
        http_response_static_set_body_str(Z_OBJ(stream->response_zv), msg);
        zend_string_release(msg);
        stream->skip_handler = true;
    }

    /* Spawn the handler coroutine. extended_data is the STREAM, not
     * the connection — that's what makes multiplex safe: N
     * coroutines hold N distinct stream pointers, each pointing at
     * its own zvals. */
    /* Per-request (per-stream) scope + handler coroutine. See
     * http_request_handler_coroutine_new — each multiplexed stream gets
     * its own request_context() subtree, isolated from sibling streams. */
    zend_coroutine_t *co = http_request_handler_coroutine_new(
        self->conn->scope, http2_handler_coroutine_entry, stream,
        http2_handler_coroutine_dispose,
        self->conn->view != NULL ? self->conn->view->request_scope : true);

    if (co == NULL) {
        zval_ptr_dtor(&stream->request_zv);
        ZVAL_UNDEF(&stream->request_zv);
        zval_ptr_dtor(&stream->response_zv);
        ZVAL_UNDEF(&stream->response_zv);
        return;
    }

    /* Save for cancellation (peer RST_STREAM, server shutdown). */
    stream->coroutine          = co;
    stream->request->coroutine = co;

    if (http_server_sample_stamps_enabled(self->conn->view)) {
        stream->request->enqueue_ns = zend_hrtime();
    }

    /* Bracket on the server's in-flight counter (paired with
     * http_server_on_request_dispose in http2_handler_coroutine_dispose).
     * Each H2 stream is a distinct logical request, so every stream
     * contributes one unit — CoDel/admission see H2 load at the right
     * granularity. */
    http_server_on_request_dispatch(self->conn->counters);

    /* Bump refcount — coroutine now holds its own reference. The
     * session's stream-table reference goes away when
     * on_stream_close_cb fires; our coroutine-held reference
     * survives until dispose returns. That decouples nghttp2's
     * close-during-drain from our handler-dispose lifecycle. */
    stream->refcount++;

    /* Bump the connection-level handler refcount too. Prevents the
     * read-callback peer-FIN path from freeing conn/strategy while
     * this handler is still running (see http_connection_destroy). */
    if (self->conn != NULL) {
        self->conn->handler_refcount++;
    }

    ZEND_ASYNC_ENQUEUE_COROUTINE(co);
}

/* -------------------------------------------------------------------------
 * Handler coroutine — HTTP/2-specific path.
 *
 * Mirrors the HTTP/1 http_handler_coroutine_entry/_dispose pair in
 * src/core/http_connection.c, but keyed on a stream instead of a
 * connection. One coroutine per stream → multiplex works.
 * ------------------------------------------------------------------------- */

/* Invokes the user handler with the stream's own (request, response)
 * zvals. All state lives on the stream — multiplexed coroutines
 * never touch a shared conn-level zval. */
static void http2_handler_coroutine_entry(void)
{
    const zend_coroutine_t *co = ZEND_ASYNC_CURRENT_COROUTINE;
    http2_stream_t *stream = (http2_stream_t *)co->extended_data;
    http_connection_t *conn = http2_session_get_conn(stream->session);

    /* Static-handler HANDLED path: response_obj already carries the
     * synchronous 4xx error body. Skip the user handler entirely;
     * dispose runs the normal buffered commit and the wire frames go
     * out the same way they would for any handler-set response. */
    if (stream->skip_handler) {
        return;
    }

    zend_fcall_t *handler = conn->handler;

    if (stream->is_grpc) {
        zend_fcall_t *grpc_handler = http_protocol_get_handler(
            http_server_get_protocol_handlers(conn->server),
            HTTP_PROTOCOL_GRPC);

        if (grpc_handler != NULL) {
            handler = grpc_handler;
        }
    }

    if (handler == NULL) { return; }

    const bool stamps = http_server_sample_stamps_enabled(conn->view);

    if (stream->request != NULL && stamps) {
        stream->request->start_ns = zend_hrtime();
    }

#ifdef HAVE_HTTP_COMPRESSION
    /* Inbound Content-Encoding decode (issue #8). Mirror of the H1
     * handler-entry hook — produces a canned error response and skips
     * the user handler when decoding fails. */
    if (stream->request != NULL) {
        int dec = http_compression_decode_request_body(
            stream->request, conn->config);

        if (dec != 0) {
            http_response_set_error(Z_OBJ(stream->response_zv), dec,
                http_compression_decode_status_text(dec));

            if (stamps) stream->request->end_ns = zend_hrtime();
            return;
        }
    }
#endif

    zval params[2], retval;
    ZVAL_COPY_VALUE(&params[0], &stream->request_zv);
    ZVAL_COPY_VALUE(&params[1], &stream->response_zv);
    ZVAL_UNDEF(&retval);

    zend_fcall_info fci = {
        .size           = sizeof(zend_fcall_info),
        .function_name  = handler->fci.function_name,
        .retval         = &retval,
        .params         = params,
        .object         = NULL,
        .param_count    = 2,
        .named_params   = NULL,
    };
    /* Bailout firewall — see http_handler_log_bailout in
     * src/core/http_connection.c for the rationale. Without it any
     * zend_bailout under the user handler propagates to
     * async_coroutine_execute's outer zend_catch and quietly retires the
     * worker via should_start_graceful_shutdown. */
    volatile bool bailout = false;
    http_bailout_state_t bailout_state;
    http_bailout_state_save(&bailout_state);

    zend_try
    {
        zend_call_function(&fci, &handler->fci_cache);
    }

    zend_catch
    {
        http_bailout_end_handler(&bailout_state);
        bailout = true;
    }

    zend_end_try();

    /* A handler past memory_limit is unwound with an exit, not a bailout
     * (core/oom_guard.h); it fails this request alone, as a bailout does. The
     * unwinding may end in a bailout as well, by the time limit for one. */
    if (UNEXPECTED(http_oom_take_handler_fatal())) {
        bailout = true;
    }

    if (UNEXPECTED(bailout)) {
        const char *m = (stream->request && stream->request->method)
                            ? ZSTR_VAL(stream->request->method) : "?";
        const char *u = (stream->request && stream->request->uri)
                            ? ZSTR_VAL(stream->request->uri) : "?";
        http_handler_log_bailout("h2", co, m, u);
        /* Skip retval dtor + sample — post-bailout PHP state cannot sustain
         * those. Stream dispose still runs and will RST or send whatever the
         * response was at the point of bailout; the flag keeps the telemetry
         * seams in dispose / dispose_tail off this request. */
        stream->handler_bailout = true;
        return;
    }

    /* Stamp end_ns + feed backpressure sample BEFORE retval dtor so
     * destructor time on a returned object doesn't count as service
     * time. Matches the HTTP/1 handler-coroutine discipline. Stamps and
     * the sample call are skipped when no consumer (CoDel/telemetry) is
     * active. */
    if (stream->request != NULL && stamps) {
        stream->request->end_ns = zend_hrtime();
        http_server_on_request_sample(
            conn->server,
            stream->request->start_ns - stream->request->enqueue_ns,
            stream->request->end_ns   - stream->request->start_ns,
            stream->request->end_ns);
    }

    zval_ptr_dtor(&retval);
}

/* Post-handler: serialise the response into HEADERS + DATA (+
 * trailers) frames and drain to the socket. See the body below for
 * the full commit-response dance — extracted so the dispose path is
 * small and easy to reason about. */
static bool http2_commit_stream_response(http_connection_t *conn,
                                         http2_stream_t *stream);

/* HttpResponse::sendFile() — H2 dispose hand-off (issue #13). Hijacks
 * dispose: pin stream + conn, kick the sendfile FSM, defer the
 * response-zval dtor + refcount drop tail to h2_sendfile_on_done. */
static void h2_sendfile_arm(http_connection_t *conn, http2_stream_t *stream);

/* Guaranteed cleanup — runs on normal return, exception, or
 * cancellation (peer RST_STREAM / server stop). The stream remains
 * in nghttp2's table until on_stream_close_cb tears it down; we
 * only release the PHP-side state here. */
static void http2_handler_coroutine_dispose_run(zend_coroutine_t *coroutine)
{
    http2_stream_t *stream = (http2_stream_t *)coroutine->extended_data;

    /* Break the back-pointer BEFORE anything else so a late
     * RST_STREAM handler can't re-enter ZEND_ASYNC_CANCEL on a
     * coroutine that's already tearing down. Same discipline as the
     * HTTP/1 coroutine dispose path. */
    stream->coroutine = NULL;

    if (stream->request != NULL) {
        stream->request->coroutine = NULL;
    }

    http_connection_t *conn = http2_session_get_conn(stream->session);

    /* Paired with http_server_on_request_dispatch in
     * http2_strategy_dispatch. conn->counters is always non-NULL (dummy
     * fallback), so the inline bump is safe regardless of conn state. */
    if (conn != NULL) {
        http_server_on_request_dispose(conn->counters);
    }

    /* A thrown handler exception becomes a response (derived below, or a
     * grpc-status / aborted stream) — mark it consumed on both escalation
     * paths so it isn't rethrown into EG and trip a premature graceful
     * shutdown of the whole worker (#101; see http_handler_coroutine_dispose). */
    if (coroutine->exception != NULL) {
        ZEND_COROUTINE_SET_EXCEPTION_HANDLED(coroutine);
        ZEND_ASYNC_EVENT_SET_EXC_CAUGHT(&coroutine->event);
    }

    const bool handler_failed =
        http_handler_failed(coroutine, stream->handler_bailout);

    if (!stream->is_grpc && !Z_ISUNDEF(stream->response_zv)) {
        http_response_reset_after_bailout(Z_OBJ(stream->response_zv),
                                          stream->handler_bailout);
    }

    /* gRPC answers with grpc-status alone, so the log is its only record. */
    if (coroutine->exception != NULL) {
        http_handler_log_uncaught(stream->is_grpc ? "grpc" : "http", coroutine->exception);
    }

    /* If the handler threw and never committed, derive a response
     * from the exception (an HttpException's code → status, message →
     * body; anything else → 500). Same
     * policy as the HTTP/1 dispose path in
     * http_handler_coroutine_dispose — kept in sync so
     * HttpException and parse-error cancellation behave identically
     * on both protocols. */
    if (coroutine->exception != NULL && conn != NULL &&
        !stream->is_grpc &&
        !Z_ISUNDEF(stream->response_zv) &&
        !http_response_is_committed(Z_OBJ(stream->response_zv))) {
        http_response_reset_from_exception(Z_OBJ(stream->response_zv),
                                           coroutine->exception);
    }

    if (!Z_ISUNDEF(stream->response_zv) &&
        !http_response_is_committed(Z_OBJ(stream->response_zv))) {
        http_response_set_committed(Z_OBJ(stream->response_zv));
    }

    if (!Z_ISUNDEF(stream->response_zv)) {
        stream->response_decided = true;
    }

    /* gRPC outcome → grpc-status trailer (policy in src/grpc/grpc_call.c). */
    if (stream->is_grpc && !Z_ISUNDEF(stream->response_zv)) {
        if (stream->request != NULL && stream->request->refused_status != 0) {
            grpc_call_ensure_refusal_status(Z_OBJ(stream->response_zv),
                                            stream->request->refused_status);
        } else {
            grpc_call_ensure_status(Z_OBJ(stream->response_zv),
                                    coroutine->exception != NULL
                                        || stream->handler_bailout);
        }
    }

    /* sendFile() handoff (issue #13). Take the descriptor before
     * the streaming/buffered branch so the FSM owns delivery; the
     * regular zval-dtor + refcount tail runs from h2_sendfile_on_done
     * after the FSM finalizes. Return early — dispose will resume
     * via on_done. */
    if (!Z_ISUNDEF(stream->response_zv) && conn != NULL
        && http_response_has_send_file(Z_OBJ(stream->response_zv))) {
        h2_sendfile_arm(conn, stream);
        return;
    }

    /* Streaming: skip the buffered commit, which would RST, and finish the
     * stream the handler already started — cleanly, or as failed when the
     * handler did not reach its end. */
    const bool is_streaming = !Z_ISUNDEF(stream->response_zv)
                              && http_response_is_streaming(Z_OBJ(stream->response_zv));

    if (stream->is_grpc && !Z_ISUNDEF(stream->response_zv)) {
        /* Delivery shape is gRPC policy — grpc_call_finish decides. */
        grpc_call_finish(Z_OBJ(stream->response_zv),
                         &h2_grpc_finish_ops, stream);
    } else if (is_streaming) {
        (void)http_response_finish_stream(Z_OBJ(stream->response_zv),
                                          handler_failed, -1);
    } else if (conn != NULL && !Z_ISUNDEF(stream->response_zv)) {
        (void)http2_commit_stream_response(conn, stream);
    }

    /* Status is final here (exception-derived, committed) and the sendFile
     * path already returned above, so this reports every non-sendFile stream
     * exactly once. The zvals are still live — the release below is 2→1. */
    if (EXPECTED(!stream->handler_bailout) && conn != NULL &&
        !Z_ISUNDEF(stream->response_zv)) {
        http_request_telemetry(stream->request, Z_OBJ(stream->response_zv),
                             conn->counters, conn->log_state);
    }

    /* zvals must outlive dispose: data_provider borrows response_body
     * past dispose (emit runs later from scheduler context). */
    http2_stream_release(stream);

    if (conn != NULL) {
        if (conn->handler_refcount > 0) {
            conn->handler_refcount--;
        }

        http_connection_destroy_if_idle_deferred(conn);
    }
}

static void http2_handler_coroutine_dispose(zend_coroutine_t *coroutine)
{
    http_oom_scope_dispose(coroutine, http2_handler_coroutine_dispose_run);
}

/* Shared dispose tail for h2 stream completion paths: dtor the request/
 * response zvals, drop the stream ref, release the connection handler ref
 * and finalise a deferred destroy. */
static void h2_stream_dispose_tail(http_connection_t *conn,
                                   http2_stream_t *stream)
{
    /* sendFile completion: the engine has stamped the real status (206/416/
     * 404/...) by now, which is exactly why telemetry is collected here and
     * not at the handler-entry tail, where it would always read 200. */
    if (EXPECTED(!stream->handler_bailout) && conn != NULL &&
        !Z_ISUNDEF(stream->response_zv)) {
        http_request_telemetry(stream->request, Z_OBJ(stream->response_zv),
                             conn->counters, conn->log_state);
    }

    if (!Z_ISUNDEF(stream->request_zv)) {
        zval_ptr_dtor(&stream->request_zv);
        ZVAL_UNDEF(&stream->request_zv);
    }

    if (!Z_ISUNDEF(stream->response_zv)) {
        http_response_replace_stream_ops(Z_OBJ(stream->response_zv), NULL, NULL);
        zval_ptr_dtor(&stream->response_zv);
        ZVAL_UNDEF(&stream->response_zv);
    }

    http2_stream_release(stream);

    if (conn != NULL) {
        if (conn->handler_refcount > 0) {
            conn->handler_refcount--;
        }

        http_connection_destroy_if_idle_deferred(conn);
    }
}

typedef struct {
    http_connection_t *conn;
    http2_stream_t    *stream;
} h2_sendfile_user_t;

static void h2_sendfile_on_done(void *user, int status)
{
    (void)status;
    h2_sendfile_user_t *u = (h2_sendfile_user_t *)user;
    http_connection_t *conn = u->conn;
    http2_stream_t *stream = u->stream;
    efree(u);

    /* Counters were retired in dispose; just run the shared tail. */
    h2_stream_dispose_tail(conn, stream);
}

static void h2_sendfile_arm(http_connection_t *conn, http2_stream_t *stream)
{
    /* Counters paired with the original dispatch's on_request_dispatch.
     * h2_handler_coroutine_dispose's tail would have done this; do it
     * now so dispose's early-return doesn't leak the in-flight count. */
    if (conn->counters != NULL) {
        http_server_on_request_dispose(conn->counters);
    }

    http_send_file_request_t *sf_req =
        http_response_take_send_file(Z_OBJ(stream->response_zv));

    if (sf_req == NULL) {
        /* Race / accounting bug — fall through to commit. */
        (void)http2_commit_stream_response(conn, stream);
        h2_stream_dispose_tail(conn, stream);

        return;
    }

    h2_sendfile_user_t *u = ecalloc(1, sizeof(*u));
    u->conn   = conn;
    u->stream = stream;

    if (!http_send_file_dispatch(stream->request, Z_OBJ(stream->response_zv),
                                  sf_req, h2_sendfile_on_done, u)) {
        /* Dispatch failed — response now carries a 500. Commit the
         * synthesized error response, then run the standard tail. */
        efree(u);
        (void)http2_commit_stream_response(conn, stream);
        h2_stream_dispose_tail(conn, stream);
    }
}

/* Hand @p len bytes to the connection's outbound queue, copied: the caller's
 * buffer is a static template. Only for bytes nghttp2 does not know it owes —
 * everything the session has queued goes out through http2_session_emit, so one
 * cursor walks the session. Plaintext only: a TLS session orders through the
 * BIO ring, and the call site is gated on that. False means the submit was
 * refused; the buffer is released either way. */
static bool h2c_queue_bytes(http_connection_t *conn, const void *src, const size_t len)
{
    if (len == 0) {
        return true;
    }

    void *const owned = emalloc(len);
    memcpy(owned, src, len);

    return http_connection_send_batched(conn, owned, len);
}

static int http2_feed(http_protocol_strategy_t *strategy,
                      http_connection_t *conn,
                      const char *data,
                      size_t len,
                      size_t *consumed_out)
{
    http2_strategy_t *self = (http2_strategy_t *)strategy;

    /* Lazily spin up the session on first feed. http2_session_new
     * submits initial SETTINGS + bumps the connection window, so by
     * the time this call returns, nghttp2 already has bytes queued
     * that the connection layer will drain. */
    if (self->session == NULL) {
        self->conn = conn;
        self->session = http2_session_new(conn,
                                          http2_strategy_dispatch, self);

        if (self->session == NULL) {
            if (consumed_out != NULL) { *consumed_out = 0; }
            return -1;
        }
    }

    /* Outer zend_bailout firewall — covers every nghttp2 callback
     * (cb_on_begin_headers → http2_stream_new ecalloc,
     * cb_on_data_chunk_recv → smart_str grow, cb_on_header → emalloc
     * for header zval, cb_on_frame_recv → http2_strategy_dispatch).
     * Dispatch has its own inner zend_try too — that catches first
     * and gives a finer-grained log site. This outer one is the
     * safety net for all the other nghttp2 callbacks plus any new
     * sites added in the future. Without it OOM in any of those
     * callbacks longjmps through nghttp2's C frames into libuv's
     * read-callback and dies in "Bailed out without a bailout
     * address". */
    /* zend_bailout firewall around nghttp2 callback chain (begin_headers,
     * on_header, on_data_chunk, on_frame_recv → http2_strategy_dispatch).
     * The outer TLS firewall would also catch but this one gives a
     * finer-grained log site and lets feed return a proper error code. */
    int rc;
    volatile bool feed_bailout = false;
    http_bailout_state_t bailout_state;
    http_bailout_state_save(&bailout_state);

    zend_try {
        rc = http2_session_feed(self->session, data, len, consumed_out);
    } zend_catch {
        http_bailout_state_restore(&bailout_state);
        feed_bailout = true;
        rc = -1;
    } zend_end_try();

    if (UNEXPECTED(feed_bailout)) {
        conn->write_timed_out = true;

        fprintf(stderr,
                "[true-async-server] zend_bailout in h2 feed: conn=%p — %s\n",
                (const void *)conn,
                PG(last_error_message) != NULL
                    ? ZSTR_VAL(PG(last_error_message)) : "(no PG message)");
        fflush(stderr);

        ZEND_ASYNC_SHUTDOWN();

        if (consumed_out != NULL) { *consumed_out = 0; }
        return -1;
    }

    if (rc < 0) {
        /* Error-path drain. When feed() flagged a bad connection preface
         * or a hard protocol violation, the session may have queued a
         * GOAWAY(PROTOCOL_ERROR) before giving up. Queue it so the peer
         * sees the diagnostic frame before we drop TCP — otherwise it
         * observes an unexplained EOF, which is non-compliant per RFC 9113
         * §3.4 and fails strict conformance tools. The destroy that follows
         * defers while the write is in flight, so the bytes still leave.
         *
         * TLS path is unaffected here: terminate_session + drain happens
         * inside the TLS coroutine's own write pipeline, not ours. */
        if (conn == NULL) {
            return rc;  /* Offline unit-test fixtures pass NULL conn. */
        }
        /* Plaintext-only error drain. On TLS the GOAWAY goes through
         * the TLS coroutine's own encrypt+write pipeline; writing raw
         * plaintext to the socket from here would corrupt the stream. */
        bool should_drain = conn->io != NULL;
#ifdef HAVE_OPENSSL
        should_drain = should_drain && conn->tls == NULL;
#endif
        if (should_drain) {
            /* Bad-preface path: nghttp2 can't queue a GOAWAY itself
             * once BAD_CLIENT_MAGIC has fired. Send the static
             * template instead — the session holds nothing to drain,
             * so these bytes are the whole message. */
            if (http2_session_should_emit_bad_preface_goaway(self->session)) {
                (void)h2c_queue_bytes(conn, http2_session_bad_preface_goaway_bytes(),
                                      HTTP2_BAD_PREFACE_GOAWAY_LEN);
            } else {
                http2_session_emit_now(self->session);
            }
        }

        self->session->emit_stopped = true;
        return rc;
    }

    /* Flush any control frames nghttp2 queued as a reaction to the
     * bytes we just fed — initial SETTINGS on first feed, SETTINGS
     * ACK, PING ACK, WINDOW_UPDATE, GOAWAY on errors, etc.
     *
     * Without this, a peer that sends preface + SETTINGS and waits
     * for server SETTINGS (h2spec, nghttp-without-request) deadlocks:
     * we've parsed its frames but never emit ours until a handler
     * commits a response. Curl doesn't notice because it sends the
     * first request back-to-back with the preface, and the response-
     * commit path drains everything together. Conformance tools are
     * pickier.
     *
     * Context discipline:
     *  - Plaintext h2c: http2_feed runs from the read-callback
     *    (scheduler context — cannot suspend), so the same emit the
     *    response path uses carries them: it queues on the connection
     *    without suspending, and skips while a writev is in flight
     *    because the completion re-drives it. Draining at the socket
     *    instead put these frames ahead of a response already queued,
     *    and lost whatever the socket refused — the bytes are gone from
     *    the session by then, so the body ended mid-frame.
     *  - TLS h2: http2_feed runs from the TLS coroutine, which has
     *    its own drain pipeline that flushes plaintext → BIO →
     *    ciphertext → socket after decrypt-and-process loops. We
     *    MUST NOT double-drain from here — injecting writes into
     *    the TLS state mid-loop corrupts OpenSSL's internal buffers.
     *    Skip the eager drain for TLS; control frames go out on the
     *    TLS coroutine's next natural write tick, which happens
     *    before the next read (plenty fast for h2spec-style timing).
     *  - Peer-RST-mid-stream paths (h2/007, h2/008) likewise rely on the
     *    nghttp2 callback + ZEND_ASYNC_CANCEL path that happens
     *    WITHIN session_feed; we must not pre-empt with a drain
     *    before the cancel has propagated.
     *
     * So: only drain eagerly when the connection is plaintext AND
     * it isn't in a coroutine context already (coroutine callers
     * will hit their own downstream drain loops). */
#ifdef HAVE_OPENSSL
    if (conn->tls != NULL) {
        return rc;
    }
#endif

    /* If we're already in a coroutine (e.g. a re-entry from the
     * handler path), skip — the caller owns the drain. */
    if (!ZEND_ASYNC_IS_SCHEDULER_CONTEXT
        && ZEND_ASYNC_CURRENT_COROUTINE != NULL) {
        return rc;
    }

    http2_session_emit(self->session);

    /* Session fully winding down (e.g. nghttp2 auto-submitted a
     * GOAWAY(PROTOCOL_ERROR) on an invalid inbound frame). Keeping the
     * TCP channel open would leave the peer hanging until its own
     * timeout. Signal the connection layer to tear down by returning
     * a non-zero rc — the error path already closes the socket. */
    if (!http2_session_want_read(self->session)) {
        /* The emit above skips a write in flight, and this verdict is read only
         * from here — a peer that has been told GOAWAY sends nothing more to
         * bring us back. Queue the last frames behind that write instead. */
        if (http2_session_want_write(self->session)) {
            http2_session_emit_now(self->session);
        }

        if (!http2_session_want_write(self->session)) {
            return -1;
        }
    }

    return rc;
}

/* Flatten a PHP response-headers HashTable into http2_header_view_t[].
 * Two-pass: count admissible (name, value) pairs, then fill — multi-value
 * array headers contribute one entry per string value. Uses caller-provided
 * scratch when it fits, else emallocs into *out_heap (caller efrees).
 * Returns the number of entries written to *out_view.
 *
 * The framing decision carries into both passes; they must agree, or the count
 * and the fill describe different header sets. @p cl_len digits of @p cl go out
 * as an entry of their own, ahead of the table. */
static size_t h2_flatten_response_headers(HashTable *headers,
                                          http2_header_view_t *scratch,
                                          const size_t scratch_cap,
                                          http2_header_view_t **out_view,
                                          http2_header_view_t **out_heap,
                                          const char *cl, const size_t cl_len,
                                          const bool keep_content_length)
{
    size_t total_values = cl_len != 0 ? 1 : 0;

    if (headers != NULL) {
        zend_string *name;
        zval        *values;
        ZEND_HASH_FOREACH_STR_KEY_VAL(headers, name, values) {
            if (name == NULL)                                              continue;

            if (!http_response_header_allowed_h2h3(ZSTR_VAL(name), ZSTR_LEN(name),
                                                   keep_content_length)) continue;

            if (EXPECTED(Z_TYPE_P(values) == IS_STRING)) {
                total_values++;
            } else if (Z_TYPE_P(values) == IS_ARRAY) {
                zval *val;
                ZEND_HASH_FOREACH_VAL(Z_ARRVAL_P(values), val) {
                    if (Z_TYPE_P(val) == IS_STRING) { total_values++; }
                } ZEND_HASH_FOREACH_END();
            }
        } ZEND_HASH_FOREACH_END();
    }

    http2_header_view_t *nv_view = scratch;
    http2_header_view_t *nv_heap = NULL;

    if (total_values > scratch_cap) {
        nv_heap = emalloc(total_values * sizeof(*nv_heap));
        nv_view = nv_heap;
    }

    size_t nv_count = 0;

    if (cl_len != 0) {
        nv_view[0].name      = "content-length";
        nv_view[0].name_len  = sizeof("content-length") - 1;
        nv_view[0].value     = cl;
        nv_view[0].value_len = cl_len;
        nv_count = 1;
    }

    if (headers != NULL) {
        zend_string *name;
        zval        *values;
        ZEND_HASH_FOREACH_STR_KEY_VAL(headers, name, values) {
            if (name == NULL)                                              continue;

            if (!http_response_header_allowed_h2h3(ZSTR_VAL(name), ZSTR_LEN(name),
                                                   keep_content_length)) continue;

            if (EXPECTED(Z_TYPE_P(values) == IS_STRING)) {
                nv_view[nv_count].name      = ZSTR_VAL(name);
                nv_view[nv_count].name_len  = ZSTR_LEN(name);
                nv_view[nv_count].value     = Z_STRVAL_P(values);
                nv_view[nv_count].value_len = Z_STRLEN_P(values);
                nv_count++;
            } else if (Z_TYPE_P(values) == IS_ARRAY) {
                zval *val;
                ZEND_HASH_FOREACH_VAL(Z_ARRVAL_P(values), val) {
                    if (Z_TYPE_P(val) != IS_STRING) { continue; }
                    nv_view[nv_count].name      = ZSTR_VAL(name);
                    nv_view[nv_count].name_len  = ZSTR_LEN(name);
                    nv_view[nv_count].value     = Z_STRVAL_P(val);
                    nv_view[nv_count].value_len = Z_STRLEN_P(val);
                    nv_count++;
                } ZEND_HASH_FOREACH_END();
            }
        } ZEND_HASH_FOREACH_END();
    }

    *out_view = nv_view;
    *out_heap = nv_heap;
    return nv_count;
}

/* Commit a response on a specific stream. Per-stream dispatch means
 * we already KNOW which stream, no scan needed.
 * Extracts status / headers / body / trailers from the PHP
 * HttpResponse, submits via http2_session_submit_response +
 * http2_session_submit_trailer, then drains HEADERS + DATA +
 * optional HEADERS(trailers) into the socket through
 * http_connection_send. */
static bool http2_commit_stream_response(http_connection_t *conn,
                                         http2_stream_t *stream)
{
    if (conn == NULL || conn->strategy == NULL || stream == NULL ||
        Z_ISUNDEF(stream->response_zv)) {
        return false;
    }

    zend_object *response_obj = Z_OBJ(stream->response_zv);
    http2_strategy_t *self = (http2_strategy_t *)conn->strategy;

    if (self->session == NULL) {
        return false;
    }

#ifdef HAVE_HTTP_COMPRESSION
    /* H2 reads body via http_response_get_body() directly rather than
     * http_response_format[/_parts], so the buffered apply hook lives
     * here too — must run before the headers flatten so the mutated
     * Content-Encoding/Vary ride the HEADERS frame. */
    {
        extern void http_compression_apply_buffered(zend_object *);
        http_compression_apply_buffered(response_obj);
    }
#endif

    /* Advertise H3 endpoint to H2 clients via Alt-Svc.
     * Same hook as H1; no-op when handler already set the header or
     * no H3 listener exists. Injected before the header-flatten so
     * the value rides the HEADERS frame. */
    {
        zend_string *alt = http_server_get_alt_svc_value(conn->server);

        if (alt != NULL) {
            http_response_set_alt_svc_if_unset(
                response_obj, ZSTR_VAL(alt), ZSTR_LEN(alt));
        }
    }

    /* The digits outlive the submit below, which is what the view points into. */
    char cl[HTTP_CONTENT_LENGTH_DIGITS];
    bool keep_cl;
    const size_t cl_len =
        http_response_wire_content_length(response_obj, cl, &keep_cl);

    /* Flatten response headers — nghttp2 copies name/value into its HPACK
     * dynamic table, so the backing zend_string memory only needs to live
     * through the submit call below. */
    HashTable *headers = http_response_get_headers(response_obj);

    http2_header_view_t scratch[HTTP2_NV_SCRATCH];
    http2_header_view_t *nv_view;
    http2_header_view_t *nv_heap;
    const size_t nv_count = h2_flatten_response_headers(
        headers, scratch, HTTP2_NV_SCRATCH, &nv_view, &nv_heap, cl, cl_len, keep_cl);

    const int status = http_response_get_status(response_obj);
    size_t body_len = 0;
    const char *body = http_response_get_body(response_obj, &body_len);

    const int submit_rc = http2_session_submit_response(
        self->session, stream->stream_id,
        status != 0 ? status : 200,
        nv_view, nv_count,
        body, body_len);

    if (nv_heap != NULL) { efree(nv_heap); }

    if (submit_rc != 0)  { return false; }

    /* Trailers belong to the data provider, which submits them at true EOF —
     * the only order nghttp2 accepts. A trailer HEADERS queued here, beside
     * DATA that has not been sent yet, displaces the DATA, and the peer reads
     * a complete response with an empty body. See h2_dp_mark_eof.
     *
     * GOAWAY after the response so it bundles with the final DATA in one
     * writev. drain_submitted guards multi-stream double-GOAWAY. */
    if (!conn->drain_submitted
        && http_server_should_drain_now(conn->server, conn, zend_hrtime())) {
        (void)http2_session_terminate(self->session, 0 /* NGHTTP2_NO_ERROR */);
        conn->drain_submitted = true;
        http_server_on_h2_goaway_sent(conn->counters);
    }

    http2_session_emit(self->session);
    return true;
}

/* -------------------------------------------------------------------------
 * Streaming response — vtable exported for HttpResponse::write().
 * All three ops take the http2_stream_t* ctx that dispatch stashed
 * into the PHP response object. They rely on the stream's
 * http2_session + owning connection staying alive for as long as the
 * response zval is — enforced by the coroutine refcount on the stream.
 * ------------------------------------------------------------------------- */

/* Commit status + headers using the streaming submit path. Called
 * lazily on the first h2_stream_append_chunk — buffered handlers
 * never touch this. Returns false on submit error (bad header set,
 * session gone). */
static bool h2_commit_streaming_headers(http_connection_t *conn,
                                        http2_stream_t *stream)
{
    if (conn == NULL || conn->strategy == NULL || stream == NULL
        || Z_ISUNDEF(stream->response_zv)) {
        return false;
    }

    zend_object *response_obj = Z_OBJ(stream->response_zv);
    http2_strategy_t *self = (http2_strategy_t *)conn->strategy;

    if (self->session == NULL) { return false; }

    /* Flatten headers — same path as commit_stream_response, just bundled
     * with submit_response_streaming at the end. */
    HashTable *headers = http_response_get_headers(response_obj);

    http2_header_view_t scratch[HTTP2_NV_SCRATCH];
    http2_header_view_t *nv_view;
    http2_header_view_t *nv_heap;
    /* A declared length is carried so the peer can hold the DATA frames to it;
     * without one the frames are the only framing there is. It is the handler's
     * own field in the table, so this path states no count of its own. */
    const size_t nv_count = h2_flatten_response_headers(
        headers, scratch, HTTP2_NV_SCRATCH, &nv_view, &nv_heap, NULL, 0,
        http_response_keeps_declared_length(response_obj));

    const int status = http_response_get_status(response_obj);
    const int rc = http2_session_submit_response_streaming(
        self->session, stream->stream_id,
        status != 0 ? status : 200,
        nv_view, nv_count);

    if (nv_heap != NULL) { efree(nv_heap); }
    return rc == 0;
}

/* Release body ref: zend_object (buffered) or zend_string (chunk), via GC_TYPE. */
static void h2_emit_ref_release(zend_refcounted *ref)
{
    if (GC_TYPE(ref) == IS_STRING) {
        zend_string_release((zend_string *)ref);
    } else {
        zend_object *obj = (zend_object *)ref;
        OBJ_RELEASE(obj);
    }
}

/* NOT for the h2c success path — there ownership moves into the writev ctx. */
static void h2_emit_state_cleanup(struct http2_emit_state *st)
{
    for (unsigned i = 0; i < st->body_refs_count; i++) {
        h2_emit_ref_release(st->body_refs[i]);
    }

    if (st->body_refs != NULL) { efree(st->body_refs); }

    if (st->records != NULL) { efree(st->records); }

    if (st->emit_buf_on_heap) { efree(st->emit_buf); }
}

/* Contract, and the reason a parked slice outranks the mode: http2_session.h.
 * Compiled with or without OpenSSL so the unit suite reaches it. */
bool h2_tls_emit_use_drain(const http2_session_t *session,
                           const enum h2_tls_emit_mode mode)
{
    if (http2_session_has_pending_send(session)) {
        return true;
    }

    if (mode == H2_EMIT_DRAIN) {
        return true;
    }

    return mode == H2_EMIT_HYBRID && session->large_streams_pending == 0;
}

#ifdef HAVE_OPENSSL
/* The configured preference, from env var TRUE_ASYNC_H2_TLS_EMIT_MODE =
 * drain | gather | hybrid. Read once, cached for process lifetime; an
 * unrecognised value reads as hybrid. */
static enum h2_tls_emit_mode h2_tls_emit_mode(void)
{
    static int cached = -1;

    if (cached < 0) {
        const char *m = getenv("TRUE_ASYNC_H2_TLS_EMIT_MODE");

        if (m == NULL)                          { cached = H2_EMIT_HYBRID; }
        else if (strcmp(m, "drain") == 0)       { cached = H2_EMIT_DRAIN;  }
        else if (strcmp(m, "gather") == 0)      { cached = H2_EMIT_GATHER; }
        else                                    { cached = H2_EMIT_HYBRID; }
    }

    return (enum h2_tls_emit_mode)cached;
}

/* DRAIN TLS emit (see enum doc above): mem_send + BIO_write, no gather
 * machinery. h2_send_callback / h2_send_data_callback are never invoked
 * because we drive nghttp2 via mem_send, not session_send. */
static void h2_emit_flush_tls_drain(http_connection_t *conn,
                                    http2_session_t *session)
{
    char buf[16384 + 9 + 256];
    const int need = (int)sizeof(buf);

    while (http2_session_want_write(session)) {
        const int guarantee =
            BIO_ctrl_get_write_guarantee(conn->tls_plaintext_bio);

        if (guarantee < need) {
            break;
        }

        const ssize_t n = http2_session_drain(session, buf, sizeof(buf));

        if (n < 0) {
            conn->tls_write_error = true;
            break;
        }

        if (n == 0) {
            break;
        }

        const int w = BIO_write(conn->tls_plaintext_bio, buf, (int)n);

        if (UNEXPECTED(w != (int)n)) {
            conn->tls_write_error = true;
            break;
        }
    }

    (void)tls_drain(conn);
}

/* Park an undelivered plaintext tail in the 32 KiB PT BIO queue. The
 * scheduler-side tls_drain (called by the emit flush) plus the
 * cipher-completion chain re-encrypt and ship it once the CT-out ring
 * drains — the same contract the DRAIN emit path uses. byte_cap
 * (H2_EMIT_TLS_BYTE_CAP) equals the PT ring and GATHER starts with the
 * ring empty, so the tail always fits; a full ring is unreachable in any
 * supported CT-out size and surfaces as a hard write error rather than a
 * silent stall. */
static bool h2_tls_park_plaintext(http_connection_t *conn,
                                  const char *ptr, const size_t len)
{
    size_t off = 0;

    while (off < len) {
        const int guarantee =
            BIO_ctrl_get_write_guarantee(conn->tls_plaintext_bio);

        if (UNEXPECTED(guarantee <= 0)) {
            return false;
        }

        const size_t room = (size_t)guarantee;
        const size_t need = (len - off) < room ? (len - off) : room;
        const int    w    = BIO_write(conn->tls_plaintext_bio, ptr + off, (int)need);

        if (UNEXPECTED(w != (int)need)) {
            return false;
        }

        off += need;
    }

    return true;
}

/* Encrypt a plaintext chunk for the TLS emit path. The fast path writes
 * straight into the CT-out ring via SSL_write; when that ring fills
 * (WANT_WRITE) the undelivered tail is parked in the PT queue (issue #29)
 * instead of being discarded — otherwise the connection hangs with the
 * body truncated. Once any bytes are parked, the rest of the pass must
 * follow them through the queue or a direct SSL_write would encrypt ahead
 * of the parked tail and reorder the stream. */
static bool h2_tls_write_chunk(http_connection_t *conn,
                               const char *ptr, const size_t len)
{
    size_t off = 0;

    if (BIO_ctrl_pending(conn->tls_plaintext_bio_app) == 0) {
        while (off < len) {
            size_t written = 0;
            const tls_io_result_t wrc = tls_write_plaintext(
                conn->tls, ptr + off, len - off, &written);

            off += written;

            if (written > 0) {
                http_server_on_tls_io(conn->counters, 0, written, 0, 0);
            }

            if (wrc == TLS_IO_OK) {
                continue;
            }

            /* CT-out ring full (or a renegotiation read) — stop the direct
             * encrypt and park whatever is left below. */
            if (wrc == TLS_IO_WANT_WRITE || wrc == TLS_IO_WANT_READ) {
                break;
            }

            return false;
        }
    }

    if (off < len) {
        return h2_tls_park_plaintext(conn, ptr + off, len - off);
    }

    return true;
}

/* HEADERS-only fast path: everything sits contiguous in emit_buf, one SSL_write. */
static bool h2_emit_flush_tls_contiguous(http_connection_t *conn,
                                         const struct http2_emit_state *st)
{
    return st->emit_buf_len == 0
         || h2_tls_write_chunk(conn, st->emit_buf, st->emit_buf_len);
}

/* Walk records[] honouring TLS record boundary: large body slices ship
 * direct, small records pack into one staged TLS record. */
static bool h2_emit_flush_tls_records(http_connection_t *conn,
                                      const struct http2_emit_state *st)
{
    char   stage[H2_TLS_RECORD_PAYLOAD_MAX];
    size_t stage_len = 0;
    bool   ok = true;

    for (unsigned i = 0; ok && i < st->records_count; i++) {
        const http2_emit_record_t *rec = &st->records[i];
        const char *ptr = rec->is_body
                            ? rec->body.ptr
                            : st->emit_buf + rec->buf.offset;
        const size_t len = rec->is_body ? rec->body.len : rec->buf.len;

        if (len >= H2_TLS_RECORD_PAYLOAD_MAX) {
            if (stage_len > 0) {
                ok = h2_tls_write_chunk(conn, stage, stage_len);
                stage_len = 0;
                if (!ok) { break; }
            }

            ok = h2_tls_write_chunk(conn, ptr, len);
            continue;
        }

        if (stage_len + len > H2_TLS_RECORD_PAYLOAD_MAX) {
            ok = h2_tls_write_chunk(conn, stage, stage_len);
            stage_len = 0;
            if (!ok) { break; }
        }

        memcpy(stage + stage_len, ptr, len);
        stage_len += len;
    }

    if (ok && stage_len > 0) {
        ok = h2_tls_write_chunk(conn, stage, stage_len);
    }

    return ok;
}

/* TLS emit: body records >= H2_TLS_RECORD_PAYLOAD_MAX go zero-copy;
 * smaller records pack into one TLS record via stage[]. */
static void h2_emit_flush_tls(http_connection_t *conn,
                              http2_session_t *session,
                              struct http2_emit_state *st)
{
    /* Gate on cipher_inflight; tls_cipher_completion re-enters us. */
    (void)tls_drain(conn);
    if (conn->tls_cipher_inflight > 0) {
        session->emit_state = NULL;
        return;
    }

    const int rc = nghttp2_session_send(session->ng);
    session->emit_state = NULL;

    const bool ok = (rc == 0) && (st->records == NULL
                                  ? h2_emit_flush_tls_contiguous(conn, st)
                                  : h2_emit_flush_tls_records(conn, st));

    h2_emit_state_cleanup(st);

    if (!ok) {
        conn->tls_write_error = true;
    }

    (void)tls_drain(conn);
}
#endif

/* h2c emit: flatten records[] (emit_buf slices + NO_COPY body) into an
 * iov[] shipped through one zero-copy writev_ex. */
static void h2_emit_flush_h2c(http_connection_t *conn,
                              http2_session_t *session,
                              struct http2_emit_state *st)
{
    const int rc = nghttp2_session_send(session->ng);
    session->emit_state = NULL;

    if (UNEXPECTED(rc != 0) || st->emit_buf_len == 0) {
        h2_emit_state_cleanup(st);
        return;
    }

    /* iov pointers outlive this frame — heap-promote. */
    if (!st->emit_buf_on_heap) {
        char *heap = emalloc(st->emit_buf_len);
        memcpy(heap, st->emit_buf, st->emit_buf_len);
        st->emit_buf = heap;
        st->emit_buf_on_heap = true;
    }

    /* HEADERS-only pass: synthesize one iov over emit_buf. */
    const unsigned niov = st->records != NULL ? st->records_count : 1u;
    zend_async_buf_t *iov = emalloc(niov * sizeof(*iov));

    if (st->records == NULL) {
        iov[0].base = st->emit_buf;
        iov[0].len  = st->emit_buf_len;
    } else {
        for (unsigned i = 0; i < st->records_count; i++) {
            const http2_emit_record_t *rec = &st->records[i];
            if (rec->is_body) {
                iov[i].base = (char *)rec->body.ptr;
                iov[i].len  = rec->body.len;
            } else {
                iov[i].base = st->emit_buf + rec->buf.offset;
                iov[i].len  = rec->buf.len;
            }
        }
    }

    h2_writev_ctx_t *ctx = emalloc(sizeof(*ctx));
    ctx->emit_buf      = st->emit_buf;
    ctx->iov           = iov;
    ctx->body_refs     = st->body_refs;
    ctx->body_refs_cnt = st->body_refs_count;

    if (st->records != NULL) { efree(st->records); }

    /* The buffer and the body references belong to ctx now, and the records
     * are gone. Detached from the state so a bailout below — the submit
     * allocates — does not free all three a second time through the caller's
     * h2_emit_state_cleanup. */
    st->records          = NULL;
    st->body_refs        = NULL;
    st->body_refs_count  = 0;
    st->emit_buf_on_heap = false;

    (void)http_connection_send_batched_writev(conn, iov, niov,
                                              h2c_writev_free_cb, ctx);
}

/* zend_bailout firewall: emalloc inside emit can longjmp out of scheduler
 * context (writev completion → notify_emit) and crash finalize. */
static void http2_emit_log_bailout(const http_connection_t *conn)
{
    const zend_string *last_err = PG(last_error_message);
    const char *cause = (last_err != NULL) ? ZSTR_VAL(last_err) : "(no PG message)";

    fprintf(stderr,
            "[true-async-server] zend_bailout in h2 emit: conn=%p — %s\n",
            (const void *)conn, cause);
    fflush(stderr);
}

static void h2_session_emit_ex(http2_session_t *session, const bool queue_behind_inflight)
{
    http_connection_t *conn = http2_session_get_conn(session);

    if (conn->write_timed_out || session->emit_stopped) {
        return;
    }

    char stack_buf[H2_EMIT_BUF_INITIAL_CAP];
    struct http2_emit_state st = {
        .emit_buf     = stack_buf,
        .emit_buf_cap = sizeof(stack_buf),
    };

    volatile bool bailout = false;
    http_bailout_state_t bailout_state;
    http_bailout_state_save(&bailout_state);

    zend_try
    {
#ifdef HAVE_OPENSSL
        if (conn->tls != NULL) {
            const bool use_drain =
                h2_tls_emit_use_drain(session, h2_tls_emit_mode());

            if (use_drain) {
                /* DRAIN: mem_send + BIO_write, no records[]/body_refs[] gather,
                 * no emit_state needed. */
                h2_emit_flush_tls_drain(conn, session);
            } else {
                st.byte_cap   = H2_EMIT_TLS_BYTE_CAP;
                session->emit_state = &st;
                h2_emit_flush_tls(conn, session, &st);
            }
        } else
#endif
        /* Skip if writev in flight; completion re-drives via notify_emit.
         * A caller that will not be there for that re-drive asks to queue
         * behind it instead — the tail copies where the writev would gather. */
        if (queue_behind_inflight || !conn->out_in_flight) {
            session->emit_state = &st;
            h2_emit_flush_h2c(conn, session, &st);
        }
    }

    zend_catch
    {
        http_bailout_state_restore(&bailout_state);
        bailout = true;
    }

    zend_end_try();

    if (UNEXPECTED(bailout)) {
        session->emit_state = NULL;
        h2_emit_state_cleanup(&st);
        conn->write_timed_out = true;
        /* Defensive: bailout between set-flag and WRITEV_EX submit would
         * leave the chain wedged forever (no completion to clear it). */
        conn->out_in_flight = false;

        http2_emit_log_bailout(conn);

        /* Hand off to the scheduler: ZEND_ASYNC_SHUTDOWN cancels every
         * live coroutine globally (cancel_queued_coroutines in
         * scheduler.c:813 uses a single shared CancellationException —
         * cheap and allocation-light even in OOM aftermath), starts
         * graceful shutdown, then start()'s deadline_tick_stop runs on
         * the way out and the worker thread exits cleanly. */
        ZEND_ASYNC_SHUTDOWN();
    }
}

void http2_session_emit(http2_session_t *session)
{
    h2_session_emit_ex(session, false);
}

void http2_session_emit_now(http2_session_t *session)
{
    h2_session_emit_ex(session, true);
}

static void h2c_writev_free_cb(void *user_data, zend_async_io_t *io)
{
    (void)io;
    h2_writev_ctx_t *ctx = (h2_writev_ctx_t *)user_data;

    for (unsigned i = 0; i < ctx->body_refs_cnt; i++) {
        h2_emit_ref_release(ctx->body_refs[i]);
    }

    if (ctx->body_refs != NULL) { efree(ctx->body_refs); }

    if (ctx->iov != NULL)       { efree(ctx->iov); }

    if (ctx->emit_buf != NULL)  { efree(ctx->emit_buf); }

    efree(ctx);
}

/* Park on stream->write_event (woken by WINDOW_UPDATE / ring-slot drain)
 * with write_timeout fallback. false on timeout/cancel (exception set). */
static bool h2_wait_for_drain_event(http2_stream_t *stream,
                                    http_connection_t *conn,
                                    const uint32_t timeout_ms)
{
    zend_coroutine_t *co = ZEND_ASYNC_CURRENT_COROUTINE;

    if (co == NULL || ZEND_ASYNC_IS_SCHEDULER_CONTEXT) {
        return false;
    }

    if (stream->write_event == NULL) {
        stream->write_event = async_plain_event_new();

        if (stream->write_event == NULL) { return false; }
    }

    zend_async_event_t *wake_ev = (zend_async_event_t *)stream->write_event;

    if (ZEND_ASYNC_WAKER_NEW(co) == NULL) { return false; }

    zend_async_resume_when(co, wake_ev, false,
                           zend_async_waker_callback_resolve, NULL);

    /* The shorter of the two bounds wins: a caller that named its own deadline
     * gets it, and the connection's write timeout still caps a caller that did
     * not. */
    uint32_t deadline_ms = conn != NULL ? conn->write_timeout_ms : 0;

    if (timeout_ms > 0 && (deadline_ms == 0 || timeout_ms < deadline_ms)) {
        deadline_ms = timeout_ms;
    }

    if (deadline_ms > 0) {
        zend_async_event_t *timer =
            &ZEND_ASYNC_NEW_TIMER_EVENT((zend_ulong) deadline_ms, false)->base;
        zend_async_resume_when(co, timer, true,
                               zend_async_waker_callback_timeout, NULL);
    }

    ZEND_ASYNC_SUSPEND();
    zend_async_waker_clean(co);

    if (EG(exception) != NULL) {
        return false;
    }

    return true;
}

/* Per-stream ring slot count. Dual-bounded backpressure: slot cap OR
 * stream_write_buffer_bytes high-water mark. */
#define H2_CHUNK_RING_SLOTS 8

/* First-send lazy: allocate ring + commit HEADERS. */
/* A non-NULL ring is what the rest of the stream reads as "the headers are on
 * the wire", so it is published only once they are: a ring left behind by a
 * failed commit would make abort reset a stream the peer never heard of. */
static bool h2_stream_init_ring(http_connection_t *conn, http2_stream_t *stream)
{
    zend_string **const ring = ecalloc(H2_CHUNK_RING_SLOTS, sizeof(zend_string *));

    stream->chunk_queue_cap   = H2_CHUNK_RING_SLOTS;
    stream->chunk_queue_head  = 0;
    stream->chunk_queue_tail  = 0;
    stream->chunk_queue_bytes = 0;
    stream->chunk_read_offset = 0;
    stream->chunk_queue       = ring;

    if (!h2_commit_streaming_headers(conn, stream)) {
        stream->chunk_queue = NULL;
        efree(ring);
        return false;
    }

    http_server_on_streaming_response_started(conn->counters);
    return true;
}

/* Park producer until ring has room (slot free AND bytes < max_bytes).
 * Returns false on timeout/cancel (caller releases chunk + bails). */
static bool h2_stream_wait_for_room(http2_stream_t *stream,
                                    http_connection_t *conn,
                                    const uint32_t max_bytes,
                                    const uint32_t timeout_ms)
{
    for (;;) {
        /* A peer that has gone will never drain the ring, so waiting for room
         * is waiting for nothing. The dispose path reaches this loop through
         * the compressing wrapper's trailer, and a coroutine parked there is
         * past the point where a cancellation can reach it. */
        if (stream->local_aborted || stream->peer_closed
            || conn->write_timed_out) {
            return false;
        }

        http2_stream_compact_chunk_queue(stream);

        if (stream->chunk_queue_tail < stream->chunk_queue_cap
            && (max_bytes == 0 || stream->chunk_queue_bytes < max_bytes)) {
            return true;
        }

        http_server_on_stream_backpressure(conn->counters);

        if (!h2_wait_for_drain_event(stream, conn, timeout_ms)) {
            return false;
        }

        http2_session_emit(stream->session);
    }
}

static int h2_stream_append_chunk(void *ctx, zend_string *chunk,
                                  const bool nonblocking)
{
    http2_stream_t *stream = (http2_stream_t *)ctx;
    http_connection_t *conn = http2_session_get_conn(stream->session);

    if (conn->write_timed_out || stream->local_aborted) {
        zend_string_release(chunk);
        return HTTP_STREAM_APPEND_STREAM_DEAD;
    }

    if (stream->chunk_queue == NULL && !h2_stream_init_ring(conn, stream)) {
        zend_string_release(chunk);
        return HTTP_STREAM_APPEND_STREAM_DEAD;
    }

    /* 0 disables byte cap; slot cap still bounds the ring. */
    const uint32_t max_bytes = conn->server != NULL
                             ? http_server_get_stream_write_buffer_bytes(conn->server)
                             : 0;

    /* A non-blocking caller gets the refusal the wait would have hidden;
     * nothing is queued, so the same chunk may be offered again. */
    if (nonblocking && !h2_stream_sendable(stream)) {
        zend_string_release(chunk);
        return HTTP_STREAM_APPEND_BACKPRESSURE;
    }

    if (!h2_stream_wait_for_room(stream, conn, max_bytes, 0)) {
        zend_string_release(chunk);
        return HTTP_STREAM_APPEND_STREAM_DEAD;
    }

    stream->chunk_queue[stream->chunk_queue_tail++] = chunk;
    stream->chunk_queue_bytes += ZSTR_LEN(chunk);

    http_server_on_stream_send(conn->counters, ZSTR_LEN(chunk));

    /* Resume DEFERRED data provider + emit. */
    (void)http2_session_resume_stream_data(stream->session, stream->stream_id);
    http2_session_emit(stream->session);

    return HTTP_STREAM_APPEND_OK;
}

/* Append one gRPC frame (consumes the ref) and end the stream. */
static void h2_grpc_append_frame_and_end(void *ctx, zend_string *frame)
{
    http2_stream_t *stream = (http2_stream_t *)ctx;

    /* conn may be torn down already; append_chunk derefs it unchecked */
    if (http2_session_get_conn(stream->session) == NULL) {
        zend_string_release(frame);
        return;
    }

    (void)h2_stream_append_chunk(stream, frame, false);   /* consumes the ref */
    h2_stream_mark_ended(stream);
}

/* Buffered commit — the Trailers-Only shape. */
static void h2_grpc_commit(void *ctx)
{
    http2_stream_t    *stream = (http2_stream_t *)ctx;
    http_connection_t *conn   = http2_session_get_conn(stream->session);

    if (conn != NULL && !Z_ISUNDEF(stream->response_zv)) {
        (void)http2_commit_stream_response(conn, stream);
    }
}

static void h2_stream_mark_ended(void *ctx)
{
    http2_stream_t *stream = (http2_stream_t *)ctx;

    if (stream->streaming_ended) {
        return;
    }

    stream->streaming_ended = true;

    /* Peer-RST removed nghttp2's stream state; resume + mem_send would
     * walk a stale data_provider and crash (phpt 092). */
    if (stream->peer_closed) {
        return;
    }

    /* sseStart() with no following event: headers/data-provider were never
     * committed (append_chunk's first-call path never ran). Commit an empty
     * streaming response now so the peer gets a valid 200, not a header-less
     * reset. The provider sees an empty ring + streaming_ended → EOF.
     * Mirrors h1_stream_mark_ended's lazy header commit. */
    if (stream->chunk_queue == NULL) {
        http_connection_t *conn = http2_session_get_conn(stream->session);

        if (!h2_stream_init_ring(conn, stream)) {
            return;
        }
    }

    (void)http2_session_resume_stream_data(stream->session, stream->stream_id);

    http2_session_emit(stream->session);
}

/* RST_STREAM(INTERNAL_ERROR) instead of END_STREAM. The reset is per-stream,
 * so the rest of the connection is untouched — which is the whole reason
 * HTTP/2 can report a failed body without losing anything else.
 *
 * What makes the clean end unreachable is nghttp2, not the flag: submitting a
 * reset moves its stream to the closing state, and the send predicate refuses
 * DATA from there before the data provider is ever consulted. streaming_ended
 * is raised as well so that the two early returns below — where the stream is
 * already gone and no reset can be sent — cannot be followed by an EOF either.
 *
 * The ring is emptied between the submit and the send. Before the submit the
 * provider could still read from it; after the send nghttp2 may already have
 * closed the stream and dropped the table's reference to it. */
static bool h2_stream_abort(void *ctx, const int64_t error_code)
{
    http2_stream_t *stream = (http2_stream_t *)ctx;

    if (stream->local_aborted) {
        return true;
    }

    /* The ring is created by the first committed chunk, so no ring means no
     * HEADERS on the wire: nothing to fail, and mark_ended's lazy commit
     * answers the peer better than a reset with no response before it. */
    if (stream->chunk_queue == NULL) {
        return false;
    }

    http_connection_t *const conn = http2_session_get_conn(stream->session);

    /* The ring still holds every chunk whose emit was skipped because a writev
     * was in flight, and the HEADERS commit can be among them: the append path
     * leaves those frames to the write completion's re-drive, while the submit
     * below moves the stream to a closing state where nghttp2 refuses DATA and
     * drops what it has queued for it. The flush puts the body the handler
     * produced on the wire ahead of the reset, and the reset says it is
     * incomplete. What the peer's window cannot take stays in the ring and is
     * released with it.
     *
     * It runs before streaming_ended is raised: with that flag the provider
     * marks EOF on the last DATA, and an END_STREAM would call the body whole.
     *
     * The flush cannot close this stream under us — cb_on_stream_close frees
     * the stream, and the pointer is read on every line below. Nothing queued
     * for this id ends it: END_STREAM waits on the flag still down, the reset
     * is not submitted yet, and a peer that reset it first is turned away by
     * the guard. */
    if (!stream->peer_closed && stream->session->emit_state == NULL
        && conn != NULL) {
        http2_session_emit_now(stream->session);
    }

    stream->local_aborted   = true;
    stream->streaming_ended = true;

    /* A producer parked for ring room has to learn the stream is gone from
     * somewhere; the reset itself never reaches it. */
    async_plain_event_fire((zend_async_event_t *)stream->write_event);

    /* Peer RST already took nghttp2's stream state down; submitting against
     * that id walks a stale data provider (phpt 092). */
    if (stream->peer_closed) {
        return true;
    }

    if (conn == NULL) {
        return true;
    }

    (void)http2_session_submit_rst_stream(
        stream->session, stream->stream_id,
        error_code < 0 ? NGHTTP2_INTERNAL_ERROR : (uint32_t) error_code);

    /* Released through the accounting wrapper: a static-delivery ring owes
     * its budget the debit. Slices already emitted are not here — they left
     * the ring holding their own reference. */
    while (stream->chunk_queue_head < stream->chunk_queue_tail) {
        zend_string *chunk = stream->chunk_queue[stream->chunk_queue_head];
        stream->chunk_queue[stream->chunk_queue_head++] = NULL;

        if (chunk != NULL) {
            h2_static_account_release_chunk(stream, chunk);
        }
    }

    stream->chunk_queue_head  = 0;
    stream->chunk_queue_tail  = 0;
    stream->chunk_queue_bytes = 0;
    stream->chunk_read_offset = 0;

    http2_session_emit_now(stream->session);
    return true;
}

static zend_async_event_t *h2_stream_get_wait_event(void *ctx)
{
    http2_stream_t *stream = (http2_stream_t *)ctx;

    if (stream->write_event == NULL) {
        stream->write_event = async_plain_event_new();
    }

    return (zend_async_event_t *)stream->write_event;
}

/* sendable() backing: true if append_chunk would proceed without suspend. */
static bool h2_stream_sendable(void *ctx)
{
    http2_stream_t *stream = (http2_stream_t *)ctx;

    if (stream->local_aborted) {
        return false;
    }

    if (stream->chunk_queue == NULL) {
        return true;   /* not started — first write() always proceeds */
    }

    if (stream->chunk_queue_tail - stream->chunk_queue_head
            >= stream->chunk_queue_cap) {
        return false;  /* all slots live */
    }

    const http_connection_t *conn = http2_session_get_conn(stream->session);
    const uint32_t max_bytes = conn->server != NULL
                             ? http_server_get_stream_write_buffer_bytes(conn->server)
                             : 0;

    return max_bytes == 0 || stream->chunk_queue_bytes < max_bytes;
}

/* Peer reset and a timed-out write are both terminal; the ring being full is
 * not, and belongs to sendable() instead. */
static bool h2_stream_is_alive(void *ctx)
{
    const http2_stream_t *stream = (const http2_stream_t *)ctx;

    if (stream == NULL || stream->peer_closed || stream->local_aborted) {
        return false;
    }

    const http_connection_t *conn = http2_session_get_conn(stream->session);

    return conn != NULL && !conn->write_timed_out;
}

/* The same loop append_chunk takes when the ring is full: it re-pumps the
 * session on each wake, which a bare park on the drain event would not. */
static bool h2_stream_wait_writable(void *ctx, const uint32_t timeout_ms)
{
    http2_stream_t *stream = (http2_stream_t *)ctx;

    http_connection_t *conn = http2_session_get_conn(stream->session);

    if (conn == NULL) {
        return false;
    }

    const uint32_t max_bytes = conn->server != NULL
                             ? http_server_get_stream_write_buffer_bytes(conn->server)
                             : 0;

    return h2_stream_wait_for_room(stream, conn, max_bytes, timeout_ms);
}

const http_response_stream_ops_t h2_stream_ops = {
    .append_chunk        = h2_stream_append_chunk,
    .sendable            = h2_stream_sendable,
    .is_alive            = h2_stream_is_alive,
    .wait_writable       = h2_stream_wait_writable,
    .mark_ended          = h2_stream_mark_ended,
    .abort               = h2_stream_abort,
    .get_wait_event      = h2_stream_get_wait_event,
    .send_static_response = h2_stream_send_static_response,
};

#ifdef HAVE_HTTP_SERVER_WEBSOCKET
/* ===== WebSocket over HTTP/2 (RFC 8441) ===================================
 * A WebSocket lives in ONE multiplexed stream. Accept = a streaming 200
 * (no END_STREAM); outbound wslay frames ride the chunk-ring as DATA;
 * inbound DATA feeds wslay (cb_on_data_chunk_recv). Reuses the existing
 * per-stream streaming machinery + handler-coroutine lifecycle. The
 * ws_session is owned by the stream (freed in http2_stream_release). */

extern zval *http_request_create_from_parsed(http_request_t *req);

/* True for an RFC 8441 Extended CONNECT: :method=CONNECT + :protocol=websocket. */
static bool h2_request_is_ws_connect(http_request_t *req)
{
    if (req == NULL || req->method == NULL || req->headers == NULL
        || !zend_string_equals_literal_ci(req->method, "CONNECT")) {
        return false;
    }
    zval *p = zend_hash_str_find(req->headers, "protocol", sizeof("protocol") - 1);
    return p != NULL && Z_TYPE_P(p) == IS_STRING
        && zend_string_equals_literal_ci(Z_STR_P(p), "websocket");
}

/* --- transport ops: wslay outbound bytes → this stream's DATA ring --- */
static bool ws_h2_send(void *ctx, const uint8_t *data, size_t len)
{
    http2_stream_t *stream = (http2_stream_t *)ctx;
    /* append_chunk takes ownership of the zend_string and suspends the
     * producer coroutine for backpressure when the ring is full. */
    zend_string *z = zend_string_init((const char *)data, len, 0);
    return h2_stream_append_chunk(stream, z, false) == HTTP_STREAM_APPEND_OK;
}

static bool ws_h2_send_internal(void *ctx, const uint8_t *data, size_t len)
{
    http2_stream_t *stream = (http2_stream_t *)ctx;
    /* Event-loop context (keepalive PING / auto-PONG): MUST NOT suspend.
     * Append directly when a ring slot is free; drop otherwise — control
     * frames are losslessly re-sent next interval. */
    if (stream->chunk_queue == NULL || stream->peer_closed) {
        return true;
    }
    http2_stream_compact_chunk_queue(stream);
    if (stream->chunk_queue_tail >= stream->chunk_queue_cap) {
        return true;
    }
    stream->chunk_queue[stream->chunk_queue_tail++] =
        zend_string_init((const char *)data, len, 0);
    stream->chunk_queue_bytes += len;
    (void)http2_session_resume_stream_data(stream->session, stream->stream_id);
    h2_session_schedule_emit(stream->session);   /* deferred — safe from cb ctx */
    return true;
}

static const ws_transport_ops_t ws_h2_transport = {
    .send          = ws_h2_send,
    .send_internal = ws_h2_send_internal,
    .sendable      = h2_stream_sendable,
};

/* Commit the streaming 200 + bring the per-stream wslay session online.
 * Deferred until the first WS I/O (so the handler may reject() first).
 * Sets BOTH stream->ws_session and w->session. */
bool http2_ws_accept(http2_stream_t *stream, websocket_object *w,
                     const char *subprotocol, const int deflate_bits)
{
    (void)deflate_bits;
    if (stream->ws_session != NULL) {
        return true;   /* already accepted */
    }

    http_connection_t *conn = http2_session_get_conn(stream->session);
    if (conn == NULL) {
        return false;
    }

    /* Pre-allocate the chunk ring directly — h2_stream_init_ring would
     * commit headers from a response object a WebSocket has none of. */
    if (stream->chunk_queue == NULL) {
        stream->chunk_queue_cap   = H2_CHUNK_RING_SLOTS;
        stream->chunk_queue       = ecalloc(stream->chunk_queue_cap,
                                            sizeof(zend_string *));
        stream->chunk_queue_head  = 0;
        stream->chunk_queue_tail  = 0;
        stream->chunk_queue_bytes = 0;
        stream->chunk_read_offset = 0;
    }

    http2_header_view_t hv[2];
    size_t nhv = 0;
    if (subprotocol != NULL) {
        hv[nhv].name      = "sec-websocket-protocol";
        hv[nhv].name_len  = sizeof("sec-websocket-protocol") - 1;
        hv[nhv].value     = subprotocol;
        hv[nhv].value_len = strlen(subprotocol);
        nhv++;
    }
#ifdef HAVE_HTTP_COMPRESSION
    char ext_buf[128];

    if (deflate_bits > 0) {
        /* Mirror the H1 101: no_context_takeover both ways; a below-default
         * window echoes the honoured server_max_window_bits cap. */
        int n = snprintf(ext_buf, sizeof(ext_buf), "permessage-deflate; "
            "server_no_context_takeover; client_no_context_takeover");

        if (deflate_bits < 15) {
            n += snprintf(ext_buf + n, sizeof(ext_buf) - (size_t)n,
                          "; server_max_window_bits=%d", deflate_bits);
        }

        hv[nhv].name      = "sec-websocket-extensions";
        hv[nhv].name_len  = sizeof("sec-websocket-extensions") - 1;
        hv[nhv].value     = ext_buf;
        hv[nhv].value_len = (size_t)n;
        nhv++;
    }
#endif

    if (http2_session_submit_response_streaming(stream->session,
            stream->stream_id, 200, nhv ? hv : NULL, nhv) != 0) {
        return false;
    }
    http2_session_emit(stream->session);

    stream->ws_session = ws_session_init_ex(conn, &ws_h2_transport, stream);
    if (stream->ws_session == NULL) {
        return false;
    }
    stream->is_websocket = true;
    w->session = stream->ws_session;

#ifdef HAVE_HTTP_COMPRESSION
    /* Enable the codec before replaying any buffered DATA below. */
    if (deflate_bits > 0
        && !ws_session_enable_pmce(stream->ws_session, deflate_bits)) {
        return false;
    }
#endif

    /* Replay DATA the client pipelined before accept. */
    if (stream->request_body_buf.s != NULL) {
        (void)ws_session_feed(stream->ws_session,
            (const uint8_t *)ZSTR_VAL(stream->request_body_buf.s),
            ZSTR_LEN(stream->request_body_buf.s));
        smart_str_free(&stream->request_body_buf);
    }
    return true;
}

/* Stream-close hook (peer END_STREAM or RST): wake a recv()-blocked
 * handler so it returns NULL / unwinds. Fired once from cb_on_stream_close. */
static void ws_h2_on_close(void *user, uint32_t error_code)
{
    (void)error_code;
    http2_stream_t *stream = (http2_stream_t *)user;
    if (stream->ws_session != NULL) {
        ws_session_mark_peer_closed(stream->ws_session);
    }
}

/* Per-stream WS handler context (mirrors H1 ws_handler_ctx_t). */
typedef struct {
    http2_stream_t *stream;
    zend_fcall_t   *handler;
    zval            websocket_zv;
    zval            request_zv;
    zval            upgrade_zv;
    unsigned        handler_bailout : 1;   /* zend_bailout caught in the entry */
} ws_h2_ctx_t;

static void ws_h2_handler_entry(void)
{
    const zend_coroutine_t *co = ZEND_ASYNC_CURRENT_COROUTINE;
    ws_h2_ctx_t *ctx = (ws_h2_ctx_t *)co->extended_data;

    zval params[3], retval;
    ZVAL_COPY_VALUE(&params[0], &ctx->websocket_zv);
    ZVAL_COPY_VALUE(&params[1], &ctx->request_zv);
    ZVAL_COPY_VALUE(&params[2], &ctx->upgrade_zv);
    ZVAL_UNDEF(&retval);

    /* Bailout firewall — see http_handler_log_bailout in http_connection.c. */
    http_bailout_state_t bailout_state;
    http_bailout_state_save(&bailout_state);

    zend_try
    {
        call_user_function(NULL, NULL, &ctx->handler->fci.function_name,
                           &retval, 3, params);
    }

    zend_catch
    {
        http_bailout_end_handler(&bailout_state);
        ctx->handler_bailout = 1;
    }

    zend_end_try();

    /* A handler past memory_limit is unwound with an exit, not a bailout
     * (core/oom_guard.h); it fails this request alone, as a bailout does. The
     * unwinding may end in a bailout as well, by the time limit for one. */
    if (UNEXPECTED(http_oom_take_handler_fatal())) {
        ctx->handler_bailout = 1;
    }

    if (UNEXPECTED(ctx->handler_bailout)) {
        const http_request_t *const req = ctx->stream->request;
        http_handler_log_bailout("ws-h2", co,
            (req != NULL && req->method != NULL) ? ZSTR_VAL(req->method) : "?",
            (req != NULL && req->uri    != NULL) ? ZSTR_VAL(req->uri)    : "?");
        /* No PHP API past this point (post-bailout EG state). */
        return;
    }

    zval_ptr_dtor(&retval);
}

static void ws_h2_handler_dispose_run(zend_coroutine_t *coroutine)
{
    ws_h2_ctx_t *ctx = (ws_h2_ctx_t *)coroutine->extended_data;
    if (ctx == NULL) {
        return;
    }
    http2_stream_t *stream = ctx->stream;
    coroutine->extended_data = NULL;
    stream->coroutine = NULL;
    if (stream->request != NULL) {
        stream->request->coroutine = NULL;
    }

    http_connection_t *conn = http2_session_get_conn(stream->session);
    if (conn != NULL) {
        http_server_on_request_dispose(conn->counters);
    }

    websocket_object *w = (Z_TYPE(ctx->websocket_zv) == IS_OBJECT)
        ? websocket_from_obj(Z_OBJ(ctx->websocket_zv)) : NULL;
    websocket_upgrade_object *u = (Z_TYPE(ctx->upgrade_zv) == IS_OBJECT)
        ? websocket_upgrade_from_obj(Z_OBJ(ctx->upgrade_zv)) : NULL;

    /* Same failure contract as the H1 upgrade path (#119); reject() wins. */
    const int  exc_status = ws_handler_consume_exception(coroutine);
    const bool failed     = (exc_status != 0) || ctx->handler_bailout;

    int reject_status = (u != NULL) ? u->reject_status : 0;
    if (reject_status == 0 && failed) {
        reject_status = (exc_status != 0) ? exc_status : 500;
    }

    if (w != NULL && !w->committed && reject_status != 0) {
        if (!stream->peer_closed) {
            (void)http2_session_submit_response(stream->session,
                stream->stream_id, reject_status, NULL, 0, NULL, 0);
            http2_session_emit(stream->session);
        }
    } else if (failed && w != NULL && w->committed && !w->closed) {
        ws_handler_close_internal_error(w);
        if (!stream->peer_closed) {
            h2_stream_mark_ended(stream);
        }
    } else if (w != NULL && !w->committed) {
        /* Handler exited without WS I/O and without rejecting: accept,
         * then end the stream so the peer sees a clean open/close. */
        (void)ws_commit_upgrade(w, true);
        if (EG(exception) != NULL) {
            zend_clear_exception();
        }
        if (!stream->peer_closed) {
            h2_stream_mark_ended(stream);
        }
    } else if (w != NULL && w->committed && !stream->peer_closed) {
        /* Normal exit: flush any queued CLOSE frame + EOF the stream. */
        h2_stream_mark_ended(stream);
    }

    if (w != NULL) {
        w->closed  = true;
        w->session = NULL;
    }

    zval_ptr_dtor(&ctx->request_zv);
    zval_ptr_dtor(&ctx->websocket_zv);
    zval_ptr_dtor(&ctx->upgrade_zv);
    efree(ctx);

    http2_stream_release(stream);

    if (conn != NULL && conn->handler_refcount > 0) {
        conn->handler_refcount--;
        /* This pin may be the last thing a teardown asked for mid-stream is
         * waiting on. */
        http_connection_destroy_if_idle_deferred(conn);
    }
}

static void ws_h2_handler_dispose(zend_coroutine_t *coroutine)
{
    http_oom_scope_dispose(coroutine, ws_h2_handler_dispose_run);
}

/* Spawn the WS handler coroutine for an accepted Extended CONNECT stream.
 * Mirrors http2_strategy_dispatch's spawn + ws_dispatch_try_upgrade's WS
 * object wiring. */
static void http2_ws_dispatch(http2_strategy_t *self, http2_stream_t *stream)
{
    http_connection_t *conn = self->conn;
    HashTable *const handlers = http_server_get_protocol_handlers(conn->server);
    zend_fcall_t *const handler = handlers != NULL
        ? http_protocol_get_handler(handlers, HTTP_PROTOCOL_WEBSOCKET) : NULL;

    if (handler == NULL) {
        return;   /* caller already checked, but be defensive */
    }

    ws_h2_ctx_t *ctx = ecalloc(1, sizeof(*ctx));
    ctx->stream  = stream;
    ctx->handler = handler;

    zval *req_obj = http_request_create_from_parsed(stream->request);
    ZVAL_COPY_VALUE(&ctx->request_zv, req_obj);
    efree(req_obj);

    /* No Sec-WebSocket-Accept in RFC 8441 — pass a zeroed slot. */
    static const char ws_h2_no_accept[28] = {0};
    zend_object *ws_obj = websocket_object_create_pre_commit(conn, ws_h2_no_accept);
    ZVAL_OBJ(&ctx->websocket_zv, ws_obj);
    websocket_object *w = websocket_from_obj(ws_obj);
    w->h2_stream = stream;

    zend_object *up_obj = websocket_upgrade_object_create(conn, stream->request);
    ZVAL_OBJ(&ctx->upgrade_zv, up_obj);
    Z_ADDREF(ctx->upgrade_zv);
    ZVAL_COPY_VALUE(&w->upgrade_zv, &ctx->upgrade_zv);
    websocket_upgrade_from_obj(up_obj)->ws = ws_obj;

    /* Mark WS now so pre-accept inbound DATA is buffered (not parsed as a
     * body) and a peer close/RST wakes a suspended recv(). */
    stream->is_websocket  = true;
    stream->on_close      = ws_h2_on_close;
    stream->on_close_user = stream;

    zend_coroutine_t *co = http_request_handler_coroutine_new(
        conn->scope, ws_h2_handler_entry, ctx, ws_h2_handler_dispose,
        conn->view != NULL ? conn->view->request_scope : true);

    if (co == NULL) {
        zval_ptr_dtor(&ctx->request_zv);
        zval_ptr_dtor(&ctx->websocket_zv);
        zval_ptr_dtor(&ctx->upgrade_zv);
        efree(ctx);
        stream->is_websocket  = false;
        stream->on_close      = NULL;
        stream->on_close_user = NULL;
        return;
    }

    stream->coroutine          = co;
    stream->request->coroutine = co;
    http_server_on_request_dispatch(conn->counters);
    stream->refcount++;
    conn->handler_refcount++;
    ZEND_ASYNC_ENQUEUE_COROUTINE(co);
}
#endif /* HAVE_HTTP_SERVER_WEBSOCKET */

/* External entry for tls_cipher_completion. No-op on non-h2. */
void http2_conn_notify_emit(http_connection_t *conn)
{
    if (conn == NULL || conn->strategy == NULL ||
        conn->protocol_type != HTTP_PROTOCOL_HTTP2) {
        return;
    }

    const http2_strategy_t *self = (const http2_strategy_t *)conn->strategy;

    if (self->session != NULL) {
        http2_session_emit(self->session);
    }
}

/* Submits GOAWAY(NO_ERROR) once per connection and flushes it. Returns true
 * when the connection may close now: the session has no active stream and
 * nothing left to write, or the connection is not HTTP/2. */
bool http2_conn_retire(http_connection_t *conn)
{
    if (conn == NULL || conn->strategy == NULL ||
        conn->protocol_type != HTTP_PROTOCOL_HTTP2) {
        return true;
    }

    const http2_strategy_t *self = (const http2_strategy_t *)conn->strategy;

    if (self->session == NULL) {
        return true;
    }

    if (!conn->drain_submitted) {
        (void)http2_session_terminate(self->session, NGHTTP2_NO_ERROR);
        conn->drain_submitted = true;
        http_server_on_h2_goaway_sent(conn->counters);
    }

    http2_session_emit(self->session);

    /* nghttp2 stops wanting to read once the GOAWAY has left and no stream is
     * active. A write in flight holds the GOAWAY back, and then the session
     * is still busy here. */
    if (http2_session_want_read(self->session)) {
        return false;
    }

    if (http2_session_want_write(self->session)) {
        http2_session_emit_now(self->session);
    }

    return !http2_session_want_write(self->session);
}

static void http2_strategy_send_response(http_connection_t *conn, void *response)
{
    (void)conn;
    (void)response;
    /* The HTTP/1 dispose path still owns the format+send flow and the
     * HTTP/2 side routes through http2_strategy_commit_response
     * directly (called from dispose on protocol==HTTP2). */
}

static void http2_strategy_reset(http_connection_t *conn)
{
    (void)conn;
    /* No-op for HTTP/2: per-request reset happens at the stream level,
     * not at the connection level. Streams are created/destroyed inside
     * the nghttp2 callback table. */
}

static void http2_strategy_dispose(http_protocol_strategy_t *strategy)
{
    http2_strategy_t *self = (http2_strategy_t *)strategy;

    if (self->session != NULL) {
        http2_session_free(self->session);
        self->session = NULL;
    }
}

static void http2_strategy_cleanup(http_connection_t *conn)
{
    if (conn == NULL || conn->strategy == NULL) {
        return;
    }

    http2_strategy_dispose(conn->strategy);
}

http_protocol_strategy_t *http_protocol_strategy_http2_create(void)
{
    http2_strategy_t *self = ecalloc(1, sizeof(*self));

    self->base.protocol_type    = HTTP_PROTOCOL_HTTP2;
    self->base.name             = "HTTP/2";
    self->base.on_request_ready = NULL;   /* wired by the connection layer */
    self->base.feed             = http2_feed;
    self->base.send_response    = http2_strategy_send_response;
    self->base.reset            = http2_strategy_reset;
    self->base.cleanup          = http2_strategy_cleanup;
    self->base.dispose          = http2_strategy_dispose;
    self->session               = NULL;

    return &self->base;
}

