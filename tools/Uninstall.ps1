# Removes this distribution only. Personal settings and widget layouts are retained.
param(
    [switch]$Confirmed,
    [switch]$Quiet,
    [string]$LegacyManifestPath = ''
)

$ErrorActionPreference = 'Stop'
Add-Type -AssemblyName System.Windows.Forms
if (-not ('AtriumUninstallNative' -as [type])) {
    Add-Type -TypeDefinition @'
using System;
using System.Collections.Generic;
using System.Runtime.InteropServices;

public static class AtriumUninstallNative
{
    private delegate bool EnumWindowsProc(IntPtr hwnd, IntPtr lparam);
    [DllImport("user32.dll")] private static extern bool EnumWindows(EnumWindowsProc proc, IntPtr lparam);
    [DllImport("user32.dll")] private static extern uint GetWindowThreadProcessId(IntPtr hwnd, out uint processId);
    [DllImport("user32.dll")] private static extern bool PostMessage(IntPtr hwnd, uint msg, UIntPtr wparam, IntPtr lparam);

    public static void PostCloseForUninstall(int pid)
    {
        var handles = new List<IntPtr>();
        EnumWindows((hwnd, _) =>
        {
            uint owner = 0;
            GetWindowThreadProcessId(hwnd, out owner);
            if (owner == (uint)pid) handles.Add(hwnd);
            return true;
        }, IntPtr.Zero);
        foreach (IntPtr hwnd in handles)
            PostMessage(hwnd, 0x8000 + 32, UIntPtr.Zero, IntPtr.Zero);
    }
}
'@
}

function Get-StringSha256Prefix([string]$Text) {
    $sha = [System.Security.Cryptography.SHA256]::Create()
    try {
        $bytes = [Text.Encoding]::UTF8.GetBytes($Text)
        return ([BitConverter]::ToString($sha.ComputeHash($bytes))).Replace('-', '').Substring(0, 16)
    } finally { $sha.Dispose() }
}

function Get-FileSha256([string]$Path) {
    $sha = [System.Security.Cryptography.SHA256]::Create()
    try {
        $share = [IO.FileShare]::ReadWrite -bor [IO.FileShare]::Delete
        $stream = [IO.File]::Open($Path, [IO.FileMode]::Open, [IO.FileAccess]::Read, $share)
        try { return ([BitConverter]::ToString($sha.ComputeHash($stream))).Replace('-', '').ToLowerInvariant() }
        finally { $stream.Dispose() }
    } finally { $sha.Dispose() }
}

function Normalize-ManifestRelPath([string]$Rel, [string]$RootDir) {
    if ([string]::IsNullOrWhiteSpace($Rel) -or [IO.Path]::IsPathRooted($Rel) -or
        $Rel.StartsWith('\') -or $Rel.StartsWith('/') -or $Rel.EndsWith('\') -or $Rel.EndsWith('/')) {
        throw "安装包清单路径无效：$Rel"
    }
    $norm = $Rel.Replace('/', '\')
    if ($norm.Split('\') | Where-Object { $_ -eq '' -or $_ -eq '.' -or $_ -eq '..' }) {
        throw "安装包清单路径越界：$Rel"
    }
    $fullRoot = $RootDir.TrimEnd('\') + '\'
    $full = [IO.Path]::GetFullPath((Join-Path $RootDir $norm))
    if (!$full.StartsWith($fullRoot, [StringComparison]::OrdinalIgnoreCase)) {
        throw "安装包清单路径越界：$Rel"
    }
    return $norm
}

function Add-ExpectedHash($Map, [string]$Rel, [string]$Sha) {
    if ($Sha -cnotmatch '^[0-9a-f]{64}$') { throw "安装包清单摘要格式无效：$Rel" }
    if (!$Map.ContainsKey($Rel)) {
        $Map[$Rel] = New-Object 'System.Collections.Generic.HashSet[string]' ([StringComparer]::Ordinal)
    }
    [void]$Map[$Rel].Add($Sha)
}

function Read-PackageManifest([string]$RootDir, [string]$Label) {
    $manifestPath = Join-Path $RootDir 'package-manifest.json'
    if (!(Test-Path -LiteralPath $manifestPath -PathType Leaf)) {
        throw "${Label}缺少 package-manifest.json。"
    }
    try {
        $manifest = Get-Content -LiteralPath $manifestPath -Raw -Encoding UTF8 | ConvertFrom-Json
    } catch {
        throw "${Label}的 package-manifest.json 已损坏：$($_.Exception.Message)"
    }
    if ($null -eq $manifest -or (($manifest.schema -isnot [int]) -and ($manifest.schema -isnot [long])) -or
        $manifest.schema -ne 1 -or [string]::IsNullOrWhiteSpace([string]$manifest.version)) {
        throw "${Label}的 package-manifest.json 格式或 schema 不受支持。"
    }
    $entries = @($manifest.files)
    if ($entries.Count -eq 0) { throw "${Label}的 package-manifest.json 文件列表为空。" }
    $map = New-Object 'System.Collections.Generic.Dictionary[string, System.Collections.Generic.HashSet[string]]' (
        [StringComparer]::OrdinalIgnoreCase)
    foreach ($entry in $entries) {
        $norm = Normalize-ManifestRelPath ([string]$entry.path) $RootDir
        if ($map.ContainsKey($norm)) { throw "${Label}的 package-manifest.json 包含重复路径：$norm" }
        Add-ExpectedHash $map $norm ([string]$entry.sha256)
    }
    return $map
}

function Read-LegacyHashCatalog([string]$CatalogPath, [string]$RootDir) {
    try {
        $catalog = Get-Content -LiteralPath $CatalogPath -Raw -Encoding UTF8 | ConvertFrom-Json
    } catch {
        throw "已知旧版清单已损坏：$($_.Exception.Message)"
    }
    if ($null -eq $catalog -or (($catalog.schema -isnot [int]) -and ($catalog.schema -isnot [long])) -or
        $catalog.schema -ne 1 -or $null -eq $catalog.releases) {
        throw '已知旧版清单格式或 schema 不受支持。'
    }
    $map = New-Object 'System.Collections.Generic.Dictionary[string, System.Collections.Generic.HashSet[string]]' (
        [StringComparer]::OrdinalIgnoreCase)
    foreach ($release in @($catalog.releases)) {
        if ($null -eq $release -or $null -eq $release.files) { continue }
        foreach ($entry in @($release.files)) {
            $norm = Normalize-ManifestRelPath ([string]$entry.path) $RootDir
            Add-ExpectedHash $map $norm ([string]$entry.sha256)
        }
    }
    return $map
}

function Resolve-LegacyHashCatalog([string]$ExplicitPath, [string[]]$DefaultCandidates, [string]$RootDir) {
    if (![string]::IsNullOrWhiteSpace($ExplicitPath)) {
        if (!(Test-Path -LiteralPath $ExplicitPath -PathType Leaf)) {
            throw "找不到指定的旧版清单：$ExplicitPath"
        }
        return Read-LegacyHashCatalog $ExplicitPath $RootDir
    }
    foreach ($candidate in $DefaultCandidates) {
        if ($candidate -and (Test-Path -LiteralPath $candidate -PathType Leaf)) {
            return Read-LegacyHashCatalog $candidate $RootDir
        }
    }
    return New-Object 'System.Collections.Generic.Dictionary[string, System.Collections.Generic.HashSet[string]]' (
        [StringComparer]::OrdinalIgnoreCase)
}

function Assert-FinderClosed([string]$Executable) {
    $active = Get-Process -Name 'AtriumFinder' -ErrorAction SilentlyContinue | Where-Object {
        [string]::Equals($_.Path, $Executable, [StringComparison]::OrdinalIgnoreCase)
    }
    if ($active) { throw '请等待访达完成文件操作，关闭此安装目录的访达窗口后重试卸载。' }
}

function Protect-PackageFiles($Files, $Guards) {
    # 任何文件仍有写入者时，原路径和注册信息均保持不变。
    foreach ($path in $Files) {
        $Guards[$path] = [IO.File]::Open($path, 'Open', 'Read', 'Read')
    }
}

function Stage-PackageFiles($Files, $Hashes, $Guards, $Staged, $Preserved) {
    foreach ($path in $Files) {
        $pending = Join-Path ([IO.Path]::GetDirectoryName($path)) ('.atrium-uninstall-' + [Guid]::NewGuid().ToString('N'))
        $Guards[$path].Dispose()
        [IO.File]::Move($path, $pending)
        $Staged.Add($path, $pending)
        $Guards[$path] = [IO.File]::Open($pending, 'Open', 'Read', ([IO.FileShare]::Read -bor [IO.FileShare]::Delete))
        if ((Get-FileSha256 $pending) -ceq $Hashes[$path]) { continue }
        if (![IO.File]::Exists($path) -and ![IO.Directory]::Exists($path)) {
            [IO.File]::Move($pending, $path)
            $Preserved.Add($path)
        } else { $Preserved.Add($pending) }
        $Staged.Remove($path)
    }
}

function Restore-StagedFiles($Staged, $Preserved) {
    foreach ($path in $Staged.Keys) {
        $pending = $Staged[$path]
        if (![IO.File]::Exists($pending)) { continue }
        if (![IO.File]::Exists($path) -and ![IO.Directory]::Exists($path)) {
            Rename-Item -LiteralPath $pending -NewName ([IO.Path]::GetFileName($path)) -ErrorAction Continue
        }
        if ([IO.File]::Exists($pending)) { $Preserved.Add($pending) }
    }
}

function Restore-FinderPath([string]$Finder, [string]$ExpectedHash, $Guards, $Staged) {
    # 访达使用 GetModuleFileNameW 核对关联命令。全部文件暂存成功后，仅访达需要恢复原名运行。
    if (!$Staged.ContainsKey($Finder)) { throw "访达文件已改变，请检查 $Finder 后重试。" }
    [IO.File]::Move($Staged[$Finder], $Finder)
    $Staged.Remove($Finder)
    $Guards[$Finder].Dispose()
    Protect-PackageFiles @($Finder) $Guards
    if ((Get-FileSha256 $Finder) -cne $ExpectedHash) { throw "访达文件已经改变，已保留在 $Finder。" }
}

$installMutex = $null
$installMutexAcquired = $false
$failure = $null
$guards = @{}
$staged = @{}
$preserved = New-Object 'System.Collections.Generic.List[string]'
try {
    $installRoot = [IO.Path]::GetFullPath($PSScriptRoot).TrimEnd('\')
    $coreExe = Join-Path $installRoot 'Atrium.exe'
    $settingsExe = Join-Path $installRoot 'Settings\Atrium.Settings.exe'
    $manifestPath = Join-Path $installRoot 'package-manifest.json'
    if (!$installRoot -or $installRoot -eq [IO.Path]::GetPathRoot($installRoot).TrimEnd('\')) {
        throw '请从 Atrium Plus 安装目录运行卸载程序。'
    }
    $hasBothExes = (Test-Path -LiteralPath $coreExe -PathType Leaf) -and (Test-Path -LiteralPath $settingsExe -PathType Leaf)
    $hasManifest = Test-Path -LiteralPath $manifestPath -PathType Leaf

    if (!$Confirmed) {
        if (!$hasBothExes -and !$hasManifest) {
            throw '请从 Atrium Plus 安装目录运行卸载程序。'
        }
        $answer = [Windows.Forms.MessageBox]::Show(
            '卸载 Atrium Plus？个人设置和桌面小组件布局将会保留。',
            'Atrium Plus', 'YesNo', 'Question', 'Button2')
        if ($answer -ne [Windows.Forms.DialogResult]::Yes) { exit 0 }
    }

    $installHash = Get-StringSha256Prefix ($installRoot.ToUpperInvariant())
    $installMutex = New-Object System.Threading.Mutex($false, "Local\Atrium.Update.Install.$installHash")
    try {
        $installMutexAcquired = $installMutex.WaitOne(0)
    } catch [System.Threading.AbandonedMutexException] {
        $installMutexAcquired = $true
    }
    if (!$installMutexAcquired) { throw '当前安装目录正在执行更新或卸载，请等待其完成后重试。' }

    $hasBothExes = (Test-Path -LiteralPath $coreExe -PathType Leaf) -and (Test-Path -LiteralPath $settingsExe -PathType Leaf)
    $hasManifest = Test-Path -LiteralPath $manifestPath -PathType Leaf
    if (!$hasBothExes -and !$hasManifest) {
        throw '请从 Atrium Plus 安装目录运行卸载程序。'
    }

    # Resolve and verify ownership by path + SHA-256 before stopping running apps or deleting files.
    $filesToDelete = New-Object 'System.Collections.Generic.List[string]'
    $verifiedHashes = New-Object 'System.Collections.Generic.Dictionary[string,string]' ([StringComparer]::OrdinalIgnoreCase)
    $seenFiles = New-Object 'System.Collections.Generic.HashSet[string]' ([StringComparer]::OrdinalIgnoreCase)
    if ($hasManifest) {
        $manifestHash = Get-FileSha256 $manifestPath
        $ownedHashes = Read-PackageManifest $installRoot '当前安装目录'
        if (!$hasBothExes -and (!$ownedHashes.ContainsKey('Atrium.exe') -or !$ownedHashes.ContainsKey('Settings\Atrium.Settings.exe'))) {
            throw '请从 Atrium Plus 安装目录运行卸载程序。'
        }
    } else {
        $catalogCandidates = @((Join-Path $installRoot 'Settings\legacy-manifests.json'), (Join-Path $PSScriptRoot 'legacy-manifests.json'))
        $ownedHashes = Resolve-LegacyHashCatalog $LegacyManifestPath $catalogCandidates $installRoot
    }
    $regularFiles = New-Object 'System.Collections.Generic.List[string]'
    $deferredOwned = New-Object 'System.Collections.Generic.List[string]'
    $selfUninstall = $null
    $verifiedOwnedCount = 0
    foreach ($file in @(Get-ChildItem -LiteralPath $installRoot -Recurse -File -Force)) {
        $rel = $file.FullName.Substring($installRoot.Length + 1).Replace('/', '\')
        if ($rel -ieq 'package-manifest.json' -or $rel -ieq 'development.txt') { continue }
        if (!$ownedHashes.ContainsKey($rel)) { continue }
        $actual = Get-FileSha256 $file.FullName
        if ($ownedHashes[$rel].Contains($actual)) {
            $verifiedOwnedCount++
            $verifiedHashes.Add($file.FullName, $actual)
            if ($rel -ieq 'Uninstall.ps1') {
                $selfUninstall = $file.FullName
            } elseif ($rel -ieq 'Settings\legacy-manifests.json' -or $rel -ieq 'legacy-manifests.json') {
                if ($seenFiles.Add($file.FullName)) { $deferredOwned.Add($file.FullName) }
            } else {
                if ($seenFiles.Add($file.FullName)) { $regularFiles.Add($file.FullName) }
            }
        }
    }
    if ($verifiedOwnedCount -eq 0) {
        $reason = if ($hasManifest) {
            'package-manifest.json 中没有任何未修改的官方文件与当前目录匹配，已取消卸载并保留全部文件。'
        } else {
            '缺少 package-manifest.json 且未匹配到已知旧版安装包文件，已取消卸载并保留全部文件。'
        }
        throw $reason
    }
    foreach ($full in @($regularFiles | Sort-Object)) { $filesToDelete.Add($full) }
    foreach ($full in @($deferredOwned | Sort-Object)) { $filesToDelete.Add($full) }
    if ($hasManifest) {
        foreach ($extra in @('development.txt', 'package-manifest.json')) {
            $norm = Normalize-ManifestRelPath $extra $installRoot
            $full = Join-Path $installRoot $norm
            if ((Test-Path -LiteralPath $full -PathType Leaf) -and $seenFiles.Add($full)) {
                $verifiedHashes[$full] = if ($extra -eq 'package-manifest.json') { $manifestHash } else { Get-FileSha256 $full }
                $filesToDelete.Add($full)
            }
        }
    }
    if ($selfUninstall -and $seenFiles.Add($selfUninstall)) { $filesToDelete.Add($selfUninstall) }

    $finder = Join-Path $installRoot 'Finder\AtriumFinder.exe'
    Assert-FinderClosed $finder
    $settings = @(Get-Process -Name 'Atrium.Settings' -ErrorAction SilentlyContinue | Where-Object {
        try { $_.Path -and [string]::Equals($_.Path, $settingsExe, [StringComparison]::OrdinalIgnoreCase) } catch { $false }
    })
    foreach ($process in $settings) {
        try {
            if ($Confirmed) {
                [AtriumUninstallNative]::PostCloseForUninstall($process.Id)
            } else {
                [void]$process.CloseMainWindow()
            }
            if (!$process.WaitForExit(10000)) { throw '请关闭 Atrium Plus 设置中心后重试。' }
        } finally { $process.Dispose() }
    }
    $running = @(Get-Process -Name 'Atrium' -ErrorAction SilentlyContinue | Where-Object { $_.Path -eq $coreExe })
    if ($running.Count) {
        $instances = @(Get-CimInstance -ClassName Win32_Process -Filter "Name='Atrium.exe'" |
            Where-Object { $_.ProcessId -in $running.Id -and $_.ExecutablePath -eq $coreExe })
        if ($instances.Count -ne $running.Count -or ($instances | Where-Object { !$_.CommandLine -or $_.CommandLine.Contains('--data-dir') })) {
            throw '无法确认此目录中运行的 Atrium 正在使用默认数据目录。请先关闭该实例再卸载。'
        }
        if (!$verifiedHashes.ContainsKey($coreExe) -or (Get-FileSha256 $coreExe) -cne $verifiedHashes[$coreExe]) {
            throw "无法核验正在运行的程序，请手动关闭后重试。文件已保留在 $coreExe。"
        }
        $quit = Start-Process -FilePath $coreExe -ArgumentList '--exit' -WindowStyle Hidden -PassThru
        try {
            if (!$quit.WaitForExit(15000) -or $quit.ExitCode -ne 0) { throw 'Atrium Plus 未能退出，请关闭后重试。' }
        } finally { $quit.Dispose() }
        foreach ($process in $running) {
            if (!$process.WaitForExit(5000)) { throw '请关闭 Atrium Plus 后重试卸载。' }
        }
    }
    $appKey = 'HKCU:\Software\Microsoft\Windows\CurrentVersion\Uninstall\Atrium'
    $registeredLocation = (Get-ItemProperty -LiteralPath $appKey -ErrorAction SilentlyContinue).InstallLocation
    $normalizedRegistered = ''
    if (![string]::IsNullOrWhiteSpace($registeredLocation)) {
        try { $normalizedRegistered = [IO.Path]::GetFullPath($registeredLocation).TrimEnd('\') }
        catch { $normalizedRegistered = $registeredLocation.TrimEnd('\') }
    }
    $ownsSharedInstall = [string]::IsNullOrWhiteSpace($normalizedRegistered) -or
        [string]::Equals($normalizedRegistered, $installRoot, [StringComparison]::OrdinalIgnoreCase)
    $indexerExe = Join-Path $installRoot 'AtriumIndexer.exe'
    $indexerService = Get-Service -Name 'AtriumIndexer' -ErrorAction SilentlyContinue
    if ($ownsSharedInstall -and $indexerService -and (Test-Path -LiteralPath $indexerExe -PathType Leaf)) {
        if (!$verifiedHashes.ContainsKey($indexerExe) -or (Get-FileSha256 $indexerExe) -cne $verifiedHashes[$indexerExe]) {
            throw "无法核验增强搜索程序，文件已保留在 $indexerExe。"
        }
        $isAdmin = ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole(
            [Security.Principal.WindowsBuiltInRole]::Administrator)
        $uninstArgs = @{ FilePath = $indexerExe; ArgumentList = '--uninstall'; WindowStyle = 'Hidden'; PassThru = $true }
        if (!$isAdmin) { $uninstArgs['Verb'] = 'RunAs' }
        $uninst = Start-Process @uninstArgs
        try {
            if (!$uninst.WaitForExit(30000) -or $uninst.ExitCode -ne 0) {
                throw '未能卸载 Atrium Plus 增强搜索服务，请确认权限后重试。'
            }
        } finally { $uninst.Dispose() }
    }

    Assert-FinderClosed $finder
    Protect-PackageFiles $filesToDelete $guards
    Stage-PackageFiles $filesToDelete $verifiedHashes $guards $staged $preserved
    if ($verifiedHashes.ContainsKey($finder)) {
        Restore-FinderPath $finder $verifiedHashes[$finder] $guards $staged
        $restore = Start-Process -FilePath $finder -ArgumentList '--restore-default' -WindowStyle Hidden -Wait -PassThru
        try {
            if ($restore.ExitCode) { throw "无法还原访达的文件夹关联（$($restore.ExitCode)）。" }
        } finally { $restore.Dispose() }
        Stage-PackageFiles @($finder) $verifiedHashes $guards $staged $preserved
    }
    $shell = New-Object -ComObject WScript.Shell
    $programs = [Environment]::GetFolderPath('Programs')
    foreach ($name in @('Atrium Plus.lnk', 'Atrium.lnk', 'Atrium.Core.lnk')) {
        $shortcut = Join-Path $programs $name
        if (Test-Path -LiteralPath $shortcut) {
            $target = $shell.CreateShortcut($shortcut).TargetPath
            if ($target -eq $coreExe -or $target -eq (Join-Path $installRoot 'Atrium.Core.exe')) {
                Remove-Item -LiteralPath $shortcut -Force
            }
        }
    }
    $taskName = 'Atrium Startup-' + [Security.Principal.WindowsIdentity]::GetCurrent().User.Value
    $task = Get-ScheduledTask -TaskPath '\' -TaskName $taskName -ErrorAction SilentlyContinue
    if ($task -and $task.Actions.Count -gt 0 -and $task.Actions[0].Execute -and
        $task.Actions[0].Execute.Trim('"') -eq $coreExe) {
        Unregister-ScheduledTask -TaskPath '\' -TaskName $taskName -Confirm:$false
    }
    $runKey = 'HKCU:\Software\Microsoft\Windows\CurrentVersion\Run'
    $startup = (Get-ItemProperty -LiteralPath $runKey -Name Atrium -ErrorAction SilentlyContinue).Atrium
    if ($startup -eq ('"' + $coreExe + '"') -or $startup -eq ('"' + (Join-Path $installRoot 'Atrium.Core.exe') + '"')) {
        Remove-ItemProperty -LiteralPath $runKey -Name Atrium
    }

    $packageDirs = New-Object 'System.Collections.Generic.HashSet[string]' ([StringComparer]::OrdinalIgnoreCase)
    foreach ($file in $filesToDelete) {
        if (!$staged.ContainsKey($file)) { continue }
        Remove-Item -LiteralPath $staged[$file] -Force
        $guards[$file].Dispose()
        $staged.Remove($file)
        $dir = [IO.Path]::GetDirectoryName($file)
        while ($dir -and $dir -ine $installRoot -and $packageDirs.Add($dir)) {
            $dir = [IO.Path]::GetDirectoryName($dir)
        }
    }
    foreach ($dir in @($packageDirs | Sort-Object Length -Descending)) {
        if (!(Get-ChildItem -LiteralPath $dir -Force | Select-Object -First 1)) {
            try { [IO.Directory]::Delete($dir, $false) } catch { }
        }
    }
    if (![string]::IsNullOrWhiteSpace($normalizedRegistered) -and
        [string]::Equals($normalizedRegistered, $installRoot, [StringComparison]::OrdinalIgnoreCase)) {
        Remove-Item -LiteralPath $appKey -Recurse -Force
    }
    # Leave any files the user added to the application folder.
    # An app some process started there may still be in it: the empty folder then stays.
    if (!(Get-ChildItem -LiteralPath $installRoot -Force | Select-Object -First 1)) {
        try { Remove-Item -LiteralPath $installRoot } catch { }
    }
}
catch {
    $failure = $_.Exception.Message
}
finally {
    foreach ($guard in $guards.Values) { $guard.Dispose() }
    Restore-StagedFiles $staged $preserved
    if ($installMutexAcquired) { try { $installMutex.ReleaseMutex() } catch { } }
    if ($installMutex) { $installMutex.Dispose() }
    if ($null -ne $failure) {
        if ($Quiet) { [Console]::Error.WriteLine($failure) }
        else { [void][Windows.Forms.MessageBox]::Show($failure, 'Atrium Plus', 'OK', 'Error') }
    }
    if ($preserved.Count) {
        $message = "卸载期间发生变化或无法核验的文件已保留在：`r`n" + ($preserved -join "`r`n")
        if ($Quiet) { [Console]::Error.WriteLine($message) }
        else { [void][Windows.Forms.MessageBox]::Show($message, 'Atrium Plus', 'OK', 'Information') }
    }
}
if ($null -ne $failure) { exit 1 }
