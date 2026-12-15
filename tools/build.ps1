<#
.SYNOPSIS
  Builds Atrium and assembles a portable folder: dist/Atrium/.

.DESCRIPTION
  native (CMake, MSVC) -> settings (dotnet publish, self-contained WinUI 3) -> dist.
  Layout:
    dist/Atrium/Atrium.exe
    dist/Atrium/Settings/Fonts/ (MiSans, D40; the core reads it from there)
    dist/Atrium/Settings/Atrium.Settings.exe (+ runtime)
  -Zip also writes dist/Atrium-<version>-win-x64.zip; -Tests also builds the native tests (ctest).
  -Ninja builds the native core with Ninja (exporting compile_commands.json).
  -NoPackage builds only the native targets and skips settings publish and dist/ packaging.
#>
param(
    [string]$Configuration = "Release",
    [switch]$Zip,
    [switch]$Development,
    [switch]$Tests,
    [switch]$Ninja,
    [switch]$NoPackage
)
$ErrorActionPreference = "Stop"
if ($Zip -and $NoPackage) { throw 'build: -Zip cannot be combined with -NoPackage' }
$root = Split-Path -Parent $PSScriptRoot
$outputRoot = Join-Path $root $(if ($Development) { "dist/Development" } else { "dist" })
$published = Join-Path $outputRoot 'Atrium'
$buildDirectory = if ($Development) { 'native/build/development' } else { 'native/build/win-x64' }
if ($Ninja) { $buildDirectory += '-ninja' }
$developmentFlag = if ($Development) { 'ON' } else { 'OFF' }
$testsFlag = if ($Tests) { 'ON' } else { 'OFF' }
$staging = $null
$complete = $false
$digest = [Security.Cryptography.SHA256]::Create()
try {
    $rootBytes = [Text.Encoding]::UTF8.GetBytes([IO.Path]::GetFullPath($root).ToUpperInvariant())
    $buildId = [BitConverter]::ToString($digest.ComputeHash($rootBytes)).Replace('-', '')
} finally { $digest.Dispose() }
$consoleEncoding = [Console]::OutputEncoding
$owner = $false
$buildMutex = [Threading.Mutex]::new($true, "Local\Atrium.Build.$buildId", [ref]$owner)
if (!$owner) {
    $buildMutex.Dispose()
    throw '当前目录的构建仍在运行，请等待构建完成。'
}

Push-Location $root
try {
    if ($Ninja) {
        # CMake 和 Ninja 必须按同一编码读取 cl /showIncludes 的本地化前缀。
        [Console]::OutputEncoding = [Text.UTF8Encoding]::new($false)
        $cl = Get-Command cl.exe -ErrorAction SilentlyContinue
        if (-not ($cl -and $cl.Source -match '[\\/]x64[\\/]cl\.exe$')) {
            $vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
            $vs = if (Test-Path $vswhere) { & $vswhere -latest -products * -property installationPath 2>$null } else { $null }
            $devShell = if ($vs) { Join-Path $vs 'Common7\Tools\Launch-VsDevShell.ps1' } else { $null }
            if (!$devShell -or !(Test-Path -LiteralPath $devShell -PathType Leaf)) { throw '找不到 Visual Studio x64 开发环境。' }
            & $devShell -Arch amd64 -HostArch amd64 -SkipAutomaticLocation
            $cl = Get-Command cl.exe -ErrorAction SilentlyContinue
            if (-not ($cl -and $cl.Source -match '[\\/]x64[\\/]cl\.exe$')) {
                throw '载入 Visual Studio 开发环境后仍然找不到 x64 版本的 cl.exe。'
            }
        }
    }
    $cachePath = Join-Path $buildDirectory 'CMakeCache.txt'
    if (Test-Path -LiteralPath $cachePath -PathType Leaf) {
        $genLine = Select-String -LiteralPath $cachePath -Pattern '^CMAKE_GENERATOR:INTERNAL=(.+)$' | Select-Object -First 1
        $cachedGen = if ($genLine) { $genLine.Matches[0].Groups[1].Value.Trim() } else { '' }
        if ($cachedGen -and (($Ninja -and $cachedGen -ne 'Ninja') -or (-not $Ninja -and $cachedGen -notlike 'Visual Studio *'))) {
            throw "$buildDirectory 已由 $cachedGen 配置。请将旧构建目录移到其他位置。"
        }
    }
    if ($Ninja) {
        cmake --preset win-x64-ninja -S native -B $buildDirectory "-DCMAKE_BUILD_TYPE=$Configuration" `
            "-DATRIUM_DEVELOPMENT=$developmentFlag" "-DATRIUM_BUILD_TESTS=$testsFlag"
        if ($LASTEXITCODE) { throw "cmake configure failed" }
        cmake --build $buildDirectory
        if ($LASTEXITCODE) { throw "native build failed" }
    } else {
        cmake --preset win-x64 -S native -B $buildDirectory `
            "-DATRIUM_DEVELOPMENT=$developmentFlag" "-DATRIUM_BUILD_TESTS=$testsFlag"
        if ($LASTEXITCODE) { throw "cmake configure failed" }
        cmake --build $buildDirectory --config $Configuration
        if ($LASTEXITCODE) { throw "native build failed" }
    }

    if ($NoPackage) {
        Write-Host "native build ready: $buildDirectory"
        return
    }

    foreach ($path in @((Join-Path $root 'dist'), $outputRoot, $published)) {
        if ((Test-Path -LiteralPath $path) -and ((Get-Item -LiteralPath $path -Force).Attributes -band [IO.FileAttributes]::ReparsePoint)) {
            throw "构建输出目录不能使用重解析点：$path"
        }
    }
    # 完成编译、清单和压缩包后再替换现有产物。失败时可以继续使用之前的构建。
    $staging = Join-Path $outputRoot ('.build-' + [guid]::NewGuid().ToString('N'))
    $dist = Join-Path $staging 'Atrium'
    $previous = Join-Path $staging 'previous'
    New-Item -ItemType Directory -Path $dist -Force | Out-Null
    Copy-Item (Join-Path $root "locales") $dist -Recurse
    $developmentBuild = $Development.IsPresent.ToString().ToLowerInvariant()
    dotnet publish settings/Atrium.Settings/Atrium.Settings.csproj -c $Configuration -p:AtriumDevelopment=$developmentBuild -o (Join-Path $dist "Settings")
    if ($LASTEXITCODE) { throw "settings publish failed" }

    $exe = if ($Ninja) { Join-Path $buildDirectory 'Atrium.exe' } else { Join-Path "$buildDirectory/$Configuration" 'Atrium.exe' }
    Copy-Item $exe $dist
    & (Join-Path $PSScriptRoot 'package-finder.ps1') -Executable (Join-Path (Split-Path $exe) 'AtriumFinder.exe') -Destination $dist
    $indexerExe = if ($Ninja) { Join-Path $buildDirectory 'AtriumIndexer.exe' } else { Join-Path "$buildDirectory/$Configuration" 'AtriumIndexer.exe' }
    Copy-Item $indexerExe $dist
    if ($Development) {
        Set-Content -LiteralPath (Join-Path $dist 'development.txt') -Value 'Development distribution: does not register or change Windows startup.'
    }
    Copy-Item (Join-Path $PSScriptRoot "Uninstall.ps1") $dist
    Copy-Item LICENSE $dist
    $version = (Select-String -Path native/CMakeLists.txt -Pattern 'VERSION (\d+\.\d+\.\d+)').Matches[0].Groups[1].Value
    $distFull = [IO.Path]::GetFullPath($dist).TrimEnd('\')
    $manifestEntries = [System.Collections.Generic.List[object]]::new()
    $sha = [System.Security.Cryptography.SHA256]::Create()
    try {
        $relPaths = [System.Collections.Generic.List[string]]::new()
        foreach ($file in @(Get-ChildItem -LiteralPath $distFull -Recurse -File -Force)) {
            $rel = $file.FullName.Substring($distFull.Length + 1).Replace('/', '\')
            if ($rel -ieq 'package-manifest.json' -or $rel -ieq 'development.txt') { continue }
            $relPaths.Add($rel)
        }
        $relPaths.Sort([StringComparer]::OrdinalIgnoreCase)
        foreach ($rel in $relPaths) {
            $stream = [IO.File]::OpenRead((Join-Path $distFull $rel))
            try {
                $hash = [BitConverter]::ToString($sha.ComputeHash($stream)).Replace('-', '').ToLowerInvariant()
            } finally {
                $stream.Dispose()
            }
            $manifestEntries.Add([ordered]@{ path = $rel; sha256 = $hash })
        }
    } finally {
        $sha.Dispose()
    }
    $manifestJson = ([ordered]@{ schema = 1; version = $version; files = $manifestEntries } | ConvertTo-Json -Depth 4) -replace "`r`n", "`n"
    [IO.File]::WriteAllText((Join-Path $distFull 'package-manifest.json'), $manifestJson + "`n", (New-Object System.Text.UTF8Encoding $false))

    if ($Zip) {
        Add-Type -AssemblyName System.IO.Compression.FileSystem
        $archive = Join-Path $staging 'package.zip'
        $zipName = if ($Development) { "Atrium-$version-development-win-x64.zip" } else { "Atrium-$version-win-x64.zip" }
        $zipPath = Join-Path $outputRoot $zipName
        [IO.Compression.ZipFile]::CreateFromDirectory($dist, $archive, [IO.Compression.CompressionLevel]::Optimal, $true)
    }
    $busy = @(Get-Process -Name Atrium,Atrium.Settings,AtriumFinder -ErrorAction SilentlyContinue |
        Where-Object { $_.Path -and $_.Path.StartsWith($published + '\', [StringComparison]::OrdinalIgnoreCase) })
    if ($busy) { throw "请先关闭正在使用 $published 的程序，进程编号为 $($busy.Id -join ', ')。" }
    if ([IO.Directory]::Exists($published)) { [IO.Directory]::Move($published, $previous) }
    $replaced = $false
    try {
        [IO.Directory]::Move($dist, $published)
        $replaced = $true
        if ($Zip) {
            if ([IO.File]::Exists($zipPath)) { [IO.File]::Replace($archive, $zipPath, (Join-Path $staging 'previous.zip')) }
            else { [IO.File]::Move($archive, $zipPath) }
            Write-Host "已生成 $zipPath"
        }
        $complete = $true
    } finally {
        if (!$complete) {
            if ($replaced) { [IO.Directory]::Move($published, $dist) }
            if ([IO.Directory]::Exists($previous)) { [IO.Directory]::Move($previous, $published) }
        }
    }
    Write-Host "已生成 $published"
}
finally {
    if ($Ninja) { [Console]::OutputEncoding = $consoleEncoding }
    $buildMutex.ReleaseMutex()
    $buildMutex.Dispose()
    if ($staging -and [IO.Directory]::Exists($staging) -and ($complete -or ![IO.Directory]::Exists($previous))) {
        $actual = (Resolve-Path -LiteralPath $staging).Path
        if ([IO.Path]::GetDirectoryName($actual) -eq $outputRoot -and [IO.Path]::GetFileName($actual) -match '^\.build-[a-f0-9]{32}$') {
            Remove-Item -LiteralPath $actual -Recurse -Force
        }
    }
    Pop-Location
}
