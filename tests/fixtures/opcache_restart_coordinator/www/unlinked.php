<?php

declare(strict_types=1);

// Scenario J. ?op=fill has OPcache write over the memory a restart has just
// freed; anything else uses the class opcache.preload compiled but could not
// link.
if (($_GET['op'] ?? '') === 'fill') {
    $dir = sys_get_temp_dir() . '/opcache-restart-fill';
    @mkdir($dir);
    for ($i = 0; $i < 300; $i++) {
        $code = "<?php\nclass OpcacheRestartFill{$i}\n{\n";
        for ($p = 0; $p < 30; $p++) {
            $code .= "    public \$p{$p} = 'fill {$i} {$p} " . str_repeat('x', 40) . "';\n";
        }
        file_put_contents("{$dir}/{$i}.php", "{$code}}\n");
        require "{$dir}/{$i}.php";
    }
    echo "filled\n";
    return;
}

require __DIR__ . '/../unlinked/parent.php';
if (!class_exists('OpcacheRestartUnlinkedChild', false)) {
    require __DIR__ . '/../unlinked/child.php';
}
$made = OpcacheRestartUnlinkedChild::make();
echo $made::class, ' ', $made->from, "\n";
