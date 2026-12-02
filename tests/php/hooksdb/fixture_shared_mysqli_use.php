<?php

declare(strict_types=1);

// The holder for test_shared_mysqli_release_while_another_fiber_uses_it.php: a
// mysqli connection shared through $sharedState['mysqli_use'], used by this
// request in the place ?park names, for four seconds, while the other request
// tries to close it or connect it again. mysqli_use_parked is set once this
// request is there:
//
// - query: inside a query() the server takes four seconds to answer;
// - idle: between two of its calls, holding the connection;
// - handler: inside a query() that fails, in the error handler it raised;
// - write: in the same error handler, in an fwrite() to the raw socket another
//   request shares as rawwrite_sock_<?key> while parked reading its reply
//   (fixture_raw_socket_write_hold.php), waiting for that request; and
//   mysqli_use_written is set once the write is back;
// - tls: inside the real_connect() that opens the connection over TLS, in the
//   error handler of the warning OpenSSL raises in the middle of the handshake on
//   rejecting the server's certificate, which the server signed with a CA of its
//   own. ?via is not read.
//
// ?via opens the connection: ctor is new mysqli(host, …), init is mysqli_init()
// and real_connect() — how WordPress opens one, and the one mysqli builds as
// persistent at the mysqlnd level whatever the host says — and either with -p
// uses a "p:" host. Afterwards it makes one more call on the connection and
// prints what came of both; under ?park=tls, on a connection of its own without
// TLS.
$via = $_GET['via'] ?? 'ctor';
$park = $_GET['park'] ?? 'query';
$host = getenv('DB_MYSQL_HOST') ?: 'hooksdb-mysql';
$user = getenv('DB_USER') ?: 'appuser';
$pass = getenv('DB_PASS') ?: 'apppass';
$name = getenv('DB_NAME') ?: 'appdb';

try {
    if ($park === 'tls') {
        $m = mysqli_init();
        $sharedState['mysqli_use'] = $m;
        set_error_handler(static function (int $type, string $message) use (&$sharedState): bool {
            if (str_contains($message, 'SSL') && !($sharedState['mysqli_use_parked'] ?? false)) {
                $sharedState['mysqli_use_parked'] = true;
                oxphp_usleep(4_000_000);
            }

            return true;
        });
        try {
            // The flag, not MYSQLI_OPT_SSL_VERIFY_SERVER_CERT, which mysqlnd sets
            // again from the flags on switching to TLS.
            $m->real_connect(
                $host,
                $user,
                $pass,
                $name,
                3306,
                null,
                MYSQLI_CLIENT_SSL | MYSQLI_CLIENT_SSL_VERIFY_SERVER_CERT
            );
            $first = 'connected';
        } catch (mysqli_sql_exception) {
            $first = 'rejected';
        } finally {
            restore_error_handler();
        }
        $second = (string) (new mysqli($host, $user, $pass, $name))->query('SELECT 2')->fetch_row()[0];
        echo "mysqli-use-done: first={$first} second={$second}";

        return;
    }

    $target = str_ends_with($via, '-p') ? "p:{$host}" : $host;
    if (str_starts_with($via, 'init')) {
        $m = mysqli_init();
        $m->real_connect($target, $user, $pass, $name);
    } else {
        $m = new mysqli($target, $user, $pass, $name);
    }
    $sharedState['mysqli_use'] = $m;
    // The claim, so that the other request's call waits out its bound for it.
    $m->query('SELECT 1');

    if ($park === 'query') {
        $sharedState['mysqli_use_parked'] = true;
        $first = var_export($m->query('SELECT SLEEP(4)') !== false, true);
    } elseif ($park === 'idle') {
        $sharedState['mysqli_use_parked'] = true;
        oxphp_usleep(4_000_000);
        $first = 'idle';
    } else {
        // Warnings rather than exceptions, so that the failed query calls the
        // handler from inside mysqli. The mode is the thread's, not this
        // request's: put back before anything else runs on it.
        mysqli_report(MYSQLI_REPORT_ERROR);
        $key = preg_replace('/[^a-z0-9]/', '', (string) ($_GET['key'] ?? ''));
        set_error_handler(static function () use (&$sharedState, $park, $key): bool {
            $sharedState['mysqli_use_parked'] = true;
            if ($park === 'write') {
                fwrite($sharedState["rawwrite_sock_{$key}"], "PING\r\n");
                $sharedState['mysqli_use_written'] = true;
            } else {
                oxphp_usleep(4_000_000);
            }

            return true;
        });
        try {
            $first = var_export($m->query('SELECT * FROM mysqli_use_no_such_table'), true);
        } finally {
            restore_error_handler();
            mysqli_report(MYSQLI_REPORT_ERROR | MYSQLI_REPORT_STRICT);
        }
    }

    $second = (string) $m->query('SELECT 2')->fetch_row()[0];
    echo "mysqli-use-done: first={$first} second={$second}";
} catch (\Throwable $e) {
    echo 'mysqli-use-failed: ' . get_class($e) . ': ' . str_replace("\n", ' ', $e->getMessage());
}
