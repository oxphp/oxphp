<?php
$me = Fiber::getCurrent();
$shared = IncludeWaitProbe::$shared;
$own = new IncludeWaitProbe('own');
Fiber::suspend();

return isset($me, $shared, $own) ? 'went on' : 'lost its variables';
