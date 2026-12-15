param([Parameter(Mandatory)][string]$Directory)
$ErrorActionPreference = 'Stop'
foreach ($file in @('AtriumFinder.exe', 'icons\folder default.png', 'LICENSE', 'README.md', 'source.zip')) {
    $path = Join-Path $Directory $file
    if (![IO.File]::Exists($path) -or (Get-Item -LiteralPath $path).Length -eq 0) {
        throw "访达发行文件缺失或为空：$file"
    }
}
Add-Type -AssemblyName System.IO.Compression.FileSystem
$source = [IO.Compression.ZipFile]::OpenRead((Join-Path $Directory 'source.zip'))
try {
    foreach ($file in @('native/CMakeLists.txt', 'native/CMakePresets.json', 'native/core/CMakeLists.txt',
        'native/finder/CMakeLists.txt', 'native/finder/src/finder/main.cpp', 'native/finder/LICENSE',
        'native/finder/rust/Cargo.toml', 'native/finder/rust/Cargo.lock', 'native/finder/rust/analysis.rs',
        'native/finder/rust/metadata.rs', 'native/core/render/shaders/glass.hlsl')) {
        $entry = $source.GetEntry($file)
        if (!$entry -or !$entry.Length) { throw "访达源码包缺少文件或文件为空：$file" }
    }
} finally { $source.Dispose() }
