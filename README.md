<p align="center">
  <img src="assets/atrium-256.png" alt="Atrium Plus" width="112">
</p>

<h1 align="center">Atrium Plus</h1>

<p align="center">
  <b>更细腻的玻璃质感，更流畅的桌面动效。</b><br>
  基于 <a href="https://github.com/wynter-yaxley/atrium-desktop">Atrium</a> 维护的 Windows 桌面增强版，<br>
  用同一块实时折射玻璃连起任务栏、访达、开始菜单、启动台、控制中心、通知、小组件与台前调度，保留熟悉的 Windows 用法。
</p>

<p align="center">
  <a href="https://github.com/ErikaAlk/atrium-plus/releases"><b>下载</b></a>&nbsp;&nbsp;·&nbsp;&nbsp;<a href="CHANGELOG.md"><b>更新记录</b></a>&nbsp;&nbsp;·&nbsp;&nbsp;<a href="#功能"><b>功能</b></a>&nbsp;&nbsp;·&nbsp;&nbsp;<a href="#开始使用"><b>开始使用</b></a>&nbsp;&nbsp;·&nbsp;&nbsp;<a href="README_EN.md"><b>English</b></a>
</p>

<p align="center">
  <a href="https://github.com/ErikaAlk/atrium-plus/releases"><img src="https://img.shields.io/github/v/release/ErikaAlk/atrium-plus?style=flat-square&label=version&labelColor=1d1d1f&color=3a3a3c" alt="version"></a>
  <a href="https://github.com/ErikaAlk/atrium-plus/actions/workflows/build.yml"><img src="https://img.shields.io/github/actions/workflow/status/ErikaAlk/atrium-plus/build.yml?branch=personal&style=flat-square&label=build&labelColor=1d1d1f&color=3a3a3c" alt="build"></a>
  <img src="https://img.shields.io/badge/Windows-11-3a3a3c?style=flat-square&labelColor=1d1d1f" alt="Windows 11">
  <a href="LICENSE"><img src="https://img.shields.io/github/license/ErikaAlk/atrium-plus?style=flat-square&labelColor=1d1d1f&color=3a3a3c" alt="license"></a>
</p>

<p align="center">
  <img src="docs/images/readme/hero-plus.jpg" alt="Atrium Plus，流线壁纸上的玻璃标题和应用图标" width="100%">
</p>

Atrium Plus 重点细调了液态玻璃的折射与模糊观感，也让任务栏、窗口预览和最小化等交互动画更连贯。日常操作与 Windows 原生保持一致：固定应用、切换窗口、右键跳转列表、把文件拖到应用图标上打开，都照常工作。

程序不向系统进程注入代码，不改动系统文件，不安装后台服务，也不需要管理员权限。退出后，Windows 自己的任务栏会立即回来。任务栏、桌面小组件、台前调度和访达都可以单独开关；设置中心的「系统 → 语言」支持简体中文、English 或跟随 Windows，界面文案保存在 `locales/` 目录下的 JSON 文件中。

## 功能

### 菜单栏与 Spotlight

菜单栏可以显示网速、CPU、GPU 和内存使用情况。多显示器环境下，菜单栏、桌面小组件和台前调度可以分屏显示。Spotlight 支持搜索应用和文件，启用增强搜索后由 AtriumIndexer 建立文件索引。

设置中心支持关键词搜索。任务栏、开始菜单、启动台、Spotlight 和小组件可以分别设置材质。

### 液态玻璃材质

![流线壁纸上的玻璃任务栏，右上角放大展示通知图标和玻璃边缘](docs/images/readme/flow-material.png)

默认材质根据 macOS 27 程序坞的实测结果调校，玻璃略带灰色，背景轻微模糊。拖动窗口经过任务栏时，玻璃边缘会映出压缩的倒影，外沿有一道细亮边。玻璃色调跟随 Windows 深浅色模式切换。弹窗打开和收起时，玻璃始终贴合屏幕背后的真实画面。

在设置中心「材质」页可以在通透的液态玻璃和柔和的磨砂效果之间切换，也可以自由调节透明度、模糊和折射强度，玻璃上的文字会跟着背景明暗自动切换深浅。

### Atrium Plus 访达

![流线壁纸上的访达窗口，右侧可调节透明度、模糊和折射强度](docs/images/readme/flow-finder.png)

内置独立运行的 Atrium Plus 访达（基于 WacOS，按 GPL-3.0 分发），采用统一工具栏、彩色侧栏和与任务栏一致的实时玻璃材质。支持标签页、搜索和四种文件视图，侧栏会记住每个分组的折叠状态。

「访达」页与「材质」页共用同一组参数。选中「我的壁纸」后拖动滑块，就能实时查看工具栏边缘的折射效果，以及文件名在当前壁纸上是否清晰。开启访达后可以设为文件夹和磁盘的默认文件浏览器，设为默认后按 `Win + E` 也会直接打开访达；点击还原，或关闭开关并保存，文件夹和磁盘会恢复原来的默认程序。

### 任务栏与动效

任务栏悬浮在屏幕底部。指针划过时，图标像波浪一样依次放大；即使关闭放大，悬停底板也会跟着指针连续滑动。停在运行中的应用上会弹出每个窗口的实时预览，在不同应用之间移动指针时，同一个玻璃框直接平移变形，新旧窗口缩略图交叉淡变。

打开「神奇效果」后，最小化的窗口会弯曲着缩进对应的任务栏图标，点击图标恢复时再沿原路展开。动画只覆盖窗口到图标的区域，收起时屏幕上的其他窗口保持稳定，后台窗口和访达标题栏的黄色按钮都能稳定触发双向动画。

右键图标保留 Windows 原生跳转列表，也可以在设置里切换回简洁菜单。常用文件和文件夹可以固定在托盘左侧的快速入口里，单击后沿弧线或单列展开。支持多显示器：在另一块屏幕底边停留即可唤出任务栏，也可以固定到主屏幕、指定屏幕或全部屏幕。

### 开始菜单与启动台

![开始菜单在悬浮任务栏上方展开，透过玻璃面板可以看到流线壁纸](docs/images/readme/flow-start.png)

点击任务栏左侧徽标（或开启后按 `Win` 键）打开开始菜单。打开后直接打字就能搜索应用和文件夹，支持拼音首字母（例如输入 `wx` 找到微信）。指针停在较长的应用名称上会浮出带玻璃底板的全名提示，移开后平滑淡出。图标可以拖动换位或叠成文件夹，拖动右上角握把可以在四种面板尺寸之间切换。

旁边的启动台按页列出全部应用，滚轮、触控板或方向键都可以翻页，页面带着弹性滑动。

### 状态圆环、控制中心与桌面小组件

任务栏右侧用一枚状态圆环整合电量和 Wi-Fi（也可以在设置里换回并排图标）。指针放在圆环上滚动可以直接调节音量，调节音量或亮度时圆环会临时切换为刻度，1.5 秒后恢复显示。点击圆环展开控制中心，可以开关 Wi-Fi、蓝牙、投屏和台前调度，切换音频输出设备，或单独调节每个应用的音量。

![状态圆环上方展开控制中心，显示电量、亮度与音量调节](docs/images/readme/flow-control.png)

播放音乐或视频时，圆环旁边会出现跟随声音跳动的律动线，点击可以查看封面、切歌、拖动进度，滚动可以调节播放器音量，已适配网易云音乐、QQ 音乐、Spotify 和 Apple Music。点击时钟打开带农历和节日的日历，点击铃铛展开通知列表，通知位置可以跟随任务栏或固定在主屏幕四角，关闭按钮悬停与移开平滑淡入淡出。

桌面小组件包含时钟、数字时钟、日历、天气、电池、蓝牙设备、网络、系统监视、备忘录、提醒事项和照片共十一类，提供三种尺寸与「跟随任务栏」「暮色」「原色」三种材质。桌面时钟右键可以原地切换指针与数字样式，默认按系统时区显示所在城市，中号数字时钟支持拖动调整城市顺序。拖动小组件会自动吸附网格，悬停时拖动底角握把即可调整大小；平时位于窗口下方，按 `Win + D` 时浮到最上。

### 台前调度

![台前调度预览中的备忘录窗口和后方叠放的其他窗口](docs/images/readme/flow-stage.png)

开启台前调度后，当前应用留在屏幕中间，其他窗口斜立在屏幕一侧，同一应用的多个窗口也各占一张卡片。点击卡片即可切换，按住 `Shift` 点击或直接把窗口拖到卡片上就能组成一组。窗口超出高度时滚动侧栏即可循环浏览，卡片右上角提供关闭按钮。开启「窗口最小化到台前调度」后，最小化的窗口会直接飞入侧边卡片。

可以在设置中排除截图工具等不需要收起的应用；开关台前调度或改变停靠侧边时，桌面小组件会留在原来摆好的位置。关闭台前调度或退出程序时，所有窗口都会恢复原位。

## 开始使用

1. 前往 [Releases](https://github.com/ErikaAlk/atrium-plus/releases) 下载 `Atrium-<版本>-win-x64.zip`，解压到任意目录。
2. 运行 `Atrium.exe`。首次启动会自动导入 Windows 任务栏上固定的应用。
3. 双击托盘中的 Atrium 图标，或右键选择「外观设置…」，打开设置中心调整材质、模块开关和各项细节。
4. 右键托盘图标选择「退出 Atrium Plus」即可完全退出，个人设置保存在 `%LOCALAPPDATA%\Atrium`。

系统要求：Windows 10 19041 及以上，推荐 Windows 11。

> 从 `v2.7.0` 及更早版本升级，且曾在安装目录存放过自定义文件的用户，请先将新版解压到全新的空目录，不要用旧版应用内更新直接覆盖。详见 [docs/UPGRADE-MIGRATION.md](docs/UPGRADE-MIGRATION.md)。

### 被 Windows 拦截时

发布包没有代码签名，新版本在首次运行时可能被系统拦下：

- SmartScreen 提示「Windows 已保护你的电脑」时，确认文件来自本项目发布页后，点击「更多信息」再选择「仍要运行」。
- 提示「应用程序控制策略已阻止此文件」（或更新时提示「更新未安装」）时，通常是智能应用控制或单位策略拦截。更新失败会自动恢复旧版本，不会丢失设置。可以在 PowerShell 中运行 `(Get-MpComputerStatus).SmartAppControlState` 排查：结果为 `On` 时可在「Windows 安全中心 → 应用和浏览器控制 → 智能应用控制」关闭（注意：部分 Windows 版本关闭后需要重装系统才能重新开启）；结果为 `Off` 但仍被拦截，通常是单位策略限制，请联系管理员放行程序目录。

## 当前状态与限制

| 分类 | 说明 |
| :--- | :--- |
| 日常可用 | 任务栏、开始菜单、启动台、常用文件夹入口、正在播放、控制中心、日历、托盘、通知、桌面小组件、台前调度、独立访达、设置中心 |
| 实验功能 | 将 Windows 通知显示为 Atrium 卡片；微信和飞书消息适配 |
| 待完整验证 | 多显示器、HDR、高刷新率、睡眠唤醒、稳定版 Windows 11 |
| 已知限制 | 使用 DXGI 桌面复制的录屏或远程控制软件（UU 远程、ToDesk、向日葵等）默认看不到 Atrium，可在「系统」中开启「远程控制兼容」（玻璃改为使用壁纸背景）；双显卡笔记本首次运行后需要重启一次程序 |

## 从源码构建

需要 .NET 10 SDK、CMake 3.25 及以上版本，以及安装了 C++ 桌面开发工作负载和 Windows SDK 的 Visual Studio 或 Build Tools。在仓库根目录运行：

```powershell
./tools/build.ps1
```

默认将桌面核心、设置中心和独立访达输出到便携目录 `dist/Atrium`，附加 `-Zip` 可以同时打包成压缩包，附加 `-Ninja` 可以改用 Ninja 构建原生程序。桌面核心使用 C++20、Win32、Direct3D 11 和 DirectComposition，设置中心使用 WinUI 3。设计规范见 [docs/DESIGN.md](docs/DESIGN.md)，贡献说明见 [CONTRIBUTING.md](CONTRIBUTING.md)。

## 许可证

Atrium 主项目采用 [MIT](LICENSE) 许可证。独立访达基于 WacOS，按 GPL-3.0 分发，来源与构建说明见 [native/finder/README.md](native/finder/README.md)。视觉灵感来自 Apple 的 Liquid Glass，本项目与 Apple、Microsoft 无关。

<sub>功能配图截自 Atrium Plus 设置中心的实时预览，使用内置「流线」背景。</sub>
