<?php

declare(strict_types=1);

// The request tests/scripts/verify_worker_does_not_grow.sh measures a fatal by.
//
// ?fatal=1 raises a fatal from a distinctively named frame several calls deep.
// The fiber loop catches the bailout and carries on, but the bailout is a longjmp
// out of that frame: nothing rewinds the VM stack behind it or releases what its
// frames held unless the loop does.
//
// ?compile=1 fatals in a compile error instead, which abandons a compile partway:
// of eval'd code, with ?compile=include of an included file, or with ?compile=filter of
// one included through a stream filter, which OPcache leaves to the engine. The included
// one with an error handler in place, as frameworks have, which is not told of the error.
// With ?compile=once another file is, by a path of 4 KB, under which it is found too.
// With ?compile=heard the fatal is the error handler's own, which the compiler told of
// something in code that would compile.
//
// ?late=1 ends normally and leaves the fatal to a destructor: that of the last thing in
// $_REQUEST, itself the last of the superglobals to be let go of by name. What came after
// it in the array would stay behind with the array, as after any such fatal.
//
// Otherwise the request ends normally, which makes it the control the fatals are
// measured against — and, sent between two fatals, it is what keeps the worker
// from being retired as one that fails every request.

// Declared conditionally on purpose: the worker keeps this process across
// requests, and a second unconditional declaration of the same name would fail
// the request for a reason that has nothing to do with what is under test.
if (!function_exists('oxphp_probe_frame_c')) {
    function oxphp_probe_frame_c(): void
    {
        oxphp_probe_fatal();
        oxphp_probe_fatal();
    }

    // The fatal, raised with nothing being compiled. Not engine_fatal(): a
    // compile error leaves a worker part of what the compiler was building, and
    // what a fatal leaves behind on a worker is what this fixture is measured by
    // (tests/scripts/verify_worker_does_not_grow.sh). A class
    // declared at run time fatals with E_COMPILE_ERROR all the same once its
    // name is taken, and no error handler is handed that either. Called twice
    // so that it fatals on a worker no earlier request has declared it on.
    function oxphp_probe_fatal(): void
    {
        class OxphpProbeFatal
        {
        }
    }

    function oxphp_probe_frame_b(): void
    {
        oxphp_probe_frame_c();
    }

    function oxphp_probe_frame_a(): void
    {
        oxphp_probe_frame_b();
    }
}

if (isset($_GET['fatal'])) {
    oxphp_probe_frame_a();
    exit; // not reached
}

if (isset($_GET['compile'])) {
    if ($_GET['compile'] === 'include') {
        set_error_handler(static fn (): bool => false);
        include __DIR__ . '/fixture_compile_error.inc';
    } elseif ($_GET['compile'] === 'filter') {
        include 'php://filter/read=string.rot13|string.rot13/resource=' . __DIR__ . '/fixture_compile_error.inc';
    } elseif ($_GET['compile'] === 'once') {
        $dir = '/tmp/oxphp-once' . str_repeat('/' . str_repeat('d', 200), 19);
        if (!is_dir($dir)) {
            mkdir($dir, 0777, true);
            file_put_contents("{$dir}/once.inc", '<?php function oxphp_once(): void { break; }');
        }
        include_once $dir . '/./once.inc';
    } elseif ($_GET['compile'] === 'heard') {
        set_error_handler(static fn () => oxphp_probe_frame_a());
        // What the script itself does comes first: no code can have seen that.
        eval('$b = [' . str_repeat('$a + 1, ', 400) . ']; function oxphp_heard($a = 1, $b) {}');
    }
    require_once __DIR__ . '/../engine_fatal.php';
    engine_fatal('OxphpProbeCompileFatal');
}

if (isset($_GET['late'])) {
    $_REQUEST['last'] = new class {
        public function __destruct()
        {
            oxphp_probe_fatal();
            oxphp_probe_fatal();
        }
    };
}

$names = array_map(
    static fn (array $f): string => (string) ($f['function'] ?? '?'),
    debug_backtrace(DEBUG_BACKTRACE_IGNORE_ARGS)
);

header('Content-Type: text/plain');
echo 'FRAMES:', implode(',', $names), "\n";
echo 'DEPTH:', count($names), "\n";
