<?php
(static function (): void {
    $mine = new CollectedWithItsFiber('in an include of a function', Fiber::getCurrent());
    include __DIR__ . '/fixture_waits_without_variables.inc';
})();
