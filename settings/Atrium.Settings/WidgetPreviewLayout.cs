using System.Text;
using System.Text.Json;
using System.Text.Json.Serialization;

namespace Atrium.Settings;

internal sealed record WidgetCell(string Kind, string Size, int Col, int Row, IReadOnlyList<string> Cities);

// 与 DesktopWidgets::Load 一致。已保存的空布局与首次使用分开处理，预览只读。
internal sealed record WidgetPreviewLayout(WidgetCell[] Cells, bool Available = true)
{
    internal static readonly WidgetPreviewLayout Unavailable = new([], false);
    internal static readonly WidgetPreviewLayout Initial = new([
        new("clock", "small", 0, 0, []),
        new("battery", "small", 1, 0, []),
        new("calendar", "medium", 0, 1, []),
        new("clock", "medium", 0, 2, []),
    ]);

    private const string DraftSuffix = ".pending";
    private static readonly UTF8Encoding Utf8 = new(true, true);
    private static readonly JsonSerializerOptions LayoutJson = new()
    {
        PropertyNamingPolicy = JsonNamingPolicy.CamelCase,
        UnmappedMemberHandling = JsonUnmappedMemberHandling.Disallow,
        RespectNullableAnnotations = true,
        RespectRequiredConstructorParameters = true,
    };

    private sealed record Draft(string Format, string Original, string Layout);
    private sealed record Document(Entry[] Widgets);
    private sealed record Reminder(string Text, bool Done = false);
    private sealed record Entry(string Kind, string Size = "small", double Col = 0, double Row = 0)
    {
        public string[] Cities { get; init; } = [];
        public JsonElement Text { get; init; }
        public JsonElement Folder { get; init; }
        public JsonElement Items { get; init; }
    }

    internal static FileSystemWatcher Watch(string path, Action reload)
    {
        string name = Path.GetFileName(path);
        var watcher = new FileSystemWatcher(Path.GetDirectoryName(path)!)
        {
            Filters = { name, name + DraftSuffix },
            NotifyFilter = NotifyFilters.LastWrite | NotifyFilters.FileName | NotifyFilters.Size,
        };
        void Changed(object sender, FileSystemEventArgs args) => reload();
        watcher.Changed += Changed;
        watcher.Created += Changed;
        watcher.Deleted += Changed;
        watcher.Renamed += Changed;
        watcher.EnableRaisingEvents = true;
        return watcher;
    }

    internal static WidgetPreviewLayout Read(string path)
    {
        var saved = ReadFile(path, out string original) ?? Initial;
        if (!saved.Available) return Unavailable;
        return ReadFile(path + DraftSuffix, out _, original) ?? saved;
    }

    // 只有文件不存在时返回 null。原文件不存在时，核心用空字符串标记草稿的起点。
    private static WidgetPreviewLayout? ReadFile(string path, out string text, string? original = null)
    {
        text = "";
        try
        {
            if ((File.GetAttributes(path) & (FileAttributes.Directory | FileAttributes.ReparsePoint)) != 0) return Unavailable;
            // 允许核心在读取期间替换布局或移除已提交的草稿。
            using var stream = File.Open(path, FileMode.Open, FileAccess.Read, FileShare.ReadWrite | FileShare.Delete);
            using var reader = new StreamReader(stream, Utf8, detectEncodingFromByteOrderMarks: false);
            text = reader.ReadToEnd();
            if (original == null) return Parse(text);

            var draft = JsonSerializer.Deserialize<Draft>(text, LayoutJson);
            if (draft is not { Format: "Atrium.WidgetDraft.1", Layout.Length: > 0 }) return Unavailable;
            // 原文件可能已经写入成功，核心还未来得及删除草稿。
            if (original != draft.Original && original != draft.Layout) return Unavailable;
            return Parse(draft.Layout);
        }
        catch (Exception error) when (error is IOException or UnauthorizedAccessException or JsonException or DecoderFallbackException)
        {
            if (error is FileNotFoundException) return null;
            return Unavailable;
        }
    }

    private static WidgetPreviewLayout Parse(string text)
    {
        var document = JsonSerializer.Deserialize<Document>(text, LayoutJson);
        if (document == null) return Unavailable;
        var cells = new List<WidgetCell>(document.Widgets.Length);
        foreach (var entry in document.Widgets)
        {
            if (entry == null || !Coordinate(entry.Col) || !Coordinate(entry.Row) || entry.Cities.Contains(null))
                return Unavailable;
            var (kind, size, col, row) = entry;
            if (entry.Text.ValueKind != JsonValueKind.Undefined && (kind != "notes" || entry.Text.Deserialize<string>() is not { Length: <= 8192 }))
                return Unavailable;
            if (entry.Folder.ValueKind != JsonValueKind.Undefined && (kind != "photos" || entry.Folder.Deserialize<string>() == null))
                return Unavailable;
            if (entry.Items.ValueKind != JsonValueKind.Undefined && (kind != "reminders" || !ValidReminders(entry.Items)))
                return Unavailable;
            bool supported = kind switch
            {
                "battery" => size == "small",
                "clock" or "digital" or "bluetooth" or "network" or "system" => size is "small" or "medium",
                "calendar" or "notes" or "reminders" or "photos" or "weather" => size is "small" or "medium" or "large",
                _ => false,
            };
            if (!supported) return Unavailable;
            cells.Add(new WidgetCell(kind, size, (int)col, (int)row, entry.Cities));
        }
        return new WidgetPreviewLayout([.. cells]);
    }

    private static bool ValidReminders(JsonElement items) =>
        items.Deserialize<Reminder[]>(LayoutJson) is { } list && list.All(item => item is { Text.Length: > 0 and <= 512 });

    private static bool Coordinate(double value) => value is >= 0 and <= int.MaxValue && value == Math.Truncate(value);
}

// 在所选屏幕的工作区像素内按原生 WidgetGrid 布局，完成后统一缩放到预览画布。
internal sealed class WidgetPreviewGrid(int width, int height, float scale, string edge, bool onRight)
{
    private const int Margin = 24, Gap = 16, Step = 164 + Gap;
    private static int Round(float n) => (int)MathF.Round(n, MidpointRounding.AwayFromZero);
    private int Pixels(double dip) => Round((float)dip * scale);
    private bool Vertical => edge is "left" or "right";

    internal readonly record struct Bounds(int X, int Y, int W, int H);

    internal Bounds Bar(double maxWidth, double thickness, double margin)
    {
        int along = Vertical ? height : width, across = Vertical ? width : height;
        int length = Math.Min(along, Pixels(Math.Min(560, maxWidth)));
        int depth = Math.Min(across, Pixels(thickness));
        int start = (along - length) / 2, offset = Pixels(margin);
        int cross = edge is "left" or "top" ? offset : across - offset - depth;
        return Vertical ? new Bounds(cross, start, depth, length) : new Bounds(start, cross, length, depth);
    }

    internal IEnumerable<(WidgetCell Cell, Bounds Rect)> Place(WidgetCell[] cells)
    {
        int room = Pixels(90);
        int workW = Vertical ? Math.Max(0, width - room) : width;
        int workH = Vertical ? height : Math.Max(0, height - room);
        int cols = Math.Max(1, (int)((workW / scale - 2 * Margin + Gap) / Step));
        int rows = Math.Max(1, (int)((workH / scale - 2 * Margin + Gap) / Step));
        bool[,] used = new bool[rows, cols];
        foreach (var cell in cells)
        {
            int wc = cell.Size == "small" ? 1 : 2, wr = cell.Size == "large" ? 2 : 1;
            int col = cell.Col, row = cell.Row;
            if (!Fits(col, row))
            {
                // 原生端逐行查找最近空位，距离相同时保留先找到的候选。
                const float Limit = 1e9f;
                float best = Limit;
                for (int r = 0; r <= rows - wr; r++)
                {
                    for (int c = 0; c <= cols - wc; c++)
                    {
                        if (!Fits(c, r)) continue;
                        float dx = c - (float)cell.Col, dy = r - (float)cell.Row;
                        float distance = dx * dx + dy * dy;
                        if (distance >= best) continue;
                        (best, col, row) = (distance, c, r);
                    }
                }
                if (best == Limit) continue;
            }
            for (int r = row; r < row + wr; r++)
                for (int c = col; c < col + wc; c++) used[r, c] = true;
            int visual = onRight ? cols - col - wc : col;
            int w = wc * Step - Gap, h = wr * Step - Gap;
            float left = 2 * visual + wc >= cols ? workW / scale - Margin - (cols - visual - wc) * Step - w : Margin + visual * Step;
            int x = (edge == "left" ? room : 0) + Pixels(left);
            int y = (edge == "top" ? room : 0) + Pixels(Margin + row * Step);
            yield return (cell with { Col = col, Row = row }, new Bounds(x, y, Pixels(w), Pixels(h)));

            bool Fits(int x, int y)
            {
                if (x < 0 || y < 0 || x > cols - wc || y > rows - wr) return false;
                for (int r = y; r < y + wr; r++)
                {
                    for (int c = x; c < x + wc; c++)
                        if (used[r, c]) return false;
                }
                return true;
            }
        }
    }
}
