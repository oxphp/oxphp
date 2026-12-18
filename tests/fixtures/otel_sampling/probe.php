<?php
// What this request's trace context says from PHP, one line each, around one
// child span of its own. A name that does not exist prints "missing", so the
// script runs on a server that does not offer it.
$context = oxphp_http_request()->traceContext();
$span = oxphp_apm_start('probe.child');
$inSpan = oxphp_apm_header();
oxphp_apm_end($span);

header('Content-Type: text/plain');
echo 'server=', $_SERVER['OXPHP_TRACEPARENT'] ?? 'missing', "\n";
echo 'object=', $context !== null && method_exists($context, 'traceparent')
    ? $context->traceparent() : 'missing', "\n";
echo 'header_top=', oxphp_apm_header(), "\n";
echo 'header_in_span=', $inSpan, "\n";
if (isset($_GET['profile_start'])) {
    // With the profiler on, start() resets the request's profiling context and
    // drops the spans recorded so far; the header keeps the request's decision.
    OxPHP\Profile\start();
    echo 'header_after_profile_start=', oxphp_apm_header(), "\n";
}
