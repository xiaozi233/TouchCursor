# TouchCursor

一个面向 **Minecraft Bedrock 1.26.51.01**（**LeviLamina 26.51.7** Client）的独立客户端模组，参考 [LiteLDev/levilamina-mod-template](https://github.com/LiteLDev/levilamina-mod-template) 构建。

在游戏世界内按下快捷键（默认 **F8**）即可在**原生键鼠模式**与**鼠标模拟触屏模式**之间无缝切换：

- **可改键**：通过 LeviLamina `KeyRegistry` 注册为游戏原生按键 `key.TouchCursor.toggle`，可在
  **设置 → 键盘与鼠标 → 映射**（Settings → Keyboard & Mouse → Mappings）里改成任意键，改键由游戏自己写进
  `options.txt`，重启后保持；不需要编辑配置文件。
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
    "toggle_key": 119,
    "min_tap_hold_ms": 80,
    "cursor_refresh_ms": 250,
    "touch_circle_scale": 1.0
}
```

- `toggle_key`：**仅作为首次注册时的默认键**（Win32 虚拟键码，默认 `119` = `0x77` = `VK_F8`）。
  注册完成后，请直接在游戏的**设置 → 键盘与鼠标 → 映射**里改键，游戏会把结果写进
  `options.txt` 的 `keyboard_type_*_key.TouchCursor.toggle`；之后再改配置文件不会覆盖游戏内改键。
  旧版配置里的 `"hotkey"` 仍可读取，作用相同。
- `min_tap_hold_ms`：最短点按保持时间（毫秒），防止极快鼠标单击漏触控控件。
- `cursor_refresh_ms`：窗口线程自由光标刷新节流间隔（毫秒）。
- `touch_circle_scale`：触屏准星/指示圆直径缩放（`0.5`–`2.0`）。

## 本地化

按键在游戏设置页里的显示名来自模组自带的资源包。LeviLamina 会把 `mods/<模组>/resource_packs/`
（注意是 `resource_packs`，不是文档里写的 `resources`）作为资源包源强制加入资源栈，
其中每个子目录是一个标准基岩资源包：

```text
mods/TouchCursor/resource_packs/
└── TouchCursorLang/
    ├── manifest.json
    └── texts/
        ├── languages.json
        ├── en_US.lang   # key.TouchCursor.toggle=Toggle Touch Mode
        ├── zh_CN.lang   # key.TouchCursor.toggle=切换触屏模式
        └── zh_TW.lang   # key.TouchCursor.toggle=切換觸屏模式
```

加语言只需复制一份 `<locale>.lang`、写上 `key.TouchCursor.toggle=…`，并把语言代码补进 `languages.json`；
资源包在游戏启动（或切换语言）时加载，改完要重启游戏。源码位于仓库根目录 `resource_packs/`，构建时自动复制到 `bin/TouchCursor/`。

## 构建

需要 LLVM 22（`clang-cl`）与 xmake 3.1.2+：

```powershell
$env:LEVIPILOT_LLVM_ROOT = 'D:\Tools\LLVM22'
# 复用本机已装好的 LeviLamina 预编译包；不设这一项 xmake 会从源码重编 LL
$env:XMAKE_PKG_INSTALLDIR = 'D:\Tools\xmake-packages'
xmake f -y -p windows -a x64 -m release --target_type=client --cc="D:\Tools\LLVM22\bin\clang-cl.exe" --cxx="D:\Tools\LLVM22\bin\clang-cl.exe"
xmake -j4 -y
```

构建产物位于 `bin/TouchCursor/`（`TouchCursor.dll`、`TouchCursor.pdb`、`manifest.json`），将整个 `TouchCursor` 目录复制到 LeviLamina 客户端实例的 `mods/` 目录即可。

## 离线模型测试

```powershell
& "D:\Tools\LLVM22\bin\clang++.exe" -std=c++20 -O2 -fuse-ld=lld -I src tests\touch_mode_model_test.cpp -o build\touch_mode_model_test.exe
.\build\touch_mode_model_test.exe
```
