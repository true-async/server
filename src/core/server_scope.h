/* Copyright (c) TrueAsync. Licensed under the Apache License, Version 2.0. */
#ifndef TRUE_ASYNC_SERVER_SCOPE_H
#define TRUE_ASYNC_SERVER_SCOPE_H

#include "php.h"
#include "Zend/zend_async_API.h"

/* Makes `server_scope` the last stop of an exception that a coroutine under it did not catch: the
 * scope is not cancelled, nor is anything above it. The exception goes to the first of these:
 *
 *   1. an exception handler on a scope around start(), the nearest first;
 *   2. the handler of set_exception_handler();
 *   3. the log, by http_background_log_uncaught().
 *
 * An exception that a handler of (1) throws itself ends the server. */
void http_server_scope_catch_uncaught(zend_async_scope_t *server_scope);

void http_server_scope_minit(void);
void http_server_scope_mshutdown(void);

#endif /* TRUE_ASYNC_SERVER_SCOPE_H */
