/*
  +----------------------------------------------------------------------+
  | Copyright (c) TrueAsync                                              |
  +----------------------------------------------------------------------+
  | Licensed under the Apache License, Version 2.0                       |
  +----------------------------------------------------------------------+
*/

#ifndef HTTP_BAILOUT_GUARD_H
#define HTTP_BAILOUT_GUARD_H

#include "php.h"
#include "php_globals.h"
#include "zend.h"
#include "zend_gc.h"
#include "zend_globals.h"
#include "zend_globals_macros.h"
#include "Zend/zend_async_API.h"

/* Engine state that _zend_bailout() changes on its way out and that
 * zend_end_try() does not give back — it restores EG(bailout) and nothing
 * else. Every firewall in this server catches a bailout and then keeps
 * running, because one failed stream must not take the connection and one
 * failed request must not take the worker, so each of them owes this
 * restore.
 *
 * EG(current_execute_data) is cleared before the longjmp. The callback that
 * bailed out runs on the C stack of whichever coroutine is driving the
 * reactor tick, and a coroutine woken inside that same tick returns from its
 * suspend without a context switch — nothing else puts the frame back. An
 * internal method declared `static` resolves that type through
 * EG(current_execute_data), so a null frame turns the return into
 * E_CORE_ERROR and abandons the request mid-response.
 *
 * gc_protect is armed by the same function. Left armed, the cycle collector
 * never runs again in this process. */
typedef struct {
    zend_execute_data *frame;
    bool               gc_protected;
} http_bailout_state_t;

/* Set once a firewall has caught a bailout on this thread. The frames it
 * skipped are never unwound, so CG(unclean_shutdown), which _zend_bailout()
 * raises, stays up from then on. */
#ifdef PHP_WIN32
extern __declspec(thread) bool http_bailout_caught;
#else
extern __thread bool http_bailout_caught;
#endif

/* Snapshot taken immediately before zend_try. Assigned before the SETJMP and
 * never touched inside the block, so it needs no volatile. */
static zend_always_inline void http_bailout_state_save(http_bailout_state_t *state)
{
    state->frame        = EG(current_execute_data);
    state->gc_protected = gc_protected();
}

/* First statement of zend_catch, before anything that reads engine state.
 * Allocates nothing, which is what makes it safe where an emalloc is not. */
static zend_always_inline void http_bailout_state_restore(const http_bailout_state_t *state)
{
    EG(current_execute_data) = state->frame;
    gc_protect(state->gc_protected);
    http_bailout_caught = true;
}

/* What the last fatal error of this thread has replaced: php_error_cb() sets the exit status of the
 * script to 255 when it reports one. Recorded by an error observer (http_server.c). */
typedef struct {
    const zend_coroutine_t *coroutine; /* the one that was running */
    int                     exit_status;
    bool                    is_set;
    bool                    sets_status; /* no error handler of the script could take it */
} http_fatal_error_t;

#ifdef PHP_WIN32
extern __declspec(thread) http_fatal_error_t http_fatal_error;
#else
extern __thread http_fatal_error_t http_fatal_error;
#endif

/* Before a handler runs: an earlier coroutine at the same address may have left a record. */
static zend_always_inline void http_fatal_error_forget(void)
{
    if (http_fatal_error.coroutine == ZEND_ASYNC_CURRENT_COROUTINE) {
        http_fatal_error.is_set = false;
    }
}

/* The server goes on after a fatal error of the current coroutine, so the script has not failed: gives
 * the exit status back. Not when the script is ending and unwinds this coroutine with a bailout: the
 * status is then that of what has ended it. An error that the script's own error handler has taken is
 * recorded too, but it has left the status alone and was not reported: php-async does not mark every
 * coroutine that it unwinds, so the last reported error is checked as well. A memory-limit error that
 * is not dropped ends the script: a bailout, of the time limit say, took its place in the handler. */
static zend_always_inline void http_fatal_error_survived(void)
{
    const zend_coroutine_t *const coroutine = ZEND_ASYNC_CURRENT_COROUTINE;

    if (http_fatal_error.is_set && http_fatal_error.coroutine == coroutine && coroutine != NULL
        && !ZEND_COROUTINE_IS_BAILOUT(coroutine) && EG(exit_status) == 255
        && (PG(last_error_type) & E_FATAL_ERRORS) && !ZEND_HAS_OOM()) {
        http_fatal_error.is_set = false;
        EG(exit_status) = http_fatal_error.exit_status;
    }
}

#endif /* HTTP_BAILOUT_GUARD_H */
