<?php

// Included with $oxphpStaticDestructs: whether the object its static variable
// holds fatals as it goes. Returns what the include found in the variable.

static $holds = null;
$oxphpStaticFound = $holds === null ? 'fresh' : 'stale';
$holds = $oxphpStaticDestructs ? new OxphpXdebugStaticDestructs() : new stdClass();
// Leaves the object to the table of static variables alone.
unset($holds);

return $oxphpStaticFound;
