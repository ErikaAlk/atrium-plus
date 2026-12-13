using System.Text;

namespace Atrium.Settings;

internal sealed class SettingsReadException(string message) : IOException(message);

// Contents 为空引用表示首次使用。只有完整读入的文件才可作为下次保存的依据。
internal sealed record SettingsFileSnapshot(BarSettings Settings, string? Contents, double Version = 0, bool Corrupt = false)
{
    private static readonly UTF8Encoding Utf8 = new(true, true);

    internal static string? ReadText(string path, out bool missing)
    {
        missing = false;
        try
        {
            Directory.CreateDirectory(Path.GetDirectoryName(Path.GetFullPath(path))!);
            using var reader = new StreamReader(path, Utf8, detectEncodingFromByteOrderMarks: false);
            return reader.ReadToEnd();
        }
        catch (Exception e) when (e is IOException or UnauthorizedAccessException or DecoderFallbackException)
        {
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
            using (var stream = new FileStream(tmp, FileMode.CreateNew, FileAccess.Write, FileShare.None))
            {
                created = true;
                stream.Write(bytes);
                stream.Flush(flushToDisk: true);
            }
            // 外部编辑器不持有本程序的互斥锁。临时文件写完后再次核对已读版本。
            if (expected?.Contents != null && ReadText(full, out _) != expected.Contents)
                return false;
            File.Move(tmp, full, overwrite: expected == null || expected.Contents != null);
            created = false;
            return true;
        }
        finally
        {
            if (created) File.Delete(tmp);
        }
    }
}
