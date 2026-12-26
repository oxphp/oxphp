<?php

declare(strict_types=1);

require_once __DIR__ . '/../test_helper.php';
require_once __DIR__ . '/session_inner_request.php';

// A request that parks in the middle of a tag the URL rewriter is scanning
// resumes with the rewriter's table of tags as it is by then. The table is the
// thread's, and a request served in the window that sets url_rewriter.tags
// builds it anew and frees the old one, which the parked scan points into.
//
// A request adds tok=parked, prints "<form " through the rewriter and parks.
// Another sets url_rewriter.tags to "a=href", which has no form in it, and
// ends. The first resumes and ends the tag: no tag of the table is open any
// more, so the form passes through as it is, with no hidden field. Before that,
// a control run with a window that leaves the tags alone: the form gets its
// hidden field.

$t = new TestCase('url_rewriter_mid_tag_follows_the_tags_set_while_it_waits', 'fibers');

$fixture = '/tests/fibers/fixture_url_rewriter.php';

/** The body of a request that parks mid-tag, and the window's, served while it waits. */
$run = static function (string $window) use ($fixture, &$sharedState): array {
    unset($sharedState['url_rewriter_parked']);
    $parkedSock = session_inner_send("{$fixture}?role=midtag&tok=parked&park=0.6", 'none', 8.0);
    $deadline = microtime(true) + 3.0;
    while (!isset($sharedState['url_rewriter_parked']) && microtime(true) < $deadline) {
        oxphp_usleep(10_000);
    }
    $parked = isset($sharedState['url_rewriter_parked']);
    $windowBody = session_inner_request($window, 'none', 8.0);

    return [$parked, $windowBody, session_inner_read($parkedSock, 8.0)];
};

$hidden = '<input type="hidden" name="tok" value="parked"';

[$controlParked, , $control] = $run("{$fixture}?role=sid");
[$parked, $window, $changed] = $run("{$fixture}?role=tags&tags=" . rawurlencode('a=href'));

$t->meta('control', $control);
$t->meta('changed', $changed);

$t->assertTrue('the control request parked', $controlParked);
$t->assertContains('with the tags left alone, the form gets its hidden field', $control, $hidden);
$t->assertTrue('the request parked', $parked);
$t->assertContains('the window set the tags', $window, 'a=href');
$t->assertContains('the form was printed whole', $changed, '<form action="/next.php">');
$t->assertNotContains('with form gone from the tags, the form passes through as it is', $changed, $hidden);

$t->done();
