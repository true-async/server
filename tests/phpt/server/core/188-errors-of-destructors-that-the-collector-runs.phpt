--TEST--
HttpServer: an error of a destructor that the garbage collector runs is no error of the script
--EXTENSIONS--
true_async_server
true_async
--INI--
memory_limit=32M
--FILE--
<?php
/* The collector has coroutines of its own, and the garbage may be that of any request: the server takes what a destructor
 * throws, as an exception of a request that has ended. */

require __DIR__ . '/_exit_status.inc';

final class Garbage
{
    public ?self $self = null;

    public function __construct(private Closure $fail)
    {
        $this->self = $this;
    }

    public function __destruct()
    {
        ($this->fail)();
    }
}

$cases = [];
$failures = [
    'exception' => static fn() => throw new RuntimeException('of a destructor'),
    'compile error' => fail_to_compile(...),
    'memory_limit' => pass_memory_limit(...),
];

foreach ($failures as $name => $fail) {
    $cases[$name] = static function () use ($fail): void {
        $is_told = false;
        set_exception_handler(static function (Throwable $e) use (&$is_told): void {
            $is_told = true;
            echo 'set_exception_handler() gets ', $e::class, ', ';
        });
        serve(static function () use ($fail): void {
            new Garbage($fail);
            gc_collect_cycles();
        }, static function (int $port) use (&$is_told): void {
            fail_and_go_on($port);
            until(static function () use (&$is_told): bool {
                return $is_told;
            });
            echo get($port, '/'), ', ';
        });
    };
}

run_cases($cases);
?>
--EXPECT--
exception: set_exception_handler() gets RuntimeException, 200 200, 200, start() has returned, the script has ended; exit status 0
compile error: set_exception_handler() gets Error, 200 200, 200, start() has returned, the script has ended; exit status 0
memory_limit: set_exception_handler() gets Error, 200 200, 200, start() has returned, the script has ended; exit status 0
