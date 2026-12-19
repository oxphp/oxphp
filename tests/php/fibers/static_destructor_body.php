<?php

// Included with $oxphpStaticDestructs: whether the object its static variable
// holds fatals as it goes, and $oxphpStaticStreams: whether the request is to end
// before the include does. With $oxphpStaticThrows an exception leaves it from a
// `finally` block that holds an array back. Returns what the include found in the
// variable.

static $holds = null;
$oxphpStaticFound = $holds === null ? 'fresh' : 'stale';
$holds = $oxphpStaticDestructs ? new OxphpStaticDestructs() : new stdClass();
// Leaves the object to the table of static variables alone.
unset($holds);
if ($oxphpStaticStreams) {
    OxphpWriteCancelProbe::$stage = 'parked';
    // Hooked: parks this request. The test takes the client away meanwhile.
    sleep(2);
    OxphpWriteCancelProbe::$stage = 'before-write';
    echo "nobody is left to read this\n";
    oxphp_stream_flush();
}

if ($oxphpStaticThrows) {
    try {
        return OxphpStaticDestructs::shared();
    } finally {
        throw new RuntimeException('leaves the include');
    }
}

return $oxphpStaticFound;
