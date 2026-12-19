<?php

// Run by spl_autoload() for fixture_static_destructor_fatal.php?end=loaded, which makes
// it a script run from C: the include is made from its own frame.

$oxphpStaticDestructs = true;
$oxphpStaticStreams = $oxphpStaticThrows = false;
include __DIR__ . '/static_destructor_body.php';
