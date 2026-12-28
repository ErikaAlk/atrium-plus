using Windows.Foundation;

namespace Atrium.Settings;

public sealed partial class MainWindow
{
    // 台前调度预览以 DIP 布局，侧边缩略图按桌面尺寸的约六成绘制。
    private const double StageBoxW = 100, StageBoxH = 64, StageSlotGap = 26, StageEdge = 16, StageMargin = 16;
    private const double StageTilt = 22, StageHoverTilt = 7;
    private const double StageBarH = 34, StageBarRoom = 56, StageWinGap = 30;

    private double StageSide => CurrentSettings.StageOnRight ? -1 : 1;

    private static GlassTile StageBarTile(double width, double height)
    {
        double w = Math.Min(width * 0.52, 480);
        return new GlassTile((width - w) / 2, height - 10 - StageBarH, w, StageBarH, StageBarH / 2, Scene: GlassScene.Dock);
    }

    private Rect StageBox(int i, int n, double w, double h)
    {
        double slot = StageBoxH + StageSlotGap, used = n * slot - StageSlotGap;
        double top = Math.Max(StageMargin, (h - StageBarRoom - used) / 2);
        double x = CurrentSettings.StageOnRight ? w - StageEdge - StageBoxW : StageEdge;
        return new Rect(x, top + i * slot, StageBoxW, StageBoxH);
    }

    // 前台窗口占据缩略图旁、任务栏上方的可用区域。
    private Rect StageRoom(double w, double h)
    {
        double strip = StageEdge + StageBoxW + StageWinGap;
        double left = CurrentSettings.StageOnRight ? StageWinGap : strip;
        double right = CurrentSettings.StageOnRight ? w - strip : w - StageWinGap;
        return new Rect(left, 22, Math.Max(40, right - left), Math.Max(40, h - StageBarRoom - 22 - 12));
    }

    private Rect StageFront(int count, double w, double h)
    {
        var room = StageRoom(w, h);
        double step = 18, n = Math.Min(count, 3);
        double fw = Math.Min(room.Width - step * (n - 1), (room.Height - step * (n - 1)) * 1.6), fh = fw / 1.6;
        double x0 = (room.Width - fw - step * (n - 1)) / 2, y0 = (room.Height - fh - step * (n - 1)) / 2;
        return new Rect(room.X + x0 + step * (n - 1), room.Y + y0 + step * (n - 1), fw, fh);
    }
}
