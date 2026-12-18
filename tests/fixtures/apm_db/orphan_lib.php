<?php

// A connection object can reach a hooked query without passing a hooked
// constructor (mysqli_connect(), mysqli_init(), or here reflection). Its span
// must not carry the attributes of a dead connection that held its object
// handle before it.

/**
 * Opens a PDO connection that fails after the APM constructor hook has read
 * its DSN (the image has no mysql driver), and returns the object handle the
 * failed object held: the probe's, freed just before, since the engine hands
 * out the last freed handle first.
 */
function orphan_fail_a_connection(): int
{
    $probe = new stdClass();
    $handle = spl_object_id($probe);
    unset($probe);
    try {
        new PDO('mysql:host=stale.invalid;port=1;dbname=gone');
    } catch (PDOException) {
    }

    return $handle;
}

/**
 * Makes PDO objects without their constructor until one holds $handle, runs
 * $sql on it, and says whether one did. Every object is kept to the end, so
 * none hands its handle back to the next.
 */
function orphan_query_on_handle(int $handle, string $sql): bool
{
    $class = new ReflectionClass(PDO::class);
    $kept = [];
    for ($i = 0; $i < 10000; $i++) {
        $pdo = $class->newInstanceWithoutConstructor();
        $kept[] = $pdo;
        if (spl_object_id($pdo) === $handle) {
            try {
                $pdo->query($sql);
            } catch (Error) {
                // "PDO object is uninitialized": the hook has made its span.
            }

            return true;
        }
    }

    return false;
}
