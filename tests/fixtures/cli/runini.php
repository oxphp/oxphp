<?php
// A run default php.ini cannot override, then two it can.
echo ini_get('max_execution_time'), "|", ini_get('display_errors'), "|",
    ini_get('opcache.optimization_level'), "\n";
