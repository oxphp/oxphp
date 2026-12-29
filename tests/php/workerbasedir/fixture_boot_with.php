<?php

declare(strict_types=1);

// Has the worker replaced by one that takes its open_basedir from ?value=: see the
// bootstrap.

file_put_contents('/tmp/oxphp-worker-basedir/app/public/value', $_GET['value']);
OxPHP\Server\Worker::current()->scheduleExit();
echo 'ok';
