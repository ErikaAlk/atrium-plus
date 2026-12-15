using System.ComponentModel;
using System.Runtime.InteropServices;
using System.Text;
using Microsoft.Win32.SafeHandles;

namespace Atrium.Settings;

internal sealed class SettingsReadException(string message) : IOException(message);

// Contents 为空引用表示首次使用。只有完整读入的文件才可作为下次保存的依据。
internal sealed record SettingsFileSnapshot(BarSettings Settings, string? Contents, double Version = 0, bool Corrupt = false)
{
    private static readonly UTF8Encoding Utf8 = new(true, true);

    [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    private static extern SafeFileHandle CreateFile(string path, uint access, FileShare share, IntPtr security,
        FileMode mode, uint flags, IntPtr template);

    [DllImport("kernel32.dll", SetLastError = true)]
    private static extern bool SetFileInformationByHandle(SafeFileHandle handle, int informationClass, byte[] info, uint size);

    [StructLayout(LayoutKind.Sequential)]
    private struct FileRenameInfo
    {
        public uint Flags;
        public IntPtr RootDirectory;
        public uint FileNameLength;
        public ushort FileName;
    }

    private static FileStream CreateReplacement(string path)
    {
        if (!OperatingSystem.IsWindows()) return new FileStream(path, FileMode.CreateNew, FileAccess.Write, FileShare.None);
        const uint WriteAndDelete = 0x40010000;
        var handle = CreateFile(path, WriteAndDelete, FileShare.None, IntPtr.Zero, FileMode.CreateNew, 0, IntPtr.Zero);
        if (!handle.IsInvalid) return new FileStream(handle, FileAccess.Write);
        int error = Marshal.GetLastPInvokeError();
        handle.Dispose();
        throw new IOException(path, new Win32Exception(error));
    }

    private static bool RenameReplacement(SafeFileHandle handle, string path, bool overwrite)
    {
        const int FileRenameInfoEx = 22;
        const uint ReplaceIfExists = 1, PosixSemantics = 2;
        var name = MemoryMarshal.AsBytes(path.AsSpan());
        var info = new FileRenameInfo { Flags = overwrite ? ReplaceIfExists | PosixSemantics : 0, FileNameLength = (uint)name.Length };
        byte[] buffer = new byte[Marshal.SizeOf<FileRenameInfo>() + name.Length];
        MemoryMarshal.Write(buffer, in info);
        name.CopyTo(buffer.AsSpan(Marshal.OffsetOf<FileRenameInfo>(nameof(FileRenameInfo.FileName)).ToInt32()));
        if (SetFileInformationByHandle(handle, FileRenameInfoEx, buffer, (uint)buffer.Length)) return true;
        int error = Marshal.GetLastPInvokeError();
        if (!overwrite && error is 80 or 183) return false;
        throw new IOException(path, new Win32Exception(error));
    }

    internal static StreamReader? OpenOriginal(string path, out string? text, out bool missing)
    {
        StreamReader? reader = null;
        missing = false;
        try
        {
            Directory.CreateDirectory(Path.GetDirectoryName(Path.GetFullPath(path))!);
            reader = new StreamReader(File.Open(path, FileMode.Open, FileAccess.Read, FileShare.Read | FileShare.Delete),
                Utf8, detectEncodingFromByteOrderMarks: false);
            text = reader.ReadToEnd();
            return reader;
        }
        catch (Exception e) when (e is IOException or UnauthorizedAccessException or DecoderFallbackException)
        {
            reader?.Dispose();
            text = null;
            missing = e is FileNotFoundException;
            return null;
        }
    }

    internal static bool TryWrite(string path, string text, SettingsFileSnapshot? expected)
    {
        string full = Path.GetFullPath(path);
        string tmp = $"{full}.{Environment.ProcessId}.{Guid.NewGuid():N}.tmp";
        bool created = false;
        try
        {
            byte[] bytes = Utf8.GetBytes(text);
            using var stream = CreateReplacement(tmp);
            created = true;
            stream.Write(bytes);
            stream.Flush(flushToDisk: true);
            string? contents = null;
            using var original = expected?.Contents == null ? null : OpenOriginal(full, out contents, out _);
            if (contents != expected?.Contents) return false;
            bool overwrite = expected == null || expected.Contents != null;
            if (OperatingSystem.IsWindows())
            {
                if (!RenameReplacement(stream.SafeFileHandle, full, overwrite)) return false;
            }
            else
            {
                File.Move(tmp, full, overwrite);
            }
            created = false;
            return true;
        }
        finally
        {
            if (created) File.Delete(tmp);
        }
    }
}
