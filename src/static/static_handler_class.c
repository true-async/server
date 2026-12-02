/*
  +----------------------------------------------------------------------+
  | Copyright (c) TrueAsync                                              |
  +----------------------------------------------------------------------+
  | Licensed under the Apache License, Version 2.0                       |
  +----------------------------------------------------------------------+
*/

#ifdef HAVE_CONFIG_H
#include <config.h>
#endif

#include "php.h"
#include "zend_exceptions.h"
#include "Zend/zend_enum.h"
#include "Zend/zend_virtual_cwd.h"
#include "Zend/zend_atomic.h"
#include "php_http_server.h"
#include "main/fopen_wrappers.h" /* php_check_open_basedir_ex */
#include "static/static_handler.h"
#include "static/http_static_path.h"  /* HTTP_STATIC_HIDE_GLOB_MAX — the bound hide() holds */
#include "static/http_static_safety.h" /* http_static_path_is_under */

#include <stdint.h>
#include <string.h>
#include <sys/stat.h>

#include "../../stubs/StaticHandler.php_arginfo.h"

zend_class_entry *http_static_handler_ce;
zend_class_entry *http_static_on_missing_ce;
zend_class_entry *http_static_dotfiles_ce;
zend_class_entry *http_static_symlinks_ce;

static zend_object_handlers http_static_handler_object_handlers;

/* Embed the descriptor inside the zend_object so a single PHP object
 * carries both the user-facing handle and the persistent mount config. */
typedef struct
{
	http_static_handler_t mount;
	zend_object std;
} http_static_handler_php_t;

static inline http_static_handler_php_t *http_static_handler_php_from_obj(zend_object *obj)
{
	return (http_static_handler_php_t *)((char *)obj - offsetof(http_static_handler_php_t, std));
}

http_static_handler_t *http_static_handler_from_obj(zend_object *obj)
{
	if (obj == NULL || obj->ce != http_static_handler_ce) {
		return NULL;
	}

	return &http_static_handler_php_from_obj(obj)->mount;
}

#define Z_HTTP_STATIC_HANDLER_P(zv) http_static_handler_from_obj(Z_OBJ_P(zv))

void http_static_handler_lock(http_static_handler_t *handler)
{
	if (handler != NULL) {
		handler->flags |= HTTP_STATIC_FLAG_LOCKED;
	}
}

/* http_static_try_serve is implemented in http_static_serve.c. */

static inline bool handler_check_locked(const http_static_handler_t *mount)
{
	if (UNEXPECTED(mount->flags & HTTP_STATIC_FLAG_LOCKED)) {
		zend_throw_exception(http_server_runtime_exception_ce,
							 "Cannot modify StaticHandler after attachment to HttpServer", 0);
		return true;
	}

	return false;
}

/* Reject prefixes that don't bracket with '/', contain NUL, or
 * collapse to "//" — the dispatch fast path memcmps assuming both
 * the request URL and the prefix are well-formed. */
static bool validate_url_prefix(const zend_string *prefix)
{
	const size_t len = ZSTR_LEN(prefix);
	const char *val = ZSTR_VAL(prefix);

	if (len == 0 || val[0] != '/' || val[len - 1] != '/') {
		zend_throw_exception(http_server_invalid_argument_exception_ce,
							 "StaticHandler url prefix must start and end with '/'", 0);
		return false;
	}

	for (size_t i = 0; i < len; i++) {
		if (val[i] == '\0') {
			zend_throw_exception(http_server_invalid_argument_exception_ce,
								 "StaticHandler url prefix must not contain NUL", 0);
			return false;
		}

		if (i + 1 < len && val[i] == '/' && val[i + 1] == '/') {
			zend_throw_exception(http_server_invalid_argument_exception_ce,
								 "StaticHandler url prefix must not contain '//'", 0);
			return false;
		}
	}

	return true;
}

/* Validate a directory the mount serves from — the root, or a symlink target:
 * absolute, inside open_basedir, exists, is a directory, not a whole volume.
 * Returns its canonical (realpath) form. `what` names it in the error. */
static zend_string *canonicalise_directory(const zend_string *path, const char *what)
{
	if (ZSTR_LEN(path) == 0) {
		zend_throw_exception_ex(http_server_invalid_argument_exception_ce, 0,
								"StaticHandler %s must not be empty", what);
		return NULL;
	}

	if (!http_path_is_cwd_independent(ZSTR_VAL(path), ZSTR_LEN(path))) {
		zend_throw_exception_ex(http_server_invalid_argument_exception_ce, 0,
								"StaticHandler %s must be an absolute path", what);
		return NULL;
	}

	/* A mount rooted outside the operator's boundary would serve from there
	 * on every request, so the root is checked once, here. */
	if (php_check_open_basedir_ex(ZSTR_VAL(path), 0) != 0) {
		zend_throw_exception_ex(http_server_invalid_argument_exception_ce, 0,
								"StaticHandler %s is outside open_basedir: %s",
								what, ZSTR_VAL(path));
		return NULL;
	}

	zend_stat_t sb;

	if (VCWD_STAT(ZSTR_VAL(path), &sb) != 0) {
		zend_throw_exception_ex(http_server_invalid_argument_exception_ce, 0,
								"StaticHandler %s not found: %s", what, ZSTR_VAL(path));
		return NULL;
	}

	if (!S_ISDIR(sb.st_mode)) {
		zend_throw_exception_ex(http_server_invalid_argument_exception_ce, 0,
								"StaticHandler %s is not a directory: %s",
								what, ZSTR_VAL(path));
		return NULL;
	}

	char resolved[MAXPATHLEN];

	if (VCWD_REALPATH(ZSTR_VAL(path), resolved) == NULL) {
		zend_throw_exception_ex(http_server_invalid_argument_exception_ce, 0,
								"StaticHandler %s cannot be canonicalised: %s",
								what, ZSTR_VAL(path));
		return NULL;
	}

	/* Reject root="/" (and "//", which realpath collapses to "/"). The
	 * resolved_under_root check requires `canonical[root_len]` to be
	 * '\0' or '/', which never holds when root is exactly "/" — that
	 * would silently make the mount unusable for every request. Better
	 * to fail loudly at attach time (#15 in TODO_STATIC_HANDLER_REVIEW). */
	const size_t resolved_len = strlen(resolved);

	/* A root that names a whole volume is refused, and not for taste: the
	 * containment check compares canonical[root_len] against a separator, and
	 * for a volume root that position already holds the first character of the
	 * subpath — so every request under such a mount would 404. Failing at
	 * attach says so; failing per request looks like a missing file.
	 *
	 * Windows spells a whole volume more than one way: the plain "C:\\", the
	 * device form "\\.\C:\\", and a UNC share root such as
	 * "\\host\C$\\" — where nothing follows the share name. All three name
	 * a drive, and the last two survive canonicalisation unchanged, so the
	 * containment prefix does match and the drive really would be served. */
	bool resolved_is_volume_root = (resolved_len == 1 && IS_SLASH(resolved[0]));

#ifdef PHP_WIN32
	if (!resolved_is_volume_root && resolved_len == 3
		&& isalpha((unsigned char) resolved[0]) && resolved[1] == ':'
		&& IS_SLASH(resolved[2])) {
		resolved_is_volume_root = true;
	}

	if (!resolved_is_volume_root && IS_UNC_PATH(resolved, resolved_len)) {
		/* Walk past "\\\\", then past the host (or "." / "?" for a device
		 * path) and past the share. Whatever is left is the part that makes
		 * the root narrower than the volume; nothing left means it does not. */
		size_t i = 2;

		while (i < resolved_len && IS_SLASH(resolved[i])) i++;
		while (i < resolved_len && !IS_SLASH(resolved[i])) i++;   /* host */
		while (i < resolved_len && IS_SLASH(resolved[i])) i++;
		while (i < resolved_len && !IS_SLASH(resolved[i])) i++;   /* share */
		while (i < resolved_len && IS_SLASH(resolved[i])) i++;

		resolved_is_volume_root = (i >= resolved_len);
	}
#endif

	if (UNEXPECTED(resolved_is_volume_root)) {
		zend_throw_exception_ex(http_server_invalid_argument_exception_ce, 0,
			"StaticHandler %s must not be a whole volume: %s", what, resolved);
		return NULL;
	}

	return zend_string_init(resolved, resolved_len, 0);
}

static zend_string *canonicalise_root_directory(const zend_string *path)
{
	return canonicalise_directory(path, "root directory");
}

static void symlink_targets_release(http_static_handler_t *mount)
{
	if (mount->symlink_targets == NULL) {
		return;
	}

	for (size_t i = 0; i < mount->symlink_target_count; i++) {
		zend_string_release(mount->symlink_targets[i]);
	}

	efree(mount->symlink_targets);
	mount->symlink_targets = NULL;
	mount->symlink_target_count = 0;
}

void http_static_handler_descriptor_destroy(http_static_handler_t *mount)
{
	if (mount == NULL) {
		return;
	}

	if (mount->url_prefix != NULL) {
		zend_string_release(mount->url_prefix);
		mount->url_prefix = NULL;
	}

	if (mount->root_directory != NULL) {
		zend_string_release(mount->root_directory);
		mount->root_directory = NULL;
	}

	if (mount->cache_control != NULL) {
		zend_string_release(mount->cache_control);
		mount->cache_control = NULL;
	}

	if (mount->index_files != NULL) {
		for (size_t i = 0; i < mount->index_count; i++) {
			zend_string_release(mount->index_files[i]);
		}

		efree(mount->index_files);
		mount->index_files = NULL;
		mount->index_count = 0;
	}

	if (mount->hide_globs != NULL) {
		for (size_t i = 0; i < mount->hide_count; i++) {
			zend_string_release(mount->hide_globs[i]);
		}

		efree(mount->hide_globs);
		mount->hide_globs = NULL;
		mount->hide_count = 0;
	}

	symlink_targets_release(mount);

	if (mount->extra_headers != NULL) {
		zend_hash_destroy(mount->extra_headers);
		FREE_HASHTABLE(mount->extra_headers);
		mount->extra_headers = NULL;
	}

	if (mount->mime_overrides != NULL) {
		zend_hash_destroy(mount->mime_overrides);
		FREE_HASHTABLE(mount->mime_overrides);
		mount->mime_overrides = NULL;
	}
}

/* === Persistent shared snapshot ====================================== */

/* Wrapper allocated in pemalloc; the embedded http_static_handler_t is
 * the public handle (first member, cast-compatible). */
typedef struct
{
	http_static_handler_t mount; /* MUST be first — pointer cast */
	zend_atomic_int ref_count;
} http_static_handler_shared_t;

static inline http_static_handler_shared_t *shared_from_mount(http_static_handler_t *mount)
{
	/* mount is the first member, so the addresses coincide. */
	return (http_static_handler_shared_t *)mount;
}

/* Destructor for persistent HashTable string values. ZVAL_PTR_DTOR goes
 * through rc_dtor_func → zend_string_destroy, which asserts the string
 * is non-persistent. Persistent string values must be released via
 * zend_string_release_ex(s, 1) instead. Used by extra_headers and
 * mime_overrides on the SHARED snapshot side. */
static void persistent_str_zval_dtor(zval *zv)
{
	if (Z_TYPE_P(zv) == IS_STRING) {
		zend_string_release_ex(Z_STR_P(zv), /*persistent*/ 1);
	}
}

static zend_string *zstr_dup_persistent(const zend_string *src)
{
	if (src == NULL || ZSTR_LEN(src) == 0) {
		return NULL;
	}

	return zend_string_init(ZSTR_VAL(src), ZSTR_LEN(src), /*persistent*/ 1);
}

http_static_handler_t *http_static_handler_freeze(const http_static_handler_t *draft)
{
	http_static_handler_shared_t *sh = pecalloc(1, sizeof(*sh), /*persistent*/ 1);
	zend_atomic_int_store(&sh->ref_count, 1);

	http_static_handler_t *m = &sh->mount;

	m->url_prefix = zstr_dup_persistent(draft->url_prefix);
	m->url_prefix_len = (m->url_prefix != NULL) ? ZSTR_LEN(m->url_prefix) : 0;
	m->root_directory = zstr_dup_persistent(draft->root_directory);
	m->cache_control = zstr_dup_persistent(draft->cache_control);

	if (draft->index_count > 0) {
		m->index_files = pemalloc(sizeof(zend_string *) * draft->index_count, 1);
		for (size_t i = 0; i < draft->index_count; i++) {
			m->index_files[i] = zstr_dup_persistent(draft->index_files[i]);
		}

		m->index_count = draft->index_count;
	}

	if (draft->hide_count > 0) {
		m->hide_globs = pemalloc(sizeof(zend_string *) * draft->hide_count, 1);
		for (size_t i = 0; i < draft->hide_count; i++) {
			m->hide_globs[i] = zstr_dup_persistent(draft->hide_globs[i]);
		}

		m->hide_count = draft->hide_count;
	}

	if (draft->symlink_target_count > 0) {
		m->symlink_targets = pemalloc(sizeof(zend_string *) * draft->symlink_target_count, 1);
		for (size_t i = 0; i < draft->symlink_target_count; i++) {
			m->symlink_targets[i] = zstr_dup_persistent(draft->symlink_targets[i]);
		}

		m->symlink_target_count = draft->symlink_target_count;
	}

	if (draft->extra_headers != NULL && zend_hash_num_elements(draft->extra_headers) > 0) {
		m->extra_headers = pemalloc(sizeof(HashTable), 1);
		zend_hash_init(m->extra_headers, zend_hash_num_elements(draft->extra_headers), NULL,
					   persistent_str_zval_dtor, /*persistent*/ 1);
		zend_string *k;
		zval *v;
		ZEND_HASH_MAP_FOREACH_STR_KEY_VAL(draft->extra_headers, k, v)
		{
			if (k == NULL || Z_TYPE_P(v) != IS_STRING) {
				continue;
			}

			zend_string *pk = zstr_dup_persistent(k);
			zval entry;
			ZVAL_STR(&entry, zstr_dup_persistent(Z_STR_P(v)));
			zend_hash_update(m->extra_headers, pk, &entry);
			zend_string_release(pk);
		}

		ZEND_HASH_FOREACH_END();
	}

	if (draft->mime_overrides != NULL && zend_hash_num_elements(draft->mime_overrides) > 0) {
		m->mime_overrides = pemalloc(sizeof(HashTable), 1);
		zend_hash_init(m->mime_overrides, zend_hash_num_elements(draft->mime_overrides), NULL,
					   persistent_str_zval_dtor, /*persistent*/ 1);
		zend_string *k;
		zval *v;
		ZEND_HASH_MAP_FOREACH_STR_KEY_VAL(draft->mime_overrides, k, v)
		{
			if (k == NULL || Z_TYPE_P(v) != IS_STRING) {
				continue;
			}

			zend_string *pk = zstr_dup_persistent(k);
			zval entry;
			ZVAL_STR(&entry, zstr_dup_persistent(Z_STR_P(v)));
			zend_hash_update(m->mime_overrides, pk, &entry);
			zend_string_release(pk);
		}

		ZEND_HASH_FOREACH_END();
	}

	/* Open-file cache config travels with the snapshot. The actual
	 * cache instance lives on the server (per-worker), populated lazily
	 * on first request once mounts are registered. See
	 * http_static_cache_acquire(). */
	m->cache_max_entries = draft->cache_max_entries;
	m->cache_ttl_seconds = draft->cache_ttl_seconds;

	/* Always locked from freeze onwards — the snapshot is read-only. */
	m->flags = draft->flags | HTTP_STATIC_FLAG_LOCKED;

	return m;
}

void http_static_handler_shared_addref(http_static_handler_t *mount)
{
	if (mount == NULL) {
		return;
	}

	zend_atomic_int_fetch_add(&shared_from_mount(mount)->ref_count, 1);
}

void http_static_handler_shared_release(http_static_handler_t *mount)
{
	if (mount == NULL) {
		return;
	}

	http_static_handler_shared_t *sh = shared_from_mount(mount);
	/* fetch_sub returns the prior value. */
	if (zend_atomic_int_fetch_sub(&sh->ref_count, 1) != 1) {
		return;
	}

	/* Last ref — destroy persistent fields. zend_string_release is
	 * persistent-aware via GC_FLAGS_PERSISTENT; for HashTables we must
	 * pefree the struct ourselves (zend_hash_destroy walks values). */
	http_static_handler_t *m = &sh->mount;

	if (m->url_prefix != NULL) {
		zend_string_release(m->url_prefix);
	}

	if (m->root_directory != NULL) {
		zend_string_release(m->root_directory);
	}

	if (m->cache_control != NULL) {
		zend_string_release(m->cache_control);
	}

	if (m->index_files != NULL) {
		for (size_t i = 0; i < m->index_count; i++) {
			if (m->index_files[i] != NULL) {
				zend_string_release(m->index_files[i]);
			}
		}

		pefree(m->index_files, 1);
	}

	if (m->hide_globs != NULL) {
		for (size_t i = 0; i < m->hide_count; i++) {
			if (m->hide_globs[i] != NULL) {
				zend_string_release(m->hide_globs[i]);
			}
		}

		pefree(m->hide_globs, 1);
	}

	if (m->symlink_targets != NULL) {
		for (size_t i = 0; i < m->symlink_target_count; i++) {
			if (m->symlink_targets[i] != NULL) {
				zend_string_release(m->symlink_targets[i]);
			}
		}

		pefree(m->symlink_targets, 1);
	}

	if (m->extra_headers != NULL) {
		zend_hash_destroy(m->extra_headers);
		pefree(m->extra_headers, 1);
	}

	if (m->mime_overrides != NULL) {
		zend_hash_destroy(m->mime_overrides);
		pefree(m->mime_overrides, 1);
	}

	pefree(sh, 1);
}

ZEND_METHOD(TrueAsync_StaticHandler, __construct)
{
	(void)return_value;
	zend_string *url_prefix = NULL;
	zend_string *root_directory = NULL;

	ZEND_PARSE_PARAMETERS_START(2, 2)
	Z_PARAM_STR(url_prefix)
	Z_PARAM_STR(root_directory)
	ZEND_PARSE_PARAMETERS_END();

	http_static_handler_t *mount = Z_HTTP_STATIC_HANDLER_P(ZEND_THIS);

	if (!validate_url_prefix(url_prefix)) {
		return;
	}

	zend_string *root = canonicalise_root_directory(root_directory);

	if (root == NULL) {
		return;
	}

	mount->url_prefix = zend_string_copy(url_prefix);
	mount->url_prefix_len = ZSTR_LEN(url_prefix);
	mount->root_directory = root;

	mount->index_files = emalloc(sizeof(zend_string *));
	mount->index_files[0] = zend_string_init(ZEND_STRL("index.html"), 0);
	mount->index_count = 1;

	mount->flags =
		HTTP_STATIC_FLAG_DOTFILES_DENY | HTTP_STATIC_FLAG_SYMLINKS_REJECT | HTTP_STATIC_FLAG_ETAG;

	/* Open-file cache: opt-in. Default off — on warm-dentry workloads
	 * (typical local-disk asset serving) the realpath / stat / mime
	 * walks already cost only a few microseconds, so the HashTable
	 * lookup overhead would be net-negative. Setters below let the
	 * operator enable it for cold-dentry / large-docroot / NFS-style
	 * workloads where the cache earns its keep. */
	mount->cache_max_entries = 0;
	mount->cache_ttl_seconds = 60;
}

ZEND_METHOD(TrueAsync_StaticHandler, setIndexFiles)
{
	zval *args = NULL;
	uint32_t argc = 0;

	ZEND_PARSE_PARAMETERS_START(0, -1)
	Z_PARAM_VARIADIC('+', args, argc)
	ZEND_PARSE_PARAMETERS_END();

	http_static_handler_t *mount = Z_HTTP_STATIC_HANDLER_P(ZEND_THIS);

	if (handler_check_locked(mount)) {
		return;
	}

	/* Validate up-front so we never half-update the index list. */
	for (uint32_t i = 0; i < argc; i++) {
		if (Z_TYPE(args[i]) != IS_STRING) {
			zend_throw_exception(http_server_invalid_argument_exception_ce,
								 "StaticHandler index files must be strings", 0);
			return;
		}

		const zend_string *s = Z_STR(args[i]);

		if (ZSTR_LEN(s) == 0) {
			zend_throw_exception(http_server_invalid_argument_exception_ce,
								 "StaticHandler index file name must not be empty", 0);
			return;
		}

		if (memchr(ZSTR_VAL(s), '/', ZSTR_LEN(s)) != NULL) {
			zend_throw_exception_ex(http_server_invalid_argument_exception_ce, 0,
									"StaticHandler index file name must not contain '/': %s",
									ZSTR_VAL(s));
			return;
		}
	}

	if (mount->index_files != NULL) {
		for (size_t i = 0; i < mount->index_count; i++) {
			zend_string_release(mount->index_files[i]);
		}

		efree(mount->index_files);
		mount->index_files = NULL;
		mount->index_count = 0;
	}

	if (argc > 0) {
		mount->index_files = emalloc(sizeof(zend_string *) * argc);
		for (uint32_t i = 0; i < argc; i++) {
			mount->index_files[i] = zend_string_copy(Z_STR(args[i]));
		}

		mount->index_count = argc;
	}

	RETURN_OBJ_COPY(Z_OBJ_P(ZEND_THIS));
}

ZEND_METHOD(TrueAsync_StaticHandler, disableIndex)
{
	ZEND_PARSE_PARAMETERS_NONE();
	http_static_handler_t *mount = Z_HTTP_STATIC_HANDLER_P(ZEND_THIS);

	if (handler_check_locked(mount)) {
		return;
	}

	if (mount->index_files != NULL) {
		for (size_t i = 0; i < mount->index_count; i++) {
			zend_string_release(mount->index_files[i]);
		}

		efree(mount->index_files);
		mount->index_files = NULL;
		mount->index_count = 0;
	}

	RETURN_OBJ_COPY(Z_OBJ_P(ZEND_THIS));
}

ZEND_METHOD(TrueAsync_StaticHandler, setOnMissing)
{
	zval *mode_zv = NULL;

	ZEND_PARSE_PARAMETERS_START(1, 1)
	Z_PARAM_OBJECT_OF_CLASS(mode_zv, http_static_on_missing_ce)
	ZEND_PARSE_PARAMETERS_END();

	http_static_handler_t *mount = Z_HTTP_STATIC_HANDLER_P(ZEND_THIS);

	if (handler_check_locked(mount)) {
		return;
	}

	zval *value = zend_enum_fetch_case_value(Z_OBJ_P(mode_zv));
	const zend_long mode = Z_LVAL_P(value);

	if (mode == 1) {
		mount->flags |= HTTP_STATIC_FLAG_ON_MISSING_NEXT;
	} else {
		mount->flags &= ~HTTP_STATIC_FLAG_ON_MISSING_NEXT;
	}

	RETURN_OBJ_COPY(Z_OBJ_P(ZEND_THIS));
}

ZEND_METHOD(TrueAsync_StaticHandler, enablePrecompressed)
{
	zval *args = NULL;
	uint32_t argc = 0;

	ZEND_PARSE_PARAMETERS_START(0, -1)
	Z_PARAM_VARIADIC('+', args, argc)
	ZEND_PARSE_PARAMETERS_END();

	http_static_handler_t *mount = Z_HTTP_STATIC_HANDLER_P(ZEND_THIS);

	if (handler_check_locked(mount)) {
		return;
	}

	uint32_t enabled_bits = 0;
	for (uint32_t i = 0; i < argc; i++) {
		if (Z_TYPE(args[i]) != IS_STRING) {
			zend_throw_exception(http_server_invalid_argument_exception_ce,
								 "StaticHandler precompressed encoding name must be a string", 0);
			return;
		}

		const zend_string *s = Z_STR(args[i]);

		if (zend_string_equals_literal(s, "br")) {
			enabled_bits |= HTTP_STATIC_FLAG_PRECOMP_BR;
		} else if (zend_string_equals_literal(s, "gzip")) {
			enabled_bits |= HTTP_STATIC_FLAG_PRECOMP_GZIP;
		} else if (zend_string_equals_literal(s, "zstd")) {
			enabled_bits |= HTTP_STATIC_FLAG_PRECOMP_ZSTD;
		} else {
			zend_throw_exception_ex(http_server_invalid_argument_exception_ce, 0,
									"StaticHandler unknown precompressed encoding '%s' "
									"(expected one of: br, gzip, zstd)",
									ZSTR_VAL(s));
			return;
		}
	}

	mount->flags |= enabled_bits;

	RETURN_OBJ_COPY(Z_OBJ_P(ZEND_THIS));
}

ZEND_METHOD(TrueAsync_StaticHandler, disablePrecompressed)
{
	ZEND_PARSE_PARAMETERS_NONE();
	http_static_handler_t *mount = Z_HTTP_STATIC_HANDLER_P(ZEND_THIS);

	if (handler_check_locked(mount)) {
		return;
	}

	mount->flags &= ~(HTTP_STATIC_FLAG_PRECOMP_BR | HTTP_STATIC_FLAG_PRECOMP_GZIP |
					  HTTP_STATIC_FLAG_PRECOMP_ZSTD);

	RETURN_OBJ_COPY(Z_OBJ_P(ZEND_THIS));
}

ZEND_METHOD(TrueAsync_StaticHandler, setDotfilePolicy)
{
	zval *policy_zv = NULL;

	ZEND_PARSE_PARAMETERS_START(1, 1)
	Z_PARAM_OBJECT_OF_CLASS(policy_zv, http_static_dotfiles_ce)
	ZEND_PARSE_PARAMETERS_END();

	http_static_handler_t *mount = Z_HTTP_STATIC_HANDLER_P(ZEND_THIS);

	if (handler_check_locked(mount)) {
		return;
	}

	mount->flags &= ~(HTTP_STATIC_FLAG_DOTFILES_DENY | HTTP_STATIC_FLAG_DOTFILES_ALLOW |
					  HTTP_STATIC_FLAG_DOTFILES_IGNORE);

	zval *value = zend_enum_fetch_case_value(Z_OBJ_P(policy_zv));
	switch (Z_LVAL_P(value)) {
	case 0:
		mount->flags |= HTTP_STATIC_FLAG_DOTFILES_DENY;
		break;
	case 1:
		mount->flags |= HTTP_STATIC_FLAG_DOTFILES_ALLOW;
		break;
	case 2:
		mount->flags |= HTTP_STATIC_FLAG_DOTFILES_IGNORE;
		break;
	default:
		mount->flags |= HTTP_STATIC_FLAG_DOTFILES_DENY;
		break;
	}

	RETURN_OBJ_COPY(Z_OBJ_P(ZEND_THIS));
}

ZEND_METHOD(TrueAsync_StaticHandler, setSymlinkPolicy)
{
	zval *policy_zv = NULL;

	ZEND_PARSE_PARAMETERS_START(1, 1)
	Z_PARAM_OBJECT_OF_CLASS(policy_zv, http_static_symlinks_ce)
	ZEND_PARSE_PARAMETERS_END();

	http_static_handler_t *mount = Z_HTTP_STATIC_HANDLER_P(ZEND_THIS);

	if (handler_check_locked(mount)) {
		return;
	}

	mount->flags &= ~(HTTP_STATIC_FLAG_SYMLINKS_REJECT | HTTP_STATIC_FLAG_SYMLINKS_FOLLOW |
					  HTTP_STATIC_FLAG_SYMLINKS_OWNER);

	zval *value = zend_enum_fetch_case_value(Z_OBJ_P(policy_zv));
	switch (Z_LVAL_P(value)) {
	case 0:
		mount->flags |= HTTP_STATIC_FLAG_SYMLINKS_REJECT;
		break;
	case 1:
		mount->flags |= HTTP_STATIC_FLAG_SYMLINKS_FOLLOW;
		break;
	case 2:
		mount->flags |= HTTP_STATIC_FLAG_SYMLINKS_OWNER;
		break;
	default:
		mount->flags |= HTTP_STATIC_FLAG_SYMLINKS_REJECT;
		break;
	}

	RETURN_OBJ_COPY(Z_OBJ_P(ZEND_THIS));
}

ZEND_METHOD(TrueAsync_StaticHandler, setSymlinkTargets)
{
	zval *args = NULL;
	uint32_t argc = 0;

	ZEND_PARSE_PARAMETERS_START(0, -1)
	Z_PARAM_VARIADIC('*', args, argc)
	ZEND_PARSE_PARAMETERS_END();

	http_static_handler_t *mount = Z_HTTP_STATIC_HANDLER_P(ZEND_THIS);

	if (handler_check_locked(mount)) {
		return;
	}

	/* Canonicalise them all before touching the list, so a bad one leaves it as it was. */
	zend_string **targets = argc > 0 ? ecalloc(argc, sizeof(zend_string *)) : NULL;

	for (uint32_t i = 0; i < argc; i++) {
		if (Z_TYPE(args[i]) != IS_STRING) {
			zend_throw_exception(http_server_invalid_argument_exception_ce,
								 "StaticHandler symlink target must be a string", 0);
			goto failure;
		}

		targets[i] = canonicalise_directory(Z_STR(args[i]), "symlink target");

		if (targets[i] == NULL) {
			goto failure;
		}

		/* A target holding the root would reach everything around it: a link in the
		 * root pointing one level up would serve the application's own sources. */
		if (mount->root_directory != NULL
			&& http_static_path_is_under(ZSTR_VAL(mount->root_directory), ZSTR_LEN(mount->root_directory),
										 ZSTR_VAL(targets[i]), ZSTR_LEN(targets[i]))) {
			zend_throw_exception_ex(http_server_invalid_argument_exception_ce, 0,
									"StaticHandler symlink target must not contain the root directory: %s",
									ZSTR_VAL(targets[i]));
			goto failure;
		}
	}

	symlink_targets_release(mount);
	mount->symlink_targets = targets;
	mount->symlink_target_count = argc;

	RETURN_OBJ_COPY(Z_OBJ_P(ZEND_THIS));

failure:
	for (uint32_t i = 0; i < argc; i++) {
		if (targets[i] != NULL) {
			zend_string_release(targets[i]);
		}
	}

	efree(targets);
}

ZEND_METHOD(TrueAsync_StaticHandler, hide)
{
	zval *args = NULL;
	uint32_t argc = 0;

	ZEND_PARSE_PARAMETERS_START(0, -1)
	Z_PARAM_VARIADIC('+', args, argc)
	ZEND_PARSE_PARAMETERS_END();

	http_static_handler_t *mount = Z_HTTP_STATIC_HANDLER_P(ZEND_THIS);

	if (handler_check_locked(mount)) {
		return;
	}

	for (uint32_t i = 0; i < argc; i++) {
		if (Z_TYPE(args[i]) != IS_STRING) {
			zend_throw_exception(http_server_invalid_argument_exception_ce,
								 "StaticHandler hide pattern must be a string", 0);
			return;
		}

		if (Z_STRLEN(args[i]) == 0) {
			zend_throw_exception(http_server_invalid_argument_exception_ce,
								 "StaticHandler hide pattern must not be empty", 0);
			return;
		}

		/* A pattern the matcher cannot read covers nothing, and nothing is the
		 * answer an operator reads as "hidden". Refuse it where it is written. */
		if (Z_STRLEN(args[i]) > HTTP_STATIC_HIDE_GLOB_MAX) {
			zend_throw_exception_ex(http_server_invalid_argument_exception_ce, 0,
									"StaticHandler hide pattern must be at most %d bytes",
									HTTP_STATIC_HIDE_GLOB_MAX);
			return;
		}
	}

	const size_t new_count = mount->hide_count + argc;

	if (new_count > 0) {
		mount->hide_globs = mount->hide_globs
								? erealloc(mount->hide_globs, sizeof(zend_string *) * new_count)
								: emalloc(sizeof(zend_string *) * new_count);
		for (uint32_t i = 0; i < argc; i++) {
			mount->hide_globs[mount->hide_count + i] = zend_string_copy(Z_STR(args[i]));
		}

		mount->hide_count = new_count;
	}

	RETURN_OBJ_COPY(Z_OBJ_P(ZEND_THIS));
}

ZEND_METHOD(TrueAsync_StaticHandler, setEtagEnabled)
{
	bool enabled;

	ZEND_PARSE_PARAMETERS_START(1, 1)
	Z_PARAM_BOOL(enabled)
	ZEND_PARSE_PARAMETERS_END();

	http_static_handler_t *mount = Z_HTTP_STATIC_HANDLER_P(ZEND_THIS);

	if (handler_check_locked(mount)) {
		return;
	}

	if (enabled) {
		mount->flags |= HTTP_STATIC_FLAG_ETAG;
	} else {
		mount->flags &= ~HTTP_STATIC_FLAG_ETAG;
	}

	RETURN_OBJ_COPY(Z_OBJ_P(ZEND_THIS));
}

ZEND_METHOD(TrueAsync_StaticHandler, setOpenFileCache)
{
	zend_long max_entries = 0;
	zend_long ttl_seconds = 60;

	ZEND_PARSE_PARAMETERS_START(1, 2)
	Z_PARAM_LONG(max_entries)
	Z_PARAM_OPTIONAL
	Z_PARAM_LONG(ttl_seconds)
	ZEND_PARSE_PARAMETERS_END();

	http_static_handler_t *mount = Z_HTTP_STATIC_HANDLER_P(ZEND_THIS);

	if (handler_check_locked(mount)) {
		return;
	}

	if (max_entries < 0 || max_entries > INT32_MAX) {
		zend_throw_exception(
			http_server_invalid_argument_exception_ce,
			"StaticHandler::setOpenFileCache(): maxEntries must be between 0 and INT32_MAX", 0);
		return;
	}

	if (ttl_seconds < 0 || ttl_seconds > INT32_MAX) {
		zend_throw_exception(
			http_server_invalid_argument_exception_ce,
			"StaticHandler::setOpenFileCache(): ttlSeconds must be between 0 and INT32_MAX", 0);
		return;
	}

	mount->cache_max_entries = (int32_t)max_entries;
	mount->cache_ttl_seconds = (int32_t)ttl_seconds;

	RETURN_OBJ_COPY(Z_OBJ_P(ZEND_THIS));
}

ZEND_METHOD(TrueAsync_StaticHandler, disableOpenFileCache)
{
	ZEND_PARSE_PARAMETERS_NONE();

	http_static_handler_t *mount = Z_HTTP_STATIC_HANDLER_P(ZEND_THIS);

	if (handler_check_locked(mount)) {
		return;
	}

	mount->cache_max_entries = 0;
	RETURN_OBJ_COPY(Z_OBJ_P(ZEND_THIS));
}

ZEND_METHOD(TrueAsync_StaticHandler, setCacheControl)
{
	zend_string *value = NULL;

	ZEND_PARSE_PARAMETERS_START(1, 1)
	Z_PARAM_STR(value)
	ZEND_PARSE_PARAMETERS_END();

	http_static_handler_t *mount = Z_HTTP_STATIC_HANDLER_P(ZEND_THIS);

	if (handler_check_locked(mount)) {
		return;
	}

	/* Defense-in-depth — the value flows straight onto the wire as
	 * a Cache-Control header, so reject the bytes that would forge a
	 * response split if an operator concatenated user input here. */
	for (size_t i = 0; i < ZSTR_LEN(value); i++) {
		const unsigned char c = (unsigned char)ZSTR_VAL(value)[i];

		if (c == '\r' || c == '\n' || c == '\0') {
			zend_throw_exception(http_server_invalid_argument_exception_ce,
								 "StaticHandler cache-control value contains a control character",
								 0);
			return;
		}
	}

	if (mount->cache_control != NULL) {
		zend_string_release(mount->cache_control);
		mount->cache_control = NULL;
	}

	if (ZSTR_LEN(value) > 0) {
		mount->cache_control = zend_string_copy(value);
	}

	RETURN_OBJ_COPY(Z_OBJ_P(ZEND_THIS));
}

ZEND_METHOD(TrueAsync_StaticHandler, setHeader)
{
	zend_string *name = NULL;
	zend_string *value = NULL;

	ZEND_PARSE_PARAMETERS_START(2, 2)
	Z_PARAM_STR(name)
	Z_PARAM_STR(value)
	ZEND_PARSE_PARAMETERS_END();

	http_static_handler_t *mount = Z_HTTP_STATIC_HANDLER_P(ZEND_THIS);

	if (handler_check_locked(mount)) {
		return;
	}

	if (ZSTR_LEN(name) == 0) {
		zend_throw_exception(http_server_invalid_argument_exception_ce,
							 "StaticHandler header name must not be empty", 0);
		return;
	}
	/* CRLF rejection is the load-bearing check (response splitting);
	 * the rest of RFC 9110 §5.5 token charset is stricter but covered
	 * by upstream parsers. */
	for (size_t i = 0; i < ZSTR_LEN(name); i++) {
		const unsigned char c = (unsigned char)ZSTR_VAL(name)[i];

		if (c < 0x20 || c == 0x7f || c == ':') {
			zend_throw_exception(http_server_invalid_argument_exception_ce,
								 "StaticHandler header name contains an invalid character", 0);
			return;
		}
	}

	for (size_t i = 0; i < ZSTR_LEN(value); i++) {
		const unsigned char c = (unsigned char)ZSTR_VAL(value)[i];

		if (c == '\r' || c == '\n' || c == '\0') {
			zend_throw_exception(http_server_invalid_argument_exception_ce,
								 "StaticHandler header value contains a control character", 0);
			return;
		}
	}

	if (mount->extra_headers == NULL) {
		ALLOC_HASHTABLE(mount->extra_headers);
		zend_hash_init(mount->extra_headers, 4, NULL, ZVAL_PTR_DTOR, 0);
	}

	zend_string *lower = zend_string_tolower(name);
	zval entry;
	ZVAL_STR(&entry, zend_string_copy(value));
	zend_hash_update(mount->extra_headers, lower, &entry);
	zend_string_release(lower);

	RETURN_OBJ_COPY(Z_OBJ_P(ZEND_THIS));
}

ZEND_METHOD(TrueAsync_StaticHandler, setBrowseEnabled)
{
	bool enabled;

	ZEND_PARSE_PARAMETERS_START(1, 1)
	Z_PARAM_BOOL(enabled)
	ZEND_PARSE_PARAMETERS_END();

	http_static_handler_t *mount = Z_HTTP_STATIC_HANDLER_P(ZEND_THIS);

	if (handler_check_locked(mount)) {
		return;
	}

	if (enabled) {
		mount->flags |= HTTP_STATIC_FLAG_BROWSE;
	} else {
		mount->flags &= ~HTTP_STATIC_FLAG_BROWSE;
	}

	RETURN_OBJ_COPY(Z_OBJ_P(ZEND_THIS));
}

ZEND_METHOD(TrueAsync_StaticHandler, setMimeType)
{
	zend_string *extension = NULL;
	zend_string *content_type = NULL;

	ZEND_PARSE_PARAMETERS_START(2, 2)
	Z_PARAM_STR(extension)
	Z_PARAM_STR(content_type)
	ZEND_PARSE_PARAMETERS_END();

	http_static_handler_t *mount = Z_HTTP_STATIC_HANDLER_P(ZEND_THIS);

	if (handler_check_locked(mount)) {
		return;
	}

	if (ZSTR_LEN(extension) == 0) {
		zend_throw_exception(http_server_invalid_argument_exception_ce,
							 "StaticHandler MIME extension must not be empty", 0);
		return;
	}

	if (ZSTR_VAL(extension)[0] == '.') {
		zend_throw_exception(http_server_invalid_argument_exception_ce,
							 "StaticHandler MIME extension must not include the leading '.'", 0);
		return;
	}

	if (ZSTR_LEN(content_type) == 0) {
		zend_throw_exception(http_server_invalid_argument_exception_ce,
							 "StaticHandler content type must not be empty", 0);
		return;
	}

	for (size_t i = 0; i < ZSTR_LEN(content_type); i++) {
		const unsigned char c = (unsigned char)ZSTR_VAL(content_type)[i];

		if (c == '\r' || c == '\n' || c == '\0') {
			zend_throw_exception(http_server_invalid_argument_exception_ce,
								 "StaticHandler content type contains a control character", 0);
			return;
		}
	}

	if (mount->mime_overrides == NULL) {
		ALLOC_HASHTABLE(mount->mime_overrides);
		zend_hash_init(mount->mime_overrides, 4, NULL, ZVAL_PTR_DTOR, 0);
	}

	zend_string *lower_ext = zend_string_tolower(extension);
	zval entry;
	ZVAL_STR(&entry, zend_string_copy(content_type));
	zend_hash_update(mount->mime_overrides, lower_ext, &entry);
	zend_string_release(lower_ext);

	RETURN_OBJ_COPY(Z_OBJ_P(ZEND_THIS));
}

ZEND_METHOD(TrueAsync_StaticHandler, getUrlPrefix)
{
	ZEND_PARSE_PARAMETERS_NONE();
	const http_static_handler_t *mount = Z_HTTP_STATIC_HANDLER_P(ZEND_THIS);

	if (mount->url_prefix == NULL) {
		RETURN_EMPTY_STRING();
	}

	RETURN_STR_COPY(mount->url_prefix);
}

ZEND_METHOD(TrueAsync_StaticHandler, getRootDirectory)
{
	ZEND_PARSE_PARAMETERS_NONE();
	const http_static_handler_t *mount = Z_HTTP_STATIC_HANDLER_P(ZEND_THIS);

	if (mount->root_directory == NULL) {
		RETURN_EMPTY_STRING();
	}

	RETURN_STR_COPY(mount->root_directory);
}

ZEND_METHOD(TrueAsync_StaticHandler, isLocked)
{
	ZEND_PARSE_PARAMETERS_NONE();
	const http_static_handler_t *mount = Z_HTTP_STATIC_HANDLER_P(ZEND_THIS);
	RETURN_BOOL((mount->flags & HTTP_STATIC_FLAG_LOCKED) != 0);
}

/* === Object lifecycle ================================================== */

static zend_object *http_static_handler_create(zend_class_entry *ce)
{
	http_static_handler_php_t *obj = zend_object_alloc(sizeof(*obj), ce);

	/* Zero out the descriptor — every field is a pointer/count/flag and
	 * must start NULL/0. */
	memset(&obj->mount, 0, sizeof(obj->mount));

	zend_object_std_init(&obj->std, ce);
	object_properties_init(&obj->std, ce);
	obj->std.handlers = &http_static_handler_object_handlers;

	return &obj->std;
}

static void http_static_handler_free(zend_object *obj)
{
	http_static_handler_php_t *php_obj = http_static_handler_php_from_obj(obj);
	http_static_handler_descriptor_destroy(&php_obj->mount);
	zend_object_std_dtor(&php_obj->std);
}

void http_static_handler_class_register(void)
{
	http_static_handler_ce = register_class_TrueAsync_StaticHandler();
	http_static_handler_ce->create_object = http_static_handler_create;

	memcpy(&http_static_handler_object_handlers, &std_object_handlers,
		   sizeof(zend_object_handlers));
	http_static_handler_object_handlers.offset = offsetof(http_static_handler_php_t, std);
	http_static_handler_object_handlers.free_obj = http_static_handler_free;
	http_static_handler_object_handlers.clone_obj = NULL;

	http_static_handler_ce->default_object_handlers = &http_static_handler_object_handlers;

	http_static_on_missing_ce = register_class_TrueAsync_StaticOnMissing();
	http_static_dotfiles_ce = register_class_TrueAsync_StaticDotfiles();
	http_static_symlinks_ce = register_class_TrueAsync_StaticSymlinks();
}
