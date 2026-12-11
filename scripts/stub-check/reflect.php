<?php
// Reflects the OxPHP functions, classes and constants visible in this process
// into the symbol model scripts/stub-check/compare.php reads. The same code
// reflects the stub (loaded into a plain `php -n`) and the runtime (under
// `oxphp run`), so both sides are rendered by one set of rules.

/** PHP source for a value, in the spelling compare.php prints. */
function stub_check_literal(mixed $v): string
{
    if ($v === null) {
        return 'null';
    }
    if (is_array($v)) {
        $list = array_is_list($v);
        $items = [];
        foreach ($v as $k => $item) {
            $items[] = ($list ? '' : stub_check_literal($k) . ' => ') . stub_check_literal($item);
        }
        return '[' . implode(', ', $items) . ']';
    }
    return var_export($v, true);
}

function stub_check_is_ours(string $name): bool
{
    $lc = strtolower(ltrim($name, '\\'));
    return !str_starts_with($lc, 'oxphp\\test\\')
        && (str_starts_with($lc, 'oxphp_') || str_starts_with($lc, 'oxphp\\'));
}

function stub_check_type(?ReflectionType $t): ?string
{
    return $t === null ? null : (string) $t;
}

function stub_check_function(ReflectionFunctionAbstract $f): array
{
    $params = [];
    foreach ($f->getParameters() as $p) {
        $default = null;
        if ($p->isDefaultValueAvailable()) {
            try {
                $default = $p->isDefaultValueConstant()
                    ? '\\' . ltrim($p->getDefaultValueConstantName(), '\\')
                    : stub_check_literal($p->getDefaultValue());
            } catch (Throwable) {
                $default = '<unavailable>';
            }
        }
        $params[] = [
            'name' => $p->getName(),
            'type' => stub_check_type($p->getType()),
            'optional' => $p->isOptional(),
            'variadic' => $p->isVariadic(),
            'byref' => $p->isPassedByReference(),
            'default' => $default,
        ];
    }
    return [
        'name' => $f->getName(),
        'params' => $params,
        'return' => stub_check_type($f->getReturnType()),
    ];
}

/** Interfaces the class names itself, not those it inherits. */
function stub_check_direct_interfaces(ReflectionClass $c): array
{
    $all = $c->getInterfaceNames();
    $inherited = $c->getParentClass() ? $c->getParentClass()->getInterfaceNames() : [];
    foreach ($all as $i) {
        $inherited = array_merge($inherited, (new ReflectionClass($i))->getInterfaceNames());
    }
    // Added by the engine, not by a declaration a stub could get wrong.
    $engine = ['UnitEnum', 'BackedEnum', 'Stringable'];
    $direct = array_values(array_diff($all, $inherited, $engine));
    sort($direct);
    return $direct;
}

function stub_check_class(ReflectionClass $c): array
{
    // A member no user code can reach is not API: a private one, or a
    // protected one of a class nothing can extend (final, or an enum).
    $own = fn ($member) => $member->getDeclaringClass()->getName() === $c->getName()
        && ($member->isPublic() || ($member->isProtected() && !$c->isFinal() && !$c->isEnum()));
    $kind = $c->isEnum() ? 'enum' : ($c->isInterface() ? 'interface' : 'class');

    $constants = [];
    foreach ($c->getReflectionConstants() as $k) {
        if ($own($k) && !$k->isEnumCase()) {
            $constants[$k->getName()] = stub_check_literal($k->getValue());
        }
    }

    $cases = null;
    $backing = null;
    // The engine declares these on every enum.
    $enumMethods = ['cases', 'from', 'tryfrom'];
    $enumProperties = ['name', 'value'];
    if ($kind === 'enum') {
        $e = new ReflectionEnum($c->getName());
        $backing = stub_check_type($e->getBackingType());
        $cases = [];
        foreach ($e->getCases() as $case) {
            $cases[$case->getName()] = $case instanceof ReflectionEnumBackedCase
                ? stub_check_literal($case->getBackingValue())
                : null;
        }
    }

    $properties = [];
    foreach ($c->getProperties() as $p) {
        if (!$own($p) || ($kind === 'enum' && in_array($p->getName(), $enumProperties, true))) {
            continue;
        }
        $properties[$p->getName()] = [
            'visibility' => $p->isPublic() ? 'public' : ($p->isProtected() ? 'protected' : 'private'),
            'type' => stub_check_type($p->getType()),
            'static' => $p->isStatic(),
            'readonly' => $p->isReadOnly(),
        ];
    }

    $methods = [];
    foreach ($c->getMethods() as $m) {
        $lc = strtolower($m->getName());
        if (!$own($m) || ($kind === 'enum' && in_array($lc, $enumMethods, true))) {
            continue;
        }
        $methods[$lc] = stub_check_function($m) + [
            'visibility' => $m->isPublic() ? 'public' : ($m->isProtected() ? 'protected' : 'private'),
            'static' => $m->isStatic(),
            'abstract' => $m->isAbstract(),
            'final' => $m->isFinal(),
        ];
    }

    return [
        'name' => $c->getName(),
        'kind' => $kind,
        // PHP refuses to extend any enum, flagged final or not; only enums a
        // script declares carry the flag, internal ones do not.
        'final' => $kind === 'class' && $c->isFinal(),
        // Whether the engine flags an interface abstract depends on its
        // methods; nothing a stub declares, so interfaces always say false.
        'abstract' => $kind === 'class' && $c->isAbstract(),
        'readonly' => $c->isReadOnly(),
        'parent' => $c->getParentClass() ? $c->getParentClass()->getName() : null,
        'interfaces' => stub_check_direct_interfaces($c),
        'constants' => $constants,
        'cases' => $cases,
        'backing' => $backing,
        'properties' => $properties,
        'methods' => $methods,
    ];
}

/** The symbol model of this process, without its "source" key. */
function stub_check_reflect(): array
{
    $functions = [];
    $defined = get_defined_functions();
    foreach (array_merge($defined['internal'], $defined['user']) as $name) {
        if (stub_check_is_ours($name)) {
            $functions[strtolower($name)] = stub_check_function(new ReflectionFunction($name));
        }
    }
    ksort($functions);

    $classes = [];
    foreach (array_merge(get_declared_classes(), get_declared_interfaces()) as $name) {
        if (stub_check_is_ours($name)) {
            $classes[strtolower($name)] = stub_check_class(new ReflectionClass($name));
        }
    }
    ksort($classes);

    $constants = [];
    foreach (get_defined_constants() as $name => $value) {
        if (str_starts_with($name, 'OXPHP_')) {
            $constants[$name] = stub_check_literal($value);
        }
    }
    ksort($constants);

    return ['functions' => $functions, 'classes' => $classes, 'constants' => $constants];
}
