/* Copyright (c) TrueAsync. Licensed under the Apache License, Version 2.0. */
#ifdef HAVE_CONFIG_H
#include <config.h>
#endif
#include "core/server_scope.h"
#include "php_http_server.h"
#include "zend_exceptions.h"

/* Async\Scope does not tell whether it has an exception handler, and offering an exception to a
 * scope without one cancels that scope. The two methods that set a handler are wrapped, therefore,
 * to mark their object: it gets a table of object handlers that differs from that of any other
 * Scope by its address only. Written at MINIT, read-only after it. */
static zif_handler scope_set_exception_handler;
static zif_handler scope_set_child_scope_exception_handler;
static zend_object_handlers handlers_of_scope_with_exception_handler;

static void mark_scope_with_exception_handler(zend_object *scope_object)
{
	const zend_object_handlers *const plain_handlers =
		ZEND_ASYNC_GET_CE(ZEND_ASYNC_CLASS_SCOPE)->default_object_handlers;

	if (EG(exception) == NULL && scope_object->handlers == plain_handlers) {
		scope_object->handlers = &handlers_of_scope_with_exception_handler;
	}
}

static ZEND_NAMED_FUNCTION(set_exception_handler_wrapper)
{
	scope_set_exception_handler(INTERNAL_FUNCTION_PARAM_PASSTHRU);
	mark_scope_with_exception_handler(Z_OBJ_P(ZEND_THIS));
}

static ZEND_NAMED_FUNCTION(set_child_scope_exception_handler_wrapper)
{
	scope_set_child_scope_exception_handler(INTERNAL_FUNCTION_PARAM_PASSTHRU);
	mark_scope_with_exception_handler(Z_OBJ_P(ZEND_THIS));
}

static zend_internal_function *find_scope_method(const char *name, const size_t name_len)
{
	zend_class_entry *const scope_ce = ZEND_ASYNC_GET_CE(ZEND_ASYNC_CLASS_SCOPE);
	zend_function *const method = zend_hash_str_find_ptr(&scope_ce->function_table, name, name_len);

	return method != NULL ? &method->internal_function : NULL;
}

static void wrap_scope_method(const char *name, const size_t name_len, zif_handler *original,
							  const zif_handler wrapper)
{
	zend_internal_function *const method = find_scope_method(name, name_len);

	if (method != NULL) {
		*original = method->handler;
		method->handler = wrapper;
	}
}

static void unwrap_scope_method(const char *name, const size_t name_len, const zif_handler original,
								const zif_handler wrapper)
{
	zend_internal_function *const method = find_scope_method(name, name_len);

	if (method != NULL && method->handler == wrapper) {
		method->handler = original;
	}
}

void http_server_scope_minit(void)
{
	handlers_of_scope_with_exception_handler =
		*ZEND_ASYNC_GET_CE(ZEND_ASYNC_CLASS_SCOPE)->default_object_handlers;

	wrap_scope_method(ZEND_STRL("setexceptionhandler"), &scope_set_exception_handler,
					  set_exception_handler_wrapper);
	wrap_scope_method(ZEND_STRL("setchildscopeexceptionhandler"),
					  &scope_set_child_scope_exception_handler,
					  set_child_scope_exception_handler_wrapper);
}

void http_server_scope_mshutdown(void)
{
	unwrap_scope_method(ZEND_STRL("setexceptionhandler"), scope_set_exception_handler,
						set_exception_handler_wrapper);
	unwrap_scope_method(ZEND_STRL("setchildscopeexceptionhandler"),
						scope_set_child_scope_exception_handler,
						set_child_scope_exception_handler_wrapper);
}

static bool scope_has_exception_handler(const zend_async_scope_t *scope)
{
	return scope->scope_object != NULL &&
		   scope->scope_object->handlers == &handlers_of_scope_with_exception_handler;
}

/* Returns whether the handler of set_exception_handler() took the exception. What it throws itself
 * is logged, except its exit(), which stays pending and ends the script. */
static bool call_user_exception_handler(zend_object *exception)
{
	/* PHP code cannot run in the scheduler, nor over an exception on its way. */
	if (Z_TYPE(EG(user_exception_handler)) == IS_UNDEF || ZEND_ASYNC_IS_SCHEDULER_CONTEXT ||
		EG(exception) != NULL) {
		return false;
	}

	/* zend_user_exception_handler() drops an exit() and an exception of the handler. */
	zval handler, argument, retval;
	ZVAL_COPY(&handler, &EG(user_exception_handler));
	ZVAL_OBJ(&argument, exception);
	ZVAL_UNDEF(&retval);

	const zend_result result = call_user_function(NULL, NULL, &handler, &retval, 1, &argument);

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

	if (thrown != exception) {
		http_background_log_uncaught(thrown);
	}

	OBJ_RELEASE(thrown);

	return false;
}

static bool server_scope_catch_or_cancel(zend_async_scope_t *scope, zend_coroutine_t *coroutine,
										 zend_async_scope_t *from_scope, zend_object *exception,
										 bool transfer_error, const bool is_safely,
										 const bool is_cancellation)
{
	if (is_cancellation || exception == NULL || ZEND_ASYNC_EVENT_IS_BAILOUT(&scope->event)) {
		return HTTP_SERVER_G(scope_catch_or_cancel)(scope, coroutine, from_scope, exception,
													transfer_error, is_safely, is_cancellation);
	}

	zend_async_scope_t *child = scope;

	for (zend_async_scope_t *outer = scope->parent_scope; outer != NULL;
		 outer = outer->parent_scope) {
		if (scope_has_exception_handler(outer)) {
			return outer->catch_or_cancel(outer, coroutine, child, exception, transfer_error,
										  is_safely, false);
		}

		child = outer;
	}

	if (!call_user_exception_handler(exception)) {
		http_background_log_uncaught(exception);
	}

	if (transfer_error) {
		OBJ_RELEASE(exception);
	}

	return true;
}

void http_server_scope_catch_uncaught(zend_async_scope_t *server_scope)
{
	HTTP_SERVER_G(scope_catch_or_cancel) = server_scope->catch_or_cancel;
	server_scope->catch_or_cancel = server_scope_catch_or_cancel;
}
