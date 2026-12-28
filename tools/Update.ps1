# Launched only after the user chooses to restart. Runs outside the install folder.
param(
    [Parameter(Mandatory)][string]$InstallDirectory,
    [Parameter(Mandatory)][string]$PackageDirectory,
    [Parameter(Mandatory)][string]$StatePath,
    [Parameter(Mandatory)][int]$WaitForProcessId,
    [ValidateSet('0', '1')][string]$StartCore = '1',
    [ValidateRange(1, 60)][int]$StartupTimeoutSeconds = 20,
    [string]$LegacyManifestPath = ''
)
$ErrorActionPreference = 'Stop'
$install = [IO.Path]::GetFullPath($InstallDirectory).TrimEnd('\')
$package = [IO.Path]::GetFullPath($PackageDirectory).TrimEnd('\')
$StatePath = [IO.Path]::GetFullPath($StatePath)
$cache = Split-Path -Parent $StatePath
$parent = Split-Path -Parent $install
$name = Split-Path -Leaf $install
$suffix = [Guid]::NewGuid().ToString('N')
$incoming = Join-Path $parent "$name.update-$suffix"
$backup = Join-Path $parent "$name.previous-$suffix"
$saved = Join-Path $parent "$name.saved-$suffix"
$result = Join-Path $cache 'result.json'
$claimPath = Join-Path $cache "install-$suffix.json"
$invalid = Join-Path $cache "invalid-$suffix.json"
$claimDirectory = Join-Path $cache "package-$suffix"
$expectedVersion = $env:ATRIUM_EXPECTED_UPDATE_VERSION
$env:ATRIUM_EXPECTED_UPDATE_VERSION = $null
$claimed = $coreStopped = $false
$downloadMutex = $installMutex = $null
$backupGuard = $incomingGuard = $null
$backupGuards = @{}
$incomingGuards = [ordered]@{}
$failure = ''
$confirmed = $invalidPackage = $false
$placed = $null
$checkingPackage = $manifestValid = $false
$packageGuard = $catalogGuard = $null
$installMutexAcquired = $false
$cacheResultMutex = $null
$cacheResultMutexAcquired = $false
$started = New-Object 'System.Collections.Generic.List[System.Diagnostics.Process]'
# Never the install folder: what starts there would hold it, and the next update could not replace it.
$workingDirectory = [Environment]::GetFolderPath('UserProfile')

function Get-StringSha256([string]$Text) {
    $stream = [IO.MemoryStream]::new([Text.Encoding]::UTF8.GetBytes($Text))
    try { return (Get-FileHash -InputStream $stream -Algorithm SHA256).Hash }
    finally { $stream.Dispose() }
}

function Get-FileSha256([string]$Path) {
    $stream = [IO.File]::Open($Path, 'Open', 'Read', 'ReadWrite, Delete')
    try { return [Atrium.PackageCache]::Digest($stream) }
    finally { $stream.Dispose() }
}

function Normalize-ManifestRelPath([string]$Rel, [string]$RootDir) {
    if ([string]::IsNullOrWhiteSpace($Rel) -or [IO.Path]::IsPathRooted($Rel) -or
        $Rel.StartsWith('\') -or $Rel.StartsWith('/') -or $Rel.EndsWith('\') -or $Rel.EndsWith('/')) {
        throw "安装包清单路径无效：$Rel"
    }
    $norm = $Rel.Replace('/', '\')
    foreach ($segment in $norm.Split('\')) {
        if (!$segment -or $segment -match '[. ]$' -or $segment.IndexOfAny([IO.Path]::GetInvalidFileNameChars()) -ge 0) {
            throw "安装包清单路径越界：$Rel"
        }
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

function Read-PackageManifest([string]$RootDir, [string]$Label, [string]$Version = '') {
    $manifestPath = Join-Path $RootDir 'package-manifest.json'
    if (!(Test-Path -LiteralPath $manifestPath -PathType Leaf)) { throw "${Label}缺少 package-manifest.json。" }
    $json = [IO.File]::ReadAllText($manifestPath)
    try { $manifest = $json | ConvertFrom-Json }
    catch { throw "${Label}的 package-manifest.json 已损坏：$($_.Exception.Message)" }
    if ($null -eq $manifest -or (($manifest.schema -isnot [int]) -and ($manifest.schema -isnot [long])) -or
        $manifest.schema -ne 1 -or $manifest.files -isnot [array] -or $manifest.version -isnot [string] -or
        [string]::IsNullOrWhiteSpace($manifest.version)) {
        throw "${Label}的 package-manifest.json 格式或 schema 不受支持。"
    }
    if ($Version -and $manifest.version -ne $Version -and "$($manifest.version).0" -ne $Version) {
        throw "${Label}的清单版本与所选更新不一致。"
    }
    $entries = @($manifest.files)
    if ($entries.Count -eq 0) { throw "${Label}的 package-manifest.json 文件列表为空。" }
    $map = New-Object 'System.Collections.Generic.Dictionary[string, System.Collections.Generic.HashSet[string]]' (
        [StringComparer]::OrdinalIgnoreCase)
    foreach ($entry in $entries) {
        if ($entry.path -isnot [string] -or $entry.sha256 -isnot [string]) { throw "${Label}清单文件条目无效。" }
        $norm = Normalize-ManifestRelPath ([string]$entry.path) $RootDir
        if ($norm -in @('package-manifest.json', 'development.txt')) { throw "${Label}清单包含保留路径：$norm" }
        if ($map.ContainsKey($norm)) { throw "${Label}的 package-manifest.json 包含重复路径：$norm" }
        Add-ExpectedHash $map $norm $entry.sha256
    }
    return $map
}

function Assert-PackageHashes([string]$RootDir, $Files) {
    foreach ($rel in $Files.Keys) {
        $full = Join-Path $RootDir $rel
        Assert-PackagePath $RootDir $rel
        if (!(Test-Path -LiteralPath $full -PathType Leaf)) { throw "新安装包缺少清单文件：$rel" }
        if (!$Files[$rel].Contains((Get-FileSha256 $full))) { throw "新安装包文件校验失败：$rel" }
    }
}

function Assert-PackagePath([string]$RootDir, [string]$Relative, [string]$ReadyPath = '') {
    foreach ($part in $Relative.Split('\')) {
        $RootDir = [IO.Path]::Combine($RootDir, $part)
        if ([IO.File]::GetAttributes($RootDir) -band [IO.FileAttributes]::ReparsePoint) {
            if ($ReadyPath) { [IO.File]::Move($ReadyPath, $invalid) }
            throw "更新包路径包含重解析点，已保留在 $RootDir。"
        }
    }
}

function Test-PackageReadFailure([Exception]$Exception) {
    $cause = $Exception.GetBaseException()
    if ($cause -is [IO.FileNotFoundException] -or $cause -is [IO.DirectoryNotFoundException]) { return $false }
    return $cause -is [IO.IOException] -or $cause -is [UnauthorizedAccessException]
}

function Read-LegacyHashCatalog([string]$CatalogPath, [string]$RootDir) {
    $map = New-Object 'System.Collections.Generic.Dictionary[string, System.Collections.Generic.HashSet[string]]' (
        [StringComparer]::OrdinalIgnoreCase)
    if (!$CatalogPath) {
        $CatalogPath = (Join-Path $package 'Settings\legacy-manifests.json'), (Join-Path $PSScriptRoot 'legacy-manifests.json') |
            Where-Object { [IO.File]::Exists($_) } | Select-Object -First 1
        if (!$CatalogPath) { return $map }
    }
    $catalog = [IO.File]::ReadAllText($CatalogPath) | ConvertFrom-Json
    if ($null -eq $catalog -or (($catalog.schema -isnot [int]) -and ($catalog.schema -isnot [long])) -or
        $catalog.schema -ne 1 -or $null -eq $catalog.releases) {
        throw '已知旧版清单格式或 schema 不受支持。'
    }
    foreach ($release in @($catalog.releases)) {
        if ($null -eq $release -or $null -eq $release.files) { continue }
        foreach ($entry in @($release.files)) {
            $norm = Normalize-ManifestRelPath ([string]$entry.path) $RootDir
            Add-ExpectedHash $map $norm ([string]$entry.sha256)
        }
    }
    return $map
}

function Get-PackageFileOwnership([string]$Rel, [string]$FullPath, $ExpectedHashes, $NewFiles) {
    if ($null -eq $ExpectedHashes -or !$ExpectedHashes.ContainsKey($Rel)) { return 'Unowned' }
    $actualSha = Get-FileSha256 $FullPath
    if ($NewFiles.ContainsKey($Rel) -and $NewFiles[$Rel].Contains($actualSha)) { return 'Unchanged' }
    if ($ExpectedHashes[$Rel].Contains($actualSha)) { return 'Owned' }
    return 'Modified'
}

function Remove-EmptyDirectoryIfEmpty([string]$DirPath) {
    [Atrium.PackageCache]::RemoveEmpty($DirPath)
}

function Remove-EmptyParents([string]$RootDir, [string]$Rel) {
    $dirRel = Split-Path -Parent $Rel
    while ($dirRel) {
        Remove-EmptyDirectoryIfEmpty (Join-Path $RootDir $dirRel)
        $dirRel = Split-Path -Parent $dirRel
    }
}

function Move-SingleFile(
    [string]$Source,
    [string]$Destination,
    [IO.FileStream]$Guard = $null,
    [switch]$BestEffort,
    [System.Collections.Generic.List[string]]$Errors = $null
) {
    [void][IO.Directory]::CreateDirectory([IO.Path]::GetDirectoryName($Destination))
    # A file just written may be open for a moment (a virus scanner reading it).
    $maxTries = if ($BestEffort) { 3 } else { 6 }
    for ($try = 1; ; $try++) {
        try {
            # 检查后新出现的同名文件也要保留。
            if ($Guard) { [Atrium.PackageCache]::Move($Guard.SafeFileHandle, $Destination) }
            else { [IO.File]::Move($Source, $Destination) }
            break
        } catch {
            if ($try -lt $maxTries) { Start-Sleep -Milliseconds 300; continue }
            $message = "无法替换 $Source（$($_.Exception.Message.TrimEnd('。', '.'))），请关闭正在使用它的程序后重试。"
            if ($BestEffort) { $Errors.Add($message); break }
            throw $message
        }
    }
}

# What settings wrote to its crash log since $Since (its exception's first line), for the message.
function Get-CrashCause([datetime]$Since) {
    $log = Join-Path $env:LOCALAPPDATA 'Atrium\logs\settings.log'
    try {
        if (!(Test-Path -LiteralPath $log) -or (Get-Item -LiteralPath $log).LastWriteTime -lt $Since) { return '' }
        $last = Get-Content -LiteralPath $log -Tail 60 -Encoding UTF8 |
            Where-Object { $_ -match '^\d{4}-\d{2}-\d{2} \d{2}:\d{2}:\d{2} ' } | Select-Object -Last 1
        if (!$last) { return '' }
        $cause = $last.Substring(20).Trim()
        if ($cause.Length -gt 200) { $cause = $cause.Substring(0, 200) + '...' }
        return "：$cause"
    } catch { return '' }
}

# Smart App Control or an App Control (WDAC) policy refused a file: ERROR_SYSTEM_INTEGRITY_* 4550-4559 and
# 4580-4582. Windows PowerShell's Start-Process keeps only the system message, not the code, so compare that.
function Test-AppControlBlock([string]$Message) {
    foreach ($code in @(4550..4559) + @(4580..4582)) {
        $text = ([ComponentModel.Win32Exception]::new($code)).Message.Trim().TrimEnd('。', '.')
        if ($text -and $Message.Contains($text)) { return $true }
    }
    return $false
}

function Start-Verified([string]$Executable, [string]$Kind, [string]$Arguments) {
    $eventName = "Local\Atrium.Update.$Kind.$suffix"
    $ready = New-Object System.Threading.EventWaitHandle($false, [Threading.EventResetMode]::ManualReset, $eventName)
    try {
        $startedAt = (Get-Date).AddSeconds(-1)
        try {
            $process = Start-Process -FilePath $Executable -ArgumentList "$Arguments --ready-event $eventName" -WorkingDirectory $workingDirectory `
                -WindowStyle Hidden -PassThru
        } catch {
            if (!(Test-AppControlBlock $_.Exception.Message)) { throw }
            # The release is not code-signed; each version's new files have no reputation yet.
            throw ("Windows 应用程序控制阻止了新版 $Kind 运行，已保留旧版本。新版文件没有代码签名，可能被智能应用控制或单位的应用控制策略拦截：" +
                   "可在 Windows 安全中心 › 应用和浏览器控制 › 智能应用控制中查看；单位电脑请联系管理员放行 Atrium 所在目录。（$($_.Exception.Message.Trim())）")
        }
        $started.Add($process)
        $until = [DateTime]::UtcNow.AddSeconds($StartupTimeoutSeconds)
        do {
            if ($process.HasExited) {
                $cause = if ($Kind -eq 'Settings') { Get-CrashCause $startedAt } else { '' }
                throw ("$Kind 启动失败（退出码 0x{0:X8}）{1}。" -f $process.ExitCode, $cause)
            }
            if ($ready.WaitOne(100)) {
                if ($process.HasExited) { throw "$Kind 在就绪后退出。" }
                return
            }
        } while ([DateTime]::UtcNow -lt $until)
        throw "$Kind 未确认启动就绪，已保留旧版本。"
    } finally { $ready.Dispose() }
}

function Get-ProgramProcesses([string]$Executable) {
    $programName = [IO.Path]::GetFileNameWithoutExtension($Executable)
    Get-Process -Name $programName -ErrorAction SilentlyContinue | Where-Object {
        [string]::Equals($_.Path, $Executable, [StringComparison]::OrdinalIgnoreCase)
    }
}

function Assert-SessionCoreLocation([string]$Executable) {
    $programName = [IO.Path]::GetFileNameWithoutExtension($Executable)
    $current = [Diagnostics.Process]::GetCurrentProcess()
    try {
        foreach ($process in @(Get-Process -Name $programName -ErrorAction SilentlyContinue)) {
            if ($process.SessionId -eq $current.SessionId -and
                ![string]::Equals($process.Path, $Executable, [StringComparison]::OrdinalIgnoreCase)) {
                throw '请先退出另一位置正在运行的 Atrium Plus，再安装更新。'
            }
        }
    } finally { $current.Dispose() }
}

function Assert-UpdateProcesses {
    $sessionCore = $null
    if ($StartCore -eq '0' -and [Threading.Mutex]::TryOpenExisting('Local\Atrium.Core', [ref]$sessionCore)) {
        try { Assert-SessionCoreLocation $coreExe }
        finally { $sessionCore.Dispose() }
    }
    if (Get-ProgramProcesses (Join-Path $install 'Finder\AtriumFinder.exe')) {
        throw '请等待访达完成文件操作，关闭此安装目录的访达窗口后重试更新。'
    }
}

function Wait-SettingsExit([int]$ProcessId) {
    $settingsProcess = Get-Process -Id $ProcessId -ErrorAction SilentlyContinue
    if (!$settingsProcess) { return }
    try {
        if (!$settingsProcess.WaitForExit(30000)) { throw '设置中心尚未退出，更新未安装。' }
    } finally { $settingsProcess.Dispose() }
}

function Write-Result {
    $temporary = "$result.$PID.$([Guid]::NewGuid().ToString('N')).tmp"
    $report = @{ error = '' }
    if (!$confirmed) { $report.error = $failure }
    elseif ($failure) { $report.warning = $failure }
    $json = $report | ConvertTo-Json
    try {
        [IO.File]::WriteAllText($temporary, $json)
        $digest = (Get-StringSha256 $json).ToLowerInvariant()
        if (![Atrium.PackageCache]::Publish($temporary, $digest, $result, $true)) { Write-Warning "无法写入 $result。$failure" }
    } catch { Write-Warning "无法写入 $result。$failure $($_.Exception.Message)" }
}

function Enter-UpdateMutex([Threading.Mutex]$Mutex, [int]$Timeout) {
    try { return $Mutex.WaitOne($Timeout) }
    catch [System.Threading.AbandonedMutexException] { return $true }
}

function Claim-PreparedUpdate([string]$StatePath, [string]$ClaimPath, [string]$ClaimDirectory, [string]$Package, [string]$ExpectedVersion) {
    $ready = Get-Content -LiteralPath $StatePath -Raw -Encoding UTF8 | ConvertFrom-Json
    if (![string]::Equals($ready.Directory, $Package, [StringComparison]::OrdinalIgnoreCase) -or
        [string]::IsNullOrWhiteSpace($ready.Version) -or
        ($ExpectedVersion -and $ready.Version -ne $ExpectedVersion)) {
        throw '已准备的更新发生变化，请重新检查更新。'
    }
    # 旧版下载器会重新创建 package-background。认领时连同内容一起移出原目录。
    $root = Split-Path -Parent $StatePath
    $relative = $Package.Substring($root.Length + 1)
    if ($relative -notmatch '^package-(background|[0-9a-f]{32})(\\unpacked)?(\\Atrium)?$') {
        throw '无法确认已下载更新的目录。'
    }
    Assert-PackagePath $root $relative $StatePath
    $ready.Directory = $ClaimDirectory
    $json = $ready | ConvertTo-Json
    $digest = (Get-StringSha256 $json).ToLowerInvariant()
    $completed = $false
    try {
        [IO.File]::WriteAllText($ClaimPath, $json, [Text.UTF8Encoding]::new($false))
        [IO.Directory]::Move($Package, $ClaimDirectory)
        [IO.File]::Delete($StatePath)
        $completed = $true
    } finally {
        if (!$completed) {
            if ([IO.Directory]::Exists($ClaimDirectory) -and ![IO.Directory]::Exists($Package)) {
                [IO.Directory]::Move($ClaimDirectory, $Package)
            }
            [IO.File]::Delete($ClaimPath)
        }
    }
    return $ready.Version, $digest
}

function Initialize-PackageCache {
    if (!('Atrium.PackageCache' -as [type])) {
        Add-Type -TypeDefinition @'
using System;
using System.Collections.Generic;
using System.IO;
using System.Runtime.InteropServices;
using System.Security.Cryptography;
using Microsoft.Win32.SafeHandles;

namespace Atrium {
    public sealed class PackageCache : IDisposable {
        [DllImport("kernel32.dll", CharSet = CharSet.Unicode)]
        static extern SafeFileHandle CreateFile(string path, uint access, FileShare share, IntPtr sa, FileMode mode, uint flags, IntPtr template);
        [DllImport("kernel32.dll")]
        static extern bool GetFileInformationByHandleEx(SafeFileHandle file, int kind, out ulong info, uint size);
        [DllImport("kernel32.dll", SetLastError = true)]
        static extern bool SetFileInformationByHandle(SafeFileHandle file, int kind, byte[] info, int size);

        const string Manifest = "package-manifest.json";
        readonly string root;
        readonly SafeFileHandle guard;
        public PackageCache(string path) {
            root = path;
            guard = Open(root, true);
            if (guard == null) throw new IOException("无法锁定更新目录：" + root);
        }
        public void Dispose() { guard.Dispose(); }

        // 从读取清单到清理结束禁止替换根目录。逐层检查目录和文件，跳过重解析点。
        static SafeFileHandle Open(string path, bool directory) {
            const uint readDelete = 0x80010000, openReparsePoint = 0x00200000, backupSemantics = 0x02000000;
            // 重命名文件需要向目标目录写入条目。目录继续禁止删除，文件仍禁止写入和替换。
            var share = directory ? FileShare.ReadWrite : FileShare.Read;
            var file = CreateFile(path, readDelete, share, IntPtr.Zero, FileMode.Open, openReparsePoint | backupSemantics, IntPtr.Zero);
            ulong info;
            if (!file.IsInvalid && GetFileInformationByHandleEx(file, 9 /* FileAttributeTagInfo */, out info, sizeof(ulong))) {
                var attrs = (FileAttributes)info;
                if ((attrs & FileAttributes.ReparsePoint) == 0 && directory == ((attrs & FileAttributes.Directory) != 0)) return file;
            }
            file.Dispose();
            return null;
        }
        public static bool Delete(SafeFileHandle file) {
            return SetFileInformationByHandle(file, 4 /* FileDispositionInfo */, new byte[] { 1 }, 1);
        }
        public static void RemoveEmpty(string path) {
            using (var dir = Open(path, true)) if (dir != null) Delete(dir);
        }
        readonly Dictionary<string, SafeFileHandle> parents = new Dictionary<string, SafeFileHandle>(StringComparer.OrdinalIgnoreCase);
        [DllImport("kernel32.dll", CharSet = CharSet.Unicode)]
        static extern bool CreateDirectory(string path, IntPtr security);
        public void Prepare(string relative) {
            var dir = Path.GetDirectoryName(relative);
            if (String.IsNullOrEmpty(dir) || parents.ContainsKey(dir)) return;
            Prepare(dir);
            var path = Path.Combine(root, dir);
            if (!CreateDirectory(path, IntPtr.Zero)) throw new IOException("无法创建临时目录：" + path);
            var handle = Open(path, true);
            if (handle == null) throw new IOException("无法锁定临时目录：" + path);
            parents.Add(dir, handle);
        }
        public void CloseStage() {
            foreach (var dir in System.Linq.Enumerable.OrderByDescending(parents.Keys, x => x.Length))
                using (var handle = parents[dir]) Delete(handle);
            Delete(guard);
            Dispose();
        }
        // FILE_RENAME_INFO 的文件名紧跟平台宽度的两个字段和一个 DWORD。
        static bool Rename(SafeFileHandle file, string destination, bool replace) {
            var name = System.Text.Encoding.Unicode.GetBytes(destination);
            int offset = IntPtr.Size * 2;
            var info = new byte[offset + sizeof(int) + name.Length + 2];
            info[0] = (byte)(replace ? 1 : 0);
            BitConverter.GetBytes(name.Length).CopyTo(info, offset);
            name.CopyTo(info, offset + sizeof(int));
            return SetFileInformationByHandle(file, 3 /* FileRenameInfo */, info, info.Length);
        }
        public static void Move(SafeFileHandle file, string destination) {
            if (!Rename(file, destination, false)) throw new System.ComponentModel.Win32Exception(Marshal.GetLastWin32Error());
        }
        public static FileStream Protect(string path, HashSet<string> hashes) {
            var file = Open(path, false);
            if (file == null) throw new IOException("无法锁定文件：" + path);
            var stream = new FileStream(file, FileAccess.Read);
            bool valid = false;
            try {
                valid = hashes.Contains(Digest(stream));
                if (!valid) throw new IOException("文件在更新期间发生变化：" + path);
                return stream;
            } finally { if (!valid) stream.Dispose(); }
        }
        public static string Digest(FileStream stream) {
            using (var sha = SHA256.Create()) return BitConverter.ToString(sha.ComputeHash(stream)).Replace("-", "").ToLowerInvariant();
        }
        public static bool RemoveFile(string path, string digest) { return Publish(path, digest, null, false); }
        public static bool Publish(string path, string digest, string destination, bool replace) {
            using (var file = Open(path, false)) {
                if (file == null) return false;
                using (var stream = new FileStream(file, FileAccess.Read)) {
                    if (digest != Digest(stream)) return false;
                    if (destination == null) return Delete(file);
                    if (Rename(file, destination, replace)) return true;
                    if (replace) Delete(file);
                    return false;
                }
            }
        }
        public bool Remove(Dictionary<string, HashSet<string>> files, string hash) {
            if (guard.IsClosed) return false;
            using (var file = Open(Path.Combine(root, Manifest), false)) {
                if (file == null) return false;
                using (var stream = new FileStream(file, FileAccess.Read)) {
                    if (Digest(stream) != hash) return false;
                    var folders = new HashSet<string>(StringComparer.OrdinalIgnoreCase);
                    foreach (var path in files.Keys)
                        for (string dir = Path.GetDirectoryName(path); !String.IsNullOrEmpty(dir) && folders.Add(dir); dir = Path.GetDirectoryName(dir)) { }
                    bool empty = Prune("", files, folders);
                    if (!Delete(file) || !empty) return false;
                }
            }
            return Delete(guard);
        }
        bool Prune(string parent, Dictionary<string, HashSet<string>> files, HashSet<string> folders) {
            bool empty = true;
            foreach (var path in Directory.GetFileSystemEntries(Path.Combine(root, parent))) {
                string rel = Path.Combine(parent, Path.GetFileName(path));
                if (String.Equals(rel, Manifest, StringComparison.OrdinalIgnoreCase)) continue;
                if (folders.Contains(rel)) {
                    using (var dir = Open(path, true)) empty &= dir != null && Prune(rel, files, folders) && Delete(dir);
                } else {
                    HashSet<string> digests;
                    empty &= files.TryGetValue(rel, out digests) && RemoveFile(path, System.Linq.Enumerable.Single(digests));
                }
            }
            return empty;
        }
    }
}
'@
    }
}

function Remove-ClaimedPackage {
    if (!$manifestValid) { return $false }
    $catalogGuard.Dispose()
    return $packageGuard.Remove($newFiles, $packageManifestHash)
}

function Close-Stage($Folder, $Files, [bool]$Delete) {
    if (!$Folder) { return }
    foreach ($file in $Files.Values) {
        if ($Delete -and $file.CanRead) { [void][Atrium.PackageCache]::Delete($file.SafeFileHandle) }
        $file.Dispose()
    }
    $Folder.CloseStage()
}

function Update-SearchService {
    param(
        [string]$Root,
        [string]$InstalledPath = (Join-Path ([Environment]::GetFolderPath('ProgramFiles')) 'Atrium\Indexer\AtriumIndexer.exe')
    )
    try {
        if (-not (Get-Service -Name 'AtriumIndexer' -ErrorAction SilentlyContinue)) { return }
        $bundled = Join-Path $Root 'AtriumIndexer.exe'
        if (!(Test-Path -LiteralPath $bundled)) { return }
        $new = [Diagnostics.FileVersionInfo]::GetVersionInfo($bundled).FilePrivatePart
        $old = if (Test-Path -LiteralPath $InstalledPath) { [Diagnostics.FileVersionInfo]::GetVersionInfo($InstalledPath).FilePrivatePart } else { 0 }
        if ($new -le $old) { return }
        $upgrade = Start-Process -FilePath $bundled -ArgumentList '--install' -Verb RunAs -WindowStyle Hidden `
            -WorkingDirectory $workingDirectory -PassThru
        try {
            if (-not $upgrade.WaitForExit(30000)) { Write-Warning '搜索服务更新超时。' }
            elseif ($upgrade.ExitCode -ne 0) { Write-Warning "搜索服务没有更新（代码 $($upgrade.ExitCode)）。" }
        } finally {
            $upgrade.Dispose()
        }
    } catch {
        Write-Warning "搜索服务没有更新：$($_.Exception.Message)"
    }
}

$recoveryComplete = $true
try {
    Initialize-PackageCache
    if (!$parent -or !$name -or $install -eq [IO.Path]::GetPathRoot($install).TrimEnd('\') -or
        !$package.StartsWith($cache + '\', [StringComparison]::OrdinalIgnoreCase)) { throw '更新目录无效。' }
    $cacheHash = (Get-StringSha256 ($cache.ToUpperInvariant())).Substring(0, 16)
    $cacheResultMutex = New-Object System.Threading.Mutex($false, "Local\Atrium.Update.Result.$cacheHash")
    $cacheResultMutexAcquired = Enter-UpdateMutex $cacheResultMutex 0
    if (!$cacheResultMutexAcquired) { throw '当前安装目录正在执行另一项更新或卸载，请等待其完成后重试。' }
    $installHash = (Get-StringSha256 ($install.ToUpperInvariant())).Substring(0, 16)
    $installMutex = New-Object System.Threading.Mutex($false, "Local\Atrium.Update.Install.$installHash")
    $installMutexAcquired = Enter-UpdateMutex $installMutex 0
    if (!$installMutexAcquired) { throw '当前安装目录正在执行另一项更新或卸载，请等待其完成后重试。' }
    $coreExe = Join-Path $install 'Atrium.exe'
    $settingsExe = Join-Path $install 'Settings\Atrium.Settings.exe'
    if (![IO.File]::Exists($coreExe) -or ![IO.File]::Exists($settingsExe)) { throw '找不到完整的 Atrium 程序文件。' }
    # 旧版设置中心可能在异目录的核心运行时发起更新。先等它退出，失败提示才会由新窗口读取。
    if ($StartCore -eq '0') { Wait-SettingsExit $WaitForProcessId }
    Assert-UpdateProcesses
    $downloadMutex = New-Object System.Threading.Mutex($false, "Local\Atrium.Update.$installHash")
    if (!(Enter-UpdateMutex $downloadMutex 30000)) { throw '后台更新仍在准备，请稍后重试。' }
    try {
        $version, $claimHash = Claim-PreparedUpdate $StatePath $claimPath $claimDirectory $package $expectedVersion
        $claimed = $true
        $sourceRelative = $package.Substring($cache.Length + 1)
        $package = $claimDirectory
        Remove-EmptyParents $cache $sourceRelative
    } finally { $downloadMutex.ReleaseMutex() }
    $checkingPackage = $true
    $packageGuard = [Atrium.PackageCache]::new($package)
    Assert-PackagePath $cache "package-$suffix\package-manifest.json"
    $catalog = Join-Path $package 'package-manifest.json'
    $catalogGuard = [IO.File]::OpenRead($catalog)
    $packageManifestHash = Get-FileSha256 $catalog
    $newFiles = Read-PackageManifest $package '新安装包' -Version $version
    if (!$newFiles.ContainsKey('Atrium.exe') -or !$newFiles.ContainsKey('Settings\Atrium.Settings.exe')) {
        throw '更新包清单缺少 Atrium 程序文件，请重新下载。'
    }
    $manifestValid = $true
    Assert-PackageHashes $package $newFiles
    $checkingPackage = $false
    $oldManifestPath = Join-Path $install 'package-manifest.json'
    $hasOldManifest = Test-Path -LiteralPath $oldManifestPath -PathType Leaf
    if ($hasOldManifest) {
        $installedManifestHash = Get-FileSha256 $oldManifestPath
        $ownedHashes = Read-PackageManifest $install '当前安装目录'
    } else {
        $ownedHashes = Read-LegacyHashCatalog $LegacyManifestPath $install
    }
    $toBackup = New-Object 'System.Collections.Generic.List[string]'
    $toBackupSet = New-Object 'System.Collections.Generic.HashSet[string]' ([StringComparer]::OrdinalIgnoreCase)
    $retired = New-Object 'System.Collections.Generic.List[string]'
    $unchanged = New-Object 'System.Collections.Generic.HashSet[string]' ([StringComparer]::OrdinalIgnoreCase)
    $conflicts = New-Object 'System.Collections.Generic.List[string]'
    $existingFiles = New-Object 'System.Collections.Generic.HashSet[string]' ([StringComparer]::OrdinalIgnoreCase)
    foreach ($file in @(Get-ChildItem -LiteralPath $install -Recurse -File -Force)) {
        $rel = $file.FullName.Substring($install.Length + 1).Replace('/', '\')
        [void]$existingFiles.Add($rel)
        if ($rel -ieq 'development.txt') { continue }
        if ($hasOldManifest -and $rel -ieq 'package-manifest.json') {
            $toBackup.Add($rel); [void]$toBackupSet.Add($rel)
            continue
        }
        $ownership = Get-PackageFileOwnership $rel $file.FullName $ownedHashes $newFiles
        if ($ownership -eq 'Unchanged') {
            [void]$unchanged.Add($rel)
        } elseif ($ownership -eq 'Owned') {
            $toBackup.Add($rel); [void]$toBackupSet.Add($rel)
            if (!$newFiles.ContainsKey($rel)) { $retired.Add($rel) }
        } elseif ($ownership -eq 'Modified') {
            $conflicts.Add("$rel (已修改的官方文件)")
        } elseif ($newFiles.ContainsKey($rel)) {
            $conflicts.Add("$rel (未声明归属的同名文件)")
        }
    }
    $ownedDirs = New-Object 'System.Collections.Generic.HashSet[string]' ([StringComparer]::OrdinalIgnoreCase)
    foreach ($rel in $toBackup) {
        $dirRel = Split-Path -Parent $rel
        while ($dirRel -and $ownedDirs.Add($dirRel)) { $dirRel = Split-Path -Parent $dirRel }
    }
    foreach ($rel in $newFiles.Keys) {
        if ($unchanged.Contains($rel)) { continue }
        $parts = $rel.Split('\')
        for ($i = 0; $i -lt $parts.Length - 1; $i++) {
            $anc = ($parts[0..$i]) -join '\'
            if ($existingFiles.Contains($anc) -and !$toBackupSet.Contains($anc)) {
                $conflicts.Add("$rel (与已有文件 $anc 冲突)")
                break
            }
        }
        $targetPath = Join-Path $install $rel
        if (Test-Path -LiteralPath $targetPath -PathType Container) {
            $keptInside = @(Get-ChildItem -LiteralPath $targetPath -Recurse -Force | Where-Object {
                $subRel = $_.FullName.Substring($install.Length + 1).Replace('/', '\')
                if ($_.PSIsContainer) { !$ownedDirs.Contains($subRel) } else { !$toBackupSet.Contains($subRel) }
            })
            if (!$ownedDirs.Contains($rel) -or $keptInside.Count) { $conflicts.Add("$rel (与已有目录冲突)") }
        }
    }
    if ($conflicts.Count -gt 0) {
        throw ("检测到文件冲突，已取消更新并保留原文件：" + (($conflicts | Select-Object -Unique) -join '、'))
    }
    # Copy only verified manifest files before stopping the app; disk/access failures leave the old app running.
    New-Item -ItemType Directory -Path $incoming | Out-Null
    $incomingGuard = [Atrium.PackageCache]::new($incoming)
    Add-ExpectedHash $newFiles 'package-manifest.json' $packageManifestHash
    foreach ($rel in $newFiles.Keys) {
        if ($unchanged.Contains($rel)) { continue }
        $incomingGuard.Prepare($rel)
        $dst = Join-Path $incoming $rel
        [IO.File]::Copy((Join-Path $package $rel), $dst)
        $incomingGuards[$rel] = [Atrium.PackageCache]::Protect($dst, $newFiles[$rel])
    }
    if ($StartCore -eq '1') { Wait-SettingsExit $WaitForProcessId }
    Assert-UpdateProcesses
    $coreRunning = @(Get-ProgramProcesses $coreExe)
    if ($coreRunning.Count) {
        $instances = @(Get-CimInstance -ClassName Win32_Process -Filter "Name='Atrium.exe'" |
            Where-Object { $_.ProcessId -in $coreRunning.Id -and $_.ExecutablePath -eq $coreExe })
        if ($instances.Count -ne $coreRunning.Count -or ($instances | Where-Object { !$_.CommandLine -or $_.CommandLine.Contains('--data-dir') })) {
            throw '无法确认此目录中运行的 Atrium 正在使用默认数据目录。请先关闭该实例再更新。'
        }
        $StartCore = '1'
    }
    if ($StartCore -eq '1') {
        $quit = Start-Process -FilePath $coreExe -ArgumentList '--exit' -WorkingDirectory $workingDirectory -WindowStyle Hidden -PassThru
        try {
            if (!$quit.WaitForExit(15000) -or $quit.ExitCode -ne 0) { throw 'Atrium 尚未正常退出，更新未安装。' }
        } finally { $quit.Dispose() }
        $coreStopped = $true
    }
    foreach ($exe in @($coreExe, $settingsExe)) {
        foreach ($process in @(Get-ProgramProcesses $exe)) {
            if (!$process.WaitForExit(5000)) { throw "请关闭 $exe 后重试更新。" }
        }
    }
    Assert-UpdateProcesses
    New-Item -ItemType Directory -Path $backup | Out-Null
    $backupGuard = [Atrium.PackageCache]::new($backup)
    if ($hasOldManifest) { Add-ExpectedHash $ownedHashes 'package-manifest.json' $installedManifestHash }
    $backedUp = New-Object 'System.Collections.Generic.List[string]'
    foreach ($rel in $toBackup) {
        $backupGuard.Prepare($rel)
        $src = Join-Path $install $rel
        $backupGuards[$rel] = [Atrium.PackageCache]::Protect($src, $ownedHashes[$rel])
        Move-SingleFile $src (Join-Path $backup $rel) $backupGuards[$rel]
        $backedUp.Add($rel)
    }
    $placed = New-Object 'System.Collections.Generic.List[string]'
    $createdDirs = New-Object 'System.Collections.Generic.List[string]'
    foreach ($rel in $incomingGuards.Keys) {
        $target = Join-Path $install $rel
        if (Test-Path -LiteralPath $target -PathType Container) {
            if (!$ownedDirs.Contains($rel)) { throw "更新期间出现同名目录，已保留在 $target。" }
            foreach ($sub in @(Get-ChildItem -LiteralPath $target -Recurse -Directory -Force | Sort-Object { $_.FullName.Length } -Descending)) {
                if (!$ownedDirs.Contains($sub.FullName.Substring($install.Length + 1))) { throw "更新期间出现新目录，已保留在 $($sub.FullName)。" }
                Remove-EmptyDirectoryIfEmpty $sub.FullName
            }
            Remove-EmptyDirectoryIfEmpty $target
        }
        $parentRel = Split-Path -Parent $rel
        if ($parentRel) {
            $curRel = ''
            foreach ($seg in $parentRel.Split('\')) {
                $curRel = if ($curRel) { "$curRel\$seg" } else { $seg }
                $curFull = Join-Path $install $curRel
                if (!(Test-Path -LiteralPath $curFull -PathType Container)) {
                    New-Item -ItemType Directory -Path $curFull -Force | Out-Null
                    $createdDirs.Add($curRel)
                }
            }
        }
        Move-SingleFile (Join-Path $incoming $rel) $target $incomingGuards[$rel]
        $incomingGuards[$rel].Dispose()
        $placed.Add($rel)
    }
    # 复核实际安装内容，包括等待退出期间可能变化的文件。
    foreach ($rel in $newFiles.Keys) {
        if (!$newFiles[$rel].Contains((Get-FileSha256 (Join-Path $install $rel)))) { throw "安装后文件校验失败：$rel" }
    }
    if ($StartCore -eq '1') { Start-Verified (Join-Path $install 'Atrium.exe') 'Core' '' }
    $settingsArguments = if ($StartCore -eq '1') { '--page about --require-core-ready' } else { '--page about' }
    Start-Verified (Join-Path $install 'Settings\Atrium.Settings.exe') 'Settings' $settingsArguments
    foreach ($process in $started) {
        if ($process.HasExited) { throw '新版程序在启动确认期间退出。' }
    }
    # With the core intentionally off, only settings is launched and verified.
    $confirmed = $true
    foreach ($rel in $retired) { Remove-EmptyParents $install $rel }
} catch {
    $failure = $_.Exception.Message
    $readFailure = $checkingPackage -and (Test-PackageReadFailure $_.Exception)
    if ($readFailure) { $failure = "暂时无法读取更新包，请稍后重试。$failure" }
    $invalidPackage = $checkingPackage -and !$readFailure
    if ($backupGuard -and !$confirmed) {
        $rollbackErrors = New-Object 'System.Collections.Generic.List[string]'
        if ($null -ne $placed) {
            try {
                $newCore = Join-Path $install 'Atrium.exe'
                if ($started.Count -and $StartCore -eq '1' -and (Test-Path -LiteralPath $newCore)) {
                    $quit = Start-Process -FilePath $newCore -ArgumentList '--exit' -WorkingDirectory $workingDirectory -WindowStyle Hidden -PassThru
                    try { [void]$quit.WaitForExit(8000) } finally { $quit.Dispose() }
                }
            } catch { }
            try {
                foreach ($process in $started) {
                    if (!$process.WaitForExit(3000)) {
                        $process.Kill()
                        [void]$process.WaitForExit(3000)
                    }
                }
                if ($started.Count) {
                    $children = Get-CimInstance -ClassName Win32_Process -Filter "Name='Atrium.exe' OR Name='Atrium.Settings.exe'" |
                        Where-Object { $_.ParentProcessId -in $started.Id -and $_.ExecutablePath -in @($coreExe, $settingsExe) }
                    foreach ($child in $children) {
                        $worker = Get-ProgramProcesses $child.ExecutablePath | Where-Object { $_.Id -eq $child.ProcessId }
                        if ($worker -and !$worker.WaitForExit(3000)) {
                            $worker.Kill()
                            [void]$worker.WaitForExit(3000)
                        }
                    }
                }
            } catch { $rollbackErrors.Add($_.Exception.Message) }
            # 恢复时先移到独立目录。单个文件无法核验时，继续恢复其他文件。
            foreach ($rel in $placed) {
                $src = Join-Path $install $rel
                if (![IO.File]::Exists($src)) { continue }
                try {
                    $moved = Join-Path $saved $rel
                    $errorCount = $rollbackErrors.Count
                    Move-SingleFile $src $moved -BestEffort -Errors $rollbackErrors
                    if ($errorCount -ne $rollbackErrors.Count) { continue }
                    $expected = $newFiles[$rel] | Select-Object -First 1
                    [void][Atrium.PackageCache]::RemoveFile($moved, $expected)
                    Remove-EmptyParents $saved $rel
                } catch { $rollbackErrors.Add($_.Exception.Message) }
            }
            for ($i = $createdDirs.Count - 1; $i -ge 0; $i--) {
                Remove-EmptyDirectoryIfEmpty (Join-Path $install $createdDirs[$i])
            }
            Remove-EmptyDirectoryIfEmpty $saved
            if ([IO.Directory]::Exists($saved)) { $failure += " 更新期间发生变化或无法核验的文件保留在 $saved。" }
        }
        foreach ($rel in $backedUp) {
            try {
                Move-SingleFile (Join-Path $backup $rel) (Join-Path $install $rel) $backupGuards[$rel] -BestEffort -Errors $rollbackErrors
            } catch { $rollbackErrors.Add($_.Exception.Message) }
        }
        $recoveryComplete = $rollbackErrors.Count -eq 0
        if (!$recoveryComplete) { $failure += " 恢复旧包未完成：$($rollbackErrors -join ' ')" }
    }
} finally {
    Close-Stage $backupGuard $backupGuards $confirmed
    Close-Stage $incomingGuard $incomingGuards $true
    foreach ($dir in @($incoming, $backup)) {
        if ([IO.Directory]::Exists($dir)) { $failure += " 保留的文件位于 $dir。" }
    }
    if ($claimed) {
        try {
            # 只允许把原索引原子改名到空位置，后台下载持锁时也不会覆盖新索引。
            if (!$confirmed) {
                $target = if ($invalidPackage) { $invalid } else { $StatePath }
                if (![Atrium.PackageCache]::Publish($claimPath, $claimHash, $target, $false)) { throw "已保留更新索引 $claimPath。" }
                $claimPath = $target
            }
            if ($confirmed -or $invalidPackage) {
                if (!(Remove-ClaimedPackage)) { $failure += " 无法核实或已修改的文件保留在 $claimDirectory。" }
                elseif (![Atrium.PackageCache]::RemoveFile($claimPath, $claimHash)) { $failure += " 已保留更新索引 $claimPath。" }
            }
        } catch { $failure += " $($_.Exception.Message) 更新目录为 $claimDirectory。" }
    }
    if ($catalogGuard) { $catalogGuard.Dispose() }
    if ($packageGuard) { $packageGuard.Dispose() }
    if (!$confirmed -and [IO.Directory]::Exists($backup)) { $recoveryComplete = $false }
    if (!$recoveryComplete) { $failure += ' 已跳过自动重启。' }
    if ($cacheResultMutexAcquired) { Write-Result }
    if ($installMutexAcquired -and !$confirmed -and $recoveryComplete) {
        $restoredCore = Join-Path $install 'Atrium.exe'; $backupCore = Join-Path $backup 'Atrium.exe'
        if ($coreStopped -and $StartCore -eq '1' -and (Test-Path -LiteralPath $restoredCore) -and !(Test-Path -LiteralPath $backupCore)) {
            try { Start-Process -FilePath $restoredCore -WorkingDirectory $workingDirectory -WindowStyle Hidden } catch { Write-Warning $_.Exception.Message }
        }
        $restoredSettings = Join-Path $install 'Settings\Atrium.Settings.exe'
        $backupSettings = Join-Path $backup 'Settings\Atrium.Settings.exe'
        $backupSettingsDll = Join-Path $backup 'Settings\Atrium.Settings.dll'
        if ((Test-Path -LiteralPath $restoredSettings) -and !(Test-Path -LiteralPath $backupSettings) -and !(Test-Path -LiteralPath $backupSettingsDll)) {
            try { Start-Process -FilePath $restoredSettings -ArgumentList '--page about' -WorkingDirectory $workingDirectory -WindowStyle Hidden }
            catch { Write-Warning $_.Exception.Message }
        }
    }
    foreach ($process in $started) { $process.Dispose() }
    if ($downloadMutex) { $downloadMutex.Dispose() }
    if ($installMutexAcquired) { try { $installMutex.ReleaseMutex() } catch { } }
    if ($installMutex) { $installMutex.Dispose() }
    if ($cacheResultMutexAcquired) { $cacheResultMutex.ReleaseMutex() }
    if ($cacheResultMutex) { $cacheResultMutex.Dispose() }
}
if ($confirmed) { Update-SearchService $install }
