--TEST--
HttpServer: opcache_compile_file() tells a request that a file does not compile, and the request goes on
--EXTENSIONS--
true_async_server
true_async
--SKIPIF--
<?php
if (!function_exists('opcache_compile_file')) die('skip needs opcache');
?>
--INI--
opcache.enable=1
opcache.enable_cli=1
opcache.file_update_protection=0
--FILE--
<?php
/* It takes the fatal error on purpose. */

require __DIR__ . '/_exit_status.inc';

function check_the_engine(): string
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

    return gc_status()['protected'] ? 'no collector' : 'collector';
}

run_cases([
    'compile error' => static fn() => serve(static function (): void {
        $file = __DIR__ . '/198.' . getmypid() . '.inc';

        foreach (['function broken() { break; }', 'class C extends ArrayObject { public function count(int $x): int { return 1; } }', 'return 1;'] as $code) {
            file_put_contents($file, "<?php $code");
            opcache_invalidate($file, true);
            error_clear_last();
            echo var_export(opcache_compile_file($file), true), ' ';
            echo str_contains(error_get_last()['message'] ?? '', 'could not compile file') ? 'with a warning, ' : ', ';
        }

        unlink($file);
        echo check_the_engine(), ', ';
    }, static function (int $port): void {
        echo get($port, '/fail'), ', ';
        echo get($port, '/fail'), ' ', get($port, '/'), ', ';
    }),
]);
?>
--EXPECT--
compile error: false with a warning, false with a warning, true , finally, collector, 200, false with a warning, false with a warning, true , finally, collector, 200 200, start() has returned, the script has ended; exit status 0
