<?php

// Run by spl_autoload() for fixture_script_variables_fatal.php, which makes it a script
// run from C. It shares the variables of the worker's entry script, which names neither of these.

// First: an empty entry at the end of the table goes unseen as the ones after it do.
$oxphpScriptGone = 1;
unset($oxphpScriptGone);
$oxphpScriptLeft = OxphpScriptVariables::make();
engine_fatal('OxphpScriptVariablesFatal');
