<?php

// Compiled, never run: for fixture_recorded_error_fatal.php. The first two methods
// raise a deprecation each as they compile, which OPcache has PHP keep for later,
// and the one after them is a compile error. Methods, since PHP declares a function
// as it compiles it, and the next compilation on the worker would fail on that.
abstract class OxphpRecordedErrorThenFatal
{
    public function first(int $value = null): void
    {
    }

    public function second(int $value = null): void
    {
    }

    abstract public function f()
    {
    }
}
