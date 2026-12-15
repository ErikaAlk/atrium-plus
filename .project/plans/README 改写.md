# README 改写

## 目标与验收

- 用户要求：去掉「近期优化」一节，突出更细腻的玻璃质感与更流畅的桌面动效，润色表达，保留当前最新的首图与五张「流线」配图。
- 实际交付物：`D:\Workspace\code\atrium-desktop\README.md`。
- 验收标准：
  - 删除「近期优化」章节及顶部导航对应锚点。
  - 在首屏导语、材质与任务栏章节自然呈现更细腻的玻璃质感与更流畅连贯的桌面动效，不再堆砌底层滤波算法或更新流水账。
  - 完整保留首图 `docs/images/readme/hero-plus.jpg` 与五张 `docs/images/readme/flow-*.png` 配图及底部说明。
  - 保留 Atrium Plus 访达、开始菜单与启动台、状态圆环与控制中心、小组件、台前调度、开始使用、Windows 拦截说明、当前状态与限制、源码构建与双许可证信息。
  - 通过 `git diff --check README.md`、图片与本地链接存在性核查，以及禁用符号/句式检查。

## 位置与授权

- 工作目录：`D:\Workspace\code\atrium-desktop`
- Git 分支与基线：`personal`，`HEAD` 为 `456ccab`（v3.1.0），工作区干净。
- 修改范围：仅修改 `README.md` 与本计划文件，不改动 `README_EN.md` 及其他文件。

## 执行步骤

1. 已完成：重新读取 `README.md`、本计划文件及 Git 状态，确认首图已更新为 `hero-plus.jpg`，功能配图已更新为五张 `flow-*.png`。
2. 已完成：重写 `README.md`，删去「近期优化」一节，突出玻璃质感与桌面动效。
3. 已完成：运行 `git diff --check README.md`、图片与本地链接检查及文案规范检查。

## 当前事实与决定

- 首图路径为 `docs/images/readme/hero-plus.jpg`，五张功能配图分别为 `flow-material.png`、`flow-finder.png`、`flow-start.png`、`flow-control.png`、`flow-stage.png`。
- 将 `flow-material.png` 放进「液态玻璃材质」小节，与其余四张功能配图一一对应，结构更紧致。
- 界面名称沿用 `locales/zh-Hans.json` 的现行译文（「外观设置…」「退出 Atrium Plus」「访达」等）。

## 验证与结果

- 在 `D:\Workspace\code\atrium-desktop` 运行 `git diff --check README.md`：通过，无空白或行尾问题。
- 图片与路径核查：`docs/images/readme/hero-plus.jpg` 及五张 `docs/images/readme/flow-*.png` 均已核实存在。
- 文案规范检查：`Select-String -Path README.md -Pattern '[—–栈]|不是.*而是|而不是|近期优化'` 无命中。
- 工作区检查：`git status --short` 仅包含 `README.md` 与 `.project/plans/README 改写.md`。

## 恢复位置

- 本次修改与校验均已完成，无待办步骤。
