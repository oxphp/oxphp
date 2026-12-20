<?php
$around = new IncludeWaitProbe('around');

return isset($call) ? $call() : include __DIR__ . '/fixture_waits_in_an_include.inc';
