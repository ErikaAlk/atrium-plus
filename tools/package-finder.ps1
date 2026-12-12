param([Parameter(Mandatory)][string]$Executable, [Parameter(Mandatory)][string]$Destination)
$ErrorActionPreference = 'Stop'
Add-Type -AssemblyName System.IO.Compression, System.IO.Compression.FileSystem
$root = [IO.Path]::GetFullPath((Join-Path $PSScriptRoot '..'))
$folder = New-Item -ItemType Directory -Force -Path (Join-Path $Destination 'Finder')
Copy-Item -LiteralPath (Join-Path $root 'native/finder/icons') -Destination $folder -Recurse -Force
Copy-Item -LiteralPath $Executable -Destination (Join-Path $folder 'AtriumFinder.exe') -Force
Copy-Item -LiteralPath (Join-Path $root 'native/finder/LICENSE') -Destination $folder -Force
Copy-Item -LiteralPath (Join-Path $root 'native/finder/README.md') -Destination $folder -Force
$paths = git -C $root ls-files --cached --others --exclude-standard -- native assets/fonts LICENSE
if ($LASTEXITCODE) { throw '无法枚举访达对应源码。' }
$stream = [IO.File]::Open((Join-Path $folder 'source.zip'), [IO.FileMode]::Create)
$zip = [IO.Compression.ZipArchive]::new($stream, [IO.Compression.ZipArchiveMode]::Create)
try {
    foreach ($relative in $paths) {
        $path = Join-Path $root $relative
        if ([IO.File]::Exists($path)) {
            [IO.Compression.ZipFileExtensions]::CreateEntryFromFile($zip, $path, $relative) | Out-Null
        }
    }
} finally { $zip.Dispose(); $stream.Dispose() }
& (Join-Path $PSScriptRoot 'verify-finder.ps1') -Directory $folder.FullName
