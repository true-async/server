--TEST--
HttpServer: an error in an output callback that runs when a handler has ended fails that request alone
--EXTENSIONS--
true_async_server
true_async
--INI--
memory_limit=32M
--FILE--
<?php
/* The buffers that a handler leaves open are flushed after it. */

require __DIR__ . '/_exit_status.inc';

$callbacks = [
    'compile error' => 'fail_to_compile',
    'memory_limit' => 'pass_memory_limit',
    'bailout' => 'fail_with_a_bailout',
    'ob_start()' => static fn() => ob_start(),
    'exception' => static fn() => throw new RuntimeException('of the callback'),
];
$cases = [];

foreach ($callbacks as $name => $callback) {
    $cases[$name] = static fn() => serve(static function () use ($callback): void {
        ob_start(static function (string $buffer) use ($callback): string {
            $callback();

            return '';
        });
        echo 'text';
    }, 'fail_and_go_on');
}

foreach (['compile error' => 'fail_to_compile', 'bailout' => 'fail_with_a_bailout'] as $name => $fail) {
    $cases["$name, ob_end_flush() in the handler"] = static fn() => serve(static function () use ($fail): void {
        ob_start(static fn() => $fail());
        echo 'text';
        ob_end_flush();
        echo 'must not go on ';
    }, 'fail_and_go_on');
}

run_cases($cases);
?>
--EXPECT--
compile error: text500 200, start() has returned, the script has ended; exit status 0
memory_limit: text500 200, start() has returned, the script has ended; exit status 0
bailout: 500 200, start() has returned, the script has ended; exit status 0
ob_start(): 500 200, start() has returned, the script has ended; exit status 0
exception: text500 200, start() has returned, the script has ended; exit status 0
compile error, ob_end_flush() in the handler: text500 200, start() has returned, the script has ended; exit status 0, survived
bailout, ob_end_flush() in the handler: 500 200, start() has returned, the script has ended; exit status 0, survived
