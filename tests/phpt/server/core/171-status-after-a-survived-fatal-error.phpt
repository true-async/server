--TEST--
HttpServer: a fatal error that the server has survived does not set the exit status
--EXTENSIONS--
true_async_server
true_async
--INI--
memory_limit=32M
--FILE--
<?php
/* The engine sets the status to 255 when it reports the error, and the server went on without setting
 * it back: a script that had stopped its server cleanly ended like one that had crashed. */

require __DIR__ . '/_exit_status.inc';

run_cases([
    'no error' => static fn() => serve(static fn() => null, 'fail_and_go_on'),
    'memory_limit' => static fn() => serve('pass_memory_limit', 'fail_and_go_on'),
    'compile error' => static fn() => serve('fail_to_compile', 'fail_and_go_on'),
    'without request scopes' => static fn() => serve(
        'pass_memory_limit',
        'fail_and_go_on',
        static fn($config) => $config->setRequestScope(false),
    ),
    'three of both kinds' => static fn() => serve(
        static fn($request) => $request->getQueryParam('kind') === 'memory' ? pass_memory_limit() : fail_to_compile(),
        static function (int $port): void {
            foreach (['memory', 'compile', 'memory'] as $kind) {
                echo get($port, "/fail?kind=$kind"), ' ';
            }
        },
    ),
    'event stream' => static fn() => serve(static function ($request, $response): void {
        $response->sseEvent('hello');
        pass_memory_limit();
    }, 'fail_and_go_on'),
    'two servers' => static function (): void {
        serve('pass_memory_limit', 'fail_and_go_on');
        serve('pass_memory_limit', 'fail_and_go_on');
    },
]);
?>
--EXPECT--
no error: 200 200, start() has returned, the script has ended; exit status 0
memory_limit: 500 200, start() has returned, the script has ended; exit status 0, survived
compile error: 500 200, start() has returned, the script has ended; exit status 0, survived
without request scopes: 500 200, start() has returned, the script has ended; exit status 0, survived
three of both kinds: 500 500 500 start() has returned, the script has ended; exit status 0, survived
event stream: 200 200, start() has returned, the script has ended; exit status 0, survived
two servers: 500 200, start() has returned, 500 200, start() has returned, the script has ended; exit status 0, survived
