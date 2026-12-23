/*
  +----------------------------------------------------------------------+
  | Copyright (c) TrueAsync                                              |
  +----------------------------------------------------------------------+
  | Licensed under the Apache License, Version 2.0                       |
  +----------------------------------------------------------------------+
*/

/* URL → filesystem path translation for the static handler.
 *
 * Pure validation: percent-decode + traversal guard + dotfile check
 * + concatenation against the canonical root. The result is a NUL-
 * terminated absolute path that has been syntactically validated; the
 * caller still has to open(2) it (which catches symlinks via O_NOFOLLOW
 * if requested, and TOCTOU is handled by realpath()-on-fd in the FSM
 * later). */

#ifndef TRUE_ASYNC_HTTP_STATIC_PATH_H
#define TRUE_ASYNC_HTTP_STATIC_PATH_H

#include "static/static_handler.h"
#include <stdbool.h>
#include <stddef.h>

typedef enum
{
	HTTP_STATIC_PATH_OK = 0,
	HTTP_STATIC_PATH_BAD_REQUEST = 1, /* 400: malformed encoding, NUL, etc. */
	HTTP_STATIC_PATH_FORBIDDEN = 2,	  /* 403: traversal escapes root, dotfile deny */
	HTTP_STATIC_PATH_HIDE = 3,		  /* matched a hide glob → 404 (or passthrough) */
	HTTP_STATIC_PATH_NO_MATCH = 4,	  /* prefix didn't match this mount */
	HTTP_STATIC_PATH_NOT_A_FILE = 5,  /* on_missing Next only: an empty segment or an
									   * encoded backslash. Well-formed, but no file is
									   * served under it → passthrough. Without Next
									   * such a path is a BAD_REQUEST */
} http_static_path_result_t;

/* Resolve `request_path` against `mount`. On HTTP_STATIC_PATH_OK,
 * `out_buf` (a caller-owned buffer of at least `out_buf_cap` bytes)
 * is populated with a NUL-terminated absolute path inside
 * `mount->root_directory`. `*out_len` carries the byte length, not
 * counting the NUL.
 *
 * The relative remainder (the part of the URL path that landed under
 * the root) is also reported via `*out_relative` / `*out_relative_len`,
 * pointing INTO `out_buf` after `mount->root_directory`. Useful for
 * hide-glob matching and for the index-file directory join. */
http_static_path_result_t
http_static_path_resolve(const http_static_handler_t *mount, const char *request_path,
						 size_t request_path_len, char *out_buf, size_t out_buf_cap,
						 size_t *out_len, const char **out_relative, size_t *out_relative_len);

/* Append `name` to an already-resolved directory path stored in
 * `buf` (with current length `*len`). Returns false on overflow.
 * Used by the index-file resolution loop. */
bool http_static_path_join(char *buf, size_t cap, size_t *len, const char *name, size_t name_len);

/* Longest hide pattern the matcher reads, once a leading or trailing separator
 * is off it. StaticHandler::hide measures the pattern as written against the
 * same number, so it refuses a little sooner than the matcher would stop. */
#define HTTP_STATIC_HIDE_GLOB_MAX 512

// Whether one hide glob covers one mount-relative path, by gitignore's rule:
//
//   *.php        a file of that name at any depth
//   /index.php   that file at the mount root only
//   cache/x      anchored at the mount root, * stopping at each separator
//   cache/       a directory of that name at any depth, and all it holds
//   cache/**     anchored, * crossing separators
//
// A pattern opening with a double star names every directory, and the mount
// root is one of them.
//
// A bare pattern reads the file name, so a directory named like it does not
// drag its contents in — `cache/` says that instead. Case follows the
// platform's own filesystem: a pattern is read case-insensitively on Windows
// and case-sensitively elsewhere. Takes the two strings rather than the mount
// so the rule can be held to a table. Both must be NUL-terminated; a pattern
// longer than HTTP_STATIC_HIDE_GLOB_MAX covers nothing.
bool http_static_hide_glob_matches(const char *glob, const char *relative);

/* Flag for http_static_glob_match: '*' and '?' stop at '/', as FNM_PATHNAME. */
#define HTTP_STATIC_GLOB_PATHNAME 0x01

/* The glob matcher Windows uses in place of fnmatch(3), which it lacks; built
 * on every platform so the unit suite holds it to the POSIX one. Handles '?'
 * (any one character) and '*' (any run), case-insensitively; no brackets and
 * no escapes. Without HTTP_STATIC_GLOB_PATHNAME both cross '/', which is how a
 * caller spells "at any depth". Returns 0 on a match and 1 otherwise, as
 * fnmatch does. Takes time linear in the pattern times the string, whatever
 * the stars. */
int http_static_glob_match(const char *pattern, const char *string, int flags);

/* Returns true when the relative path matches one of the mount's hide globs,
 * by the rule above. */
bool http_static_path_is_hidden(const http_static_handler_t *mount, const char *relative,
								size_t relative_len);

#endif
