<?php
// Sets the route the query names, then the one `then` names, before the
// response leaves: before oxphp_finish_request() with finish=before, before a
// stream starts with finish=stream. With finish=after it sets the route once
// oxphp_finish_request() has sent the response. Answers with the status
// `status` names.
function set_route(?string $route): void
{
    if ($route !== null && function_exists('oxphp_apm_route')) {
        oxphp_apm_route($route);
    }
}

if (isset($_GET['status'])) {
    http_response_code((int) $_GET['status']);
}
$finish = $_GET['finish'] ?? '';
if ($finish !== 'after') {
    set_route($_GET['route'] ?? null);
    set_route($_GET['then'] ?? null);
}
if ($finish === 'stream') {
    oxphp_stream_start();
}
echo 'ok';
if ($finish === 'stream') {
    oxphp_stream_flush();
}
if ($finish === 'before' || $finish === 'after') {
    oxphp_finish_request();
}
if ($finish === 'after') {
    set_route($_GET['route'] ?? null);
}
