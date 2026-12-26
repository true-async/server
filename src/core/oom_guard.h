/*
  +----------------------------------------------------------------------+
  | Copyright (c) TrueAsync                                              |
  +----------------------------------------------------------------------+
  | Licensed under the Apache License, Version 2.0                       |
  +----------------------------------------------------------------------+
*/

#ifndef HTTP_OOM_GUARD_H
#define HTTP_OOM_GUARD_H

#include "zend.h"
#include "zend_alloc.h"
#include "zend_globals.h"
#include "zend_globals_macros.h"
#include "zend_exceptions.h"
#include "Zend/zend_async_API.h"
#include "core/bailout_guard.h"
#include "log/http_log.h"

/* A request body is buffered with fallible allocations (femalloc,
 * zend_string_falloc, smart_str_fappendl_ex) so that a body past
 * memory_limit refuses that request alone. Since php-src 3584a98bda0 an
 * allocation past memory_limit does not bail out: a non-fallible one
 * succeeds and queues a delayed error, and one past the hard limit (twice
 * memory_limit by default) ends the process with _exit(137), taking every
 * connection of the worker with it. A fallible one returns NULL instead, but
 * still queues the delayed error in EG(delayed_oom), which the engine raises
 * as a fatal UnwindExit in whichever coroutine runs PHP code next, and which
 * php-async answers by shutting the scheduler down, unless the coroutine is one
 * of a request (ZEND_ASYNC_SCOPE_F_FAILS_ALONE).
 *
 * The scope drops that error when an allocation inside it queued it: the
 * refused allocation did not happen, so no code is owed the fatal. A small
 * non-fallible allocation in the scope (a strdup, the bookkeeping node of a
 * huge block) may have passed memory_limit by its own size; the next
 * allocation past the limit queues the error again. An error already pending
 * when the scope began belongs to the code that caused it and is left in
 * place. */
/* Clears EG(delayed_oom), pending or already reported. zend_mm_oom_info_dtor()
 * does the same, but it is not exported. */
static zend_always_inline void http_oom_drop(void)
{
    zend_oom_info *const oom = &EG(delayed_oom);

    if (oom->message != NULL) {
        zend_string_release(oom->message);
        oom->message = NULL;
    }

    if (oom->filename != NULL) {
        zend_string_release(oom->filename);
        oom->filename = NULL;
    }

    oom->lineno = 0;
    oom->state  = ZEND_OOM_STATE_NONE;
}

/* After a user handler returns: true when it passed memory_limit. The engine
 * has then reported the fatal error and unwound the handler with an exit,
 * and the frames that held the memory are gone. Clears the exit and the error
 * state, so the caller treats the handler as bailed out (500, one request)
 * instead of php-async ending the worker for a memory-limit error left pending
 * in the coroutine.
 *
 * zend_handle_delayed_oom() reports the error through a bailout that it catches
 * itself, so no firewall sees it, and gives back the frame but neither
 * gc_protect nor CG(unclean_shutdown). Both are for a request that is about to
 * end: the first stops the cycle collector, the second makes every generator
 * leak its frame and skip its finally blocks. No snapshot is restored: another
 * handler may have been unwinding when this one began. */
static zend_always_inline bool http_oom_take_handler_fatal(void)
{
    if (EXPECTED(!ZEND_HAS_OOM())) {
        return false;
    }

    /* The script ends by a memory-limit error of its own, which unwinds the handler with a bailout. */
    if (ZEND_ASYNC_CURRENT_COROUTINE != NULL && ZEND_COROUTINE_IS_BAILOUT(ZEND_ASYNC_CURRENT_COROUTINE)) {
        return false;
    }

    if (EG(exception) != NULL && zend_is_unwind_exit(EG(exception))) {
        zend_clear_exception();
    }

    http_oom_drop();
    gc_protect(false);
    CG(unclean_shutdown) = http_bailout_caught;
    return true;
}

typedef struct {
    bool pending_before;
} http_oom_scope_t;

/* Taken immediately before the fallible allocations it covers. */
static zend_always_inline void http_oom_scope_begin(http_oom_scope_t *scope)
{
    scope->pending_before = ZEND_HAS_OOM();
}

/* True when an allocation since http_oom_scope_begin() hit memory_limit:
 * logs the engine's message as a warning to `log` (NULL: nowhere) and drops
 * the delayed error. The caller refuses the request. A huge allocation can
 * return memory and still queue the error (its bookkeeping node is not
 * fallible), so the caller checks this even after a non-NULL result. With an
 * error already pending at begin this answers false: the caller still has
 * the NULL it got. */
static zend_always_inline bool http_oom_scope_end(const http_oom_scope_t *scope,
                                                  http_log_state_t *log)
{
    if (EXPECTED(scope->pending_before || !ZEND_HAS_OOM())) {
        return false;
    }

    const zend_oom_info *const oom = &EG(delayed_oom);

    http_logf_warn(log, "request body refused: %s",
                   oom->message != NULL ? ZSTR_VAL(oom->message) : "memory_limit exhausted");
    http_oom_drop();
    return true;
}

/* Ends a scope around the server's own work: a log line, a response, a read
 * callback. Its allocations past memory_limit have succeeded and the request
 * they serve is answered, so the error is dropped. Left pending it would fail
 * whichever handler runs next, or, when the coroutine finishes first, make
 * php-async end the worker. A destructor that ran in the scope may have been
 * unwound by it, which leaves the exit to clear as well. */
static zend_always_inline void http_oom_scope_forgive(const http_oom_scope_t *scope)
{
    if (EXPECTED(!scope->pending_before)) {
        (void)http_oom_take_handler_fatal();
    }
}

/* Runs a coroutine's dispose handler as the server's own work. */
static zend_always_inline void http_oom_scope_dispose(zend_coroutine_t *coroutine,
                                                      const zend_async_coroutine_dispose dispose)
{
    http_oom_scope_t scope;
    http_oom_scope_begin(&scope);
    dispose(coroutine);
    http_oom_scope_forgive(&scope);
}

#endif /* HTTP_OOM_GUARD_H */
