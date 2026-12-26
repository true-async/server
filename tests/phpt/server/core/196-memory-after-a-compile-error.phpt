--TEST--
HttpServer: a request that a compile error has ended keeps no memory
--EXTENSIONS--
true_async_server
true_async
--INI--
memory_limit=32M
--FILE--
<?php
/* As one that the time limit has ended, see core/192. A file with an error fails every request until it is mended. */

require __DIR__ . '/_exit_status.inc';

function fail_with(callable $fail): void
{
    serve(static function () use ($fail): void {
        $data = str_repeat('x', 3 * 1024 * 1024);
        $object = new ArrayObject([$data . 'y']);

        try {
            $fail();
        } catch (Throwable) {
            echo 'caught ';
        }
    }, static function (int $port): void {
        get($port, '/');
        $before = memory_get_usage();

        for ($i = 0; $i < 3; $i++) {
            echo get($port, '/fail'), ' ';
        }

        echo get($port, '/'), memory_get_usage() - $before < 1024 * 1024 ? '' : ' memory is kept', ', ';
        /* The compiler works as before. */
        echo eval('namespace A { use ArrayObject as B; return (static function () { foreach ([1, 2] as $i) { switch ($i) { case 2: return count(new B([1, 2])); } } })(); }'), ', ';
    });
}

$file = __DIR__ . '/196-memory-after-a-compile-error.inc';

/* The class is another one every time, else a second attempt would fail for its name. */
function source(string $code): string
{
    static $i = 0;

    return str_replace('#', (string) ++$i, $code);
}

run_cases([
    'eval()' => static fn() => fail_with(static fn() => eval('namespace A; use B\C; function f() { foreach ([] as $x) { switch ($x) { case 1: break 3; } } }')),
    'include' => static fn() => fail_with(static function () use ($file): void {
        file_put_contents($file, '<?php function g() { break; }');
        include $file;
    }),
    'include_once' => static fn() => fail_with(static function () use ($file): void {
        $copy = $file . source('#');
        file_put_contents($copy, '<?php function h() { $this = 1; }');
        include_once $copy;
    }),
    'a class twice' => static fn() => fail_with('fail_to_compile'),
    'a function twice' => static fn() => fail_with(static function (): void {
        eval('if (true) { function i() {} }');
        eval('if (true) { function i() {} }');
    }),
    'a method is missing' => static fn() => fail_with(static fn() => eval(source('interface I# { function a(); } class C# implements I# {}'))),
    'an incompatible method' => static fn() => fail_with(static fn() => eval(source('if (true) { class E# extends D# { function a(int $x) {} } } class D# { function a() {} }'))),
]);
?>
--CLEAN--
<?php
@unlink(__DIR__ . '/196-memory-after-a-compile-error.inc');
array_map('unlink', glob(__DIR__ . '/196-memory-after-a-compile-error.inc*'));
?>
--EXPECT--
eval(): 500 500 500 200, 2, start() has returned, the script has ended; exit status 0, survived
include: 500 500 500 200, 2, start() has returned, the script has ended; exit status 0, survived
include_once: 500 500 500 200, 2, start() has returned, the script has ended; exit status 0, survived
a class twice: 500 500 500 200, 2, start() has returned, the script has ended; exit status 0, survived
a function twice: 500 500 500 200, 2, start() has returned, the script has ended; exit status 0, survived
a method is missing: 500 500 500 200, 2, start() has returned, the script has ended; exit status 0, survived
an incompatible method: 500 500 500 200, 2, start() has returned, the script has ended; exit status 0, survived
