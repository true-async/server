/*
  +----------------------------------------------------------------------+
  | Copyright (c) TrueAsync                                              |
  +----------------------------------------------------------------------+
  | Licensed under the Apache License, Version 2.0                       |
  +----------------------------------------------------------------------+
*/

/*
 * Response-side compression plumbing — see header for the public surface.
 *
 * Two consumers, one decision function:
 *   - apply_buffered  : called from http_response_format[/_parts]; rewrites
 *                       smart_str body, mutates headers in place. The
 *                       buffered path knows the body length up-front, so
 *                       the size-threshold check is exact.
 *   - stream wrapper  : on first write() we substitute the installed
 *                       stream_ops with a compressing one. The wrapper's
 *                       append_chunk feeds each chunk through the encoder,
 *                       closes the block with flush() so the client can
 *                       decode it right away, and forwards the result to
 *                       the underlying ops; mark_ended drains finish()
 *                       before delegating.
 *
 * `decide()` is the single source of truth: it reads request headers,
 * response headers, server config, and the opt-out flag, returning
 * GZIP or IDENTITY. Both consumers call it; the buffered path also
 * passes the known body length to bypass the streaming "unknown size"
 * branch.
 */

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif

#include "php.h"
#include "Zend/zend_smart_str.h"
#include "php_http_server.h"
#include "http1/http_parser.h"
#include "compression/http_compression_response.h"
#include "compression/http_compression_negotiate.h"
#include "compression/http_compression_defaults.h"
#include "compression/http_compression_pool.h"

#include <string.h>

/* ----- state struct + accessors -------------------------------------- */

typedef struct {
    http_request_t                   *request;       /* non-owning */
    http_server_config_t             *cfg;           /* holds a reference: a handler
                                                       * cancelled by the teardown of its
                                                       * server answers after the config
                                                       * was let go */

    bool                              no_compression;
    bool                              applied;        /* buffered: body already rewritten */

    /* Streaming wrapper state. Populated by
     * maybe_install_stream_wrapper; NULL on the buffered path. */
    http_encoder_t                   *encoder;
    void                             *wrapper_ctx;        /* ws_ctx_t — owned, freed at teardown */
    bool                              wrapper_installed;
    bool                              wrapper_first_chunk;
    zval                              rollback_vary;
    zval                              rollback_length;
} http_compression_state_t;

/* Cross-TU contract for response-internal accessors. */
#include "http_response_internal.h"
extern smart_str *http_response_get_body_smart_str(zend_object *obj);

static inline http_compression_state_t *state_of(zend_object *obj)
{
    return (http_compression_state_t *)http_response_get_compression_slot(obj);
}

/* ----- header mutation helpers --------------------------------------- */

/* Direct HashTable insertion bypasses the user-facing setHeader guard
 * (which blocks edits after committed=true). That's intentional —
 * compression mutations happen *during* commit. zend_hash_str_update
 * skips the key zend_string allocation (vs. zend_hash_update); only
 * the value needs to be reified. */
static void put_header_string(HashTable *ht, const char *name, size_t name_len,
                              const char *value, size_t value_len)
{
    zval z;
    ZVAL_STR(&z, zend_string_init(value, value_len, 0));
    zend_hash_str_update(ht, name, name_len, &z);
}

static inline void delete_header(HashTable *ht, const char *name, size_t name_len)
{
    zend_hash_str_del(ht, name, name_len);
}

static inline bool has_header(const HashTable *ht, const char *name, size_t name_len)
{
    return zend_hash_str_exists(ht, name, name_len);
}

/* Append "Accept-Encoding" to an existing Vary, or set it fresh. */
static void merge_vary_accept_encoding(HashTable *ht)
{
    static const char V[]    = "vary";
    static const char AE[]   = "Accept-Encoding";
    const size_t      AE_LEN = sizeof(AE) - 1;

    zval *existing = zend_hash_str_find(ht, V, sizeof(V) - 1);

    if (existing == NULL) {
        put_header_string(ht, V, sizeof(V) - 1, AE, AE_LEN);
        return;
    }

    if (EXPECTED(Z_TYPE_P(existing) == IS_STRING)) {
        const char *cur = Z_STRVAL_P(existing);
        const size_t      cl  = Z_STRLEN_P(existing);
        /* Already mentions Accept-Encoding (case-insensitive needle)?
         * Loop bound guarantees no read past the buffer end. */
        if (cl >= AE_LEN) {
            for (size_t i = 0, stop = cl - AE_LEN + 1; i < stop; i++) {
                if (strncasecmp(cur + i, AE, AE_LEN) == 0) return;
            }
        }
        /* Build "<cur>, Accept-Encoding" in one allocation, store it. */
        zend_string *merged = zend_string_alloc(cl + 2 + AE_LEN, 0);
        memcpy(ZSTR_VAL(merged), cur, cl);
        memcpy(ZSTR_VAL(merged) + cl, ", ", 2);
        memcpy(ZSTR_VAL(merged) + cl + 2, AE, AE_LEN);
        ZSTR_VAL(merged)[cl + 2 + AE_LEN] = '\0';
        zval z;
        ZVAL_STR(&z, merged);
        zend_hash_str_update(ht, V, sizeof(V) - 1, &z);
        return;
    }
    /* IS_ARRAY: rare; just add a fresh entry — most clients dedup Vary. */
    if (Z_TYPE_P(existing) == IS_ARRAY) {
        zval z;
        ZVAL_STR(&z, zend_string_init(AE, AE_LEN, 0));
        zend_hash_next_index_insert(Z_ARRVAL_P(existing), &z);
    }
}

static void mutate_headers_for_codec(HashTable *ht, http_codec_id_t codec)
{
    const char *tok = http_compression_codec_token(codec);
    put_header_string(ht, "content-encoding", sizeof("content-encoding") - 1,
                      tok, strlen(tok));
    /* Content-Length is recomputed by emit_headers_block from the new
     * body size on the buffered path; on streaming we don't know it,
     * so we always strip whatever the handler set. */
    delete_header(ht, "content-length", sizeof("content-length") - 1);
    merge_vary_accept_encoding(ht);
}

/* ----- decide() ------------------------------------------------------- */

/* Look up a header value as a string. The H1 parser lowercases keys;
 * H2/H3 pass lowercase via :pseudo handling — case-sensitive lookup
 * suffices. Returns false on absence or non-string entry. */
static bool request_header_value(const http_request_t *req,
                                 const char *lower_name, size_t lower_len,
                                 const char **out_val, size_t *out_len)
{
    if (UNEXPECTED(req == NULL || req->headers == NULL)) return false;
    const zval *zv = zend_hash_str_find(req->headers, lower_name, lower_len);

    if (zv == NULL || Z_TYPE_P(zv) != IS_STRING) return false;
    *out_val = Z_STRVAL_P(zv);
    *out_len = Z_STRLEN_P(zv);
    return true;
}

/* Cheap presence-only check — no zval read, no string copy. */
static inline bool request_has_header(const http_request_t *req,
                                      const char *lower_name, size_t lower_len)
{
    if (UNEXPECTED(req == NULL || req->headers == NULL)) return false;
    return zend_hash_str_exists(req->headers, lower_name, lower_len);
}

/* Read the chosen content-type from the response's headers HT. The
 * dispatch flow lowercases stored keys, so a case-sensitive lookup
 * suffices. Returns 0 when the handler did not set one. */
static size_t response_content_type(const HashTable *resp_headers,
                                    char *buf, size_t buf_cap)
{
    const zval *zv = zend_hash_str_find(resp_headers, "content-type", 12);

    if (zv == NULL || Z_TYPE_P(zv) != IS_STRING) return 0;
    return http_compression_mime_normalize(
        Z_STRVAL_P(zv), Z_STRLEN_P(zv), buf, buf_cap);
}

/* size_hint==0 means "unknown / streaming" — skip the size-threshold
 * check (we'd rather compress and risk a slight overhead than refuse
 * compression on potentially huge streamed bodies). */
static http_codec_id_t decide(http_compression_state_t *st,
                              zend_object *response_obj,
                              size_t size_hint)
{
    if (st == NULL || st->no_compression || st->cfg == NULL ||
        !st->cfg->compression_enabled) {
        return HTTP_CODEC_IDENTITY;
    }

    /* --- request side --- */
    if (http_request_method_is_head(st->request)) {
        return HTTP_CODEC_IDENTITY;
    }
    /* Range responses are sliced; compressing them would corrupt the
     * byte ranges the client asked for. */
    if (request_has_header(st->request, "range", 5)) {
        return HTTP_CODEC_IDENTITY;
    }

    const char *ae_val = NULL; size_t ae_len = 0;
    http_accept_encoding_t ae;

    if (request_header_value(st->request, "accept-encoding", 15, &ae_val, &ae_len)) {
        http_accept_encoding_parse(ae_val, ae_len, &ae);
    } else {
        http_accept_encoding_init_default(&ae);
    }

    http_codec_id_t chosen = http_accept_encoding_select(&ae);
    /* select() may return ZSTD, BROTLI, GZIP, IDENTITY, or COUNT. Anything
     * other than a real encodable codec falls back to identity — the 406
     * path is not in scope here; the dispose code commits identity by
     * default. */
    if (chosen != HTTP_CODEC_GZIP &&
        chosen != HTTP_CODEC_BROTLI &&
        chosen != HTTP_CODEC_ZSTD) {
        return HTTP_CODEC_IDENTITY;
    }

    /* --- response side --- */
    /* One predicate rather than a copy of the list: 205 joined the statuses
     * that carry no content and this test did not move with it, which put
     * Content-Encoding on a 205 with nothing behind it. */
    if (!response_status_carries_body(http_response_get_status(response_obj))) {
        return HTTP_CODEC_IDENTITY;
    }

    HashTable *resp_h = http_response_get_headers(response_obj);

    if (resp_h && has_header(resp_h, "content-encoding", 16)) {
        /* Handler already set its own coding (e.g. precompressed asset).
         * Don't double-encode. */
        return HTTP_CODEC_IDENTITY;
    }

    /* Body-size threshold is exact for buffered, skipped for streaming. */
    if (size_hint > 0 && size_hint < st->cfg->compression_min_size) {
        return HTTP_CODEC_IDENTITY;
    }

    /* MIME whitelist match. No content-type → assume non-text and skip
     * (whitelist semantics: compress only what we explicitly know is safe). */
    char ct_buf[128];
    const size_t ct_len = response_content_type(resp_h, ct_buf, sizeof(ct_buf));

    if (ct_len == 0) {
        return HTTP_CODEC_IDENTITY;
    }

    if (st->cfg->compression_mime_types == NULL ||
        !zend_hash_str_exists(st->cfg->compression_mime_types, ct_buf, ct_len)) {
        return HTTP_CODEC_IDENTITY;
    }

    return chosen;
}

/* Pick the configured level for a codec. Each backend clamps internally,
 * so out-of-range values are still safe — this just keeps the call site
 * codec-agnostic. */
static inline int level_for_codec(const http_server_config_t *cfg,
                                  const http_codec_id_t codec)
{
    switch (codec) {
        case HTTP_CODEC_GZIP:   return (int)cfg->compression_level;
        case HTTP_CODEC_BROTLI: return (int)cfg->brotli_level;
        case HTTP_CODEC_ZSTD:   return (int)cfg->zstd_level;
        default:                return 0;
    }
}

/* ----- attach / free / opt-out --------------------------------------- */

static void compression_state_release_config(http_compression_state_t *st)
{
    if (st->cfg != NULL) {
        OBJ_RELEASE(&st->cfg->std);
        st->cfg = NULL;
    }
}

void http_compression_attach(zend_object *response_obj,
                             http_request_t *request,
                             http_server_config_t *cfg)
{
    if (response_obj == NULL || cfg == NULL) return;

    if (!cfg->compression_enabled) return;

    http_compression_state_t *st = state_of(response_obj);

    if (st == NULL) {
        st = ecalloc(1, sizeof(*st));
        http_response_set_compression_slot(response_obj, st);
    }

    st->request = request;

    if (st->cfg != cfg) {
        GC_ADDREF(&cfg->std);
        compression_state_release_config(st);
        st->cfg = cfg;
    }
}

void http_compression_state_free(zend_object *response_obj)
{
    http_compression_state_t *st = state_of(response_obj);

    if (st == NULL) return;

    if (st->encoder) {
        http_compression_pool_release(st->encoder);
    }

    if (st->wrapper_ctx) {
        efree(st->wrapper_ctx);
    }

    zval_ptr_dtor(&st->rollback_vary);
    zval_ptr_dtor(&st->rollback_length);
    compression_state_release_config(st);
    efree(st);
    http_response_set_compression_slot(response_obj, NULL);
}

void http_compression_mark_no_compression(zend_object *response_obj)
{
    if (response_obj == NULL) return;
    http_compression_state_t *st = state_of(response_obj);

    if (st == NULL) {
        /* Allocate even without attach so the flag persists if attach
         * later discovers an enabled config (rare; safer than dropping). */
        st = ecalloc(1, sizeof(*st));
        http_response_set_compression_slot(response_obj, st);
    }

    st->no_compression = true;
}

/* ----- buffered apply ------------------------------------------------- */

/* Drive enc->vt->write until all input is consumed, appending compressed
 * output to `out` (must already be pre-allocated). Returns HTTP_ENC_OK,
 * or HTTP_ENC_ERROR if the encoder faulted — the caller owns cleanup. */
static http_encoder_status_t encoder_drain_write(http_encoder_t *enc,
                                                 const unsigned char *in,
                                                 size_t in_len, smart_str *out)
{
    size_t fed = 0;

    while (fed < in_len) {
        size_t avail = out->a - ZSTR_LEN(out->s);

        if (UNEXPECTED(avail < 64)) {
            smart_str_alloc(out, 4096, 0);
            avail = out->a - ZSTR_LEN(out->s);
        }

        size_t consumed = 0, produced = 0;
        const http_encoder_status_t s = enc->vt->write(enc,
            in + fed, in_len - fed, &consumed,
            ZSTR_VAL(out->s) + ZSTR_LEN(out->s), avail, &produced);
        ZSTR_LEN(out->s) += produced;
        fed             += consumed;

        if (UNEXPECTED(s == HTTP_ENC_ERROR)) {
            return HTTP_ENC_ERROR;
        }
    }

    return HTTP_ENC_OK;
}

/* Smallest output window an encoder op is offered, and how much `out`
 * grows when less than that is left. A trailer or a flushed block is
 * tens of bytes, so a window this size ends most ops in one pass. */
#define DRAIN_MIN_WINDOW  32
#define DRAIN_GROW_BY     64

typedef http_encoder_status_t (*encoder_out_op_t)(http_encoder_t *enc,
                                                  void *out, size_t out_cap,
                                                  size_t *out_produced);

/* Drive one output-only encoder op (finish or flush) until it answers
 * HTTP_ENC_DONE, appending everything it produces to `out` (must already
 * be pre-allocated). Returns HTTP_ENC_DONE, or HTTP_ENC_ERROR — which
 * also covers an op that asks for more output without having produced
 * anything and without a grown buffer to try again with, since looping
 * on it would never terminate. Caller owns cleanup. */
static http_encoder_status_t encoder_drain_out_op(http_encoder_t *enc,
                                                  encoder_out_op_t op,
                                                  smart_str *out)
{
    for (;;) {
        size_t avail = out->a - ZSTR_LEN(out->s);
        bool   grown = false;

        if (UNEXPECTED(avail < DRAIN_MIN_WINDOW)) {
            smart_str_alloc(out, DRAIN_GROW_BY, 0);
            avail = out->a - ZSTR_LEN(out->s);
            grown = true;
        }

        size_t produced = 0;
        const http_encoder_status_t s = op(enc,
            ZSTR_VAL(out->s) + ZSTR_LEN(out->s), avail, &produced);
        ZSTR_LEN(out->s) += produced;

        if (EXPECTED(s == HTTP_ENC_DONE)) {
            return HTTP_ENC_DONE;
        }

        if (s != HTTP_ENC_NEED_OUTPUT || (produced == 0 && !grown)) {
            return HTTP_ENC_ERROR;
        }
    }
}

/* Append the codec trailer and whatever the encoder still holds. */
static http_encoder_status_t encoder_drain_finish(http_encoder_t *enc,
                                                  smart_str *out)
{
    return encoder_drain_out_op(enc, enc->vt->finish, out);
}

/* Close the current block, leaving the stream open. A codec without a
 * flush slot answers DONE with nothing appended. */
static http_encoder_status_t encoder_drain_flush(http_encoder_t *enc,
                                                 smart_str *out)
{
    if (enc->vt->flush == NULL) {
        return HTTP_ENC_DONE;
    }

    return encoder_drain_out_op(enc, enc->vt->flush, out);
}

void http_compression_apply_buffered(zend_object *response_obj)
{
    http_compression_state_t *st = state_of(response_obj);

    if (st == NULL || st->applied || st->wrapper_installed) {
        /* st->wrapper_installed: streaming path — body not used. */
        return;
    }

    smart_str *body = http_response_get_body_smart_str(response_obj);
    const size_t body_len = (body && body->s) ? ZSTR_LEN(body->s) : 0;

    const http_codec_id_t codec = decide(st, response_obj, body_len);
    st->applied = true;  /* Whether or not we compress, never run twice. */

    if (codec == HTTP_CODEC_IDENTITY || body_len == 0) {
        return;
    }

    const int codec_level = level_for_codec(st->cfg, codec);

    /* One-shot fast path. Backends that ship a stateless compress (currently
     * brotli via BrotliEncoderCompress) skip the streaming Create / Write /
     * Finish / Destroy machinery entirely — no per-response ring buffer
     * alloc, no malloc storm. Closes the brotli encoding gap vs Swoole,
     * which uses the same primitive. Falls through to the streaming path
     * on ERROR (rare: typically only when our pre-sized output overflows
     * on an incompressible payload). */
    const http_encoder_vtable_t *vt_lookup = http_compression_lookup(codec);

    if (vt_lookup != NULL && vt_lookup->compress_oneshot != NULL) {
        /* Worst-case size from the codec (BrotliEncoderMaxCompressedSize:
         * ~input + input/16 + 64). Sizing tighter than this triggers the
         * encoder's internal fallback, which costs a full encode pass for
         * nothing — the very mistake the earlier `body_len + 64` cap made. */
        const size_t oneshot_cap = vt_lookup->max_compressed_size != NULL
            ? vt_lookup->max_compressed_size(body_len)
            : (body_len + (body_len >> 4) + 64);
        smart_str oneshot_out = {0};
        smart_str_alloc(&oneshot_out, oneshot_cap, 0);

        size_t oneshot_produced = 0;
        const http_encoder_status_t s = vt_lookup->compress_oneshot(
            codec_level,
            ZSTR_VAL(body->s), body_len,
            ZSTR_VAL(oneshot_out.s), oneshot_cap, &oneshot_produced);

        if (EXPECTED(s == HTTP_ENC_DONE)) {
            ZSTR_LEN(oneshot_out.s) = oneshot_produced;
            smart_str_0(&oneshot_out);

            smart_str_free(body);
            body->s = oneshot_out.s;
            body->a = oneshot_out.a;

            mutate_headers_for_codec(
                http_response_get_headers(response_obj), codec);
            return;
        }

        smart_str_free(&oneshot_out);
        /* fall through to streaming path */
    }

    http_encoder_t *enc = http_compression_pool_acquire(
        codec, codec_level);

    if (UNEXPECTED(enc == NULL)) return;
    const http_encoder_vtable_t *vt = enc->vt;

    /* Pre-size for zlib's worst case: deflateBound is body_len plus
     * ~body_len/4096 plus a small constant. body_len>>10 + 64 covers it
     * — including the 18-byte gzip header/trailer — in a single
     * allocation even for incompressible payloads, so the NEED_OUTPUT
     * tail-grow below stays a genuine cold path. */
    smart_str out = {0};
    smart_str_alloc(&out, body_len + (body_len >> 10) + 64, 0);

    const unsigned char *in = (const unsigned char *)ZSTR_VAL(body->s);

    /* Encoder may be left in an indeterminate state on error — drop it
     * outright rather than risk poisoning the pool, and keep the
     * original body (identity wins). */
    if (UNEXPECTED(encoder_drain_write(enc, in, body_len, &out) == HTTP_ENC_ERROR)
        || UNEXPECTED(encoder_drain_finish(enc, &out) == HTTP_ENC_ERROR)) {
        vt->destroy(enc);
        smart_str_free(&out);
        return;
    }

    /* Clean exit — return the encoder to the per-thread pool so the
     * next response on this worker skips deflateInit/setup. */
    http_compression_pool_release(enc);
    smart_str_0(&out);

    /* Swap body — release old, transfer ownership of out's zend_string. */
    smart_str_free(body);
    body->s = out.s;
    body->a = out.a;

    mutate_headers_for_codec(http_response_get_headers(response_obj), codec);
}

/* ----- streaming wrapper --------------------------------------------- */

/* Wrapper context. Stored as the stream_ctx of the compressing ops;
 * holds a back-reference to the response (for header mutation on
 * first chunk) and the original ops/ctx we delegate to. */
typedef struct {
    zend_object                      *response_obj;
    const http_response_stream_ops_t *underlying_ops;
    void                             *underlying_ctx;
    http_encoder_t                   *encoder;
    http_codec_id_t                   codec;
    bool                              first_chunk_done;
    bool                              aborted;
} ws_ctx_t;

/* Hand off an accumulated zend_string to the underlying stream ops.
 * One call → one underlying append_chunk → one downstream chunk on the
 * wire. Compared with emitting per-loop slices, this trades a small
 * temporary buffer for fewer protocol-level frames (H2 DATA / chunked
 * size-line). zs is consumed; the underlying owns the refcount. */
static int forward_compressed(ws_ctx_t *w, zend_string *zs, const bool nonblocking)
{
    if (UNEXPECTED(zs == NULL || ZSTR_LEN(zs) == 0)) {
        if (zs) zend_string_release(zs);
        return HTTP_STREAM_APPEND_OK;
    }

    const size_t encoded_len = ZSTR_LEN(zs);
    const int rc = w->underlying_ops->append_chunk(w->underlying_ctx, zs, nonblocking);

    /* The handler's byte count describes the plaintext, and the peer receives
     * this instead, so the access log has to be told which of the two it is
     * reading. */
    if (EXPECTED(rc == HTTP_STREAM_APPEND_OK)) {
        http_response_add_sent_bytes(w->response_obj, encoded_len);
    }

    /* By now the encoder has eaten the chunk and closed a block, so a refusal
     * is not retryable: the same plaintext offered again would be deflated
     * against a window the decoder never saw. A truncated body with a 499 is
     * recoverable; a corrupted stream is not. */
    if (UNEXPECTED(rc == HTTP_STREAM_APPEND_BACKPRESSURE)) {
        if (w->underlying_ops->is_started != NULL
            && !w->underlying_ops->is_started(w->underlying_ctx)) {
            return HTTP_STREAM_APPEND_BACKPRESSURE; /* fresh codec can be discarded */
        }
        return HTTP_STREAM_APPEND_STREAM_DEAD;
    }

    return rc;
}

/* An encoder that answered HTTP_ENC_ERROR is left mid-block and cannot
 * be trusted for another stream, so it is destroyed instead of returning
 * to the per-thread pool — the same call the buffered path makes on its
 * own error branch. The wrapper and the response state both forget it;
 * mark_ended and state_free tolerate the NULL. */
static void drop_faulted_encoder(ws_ctx_t *w)
{
    if (w->encoder == NULL) return;

    http_compression_state_t *st = state_of(w->response_obj);

    if (st != NULL && st->encoder == w->encoder) {
        st->encoder = NULL;
    }

    w->encoder->vt->destroy(w->encoder);
    w->encoder = NULL;
}

static int ws_append_chunk(void *ctx_opaque, zend_string *chunk,
                           const bool nonblocking)
{
    ws_ctx_t *w = (ws_ctx_t *)ctx_opaque;

    /* An earlier chunk faulted the encoder and dropped it. The stream
     * cannot be resumed mid-block, so a handler that caught the 499 and
     * called write() again gets the same refusal rather than a NULL
     * encoder handed to encoder_drain_write. */
    if (UNEXPECTED(w->encoder == NULL || w->aborted)) {
        zend_string_release(chunk);
        return HTTP_STREAM_APPEND_STREAM_DEAD;
    }

    /* Asked before the encoder is fed: the encoder cannot be un-fed, and a
     * closed block would leave the stream one boundary ahead of what the
     * transport actually took. */
    if (nonblocking && w->underlying_ops->sendable != NULL
        && !w->underlying_ops->sendable(w->underlying_ctx)) {
        zend_string_release(chunk);
        return HTTP_STREAM_APPEND_BACKPRESSURE;
    }

    if (UNEXPECTED(!w->first_chunk_done)) {
        if (nonblocking) {
            http_compression_state_t *const st = state_of(w->response_obj);
            HashTable *const ht = http_response_get_headers(w->response_obj);
            zval *prior = zend_hash_str_find(ht, ZEND_STRL("vary"));
            if (prior != NULL) ZVAL_DUP(&st->rollback_vary, prior);
            prior = zend_hash_str_find(ht, ZEND_STRL("content-length"));
            if (prior != NULL) ZVAL_DUP(&st->rollback_length, prior);
        }
        /* Header mutation deferred to first chunk: by now the handler
         * has finalised setHeader/setStatusCode (committed=true was set
         * by HttpResponse::send before we got here), and we know we
         * are actually going to encode at least one byte. */
        mutate_headers_for_codec(
            http_response_get_headers(w->response_obj), w->codec);
        w->first_chunk_done = true;
    }

    /* Accumulate compressed output across all encoder iterations into
     * one zend_string, hand the whole thing to the underlying ops as a
     * single chunk. Avoids one zend_string_init + one append_chunk
     * round-trip per inner pass — relevant for chunked H1 (per-chunk
     * size line + CRLF on the wire) and H2 (one DATA frame per call). */
    const unsigned char *in = (const unsigned char *)ZSTR_VAL(chunk);
    const size_t in_len = ZSTR_LEN(chunk);
    smart_str out = {0};
    /* Pre-size: gzipped text is typically <50% of source. The estimate
     * reduces realloc churn on the common case; the flush below adds a
     * block boundary on top (5 bytes for gzip). */
    smart_str_alloc(&out, in_len + 32, 0);

    /* Encode, then close the block so the client decodes this chunk now
     * rather than at end of stream: handing a chunk to write() is the
     * handler stating that this much is ready to go. An empty chunk
     * skips the flush — a block boundary with no payload behind it
     * costs bytes and tells the client nothing. */
    if (UNEXPECTED(encoder_drain_write(w->encoder, in, in_len, &out) == HTTP_ENC_ERROR)
        || (in_len > 0
            && UNEXPECTED(encoder_drain_flush(w->encoder, &out) == HTTP_ENC_ERROR))) {
        drop_faulted_encoder(w);
        smart_str_free(&out);
        zend_string_release(chunk);
        return HTTP_STREAM_APPEND_STREAM_DEAD;
    }

    zend_string_release(chunk);

    if (out.s == NULL || ZSTR_LEN(out.s) == 0) {
        /* An empty chunk, or a codec whose vtable has no flush slot and
         * is still buffering: nothing to hand downstream. */
        smart_str_free(&out);
        return HTTP_STREAM_APPEND_OK;
    }

    smart_str_0(&out);
    return forward_compressed(w, out.s, nonblocking);  /* transfers ownership */
}

/* A closed codec stream is a claim that the body is whole — the decoder on
 * the other side checks the trailer and says so. Writing one over half a body
 * would forge exactly the assurance the abort exists to withhold, so the
 * encoder is left unfinished; the pool resets it on the next acquire, and
 * state_free returns it either way. */
static bool ws_abort(void *ctx_opaque, const int64_t error_code)
{
    ws_ctx_t *w = (ws_ctx_t *)ctx_opaque;

    if (w->underlying_ops->abort == NULL
        || !w->underlying_ops->abort(w->underlying_ctx, error_code)) {
        return false;
    }

    w->aborted = true;
    return true;
}

static void ws_mark_ended(void *ctx_opaque)
{
    ws_ctx_t *w = (ws_ctx_t *)ctx_opaque;

    if (w->aborted) {
        return;
    }

    /* Drain finish() into the underlying stream. If the handler never
     * sent a single byte we still need to commit headers, encode the
     * empty stream's footer (10-byte gzip header + CRC trailer), and
     * tell the underlying side to terminate. */
    if (UNEXPECTED(!w->first_chunk_done)) {
        mutate_headers_for_codec(
            http_response_get_headers(w->response_obj), w->codec);
        w->first_chunk_done = true;
    }

    /* Same accumulator pattern as append_chunk: build the trailer (and
     * any deflate-buffered bytes finish() emits) into one zend_string
     * and ship as a single underlying chunk. A faulted encoder was
     * already dropped by append_chunk; there is no trailer to write and
     * the stream ends truncated, which is what the client's decoder
     * will report. */
    int forwarded = HTTP_STREAM_APPEND_OK;

    if (w->encoder != NULL) {
        smart_str out = {0};
        smart_str_alloc(&out, 64, 0);
        /* Error mid-finish: forward whatever was produced and still close
         * the underlying stream below. */
        const http_encoder_status_t s = encoder_drain_finish(w->encoder, &out);

        if (out.s != NULL && ZSTR_LEN(out.s) > 0) {
            smart_str_0(&out);
            forwarded = forward_compressed(w, out.s, false);  /* transfers ownership */
        } else {
            smart_str_free(&out);
        }

        /* A trailer that faulted leaves the same indeterminate state as a
         * faulted chunk, so the encoder is dropped here too rather than
         * released to the pool by state_free. */
        if (UNEXPECTED(s == HTTP_ENC_ERROR)) {
            drop_faulted_encoder(w);
        }
    }

    /* The trailer never reached the wire, so the codec stream out there is
     * unfinished and a clean end would claim otherwise. */
    if (UNEXPECTED(forwarded != HTTP_STREAM_APPEND_OK)
        && w->underlying_ops->abort != NULL
        && w->underlying_ops->abort(w->underlying_ctx, -1)) {
        w->aborted = true;
        return;
    }

    w->underlying_ops->mark_ended(w->underlying_ctx);
}

static zend_async_event_t *ws_get_wait_event(void *ctx_opaque)
{
    ws_ctx_t *w = (ws_ctx_t *)ctx_opaque;

    if (w->underlying_ops->get_wait_event == NULL) {
        return NULL;
    }

    return w->underlying_ops->get_wait_event(w->underlying_ctx);
}

static bool ws_wait_writable(void *ctx_opaque, const uint32_t timeout_ms)
{
    ws_ctx_t *w = (ws_ctx_t *)ctx_opaque;

    if (w->underlying_ops->wait_writable == NULL) {
        return true;
    }

    return w->underlying_ops->wait_writable(w->underlying_ctx, timeout_ms);
}

/* The wrapper holds no queue of its own, so both answers come from the
 * transport underneath rather than from the encoder — except once the stream
 * has been failed here, which the transport underneath may not know about when
 * it has no abort of its own. */
static bool ws_sendable(void *ctx_opaque)
{
    const ws_ctx_t *w = (const ws_ctx_t *)ctx_opaque;

    return !w->aborted
           && (w->underlying_ops->sendable == NULL
               || w->underlying_ops->sendable(w->underlying_ctx));
}

static bool ws_is_alive(void *ctx_opaque)
{
    const ws_ctx_t *w = (const ws_ctx_t *)ctx_opaque;

    return !w->aborted
           && (w->underlying_ops->is_alive == NULL
               || w->underlying_ops->is_alive(w->underlying_ctx));
}

static bool ws_is_started(void *ctx)
{
    ws_ctx_t *w = ctx;
    return w->underlying_ops->is_started == NULL
        || w->underlying_ops->is_started(w->underlying_ctx);
}

static const http_response_stream_ops_t compressing_stream_ops = {
    .append_chunk   = ws_append_chunk,
    .sendable       = ws_sendable,
    .is_alive       = ws_is_alive,
    .wait_writable  = ws_wait_writable,
    .mark_ended     = ws_mark_ended,
    .abort          = ws_abort,
    .get_wait_event = ws_get_wait_event,
    .is_started = ws_is_started,
};

void http_compression_maybe_install_stream_wrapper(zend_object *response_obj)
{
    http_compression_state_t *st = state_of(response_obj);

    if (st == NULL || st->wrapper_installed) return;

    /* Streaming path: size unknown → pass 0 to skip the threshold check.
     * decide() only ever returns IDENTITY or one of the encodable codecs,
     * so a single inequality is enough to short-circuit. */
    const http_codec_id_t codec = decide(st, response_obj, 0);

    if (codec == HTTP_CODEC_IDENTITY) return;

    http_encoder_t *enc = http_compression_pool_acquire(
        codec, level_for_codec(st->cfg, codec));

    if (UNEXPECTED(enc == NULL)) return;

    const http_response_stream_ops_t *under_ops =
        http_response_get_stream_ops(response_obj);
    void *under_ctx = http_response_get_stream_ctx(response_obj);

    if (under_ops == NULL) {
        /* No underlying ops to wrap — return the encoder to the pool
         * (it was never used, so its state is still clean). */
        http_compression_pool_release(enc);
        return;
    }

    ws_ctx_t *w = ecalloc(1, sizeof(*w));
    w->response_obj    = response_obj;
    w->underlying_ops  = under_ops;
    w->underlying_ctx  = under_ctx;
    w->encoder         = enc;
    w->codec           = codec;
    w->first_chunk_done = false;

    http_response_replace_stream_ops(response_obj, &compressing_stream_ops, w);

    /* Stash on state for cleanup; encoder destroy on object teardown. */
    st->encoder           = enc;
    st->wrapper_ctx       = w;
    st->wrapper_installed = true;
}

void http_compression_reset_unstarted(zend_object *obj)
{
    http_compression_state_t *st = state_of(obj);
    if (st == NULL || !st->wrapper_installed) return;
    ws_ctx_t *w = st->wrapper_ctx;
    ZEND_ASSERT(w->underlying_ops->is_started == NULL
        || !w->underlying_ops->is_started(w->underlying_ctx));
    if (w->first_chunk_done) {
        HashTable *const ht = http_response_get_headers(obj);
        /* decide() installs a wrapper only in the absence of user encoding. */
        zend_hash_str_del(ht, ZEND_STRL("content-encoding"));
        if (Z_ISUNDEF(st->rollback_vary)) zend_hash_str_del(ht, ZEND_STRL("vary"));
        else {
            zend_hash_str_update(ht, ZEND_STRL("vary"), &st->rollback_vary);
            ZVAL_UNDEF(&st->rollback_vary); /* ownership transferred before next allocation */
        }
        if (Z_ISUNDEF(st->rollback_length)) zend_hash_str_del(ht, ZEND_STRL("content-length"));
        else {
            zend_hash_str_update(ht, ZEND_STRL("content-length"), &st->rollback_length);
            ZVAL_UNDEF(&st->rollback_length);
        }
    }
    http_response_replace_stream_ops(obj, w->underlying_ops, w->underlying_ctx);
    if (st->encoder != NULL) http_compression_pool_release(st->encoder);
    st->encoder = NULL;
    st->wrapper_ctx = NULL;
    st->wrapper_installed = false;
    efree(w);
}
