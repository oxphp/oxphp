<?php

declare(strict_types=1);

// A declare(ticks) function a request registers is that request's, as PHP's
// request shutdown destroys every one of them: a request after it does not call
// it, nor does one served while it waits, and it calls its own again once it
// resumes.
//
// ?action=register registers one and ends; ?action=check is the request after
// it. ?action=late has one registered past the point where its own are let go
// of, by a destructor its ini put-back runs, which makes it nobody's;
// ?action=late_check, the request after it, finds that one registered and gone
// too. Without an action this request registers
// one and waits while two others run: the first registers one and ends, the
// second says which it calls. ?action=inner_* are those two.

require_once __DIR__ . '/../test_helper.php';
require_once __DIR__ . '/request_tick_probe.php';

$action = (string) ($_GET['action'] ?? '');

if ($action === 'inner_register') {
    // What the function holds goes as this request ends — the engine lets go of
    // a request's tick functions in its request shutdown — so what its
    // destructor writes is the end of this response, not of some later one.
    OxphpRequestTickProbe::register('inner', new class {
        public function __destruct()
        {
            echo ' released';
        }
    });
    echo 'registered';

    return;
}

if ($action === 'inner_tick') {
    echo json_encode(OxphpRequestTickProbe::called());

    return;
}

if ($action === 'register') {
    $t = new TestCase('tick_function_ends_with_its_request_register', 'fibers');
    OxphpRequestTickProbe::register('fast');
    $t->assertSame('the request that registered one calls it', OxphpRequestTickProbe::called(), ['fast']);
    $t->done();
}

if ($action === 'late') {
    $t = new TestCase('tick_function_ends_with_its_request_late', 'fibers');
    // The test helper's handler would throw the deprecations below.
    set_error_handler(null);
    // The way test_ini_put_back_reports_a_throw has a destructor run as the
    // request's ini is put back: the closure holding the object is dropped then.
    $late = new class {
        public function __destruct()
        {
            OxphpRequestTickProbe::register('late');
        }
    };
    $registered = count(OxphpRequestTickProbe::$registered);
    // Both calls are deprecated; the deprecations are not what this is about.
    @ini_set('assert.callback', 'strlen');
    @assert_options(ASSERT_CALLBACK, static function () use ($late): void {
    });
    unset($late);
    $t->assertSame('the assert callback still holds the object', count(OxphpRequestTickProbe::$registered), $registered);
    $t->assertSame('it calls none of its own', OxphpRequestTickProbe::called(), []);
    $t->done();
}

if ($action === 'late_check') {
    $t = new TestCase('tick_function_ends_with_its_request_late_check', 'fibers');
    $t->assertSame('the request before it had one registered as it ended', array_slice(OxphpRequestTickProbe::$registered, -1), ['late']);
    $t->assertSame('which this one does not call', OxphpRequestTickProbe::called(), []);
    $t->done();
}

if ($action === 'check') {
    $t = new TestCase('tick_function_ends_with_its_request_check', 'fibers');
    $t->assertSame('the request after it calls none', OxphpRequestTickProbe::called(), []);
    $t->done();
}

require_once __DIR__ . '/thread_cell_probe.php';

$self = '/tests/fibers/test_tick_function_ends_with_its_request.php';
OxphpRequestTickProbe::register('parent');
$registered = thread_cell_read(thread_cell_send("$self?action=inner_register"));
$inner = thread_cell_read(thread_cell_send("$self?action=inner_tick"));

$t = new TestCase('tick_function_ends_with_its_request', 'fibers');
$t->assertSame('a request served meanwhile registered one, let go of as it ended', $registered['body'], 'registered released');
$t->assertSame(
    'the request after it, served while this one waits, calls neither its nor this one\'s',
    json_decode($inner['body'], true),
    []
);
$t->assertSame('this request, resumed, calls its own and only its own', OxphpRequestTickProbe::called(), ['parent']);
$t->done();
