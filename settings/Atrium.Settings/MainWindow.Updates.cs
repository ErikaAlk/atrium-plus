using System.Net;
using System.Runtime.InteropServices;
using System.Text.Json;
using Microsoft.UI.Xaml;

namespace Atrium.Settings;

public sealed partial class MainWindow
{
    // ---- Updates ----

    private ReleaseInfo? _latestRelease;
    private ReleaseInstaller.Prepared? _preparedRelease, _restartUpdate;
    private ReleaseInstaller.TransferStatus? _transferStatus;
    private DispatcherTimer? _downloadTimer;
    private bool _downloadRefreshBusy, _queueingDownload, _updatesClosed;

    private void ShowInstallAction()
    {
        InstallRelease.Content = _preparedRelease != null ? Loc.T("Restart and finish update")
            : _transferStatus is { CanRetry: false } || _queueingDownload ? Loc.T("Downloading in background") : Loc.T("Retry download");
        InstallRelease.IsEnabled = _updateCheck == null && !_queueingDownload
            && (_preparedRelease != null || _transferStatus?.CanRetry != false);
        InstallRelease.Visibility = _preparedRelease != null || _transferStatus != null || _latestRelease?.Download != null
            && _latestRelease.Version > typeof(MainWindow).Assembly.GetName().Version!
            ? Visibility.Visible : Visibility.Collapsed;
    }

    private void ObserveDownload()
    {
        if (_downloadTimer == null)
        {
            _downloadTimer = new DispatcherTimer { Interval = TimeSpan.FromSeconds(1) };
            _downloadTimer.Tick += async (_, _) => await RefreshDownloadAsync();
        }
        _downloadTimer.Start();
    }

    private async Task RefreshDownloadAsync()
    {
        if (_downloadRefreshBusy || _updatesClosed) return;
        _downloadRefreshBusy = true;
        try
        {
            var state = await Task.Run(() =>
            {
                var ready = ReleaseInstaller.ReadPrepared(typeof(MainWindow).Assembly.GetName().Version!);
                return (Ready: ready, Transfer: ready == null ? ReleaseInstaller.ReadTransferStatus() : null);
            });
            if (_updatesClosed) return;
            _preparedRelease = state.Ready;
            _transferStatus = state.Transfer;
            if (_preparedRelease != null)
            {
                UpdateStatus.Text = Loc.T("Update ready; restart to install");
                UpdateAvailableButton.Visibility = ReleaseLinks.Visibility = Visibility.Visible;
                ReleaseNotes.NavigateUri ??= new Uri("https://github.com/ErikaAlk/atrium-plus/releases");
                _downloadTimer?.Stop();
            }
            else if (_transferStatus != null)
            {
                UpdateStatus.Text = _transferStatus.Text;
                UpdateAvailableButton.Visibility = ReleaseLinks.Visibility = Visibility.Visible;
                ReleaseNotes.NavigateUri ??= new Uri("https://github.com/ErikaAlk/atrium-plus/releases");
                if (_transferStatus.CanRetry) _downloadTimer?.Stop();
                else ObserveDownload();
            }
            else
            {
                _downloadTimer?.Stop();
            }

            ShowInstallAction();
        }
        catch (Exception error) when (error is IOException or UnauthorizedAccessException or COMException or JsonException
            or InvalidDataException or ArgumentException or FormatException)
        {
            _preparedRelease = null;
            _transferStatus = null;
            if (!_updatesClosed)
            {
                ShowInstallAction();
                UpdateStatus.Text = Loc.F("Could not read download progress: {0}", error.Message);
            }
            _downloadTimer?.Stop();
        }
        finally { _downloadRefreshBusy = false; }
    }

    private async Task QueueDownloadAsync(ReleaseInfo? release, bool retry = false)
    {
        if (_queueingDownload) return;
        _queueingDownload = true;
        ShowInstallAction();
        try
        {
            using var worker = release != null ? ReleaseInstaller.StartBackgroundDownload(release, retry) : ReleaseInstaller.ResumeBackgroundDownload();
            using var cts = new CancellationTokenSource(TimeSpan.FromSeconds(45));
            await worker.WaitForExitAsync(cts.Token); // closing this window never cancels the transfer
            if (_updatesClosed) return;
            await RefreshDownloadAsync();
            if (worker.ExitCode != 0 && _transferStatus == null) UpdateStatus.Text = Loc.T("Could not start the background download. Try again.");
        }
        catch (OperationCanceledException) { if (!_updatesClosed) UpdateStatus.Text = Loc.T("Could not start the background download. Try again."); }
        catch (Exception error) when (error is IOException or System.ComponentModel.Win32Exception)
        { if (!_updatesClosed) UpdateStatus.Text = Loc.F("Could not start the background download: {0}", error.Message); }
        finally { _queueingDownload = false; if (!_updatesClosed) ShowInstallAction(); }
    }

    private async void OnInstallRelease(object sender, RoutedEventArgs e)
    {
        if (_updateCheck != null || _queueingDownload) return;
        if (_preparedRelease != null)
        {
            _restartUpdate = _preparedRelease;
            await CloseRequestedAsync();
            return;
        }
        if (_latestRelease?.Download == null && _transferStatus == null) return;
        await QueueDownloadAsync(_latestRelease, retry: true);
    }

    private void OnOpenUpdate(object sender, RoutedEventArgs e) => SelectPage(9);

    private async void OnCheckForUpdates(object sender, RoutedEventArgs e) => await CheckForUpdatesAsync();

    private async Task CheckForUpdatesAsync()
    {
        if (_updateCheck != null) return;
        using var cancel = new CancellationTokenSource();
        _updateCheck = cancel;
        CheckUpdateButton.IsEnabled = false;
        UpdateProgress.Visibility = Visibility.Visible;
        UpdateProgress.IsActive = true;
        ReleaseLinks.Visibility = Visibility.Collapsed;
        UpdateStatus.Text = Loc.T("Checking…");
        string? failText = null;
        try
        {
            string? failure = await Task.Run(ReleaseInstaller.ReadFailure, cancel.Token);
            if (cancel.IsCancellationRequested) return;
            failText = failure != null ? Loc.F("Update not installed: {0}", failure) : null;
            await RefreshDownloadAsync();
            if (cancel.IsCancellationRequested) return;
            if (_preparedRelease != null)
            {
                UpdateAvailableButton.Visibility = ReleaseLinks.Visibility = Visibility.Visible;
                UpdateStatus.Text = failText ?? Loc.T("Update ready; restart to install");
                ReleaseNotes.NavigateUri = new Uri("https://github.com/ErikaAlk/atrium-plus/releases");
                ShowInstallAction();
                return;
            }
            if (failText != null) UpdateAvailableButton.Visibility = Visibility.Visible;
            else if (_transferStatus is { CanRetry: false }) await QueueDownloadAsync(null);
            if (cancel.IsCancellationRequested || _preparedRelease != null) return;
            var release = await ReleaseInfo.FetchLatestAsync(cancel.Token);
            if (cancel.IsCancellationRequested || _preparedRelease != null) return;
            if (release == null)
            {
                UpdateAvailableButton.Visibility = failText != null ? Visibility.Visible : Visibility.Collapsed;
                UpdateStatus.Text = failText ?? Loc.T("No stable release yet");
                return;
            }
            var current = typeof(MainWindow).Assembly.GetName().Version!;
            int comparison = release.Version.CompareTo(current);
            UpdateAvailableButton.Visibility = comparison > 0 || failText != null ? Visibility.Visible : Visibility.Collapsed;
            UpdateStatus.Text = failText ?? (comparison > 0 ? Loc.F("Update available: {0}", release.Tag)
                : comparison == 0 ? Loc.T("You're up to date") : Loc.F("This version is newer than the latest stable release {0}", release.Tag));
            ReleaseNotes.NavigateUri = release.Page;
            _latestRelease = release;
            ShowInstallAction();
            ReleaseLinks.Visibility = Visibility.Visible;
            if (failText == null && comparison > 0 && release.Download != null &&
                (_transferStatus == null || _transferStatus.CanRetry || release.Version > _transferStatus.Version))
            {
                await QueueDownloadAsync(release);
            }
            else if (failText == null && _transferStatus != null)
            {
                UpdateStatus.Text = _transferStatus.Text;
            }
        }
        catch (Exception error) when (error is HttpRequestException or OperationCanceledException
            or JsonException or FormatException or InvalidOperationException or KeyNotFoundException or IOException or UnauthorizedAccessException)
        {
            if (cancel.IsCancellationRequested) return; // the window closed while checking
            UpdateStatus.Text = failText ?? _transferStatus?.Text ?? (error switch
            {
                OperationCanceledException => Loc.T("Connection timed out. Try again."),
                HttpRequestException { StatusCode: HttpStatusCode.Forbidden or HttpStatusCode.TooManyRequests }
                    => Loc.T("GitHub is not responding. Try again later."),
                HttpRequestException => Loc.T("Could not connect to GitHub. Try again."),
                IOException or UnauthorizedAccessException => Loc.F("Could not prepare the update: {0}", error.Message),
                _ => Loc.T("Could not read release information. Try again later."),
            });
        }
        finally
        {
            _updateCheck = null;
            if (!cancel.IsCancellationRequested)
            {
                UpdateProgress.IsActive = false;
                UpdateProgress.Visibility = Visibility.Collapsed;
                CheckUpdateButton.IsEnabled = true;
                ShowInstallAction();
            }
        }
    }
}
