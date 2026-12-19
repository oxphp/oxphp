<?php

// For fibers/test_error_handler_hears_after_recorded_errors_show_for_a_user_error.
// Linking the last class raises a deprecation, which PHP keeps until the class is
// linked, and autoloads a class for its other method before that.
class OxphpRecordedAutoloadParent
{
    public function made(): OxphpRecordedAutoloadParent
    {
        return $this;
    }
}

class OxphpRecordedAutoloadChild extends OxphpRecordedAutoloadParent implements IteratorAggregate
{
    public function made(): OxphpRecordedAutoloadMade
    {
        return new OxphpRecordedAutoloadMade();
    }

    public function getIterator()
    {
        return new EmptyIterator();
    }
}
