using System.Diagnostics;
using System.IO.Pipes;
using System.Runtime.InteropServices;
using System.Text.Json;
using System.Text.Json.Nodes;
using Microsoft.CSharp.RuntimeBinder;
using Microsoft.Win32;
using Microsoft.Win32.SafeHandles;

namespace Atrium.Settings;

internal enum CommitStatus { Saved, Conflict, Error }

internal sealed record CoreState(BarSettings Saved, BarSettings Current, string? InstanceId, ulong Revision, bool FromCore);

internal sealed record CommitResult(
    CommitStatus Status,
    BarSettings? ServerSaved = null,
    string? InstanceId = null,
    ulong Revision = 0,
    string? Warning = null,
    string? Error = null)
{
    public bool Succeeded => Status == CommitStatus.Saved;
    public bool IsConflict => Status == CommitStatus.Conflict;
}

// Client of the Atrium.Core settings pipe (docs/SETTINGS-PROTOCOL.md). When the
// core is not running, settings are read from and written to the file directly.
internal sealed partial class CoreClient : IDisposable
{
    [DllImport("kernel32.dll", SetLastError = true)]
    private static extern bool GetNamedPipeServerProcessId(IntPtr pipe, out uint processId);

    [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    private static extern SafeWaitHandle OpenMutex(uint access, bool inherit, string name);

    private readonly string _pipeName;
    private readonly bool _sessionPipe;
    private readonly string _settingsPath;
    private readonly string? _expectedServerExe;

    internal CoreClient(
        string? pipeName = null,
        string? settingsPath = null,
        string? expectedServerExe = null)
    {
        using var process = Process.GetCurrentProcess();
        _sessionPipe = pipeName == null;
        _pipeName = pipeName ?? "Atrium.Core." + process.SessionId;
        _settingsPath = settingsPath ?? SettingsPath;
        _expectedServerExe = expectedServerExe;
    }

    internal static bool TryParseDataDirArgument(string[] args, out string? dir, out bool specified)
    {
        dir = null;
        specified = false;
        for (int i = 0; i < args.Length; i++)
        {
            if (!string.Equals(args[i], "--data-dir", StringComparison.Ordinal)) continue;
            specified = true;
            if (i + 1 >= args.Length) { dir = null; return false; }
            string raw = args[++i];
            if (string.IsNullOrWhiteSpace(raw) || !Path.IsPathFullyQualified(raw)) { dir = null; return false; }
            if (raw.StartsWith(@"\\", StringComparison.Ordinal) &&
                !raw.StartsWith(@"\\?\", StringComparison.Ordinal) &&
                !raw.StartsWith(@"\\.\", StringComparison.Ordinal))
            {
                string trimmed = raw.TrimEnd('\\', '/');
                int slash = trimmed.IndexOfAny(['\\', '/'], 2);
                if (slash < 0 || slash + 1 >= trimmed.Length) { dir = null; return false; }
            }
            try
            {
                dir = Path.TrimEndingDirectorySeparator(Path.GetFullPath(raw));
            }
            catch (Exception e) when (e is ArgumentException or NotSupportedException or PathTooLongException)
            {
                dir = null;
                return false;
            }
        }
        return true;
    }

    public static string DataDirectory
    {
        get
        {
            string dir;
            if (Development)
            {
                if (!TryParseDataDirArgument(Environment.GetCommandLineArgs(), out string? custom, out bool specified))
                    throw new ArgumentException("Invalid --data-dir argument; expected a fully qualified absolute path.", "--data-dir");
                dir = specified && custom != null
                    ? custom
                    : Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData), "Atrium");
            }
            else
            {
                dir = Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData), "Atrium");
            }
            return dir;
        }
    }

    public static string SettingsPath => Path.Combine(DataDirectory, "settings.json");

    private readonly SemaphoreSlim _io = new(1, 1);
    private readonly CancellationTokenSource _lifetime = new();
    private CancellationTokenSource? _connection;
    private readonly byte[] _readBuffer = new byte[4096];
    private NamedPipeClientStream? _pipe;
    private bool _connectionLost;
    private SettingsFileSnapshot? _fileSnapshot;
    private int _externalVersion;
    private bool _needsFileRead = true;
    internal static bool Development
    {
        get
        {
#if ATRIUM_DEVELOPMENT
            return true;
#else
            string? exe = CoreExe();
            return Environment.GetCommandLineArgs().Contains("--development") ||
                (exe != null && File.Exists(Path.Combine(Path.GetDirectoryName(exe)!, "development.txt")));
#endif
        }
    }
    public string? LastSaveWarning { get; private set; }
    public string? ConnectionError { get; private set; }

    public bool Connected => _pipe is { IsConnected: true };
    public bool CanSave => !_lifetime.IsCancellationRequested && !_connectionLost &&
        (_pipe == null ? !_needsFileRead : Connected && StateConfirmed);
    public bool ShouldReconnect => !Connected && (_connectionLost || _needsFileRead || SessionCoreExists());

    private bool SessionCoreExists()
    {
        if (!_sessionPipe || !OperatingSystem.IsWindows()) return false;
        using var handle = OpenMutex(0x00100000 /* SYNCHRONIZE */, false, @"Local\Atrium.Core");
        return !handle.IsInvalid || Marshal.GetLastPInvokeError() != 2 /* ERROR_FILE_NOT_FOUND */;
    }

    private static string BusyMessage => Loc.T("Another window is connected to Atrium Plus or the core is starting. Settings will reconnect automatically.");
    private static string ReadError => Loc.T("The settings file could not be read. Saving is disabled until the file can be loaded.");
    public int ProcessId { get; private set; }
    public bool StateConfirmed { get; private set; }
    public string? InstanceId { get; private set; }
    public ulong Revision { get; private set; }

    public static string? CoreExe()
    {
        foreach (string? p in new[] { Path.Combine(AppContext.BaseDirectory, "..", "Atrium.exe"), Path.Combine(AppContext.BaseDirectory, "Atrium.exe") })
            if (File.Exists(p)) return Path.GetFullPath(p);
        return null;
    }

    internal static ProcessStartInfo CoreStartInfo(string exe, string[]? args = null, bool? development = null)
    {
        bool dev = development ?? Development;
        if (dev && TryParseDataDirArgument(args ?? Environment.GetCommandLineArgs(), out string? custom, out bool specified) && specified && custom != null)
        {
            var info = new ProcessStartInfo(exe) { UseShellExecute = false };
            info.ArgumentList.Add("--development");
            info.ArgumentList.Add("--data-dir");
            info.ArgumentList.Add(custom);
            return info;
        }
        return new ProcessStartInfo(exe) { UseShellExecute = true };
    }

    public async Task<bool> ConnectAsync(int timeoutMs, bool waitForStartup = false)
    {
        Disconnect();
        if (_sessionPipe && !waitForStartup && !SessionCoreExists())
        {
            _connectionLost = false;
            ConnectionError = null;
            return false;
        }
        var pipe = new NamedPipeClientStream(".", _pipeName, PipeDirection.InOut, PipeOptions.Asynchronous);
        try
        {
            await pipe.ConnectAsync(timeoutMs, _lifetime.Token);
            if (OperatingSystem.IsWindows()) pipe.ReadMode = PipeTransmissionMode.Message;
            // The name is session-wide; only this distribution's executable owns our settings.
            if (!GetNamedPipeServerProcessId(pipe.SafePipeHandle.DangerousGetHandle(), out uint pid))
            {
                _connectionLost = true;
                ConnectionError = Loc.T("The core did not respond or the connection was lost; the running state is not confirmed.");
                pipe.Dispose();
                return false;
            }
            string? expected = _expectedServerExe ?? CoreExe();
            if (!ProcessImage.Matches(pid, expected))
            {
                _connectionLost = true;
                ConnectionError = Loc.T("Atrium Plus is running from another location; the core in this folder was not connected.");
                pipe.Dispose();
                return false;
            }
            _lifetime.Token.ThrowIfCancellationRequested();
            _connection = CancellationTokenSource.CreateLinkedTokenSource(_lifetime.Token);
            _pipe = pipe;
            ProcessId = (int)pid;
            _connectionLost = false;
            ConnectionError = null;
            return true;
        }
        catch (Exception e) when (e is TimeoutException or IOException or UnauthorizedAccessException
            or ArgumentException or InvalidOperationException or OperationCanceledException or System.ComponentModel.Win32Exception)
        {
            if (e is TimeoutException)
            {
                _connectionLost = SessionCoreExists();
                ConnectionError = _connectionLost ? BusyMessage : null;
            }
            else if (e is not OperationCanceledException)
            {
                _connectionLost = true;
                ConnectionError = Loc.F("Could not connect to the core in this folder: {0}", e.Message);
            }
            pipe.Dispose();
            return false;
        }
    }

    public void Disconnect(bool coreStopped = false)
    {
        if (_pipe != null || coreStopped) _needsFileRead = true;
        _connection?.Cancel(); // also wakes every request waiting for the semaphore
        _connection?.Dispose();
        _connection = null;
        _pipe?.Dispose();
        _pipe = null;
        ProcessId = 0;
        StateConfirmed = false;
        InstanceId = null;
        Revision = 0;
        if (coreStopped) { _connectionLost = false; ConnectionError = null; }
    }

    private async Task<JsonNode?> RequestAsync(JsonObject request)
    {
        var pipe = _pipe;
        var connection = _connection;
        if (pipe is not { IsConnected: true } || connection == null || _lifetime.IsCancellationRequested) return null;
        // 同一份程序可以使用不同的数据目录。核实核心的配置路径后才能向它发送修改。
        if (!StateConfirmed && request["op"]?.GetValue<string>() != "get") return null;
        using var deadline = CancellationTokenSource.CreateLinkedTokenSource(connection.Token, _lifetime.Token);
        deadline.CancelAfter(TimeSpan.FromSeconds(5)); // includes queueing, writing and the reply
        bool entered = false;
        try
        {
            await _io.WaitAsync(deadline.Token);
            entered = true;
            deadline.Token.ThrowIfCancellationRequested();
            if (!ReferenceEquals(pipe, _pipe)) return null;
            byte[] bytes = JsonSerializer.SerializeToUtf8Bytes(request);
            await pipe.WriteAsync(bytes, deadline.Token);
            await pipe.FlushAsync(deadline.Token);
            using var message = new MemoryStream();
            do
            {
                int n = await pipe.ReadAsync(_readBuffer, deadline.Token);
                if (n == 0) throw new IOException("pipe closed");
                message.Write(_readBuffer, 0, n);
                if (message.Length > 1024 * 1024) throw new IOException(Loc.T("The core's reply was too large"));
            } while (!pipe.IsMessageComplete);
            if (!ReferenceEquals(pipe, _pipe)) return null;
            var reply = JsonNode.Parse(message.GetBuffer().AsSpan(0, (int)message.Length));
            return reply is JsonObject ? reply : null;
        }
        catch (Exception e) when (e is IOException or ObjectDisposedException or JsonException or OperationCanceledException)
        {
            if (ReferenceEquals(pipe, _pipe))
            {
                _connectionLost = true;
                ConnectionError = Loc.T("The core did not respond or the connection was lost; the running state is not confirmed.");
                Disconnect();
            }
            return null;
        }
        finally
        {
            if (entered) _io.Release();
        }
    }

    // State from the core, or from the file when it is not running.
    public async Task<CoreState?> GetAsync()
    {
        var pipe = _pipe;
        var r = await RequestAsync(new JsonObject { ["op"] = "get" });
        // 已断开的旧请求不能把离线文件设为保存依据。只有下一次同步才接收新的来源。
        if (!ReferenceEquals(pipe, _pipe)) return null;
        if (pipe != null)
        {
            string? path = ParseNonEmptyString(r?["path"]);
            if (r != null && ParseNonEmptyString(r["op"]) == "state" && r["saved"] is JsonObject saved && r["current"] is JsonObject current &&
                path != null && Path.IsPathFullyQualified(path) && path.IndexOfAny(Path.GetInvalidPathChars()) < 0 &&
                string.Equals(Path.GetFullPath(path), Path.GetFullPath(_settingsPath), StringComparison.OrdinalIgnoreCase))
            {
                StateConfirmed = true;
                InstanceId = ParseNonEmptyString(r["instanceId"]);
                Revision = ParseRevision(r["revision"]);
                return new CoreState(
                    BarSettings.FromJson(saved, new()),
                    BarSettings.FromJson(current, new()),
                    InstanceId,
                    Revision,
                    true);
            }
            _connectionLost = true;
            ConnectionError = path == null
                ? Loc.T("The core did not respond or the connection was lost; the running state is not confirmed.")
                : Loc.T("Atrium Plus is using a different settings folder. Close this window, then open Settings from the running taskbar.");
            Disconnect();
        }
        if (_connectionLost || _lifetime.IsCancellationRequested) return null;
        var file = await ReadFileSerializedAsync();
        if (file == null) return null;
        return new CoreState(file, file.Clone(), null, 0, false);
    }

    public Task<string?> PreviewAsync(BarSettings s) => Send("preview", s);

    public async Task<CommitResult> CommitAsync(BarSettings s, string? expectedInstanceId = null, ulong expectedRevision = 0)
    {
        LastSaveWarning = null;
        if (!CanSave)
        {
            return new CommitResult(
                CommitStatus.Error,
                Error: ConnectionError ??
                    Loc.T("The connection to the core was lost; the save result is not confirmed. Reconnect and check the saved settings."));
        }
        if (Connected)
            return await SendCommitAsync(s, expectedInstanceId ?? InstanceId, expectedRevision > 0 ? expectedRevision : Revision);
        int externalVersion = Volatile.Read(ref _externalVersion);
        var snapshot = s.Clone();
        bool entered = false;
        try
        {
            await _io.WaitAsync(_lifetime.Token);
            entered = true;
            if (!CanSave)
            {
                return new CommitResult(
                    CommitStatus.Error,
                    Error: Loc.T("The connection to the core was lost; the save result is not confirmed. Reconnect and check the saved settings."));
            }
            if (Connected) return new(CommitStatus.Error, Error: BusyMessage);
            // 前一份草稿遇到外部更改时，队列中基于同一份旧文件的草稿也需要合并。
            if (externalVersion != Volatile.Read(ref _externalVersion))
                return new(CommitStatus.Conflict, _fileSnapshot!.Settings.Clone());
            var result = await Task.Run(() => CommitOffline(snapshot));
            LastSaveWarning = result.Warning;
            return result;
        }
        catch (OperationCanceledException)
        {
            return new CommitResult(
                CommitStatus.Error,
                Error: Loc.T("The connection to the core was lost; the save result is not confirmed. Reconnect and check the saved settings."));
        }
        catch (Exception e) when (e is IOException or UnauthorizedAccessException)
        {
            if (e is SettingsReadException)
            {
                _needsFileRead = true;
                ConnectionError = ReadError;
                return new CommitResult(CommitStatus.Error, Error: ConnectionError);
            }
            return new CommitResult(CommitStatus.Error, Error: e.Message);
        }
        finally
        {
            if (entered) _io.Release();
        }
    }

    private CommitResult CommitOffline(BarSettings snapshot)
    {
        // 核心启动后会等离线写入结束再读取设置。两个主题窗口也使用同一把互斥锁。
        using var gate = new Mutex(true, @"Local\Atrium.Settings.File", out bool ownsGate);
        if (!ownsGate) return new(CommitStatus.Error, Error: Loc.T("Another window is saving settings. Try saving again."));
        try
        {
            if (!CanSave || _fileSnapshot == null || Connected || SessionCoreExists()) return new(CommitStatus.Error, Error: BusyMessage);
            var (disk, conflict, startupChanged) = SettingsPersistence.CommitSnapshot(_settingsPath, snapshot, _fileSnapshot, FormatPersistenceError);
            _fileSnapshot = disk;
            if (conflict)
            {
                disk.Settings.Pins ??= ImportTaskbarPins();
                Interlocked.Increment(ref _externalVersion);
                return new(CommitStatus.Conflict, disk.Settings.Clone());
            }
            return new(CommitStatus.Saved, Warning: startupChanged ? ApplyWindowsStartup(snapshot) : null);
        }
        finally { gate.ReleaseMutex(); }
    }

    public Task<string?> CancelAsync() => Send("cancel", null);

    // 注册表在预检与提交之间仍可能发生变化。基于最新设置恢复访达，避免覆盖其他字段。
    public async Task<CoreState?> KeepAssociatedFinderEnabledAsync()
    {
        var state = await GetAsync();
        if (state == null || state.Saved.Finder) return state;
        var saved = state.Saved.Clone();
        saved.Finder = true;
        var result = await CommitAsync(saved, state.InstanceId, state.Revision);
        if (result.Succeeded) return new CoreState(saved, saved.Clone(), result.InstanceId, result.Revision, state.FromCore);
        // 最新文件还未交给设置窗口。恢复写入失败时必须重新同步，才能用它作为下次保存的依据。
        if (!state.FromCore) _needsFileRead = true;
        return null;
    }

    // Puts a desktop widget in the first free place ("clock", "medium"); null on success.
    public async Task<string?> AddWidgetAsync(string kind, string size)
    {
        var r = await RequestAsync(new JsonObject { ["op"] = "add-widget", ["kind"] = kind, ["size"] = size });
        if (r == null) return "widget unavailable";
        return r["op"]?.GetValue<string>() == "ok" ? null : r["message"]?.GetValue<string>() ?? "error";
    }

    private async Task<CommitResult> SendCommitAsync(BarSettings s, string? expectedInstanceId, ulong expectedRevision)
    {
        var request = new JsonObject { ["op"] = "commit", ["settings"] = s.ToJson() };
        if (!string.IsNullOrEmpty(expectedInstanceId)) request["instanceId"] = expectedInstanceId;
        if (expectedRevision > 0) request["expectedRevision"] = expectedRevision;
        var r = await RequestAsync(request);
        if (r == null)
        {
            return new CommitResult(
                CommitStatus.Error,
                Error: Loc.T("The core did not reply in time or the connection closed; the result is not confirmed. Please reconnect."));
        }
        string? op = r["op"]?.GetValue<string>();
        if (op == "ok")
        {
            string? id = ParseNonEmptyString(r["instanceId"]) ?? InstanceId;
            ulong rev = ParseRevision(r["revision"]);
            if (rev == 0) rev = Revision;
            InstanceId = id;
            Revision = rev;
            LastSaveWarning = r["warning"]?.GetValue<string>();
            return new CommitResult(CommitStatus.Saved, InstanceId: id, Revision: rev, Warning: LastSaveWarning);
        }
        if (op == "conflict")
        {
            var serverSaved = BarSettings.FromJson(r["saved"] as JsonObject, new());
            string? id = ParseNonEmptyString(r["instanceId"]) ?? InstanceId;
            ulong rev = ParseRevision(r["revision"]);
            InstanceId = id;
            Revision = rev;
            string message = r["message"]?.GetValue<string>() ?? "conflict";
            return new CommitResult(CommitStatus.Conflict, serverSaved, id, rev, Error: message);
        }
        return new CommitResult(CommitStatus.Error, Error: r["message"]?.GetValue<string>() ?? "error");
    }

    // Null on success, otherwise an error message.
    private async Task<string?> Send(string op, BarSettings? s)
    {
        var request = new JsonObject { ["op"] = op };
        if (s != null) request["settings"] = s.ToJson();
        bool connected = Connected;
        var r = await RequestAsync(request);
        // Not connected: nothing to preview. A connection lost on the way: not done.
        if (r == null)
        {
            return connected || _connectionLost
                ? Loc.T("The core did not reply in time or the connection closed; the result is not confirmed. Please reconnect.")
                : null;
        }
        return r["op"]?.GetValue<string>() == "ok" ? null : r["message"]?.GetValue<string>() ?? "error";
    }

    private async Task<BarSettings?> ReadFileSerializedAsync()
    {
        bool entered = false;
        try
        {
            await _io.WaitAsync(_lifetime.Token);
            entered = true;
            var disk = await Task.Run(() => ReadFile(_settingsPath));
            if (_lifetime.IsCancellationRequested || _connectionLost || _pipe != null) return null;
            if (_fileSnapshot?.Contents != null && disk is { Contents: null }) disk = null;
            if (disk != null)
            {
                if (disk.Contents != _fileSnapshot?.Contents) Interlocked.Increment(ref _externalVersion);
                _fileSnapshot = disk;
            }
            _needsFileRead = disk == null;
            ConnectionError = disk == null ? ReadError : null;
            return disk?.Settings;
        }
        catch (OperationCanceledException)
        {
            return null;
        }
        finally
        {
            if (entered) _io.Release();
        }
    }

    private static string? ParseNonEmptyString(JsonNode? node) =>
        node is JsonValue v && v.TryGetValue(out string? s) && !string.IsNullOrEmpty(s) ? s : null;

    private static ulong ParseRevision(JsonNode? node)
    {
        if (node is not JsonValue v) return 0;
        if (v.TryGetValue(out ulong u)) return u;
        return v.TryGetValue(out double d) && double.IsFinite(d) && d >= 0 ? (ulong)d : 0;
    }

    private static SettingsFileSnapshot? ReadFile(string path)
    {
        var disk = SettingsPersistence.ReadSnapshot(path);
        if (disk == null) return null;
        // First run (no "pins" key yet): show what the core would import.
        disk.Settings.Pins ??= ImportTaskbarPins();
        return disk;
    }

    // The pins of the Windows taskbar, as the core imports them on first run.
    public static List<PinnedApp> ImportTaskbarPins()
    {
        var pins = new List<PinnedApp>();
        try
        {
            string dir = Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.ApplicationData),
                "Microsoft", "Internet Explorer", "Quick Launch", "User Pinned", "TaskBar");
            if (!Directory.Exists(dir)) return pins;
            foreach (string? f in Directory.EnumerateFiles(dir, "*.lnk").OrderBy(x => x, StringComparer.OrdinalIgnoreCase))
                pins.Add(new PinnedApp(Path.GetFileNameWithoutExtension(f), f, "", ""));
        }
        catch (Exception e) when (e is IOException or UnauthorizedAccessException)
        {
        }
        return pins.Count > 64 ? pins.GetRange(0, 64) : pins;
    }

    private static string FormatPersistenceError(string key, object?[] args) => key switch
    {
        "The settings file could not be read. Saving is disabled until the file can be loaded." => ReadError,
        "Could not save {0}: settings file uses a newer format version (v{1} > v{2}). Update Atrium Plus before saving." =>
            Loc.F("Could not save {0}: settings file uses a newer format version (v{1} > v{2}). Update Atrium Plus before saving.", args),
        "Could not back up corrupt settings file {0} before saving; original file was kept." =>
            Loc.F("Could not back up corrupt settings file {0} before saving; original file was kept.", args),
        _ => string.Format(System.Globalization.CultureInfo.InvariantCulture, key, args),
    };

    private static string? ApplyWindowsStartup(BarSettings s)
    {
        if (Development || !OperatingSystem.IsWindows()) return null;
        try
        {
            using var run = Registry.CurrentUser.CreateSubKey(@"Software\Microsoft\Windows\CurrentVersion\Run");
            string exe = CoreExe() ?? throw new FileNotFoundException(Loc.T("Atrium.exe was not found"));
            string command = $"\"{exe}\"";
            if (s.StartOnLogin)
            {
                RemoveLogonTask(exe, strictOwner: false);
                run.SetValue("Atrium", command);
            }
            else
            {
                if (run.GetValue("Atrium") is string owner && !string.Equals(owner, command, StringComparison.OrdinalIgnoreCase))
                    throw new IOException(Loc.T("That startup entry belongs to Atrium Plus in another location"));
                RemoveLogonTask(exe, strictOwner: true);
                run.DeleteValue("Atrium", throwOnMissingValue: false);
            }
        }
        catch (Exception e) when (e is IOException or UnauthorizedAccessException or System.Security.SecurityException)
        {
            return Loc.F("Settings were saved, but Windows startup could not be changed: {0}. Toggle Start with Windows again, then save.", e.Message);
        }
        return null;
    }

    // Atrium starts from the HKCU Run key; remove any leftover Task Scheduler logon task for this install.
    private static void RemoveLogonTask(string exe, bool strictOwner)
    {
        if (!OperatingSystem.IsWindows()) return;
        string name = "Atrium Startup-" + System.Security.Principal.WindowsIdentity.GetCurrent().User?.Value;
        dynamic? service = null, folder = null, task = null, definition = null, actions = null, action = null;
        try
        {
            service = Activator.CreateInstance(Type.GetTypeFromProgID("Schedule.Service")!)!;
            service.Connect();
            folder = service.GetFolder("\\");
            try { task = folder.GetTask(name); }
            catch (COMException e) when (e.HResult == unchecked((int)0x80070002)) { return; } // no task
            definition = task.Definition;
            actions = definition.Actions;
            if ((int)actions.Count < 1) return;
            action = actions.Item(1);
            string? command = (action.Path as string)?.Trim('"');
            if (!string.Equals(command, exe, StringComparison.OrdinalIgnoreCase))
            {
                if (strictOwner)
                    throw new IOException(Loc.T("That startup entry belongs to Atrium Plus in another location"));
                return;
            }
            folder.DeleteTask(name, 0);
        }
        catch (Exception e) when (e is RuntimeBinderException or COMException or ArgumentException)
        {
            throw new IOException(e.Message, e);
        }
        finally
        {
            static void Release(object? com) { if (com != null && Marshal.IsComObject(com)) Marshal.FinalReleaseComObject(com); }
            Release(action);
            Release(actions);
            Release(definition);
            Release(task);
            Release(folder);
            Release(service);
        }
    }

    public void Dispose()
    {
        _lifetime.Cancel();
        Disconnect();
        // In-flight requests still release this semaphore after Disconnect completes their I/O.
    }
}
