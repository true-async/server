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
#include "php_http_server.h"
#include "http1/http_parser.h"
#include "formats/multipart_processor.h"
#include "smart_str_scalable.h"
#include "http_known_strings.h"
#include "core/http_connection.h"   /* for http_connection_t::server layout */
#include "core/body_pool.h"
#include "core/oom_guard.h"
#include "log/trace_context.h"
#include "http_body_stream.h"
#include "core/http_protocol_handlers.h"   /* http_request_classify_protocols */
#include "formats/form_content_type.h"
#include "http_request_form.h"
#include "core/rate_limit_php.h"
#ifdef HAVE_HTTP_SERVER_WEBSOCKET
# include "websocket/ws_handshake.h"
#endif

#include <string.h>
#ifndef PHP_WIN32
# include <strings.h>
#endif

static void save_current_header(http1_parser_t *parser);
static void parser_release_request(http1_parser_t *parser);
static void http1_request_body_upgrade(http_request_t *req);

/* Strict Content-Length parser per RFC 9110 §8.6 (Content-Length = 1*DIGIT)
 * and RFC 9112 §6.3. Rejects:
 *   - empty input
 *   - leading/trailing whitespace
 *   - sign characters (+/-) — strtoul silently treats "-1" as 2^64-1
 *   - any non-digit byte (so "100abc" or "100 200" no longer slip through)
 *   - arithmetic overflow past UINT64_MAX
 * Returns 0 on success and writes parsed value to *out, -1 on any
 * malformed value. */
static int parse_content_length(const char *s, size_t len, uint64_t *out)
{
    if (UNEXPECTED(len == 0)) return -1;
    uint64_t v = 0;
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)s[i];

        if (UNEXPECTED(c < '0' || c > '9')) return -1;
        unsigned d = (unsigned)(c - '0');

        if (UNEXPECTED(v > (UINT64_MAX - d) / 10)) return -1;
        v = v * 10 + d;
    }
    *out = v;
    return 0;
}

/* Helper: Check if string buffer can be reused (only we own it) */
static inline bool can_reuse_string_buffer(zend_string *str)
{
    /* Can reuse if: string exists, not interned, and refcount == 1 */
    return str && !ZSTR_IS_INTERNED(str) && GC_REFCOUNT(str) == 1;
}

/* llhttp callbacks */

/* Chunk-extension names and values are parsed and dropped; only their size is
 * kept, against HTTP_MAX_CHUNK_EXTENSIONS. 413, as Node answers the same cap. */
static int on_chunk_extension(llhttp_t* llhttp_parser, const char* at, size_t length)
{
    (void)at;
    http1_parser_t *parser = (http1_parser_t*)llhttp_parser->data;

    if (length > HTTP_MAX_CHUNK_EXTENSIONS - parser->chunk_extensions_size) {
        parser->parse_error = HTTP_PARSE_ERR_BODY_TOO_LARGE;
        return -1;
    }

    parser->chunk_extensions_size += length;
    return 0;
}

static int on_message_begin(llhttp_t* llhttp_parser)
{
    http1_parser_t *parser = (http1_parser_t*)llhttp_parser->data;

    parser_release_request(parser);

    parser->request = ecalloc(1, sizeof(http_request_t));
    parser->request->refcount = 1;
    parser->owns_request = true;
    parser->dispatched = false;

    /* Don't allocate headers HashTable yet - do it lazily */
    parser->request->headers = NULL;

    /* Builders are already clean from http_parser_reset_for_reuse or http_parser_create */
    /* DO NOT memset here - it would leak any reused strings! */

    /* Reset state */
    parser->in_header_value = false;
    parser->body_offset = 0;
    parser->total_headers_size = 0;
    parser->chunk_extensions_size = 0;
    parser->refused_body_bytes = 0;
    parser->parse_error = HTTP_PARSE_OK;

    /* Smuggling-defense state (RFC 9112 §6.3) */
    parser->cl_value_first = 0;
    parser->cl_seen_count = 0;
    parser->header_count = 0;
    parser->host_seen_count = 0;
    parser->ct_seen_count = 0;
    parser->te_chunked_seen = false;
    parser->continue_expected = false;

    return 0;
}

static int on_version_complete(llhttp_t *llhttp_parser)
{
    http1_parser_t *parser = (http1_parser_t *)llhttp_parser->data;

    /* The grammar still requires HTTP/DIGIT.DIGIT. Only the supported
     * version whitelist is relaxed; reject other major versions here. */
    if (llhttp_parser->http_major != 1) {
        parser->parse_error = HTTP_PARSE_ERR_INVALID_HTTP_VERSION;
        return -1;
    }

    /* RFC 9110 section 6.2: use our highest supported minor version for
     * a higher minor in the same major. Normalize before llhttp decides
     * framing/keepalive and before our HTTP/1.1 Host validation. */
    if (llhttp_parser->http_minor > 1) {
        llhttp_parser->http_minor = 1;
    }
    return 0;
}

static int on_url(llhttp_t* llhttp_parser, const char* at, size_t length)
{
    http1_parser_t *parser = (http1_parser_t*)llhttp_parser->data;

    /* Check URI size limit */
    size_t current_len = parser->uri_builder.s ? ZSTR_LEN(parser->uri_builder.s) : 0;

    if (current_len + length > HTTP_MAX_URI_SIZE) {
        parser->parse_error = HTTP_PARSE_ERR_URI_TOO_LONG;
        return -1;  /* URI too long (414 URI Too Long) */
    }

    /* Reject a raw fragment ('#', never sent in a request-target per
     * RFC 9112 §3.2) or backslash (not a URI char, RFC 3986; '\' vs '/'
     * is parsed inconsistently → path confusion). Scanned here, on the
     * pass llhttp already makes over these bytes — single byte values, so
     * a chunk boundary can't hide them. Percent-encoded %23 / %5C are
     * untouched. */
    for (size_t i = 0; i < length; i++) {
        if (UNEXPECTED(at[i] == '#' || at[i] == '\\')) {
            parser->parse_error = HTTP_PARSE_ERR_MALFORMED;
            return -1;
        }
    }

    /* Accumulate URI chunks using smart_str */
    smart_str_appendl(&parser->uri_builder, at, length);

    return 0;
}

static int on_header_field(llhttp_t* llhttp_parser, const char* at, size_t length)
{
    http1_parser_t *parser = (http1_parser_t*)llhttp_parser->data;

    /* Lazy initialization of headers HashTable */
    if (!parser->request->headers) {
        http_request_init_headers(parser->request);
    }

    /* If we were parsing value, this is a new header - save previous one first */
    if (parser->in_header_value) {
        /* Save previous complete header (also resets builders to NULL) */
        save_current_header(parser);

        if (UNEXPECTED(parser->parse_error != HTTP_PARSE_OK)) {
            return -1;
        }

        /* Reset state flag */
        parser->in_header_value = false;
    }

    /* Check header name size limit */
    size_t current_len = parser->header_name_builder.s ? ZSTR_LEN(parser->header_name_builder.s) : 0;

    if (current_len + length > HTTP_MAX_HEADER_NAME) {
        parser->parse_error = HTTP_PARSE_ERR_HEADER_NAME_TOO_LARGE;
        return -1;  /* Header name too long */
    }

    /* Accumulate header name chunks */
    smart_str_appendl(&parser->header_name_builder, at, length);

    return 0;
}

static int on_header_value(llhttp_t* llhttp_parser, const char* at, size_t length)
{
    http1_parser_t *parser = (http1_parser_t*)llhttp_parser->data;

    /* Must have a header name */
    if (!parser->header_name_builder.s || ZSTR_LEN(parser->header_name_builder.s) == 0) {
        parser->parse_error = HTTP_PARSE_ERR_BAD_HEADER;
        return -1;  /* Error: value without name */
    }

    /* Check header value size limit */
    size_t current_len = parser->header_value_builder.s ? ZSTR_LEN(parser->header_value_builder.s) : 0;

    if (current_len + length > HTTP_MAX_HEADER_VALUE) {
        parser->parse_error = HTTP_PARSE_ERR_HEADER_VALUE_TOO_LARGE;
        return -1;  /* Header value too long */
    }

    /* Check total headers size limit */
    if (parser->total_headers_size + length > HTTP_MAX_HEADERS_TOTAL) {
        parser->parse_error = HTTP_PARSE_ERR_HEADERS_TOTAL_TOO_LARGE;
        return -1;  /* Total headers too large */
    }

    parser->total_headers_size += length;
    parser->in_header_value = true;

    /* Accumulate header value chunks */
    smart_str_appendl(&parser->header_value_builder, at, length);

    return 0;
}

/* RFC 9110 §7.2 / RFC 3986 §3.2.2: a Host value is host[":" port] in
 * reg-name/IP-literal form — no userinfo ("@"), no path/query/fragment
 * ("/", "?", "#"), no comma-joined list, and non-empty. Rejecting the
 * rest closes routing-confusion / smuggling vectors. Lenient on the
 * host characters themselves (llhttp already screened control bytes). */
static bool http1_host_value_valid(const char *v, size_t len)
{
    if (len == 0) {
        return false;
    }

    for (size_t i = 0; i < len; i++) {
        switch (v[i]) {
            case '@': case '/': case '?': case '#': case ',': case ' ': case '\t':
                return false;
            default:
                break;
        }
    }
    return true;
}

/* The whole field value is one token, whatever its case and the whitespace
 * around it. */
static bool http1_value_equals_token(const char *value, size_t value_len,
                                     const char *token, const size_t token_len)
{
    while (value_len > 0 && (value[0] == ' ' || value[0] == '\t')) {
        value++;
        value_len--;
    }

    while (value_len > 0 && (value[value_len - 1] == ' ' || value[value_len - 1] == '\t')) {
        value_len--;
    }

    return value_len == token_len && strncasecmp(value, token, token_len) == 0;
}

/* Helper: Save accumulated header to HashTable */
static void save_current_header(http1_parser_t *parser)
{
    if (!parser->header_name_builder.s || !parser->header_value_builder.s) {
        return;  /* Nothing to save */
    }

    http_request_t *req = parser->request;

    /* DoS cap on header count (HTTP_MAX_HEADER_COUNT). Prevents an
     * attacker spamming thousands of 1-byte headers to bloat the
     * HashTable. Hit at save time so we surface the error before
     * on_headers_complete dispatches the request. */
    if (UNEXPECTED(parser->header_count >= HTTP_MAX_HEADER_COUNT)) {
        parser->parse_error = HTTP_PARSE_ERR_TOO_MANY_HEADERS;
        return;
    }

    parser->header_count++;

    /* llhttp sends trailer fields through the same callbacks as initial
     * headers. We do not expose trailers: validate their syntax and limits,
     * then discard them without changing headers or framing metadata
     * (RFC 9110 section 6.5). */
    if (parser->parser.flags & F_TRAILING) {
        smart_str_free(&parser->header_name_builder);
        smart_str_free(&parser->header_value_builder);
        return;
    }

    /* Finalize strings */
    smart_str_0(&parser->header_name_builder);
    smart_str_0(&parser->header_value_builder);

    zend_string *name = parser->header_name_builder.s;
    zend_string *value = parser->header_value_builder.s;

    /* Lowercase header name for case-insensitive lookup */
    zend_str_tolower(ZSTR_VAL(name), ZSTR_LEN(name));

    /* Substitute the builder-allocated name with the process-wide
     * interned copy from http_known_strings when this is a common
     * header (host, content-length, ...). The HashTable then reuses the
     * precomputed hash and skips a per-request alloc on every
     * recognised header — typical REST traffic hits the table on
     * 70-90 %% of headers. The release-at-end below stays correct
     * because zend_string_release is a no-op on interned strings. */
    zend_string *interned =
        http_known_header_lookup(ZSTR_VAL(name), ZSTR_LEN(name));

    if (interned != NULL) {
        zend_string_release(name);
        parser->header_name_builder.s = NULL;
        name = interned;
    }

    /* Parse important headers BEFORE the store — store_header releases
     * `value` on the duplicate-combine branch, and the old code kept
     * reading from it afterwards (UAF caught by libFuzzer on a
     * duplicate-Connection input; AddressSanitizer SEGV in strncasecmp). */
    if (zend_string_equals_literal(name, "content-length")) {
        /* RFC 9110 §8.6 strict numeric form (no sign/whitespace/junk).
         * Bare strtoul silently turned "-1" into UINT_MAX and accepted
         * "100abc"; we now bail out (S-01 audit fix). */
        uint64_t cl;

        if (UNEXPECTED(parse_content_length(ZSTR_VAL(value), ZSTR_LEN(value), &cl) != 0)) {
            parser->parse_error = HTTP_PARSE_ERR_INVALID_CONTENT_LENGTH;
            return;
        }
        /* RFC 9112 §6.3: duplicate Content-Length headers are an error
         * unless every value is identical. Smuggling-class defense
         * because intermediaries can disagree on which CL wins (S-04). */
        if (parser->cl_seen_count == 0) {
            parser->cl_value_first = cl;
        } else if (UNEXPECTED(cl != parser->cl_value_first)) {
            parser->parse_error = HTTP_PARSE_ERR_CONFLICTING_HEADERS;
            return;
        }

        parser->cl_seen_count++;
        req->content_length = (size_t)cl;
    } else if (zend_string_equals_literal(name, "transfer-encoding")) {
        /* RFC 9112 §6.1: an empty Transfer-Encoding value is malformed —
         * intermediaries disagree on whether the field is present, a
         * smuggling vector. Reject (the report's SMUG-TE-EMPTY-VALUE). */
        if (UNEXPECTED(ZSTR_LEN(value) == 0)) {
            parser->parse_error = HTTP_PARSE_ERR_MALFORMED;
            return;
        }
        /* Chunked, once, is the only coding the server decodes. llhttp refuses
         * a list that does not end in it; "gzip, chunked" would hand the
         * application a body still compressed. */
        if (UNEXPECTED(parser->te_chunked_seen
                       || !http1_value_equals_token(ZSTR_VAL(value), ZSTR_LEN(value),
                                                    ZEND_STRL("chunked")))) {
            parser->parse_error = HTTP_PARSE_ERR_MALFORMED;
            return;
        }

        req->chunked = true;
        parser->te_chunked_seen = true;
    } else if (zend_string_equals_literal(name, "host")) {
        /* RFC 9112 §3.2 / RFC 9110 §7.2: exactly one Host, and its value
         * is host[:port] with no userinfo, path, or comma-joined list.
         * Each is a request-smuggling / routing-confusion vector. */
        parser->host_seen_count++;
        if (UNEXPECTED(parser->host_seen_count > 1
                       || !http1_host_value_valid(ZSTR_VAL(value), ZSTR_LEN(value)))) {
            parser->parse_error = HTTP_PARSE_ERR_INVALID_HOST;
            return;
        }
    } else if (zend_string_equals_literal(name, "content-type")) {
        /* RFC 9110 §8.3: Content-Type is a singleton. Two of them is
         * ambiguous (which one frames the body?) — reject rather than
         * comma-combine into a malformed media type. */
        parser->ct_seen_count++;
        if (UNEXPECTED(parser->ct_seen_count > 1)) {
            parser->parse_error = HTTP_PARSE_ERR_MALFORMED;
            return;
        }
    } else if (zend_string_equals_literal(name, "connection")) {
        if (strncasecmp(ZSTR_VAL(value), "keep-alive", 10) == 0) {
            req->keep_alive = true;
        } else if (strncasecmp(ZSTR_VAL(value), "close", 5) == 0) {
            req->keep_alive = false;
        }
    }

    /* RFC 9110 §5.3 duplicate-combine ("; " for cookie). */
    http_request_store_header(req, name, value);

    /* Release name string (value is now owned by HashTable) */
    zend_string_release(name);

    /* Clear builders (don't free, just reset pointers) */
    parser->header_name_builder.s = NULL;
    parser->header_value_builder.s = NULL;
}

/* Splice whatever the H1 parser has already accumulated into the body
 * queue as a single chunk, then flip body_streaming so subsequent
 * on_body calls push directly. Called from HttpRequest::readBody() for
 * the "buffered → stream" upgrade (Case 2). Idempotent. */
static void http1_request_body_upgrade(http_request_t *req)
{
    /* Request already complete: the body is fully buffered in req->body and
     * no EOF will ever reach the streaming queue — upgrading now would park
     * the reader forever. Stay buffered (see http2_request_body_upgrade). */
    if (req->body_streaming || req->complete) {
        return;
    }

    http1_parser_t *parser = (http1_parser_t *)req->body_transport_ctx;
    zend_string    *initial = NULL;

    if (req->body != NULL && ZSTR_LEN(req->body) > 0) {
        /* Pre-sized path: on_headers_complete allocated a regular
         * zend_string (not body_pool — see body_streaming_enabled
         * branch there). Hand it off as the first queued chunk. */
        ZSTR_LEN(req->body) = parser->body_offset;
        ZSTR_VAL(req->body)[parser->body_offset] = '\0';
        initial = req->body;
        req->body = NULL;
        parser->body_offset = 0;
    } else if (parser != NULL && parser->body_builder.s != NULL
               && ZSTR_LEN(parser->body_builder.s) > 0) {
        smart_str_0(&parser->body_builder);
        initial = parser->body_builder.s;
        parser->body_builder.s = NULL;
    }

    if (initial != NULL) {
        http_body_stream_push(req, initial);
        zend_string_release(initial);
    }

    req->body_streaming = true;
}

/* The rest of on_headers_complete for a request whose body nothing will read:
 * one the rate limit refused, or one the upgrade path claims. The body limit
 * still holds, so such a body cannot keep the connection reading for ever;
 * on_body counts and drops it, and the request is dispatched once it is
 * complete, as a buffered one is. */
static int http1_drop_body_headers_complete(http1_parser_t *parser, http_request_t *req)
{
    req->body_dropped = true;

    if (parser->conn->view != NULL && parser->conn->view->telemetry_enabled) {
        http_request_parse_trace_context(req);
    }

    return 0;
}

/* Where a refused body is logged; a parser without a connection (the
 * http_parse_request() test hook) logs nowhere. */
static http_log_state_t *parser_log_state(const http1_parser_t *parser)
{
    return parser->conn != NULL ? parser->conn->log_state : NULL;
}

/* RFC 9110 §10.1.1: the client waits for a 100 before it sends the body. Not
 * asked for by HTTP/1.0, and not given to a body that is over the limit. */
static bool http1_expects_continue(const http1_parser_t *parser, const http_request_t *req)
{
    const zval *const expect = zend_hash_str_find(req->headers, ZEND_STRL("expect"));

    return expect != NULL && Z_TYPE_P(expect) == IS_STRING
        && req->http_minor >= 1
        && (req->chunked
            || (req->content_length > 0 && req->content_length <= parser->max_body_size))
        && http1_value_equals_token(Z_STRVAL_P(expect), Z_STRLEN_P(expect),
                                    ZEND_STRL("100-continue"));
}

static int on_headers_complete(llhttp_t* llhttp_parser)
{
    http1_parser_t *parser = (http1_parser_t*)llhttp_parser->data;
    http_request_t *req = parser->request;

    /* Admission reject. CoDel/hard-cap
     * may have tripped, or we may be at the in-flight cap. Fail fast
     * with 503 + Retry-After: 1 before touching the body allocator or
     * spawning a handler coroutine. Mirror the same policy on H2 in
     * cb_on_begin_headers via RST_STREAM(REFUSED_STREAM). */
    if (parser->conn != NULL
        && UNEXPECTED(http_server_should_shed_request(parser->conn->server))) {
        http_server_on_request_shed(parser->conn->counters, /*is_h2=*/false);
        parser->parse_error = HTTP_PARSE_ERR_SERVICE_UNAVAILABLE;
        return -1;
    }

    /* Ensure headers HashTable exists (even if no headers were parsed) */
    if (!req->headers) {
        http_request_init_headers(req);
    }

    /* Save last header if any */
    if (parser->in_header_value) {
        save_current_header(parser);
        parser->in_header_value = false;
    }

    /* Propagate any error save_current_header recorded (invalid CL,
     * conflicting dup-CL, header count overflow). save_current_header
     * is void-typed so we surface it here at the parser boundary. */
    if (UNEXPECTED(parser->parse_error != HTTP_PARSE_OK)) {
        return -1;
    }

    /* RFC 9112 §6.3: reject coexistence of Content-Length and
     * Transfer-Encoding: chunked. Spec text says TE wins, but real-world
     * intermediaries desync on this — refusing the request closes the
     * smuggling vector instead of guessing (S-03). */
    if (UNEXPECTED(parser->cl_seen_count > 0 && parser->te_chunked_seen)) {
        parser->parse_error = HTTP_PARSE_ERR_CONFLICTING_HEADERS;
        return -1;
    }

    /* Only supported semantics reach this point. Higher minor versions
     * were normalized to 1.1 in on_version_complete. */
    if (UNEXPECTED(llhttp_parser->http_major != 1 ||
                   (llhttp_parser->http_minor != 0 && llhttp_parser->http_minor != 1))) {
        parser->parse_error = HTTP_PARSE_ERR_INVALID_HTTP_VERSION;
        return -1;
    }

    /* RFC 9112 §3.2: HTTP/1.1 requests MUST carry exactly one Host header.
     * Duplicate/malformed Host is caught in save_current_header; a missing
     * one is only detectable here. HTTP/1.0 may omit it. */
    if (UNEXPECTED(llhttp_parser->http_minor == 1 && parser->host_seen_count == 0)) {
        parser->parse_error = HTTP_PARSE_ERR_INVALID_HOST;
        return -1;
    }

    /* Finalize URI */
    if (parser->uri_builder.s) {
        smart_str_0(&parser->uri_builder);
        req->uri = parser->uri_builder.s;
        parser->uri_builder.s = NULL;  /* Transfer ownership */
    }

    /* Get HTTP version */
    req->http_major = llhttp_parser->http_major;
    req->http_minor = llhttp_parser->http_minor;

    /* Peer, snapshotted at accept — copied onto the request so it survives the
     * connection and reaches the pool worker and the send-file engine. */
    if (parser->conn != NULL) {
        req->peer     = parser->conn->peer;
        req->peer_len = parser->conn->peer_len;
        req->secure   = http_connection_is_tls(parser->conn);
    }

    /* Get method. Common methods resolve to a process-wide interned
     * zend_string (zero alloc); anything else — extension/WebDAV verbs,
     * custom methods — falls back to the per-request zend_string_init
     * path and still works. */
    const char *method_name = llhttp_method_name(llhttp_parser->method);
    const size_t method_len = strlen(method_name);
    req->method = http_known_method_lookup(method_name, method_len);

    if (req->method == NULL) {
        req->method = zend_string_init(method_name, method_len, req->persistent);
    }

    /* RFC 9110 §9.3.6: CONNECT targets a proxy tunnel — an origin server
     * has no tunnel to establish, so reject it rather than treat "/" as a
     * normal GET-like request. */
    if (UNEXPECTED(llhttp_parser->method == HTTP_CONNECT)) {
        parser->parse_error = HTTP_PARSE_ERR_BAD_METHOD;
        return -1;
    }

    /* RFC 9112 §3.2.4: asterisk-form ("*") is only valid for OPTIONS
     * (server-wide). Any other method with "*" as the target is malformed. */
    if (UNEXPECTED(req->uri != NULL
                   && ZSTR_LEN(req->uri) == 1 && ZSTR_VAL(req->uri)[0] == '*'
                   && llhttp_parser->method != HTTP_OPTIONS)) {
        parser->parse_error = HTTP_PARSE_ERR_MALFORMED;
        return -1;
    }

    /* Default keep-alive behavior based on HTTP version */
    /* Check if Connection header was explicitly set */
    zval *connection_header = zend_hash_str_find(req->headers, "connection", sizeof("connection") - 1);

    if (!connection_header) {
        /* Connection header not seen, apply HTTP version defaults */
        if (req->http_major == 1 && req->http_minor >= 1) {
            /* HTTP/1.1: keep-alive by default */
            req->keep_alive = true;
        } else {
            /* HTTP/1.0 and earlier: close by default */
            req->keep_alive = false;
        }
    }

    http_request_classify_protocols(req);

#ifdef HAVE_HTTP_SERVER_WEBSOCKET
    const bool websocket_requested = ws_handshake_is_requested(req);
#else
    const bool websocket_requested = false;
#endif

    /* llhttp takes any Upgrade with Connection: upgrade for the end of HTTP on
     * the connection and stops there, which would leave the next request
     * unread. */
    if (!websocket_requested) {
        llhttp_parser->upgrade = 0;
    }

    /* Rate limit verdict for a method static never serves, taken before the
     * body: a refused upload is read and dropped rather than buffered or
     * written to disk, and the dispatch site sends the stored 429 and counts
     * it then. A declared body past the limit is answered 413 first, so it
     * spends no token. GET and HEAD are checked at dispatch, after a static
     * mount has had its turn. */
    if (parser->conn != NULL
        && UNEXPECTED(http_rate_limits_active(parser->conn->server))
        && !http_request_method_is_get(req) && !http_request_method_is_head(req)) {
        if (req->content_length > parser->max_body_size) {
            parser->parse_error = HTTP_PARSE_ERR_BODY_TOO_LARGE;
            return -1;  /* 413 Payload Too Large */
        }

#ifdef HAVE_HTTP_SERVER_WEBSOCKET
        /* The upgrade path claims every request for a WebSocket and answers
         * it without the body (405, 426, 400, or a 101 whose check runs
         * there): the body is dropped and no verdict is taken. */
        if (websocket_requested) {
            return http1_drop_body_headers_complete(parser, req);
        }
#endif

        req->rate_limit_checked = true;
        req->rate_limit_retry_s = http_rate_limit_check_deferred(
            parser->conn->server, req, parser->conn->counters);

        if (req->rate_limit_retry_s != 0) {
            return http1_drop_body_headers_complete(parser, req);
        }
    }

    /* Parts are written to disk while the body arrives; the form is built
     * from the processor when a getter asks for it. */
    if (req->form_kind == HTTP_FORM_MULTIPART) {
        req->multipart_proc = http_request_form_open_multipart(
            req, parser->conn != NULL ? parser->conn->log_state : NULL);
    }

    /* Streaming body mode (issue #26). Three-case policy by Content-Length:
     *   CL >= AUTO_THRESHOLD or CL == 0 (chunked) → stream immediately;
     *   CL >= SMALL but < AUTO → buffer, upgrade if readBody is called;
     *   CL <  SMALL                       → buffer, never upgrade.
     * A form body never streams (http_request_body_must_buffer): a form
     * getter reads it whole, and multipart goes to its processor. */
    if (!http_request_body_must_buffer(req)
        && parser->conn != NULL && parser->conn->view != NULL
        && parser->conn->view->body_streaming_enabled) {
        if (req->content_length == 0
            || req->content_length >= HTTP_BODY_STREAM_AUTO_THRESHOLD) {
            req->body_streaming = true;
        } else if (req->content_length >= HTTP_BODY_STREAM_THRESHOLD) {
            req->body_upgrade_to_stream = http1_request_body_upgrade;
            req->body_transport_ctx     = parser;
        }
        /* else: CL < SMALL — pure buffered, no upgrade hook. */
    }

    /* A multipart body counts against the limit too, though it is written to
     * its processor rather than buffered; on_body counts a chunked one. */
    if (req->multipart_proc != NULL && req->content_length > parser->max_body_size) {
        parser->parse_error = HTTP_PARSE_ERR_BODY_TOO_LARGE;
        return -1;  /* 413 Payload Too Large */
    }

    /* Prepare body buffer based on Content-Length (only if not multipart
     * AND not streaming) */
    if (req->multipart_proc == NULL && !req->body_streaming && req->content_length > 0) {
        /* Check body size limit */
        if (req->content_length > parser->max_body_size) {
            parser->parse_error = HTTP_PARSE_ERR_BODY_TOO_LARGE;
            return -1;  /* 413 Payload Too Large */
        }

        /* Pre-allocate exact size for body. Content-Length can be up to
         * setMaxBodySize and memory_limit may be tighter: the allocation is
         * fallible, and past the limit the request is answered 503 and the
         * connection closed instead of the worker ending (core/oom_guard.h).
         * body_pool slots are IS_STR_INTERNED — opaque to PHP's refcount,
         * lifecycle owned here. Fine for getBody (RETURN_STR_COPY hands
         * out a view) and readBody (it hands out a copy), but the upgrade
         * to streaming transfers ownership to PHP and a pool slot would
         * leak. Skip the pool when streaming is enabled — the body may be
         * transferred. */
        const bool can_pool = (parser->conn == NULL || parser->conn->view == NULL
                               || !parser->conn->view->body_streaming_enabled);
        http_oom_scope_t oom_scope;
        http_oom_scope_begin(&oom_scope);

        req->body = can_pool ? body_pool_acquire(req->content_length) : NULL;
        if (req->body == NULL) {
            req->body = zend_string_falloc(req->content_length, 0, true);
        }
        parser->body_offset = 0;

        if (UNEXPECTED(http_oom_scope_end(&oom_scope, parser_log_state(parser))
                       || req->body == NULL)) {
            parser->parse_error = HTTP_PARSE_ERR_OUT_OF_MEMORY;
            return -1;
        }
    }

    /* For chunked or unknown length, we'll allocate in on_body if needed */

    if (parser->conn != NULL && parser->conn->view != NULL
        && parser->conn->view->telemetry_enabled) {
        http_request_parse_trace_context(req);
    }

    parser->continue_expected = http1_expects_continue(parser, req);

    /* Defer dispatch to on_message_complete for buffered bodies so the
     * handler always sees the full body in $req->getBody() — TCP-level
     * fragmentation would otherwise run the handler against a partial
     * body. Streaming handlers must dispatch immediately to consume
     * incoming chunks via readBody(). Multipart parts are written by the
     * processor during parse, and the form built from them is whole only
     * once the message is complete.
     *
     * For the sync caller (dispatch_cb == NULL, http_parse_request) we
     * also defer ownership transfer — the caller fetches the request
     * via http_parser_get_request *after* on_message_complete, so until
     * then the parser keeps owns_request = true to safely free the
     * request on a mid-stream parse error (e.g. chunked body cap hit
     * between headers-complete and message-complete). */
    if (parser->dispatch_cb != NULL && req->body_streaming) {
        /* The handler may answer and be gone before the body ends, and the
         * parser writes into the request to the end: it keeps a reference. */
        http_request_addref(req);
        parser->dispatched = true;
        parser->dispatch_cb(parser->conn, req);
    }

    return 0;
}

void http_parser_drop_unread_body(http1_parser_t *parser)
{
    http_request_t *const req = parser->request;

    if (EXPECTED(!parser->owns_request || req == NULL || !parser->dispatched
                 || req->refcount > 1 || req->body_dropped)) {
        return;
    }

    /* The body limit goes on from where the queue was. */
    parser->refused_body_bytes = req->body_bytes_consumed + req->body_bytes_queued;
    (void)http_body_stream_discard(req);
    req->body_dropped = true;
}

static int on_body(llhttp_t* llhttp_parser, const char* at, size_t length)
{
    http1_parser_t *parser = (http1_parser_t*)llhttp_parser->data;
    http_request_t *req = parser->request;

    parser->continue_expected = false;

    /* Dispatch failed at on_headers_complete and severed parser->request
     * (see on_message_complete). Drop the chunk — the conn is going down. */
    if (UNEXPECTED(req == NULL)) {
        return 0;
    }

    http_parser_drop_unread_body(parser);

    /* Nothing will read it (see http1_drop_body_headers_complete): counted
     * against the body limit, dropped. */
    if (UNEXPECTED(req->body_dropped)) {
        if (length > parser->max_body_size - parser->refused_body_bytes) {
            parser->parse_error = HTTP_PARSE_ERR_BODY_TOO_LARGE;
            return -1;  /* 413 Payload Too Large */
        }

        parser->refused_body_bytes += length;
        return 0;
    }

    /* If multipart, feed to processor instead */
    if (req->multipart_proc != NULL) {
        mp_processor_t *const processor = req->multipart_proc;

        if (processor->bytes_fed > parser->max_body_size
            || length > parser->max_body_size - processor->bytes_fed) {
            parser->parse_error = HTTP_PARSE_ERR_BODY_TOO_LARGE;
            return -1;  /* 413 Payload Too Large */
        }

        /* A field value grows up to the body limit with fallible
         * allocations; see the body pre-allocation in on_headers_complete. */
        http_oom_scope_t oom_scope;
        http_oom_scope_begin(&oom_scope);

        const ssize_t processed = mp_processor_feed(processor, at, length);

        /* With a memory-limit error pending before the feed, a refused
         * allocation leaves no new one: the failure is still memory. */
        if (UNEXPECTED(http_oom_scope_end(&oom_scope, parser_log_state(parser))
                       || (processed < 0 && ZEND_HAS_OOM()))) {
            parser->parse_error = HTTP_PARSE_ERR_OUT_OF_MEMORY;
            return -1;
        }

        if (processed < 0) {
            parser->parse_error = HTTP_PARSE_ERR_MALFORMED;  /* 400 */
            return -1;
        }

        return 0;
    }

    /* Streaming mode (issue #26) — push to the per-request queue
     * instead of accumulating into req->body. Cumulative max_body_size
     * still caps the total. */
    if (req->body_streaming) {
        const size_t total = req->body_bytes_consumed + req->body_bytes_queued + length;

        if (total > parser->max_body_size) {
            parser->parse_error = HTTP_PARSE_ERR_BODY_TOO_LARGE;
            return -1;
        }

        if (UNEXPECTED(!http_body_stream_push_bytes(req, at, length, parser_log_state(parser)))) {
            parser->parse_error = HTTP_PARSE_ERR_OUT_OF_MEMORY;
            return -1;
        }

        /* TODO(issue #26 backpressure): call llhttp_pause once
         * body_bytes_queued >= HTTP_BODY_QUEUE_WATERMARK and
         * llhttp_resume from readBody() below the 50 % low-water mark.
         * The MVP relies on max_body_size as the hard ceiling — fine
         * when the handler keeps up with the network, which is the
         * common case and is what the /upload bench exercises. */
        return 0;
    }

    if (req->body) {
        /* Pre-allocated body (Content-Length known) */
        /* Check if we have space using content_length */
        if (parser->body_offset + length > req->content_length) {
            parser->parse_error = HTTP_PARSE_ERR_BODY_TOO_LARGE;
            return -1;  /* Body larger than Content-Length */
        }

        /* Copy directly to pre-allocated buffer */
        memcpy(ZSTR_VAL(req->body) + parser->body_offset, at, length);
        parser->body_offset += length;

        /* Update actual length */
        ZSTR_LEN(req->body) = parser->body_offset;
        ZSTR_VAL(req->body)[parser->body_offset] = '\0';
    } else {
        /* Chunked or unknown length - use smart_str */
        size_t current_len = parser->body_builder.s ? ZSTR_LEN(parser->body_builder.s) : 0;

        /* Check body size limit */
        if (current_len + length > parser->max_body_size) {
            parser->parse_error = HTTP_PARSE_ERR_BODY_TOO_LARGE;
            return -1;  /* Body too large */
        }

        /* Allocate 8KB buffer on first chunk if not allocated yet. Both
         * the first-chunk alloc and the append are fallible — see
         * on_headers_complete for the rationale. Size unknown up front
         * (chunked or no Content-Length), so we can't pre-reserve the full
         * body. Scalable-grow switches to doubling once past Zend MM's
         * 2 MiB huge-alloc threshold to cap mremap syscalls at O(log N).
         * See smart_str_scalable.h. */
        http_oom_scope_t oom_scope;
        http_oom_scope_begin(&oom_scope);

        bool stored = parser->body_builder.s != NULL
                      || smart_str_falloc(&parser->body_builder, HTTP_DEFAULT_BODY_BUFFER, 0, true)
                             != (size_t)-1;
        stored = stored && http_smart_str_append_scalable(&parser->body_builder, at, length, true);

        if (UNEXPECTED(http_oom_scope_end(&oom_scope, parser_log_state(parser)) || !stored)) {
            parser->parse_error = HTTP_PARSE_ERR_OUT_OF_MEMORY;
            return -1;
        }
    }

    return 0;
}

static int on_message_complete(llhttp_t* llhttp_parser)
{
    http1_parser_t *parser = (http1_parser_t*)llhttp_parser->data;
    http_request_t *req = parser->request;

    /* Dispatch failed at on_headers_complete (handler coroutine spawn
     * failure): req was freed and the parser pointer severed. The
     * connection is already flagged for teardown — stop parsing. */
    if (UNEXPECTED(req == NULL)) {
        return HPE_PAUSED;
    }

    /* No headers-complete callback follows trailers. Consume the last field
     * here and reject any limit error before dispatch or a successful EOF. */
    if (parser->in_header_value) {
        save_current_header(parser);
        parser->in_header_value = false;
    }
    if (UNEXPECTED(parser->parse_error != HTTP_PARSE_OK)) {
        return -1;
    }

    /* Streaming: signal EOF to readBody() consumer; no req->body
     * accumulator to finalize. */
    if (req->body_streaming) {
        http_body_stream_close(req);
    } else if (!req->body && parser->body_builder.s) {
        /* Finalize body if using smart_str (chunked/unknown length) */
        smart_str_0(&parser->body_builder);
        req->body = parser->body_builder.s;
        parser->body_builder.s = NULL;  /* Transfer ownership */
    }

    req->complete = true;

    /* Notify any coroutine waiting inside $request->awaitBody(). In
     * the default buffered path no waiter ever exists
     * (dispatch runs only after message-complete), so this is a cheap
     * no-op. It matters for the streaming dispatch-at-headers-complete
     * mode where the handler coroutine is already running and parked
     * on body_event. */
    http_request_wake_body_waiters(req);

    /* Hand off ownership at message-complete for every not-yet-handed
     * path (a streamed request is handed over already, and the parser lets
     * its reference go with http_parser_clear_request): the async dispatch_cb branch (buffered handler runs here so
     * $req->getBody() is fully populated) AND the sync caller branch
     * (http_parse_request reads parser->request via
     * http_parser_get_request after execute returns; parser_pool_return
     * must NOT destroy the request the caller is about to take). */
    if (!parser->dispatched) {
        parser->owns_request = false;

        if (parser->dispatch_cb != NULL) {
            parser->dispatched = true;
            parser->dispatch_cb(parser->conn, req);
        }
    }

    /* Pause parsing so llhttp doesn't roll straight into the next
     * pipelined request in the same buffer — that would fire
     * on_headers_complete (and dispatch_cb) for request N+1 while
     * request N's handler is still queued, breaking response ordering. */
    return HPE_PAUSED;
}

/* Public API */

http1_parser_t* http_parser_create(size_t max_body_size)
{
    http1_parser_t *parser = ecalloc(1, sizeof(http1_parser_t));

    /* Set configurable limits */
    parser->max_body_size = max_body_size;

    /* smart_str builders already zeroed by ecalloc */

#ifdef HAVE_LLHTTP
    /* Initialize llhttp settings */
    llhttp_settings_init(&parser->settings);
    parser->settings.on_message_begin = on_message_begin;
    parser->settings.on_version_complete = on_version_complete;
    parser->settings.on_url = on_url;
    parser->settings.on_header_field = on_header_field;
    parser->settings.on_header_value = on_header_value;
    parser->settings.on_headers_complete = on_headers_complete;
    parser->settings.on_body = on_body;
    parser->settings.on_message_complete = on_message_complete;
    parser->settings.on_chunk_extension_name = on_chunk_extension;
    parser->settings.on_chunk_extension_value = on_chunk_extension;

    /* Initialize parser */
    llhttp_init(&parser->parser, HTTP_REQUEST, &parser->settings);
    llhttp_set_lenient_version(&parser->parser, 1);
    parser->parser.data = parser;
#endif

    return parser;
}

int http_parser_execute(http1_parser_t *parser, const char *data, size_t len, size_t *consumed_out)
{
#ifdef HAVE_LLHTTP
    /* Pipelined request: we paused at the previous on_message_complete.
     * Resume before feeding the next message bytes. */
    if (parser->paused) {
        llhttp_resume(&parser->parser);
        parser->paused = false;
    }

    enum llhttp_errno err = llhttp_execute(&parser->parser, data, len);

    if (consumed_out) {
        /* llhttp_get_error_pos returns the last byte processed before the
         * returned status. For HPE_OK the whole buffer was consumed; for
         * paused states and errors the pointer tells us how far it got. */
        if (err == HPE_OK) {
            *consumed_out = len;
        } else {
            const char *pos = llhttp_get_error_pos(&parser->parser);
            *consumed_out = pos ? (size_t)(pos - data) : 0;
        }
    }

    if (err == HPE_OK) {
        return 0;  /* Success, fully consumed */
    } else if (err == HPE_PAUSED) {
        /* Message complete — we paused to defer pipelined parsing. */
        parser->paused = true;
        return 0;
    } else if (err == HPE_PAUSED_UPGRADE) {
        return 0;  /* Upgrade request, ok */
    } else {
        /* Parse error. If a callback already set parse_error (oversized
         * URI/header/body, bad header) we keep that classification —
         * llhttp surfaces those as HPE_USER. Anything else is an
         * llhttp-detected framing/syntax error → 400 Bad Request. */
        if (parser->parse_error == HTTP_PARSE_OK) {
            parser->parse_error = HTTP_PARSE_ERR_MALFORMED;
        }

        return -1;
    }
#else
    if (consumed_out) {
        *consumed_out = 0;
    }

    return -1;  /* llhttp not available */
#endif
}

http_request_t* http_parser_get_request(const http1_parser_t *parser)
{
    return parser->request;
}

void http_parser_clear_request(http1_parser_t *parser)
{
    parser_release_request(parser);
}

void http_parser_attach(http1_parser_t *parser,
                        http_connection_t *conn,
                        http_dispatch_cb_t dispatch_cb)
{
    parser->conn = conn;
    parser->dispatch_cb = dispatch_cb;
}

/* Let go of the request: the whole of it when a parse error came before the
 * hand-over, the parser's reference when its body was still arriving after it,
 * nothing for a request handed over complete. Code that kept a request whose
 * body will not come to its end reads an error instead of waiting. */
static void parser_release_request(http1_parser_t *parser)
{
    if (parser->owns_request && parser->request) {
        if (UNEXPECTED(parser->dispatched && !parser->request->complete)) {
            http_body_stream_error(parser->request);
        }

        http_request_destroy(parser->request);
    }

    parser->request = NULL;
    parser->owns_request = false;
}

void http_parser_destroy(http1_parser_t *parser)
{
    parser_release_request(parser);

    smart_str_free(&parser->uri_builder);
    smart_str_free(&parser->body_builder);
    smart_str_free(&parser->header_name_builder);
    smart_str_free(&parser->header_value_builder);

    efree(parser);
}

void http_request_addref(http_request_t *req)
{
    if (req != NULL) {
        req->refcount++;
    }
}

void http_request_free_fields(http_request_t *req)
{
    if (req == NULL) {
        return;
    }

    if (req->method) {
        zend_string_release(req->method);
        req->method = NULL;
    }

    if (req->rate_limit_pending != NULL) {
        efree(req->rate_limit_pending);
        req->rate_limit_pending = NULL;
    }

    if (req->uri) {
        zend_string_release(req->uri);
        req->uri = NULL;
    }

    if (req->headers) {
        /* zend_hash_destroy frees arData + releases keys/values in the
         * table's own domain (flag-aware); only the HashTable struct block
         * needs the matching free. pefree(_, false) == efree == the old
         * FREE_HASHTABLE, so ZMM requests are byte-for-byte unchanged. */
        zend_hash_destroy(req->headers);
        pefree(req->headers, req->persistent);
        req->headers = NULL;
    }

    body_release(req->body);
    req->body = NULL;

    /* gRPC streaming reassembly buffer (HttpRequest::readMessage). */
    smart_str_free(&req->grpc_reassembly);

    /* grpc-web-text decoded-body cache (same-thread as readMessage: the
     * handler's thread frees the fields in every dispatched path). */
    if (req->grpc_text_body != NULL) {
        zend_string_release(req->grpc_text_body);
        req->grpc_text_body = NULL;
    }

    /* Dispose body-progress event if awaitBody() created one */
    if (req->body_event) {
        req->body_event->dispose(req->body_event);
        req->body_event = NULL;
    }

    /* Streaming body queue + data event (issue #26). Safe on never-used. */
    http_body_stream_dispose(req);

    /* Cleanup multipart state (owned by the request) */
    if (req->multipart_proc) {
        mp_processor_cleanup_temp_files(req->multipart_proc);
        mp_processor_destroy(req->multipart_proc);
        req->multipart_proc = NULL;
    }

    if (req->post_data) {
        zend_hash_destroy(req->post_data);
        FREE_HASHTABLE(req->post_data);
        req->post_data = NULL;
    }

    if (req->files) {
        zend_hash_destroy(req->files);
        FREE_HASHTABLE(req->files);
        req->files = NULL;
    }

    if (req->path) {
        zend_string_release(req->path);
        req->path = NULL;
    }

    if (req->query_params) {
        zend_hash_destroy(req->query_params);
        FREE_HASHTABLE(req->query_params);
        req->query_params = NULL;
    }

    if (req->traceparent_raw) {
        zend_string_release(req->traceparent_raw);
        req->traceparent_raw = NULL;
    }

    if (req->tracestate_raw) {
        zend_string_release(req->tracestate_raw);
        req->tracestate_raw = NULL;
    }
}

void http_request_wake_body_waiters(http_request_t *req)
{
    if (req->body_event == NULL) {
        return;
    }

    zend_async_trigger_event_t *const trig = (zend_async_trigger_event_t *)req->body_event;

    if (trig->trigger != NULL) {
        trig->trigger(trig);
    }
}

void http_request_destroy(http_request_t *req)
{
    if (!req) {
        return;
    }
    /* Refcount-based release. Each holder calls destroy when done; the
     * last call (refcount → 0) actually frees. Allocators init refcount
     * to 1 so a single-owner caller's destroy still frees immediately —
     * preserves the pre-refcount behavior at every existing call site. */
    if (--req->refcount > 0) {
        return;
    }

    http_request_free_fields(req);

    /* Custom release path — embedder pools the slot itself and finishes
     * any embedder-specific teardown. NULL = legacy ecalloc owner, free
     * via efree. Capture the callback before clearing — defensive in
     * case the cb does anything that might re-enter via field reads. */
    void (*release_cb)(http_request_t *) = req->release;

    if (release_cb != NULL) {
        req->release = NULL;
        release_cb(req);
        return;
    }

    /* Standalone owner (H1 ecalloc / reactor pecalloc). pefree(_, false)
     * == efree, so ZMM requests free exactly as before. */
    pefree(req, req->persistent);
}

/* Helper: Reset smart_str with buffer reuse if possible */
static inline void smart_str_reset_or_free(smart_str *str)
{
    if (can_reuse_string_buffer(str->s)) {
        /* Only we own it - reuse buffer! */
        ZSTR_LEN(str->s) = 0;
        ZSTR_VAL(str->s)[0] = '\0';
    } else if (str->s) {
        /* Someone else owns it - release and reset */
        smart_str_free(str);
        memset(str, 0, sizeof(smart_str));
    }
}

/* {{{ http_parse_error_to_status / http_parse_error_reason
 *
 * Static mapping from parser-level error codes to RFC-compliant 4xx
 * status + single-line reason phrase. Reason text is also used as the
 * response body (matches envoy/nginx minimalism). All literals live
 * in .rodata.
 */
int http_parse_error_to_status(http_parse_error_t err)
{
    switch (err) {
        case HTTP_PARSE_ERR_URI_TOO_LONG:            return 414;
        case HTTP_PARSE_ERR_HEADER_NAME_TOO_LARGE:   return 431;
        case HTTP_PARSE_ERR_HEADER_VALUE_TOO_LARGE:  return 431;
        case HTTP_PARSE_ERR_HEADERS_TOTAL_TOO_LARGE: return 431;
        case HTTP_PARSE_ERR_TOO_MANY_HEADERS:        return 431;
        case HTTP_PARSE_ERR_BODY_TOO_LARGE:          return 413;
        case HTTP_PARSE_ERR_BAD_HEADER:              return 400;
        case HTTP_PARSE_ERR_MALFORMED:               return 400;
        case HTTP_PARSE_ERR_INVALID_CONTENT_LENGTH:  return 400;
        case HTTP_PARSE_ERR_CONFLICTING_HEADERS:     return 400;
        case HTTP_PARSE_ERR_INVALID_HTTP_VERSION:    return 400;
        case HTTP_PARSE_ERR_INVALID_HOST:            return 400;
        case HTTP_PARSE_ERR_BAD_METHOD:              return 405;
        case HTTP_PARSE_ERR_OUT_OF_MEMORY:           return 503;
        case HTTP_PARSE_ERR_SERVICE_UNAVAILABLE:     return 503;
        case HTTP_PARSE_OK:
        default:                                     return 400;
    }
}

const char *http_parse_error_reason(http_parse_error_t err)
{
    switch (err) {
        case HTTP_PARSE_ERR_URI_TOO_LONG:            return "URI Too Long";
        case HTTP_PARSE_ERR_HEADER_NAME_TOO_LARGE:   return "Request Header Fields Too Large";
        case HTTP_PARSE_ERR_HEADER_VALUE_TOO_LARGE:  return "Request Header Fields Too Large";
        case HTTP_PARSE_ERR_HEADERS_TOTAL_TOO_LARGE: return "Request Header Fields Too Large";
        case HTTP_PARSE_ERR_TOO_MANY_HEADERS:        return "Request Header Fields Too Large";
        case HTTP_PARSE_ERR_BODY_TOO_LARGE:          return "Content Too Large";
        case HTTP_PARSE_ERR_BAD_HEADER:              return "Bad Request";
        case HTTP_PARSE_ERR_MALFORMED:               return "Bad Request";
        case HTTP_PARSE_ERR_INVALID_CONTENT_LENGTH:  return "Bad Request";
        case HTTP_PARSE_ERR_CONFLICTING_HEADERS:     return "Bad Request";
        case HTTP_PARSE_ERR_INVALID_HTTP_VERSION:    return "Bad Request";
        case HTTP_PARSE_ERR_INVALID_HOST:            return "Bad Request";
        case HTTP_PARSE_ERR_BAD_METHOD:              return "Method Not Allowed";
        case HTTP_PARSE_ERR_OUT_OF_MEMORY:           return "Service Unavailable";
        case HTTP_PARSE_ERR_SERVICE_UNAVAILABLE:     return "Service Unavailable";
        case HTTP_PARSE_OK:
        default:                                     return "Bad Request";
    }
}
/* }}} */

/* Reset parser for reuse with buffer recycling based on refcount */
void http_parser_reset_for_reuse(http1_parser_t *parser)
{
    parser_release_request(parser);
    parser->dispatched = false;

    /* Clear dispatch wiring — new user must re-attach */
    parser->conn = NULL;
    parser->dispatch_cb = NULL;

    /* Reset all builders (with buffer reuse if possible) */
    smart_str_reset_or_free(&parser->uri_builder);
    smart_str_reset_or_free(&parser->body_builder);
    smart_str_reset_or_free(&parser->header_name_builder);
    smart_str_reset_or_free(&parser->header_value_builder);

    /* Reset state */
    parser->in_header_value = false;
    parser->paused = false;
    parser->continue_expected = false;
    parser->body_offset = 0;
    parser->total_headers_size = 0;
    parser->chunk_extensions_size = 0;
    parser->refused_body_bytes = 0;
    parser->parse_error = HTTP_PARSE_OK;

#ifdef HAVE_LLHTTP
    /* Reinitialize llhttp parser */
    llhttp_init(&parser->parser, HTTP_REQUEST, &parser->settings);
    llhttp_set_lenient_version(&parser->parser, 1);
    parser->parser.data = parser;
#endif
}
