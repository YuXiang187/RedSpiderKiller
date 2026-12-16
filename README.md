# RedSpiderKiller

机房小工具，不结束进程，不修改或替换文件，实现解除学生端的键盘锁定与窗口置顶，随意隐藏或显示全屏广播（在被全屏控制前开启，且中途不能关闭）。

工具栏支持打开 Google Chrome。

## 快捷键

| 快捷键 | 功能 |
| --- | --- |
| `Ctrl+Alt+Home` | 隐藏 / 显示全屏广播，等同于工具栏的隐藏/显示按钮 |

## 编译（Release / x86）

只发布 32 位版本（32 位 exe 在 64 位系统上照常运行，机房老机器也能用）。用 MSVC 命令行手工编译，产物不带调试符号、不依赖任何外部运行库。

### 准备

- Visual Studio 的「MSVC 生成工具」（2019 / 2022 / 2026 都可以）+ 任一较新的 Windows 10/11 SDK。只需要 `cl.exe`、`rc.exe`、`link.exe`，工程不依赖 ATL/MFC。
- 打开开始菜单里的 **x86 Native Tools Command Prompt for VS**；或者在普通 cmd 里先执行一次：

  ```bat
  call "<VS安装目录>\VC\Auxiliary\Build\vcvars32.bat"
  ```

  注意是 `vcvars32`，不是 `vcvars64`，否则会生成 64 位程序。

### 编译

在 `RedSpiderKiller\`（放 `.cpp` 的那层目录）执行：

```bat
mkdir build

rc /nologo /fo build\RedSpiderKiller.res RedSpiderKiller.rc

cl /nologo /c /O2 /MT /W3 /DNDEBUG /D_WINDOWS /DUNICODE /D_UNICODE /source-charset:utf-8 ^
   /Fo:build\ JiyuKey.cpp KbdBridge.cpp Killer.cpp Launcher.cpp RedSpiderKiller.cpp stdafx.cpp

link /nologo /OUT:build\RedSpiderKiller.exe /SUBSYSTEM:WINDOWS /MACHINE:X86 ^
   /MANIFEST:NO /OPT:REF /OPT:ICF /INCREMENTAL:NO ^
   build\*.obj build\RedSpiderKiller.res ^
   kernel32.lib user32.lib gdi32.lib advapi32.lib shell32.lib ole32.lib oleaut32.lib uuid.lib comdlg32.lib
```

产物是 `build\RedSpiderKiller.exe` ，依赖只有系统 DLL（KERNEL32 / USER32 / GDI32 / ADVAPI32 / SHELL32 / COMDLG32）。exe 里带一份要求管理员权限的清单，双击时系统会弹 UAC。

### 参数说明

| 参数 | 为什么这么写 |
| --- | --- |
| `/O2` | 速度优先优化（Release） |
| `/MT` | CRT 静态链接，目标机不用装 VC++ 运行库。想要更小的产物可换 `/MD`（约 150 KB），但目标机必须有 VC++ 2015-2026 运行库 |
| `/DNDEBUG` | Release 宏，去掉 `assert` |
| `/D_WINDOWS` `/DUNICODE` `/D_UNICODE` | 与工程原设置一致：GUI 子系统、全宽字符 |
| `/source-charset:utf-8` | **必须加**。`KbdBridge.cpp` / `JiyuKey.cpp` 都是不带 BOM 的 UTF-8，缺这个参数编译器会按 GBK 解析，报“字符串常量中有换行符”之类的假错误 |
| `/W3` | 与工程原设置一致的警告级别 |
| 不加 `/Zi`、链接不加 `/DEBUG` | 不生成 PDB，exe 里没有调试符号 |
| `/OPT:REF` `/OPT:ICF` | 丢掉没被引用的函数、合并等价函数，体积能砍掉近一半 |
| `/INCREMENTAL:NO` | 关闭增量链接（没开 `/DEBUG` 时本来也不支持） |
| `/MANIFEST:NO` | **必须加**。清单（`RedSpiderKiller.manifest`，要求管理员权限）已经由 `.rc` 以资源 24 嵌进了 `RedSpiderKiller.res`，再让链接器自己生成一份会撞车 |
| `/MACHINE:X86` | 明确产出 32 位，配合上面的 x86 工具链 |

### 注意

- **不要直接打开 `.sln` 按 F7。** 工程是 VS2017 的 `v141` + SDK `10.0.17134.0`，新版 VS 会报工具集/SDK 缺失。若要用 MSBuild，需要覆盖这两个属性：

  ```bat
  msbuild RedSpiderKiller.sln /p:Configuration=Release /p:Platform=Win32 ^
     /p:PlatformToolset=v145 /p:WindowsTargetPlatformVersion=10.0.26100.0
  ```

  `v145` 换成自己装的版本（VS2022 是 `v143`，VS2019 是 `v142`）；SDK 版本可以看 `C:\Program Files (x86)\Windows Kits\10\Include\` 下的目录名。

- MSBuild 这条路径**不会**带 `/source-charset:utf-8`，需要在工程属性 → C/C++ → 命令行里补上，或者把 `KbdBridge.cpp` 重新保存成带 BOM 的 UTF-8。

## 命令行开关

| 开关 | 说明 |
| --- | --- |
| `--kbd-bridge` | 启动时就打开键盘桥（默认关，避免隐式全局读键） |
| `--kbd-jiyu` | 强制用极域那套（驱动解锁 + 只放行的直通钩子） |
| `--kbd-relay` | 强制用红蜘蛛那套（抢链首 + 注入）。两个都带时以它为准 |
| `--kbd-post` | 排查用：强制走投消息而不是注入（中文会失效） |
| `--kbd-allow-injected` | 只给自动化测试用：把注入按键也当物理键处理 |

不指定 `--kbd-jiyu` / `--kbd-relay` 时自动选择：启动先按红蜘蛛那套待命；捕获到极域的全屏广播窗口就自动切到极域那套并解锁驱动，捕获到红蜘蛛（或 Veyon）的广播窗口就切回红蜘蛛那套。两种学生端都装了的机器也不用手动指定，只有自动判断不符合预期时才需要用上面的开关强制指定并锁定策略。
