/* Copyright (c) TrueAsync. Licensed under the Apache License, Version 2.0. */
#ifdef HAVE_CONFIG_H
#include <config.h>
#endif
#include "core/server_scope.h"
#include "core/bailout_guard.h"
#include "php_http_server.h"
#include "zend_closures.h"
#include "zend_exceptions.h"
#include "zend_interfaces.h"

/* Returns whether the handler of set_exception_handler() took the exception. What it throws itself
 * is logged, except its exit(), which is left pending for php-async. */
static bool call_user_exception_handler(zval *exception)
{
	/* PHP code cannot run in the scheduler. */
	if (Z_TYPE(EG(user_exception_handler)) == IS_UNDEF || ZEND_ASYNC_IS_SCHEDULER_CONTEXT) {
		return false;
	}

	/* zend_user_exception_handler() drops an exit() and an exception of the handler. */
	zval handler, retval;
	ZVAL_COPY(&handler, &EG(user_exception_handler));
	ZVAL_UNDEF(&retval);

	const zend_result result = call_user_function(NULL, NULL, &handler, &retval, 1, exception);

	zval_ptr_dtor(&retval);
	zval_ptr_dtor(&handler);

	zend_object *const thrown = EG(exception);

	if (thrown == NULL) {
		return result == SUCCESS;
	}

	if (zend_is_unwind_exit(thrown) || zend_is_graceful_exit(thrown)) {
		return true;
	}

	GC_ADDREF(thrown);
	zend_clear_exception();

	if (thrown != Z_OBJ_P(exception)) {
		http_background_log_uncaught(thrown);
	}

	OBJ_RELEASE(thrown);

	return false;
}

static ZEND_NAMED_FUNCTION(server_scope_exception_handler)
{
	zval *scope, *coroutine, *exception;

	ZEND_PARSE_PARAMETERS_START(3, 3)
	Z_PARAM_OBJECT(scope)
	Z_PARAM_OBJECT(coroutine)
	Z_PARAM_OBJECT(exception)
	ZEND_PARSE_PARAMETERS_END();

	if (!call_user_exception_handler(exception)) {
		http_background_log_uncaught(Z_OBJ_P(exception));
	}
}

static void server_scope_make_closure(zval *closure, const char *name, const size_t name_len, zif_handler handler)
{
	zend_internal_function function = {0};
	function.type = ZEND_INTERNAL_FUNCTION;
	function.function_name = zend_string_init(name, name_len, 0);
	function.handler = handler;

	/* A debug build checks the arguments against arginfo, except for a fake closure. */
	zend_create_fake_closure(closure, (zend_function *)&function, NULL, NULL, NULL);
	zend_string_release(function.function_name);
}

bool http_server_scope_catch_uncaught(zend_object *scope_object)
{
	zval handler;
	server_scope_make_closure(
			&handler, ZEND_STRL("http_server_exception_handler"), server_scope_exception_handler);

	zend_call_method_with_1_params(scope_object, NULL, NULL, "setexceptionhandler", NULL, &handler);
	zval_ptr_dtor(&handler);

	return EG(exception) == NULL;
}

static ZEND_NAMED_FUNCTION(server_scope_ignore_error)
{
}

http_server_scope_wait_t http_server_scope_await_end(
		zend_async_scope_t *scope, zend_coroutine_t *awaiter, const zend_ulong timeout_ms)
{
	zend_async_timer_event_t *const timer = ZEND_ASYNC_NEW_TIMER_EVENT(timeout_ms, false);

	if (UNEXPECTED(timer == NULL)) {
		zend_clear_exception();
		return HTTP_SERVER_SCOPE_TIMED_OUT;
	}

	ZEND_ASYNC_TIMER_SET_REFRESH_CLOCK(timer);

	/* A cancellation of the scope would wake the awaiter if nobody took it here. */
	zval on_error;
	zend_fcall_info fci = empty_fcall_info;
	zend_fcall_info_cache fcc = empty_fcall_info_cache;
	server_scope_make_closure(&on_error, ZEND_STRL("http_server_ignore_error"), server_scope_ignore_error);
	zend_fcall_info_init(&on_error, 0, &fci, &fcc, NULL, NULL);

	/* A timer left armed would keep the event loop from ending after a bailout. */
	volatile bool bailed = false;
	http_bailout_state_t bailout_state;
	http_bailout_state_save(&bailout_state);

	zend_try {
		ZEND_ASYNC_SCOPE_AWAIT_AFTER_CANCELLATION(scope, awaiter, &fci, &fcc, &timer->base);
	} zend_catch {
		http_bailout_state_restore(&bailout_state);
		bailed = true;
		zend_async_waker_clean(awaiter);
	} zend_end_try();

	ZEND_ASYNC_EVENT_RELEASE(&timer->base);

	if (UNEXPECTED(bailed)) {
		zend_bailout();
	}

	zval_ptr_dtor(&on_error);

	if (EG(exception) == NULL) {
		return HTTP_SERVER_SCOPE_ENDED;
	}

	const bool timed_out = EG(exception)->ce == ZEND_ASYNC_GET_CE(ZEND_ASYNC_EXCEPTION_OPERATION_CANCELLED);
	zend_clear_exception();

	return timed_out ? HTTP_SERVER_SCOPE_TIMED_OUT : HTTP_SERVER_SCOPE_AWAITER_CANCELLED;
}

/* The scopes of requests that began after `scope` was cancelled. */
static void server_scope_cancel_late_requests(zend_async_scope_t *scope)
{
	for (uint32_t i = 0; i < scope->scopes.length; i++) {
		zend_async_scope_t *const request_scope = scope->scopes.data[i];

		if (false == ZEND_ASYNC_SCOPE_IS_COMPLETELY_DONE(request_scope)) {
			request_scope->catch_or_cancel(request_scope, NULL, scope, NULL, false, false, true);

			if (EG(exception)) {
				zend_clear_exception();
			}
		}
	}
}

static bool server_scope_contains(const zend_async_scope_t *scope, const zend_coroutine_t *coroutine)
{
	for (const zend_async_scope_t *at = coroutine->scope; at != NULL; at = at->parent_scope) {
		if (at == scope) {
			return true;
		}
	}

	return false;
}

/* The coroutines that began in a scope after it was cancelled. */
static void server_scope_cancel_late_coroutines(const zend_async_scope_t *scope)
{
	zval *current;

	ZEND_HASH_FOREACH_VAL(ZEND_ASYNC_GET_COROUTINES(), current)
	{
		zend_coroutine_t *const coroutine = Z_PTR_P(current);

		if (ZEND_COROUTINE_IS_CANCELLED(coroutine) || ZEND_COROUTINE_IS_FINISHED(coroutine)
			|| false == server_scope_contains(scope, coroutine)) {
			continue;
		}

		ZEND_ASYNC_CANCEL(coroutine, NULL, false);

		if (EG(exception)) {
			zend_clear_exception();
		}
	}
	ZEND_HASH_FOREACH_END();
}

void http_server_scope_cancel(zend_async_scope_t *scope, const bool late_coroutines)
{
	/* Not ZEND_ASYNC_SCOPE_CANCEL(): on a scope that is cancelled already it does nothing, and
	 * Scope::cancel() also reaches the coroutines that a cancellation has let go on. The object is
	 * gone only when its destructor has cancelled the scope. */
	if (EXPECTED(scope->scope_object != NULL)) {
		zend_call_method_with_0_params(scope->scope_object, NULL, NULL, "cancel", NULL);
	} else {
		ZEND_ASYNC_SCOPE_CANCEL(scope, NULL, false, false);
	}

	if (EG(exception)) {
		zend_clear_exception();
	}

	if (ZEND_ASYNC_GRACEFUL_SHUTDOWN) {
		return;
	}

	server_scope_cancel_late_requests(scope);

	if (late_coroutines) {
		server_scope_cancel_late_coroutines(scope);
	}
}
