# 只在独立副本上运行。程序文件全程独占，禁止启动核心和设置中心。
param([Parameter(Mandatory)][string]$Source)
$ErrorActionPreference = 'Stop'
$updater = Join-Path $PSScriptRoot '..\Update.ps1'
$manifest = [IO.File]::ReadAllText((Join-Path $Source 'package-manifest.json')) | ConvertFrom-Json
$base = [IO.Path]::GetFullPath((Join-Path $PSScriptRoot 'bin'))
$work = Join-Path $base ([Guid]::NewGuid().ToString('N'))
$install = Join-Path $work 'app'
$oldTemp = $env:TEMP
$oldTmp = $env:TMP
$locks = @()

function Test-UpdateCache([string]$Case) {
    $cache = Join-Path $work $Case
    $package = if ($Case -eq 'changed') { Join-Path $cache "package-$([Guid]::NewGuid().ToString('N'))" }
        else { Join-Path $cache 'package-background\unpacked\Atrium' }
    [void][IO.Directory]::CreateDirectory($package)
    foreach ($file in @($manifest.files.path) + @('package-manifest.json')) {
        if ([IO.Path]::IsPathRooted($file) -or $file.Split('\') -contains '..' -or $file.Contains('/')) { throw $file }
        $target = Join-Path $package $file
        [void][IO.Directory]::CreateDirectory([IO.Path]::GetDirectoryName($target))
        if ($Case -eq 'missing' -and $file -eq 'LICENSE') { continue }
        if ($Case -eq 'empty' -and $file.StartsWith('Settings\')) { continue }
        [IO.File]::Copy((Join-Path $Source $file), $target)
    }
    $ready = Join-Path $cache 'ready.json'
    $state = @{ Version = "$($manifest.version).0"; Directory = $package }
    [IO.File]::WriteAllText($ready, ($state | ConvertTo-Json))
    $license = Join-Path $package 'LICENSE'
    $extra = Join-Path $package 'personal.txt'
    $catalog = Join-Path $package 'package-manifest.json'
    $lock = $null
    if ($Case -eq 'invalid') {
        [IO.File]::WriteAllText($catalog, '{')
    } elseif ($Case -eq 'locked') {
        $lock = [IO.File]::Open($catalog, 'Open', 'Read', 'None')
    } elseif ($Case -eq 'changed') {
        [void][IO.Directory]::CreateDirectory((Join-Path $package 'private'))
        [IO.File]::AppendAllText($license, 'updated')
        [IO.File]::WriteAllText($extra, 'keep')
    }
    if ($Case -ne 'missing') { $digest = (Get-FileHash -LiteralPath $license).Hash }
    try {
        & $updater -InstallDirectory $install -PackageDirectory $package -StatePath $ready -WaitForProcessId 0 -StartCore 1
    } finally {
        if ($lock) { $lock.Dispose() }
    }
    $failure = ([IO.File]::ReadAllText((Join-Path $cache 'result.json')) | ConvertFrom-Json).error
    $entry = @(Get-ChildItem -LiteralPath $cache -Filter '*.json' | Where-Object Name -ne 'result.json')
    if ($Case -in @('missing', 'empty')) {
        if ($entry.Count -or !$failure -or (Get-ChildItem -LiteralPath $cache -Directory)) {
            $left = Get-ChildItem -LiteralPath $cache -Recurse -Force | Select-Object -First 10 -ExpandProperty Name
            throw "缺少文件的缓存未清理。$failure $left"
        }
        Write-Host "$Case 缺少文件的缓存已清理。"
        return
    }
    if ($entry.Count -ne 1) { throw "$Case 缓存索引数量为 $($entry.Count)。$failure" }
    $root = ([IO.File]::ReadAllText($entry[0].FullName) | ConvertFrom-Json).Directory
    if (!(Test-Path -LiteralPath $root -PathType Container)) { throw "$Case 索引指向的目录不存在。" }
    if ((Get-FileHash -LiteralPath (Join-Path $root 'LICENSE')).Hash -ne $digest) { throw "$Case 许可证已变化。" }
    if ($Case -eq 'locked') {
        if ($entry[0].Name -ne 'ready.json' -or !$failure) { throw $failure }
    } else {
        if ($entry[0].Name -notlike 'invalid-*.json' -or !$failure.Contains($root)) { throw "$Case 索引或提示不正确。$failure" }
    }
    if ($Case -eq 'changed') {
        if ($failure -notmatch 'LICENSE' -or [IO.File]::Exists((Join-Path $root 'Atrium.exe')) -or
            [IO.Directory]::Exists((Join-Path $root 'Settings')) -or ![IO.Directory]::Exists((Join-Path $root 'private')) -or
            [IO.File]::ReadAllText((Join-Path $root 'personal.txt')) -ne 'keep') { throw "已核实的文件清理异常。$failure" }
    } elseif (![IO.File]::Exists((Join-Path $root 'Atrium.exe'))) { throw "$Case 核心副本丢失。" }
    Write-Host "$Case $($entry[0].Name) $failure"
}

function Test-CacheHandles {
    $root = Join-Path $work 'handles'
    $link = Join-Path $root 'Settings'
    $outside = Join-Path $work 'outside'
    $exe = Join-Path $outside 'Atrium.Settings.exe'
    $license = Join-Path $root 'LICENSE'
    $catalog = Join-Path $root 'package-manifest.json'
    [void][IO.Directory]::CreateDirectory($outside)
    [void][IO.Directory]::CreateDirectory($root)
    [IO.File]::Copy((Join-Path $Source 'Settings\Atrium.Settings.exe'), $exe)
    [IO.File]::Copy((Join-Path $Source 'LICENSE'), $license)
    [IO.File]::Copy((Join-Path $Source 'package-manifest.json'), $catalog)
    $files = New-Object 'System.Collections.Generic.Dictionary[string, System.Collections.Generic.HashSet[string]]' ([StringComparer]::OrdinalIgnoreCase)
    foreach ($entry in $manifest.files) {
        $files[$entry.path] = [Collections.Generic.HashSet[string]]::new()
        [void]$files[$entry.path].Add($entry.sha256)
    }
    $digest = (Get-FileHash -LiteralPath $catalog).Hash.ToLowerInvariant()
    Add-Type -Namespace AtriumChecks -Name CachePath -MemberDefinition @'
        [DllImport("kernel32.dll", CharSet = CharSet.Unicode)]
        public static extern bool MoveFile(string source, string destination);
'@
    $original = Join-Path $work 'original'
    $guard = [Atrium.PackageCache]::new($root)
    try {
        if ([AtriumChecks.CachePath]::MoveFile($root, $original)) { throw '读取清单后更新目录仍然允许改名。' }
    } finally { $guard.Dispose() }
    if (![AtriumChecks.CachePath]::MoveFile($root, $original)) { throw '释放更新目录后仍然无法改名。' }
    [void][IO.Directory]::CreateDirectory($root)
    [IO.File]::Copy((Join-Path $Source 'LICENSE'), $license)
    [IO.File]::Copy((Join-Path $Source 'package-manifest.json'), $catalog)
    [IO.File]::AppendAllText($catalog, ' ')
    $guard = [Atrium.PackageCache]::new($root)
    try { $removed = $guard.Remove($files, $digest) }
    finally { $guard.Dispose() }
    if ($removed -or ![IO.File]::Exists($license) -or ![IO.File]::Exists($catalog)) { throw '删除了另一份更新包中的同名同摘要文件。' }
    Write-Host '认领期间目录不能改名，清单不符时已保留同名同摘要文件。'
    $digest = (Get-FileHash -LiteralPath $catalog).Hash.ToLowerInvariant()
    $writer = [IO.File]::Open($license, 'Open', 'ReadWrite', 'ReadWrite, Delete')
    try {
        New-Item -ItemType Junction -Path $link -Target $outside | Out-Null
        $guard = [Atrium.PackageCache]::new($root)
        try {
            if ($guard.Remove($files, $digest)) { throw '无法清理全部文件时返回值异常。' }
        } finally { $guard.Dispose() }
        if (![IO.File]::Exists($exe) -or ![IO.File]::Exists($license) -or [IO.File]::Exists($catalog) -or
            !([IO.File]::GetAttributes($link) -band [IO.FileAttributes]::ReparsePoint)) { throw '重解析点或占用保护失败。' }
        if ([Atrium.PackageCache]::RemoveFile($exe, $digest)) { throw '删除了摘要不匹配的文件。' }
        Write-Host '已保留重解析点、目标文件、占用中的文件和摘要不匹配的文件。'
    } finally {
        $writer.Dispose()
        if ([IO.Directory]::Exists($link)) { [IO.Directory]::Delete($link) }
    }
}

try {
    [void][IO.Directory]::CreateDirectory((Join-Path $install 'Settings'))
    $env:TEMP = $env:TMP = $work
    foreach ($rel in @('Atrium.exe', 'Settings\Atrium.Settings.exe')) {
        $file = Join-Path $install $rel
        [IO.File]::Copy((Join-Path $Source $rel), $file)
        $locks += [IO.File]::Open($file, 'Open', 'Read', 'None')
    }
    Test-UpdateCache 'missing'
    Test-UpdateCache 'empty'
    Test-UpdateCache 'changed'
    Test-CacheHandles
    Test-UpdateCache 'invalid'
    Test-UpdateCache 'locked'
} finally {
    foreach ($guard in $locks) { $guard.Dispose() }
    $env:TEMP = $oldTemp
    $env:TMP = $oldTmp
    if ([IO.Path]::GetDirectoryName($work) -eq $base -and [IO.Path]::GetFileName($work) -match '^[0-9a-f]{32}$') {
        Remove-Item -LiteralPath $work -Recurse -Force
    }
}
