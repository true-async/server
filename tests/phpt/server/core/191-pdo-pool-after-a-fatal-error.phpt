--TEST--
HttpServer: a PDO pool gets the connection of a request that a fatal error has ended with a statement open
--EXTENSIONS--
true_async_server
true_async
pdo_sqlite
--INI--
memory_limit=32M
--FILE--
<?php
/* The pool has one connection, and the next request waits for it. */

require __DIR__ . '/_exit_status.inc';

function serve_with_a_pool(callable $fail): void
{
    $file = sys_get_temp_dir() . '/async_server_191_' . getmypid() . '.db';
    $pdo = new PDO("sqlite:$file", options: [PDO::ATTR_POOL_ENABLED => true, PDO::ATTR_POOL_MIN => 0, PDO::ATTR_POOL_MAX => 1]);
    $pdo->exec('CREATE TABLE t (a)');
    $pdo->exec('INSERT INTO t VALUES (1), (2)');
    $kept = null;

    serve(static function ($request) use ($pdo, $fail, &$kept): void {
        if ($request->getQueryParam('next')) {
            echo $pdo->query('SELECT count(*) FROM t')->fetchColumn(), ' rows ';

            return;
        }

        $statement = $pdo->query('SELECT a FROM t');
        $statement->fetch();

        if ($request->getQueryParam('keep')) {
            $kept = $statement;
        }

        $fail();
    }, static function (int $port) use (&$kept): void {
        echo get($port, '/fail'), ' ', get($port, '/fail?next=1'), ' ';
        echo get($port, '/fail?keep=1'), ' ';

        try {
            /* The script has the statement as well. After a bailout nobody else would free it, so the pool closes it. */
            echo $kept->fetch()['a'], ' ';
        } catch (Error $e) {
            echo $e->getMessage(), ' ';
        }

        $kept = null;
        echo get($port, '/fail?next=1'), ', ';
    });
    unset($pdo);
    unlink($file);
}

run_cases([
    'exception' => static fn() => serve_with_a_pool(static fn() => throw new Exception('failure')),
    'memory_limit' => static fn() => serve_with_a_pool('pass_memory_limit'),
    'time limit' => static fn() => serve_with_a_pool(static function (): void {
        set_time_limit(1);

        while (true);
    }),
    'E_USER_ERROR' => static fn() => serve_with_a_pool(static fn() => trigger_error('mine', E_USER_ERROR)),
    'compile error' => static fn() => serve_with_a_pool('fail_to_compile'),
    'bailout' => static fn() => serve_with_a_pool('fail_with_a_bailout'),
]);
?>
--EXPECT--
exception: 500 2 rows 200 500 2 2 rows 200, start() has returned, the script has ended; exit status 0
memory_limit: 500 2 rows 200 500 2 2 rows 200, start() has returned, the script has ended; exit status 0, survived
time limit: 500 2 rows 200 500 2 2 rows 200, start() has returned, the script has ended; exit status 0, survived
E_USER_ERROR: 500 2 rows 200 500 2 2 rows 200, start() has returned, the script has ended; exit status 0, survived
compile error: 500 2 rows 200 500 2 2 rows 200, start() has returned, the script has ended; exit status 0, survived
bailout: 500 2 rows 200 500 PDOStatement object is uninitialized 2 rows 200, start() has returned, the script has ended; exit status 0, survived
