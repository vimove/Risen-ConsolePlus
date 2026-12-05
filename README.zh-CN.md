Risen 控制台优化 1.0（RCP）
===========================================================================

**简体中文** · [English](README.md)

《Risen》的控制台用起来很别扭：得快速输入 `minsky` 才能解锁开发者模式；命令不能粘贴；大小写和符号必须完全一致才认；打错了只能一个个删。

RCP 就是解决这个的。它在游戏进程里接管游戏自己的控制台，**不改任何游戏文件**。

它能干什么
----------
- 一键开关开发者模式：按 `+/=`，可开关提示音。
- 粘贴：控制台开着时按 `Ctrl+V`，插件把命令敲进去。
- 自动纠错：纠正大小写、符号、错字；命令被游戏拒掉时，自动补发正确的那条。
- 别名表（`RCP_MAP.txt`，可自己改）：传送、天气、调试动作。
- 调试键拦截：开发者模式开着时，游戏自带的调试快捷键不再乱触发。
- 命令被拒后，输入框里的字自动清掉。
- 崩溃、卡死会写报告，就在游戏目录里。

环境要求
--------
- 《Risen》Steam 版：公开版和 `publicbeta` 分支都测过；2009 年原版没测。
- 游戏 bin 目录里要有 64 位 ASI Loader，例如 `d3d9.dll`：
  https://github.com/ThirteenAG/Ultimate-ASI-Loader/releases

安装
----
1. 把 zip 里 `bin` 目录下这四个文件拷进游戏 bin 目录（和 `Risen.exe` 同一层），例如
   `...\Steam\steamapps\common\Risen\bin`：

       RCP_RisenConsolePlus.asi     插件本体
       RCP_RisenConsolePlus.ini     配置
       RCP_ConsoleCommands.txt      命令词表（插件用的，别改）
       RCP_MAP.txt                  别名表（这个可以自己改）

2. 进游戏，按 `+/=` 打开开发者模式，按 `~` 打开控制台。
3. 改设置就编辑 `RCP_RisenConsolePlus.ini`，保存后约 1 秒生效，不用重启。
   文件丢了也没事：下次启动插件会重新写一份默认的，已有的 ini 不会被覆盖。

zip 里剩下的东西（这份说明、英文 README、命令复制表、LICENSE、可选件目录）**不用放进 bin**。

配置
----
每个键在 ini 里都有中英注释，这里只列作用：

    ToggleKey       开发者模式开关键（默认 OEM_PLUS，即 +/=）
    EnableOnStart   1 = 启动游戏自动进开发者模式
    Beep            1 = 切换时响一声
    PasteKey        粘贴键（默认 Ctrl+V）
    PasteDelayMs    输入每个字的间隔（毫秒），0 = 最快
    KeyDelayMs      插件每次敲键之间的间隔（毫秒），0 = 最快；
                    被拒的行删得快不快，也看它
    BlockDebugKeys  1 = 拦游戏的调试热键
    BlockList       default = ConfigDefault.xml 里的全部调试组合；
                    前面写 "-" 就是放行
    FixTier         自动纠错力度：off / normal / strong
    DebugLog        0 = 只记关键行，1 = 全部明细（排查用）
    CrashLog        1 = 崩溃时写文本报告
    CrashDump       1 = 再加一个 minidump
    HangWatch       1 = 卡死看门狗
    HangReportMs    多久没响应算卡死（毫秒）
    PasteMode       unicode = 直接送字符，keys = 模拟按键
    EraseRejected   1 = 被拒命令自动清空

可选：把游戏自带的调试键换掉
----------------------------
可选件目录（`Optional可选_ConfigDefault\`）里有两份 `<DebugKeys>` 段：一份改好的、一份游戏原版（用来还原）。
把 `Risen\data\ini\ConfigDefault.xml` 里同名的那一段整段替换掉，然后重启游戏
（这个文件只在启动时读一次）。**动手前先备份。**

`publicbeta` 里那一段可能被 `<!-- -->` 包着。替换时要把这两个注释符一起删掉，
否则游戏读不到任何调试键，等于没改。

日志
----
- `bin\RCP_RisenConsolePlus.log`：正常日志。想看细节就把 ini 里的 `DebugLog` 改成 1。
- `bin\RCP_RisenConsolePlus_crash.log`：只在真出问题时才有（见下）。
- 启动自检结束时会有一行 `selfcheck: ===== N ok, M warn, K fail =====`。
  bin 里**完全没有**日志文件，说明插件没被加载，先检查 ASI 加载器。

游戏关窗后引擎拆解阶段自己会崩一下，这是游戏本身的老毛病，装不装 RCP 都一样，
只在正常日志里留一行 `known exit crash ... no file written`。**没有崩溃报告文件，就不是真崩。**

自己编译
--------
源码是 `src/RisenConsolePlus.c` 和 `src/rcp_bus_v2.h`（插件间通信总线 v2）。

    zig cc -target x86_64-windows-gnu -shared -Os -fms-extensions -s ^
        -o RCP_RisenConsolePlus.asi src\RisenConsolePlus.c ^
        -lkernel32 -luser32 -lwinmm -limm32

`tools\build.bat` 就是这条命令（要求 `zig` 在 PATH 里）。`-limm32` 不能少，
输入法守卫要用 `ImmAssociateContext`。

离线测试都是单文件编译，不用进游戏：

    test_keyparse_plus  -DCONSOLEQOL_TEST         17 项按键解析 + 56 项拦截组合
    test_map            -DCONSOLEQOL_TEST_MAP     55 项别名（需要一个含
                                                  RCP_MAP.txt 和
                                                  RCP_ConsoleCommands.txt 的目录）
    test_mapfix         -DCONSOLEQOL_TEST_MAPFIX  16 项（用测试夹具的 map）
    test_cap            -DCONSOLEQOL_TEST_CAP     34 项抓行逻辑
    test_fixmap         -DCONSOLEQOL_TEST_FIXMAP  模糊匹配的判定统计
    test_ini            -DCONSOLEQOL_TEST_INI     读一份 ini、打印键

几个实现上的关键点：

- 调试键拦截走低级键盘钩子：只在游戏窗口在前台时拦，自己注入的键一律放过，
  插件自己的开关键和粘贴键优先。
- `publicbeta` 靠模块时间戳识别；唯一写死的相机入口（`Script_Game.dll+0xEA640`）
  带字节特征扫描兜底，两样都对不上就干脆不装 tcl，不猜。
- `tcl` 的自由镜头走引擎导出函数；“把主角送到镜头”没有导出函数，只能按游戏
  自己的 `OnDebugMovePlayerToCamera` 组合键。
- `DllMain` 只做两件事（关线程通知、起工作线程），引擎调用都在工作线程里，且包了 SEH。
- 日志在写入时就已脱敏。

已知限制
--------
- `tcl` 依赖 `ConfigDefault.xml` 里的 `OnDebugMovePlayerToCamera` 保持绑定。
- 自动纠错的 `strong` 档比较激进，可能把一条命令纠成另一条。
- 命令被拒时控制台仍可能显示报错，正常。
- 非美式键盘上，`~` 和 `+/=` 的位置可能不同，把 `ToggleKey` 改成顺手的键即可。
- 开关键和粘贴键只在游戏窗口在前台时有效。

卸载
----
删掉 bin 目录里 `RCP_` 开头的文件就行，游戏本体不受影响。

许可
----
MIT，见 LICENSE。

问题与建议：https://github.com/vimove/Risen-ConsolePlus/issues
下载：本仓库的 Releases，或 Nexus Mods。
