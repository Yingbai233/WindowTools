# WindowTools

[![Latest release](https://img.shields.io/github/v/release/Yingbai233/WindowTools?color=2563eb&label=release)](https://github.com/Yingbai233/WindowTools/releases/latest)
![Platform](https://img.shields.io/badge/platform-Windows%2010%20%7C%2011-0078D4)
![Language](https://img.shields.io/badge/language-C%2B%2B17-00599C)
[![License](https://img.shields.io/github/license/Yingbai233/WindowTools)](LICENSE)

WindowTools 是一款面向 Windows 10/11 的轻量级窗口圆角工具。它为**最大化窗口**绘制平滑的圆角，并允许用户为每一台显示器分别设置启用状态和圆角半径。

项目采用纯 C++ 与 Win32 API 开发，不注入其他进程，不修改应用程序文件，发布形式为单文件便携版可执行程序。

![WindowTools 设置界面](docs/preview.png)

## 功能特性

- **最大化窗口圆角**：在不修改目标窗口本身的前提下，为最大化窗口提供抗锯齿的圆角边缘。
- **多显示器独立设置**：按显示器分别启用或关闭圆角，并独立调整圆角半径。
- **实时生效**：更改启用状态或拖动半径滑块后，效果会立即应用。
- **每显示器 DPI 感知**：半径以 96 DPI 为基准，按照所在显示器的 DPI 自动缩放。
- **便携运行**：单个 `WindowTools.exe` 即可运行，无需安装，无需第三方运行时。
- **托盘驻留**：关闭主窗口后程序继续在后台工作，可通过托盘菜单重新打开设置或退出。
- **登录时自动启动**：可选通过 Windows 任务计划程序创建当前用户的登录启动任务。
- **原生实现**：C++17 / Win32 API，静态链接 C 运行库，仅依赖 Windows 系统组件。

## 下载与运行

前往 [Releases](https://github.com/Yingbai233/WindowTools/releases/latest) 下载：

| 文件 | 说明 |
| --- | --- |
| `WindowTools.exe` | 单文件便携版，直接运行 |
| `WindowTools-portable.zip` | 包含可执行程序、使用说明和许可证的便携包 |

系统要求：64 位 Windows 10 / Windows 11。

> [!NOTE]
> 当前发布版本未进行商业代码签名，Windows SmartScreen 可能会在首次运行时显示提示。请确认文件来源后选择“仍要运行”。

## 使用方法

1. 运行 `WindowTools.exe`，打开设置窗口。
2. 在 **显示器** 下拉框中选择要配置的显示器。
3. 勾选 **启用圆角效果**，然后通过滑块设置 **圆角半径**（0–48，0 表示关闭）。
4. 最大化任意带有标准标题栏的窗口，即可看到该显示器对应的圆角效果。
5. 关闭设置窗口后，WindowTools 会继续在后台运行。要彻底退出，请使用主窗口中的 **退出 WindowTools** 按钮，或托盘右键菜单中的 **退出**。

如果使用第三方任务栏或 Dock 并隐藏了系统托盘，关闭主窗口后可以从任务栏 / Dock 中重新打开 WindowTools。

## 开机自启动

在设置窗口中勾选 **登录 Windows 后自动启动（驻留托盘）**。

- WindowTools 会在任务计划程序的根目录下创建名为 `WindowTools` 的当前用户登录任务。
- 任务以普通用户权限启动 `WindowTools.exe --autostart`，启动后不显示设置窗口。
- 创建或删除任务时，系统可能显示管理员授权（UAC）提示。
- 如果移动了可执行文件的位置，请先取消勾选，再重新勾选，以更新任务中的程序路径。

## 配置文件

所有设置保存在与 `WindowTools.exe` 同一目录下的 `WindowTools.ini` 中。程序会根据显示器设备名分别保存各项设置：

```ini
[settings]
enabled=1
radius=12

[monitor.\\.\DISPLAY1]
enabled=1
radius=12

[monitor.\\.\DISPLAY2]
enabled=1
radius=16
```

- `enabled`：`1` 为启用，`0` 为禁用。
- `radius`：圆角半径，单位为逻辑像素（96 DPI），有效范围 0–48。
- `[settings]`：全局默认值。
- `[monitor.<设备名>]`：对应显示器的独立设置，优先于全局值。

删除配置文件后重新启动，程序会恢复默认设置。

## 构建

### 环境要求

- Windows 10 / Windows 11 x64
- Visual Studio Build Tools（或 Community / Professional / Enterprise），安装 **使用 C++ 的桌面开发** 工作负载
- Windows 10/11 SDK

### 构建步骤

在项目根目录执行：

```cmd
build.cmd
```

脚本会自动查找 `VsDevCmd.bat`，使用 MSVC 编译资源与源码，并在 `bin\WindowTools.exe` 生成可执行文件。默认以 `/O2 /MT /std:c++17` 构建 64 位 Release 版本。

## 技术概览

- 使用 Per-Monitor V2 DPI 感知。
- 为每个符合条件的最大化窗口维护置顶、鼠标穿透的分层叠层窗口；叠层仅在对应角落可见时显示。
- 叠层像素包含抗锯齿圆角的覆盖度以及圆角外侧的真实桌面背景，并通过 `UpdateLayeredWindow` 提交。
- 设置更改后复用已缓存的背景样本，仅重新生成圆角区域的像素。
- 开机启动任务由任务计划程序 XML 描述，通过系统的 `schtasks.exe` 注册或删除，并以 `--autostart` 参数开始后台运行。
- 仅处理带有标准标题栏、未 cloaked 的顶层最大化窗口；不修改、不注入其他进程。

## 项目结构

```text
WindowTools/
├─ src/
│  ├─ WindowTools.cpp      # 窗口圆角、显示器设置、托盘与自启动
│  ├─ WindowTools.rc       # 图标、版本资源与清单
│  ├─ resource.h           # 资源与控件 ID
│  └─ app.manifest         # Per-Monitor V2 DPI 与 Windows 兼容性声明
├─ assets/
│  ├─ WindowTools.ico
│  └─ WindowTools.png
├─ docs/preview.png        # 界面预览
├─ build.cmd               # 一键构建脚本
├─ LICENSE                 # MIT License
└─ README.md
```

## 已知限制

- 专为最大化窗口设计；普通还原状态下的窗口不受影响。
- 仅处理具有标准标题栏的顶层窗口；全屏游戏、无边框窗口及部分采用自绘标题栏的窗口可能不会显示圆角。
- 以管理员身份运行的窗口需要以同等权限运行 WindowTools 才能被管理。
- WindowTools 通过叠层实现视觉效果，不保证与所有第三方桌面美化或多任务视图软件兼容。
- 当前可执行文件未签名。

## 版本

版本 `1.0.0` 是 WindowTools 的首个公开稳定版本。完整发布说明请查看 [CHANGELOG.md](CHANGELOG.md)。

## 许可证

本项目基于 [MIT License](LICENSE) 开源。
