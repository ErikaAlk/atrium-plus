using Microsoft.UI.Xaml;

namespace Atrium.Settings;

public sealed partial class MainWindow
{
    private DispatcherTimer? _reconnectTimer;
    private bool _reconnecting;
    private FileSystemWatcher? _settingsWatcher;
    private int _settingsReload;

    private MainWindow UseSavedLanguage()
    {
        if (_updatesClosed || !_settingsLoaded || !RootGrid.IsLoaded || Loc.UsesLanguage(_session.Saved.Language)) return this;
        Loc.Apply(_session.Saved.Language);
        return App.ReloadWindow(_page, _session.Draft, _session.Saved);
    }

    private async Task ConnectAndLoadAsync()
    {
        // 切换语言会重新创建窗口。即使暂时无法连接，也应保留旧窗口没有提交的编辑。
        var pending = App.TakePendingState();
        if (pending is { Saved: not null, Current: not null })
        {
            _session.ApplyInitialState(pending.Saved, pending.Current, null, 0);
            LoadIntoControls();
            UpdateButtons();
        }
        RootGrid.Loaded += OnSettingsRootLoaded;
        try
        {
            await _client.ConnectAsync(800);
            if (_updatesClosed || _session.Closed) return;
            await SyncConnectedStateAsync();
            if (_updatesClosed || _session.Closed) return;
            WatchCore();
            _reconnectTimer = new DispatcherTimer { Interval = TimeSpan.FromSeconds(2) };
            _reconnectTimer.Tick += async (_, _) => await ReconnectAsync();
            _reconnectTimer.Start();
        }
        finally { FinishCoreChange(); }
    }

    private void OnSettingsRootLoaded(object sender, RoutedEventArgs args)
    {
        RootGrid.Loaded -= OnSettingsRootLoaded;
        if (UseSavedLanguage() == this) SignalReadyWhenLoaded();
    }

    private void SignalReadyWhenLoaded()
    {
        if (!_settingsLoaded || _updatesClosed || !RootGrid.IsLoaded) return;
        App.SignalStartupReady(_client.Connected && _client.StateConfirmed);
    }

    private async Task SyncConnectedStateAsync()
    {
        long draftBefore = _session.DraftVersion;
        var state = await _client.GetAsync();
        if (_updatesClosed || _session.Closed || state == null) return;
        if (_settingsLoaded || _session.HasUnsavedChanges)
            _session.ApplyReconnectSnapshot(state.Saved, state.Current, state.InstanceId, state.Revision, draftBefore);
        else
            _session.ApplyInitialState(state.Saved, state.Current, state.InstanceId, state.Revision);
        LoadIntoControls();
        _settingsLoaded = true;
        CenterScroll.IsEnabled = InspectorScroll.IsEnabled = true;
        WatchSettingsFile();
        UpdateButtons();
        if (!_closePending && _dialog == null && UseSavedLanguage() != this) return;
        if (state.FromCore && _session.NeedsPreview(state.Current)) SchedulePreview();
        SignalReadyWhenLoaded();
    }

    private void WatchSettingsFile()
    {
        string? dir = Path.GetDirectoryName(CoreClient.SettingsPath);
        if (_settingsWatcher != null || dir == null || !Directory.Exists(dir)) return;
        _settingsWatcher = new FileSystemWatcher(dir, "settings.json")
        {
            NotifyFilter = NotifyFilters.LastWrite | NotifyFilters.FileName | NotifyFilters.Size,
        };
        void OnChanged(object _1, FileSystemEventArgs _2) => DispatcherQueue.TryEnqueue(ReloadExternal);
        _settingsWatcher.Changed += OnChanged;
        _settingsWatcher.Created += OnChanged;
        _settingsWatcher.Renamed += OnChanged;
        _settingsWatcher.EnableRaisingEvents = true;
    }

    private async void ReloadExternal()
    {
        int id = ++_settingsReload;
        await Task.Delay(120);
        if (_saveTask is { } saving) await saving;
        if (id != _settingsReload || _updatesClosed || _session.Closed || !_client.Connected) return;
        var state = await _client.GetAsync();
        if (id != _settingsReload || _updatesClosed || _session.Closed || state is not { FromCore: true }) return;
        if (!_session.ApplyExternalChange(state.Saved, state.Revision)) return;
        LoadIntoControls();
        UpdateButtons();
        if (!_closePending && _dialog == null && UseSavedLanguage() != this) return;
        if (_previewBusy || _session.NeedsPreview(state.Current)) SchedulePreview();
    }

    private void FinishCoreChange(bool watch = false)
    {
        _coreChanging = false;
        if (_updatesClosed) return;
        if (watch) WatchCore();
        ShowStatus(_client.Connected);
        if (_closeAfterCore) { _closeAfterCore = false; _ = CloseRequestedAsync(); }
    }

    private async Task ReconnectAsync()
    {
        if (_reconnecting || _coreChanging || _updatesClosed || _saveTask != null || _closePending || !_client.ShouldReconnect) return;
        _reconnecting = true;
        CoreSwitch.IsEnabled = SaveButton.IsEnabled = false;
        try
        {
            await _client.ConnectAsync(300);
            if (_updatesClosed) return;
            await SyncConnectedStateAsync();
            if (_updatesClosed) return;
            WatchCore();
        }
        finally
        {
            _reconnecting = false;
            if (!_updatesClosed) ShowStatus(_client.Connected);
        }
    }
}
