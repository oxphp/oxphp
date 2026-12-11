# OxPHP Stubs

Declarations of the functions and classes the [OxPHP](https://github.com/oxphp/oxphp)
server registers for PHP: `oxphp_*()`, `OxPHP\Http`, `OxPHP\Async`,
`OxPHP\Shared`, `OxPHP\Server` and the rest. With them your IDE autocompletes
these names and PHPStan or Psalm type-check calls to them instead of
reporting unknown functions.

The package holds declarations only. The implementations live in the server
binary. Each release of this package is cut from the server release with the
same version number, and its contents are checked against what that server
registers.

## Install

```bash
composer require --dev oxphp/stubs
```

## Usage

### PHPStan

With [`phpstan/extension-installer`](https://github.com/phpstan/extension-installer)
there is nothing to configure: the package's `extension.neon` is picked up
automatically. Without it, add the file to your `phpstan.neon`:

```neon
parameters:
    scanFiles:
        - vendor/oxphp/stubs/oxphp.stub.php
```

### Psalm

```xml
<psalm>
    <stubs>
        <file name="vendor/oxphp/stubs/oxphp.stub.php" />
    </stubs>
</psalm>
```

### PhpStorm, VS Code (Intelephense)

Both index `vendor/`, so installing the package is enough.

## Why the stub file is not autoloaded

The server declares the same names itself. If this package loaded
`oxphp.stub.php` at runtime under OxPHP, PHP would stop with
`Cannot redeclare function oxphp_request_id()`. Static analyzers read the
file without executing it, so they are not affected.

## Documentation

What each function and class does, with examples, is in the
[OxPHP documentation](https://github.com/oxphp/oxphp/tree/main/docs). The
docblocks in `oxphp.stub.php` link to the relevant pages for the release.

## License

MIT, see [LICENSE](LICENSE). The OxPHP server itself is licensed under
AGPL-3.0-or-later; the stubs are kept permissive so that any project can add
them as a dev dependency.
