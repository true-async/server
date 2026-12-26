--TEST--
HttpServer: the exit status that a script sets itself stays when its server survives a fatal error
--EXTENSIONS--
true_async_server
true_async
--INI--
memory_limit=32M
--FILE--
<?php
/* The status set before the error is given back, whoever set it and however late; one set after it
 * counts as in any script. */

require __DIR__ . '/_exit_status.inc';

use function Async\delay;
use function Async\spawn;

function serve_and_survive(): void
{
    serve('pass_memory_limit', 'fail_and_go_on');
}

run_cases([
    'exit(3) after it' => static function (): void {
        serve_and_survive();
        exit(3);
    },
    'exception after it' => static function (): void {
        serve_and_survive();
        throw new Exception('mine');
    },
    'fatal error after it' => static function (): void {
        serve_and_survive();
        pass_memory_limit();
    },
    /* php-async only warns of one after a fatal error that has ended the script. */
    'Future that fails after it' => static function (): void {
        serve_and_survive();
        $GLOBALS['future'] = Async\Future::failed(new Exception('mine'));
    },
    'Future that fails after a compile error' => static function (): void {
        serve('fail_to_compile', 'fail_and_go_on');
        $GLOBALS['future'] = Async\Future::failed(new Exception('mine'));
    },
    'exit(4) in a handler after it' => static fn() => serve(
        static fn($request) => $request->getQueryParam('exit') ? exit(4) : pass_memory_limit(),
        static function (int $port): void {
            echo get($port, '/fail'), ', ';
            get($port, '/fail?exit=1');
        },
    ),
    'exit(5) before it' => static function (): void {
        register_shutdown_function(serve_and_survive(...));
        exit(5);
    },
    'exception before it' => static function (): void {
        register_shutdown_function(serve_and_survive(...));
        throw new Exception('mine');
    },
    /* The handler began before the exit() and fails after it. */
    'exit(3) while the handler runs' => static function (): void {
        $began = false;

        serve(static function () use (&$began): void {
            $began = true;

            try {
                delay(60000);
            } finally {
                pass_memory_limit();
            }
        }, static function (int $port) use (&$began): void {
            spawn(static fn() => get($port, '/fail'));
            until(static function () use (&$began): bool {
                return $began;
            });
            exit(3);
        });
    },
]);
?>
--EXPECT--
exit(3) after it: 500 200, start() has returned, ; exit status 3, survived
exception after it: 500 200, start() has returned, ; exit status 255, survived
fatal error after it: 500 200, start() has returned, ; exit status 255, survived
Future that fails after it: 500 200, start() has returned, the script has ended; exit status 255, survived
Future that fails after a compile error: 500 200, start() has returned, the script has ended; exit status 255, survived
exit(4) in a handler after it: 500, start() has returned, the script has ended; exit status 4, survived
exit(5) before it: 500 200, start() has returned, ; exit status 5, survived
exception before it: 500 200, start() has returned, ; exit status 255, survived
exit(3) while the handler runs: start() has returned, the script has ended; exit status 3, survived
