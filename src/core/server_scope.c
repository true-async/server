/* Copyright (c) TrueAsync. Licensed under the Apache License, Version 2.0. */
#ifdef HAVE_CONFIG_H
#include <config.h>
#endif
#include "core/server_scope.h"
#include "php_http_server.h"
#include "zend_closures.h"
#include "zend_exceptions.h"
#include "zend_interfaces.h"

/* Returns whether the handler of set_exception_handler() took the exception. What it throws itself
 * is logged, except its exit(), which stays pending and ends the script. */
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

bool http_server_scope_catch_uncaught(zend_object *scope_object)
{
	zend_internal_function function = {0};
	function.type = ZEND_INTERNAL_FUNCTION;
	function.function_name = zend_string_init(ZEND_STRL("http_server_exception_handler"), 0);
	function.handler = server_scope_exception_handler;

	/* A debug build checks the arguments against arginfo, except for a fake closure. */
	zval handler;
	zend_create_fake_closure(&handler, (zend_function *)&function, NULL, NULL, NULL);
	zend_string_release(function.function_name);

	zend_call_method_with_1_params(scope_object, NULL, NULL, "setexceptionhandler", NULL, &handler);
	zval_ptr_dtor(&handler);

	return EG(exception) == NULL;
}
