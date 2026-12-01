# TouchCursor

一个面向 **Minecraft Bedrock 1.26.51.01**（**LeviLamina 26.51.7** Client）的独立客户端模组，参考 [LiteLDev/levilamina-mod-template](https://github.com/LiteLDev/levilamina-mod-template) 构建。

在游戏世界内按下快捷键（默认 **F8**）即可在**原生键鼠模式**与**鼠标模拟触屏模式**之间无缝切换：

- **鼠标模式（默认）**：完全保留原生鼠标转向与键鼠交互。
- **鼠标模拟触屏模式**：
  - 切换到 Minecraft Bedrock 原生触屏 HUD（虚拟摇杆 / D-pad / 触控按钮 / 快捷栏）。
  - 释放鼠标捕获（`grabMouse` / `ClipCursor`）并以有界计数保持系统光标可见。
  - 左键点击/拖动经无锁 SPSC 环送入原生 `Multitouch` 管线，支持拖动虚拟摇杆移动、右半屏拖动转视角与点击快捷栏/触屏控件；物理触摸屏保持透传。
  - 打开暂停菜单、背包、箱子、聊天栏等非 HUD 界面时自动挂起并恢复原生键鼠交互，回到世界后自动恢复。
  - 失焦、退档、禁用或 `/ll reload TouchCursor` 热重载时自动补发触点抬起（UP）并恢复光标与所有 Hook。

## 使用前置

- 游戏设置中需关闭“仅触屏快捷栏”（`ctrl_hotbarOnlyTouch=0`），否则无法开启完整触屏控件。

## 配置

首次加载后会在 `mods/TouchCursor/config/config.json` 生成默认配置：

```json
{
    "hotkey": 119,
    "min_tap_hold_ms": 80,
    "cursor_refresh_ms": 250
}
```

- `hotkey`：Win32 虚拟键码（默认 `119` = `0x77` = `VK_F8`）。
- `min_tap_hold_ms`：最短点按保持时间（毫秒），防止极快鼠标单击漏触控控件。
- `cursor_refresh_ms`：窗口线程自由光标刷新节流间隔（毫秒）。

## 构建

需要 LLVM 22（`clang-cl`）与 xmake 3.1.2+：

```powershell
$env:LEVIPILOT_LLVM_ROOT = 'D:\Tools\LLVM22'
xmake f -y -p windows -a x64 -m release --target_type=client --cc="D:\Tools\LLVM22\bin\clang-cl.exe" --cxx="D:\Tools\LLVM22\bin\clang-cl.exe"
xmake -j4 -y
```

构建产物位于 `bin/TouchCursor/`（`TouchCursor.dll`、`TouchCursor.pdb`、`manifest.json`），将整个 `TouchCursor` 目录复制到 LeviLamina 客户端实例的 `mods/` 目录即可。

## 离线模型测试

```powershell
& "D:\Tools\LLVM22\bin\clang++.exe" -std=c++20 -O2 -fuse-ld=lld -I src tests\touch_mode_model_test.cpp -o build\touch_mode_model_test.exe
.\build\touch_mode_model_test.exe
```
