<?php

declare(strict_types=1);

// $_REQUEST is built for a request as a file that names it is compiled or loaded, once.
// When the first to load such a file is code the worker runs while the request is parked,
// the request must still have its own.
//
// Neither this file nor what it includes may name that variable but in a comment: PHP
// builds it at the sight of the name.
//
// ?step=recycle has the worker replaced, by one that has not seen the name; with ?file=
// the one that ends loads that file last, once its requests are over. The line
// ahead of ?step=parked leaves a task whose destructor loads the ?file= while that waits:
// the first one on a worker the name is new to, the second on one it is not. ?step=cached
// loads the second on a new worker again, or the third: OPcache keeps with a file whether
// loading it has to build $_REQUEST, and had it from that destructor, or that worker's end.
//
// ?step=written changes the variable, and compiles more code that names it after a wait.
//
// ?step=unset is the first on a new worker to load a file that names it, and drops the
// variable; ?step=after, the next request, calls what that file declared. ?step=left is the
// first too, by the destructor of an object it leaves in $_GET, which runs as its superglobals
// are let go of.

require_once __DIR__ . '/../test_helper.php';

$t = new TestCase('request_autoglobal_built_between_slices', 'fibers');
set_error_handler(null); // TestCase has one that throws, for @ too
$step = $_GET['step'] ?? '';

if ($step === 'written') {
    eval('$_REQUEST["written"] = "yes";');
    oxphp_usleep(1_000);
    $t->assertSame('what this request changed stays, whatever it compiles later',
        eval('return $_REQUEST;'), ['step' => 'written', 'written' => 'yes']);
    $t->done();
}

$last = sys_get_temp_dir() . '/oxphp-request-autoglobal-last';
if ($step === 'recycle') {
    if (isset($_GET['file'])) {
        $sharedState['request_autoglobal'] = new class ($last) {
            public function __construct(private string $done)
            {
            }

            public function __destruct()
            {
                require __DIR__ . '/fixture_names_request_autoglobal_third.php';
                touch($this->done);
            }
        };
    }
    OxPHP\Server\Worker::current()->scheduleExit();
    $t->assertTrue('the worker is to be replaced', true);
    $t->done();
}

$name = in_array($_GET['file'], ['first', 'second', 'third'], true) ? $_GET['file'] : 'first';
$reads = "oxphp_reads_request_autoglobal_$name";
$t->assertSame('the file is new to this worker', !function_exists($reads), $step !== 'after');

if ($step === 'left') {
    $_GET['left'] = new class (__DIR__ . "/fixture_names_request_autoglobal_$name.php") {
        public function __construct(private string $file)
        {
        }

        public function __destruct()
        {
            require_once $this->file;
        }
    };
    $t->done();
}

if ($step === 'parked') {
    $report = sys_get_temp_dir() . '/oxphp-parked-request';
    $t->assertFalse('and was not loaded ahead of this request', is_file($report));
    for ($i = 0; $i < 250 && !is_file($report); $i++) {
        usleep(20_000);
        clearstatcache();
    }
    $t->assertTrue('it was while this request was parked', is_file($report));
    @unlink($report);
} elseif ($step !== 'after') {
    for ($i = 0; $name === 'third' && $i < 250 && !is_file($last); $i++) {
        usleep(20_000);
        clearstatcache();
    }
    $t->assertSame('the worker before this one loaded it last', @unlink($last), $name === 'third');
    require_once __DIR__ . "/fixture_names_request_autoglobal_$name.php";
}

$t->assertSame('this request has its own $_REQUEST', @$reads(), ['step' => $step, 'file' => $name]);
if ($step === 'unset') {
    unset($GLOBALS['_REQUEST']);
    $t->assertNull('until it drops it', @$reads());
}

$t->done();
