--TEST--
HttpServer pool: fatal errors in the workers do not set the exit status of the process
--EXTENSIONS--
true_async_server
true_async
--INI--
memory_limit=32M
--FILE--
<?php
require __DIR__ . '/_exit_status.inc';

function serve_with_workers(callable $fail): void
{
    serve($fail, static function (int $port): void {
        until(static fn() => @file_get_contents("http://127.0.0.1:$port/") === 'ok');
        fail_and_go_on($port);
    }, static function ($config): void {
        $functions = __DIR__ . '/_exit_status.inc';
        $config->setWorkers(2)->setBootloader(static function () use ($functions): void {
            require_once $functions;
        });
    });
}

run_cases([
    'memory_limit' => static fn() => serve_with_workers('pass_memory_limit'),
    'compile error' => static fn() => serve_with_workers('fail_to_compile'),
    'exit(3) after it' => static function (): void {
        serve_with_workers('pass_memory_limit');
        exit(3);
    },
]);
?>
--EXPECT--
memory_limit: 500 200, start() has returned, the script has ended; exit status 0, survived
compile error: 500 200, start() has returned, the script has ended; exit status 0, survived
exit(3) after it: 500 200, start() has returned, ; exit status 3, survived
