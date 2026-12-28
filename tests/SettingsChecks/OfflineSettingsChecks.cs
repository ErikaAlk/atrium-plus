using Atrium.Settings;

internal static class OfflineSettingsChecks
{
    public static async Task RunAsync(string path)
    {
        static void Check(bool condition, string message)
        {
            if (!condition) throw new InvalidOperationException(message);
        }

        using var first = new CoreClient("Atrium.Test." + Guid.NewGuid().ToString("N"), path);
        using var second = new CoreClient("Atrium.Test." + Guid.NewGuid().ToString("N"), path);
        var initial = new BarSettings { Height = 71, Pins = [] };
        Check(!first.CanSave && !(await first.CommitAsync(initial)).Succeeded, "载入前禁止保存");
        Check(await first.GetAsync() != null && first.CanSave, "允许首次使用");
        Check((await first.CommitAsync(initial)).Succeeded, "创建设置文件");
        byte[] original = File.ReadAllBytes(path);
        Check(!SettingsFileSnapshot.TryWrite(path, "{}", new SettingsFileSnapshot(new(), null)) &&
              File.ReadAllBytes(path).SequenceEqual(original),
            "首次保存时已有其他进程创建同名文件，保留原文件");
        using (File.Open(path, FileMode.Open, FileAccess.Read, FileShare.None))
        {
            Check(await second.GetAsync() == null && !second.CanSave, "读取被独占的文件时禁止保存");
        }
        Check(!(await second.CommitAsync(new())).Succeeded && File.ReadAllBytes(path).SequenceEqual(original), "解除占用后必须重新载入");
        File.Move(path, path + ".moving");
        Check(await second.GetAsync() == null && !second.CanSave && second.ShouldReconnect && !File.Exists(path),
            "首次读取被占用后临时移走文件，不能当作首次使用");
        File.Move(path + ".moving", path);
        var loaded = await second.GetAsync() ?? throw new InvalidOperationException("无法重新载入离线文件");
        Check(loaded.Saved.Height == 71 && second.CanSave, "重新载入原设置");
        var oldSnapshot = SettingsPersistence.ReadSnapshot(path) ?? throw new InvalidOperationException("无法读取保存前的文件");

        var earlier = first.CommitAsync(new BarSettings { Height = 44, Pins = [] });
        var later = first.CommitAsync(new BarSettings { Height = 88, Pins = [] });
        var read = first.GetAsync();
        var firstWrite = await earlier;
        var lastWrite = await later;
        Check(firstWrite.Succeeded && lastWrite.Succeeded && (await read)?.Saved.Height == 88 &&
              SettingsPersistence.ReadSettings(path).Height == 88, $"连续提交后读取最后一次写入。{firstWrite.Error} {lastWrite.Error}");
        Check(!SettingsFileSnapshot.TryWrite(path, oldSnapshot.Contents!, oldSnapshot) && SettingsPersistence.ReadSettings(path).Height == 88 &&
            !Directory.EnumerateFiles(Path.GetDirectoryName(path)!, Path.GetFileName(path) + ".*.tmp").Any(),
            "临时文件写入期间发生变更，保留新文件并清除本次临时文件");
        var edit = loaded.Saved.Clone();
        edit.ShowClock = !edit.ShowClock;
        var conflict = await second.CommitAsync(edit);
        Check(conflict.IsConflict && conflict.ServerSaved?.Height == 88 && SettingsPersistence.ReadSettings(path).Height == 88,
            "其他窗口的设置不被覆盖");
        var session = new SettingsSession();
        session.ApplyInitialState(loaded.Saved, edit, null, 0);
        session.ApplyConflict(conflict.ServerSaved!, 0, null);
        Check(session.Draft.Height == 88 && session.Draft.ShowClock == edit.ShowClock &&
              (await second.CommitAsync(session.Draft)).Succeeded, "合并两边的修改后重新保存");
        var baseline = new BarSettings { Pins = [new("A", @"C:\A.exe", "", ""), new("B", @"C:\B.exe", "", "")] };
        var preview = baseline.Clone();
        preview.Pins!.RemoveAt(0);
        var cleared = new BarSettings { Pins = [] };
        var pins = new SettingsSession();
        pins.ApplyInitialState(baseline, preview, null, 1);
        Check(pins.ApplyExternalChange(cleared, 2) && !pins.HasUnsavedChanges && pins.NeedsPreview(preview) && !pins.NeedsPreview(cleared),
            "外部清空固定项时同步任务栏中残留的预览");
        var enabled = await first.KeepAssociatedFinderEnabledAsync();
        Check(enabled is { Saved.Finder: true, Saved.Height: 88 } && enabled.Saved.ShowClock == edit.ShowClock,
            "恢复访达时保留其他窗口写入的字段");
        var changed = enabled!.Saved.Clone();
        changed.Finder = false;
        changed.Height = 91;
        Check((await first.CommitAsync(changed)).Succeeded, "另一个窗口关闭访达");
        var attributes = File.GetAttributes(path);
        File.SetAttributes(path, attributes | FileAttributes.ReadOnly);
        try
        {
            Check(await second.KeepAssociatedFinderEnabledAsync() == null && !second.CanSave && second.ShouldReconnect,
                "重新启用访达失败后等待同步");
        }
        finally { File.SetAttributes(path, attributes); }
        Check(!(await second.CommitAsync(edit)).Succeeded && (await second.GetAsync())?.Saved.Height == 91,
            "恢复写入失败后不能用原窗口的旧高度覆盖新值");
        File.Move(path, path + ".moving");
        Check(!(await second.CommitAsync(edit)).Succeeded && await second.GetAsync() == null && !second.CanSave && !File.Exists(path),
            "已读过的配置被临时移走时禁止重新创建");
        File.Move(path + ".moving", path);
        Check((await second.GetAsync())?.Saved.Height == 91 && second.CanSave, "原配置归位后重新载入");
        byte[] complete = File.ReadAllBytes(path);
        File.WriteAllText(path, "{");
        var incomplete = await second.CommitAsync(edit);
        Check(incomplete.Status == CommitStatus.Error && !second.CanSave && second.ShouldReconnect &&
              await second.GetAsync() == null && !(await second.CommitAsync(edit)).Succeeded && File.ReadAllText(path) == "{",
            "外部正在写入的 JSON 不能用默认设置合并或覆盖");
        File.WriteAllBytes(path, complete);
        Check((await second.GetAsync())?.Saved.Height == 91 && second.CanSave, "外部写入完整后恢复编辑");
        File.WriteAllBytes(path, []);
        Check(!(await second.CommitAsync(edit)).Succeeded && !second.CanSave && second.ShouldReconnect && new FileInfo(path).Length == 0,
            "提交时遇到空文件，停用保存并安排重新载入");
        Check(await second.GetAsync() == null && !second.CanSave, "正在编辑的空文件不能视为首次启动");
        File.WriteAllBytes(path, [0xEF, 0xBB, 0xBF]);
        Check(await second.GetAsync() == null && !second.CanSave, "不能用默认配置覆盖只有 UTF-8 前导码的文件");
        File.WriteAllBytes(path, [0xEF, 0xBB, 0xBF, 0xEF, 0xBB, 0xBF, 123, 125]);
        Check(await second.GetAsync() == null && !second.CanSave, "拒绝包含重复前导码的配置");
        File.WriteAllText(path, """{"version":2,"height":70}""", new System.Text.UTF8Encoding(true));
        Check((await second.GetAsync())?.Saved is { HideTaskbar: false, Height: 70 } && second.CanSave && !second.ShouldReconnect,
            "旧配置保留系统任务栏且允许 UTF-8 前导码，恢复读取后重新允许保存");
        File.WriteAllBytes(path, [123, 34, 255, 34, 58, 49, 125]);
        Check(await second.GetAsync() == null && !second.CanSave, "拒绝非法 UTF-8");
        File.WriteAllText(path, "{}", System.Text.Encoding.Unicode);
        Check(await second.GetAsync() == null && !second.CanSave, "拒绝 UTF-16");
        const string Damaged = "{broken-at-start";
        File.WriteAllText(path, Damaged);
        using var repair = new CoreClient("Atrium.Test." + Guid.NewGuid().ToString("N"), path);
        Check(await repair.GetAsync() != null && (await repair.CommitAsync(initial)).Succeeded &&
              Directory.EnumerateFiles(Path.GetDirectoryName(path)!, "settings.corrupt.*.json").Any(file => File.ReadAllText(file) == Damaged) &&
              SettingsPersistence.ReadSettings(path).Height == initial.Height, "首次读取时已损坏的配置仍可备份并恢复");
        using var blocked = new CoreClient("Atrium.Test." + Guid.NewGuid().ToString("N"), Path.Combine(path, "settings.json"));
        Check(await blocked.GetAsync() == null && !blocked.CanSave, "无效配置目录不得作为首次启动");
        SettingsPersistence.WriteAtomicText(path, session.Draft.ToJson().ToJsonString());
        first.Dispose();
        Check(await first.GetAsync() == null, "已关闭的客户端不得读取离线文件");
    }
}
