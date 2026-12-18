<?php

// Compiled, never run: for fixture_recorded_error_fatal.php. The first function
// raises a deprecation as it compiles, which OPcache has PHP keep for later, and
// the class after it is a compile error.
function oxphp_recorded_error_then_fatal(int $implicitlyNullable = null): void
{
}

abstract class OxphpRecordedErrorThenFatal
{
    abstract public function f()
    {
    }
}
