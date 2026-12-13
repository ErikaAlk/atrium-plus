# Atrium Plus 优化待办

2026 年 12 月 12 日暂停开发时，`codex/desktop-efficiency` 的最后一次代码提交为 `95ca19b`。从 `edf76cb` 起共有 54 个代码提交，涉及窗口捕获、任务栏、台前调度、开始菜单、访达、设置、小组件、更新和构建。当前安装仍使用原程序。下列项目尚未验收，相关草稿保留在各自的工作目录中。

## 需要优先核对的数据保护问题

### 访达压缩和解压

在 `ap-finder` 的 `codex/protect-finder` 分支继续处理 `native/finder/src/finder/archive.h` 和 `native/finder/tests/file_operations.cpp`。该目录的起点为 `ec6c87e`。

取消压缩时曾复现清理操作删除后来加入的文件。用例 33 覆盖此情况。需要核对每个临时文件的来源、文件编号和内容变化，确保同名替换、只读文件、压缩完成后取消都不会删除外部内容。跨卷复制用例 19 还需要独立复测，检查成功生成的压缩包和取消后的源目录。

### 设置保存与重连

主目录的 `native/core/settings_io.cpp`、`native/core/settings_server.cpp` 和 `native/tests/settings_server.cpp` 与 `ap-settings` 的 `codex/preview-sync` 草稿需配套验证。后者涉及 `BarSettings.cs`、`CoreClient.cs`、`SettingsFileSnapshot.cs` 和 `OfflineSettingsChecks.cs`。

- 在隔离目录验证原文件保持打开时能否正常替换。Windows 上已观察到读取句柄仍打开时，覆盖式移动返回拒绝访问。主目录中的写入草稿尚未验证，请勿直接用于个人配置。
- 区分首次创建和原文件暂时移走。检查核心返回的 `fileExisted`、旧版核心缺少该字段、外部编辑器占用、文件内容损坏，以及首次保存前同名文件已经出现的情况。
- 核对预览与已保存值不同时的重连、取消语言切换和离线排队保存。保存冲突后应保留外部修改和当前草稿。

### 访达菜单和撤销

在 `ap-tasks` 的 `codex/verified-targets` 分支检查 `native/finder/src/finder/` 下的重命名、回收站记录和搜索选择，以及 `native/finder/src/menu/context_menu.*`。菜单保持打开期间替换所选文件，再执行操作，确认同名新文件不受影响。覆盖单项与批量改名撤销、异步删除后的搜索结果和目录通知。仍需补齐并接入 `finder_recycle` 定向检查。

### 更新失败后重试

在 `ap-delivery` 的 `codex/retry-package` 分支核对 `tools/Update.ps1` 和 `tools/tests/update-cache.tests.ps1`。检查结果文件被占用、备份残留、暂存目录内容变化，以及重试期间另一个下载已经就绪的情况。保留可重试的安装包和外部文件。

安装已成功但清理未完成时，设置中心仍需单独显示清理提示。核对 `ReleaseValidation.cs`、`ReleaseInstaller.cs` 和 `MainWindow.Updates.cs` 对 `result.json` 的读取时机与 `error`、`warning` 字段的处理，并用 Windows PowerShell 5.1 和 PowerShell 7 分别验证更新脚本。

## 图形与桌面集成

| 项目 | 待验证内容 |
| --- | --- |
| 桌面捕获 | `desktop_backdrop.h` 和 `desktop_backdrop_probe.cpp` 草稿要求取得真实桌面画面。旧检查可能读到壁纸。重新执行 16 轮启动、取消和切换，检查每轮遗留一个句柄时能否报告失败。 |
| 窗口缩略图 | `window_snapshot.cpp` 和 `window_picture.cpp` 草稿保留圆角已有的透明度。逐像素核对缩小后的颜色与透明度，复测实际台前调度动画和缩放耗时。 |
| 开始菜单 | `app_registration.cpp`、对应头文件和 `start_shortcut.cpp` 草稿需要配合 `native/tests/CMakeLists.txt` 验证。检查旧快捷方式迁移、参数保留、同名其他程序、损坏和占用情形。确认 `tools/lint-baseline.json` 中相应限制可以移除。 |
| 访达窗口 | 尚未测量最小化时 16 毫秒定时器的实际开销。核对 `main.cpp` 和 `material.cpp` 中的捕获暂停、恢复、后台唤醒与窗口关闭后的资源释放。 |

## 构建与验收边界

独立构建目录 `ap-build` 保存了干净的 `95ca19b`。其余三个以该提交为起点的草稿目录为 `ap-settings`、`ap-tasks` 和 `ap-delivery`。主目录另有原先的玻璃效果、设置、文档和发布文件改动，合并时须单独核对。

此前已在多次定向检查中验证窗口捕获资源释放、桌面变化区域判断、设置冲突和部分访达操作。最近一次本机 ZIP 校验对应 `b34b8bf` 及本地外观改动。Visual Studio 自动更新期间编译工具暂时不可用，恢复时需重新确认编译器路径。最终整合构建、完整静态分析、打包校验、实际安装与桌面验收仍待完成。
