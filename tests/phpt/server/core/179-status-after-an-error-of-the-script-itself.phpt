--TEST--
HttpServer: E_USER_ERROR in a handler sets no exit status, and the one of the script stays if set_error_handler() has taken the error
--EXTENSIONS--
true_async_server
true_async
--FILE--
<?php
/* An error that the script takes has not set the status. The handler goes on, and what ends the script
 * later cancels it, or unwinds it with a bailout after a fatal error: the status is not taken back then. */

require __DIR__ . '/_exit_status.inc';

use function Async\delay;
use function Async\spawn;

$fail = static fn() => trigger_error('mine', E_USER_ERROR);

/* The script fails while the handler waits, and set_exception_handler() ends it with $end. */
$end_beside = static function (callable $end) use ($fail): void {
    set_error_handler(static fn() => true);
    set_exception_handler(static function () use ($end): void {
        echo 'set_exception_handler(), ';
        $end();
    });
    $waits = false;
    spawn(serve(...), static function () use ($fail, &$waits): void {
        $fail();
        $waits = true;
        delay(60000);
    }, static fn(int $port) => get($port, '/fail'));
    until(static function () use (&$waits): bool {
        return $waits;
    });
    throw new Exception('of the script');
};

run_cases([
    'nobody takes it' => static fn() => serve($fail, 'fail_and_go_on'),
    'the error handler declines it' => static function () use ($fail): void {
        set_error_handler(static fn() => false);
        serve($fail, 'fail_and_go_on');
    },
    'the error handler takes it' => static function () use ($fail): void {
        set_error_handler(static fn() => true);
        serve($fail, 'fail_and_go_on');
    },
    'the error handler takes it, exit(1) later' => static fn() => $end_beside(static fn() => exit(1)),
    'the error handler takes it, exit(255) later' => static fn() => $end_beside(static fn() => exit(255)),
    'the error handler takes it, a fatal error later' => static fn() => $end_beside('fail_to_compile'),
]);
?>
--EXPECT--
nobody takes it: 500 200, start() has returned, the script has ended; exit status 0, survived
the error handler declines it: 500 200, start() has returned, the script has ended; exit status 0, survived
the error handler takes it: 200 200, start() has returned, the script has ended; exit status 0
the error handler takes it, exit(1) later: set_exception_handler(), start() has returned, ; exit status 1
the error handler takes it, exit(255) later: set_exception_handler(), start() has returned, ; exit status 255
the error handler takes it, a fatal error later: set_exception_handler(), ; exit status 255, survived
