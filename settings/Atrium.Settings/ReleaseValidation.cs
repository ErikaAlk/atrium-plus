using System.Diagnostics;
using System.IO.Compression;
using System.Runtime.InteropServices;
using System.Security.Cryptography;
using System.Text.Json;
using Microsoft.Win32.SafeHandles;

namespace Atrium.Settings;

internal static class ReleaseValidation
{
    internal const int MaxEntries = 4096;
    internal const long MaxTotalUncompressedBytes = 512L * 1024 * 1024;

    internal static void VerifyZipDigest(string zipPath, string? expectedDigest, Func<string, string>? localize = null)
    {
        if (string.IsNullOrWhiteSpace(expectedDigest))
        {
            string missing = "The update package failed verification. Download again.";
            throw new IOException(localize?.Invoke(missing) ?? missing);
        }
        using var stream = File.OpenRead(zipPath);
        string actual = "sha256:" + Convert.ToHexString(SHA256.HashData(stream));
        if (!actual.Equals(expectedDigest, StringComparison.OrdinalIgnoreCase))
        {
            string message = "The update package failed verification. Download again.";
            throw new IOException(localize?.Invoke(message) ?? message);
        }
    }

    internal static void ExtractZipSafely(
        string zipPath,
        string destination,
        int maxEntries = MaxEntries,
        long maxTotalUncompressedBytes = MaxTotalUncompressedBytes)
    {
        string destRoot = Path.GetFullPath(destination);
        if (!destRoot.EndsWith(Path.DirectorySeparatorChar)) destRoot += Path.DirectorySeparatorChar;
        using var archive = ZipFile.OpenRead(zipPath);
        if (archive.Entries.Count > maxEntries)
            throw new InvalidDataException($"Zip archive exceeds entry limit ({archive.Entries.Count} > {maxEntries}).");
        long declaredTotal = 0;
        foreach (var entry in archive.Entries)
        {
            string name = entry.FullName;
            if (Path.IsPathRooted(name) || name.StartsWith('/') || name.StartsWith('\\') ||
                name.Split('/', '\\').Any(segment => segment == ".."))
            {
                throw new InvalidDataException($"Zip entry contains unsafe path: {name}");
            }
            string fullPath = Path.GetFullPath(Path.Combine(destRoot, name));
            if (!fullPath.StartsWith(destRoot, StringComparison.OrdinalIgnoreCase))
                throw new InvalidDataException($"Zip entry escapes destination: {name}");
            if (entry.Length < 0 || entry.Length > maxTotalUncompressedBytes - declaredTotal)
                throw new InvalidDataException($"Zip archive exceeds uncompressed size limit ({maxTotalUncompressedBytes} bytes).");
            declaredTotal += entry.Length;
        }
        Directory.CreateDirectory(destRoot);
        byte[] buffer = new byte[81920];
        long totalBytes = 0;
        foreach (var entry in archive.Entries)
        {
            string fullPath = Path.GetFullPath(Path.Combine(destRoot, entry.FullName));
            if (entry.FullName.EndsWith('/') || entry.FullName.EndsWith('\\'))
            {
                Directory.CreateDirectory(fullPath);
            }
            else
            {
                Directory.CreateDirectory(Path.GetDirectoryName(fullPath)!);
                using var entryStream = entry.Open();
                using var output = new FileStream(fullPath, FileMode.Create, FileAccess.Write, FileShare.None);
                int read;
                while ((read = entryStream.Read(buffer, 0, buffer.Length)) > 0)
                {
                    totalBytes += read;
                    if (totalBytes > maxTotalUncompressedBytes)
                        throw new InvalidDataException($"Zip archive exceeds uncompressed size limit ({maxTotalUncompressedBytes} bytes).");
                    output.Write(buffer, 0, read);
                }
            }
        }
    }

    internal static void ValidatePackage(
        string directory,
        Version expected,
        Func<string, Version>? versionReader = null,
        Func<string, string>? localize = null)
    {
        string core = Path.Combine(directory, "Atrium.exe");
        string indexer = Path.Combine(directory, "AtriumIndexer.exe");
        string settings = Path.Combine(directory, "Settings", "Atrium.Settings.exe");
        string settingsDll = Path.ChangeExtension(settings, ".dll");
        if (!File.Exists(core) || !File.Exists(indexer) || !File.Exists(settings) || !File.Exists(settingsDll))
        {
            string missing = "The update package is missing program files. Download again.";
            throw new IOException(localize?.Invoke(missing) ?? missing);
        }
        versionReader ??= ReadFileVersion;
        if (versionReader(core) != expected || versionReader(settingsDll) != expected)
        {
            string mismatch = "The update package does not match the release. Download again.";
            throw new IOException(localize?.Invoke(mismatch) ?? mismatch);
        }
    }

    private static Version ReadFileVersion(string path)
    {
        using var guard = File.OpenRead(path);
        var info = FileVersionInfo.GetVersionInfo(path);
        return new Version(info.FileMajorPart, info.FileMinorPart, info.FileBuildPart, info.FilePrivatePart);
    }

    private sealed record ManifestFile(string Path, string Sha256);
    private sealed record PackageManifest(int Schema, string Version, ManifestFile[] Files);

    [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    private static extern SafeFileHandle CreateFile(string path, uint access, FileShare share, IntPtr security,
        FileMode mode, uint flags, IntPtr template);

    [DllImport("kernel32.dll", SetLastError = true)]
    private static extern bool SetFileInformationByHandle(SafeFileHandle handle, int informationClass, ref byte info, uint size);

    private static FileStream OpenForRetirement(string path)
    {
        const uint ReadAndDelete = 0x80010000; // GENERIC_READ | DELETE
        const uint OpenReparsePoint = 0x00200000;
        var handle = CreateFile(path, ReadAndDelete, FileShare.Read | FileShare.Delete, IntPtr.Zero,
            FileMode.Open, OpenReparsePoint, IntPtr.Zero);
        if (!handle.IsInvalid) return new FileStream(handle, FileAccess.Read);
        int error = Marshal.GetLastPInvokeError();
        handle.Dispose();
        throw new IOException(path, new System.ComponentModel.Win32Exception(error));
    }

    private static void DeleteVerifiedFile(FileStream stream)
    {
        const int FileDispositionInfo = 4;
        byte delete = 1;
        if (!SetFileInformationByHandle(stream.SafeFileHandle, FileDispositionInfo, ref delete, sizeof(byte)))
            throw new IOException(stream.Name, new System.ComponentModel.Win32Exception(Marshal.GetLastPInvokeError()));
    }

    internal static void RemoveSupersededPackage(string cache, string directory, string version)
    {
        string root = Path.TrimEndingDirectorySeparator(Path.GetFullPath(directory));
        string[] segments = Path.GetRelativePath(cache, root).Split(Path.DirectorySeparatorChar);
        if (!segments[0].StartsWith("package-", StringComparison.OrdinalIgnoreCase)) return;
        bool legacy = segments[0].Equals("package-background", StringComparison.OrdinalIgnoreCase);
        if (!legacy && !Guid.TryParseExact(segments[0][8..], "N", out _)) return;
        if (segments is not ([_] or [_, "Atrium"] or [_, "unpacked"] or [_, "unpacked", "Atrium"])) return;
        string parent = cache;
        foreach (string segment in segments)
        {
            parent = Path.Combine(parent, segment);
            if (!Directory.Exists(parent) || File.GetAttributes(parent).HasFlag(FileAttributes.ReparsePoint)) return;
        }
        string manifestPath = Path.Combine(root, "package-manifest.json");
        if (!File.Exists(manifestPath) || File.GetAttributes(manifestPath).HasFlag(FileAttributes.ReparsePoint)) return;
        // 删除前确认每个文件和每层目录都来自同一份清单，并禁止并发写入。
        var guards = new List<FileStream>();
        var directories = new List<string> { root };
        try
        {
            var manifestFile = OpenForRetirement(manifestPath);
            guards.Add(manifestFile);
            var manifest = JsonSerializer.Deserialize<PackageManifest>(manifestFile, JsonSerializerOptions.Web);
            if (manifest is not { Schema: 1, Files.Length: > 0 } || (manifest.Version != version && manifest.Version + ".0" != version)) return;
            var expected = new Dictionary<string, string>(StringComparer.OrdinalIgnoreCase);
            var parents = new HashSet<string>(StringComparer.OrdinalIgnoreCase);
            foreach (var entry in manifest.Files)
            {
                if (entry == null || string.IsNullOrWhiteSpace(entry.Path) || !expected.TryAdd(entry.Path, entry.Sha256)) return;
                for (string? dir = Path.GetDirectoryName(entry.Path); !string.IsNullOrEmpty(dir) && parents.Add(dir); dir = Path.GetDirectoryName(dir)) { }
            }
            if (!expected.ContainsKey("Atrium.exe") || !expected.ContainsKey(@"Settings\Atrium.Settings.exe")) return;
            for (int i = 0; i < directories.Count; i++)
            {
                foreach (string path in Directory.EnumerateFileSystemEntries(directories[i]))
                {
                    var attributes = File.GetAttributes(path);
                    if (attributes.HasFlag(FileAttributes.ReparsePoint)) return;
                    string relative = Path.GetRelativePath(root, path);
                    if (attributes.HasFlag(FileAttributes.Directory))
                    {
                        if (!parents.Remove(relative)) return;
                        directories.Add(path);
                    }
                    else if (!path.Equals(manifestPath, StringComparison.OrdinalIgnoreCase))
                    {
                        if (!expected.Remove(relative, out string? digest)) return;
                        var stream = OpenForRetirement(path);
                        guards.Add(stream);
                        if (!Convert.ToHexString(SHA256.HashData(stream)).Equals(digest, StringComparison.OrdinalIgnoreCase)) return;
                    }
                }
            }
            if (expected.Count != 0 || parents.Count != 0) return;
            foreach (var stream in guards) DeleteVerifiedFile(stream);
        }
        finally { foreach (var stream in guards) stream.Dispose(); }
        for (int i = directories.Count - 1; i >= 0; i--)
        {
            if (Directory.EnumerateFileSystemEntries(directories[i]).Any()) return;
            Directory.Delete(directories[i]);
        }
        for (int i = 1; i < segments.Length; i++)
        {
            parent = Path.GetDirectoryName(parent)!;
            if (Directory.EnumerateFileSystemEntries(parent).Any()) break;
            Directory.Delete(parent);
        }
    }

    internal static void SaveJsonAtomic<T>(string path, T value)
    {
        if (Path.GetDirectoryName(Path.GetFullPath(path)) is { Length: > 0 } dir)
            Directory.CreateDirectory(dir);
        string temporary = $"{path}.{Environment.ProcessId}.{Guid.NewGuid():N}.tmp";
        try
        {
            using (var stream = new FileStream(temporary, FileMode.CreateNew, FileAccess.Write, FileShare.None))
            {
                JsonSerializer.Serialize(stream, value);
                stream.Flush(flushToDisk: true);
            }
            File.Move(temporary, path, overwrite: true);
        }
        catch
        {
            try
            {
                if (File.Exists(temporary)) File.Delete(temporary);
            }
            catch (IOException) { }
            catch (UnauthorizedAccessException) { }
            throw;
        }
    }

    internal sealed record UpdateResult(string? Error, string? Warning);

    internal static UpdateResult? ReadResultWithLock(string resultPath, string mutexName, Action<Exception>? logError = null)
    {
        using var mutex = new Mutex(false, mutexName);
        bool acquired = false;
        try
        {
            try { acquired = mutex.WaitOne(TimeSpan.FromSeconds(2)); }
            catch (AbandonedMutexException) { acquired = true; }
            if (!acquired || !File.Exists(resultPath)) return null;
            return ReadStateOrDiscardInvalid(resultPath, path =>
            {
                using var result = JsonDocument.Parse(File.ReadAllText(path));
                string? error = result.RootElement.TryGetProperty("error", out var prop) && prop.ValueKind == JsonValueKind.String
                    ? prop.GetString()
                    : null;
                string? warning = result.RootElement.TryGetProperty("warning", out var note) && note.ValueKind == JsonValueKind.String
                    ? note.GetString()
                    : null;
                File.Delete(path);
                if (!string.IsNullOrEmpty(error)) return new UpdateResult(error, null);
                return string.IsNullOrEmpty(warning) ? null : new UpdateResult(null, warning);
            }, logError);
        }
        finally
        {
            if (acquired) mutex.ReleaseMutex();
        }
    }

    internal static T? ReadStateOrDiscardInvalid<T>(string path, Func<string, T?> read, Action<Exception>? logError) where T : class
    {
        try { return read(path); }
        catch (Exception error) when (error is JsonException or FormatException or InvalidOperationException)
        {
            logError?.Invoke(error);
            File.Delete(path);
            return null;
        }
    }

    internal static T? TryRecoverPrepared<T>(
        Func<T?> readPrepared,
        string statePath,
        string? workDirectory,
        Action<Exception>? logError = null) where T : class
    {
        // 清单和版本核验主动抛出的 IOException 使用 COR_E_IO。文件占用等系统错误保留就绪记录。
        const int ManagedIOException = unchecked((int)0x80131620);
        try
        {
            return readPrepared();
        }
        catch (Exception error) when (error is JsonException or FormatException or InvalidDataException or ArgumentException
            or FileNotFoundException or DirectoryNotFoundException or IOException { HResult: ManagedIOException })
        {
            logError?.Invoke(error);
            try { if (File.Exists(statePath)) File.Delete(statePath); }
            catch (IOException cleanup) { logError?.Invoke(cleanup); }
            try { if (Directory.Exists(workDirectory)) Directory.Delete(workDirectory, true); }
            catch (IOException cleanup) { logError?.Invoke(cleanup); }
            return null;
        }
    }
}
