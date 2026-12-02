/*
  +----------------------------------------------------------------------+
  | Copyright (c) TrueAsync                                              |
  +----------------------------------------------------------------------+
  | Licensed under the Apache License, Version 2.0                       |
  +----------------------------------------------------------------------+
*/

/* Path-safety gates for static-handler dispatch.
 *
 * Three checks layered on top of the regular open(2):
 *   - symlink_policy_admits: lstat-walk against mount->flags symlink
 *                             policy (REJECT / OWNER_MATCH / FOLLOW).
 *   - resolved_under_root:   realpath-based prefix check guarding
 *                             against intermediate-symlink escapes.
 *   - try_open_candidate:    open + fstat + lstat re-validation; closes
 *                             the §13d TOCTOU window between the
 *                             policy lstat-walk and the actual open(2).
 *
 * All three operate on `const http_static_handler_t *mount` (read-only
 * mount descriptor). The functions are protocol-agnostic and have no
 * side effects beyond the requested filesystem syscalls. */

#ifndef TRUE_ASYNC_HTTP_STATIC_SAFETY_H
#define TRUE_ASYNC_HTTP_STATIC_SAFETY_H

#include <stdbool.h>
#include <sys/stat.h>
#include "Zend/zend_stream.h"  /* zend_stat_t */

#include "static/static_handler.h"

bool http_static_symlink_policy_admits(const http_static_handler_t *mount, const char *fs_path);

/* True when the canonical `path` resolves under the mount root or under one of
 * its symlink targets (setSymlinkTargets). */
bool http_static_resolved_under_root(const http_static_handler_t *mount, const char *path);

/* True when `path` is `dir` itself or lies under it: `dir` is a prefix of `path`
 * that ends at a separator. Both are canonical; no filesystem access. */
bool http_static_path_is_under(const char *path, size_t path_len, const char *dir, size_t dir_len);

bool http_static_try_open_candidate(const http_static_handler_t *mount, const char *path,
									int *out_fd, zend_stat_t *st);

#endif
