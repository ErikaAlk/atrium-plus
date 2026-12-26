using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Controls;
using Microsoft.UI.Xaml.Media.Imaging;
using Microsoft.Win32;
using System.Diagnostics;
using System.Runtime.InteropServices.WindowsRuntime;
using Microsoft.Graphics.Canvas;
using Microsoft.Graphics.Canvas.Effects;
using Microsoft.Graphics.Canvas.Geometry;
using Windows.Graphics.DirectX;

namespace Atrium.Settings;

public sealed partial class MainWindow
{
    private static string FinderPath => System.IO.Path.GetFullPath(System.IO.Path.Combine(AppContext.BaseDirectory, "..", "Finder", "AtriumFinder.exe"));
    private const int FinderWidth = 1440, FinderHeight = 830, FinderMargin = 45;
    private const float FinderScale = 1.5f;
    private sealed record FinderFrameRequest(int Generation, Lazy<Photo> Photo, BarSettings Settings);
    private FinderFrameRequest? _finderRequest;
    private bool _finderRendering;
    private WriteableBitmap? _finderBitmap;
    private const int FinderButtonTop = 57, FinderButtonHeight = 54, FinderButtonInset = 12; // 边距容纳按钮阴影
    private const int FinderButtonRows = FinderButtonHeight + 2 * FinderButtonInset;
    private const int FinderButtonOffset = (FinderButtonTop - FinderButtonInset) * FinderWidth * 4;
    private readonly record struct FinderBackgroundKey(Photo Photo, double Blur, GlassTone Tone, double CornerRadius);
    private sealed record FinderBackground(FinderBackgroundKey Key, byte[] Pixels, Backdrop Toolbar);
    private sealed class FinderPreviewCache
    {
        public static readonly (int Left, int Width)[] ToolbarButtons = [(321, 110), (816, 240), (1068, 71), (1151, 166), (1329, 54)];
        public Photo? Source;
        public byte[]? SourcePixels;
        public FinderBackground? Background;
        public readonly byte[] ButtonRows = new byte[FinderButtonRows * FinderWidth * 4];
    }
    private FinderPreviewCache? _finderCache;

    private const int FinderPage = 20;
    private readonly List<(SliderDef Def, SliderTile Tile)> _finderRows = [];

    private void AddFinderSlider(SliderDef def)
    {
        var tile = new SliderTile { Flat = true };
        tile.Configure(def.Title, def.Min, def.Max, def.Step, def.Unit);
        tile.UserValueChanged += value =>
        {
            if (_loading) return;
            def.Set(CurrentSettings, value);
            CurrentSettings.Preset = "custom";
            LoadMaterialControls();
            Changed();
        };
        _finderRows.Add((def, tile));
        FinderMaterialRows.Children.Add(tile);
    }

    private async void ShowFinderPreview()
    {
        if (_finderRequest is { } previous && previous.Generation == Photo.Generation &&
            previous.Settings.SameMaterial(CurrentSettings) && previous.Settings.CornerRadius == CurrentSettings.CornerRadius)
        {
            return;
        }
        _finderRequest = new FinderFrameRequest(Photo.Generation, Photo.Capture(), CurrentSettings.Clone());
        if (_finderRendering) return;
        _finderRendering = true;
        if (FinderForeground.Source == null)
        {
            using var stream = typeof(MainWindow).Assembly.GetManifestResourceStream("Finder.foreground.png")!;
            using var source = stream.AsRandomAccessStream();
            var foreground = new BitmapImage();
            foreground.SetSource(source);
            FinderForeground.Source = foreground;
        }
        FinderFrameRequest rendered;
        do
        {
            rendered = _finderRequest;
            var cache = _finderCache ??= new FinderPreviewCache();
            byte[] pixels = await Task.Run(() => RenderFinderMaterial(cache, rendered.Photo.Value, rendered.Settings));
            if (_session.Closed || _page != FinderPage)
            {
                _finderCache = null;
                _finderRequest = null;
                break;
            }
            if (rendered.Generation == Photo.Generation)
            {
                _finderBitmap ??= new WriteableBitmap(FinderWidth, FinderHeight);
                using (var target = _finderBitmap.PixelBuffer.AsStream()) target.Write(pixels);
                _finderBitmap.Invalidate();
                FinderPreview.Source = _finderBitmap;
                Ready("finder", rendered.Generation);
            }
        } while (rendered != _finderRequest);
        _finderRendering = false;
    }

    private static byte[] RenderFinderMaterial(FinderPreviewCache cache, Photo photo, BarSettings settings)
    {
        var tone = GlassTone.For(settings, true);
        var key = new FinderBackgroundKey(photo, settings.Blur, tone, settings.CornerRadius);
        // ShowFinderPreview 写完上一帧才开始下一帧。按钮只改动这些行，重画前恢复底图即可。
        byte[] rows = cache.ButtonRows;
        var background = cache.Background;
        if (background == null || background.Key != key)
        {
            background = cache.Background = RenderFinderBackground(cache, key);
            Buffer.BlockCopy(background.Pixels, FinderButtonOffset, rows, 0, rows.Length);
        }
        else
        {
            Buffer.BlockCopy(rows, 0, background.Pixels, FinderButtonOffset, rows.Length);
        }
        // 与原生访达的工具栏相同：菜单色调，去掉深色轮廓，阴影收窄。
        var buttonTone = GlassTone.For(settings, true, GlassScene.Menu);
        var button = GlassSpec.For(settings, FinderScale, GlassScene.Menu) with
        {
            Radius = 27,
            Inset = FinderButtonInset,
            FlatFace = true,
            Shade = buttonTone.Shade,
            Tone = buttonTone,
            Look = GlassLook.For(GlassScene.Menu, true) with
            {
                OutlineSide = 0,
                OutlineEnds = 0,
                RimSide = 0.6f,
                ShadowSigma = 2.5f * FinderScale,
                ShadowDy = FinderScale
            },
            Tint = buttonTone.Tint,
            TintMix = buttonTone.Mix,
            Shadow = 0.10f
        };
        // 坐标来自 900 DIP 原生窗口的 ToolRect，包含相邻控件之间的间距。
        foreach (var (left, width) in FinderPreviewCache.ToolbarButtons)
        {
            GlassRenderer.Draw(background.Toolbar, background.Pixels, left - FinderButtonInset, FinderButtonTop - FinderButtonInset,
                width + 2 * FinderButtonInset, FinderButtonRows, button);
        }
        return background.Pixels;
    }

    private static FinderBackground RenderFinderBackground(FinderPreviewCache cache, FinderBackgroundKey key)
    {
        var (photo, blur, tone, cornerRadius) = key;
        if (cache.Source != photo)
        {
            cache.SourcePixels ??= new byte[FinderWidth * FinderHeight * 4];
            photo.Paint(cache.SourcePixels, FinderWidth, FinderHeight, FinderWidth, FinderHeight, 0, 0, 1);
            cache.Source = photo;
        }
        var device = CanvasDevice.GetSharedDevice();
        using var source = CanvasBitmap.CreateFromBytes(device, cache.SourcePixels!, FinderWidth, FinderHeight, DirectXPixelFormat.B8G8R8A8UIntNormalized);
        using var output = new CanvasRenderTarget(device, FinderWidth, FinderHeight, 96);
        using var frost = new GaussianBlurEffect
        {
            Source = source,
            BlurAmount = (float)BarSettings.BlurSigmaDip(blur) * FinderScale,
            BorderMode = EffectBorderMode.Hard
        };
        // 与原生访达相同，饱和度之后按通道做伽马变换完成染色。预览画的是深色访达。
        using var vivid = new SaturationEffect { Source = frost, Saturation = tone.Vibrancy };
        var (ra, re, ro) = tone.GammaTransfer(0);
        var (ga, ge, go) = tone.GammaTransfer(1);
        var (ba, be, bo) = tone.GammaTransfer(2);
        using var glass = new GammaTransferEffect
        {
            Source = vivid,
            RedAmplitude = ra,
            RedExponent = re,
            RedOffset = ro,
            GreenAmplitude = ga,
            GreenExponent = ge,
            GreenOffset = go,
            BlueAmplitude = ba,
            BlueExponent = be,
            BlueOffset = bo,
            AlphaDisable = true,
            ClampOutput = true,
        };
        float radius = (float)cornerRadius * FinderScale;
        using var window = CanvasGeometry.CreateRoundedRectangle(device, FinderMargin, FinderMargin,
            FinderWidth - 2 * FinderMargin, FinderHeight - 2 * FinderMargin, radius, radius);
        // Golden Gate 的深色文件区覆盖 80% 底色，侧栏底色随原生前景一起绘制。
        var content = Windows.UI.Color.FromArgb(204, 35, 35, 35);
        using (var draw = output.CreateDrawingSession())
        {
            draw.DrawImage(source);
            using var clip = draw.CreateLayer(1, window);
            draw.DrawImage(glass);
            draw.FillRectangle(FinderMargin + 264, FinderMargin, 1086, 740, content);
        }
        byte[] pixels = output.GetPixelBytes();
        // 原生工具栏采样窗口底色，采样范围延伸到窗口边界之外。
        using (var draw = output.CreateDrawingSession())
        {
            draw.DrawImage(glass);
            draw.FillRectangle(0, 0, FinderWidth, FinderHeight, content);
        }
        // 按钮与阴影均在前 123 行；保留折射、模糊采样所需的上下边距。
        const int ToolbarBackdropHeight = 300;
        var backdrop = Backdrop.FromPixels(FinderWidth, ToolbarBackdropHeight, output.GetPixelBytes(0, 0, FinderWidth, ToolbarBackdropHeight));
        return new FinderBackground(key, pixels, backdrop);
    }

    private static bool OwnsFinderVerb(string kind)
    {
        using var key = Registry.CurrentUser.OpenSubKey($@"Software\Classes\{kind}\shell");
        using var command = key?.OpenSubKey(@"Atrium.Finder\command");
        return string.Equals(key?.GetValue(null) as string, "Atrium.Finder", StringComparison.OrdinalIgnoreCase) &&
               string.Equals(command?.GetValue(null) as string, $"\"{FinderPath}\" \"%1\"", StringComparison.OrdinalIgnoreCase);
    }
    private void RefreshFinder()
    {
        bool wasLoading = _loading;
        _loading = true;
        foreach (var (def, tile) in _finderRows) tile.SetValue(def.Get(CurrentSettings));
        _loading = wasLoading;
        bool folders = OwnsFinderVerb("Directory"), drives = OwnsFinderVerb("Drive");
        bool installed = System.IO.File.Exists(FinderPath);
        bool enabled = installed && CurrentSettings.Finder && _session.Saved.Finder;
        OpenFinderButton.IsEnabled = enabled;
        DefaultFinderButton.IsEnabled = enabled && !(folders && drives);
        RestoreFinderButton.IsEnabled = installed && (folders || drives);
        FinderState.Text = Loc.T(!installed ? "Finder is missing from the installation folder." :
            CurrentSettings.Finder != _session.Saved.Finder ? "Save to apply the Finder setting." :
            folders && drives ? "Folders and drives open in Atrium Plus Finder." :
            folders || drives ? "Only some folder associations use Finder." : "Folders and drives use the current Windows default.");
    }
    private void OnFinderToggled(object sender, RoutedEventArgs e)
    {
        if (_loading) return;
        CurrentSettings.Finder = FinderSwitch.IsOn;
        Changed();
        RefreshFinder();
    }
    private void OnOpenFinder(object sender, RoutedEventArgs e) =>
        Process.Start(new ProcessStartInfo(FinderPath) { UseShellExecute = false });
    private async Task<bool> RunFinderAssociationAsync(bool enable, bool verifyOnly = false)
    {
        if (!enable && !OwnsFinderVerb("Directory") && !OwnsFinderVerb("Drive")) return true;
        if (!System.IO.File.Exists(FinderPath))
        {
            ShowMessage(InfoBarSeverity.Error, Loc.T("Could not change folder associations"), Loc.T("Finder is missing from the installation folder."));
            return false;
        }
        string command = enable ? "--set-default" : verifyOnly ? "--check-restore-default" : "--restore-default";
        using var process = Process.Start(new ProcessStartInfo(FinderPath, command) { UseShellExecute = false })!;
        await process.WaitForExitAsync();
        if (process.ExitCode == 0 && (verifyOnly || (OwnsFinderVerb("Directory") == enable && OwnsFinderVerb("Drive") == enable))) return true;
        string reason = process.ExitCode == 0
            ? Loc.T("Folder associations changed. Check the current default and try again.")
            : new System.ComponentModel.Win32Exception(process.ExitCode).Message;
        ShowMessage(InfoBarSeverity.Error, Loc.T("Could not change folder associations"), reason);
        return false;
    }
    private async void OnFinderDefault(object sender, RoutedEventArgs e) { await RunFinderAssociationAsync(true); RefreshFinder(); }
    private async void OnFinderRestore(object sender, RoutedEventArgs e) { await RunFinderAssociationAsync(false); RefreshFinder(); }
}
