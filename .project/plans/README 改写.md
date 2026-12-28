# README 改写

## 目标与验收

- 用户要求：根据近期的优化重写根目录中文 `README.md`，去掉当前版本的浓重 AI 写作味道。
- 实际交付物：`D:\Workspace\code\atrium-desktop\README.md`。
- 验收标准：
  - 准确覆盖近期优化：玻璃材质采样与色散/高光/弹窗背景修正、独立 GPL-3.0 访达集成、神奇效果最小化与桌面过渡动画改进、桌面时钟与台前调度独立位置、设置中心 4 DIP 圆角滚动条。
  - 保留项目必要的使用说明、旧版迁移提示、Windows 拦截处理、当前状态限制、源码构建命令与许可证信息。
  - 沿用本机截取的五张 `docs/images/readme/current-*.png` 配图与 `assets/atrium-256.png` 图标。
  - 无 AI 套话、无测试报告口吻、无破折号滥用、无加粗冒号清单堆砌，所有本地链接和图片目标存在，`git diff --check` 通过。

## 位置与授权

- 工作目录：`D:\Workspace\code\atrium-desktop`
- Git 分支与基线：`personal`，`HEAD` 为 `7e78f13`。
- 已有未提交改动：玻璃材质、访达集成、神奇效果最小化、过渡动画、数字时钟、台前调度与滚动条等改动归属先前任务，本次仅修改 `README.md` 与本计划文件，不动其余代码与 `README_EN.md`。

## 执行步骤

1. 已完成：读取工作流规则、`humanizer` 写作去味指引、旧版 `HEAD:README.md`、当前 `README.md`、`.project/plans/` 各项近期优化记录及 `locales/zh-Hans.json` 界面文案。
2. 已完成：重写 `README.md`，完成内容、风格、细节三遍审校。
3. 已完成：运行本地文件链接检查、`git diff --check README.md` 与禁用符号/句式排查。

## 当前事实与决定

- 近期优化已由 `.project/plans/`、`git diff` 与 `HEAD` 提交核实：
  - 玻璃材质：重叠滤波（`backdrop_reduce.hlsl`）、三次 B 样条采样（`glass.hlsl`）、模糊态色散、随背景明暗自适应高光、弹窗开合背景锁定屏幕坐标（`1beb01c`）。
  - 独立访达：基于 WacOS `0afb96a`（GPL-3.0），含统一工具栏、彩色侧栏、分组折叠记忆、共享材质参数与壁纸预览、设为文件夹/磁盘默认程序（配合 `Win + E`）与还原默认。
  - 过渡与动画：神奇效果改用系统合成器抓取并限制动画区域、消除圆角黑框与闪现、修复后台窗口与访达黄色按钮双向动画；任务栏悬停放大/共用底板/跨应用预览框连续移动，开始菜单长名称提示与通知关闭按钮平滑淡出。
  - 小组件与设置：桌面时钟右键原地切换指针/数字样式、按系统时区显示城市、中号数字时钟拖动调整城市顺序；台前调度不再改动桌面小组件位置；设置中心统一 4 DIP 圆角滚动条。
- 界面文案已对照 `locales/zh-Hans.json`：托盘退出项为「退出 Atrium Plus」，设置页入口为「外观设置…」，访达页按钮为「启用访达」「打开访达」「设为默认文件浏览器」「还原原默认程序」。
- 沿用此前用户指定的五张 `docs/images/readme/current-*.png` 配图及 `assets/atrium-256.png`。

## 验证与结果

- 在 `D:\Workspace\code\atrium-desktop` 运行 `git diff --check README.md`：通过，无空白和行尾异常。
- 本地文件与图片核查：`assets/atrium-256.png`、`README_EN.md`、`LICENSE`、`docs/UPGRADE-MIGRATION.md`、`docs/DESIGN.md`、`CONTRIBUTING.md`、`native/finder/README.md` 与五张 `docs/images/readme/current-*.png` 均存在。
- 文案规范检查：`Select-String -Path README.md -Pattern '[—–栈]|不是.*而是|而不是'` 无命中。
- 工作区检查：`git status --short README.md` 显示仅修改了 `README.md`，其余未提交功能代码与 `README_EN.md` 均保持原样。

## 恢复位置

- 首图标题采用 Atrium Plus，按实际字宽居中排版；重新导出并检查两份 README 引用。

- 首图与配图已完成。中英文 README 共用 1920 × 860 首图，使用原项目图标、MiSans、玻璃文字绘制代码与内置 flow.jpg。中文版五张配图取自已确认选中「流线」的设置中心独立窗口。已核对截图内容，解析两份 Markdown 并验证所有功能图片可以解码，git diff --check 通过。
