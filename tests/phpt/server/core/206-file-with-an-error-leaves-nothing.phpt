--TEST--
HttpServer: a file that does not compile leaves nothing in the server, and works as soon as it is mended
--EXTENSIONS--
true_async_server
true_async
--FILE--
<?php
/* The error is at the end, after functions and classes that the compiler has made. */

require __DIR__ . '/_exit_status.inc';

function fail_in(string $code): void
{
    static $number = 0;
    $file = __DIR__ . '/206-file-' . ++$number . '.inc';

    serve(static function () use ($file): void {
        include $file;

        if (first(1) . (new Second())->get() !== 'first 1 second') {
            throw new Exception('Not the code of the file');
        }
    }, static function (int $port) use ($file, $code): void {
        $whole = '<?php function first(int $a): string { return "first $a "; } '
            . 'class Second extends Base206 { public string $p = "second " . PHP_VERSION_ID; function get(): string { return "second"; } } '
            . 'abstract class Base206 { const NAMES = ["one", "two " . PHP_OS]; function other() { return fn() => new class { public $a = [1, 2]; }; } } '
            . 'if (true) { class Third implements Countable { function count(): int { return 3; } } } ';
        file_put_contents($file, $whole . $code);
        get($port, '/fail');
        $before = memory_get_usage();
        $statuses = [];

        for ($i = 0; $i < 50; $i++) {
            $statuses[get($port, '/fail')] = true;
        }

        /* The code of the file takes some 20 KB, and each request keeps less than a tenth of that. */
        $kept = (memory_get_usage() - $before) / 50;
        echo implode(' ', array_keys($statuses)), $kept < 2048 ? ', nothing is kept' : ", $kept bytes are kept";
        echo function_exists('first') || class_exists('Second', false) ? ', declared' : ', not declared', ', ';

        file_put_contents($file, $whole);
        echo get($port, '/fail'), ', ';
    });
}

run_cases([
    'in the script' => static fn() => fail_in('break;'),
    'in a function' => static fn() => fail_in('function last($a) { $b = "text" . $a; $c = function () use ($b) { return [$b]; }; break; }'),
    'in a method' => static fn() => fail_in('class Last { public $a = "text" . PHP_OS; function b() { return $this->a . "b"; } function c(int $a, int $a) {} }'),
    'in a hook' => static fn() => fail_in('class Last { public Countable|string $a { get { return "a"; } set { break; } } }'),
    'in an enum' => static fn() => fail_in('enum Last: string { case A = "a" . "b"; case B; }'),
    'in a closure of an anonymous class' => static fn() => fail_in('$a = new class { function b() { return function () { goto nowhere; }; } };'),
    'a function twice' => static fn() => fail_in('class Fourth {} function f() {} function f() {}'),
    'a child that is not compatible' => static fn() => fail_in('class Fourth { function a(int $a) {} } class Fifth extends Fourth { function a(string $a) {} }'),
]);
?>
--CLEAN--
<?php
array_map('unlink', glob(__DIR__ . '/206-file-*.inc'));
?>
--EXPECT--
in the script: 500, nothing is kept, not declared, 200, start() has returned, the script has ended; exit status 0, survived
in a function: 500, nothing is kept, not declared, 200, start() has returned, the script has ended; exit status 0, survived
in a method: 500, nothing is kept, not declared, 200, start() has returned, the script has ended; exit status 0, survived
in a hook: 500, nothing is kept, not declared, 200, start() has returned, the script has ended; exit status 0, survived
in an enum: 500, nothing is kept, not declared, 200, start() has returned, the script has ended; exit status 0, survived
in a closure of an anonymous class: 500, nothing is kept, not declared, 200, start() has returned, the script has ended; exit status 0, survived
a function twice: 500, nothing is kept, not declared, 200, start() has returned, the script has ended; exit status 0, survived
a child that is not compatible: 500, nothing is kept, not declared, 200, start() has returned, the script has ended; exit status 0, survived
