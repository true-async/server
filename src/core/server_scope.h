/* Copyright (c) TrueAsync. Licensed under the Apache License, Version 2.0. */
#ifndef TRUE_ASYNC_SERVER_SCOPE_H
#define TRUE_ASYNC_SERVER_SCOPE_H

#include "php.h"
#include "Zend/zend_async_API.h"

/* Sets the exception handler of the server's Async\Scope, which also takes the exceptions of the
 * request scopes below it: one that a coroutine did not catch goes to set_exception_handler(), else
 * to the log by http_background_log_uncaught(). Returns false with an exception pending. */
bool http_server_scope_catch_uncaught(zend_object *scope_object);

typedef enum {
	HTTP_SERVER_SCOPE_ENDED,
	HTTP_SERVER_SCOPE_TIMED_OUT,
	HTTP_SERVER_SCOPE_AWAITER_CANCELLED
} http_server_scope_wait_t;

/* Suspends `awaiter` until no coroutine is left in the scopes under `scope`, those of a cancelled scope
 * included, until `timeout_ms` have passed, or until `awaiter` itself is cancelled. A cancellation of
 * `scope` does not end the wait. No exception is left pending. */
http_server_scope_wait_t http_server_scope_await_end(
		zend_async_scope_t *scope, zend_coroutine_t *awaiter, zend_ulong timeout_ms);

/* Cancels what runs in `scope`, which may have been cancelled before: the coroutines that this
 * cancellation let go on, and the requests that began after it. `late_coroutines` adds the other
 * coroutines that began after it, among them what a cancelled handler has started in its finally
 * block. In a graceful shutdown, which cancels every coroutine itself, neither is touched. */
void http_server_scope_cancel(zend_async_scope_t *scope, bool late_coroutines);

#endif /* TRUE_ASYNC_SERVER_SCOPE_H */
