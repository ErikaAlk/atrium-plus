using System.Text.Json;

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

    internal static WidgetPreviewLayout Read(string path)
    {
        JsonElement root;
        try { root = JsonElement.Parse(SettingsPersistence.ReadUtf8(path)); }
        catch (Exception error) when (error is IOException or UnauthorizedAccessException or JsonException or System.Text.DecoderFallbackException)
        {
            if (error is FileNotFoundException) return Initial;
            return Unavailable;
        }
        return Parse(root);
    }

    private static WidgetPreviewLayout Parse(JsonElement root)
    {
        if (root.ValueKind != JsonValueKind.Object || root.GetPropertyCount() != 1 ||
            !root.TryGetProperty("widgets", out var list) || list.ValueKind != JsonValueKind.Array)
        {
            return Unavailable;
        }
        var cells = new List<WidgetCell>();
        foreach (var element in list.EnumerateArray())
        {
            if (element.ValueKind != JsonValueKind.Object || !element.TryGetProperty("kind", out var type) ||
                type.ValueKind != JsonValueKind.String || type.GetString() is not { } kind ||
                !Coordinate(element, "col", out int col) || !Coordinate(element, "row", out int row))
            {
                return Unavailable;
            }
            string size = "small";
            string[] cities = [];
            foreach (var field in element.EnumerateObject())
            {
                var value = field.Value;
                switch (field.Name)
                {
                    case "kind" or "col" or "row": break;
                    case "size" when value.ValueKind == JsonValueKind.String:
                        size = value.GetString()!;
                        break;
                    case "cities" when value.ValueKind == JsonValueKind.Array:
                        if (value.EnumerateArray().Any(c => c.ValueKind != JsonValueKind.String)) return Unavailable;
                        cities = [.. value.EnumerateArray().Select(c => c.GetString()!)];
                        break;
                    case "text" when kind == "notes" && value.ValueKind == JsonValueKind.String && value.GetString()!.Length <= 8192: break;
                    case "folder" when kind == "photos" && value.ValueKind == JsonValueKind.String: break;
                    case "items" when kind == "reminders" && value.ValueKind == JsonValueKind.Array && value.EnumerateArray().All(ValidReminder): break;
                    default: return Unavailable;
                }
            }
            bool supported = kind switch
            {
                "battery" => size == "small",
                "clock" or "digital" or "bluetooth" or "network" or "system" => size is "small" or "medium",
                "calendar" or "notes" or "reminders" or "photos" or "weather" => size is "small" or "medium" or "large",
                _ => false,
            };
            if (!supported) return Unavailable;
            cells.Add(new WidgetCell(kind, size, col, row, cities));
        }
        return new WidgetPreviewLayout([.. cells]);
    }

    private static bool ValidReminder(JsonElement item) =>
        item.ValueKind == JsonValueKind.Object && item.TryGetProperty("text", out var text) &&
        text.ValueKind == JsonValueKind.String && text.GetString()!.Length is > 0 and <= 512 &&
        item.EnumerateObject().All(f => f.Name == "text" || (f.Name == "done" && f.Value.ValueKind is JsonValueKind.True or JsonValueKind.False));

    private static bool Coordinate(JsonElement cell, string property, out int value)
    {
        value = 0;
        if (!cell.TryGetProperty(property, out var node)) return true;
        if (node.ValueKind != JsonValueKind.Number || !node.TryGetDouble(out double n) || n is < 0 or > int.MaxValue || n != Math.Truncate(n)) return false;
        value = (int)n;
        return true;
    }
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
