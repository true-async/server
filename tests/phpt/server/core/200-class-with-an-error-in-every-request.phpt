--TEST--
HttpServer: every request that declares a class with a fatal error gets the error, and none uses what is left of the class
--EXTENSIONS--
true_async_server
true_async
--INI--
opcache.enable=1
opcache.enable_cli=1
opcache.file_update_protection=0
opcache.revalidate_freq=0
--FILE--
<?php
/* The linking of a class stops half way at the error. The second request linked the rest, which could crash, or got a
 * class that extends it. */

require __DIR__ . '/_exit_status.inc';

interface Shape { public function area(): int; }
abstract class Base { abstract public function area(): int; public function scale(int $by): int { return $by; } }
final class Closed {}

function declare_in_a_function(): void
{
    if (true) {
        class InFunction implements Shape { public function run(): string { return 'ran '; } }
    }
}

$declare = [
    /* This file is one of opcache in each case, eval() is not. */
    'anonymous, in eval()' => [eval('return static fn() => (new class implements Shape { public function run(): string { return "ran "; } })->run();')],
    'anonymous, interface' => [static fn() => (new class implements Shape { public function run(): string { return 'ran '; } })->run()],
    'anonymous, abstract' => [static fn() => (new class extends Base { public function run(): string { return 'ran '; } })->run()],
    'anonymous, signature' => [static fn() => (new class extends Base {
        public function area(): int { return 1; }
        public function scale(string $by): int { return 1; }
        public function run(): string { return 'ran '; }
    })->run()],
    'in a function' => [static fn() => declare_in_a_function(), 'InFunction'],
    'in an if' => [static function (): void {
        if (true) {
            class InIf extends Closed { public function run(): string { return 'ran '; } }
        }
    }, 'InIf'],
    'enum' => [static function (): void {
        if (true) {
            enum InEnum: string implements Shape { case A = 'ran '; public function run(): string { return 'ran '; } }
        }
    }, 'InEnum'],
    'interface' => [static function (): void {
        if (true) {
            interface InInterface extends Shape { public function area(int $of): int; }
        }
    }, 'InInterface'],
];
$cases = [];

foreach ($declare as $name => $declaration) {
    foreach (['' => false, ', opcache' => true] as $suffix => $is_opcache) {
        [$fail, $class] = $declaration + [1 => null];
        $cases[$name . $suffix] = static function () use ($fail, $class, $is_opcache): void {
            $is_opcache || ini_set('opcache.enable', 0);
            serve(static function ($request) use ($fail, $class): void {
                if (!$request->getQueryParam('use')) {
                    try {
                        echo $fail(), 'declared ';
                    } catch (Error $e) {
                        /* A fatal error is not caught: this one is of what was left of the class. */
                        echo 'went on: ', $e->getMessage(), ' ';
                    }

                    return;
                }

                echo class_exists($class) || interface_exists($class) ? 'exists ' : '';

                try {
                    eval("return new class extends $class {};");
                    echo 'extended ';
                } catch (Error $e) {
                    echo $e->getMessage(), ' ';
                }
            }, static function (int $port) use ($class): void {
                echo get($port, '/fail'), ' ', get($port, '/fail'), ' ', get($port, '/fail'), ', ';

                if ($class !== null) {
                    echo get($port, '/fail?use=1'), ' ', get($port, '/fail'), ', ';
                }
            });
        };
    }
}

/* B has an error that shows only after C, which extends it, has been linked for the check. */
foreach (['' => false, ', opcache' => true] as $suffix => $is_opcache) {
    $cases["a class linked with it$suffix"] = static function () use ($is_opcache): void {
        $is_opcache || ini_set('opcache.enable', 0);
        $files = [
            'A' => 'class A { public function m(): B {} }',
            'B' => 'class B extends A { public function m(): X {} }',
            'X' => 'class C extends B { public function run() { return "ran "; } }',
            'C' => 'class C extends B { public function run() { return "ran "; } }',
        ];
        $directory = sys_get_temp_dir() . '/async_server_200_' . getmypid();
        mkdir($directory);

        foreach ($files as $class => $code) {
            file_put_contents("$directory/$class.php", "<?php $code");
        }

        spl_autoload_register(static function (string $class) use ($directory): void {
            require_once "$directory/$class.php";
        });
        serve(static function ($request): void {
            echo $request->getQueryParam('use') ? (new C())->run() : get_class(new B());
        }, static function (int $port) use ($directory): void {
            echo get($port, '/fail'), ' ', get($port, '/fail?use=1'), ' ', get($port, '/fail'), ', repaired ';
            file_put_contents("$directory/B.php", '<?php class B extends A {}');
            touch("$directory/B.php", time() - 100);
            function_exists('opcache_invalidate') && @opcache_invalidate("$directory/B.php", true);
            echo get($port, '/fail'), ' ', get($port, '/fail?use=1'), ', ';
        });
        array_map('unlink', glob("$directory/*"));
        rmdir($directory);
    };
}

run_cases($cases);
?>
--EXPECT--
anonymous, in eval(): 500 500 500, start() has returned, the script has ended; exit status 0, survived
anonymous, in eval(), opcache: 500 500 500, start() has returned, the script has ended; exit status 0, survived
anonymous, interface: 500 500 500, start() has returned, the script has ended; exit status 0, survived
anonymous, interface, opcache: 500 500 500, start() has returned, the script has ended; exit status 0, survived
anonymous, abstract: 500 500 500, start() has returned, the script has ended; exit status 0, survived
anonymous, abstract, opcache: 500 500 500, start() has returned, the script has ended; exit status 0, survived
anonymous, signature: 500 500 500, start() has returned, the script has ended; exit status 0, survived
anonymous, signature, opcache: 500 500 500, start() has returned, the script has ended; exit status 0, survived
in a function: 500 500 500, Class "InFunction" not found 200 500, start() has returned, the script has ended; exit status 0, survived
in a function, opcache: 500 500 500, Class "InFunction" not found 200 500, start() has returned, the script has ended; exit status 0, survived
in an if: 500 500 500, Class "InIf" not found 200 500, start() has returned, the script has ended; exit status 0, survived
in an if, opcache: 500 500 500, Class "InIf" not found 200 500, start() has returned, the script has ended; exit status 0, survived
enum: 500 500 500, Class "InEnum" not found 200 500, start() has returned, the script has ended; exit status 0, survived
enum, opcache: 500 500 500, Class "InEnum" not found 200 500, start() has returned, the script has ended; exit status 0, survived
interface: 500 500 500, Class "InInterface" not found 200 500, start() has returned, the script has ended; exit status 0, survived
interface, opcache: 500 500 500, Class "InInterface" not found 200 500, start() has returned, the script has ended; exit status 0, survived
a class linked with it: 500 500 500, repaired B200 ran 200, start() has returned, the script has ended; exit status 0, survived
a class linked with it, opcache: 500 500 500, repaired B200 ran 200, start() has returned, the script has ended; exit status 0, survived
