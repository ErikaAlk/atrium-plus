# 只在独立副本上运行。程序文件全程独占，禁止启动核心和设置中心。
param([Parameter(Mandatory)][string]$Source, [ValidateSet('busy', 'result-locked', 'published')][string]$RetryCase)
$ErrorActionPreference = 'Stop'
$updater = Join-Path $PSScriptRoot '..\Update.ps1'
$manifest = [IO.File]::ReadAllText((Join-Path $Source 'package-manifest.json')) | ConvertFrom-Json
$base = [IO.Path]::GetFullPath((Join-Path $PSScriptRoot 'bin'))
$work = Join-Path $base ([Guid]::NewGuid().ToString('N'))
$install = Join-Path $work 'app'
$oldTemp = $env:TEMP
$oldTmp = $env:TMP
$locks = @()

function Test-UpdateRetry([string]$Case, [string]$Cache, [string]$Package, [string]$Ready) {
    $result = Join-Path $Cache 'result.json'
    $oldError = '{"error":"上一条提示"}'
    $resultLock = $null
    $mutex = $null
    $acquired = $false
    $engine = [PowerShell]::Create()
    try {
        if ($Case -eq 'result-locked') {
            [IO.File]::WriteAllText($result, $oldError)
            $resultLock = [IO.File]::Open($result, 'Open', 'Read', 'None')
        }
        $sourceBytes = [Text.Encoding]::UTF8.GetBytes($install.ToUpperInvariant())
        $stream = [IO.MemoryStream]::new($sourceBytes)
        try { $key = (Get-FileHash -InputStream $stream).Hash.Substring(0, 16) }
        finally { $stream.Dispose() }
        $mutex = [Threading.Mutex]::new($false, "Local\Atrium.Update.$key")
        [void]$engine.AddCommand($updater).AddParameters(@{
            InstallDirectory = $install; PackageDirectory = $Package; StatePath = $Ready; WaitForProcessId = 0; StartCore = '1'
        })
        $operation = $engine.BeginInvoke()
        $timer = [Diagnostics.Stopwatch]::StartNew()
        while (![IO.Directory]::GetFiles($Cache, 'install-*.json').Length -and
            $timer.ElapsedMilliseconds -lt 15000 -and !$operation.AsyncWaitHandle.WaitOne(10)) { }
        if (![IO.Directory]::GetFiles($Cache, 'install-*.json').Length) {
            if ($operation.IsCompleted) { [void]$engine.EndInvoke($operation) }
            $details = if ([IO.File]::Exists($result)) { [IO.File]::ReadAllText($result) } else { $engine.Streams.Error }
            throw "未认领就绪索引。$details"
        }
        $acquired = $mutex.WaitOne(15000)
        if (!$acquired) { throw '未取得下载互斥量。' }
        if ([IO.File]::Exists($Ready)) { throw '取得下载互斥量时原更新索引已经恢复。' }
        if ($Case -eq 'published') {
            $next = Join-Path $Cache "package-$([Guid]::NewGuid().ToString('N'))"
            [void][IO.Directory]::CreateDirectory($next)
            $published = @{ Version = "$($manifest.version).0"; Directory = $next } | ConvertTo-Json
            [IO.File]::WriteAllText($Ready, $published)
        } elseif ($Case -eq 'result-locked') {
            $mutex.ReleaseMutex()
            $acquired = $false
        }
        if (!$operation.AsyncWaitHandle.WaitOne(45000)) { throw '等待下载互斥量导致恢复超时。' }
        [void]$engine.EndInvoke($operation)
        if ($engine.Streams.Error.Count) { throw $engine.Streams.Error[0] }
        if (![IO.File]::Exists($Ready)) { throw "$Case 未恢复已认领的更新包。" }
        if ($Case -eq 'result-locked' -and !($engine.Streams.Warning.Message -match 'result\.json')) { throw '写入失败未报告原始错误。' }
    } finally {
        if ($acquired) { $mutex.ReleaseMutex() }
        if ($mutex) { $mutex.Dispose() }
        if ($resultLock) { $resultLock.Dispose() }
        $engine.Dispose()
    }
    if ($Case -eq 'published') {
        if ([IO.File]::ReadAllText($Ready) -cne $published) { throw '覆盖了新的就绪索引。' }
        Write-Host '新下载的就绪索引已保留。'
        return
    }
    if ($Case -eq 'result-locked' -and ([IO.File]::ReadAllText($result) -cne $oldError -or
        (Get-ChildItem -LiteralPath $Cache -Filter '*.tmp'))) { throw '原始提示遭到覆盖或留下临时文件。' }
    $root = ([IO.File]::ReadAllText($Ready) | ConvertFrom-Json).Directory
    if ($root -eq $Package -or !(Test-Path -LiteralPath (Join-Path $root 'package-manifest.json'))) { throw '就绪索引未指向已认领的目录。' }
    & $updater -InstallDirectory $install -PackageDirectory $root -StatePath $Ready -WaitForProcessId 0 -StartCore 1
    $retried = ([IO.File]::ReadAllText($Ready) | ConvertFrom-Json).Directory
    $failure = ([IO.File]::ReadAllText($result) | ConvertFrom-Json).error
    if (!$failure -or $failure -eq '上一条提示' -or $retried -eq $root -or !(Test-Path -LiteralPath (Join-Path $retried 'Atrium.exe'))) {
        throw "$Case 解锁后未再次认领有效更新包并报告安装文件冲突。$failure"
    }
    Write-Host "$Case 解锁后可重试。"
}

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
    if ($Case -in @('result-locked', 'busy', 'published')) {
        Test-UpdateRetry $Case $cache $package $ready
        return
    }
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
    $backup = Join-Path $work 'backup'
    [void][IO.Directory]::CreateDirectory($backup)
    $stage = [Atrium.PackageCache]::new($backup)
    try {
        $stage.Prepare('Settings\Atrium.Settings.exe')
        $file = [Atrium.PackageCache]::Protect($exe, $files['Settings\Atrium.Settings.exe'])
        try {
            [Atrium.PackageCache]::Move($file.SafeFileHandle, (Join-Path $backup 'Settings\Atrium.Settings.exe'))
            [Atrium.PackageCache]::Move($file.SafeFileHandle, $exe)
        } finally { $file.Dispose() }
    } finally { $stage.CloseStage() }
    if (![IO.File]::Exists($exe) -or [IO.Directory]::Exists($backup)) { throw '更新备份和还原检查失败。' }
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
    if ($RetryCase) { Test-UpdateCache $RetryCase; return }
    Test-UpdateCache 'missing'
    Test-UpdateCache 'empty'
    Test-UpdateCache 'changed'
    Test-CacheHandles
    Test-UpdateCache 'invalid'
    Test-UpdateCache 'locked'
    Test-UpdateCache 'busy'
    Test-UpdateCache 'result-locked'
    Test-UpdateCache 'published'
} finally {
    foreach ($guard in $locks) { $guard.Dispose() }
    $env:TEMP = $oldTemp
    $env:TMP = $oldTmp
    if ([IO.Path]::GetDirectoryName($work) -eq $base -and [IO.Path]::GetFileName($work) -match '^[0-9a-f]{32}$') {
        Remove-Item -LiteralPath $work -Recurse -Force
    }
}
