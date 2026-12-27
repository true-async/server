/*
  +----------------------------------------------------------------------+
  | Copyright (c) TrueAsync                                              |
  +----------------------------------------------------------------------+
  | Licensed under the Apache License, Version 2.0                       |
  +----------------------------------------------------------------------+
*/

#ifndef HTTP_CONNECTION_H
#define HTTP_CONNECTION_H

#include "php.h"
#include "main/php_network.h"   /* php_socket_t, SOCK_ERR, closesocket */
#include "Zend/zend_async_API.h"
#include "php_http_server.h"
#include "tls_layer.h"

#ifdef HAVE_OPENSSL
#include <openssl/bio.h>
#endif

#include <stdint.h>

/* Plaintext ring fed by tls_push. Sized for one MAX_FRAME_SIZE H2
 * frame (16 KiB) plus one in-flight TLS record (16 KiB). */
#define HTTP_TLS_PLAINTEXT_RING_BYTES      (32 * 1024)
/* Back-channel half of the plaintext BIO pair is unused (we never write into
 * tls_plaintext_bio_app), so cap at one TLS record. */
#define HTTP_TLS_PLAINTEXT_RING_BACK_BYTES (17 * 1024)

typedef struct http1_parser_t http1_parser_t;
typedef struct http_request_t http_request_t;
typedef struct _http_protocol_strategy_t http_protocol_strategy_t;
typedef struct _http_connection_read_cb http_connection_read_cb_t;
#ifdef HAVE_OPENSSL
typedef struct _tls_fsm_send_cb tls_fsm_send_cb_t;
#endif

typedef enum {
    /* Pre-request. For TLS connections the initial state is
     * CONN_STATE_TLS_HANDSHAKE; once handshake completes, the connection
     * transitions to CONN_STATE_READING_HEADERS and the rest of the
     * pipeline is protocol-agnostic. */
    CONN_STATE_TLS_HANDSHAKE,
    CONN_STATE_READING_HEADERS,
    CONN_STATE_READING_BODY,
    CONN_STATE_PROCESSING,
    CONN_STATE_SENDING,
    CONN_STATE_KEEPALIVE_WAIT,
    CONN_STATE_CLOSING
} http_connection_state_t;

/* Connection structure
 * Note: http_connection_t is forward-declared in php_http_server.h
 * as 'typedef struct _http_connection_t http_connection_t;'
 *
 * Field order is deliberate: grouped by alignment (pointers, size_t,
 * socket, 32-bit, small) to minimise padding on both 64-bit POSIX and
 * Windows. Keep bool flags clustered at the end.
 */
struct _http_connection_t {
    /* Pointers (8 bytes on 64-bit) */
    http_protocol_strategy_t  *strategy;
    http1_parser_t            *parser;
    zend_fcall_t              *handler;
    char                      *read_buffer;
    zend_async_scope_t        *scope;
    zend_async_io_t           *io;         /* TrueAsync TCP IO handle — owns the accepted socket */
    http_connection_read_cb_t *read_cb;    /* Persistent read callback attached to io->event */

    /* Accepted socket fd. */
    php_socket_t               client_fd;

    /* Owning server. NULL when the connection runs unsupervised (tests).
     * http_connection.c calls http_server_on_request_sample /
     * http_server_on_connection_close directly through this pointer.
     * Timing fields live on http_request_t (sojourn is per-request, not
     * per-TCP-socket — keep-alive + HTTP/2 multiplex many requests per
     * connection). */
    http_server_object        *server;

    /* Cached pointers into the server's embedded counters slice + view.
     * Set at create time to either &server->counters/view (when supervised)
     * or &http_server_counters_dummy / &http_server_view_default (when not).
     * Always non-NULL after http_connection_create returns — hot-path
     * callers bump fields directly via the inline helpers in
     * php_http_server.h, no NULL check, no function call.
     * http_server_free re-points these at the dummies before freeing the
     * server struct so any post-free counter bump becomes a write to the
     * static garbage object instead of a UAF. */
    http_server_counters_t    *counters;
    const http_server_view_t  *view;

    /* Live config pointer, cached at bind time. Same NULL-safety
     * discipline as counters/view: re-pointed to NULL at server free,
     * callers null-check before reading non-snapshot fields (HashTables,
     * MIME whitelist) that don't fit into the lean view slice. */
    http_server_config_t      *config;

    /* Sink for log emits originating from this connection. Set at
     * create time to &server->log_state (or &http_log_state_default
     * when unsupervised). http_server_free re-points back to default
     * before freeing the server, so post-free emits drop silently
     * instead of UAFing. Same discipline as counters/view. */
    struct http_log_state     *log_state;

    /* Socket peer, captured once at accept (see http_connection_create).
     * Resolving it lazily at request completion — the old behaviour — asked
     * the kernel for the address of a socket the client may already have
     * reset, so getpeername() failed and the access log silently lost the
     * client IP for exactly the requests worth investigating. Snapshot it
     * while the socket is certainly alive; format it on demand.
     * peer_len == 0 means no IP peer (Unix-socket listener). */
    struct sockaddr_storage    peer;
    socklen_t                  peer_len;

    /* Pointer to the request currently being handled. NULL between
     * requests. Used by the handler coroutine to read/write timing
     * fields on the live request without reaching through
     * request_zv. For HTTP/2 this becomes a HashTable<stream_id>. */
    http_request_t            *current_request;

    /* Per-connection TLS session. NULL on plaintext listeners; non-NULL
     * means every byte on the wire goes through feed/drain_ciphertext.
     * The session holds an SSL* whose rbio/wbio is a BIO pair — OpenSSL
     * owns one half, we own the other and shuttle between the socket
     * and the user of the read/write buffers. */
#ifdef HAVE_OPENSSL
    tls_session_t                 *tls;

    /* BIO pair. Coroutine producers BIO_write into tls_plaintext_bio
     * after waiting on tls_space_event for room. Drain (scheduler)
     * pulls from tls_plaintext_bio_app via SSL_write into the cipher
     * BIO and ships ciphertext through tls_cipher_completion. */
    BIO                           *tls_plaintext_bio;
    BIO                           *tls_plaintext_bio_app;

    /* Broadcast wake fired by the drain after every BIO_nread consume.
     * Coroutines parked in tls_wait_space recheck the guarantee and
     * proceed or re-park. */
    zend_async_trigger_event_t    *tls_space_event;

    /* Persistent io-event callback shared by the read FSM (read
     * completion) and the cipher write (WRITE_EX free_cb). */
    tls_fsm_send_cb_t             *tls_fsm_send_cb;

    /* Bytes of cipher BIO that libuv currently owns via a fire-and-
     * forget WRITE_EX. Non-zero gates both fresh SSL_write into the
     * cipher BIO and a fresh submit — keeps the slot pointer we handed
     * to libuv stable until consume runs in the completion callback. */
    size_t                         tls_cipher_inflight;

    /* Optional zero-copy write completion observer (issue #13 §5a).
     * The static-handler TLS FSM uses this to pace its read→encrypt→
     * write→read loop: after each ciphertext write completes it needs
     * to know when wbio has drained so the next chunk can be encrypted
     * without SSL_ERROR_WANT_WRITE. tls_zc_write_free_cb invokes this
     * exactly once per completion (after tls_advance_state, so any
     * post-handshake bytes the FSM produced ride the same kick chain).
     * NULL = no observer. data field is opaque to the TLS layer.
     *
     * Lifetime: registered by the H1 sendfile FSM at kick-off,
     * cleared at finalize. Only one consumer at a time — destroy paths
     * already serialise the static FSM behind handler_refcount. */
    void                         (*tls_zc_write_done_cb)(void *data);
    void                          *tls_zc_write_done_cb_data;

    /* Bit-fields packed with the rest of the flag word at the end of
     * the struct to save padding. unsigned : 1 chosen over bool : 1 for
     * the broadest compiler portability; reads/writes use plain
     * bool/true/false via implicit conversion. */
    unsigned                       tls_draining : 1;
    unsigned                       tls_write_error : 1;
    unsigned                       tls_awaiting_handler : 1;
#endif

    /* size_t fields (8 bytes on 64-bit) */
    size_t                   read_buffer_size;
    size_t                   read_buffer_len;

    /* Bytes currently held by h2 static-file FSMs on this connection
     * (pending_chunk + queued chunks awaiting drain). Maintained by
     * h2_static_account_alloc / free in src/http2/http2_static_response.c.
     * MUST be 0 by the time the connection slot is returned to the arena
     * — destroy ASSERTs this. */
    size_t                   static_conn_bytes_in_flight;

    /* Batched plaintext output: amortises N consecutive writes to one
     * socket into a single in-flight uv_write + a growing pending
     * buffer. While `out_in_flight` is true, http_connection_send_batched
     * appends to `out_pending_buf` instead of issuing another uv_write —
     * libuv's `write_queue_size` is non-zero until the in-flight req's
     * completion callback fires (uv_write2 only takes the inline-writev
     * fast path when the queue was empty at submit time, so back-to-back
     * writes from multiple stream coroutines force every write past the
     * first into the slow EPOLLOUT-arming path). The completion callback
     * then drains the pending buffer in one more uv_write — at that
     * point write_queue_size has been decremented, so the next submit
     * also takes the fast path. Plaintext only: TLS path has its own
     * BIO-pair zero-copy submit (tls_cipher_inflight above). */
    char    *out_pending_buf;
    size_t   out_pending_len;
    size_t   out_pending_cap;

    /* Handed to the reactor, not yet complete. Counted with the tail: the peer
     * has taken neither. */
    size_t   out_in_flight_bytes;

    /* send_batched_writev passthrough: stash user free_cb + user_data
     * here while one writev is in flight (out_in_flight guarantees
     * single-writer serialisation, so it's safe to keep these on the
     * connection rather than emalloc'ing a context per submit). The
     * writev completion forwards them and then drains pending. */
    zend_async_io_write_free_cb_t out_writev_user_cb;
    void                         *out_writev_user_data;

    /* What is left of a large HTTP/1 write that goes out in slices, or NULL.
     * Freed through out_writev_user_cb. */
    struct http_out_slices_s     *out_slices;

    /* Outbound-drain hook (transport backpressure). A consumer that
     * suspended a producer over the high-water mark sets this; the batched
     * completion path calls it once out_pending falls back to/below the
     * low-water mark so the producer can resume. NULL = nobody waiting. */
    void                       (*on_outbound_drain)(http_connection_t *conn);

    /* Fired once no batched write is outstanding and the pending tail is
     * empty. The awaited senders park on it so their submit cannot overtake
     * bytes queued ahead of them. Created on the first wait, disposed in
     * http_connection_destroy; NULL while nobody has had to wait. */
    zend_async_event_t          *out_idle_event;

    /* Fired when the depth falls to the low-water mark. */
    zend_async_event_t          *out_drain_event;

    /* 4-byte fields */
    http_connection_state_t  state;
    http_protocol_type_t     protocol_type;
    uint32_t                 read_timeout_ms;       /* milliseconds; 0 = disabled */
    uint32_t                 write_timeout_ms;      /* milliseconds; 0 = disabled */
    uint32_t                 keepalive_timeout_ms;  /* milliseconds; 0 = disabled */
    /* Per-listener protocol acceptance mask (HTTP_PROTO_MASK_*). Carried
     * onto the connection at spawn time so detect_and_assign_protocol can
     * gate on the listener's policy without re-walking the listener list. */
    uint32_t                 protocol_mask;

    char                     http_version[8];

    /* Graceful drain state. Pull-model: no server-side connection list,
     * no walk. should_drain_now() reads these fields and decides
     * whether to append `Connection: close` / GOAWAY to the current
     * response. */
    uint64_t                 created_at_ns;          /* stamp on spawn — input for proactive age drain */
    uint64_t                 drain_not_before_ns;    /* effective drain time: proactive = age+jitter, reactive = now+spread_jitter */
    uint64_t                 drain_epoch_seen;       /* last server->drain_epoch_current this conn observed */

    /* Token bucket over WebSocket::publish() (issue #120). On the CONNECTION, not
     * on the WS session: H2 multiplexes many sessions onto one TCP, and a limit
     * per session would let one client multiply its allowance by the number of
     * streams it opens. Credit is carried in NANOSECONDS of allowance rather than
     * whole tokens — the coarse clock ticks every few ms, and integer tokens would
     * round away to nothing at any rate finer than that. Zeroed by the arena. */
    uint64_t                 ws_publish_credit_ns;
    uint64_t                 ws_publish_stamp_ns;

    /* Grace-timer slot (reserved for future implementation).
     * MVP deferral: with the default max_connection_age_grace_ns == 0
     * (infinite grace) no timer is armed anyway, so pathological-
     * client force-close relies on keepalive_timeout_ms / read_timeout_ms.
     * The config knob + server->connections_force_closed_total
     * counter are already wired so a later PR can fill this slot
     * without changing the public API. */
    void *grace_timer_reserved;

    /* Flags as 1-bit fields — all booleans pack into a single 32-bit
     * word together with write_timed_out below, eliminating ~16 bytes
     * of padding vs separate `bool` storage on x86_64. */
    unsigned                 protocol_detected : 1;
    unsigned                 keep_alive : 1;
    unsigned                 headers_complete : 1;
    unsigned                 body_complete : 1;
    unsigned                 request_ready : 1;     /* set by strategy->on_request_ready */
    unsigned                 out_in_flight : 1;     /* batched send: one uv_write outstanding, pending buffer accumulates */
    unsigned                 write_failed : 1;      /* output can no longer reach the peer */
    unsigned                 drain_pending : 1;     /* decision: this conn should drain */
    unsigned                 drain_submitted : 1;   /* HTTP/2: GOAWAY already queued on this session */
    unsigned                 destroy_pending : 1;   /* destroy deferred — a handler coroutine is mid-dispose */
    unsigned                 destroying : 1;        /* set inside http_connection_destroy past all defer gates;
                                                       prevents the sync-completion unwind from re-entering. */
    /* True between dispatch_request and handler_coroutine_dispose end. While
     * set, the multishot read callback only buffers bytes — it must NOT feed
     * the parser, because dispatching another request on the same conn while
     * one is in flight collides on conn-level state (current_request, parser
     * pause point, response slot). Cleared by handler dispose right before it
     * checks for pipelined bytes. Eliminates the per-request DEL+ADD epoll_ctl
     * cycle that the old "stop multishot before dispatch, re-arm in dispose"
     * pattern produced. */
    unsigned                 request_in_flight : 1;
    /* Plaintext HTTP/1: the client had sent the current request, or a part of it, before it got the
     * answer to the one before. */
    unsigned                 request_pipelined : 1;
    /* Set by http_connection_retire when the server stops: the connection
     * finishes what it is doing and starts no further request. Per connection
     * rather than read off the server, which runs again after a restart while
     * this connection still carries the previous run's scope. */
    unsigned                 retired : 1;
    /* The socket read is stopped because read_buffer has no room for the
     * pipelined bytes behind a request in flight; the kernel buffer and the
     * TCP window hold the peer back until http_connection_read_resume starts
     * reading again. Plaintext HTTP/1 only: TLS reads one chunk at a
     * time and HTTP/2 and WebSocket consume all they are fed. */
    unsigned                 read_paused : 1;
    /* Latched on the first parse-error tick so subsequent multishot
     * deliveries (the kernel's already-buffered tail of the same
     * connection) don't re-enter cancel/emit and double-count
     * parse_errors_*_total. Cleared on connection reset only — once
     * a parse error is handled the connection is on its way down. */
    unsigned                 parse_error_handled : 1;
    /* Set once the connection is on its way down but the peer may still be
     * uploading. A socket closed with unread bytes in its receive buffer is
     * reset rather than finished, and the reset discards the refusal this side
     * has just written, so the close waits: the read stays armed, what arrives
     * is thrown away, and the destroy defers until the peer stops sending or
     * linger_until_ms passes. */
    unsigned                 linger_close : 1;
    /* Set while http_parser_execute runs on conn->parser. A dispatch
     * callback fires from deep inside llhttp_execute; if it tears the
     * connection down synchronously (handler coroutine spawn failure)
     * http_connection_destroy would free the parser llhttp is still
     * iterating. The destroy defers on this flag instead — see the
     * gate in http_connection_destroy and the drain in http1_feed. */
    unsigned                 in_parser_feed : 1;
    /* HTTP/1: the last response is done and no byte of the next request has
     * been seen. The first one ends the keep-alive wait and starts the read
     * timeout, once per request: the bytes after it buy no more time. */
    unsigned                 awaiting_request : 1;
    /* HTTP/1: the request is answered, but its streamed body is still arriving.
     * The rest is parsed and dropped to find the next request, and no response
     * may be written for what goes wrong in it. */
    unsigned                 request_draining : 1;
    /* Set around the submit of a slice: a refused one calls the completion
     * from inside the submit. */
    unsigned                 out_slice_submitting : 1;

    /* Intrusive doubly-linked node. Dual role:
     *   - while the slot is ALIVE, (next_conn, prev_conn) link into
     *     the conn_arena's alive-list — used by the periodic
     *     deadline_tick walk and any future broadcast / admission
     *     sweep / graceful-shutdown traversal.
     *   - while the slot is FREE in the conn_arena freelist, only
     *     `next_conn` is meaningful (single-linked). prev_conn is
     *     undefined.
     * The arena owns the slab memory; lifetime tied to the
     * refcounted http_server_object C-state. */
    http_connection_t       *next_conn;
    http_connection_t       *prev_conn;

    /* Logical I/O deadline in reactor-cached "now" milliseconds. Zero
     * = no active deadline. Updated by pure stores on state transitions;
     * the per-worker periodic deadline_tick callback walks the alive
     * list and force-closes conns where ZEND_ASYNC_NOW() >= deadline_ms.
     * Source of truth is the reactor's loop->time (uv_now under libuv)
     * — a single load, no syscall, no vDSO. Tick granularity is
     * min(read,write,keepalive)/2 with a 250 ms floor.
     *
     * On HTTP/1 it is the read timeout while a request is received and the
     * keep-alive timeout between requests. It is off while a request is
     * handled and while its response leaves: write_timeout bounds a peer that
     * stops reading, and a slow handler is not the peer's fault. */
    uint64_t                 deadline_ms;

    /* The timeout that starts once the response still leaving is out, or 0.
     * See http1_deadline_start. */
    uint32_t                 deferred_deadline_ms;

    /* Absolute cap on the lingering close, in the same clock as deadline_ms.
     * deadline_ms is pushed forward by every chunk the drain throws away, so a
     * peer that keeps sending keeps the connection alive; this bound ends it. */
    uint64_t                 linger_until_ms;

    /* Number of handler coroutines currently holding a reference to
     * this connection (H2 multiplex: N concurrent handler coroutines
     * per TCP). Incremented at dispatch, decremented at dispose end.
     * While > 0, http_connection_destroy defers by setting
     * destroy_pending; the last handler's dispose finalises the free.
     * Prevents the classic async UAF where a read-callback-initiated
     * destroy races against a suspended handler's commit_stream_response
     * drain loop — observable as a SEGV on stale session pointers under
     * concurrent peer-FIN during dispose. */
    uint32_t                 handler_refcount;

    /* Per-connection write deadline timer, replacing the per-await
     * timer that async_io_req_await used to allocate per write.
     * Lazy-created on first send_raw entry, REARMed on subsequent
     * entries, stopped on every successful exit. Fires → flips
     * write_timed_out and closes io so the suspended writer's req
     * surfaces an exception. Persistent across keep-alive requests. */
    zend_async_event_t            *write_timer;       /* zend_async_timer_event_t* */
    zend_async_event_callback_t   *write_timer_cb;
    unsigned                       write_timed_out : 1;

    /* Pending deferred-teardown microtask, or NULL. Set by
     * http_connection_destroy_if_idle_deferred when a teardown is
     * requested from a context that may be nested inside an nghttp2
     * callback / emit chain — where a synchronous http_connection_destroy
     * would free the session nghttp2 is still walking. The microtask
     * runs the destroy at the top of the next loop iteration, after the
     * call stack has fully unwound. Cancelled by http_connection_destroy
     * itself if another path tears the connection down first. */
    zend_async_microtask_t        *destroy_microtask;
};

/* Per-request state for the HTTP/1 handler coroutine. Lives on the
 * coroutine (extended_data), not on the connection — so a pipelined
 * request N+1 dispatched while N's dispose is still draining cannot
 * clobber N's request/response zvals. Mirrors the H2 design where the
 * equivalent state lives on http2_stream_t.
 *
 * Allocated in http_connection_dispatch_request, freed in
 * http_handler_coroutine_dispose. The conn back-pointer is borrowed
 * (the connection outlives every in-flight handler thanks to
 * conn->handler_refcount). */
typedef struct {
    http_connection_t *conn;
    http_request_t    *request;            /* parsed request, owned by parser pool */
    zval               request_zv;
    zval               response_zv;
    bool               h1_stream_headers_sent;  /* status+headers already on wire (chunked) */
    bool               handler_bailout;          /* zend_bailout caught in handler entry —
                                                  * dispose must skip PHP API on zvals and
                                                  * emit a synthetic 500 response. */
    bool               stream_dead;              /* a streamed write failed or the peer went
                                                  * away: TCP reports that only on a write,
                                                  * so the discovery is recorded here for
                                                  * isWritable() to answer afterwards. */
    bool               close_delimited;           /* the response body is bounded by the
                                                  * connection close and by nothing else
                                                  * (H1_FRAMING_CLOSE), so no message may
                                                  * follow it on this connection. */
    bool               file_body_failed;          /* a file body ended in an error or short
                                                  * of its Content-Length: the peer still
                                                  * counts down bytes that will not come,
                                                  * so no message may follow it either. */
    bool               response_finishing;       /* the handler has finished its streamed
                                                  * response and its last bytes are being
                                                  * written: a client that leaves from here on
                                                  * has its answer and cancels nothing (#454). */
    bool               skip_php_handler;         /* static handler (issue #13) populated the
                                                  * response in C; coroutine entry must NOT
                                                  * call the user PHP handler. Dispose still
                                                  * runs and flushes via the normal path. */
} http1_request_ctx_t;

/* Bailout firewall: log helper called from every handler-entry zend_catch
 * (H1, H2, H3). Reads PG(last_error_*) for the cause (set by zend_error_cb
 * just before zend_bailout), emits an E_WARNING so SAPI routes it through
 * the normal error_log/display_errors pipeline, or prints the line to
 * stderr when both are off, and dumps a C backtrace to stderr. Safe to call from a zend_catch block —
 * touches only pemalloc-backed PG state and libc.
 *
 * proto: short tag for the protocol the bailout fired in ("h1"/"h2"/"h3").
 * coroutine, method, uri: identification of the request that died — any
 * may be NULL/"" if unavailable. */
void http_handler_log_bailout(const char *proto, const void *coroutine,
                              const char *method, const char *uri);

/* Connection lifecycle */
/* Allocate a conn slot from server's arena (or fall back to ecalloc
 * when server is NULL — used by tests that exercise the conn lifecycle
 * without an owning server). The arena's alive list ownership of the
 * slot starts here. */
struct http_server_object;
http_connection_t *http_connection_create(php_socket_t socket_fd,
                                          struct http_server_object *server);
void http_connection_destroy(http_connection_t *conn);

/* Opens a lingering close: the connection keeps reading and throws away what
 * arrives, and destroy waits until the peer falls silent or the drain hits its
 * cap. For a caller that has written something the peer has not read while it
 * is still sending — without the wait the close resets the socket and takes
 * that with it. Ignored on a connection whose write side is gone and on one
 * already draining; http_connection_linger_end cuts the wait short. */
void http_connection_linger_begin(http_connection_t *conn);

/* True while a lingering close holds the connection open: destroy called now
 * defers, and the read has to stay armed for the drain to end. */
bool http_connection_linger_pending(const http_connection_t *conn);

/* For a read path that has just thrown a chunk away under a lingering close:
 * the chunk buys the drain another idle window, never past its cap. */
void http_connection_linger_note_inbound(http_connection_t *conn);

/* Ends a lingering close, so the next destroy closes instead of waiting out the
 * drain. For a caller tearing the connection down whatever the peer is doing —
 * the drain is finished by the deadline tick, and a caller that outlives the
 * tick has to finish it itself. */
void http_connection_linger_end(http_connection_t *conn);

/* Takes the connection out of service for a server that has stopped.
 * No request starts on it afterwards: a request already parsed is refused and
 * the connection closed, and HTTP/2 sends GOAWAY and refuses new streams.
 * A connection with nothing in flight closes now; one running a handler
 * finishes that response with Connection: close and closes after it. Safe to
 * call again: the second call closes a connection the first left busy if it
 * has gone idle since. */
void http_connection_retire(http_connection_t *conn);

/* Bare peer IP (REMOTE_ADDR form: no port, no brackets) as a fresh zend_string
 * the caller owns, or NULL when there is no IP peer (Unix-socket listener).
 * The port is separate on purpose — see http_sockaddr_ip. */
zend_string *http_connection_remote_address(const http_connection_t *conn);
uint16_t     http_connection_remote_port(const http_connection_t *conn);

/* True when the connection's bytes go through a TLS session. A plaintext
 * listener, a build without OpenSSL and a NULL conn read false. Inline so
 * that a unit test linking the parsers alone needs no connection TU. */
static zend_always_inline bool http_connection_is_tls(const http_connection_t *conn)
{
#ifdef HAVE_OPENSSL
    return conn != NULL && conn->tls != NULL;
#else
    (void)conn;
    return false;
#endif
}

/* Teardown a connection that just went idle (handler_refcount == 0 and
 * destroy_pending), but defer the actual http_connection_destroy to a
 * microtask running at the top of the next loop iteration. Use this
 * instead of a direct destroy from any context that may be nested
 * inside an nghttp2 callback or the h2 emit chain — calling
 * http_connection_destroy there frees the nghttp2 session while
 * nghttp2_session_send is still on the stack (use-after-free). No-op if
 * the connection is not idle or a teardown microtask is already queued. */
void http_connection_destroy_if_idle_deferred(http_connection_t *conn);

/* Take the reactor's verdict on a write that has just completed, and release
 * the outbound tail if it failed. Every write completion calls this: a write
 * submitted without an awaiter gets no status of its own, so the failure is
 * reported on the handle instead. */
void http_connection_absorb_write_verdict(http_connection_t *conn, const zend_async_io_t *io);

/* Connection processing */
bool http_connection_send(http_connection_t *conn, const char *data, size_t len);
bool http_connection_send_error(http_connection_t *conn, int status_code, const char *message);

/* Fire-and-forget plaintext send. Transfers ownership of @p body to
 * the reactor; returns true if the submit succeeded (and the body will
 * be released when the kernel-level write completes), false if submit
 * failed (and the body has already been released by the failure path).
 * Plaintext only — TLS sessions must continue to use http_connection_send.
 */
bool http_connection_send_str_owned(http_connection_t *conn, zend_string *body);

/* Batched fire-and-forget. Caller passes an emalloc'd buffer; the
 * connection accumulates concurrent sends into one in-flight uv_write
 * and drains the rest from the completion callback (one outstanding
 * uv_write at a time, every chained submit takes libuv's inline-write
 * fast path). On submit failure the buffer is freed by the reactor,
 * so the caller must not touch `buf` after this returns. Plaintext
 * only — TLS uses the BIO-pair zero-copy path. */
bool http_connection_send_batched(http_connection_t *conn,
                                  void *buf, size_t len);

/* zend_string-owned variant of send_batched. Zero-copy when no write is in
 * flight (reactor releases @p body on completion). When a write is already
 * in flight, the bytes are COPIED into out_pending_buf, the zstr is released
 * immediately, and the coalesced pending tail is drained in a single uv_write
 * by the completion chain — the pipeline win. */
bool http_connection_send_zstr_batched(http_connection_t *conn, zend_string *body);

/* Vectored variant of send_batched. iov[] is an array of (base, len)
 * descriptors pointing into caller-owned memory; free_cb is invoked once
 * with user_data + io on completion (or after the bytes are accepted into
 * pending coalescing when a write is already in flight). When in flight
 * the iov data is COPIED into out_pending_buf (same coalescing semantics
 * as send_batched) and free_cb fires immediately. Plaintext only. */
bool http_connection_send_batched_writev(http_connection_t *conn,
                                         const zend_async_buf_t *iov,
                                         const unsigned niov,
                                         zend_async_io_write_free_cb_t free_cb,
                                         void *user_data);

/* Vectored fire-and-forget variant: each slot of @p bufs is an OWNED
 * zend_string reference, consumed by the reactor's writev completion.
 * Plaintext only — same TLS caveat as send_str_owned. */
bool http_connection_send_strv_owned(http_connection_t *conn,
                                     zend_string * const *bufs, unsigned nbufs);

/* Vectored variant the caller waits for. Each slot is an OWNED reference and is
 * consumed in every outcome, a cancellation while parked included — the reactor
 * keeps them until libuv is done, so a queued write never points at freed bytes.
 * Plaintext only — same TLS caveat as send_str_owned. Requires nbufs > 0. */
bool http_connection_send_strv_awaited(http_connection_t *conn,
                                       zend_string * const *bufs, unsigned nbufs);

/* Outbound backpressure (transport-level, plaintext batched path).
 * pending_bytes = coalesced tail waiting behind the single in-flight
 * batched write — the part that grows under a slow consumer. The
 * high-water predicate is gated on stream_write_buffer_bytes, which is
 * 262144 by default (src/http_server_config.c) and disables the predicate
 * when set to 0. A blocking producer suspends while over_highwater; a
 * non-blocking one (WebSocket::trySend) reports BUSY. */
size_t http_connection_outbound_pending_bytes(const http_connection_t *conn);
bool   http_connection_outbound_over_highwater(const http_connection_t *conn);

/* Park until the depth falls to the low-water mark. @p timeout_ms 0 takes the
 * connection's write deadline. False means stop: a cancellation (exception in
 * EG), the deadline, or a connection that can no longer write. */
bool http_connection_outbound_wait_drain(http_connection_t *conn, uint32_t timeout_ms);

/* The depth a refusal reads: the coalesce tail plus the write in flight. */
size_t http_connection_outbound_depth_bytes(const http_connection_t *conn);


/* Arm the write deadline for bytes queued rather than awaited: without it a
 * write to a peer that stopped reading never completes, and the destroy that
 * defers on out_in_flight never runs. Every batched submit arms it, so the
 * deadline measures a write that stopped making progress rather than the
 * lifetime of a whole response; a caller outside this file needs it only for a
 * queued write of its own. No-op when setWriteTimeout is 0. */
void http_connection_arm_write_deadline(http_connection_t *conn);

/* The queued write has completed and nothing follows it. */
void http_connection_stop_write_deadline(http_connection_t *conn);

/* Build and emit the RFC-compliant 4xx response for a parser failure.
 * Reads parser->parse_error, maps to status + reason, writes through
 * http_connection_send (plaintext or TLS), bumps the parse-error
 * telemetry counter, and forces keep_alive=false so the dispose path
 * tears down after the write. Best-effort — returns false if the
 * socket is already dead. */
bool http_connection_emit_parse_error(http_connection_t *conn, http1_parser_t *parser);

/* Submit a ZEND_ASYNC_IO_READ; either process the sync completion
 * inline or register the persistent read callback on io->event. The
 * handler coroutine is spawned from on_request_ready and re-arms
 * reads itself for keep-alive. */
bool http_connection_read(http_connection_t *conn);

/* Starts the socket read again after a pause once read_buffer has room: at
 * most half full while a request is in flight, any room otherwise. A no-op
 * when the read is not paused. Arms the read and does nothing else; false
 * when it could not, and the caller decides what that means for the
 * connection. */
bool http_connection_read_resume(http_connection_t *conn);

/* Mint a per-request scope as a child of server_scope. The request
 * handler coroutine and everything it spawns run under this scope; it
 * carries request_scope pointing at itself so Async\request_context()
 * resolves to a per-request context. Plain scope — auto-disposes once
 * its last coroutine finishes. Returns NULL on allocation failure. */
zend_async_scope_t *http_request_scope_new(zend_async_scope_t *server_scope);

/* Mint a per-request scope (http_request_scope_new) plus its handler
 * coroutine, wiring entry/extended_data/dispose. Returns the coroutine
 * (not yet enqueued) on success; on failure disposes the scope and
 * returns NULL, leaving protocol-specific zval/conn cleanup to the
 * caller. Shared by the H1/H2/H3 dispatch paths — static inline as it
 * sits on the per-request hot path.
 *
 * own_scope (HttpServerConfig::setRequestScope): true mints a per-request
 * child scope (isolated request_context()); false reuses server_scope —
 * two fewer allocations, but request_context() is then null. */
static zend_always_inline zend_coroutine_t *http_request_handler_coroutine_new(
        zend_async_scope_t *server_scope,
        zend_coroutine_entry_t entry, void *extended_data,
        zend_async_coroutine_dispose dispose,
        const bool own_scope)
{
    /* A scope around start() that lets its coroutines go on closes this one when it is cancelled
     * between two requests. The server goes on, and neither spawn() nor the drain of stop() works in
     * a closed scope. */
    if (UNEXPECTED(ZEND_ASYNC_SCOPE_IS_CLOSED(server_scope))) {
        ZEND_ASYNC_SCOPE_CLR_CLOSED(server_scope);
    }

    zend_async_scope_t *req_scope = own_scope ? http_request_scope_new(server_scope) : server_scope;
    if (req_scope == NULL) {
        return NULL;
    }

    zend_coroutine_t *coroutine = ZEND_ASYNC_NEW_COROUTINE(req_scope);
    if (coroutine == NULL) {
        if (own_scope) {
            req_scope->try_to_dispose(req_scope);
        }

        return NULL;
    }

    coroutine->internal_entry   = entry;
    coroutine->extended_data    = extended_data;
    coroutine->extended_dispose = dispose;
    return coroutine;
}

/* Helper to spawn connection coroutine.
 * server may be NULL — the connection will run without backpressure
 * reporting (useful for tests).
 * tls_ctx is passed only when this connection was accepted on a TLS
 * listener. When non-NULL and OpenSSL is compiled in, the connection
 * starts in CONN_STATE_TLS_HANDSHAKE and an event-driven FSM in the
 * read callback drives the handshake then the decrypt/feed/dispatch
 * loop. NULL means plaintext.
 * Returns true on success; on failure the fd is already closed and the
 * server is never notified. */
bool http_connection_spawn(php_socket_t client_fd, zend_async_scope_t *server_scope,
                           zend_fcall_t *handler,
                           uint32_t read_timeout_ms, uint32_t write_timeout_ms, uint32_t keepalive_timeout_ms,
                           http_server_object *server,
                           tls_context_t *tls_ctx,
                           uint32_t protocol_mask);

#endif /* HTTP_CONNECTION_H */
