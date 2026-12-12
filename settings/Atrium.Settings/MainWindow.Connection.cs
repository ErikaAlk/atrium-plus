using Microsoft.UI.Xaml;

namespace Atrium.Settings;

public sealed partial class MainWindow
{
    private DispatcherTimer? _reconnectTimer;
    private bool _reconnecting;

    private MainWindow ReloadSavedLanguage()
    {
        Loc.Apply(_session.Saved.Language);
        return App.ReloadWindow(7, _session.Draft, _session.Saved);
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
        SignalReadyWhenLoaded();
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
        bool preview = _settingsLoaded || _session.HasUnsavedChanges
            ? _session.ApplyReconnectSnapshot(state.Saved, state.Current, state.InstanceId, state.Revision, draftBefore)
            : _session.ApplyInitialState(state.Saved, state.Current, state.InstanceId, state.Revision);
        LoadIntoControls();
        _settingsLoaded = true;
        CenterScroll.IsEnabled = InspectorScroll.IsEnabled = true;
        WatchSettingsFile();
        UpdateButtons();
        if (preview && !_session.HasPinOverflow) SchedulePreview();
        SignalReadyWhenLoaded();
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
