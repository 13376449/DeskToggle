# DeskToggle

极简、超低内存、防崩溃的 **Windows 11 / 10 双击桌面空白处隐藏/显示图标** 工具。

纯原生 Win32 C++17 编写，无任何第三方运行时依赖，单文件体积仅 **~215 KB**，常驻工作集内存约 **0.4 ~ 1.5 MB**。

---

## 核心特性

### 1. 双线程零阻塞防崩溃架构
- **绝不拖慢系统鼠标**：低级鼠标钩子（`WH_MOUSE_LL`）仅做微秒级 O(1) 无锁环形队列写入与合并唤醒，绝不在钩子中执行跨进程查询或阻塞调用。
- **绝不连带拖垮桌面或主界面窗口**：所有桌面层级探测与跨进程 `SendMessageTimeoutW`（`SMTO_ABORTIFHUNG | SMTO_BLOCK`）全部隔离在独立后台工作线程中。即便 `explorer.exe` 卡顿、重启或崩溃，也绝不影响系统输入或其他软件窗口。
- **全程零进程注入**：不使用 `OpenProcess` / `VirtualAllocEx` / `WriteProcessMemory`，只用只读查询 + Windows 原生 `WM_COMMAND (0x7402)` 命令，与右键菜单“显示桌面图标”状态完全同步，零安全软件误报风险。
- **顶层异常护盾**：启动屏蔽阻塞型崩溃弹窗；发生未捕获异常时第一时间卸载鼠标钩子、清理托盘图标、写入限长（64 KB 上限）诊断日志至 `%LOCALAPPDATA%\DeskToggle\crash.log` 后安全退出。

### 2. 深度兼容 Win11 与动态壁纸
- 完美兼容 **Windows 11（含 24H2+）**、**Windows 10**、**Wallpaper Engine**、**Lively Wallpaper** 等动态壁纸工具。
- 智能识别 `Progman` 与多层 `WorkerW` 动态壁纸层，解决图标隐藏后点穿到壁纸层导致双击切不回来的问题。
- 严格排除任务栏、副屏任务栏、开始菜单/搜索/小组件、托盘溢出窗、右键菜单、重命名输入框及所有普通软件窗口。

### 3. 多重防误触与贴心交互
- **双击图标不误藏**：图标显示时短等 45ms 让资源管理器更新选中态，再双重校验 `LVM_GETSELECTEDCOUNT` 与 `LVM_GETNEXTITEM(LVNI_SELECTED)`，并复核鼠标下方未被新打开的窗口遮挡。
- **全面误触过滤**：自动忽略拖拽框选、长按（>500ms）、重命名图标（`Edit` 激活）、按住 `Ctrl/Shift/Alt/Win` 修饰键、右键/中键/滚轮打断、菜单弹出模式、鼠标微动连点（<35ms）及三击冷却防抖（350ms）。
- **四重切换与恢复保险**：
  1. 双击桌面空白处切换
  2. 全局快捷键 `Ctrl + Alt + D`（可在托盘菜单开关）
  3. 托盘左键双击 / 右键菜单一键切换
  4. 默认开启**退出时自动显示图标**，并提供**重置桌面与钩子（急救恢复）**菜单项
- **三态高清矢量托盘图标**：根据“图标已显示 / 图标已隐藏 / 已暂停检测”动态切换托盘图标与提示。
- **全场景系统事件自愈**：支持 Explorer 重启自动重建托盘（退避重试）、休眠唤醒与锁屏解锁/RDP 切换后自动重载鼠标钩子、多屏异构 DPI 自适应容差、64 位计时防 49.7 天溢出、单实例二次启动气泡提醒、精确路径开机自启动。

---

## 快速使用

1. 前往本仓库右侧 [**Releases**](https://github.com/13376449/DeskToggle/releases) 页面下载最新版 `DeskToggle.exe`。
2. 双击直接运行（无安装过程，无黑框窗口，自动驻留系统托盘）。
3. **双击桌面空白处**即可隐藏或恢复桌面图标；右键系统托盘图标可进行暂停检测、快捷键开关、开机自启动、急救恢复等设置。

---

## 从源码构建

需要 MinGW-w64（GCC / w64devkit）或 LLVM-MinGW（Clang），在项目根目录运行：

```powershell
powershell -ExecutionPolicy Bypass -File .\build.ps1
```

脚本会自动编译资源文件（图标、Per-Monitor V2 DPI 清单、版本信息）并静态链接生成独立的 `DeskToggle.exe`。

---

## 项目结构

```text
├── DeskToggle.cpp        # 主程序源码（双线程防崩溃架构 + 全场景容错）
├── DeskToggle.rc         # Win32 资源脚本（三态图标、清单、版本信息）
├── DeskToggle.manifest   # Per-Monitor V2 DPI 感知与 Win11 兼容清单
├── resource.h            # 资源 ID 定义
├── build.ps1             # 一键静态编译打包脚本
└── assets/               # 多分辨率高清矢量图标（16/24/32/48/256）
    ├── icon_visible.ico
    ├── icon_hidden.ico
    └── icon_paused.ico
```
