--TEST--
HttpServer: every request that includes a file with a fatal error gets the error, and the repaired class works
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
/* include_once took the file for included after the first request, and the others went on without it. What a file has
 * declared before the error stays: a file with functions needs a reload() after the repair, so these have a class only. */

require __DIR__ . '/_exit_status.inc';

use function Async\await;
use function Async\delay;
use function Async\spawn;

interface Shape { public function area(int $scale): int; }

const GOOD = '<?php class Square implements Shape { public function area(int $scale): int { return 4; } }';
const BROKEN = [
    'compile error' => ['return 4;', 'break;'],
    'syntax error' => ['return 4;', 'return 4'],
    'incompatible method' => ['area(int $scale)', 'area(string $scale)'],
];

function with_a_broken_file(string $error, callable $include, bool $is_opcache, callable $requests): void
{
    /* It can only be turned off. */
    $is_opcache || ini_set('opcache.enable', 0);
    $file = __DIR__ . '/199.' . getmypid() . '.inc';
    write($file, str_replace(...[...BROKEN[$error], GOOD]));
    serve(static function ($request, $response) use ($include, $file): void {
        try {
            $include($file);
            echo (new Square())->area(1), ' ';
        } catch (ParseError) {
            $response->setStatusCode(501);
        }
    }, static fn(int $port) => $requests($port, $file));
    unlink($file);
}

function write(string $file, string $code): void
{
    file_put_contents($file, $code);
    touch($file, time() - 100);
    function_exists('opcache_invalidate') && @opcache_invalidate($file, true);
}

$includes = [
    'require_once' => static fn(string $file) => require_once $file,
    'include_once' => static fn(string $file) => include_once $file,
    'an autoloader' => static function (string $file): void {
        static $is_registered = false;
        $is_registered || spl_autoload_register(static function (string $class) use ($file): void {
            $class === 'Square' && require_once $file;
        });
        $is_registered = true;
    },
];
$cases = [];

foreach ($includes as $name => $include) {
    foreach (array_keys(BROKEN) as $error) {
        foreach (['' => false, ', opcache' => true] as $suffix => $is_opcache) {
            $cases["$name, $error$suffix"] = static fn() => with_a_broken_file($error, $include, $is_opcache, static function (int $port, string $file): void {
                echo get($port, '/fail'), ' ', get($port, '/fail'), ' ', get($port, '/fail'), ', repaired ';
                write($file, GOOD);
                echo get($port, '/fail'), ' ', get($port, '/fail'), ', ';
            });
        }
    }
}

/* The files that need a file with an error are not included either. */
foreach (['compile error' => 'function broken() { break; }', 'syntax error' => 'function broken( { }'] as $error => $code) {
    $cases["$error in a file that the file includes"] = static function () use ($code): void {
        $file = __DIR__ . '/199.' . getmypid() . '.inc';
        write($file, "<?php require_once '$file.2'; echo 'included ';");
        write("$file.2", "<?php $code");
        serve(static function ($request, $response) use ($file): void {
            try {
                require_once $file;
                echo 'went on ';
            } catch (ParseError) {
                $response->setStatusCode(501);
            }
        }, static function (int $port) use ($file): void {
            echo get($port, '/fail'), ' ', get($port, '/fail'), ', repaired ';
            write("$file.2", '<?php');
            echo get($port, '/fail'), ' ', get($port, '/fail'), ', ';
        });
        unlink($file);
        unlink("$file.2");
    };
    $cases["$error in the file of the parent class"] = static function () use ($code): void {
        $directory = sys_get_temp_dir() . '/async_server_199_' . getmypid();
        mkdir($directory);
        write("$directory/Child.php", '<?php class Child extends Father {}');
        write("$directory/Father.php", "<?php $code");
        spl_autoload_register(static function (string $class) use ($directory): void {
            require_once "$directory/$class.php";
        });
        serve(static function ($request, $response): void {
            try {
                echo get_parent_class(new Child()), ' ';
            } catch (ParseError) {
                $response->setStatusCode(501);
            }
        }, static function (int $port) use ($directory): void {
            echo get($port, '/fail'), ' ', get($port, '/fail'), ', repaired ';
            write("$directory/Father.php", '<?php class Father {}');
            echo get($port, '/fail'), ' ', get($port, '/fail'), ', ';
        });
        array_map('unlink', glob("$directory/*"));
        rmdir($directory);
    };
}

/* The second request waits for the file while the first one runs it, and fails for itself. */
$cases['a request that waits for the file'] = static function (): void {
    $is_waiting = false;
    spl_autoload_register(static function (string $class) use (&$is_waiting): void {
        if ($class === 'Base') {
            $is_waiting = true;
            delay(50);
            eval('class Base { public function area(int $scale): int { return 0; } }');
        }
    });
    $file = __DIR__ . '/199.' . getmypid() . '.inc';
    write($file, '<?php class Square extends Base { public function area(string $scale): int { return 4; } }');
    serve(static function () use ($file): void {
        require_once $file;
        echo 'went on ';
    }, static function (int $port) use (&$is_waiting): void {
        $first = spawn(static fn() => get($port, '/fail'));
        until(static function () use (&$is_waiting): bool { return $is_waiting; });
        $second = get($port, '/fail');
        echo await($first), ' ', $second, ' ', get($port, '/'), ', ';
    });
    unlink($file);
};

/* opcache counts what a new file adds to the tables. */
foreach (['' => false, ', opcache' => true] as $suffix => $is_opcache) {
    $cases["good files between broken ones$suffix"] = static function () use ($is_opcache): void {
        $is_opcache || ini_set('opcache.enable', 0);
        $file = sys_get_temp_dir() . '/async_server_199_' . getmypid();
        spl_autoload_register(static function (string $class): void {
            str_starts_with($class, 'Parent') && eval("class $class { public function area(int \$scale): int { return 0; } }");
        });
        serve(static function () use ($file): void {
            static $i = 0;
            $i++;

            if ($i % 2 === 0) {
                write($file, "<?php function good$i() { return $i; } class Good$i {} return new Good$i;");
                echo get_class(include $file) === "Good$i" && "good$i"() === $i ? '' : 'wrong ';
                return;
            }

            write($file, "<?php function bad$i() {} class Side$i {} class Bad$i extends Parent$i { public function area(string \$scale): int { return 4; } }");
            include $file;
        }, static function (int $port): void {
            $answers = [];

            for ($i = 0; $i < 300; $i++) {
                $status = get($port, '/fail');
                $answers[$status] = ($answers[$status] ?? 0) + 1;
            }

            echo json_encode($answers), ', ';
        });
        unlink($file);
    };
}

run_cases($cases);
?>
--EXPECT--
require_once, compile error: 500 500 500, repaired 4 200 4 200, start() has returned, the script has ended; exit status 0, survived
require_once, compile error, opcache: 500 500 500, repaired 4 200 4 200, start() has returned, the script has ended; exit status 0, survived
require_once, syntax error: 501 501 501, repaired 4 200 4 200, start() has returned, the script has ended; exit status 0
require_once, syntax error, opcache: 501 501 501, repaired 4 200 4 200, start() has returned, the script has ended; exit status 0
require_once, incompatible method: 500 500 500, repaired 4 200 4 200, start() has returned, the script has ended; exit status 0, survived
require_once, incompatible method, opcache: 500 500 500, repaired 4 200 4 200, start() has returned, the script has ended; exit status 0, survived
include_once, compile error: 500 500 500, repaired 4 200 4 200, start() has returned, the script has ended; exit status 0, survived
include_once, compile error, opcache: 500 500 500, repaired 4 200 4 200, start() has returned, the script has ended; exit status 0, survived
include_once, syntax error: 501 501 501, repaired 4 200 4 200, start() has returned, the script has ended; exit status 0
include_once, syntax error, opcache: 501 501 501, repaired 4 200 4 200, start() has returned, the script has ended; exit status 0
include_once, incompatible method: 500 500 500, repaired 4 200 4 200, start() has returned, the script has ended; exit status 0, survived
include_once, incompatible method, opcache: 500 500 500, repaired 4 200 4 200, start() has returned, the script has ended; exit status 0, survived
an autoloader, compile error: 500 500 500, repaired 4 200 4 200, start() has returned, the script has ended; exit status 0, survived
an autoloader, compile error, opcache: 500 500 500, repaired 4 200 4 200, start() has returned, the script has ended; exit status 0, survived
an autoloader, syntax error: 501 501 501, repaired 4 200 4 200, start() has returned, the script has ended; exit status 0
an autoloader, syntax error, opcache: 501 501 501, repaired 4 200 4 200, start() has returned, the script has ended; exit status 0
an autoloader, incompatible method: 500 500 500, repaired 4 200 4 200, start() has returned, the script has ended; exit status 0, survived
an autoloader, incompatible method, opcache: 500 500 500, repaired 4 200 4 200, start() has returned, the script has ended; exit status 0, survived
compile error in a file that the file includes: 500 500, repaired included went on 200 went on 200, start() has returned, the script has ended; exit status 0, survived
compile error in the file of the parent class: 500 500, repaired Father 200 Father 200, start() has returned, the script has ended; exit status 0, survived
syntax error in a file that the file includes: 501 501, repaired included went on 200 went on 200, start() has returned, the script has ended; exit status 0
syntax error in the file of the parent class: 501 501, repaired Father 200 Father 200, start() has returned, the script has ended; exit status 0
a request that waits for the file: 500 500 200, start() has returned, the script has ended; exit status 0, survived
good files between broken ones: {"500":150,"200":150}, start() has returned, the script has ended; exit status 0, survived
good files between broken ones, opcache: {"500":150,"200":150}, start() has returned, the script has ended; exit status 0, survived
