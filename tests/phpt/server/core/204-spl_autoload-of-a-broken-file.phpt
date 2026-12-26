--TEST--
HttpServer: every request that spl_autoload() gives a file with an error gets the error, and the repaired class works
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
/* As 199 for include_once: spl_autoload() took the file for included after the first request, and the class was not found
 * by the others, nor after the repair. */

require __DIR__ . '/_exit_status.inc';

interface Shape { public function area(int $scale): int; }

const GOOD = '<?php class Square implements Shape { public function area(int $scale): int { return 4; } }';
const BROKEN = [
    'compile error' => ['return 4;', 'break;'],
    'syntax error' => ['return 4;', 'return 4'],
    'incompatible method' => ['area(int $scale)', 'area(string $scale)'],
];

function write(string $file, string $code): void
{
    file_put_contents($file, $code);
    touch($file, time() - 100);
    function_exists('opcache_invalidate') && @opcache_invalidate($file, true);
}

$cases = [];

foreach (BROKEN as $error => $change) {
    foreach (['' => false, ', opcache' => true] as $suffix => $is_opcache) {
        $cases["$error$suffix"] = static function () use ($change, $is_opcache): void {
            /* It can only be turned off. */
            $is_opcache || ini_set('opcache.enable', 0);
            $directory = sys_get_temp_dir() . '/async_server_204_' . getmypid();
            mkdir($directory);
            write("$directory/square.php", str_replace(...[...$change, GOOD]));
            set_include_path($directory);
            spl_autoload_register();
            serve(static function ($request, $response): void {
                try {
                    echo (new Square())->area(1), ' ';
                } catch (ParseError) {
                    $response->setStatusCode(501);
                }
            }, static function (int $port) use ($directory): void {
                echo get($port, '/fail'), ' ', get($port, '/fail'), ', repaired ';
                write("$directory/square.php", GOOD);
                echo get($port, '/fail'), ' ', get($port, '/fail'), ', ';
            });
            unlink("$directory/square.php");
            rmdir($directory);
        };
    }
}

run_cases($cases);
?>
--EXPECT--
compile error: 500 500, repaired 4 200 4 200, start() has returned, the script has ended; exit status 0, survived
compile error, opcache: 500 500, repaired 4 200 4 200, start() has returned, the script has ended; exit status 0, survived
syntax error: 501 501, repaired 4 200 4 200, start() has returned, the script has ended; exit status 0
syntax error, opcache: 501 501, repaired 4 200 4 200, start() has returned, the script has ended; exit status 0
incompatible method: 500 500, repaired 4 200 4 200, start() has returned, the script has ended; exit status 0, survived
incompatible method, opcache: 500 500, repaired 4 200 4 200, start() has returned, the script has ended; exit status 0, survived
