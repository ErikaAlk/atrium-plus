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
        using (File.Open(path, FileMode.Open, FileAccess.Read, FileShare.None))
        {
            Check(await second.GetAsync() == null && !second.CanSave, "读取被独占的文件时禁止保存");
        }
        Check(!(await second.CommitAsync(new())).Succeeded && File.ReadAllBytes(path).SequenceEqual(original), "解除占用后必须重新载入");
        var loaded = await second.GetAsync() ?? throw new InvalidOperationException("无法重新载入离线文件");
        Check(loaded.Saved.Height == 71 && second.CanSave, "重新载入原设置");

        var earlier = first.CommitAsync(new BarSettings { Height = 44, Pins = [] });
        var later = first.CommitAsync(new BarSettings { Height = 88, Pins = [] });
        var read = first.GetAsync();
        Check((await earlier).Succeeded && (await later).Succeeded && (await read)?.Saved.Height == 88 &&
              SettingsPersistence.ReadSettings(path).Height == 88, "连续提交后读取最后一次写入");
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
        first.Dispose();
        Check(await first.GetAsync() == null, "已关闭的客户端不得读取离线文件");
    }
}
