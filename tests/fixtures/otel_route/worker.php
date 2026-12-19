<?php
// Sets the route the query names before the response leaves, after
// oxphp_finish_request() with finish=after, or before parking for `sleep`
// seconds so that another request runs on this thread in between.
oxphp_worker(function () {
    $route = $_GET['route'] ?? null;
    $set = static function () use ($route): void {
        if ($route !== null && function_exists('oxphp_apm_route')) {
            oxphp_apm_route($route);
        }
    };
    if (($_GET['finish'] ?? '') === 'after') {
        echo 'ok';
        oxphp_finish_request();
        $set();
        return;
    }
    $set();
    if (isset($_GET['sleep'])) {
        oxphp_sleep((float) $_GET['sleep']);
    }
    echo 'ok';
});
