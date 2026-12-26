--TEST--
HttpServer: after a fatal error of a handler, destructors, generators, user filters and error_reporting are those of a new request
--EXTENSIONS--
true_async_server
true_async
--INI--
memory_limit=32M
--FILE--
<?php
/* A fatal error prepares PHP for the end of the script: no destructor and no finally block of a generator runs any more, a
 * user filter returns nothing, the garbage collector stops. The requests that come next need all of that. */

require __DIR__ . '/_exit_status.inc';

final class Upper extends php_user_filter
{
    public function filter($in, $out, &$consumed, bool $closing): int
    {
        while ($bucket = stream_bucket_make_writeable($in)) {
            $bucket->data = strtoupper($bucket->data);
            $consumed += $bucket->datalen;
            stream_bucket_append($out, $bucket);
        }

        return PSFS_PASS_ON;
    }
}

final class Prints
{
    public function __construct(private string $text) {}

    public function __destruct()
    {
        echo $this->text, ', ';
    }
}

function check_the_engine(): void
{
    $generator = (static function () {
        try {
            yield 1;
        } finally {
            echo 'finally, ';
        }
    })();
    $generator->current();
    unset($generator);

    $file = fopen('php://memory', 'w+');
    stream_filter_append($file, 'upper', STREAM_FILTER_WRITE);
    fwrite($file, 'filter');
    rewind($file);
    echo stream_get_contents($file), ', ';

    unset($GLOBALS['object']);
    echo error_reporting() === E_ALL ? 'E_ALL' : error_reporting(), ', ';
    echo gc_status()['protected'] ? 'no collector, ' : '';
}

function serve_and_check(callable $fail): void
{
    stream_filter_register('upper', 'Upper');
    $GLOBALS['object'] = new Prints('destructor');
    serve(static function ($request) use ($fail): void {
        $request->getQueryParam('check') ? check_the_engine() : $fail();
    }, static function (int $port): void {
        echo get($port, '/fail'), ': ';
        echo get($port, '/fail?check=1'), ', ';
    });
}

run_cases([
    'compile error' => static fn() => serve_and_check('fail_to_compile'),
    'compile error under @' => static fn() => serve_and_check(static function (): void {
        $fail = 'fail_to_compile';
        @$fail();
    }),
    'bailout' => static fn() => serve_and_check('fail_with_a_bailout'),
    'bailout under @' => static fn() => serve_and_check(static function (): void {
        $fail = 'fail_with_a_bailout';
        @$fail();
    }),
    'E_USER_ERROR' => static fn() => serve_and_check(static fn() => trigger_error('mine', E_USER_ERROR)),
    'time limit' => static fn() => serve_and_check(static function (): void {
        set_time_limit(1);

        while (true);
    }),
    'memory_limit' => static fn() => serve_and_check('pass_memory_limit'),
]);
?>
--EXPECT--
compile error: 500: finally, FILTER, destructor, E_ALL, 200, start() has returned, the script has ended; exit status 0, survived
compile error under @: 500: finally, FILTER, destructor, E_ALL, 200, start() has returned, the script has ended; exit status 0, survived
bailout: 500: finally, FILTER, destructor, E_ALL, 200, start() has returned, the script has ended; exit status 0, survived
bailout under @: 500: finally, FILTER, destructor, E_ALL, 200, start() has returned, the script has ended; exit status 0, survived
E_USER_ERROR: 500: finally, FILTER, destructor, E_ALL, 200, start() has returned, the script has ended; exit status 0, survived
time limit: 500: finally, FILTER, destructor, E_ALL, 200, start() has returned, the script has ended; exit status 0, survived
memory_limit: 500: finally, FILTER, destructor, E_ALL, 200, start() has returned, the script has ended; exit status 0, survived
