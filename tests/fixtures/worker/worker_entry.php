<?php
static $requestCount = 0;
static $previousHeaders = [];

// A per-worker store for tests that need one object shared by every request the
// worker serves. That is the shape a real application has: WordPress, Laravel
// and Symfony build their database and cache clients once when the worker boots
// and hand the same ones to every request, so a client's connection is process
// state, not request state. Included test files reach it because PHP `include`
// runs in the includer's scope.
static $sharedState = [];

// Captured during the worker boot phase (before oxphp_worker enters its
// receive loop). With the request_time consistency fix these values must
// both be exactly 0.0 because no request is being processed yet. Passed
// into the closure so included test files can assert on them directly
// (PHP `include` runs in the includer's scope).
$bootInfo = [
    'request_time'       => oxphp_server_info()['request_time'],
    'request_start_time' => oxphp_http_request()->startTime(true),
];

// A Request built at boot, for the test that it refuses inside a request: it
// belongs to the boot, not to any request the worker serves.
$sharedState['boot_request'] = oxphp_http_request();

// What fibers/test_fatal_in_a_heap_made_at_boot_keeps_the_server uses up: a request
// cannot make another like them.
$sharedState['boot_heaps'] = include __DIR__ . '/boot_heaps.php';

// An ini directive set during the worker boot phase, for the test that a
// request's own ini_set() is undone against what boot left rather than against
// the engine default. user_agent is PHP_INI_ALL and is read only by the http://
// stream wrapper, so no other test here depends on its value.
//
// The value is computed rather than written as a literal on purpose: a literal
// is interned and lives outside the request heap, while a computed string is
// allocated in it — and the second is the case a worker has to carry past its
// own request teardown.
//
// The four values are captured rather than hardcoded in the test: what this
// worker booted with is the only correct baseline, whatever php.ini the image
// carries. Passed into the closure so included test files can read it directly
// (PHP `include` runs in the includer's scope).
ini_set('user_agent', 'oxphp-boot-probe-' . getmypid());
$iniBoot = [
    'user_agent'         => ini_get('user_agent'),
    'precision'          => ini_get('precision'),
    'display_errors'     => ini_get('display_errors'),
    'max_execution_time' => ini_get('max_execution_time'),
];

// A directive whose handler treats the startup stage differently from every
// other one: it keeps the value it is given there as the floor and afterwards
// refuses any change that relaxes it. Read first, then tightened, so that
// worker/test_phar_readonly_floor can tell its own two failure modes apart —
// a floor of 1 that came from php.ini is the profile missing its ini mount,
// while a floor of 1 under php.ini's 0 is the bug the test is there for.
//
// Tightening at bootstrap and relaxing around the one path that writes a phar
// is what an application with such a path does. Only the profile that sets the
// environment variable does it, so no other worker profile is affected.
//
// The value comes from the environment rather than from a literal for the same
// reason the user_agent probe above is computed: a literal is interned and
// lives outside the request heap, so the copy that carries bootstrap values
// past their request would skip it and the handler would never run again — the
// exact step this directive must not take.
$pharReadonlyPhpIni = ini_get('phar.readonly');
// An empty variable counts as absent rather than as a value: getenv() answers
// '' for a variable that is set and empty, and '' parses as 0 — so taking it
// would have the bootstrap relax the directive instead of tightening it, and
// the test would then fail saying the bootstrap did not run.
$pharReadonlyBoot = getenv('OXPHP_TEST_PHAR_READONLY');
if ($pharReadonlyBoot !== false && $pharReadonlyBoot !== '') {
    ini_set('phar.readonly', $pharReadonlyBoot);
}

// A variable the bootstrap puts into the process environment, as a `.env` loader
// that calls putenv() does. hooks/test_putenv_rolled_back reads it before and
// after one of its requests overwrites it: what a request sets with putenv() ends
// with that request, and this value is what it ends back to.
// recycle/test_recycle_after_scheduled reads what the bootstrap found before. Only
// the profiles that set OXPHP_TEST_PUTENV_BOOT do it.
if (getenv('OXPHP_TEST_PUTENV_BOOT') === '1') {
    $sharedState['putenv_boot_found'] = getenv('OX_PUTENV_BOOT');
    putenv('OX_PUTENV_BOOT=boot-value');
}

// The file mode mask the bootstrap sets, as an application that wants its files
// group-private does. hooks/test_umask_is_request_state reads it as the mask a
// request's umask() ends back to. Only the profile that sets
// OXPHP_TEST_UMASK_BOOT does it: the mask is the whole process's.
$umaskBoot = getenv('OXPHP_TEST_UMASK_BOOT');
if ($umaskBoot !== false && $umaskBoot !== '') {
    umask(octdec($umaskBoot));
}

// For fibers/test_boot_registrations_belong_to_the_worker: a shutdown function and
// a declare(ticks) function registered at boot. Only once that test has armed it,
// so no other worker in the suite has them.
$bootRegistrationsArmed = sys_get_temp_dir() . '/oxphp-entry-boot-registrations.armed';
if (is_file($bootRegistrationsArmed)) {
    unlink($bootRegistrationsArmed);
    include __DIR__ . '/boot_registrations.php';
}

// For fibers/test_ini_a_change_paused_at_boot_finishes_in_a_request: changes of ini
// directives left paused as the bootstrap ends. Armed the same way.
$bootIniPausedArmed = sys_get_temp_dir() . '/oxphp-entry-boot-ini-paused.armed';
if (is_file($bootIniPausedArmed)) {
    unlink($bootIniPausedArmed);
    include __DIR__ . '/boot_ini_paused.php';
}

// The locale, mbstring's settings and the default time zone the bootstrap sets,
// as an application serving one language does. workerlocale/
// test_locale_is_request_state reads them as what a request's own setting ends
// back to; the constant names them for it. Each is other than PHP's default.
// The date the bootstrap fails to parse is no request's: one starts with no
// errors for DateTime::getLastErrors().
if (getenv('OXPHP_TEST_LOCALE_BOOT') === '1') {
    define('OXPHP_TEST_LOCALE_BOOT', [
        'locale' => 'de_DE.UTF-8',
        'internal' => 'ISO-8859-1',
        'http_output' => 'ISO-8859-15',
        'substitute' => 'none',
        'detect_order' => ['UTF-8', 'ISO-8859-1'],
        'regex' => 'EUC-JP',
        'timezone' => 'Europe/Berlin',
        'date_errors' => 0,
        'illegal_chars' => 0,
        'http_input' => false,
    ]);
    setlocale(LC_ALL, OXPHP_TEST_LOCALE_BOOT['locale']);
    mb_internal_encoding(OXPHP_TEST_LOCALE_BOOT['internal']);
    mb_http_output(OXPHP_TEST_LOCALE_BOOT['http_output']);
    mb_substitute_character(OXPHP_TEST_LOCALE_BOOT['substitute']);
    mb_detect_order(OXPHP_TEST_LOCALE_BOOT['detect_order']);
    @mb_regex_encoding(OXPHP_TEST_LOCALE_BOOT['regex']); // deprecated from PHP 8.6
    date_default_timezone_set(OXPHP_TEST_LOCALE_BOOT['timezone']);
    date_create_from_format('Y-m-d', 'x');
    mb_convert_encoding("\xFF", 'UTF-16BE', 'UTF-8');
    mb_parse_str('a=1', $parsed);
    unset($parsed);
}

$serve = function () use (&$requestCount, &$previousHeaders, &$sharedState, $bootInfo, $iniBoot, $pharReadonlyPhpIni) {
    $requestCount++;

    // If the request targets a test PHP file, include it directly inside
    // the worker callback so tests run in real worker context.
    $uri = parse_url($_SERVER['REQUEST_URI'] ?? '', PHP_URL_PATH);
    if (preg_match('#^/tests/.+\.php$#', $uri)) {
        $testFile = $_SERVER['DOCUMENT_ROOT'] . $uri;
        if (file_exists($testFile)) {
            include $testFile;
            return;
        }
    }

    header('Content-Type: application/json');

    $action = $_GET['action'] ?? 'default';

    $response = match ($action) {
        'is_worker'       => ['is_worker' => oxphp_is_worker()],
        'state_persists'  => ['request_count' => $requestCount],
        'superglobals'    => ['get' => $_GET, 'server' => $_SERVER['REQUEST_METHOD'] ?? ''],
        'check_output'    => ['clean' => true],
        'check_headers'   => [
            'prev' => $previousHeaders,
            'current_id' => oxphp_request_id(),
        ],
        'server_info'     => oxphp_server_info(),
        default           => ['action' => $action, 'request_count' => $requestCount],
    };

    $previousHeaders = headers_list();

    echo json_encode($response, JSON_UNESCAPED_UNICODE | JSON_UNESCAPED_SLASHES);
};

// For the workeroutside profile, last before the loop: see the file.
if (getenv('OXPHP_TEST_INI_IDLE_BOOT') === '1') {
    include __DIR__ . '/ini_idle_boot.php';
}

// For fibers/test_loop_in_a_tick_function_outlives_a_caught_fatal: the loop
// entered from inside a declare(ticks) function. Armed by that test ahead of this
// worker's start.
$loopInATickArmed = sys_get_temp_dir() . '/oxphp-entry-loop-in-a-tick.armed';
if (is_file($loopInATickArmed)) {
    unlink($loopInATickArmed);
    include __DIR__ . '/loop_in_a_tick.php';
} else {
    oxphp_worker($serve);
}

// For the tests that read what the code after the loop finds when the worker
// leaves it (fibers/after_loop_probe.php): whether that code ran at all, and
// whether a callback still runs there. Only once a test has armed it, so every
// other worker exit costs one is_file().
$afterLoopArmed = sys_get_temp_dir() . '/oxphp-entry-after-loop.armed';
if (is_file($afterLoopArmed)) {
    unlink($afterLoopArmed);
    file_put_contents(
        sys_get_temp_dir() . '/oxphp-entry-after-loop.ran',
        json_encode(array_map(static fn (int $n): int => $n * 2, [1, 2]))
    );
}

// For the fiberstack profile: a line in the server log that says the code after
// the loop was reached, which an exception still pending when the loop returns
// would skip — it surfaces at the call above as an uncaught one instead. Only
// the profile that sets the variable writes it.
if (getenv('OXPHP_TEST_AFTER_LOOP_LOG') === '1') {
    error_log('oxphp-test: entry script ran past oxphp_worker()');
}

// For recycle/test_rshutdown_fatal_*: a fatal error inside an extension's
// request shutdown as the worker's thread exits. Armed the same way.
$rshutdownFatalArmed = sys_get_temp_dir() . '/oxphp-entry-rshutdown-fatal.armed';
if (is_file($rshutdownFatalArmed)) {
    unlink($rshutdownFatalArmed);
    include __DIR__ . '/rshutdown_fatal_after_loop.php';
}
