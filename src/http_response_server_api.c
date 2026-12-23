/*
  +----------------------------------------------------------------------+
  | Copyright (c) TrueAsync                                              |
  +----------------------------------------------------------------------+
  | Licensed under the Apache License, Version 2.0                       |
  +----------------------------------------------------------------------+
*/

/* Server-side C-API for http_response_object — read accessors plus
 * setters used by protocol/static/compression code to populate a
 * response without going through the PHP setStatus/setHeader/setBody
 * guards. No closed/streaming gate here: the caller is the server. */

#ifdef HAVE_CONFIG_H
# include <config.h>
#endif

#include "php.h"
#include "zend_smart_str.h"
#include "php_http_server.h"
#include "http1/http_parser.h"   /* http_request_t — for should_keep_alive */
#include "http_response_internal.h"

#ifndef PHP_WIN32
# include <strings.h>            /* strncasecmp */
#endif

/* ============================================================
 * Read accessors
 * ============================================================ */

void http_response_set_socket(zend_object *obj, php_socket_t fd)
{
    http_response_from_obj(obj)->socket_fd = fd;
}

void http_response_set_head(zend_object *obj, bool is_head)
{
    http_response_from_obj(obj)->is_head = is_head;
}

void http_response_set_protocol_version(zend_object *obj, const char *version)
{
    http_response_object *response = http_response_from_obj(obj);

    if (response->protocol_version) {
        zend_string_release(response->protocol_version);
    }

    response->protocol_version = zend_string_init(version, strlen(version), 0);
}

bool http_response_is_closed(zend_object *obj)
{
    return http_response_from_obj(obj)->closed;
}

bool http_response_is_committed(zend_object *obj)
{
    return http_response_from_obj(obj)->committed;
}

bool http_response_is_aborted(zend_object *obj)
{
    return http_response_from_obj(obj)->wire_failed;
}

bool http_response_finish_stream(zend_object *obj, const bool failed,
                                 const int64_t error_code)
{
    http_response_object *response = http_response_from_obj(obj);

    if (response->closed) {
        return true;
    }

    if (!response->streaming || response->stream_ops == NULL) {
        return false;
    }

    /* A body of a length other than the one its headers named is a failure
     * however the handler arrived here: ending cleanly over it would tell the
     * peer it has the whole body, which is the sentence this audit exists to
     * stop. It outranks the cancellation carve-out too — what a graceful
     * shutdown interrupts is a promise of a byte count, not a feed that is
     * allowed to end wherever it reached. */
    const bool length_kept = response->declared_length < 0
        || response->written_length == (uint64_t)response->declared_length;

    /* A false answer from abort means the transport has not put a byte of this
     * response on the wire — sseStart() with no event is the usual way there.
     * There is no half body to disown then, and the empty response every
     * transport commits lazily says more to the peer than a stream that merely
     * stops, so the clean finish below is taken instead. */
    if ((failed || !length_kept) && response->stream_ops->abort != NULL
        && response->stream_ops->abort(response->stream_ctx, error_code)) {
        response->wire_failed = true;
    } else {
        /* Nothing has left, so a declaration that will not be kept can still
         * be corrected instead of carried: the empty response committed below
         * then describes itself, rather than leaving the peer counting down to
         * bytes that are not coming. */
        if (!length_kept) {
            http_response_set_content_length(obj, response->written_length);
            response->declared_length = (int64_t)response->written_length;
        }

        response->stream_ops->mark_ended(response->stream_ctx);
    }

    /* Which call finished the response, and that it is finished. `failed`
     * distinguishes abort() from end() whatever the transport above could do
     * about the body, and the refusals a later call gets quote this rather
     * than what the peer saw. */
    response->aborted = failed;
    response->closed  = true;
    return true;
}

int64_t http_response_get_declared_length(zend_object *obj)
{
    return http_response_from_obj(obj)->declared_length;
}

bool http_response_has_declared_length(zend_object *obj)
{
    return http_response_from_obj(obj)->declared_length >= 0;
}

bool http_response_keeps_declared_length(zend_object *obj)
{
    if (!http_response_has_declared_length(obj)) {
        return false;
    }

    /* nghttp2 puts END_STREAM on the DATA frame that completes a stated count,
     * and the trailers would then reach a closed stream. */
    const HashTable *const trailers = http_response_get_trailers(obj);

    return trailers == NULL || zend_hash_num_elements(trailers) == 0;
}

/* True once HttpResponse::write() has been called. Dispose paths use
 * this to skip the buffered-mode commit (headers are already on the
 * wire, the data provider drives the body via chunk_queue). */
bool http_response_is_streaming(zend_object *obj)
{
    return http_response_from_obj(obj)->streaming;
}

void http_response_set_committed(zend_object *obj)
{
    http_response_from_obj(obj)->committed = true;
}

int http_response_get_status(zend_object *obj)
{
    return http_response_from_obj(obj)->status_code;
}

HashTable *http_response_get_headers(zend_object *obj)
{
    return http_response_from_obj(obj)->headers;
}

HashTable *http_response_get_trailers(zend_object *obj)
{
    /* Returns NULL when no trailer was ever set — callers check
     * `zend_hash_num_elements(ht) > 0` after also null-guarding. */
    return http_response_from_obj(obj)->trailers;
}

/* Whether the buffered body is bytes the peer may receive. Two messages hold
 * one and send none: a status that ends at the header block (RFC 9112 §6.3
 * rule 1 — 1xx, 204, 304), and a response to HEAD, where the buffer holds what
 * a GET would have returned and only its length is allowed out
 * (RFC 9110 §9.3.2). The HTTP/1 formatters answer the same question from the
 * same two inputs; every other transport asks it here. */
static bool response_body_reaches_peer(const http_response_object *response)
{
    return !response->is_head
        && response_status_carries_body(response->status_code);
}

void http_response_add_sent_bytes(zend_object *obj, const uint64_t bytes)
{
    http_response_object *response = http_response_from_obj(obj);

    if (response->transport_body_size < 0) {
        response->transport_body_size = 0;
    }

    response->transport_body_size += (int64_t)bytes;
}

uint64_t http_response_get_sent_body_size(zend_object *obj)
{
    const http_response_object *response = http_response_from_obj(obj);

    if (response->transport_body_size >= 0) {
        return (uint64_t)response->transport_body_size;
    }

    if (response->streaming) {
        return response->written_length;
    }

    return response_body_reaches_peer(response)
        ? (uint64_t)http_response_get_body_len(obj) : 0;
}

const char *http_response_get_body(zend_object *obj, size_t *len_out)
{
    http_response_object *response = http_response_from_obj(obj);

    if (!response_body_reaches_peer(response)) {
        if (len_out != NULL) { *len_out = 0; }
        return NULL;
    }

    if (response->body_view != NULL) {
        if (len_out != NULL) { *len_out = ZSTR_LEN(response->body_view); }
        return ZSTR_VAL(response->body_view);
    }

    smart_str_0(&response->body);

    if (response->body.s == NULL) {
        if (len_out != NULL) { *len_out = 0; }
        return NULL;
    }

    if (len_out != NULL) { *len_out = ZSTR_LEN(response->body.s); }
    return ZSTR_VAL(response->body.s);
}

zend_string *http_response_get_body_str(zend_object *obj)
{
    http_response_object *response = http_response_from_obj(obj);

    if (!response_body_reaches_peer(response)) {
        return NULL;
    }

    if (response->body_view != NULL) {
        return response->body_view;
    }

    smart_str_0(&response->body);
    return response->body.s;  /* may be NULL */
}

/* Install streaming ops + ctx on the response. Protocol strategies
 * call this once at dispatch; reading after write() activates
 * streaming mode. Passing ops=NULL clears (not currently used). */
void http_response_install_stream_ops(zend_object *obj,
                                      const http_response_stream_ops_t *ops,
                                      void *ctx)
{
    http_response_object *response = http_response_from_obj(obj);
    response->stream_ops = ops;
    response->stream_ctx = ctx;
}

bool http_response_handler_wants_close(zend_object *obj)
{
    return http_response_from_obj(obj)->handler_wants_close;
}

/* Force `Connection: close` into the response headers, overwriting any
 * value the handler set. Used by the graceful-drain path in
 * http_connection.c to signal "no more keep-alive on this TCP" — RFC
 * 9112 §9.6 explicitly permits servers to override the Connection
 * header, so this is safe regardless of what the handler wrote. */
void http_response_force_connection_close(zend_object *obj)
{
    http_response_object *response = http_response_from_obj(obj);

    zend_string *key = zend_string_init("connection", sizeof("connection") - 1, 0);

    zval value_zv, arr;
    ZVAL_STRINGL(&value_zv, "close", 5);
    array_init(&arr);
    add_next_index_zval(&arr, &value_zv);
    zend_hash_update(response->headers, key, &arr);

    zend_string_release(key);
}

/* Set the Alt-Svc header on the response if the handler has not
 * already set one. Server-driven advertisement of an HTTP/3 endpoint
 * — see RFC 7838 §3. The handler remains free to override (some apps
 * want per-request control over which alternative they advertise) —
 * that's why this is "if unset", not "force". */
void http_response_set_alt_svc_if_unset(zend_object *obj,
                                        const char *value, size_t valuelen)
{
    http_response_object *response = http_response_from_obj(obj);

    if (response->headers == NULL || value == NULL || valuelen == 0) {
        return;
    }

    zend_string *key =
        zend_string_init("alt-svc", sizeof("alt-svc") - 1, 0);

    if (zend_hash_exists(response->headers, key)) {
        zend_string_release(key);
        return;
    }

    zval value_zv, arr;
    ZVAL_STRINGL(&value_zv, value, valuelen);
    array_init(&arr);
    add_next_index_zval(&arr, &value_zv);
    zend_hash_update(response->headers, key, &arr);
    zend_string_release(key);
}

/* ============================================================
 * Static-handler internal API (issue #13).
 *
 * The dispatch path resolves the file in C without entering the PHP
 * VM, then populates status, headers, and body via these direct
 * field setters before the coroutine entry's skip_php_handler
 * short-circuit fires.
 * ============================================================ */

void http_response_static_set_status(zend_object *obj, int status_code)
{
    http_response_from_obj(obj)->status_code = status_code;
}

void http_response_static_set_header(zend_object *obj,
                                     const char *name, size_t name_len,
                                     const char *value, size_t value_len)
{
    http_response_object *r = http_response_from_obj(obj);
    /* Header names are stored lowercased — reader paths assume it. */
    zend_string *lower_name = zend_string_alloc(name_len, 0);
    for (size_t i = 0; i < name_len; i++) {
        char c = name[i];

        if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
        ZSTR_VAL(lower_name)[i] = c;
    }

    ZSTR_VAL(lower_name)[name_len] = '\0';

    zval header_value;
    ZVAL_STR(&header_value, zend_string_init(value, value_len, 0));
    zend_hash_update(r->headers, lower_name, &header_value);
    zend_string_release(lower_name);
}

/* Replace the buffered body with a copy of [data, data+len). Drops any
 * prior body_view; empty input leaves an empty body. */
static void response_set_body_bytes(http_response_object *r,
                                    const char *data, const size_t len)
{
    response_clear_body_view(r);
    smart_str_free(&r->body);

    if (data != NULL && len > 0) {
        smart_str_appendl(&r->body, data, len);
    }

    smart_str_0(&r->body);
}

void http_response_static_set_body_str(zend_object *obj, zend_string *body)
{
    http_response_object *r = http_response_from_obj(obj);

    if (body != NULL) {
        response_set_body_bytes(r, ZSTR_VAL(body), ZSTR_LEN(body));
    } else {
        response_set_body_bytes(r, NULL, 0);
    }
}

/* Zero-copy variant: keep a refcount on the caller's zend_string and
 * let the send-path emit it as a separate iov entry. The caller may
 * release its own ref immediately after — we hold our own bump. Body
 * must be non-empty (zero-length bodies use the smart_str path). */
void http_response_static_set_body_view(zend_object *obj, zend_string *body)
{
    http_response_object *r = http_response_from_obj(obj);
    response_clear_body_view(r);
    smart_str_free(&r->body);

    if (body != NULL && ZSTR_LEN(body) > 0) {
        zend_string_addref(body);
        r->body_view = body;
    }
}

/* C-string variant — skips the zend_string init/release dance the
 * static handler used to do for short literal bodies (404 "Not
 * Found", 500 "Internal Server Error", etc.). Behaviourally
 * identical to set_body_str: replaces any prior body. */
void http_response_static_set_body_cstr(zend_object *obj,
                                        const char *body, size_t body_len)
{
    http_response_object *r = http_response_from_obj(obj);
    response_set_body_bytes(r, body, body_len);
}

/* Internal "set canned error" — used when the dispatch layer rejects
 * a request before the handler runs (e.g. Content-Encoding decode
 * failure). Bypasses the PHP-facing setHeader/setStatusCode guards
 * because nothing has been committed yet. The dispose path emits it
 * exactly like a handler-built response.
 *
 * zend_hash_str_update avoids the per-call key zend_string allocation
 * a normal setHeader would perform; only the value is reified. */
void http_response_set_error(zend_object *obj, int status, const char *message)
{
    http_response_object *r = http_response_from_obj(obj);
    r->status_code = status;
    zval ct_z;
    ZVAL_STR(&ct_z, zend_string_init("text/plain; charset=utf-8", 25, 0));
    zend_hash_str_update(r->headers, "content-type", 12, &ct_z);
    response_clear_body_view(r);
    smart_str_free(&r->body);
    smart_str_appends(&r->body, message);
    smart_str_0(&r->body);
}

void http_response_set_reason_phrase(zend_object *obj, const char *phrase, const size_t len)
{
    http_response_object *response = http_response_from_obj(obj);
    zend_string *clean = zend_string_init(phrase, len, 0);

    for (size_t i = 0; i < len; i++) {
        const unsigned char c = (unsigned char)ZSTR_VAL(clean)[i];

        /* CTL, minus the horizontal tab the grammar keeps. DEL goes with them;
         * obs-text (0x80..0xFF) stays, which is what lets a UTF-8 message
         * through unmangled. */
        if ((c < 0x20 && c != '\t') || c == 0x7F) {
            ZSTR_VAL(clean)[i] = ' ';
        }
    }

    if (response->reason_phrase) {
        zend_string_release(response->reason_phrase);
    }

    response->reason_phrase = clean;
}

void http_response_reset_to_error(zend_object *obj, int status_code, const char *message)
{
    http_response_object *response = http_response_from_obj(obj);

    response->status_code = status_code;

    const size_t msg_len = strlen(message);
    response_set_body_bytes(response, message, msg_len);

    /* Clear custom headers */
    if (response->headers) {
        zend_hash_clean(response->headers);
    }

    http_response_set_reason_phrase(obj, message, msg_len);

    response->committed = true;
}

/* Past the user's error handler and any EH_THROW window: this runs after the
 * handler or inside the coroutine's finalize, where an exception they throw (a
 * framework turns every warning into an ErrorException) would replace the
 * message, or be left pending and stop the worker from spawning the next
 * request. */
void http_handler_log_warning(zend_string *message)
{
    zval user_handler;
    ZVAL_COPY_VALUE(&user_handler, &EG(user_error_handler));
    ZVAL_UNDEF(&EG(user_error_handler));

    zend_error_handling saved_handling;
    zend_replace_error_handling(EH_NORMAL, NULL, &saved_handling);

    zend_error_zstr(E_WARNING, message);

    zend_restore_error_handling(&saved_handling);
    ZVAL_COPY_VALUE(&EG(user_error_handler), &user_handler);
}

static void log_uncaught(const char *where, const char *kind, zend_object *exc)
{
    if (instanceof_function(exc->ce, http_exception_ce)
        || instanceof_function(exc->ce, ZEND_ASYNC_GET_CE(ZEND_ASYNC_EXCEPTION_CANCELLATION))) {
        return;
    }

    zval rv;
    const zval *const msg_zv = zend_read_property_ex(exc->ce, exc,
                                                     ZSTR_KNOWN(ZEND_STR_MESSAGE), 1, &rv);
    const zval *const file_zv = zend_read_property_ex(exc->ce, exc,
                                                      ZSTR_KNOWN(ZEND_STR_FILE), 1, &rv);
    const zval *const line_zv = zend_read_property_ex(exc->ce, exc,
                                                      ZSTR_KNOWN(ZEND_STR_LINE), 1, &rv);

    /* The text may carry request data: a CR or LF in it would start a forged
     * line in the log. */
    zend_string *const msg = (msg_zv != NULL && Z_TYPE_P(msg_zv) == IS_STRING)
        ? zend_string_init(Z_STRVAL_P(msg_zv), Z_STRLEN_P(msg_zv), 0)
        : ZSTR_EMPTY_ALLOC();

    for (size_t i = 0; i < ZSTR_LEN(msg); i++) {
        const unsigned char c = (unsigned char)ZSTR_VAL(msg)[i];

        if ((c < 0x20 && c != '\t') || c == 0x7F) {
            ZSTR_VAL(msg)[i] = ' ';
        }
    }

    zend_string *const line = strpprintf(0,
        "[true-async-server] uncaught exception in %s%s: %s: %s (in %s:%d)",
        where, kind, ZSTR_VAL(exc->ce->name), ZSTR_VAL(msg),
        (file_zv != NULL && Z_TYPE_P(file_zv) == IS_STRING) ? Z_STRVAL_P(file_zv) : "?",
        (line_zv != NULL && Z_TYPE_P(line_zv) == IS_LONG) ? (int)Z_LVAL_P(line_zv) : 0);

    http_handler_log_warning(line);
    zend_string_release(line);
    zend_string_release(msg);
}

void http_handler_log_uncaught(const char *where, zend_object *exc)
{
    log_uncaught(where, " handler", exc);
}

void http_background_log_uncaught(zend_object *exc)
{
    /* A TaskGroup throws one without a message: the exceptions in it are the news. */
    if (zend_string_equals_literal(exc->ce->name, "Async\\CompositeException")
        && !GC_IS_RECURSIVE(exc)) {
        zval rv;
        zval *const parts = zend_read_property(exc->ce, exc, ZEND_STRL("exceptions"), 1, &rv);

        if (Z_TYPE_P(parts) == IS_ARRAY && zend_hash_num_elements(Z_ARRVAL_P(parts)) > 0) {
            zval *part;

            GC_PROTECT_RECURSION(exc);

            ZEND_HASH_FOREACH_VAL(Z_ARRVAL_P(parts), part) {
                http_background_log_uncaught(Z_OBJ_P(part));
            } ZEND_HASH_FOREACH_END();

            GC_UNPROTECT_RECURSION(exc);

            return;
        }
    }

    log_uncaught("a background coroutine", "", exc);
}

int http_handler_exception_status(const zend_object *exc)
{
    if (!instanceof_function(exc->ce, http_exception_ce)) {
        return 500;
    }

    zval rv;
    const zval *const code_zv = zend_read_property_ex(exc->ce, (zend_object *)exc,
                                                      ZSTR_KNOWN(ZEND_STR_CODE), 1, &rv);
    const zend_long code = (code_zv != NULL && Z_TYPE_P(code_zv) == IS_LONG)
                             ? Z_LVAL_P(code_zv) : 0;

    return (code >= 400 && code <= 599) ? (int)code : 500;
}

void http_response_reset_from_exception(zend_object *response, zend_object *exc)
{
    /* Any other Throwable is a failure, not an answer: its text and code
     * belong to the log (http_handler_log_uncaught), not to the client. */
    if (!instanceof_function(exc->ce, http_exception_ce)) {
        http_response_reset_to_error(response, 500, "Internal Server Error");
        return;
    }

    zval rv;
    const int status = http_handler_exception_status(exc);

    const char *reason = "Internal Server Error";
    const zval *const msg_zv = zend_read_property_ex(exc->ce, exc,
                                                     ZSTR_KNOWN(ZEND_STR_MESSAGE), 1, &rv);

    if (msg_zv != NULL && Z_TYPE_P(msg_zv) == IS_STRING && Z_STRLEN_P(msg_zv) > 0) {
        reason = Z_STRVAL_P(msg_zv);
    } else if (status != 500) {
        /* A sensible default for a deliberate status without a message:
         * "Internal Server Error" next to a 414 would be confusing. */
        reason = "";
    }

    http_response_reset_to_error(response, status, reason);
}

/* Manual digit-by-digit decimal format. ~15× faster than snprintf("%PRIu64")
 * on hot paths (no parse-format-string, no locale lookup). Buffer must be
 * at least 21 bytes (20 digits + NUL). Returns bytes written (excluding NUL). */
static inline size_t format_u64(char *out, uint64_t v)
{
    char tmp[20];
    size_t n = 0;
    do {
        tmp[n++] = (char)('0' + (v % 10));
        v /= 10;
    } while (v != 0);
    for (size_t i = 0; i < n; i++) {
        out[i] = tmp[n - 1 - i];
    }

    out[n] = '\0';
    return n;
}

void http_response_set_content_length(zend_object *obj, uint64_t length)
{
    char buf[24];
    const size_t n = format_u64(buf, length);
    http_response_static_set_header(obj, "content-length", 14, buf, n);
    http_response_from_obj(obj)->length_stated = true;
}

static bool response_header_table_has_length(const http_response_object *response)
{
    return zend_hash_str_exists(response->headers, "content-length",
                                sizeof("content-length") - 1);
}

http_response_length_action_t http_response_length_action(zend_object *obj)
{
    const http_response_object *response = http_response_from_obj(obj);

    /* The table is read only where the rule can ask for it — a HEAD carrying no
     * count of the server's own — so an ordinary response pays no lookup. */
    const bool table_has_length = response->is_head && !response->length_stated
        && response_header_table_has_length(response);

    const http_response_length_inputs_t in = {
        .status           = response->status_code,
        .streaming        = response->streaming,
        .is_head          = response->is_head,
        .head_streamed    = response->head_streamed,
        .length_stated    = response->length_stated,
        .table_has_length = table_has_length,
        .declared_length  = response->declared_length,
    };

    return http_response_length_action_for(&in);
}

size_t http_response_wire_content_length(zend_object *obj, char *digits,
                                         bool *keep_table_field)
{
    *keep_table_field = false;

    /* Trailers refuse a count, by the rule http_response_keeps_declared_length
     * carries for the streaming side. */
    const HashTable *const trailers = http_response_get_trailers(obj);

    if (trailers != NULL && zend_hash_num_elements(trailers) > 0) {
        return 0;
    }

    uint64_t length = 0;

    switch (http_response_length_action(obj)) {
    case HTTP_RESPONSE_LENGTH_FROM_BODY:
        length = http_response_get_body_len(obj);
        break;

    case HTTP_RESPONSE_LENGTH_ZERO:
        break;

    case HTTP_RESPONSE_LENGTH_KEEP:
        *keep_table_field = true;
        return 0;

    case HTTP_RESPONSE_LENGTH_OMIT:
        return 0;
    }

    return format_u64(digits, length);
}

void http_response_apply_extra_headers(zend_object *obj, const HashTable *extra,
                                       const bool include_content_headers)
{
    if (extra == NULL) {
        return;
    }

    zend_string *name;
    zval        *value;
    ZEND_HASH_FOREACH_STR_KEY_VAL((HashTable *)extra, name, value) {
        if (name == NULL || Z_TYPE_P(value) != IS_STRING) {
            continue;
        }

        if (!include_content_headers && ZSTR_LEN(name) >= 8 &&
            strncasecmp(ZSTR_VAL(name), "content-", 8) == 0) {
            continue;
        }

        http_response_static_set_header(obj, ZSTR_VAL(name), ZSTR_LEN(name),
                                        Z_STRVAL_P(value), Z_STRLEN_P(value));
    } ZEND_HASH_FOREACH_END();
}

void http_response_set_connection(zend_object *obj, bool keep_alive)
{
    if (keep_alive) {
        http_response_static_set_header(obj, "connection", 10, "keep-alive", 10);
    } else {
        http_response_static_set_header(obj, "connection", 10, "close", 5);
    }
}

bool http_response_should_keep_alive(const http_request_t *req)
{
    /* Parser populates req->keep_alive during on_headers_complete:
     * HTTP/1.1 defaults keep-alive unless "Connection: close",
     * HTTP/1.0 defaults close unless "Connection: keep-alive".
     * HTTP/2 / HTTP/3 streams: parser leaves it true; multiplex
     * transports filter Connection at submit time anyway. */
    return req != NULL && req->keep_alive;
}

void http_response_emit_status_body(zend_object *obj, int status_code,
                                    const char *body, size_t body_len)
{
    http_response_static_set_status(obj, status_code);
    http_response_static_set_header(obj, "content-type", 12,
                                    "text/plain; charset=utf-8", 25);

    if (body != NULL && body_len > 0) {
        http_response_static_set_body_cstr(obj, body, body_len);
    }
}

void http_response_synth_error(zend_object *obj, int status_code, const char *message)
{
    const size_t msg_len = (message != NULL) ? strlen(message) : 0;
    http_response_emit_status_body(obj, status_code, message, msg_len);
}
