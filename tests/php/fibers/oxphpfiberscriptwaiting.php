<?php

// Run by spl_autoload() in a Fiber, for fixture_fatal_fiber_frames.php. It shares the
// variables of the function that asked, which does not name this one.

$oxphpFiberScript = OxphpFiberFrames::made('script');
(OxphpFiberFrames::$then)();
