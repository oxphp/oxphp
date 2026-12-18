<?php
// Sets the route /kept, then calls oxphp_apm_route() as the query's `call`
// says, and answers with the class and message of what that threw.
final class Path
{
    public function __toString(): string
    {
        return '/path';
    }
}

oxphp_apm_route('/kept');
try {
    match ($_GET['call'] ?? '') {
        'int' => oxphp_apm_route(42),
        'null' => oxphp_apm_route(null),
        'true' => oxphp_apm_route(true),
        'stringable' => oxphp_apm_route(new Path()),
        'none' => oxphp_apm_route(),
        'two' => oxphp_apm_route('/a', '/b'),
    };
    echo 'nothing thrown';
} catch (\Throwable $e) {
    echo $e::class, ': ', $e->getMessage();
}
