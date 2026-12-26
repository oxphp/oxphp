<?php

declare(strict_types=1);

class OpcacheRestartUnlinkedChild extends OpcacheRestartUnlinkedParent
{
    public static function make(): static
    {
        return new static();
    }
}
