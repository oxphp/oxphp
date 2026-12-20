<?php
(static function (): void {
    extract(['extracted' => 1]);
    $mine = new CollectedWithItsFiber('in a function', Fiber::getCurrent());
    Fiber::suspend();
})();
