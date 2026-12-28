<?php

// Included for fixture_recorded_error_fatal.php. PHP links a class that implements an
// interface as the file runs, once its compile is over: the server lets a request wait
// there, and in the middle of a compile it does not. The two methods raise a
// deprecation each for the return type they do not declare, which PHP keeps for later,
// and the methods missing after them are a fatal.
final class OxphpRecordedErrorThenLinkFatal implements Iterator
{
    public function current()
    {
    }

    public function key()
    {
    }
}
