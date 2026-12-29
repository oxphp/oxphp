<?php

declare(strict_types=1);

require_once __DIR__ . '/../test_helper.php';
require_once __DIR__ . '/fixture_settings.php';

// The locale setlocale() sets, the mbstring settings mb_internal_encoding(),
// mb_http_output(), mb_substitute_character(), mb_detect_order() and
// mb_regex_encoding() make, the default time zone date_default_timezone_set() sets,
// the errors DateTime::getLastErrors() returns, the characters mbstring could not
// convert and the encoding mb_http_input() names belong to the request or task
// that set them, as PHP makes them a request's in traditional mode: they end with
// it, and they are off the worker while it is parked.
//
// A worker runs request shutdown once in its life, so without that one request's
// setlocale() or time zone was the next request's, and a request parked in a
// hooked wait woke under the settings of the request the worker served
// meanwhile.
//
// The worker entry script sets each of them before oxphp_worker()
// (OXPHP_TEST_LOCALE_BOOT): that is what a request's ends back to.
//
//   boot   — a request reads the bootstrap's settings (the control).
//   seed / expect — a request sets its own; the next ones read the bootstrap's.
//   park   — a request sets its own and parks; the request the worker serves
//            meanwhile reads the bootstrap's; the parked one reads its own on
//            waking.
//   directive — the same for a request that sets mbstring's encodings and
//            substitute character through the directives of their names, whose
//            handlers also say whether an encoding is set; one served after it
//            reads the bootstrap's.
//   task   — an oxphp_async() task sets its own and ends; the next task on the
//            async worker's thread reads what the first found.
//   task_park — a task that set its own is off the thread while it is parked:
//            another task reads what the first found, and the first reads its
//            own on waking.
//   session / session_check — a request that set its own writes its session
//            with the bootstrap's locale back and its own mbstring settings and
//            time zone, as PHP's request shutdown orders it; a locale the save
//            handler sets does not reach the next request.

$t = new TestCase('locale_is_request_state', 'workerlocale');

$mode = $_GET['mode'] ?? '';
$t->meta('mode', $mode);

$t->assertTrue('the worker entry script set the boot settings', defined('OXPHP_TEST_LOCALE_BOOT'));
$boot = OXPHP_TEST_LOCALE_BOOT;

// A request's or task's own settings, each other than the boot's and PHP's default.
$own = [
    'locale' => 'fr_FR.UTF-8',
    'internal' => 'SJIS',
    'http_output' => 'EUC-JP',
    'substitute' => 0x2A,
    'detect_order' => ['SJIS', 'EUC-JP'],
    'regex' => 'SJIS',
    'timezone' => 'Asia/Tokyo',
    'date_errors' => 3,
    'illegal_chars' => 2,
    'http_input' => 'UTF-8',
];

// Have the worker serve another request while this one is parked, and return what
// that one reported. It can only be served then: one worker, and the request is
// sent just before the hooked sleep.
$parkFor = static function (TestCase $t): ?array {
    $sock = stream_socket_client('tcp://127.0.0.1:80', $errno, $errstr, 3.0);
    $t->assertTrue('inner self-request socket connected', $sock !== false);
    stream_set_timeout($sock, 5);
    fwrite($sock, "GET /tests/workerlocale/fixture_inner_locale.php HTTP/1.0\r\n"
        . "Host: 127.0.0.1\r\nConnection: close\r\n\r\n");

    sleep(2);                               // hooked: suspends this request fiber

    $resp = (string) stream_get_contents($sock);
    fclose($sock);
    $t->assertContains('inner request ran while this one was parked', $resp, 'INNER-OK ');
    return json_decode(trim(substr($resp, (int) strpos($resp, 'INNER-OK ') + strlen('INNER-OK '))), true);
};

if ($mode === 'seed') {
    workerlocale_set($own);
    $t->assertSame('the request reads the settings it set', workerlocale_read(), $own);
    $t->done();
}

if ($mode === 'park') {
    workerlocale_set($own);
    $inner = $parkFor($t);
    $t->assertSame('the request served meanwhile starts under the boot settings', $inner['read'] ?? null, $boot);
    $t->assertSame('this request reads its own settings on waking', workerlocale_read(), $own);
    $t->done();
}

if ($mode === 'directive') {
    // Setting an encoding's directive marks the encoding set; emptying it marks it
    // not set, which leaves default_charset's. Both are deprecated, and the tests'
    // error handler throws a deprecation whatever `@` says.
    set_error_handler(static fn (): bool => true, E_DEPRECATED);
    ini_set('mbstring.http_output', 'EUC-JP');
    ini_set('mbstring.internal_encoding', '');
    restore_error_handler();
    ini_set('mbstring.substitute_character', '42');
    $set = workerlocale_read();
    $t->assertSame(
        'the directives moved the settings',
        [$set['internal'], $set['http_output'], $set['substitute']],
        ['UTF-8', 'EUC-JP', 42]
    );
    $inner = $parkFor($t);
    $t->assertSame('the request served meanwhile starts under the boot settings', $inner['read'] ?? null, $boot);
    $t->assertSame(
        'while the directive itself stays on the worker',
        $inner['substitute_directive'] ?? null,
        '42'
    );
    $t->assertSame('this request reads its own settings on waking', workerlocale_read(), $set);
    $t->done();
}

if ($mode === 'task') {
    $first = oxphp_async_await(oxphp_async(static function (string $settings, array $own): array {
        require_once $settings;
        $found = workerlocale_read();
        workerlocale_set($own);
        return ['found' => $found, 'set' => workerlocale_read()];
    }, __DIR__ . '/fixture_settings.php', $own), 10.0);
    $t->assertSame('the task reads the settings it set', $first['set'] ?? null, $own);
    $t->assertTrue('the task started under other settings than its own', ($first['found'] ?? $own) !== $own);
    $next = oxphp_async_await(oxphp_async(static function (string $settings): array {
        require_once $settings;
        return workerlocale_read();
    }, __DIR__ . '/fixture_settings.php'), 10.0);
    $t->assertSame('the next task starts under what the first found', $next, $first['found'] ?? null);
    $t->done();
}

if ($mode === 'task_park') {
    $first = oxphp_async(static function (string $settings, array $own): array {
        require_once $settings;
        $found = workerlocale_read();
        workerlocale_set($own);
        $setAt = microtime(true);
        oxphp_sleep(1.0);                   // parked while the other task reads
        return ['found' => $found, 'set_at' => $setAt, 'woke' => workerlocale_read()];
    }, __DIR__ . '/fixture_settings.php', $own);
    usleep(300000);                         // hooked: the first task is parked by now
    $other = oxphp_async_await(oxphp_async(static function (string $settings): array {
        require_once $settings;
        return ['read' => workerlocale_read(), 'at' => microtime(true)];
    }, __DIR__ . '/fixture_settings.php'), 10.0);
    $woke = oxphp_async_await($first, 10.0);
    $t->assertTrue('the first task started under other settings than its own', ($woke['found'] ?? $own) !== $own);
    // The read counts only if it fell inside the first task's sleep.
    $t->assertTrue(
        'the other task read the settings while the first slept',
        is_float($woke['set_at'] ?? null) && ($other['at'] ?? 0.0) - $woke['set_at'] >= 0.1
            && ($other['at'] ?? 0.0) - $woke['set_at'] <= 0.9
    );
    $t->assertSame('the other task starts under what the first found', $other['read'] ?? null, $woke['found'] ?? $own);
    $t->assertSame('the first task reads its own settings on waking', $woke['woke'] ?? null, $own);
    $t->done();
}

$sessionRecord = sys_get_temp_dir() . '/oxphp-workerlocale-session.json';

if ($mode === 'session') {
    if (is_file($sessionRecord)) {
        unlink($sessionRecord);
    }
    ini_set('session.use_cookies', '0');
    ini_set('session.cache_limiter', '');
    // PHP 8.6 deprecates a handler without all three interfaces.
    session_set_save_handler(new class ($sessionRecord) implements
        SessionHandlerInterface,
        SessionIdInterface,
        SessionUpdateTimestampHandlerInterface {
        public function __construct(private string $record) {}
        public function create_sid(): string { return 'oxphpworkerlocale'; }
        public function open(string $path, string $name): bool { return true; }
        public function close(): bool { return true; }
        public function read(string $id): string|false { return ''; }
        public function write(string $id, string $data): bool
        {
            file_put_contents($this->record, json_encode(workerlocale_read()));
            setlocale(LC_ALL, 'it_IT.UTF-8');
            return true;
        }
        public function destroy(string $id): bool { return true; }
        public function gc(int $max_lifetime): int|false { return 0; }
        public function validateId(string $id): bool { return true; }
        public function updateTimestamp(string $id, string $data): bool { return $this->write($id, $data); }
    }, false);
    session_id('oxphpworkerlocale');
    workerlocale_set($own);
    session_start();
    $_SESSION['written'] = true;
    $t->done();
}

if ($mode === 'session_check') {
    $written = is_file($sessionRecord) ? json_decode((string) file_get_contents($sessionRecord), true) : null;
    if (is_file($sessionRecord)) {
        unlink($sessionRecord);
    }
    $t->assertTrue('the previous request wrote its session', is_array($written));
    $t->assertSame(
        'the session was written under the boot locale and the request\'s own mbstring settings and time zone',
        $written,
        ['locale' => $boot['locale']] + array_diff_key($own, ['locale' => true])
    );
    $t->assertSame('a request after it starts under the boot settings', workerlocale_read(), $boot);
    $t->done();
}

// ?mode=boot, ?mode=expect — a request that sets nothing.
$t->assertSame(
    $mode === 'boot' ? 'a request starts under the boot settings' : 'a request starts under the boot settings after one that set its own',
    workerlocale_read(),
    $boot
);
$t->done();
