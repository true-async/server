/* Copyright (c) TrueAsync. Licensed under the Apache License, Version 2.0. */
#ifndef TRUE_ASYNC_SERVER_SCOPE_H
#define TRUE_ASYNC_SERVER_SCOPE_H

#include "php.h"

/* Sets the exception handler of the server's Async\Scope, which also takes the exceptions of the
 * request scopes below it: one that a coroutine did not catch goes to set_exception_handler(), else
 * to the log by http_background_log_uncaught(). Returns false with an exception pending. */
bool http_server_scope_catch_uncaught(zend_object *scope_object);

#endif /* TRUE_ASYNC_SERVER_SCOPE_H */
