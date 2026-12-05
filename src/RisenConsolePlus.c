/* RisenConsolePlus v3.0 — Risen Console Plus / 控制台优化
 * Risen Console Plus 控制台优化（Risen，Steam x64）
 *
 * Features / 功能:
 *   1) Toggle developer mode (AdvancedTestMode / console unlock), default F6, configurable.
 *      切换开发者模式（控制台解锁），默认 F6，可配置。
 *   2) Ctrl+V pastes the clipboard into the visible console; waits until all modifiers are
 *      released before typing, so injected characters never become Ctrl+S / Ctrl+V debug keys.
 *      控制台可见时 Ctrl+V 粘贴；会先等所有修饰键松开再输入，避免字符被当成 Ctrl+S 等调试键。
 *   3) INI hot-reload: save the ini and the change applies within ~1 s (no game restart).
 *      ini 热重载：保存后约 1 秒内生效，不用重启游戏。
 *   4) Debug-key blocker (v1.5, default on): a low-level keyboard hook swallows the game's
 *      <DebugKeys> combinations (all 46 of ConfigDefault.xml by default) so they stop fighting
 *      normal play. Switch + list live in [DebugKeys]; nothing is swallowed while the game is
 *      not the foreground window, and nothing at all when BlockDebugKeys=0.
 *      调试键拦截（v1.5，默认开）：用低级键盘钩子吞掉游戏 <DebugKeys> 段里的组合键
 *      （默认 ConfigDefault.xml 的全部 46 条），免得正常游玩时误触；开关和名单在 [DebugKeys]。
 *      游戏不在前台时一条都不吞；BlockDebugKeys=0 时完全不介入。
 *   5) v2.7: the typed console line is read from WM_CHAR through a thread-level WH_GETMESSAGE hook
 *      instead of polling GetAsyncKeyState, so '_' / '!' / upper case are the real characters.
 *      CaptureMode=poll restores the v2.6 behaviour without rebuilding.
 *      v2.7：抓行改为从 WM_CHAR（线程级 WH_GETMESSAGE 钩子）取真字符，不再轮询推断 Shift；
 *      '_'、'!'、大小写都是真值。ini 里 CaptureMode=poll 即可退回 v2.6 的轮询法。
 *   6) v3.0: tcl / tfc (Bethesda style). The free camera itself is toggled through the exported
 *      gCCameraAdmin::OnToggleFreeFlyCam. "Beam the player to the camera" has NO console command
 *      and NO export -- the only entry point the game has is its own MovePlayerToCamera debug key,
 *      so that one step presses that key (combo read from the player's ConfigDefault.xml).
 *      控制台里输入 tcl / tfc：自由镜头用导出函数 OnToggleFreeFlyCam 开关；「把主角送到镜头」
 *      既没有控制台命令也没有导出函数，只能发游戏自己的 MovePlayerToCamera 调试键
 *      （组合从玩家 ConfigDefault.xml 现读，不写死）。顺序固定：先传送，再退出自由镜头。
 *
 * Safety / 安全设计:
 *   - DllMain only disables thread notifications and starts a worker thread.
 *     DllMain 只做 DisableThreadLibraryCalls + CreateThread。
 *   - Engine calls happen only after user input / console visible, always through
 *     GetProcAddress (no hard-coded RVA) and guarded by SEH.
 *     引擎调用只在按键/控制台可见后发生，全部按导出名取，并包 SEH。
 *   - No detour, no code patch, no game-file writes.
 *     不做 detour、不改代码、不写游戏文件。
 *   - The keyboard-hook callback (v1.5) only compares a table and returns; it does no file IO and
 *     calls no engine function. Everything that needs work is posted to the worker thread.
 *     钩子回调（v1.5）只查表并立即返回，不碰文件、不碰引擎；要做的事一律投递给工作线程。
 *
 * Build / 编译（2026-12-04 起目录整理过：中间件在 编译\，缓存钉在 缓存\）:
 *   cd work\RisenConsolePlus
 *   $env:ZIG_GLOBAL_CACHE_DIR = "$PWD\缓存\zig-global"
 *   $env:ZIG_LOCAL_CACHE_DIR  = "$PWD\缓存\zig-local"
 *   zig cc -target x86_64-windows-gnu -shared -O2 -fms-extensions -s \
 *       -o 编译\RisenConsolePlus.asi RisenConsolePlus.c -lkernel32 -luser32 -lwinmm
 *
 * Unit test / 单元测试（离线）:
 *   cd work\RisenConsolePlus
 *   zig cc -target x86_64-windows-gnu -O2 -fms-extensions -DCONSOLEQOL_TEST \
 *       -o 编译\test_keyparse_plus.exe RisenConsolePlus.c -lkernel32 -luser32 -lwinmm
 */

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <mmsystem.h>
#include <tlhelp32.h>
#include <winver.h>
#include <imm.h>          /* v3.6 S2c: ImmAssociateContext（把输入法从游戏窗口上摘掉） */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "rcp_bus_v2.h"   /* v3.5: shared plugin bus v2 (peer frame counter) */

#define RCP_VERSION "v3.9.5"

/* v3.8.6：单键注入间隔（毫秒）。以前 2 / 6 / 8 三种值散在各个循环里，现在统一成一个宏；
 * 计时器已经提到 1 ms（v3.8.5），所以这个数就是真实等待。想回到 v3.8.5 的手感就写 2。
 * 影响：粘贴、补发推光标/退格、清行、tcl/tfc 清行、补发逐字。 */
#define KEY_DELAY_MS 0   /* 编译期默认值；运行时由 ini KeyDelayMs 覆盖（0~50） */
static int  g_key_delay_ms = KEY_DELAY_MS;   /* 单键注入间隔，见上 */

/* v3.8.6：清行时比「数到的字数」多发几个退格/方向键（v3.8.5 是 12）。
 * 发多了落在空行上没效果，发少了会把半截字留在框里 —— 这是唯一一个"多"比"少"安全的地方。 */
#define ERASE_OVERSHOOT 5

/* v3.9.0：tcl/tfc 这类「接管整行」的清行，单独用一个小一点的过冲。
 * 2026-12-04 实测 v3.8.9：偶尔框里剩一个 t —— 就是「少删了一次」。多发的几下落在空行上没效果，
 * 同时也能顺手吃掉上一次漏在框里的旧字（那种情况下框里比插件数到的多一个字）。 */
#define TCL_ERASE_OVERSHOOT 4

static void selfcheck(const char* when);   /* v3.3: 自查块，定义在 worker 前面 */
static int  g_active_wanted(void);          /* v3.3: "游戏窗口是否在前台"，定义在后 */

/* ---------------- config / 配置 ---------------- */
static HINSTANCE g_hinst = NULL;
static char g_dir[MAX_PATH] = {0};
static char g_ini[MAX_PATH] = {0};
static char g_log_path[MAX_PATH] = {0};

static char g_toggle_key[64] = "OEM_PLUS";
static char g_paste_key[64] = "Ctrl+V";
static char g_paste_mode_buf[32] = "unicode";
static int  g_paste_unicode = 1;   /* 1 = WM_CHAR/Unicode, 0 = scan-code key simulation */
static int  g_enable_on_start = 0;
static int  g_paste_enabled = 1;
static int  g_beep = 1;
static int  g_log_enabled = 1;
static int  g_debug_log = 0;          /* v3.7 DebugLog：0=只记必要信息，1=全量明细 */
static int  g_paste_max = 512;
static int  g_paste_delay = 0;

/* v3.9.4: 静音窗口用的"每键实际耗时"。KeyDelayMs / PasteDelayMs 允许设 0，
 * 但 SendInput 每发一个键最少还要 ~2 ms（2026-12-04 实测：1034 个键用了 2.07 s），
 * 按 0 算静音窗口会短一大截 —— 插件就会把自己注入的键当成玩家输入，还会误触风暴闸门
 * （同一份日志里 `storm: 9366 message(s)` 就是这么来的）。这两个函数只用于**估时间**，
 * 真正发键用的还是原值，所以调 0 依然是 0 延迟。 */
static int key_gap_ms(void)
{
    return g_key_delay_ms > 2 ? g_key_delay_ms : 2;
}

static int char_gap_ms(void)
{
    return g_paste_delay > 1 ? g_paste_delay : 1;
}

/* v3.6 S2b2: 输入法相关只做观察，**绝不改动消息**。
 * S2b 第一版把非 ASCII 的 WM_CHAR 就地改成 WM_NULL，实机后果：打开控制台后 0x00B7 以约
 * 1 万条/秒的速率涌入，UI 线程被消息淹掉、画面不再出新帧，游戏直接卡死（2026-11-21 21:32）。
 * 所以这里只记数：见到多少条非 ASCII WM_CHAR、多少条 WM_IME_* 消息，定时写一行日志，
 * 用来判断下一步到底该走哪条路（解绑输入法 / 换键盘布局 / 不修）。 */
static volatile LONG g_ime_chars = 0;      /* 非 ASCII（>0x7E 或 0x7F）的 WM_CHAR 条数 */
static volatile LONG g_ime_last_code = -1; /* 最近一个这样的字符码 */
static volatile LONG g_ime_msgs = 0;       /* WM_IME_*（0x0281–0x0291）消息条数 */
static volatile LONG g_ime_last_msg = 0;   /* 最近一条 WM_IME_* 消息号 */

/* v3.6 S2c: 输入法语言守卫（游戏窗口切英文布局），实现在 ime 观察那段之后 */
static int  g_lang_guard = 1;              /* DisableImeInGame */
static HKL  g_hkl_us = NULL;               /* 英文（0x0409）布局句柄 */
static HWND g_lang_hwnd = NULL;            /* 已经处理过的游戏窗口 */
static int  g_lang_tries = 0;              /* 已经请求过几次（防跟游戏打架） */
static int  g_lang_ok = 0;                 /* 布局已确认是英文 */
static HKL  g_hkl_orig = NULL;             /* v3.6 S2c3: 玩家原来的布局，离开游戏时还原 */
static volatile LONG_PTR g_ime_ctx_hwnd = 0;  /* 已解绑输入上下文（ImmAssociateContext）的窗口 */
static volatile LONG_PTR g_ime_ctx_old = -1;  /* 解绑前的上下文句柄（诊断用） */
static volatile LONG g_lang_handled = 0;      /* wndproc 里实际执行过几次布局切换（诊断用） */

/* debug-key blocker / 调试键拦截（v1.5） */
static int  g_block_keys = 1;        /* BlockDebugKeys     */
static int  g_block_dev_only = 1;    /* BlockOnlyInDevMode */
static int  g_log_blocked = 0;       /* LogBlocked（v3.3 起默认关，免得刷屏） */
static char g_block_list[512] = "default";
static char g_allow_list[512] = "";   /* v2.8 AllowList：只给玩家放行；插件注入的键不用写 */
static int  g_block_mode = 2;    /* 0=hook 1=hotkey 2=both */
static int  g_focus_mode = 0;    /* v2.0: 0=auto(只在游戏窗口激活时拦) 1=always 2=foreground */
static char g_block_mode_buf[16] = "both";
static char g_focus_mode_buf[16] = "auto";
static int  g_diag_hook = 0;     /* DiagHook（v2.2 起默认关：已验证过） */
static int  g_block_own = 0;     /* BlockOwnKeys: 1 = 连插件自己的 Toggle/Paste 键也一起热键注册 */
static int  g_focus_timeout = 0; /* FocusTimeoutMs: 0 = 失活只信窗口消息（全屏独占安全） */
static int  g_case_fix = 1;      /* FixCommandCase  */
static int  g_case_delay = 10;   /* CaseFixDelayMs（v3.9.1：默认 20 -> 10，与用户实测值一致；下限 10） */
/* v3.6.4（用户 2026-11-22 定）：指令纠错档位。0=off（只逐字/唯一前缀），1=normal（默认），2=strong（有误判风险）。
 * normal：≤4 字母的词只容 1 个错；≥5 字母要求前 2 字母相同、容 2 个错。
 * strong：同上，但 ≥8 字母的词容 3 个错。实测 106 条命令：normal 认对 34,051/34,383、误判 4 个（均无害）；
 * strong 双错抽样误判升到 13 个（会出现 give↔kill、time↔give 这种跨命令跳跃）。 */
static int  g_fix_tier = 1;
static char g_capture_mode_buf[16] = "message";
static int  g_erase_on = 1;       /* v3.6 S3 EraseRejected：被拒的行回车后自动清空 */
static int  g_erase_delay = 10;   /* v3.6 S3 EraseDelayMs（v3.8.6：20 -> 10，等游戏先报错） */
/* v3.8.5：清行/补发时「捂耳朵」的固定余量。v3.8.4 实测 Sleep(2) 实际 15.6 ms（系统计时器粒度），
 * 静音窗口按 2 ms/键算就偏短 → 自己注入的尾巴被抓回来，storm 那类行会自我补发死循环。
 * 现在启动时 timeBeginPeriod(1)，并按「实际发键时间 + 这个余量」算窗口；余量临时走 ini，
 * 用户自己调（默认 100 ms），实机确认后再固定。 */
static int  g_mute_margin_ms = 5; /* MuteMarginMs（v3.8.6：默认 100 -> 5，用户实测够用；实机再调） */
/* v3.8.8: 控制台可见性去抖（毫秒）。轮询偶尔把开着的控制台读成不可见，旧逻辑一看到
 * 「不可见 -> 可见」就当刚打开、把队列丢掉并清空行 → 玩家刚敲的字没了、回车时手里是空的
 * （表现为 `empty line at Enter`，输入框里的字清不掉）。这里要求「连续不可见 >= 这个值」
 * 才算真的关了。0 = 关闭去抖（回到 v3.8.7 行为）。默认 200，可写在 ini 任意位置。 */
static int  g_console_flap_ms = 200;  /* ConsoleFlapMs */
static int  g_timer_res = 0;        /* 是否成功 timeBeginPeriod(1)（退出时还原） */
static char g_tele_variant_buf[16] = "a";      /* v3.0 TeleportKeyVariant（v3.8.9：默认只发扩展位那一个） */
static int  g_tele_hold = 120;                  /* v3.1 TeleportHoldMs：主键按住多久（毫秒；没有帧样本时的兜底） */
/* v3.8.9: 实测一帧大约多少毫秒（0 = 还没有样本）。由主循环里的帧停滞看门狗顺带测出来 ——
   它本来就每圈比对 bus 上的帧号，不额外轮询。传送键按住时长按「3 帧」算，掉帧时自动变长；
   没有帧源（AVS 没装）就退回 TeleportHoldMs。 */
static volatile LONG g_frame_ms = 0;
/* v3.8.9: 静音期里收到几个注入键 —— 用来确认「游戏真的收下了退格」，不再靠猜的固定等待。 */
static volatile LONG g_inj_right = 0;
static volatile LONG g_inj_back = 0;

/* v3.4: 卡死看门狗 / 插件总线 */
static int  g_hang_watch = 1;      /* HangWatch     */
static int  g_hang_ms    = 15000;  /* HangReportMs  */
static int  g_hang_stack = 1;      /* HangStack     */
static int  g_hang_max   = 3;      /* HangMaxReports*/
static int  g_hang_grace = 90000;  /* HangGraceMs：启动后这段时间不判卡死（读盘慢） */
/* v3.5: frame-stall watchdog + heartbeat + manual snapshot */
static int  g_frame_stall_ms = 6000;    /* FrameStallMs: no new frame for this long -> snapshot (0 = off) */
static int  g_heartbeat_ms   = 0;       /* HeartbeatMs: one heartbeat log line per N ms (0 = off; v3.8.4 default off) */
static char g_snapshot_key[64] = "None";   /* SnapshotKey（v3.8.4：默认关闭手动抓现场热键） */
static int  g_bus_enabled = 1;     /* Bus           */
static int  g_crash_log = 1;       /* CrashLog（提前声明：总线能力位要按它算） */
static int  g_crash_dump = 0;      /* CrashDump */
static int  g_capture_msg = 1;   /* v2.7 CaptureMode: 1=message(WM_CHAR) 0=poll(v2.6) */
/* 防抖固定值：按住开关键时 RegisterHotKey 会连发，1 秒内只认一次（不开放配置） */
#define TOGGLE_GUARD_MS 1000
static ULONGLONG g_toggle_last = 0;
static volatile LONG g_dev_cached = 0;   /* advanced test mode, refreshed by the worker */

/* ---------------- logging / 日志 ----------------
 * v3.3: 精简 + 轮转 + 崩溃快照。
 *   · 常态上限 1 MB / 5000 行；到 1.2 MB / 6000 行才动手，一次砍掉旧的一半
 *     （保留最新 ≤3000 行且 ≤600 KB），不做"超一行删一行"。
 *   · 内存里留最近 500 行（约 100 KB）：进程崩了以后没法再去读主日志的尾部。
 */
#define LOG_TRIM_BYTES  (1200u * 1024u)
#define LOG_TRIM_LINES  6000
/* v3.7.1: DebugLog=1 时不做常规裁剪（怕把刚出事那一段裁掉），只有到 256 MB 硬上限才强制裁一次保命。
   按实测用量（明细全开约几 MB/小时）这个上限基本碰不到。 */
#define LOG_HARD_CAP_BYTES (256ull * 1024ull * 1024ull)
#define LOG_KEEP_LINES  3000
#define LOG_KEEP_BYTES  (600u * 1024u)
#define LOG_RING_LINES  500
#define LOG_RING_CHARS  200

static HANDLE g_log = INVALID_HANDLE_VALUE;
static CRITICAL_SECTION g_cs;
static int g_cs_ready = 0;
static ULONGLONG g_log_bytes = 0;
static int g_log_lines = 0;
/* v3.7.1: 硬上限裁剪的两个保险 —— ① 裁剪里会再写一行日志，若不挡住就会递归；
   ② 裁剪失败（文件被占/读不到）时体积降不下来，不加冷却就每写一行都去读 8 MB。 */
static int      g_trim_busy = 0;
static ULONGLONG g_cap_next_try = 0;
static char g_ring[LOG_RING_LINES][LOG_RING_CHARS];
static int g_ring_n = 0;      /* 已写入条数（<= LOG_RING_LINES） */
static int g_ring_next = 0;   /* 下一次写入槽位 */

static void log_ring_push(const char* s)
{
    int i;

    for (i = 0; i < LOG_RING_CHARS - 1 && s[i]; i++) g_ring[g_ring_next][i] = s[i];
    g_ring[g_ring_next][i] = 0;
    g_ring_next = (g_ring_next + 1) % LOG_RING_LINES;
    if (g_ring_n < LOG_RING_LINES) g_ring_n++;
}

/* 把文件砍到"最新一半"。只在写日志的线程调用；失败就 60 秒后再试，绝不逐行重试。 */
static void log_trim(void)
{
    static ULONGLONG s_retry = 0;
    HANDLE h, t;
    LARGE_INTEGER li;
    DWORD got = 0, w = 0, i, total = 0, want = 0, cnt = 0;
    DWORD start = 0, keep, kept_lines = 0;
    char* data;
    char hdr[160];
    char tmp[MAX_PATH];
    SYSTEMTIME st;
    ULONGLONG now = GetTickCount64();

    if (now < s_retry) return;
    if (g_cs_ready) EnterCriticalSection(&g_cs);

    h = CreateFileA(g_log_path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                    NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) goto done;
    if (!GetFileSizeEx(h, &li) || li.QuadPart <= 0) { CloseHandle(h); goto done; }
    if (li.QuadPart > (LONGLONG)(8u * 1024u * 1024u)) {
        /* 文件异常大（轮转连续失败才会这样）：只读最后 8 MB —— 读头部等于把最新内容裁掉 */
        LARGE_INTEGER off;
        off.QuadPart = li.QuadPart - (LONGLONG)(8u * 1024u * 1024u);
        li.QuadPart = (LONGLONG)(8u * 1024u * 1024u);
        SetFilePointerEx(h, off, NULL, FILE_BEGIN);
    }
    data = (char*)malloc((size_t)li.QuadPart);
    if (!data) { CloseHandle(h); goto done; }
    if (!ReadFile(h, data, (DWORD)li.QuadPart, &got, NULL)) got = 0;
    CloseHandle(h);
    if (!got) { free(data); goto done; }

    for (i = 0; i < got; i++) if (data[i] == '\n') total++;
    if (total > (DWORD)LOG_KEEP_LINES) want = total - (DWORD)LOG_KEEP_LINES;
    if (want) {
        for (i = 0; i < got; i++) {
            if (data[i] == '\n') {
                cnt++;
                if (cnt == want) { start = i + 1; break; }
            }
        }
    }
    while (start < got && (got - start) > (DWORD)LOG_KEEP_BYTES) {
        while (start < got && data[start] != '\n') start++;
        if (start < got) start++;
    }
    keep = got - start;
    for (i = start; i < got; i++) if (data[i] == '\n') kept_lines++;

    GetLocalTime(&st);
    _snprintf(hdr, sizeof(hdr),
              "--- %04d-%02d-%02d %02d:%02d:%02d trimmed: kept last %lu of %lu bytes ---\r\n",
              st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond,
              (unsigned long)keep, (unsigned long)got);

    if (g_log != INVALID_HANDLE_VALUE) { CloseHandle(g_log); g_log = INVALID_HANDLE_VALUE; }
    _snprintf(tmp, sizeof(tmp), "%s.tmp", g_log_path);
    t = CreateFileA(tmp, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (t != INVALID_HANDLE_VALUE) {
        WriteFile(t, hdr, (DWORD)strlen(hdr), &w, NULL);
        WriteFile(t, data + start, keep, &w, NULL);
        CloseHandle(t);
        if (!MoveFileExA(tmp, g_log_path, MOVEFILE_REPLACE_EXISTING)) {
            /* 文件正被你打开着：退回就地重写（不保留旧内容） */
            DeleteFileA(tmp);
            t = CreateFileA(g_log_path, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                            NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
            if (t != INVALID_HANDLE_VALUE) {
                SetFilePointer(t, 0, NULL, FILE_BEGIN);
                WriteFile(t, hdr, (DWORD)strlen(hdr), &w, NULL);
                WriteFile(t, data + start, keep, &w, NULL);
                SetEndOfFile(t);
                CloseHandle(t);
            } else {
                s_retry = now + 60000;
            }
        }
    } else {
        s_retry = now + 60000;
    }
    free(data);
    g_log_bytes = (ULONGLONG)strlen(hdr) + keep;
    g_log_lines = (int)kept_lines + 1;

done:
    if (g_log_enabled && g_log == INVALID_HANDLE_VALUE) {
        g_log = CreateFileA(g_log_path, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
                            NULL, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    }
    if (g_cs_ready) LeaveCriticalSection(&g_cs);
}

/* v3.7: DebugLog=0 时把这些"明细"挡在门外，只留启动/退出/崩溃/卡死/自检。
 * 按格式串前缀判断，不去改 200 多个调用点。 */
static int log_is_detail(const char* fmt)
{
    static const char* const pre[] = {
        "case:", "paste:", "map:", "map-fix:", "capture:", "line:", "bus:", "ime:", "block:",
        "commands:", "hotkey:", "diag:"
    };
    unsigned i;
    if (!fmt) return 0;
    for (i = 0; i < sizeof(pre) / sizeof(pre[0]); i++)
        if (!strncmp(fmt, pre[i], strlen(pre[i]))) return 1;
    return 0;
}

static void logf_(const char* fmt, ...)
{
    char buf[1024], ts[64], line[LOG_RING_CHARS];
    int n;
    va_list ap;
    SYSTEMTIME st;
    DWORD w;

    if (!g_log_enabled || g_log == INVALID_HANDLE_VALUE) return;
    if (!g_debug_log && log_is_detail(fmt)) return;
    va_start(ap, fmt);
    n = vsnprintf(buf, sizeof(buf) - 8, fmt, ap);
    va_end(ap);
    if (n < 0) return;
    if (n > (int)sizeof(buf) - 8) n = (int)sizeof(buf) - 8;
    GetLocalTime(&st);
    _snprintf(ts, sizeof(ts), "%02d:%02d:%02d.%03d ", st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
    if (g_cs_ready) EnterCriticalSection(&g_cs);
    WriteFile(g_log, ts, (DWORD)strlen(ts), &w, NULL);
    WriteFile(g_log, buf, (DWORD)n, &w, NULL);
    WriteFile(g_log, "\r\n", 2, &w, NULL);
    g_log_bytes += (ULONGLONG)strlen(ts) + (ULONGLONG)n + 2;
    g_log_lines++;
    _snprintf(line, sizeof(line), "%s%.*s", ts, n, buf);
    log_ring_push(line);
    if (g_cs_ready) LeaveCriticalSection(&g_cs);

    if (g_debug_log) {
        /* v3.7.1: 明细全开时不裁；只有撞到 256 MB 硬上限才裁一次，并留一行说明。
           g_trim_busy 挡住"裁剪里再写日志 -> 又进到这里"的递归；失败后冷却 60 秒，
           否则每写一行都要白读一次 8 MB。 */
        if (!g_trim_busy && g_log_bytes >= LOG_HARD_CAP_BYTES &&
            GetTickCount64() >= g_cap_next_try) {
            g_trim_busy = 1;
            log_trim();
            logf_("log: hard cap 256 MB reached -> trimmed, now %llu bytes (DebugLog=1)",
                  (unsigned long long)g_log_bytes);
            g_trim_busy = 0;
            /* 裁成功就不用冷却；没降下来（读写失败）等一分钟再试 */
            g_cap_next_try = (g_log_bytes >= LOG_HARD_CAP_BYTES) ? GetTickCount64() + 60000u : 0;
        }
    } else if (g_log_bytes >= (ULONGLONG)LOG_TRIM_BYTES || g_log_lines >= LOG_TRIM_LINES) {
        log_trim();
    }
}

/* v3.4: 日志脱敏 —— 玩家会把日志发过来，不能带真实路径/用户名。
 * 游戏目录 -> <game>，用户目录 -> <user>，其它绝对路径只留文件名。 */
static void scrub_path(const char* in, char* out, size_t cap)
{
    size_t dl;
    const char* p;

    if (!cap) return;
    if (!in || !in[0]) { _snprintf(out, cap, "(none)"); return; }
    dl = strlen(g_dir);
    if (dl && _strnicmp(in, g_dir, dl) == 0) {
        _snprintf(out, cap, "<game>%s", in + dl);
        return;
    }
    p = strstr(in, "\\Users\\");
    if (!p) p = strstr(in, "\\users\\");
    if (p) {
        const char* q = strchr(p + 7, '\\');
        _snprintf(out, cap, "<user>%s", q ? q : "");
        return;
    }
    p = strrchr(in, '\\');
    if (!p) { _snprintf(out, cap, "%s", in); return; }   /* 纯文件名，原样 */
    _snprintf(out, cap, "<path>\\%s", p + 1);
}

/* v3.4: 插件总线（与 AVS 互认） / plugin bus ----------------
 * 只在内存里握手：谁在、叫什么、在忙什么、谁负责写崩溃日志。不看 bin 里的文件，
 * 所以玩家改 asi 名字也不会失效。总线打不开就静默降级，插件功能完全不受影响。
 */
static int g_bus_ok = 0;
static int g_bus_peer_up = 0;
static ULONGLONG g_bus_last_poll = 0;
static ULONGLONG g_bus_last_beat = 0;

/* 按"实际开关"算能力位：CrashLog=0 就不能报 CAP_CRASH，HangWatch=0 就不能报 CAP_HANG。
 * 否则对端会以为"RCP 会写"，自己让位，结果两边都不写（AVS 侧 2026-11-16 报的风险）。 */
static unsigned bus_caps_now(void)
{
    unsigned caps = RCP_CAP_CONSOLE | RCP_CAP_SUB;
    if (g_crash_log) caps |= RCP_CAP_CRASH;
    if (g_hang_watch) caps |= RCP_CAP_HANG;
    return caps;
}

/* ini 热重载后同步一次自己的能力位（玩家可能中途关掉 CrashLog/HangWatch） */
static void bus_sync_caps(void)
{
    unsigned caps;
    if (!g_bus_ok) return;
    caps = bus_caps_now();
    if (g_rcpBus->slot[RCP_ID_RCP - 1].caps != caps)
        g_rcpBus->slot[RCP_ID_RCP - 1].caps = caps;
}

static void bus_start(void)
{
    char full[MAX_PATH], base[MAX_PATH], *slash;
    RcpSlotV1* p;

    if (!g_bus_enabled) { logf_("bus: disabled by ini"); return; }
    full[0] = base[0] = 0;
    if (GetModuleFileNameA(g_hinst, full, MAX_PATH)) {
        slash = strrchr(full, '\\');
        lstrcpynA(base, slash ? slash + 1 : full, MAX_PATH);
    }
    g_bus_ok = rcpBusOpen(RCP_ID_RCP, RCP_VERSION, "RisenConsolePlus", base,
                          bus_caps_now(), 1);
    if (!g_bus_ok) {
        logf_("bus: unavailable (name taken or layout mismatch) -> no peer link");
        return;
    }
    logf_("bus: joined \"%s\" as id=%u prio=1 caps=0x%X",
          RCP_BUS_NAME, (unsigned)RCP_ID_RCP, bus_caps_now());
    rcpBusAct(RCP_ID_RCP, "start");
    p = rcpBusPeer(RCP_ID_RCP, 2000);
    if (p) {
        g_bus_peer_up = 1;
        logf_("bus: peer %.63s %.15s up (pid=%u caps=0x%X act=%.47s)",
              p->name, p->pver, p->pid, p->caps, p->act);
    }
    rcpBusAct(RCP_ID_RCP, "idle");   /* 启动完就归位；否则对端卡死日志里永远显示 start */
}

static void bus_tick(ULONGLONG now)
{
    RcpSlotV1* p;

    if (!g_bus_ok) return;
    if (now - g_bus_last_beat >= 250) {     /* 心跳 250ms 一次，够对端判活 */
        g_bus_last_beat = now;
        rcpBusBeat(RCP_ID_RCP);
    }
    if (now - g_bus_last_poll < 500) return;
    g_bus_last_poll = now;
    p = rcpBusPeer(RCP_ID_RCP, 2000);
    if (p && !g_bus_peer_up) {
        g_bus_peer_up = 1;
        logf_("bus: peer %.63s %.15s up (pid=%u caps=0x%X)", p->name, p->pver, p->pid, p->caps);
    } else if (!p && g_bus_peer_up) {
        g_bus_peer_up = 0;
        logf_("bus: peer gone -> this plugin writes the crash log on its own");
    }
}

/* 一行描述对端，写进崩溃/卡死日志用 */
static void bus_peer_line(char* out, size_t cap)
{
    RcpSlotV1* p = g_bus_ok ? rcpBusPeer(RCP_ID_RCP, 3000) : NULL;

    if (!cap) return;
    if (!p) { lstrcpynA(out, "(none)", (int)cap); return; }
    _snprintf(out, cap, "%.63s %.15s pid=%u act=%.47s seq=%u beat=%llums ago",
              p->name, p->pver, p->pid, p->act, p->act_seq,
              (unsigned long long)(GetTickCount64() - p->beat));
    out[cap - 1] = 0;
}

/* 上一局是不是没正常结束（被杀 / 崩在 detach 之前）。只读日志尾部 4KB，不建额外文件。 */
static void note_prev_session(void)
{
    HANDLE h;
    char buf[4096];
    DWORD n = 0;
    LARGE_INTEGER sz, off;

    h = CreateFileA(g_log_path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                    OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) return;
    if (GetFileSizeEx(h, &sz) && sz.QuadPart > 0) {
        off.QuadPart = sz.QuadPart > (LONGLONG)sizeof(buf) - 1 ? sz.QuadPart - (LONGLONG)sizeof(buf) + 1 : 0;
        SetFilePointerEx(h, off, NULL, FILE_BEGIN);
        if (!ReadFile(h, buf, sizeof(buf) - 1, &n, NULL)) n = 0;
        buf[n] = 0;
        /* v3.4 热修：只判断「上一局」那一段，而不是整段 4 KB。
         * 这个函数在本局横幅之后才跑，尾巴里最后一条横幅一定是自己；倒数第二条才是上一局。
         * 旧写法在整段里找 `-- exit: normal --`，有两个坑：
         *   ① 上一局干净退出的标记还留在窗口里 → 「被杀但日志很短」的那局被误判成正常退出（S8b 实测漏报）；
         *   ② 日志是新建的（只有本局半截横幅）→ 找不到标记 → 首次启动就误报。 */
        {
            char *p = buf, *q, *last = NULL, *prev = NULL, *seg = buf;
            while ((q = strstr(p, "start; ini=")) != NULL) { prev = last; last = q; p = q + 11; }
            if (last) {
                *last = 0;                      /* 切掉本局横幅，圈定范围 */
                if (prev) {
                    seg = prev;                 /* 只看上一局横幅之后的内容 */
                } else {
                    char* nl = strrchr(buf, '\n');
                    if (nl) nl[1] = 0; else buf[0] = 0;   /* 只有本局半截横幅 = 没有上一局 */
                }
            }
            if (seg[0] && !strstr(seg, "-- exit: normal --"))
                logf_("session: previous run ended without a clean exit (killed, or crashed before our detach)");
        }
    }
    CloseHandle(h);
}


/* 前向声明：崩溃日志要读的运行状态，真实定义在后面 */
static volatile LONG g_active;
static volatile LONG g_console_visible;
static volatile LONG g_exiting = 0;      /* v3.4: 已进入进程退出流程（DllMain detach 之后） */
static volatile LONG g_shutdown = 0;     /* v3.5.2: 游戏窗口已消失 = 引擎正在拆（比 detach 更早） */
static volatile LONG g_ui_beat = 0;      /* v3.4: 游戏 UI 线程心跳，消息钩子里 +1 */
static int  g_bh_n;
static int  g_toggle_live;
static ULONGLONG g_toggle_retry_at = 0;
static int  g_toggle_fail_logged = 0;
static HHOOK g_cap_hook;

/* ---------------- v3.3: crash log / 崩溃日志 ----------------
 * 装进程级「未处理异常」回调，**链回游戏原本的回调**（不改变它的崩溃弹窗/WER 行为），
 * 并每 5 秒检查一次有没有被别人顶掉，顶掉就重新装回。
 *
 * 崩溃时先写纯文本（不依赖 dbghelp、几十 KB、写完立即落盘），再按 CrashDump=1 尝试 minidump。
 * 文本含：异常码/地址/模块+偏移、寄存器、32 层栈扫描、最近 500 行日志、
 * 运行环境（OS/内存/核数）、游戏进程里加载的模块，以及三项「只在崩溃这一刻做」的只读：
 *   ① 注册表显卡驱动 ② Risen.exe 版本 ③ bin 目录的 .asi 列表。
 * 只读、不改任何文件；失败就写 n/a，绝不影响已经写好的文本。
 */
/* g_crash_log / g_crash_dump 已上移到配置区（总线能力位要按实际开关算） */
static volatile LONG g_crashed = 0;
static volatile LONG g_crash_entered = 0;   /* v3.4: 崩溃回调防重入 */
static LPTOP_LEVEL_EXCEPTION_FILTER g_prev_filter = NULL;
static HMODULE g_ver_dll = NULL;
static HMODULE g_dbg_dll = NULL;
static DWORD (WINAPI *g_fn_vsize)(LPCSTR, LPDWORD) = NULL;
static BOOL (WINAPI *g_fn_vinfo)(LPCSTR, DWORD, DWORD, LPVOID) = NULL;
static BOOL (WINAPI *g_fn_vquery)(LPVOID, LPCSTR, LPVOID*, PUINT) = NULL;
static BOOL (WINAPI *g_fn_mdwrite)(HANDLE, DWORD, HANDLE, int, void*, void*, void*) = NULL;

static void crash_ws(HANDLE h, const char* s)
{
    DWORD w;
    if (h != INVALID_HANDLE_VALUE && s && *s) WriteFile(h, s, (DWORD)strlen(s), &w, NULL);
}

static void crash_whex(HANDLE h, const char* tag, DWORD_PTR v)
{
    char b[160];
    _snprintf(b, sizeof(b), "%s0x%llX\r\n", tag, (unsigned long long)v);
    crash_ws(h, b);
}

/* 地址 -> 模块名+偏移。这是判断"插件的锅还是游戏的锅"最关键的一行。 */
static void crash_wmod(HANDLE h, const char* tag, DWORD_PTR a)
{
    char b[600], full[MAX_PATH], mod[128];
    HMODULE hm = NULL;
    DWORD_PTR off = 0;
    char* slash;

    if (a && GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                (LPCSTR)a, &hm) && hm) {
        if (GetModuleFileNameA(hm, full, MAX_PATH)) {
            slash = strrchr(full, '\\');
            lstrcpynA(mod, slash ? slash + 1 : full, sizeof(mod));
        } else lstrcpynA(mod, "?", sizeof(mod));
        off = a - (DWORD_PTR)hm;
    } else {
        lstrcpynA(mod, "(not in a module)", sizeof(mod));
        off = a;
    }
    _snprintf(b, sizeof(b), "%s%s+0x%llX  [0x%llX]\r\n", tag, mod,
              (unsigned long long)off, (unsigned long long)a);
    crash_ws(h, b);
}

/* v3.4: 诊断文件只留一个 —— RCP_RisenConsolePlus_crash.log（崩溃 + 卡死都追加到这里）。
 * 上限 2 MB，超过 20%（2.4 MB）才裁一次、裁到 1.6 MB，避免频繁读写。
 * 平时不生成，所以 bin 里最多 2 个文件：
 *   RCP_RisenConsolePlus.log（正常日志）+ RCP_RisenConsolePlus_crash.log（出事才有）。
 */
#define DIAG_MAX_BYTES  (2u * 1024u * 1024u)
#define DIAG_TRIM_AT    (DIAG_MAX_BYTES + DIAG_MAX_BYTES / 5u)     /* 2.4 MB */
#define DIAG_KEEP_BYTES (DIAG_MAX_BYTES - DIAG_MAX_BYTES / 5u)     /* 裁到 1.6 MB */

static HANDLE diag_open(void)
{
    char path[MAX_PATH];

    _snprintf(path, sizeof(path), "%s\\RCP_RisenConsolePlus_crash.log", g_dir);
    return CreateFileA(path, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                       OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
}

/* 超过 2.4 MB 才动手，裁掉最旧的、保留最新约 1.6 MB；一次重写完成，不逐行删。 */
static void diag_trim_if_needed(void)
{
    char path[MAX_PATH], tmp[MAX_PATH], hdr[200];
    HANDLE f, t;
    ULONGLONG sz = 0, start;
    DWORD got = 0, w = 0, i = 0;
    char* buf;

    if (!g_dir[0] || g_crash_entered) return;      /* 正在崩溃就不动它 */
    _snprintf(path, sizeof(path), "%s\\RCP_RisenConsolePlus_crash.log", g_dir);
    f = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                    OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (f == INVALID_HANDLE_VALUE) return;
    {
        LARGE_INTEGER s;
        if (GetFileSizeEx(f, &s)) sz = (ULONGLONG)s.QuadPart;
    }
    if (sz <= (ULONGLONG)DIAG_TRIM_AT || sz <= (ULONGLONG)DIAG_KEEP_BYTES) { CloseHandle(f); return; }
    start = sz - (ULONGLONG)DIAG_KEEP_BYTES;
    {
        LARGE_INTEGER off;
        off.QuadPart = (LONGLONG)start;
        if (!SetFilePointerEx(f, off, NULL, FILE_BEGIN)) { CloseHandle(f); return; }
    }
    buf = (char*)malloc((size_t)(sz - start));
    if (!buf) { CloseHandle(f); return; }
    if (!ReadFile(f, buf, (DWORD)(sz - start), &got, NULL)) got = 0;
    CloseHandle(f);
    if (!got) { free(buf); return; }
    while (i < got && buf[i] != '\n') i++;          /* 从行首开始，别留半行 */
    if (i < got) i++;
    _snprintf(hdr, sizeof(hdr),
              "=== trimmed %s: kept newest %lu bytes (cap %u KB, trim at %u KB) ===\r\n",
              "RCP_RisenConsolePlus_crash.log", (unsigned long)(got - i),
              (unsigned)DIAG_MAX_BYTES / 1024u, (unsigned)DIAG_TRIM_AT / 1024u);
    _snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    t = CreateFileA(tmp, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (t != INVALID_HANDLE_VALUE) {
        WriteFile(t, hdr, (DWORD)strlen(hdr), &w, NULL);
        WriteFile(t, buf + i, got - i, &w, NULL);
        CloseHandle(t);
        MoveFileExA(tmp, path, MOVEFILE_REPLACE_EXISTING);
    }
    free(buf);
}

/* 裸写一行到主日志（带时间戳、不取日志锁）—— 崩溃/卡死上下文专用 */
static void log_raw_line(const char* fmt, ...)
{
    char b[512], ts[40];
    SYSTEMTIME st;
    DWORD w = 0;
    va_list ap;

    if (g_log == INVALID_HANDLE_VALUE) return;
    GetLocalTime(&st);
    _snprintf(ts, sizeof(ts), "%02d:%02d:%02d.%03d ", st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
    va_start(ap, fmt);
    vsnprintf(b, sizeof(b) - 2, fmt, ap);
    va_end(ap);
    WriteFile(g_log, ts, (DWORD)strlen(ts), &w, NULL);
    WriteFile(g_log, b, (DWORD)strlen(b), &w, NULL);
    WriteFile(g_log, "\r\n", 2, &w, NULL);
    FlushFileBuffers(g_log);
}

/* v3.4 热修：崩溃回调专用的"快写" —— 只 WriteFile、不 FlushFileBuffers。
 * 退出期崩溃只有十几毫秒就被进程收掉，一次 flush 就能把窗口耗光；
 * 先写进系统缓存（进程死了数据也在），最后再统一 flush。 */
static void log_raw_line_quick(const char* fmt, ...)
{
    char b[512], ts[40];
    SYSTEMTIME st;
    DWORD w = 0;
    va_list ap;

    if (g_log == INVALID_HANDLE_VALUE) return;
    GetLocalTime(&st);
    _snprintf(ts, sizeof(ts), "%02d:%02d:%02d.%03d ", st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
    va_start(ap, fmt);
    vsnprintf(b, sizeof(b) - 2, fmt, ap);
    va_end(ap);
    WriteFile(g_log, ts, (DWORD)strlen(ts), &w, NULL);
    WriteFile(g_log, b, (DWORD)strlen(b), &w, NULL);
    WriteFile(g_log, "\r\n", 2, &w, NULL);
}

/* v3.5: one-shot variant. The whole line (timestamp + body + CRLF) is built in one
 * buffer and written with a single WriteFile, so a watchdog line can never end up
 * spliced into the middle of a line another thread is appending to the same handle.
 * Deliberately no FlushFileBuffers: the heartbeat must never block on the disk. */
static void log_raw_line_once(const char* fmt, ...)
{
    char b[640];
    int  n;
    DWORD w = 0;
    SYSTEMTIME st;
    va_list ap;

    if (g_log == INVALID_HANDLE_VALUE) return;
    GetLocalTime(&st);
    n = _snprintf(b, sizeof(b), "%02d:%02d:%02d.%03d ",
                  st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
    if (n < 0) return;
    va_start(ap, fmt);
    vsnprintf(b + n, sizeof(b) - (size_t)n - 2, fmt, ap);
    va_end(ap);
    n = (int)strlen(b);
    b[n++] = '\r';
    b[n++] = '\n';
    WriteFile(g_log, b, (DWORD)n, &w, NULL);
}

static void crash_env(HANDLE h)
{
    typedef LONG (WINAPI *fn_rtlver)(OSVERSIONINFOEXA*);
    OSVERSIONINFOEXA vi;
    MEMORYSTATUSEX ms;
    SYSTEM_INFO si;
    char b[320];
    fn_rtlver rv;

    ZeroMemory(&vi, sizeof(vi));
    vi.dwOSVersionInfoSize = sizeof(vi);
    rv = (fn_rtlver)GetProcAddress(GetModuleHandleA("ntdll.dll"), "RtlGetVersion");
    if (rv) rv(&vi);
    ZeroMemory(&ms, sizeof(ms));
    ms.dwLength = sizeof(ms);
    GlobalMemoryStatusEx(&ms);
    GetNativeSystemInfo(&si);
    _snprintf(b, sizeof(b), "env: os=%lu.%lu build=%lu arch=%u cores=%lu ram_mb=%llu\r\n",
              (unsigned long)vi.dwMajorVersion, (unsigned long)vi.dwMinorVersion,
              (unsigned long)vi.dwBuildNumber, (unsigned)si.wProcessorArchitecture,
              (unsigned long)si.dwNumberOfProcessors,
              (unsigned long long)(ms.ullTotalPhys / (1024ull * 1024ull)));
    crash_ws(h, b);
    _snprintf(b, sizeof(b), "env: plugin=%s pid=%lu\r\n", RCP_VERSION, (unsigned long)GetCurrentProcessId());
    crash_ws(h, b);
}

/* ① 注册表：显卡驱动（只读两个值） */
static void crash_gpu(HANDLE h)
{
    static const char* cls = "SYSTEM\\CurrentControlSet\\Control\\Class\\{4d36e968-e325-11ce-bfc1-08002be10318}\\";
    int i;
    for (i = 0; i < 2; i++) {
        char key[256], desc[256], drv[128], b[640];
        DWORD sz;
        HKEY k;
        _snprintf(key, sizeof(key), "%s%04d", cls, i);
        if (RegOpenKeyExA(HKEY_LOCAL_MACHINE, key, 0, KEY_QUERY_VALUE, &k) != ERROR_SUCCESS) continue;
        desc[0] = drv[0] = 0;
        sz = sizeof(desc);
        RegQueryValueExA(k, "DriverDesc", NULL, NULL, (LPBYTE)desc, &sz);
        sz = sizeof(drv);
        RegQueryValueExA(k, "DriverVersion", NULL, NULL, (LPBYTE)drv, &sz);
        RegCloseKey(k);
        if (desc[0] || drv[0]) {
            _snprintf(b, sizeof(b), "env: gpu[%d]=%s driver=%s\r\n", i, desc, drv);
            crash_ws(h, b);
        }
    }
}

/* ② 游戏 exe 的版本资源（只读） */
static void crash_gamever(HANDLE h)
{
    static char vibuf[8192];
    char exe[MAX_PATH], b[200];
    DWORD dummy = 0, sz;
    VS_FIXEDFILEINFO* fi = NULL;
    UINT len = 0;

    if (!g_fn_vsize || !g_fn_vinfo || !g_fn_vquery) { crash_ws(h, "env: Risen.exe version=(version.dll unavailable)\r\n"); return; }
    _snprintf(exe, sizeof(exe), "%s\\Risen.exe", g_dir);
    sz = g_fn_vsize(exe, &dummy);
    if (!sz || sz > sizeof(vibuf)) { crash_ws(h, "env: Risen.exe version=(unavailable)\r\n"); return; }
    if (g_fn_vinfo(exe, 0, sz, vibuf) &&
        g_fn_vquery(vibuf, "\\", (void**)&fi, &len) && fi) {
        _snprintf(b, sizeof(b), "env: Risen.exe version=%u.%u.%u.%u\r\n",
                  (unsigned)HIWORD(fi->dwFileVersionMS), (unsigned)LOWORD(fi->dwFileVersionMS),
                  (unsigned)HIWORD(fi->dwFileVersionLS), (unsigned)LOWORD(fi->dwFileVersionLS));
        crash_ws(h, b);
    } else crash_ws(h, "env: Risen.exe version=(unreadable)\r\n");
}

/* 进程里加载的模块：游戏目录下的 + 常见覆盖层（别的 mod / Steam 覆盖层是最常见的冲突源） */
static void crash_modules(HANDLE h)
{
    HANDLE snap;
    MODULEENTRY32 me;
    char b[MAX_PATH + 96];
    int shown = 0;
    size_t dl = strlen(g_dir);

    snap = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE, GetCurrentProcessId());
    if (snap == INVALID_HANDLE_VALUE) { crash_ws(h, "mods: (snapshot failed)\r\n"); return; }
    me.dwSize = sizeof(me);
    if (Module32First(snap, &me)) {
        do {
            int in_game = me.szExePath[0] && _strnicmp(me.szExePath, g_dir, dl) == 0;
            int overlay = me.szModule[0] && (strstr(me.szModule, "verlay") != NULL ||
                                             !lstrcmpiA(me.szModule, "d3d9.dll") ||
                                             !lstrcmpiA(me.szModule, "dxgi.dll") ||
                                             !lstrcmpiA(me.szModule, "dinput8.dll"));
            if (!in_game && !overlay) continue;
            if (shown >= 80) break;
            _snprintf(b, sizeof(b), "mod: %s base=0x%llX size=%lu\r\n", me.szModule,
                      (unsigned long long)(DWORD_PTR)me.modBaseAddr, (unsigned long)me.modBaseSize);
            crash_ws(h, b);
            shown++;
        } while (Module32Next(snap, &me));
    }
    CloseHandle(snap);
}

/* ③ bin 目录里的 .asi 列表（只列文件名和大小，只读） */
static void crash_asis(HANDLE h)
{
    WIN32_FIND_DATAA fd;
    HANDLE f;
    char pat[MAX_PATH], b[MAX_PATH + 96];

    _snprintf(pat, sizeof(pat), "%s\\*.asi", g_dir);
    f = FindFirstFileA(pat, &fd);
    if (f == INVALID_HANDLE_VALUE) { crash_ws(h, "asi: (none)\r\n"); return; }
    do {
        _snprintf(b, sizeof(b), "asi: %s %lu bytes\r\n", fd.cFileName,
                  (unsigned long)(((ULONGLONG)fd.nFileSizeHigh << 32) | fd.nFileSizeLow));
        crash_ws(h, b);
    } while (FindNextFileA(f, &fd));
    FindClose(f);
}

/* 沿栈往上扫，取落在可执行模块里的返回地址，最多 32 层（不要符号也能定位） */
static void crash_stack(HANDLE h, CONTEXT* c)
{
    DWORD_PTR* sp;
    int i, shown = 0;
    DWORD_PTR last = 0;

    if (!c) return;
    sp = (DWORD_PTR*)c->Rsp;
    __try {
        for (i = 0; i < 4096 && shown < 32; i++) {
            DWORD_PTR v = sp[i];
            MEMORY_BASIC_INFORMATION mbi;
            HMODULE hm = NULL;
            if (v < 0x10000 || v == last) continue;
            if (!GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                    GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                    (LPCSTR)v, &hm) || !hm) continue;
            if (VirtualQuery((LPCVOID)v, &mbi, sizeof(mbi)) != sizeof(mbi)) continue;
            if (!(mbi.Protect & (PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE |
                                 PAGE_EXECUTE_WRITECOPY))) continue;
            crash_wmod(h, "stk: ", v);
            last = v;
            shown++;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        crash_ws(h, "stk: (stack scan aborted)\r\n");
    }
}

/* ---------------- v3.4: 已知退出崩溃降噪 / known exit crash ----------------
 * 现象（2026-11 实测，见自审清单）：Risen 在**关闭窗口之后**、引擎析构阶段，会在
 * SharedBase.dll+0x7CAA9 里把代码地址当对象指针用而崩。它发生在我们的 DllMain detach
 * 之后，和插件、汉化 pak、AVS 都无关（换第三方翻译 pak 同样复现；RCP 未加载时同样复现）。
 * 处理：退出期 + 故障落在游戏自己的引擎模块 -> **只在主日志留一行**，不生成任何详情文件。
 * 其它任何崩溃一律追加完整记录到 RCP_RisenConsolePlus_crash.log。
 */
static void addr_label(char* out, size_t cap, DWORD_PTR a)
{
    HMODULE hm = NULL;
    char full[MAX_PATH];
    char* slash;

    if (a && GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                    GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                (LPCSTR)a, &hm) && hm) {
        if (GetModuleFileNameA(hm, full, MAX_PATH)) {
            slash = strrchr(full, '\\');
            _snprintf(out, cap, "%s+0x%llX", slash ? slash + 1 : full,
                      (unsigned long long)(a - (DWORD_PTR)hm));
            return;
        }
    }
    _snprintf(out, cap, "(not in a module) 0x%llX", (unsigned long long)a);
}

/* 白名单本身（纯函数，可离线单测）：只有这 6 个是"游戏自己的引擎模块"。 */
static int is_engine_name(const char* base)
{
    static const char* kMods[] = {
        "Risen.exe", "SharedBase.dll", "Engine.dll",
        "Game.dll", "Script.dll", "Script_Game.dll"
    };
    int i;

    if (!base || !base[0]) return 0;
    for (i = 0; i < (int)(sizeof(kMods) / sizeof(kMods[0])); i++)
        if (!lstrcmpiA(base, kMods[i])) return 1;
    return 0;
}

/* 故障地址是否落在"游戏自己的引擎模块"里。
 * 用白名单而不是"目录里任何 dll"：这样第三方 asi（AVS、字体缩放…）在退出期崩了，
 * 依然走完整记录，不会被当成已知噪声吞掉。 */
static int is_engine_module(DWORD_PTR a)
{
    HMODULE hm = NULL;
    char full[MAX_PATH];
    char* slash;

    if (!a) return 0;
    if (!GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            (LPCSTR)a, &hm) || !hm) return 0;
    if (!GetModuleFileNameA(hm, full, MAX_PATH)) return 0;
    slash = strrchr(full, '\\');
    return is_engine_name(slash ? slash + 1 : full);
}

/* v3.6.1: 退出期还会崩在系统模块里（2026-11-21 23:32 实测 ntdll.dll+0x1A12D，
 * 发生在窗口消失 71 ms 后、钩子已摘、线程正在被收）。这类只可能是"进程正在拆"的噪声，
 * 与 is_engine_name 一样只在退出期生效，正常游戏里崩在 ntdll 仍然照旧写完整记录。 */
static int is_system_teardown_name(const char* base)
{
    static const char* kMods[] = {
        "ntdll.dll", "KERNELBASE.dll", "kernel32.dll",
        "ucrtbase.dll", "msvcrt.dll", "RPCRT4.dll"
    };
    int i;

    if (!base || !base[0]) return 0;
    for (i = 0; i < (int)(sizeof(kMods) / sizeof(kMods[0])); i++)
        if (!lstrcmpiA(base, kMods[i])) return 1;
    return 0;
}

/* 故障地址是否落在"退出期系统模块"里（与 is_engine_module 同构） */
static int is_teardown_module(DWORD_PTR a)
{
    HMODULE hm = NULL;
    char full[MAX_PATH];
    char* slash;

    if (!a) return 0;
    if (!GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            (LPCSTR)a, &hm) || !hm) return 0;
    if (!GetModuleFileNameA(hm, full, MAX_PATH)) return 0;
    slash = strrchr(full, '\\');
    return is_system_teardown_name(slash ? slash + 1 : full);
}

static void crash_known_exit(EXCEPTION_POINTERS* ep, const char* how, const char* where)
{
    char mod[160];

    addr_label(mod, sizeof(mod), (DWORD_PTR)ep->ExceptionRecord->ExceptionAddress);
    log_raw_line("crash: known exit crash (%s) during shutdown (%s, addr class %s; no file written)",
                 mod, how, where);
}

static LONG WINAPI crash_filter(EXCEPTION_POINTERS* ep)
{
    HANDLE h;
    char b[400];
    SYSTEMTIME st;

    /* v3.4: 防重入 —— 写崩溃日志时自己再崩，不要无限递归 */
    if (InterlockedExchange(&g_crash_entered, 1))
        return g_prev_filter ? g_prev_filter(ep) : EXCEPTION_CONTINUE_SEARCH;
    InterlockedExchange(&g_crashed, 1);
    /* v3.8.1: 退出期降噪挪到"抢归属"**之前** —— 退出期只写一行说明、不写 crash 文件，
     * 先抢归属却什么都不写，等于把对端（AVS）也一起锁死一局。
     * 判据只看退出状态：本 DLL 已 detach（g_exiting）或游戏窗口已消失（g_shutdown）。
     * v3.4~v3.8 还要求"故障地址落在引擎/系统模块里"，2026-11-27 实测 AVS 那侧退出时
     * 崩在 0xB（野地址，不属于任何模块）→ 判据不成立，照样写了一份 crash。
     * 地址天生不是可靠判据（野指针 / 已释放跳板 / 跳进无模块区域都落不进模块表），
     * 所以地址只作为信息打进那一行日志（engine / system / other），不再当门。 */
    if (g_crash_log && g_dir[0] && ep && ep->ExceptionRecord && (g_exiting || g_shutdown)) {
        DWORD_PTR fa = (DWORD_PTR)ep->ExceptionRecord->ExceptionAddress;
        crash_known_exit(ep, g_exiting ? "dll detach" : "window gone",
                         is_engine_module(fa) ? "engine" : is_teardown_module(fa) ? "system" : "other");
        return g_prev_filter ? g_prev_filter(ep) : EXCEPTION_CONTINUE_SEARCH;
    }
    /* v3.4: 先抢"谁负责写"。抢不到说明对端（唯一在线的那个）已经在写了，别写第二份。
     * 只在"我们真会写文本"时才抢：CrashLog=0 或目录还没定位就去抢，会白白占住归属，
     * 让本来会写的 AVS 也放弃，结果谁都没写。 */
    if (g_crash_log && g_dir[0] && !rcpBusClaim(RCP_ID_RCP))
        return g_prev_filter ? g_prev_filter(ep) : EXCEPTION_CONTINUE_SEARCH;
    /* g_dir 还没设好就崩（启动最初 1 秒内）：宁可不写，也不能把文件写到盘根去 */
    if (g_crash_log && g_dir[0]) {
        char mod[160];
        /* v3.4 热修：两件事都"先写进缓存、最后再 flush"。
         * 以前主日志这行带 FlushFileBuffers（要等盘），退出期崩溃时二十几毫秒就被进程收掉，
         * 结果主日志有这行、崩溃文件一个字没写（S8b 实测两次）；把它挪到最后又会反过来丢这行。
         * 现在：先算模块名 → 主日志快写一行（不 flush）→ 打开崩溃文件写报头并 flush → 余下内容 → 收尾统一 flush。 */
        addr_label(mod, sizeof(mod), (ep && ep->ExceptionRecord)
                   ? (DWORD_PTR)ep->ExceptionRecord->ExceptionAddress : 0);
        log_raw_line_quick("crash: unexpected crash (%s) -> RCP_RisenConsolePlus_crash.log", mod);
        h = diag_open();
        if (h != INVALID_HANDLE_VALUE) {
            GetLocalTime(&st);
            _snprintf(b, sizeof(b),
                      "\r\n=== crash ===\r\n"
                      "time: %04d-%02d-%02d %02d:%02d:%02d.%03d\r\n"
                      "plugin: %s\r\n"
                      "dir: <game>\r\n",
                      st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond, st.wMilliseconds,
                      RCP_VERSION);
            crash_ws(h, b);
            FlushFileBuffers(h);          /* 报头先落盘，后面卡住也不算白跑 */
        }
        if (h != INVALID_HANDLE_VALUE) {
            if (ep && ep->ExceptionRecord) {
                _snprintf(b, sizeof(b), "exception: code=0x%08lX flags=0x%lX thread=%lu\r\n",
                          (unsigned long)ep->ExceptionRecord->ExceptionCode,
                          (unsigned long)ep->ExceptionRecord->ExceptionFlags,
                          (unsigned long)GetCurrentThreadId());
                crash_ws(h, b);
                crash_wmod(h, "fault: ", (DWORD_PTR)ep->ExceptionRecord->ExceptionAddress);
                {
                    int i, n = (int)ep->ExceptionRecord->NumberParameters;
                    if (n > 4) n = 4;
                    for (i = 0; i < n; i++)
                        crash_whex(h, "param: ", (DWORD_PTR)ep->ExceptionRecord->ExceptionInformation[i]);
                }
                if (ep->ContextRecord) {
                    CONTEXT* c = ep->ContextRecord;
                    _snprintf(b, sizeof(b), "ctx: rip=0x%llX rsp=0x%llX rbp=0x%llX\r\n",
                              (unsigned long long)c->Rip, (unsigned long long)c->Rsp,
                              (unsigned long long)c->Rbp);
                    crash_ws(h, b);
                    crash_stack(h, c);
                }
            }
            crash_ws(h, "--- state ---\r\n");
            _snprintf(b, sizeof(b), "state: active=%ld dev=%ld console=%ld hotkeys=%d toggle=%d hook=%p\r\n",
                      (long)g_active, (long)g_dev_cached, (long)g_console_visible, g_bh_n,
                      g_toggle_live, (void*)g_cap_hook);
            crash_ws(h, b);
            {
                char peer[220];
                bus_peer_line(peer, sizeof(peer));
                _snprintf(b, sizeof(b), "peer: %s\r\n", peer);
                crash_ws(h, b);
            }
            FlushFileBuffers(h);              /* 核心信息（异常+栈）先落盘，后面出错也不丢 */
            __try {
                crash_env(h);
                crash_gpu(h);
                crash_gamever(h);
                crash_modules(h);
                crash_asis(h);
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                crash_ws(h, "env: (environment block failed)\r\n");
            }
            FlushFileBuffers(h);
            CloseHandle(h);
        }
        /* 能走到这里就把主日志那行也落盘；走不到也无所谓，数据已在缓存里 */
        if (g_log != INVALID_HANDLE_VALUE) FlushFileBuffers(g_log);
    }
    if (g_crash_dump && g_fn_mdwrite) {
        char dmp[MAX_PATH];
        HANDLE dh;
        _snprintf(dmp, sizeof(dmp), "%s\\RCP_RisenConsolePlus_crash.dmp", g_dir);
        dh = CreateFileA(dmp, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
        if (dh != INVALID_HANDLE_VALUE) {
            g_fn_mdwrite(GetCurrentProcess(), GetCurrentProcessId(), dh, 0 /* MiniDumpNormal */,
                         ep, NULL, NULL);
            CloseHandle(dh);
        }
    }
    if (g_prev_filter) return g_prev_filter(ep);
    return EXCEPTION_CONTINUE_SEARCH;
}

static void crash_install(void)
{
    LPTOP_LEVEL_EXCEPTION_FILTER old;
    if (!g_crash_log && !g_crash_dump) return;
    old = SetUnhandledExceptionFilter(crash_filter);
    if (old != crash_filter && old) g_prev_filter = old;
}

static void crash_preload(void)
{
    g_ver_dll = LoadLibraryA("version.dll");
    if (g_ver_dll) {
        g_fn_vsize = (DWORD (WINAPI *)(LPCSTR, LPDWORD))GetProcAddress(g_ver_dll, "GetFileVersionInfoSizeA");
        g_fn_vinfo = (BOOL (WINAPI *)(LPCSTR, DWORD, DWORD, LPVOID))GetProcAddress(g_ver_dll, "GetFileVersionInfoA");
        g_fn_vquery = (BOOL (WINAPI *)(LPVOID, LPCSTR, LPVOID*, PUINT))GetProcAddress(g_ver_dll, "VerQueryValueA");
    }
    if (g_crash_dump) {
        g_dbg_dll = LoadLibraryA("dbghelp.dll");
        if (g_dbg_dll)
            g_fn_mdwrite = (BOOL (WINAPI *)(HANDLE, DWORD, HANDLE, int, void*, void*, void*))
                GetProcAddress(g_dbg_dll, "MiniDumpWriteDump");
    }
}

/* ---------------- engine exports / 引擎导出 ---------------- */
typedef void* (__cdecl *fn_getinst)(void);
typedef void  (__cdecl *fn_setadv)(void*, unsigned char);
typedef unsigned char (__cdecl *fn_isadv)(void*);
typedef void* (__cdecl *fn_getcon)(void*);
typedef unsigned char (__cdecl *fn_isvis)(void*);

typedef void* (__cdecl *fn_sessinst)(void);
typedef void  (__cdecl *fn_sesssetadv)(void*, unsigned char);
typedef unsigned char (__cdecl *fn_sessisadv)(void*);

static fn_getinst g_getinst = NULL;
static fn_setadv  g_setadv = NULL;
static fn_isadv   g_isadv = NULL;
static fn_getcon  g_getcon = NULL;
static fn_isvis   g_isvis = NULL;

static fn_sessinst   g_sessinst = NULL;
static fn_sesssetadv g_sesssetadv = NULL;
static fn_sessisadv  g_sessisadv = NULL;

/* SEH guards: return NULL / -1 instead of crashing the game. */
static void* safe_getinst(void)
{
    void* r = NULL;
    if (!g_getinst) return NULL;
    __try { r = g_getinst(); }
    __except (EXCEPTION_EXECUTE_HANDLER) { r = NULL; }
    return r;
}

static void* safe_getcon(void* app)
{
    void* r = NULL;
    if (!g_getcon || !app) return NULL;
    __try { r = g_getcon(app); }
    __except (EXCEPTION_EXECUTE_HANDLER) { r = NULL; }
    return r;
}

static int safe_isadv(void* app)
{
    unsigned char r = 0;
    if (!g_isadv || !app) return -1;
    __try { r = g_isadv(app); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return -1; }
    return r ? 1 : 0;
}

static int safe_setadv(void* app, int on)
{
    if (!g_setadv || !app) return -1;
    __try { g_setadv(app, (unsigned char)(on ? 1 : 0)); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return -1; }
    return 0;
}

static int safe_isvis(void* con)
{
    unsigned char r = 0;
    if (!g_isvis || !con) return -1;
    __try { r = g_isvis(con); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return -1; }
    return r ? 1 : 0;
}

static void* safe_sessinst(void)
{
    void* r = NULL;
    if (!g_sessinst) return NULL;
    __try { r = g_sessinst(); }
    __except (EXCEPTION_EXECUTE_HANDLER) { r = NULL; }
    return r;
}

static int safe_sessisadv(void* sess)
{
    unsigned char r = 0;
    if (!g_sessisadv || !sess) return -1;
    __try { r = g_sessisadv(sess); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return -1; }
    return r ? 1 : 0;
}

static int safe_sesssetadv(void* sess, int on)
{
    if (!g_sesssetadv || !sess) return -1;
    __try { g_sesssetadv(sess, (unsigned char)(on ? 1 : 0)); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return -1; }
    return 0;
}

/* ---------------- v2.9: Bethesda 兼容层（tcl / tfc） ----------------
 * 只走引擎，不注入按键：Risen 用 DirectInput 独占读设备，注入的键未必进得去（v1.9 已实证
 * 低级键盘钩子看不到游戏按键）。引擎侧全是导出函数，拿得到 gCCameraAdmin 实例就能直接调。
 */
typedef void* (*fn_getcam)(void);
typedef void      (*fn_togff)(void*);
typedef unsigned char (*fn_isext)(void*);
typedef void      (*fn_conhide)(void*);

static int      g_map_on = 1;         /* v3.7 MapRCP：RCP_MAP.txt 别名层 */
/* v3.0: 传送那一下发哪种扫描码。探针实测物理 PageUp 的扫描码是 0x49，游戏丢掉扩展位后
   认成 NUM_9；但"绑定写成 PAGE_UP 时能不能被物理 PageUp 触发"没测过。
   0 = 只发带扩展位的（物理 PageUp 的样子）
   1 = 只发不带扩展位的（NUM_9 的样子）
   2 = 两种都发（默认；传送是幂等的，多按一次只是再传一次同一个位置） */
static int      g_tele_variant = 2;   /* TeleportKeyVariant */
static fn_getcam g_getcam = NULL;
static fn_togff  g_togff = NULL;
static fn_isext  g_isext = NULL;
static fn_conhide g_conhide = NULL;
static void*     g_cam_vtbl = NULL;
/* Script_Game.dll 里"取相机模块"的辅助函数（反汇编得出；换游戏版本会变，用字节校验兜住） */
#define CAM_GETTER_RVA 0xEA640

/* ---------------- v3.8: 版本识别 + 相机入口兜底 ----------------
 * publicbeta 重编译了 Engine / Game / Script_Game（Script / SharedBase 也重编，但 RCP 不用它们的内部地址），
 * 导出名一个没少、只有 RVA 变，所以 RCP 按名字取地址的部分不受影响。
 * 唯一写死的是上面那个非导出函数。2026-11-27 用反汇编逐条核对：
 *   公开版与 publicbeta 都在 0xEA640，序言 sub rsp,0x38 与整段指令一致，
 *   只有两处 call 目标整体挪了（0x1dc618→0x1dc678、0x1f8238→0x1f8298），语义不变。
 * 因此仍先试 RVA，对不上再按 23 字节特征扫 .text，都失败就记日志不装 tcl（失败方向保持"不接管"）。
 */
#define TS_STABLE_ENGINE 0x63CA945D
#define TS_STABLE_GAME   0x63C9AFF6
#define TS_STABLE_SG     0x63CAA92C
#define TS_BETA_ENGINE   0x63DBD4A5
#define TS_BETA_GAME     0x63DBD527
#define TS_BETA_SG       0x63DCF9B5

static int   g_layout = 0;            /* 0=unknown 1=stable 2=publicbeta */
static DWORD g_ts_engine = 0, g_ts_game = 0, g_ts_sg = 0;
static int   g_cam_from = 0;          /* 0=未解析 1=RVA 命中 2=特征扫描命中 */
static int   g_cam_scanned = 0;       /* 特征扫描只做一次（失败也不每次 tcl 重扫 2 MB） */

static const char* layout_name(void)
{
    return g_layout == 1 ? "stable" : (g_layout == 2 ? "publicbeta" : "unknown");
}

/* 纯判定，离线可测：三个 TimeDateStamp -> 布局。
 * Engine+Game 足以定分支；Script_Game 可能还没加载（主菜单/未读档），此时 ts=0 不降级。 */
static int layout_from_ts(DWORD te, DWORD tg, DWORD ts)
{
    if (te == TS_STABLE_ENGINE && tg == TS_STABLE_GAME && (ts == TS_STABLE_SG || ts == 0)) return 1;
    if (te == TS_BETA_ENGINE && tg == TS_BETA_GAME && (ts == TS_BETA_SG || ts == 0)) return 2;
    return 0;
}

/* 读模块 PE 头里的 TimeDateStamp（失败给 0） */
static DWORD module_timestamp(HMODULE h)
{
    const unsigned char* b = (const unsigned char*)h;
    const IMAGE_DOS_HEADER* dos;
    const IMAGE_NT_HEADERS* nt;

    if (!h) return 0;
    dos = (const IMAGE_DOS_HEADER*)b;
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return 0;
    nt = (const IMAGE_NT_HEADERS*)(b + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return 0;
    return nt->FileHeader.TimeDateStamp;
}

/* 模块第一个可执行节（.text）的基址与大小 */
static const unsigned char* module_text(HMODULE h, size_t* size)
{
    const unsigned char* b = (const unsigned char*)h;
    const IMAGE_DOS_HEADER* dos;
    const IMAGE_NT_HEADERS* nt;
    const IMAGE_SECTION_HEADER* sec;
    int i, n;

    if (!h || !size) return NULL;
    dos = (const IMAGE_DOS_HEADER*)b;
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return NULL;
    nt = (const IMAGE_NT_HEADERS*)(b + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return NULL;
    sec = IMAGE_FIRST_SECTION(nt);
    n = nt->FileHeader.NumberOfSections;
    for (i = 0; i < n; i++) {
        if (sec[i].Characteristics & IMAGE_SCN_MEM_EXECUTE) {
            *size = sec[i].Misc.VirtualSize;
            return b + sec[i].VirtualAddress;
        }
    }
    return NULL;
}

/* 相机入口的 23 字节特征（两版一致；RIP 相对位移与 jne 距离用通配，换版本也不会因挪位失配）
 *   48 83 EC 38             sub  rsp,0x38
 *   FF 15 ?? ?? ?? ??       call qword ptr [rip+disp]   （IAT：IsInAdvancedTestMode）
 *   3C 01                   cmp  al,1
 *   75 ??                   jne  ...
 *   65 48 8B 04 25 58 00 00 00   mov  rax, qword ptr gs:[0x58]  （TEB）
 */
#define CAM_SIG_LEN 23

static int cam_sig_ok(const unsigned char* p)
{
    if (!p) return 0;
    return p[0] == 0x48 && p[1] == 0x83 && p[2] == 0xEC && p[3] == 0x38 &&
           p[4] == 0xFF && p[5] == 0x15 &&
           p[10] == 0x3C && p[11] == 0x01 && p[12] == 0x75 &&
           p[14] == 0x65 && p[15] == 0x48 && p[16] == 0x8B && p[17] == 0x04 &&
           p[18] == 0x25 && p[19] == 0x58 && p[20] == 0x00 && p[21] == 0x00 && p[22] == 0x00;
}

/* 在 .text 里扫特征，返回首个命中；hits 带回总命中数（>1 视为不确定，不用） */
static const unsigned char* cam_scan(const unsigned char* text, size_t size, int* hits)
{
    size_t i;
    const unsigned char* first = NULL;
    int n = 0;

    if (hits) *hits = 0;
    if (!text) return NULL;
    for (i = 0; i + CAM_SIG_LEN <= size; i++) {
        if (text[i] == 0x48 && text[i + 1] == 0x83 && cam_sig_ok(text + i)) {
            if (!n) first = text + i;
            n++;
            if (hits && n > 1) break;          /* 够说明"不唯一"了，不必扫完 */
        }
    }
    if (hits) *hits = n;
    return first;
}

static void detect_layout(void)
{
    g_ts_engine = module_timestamp(GetModuleHandleA("Engine.dll"));
    g_ts_game   = module_timestamp(GetModuleHandleA("Game.dll"));
    g_ts_sg     = module_timestamp(GetModuleHandleA("Script_Game.dll"));
    g_layout    = layout_from_ts(g_ts_engine, g_ts_game, g_ts_sg);
}

static void log_layout(void)
{
    char path[MAX_PATH], sp[MAX_PATH];
    HMODULE hs = GetModuleHandleA("Script_Game.dll");

    detect_layout();
    sp[0] = 0;
    if (hs && GetModuleFileNameA(hs, path, sizeof(path))) scrub_path(path, sp, sizeof(sp));
    if (!sp[0]) lstrcpynA(sp, "(Script_Game.dll not loaded)", sizeof(sp));
    logf_("layout: %s (Engine ts=%08X Game ts=%08X Script_Game ts=%08X, module=%s)",
          layout_name(), (unsigned)g_ts_engine, (unsigned)g_ts_game, (unsigned)g_ts_sg, sp);
}

static int resolve_core(void)
{
    HMODULE he, hg;
    if ((g_getinst && g_setadv && g_isadv) || (g_sessinst && g_sesssetadv && g_sessisadv))
        return 1;

    he = GetModuleHandleA("Engine.dll");
    if (he) {
        if (!g_getinst) g_getinst = (fn_getinst)GetProcAddress(he, "?GetInstance@eCApplication@@SAAEAV1@XZ");
        if (!g_setadv)  g_setadv  = (fn_setadv)GetProcAddress(he, "?SetAdvancedTestMode@eCApplication@@QEAAX_N@Z");
        if (!g_isadv)   g_isadv   = (fn_isadv)GetProcAddress(he, "?IsInAdvancedTestMode@eCApplication@@QEBA_NXZ");
        if (!g_getcon)  g_getcon  = (fn_getcon)GetProcAddress(he, "?GetConsole2@eCApplication@@QEAAAEAVeCConsole2@@XZ");
    }
    hg = GetModuleHandleA("Game.dll");
    if (hg) {
        if (!g_sessinst)   g_sessinst   = (fn_sessinst)GetProcAddress(hg, "?GetInstance@gCSession@@SAAEAV1@XZ");
        if (!g_sesssetadv) g_sesssetadv = (fn_sesssetadv)GetProcAddress(hg, "?SetAdvancedTestMode@gCSession@@QEAAX_N@Z");
        if (!g_sessisadv)  g_sessisadv  = (fn_sessisadv)GetProcAddress(hg, "?IsInAdvancedTestMode@gCSession@@QEBA_NXZ");
    }
    return ((g_getinst && g_setadv && g_isadv) || (g_sessinst && g_sesssetadv && g_sessisadv)) ? 1 : 0;
}

static int resolve_console(void)
{
    HMODULE he;
    if (!resolve_core()) return 0;
    if (g_isvis && g_getcon) return 1;
    he = GetModuleHandleA("Engine.dll");
    if (!he) return 0;
    if (!g_isvis) g_isvis = (fn_isvis)GetProcAddress(he, "?IsVisible@eCConsole2@@QEBA_NXZ");
    if (!g_conhide) g_conhide = (fn_conhide)GetProcAddress(he, "?Hide@eCConsole2@@QEAAXXZ");
    return (g_isvis && g_getcon) ? 1 : 0;
}

/* v2.9: 相机入口。全部失败都只是"这条命令不接管"，绝不乱调。 */
static int resolve_camera(void)
{
    HMODULE hg, hs;

    if (g_getcam && g_togff && g_isext && g_cam_vtbl) return 1;
    hg = GetModuleHandleA("Game.dll");
    hs = GetModuleHandleA("Script_Game.dll");
    if (!hg || !hs) {
        logf_("tcl: module missing (Game.dll=%p Script_Game.dll=%p)", (void*)hg, (void*)hs);
        return 0;
    }
    if (!g_togff) g_togff = (fn_togff)GetProcAddress(hg, "?OnToggleFreeFlyCam@gCCameraAdmin@@QEAAXXZ");
    if (!g_isext) g_isext = (fn_isext)GetProcAddress(hg, "?IsExternalCamera@gCCameraAdmin@@QEAA_NXZ");
    if (!g_cam_vtbl) g_cam_vtbl = (void*)GetProcAddress(hg, "??_7gCCameraAdmin@@6B@");
    if (!g_getcam) {
        const unsigned char* p = (const unsigned char*)hs + CAM_GETTER_RVA;
        if (!g_ts_engine) detect_layout();
        if (cam_sig_ok(p)) {
            g_getcam = (fn_getcam)p;
            g_cam_from = 1;
        } else if (!g_cam_scanned) {
            size_t sz = 0;
            const unsigned char* text = module_text(hs, &sz);
            int hits = 0;
            const unsigned char* f = cam_scan(text, sz, &hits);
            g_cam_scanned = 1;                 /* 扫一次就够；失败也不每次 tcl 都重扫 2 MB */
            if (f && hits == 1) {
                g_getcam = (fn_getcam)f;
                g_cam_from = 2;
                logf_("tcl: camera getter moved off +0x%X (layout=%s) -> signature scan hit +0x%X",
                      CAM_GETTER_RVA, layout_name(),
                      (unsigned)(size_t)(f - (const unsigned char*)hs));
            } else {
                logf_("tcl: camera getter not found (layout=%s, +0x%X starts %02X %02X %02X %02X, scan hits=%d, text=%p) -> tcl disabled",
                      layout_name(), CAM_GETTER_RVA, p[0], p[1], p[2], p[3], hits, (void*)text);
            }
        }
    }
    if (!g_togff) logf_("tcl: GetProcAddress OnToggleFreeFlyCam failed");
    if (!g_isext) logf_("tcl: GetProcAddress IsExternalCamera failed");
    if (!g_cam_vtbl) logf_("tcl: GetProcAddress gCCameraAdmin vtable failed");
    return (g_getcam && g_togff && g_isext) ? 1 : 0;
}

/* 拿实例 + 验明正身（vtable 必须等于导出的 ??_7gCCameraAdmin@@6B@） */
static void* cam_admin(void)
{
    void* cam = NULL;
    void* vt = NULL;

    if (!resolve_camera()) return NULL;
    __try { cam = g_getcam(); }
    __except (EXCEPTION_EXECUTE_HANDLER) { cam = NULL; }
    if (!cam) { logf_("tcl: camera admin NULL (game not initialised?)"); return NULL; }
    if (g_cam_vtbl) {
        __try { vt = *(void**)cam; }
        __except (EXCEPTION_EXECUTE_HANDLER) { vt = NULL; }
        if (vt != g_cam_vtbl) {
            logf_("tcl: vtable mismatch (got %p want %p) -> refuse to call", vt, g_cam_vtbl);
            return NULL;
        }
    }
    return cam;
}

static int safe_isext(void* cam)
{
    unsigned char r = 0;
    if (!g_isext || !cam) return -1;
    __try { r = g_isext(cam); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return -1; }
    return r ? 1 : 0;
}

static int safe_togff(void* cam)
{
    if (!g_togff || !cam) return -1;
    __try { g_togff(cam); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return -1; }
    return 0;
}

static int hide_console(void)
{
    void* app, *con;

    if (!resolve_console()) return 0;
    app = safe_getinst();
    if (!app) return 0;
    con = safe_getcon(app);
    if (!con) return 0;
    if (!g_conhide) { logf_("tcl: eCConsole2::Hide not found"); return 0; }
    __try { g_conhide(con); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return 0; }
    return 1;
}

/* ---------------- ini / 配置读取 ---------------- */
/* v3.9.2: ini 母本 = 用户 2026-12-02 定稿的那份（15 键，5,033 B / 5353C0E6…）逐字原文。
 * v3.8.5–v3.9.1 期间这里被塞成了 16 / 17 键（MuteMarginMs、KeyDelayMs 写进了模板），
 * 2026-12-04 用户要求退回：这两个键只做代码默认值（5 / 1），玩家想改再自己写进 ini。
 * 段名只给人看，键放哪一段都认（第一次出现为准）。
 * 删掉 ini 时 ensure_ini() 按这份重建，重建结果与 编译\_ini_母本_20261202.ini 逐字节相同。
 * 规则（插件 AGENTS 5.2）：ini 只能由这里反解生成，不手写第二份母本。 */
static const char* DEFAULT_INI =
    "; Risen Console Plus（RCP）控制台优化\r\n"
    "; 改完保存，最迟 1 秒内生效，不用重启游戏。\r\n"
    "; Risen Console Plus (RCP) - console improvements for Risen.\r\n"
    "; Save the file; changes apply within a second, no restart.\r\n"
    "\r\n"
    "; 排查用的功能放在最后。\r\n"
    "; Troubleshooting functions are at the end.\r\n"
    "\r\n"
    "\r\n"
    "; ==================== 常用 / everyday ====================\r\n"
    "[General]\r\n"
    "\r\n"
    "; 开发者模式开关键。默认是+/=键。\r\n"
    "; 可写键名或VK数值（如 0xBB / 187），可加Ctrl/Alt/Shift前缀；None=关闭快捷键。\r\n"
    "; Toggle developer mode. Default: the +/= key.\r\n"
    "; You can use a key name or a VK number (for example 0xBB / 187); Ctrl/Alt/Shift prefixes are allowed. None = disable the key.\r\n"
    "ToggleKey=OEM_PLUS\r\n"
    "\r\n"
    "\r\n"
    "; 启动时自动开开发者模式：0 = 不自动，1 = 自动。\r\n"
    "; Auto-enable developer mode on startup: 0 = off, 1 = on.\r\n"
    "EnableOnStart=0\r\n"
    "\r\n"
    "\r\n"
    "; 切换开发者模式时响一声：0 = 不响，1 = 响。\r\n"
    "; Beep when toggling developer mode: 0 = off, 1 = on.\r\n"
    "Beep=1\r\n"
    "\r\n"
    "\r\n"
    "; 控制台粘贴键。默认 Ctrl+V。\r\n"
    "; 如果和游戏自己的 Ctrl+V 调试键冲突，改成别的组合，比如 Ctrl+Shift+V。\r\n"
    "; The paste key for the console. Default Ctrl+V.\r\n"
    "; If it conflicts with the game's own Ctrl+V debug key, use another combination such as Ctrl+Shift+V.\r\n"
    "PasteKey=Ctrl+V\r\n"
    "\r\n"
    "\r\n"
    "; 输入每个字的间隔（毫秒）。默认0。\r\n"
    "; 只有输入内容缺字时才往 1~20 调。\r\n"
    "; Delay between typed characters, in ms. Default 0.\r\n"
    "; Only raise it to 1-20 if input text loses characters.\r\n"
    "PasteDelayMs=0\r\n"
    "\r\n"
    "; 插件每次敲键之间的间隔（毫秒）。默认0。\r\n"
    "; 如果偶尔删不干净或漏字，就调到 1~20。\r\n"
    "; How long the plugin waits between the keys it sends, in ms. Default 0.\r\n"
    "; Raise it to 1-20 if text is occasionally not deleted completely.\r\n"
    "KeyDelayMs=0\r\n"
    "\r\n"
    "; ==================== 调试键拦截 / debug-key blocking ====================\r\n"
    "[DebugKeys]\r\n"
    "\r\n"
    "; 拦不拦游戏自带的调试快捷键：1 = 拦（默认，免得正常玩误触），0 = 不拦。\r\n"
    "; Block the game's own debug hotkeys: 1 = block (default; prevents accidental presses), 0 = do not block.\r\n"
    "BlockDebugKeys=1\r\n"
    "\r\n"
    "\r\n"
    "; 拦哪些组合。开发者模式开着时，这些组合键会被拦掉；建议把 Risen\\data\\ini\\ConfigDefault.xml 里的 debug 组合键换掉，免得影响正常游玩。\r\n"
    "; default = 拦截 ConfigDefault.xml 里的全部 debug 组合键；none = 一条都不拦。\r\n"
    "; 也可以直接写想拦截的按键组合；或在default上增减，前面写-就是放行，例如 default,-CTRL_L+V；\r\n"
    "; Combos to block. While developer mode is on, these combos are blocked. I recommend changing the debug keys in Risen\\data\\ini\\ConfigDefault.xml so they do not interfere with normal gameplay.\r\n"
    "; default = block all debug combos from ConfigDefault.xml; none = block nothing.\r\n"
    "; You can add combos you wanna block; or remove entries with '-' on default, the removed entries are allowed through, e.g. default,-CTRL_L+V;\r\n"
    "BlockList=default,-CTRL_L+A,-CTRL_L+S,-CTRL_L+V,-F2\r\n"
    "\r\n"
    "\r\n"
    "; ==================== 命令纠错 / command auto-correct ====================\r\n"
    "[Commands]\r\n"
    "\r\n"
    "; 命令拼错时纠错的力度：\r\n"
    "; off    = 只认完全正确，不纠错；normal = 普通（默认）；strong = 更激进，可能把一条命令纠成另一条，慎用。\r\n"
    "; How aggressively to correct mistyped commands:\r\n"
    "; off = exact spelling only; normal = default; strong = more aggressive (may turn one command into another; use with care).\r\n"
    "FixTier=normal\r\n"
    "\r\n"
    "\r\n"
    "; ==================== 排查用（正常玩不用动） / troubleshooting ====================\r\n"
    "[Advanced]\r\n"
    "\r\n"
    "; 日志详细度：0 = 只记关键信息（默认）；1 = 全记（含逐键诊断、每次拦键等），排查时用。\r\n"
    "; Log detail level: 0 = important events only (default); 1 = everything (per-key diagnostics, every blocked key, etc.); use for troubleshooting.\r\n"
    "DebugLog=0\r\n"
    "\r\n"
    "\r\n"
    "; 崩溃时写文本日志：0 = 不写，1 = 写（默认）。\r\n"
    "; Write a text crash log: 0 = off, 1 = on (default).\r\n"
    "CrashLog=1\r\n"
    "\r\n"
    "\r\n"
    "; 崩溃时额外写内存转储：0 = 不写（默认）；1 = 写（每个dump文件几MB，要用专门工具看）。\r\n"
    "; Also write a memory dump when the game crashes: 0 = off (default); 1 = on (each dump can be several MB; needs a special tool to open).\r\n"
    "CrashDump=0\r\n"
    "\r\n"
    "\r\n"
    "; 卡死看门狗：0 = 关，1 = 开（默认）。卡住时会写一份现场快照。\r\n"
    "; Hang watchdog: 0 = off, 1 = on (default). Writes a snapshot of the game state when it freezes.\r\n"
    "HangWatch=1\r\n"
    "\r\n"
    "\r\n"
    "; 多久没响应算卡死（毫秒）。默认15000（15秒），可调3000~120000。\r\n"
    "; How long without a response counts as a freeze (ms). Default 15000 (15 seconds), range 3000-120000.\r\n"
    "HangReportMs=15000\r\n"
    "\r\n"
    "\r\n"
    "; 粘贴方式：unicode = 直接送字符（默认，推荐）；keys = 模拟按键（可能触发游戏调试键，只在 unicode 无效时使用）。\r\n"
    "; Paste mode: unicode = send characters directly (default, recommended); keys = simulate key presses (may trigger debug keys; use only if unicode does not work).\r\n"
    "PasteMode=unicode\r\n"
    "\r\n"
    "\r\n"
    "; 命令被游戏拒掉后，自动清空输入框：1 = 清（默认），0 = 不清。\r\n"
    "; Clear the input box after the game rejects a command: 1 = on (default), 0 = off.\r\n"
    "EraseRejected=1";

static void ensure_ini(void)
{
    HANDLE h;
    DWORD w;
    if (GetFileAttributesA(g_ini) != INVALID_FILE_ATTRIBUTES) return;
    h = CreateFileA(g_ini, GENERIC_WRITE, 0, NULL, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) return;
    WriteFile(h, DEFAULT_INI, (DWORD)strlen(DEFAULT_INI), &w, NULL);
    CloseHandle(h);
}

/* v3.8.7: 整份 ini 一次读进内存，按键名取值 —— 段名只是给人看的，放哪一段都认。
 * 规则：
 *   - 键名不分大小写；
 *   - 同一个键出现多次时**以第一次为准**（后面的忽略并计数，启动日志会写一行）；
 *   - 忽略空行、以 ; 或 # 开头的行、[段] 行；
 *   - 值取第一个 '=' 右边，去掉首尾空格/Tab。
 * 为什么不用 GetPrivateProfileInt：它只认指定段，玩家把键写到别的段（或文件末尾）就静默失效，
 * 这正是 v3.8.4–v3.8.6 的老毛病（[Advanced] 兜底只是一层补丁）。 */
#define INI_KEY_CAP   40
#define INI_VAL_CAP   600
#define INI_MAP_MAX   128
#define INI_FILE_CAP  (256 * 1024)

static char g_ini_dump[INI_FILE_CAP];                  /* 整份 ini 原文（静态，避免每次重载 malloc） */
static char g_ini_k[INI_MAP_MAX][INI_KEY_CAP];
static char g_ini_v[INI_MAP_MAX][INI_VAL_CAP];
static int  g_ini_n = 0;                               /* 读到的键数 */
static int  g_ini_dups = 0;                            /* 被忽略的重复键数 */

static void ini_trim(char* s)
{
    int n;
    char* p = s;
    while (*p == ' ' || *p == '\t') p++;
    if (p != s) memmove(s, p, strlen(p) + 1);
    n = (int)strlen(s);
    while (n > 0 && (s[n - 1] == ' ' || s[n - 1] == '\t' || s[n - 1] == '\r')) s[--n] = 0;
}

static int ini_map_find(const char* key)
{
    int i;
    for (i = 0; i < g_ini_n; i++)
        if (!lstrcmpiA(g_ini_k[i], key)) return i;
    return -1;
}

static void ini_map_load(void)
{
    HANDLE h;
    DWORD got = 0;
    char* p;

    g_ini_n = 0;
    g_ini_dups = 0;
    if (!g_ini[0]) return;
    h = CreateFileA(g_ini, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                    OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) return;
    if (!ReadFile(h, g_ini_dump, INI_FILE_CAP - 1, &got, NULL)) got = 0;
    CloseHandle(h);
    g_ini_dump[got] = 0;
    p = g_ini_dump;
    if ((unsigned char)p[0] == 0xEF && (unsigned char)p[1] == 0xBB && (unsigned char)p[2] == 0xBF) p += 3;
    while (*p) {
        char* line = p;
        char* eol;
        char* eq;

        while (*p && *p != '\n') p++;
        eol = p;
        if (*p == '\n') { *p = 0; p++; }
        if (eol > line && eol[-1] == '\r') eol[-1] = 0;   /* CRLF -> LF */
        ini_trim(line);
        if (!line[0] || line[0] == ';' || line[0] == '#' || line[0] == '[') continue;
        eq = strchr(line, '=');
        if (!eq) continue;
        *eq = 0;
        ini_trim(line);
        ini_trim(eq + 1);
        if (!line[0] || (int)strlen(line) >= INI_KEY_CAP) continue;
        if (g_ini_n >= INI_MAP_MAX) break;
        if (ini_map_find(line) >= 0) { g_ini_dups++; continue; }   /* 第一次出现的算数 */
        lstrcpynA(g_ini_k[g_ini_n], line, INI_KEY_CAP);
        lstrcpynA(g_ini_v[g_ini_n], eq + 1, INI_VAL_CAP);
        g_ini_n++;
    }
}

static int ini_int(const char* key, int def)
{
    int i = ini_map_find(key);
    return i >= 0 ? atoi(g_ini_v[i]) : def;
}

static void ini_str(const char* key, const char* def, char* out, DWORD cap)
{
    int i = ini_map_find(key);
    lstrcpynA(out, i >= 0 ? g_ini_v[i] : def, (int)cap);
}

static void load_config(void)
{
    ini_map_load();                              /* v3.8.7: 整份 ini 按键名读，段名只给人看 */
    logf_("ini: %d key(s) loaded, %d duplicate(s) ignored (section names are only for humans)",
          g_ini_n, g_ini_dups);
    ini_str("ToggleKey", "OEM_PLUS", g_toggle_key, sizeof(g_toggle_key));
    ini_str("PasteKey", "Ctrl+V", g_paste_key, sizeof(g_paste_key));
    ini_str("PasteMode", "unicode", g_paste_mode_buf, sizeof(g_paste_mode_buf));
    g_enable_on_start = ini_int("EnableOnStart", 0);
    g_paste_enabled   = ini_int("PasteEnabled", 1);
    g_beep            = ini_int("Beep", 1);
    g_log_enabled     = ini_int("Log", 1);
    g_paste_max       = ini_int("PasteMaxChars", 512);
    g_paste_delay     = ini_int("PasteDelayMs", 0);
    g_lang_guard      = ini_int("DisableImeInGame", 1);   
    g_erase_on        = ini_int("EraseRejected", 1);
    g_erase_delay     = ini_int("EraseDelayMs", 10);      
    g_block_keys      = ini_int("BlockDebugKeys", 1);
    g_block_dev_only  = ini_int("BlockOnlyInDevMode", 1);
    g_log_blocked     = ini_int("LogBlocked", 0);
    g_crash_log       = ini_int("CrashLog", 1);
    g_crash_dump      = ini_int("CrashDump", 0);
    g_hang_watch      = ini_int("HangWatch", 1);
    g_hang_ms         = ini_int("HangReportMs", 15000);
    g_hang_stack      = ini_int("HangStack", 1);
    g_hang_max        = ini_int("HangMaxReports", 3);
    g_hang_grace      = ini_int("HangGraceMs", 90000);
    g_bus_enabled     = ini_int("Bus", 1);
    g_frame_stall_ms  = ini_int("FrameStallMs", 6000);
    g_heartbeat_ms    = ini_int("HeartbeatMs", 0);
    ini_str("SnapshotKey", "None", g_snapshot_key, sizeof(g_snapshot_key));
    if (g_hang_ms < 3000) g_hang_ms = 3000;
    if (g_hang_ms > 120000) g_hang_ms = 120000;
    if (g_hang_max < 0) g_hang_max = 0;
    if (g_hang_max > 10) g_hang_max = 10;
    if (g_hang_grace < 0) g_hang_grace = 0;
    if (g_hang_grace > 600000) g_hang_grace = 600000;
    /* v3.5: 0 = off; otherwise 2 s .. 2 min / 10 min */
    if (g_frame_stall_ms < 0) g_frame_stall_ms = 0;
    if (g_frame_stall_ms > 120000) g_frame_stall_ms = 120000;
    if (g_frame_stall_ms > 0 && g_frame_stall_ms < 2000) g_frame_stall_ms = 2000;
    if (g_heartbeat_ms < 0) g_heartbeat_ms = 0;
    if (g_heartbeat_ms > 600000) g_heartbeat_ms = 600000;
    if (g_heartbeat_ms > 0 && g_heartbeat_ms < 2000) g_heartbeat_ms = 2000;
    ini_str("BlockList", "default", g_block_list, sizeof(g_block_list));
    ini_str("AllowList", "", g_allow_list, sizeof(g_allow_list));
    ini_str("BlockMode", "both", g_block_mode_buf, sizeof(g_block_mode_buf));
    ini_str("FocusMode", "auto", g_focus_mode_buf, sizeof(g_focus_mode_buf));
    g_diag_hook       = ini_int("DiagHook", 0);
    g_block_own       = ini_int("BlockOwnKeys", 0);
    g_focus_timeout   = ini_int("FocusTimeoutMs", 0);
    g_case_fix        = ini_int("FixCommandCase", 1);    g_case_delay      = ini_int("CaseFixDelayMs", 10);
    /* v3.6.4: FixTier=off|normal|strong（也认 0/1/2） */
    {
        char tier[24];
        ini_str("FixTier", "normal", tier, sizeof(tier));
        if (!lstrcmpiA(tier, "off") || !lstrcmpiA(tier, "0")) g_fix_tier = 0;
        else if (!lstrcmpiA(tier, "strong") || !lstrcmpiA(tier, "2")) g_fix_tier = 2;
        else g_fix_tier = 1;
    }
    ini_str("CaptureMode", "message", g_capture_mode_buf, sizeof(g_capture_mode_buf));
    g_capture_msg     = lstrcmpiA(g_capture_mode_buf, "poll") ? 1 : 0;
    g_map_on          = ini_int("MapRCP", 1);
    g_mute_margin_ms  = ini_int("MuteMarginMs", 5);    /* 默认 5 */
    g_console_flap_ms = ini_int("ConsoleFlapMs", 200); /* v3.8.8: 可见性去抖，0 = 关 */
    g_key_delay_ms    = ini_int("KeyDelayMs", KEY_DELAY_MS);   /* 单键注入间隔 */
    g_debug_log       = ini_int("DebugLog", 0);
    ini_str("TeleportKeyVariant", "a", g_tele_variant_buf, sizeof(g_tele_variant_buf));
    g_tele_hold       = ini_int("TeleportHoldMs", 120);
    if (g_case_fix) g_case_fix = 1;
    if (g_case_delay < 10) g_case_delay = 10;      /* v3.8.6: 下限 30 -> 10 */
    if (g_case_delay > 2000) g_case_delay = 2000;
    if (g_focus_timeout < 0) g_focus_timeout = 0;
    if (g_focus_timeout > 600000) g_focus_timeout = 600000;
    if (g_block_keys) g_block_keys = 1;
    if (!lstrcmpiA(g_block_mode_buf, "hook")) g_block_mode = 0;
    else if (!lstrcmpiA(g_block_mode_buf, "hotkey")) g_block_mode = 1;
    else g_block_mode = 2;
    if (!lstrcmpiA(g_focus_mode_buf, "always")) g_focus_mode = 1;
    else if (!lstrcmpiA(g_focus_mode_buf, "foreground")) g_focus_mode = 2;
    else g_focus_mode = 0;
    if (g_block_dev_only) g_block_dev_only = 1;
    if (g_log_blocked) g_log_blocked = 1;
    if (g_paste_max < 1) g_paste_max = 1;
    if (g_paste_max > 4096) g_paste_max = 4096;
    if (g_paste_delay < 0) g_paste_delay = 0;
    if (g_paste_delay > 200) g_paste_delay = 200;
    if (g_lang_guard) g_lang_guard = 1;          /* v3.6 S2c: 只认 0/1 */
    if (g_erase_on) g_erase_on = 1;              /* v3.6 S3: 只认 0/1 */
    if (g_erase_delay < 0) g_erase_delay = 0;
    if (g_erase_delay > 2000) g_erase_delay = 2000;
    g_paste_unicode = lstrcmpiA(g_paste_mode_buf, "keys") != 0;
    if (!lstrcmpiA(g_tele_variant_buf, "a")) g_tele_variant = 0;
    else if (!lstrcmpiA(g_tele_variant_buf, "b")) g_tele_variant = 1;
    else g_tele_variant = 2;
    if (g_tele_hold < 20) g_tele_hold = 20;
    if (g_tele_hold > 500) g_tele_hold = 500;
    if (g_mute_margin_ms < 0) g_mute_margin_ms = 0;        /* v3.8.5: 0..2000 */
    if (g_mute_margin_ms > 2000) g_mute_margin_ms = 2000;
    if (g_key_delay_ms < 0) g_key_delay_ms = 0;          /* v3.8.6: 0..50 */
    if (g_key_delay_ms > 50) g_key_delay_ms = 50;
    if (g_console_flap_ms < 0) g_console_flap_ms = 0;    /* v3.8.8: 0..2000 */
    if (g_console_flap_ms > 2000) g_console_flap_ms = 2000;
}

/* ---------------- key parsing / 按键解析 ---------------- */
static UINT g_hk_mods = 0;
static UINT g_hk_vk = 0;
static UINT g_pk_mods = 0;
static UINT g_pk_vk = 0;
static int  g_hotkey_ok = 0;

/* v3.5: manual snapshot / 手动抓现场 */
#define RCP_HOTKEY_SNAPSHOT 2
static UINT      g_sk_mods = 0;
static UINT      g_sk_vk = 0;
static int       g_snap_live = 0;
static int       g_snap_fail_logged = 0;
static ULONGLONG g_snap_retry_at = 0;

/* VK number: decimal or 0x-hex, 1..254. Single chars are keys, not numbers.
   VK 数值：十进制或 0x 十六进制，范围 1-254；单字符仍按键处理（"9" 是数字键 9，不是 VK 0x09） */
static int parse_vk_number(const char* s, UINT* vk)
{
    unsigned long v = 0;
    int base = 10, any = 0;

    if (!s || !s[0]) return 0;
    if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) { base = 16; s += 2; }
    while (*s) {
        int d;
        char c = *s;
        if (c >= '0' && c <= '9') d = c - '0';
        else if (base == 16 && c >= 'a' && c <= 'f') d = c - 'a' + 10;
        else if (base == 16 && c >= 'A' && c <= 'F') d = c - 'A' + 10;
        else return 0;
        v = v * (unsigned long)base + (unsigned long)d;
        if (v > 0xFE) return 0;
        any = 1;
        s++;
    }
    if (!any || v < 1) return 0;
    if (vk) *vk = (UINT)v;
    return 1;
}

static int key_name_to_vk(const char* s, UINT* vk)
{
    int n = (int)strlen(s);
    if (n <= 0) return 0;
    if (n == 1) {
        char c = s[0];
        if (c >= 'a' && c <= 'z') c = (char)(c - 'a' + 'A');
        if ((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')) { *vk = (UINT)c; return 1; }
        if (c == ' ') { *vk = VK_SPACE; return 1; }
        return 0;
    }
    {   /* v1.6: 162 / 0xA2 / 0xbb 直接当 VK 用（2 字符起，避免和数字键冲突） */
        UINT num;
        if (parse_vk_number(s, &num)) { *vk = num; return 1; }
    }
    if (n >= 2 && (s[0] == 'F' || s[0] == 'f')) {
        int num = 0, i;
        for (i = 1; i < n; i++) {
            if (s[i] < '0' || s[i] > '9') return 0;
            num = num * 10 + (s[i] - '0');
        }
        if (num >= 1 && num <= 12) { *vk = (UINT)(VK_F1 + num - 1); return 1; }
        return 0;   /* F13-F24 are not accepted on purpose / 故意只支持 F1-F12 */
    }
    if (!lstrcmpiA(s, "Space"))  { *vk = VK_SPACE; return 1; }
    if (!lstrcmpiA(s, "Insert")) { *vk = VK_INSERT; return 1; }
    if (!lstrcmpiA(s, "Delete")) { *vk = VK_DELETE; return 1; }
    if (!lstrcmpiA(s, "Home"))   { *vk = VK_HOME; return 1; }
    if (!lstrcmpiA(s, "End"))    { *vk = VK_END; return 1; }
    if (!lstrcmpiA(s, "PageUp")) { *vk = VK_PRIOR; return 1; }
    if (!lstrcmpiA(s, "PageDown")) { *vk = VK_NEXT; return 1; }

    /* game-style aliases / 游戏键名别名 */
    if (!lstrcmpiA(s, "PAGE_UP")) { *vk = VK_PRIOR; return 1; }
    if (!lstrcmpiA(s, "PAGE_DOWN")) { *vk = VK_NEXT; return 1; }
    if (!lstrcmpiA(s, "CURSOR_UP")) { *vk = VK_UP; return 1; }
    if (!lstrcmpiA(s, "CURSOR_DOWN")) { *vk = VK_DOWN; return 1; }
    if (!lstrcmpiA(s, "CURSOR_LEFT")) { *vk = VK_LEFT; return 1; }
    if (!lstrcmpiA(s, "CURSOR_RIGHT")) { *vk = VK_RIGHT; return 1; }
    if (!lstrcmpiA(s, "ENTER") || !lstrcmpiA(s, "RETURN")) { *vk = VK_RETURN; return 1; }
    if (!lstrcmpiA(s, "TAB")) { *vk = VK_TAB; return 1; }
    if (!lstrcmpiA(s, "BACKSPACE")) { *vk = VK_BACK; return 1; }
    if (!lstrcmpiA(s, "PAUSE")) { *vk = VK_PAUSE; return 1; }
    if (!lstrcmpiA(s, "MINUS")) { *vk = VK_OEM_MINUS; return 1; }
    if (!lstrcmpiA(s, "PLUS")) { *vk = VK_OEM_PLUS; return 1; }
    if (!lstrcmpiA(s, "COMMA")) { *vk = VK_OEM_COMMA; return 1; }
    if (!lstrcmpiA(s, "POINT")) { *vk = VK_OEM_PERIOD; return 1; }
    /* German umlaut keys used by <DebugKeys>: ü=[ ö=; ä=' on a DE layout
       游戏 <DebugKeys> 段用的德文键名：德式布局下 ü=[、ö=;、ä=' */
    if (!lstrcmpiA(s, "UE")) { *vk = VK_OEM_4; return 1; }
    if (!lstrcmpiA(s, "OE")) { *vk = VK_OEM_1; return 1; }
    if (!lstrcmpiA(s, "AE")) { *vk = VK_OEM_7; return 1; }
    /* v1.6: canonical OEM names (the aliases above are kept for backward compatibility)
       v1.6：规范名；上面的 MINUS/PLUS/COMMA/POINT/UE/OE/AE 作为旧别名保留 */
    if (!lstrcmpiA(s, "OEM_PLUS")) { *vk = VK_OEM_PLUS; return 1; }
    if (!lstrcmpiA(s, "OEM_MINUS")) { *vk = VK_OEM_MINUS; return 1; }
    if (!lstrcmpiA(s, "OEM_COMMA")) { *vk = VK_OEM_COMMA; return 1; }
    if (!lstrcmpiA(s, "OEM_PERIOD")) { *vk = VK_OEM_PERIOD; return 1; }
    if (!lstrcmpiA(s, "OEM_1")) { *vk = VK_OEM_1; return 1; }
    if (!lstrcmpiA(s, "OEM_3")) { *vk = VK_OEM_3; return 1; }
    if (!lstrcmpiA(s, "OEM_4")) { *vk = VK_OEM_4; return 1; }
    if (!lstrcmpiA(s, "OEM_5")) { *vk = VK_OEM_5; return 1; }
    if (!lstrcmpiA(s, "OEM_6")) { *vk = VK_OEM_6; return 1; }
    if (!lstrcmpiA(s, "OEM_7")) { *vk = VK_OEM_7; return 1; }
    if (!lstrcmpiA(s, "OEM_102")) { *vk = (UINT)0xE2; return 1; }
    if (!lstrcmpiA(s, "PRINT") || !lstrcmpiA(s, "SNAPSHOT")) { *vk = VK_SNAPSHOT; return 1; }
    if (!lstrcmpiA(s, "NUM_MULTIPLY")) { *vk = VK_MULTIPLY; return 1; }
    if (!lstrcmpiA(s, "NUM_DIVIDE")) { *vk = VK_DIVIDE; return 1; }
    if (!lstrcmpiA(s, "NUM_PLUS")) { *vk = VK_ADD; return 1; }
    if (!lstrcmpiA(s, "NUM_MINUS")) { *vk = VK_SUBTRACT; return 1; }
    if (!lstrcmpiA(s, "NUM_DECIMAL")) { *vk = VK_DECIMAL; return 1; }
    if (!lstrcmpiA(s, "NUM_0")) { *vk = VK_NUMPAD0; return 1; }
    if (!lstrcmpiA(s, "NUM_1")) { *vk = VK_NUMPAD1; return 1; }
    if (!lstrcmpiA(s, "NUM_2")) { *vk = VK_NUMPAD2; return 1; }
    if (!lstrcmpiA(s, "NUM_3")) { *vk = VK_NUMPAD3; return 1; }
    if (!lstrcmpiA(s, "NUM_4")) { *vk = VK_NUMPAD4; return 1; }
    if (!lstrcmpiA(s, "NUM_5")) { *vk = VK_NUMPAD5; return 1; }
    if (!lstrcmpiA(s, "NUM_6")) { *vk = VK_NUMPAD6; return 1; }
    if (!lstrcmpiA(s, "NUM_7")) { *vk = VK_NUMPAD7; return 1; }
    if (!lstrcmpiA(s, "NUM_8")) { *vk = VK_NUMPAD8; return 1; }
    if (!lstrcmpiA(s, "NUM_9")) { *vk = VK_NUMPAD9; return 1; }
    return 0;
}

static char* trim_inplace(char* s)
{
    char* p = s;
    char* e;
    while (*p == ' ' || *p == '\t') p++;
    e = p + strlen(p);
    while (e > p && (e[-1] == ' ' || e[-1] == '\t')) *--e = 0;
    return p;
}

static int parse_key_spec(const char* spec, UINT* mods_out, UINT* vk_out)
{
    char tmp[64];
    char* p;
    UINT mods = 0, vk = 0;

    *mods_out = 0;
    *vk_out = 0;
    if (!spec || !spec[0]) return 0;
    lstrcpynA(tmp, spec, sizeof(tmp));
    p = trim_inplace(tmp);
    if (!lstrcmpiA(p, "None") || !strcmp(p, "0")) return 0;
    for (;;) {
        char* plus = strchr(p, '+');
        if (!plus) break;
        *plus = 0;
        p = trim_inplace(p);
        if (!lstrcmpiA(p, "Ctrl") || !lstrcmpiA(p, "Control") || !lstrcmpiA(p, "CTRL_L") || !lstrcmpiA(p, "CTRL_R")) mods |= MOD_CONTROL;
        else if (!lstrcmpiA(p, "Alt") || !lstrcmpiA(p, "ALT_L") || !lstrcmpiA(p, "ALT_R")) mods |= MOD_ALT;
        else if (!lstrcmpiA(p, "Shift") || !lstrcmpiA(p, "SHIFT_L") || !lstrcmpiA(p, "SHIFT_R")) mods |= MOD_SHIFT;
        else if (!lstrcmpiA(p, "Win") || !lstrcmpiA(p, "WINDOWS_L") || !lstrcmpiA(p, "WINDOWS_R")) mods |= MOD_WIN;
        else {
            UINT nv = 0;   /* v1.6: 0xA2 / 162 as a modifier */
            if (!parse_vk_number(p, &nv)) return 0;
            if (nv == VK_LSHIFT || nv == VK_RSHIFT || nv == VK_SHIFT) mods |= MOD_SHIFT;
            else if (nv == VK_LCONTROL || nv == VK_RCONTROL || nv == VK_CONTROL) mods |= MOD_CONTROL;
            else if (nv == VK_LMENU || nv == VK_RMENU || nv == VK_MENU) mods |= MOD_ALT;
            else if (nv == VK_LWIN || nv == VK_RWIN) mods |= MOD_WIN;
            else return 0;
        }
        p = plus + 1;
    }
    p = trim_inplace(p);
    if (!key_name_to_vk(p, &vk)) return 0;
    *mods_out = mods;
    *vk_out = vk;
    return 1;
}

static void parse_hotkey_specs(void)
{
    UINT m = 0, v = 0;
    g_hk_mods = g_hk_vk = 0;
    if (parse_key_spec(g_toggle_key, &m, &v)) { g_hk_mods = m; g_hk_vk = v; }
    m = v = 0;
    g_pk_mods = g_pk_vk = 0;
    if (parse_key_spec(g_paste_key, &m, &v)) { g_pk_mods = m; g_pk_vk = v; }
    m = v = 0;
    g_sk_mods = g_sk_vk = 0;
    if (parse_key_spec(g_snapshot_key, &m, &v)) { g_sk_mods = m; g_sk_vk = v; }
}

/* ---------------- feedback / 提示音 ---------------- */
static void feedback(int on)
{
    BOOL ok = FALSE;
    if (!g_beep) return;
    if (on) {
        ok = Beep(1400, 80);
        if (!ok) ok = MessageBeep(MB_ICONASTERISK);
        if (!ok) ok = PlaySoundA("SystemAsterisk", NULL, SND_ALIAS | SND_ASYNC);
    } else {
        ok = Beep(650, 140);
        if (!ok) ok = MessageBeep(MB_ICONHAND);
        if (!ok) ok = PlaySoundA("SystemHand", NULL, SND_ALIAS | SND_ASYNC);
    }
    logf_("beep: state=%s ok=%d err=%lu", on ? "on" : "off", (int)ok, GetLastError());
}

/* ---------------- developer mode / 开发者模式 ---------------- */
static int dev_mode_get(void)
{
    void* s;
    void* a;
    if (g_sessinst && g_sessisadv) {
        s = safe_sessinst();
        if (s) { int r = safe_sessisadv(s); if (r >= 0) return r; }
    }
    if (g_getinst && g_isadv) {
        a = safe_getinst();
        if (a) { int r = safe_isadv(a); if (r >= 0) return r; }
    }
    return -1;
}

static int dev_mode_set(int on)
{
    int did = 0;
    void* s;
    void* a;
    if (g_sessinst && g_sesssetadv) {
        s = safe_sessinst();
        if (s && safe_sesssetadv(s, on) == 0) did = 1;
    }
    if (g_getinst && g_setadv) {
        a = safe_getinst();
        if (a && safe_setadv(a, on) == 0) did = 1;
    }
    return did ? 0 : -1;
}

static int dev_mode_get_app(void)
{
    void* a;
    if (!g_getinst || !g_isadv) return -1;
    a = safe_getinst();
    return a ? safe_isadv(a) : -1;
}

static void toggle_dev_mode(void)
{
    int cur;
    ULONGLONG now = GetTickCount64();

    /* v2.5: 按住开关键时 RegisterHotKey 会连发 WM_HOTKEY，不防抖就会反复开关 */
    if (g_toggle_last && now - g_toggle_last < (ULONGLONG)TOGGLE_GUARD_MS) {
        if (g_diag_hook) logf_("toggle: ignored (guard %d ms)", TOGGLE_GUARD_MS);
        return;
    }
    g_toggle_last = now;
    cur = dev_mode_get();
    int appcur = dev_mode_get_app();
    int next;
    int after;
    if (cur < 0 && appcur < 0) { logf_("toggle: cannot read advanced test mode"); return; }
    if (cur < 0) cur = appcur;
    next = cur ? 0 : 1;
    logf_("toggle: before session=%d app=%d", cur, appcur);
    if (dev_mode_set(next) < 0) { logf_("toggle: cannot set advanced test mode"); return; }
    after = dev_mode_get();
    logf_("toggle: after session=%d app=%d", after, dev_mode_get_app());
    g_dev_cached = (after < 0 ? next : after) ? 1 : 0;
    feedback(after < 0 ? next : after);
}

/* ---------------- clipboard / 剪贴板 ---------------- */
static int read_clipboard(wchar_t* out, int cap)
{
    int n = 0;
    HANDLE h;
    const wchar_t* p;
    if (!OpenClipboard(NULL)) { logf_("paste: OpenClipboard failed err=%lu", GetLastError()); return 0; }
    h = GetClipboardData(CF_UNICODETEXT);
    if (h) {
        p = (const wchar_t*)GlobalLock(h);
        if (p) {
            while (p[n] && n < cap - 1) { out[n] = p[n]; n++; }
            GlobalUnlock(h);
        }
    } else {
        h = GetClipboardData(CF_TEXT);
        if (h) {
            const char* a = (const char*)GlobalLock(h);
            if (a) {
                int m = MultiByteToWideChar(CP_ACP, 0, a, -1, out, cap);
                if (m > 0) n = m - 1;
                GlobalUnlock(h);
            }
        }
    }
    if (n == 0) {
        UINT f = 0;
        int cnt = 0;
        while ((f = EnumClipboardFormats(f)) != 0 && cnt < 32) cnt++;
        logf_("paste: no text in clipboard (formats=%d, err=%lu)", cnt, GetLastError());
    }
    CloseClipboard();
    out[n] = 0;
    return n;
}

/* ---------------- typing / 输入 ---------------- */
static int any_modifier_down(void)
{
    return (GetAsyncKeyState(VK_CONTROL) & 0x8000) ||
           (GetAsyncKeyState(VK_MENU) & 0x8000) ||
           (GetAsyncKeyState(VK_SHIFT) & 0x8000) ||
           (GetAsyncKeyState(VK_LWIN) & 0x8000) ||
           (GetAsyncKeyState(VK_RWIN) & 0x8000);
}

static int type_char_unicode(wchar_t ch)
{
    INPUT in[2];
    ZeroMemory(in, sizeof(in));
    in[0].type = INPUT_KEYBOARD;
    in[0].ki.wVk = 0;
    in[0].ki.wScan = (WORD)ch;
    in[0].ki.dwFlags = KEYEVENTF_UNICODE;
    in[1] = in[0];
    in[1].ki.dwFlags = KEYEVENTF_UNICODE | KEYEVENTF_KEYUP;
    return SendInput(2, in, sizeof(INPUT)) == 2;
}

static int type_char_keys(wchar_t ch)
{
    SHORT v;
    BYTE vk, sh;
    WORD scan, shift_scan;
    int shift;
    INPUT in[4];
    int n = 0;

    v = VkKeyScanW(ch);
    if (v == -1) return 0;
    vk = (BYTE)(v & 0xFF);
    sh = (BYTE)((v >> 8) & 0xFF);
    if ((sh & 0x06) != 0) return 0;
    shift = (sh & 1) ? 1 : 0;
    scan = (WORD)MapVirtualKeyA(vk, MAPVK_VK_TO_VSC);
    if (!scan) scan = (WORD)vk;
    shift_scan = (WORD)MapVirtualKeyA(VK_SHIFT, MAPVK_VK_TO_VSC);

    ZeroMemory(in, sizeof(in));
    if (shift) {
        in[n].type = INPUT_KEYBOARD; in[n].ki.wScan = shift_scan;
        in[n].ki.dwFlags = KEYEVENTF_SCANCODE; n++;
    }
    in[n].type = INPUT_KEYBOARD; in[n].ki.wScan = scan;
    in[n].ki.dwFlags = KEYEVENTF_SCANCODE; n++;
    in[n].type = INPUT_KEYBOARD; in[n].ki.wScan = scan;
    in[n].ki.dwFlags = KEYEVENTF_SCANCODE | KEYEVENTF_KEYUP; n++;
    if (shift) {
        in[n].type = INPUT_KEYBOARD; in[n].ki.wScan = shift_scan;
        in[n].ki.dwFlags = KEYEVENTF_SCANCODE | KEYEVENTF_KEYUP; n++;
    }
    return SendInput((UINT)n, in, sizeof(INPUT)) == (UINT)n;
}

static int type_char(wchar_t ch)
{
    return g_paste_unicode ? type_char_unicode(ch) : type_char_keys(ch);
}

/* v3.6.2: 抽缓冲定义在后面（消息法那段），粘贴/清空这些"自己猛发键"的循环要边发边抽。 */
static void cap_drain(void);

static void do_paste(void)
{
    wchar_t buf[4097];
    int n, i, sent = 0;
    HWND hwnd;
    DWORD pid = 0;
    void* app;
    void* con;

    if (!resolve_console()) { logf_("paste: exports not ready"); return; }
    app = safe_getinst();
    if (!app) { logf_("paste: GetInstance NULL"); return; }
    con = safe_getcon(app);
    if (!con) { logf_("paste: GetConsole2 NULL"); return; }
    if (safe_isvis(con) != 1) { logf_("paste: console not visible"); return; }

    hwnd = GetForegroundWindow();
    if (!hwnd) { logf_("paste: no foreground window"); return; }
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid != GetCurrentProcessId()) { logf_("paste: game not foreground"); return; }

    n = read_clipboard(buf, 4097);
    if (n <= 0) { logf_("paste: clipboard empty"); return; }

    logf_("paste: start %d chars, mode=%s", n, g_paste_unicode ? "unicode" : "keys");
    for (i = 0; i < n && sent < g_paste_max; i++) {
        wchar_t c = buf[i];
        if (c == L'\r') continue;
        if (c == L'\n') break;
        if (c < 32) continue;
        if (GetAsyncKeyState(VK_ESCAPE) & 0x8000) { logf_("paste: aborted by ESC"); break; }
        if (safe_isvis(con) != 1) { logf_("paste: console closed"); break; }
        if (GetForegroundWindow() != hwnd) { logf_("paste: lost foreground"); break; }
        if (any_modifier_down()) { logf_("paste: aborted, modifier down"); break; }
        if (!type_char(c)) continue;
        sent++;
        Sleep(g_paste_delay);
        /* v3.6.2: 粘贴最多 512 个字符，每个字符 4 条记录（KEYDOWN×2 + WM_CHAR×2）＝ 2048 条，
           比环形缓冲大；这里每 32 个字符自己抽一次，环就不会被自己的粘贴灌爆。
           粘贴期间没有静音，抽出来正好把字符照样数进 g_len_chars，不影响后面判长度。 */
        if ((i & 31) == 31) cap_drain();
    }
    logf_("paste: done %d chars", sent);
}

/* ---------------- paste trigger / 粘贴触发 ---------------- */
static int g_pending_paste = 0;
static volatile LONG g_console_visible = 0;   /* v2.3: 由 poll_paste 维护 */
static ULONGLONG g_pending_since = 0;
static int g_prev_key_down = 0;

static void poll_paste(void)
{
    ULONGLONG now;
    int key_down, mods_ok, down;
    void* app;
    void* con;

    if (!g_paste_enabled || !g_pk_vk) return;
    /* v3.3: 只在游戏窗口前台时认 Ctrl+V */
    if (!g_active_wanted()) { g_prev_key_down = 0; g_pending_paste = 0; return; }
    if (!resolve_console()) { g_console_visible = 0; return; }
    app = safe_getinst();
    if (!app) return;
    con = safe_getcon(app);
    if (!con) return;
    if (safe_isvis(con) != 1) { g_prev_key_down = 0; g_pending_paste = 0; g_console_visible = 0; return; }
    g_console_visible = 1;

    key_down = (GetAsyncKeyState((int)g_pk_vk) & 0x8000) ? 1 : 0;
    mods_ok = 1;
    if (g_pk_mods & MOD_CONTROL) mods_ok = mods_ok && (GetAsyncKeyState(VK_CONTROL) & 0x8000);
    if (g_pk_mods & MOD_ALT)     mods_ok = mods_ok && (GetAsyncKeyState(VK_MENU) & 0x8000);
    if (g_pk_mods & MOD_SHIFT)   mods_ok = mods_ok && (GetAsyncKeyState(VK_SHIFT) & 0x8000);
    if (g_pk_mods & MOD_WIN)     mods_ok = mods_ok && ((GetAsyncKeyState(VK_LWIN) | GetAsyncKeyState(VK_RWIN)) & 0x8000);
    down = key_down && mods_ok;

    if (down && !g_prev_key_down) {
        g_pending_paste = 1;
        g_pending_since = GetTickCount64();
        logf_("paste: key detected, waiting for release");
    }
    g_prev_key_down = down;

    if (!g_pending_paste) return;
    now = GetTickCount64();
    if (now - g_pending_since > 2000) {
        g_pending_paste = 0;
        logf_("paste: cancelled, modifier/key held > 2s");
        return;
    }
    if (any_modifier_down()) return;
    if (GetAsyncKeyState((int)g_pk_vk) & 0x8000) return;
    g_pending_paste = 0;
    do_paste();
}

/* ---------------- hotkey fallback / 热键兜底 ---------------- */
static int g_fallback_prev = 0;
static int g_fb_pending = 0;
static ULONGLONG g_fb_since = 0;

static void poll_fallback_hotkey(void)
{
    int down;
    ULONGLONG now;
    if (!g_hk_vk) return;
    /* v3.3: 窗口不在前台就完全不认这个键 —— 否则切出去按 `=` 仍会切 dev（这就是原来的 bug） */
    if (!g_active_wanted()) { g_fallback_prev = 0; g_fb_pending = 0; return; }
    now = GetTickCount64();
    down = (GetAsyncKeyState((int)g_hk_vk) & 0x8000) ? 1 : 0;
    if (g_hk_mods & MOD_CONTROL) down = down && (GetAsyncKeyState(VK_CONTROL) & 0x8000);
    if (g_hk_mods & MOD_ALT)     down = down && (GetAsyncKeyState(VK_MENU) & 0x8000);
    if (g_hk_mods & MOD_SHIFT)   down = down && (GetAsyncKeyState(VK_SHIFT) & 0x8000);
    if (down && !g_fallback_prev) {
        g_fb_pending = 1;
        g_fb_since = now;
    }
    g_fallback_prev = down;
    if (g_fb_pending && now - g_fb_since > 150) {
        g_fb_pending = 0;
        if (g_diag_hook) logf_("fallback: toggle (hotkey did not fire)");
        toggle_dev_mode();
    }
}

/* ---------------- debug-key blocker / 调试键拦截（v1.5） ----------------
 *
 * The game reads its debug keys from data\ini\ConfigDefault.xml -> <Game><Controls><DebugKeys>.
 * g_builtin below mirrors that block one-to-one (46 entries, same action names). A WH_KEYBOARD_LL
 * hook compares every physical key press against the table and swallows a match, so the game
 * never sees the key at all -- which is the only way that also covers games polling the key state
 * instead of consuming window messages.
 *
 * 游戏从 ConfigDefault.xml 的 <DebugKeys> 段读调试键，下表 46 条与它一一对应。
 * 低级键盘钩子逐键比对并吞掉命中的组合；吞掉 = 游戏收不到，所以"读设备状态"和"吃窗口消息"
 * 两种实现都拦得住。
 *
 * Rules / 规则:
 *   - only while the game is the foreground window / 只有游戏在前台才拦
 *   - never for injected input (our own paste) / 自己注入的粘贴字符一律放过
 *   - never for modifier keys themselves / 修饰键本身不拦
 *   - plugin's own ToggleKey/PasteKey win over the table / 插件自己的键优先于拦截表
 *   - BlockDebugKeys=0 -> fully transparent / 关掉后完全不介入
 *   - the callback holds the table lock only via TryEnterCriticalSection: if the table is being
 *     rebuilt it passes the key through instead of waiting / 重建表时直接放行，绝不等锁
 */

#define BLK_MAX 128
#define BLK_NAME 40
#define WM_RCP_BLOCK (WM_APP + 10)   /* wParam: 1=debug key 2=toggle 3=paste 9=hook report; lParam: index */

typedef struct {
    unsigned char ctrl, alt, shift, win;   /* 0=none 1=either 2=left 3=right */
    UINT vk;
    char spec[BLK_NAME];
    const char* what;                      /* game action name / 游戏动作名 */
} BlkKey;

typedef struct {
    int n;
    BlkKey item[BLK_MAX];
    int enabled;
    int dev_only;
    int log_it;
    int toggle_ok;
    BlkKey toggle;
    int paste_ok;
    BlkKey paste;
} BlkTable;

typedef struct {
    int ctrl_l, ctrl_r, alt_l, alt_r, shift_l, shift_r, win_l, win_r;
} ModState;

static BlkTable g_bt;
static BlkKey g_alw[32];             /* v2.8 AllowList 解析结果（玩家可用的调试键） */
static int g_alw_n = 0;
static CRITICAL_SECTION g_bt_cs;
static int g_bt_cs_ready = 0;
static HHOOK g_hook = NULL;
static int g_hook_ok = 0;
static DWORD g_hook_err = 0;
static DWORD g_worker_tid = 0;
static UINT g_swallow_up[8];
static int g_swallow_n = 0;
static ULONGLONG g_blk_log_last = 0;
static int g_blk_log_suppressed = 0;

/* ---- v1.7 diagnostics: why did/didn't a key get swallowed? ----
   每次输入只做计数 + 写一条 32 槽环形记录，不碰文件；工作线程每秒把记录变成日志行。 */
typedef struct { UINT vk; UINT flags; int fg_ok; int code; } HookRec;
static HookRec g_rec[32];
static volatile LONG g_rec_w = 0;
static LONG g_rec_r = 0;
static int g_diag_left = 60;          /* 头 60 条逐条打印，之后只打计数 */
static volatile LONG g_c_calls = 0, g_c_inj = 0, g_c_notfg = 0, g_c_nocs = 0, g_c_swallow = 0;
static LONG g_c_calls_seen = -1;
static ULONGLONG g_diag_last = 0;

#define BH_ID_BASE 100
static UINT g_bh_ids[BLK_MAX];
static int g_bh_n = 0;

static void apply_block_hotkeys(void);      /* defined after handle_block_msg */
static void load_command_table(void);       /* v2.3, defined with the case fixer */
static int  bethesda_dispatch(const char* line);   /* v2.9, defined with the capture code */
static void map_load(void);                        /* v3.7: RCP_MAP.txt 别名层 */
static void unregister_block_hotkeys(void);
static void diag_tick(void);

static void rec_push(UINT vk, UINT flags, int fg_ok, int code)
{
    LONG i;
    HookRec* r;
    if (!g_diag_hook) return;
    i = InterlockedIncrement(&g_rec_w) - 1;
    r = &g_rec[i & 31];
    r->vk = vk;
    r->flags = flags;
    r->fg_ok = fg_ok;
    r->code = code;
}

/* data\ini\ConfigDefault.xml -> <Game><Controls><DebugKeys>, all 46 entries */
static const struct { const char* spec; const char* what; } g_builtin[] = {
    { "F1",            "OnDebugTakeSnapshot"           },
    { "F2",            "OnDebugToggleFullscreen"       },
    { "F3",            "OnDebugToggleRenderMode"       },
    { "F4",            "OnDebugCycleIndicators"        },
    { "F5",            "OnDebugToggleSpeedUp"          },
    { "F6",            "OnDebugToggleSloMo"            },
    { "F7",            "OnDebugResetPlayer"            },
    { "F12",           "OnDebugQuitApplication"        },
    { "PAUSE",         "OnDebugToggleTimeFreeze"       },
    { "NUM_8",         "OnDebugToggleFreeCam"          },
    { "CTRL_L+F2",     "OnDebug_ChangeResolution"      },
    { "CTRL_L+H",      "OnDebug_ToggleHUD"             },
    { "CTRL_L+HOME",   "OnDebugToggleFixedCam"         },
    { "CTRL_L+INSERT", "OnDebugToggleFreeFlyCam"       },
    { "CTRL_L+PAGE_UP","OnDebugMovePlayerToCamera"     },
    { "CTRL_L+K",      "OnDebugBeamForward"            },
    { "CTRL_L+F8",     "OnDebugResetWithLift"          },
    { "CTRL_L+L",      "OnDebugToggleLevitate"         },
    { "CTRL_L+S",      "OnDebugToggleStatistics"       },
    { "CTRL_L+E",      "OnDebugToggleEntityInfos"      },
    { "CTRL_L+G",      "OnDebugToggleStateGraphInfos"  },
    { "CTRL_L+M",      "OnDebugToggleScreenMessages"   },
    { "CTRL_L+X",      "OnDebugActionDefeat"           },
    { "CTRL_L+Y",      "OnDebugActionKill"             },
    { "CTRL_L+C",      "OnDebugActionKillWithForce"    },
    { "CTRL_L+F",      "OnDebugControlFocusEntity"     },
    { "CTRL_L+B",      "OnDebugToggleBoundingBoxes"    },
    { "CTRL_L+Q",      "OnDebugToggleCollisionShapes"  },
    { "CTRL_L+N",      "OnDebugToggleNavigation"       },
    { "CTRL_L+R",      "OnDebugToggleRaycasts"         },
    { "CTRL_L+T",      "OnDebugToggleSpeedTree"        },
    { "CTRL_L+V",      "OnDebugToggleVegetation"       },
    { "CTRL_L+P",      "OnDebugConnectPhysXDebugger"   },
    { "CTRL_L+UE",     "OnDebugDumpPhysicsGroups"      },
    { "CTRL_L+OE",     "OnDebugAnimationSkeleton"      },
    { "CTRL_L+AE",     "OnDebugAnimationCollisionMesh" },
    { "CTRL_L+O",      "OnDebugAutoRunToggle"          },
    { "CTRL_L+A",      "OnDebugToggleAudioEmitter"     },
    { "ALT_L+U",       "OnDebugCycleHeadNext"          },
    { "ALT_L+I",       "OnDebugCycleHeadPrev"          },
    { "ALT_L+J",       "OnDebugCycleHeadTexNext"       },
    { "ALT_L+K",       "OnDebugCycleHeadTexPrev"       },
    { "ALT_L+L",       "OnDebugToggleProfileLogging"   },
    { "ALT_L+M",       "OnDebugToggleMovementDebug"    },
    { "ALT_L+S",       "OnDebugSaySVM"                 },
    { "ALT_R+F12",     "OnDebugDoNullPointerAccess"    },
};

/* side-aware combo parser; unlike parse_key_spec it keeps Ctrl_L vs Ctrl_R apart because
   <DebugKeys> uses ALT_R+F12 and CTRL_L+* / 与 parse_key_spec 不同，保留左右修饰键 */
static int parse_combo_spec(const char* spec, BlkKey* out)
{
    char tmp[64];
    char* p;
    unsigned char ctrl = 0, alt = 0, shift = 0, win = 0;
    UINT vk = 0;

    ZeroMemory(out, sizeof(*out));
    if (!spec || !spec[0]) return 0;
    lstrcpynA(tmp, spec, sizeof(tmp));
    p = trim_inplace(tmp);
    if (!p[0] || !lstrcmpiA(p, "None") || !strcmp(p, "0")) return 0;
    for (;;) {
        char* plus = strchr(p, '+');
        if (!plus) break;
        *plus = 0;
        p = trim_inplace(p);
        if (!lstrcmpiA(p, "Ctrl") || !lstrcmpiA(p, "Control")) ctrl = 1;
        else if (!lstrcmpiA(p, "CTRL_L")) ctrl = 2;
        else if (!lstrcmpiA(p, "CTRL_R")) ctrl = 3;
        else if (!lstrcmpiA(p, "Alt")) alt = 1;
        else if (!lstrcmpiA(p, "ALT_L")) alt = 2;
        else if (!lstrcmpiA(p, "ALT_R")) alt = 3;
        else if (!lstrcmpiA(p, "Shift")) shift = 1;
        else if (!lstrcmpiA(p, "SHIFT_L")) shift = 2;
        else if (!lstrcmpiA(p, "SHIFT_R")) shift = 3;
        else if (!lstrcmpiA(p, "Win") || !lstrcmpiA(p, "Windows")) win = 1;
        else if (!lstrcmpiA(p, "WINDOWS_L")) win = 2;
        else if (!lstrcmpiA(p, "WINDOWS_R")) win = 3;
        else {
            UINT nv = 0;   /* v1.6: 0xA3 / 163 etc. keep the left/right side */
            if (!parse_vk_number(p, &nv)) return 0;
            switch (nv) {
            case VK_LSHIFT:   shift = 2; break;
            case VK_RSHIFT:   shift = 3; break;
            case VK_SHIFT:    shift = 1; break;
            case VK_LCONTROL: ctrl = 2;  break;
            case VK_RCONTROL: ctrl = 3;  break;
            case VK_CONTROL:  ctrl = 1;  break;
            case VK_LMENU:    alt = 2;   break;
            case VK_RMENU:    alt = 3;   break;
            case VK_MENU:     alt = 1;   break;
            case VK_LWIN:     win = 2;   break;
            case VK_RWIN:     win = 3;   break;
            default: return 0;
            }
        }
        p = trim_inplace(plus + 1);
    }
    p = trim_inplace(p);
    if (!key_name_to_vk(p, &vk)) return 0;
    out->ctrl = ctrl;
    out->alt = alt;
    out->shift = shift;
    out->win = win;
    out->vk = vk;
    lstrcpynA(out->spec, spec, BLK_NAME);
    out->what = NULL;
    return 1;
}

static int mod_ok(unsigned char need, int l, int r)
{
    if (need == 0) return (!l && !r);
    if (need == 1) return (l || r);
    if (need == 2) return (l != 0);
    if (need == 3) return (r != 0);
    return 0;
}

/* exact modifier set: Ctrl+S does not swallow Ctrl+Shift+S / 修饰键必须完全一致 */
static int combo_match(const BlkKey* k, const ModState* s, UINT vk)
{
    if (!k || !k->vk || k->vk != vk) return 0;
    if (!mod_ok(k->ctrl, s->ctrl_l, s->ctrl_r)) return 0;
    if (!mod_ok(k->alt, s->alt_l, s->alt_r)) return 0;
    if (!mod_ok(k->shift, s->shift_l, s->shift_r)) return 0;
    if (!mod_ok(k->win, s->win_l, s->win_r)) return 0;
    return 1;
}

static int combo_same(const BlkKey* a, const BlkKey* b)
{
    return a->ctrl == b->ctrl && a->alt == b->alt && a->shift == b->shift &&
           a->win == b->win && a->vk == b->vk;
}

/* can both be satisfied by the same physical press? 0=none 1=either 2=left 3=right
   同一次按键能否同时满足两个需求：任意边(1)与左(2)/右(3)算重叠；左与右不算。
   必须用重叠判断，不能用结构相等：ini 里写 Ctrl+V（任意边）、表里是 CTRL_L+V（左），
   两者指的是同一次按键。 */
static int side_overlap(unsigned char a, unsigned char b)
{
    if (a == 0 || b == 0) return a == b;
    if (a == 1 || b == 1) return 1;
    return a == b;
}

static int combo_overlap(const BlkKey* a, const BlkKey* b)
{
    if (!a->vk || !b->vk || a->vk != b->vk) return 0;
    if (!side_overlap(a->ctrl, b->ctrl)) return 0;
    if (!side_overlap(a->alt, b->alt)) return 0;
    if (!side_overlap(a->shift, b->shift)) return 0;
    if (!side_overlap(a->win, b->win)) return 0;
    return 1;
}

static int blk_add(BlkTable* t, const BlkKey* k)
{
    if (t->n >= BLK_MAX) return 0;
    t->item[t->n] = *k;
    t->n++;
    return 1;
}

static int blk_remove(BlkTable* t, const BlkKey* k)
{
    int i, j, removed = 0;
    for (i = 0; i < t->n; ) {
        if (combo_overlap(&t->item[i], k)) {
            for (j = i; j + 1 < t->n; j++) t->item[j] = t->item[j + 1];
            t->n--;
            removed++;
        } else {
            i++;
        }
    }
    return removed;
}

static int blk_find(const BlkTable* t, const ModState* s, UINT vk)
{
    int i;
    for (i = 0; i < t->n; i++) {
        if (combo_match(&t->item[i], s, vk)) return i;
    }
    return -1;
}

static int blk_contains(const BlkTable* t, const BlkKey* k)
{
    int i;
    for (i = 0; i < t->n; i++) {
        if (combo_overlap(&t->item[i], k)) return 1;
    }
    return 0;
}

/* v2.8: RegisterHotKey 只认"某个修饰键按着"，分不出左右；所以 AllowList 与"临时释放热键"
   都必须按同一口径匹配：修饰键只比"有没有"，不比左右。否则 ini 写 CTRL_L+S、玩家按右 Ctrl+S
   就漏拦了，而热键其实已经把两边都抢走了。 */
static int combo_generic_match(const BlkKey* a, const BlkKey* b)
{
    if (!a->vk || !b->vk || a->vk != b->vk) return 0;
    if ((a->ctrl ? 1 : 0) != (b->ctrl ? 1 : 0)) return 0;
    if ((a->alt ? 1 : 0) != (b->alt ? 1 : 0)) return 0;
    if ((a->shift ? 1 : 0) != (b->shift ? 1 : 0)) return 0;
    if ((a->win ? 1 : 0) != (b->win ? 1 : 0)) return 0;
    return 1;
}

/* ---------------- v2.8: AllowList —— 只给"玩家"放行 ----------------
 *
 * BlockList 决定拦哪些；AllowList 里的组合从拦截里剔除，玩家按下就直接生效。
 * 插件自己注入的按键【不需要】写进 AllowList：send_combo_physical() 在注入前把对应的
 * RegisterHotKey 临时注销、发完再注册回来。这样就避免了"为了让插件能用某个调试键，
 * 必须先把它开放给玩家、结果玩家误触"的老问题。
 */
static int is_allowed(const BlkKey* k)
{
    int i;
    for (i = 0; i < g_alw_n; i++) {
        if (combo_generic_match(&g_alw[i], k)) return 1;
    }
    return 0;
}

static void parse_allow_list(void)
{
    char buf[512];
    char* p;

    g_alw_n = 0;
    lstrcpynA(buf, g_allow_list, sizeof(buf));
    p = buf;
    while (*p && g_alw_n < (int)(sizeof(g_alw) / sizeof(g_alw[0]))) {
        char* q = strchr(p, ',');
        BlkKey k;
        if (q) *q = 0;
        p = trim_inplace(p);
        if (*p) {
            if (parse_combo_spec(p, &k)) g_alw[g_alw_n++] = k;
            else logf_("AllowList: bad entry '%s'", p);
        }
        if (!q) break;
        p = q + 1;
    }
    if (g_allow_list[0]) logf_("AllowList: %d combo(s) passed through to the player", g_alw_n);
}

/* ---------------- player's ConfigDefault.xml / 玩家自己的调试键（v1.6） ----------------
 *
 * The block table must follow the PLAYER's data\ini\ConfigDefault.xml, not a table compiled into
 * the asi: remapping debug keys is normal (the author of this build rebinds all of them from
 * CTRL_L/ALT_L to CTRL_R/ALT_R). Read once at start, and again whenever the ini is reloaded.
 *
 * Read-only, hard 8 MB cap, no write-back, no cache on disk. Any failure falls back to g_builtin
 * and says so in the log -- it never silently blocks the wrong keys.
 * 拦截表必须跟玩家自己的 ConfigDefault.xml 走；读取失败就用内置表并在日志里说明，绝不悄悄拦错键。
 */

static BlkKey g_game[BLK_MAX];
static char   g_game_names[BLK_MAX][BLK_NAME];   /* v3.0: 每个组合的 <DebugKeys> 动作名 */
static int g_game_n = 0;
static int g_game_skipped = 0;
static int g_game_commented = 0;                 /* v3.8: <DebugKeys> 整段被 XML 注释掉了（publicbeta） */
static char g_game_path[MAX_PATH] = {0};

/* game token -> physical VK. The umlaut/punctuation tokens are German labels for fixed key
   positions (measured with RisenKeyProbe on 2026-11-09); everything else is a normal name.
   游戏的德式 token → 物理键：SZ/AKUT/PLUS/CROSSHATCH 与 Windows VK 名字不是一回事，先查这张表。 */
static int game_token_to_vk(const char* s, UINT* vk)
{
    static const struct { const char* tok; UINT vk; } fixed[] = {
        { "SZ",         0xBD },   /* ß 键 = 美式 '-'  */
        { "AKUT",       0xBB },   /* ´ 键 = 美式 '='  */
        { "UE",         0xDB },   /* ü 键 = 美式 '['  */
        { "PLUS",       0xDD },   /* + 键 = 美式 ']'  */
        { "OE",         0xBA },   /* ö 键 = 美式 ';'  */
        { "AE",         0xDE },   /* ä 键 = 美式 '''  */
        { "CROSSHATCH", 0xDC },   /* # 键 = 美式 '\'  */
    };
    int i;
    for (i = 0; i < (int)(sizeof(fixed) / sizeof(fixed[0])); i++) {
        if (!lstrcmpiA(s, fixed[i].tok)) { *vk = fixed[i].vk; return 1; }
    }
    return key_name_to_vk(s, vk);
}

static int parse_game_combo(const char* spec, BlkKey* out)
{
    char tmp[64];
    char* p;
    unsigned char ctrl = 0, alt = 0, shift = 0, win = 0;
    UINT vk = 0;

    ZeroMemory(out, sizeof(*out));
    if (!spec || !spec[0]) return 0;
    lstrcpynA(tmp, spec, sizeof(tmp));
    p = trim_inplace(tmp);
    if (!p[0]) return 0;
    for (;;) {
        char* plus = strchr(p, '+');
        if (!plus) break;
        *plus = 0;
        p = trim_inplace(p);
        if (!lstrcmpiA(p, "CTRL_L")) ctrl = 2;
        else if (!lstrcmpiA(p, "CTRL_R")) ctrl = 3;
        else if (!lstrcmpiA(p, "CTRL") || !lstrcmpiA(p, "CONTROL")) ctrl = 1;
        else if (!lstrcmpiA(p, "ALT_L")) alt = 2;
        else if (!lstrcmpiA(p, "ALT_R")) alt = 3;
        else if (!lstrcmpiA(p, "ALT")) alt = 1;
        else if (!lstrcmpiA(p, "SHIFT_L")) shift = 2;
        else if (!lstrcmpiA(p, "SHIFT_R")) shift = 3;
        else if (!lstrcmpiA(p, "SHIFT")) shift = 1;
        else if (!lstrcmpiA(p, "WINDOWS_L")) win = 2;
        else if (!lstrcmpiA(p, "WINDOWS_R")) win = 3;
        else return 0;
        p = trim_inplace(plus + 1);
    }
    p = trim_inplace(p);
    if (!game_token_to_vk(p, &vk)) return 0;
    out->ctrl = ctrl;
    out->alt = alt;
    out->shift = shift;
    out->win = win;
    out->vk = vk;
    lstrcpynA(out->spec, spec, BLK_NAME);
    out->what = NULL;
    return 1;
}

static int read_text_file(const char* path, char** out, int* out_len)
{
    HANDLE h;
    DWORD sz, got = 0;
    char* buf;

    *out = NULL;
    *out_len = 0;
    h = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                    OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) return 0;
    sz = GetFileSize(h, NULL);
    if (sz == INVALID_FILE_SIZE || sz == 0 || sz > 8u * 1024u * 1024u) { CloseHandle(h); return 0; }
    buf = (char*)HeapAlloc(GetProcessHeap(), 0, (SIZE_T)sz + 1);
    if (!buf) { CloseHandle(h); return 0; }
    if (!ReadFile(h, buf, sz, &got, NULL) || got == 0) {
        HeapFree(GetProcessHeap(), 0, buf);
        CloseHandle(h);
        return 0;
    }
    CloseHandle(h);
    buf[got] = 0;
    *out = buf;
    *out_len = (int)got;
    return 1;
}

/* extract Name="Value" pairs from the <DebugKeys ...> tag */
static void parse_debugkeys_tag(const char* s, int from, int to)
{
    int i = from;
    while (i < to) {
        int ns, ne, vs, ve, n, v;
        char name[BLK_NAME], val[64];

        while (i < to && (s[i] == ' ' || s[i] == '\t' || s[i] == '\r' || s[i] == '\n')) i++;
        if (i >= to) break;
        ns = i;
        while (i < to && (s[i] == '_' || (s[i] >= '0' && s[i] <= '9') ||
                          (s[i] >= 'A' && s[i] <= 'Z') || (s[i] >= 'a' && s[i] <= 'z'))) i++;
        ne = i;
        while (i < to && (s[i] == ' ' || s[i] == '\t')) i++;
        if (i >= to || s[i] != '=') { i++; continue; }
        i++;
        while (i < to && (s[i] == ' ' || s[i] == '\t')) i++;
        if (i >= to || s[i] != '"') continue;
        i++;
        vs = i;
        while (i < to && s[i] != '"') i++;
        ve = i;
        if (i < to) i++;

        n = ne - ns;
        v = ve - vs;
        if (n <= 0 || v <= 0) continue;
        if (n >= BLK_NAME) n = BLK_NAME - 1;
        if (v >= (int)sizeof(val)) v = (int)sizeof(val) - 1;
        memcpy(name, s + ns, (size_t)n);
        name[n] = 0;
        memcpy(val, s + vs, (size_t)v);
        val[v] = 0;

        {
            BlkKey k;
            if (!parse_game_combo(val, &k)) {
                g_game_skipped++;
                continue;
            }
            if (g_game_n < BLK_MAX) {
                int dup = 0, j;
                for (j = 0; j < g_game_n; j++) if (combo_same(&g_game[j], &k)) dup = 1;
                if (!dup) {
                    /* v3.0: 名字要留着 —— tcl 第二步靠它找 OnDebugMovePlayerToCamera 的组合 */
                    lstrcpynA(g_game_names[g_game_n], name, BLK_NAME);
                    k.what = g_game_names[g_game_n];
                    g_game[g_game_n++] = k;
                }
            } else {
                g_game_skipped++;
            }
        }
    }
}

/* v3.8: pos 这个偏移是否落在 XML 注释 <!-- --> 里。
   publicbeta 把整个 <DebugKeys ...> ... </DebugKeys> 包进了注释，以前的解析器只搜标签名，
   会把注释里的 46 条当真读进来 —— 日志显示"读到 46 个调试键"，实际游戏一条都没注册。 */
static int pos_in_xml_comment(const char* buf, int len, int pos)
{
    int i, in = 0;

    if (!buf || pos <= 0) return 0;
    if (pos > len) pos = len;
    for (i = 0; i < pos; i++) {
        if (!in && i + 4 <= pos && !memcmp(buf + i, "<!--", 4)) { in = 1; i += 3; }
        else if (in && i + 3 <= pos && !memcmp(buf + i, "-->", 3)) { in = 0; i += 2; }
    }
    return in;
}

static void load_game_debugkeys(void)
{
    char path[MAX_PATH];
    char* buf = NULL;
    int len = 0, i, start = -1, end = -1;

    g_game_n = 0;
    g_game_skipped = 0;
    g_game_commented = 0;
    g_game_path[0] = 0;

    _snprintf(path, sizeof(path), "%s\\..\\data\\ini\\ConfigDefault.xml", g_dir);
    if (!read_text_file(path, &buf, &len)) {
        _snprintf(path, sizeof(path), "%s\\data\\ini\\ConfigDefault.xml", g_dir);
        if (!read_text_file(path, &buf, &len)) {
            char sp[MAX_PATH];
            scrub_path(g_dir, sp, sizeof(sp));
            logf_("ConfigDefault.xml: not found near %s; using builtin 46", sp);
            return;
        }
    }
    lstrcpynA(g_game_path, path, MAX_PATH);

    if (len > 2 && buf[0] && buf[1] == 0) {
        logf_("ConfigDefault.xml: looks UTF-16, not parsed; using builtin 46");
        HeapFree(GetProcessHeap(), 0, buf);
        return;
    }
    for (i = 0; i + 10 <= len; i++) {
        if (buf[i] == '<' && !memcmp(buf + i, "<DebugKeys", 10)) {
            /* v3.8: 注释里的不算；往后找第一个"活的"标签（publicbeta 整段被注释掉） */
            if (pos_in_xml_comment(buf, len, i)) { g_game_commented = 1; i += 9; continue; }
            start = i;
            break;
        }
    }
    if (start < 0) {
        char sp[MAX_PATH];
        scrub_path(g_game_path, sp, sizeof(sp));
        if (g_game_commented)
            logf_("ConfigDefault.xml: <DebugKeys> is commented out in %s (publicbeta) -> the game has no "
                  "debug keys; builtin 46 used for blocking, debug-key words and the tcl teleport step will not fire", sp);
        else
            logf_("ConfigDefault.xml: no <DebugKeys> tag in %s; using builtin 46", sp);
        HeapFree(GetProcessHeap(), 0, buf);
        return;
    }
    for (i = start; i < len; i++) {
        if (buf[i] == '>') { end = i; break; }
    }
    if (end > start) parse_debugkeys_tag(buf, start + 10, end);
    HeapFree(GetProcessHeap(), 0, buf);

    if (g_game_n > 0) {
        {
            char sp[MAX_PATH];
            scrub_path(g_game_path, sp, sizeof(sp));
            logf_("ConfigDefault.xml: %d debug keys from %s (skipped %d)", g_game_n, sp, g_game_skipped);
        }
        /* v3.9.4: 出厂配置里 F12 = 退出游戏、ALT_R+F12 = 故意空指针崩溃。这两个键一旦被别的
           程序占着（Steam 默认拿 F12 截图），RegisterHotKey 注册不上就拦不住，玩家一按就没了。
           启动时把话说明白，日志里能直接看出该注释掉哪一行。 */
        for (i = 0; i < g_game_n; i++) {
            if (!g_game[i].what) continue;
            if (!strcmp(g_game[i].what, "OnDebugQuitApplication") ||
                !strcmp(g_game[i].what, "OnDebugDoNullPointerAccess")) {
                logf_("WARN: the game binds %s to %s; if another program owns that key "
                      "(Steam uses F12 for screenshots) the plugin cannot block it and pressing it "
                      "still quits/crashes the game - comment that line out in data\\ini\\ConfigDefault.xml",
                      g_game[i].what, g_game[i].spec);
            }
        }
    } else {
        char sp[MAX_PATH];
        scrub_path(g_game_path, sp, sizeof(sp));
        logf_("ConfigDefault.xml: <DebugKeys> empty in %s; using builtin 46", sp);
    }
}

/* BlockList parser: comma/semicolon separated, "default" expands g_builtin, leading '-'
   removes one combo, "none" empties the list.
   BlockList 解析：逗号/分号分隔，default=内置 46 条，前缀 '-' 表示排除，none=清空。 */
/* v3.0: 按动作名找「玩家自己配置里的那个组合」。
 * 顺序：先查玩家 ConfigDefault.xml 解析出来的表（g_game，v3.0 起带动作名），查不到再用内置 46 条。
 * 不写死任何组合 —— 玩家把 OnDebugMovePlayerToCamera 改成什么，就按什么发。
 * 返回 0=没找到 1=来自 ConfigDefault.xml 2=来自内置表 */
static int find_game_binding(const char* what, BlkKey* out)
{
    int i;

    if (!what || !what[0] || !out) return 0;
    for (i = 0; i < g_game_n; i++) {
        if (g_game[i].what && !lstrcmpiA(g_game[i].what, what)) {
            *out = g_game[i];
            return 1;
        }
    }
    for (i = 0; i < (int)(sizeof(g_builtin) / sizeof(g_builtin[0])); i++) {
        if (lstrcmpiA(g_builtin[i].what, what)) continue;
        if (!parse_combo_spec(g_builtin[i].spec, out)) return 0;
        out->what = g_builtin[i].what;
        return 2;
    }
    return 0;
}

static void build_block_table(BlkTable* t, int* bad, int* dropped, int* total)
{
    char list[512];
    char* p;
    int i;

    ZeroMemory(t, sizeof(*t));
    t->enabled = g_block_keys ? 1 : 0;
    t->dev_only = g_block_dev_only ? 1 : 0;
    t->log_it = g_log_blocked ? 1 : 0;
    *bad = 0;
    *dropped = 0;

    if (parse_combo_spec(g_toggle_key, &t->toggle)) t->toggle_ok = 1;
    if (parse_combo_spec(g_paste_key, &t->paste)) t->paste_ok = 1;

    lstrcpynA(list, g_block_list, sizeof(list));
    p = trim_inplace(list);
    if (!p[0]) {
        lstrcpynA(list, "none", sizeof(list));
        p = list;
    }

    for (;;) {
        char* sep = p;
        int neg = 0, had_sep;
        BlkKey k;

        while (*sep && *sep != ',' && *sep != ';') sep++;
        had_sep = *sep ? 1 : 0;          /* remember before the terminator is overwritten */
        if (had_sep) *sep = 0;
        p = trim_inplace(p);
        if (p[0] == '-') { neg = 1; p = trim_inplace(p + 1); }

        if (!p[0]) {
            /* empty token / 空项 */
        } else if (!lstrcmpiA(p, "default") || !lstrcmpiA(p, "all")) {
            if (g_game_n > 0) {
                /* v1.6: "default" = whatever the player's own ConfigDefault.xml says */
                for (i = 0; i < g_game_n; i++) {
                    if (neg) blk_remove(t, &g_game[i]);
                    else if (!blk_add(t, &g_game[i])) (*dropped)++;
                }
            } else {
                for (i = 0; i < (int)(sizeof(g_builtin) / sizeof(g_builtin[0])); i++) {
                    BlkKey b;
                    if (!parse_combo_spec(g_builtin[i].spec, &b)) continue;
                    b.what = g_builtin[i].what;
                    if (neg) blk_remove(t, &b);
                    else if (!blk_add(t, &b)) (*dropped)++;
                }
            }
        } else if (!lstrcmpiA(p, "none")) {
            if (!neg) t->n = 0;
        } else if (parse_combo_spec(p, &k)) {
            if (neg) blk_remove(t, &k);
            else if (!blk_add(t, &k)) (*dropped)++;
        } else {
            (*bad)++;
        }
        if (!had_sep) break;
        p = sep + 1;
    }
    *total = t->n;
}

static void reload_block_table(void)
{
    BlkTable tmp;
    int bad = 0, dropped = 0, total = 0;

    if (!g_bt_cs_ready) return;
    build_block_table(&tmp, &bad, &dropped, &total);
    EnterCriticalSection(&g_bt_cs);
    g_bt = tmp;
    LeaveCriticalSection(&g_bt_cs);
    logf_("block: enabled=%d devonly=%d log=%d combos=%d bad=%d dropped=%d list=%s",
          tmp.enabled, tmp.dev_only, tmp.log_it, total, bad, dropped, g_block_list);
    logf_("block: source=%s keys=%d skipped=%d",
          g_game_n > 0 ? "ConfigDefault.xml" : "builtin", g_game_n, g_game_skipped);
    if (tmp.toggle_ok) logf_("block: plugin toggle key exempt (%s)", tmp.toggle.spec);
    if (tmp.paste_ok && blk_contains(&tmp, &tmp.paste))
        logf_("block: paste key %s (%s)",
              g_block_own ? "also blocked" : "exempt from blocking, polling handles it",
              tmp.paste.spec);
}

static int is_modifier_vk(UINT vk)
{
    switch (vk) {
    case VK_LSHIFT:   case VK_RSHIFT:
    case VK_LCONTROL: case VK_RCONTROL:
    case VK_LMENU:    case VK_RMENU:
    case VK_LWIN:     case VK_RWIN:
        return 1;
    }
    return 0;
}

static void read_mod_state(ModState* s)
{
    ZeroMemory(s, sizeof(*s));
    s->ctrl_l  = (GetAsyncKeyState(VK_LCONTROL) & 0x8000) ? 1 : 0;
    s->ctrl_r  = (GetAsyncKeyState(VK_RCONTROL) & 0x8000) ? 1 : 0;
    s->alt_l   = (GetAsyncKeyState(VK_LMENU)    & 0x8000) ? 1 : 0;
    s->alt_r   = (GetAsyncKeyState(VK_RMENU)    & 0x8000) ? 1 : 0;
    s->shift_l = (GetAsyncKeyState(VK_LSHIFT)   & 0x8000) ? 1 : 0;
    s->shift_r = (GetAsyncKeyState(VK_RSHIFT)   & 0x8000) ? 1 : 0;
    s->win_l   = (GetAsyncKeyState(VK_LWIN)     & 0x8000) ? 1 : 0;
    s->win_r   = (GetAsyncKeyState(VK_RWIN)     & 0x8000) ? 1 : 0;
}

static int game_is_foreground(void)
{
    HWND h = GetForegroundWindow();
    DWORD pid = 0;
    if (!h) return 0;
    GetWindowThreadProcessId(h, &pid);
    return pid == GetCurrentProcessId() ? 1 : 0;
}

/* ---------------- v2.0: game-window activation / 只在游戏窗口激活时拦 ----------------
 *
 * RegisterHotKey is global: whatever we register is stolen from every program on the desktop.
 * v1.9 did that unconditionally, so Ctrl+F / Ctrl+S / F1... died in other windows. Fix: register
 * the block hotkeys only while the game's own window is activated, and drop them the moment it
 * loses activation. Activation comes from the window itself (WM_ACTIVATEAPP / WM_SETFOCUS on a
 * subclassed WndProc) plus a GetForegroundWindow() poll as a second opinion.
 *
 * RegisterHotKey 是全局的：注册什么就从所有程序手里抢走什么。v1.8/v1.9 无条件注册，
 * 导致别的窗口里 Ctrl+F、Ctrl+S、F1 全部失效。改为「游戏窗口激活时才注册」，
 * 失活立刻撤销；信号来自窗口自身的激活消息 + 前台窗口轮询。
 */

static void apply_activation_hotkeys(void);
static volatile LONG g_active = 0;
static HWND g_game_hwnd = NULL;
static int  g_win_seen = 0;    /* v3.4 热修：接上过游戏窗口。用来区分「还没拿到窗口」和「窗口已销毁（游戏在退出）」 */
static WNDPROC g_old_wndproc = NULL;
static int g_hotkeys_on = 0;
static int g_hotkeys_dev = -1;   /* v3.2: dev 模式状态，热键是按哪个状态注册的 */
static ULONGLONG g_fg_lost_since = 0;

static int g_active_wanted(void)
{
    if (g_focus_mode == 1) return 1;            /* always */
    if (g_focus_mode == 2) return game_is_foreground();
    return g_active ? 1 : 0;
}

static void set_active(int on, const char* why)
{
    LONG prev = g_active;
    if (on == (prev ? 1 : 0)) return;
    g_active = on ? 1 : 0;
    logf_("focus: %s -> %s (%s)", on ? "active" : "inactive", on ? "BLOCKING ON" : "BLOCKING OFF", why);
    if (!on) g_fg_lost_since = GetTickCount64();
}

static BOOL CALLBACK find_game_wnd_proc(HWND h, LPARAM lp)
{
    DWORD pid = 0;
    RECT r;
    long area;
    HWND* best = (HWND*)lp;

    GetWindowThreadProcessId(h, &pid);
    if (pid != GetCurrentProcessId()) return TRUE;
    if (!IsWindowVisible(h)) return TRUE;
    if (!GetWindowRect(h, &r)) return TRUE;
    area = (long)(r.right - r.left) * (long)(r.bottom - r.top);
    if (area < 200 * 200) return TRUE;
    if (!*best || area > 640 * 480) *best = h;
    return TRUE;
}

/* v3.6 S2c3: 布局切换的执行体（只在游戏 UI 线程上调，也就是从 game_wndproc 里调）。
 * english=1：切英文 + 摘输入上下文；0：还原玩家原来的布局。
 * 只在「游戏是前台」时锁英文、切出去就还原 —— 否则玩家的输入法会被整局押在英文态，
 * 切到别的程序还是英文，很难受（用户 2026-11-21 实测反馈）。 */
static HKL find_english_layout(void);    /* 定义在 ime 观察那段之后 */

static void ime_layout_apply(HWND h, int english)
{
    DWORD tid;
    HKL cur, want = NULL;

    if (!h || !g_lang_guard) return;
    tid = GetWindowThreadProcessId(h, NULL);
    if (!tid) return;
    cur = GetKeyboardLayout(tid);
    if (!g_hkl_orig) g_hkl_orig = cur;   /* 第一次进来时记下玩家原本的布局 */

    if (english) {
        if (!g_hkl_us) g_hkl_us = find_english_layout();
        want = g_hkl_us;
        if (want) {
            g_ime_ctx_old = (LONG_PTR)ImmAssociateContext(h, NULL);
            g_ime_ctx_hwnd = (LONG_PTR)h;
        }
    } else {
        want = g_hkl_orig;
    }
    if (!want || (DWORD_PTR)cur == (DWORD_PTR)want) return;
    ActivateKeyboardLayout(want, 0);
    InterlockedIncrement(&g_lang_handled);
}

static LRESULT CALLBACK game_wndproc(HWND h, UINT m, WPARAM w, LPARAM l)
{
    if (m == WM_ACTIVATEAPP || m == WM_SETFOCUS) {
        g_active = (m == WM_SETFOCUS || w) ? 1 : 0;
        if (g_active) ime_layout_apply(h, 1);      /* v3.6 S2c3: 回到游戏立刻锁英文 */
        if (g_worker_tid) PostThreadMessageA(g_worker_tid, WM_RCP_BLOCK, (WPARAM)(g_active ? 11 : 12), 1);
    } else if (m == WM_KILLFOCUS) {
        g_active = 0;
        ime_layout_apply(h, 0);                    /* v3.6 S2c3: 切出去把玩家原来的布局还回去 */
        if (g_worker_tid) PostThreadMessageA(g_worker_tid, WM_RCP_BLOCK, (WPARAM)12, 1);
    } else if (m == WM_INPUTLANGCHANGEREQUEST) {
        /* v3.6 S2c（第二次尝试）：游戏自己的窗口过程不认这条消息（实机日志：请求 10 次布局仍是
         * 中文 0x08040804），所以由我们在这个子类过程里**自己执行**切换，再顺手把输入上下文摘掉：
         *   - ActivateKeyboardLayout：直接把这个线程/窗口切到英文布局（本来该由 DefWindowProc 做）；
         *   - ImmAssociateContext(h, NULL)：把这个窗口的输入法上下文解绑，中文输入法没地方提交。
         * 实机（s2c2）已验证：中文模式下开关控制台不再冒「贩」。 */
        if (g_lang_guard) {
            ime_layout_apply(h, 1);
            return 0;
        }
    }
    if (g_old_wndproc) return CallWindowProcA(g_old_wndproc, h, m, w, l);
    return DefWindowProcA(h, m, w, l);
}

static void install_game_wndproc(void)
{
    HWND best = NULL;

    if (g_game_hwnd && IsWindow(g_game_hwnd)) return;
    EnumWindows(find_game_wnd_proc, (LPARAM)&best);
    if (!best) return;
    g_game_hwnd = best;
    g_win_seen = 1;
    /* v3.5.2: 切窗口化/全屏会重建窗口，旧句柄失效不等于退出 —— 认到新窗口就清掉退出标记 */
    InterlockedExchange(&g_shutdown, 0);
    g_old_wndproc = (WNDPROC)SetWindowLongPtrA(best, GWLP_WNDPROC, (LONG_PTR)game_wndproc);
    logf_("focus: subclassed game window %p (old=%p)", (void*)best, (void*)g_old_wndproc);
}

/* re-evaluate activation; called from the worker loop ~10x/s */
static void poll_activation(void)
{
    ULONGLONG now = GetTickCount64();
    int fg;

    if (g_focus_mode == 1) {                      /* always */
        if (!g_active) set_active(1, "FocusMode=always");
        return;
    }
    if (g_focus_mode == 2) {                      /* legacy: follow the foreground window both ways */
        fg = game_is_foreground();
        if (fg != (g_active ? 1 : 0)) set_active(fg, "FocusMode=foreground");
        return;
    }

    {
        static ULONGLONG last_scan = 0;
        if (now - last_scan > 2000) {   /* v2.2: 窗口可能被重建（切窗口化/全屏）*/
            last_scan = now;
            install_game_wndproc();
        }
    }
    fg = game_is_foreground();
    if (fg) {
        if (!g_active) set_active(1, "foreground poll");
        g_fg_lost_since = 0;
        return;
    }
    /* auto: losing focus is decided by the window messages only. In exclusive fullscreen
       GetForegroundWindow() can report another window (or NULL) while the game really owns the
       input, so trusting it here would switch blocking off mid-game.
       失活只信窗口消息；独占全屏下 GetForegroundWindow 可能报别人，用它撤销会在游戏中把拦截关掉。 */
    if (g_active && g_focus_timeout > 0) {        /* opt-in watchdog for games that never send it */
        if (!g_fg_lost_since) {
            g_fg_lost_since = now;
        } else if (now - g_fg_lost_since >= (ULONGLONG)g_focus_timeout) {
            g_fg_lost_since = 0;
            set_active(0, "foreground lost > FocusTimeoutMs");
        }
    }
}

/* register/unregister the block hotkeys to follow the activation state
 *
 * v3.2: 还要跟着 dev 模式走。BlockOnlyInDevMode=1 时，dev 模式没开就一条热键都不注册 ——
 * 调试键本身只在 dev 模式生效，而 RegisterHotKey 是系统级抢键（分不出左右修饰键），
 * 一直在注册的话，蹲伏按住 Ctrl 再按 A/S/D/W 这些普通操作键会被整片吞掉（实测蹲着无法左移）。
 * 状态变化由 worker 每 150 ms 调本函数时发现（g_hotkeys_dev 与 g_dev_cached 不等就重算）。
 */
static void apply_activation_hotkeys(void)
{
    int want = g_active_wanted();
    int dev = g_dev_cached ? 1 : 0;

    if (g_focus_mode == 1) want = 1;

    /* v3.3: 开关键也跟窗口走 —— 窗口在前台才向系统注册，失焦立刻注销、
     * 把键还给当前程序（以前它在启动时无条件注册，切出去按 `=` 仍会响、仍会切 dev）。 */
    if (want && !g_toggle_live && g_hk_vk) {
        /* 注册失败（键被别的程序占了）不能每 150ms 重试一次，否则日志会被刷爆 ——
         * 失败后 5 秒再试，且只记一次日志。 */
        ULONGLONG now = GetTickCount64();
        if (now >= g_toggle_retry_at) {
            g_hotkey_ok = RegisterHotKey(NULL, 1, g_hk_mods, g_hk_vk);
            g_toggle_live = g_hotkey_ok ? 1 : 0;
            if (g_toggle_live) {
                g_toggle_fail_logged = 0;
                logf_("toggle hotkey: registered (window active)");
            } else {
                g_toggle_retry_at = now + 5000;
                if (!g_toggle_fail_logged) {
                    g_toggle_fail_logged = 1;
                    logf_("toggle hotkey: REGISTER FAILED -> polling fallback (retry every 5s)");
                }
            }
        }
    } else if (!want && g_toggle_live) {
        UnregisterHotKey(NULL, 1);
        g_toggle_live = 0;
        g_hotkey_ok = 0;
        g_toggle_fail_logged = 0;
        logf_("toggle hotkey: released (window inactive) -> other apps get the key back");
    }

    /* v3.5: SnapshotKey. Independent of dev mode and of the debug-key blocking:
     * it must be available exactly when the game has focus, so the OS hands the
     * WM_HOTKEY to our own thread and not to the (possibly frozen) game thread. */
    if (want && !g_snap_live && g_sk_vk) {
        ULONGLONG now = GetTickCount64();
        if (now >= g_snap_retry_at) {
            if (RegisterHotKey(NULL, RCP_HOTKEY_SNAPSHOT, g_sk_mods, g_sk_vk)) {
                g_snap_live = 1;
                g_snap_fail_logged = 0;
                logf_("snapshot hotkey: registered (window active)");
            } else {
                g_snap_retry_at = now + 5000;
                if (!g_snap_fail_logged) {
                    g_snap_fail_logged = 1;
                    logf_("snapshot hotkey: REGISTER FAILED err=%lu (retry every 5s)",
                          GetLastError());
                }
            }
        }
    } else if (!want && g_snap_live) {
        UnregisterHotKey(NULL, RCP_HOTKEY_SNAPSHOT);
        g_snap_live = 0;
        g_snap_fail_logged = 0;
        logf_("snapshot hotkey: released (window inactive)");
    }

    if (want && (!g_hotkeys_on || g_hotkeys_dev != dev)) {
        apply_block_hotkeys();
        g_hotkeys_on = 1;
        g_hotkeys_dev = dev;
        logf_("focus: block hotkeys synced (window active, dev mode %s)", dev ? "ON" : "OFF");
    } else if (!want && g_hotkeys_on) {
        unregister_block_hotkeys();
        g_hotkeys_on = 0;
        g_hotkeys_dev = -1;
        logf_("focus: block hotkeys released (window inactive) -> other apps work again");
    }
}

static LRESULT CALLBACK kb_hook_proc(int code, WPARAM wParam, LPARAM lParam)
{
    KBDLLHOOKSTRUCT* k;
    ModState st;
    UINT vk, flags;
    int is_up, idx = -1, what = 0, fg = 0;

    if (code != HC_ACTION) return CallNextHookEx(g_hook, code, wParam, lParam);
    k = (KBDLLHOOKSTRUCT*)lParam;
    if (!k) return CallNextHookEx(g_hook, code, wParam, lParam);
    if (g_diag_hook) InterlockedIncrement(&g_c_calls);
    vk = k->vkCode;
    flags = k->flags;
    if (flags & LLKHF_INJECTED) {
        if (g_diag_hook) { InterlockedIncrement(&g_c_inj); rec_push(vk, flags, 0, 1); }
        return CallNextHookEx(g_hook, code, wParam, lParam);
    }
    if (vk == 0xE7 /* VK_PACKET */ || is_modifier_vk(vk)) {
        rec_push(vk, flags, 0, 2);
        return CallNextHookEx(g_hook, code, wParam, lParam);
    }

    is_up = (wParam == WM_KEYUP || wParam == WM_SYSKEYUP);

    fg = (g_focus_mode == 1 || g_active) ? 1 : 0;
    if (!fg) {                       /* FocusMode=foreground: never touch other apps */

        g_swallow_n = 0;
        if (g_diag_hook) { InterlockedIncrement(&g_c_notfg); rec_push(vk, flags, 0, 3); }
        return CallNextHookEx(g_hook, code, wParam, lParam);
    }
    if (is_up) {
        int i;
        for (i = 0; i < g_swallow_n; i++) {
            if (g_swallow_up[i] == vk) {
                g_swallow_up[i] = g_swallow_up[--g_swallow_n];
                return 1;            /* swallow the key-up of a combo we swallowed */
            }
        }
        rec_push(vk, flags, 1, 5);
        return CallNextHookEx(g_hook, code, wParam, lParam);
    }

    if (!g_bt_cs_ready || !TryEnterCriticalSection(&g_bt_cs)) {
        if (g_diag_hook) { InterlockedIncrement(&g_c_nocs); rec_push(vk, flags, 1, 4); }
        return CallNextHookEx(g_hook, code, wParam, lParam);
    }

    if (g_bt.enabled && g_block_mode != 1) {
        read_mod_state(&st);
        if (!g_block_own &&
            ((g_bt.toggle_ok && combo_match(&g_bt.toggle, &st, vk)) ||
             (g_bt.paste_ok && combo_match(&g_bt.paste, &st, vk)))) {
            /* v1.9: 自己的键交给 RegisterHotKey(id=1) / 轮询处理，不让钩子抢走它们，
               否则 Ctrl+V 会在所有程序里失效 */
            LeaveCriticalSection(&g_bt_cs);
            rec_push(vk, flags, 1, 6);
            return CallNextHookEx(g_hook, code, wParam, lParam);
        }
        if (g_bt.toggle_ok && combo_match(&g_bt.toggle, &st, vk)) {
            what = 2;                                   /* plugin toggle wins */
        } else if (g_bt.paste_ok && combo_match(&g_bt.paste, &st, vk) &&
                   blk_contains(&g_bt, &g_bt.paste)) {
            what = 3;                                   /* paste, only if the combo is a debug key */
        } else if (!g_bt.dev_only || g_dev_cached) {
            idx = blk_find(&g_bt, &st, vk);
            if (idx >= 0) what = 1;
        }
    }
    LeaveCriticalSection(&g_bt_cs);

    if (!what) {
        rec_push(vk, flags, 1, 6);
        return CallNextHookEx(g_hook, code, wParam, lParam);
    }
    if (g_diag_hook) InterlockedIncrement(&g_c_swallow);
    rec_push(vk, flags, 1, what == 2 ? 7 : (what == 3 ? 8 : 9));
    if (g_swallow_n < (int)(sizeof(g_swallow_up) / sizeof(g_swallow_up[0])))
        g_swallow_up[g_swallow_n++] = vk;
    if (g_worker_tid) PostThreadMessageA(g_worker_tid, WM_RCP_BLOCK, (WPARAM)what, (LPARAM)idx);
    return 1;
}

static DWORD WINAPI hook_thread(LPVOID param)
{
    MSG msg;

    (void)param;
    g_hook = SetWindowsHookExA(WH_KEYBOARD_LL, kb_hook_proc, g_hinst, 0);
    g_hook_err = GetLastError();
    g_hook_ok = g_hook ? 1 : 0;
    if (g_worker_tid)
        PostThreadMessageA(g_worker_tid, WM_RCP_BLOCK, (WPARAM)9,
                           g_hook ? (LPARAM)1 : (LPARAM)-1);
    if (!g_hook) {
        /* nothing to service; park so the DLL never unloads mid-callback / 装不上就停在这里 */
        for (;;) Sleep(60000);
    }
    for (;;) {
        if (GetMessageA(&msg, NULL, 0, 0) <= 0) break;
        TranslateMessage(&msg);
        DispatchMessageA(&msg);
    }
    return 0;
}

static void start_blocker(void)
{
    HANDLE t;
    MSG msg;

    if (!g_bt_cs_ready) {
        InitializeCriticalSection(&g_bt_cs);
        g_bt_cs_ready = 1;
    }
    g_worker_tid = GetCurrentThreadId();
    PeekMessageA(&msg, NULL, WM_USER, WM_USER, PM_NOREMOVE);   /* force the message queue */
    load_game_debugkeys();
    load_command_table();
    map_load();                 /* v3.7: RCP_MAP.txt 别名层 */
    parse_allow_list();
    reload_block_table();
    install_game_wndproc();
    poll_activation();
    apply_activation_hotkeys();
    {
        HWND fg = GetForegroundWindow();
        DWORD fpid = 0;
        if (fg) GetWindowThreadProcessId(fg, &fpid);
        logf_("diag: mypid=%lu fgwnd=%p me=%d",
              GetCurrentProcessId(), (void*)fg, fpid == GetCurrentProcessId() ? 1 : 0);
    }
    t = CreateThread(NULL, 0, hook_thread, NULL, 0, NULL);
    if (t) CloseHandle(t);
    else logf_("hook: CreateThread failed err=%lu", GetLastError());
}

static void handle_block_msg(int what, int idx)
{
    if (what == 11 || what == 12) {
        static int s_last = -1;      /* v3.3: 两条窗口消息会连着来，同样的状态只记一次 */
        if (s_last != what)
            logf_("focus: window %s", what == 11 ? "activated" : "deactivated");
        s_last = what;
        apply_activation_hotkeys();
        return;
    }
    if (what == 9) {
        if (idx > 0) logf_("hook install: OK (debug keys blocked)");
        else logf_("hook install: FAILED err=%lu (debug keys NOT blocked)", g_hook_err);
        return;
    }
    if (what == 2) {
        logf_("block: toggle key swallowed (%s)", g_bt.toggle.spec);
        toggle_dev_mode();
        return;
    }
    if (what == 3) {
        logf_("block: paste key swallowed (%s)", g_bt.paste.spec);
        if (g_paste_enabled) {
            g_pending_paste = 1;
            g_pending_since = GetTickCount64();
        }
        return;
    }
    if (idx >= 0 && idx < g_bt.n && g_bt.log_it) {
        ULONGLONG now = GetTickCount64();
        if (now - g_blk_log_last >= 250) {
            if (g_blk_log_suppressed)
                logf_("block: %s (+%d suppressed)", g_bt.item[idx].spec, g_blk_log_suppressed);
            else
                logf_("block: %s", g_bt.item[idx].spec);
            g_blk_log_last = now;
            g_blk_log_suppressed = 0;
        } else {
            g_blk_log_suppressed++;
        }
    }
}

/* ---------------- v1.7: hotkey fallback + diagnostics / 热键兜底与诊断 ---------------- */

static UINT combo_mods_generic(const BlkKey* k)
{
    UINT m = 0;
    if (k->ctrl) m |= MOD_CONTROL;
    if (k->alt) m |= MOD_ALT;
    if (k->shift) m |= MOD_SHIFT;
    if (k->win) m |= MOD_WIN;
    return m;
}

static void unregister_block_hotkeys(void)
{
    int i;
    for (i = 0; i < g_bh_n; i++) UnregisterHotKey(NULL, (int)g_bh_ids[i]);
    g_bh_n = 0;
}

/* Second, independent mechanism: RegisterHotKey makes the OS route the key to us instead of the
   game. It only knows generic modifiers (no left/right) and it leaves the key dead in every app
   while the game runs, so it is a fallback next to the hook, not a replacement.
   第二条独立机制：RegisterHotKey 让系统把键交给我们而不是游戏。它分不出左右修饰键，
   且在游戏运行期间对所有程序生效，所以只作为钩子的补充。 */
static void apply_block_hotkeys(void)
{
    int i, ok = 0, fail = 0, own = 0, alw = 0;

    unregister_block_hotkeys();
    if (g_block_mode == 0) { logf_("hotkey block: off (BlockMode=hook)"); return; }
    if (!g_bt.enabled) { logf_("hotkey block: off (BlockDebugKeys=0)"); return; }
    /* v3.2: BlockOnlyInDevMode=1 时，dev 模式没开就一条都不注册。
     * 调试键只在 dev 模式里生效；不判 dev 就直接注册的话，蹲伏按住 Ctrl 再按 A/S/D/W
     * 会被系统层整片抢走（实测蹲着无法左移）。 */
    if (g_bt.dev_only && !g_dev_cached) {
        logf_("hotkey block: off (dev mode OFF, BlockOnlyInDevMode=1) -> debug keys left alone");
        return;
    }
    for (i = 0; i < g_bt.n && g_bh_n < BLK_MAX; i++) {
        int id = BH_ID_BASE + i;
        /* v2.8: AllowList 里的组合不注册 —— 玩家按下就直接生效（明确放行） */
        if (is_allowed(&g_bt.item[i])) { alw++; continue; }
        /* v1.9: RegisterHotKey cannot tell left from right Ctrl, so registering CTRL_R+V would
           kill Ctrl+V in every program. Keep the plugin's own keys usable by default.
           RegisterHotKey 分不出左右 Ctrl，注册 CTRL_R+V 等于把整个 Ctrl+V 抢走；
           默认跳过插件自己的 ToggleKey / PasteKey。 */
        if (!g_block_own &&
            ((g_bt.toggle_ok && combo_overlap(&g_bt.item[i], &g_bt.toggle)) ||
             (g_bt.paste_ok && combo_overlap(&g_bt.item[i], &g_bt.paste)))) {
            own++;
            continue;
        }
        if (RegisterHotKey(NULL, id, combo_mods_generic(&g_bt.item[i]), g_bt.item[i].vk)) {
            g_bh_ids[g_bh_n++] = (UINT)id;
            ok++;
        } else {
            /* v3.3: 同一个组合只记一次（F12 被 Steam 占着，每次激活都刷一行没意义） */
            static unsigned char s_logged[BLK_MAX];
            if (!s_logged[i] && fail < 8) {
                s_logged[i] = 1;
                logf_("hotkey block: FAILED %s (%s) err=%lu%s", g_bt.item[i].spec,
                      g_bt.item[i].what ? g_bt.item[i].what : "?",
                      GetLastError(),
                      (g_bt.item[i].what && (!strcmp(g_bt.item[i].what, "OnDebugQuitApplication") ||
                                             !strcmp(g_bt.item[i].what, "OnDebugDoNullPointerAccess")))
                          ? " -> this one quits/crashes the game; comment it out in ConfigDefault.xml"
                          : "");
            }
            fail++;
        }
    }
    logf_("hotkey block: %d registered, %d skipped(own), %d skipped(allow), %d failed", ok, own, alw, fail);
}

/* v2.8/v3.0: 插件自己要发一条被拦截的调试键时，先临时注销对应的 RegisterHotKey，发完再注册回来。
 * RegisterHotKey 由系统在 RIT 层截键，分不出物理按下还是 SendInput 注入，所以没有别的办法。
 * 窗口期内玩家恰好按同一个键会漏过去，这是唯一代价；无论成败都会恢复注册。
 */

/* 释放与 combo 相同（修饰键只比有没有，与 RegisterHotKey 的能力一致）的热键 */
static int hotkeys_release(const BlkKey* combo, UINT* freed, int cap)
{
    int i, j, n = 0;

    if (!combo || !combo->vk) return 0;
    if (!g_hotkeys_on || g_block_mode == 0) return 0;
    for (i = 0; i < g_bh_n; i++) {
        int idx = (int)g_bh_ids[i] - BH_ID_BASE;
        if (idx < 0 || idx >= g_bt.n) continue;
        if (!combo_generic_match(&g_bt.item[idx], combo)) continue;
        if (n < cap && UnregisterHotKey(NULL, (int)g_bh_ids[i])) freed[n++] = g_bh_ids[i];
    }
    if (n) {
        for (i = 0, j = 0; i < g_bh_n; i++) {
            int k, keep = 1;
            for (k = 0; k < n; k++) if (freed[k] == g_bh_ids[i]) keep = 0;
            if (keep) g_bh_ids[j++] = g_bh_ids[i];
        }
        g_bh_n = j;
    }
    return n;
}

static void hotkeys_restore(const UINT* freed, int n)
{
    int i;
    for (i = 0; i < n && g_bh_n < BLK_MAX; i++) {
        int idx = (int)freed[i] - BH_ID_BASE;
        if (idx >= 0 && idx < g_bt.n &&
            RegisterHotKey(NULL, (int)freed[i], combo_mods_generic(&g_bt.item[idx]), g_bt.item[idx].vk))
            g_bh_ids[g_bh_n++] = freed[i];
    }
}

/* v3.0: 按「物理按下」的样子发一个组合 —— 修饰键分左右，主键用扫描码。
 *
 * 为什么用扫描码：探针实测游戏是按扫描码匹配 token 的（物理 PageUp 的扫描码是 0x49，
 * 游戏丢掉扩展位后认成 NUM_9）。用 VK 码发出去，扩展位由系统填，未必就是游戏要的那一种，
 * 所以直接给扫描码最接近「人真的按了一下」。
 *
 * extended: 1 = 带扩展位（物理 PageUp 的样子）；0 = 不带扩展位（游戏报出来的 NUM_9 的样子）。
 * variant  : 0=只发带扩展位 1=只发不带扩展位 2=两种都发。
 *            v3.9.0 起默认 0（只发带扩展位那一个）：2026-12-04 实测游戏认的就是这一种，
 *            两种都发要白白多花约 200 ms。想换回两种都发就在 ini 写 TeleportKeyVariant=both。
 *            （v3.8.9 也写了这个默认，但只改了全局初始值，被 load_config 里的 "both" 兜底吃掉，
 *              实测启动日志仍是 variant=both；v3.9.0 把兜底一起改了。）
 * hold     : 主键按住多久（毫秒）。有帧样本时传送键按 3 帧算，否则用 TeleportHoldMs。
 * 返回实际成功发出的次数。
 *
 * ★ v3.1 的两个修正（v3.0 实测「日志 sent、人没动」的根因）：
 *   1) v3.0 把「修饰键按下 + 主键按下 + 主键抬起 + 修饰键抬起」塞进**同一次** SendInput，
 *      按下与抬起相隔 0 ms。控制台的 type_key() 也这么发却能用，因为控制台读窗口消息
 *      （WM_KEYDOWN/WM_CHAR 会排队）；而场内调试键走设备状态、每帧采样一次 ——
 *      一整帧都落在 0 ms 的缝里，游戏永远看不到「按下」。现改为每步一次 SendInput，
 *      主键按住 hold 毫秒（v3.8.9 默认按 3 帧算；没有帧样本时用 120，约 7 帧）。
 *   2) 修饰键原来只给 wVk。DirectInput 认扫描码：右 Ctrl 是 E0 1D，不带扩展位就是左 Ctrl。
 *      玩家配置里 43 条调试键全改成了 CTRL_R，一旦被翻成 CTRL_L 就整条对不上。
 *      现改走扫描码 + 显式扩展位（Ctrl 0x1D / Alt 0x38 / Shift 左 0x2A 右 0x36 / Win 0x5B-5C）。
 */
static int send_combo_physical(const BlkKey* combo, int variant, int hold)
{
    UINT freed[BLK_MAX];
    int freed_n, ext_list[2], ext_n = 0, e, sent = 0;

    if (!combo || !combo->vk) return 0;
    if (hold < 20) hold = 20;
    if (hold > 500) hold = 500;
    if (variant == 0) { ext_list[ext_n++] = 1; }
    else if (variant == 1) { ext_list[ext_n++] = 0; }
    else { ext_list[ext_n++] = 1; ext_list[ext_n++] = 0; }

    freed_n = hotkeys_release(combo, freed, BLK_MAX);
    for (e = 0; e < ext_n; e++) {
        INPUT down[4], up[4], k[1], rev[4];
        int nd = 0, nu = 0, i;
        WORD sc = (WORD)MapVirtualKeyA(combo->vk, MAPVK_VK_TO_VSC);
        DWORD kf = KEYEVENTF_SCANCODE;

        if (!sc) sc = (WORD)combo->vk;
        if (ext_list[e]) kf |= KEYEVENTF_EXTENDEDKEY;
        ZeroMemory(down, sizeof(down));
        ZeroMemory(up, sizeof(up));
        ZeroMemory(k, sizeof(k));
        ZeroMemory(rev, sizeof(rev));

        /* 左右必须分开：游戏的 <DebugKeys> 用的是 CTRL_L / CTRL_R 两种 token */
        if (combo->ctrl) {
            DWORD f = KEYEVENTF_SCANCODE | (combo->ctrl == 3 ? KEYEVENTF_EXTENDEDKEY : 0);
            down[nd].type = INPUT_KEYBOARD; down[nd].ki.wScan = 0x1D; down[nd].ki.dwFlags = f; nd++;
        }
        if (combo->alt) {
            DWORD f = KEYEVENTF_SCANCODE | (combo->alt == 3 ? KEYEVENTF_EXTENDEDKEY : 0);
            down[nd].type = INPUT_KEYBOARD; down[nd].ki.wScan = 0x38; down[nd].ki.dwFlags = f; nd++;
        }
        if (combo->shift) {
            down[nd].type = INPUT_KEYBOARD;
            down[nd].ki.wScan = (WORD)(combo->shift == 3 ? 0x36 : 0x2A);
            down[nd].ki.dwFlags = KEYEVENTF_SCANCODE;
            nd++;
        }
        if (combo->win) {
            down[nd].type = INPUT_KEYBOARD;
            down[nd].ki.wScan = (WORD)(combo->win == 3 ? 0x5C : 0x5B);
            down[nd].ki.dwFlags = KEYEVENTF_SCANCODE | KEYEVENTF_EXTENDEDKEY;
            nd++;
        }
        for (i = 0; i < nd; i++) {
            up[nu] = down[i];
            up[nu].ki.dwFlags = down[i].ki.dwFlags | KEYEVENTF_KEYUP;
            nu++;
        }

        /* ① 修饰键先按下，并让游戏至少看到一帧「Ctrl 按着」（v3.8.9: 30 -> 10） */
        if (nd) { SendInput((UINT)nd, down, sizeof(INPUT)); Sleep(10); }

        /* ② 主键按下 → ③ 按住 hold 毫秒（关键：跨过游戏一帧以上的采样）→ 抬起 */
        k[0].type = INPUT_KEYBOARD;
        k[0].ki.wScan = sc;
        k[0].ki.dwFlags = kf;
        if (SendInput(1, k, sizeof(INPUT)) == 1) sent++;
        Sleep(hold);
        k[0].ki.dwFlags = kf | KEYEVENTF_KEYUP;
        SendInput(1, k, sizeof(INPUT));
        Sleep(10);              /* v3.8.9: 20 -> 10 */

        /* ④ 修饰键逆序抬起 */
        for (i = 0; i < nu; i++) rev[i] = up[nu - 1 - i];
        if (nu) SendInput((UINT)nu, rev, sizeof(INPUT));
        Sleep(20);              /* v3.8.9: 40 -> 20；两个变体之间留间隔，免得被当成同一下 */
    }
    hotkeys_restore(freed, freed_n);
    logf_("inject: %s sent (%d variant(s), ext=%d%s, hold=%dms, %d hotkey(s) released)",
          combo->spec, sent, ext_list[0],
          ext_n > 1 ? (ext_list[1] ? ",1" : ",0") : "", hold, freed_n);
    return sent;
}

static const char* code_name(int c)
{
    switch (c) {
    case 1: return "injected->pass";
    case 2: return "modifier/vkpacket->pass";
    case 3: return "NOT-FOREGROUND->pass";
    case 4: return "table-lock-busy->pass";
    case 5: return "keyup->pass";
    case 6: return "no-match->pass";
    case 7: return "SWALLOW toggle";
    case 8: return "SWALLOW paste";
    case 9: return "SWALLOW debug";
    }
    return "?";
}

static void diag_drain(void)
{
    LONG w;
    if (!g_diag_hook) return;
    w = g_rec_w;
    while (g_rec_r != w && g_diag_left > 0) {
        HookRec* r = &g_rec[g_rec_r & 31];
        logf_("diag: vk=0x%02X flags=0x%02X fg=%d -> %s", r->vk, r->flags, r->fg_ok, code_name(r->code));
        g_rec_r++;
        g_diag_left--;
    }
    if (g_rec_r != w) g_rec_r = w;      /* budget used up: drop the rest */
}

static void diag_tick(void)
{
    ULONGLONG now;
    LONG c;

    if (!g_diag_hook) return;
    diag_drain();
    now = GetTickCount64();
    if (now - g_diag_last < 5000) return;
    g_diag_last = now;
    c = g_c_calls;
    if (c == g_c_calls_seen) return;
    g_c_calls_seen = c;
    logf_("diag: hook calls=%ld injected=%ld notfg=%ld lockbusy=%ld swallowed=%ld",
          c, g_c_inj, g_c_notfg, g_c_nocs, g_c_swallow);
}

/* ---------------- v2.3: console command case fixer / 命令大小写补正 ----------------
 *
 * The console matches command names case-sensitively and rejects HELP. We do NOT stop the user
 * from typing: we watch the console line (GetAsyncKeyState polling -- the hook cannot see this
 * game's keys), and right after the game rejected it we type the correctly-cased line again.
 * Dictionary = RCP_ConsoleCommands.txt next to the asi (generated from the human command table).
 *
 * 游戏严格区分大小写；我们不拦输入，而是在回车之后（游戏已经执行并报错完）补发一遍拼写正确的行。
 * 词表来自 asi 同目录的 RCP_ConsoleCommands.txt。任何没把握的情况一律「不补」。
 */

#define CMD_CAP 3072
#define CMD_LEN 48
#define LINE_CAP 240

static char g_cmd[CMD_CAP][CMD_LEN];
static char g_cmdk[CMD_CAP][CMD_LEN];        /* 紧凑键 */
static unsigned char g_badkey[CMD_CAP];      /* 紧凑键有歧义 */
static int  g_ord[CMD_CAP];                  /* 按紧凑键排序的下标 */
static void compact(const char* s, char* out, int cap);
static int  cmp_ord(const void* a, const void* b);
static int  g_cmd_n = 0;
static int  g_cmd_ok = 0;
static int  g_cmd_ambig = 0;

/* v3.6 S3: 命令名块（# >>> RCP-COMMANDS >>> … # <<< RCP-COMMANDS <<<）。
 * 只用来回答一个问题：这一行的**第一个词**是不是游戏真认识的命令（大小写逐字相同）。
 * 命中 = 游戏会执行、输入框由游戏自己清空，插件一下都不碰；
 * 不命中 = 游戏拒掉、文字留在框里，插件按行长度删掉。
 * 清单来自 t38 生成器（引擎段第二列 (null) 的命令 + 脚本命令），106 条。 */
#define CMDSET_MAX 256
static char g_cmd_names[CMDSET_MAX][CMD_LEN];
static int  g_cmd_names_n = 0;

/* v3.6 S3: 清空动作的调度状态 */
#define ERASE_MAX 512          /* 单行上限（字节数） */
#define ERASE_TOTAL_MAX 1024   /* 含残留时允许的总量（字节数） */
static volatile LONG g_char_seen = 0;      /* 每收到一条可打印 WM_CHAR +1：等待期间有新字符就放弃 */
static ULONGLONG g_erase_at = 0;           /* 计划动手的时刻（0 = 没有计划） */
static int  g_erase_n = 0;                 /* 要退格几次 */
static LONG g_erase_chars0 = 0;            /* 计划时的 g_char_seen 基线 */
/* v3.6 S3b: 输入框里"上次没删掉的残留字节数"。
 * 为什么要它：玩家在 120 ms 等待里接着敲下一条命令时，插件必须放弃删除（否则吃掉他新敲的字），
 * 但上一条被拒的文字仍留在框里，新敲的字就接在它后面。下次回车如果只按"本行长度"删，
 * 就会删到剩前面那条，玩家还得手动清。所以把没删掉的部分记下来，下次一起删。 */
static int  g_box_leftover = 0;

static char g_line[LINE_CAP + 1];
static int  g_line_n = 0;
static int  g_line_bad = 0;
/* v3.6 S2: 行长度追踪（给 S3「删掉被拒的那一行」用）。
 * g_len_chars = 本行收到的 WM_CHAR 个数，**不受 LINE_CAP 限制**：控制台每收一个字符就多一格，
 *              所以哪怕这一行超长、缓冲区只留了前 240 字，要退格的次数仍然是准的。
 * g_len_trust = 0 表示行内容被插件看不见的操作改过（Tab 补全 / ↑↓ 历史 / Insert / Delete），
 *              这时 g_len_chars 不再可信，**不许**按它删字（删错会吃掉玩家下一行）。
 * g_len_nonascii = 1 表示行里出现过非 ASCII 字符（输入法、中文粘贴），字符数与框里可能对不上。 */
static int  g_len_chars = 0;
static int  g_len_trust = 1;
static int  g_len_nonascii = 0;
/* v3.7t3: 是哪个键把本行判成「抓不全/内容被换过」，0 = 没有；0xFFFF = 抓取环溢出。
 * 只服务日志 —— 玩家报"这行没反应"时，看这一项就知道是 Tab 补全、↑ 历史还是 Insert。 */
static UINT g_trust_vk = 0;
static int  g_ctrl_seen = 0;   /* v3.6.3: 本行已记过一次"忽略控制字符"，只记一行，不刷日志 */
static BYTE g_prev_key[256];
static ULONGLONG g_cap_mute_until = 0;
static char g_resend[LINE_CAP + 1];
static int  g_resend_back = 0;   /* 补发前要按几次退格（清掉失败那行） */
static ULONGLONG g_resend_at = 0;

static int is_tok_char(int c)
{
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
           (c >= '0' && c <= '9') || c == '_' || c == '.' || c == '(' || c == ')';
}

static int tok_valid(const char* t)
{
    int n = 0;
    if (!t || !t[0]) return 0;
    if (!((t[0] >= 'A' && t[0] <= 'Z') || (t[0] >= 'a' && t[0] <= 'z') || t[0] == '_')) return 0;
    while (t[n]) {
        if (!is_tok_char(t[n])) return 0;
        n++;
        if (n >= CMD_LEN) return 0;
    }
    return n >= 2;
}

static void str_lower(const char* s, char* out, int cap)
{
    int i = 0;
    while (s[i] && i < cap - 1) {
        char c = s[i];
        if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
        out[i] = c;
        i++;
    }
    out[i] = 0;
}

/* v3.6 S3: 从同一份 RCP_ConsoleCommands.txt 里取 # >>> RCP-COMMANDS >>> 块（107 行以内）。
 * 找不到块 = 老文件 → 命令名清单为空 → 清空功能自动关闭（只影响 EraseRejected）。 */
static void load_command_names(const char* buf, int len)
{
    int i = 0;
    int in = 0;

    g_cmd_names_n = 0;
    if (!buf || len <= 0) return;
    while (i < len) {
        char line[128];
        int n = 0;

        while (i < len && (buf[i] == '\r' || buf[i] == '\n')) i++;
        if (i >= len) break;
        while (i < len && buf[i] != '\r' && buf[i] != '\n' && n < (int)sizeof(line) - 1) line[n++] = buf[i++];
        while (i < len && buf[i] != '\r' && buf[i] != '\n') i++;
        line[n] = 0;

        if (line[0] == '#' && strstr(line, ">>> RCP-COMMANDS")) { in = 1; continue; }
        if (line[0] == '#' && strstr(line, "<<< RCP-COMMANDS")) { in = 0; continue; }
        if (!in || !line[0] || line[0] == '#') continue;
        if (!tok_valid(line)) continue;
        if (g_cmd_names_n >= CMDSET_MAX) break;
        lstrcpynA(g_cmd_names[g_cmd_names_n], line, CMD_LEN);
        g_cmd_names_n++;
    }
    if (in) {
        logf_("commands: RCP-COMMANDS block not closed -> command-name list ignored");
        g_cmd_names_n = 0;
    }
    logf_("commands: %d command name(s) for rejected-line erase (%s)",
          g_cmd_names_n, g_cmd_names_n ? "on" : "off");
}

/* 每行一个词条；'#' 注释、空行忽略；不足 50 条视为文件损坏 → 整条功能关闭 */
static void load_command_table(void)
{
    char path[MAX_PATH];
    char* buf = NULL;
    int len = 0, i = 0, j, dup;

    g_cmd_n = 0;
    g_cmd_ok = 0;
    g_cmd_ambig = 0;
    g_cmd_names_n = 0;

    _snprintf(path, sizeof(path), "%s\\RCP_ConsoleCommands.txt", g_dir);
    if (!read_text_file(path, &buf, &len)) {
        logf_("commands: RCP_ConsoleCommands.txt not found next to the asi -> case fix disabled");
        return;
    }
    if (len > 2 && buf[0] && buf[1] == 0) {
        logf_("commands: file looks UTF-16 -> case fix disabled");
        HeapFree(GetProcessHeap(), 0, buf);
        return;
    }
    while (i < len && g_cmd_n < CMD_CAP) {
        char line[128];
        int n = 0;
        char* p;

        while (i < len && (buf[i] == '\r' || buf[i] == '\n')) i++;
        if (i >= len) break;
        while (i < len && buf[i] != '\r' && buf[i] != '\n' && n < (int)sizeof(line) - 1)
            line[n++] = buf[i++];
        while (i < len && buf[i] != '\r' && buf[i] != '\n') i++;
        line[n] = 0;

        p = line;
        while (*p == ' ' || *p == '\t') p++;
        n = (int)strlen(p);
        while (n > 0 && (p[n - 1] == ' ' || p[n - 1] == '\t' || p[n - 1] == '\r')) p[--n] = 0;
        if (!p[0] || p[0] == '#') continue;
        if (!tok_valid(p)) continue;

        dup = 0;
        for (j = 0; j < g_cmd_n; j++) {
            if (!strcmp(g_cmd[j], p)) { dup = 1; break; }
        }
        if (dup) continue;

        lstrcpynA(g_cmd[g_cmd_n], p, CMD_LEN);
        compact(p, g_cmdk[g_cmd_n], CMD_LEN);
        g_badkey[g_cmd_n] = 0;
        g_ord[g_cmd_n] = g_cmd_n;
        g_cmd_n++;
    }
    load_command_names(buf, len);      /* v3.6 S3: 命令名块，必须在 HeapFree 之前读 */
    HeapFree(GetProcessHeap(), 0, buf);

    for (i = 0; i < g_cmd_n; i++) {
        for (j = i + 1; j < g_cmd_n; j++) {
            if (!strcmp(g_cmdk[i], g_cmdk[j]) && strcmp(g_cmd[i], g_cmd[j])) {
                g_badkey[i] = 1;
                g_badkey[j] = 1;
                g_cmd_ambig++;
            }
        }
    }
    qsort(g_ord, (size_t)g_cmd_n, sizeof(g_ord[0]), cmp_ord);
    if (g_cmd_n < 50) {
        logf_("commands: only %d entries -> treated as broken, case fix disabled", g_cmd_n);
        g_cmd_n = 0;
        return;
    }
    g_cmd_ok = 1;
    logf_("commands: %d entries from <game>\\RCP_ConsoleCommands.txt (ambiguous %d, case fix %s)",
          g_cmd_n, g_cmd_ambig, g_case_fix ? "on" : "off");
}

/* 紧凑化：小写 + 去掉 _ - . ( ) , 与空格。
   'WeaTher Sunny_Full' / 'weather sunny full' / 'WEATHER SUNNY-FULL' 都压成同一个键。 */
static void compact(const char* s, char* out, int cap)
{
    int n = 0;
    for (; s && *s && n < cap - 1; s++) {
        char c = *s;
        if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
        if (c == '_' || c == '-' || c == '.' || c == '(' || c == ')' ||
            c == ',' || c == ' ' || c == '\t') continue;
        out[n++] = c;
    }
    out[n] = 0;
}

static int cmp_ord(const void* a, const void* b)
{
    int ia = *(const int*)a;
    int ib = *(const int*)b;
    int r = strcmp(g_cmdk[ia], g_cmdk[ib]);
    if (r) return r;
    return strcmp(g_cmd[ia], g_cmd[ib]);
}

/* v3.6.3（用户 2026-11-22 定）：只认这三组别名，别的一律不猜。
 * sunny 有 3 个候选（Sunny_Full / Sunny_Half / Sunny_Half_02），storm 有 2 个（Stormy / Stormy_Rain），
 * fog 有 2 个（Foggy / Foggy_Rain）—— 光靠"唯一前缀"定不下来，所以这里写死玩家实际会用的那个。 */
static const char* const k_alias[][2] = {
    { "sunny", "Sunny_Full" },
    { "storm", "Stormy" },
    { "fog",   "Foggy" },
};

static int word_index_of_name(const char* name)
{
    int i;
    for (i = 0; i < g_cmd_n; i++) if (!strcmp(g_cmd[i], name)) return i;
    return -1;
}

/* 是否是 106 条真命令名之一（忽略大小写） */
static int is_cmd_name(const char* w)
{
    int i;
    if (!w || !w[0]) return 0;
    for (i = 0; i < g_cmd_names_n; i++) if (!lstrcmpiA(g_cmd_names[i], w)) return 1;
    return 0;
}

/* 别名的紧凑键和目标下标，第一次用到时算一遍（词表加载完之后才准） */
static char g_alias_key[sizeof(k_alias) / sizeof(k_alias[0])][CMD_LEN];
static int  g_alias_idx[sizeof(k_alias) / sizeof(k_alias[0])];
static int  g_alias_ready = 0;

static void alias_build(void)
{
    unsigned a;
    for (a = 0; a < sizeof(k_alias) / sizeof(k_alias[0]); a++) {
        compact(k_alias[a][0], g_alias_key[a], CMD_LEN);
        g_alias_idx[a] = word_index_of_name(k_alias[a][1]);
    }
    g_alias_ready = 1;
}

/* 紧凑键 → 别名目标在词典里的下标；没有别名返回 -1 */
static int alias_index(const char* key)
{
    char k[CMD_LEN];
    unsigned a;

    if (!g_alias_ready) alias_build();
    compact(key, k, sizeof(k));
    if (!k[0]) return -1;
    for (a = 0; a < sizeof(k_alias) / sizeof(k_alias[0]); a++) {
        if (g_alias_idx[a] < 0) continue;
        if (!strcmp(k, g_alias_key[a])) return g_badkey[g_alias_idx[a]] ? -1 : g_alias_idx[a];
        /* v3.6.4: 别名的前 3 个字母也认（sun→sunny、sto→storm、fog→fog），
           长度 ≥3 才算，免得 "su" 这种半个词也算数。 */
        if (strlen(k) >= 3 && strlen(k) < strlen(g_alias_key[a]) &&
            !strncmp(k, g_alias_key[a], strlen(k)))
            return g_badkey[g_alias_idx[a]] ? -1 : g_alias_idx[a];
    }
    return -1;
}

/* 按紧凑键查词；同一键对应两种规范拼写 → 视为查不到（不猜）。
 * v3.6.3: 查不到时再看别名表（sunny/storm/fog）。 */
static int word_find(const char* key)
{
    int lo = 0, hi = g_cmd_n - 1;
    if (!g_cmd_ok || !key[0]) return -1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        int r = strcmp(key, g_cmdk[g_ord[mid]]);
        if (r == 0) {
            int idx = g_ord[mid];
            return g_badkey[idx] ? -1 : idx;
        }
        if (r < 0) hi = mid - 1;
        else lo = mid + 1;
    }
    return alias_index(key);
}

static int is_freeform_word(const char* w)
{
    return !lstrcmpiA(w, "CameraDump") || !lstrcmpiA(w, "SetVegWindParams");
}

/* 整行压缩 → 贪心切词 → 用词典里的规范拼写拼回。
   成功 1；任何一段认不出返回 0（整行不补，不猜）。 */
static int build_corrected(const char* typed, char* out, int cap, int* words)
{
    char comp[LINE_CAP * 2 + 1];
    char sub[CMD_LEN + 1];
    int n, i = 0, o = 0, first = 1, freeform = 0;

    out[0] = 0;
    if (words) *words = 0;
    if (!typed) return 0;
    compact(typed, comp, sizeof(comp));
    n = (int)strlen(comp);
    if (n < 2) return 0;

    while (i < n) {
        int best = -1, bestlen = 0, len, maxlen;
        if (freeform) break;
        maxlen = n - i;
        if (maxlen > CMD_LEN - 1) maxlen = CMD_LEN - 1;
        for (len = maxlen; len >= 2; len--) {
            memcpy(sub, comp + i, (size_t)len);
            sub[len] = 0;
            best = word_find(sub);
            if (best >= 0) { bestlen = len; break; }
        }
        if (best < 0) {
            if (comp[i] >= '0' && comp[i] <= '9') {
                int j = i;
                while (j < n && comp[j] >= '0' && comp[j] <= '9') j++;
                if (o + (j - i) + 2 >= cap) return 0;
                if (o) out[o++] = ' ';
                memcpy(out + o, comp + i, (size_t)(j - i));
                o += j - i;
                out[o] = 0;
                i = j;
                if (words) (*words)++;
                continue;
            }
            return 0;
        }
        if (o + (int)strlen(g_cmd[best]) + 2 >= cap) return 0;
        if (o) out[o++] = ' ';
        strcpy(out + o, g_cmd[best]);
        o += (int)strlen(g_cmd[best]);
        out[o] = 0;
        if (first && is_freeform_word(g_cmd[best])) freeform = 1;
        first = 0;
        if (words) (*words)++;
        i += bestlen;
    }
    if (freeform) {
        const char* sp = strchr(typed, ' ');
        while (sp && *sp == ' ') sp++;
        if (sp && *sp && o + (int)strlen(sp) + 2 < cap) {
            out[o++] = ' ';
            strcpy(out + o, sp);
        }
    }
    return out[0] ? 1 : 0;
}

/* ---------------- v3.6.3/3.6.4: 首词容错（唯一前缀 / 近似匹配 / 别名） ---------------- */

/* 大小写不敏感的编辑距离；超过 cap 就返回 cap+1（省得算完整矩阵） */
static int edit_distance_capped(const char* a, const char* b, int cap)
{
    int la = (int)strlen(a), lb = (int)strlen(b), i, j;
    int prev[CMD_LEN + 2], cur[CMD_LEN + 2];

    if (la > CMD_LEN || lb > CMD_LEN) return cap + 1;
    if (la - lb > cap || lb - la > cap) return cap + 1;
    for (j = 0; j <= lb; j++) prev[j] = j;
    for (i = 1; i <= la; i++) {
        cur[0] = i;
        for (j = 1; j <= lb; j++) {
            char ca = a[i - 1], cb = b[j - 1];
            int sub;
            if (ca >= 'A' && ca <= 'Z') ca = (char)(ca - 'A' + 'a');
            if (cb >= 'A' && cb <= 'Z') cb = (char)(cb - 'A' + 'a');
            sub = prev[j - 1] + (ca != cb);
            cur[j] = prev[j] + 1;
            if (cur[j - 1] + 1 < cur[j]) cur[j] = cur[j - 1] + 1;
            if (sub < cur[j]) cur[j] = sub;
        }
        for (j = 0; j <= lb; j++) prev[j] = cur[j];
    }
    return prev[lb];
}

/* 危险命令：纠正**会换掉命令本身**时不自动补发（只改大小写/参数的不受影响）。 */
static const char* const k_danger[] = {
    "quit", "edit", "mapedit", "dispose", "defeat", "endboss",
    "game.forcecrash", "game.forcefloatexception",
};

static int is_dangerous(const char* name)
{
    unsigned i;
    for (i = 0; i < sizeof(k_danger) / sizeof(k_danger[0]); i++)
        if (!lstrcmpiA(k_danger[i], name)) return 1;
    return 0;
}

/* 首词容错：只拿 106 条真命令名当候选。
 * 顺序 = 逐字（忽略大小写）→ 唯一前缀 → 近似匹配（档位决定容几个错）；多个候选一律不猜。
 * （别名只作用于参数词，见 word_find；命令名没有别名。） */
static int cmd_name_loose(const char* tok, char* out, int cap)
{
    char low[CMD_LEN], cand[CMD_LEN];
    int i, n, pref_hits = 0, best, hits, maxd, guard2;

    if (!tok || !tok[0] || !g_cmd_names_n) return 0;
    str_lower(tok, low, sizeof(low));
    n = (int)strlen(low);
    if (n < 1) return 0;

    /* 1) 逐字（忽略大小写） */
    for (i = 0; i < g_cmd_names_n; i++)
        if (!lstrcmpiA(g_cmd_names[i], tok)) { lstrcpynA(out, g_cmd_names[i], cap); return 1; }

    /* 2) 唯一前缀 */
    for (i = 0; i < g_cmd_names_n; i++) {
        char wl[CMD_LEN];
        str_lower(g_cmd_names[i], wl, sizeof(wl));
        if (strncmp(wl, low, (size_t)n)) continue;
        pref_hits++;
        lstrcpynA(cand, g_cmd_names[i], sizeof(cand));
    }
    if (pref_hits == 1) { lstrcpynA(out, cand, cap); return 1; }
    if (pref_hits > 1) return 0;          /* 前缀不唯一 → 不猜 */

    /* 3) 近似匹配。短词（≤4）只容 1 个错，避免 god/goto、give/time 这类短词互串；
       长词要求前两个字母相同，normal 容 2 个错，strong 且 ≥8 字母容 3 个错。 */
    if (g_fix_tier <= 0) return 0;
    if (n <= 4) { maxd = 1; guard2 = 0; }
    else { maxd = (g_fix_tier >= 2 && n >= 8) ? 3 : 2; guard2 = 1; }

    best = maxd + 1;
    hits = 0;
    for (i = 0; i < g_cmd_names_n; i++) {
        char wl[CMD_LEN];
        int d;
        if (guard2) {
            str_lower(g_cmd_names[i], wl, sizeof(wl));
            if (wl[0] != low[0] || wl[1] != low[1]) continue;   /* 前两字母必须相同 */
        }
        d = edit_distance_capped(low, g_cmd_names[i], maxd);
        if (d > maxd) continue;
        if (d < best) { best = d; hits = 1; lstrcpynA(cand, g_cmd_names[i], sizeof(cand)); }
        else if (d == best) hits++;
    }
    if (hits == 1) { lstrcpynA(out, cand, cap); return 1; }
    if (hits > 1) return 0;

    /* 4) 长词连"前两字母"都没对上（例如把第二个字母打错）：退一步，只容 1 个错 */
    if (guard2) {
        hits = 0;
        for (i = 0; i < g_cmd_names_n; i++) {
            if (edit_distance_capped(low, g_cmd_names[i], 1) > 1) continue;
            hits++;
            lstrcpynA(cand, g_cmd_names[i], sizeof(cand));
        }
        if (hits == 1) { lstrcpynA(out, cand, cap); return 1; }
    }
    return 0;
}

/* 整行纠正的第二遍：第一遍（逐字切词）失败时才走这里 —— 首词做容错，
 * 余下部分仍走逐字切词（别名已生效）。返回 0 = 没把握，不补。 */
static int build_corrected_loose(const char* typed, char* out, int cap, int* words)
{
    char head[CMD_LEN], fixed[LINE_CAP + 1], tail[LINE_CAP * 2 + 1];
    const char* p;
    int n = 0, w2 = 0;

    if (words) *words = 0;
    if (!typed) return 0;
    p = typed;
    while (*p == ' ' || *p == '\t') p++;
    while (p[n] && p[n] != ' ' && p[n] != '\t') {
        if (n >= CMD_LEN - 1) return 0;
        head[n] = p[n];
        n++;
    }
    head[n] = 0;
    if (n < 3) return 0;                       /* 太短（'g'、'go'）：不猜 */
    if (!cmd_name_loose(head, fixed, sizeof(fixed))) return 0;

    p += n;
    while (*p == ' ' || *p == '\t') p++;
    if (*p) {
        int need;

        if (!build_corrected(p, tail, sizeof(tail), &w2)) return 0;
        need = (int)strlen(fixed) + 1 + (int)strlen(tail);
        /* v3.9.3: 同时夹住 fixed 自己的大小 —— 原来只跟 cap 比，调用方 cap 比 fixed 大时
           会把 fixed（LINE_CAP+1）写穿。 */
        if (need >= cap || need >= (int)sizeof(fixed)) return 0;
        strcat(fixed, " ");
        strcat(fixed, tail);
        if (words) *words = 1 + w2;
    } else if (words) {
        *words = 1;
    }
    lstrcpynA(out, fixed, cap);
    return 1;
}

/* ================= v2.6 LEGACY poll path — part 1/2 =================
 * 只服务两处：① ini 里 CaptureMode=poll；② WH_GETMESSAGE 装不上时的自动兜底。
 * 不要在这上面加功能，也不要顺手删掉：它是消息钩子失效时唯一的救场路子
 * （用户 2026-11-12 明确要求「留着当备用」，不设删除计划）。
 * 本段（到 is_ignorable_vk 结束）+ part 2/2（handle_capture_key → capture_tick）才是 legacy；
 * 夹在中间的 queue_resend 是**共用**的（消息法也走它），别一起动。
 * 已知缺陷：Shift 靠 20ms 采样推断，'_' 会记成 '-'、'1' 会记成 '!' —— 正是 v2.7 消息法要解决的。
 * ================================================================== */

/* VK → 字符。字母按真实大小写（Shift 长按，采样可靠）；数字与符号一律取「未上档」——
   Shift 按下/松开只差几十毫秒，轮询采样必然错位（v2.5 的 '_'→'-'、'1'→'!' 就是这么来的）。
   分隔符差异由 compact() 兜住。 */
static int vk_to_char(UINT vk, int shift)
{
    if (vk >= 'A' && vk <= 'Z') return shift ? (int)vk : (int)(vk - 'A' + 'a');
    if (vk >= '0' && vk <= '9') return (int)vk;
    switch (vk) {
    case VK_SPACE:      return ' ';
    case VK_OEM_MINUS:  return '-';
    case VK_OEM_PERIOD: return '.';
    case VK_OEM_COMMA:  return ',';
    case VK_OEM_1:      return ';';
    case VK_OEM_7:      return '\'';
    case VK_OEM_4:      return '[';
    case VK_OEM_6:      return ']';
    }
    return 0;
}

static int is_ignorable_vk(UINT vk)
{
    if (vk >= VK_F1 && vk <= VK_F12) return 1;
    switch (vk) {
    case VK_SHIFT: case VK_LSHIFT: case VK_RSHIFT:
    case VK_CONTROL: case VK_LCONTROL: case VK_RCONTROL:
    case VK_MENU: case VK_LMENU: case VK_RMENU:
    case VK_LWIN: case VK_RWIN: case VK_CAPITAL: case VK_NUMLOCK:
    case VK_LEFT: case VK_RIGHT: case VK_HOME: case VK_END:
    case VK_PRIOR: case VK_NEXT: case VK_INSERT: case VK_DELETE:
    case VK_LBUTTON: case VK_RBUTTON: case VK_MBUTTON:
    case VK_OEM_102:
    case VK_OEM_3:        /* '^' = 控制台开关，不会插入字符 */
        return 1;
    }
    return 0;
}

/* v3.6.3: first_word_of 定义在后面的"被拒指令清空"那段，补发前要用它校验首词 */
static int first_word_of(const char* line, char* out, int cap);

/* v3.6 S3: 返回 1 = 已经排了补发（补发自己会删掉失败那行，所以不用再清空） */
static int queue_resend(void)
{
    char fixed[LINE_CAP + 1];
    char norm[LINE_CAP + 1];
    int words = 0, i, n = 0;

    if (g_line_bad) {
        logf_("case: line \"%s\" skipped (unsupported keys)", g_line);
        return 0;
    }
    if (g_line_n < 2) return 0;
    if (!build_corrected(g_line, fixed, sizeof(fixed), &words)) {
        /* v3.6.3: 逐字切词切不动 → 走首词容错（拼错一位 / 别名 / 唯一前缀）；两个候选以上仍然不猜 */
        if (!build_corrected_loose(g_line, fixed, sizeof(fixed), &words)) {
            logf_("case: line \"%s\" not resolvable, nothing resent", g_line);
            return 0;
        }
    }
    /* v3.6.3/3.6.4: 补出去的第一段必须是真命令名；若纠正会**换掉命令本身**且目标是危险命令，
       就不补（只改大小写/参数不在此列）。 */
    if (g_cmd_names_n > 0) {
        char fw[CMD_LEN], tw[CMD_LEN];
        if (!first_word_of(fixed, fw, sizeof(fw)) || !is_cmd_name(fw)) {
            logf_("case: corrected \"%s\" does not start with a command, nothing resent", fixed);
            return 0;
        }
        if (!first_word_of(g_line, tw, sizeof(tw))) tw[0] = 0;
        if (lstrcmpiA(tw, fw) && is_dangerous(fw)) {
            logf_("case: corrected command \"%s\" is on the danger list, not resent", fw);
            return 0;
        }
    }
    /* 抓不到 Shift，'_' 会被记成 '-'；比较前把 '-' 归一成 '_'，其余逐字比较（大小写要保留） */
    for (i = 0; g_line[i] && n < (int)sizeof(norm) - 1; i++) {
        char c = g_line[i];
        if (c == '-') c = '_';
        norm[n++] = c;
    }
    norm[n] = 0;
    if (!strcmp(norm, fixed)) {
        logf_("case: line \"%s\" already canonical, nothing to resend", norm);
        return 0;
    }
    lstrcpynA(g_resend, fixed, sizeof(g_resend));
    g_resend_back = g_line_n;
    g_resend_at = GetTickCount64() + (ULONGLONG)g_case_delay;
    logf_("case: typed \"%s\" -> resend \"%s\" (%d word, del %d)", norm, g_resend, words, g_resend_back);
    return 1;
}

/* ---------------- v3.6 S3: 被拒指令自动清空 ----------------
 *
 * 实测（用户 2026-11-21）：
 *   give aaa / goto aaa / Weather aaa / god 1 / god aaa —— 命令名对，参数乱填也照执行，输入框由游戏清空；
 *   weather（小写）/ tgm / Hlp_Story_Teleporter_Harbour / 中文 —— 报"未被执行"，文字留在框里。
 * 所以判据只有一个：**首词是否逐字命中命令名清单**（大小写敏感）。命中一律不碰，不命中才按抓到的
 * 字符数删。全部失败方向都朝"不删"倒：删错会吃掉玩家下一行，留字只是难看。
 *
 * 顺序（都在回车那一刻发生）：
 *   1) bethesda_dispatch 接管的行（tcl/tfc/…）→ 映射层自己清行，不在这里处理；
 *   2) queue_resend 排了补发 → 补发前会删掉失败那行，也不处理；
 *   3) 其余 → erase_try() 判一次，命中清单就不动，不命中就等 EraseDelayMs 后删。
 */

/* 取第一个词（到空格/制表符），返回长度 */
static int type_right(void);       /* v3.6 S3: 定义在键入那段，清空要用 */
static int type_backspace(void);

static int first_word_of(const char* line, char* out, int cap)
{
    int i = 0, n = 0;

    if (!line || !out || cap <= 0) return 0;
    out[0] = 0;
    while (line[i] == ' ' || line[i] == '\t') i++;
    while (line[i] && line[i] != ' ' && line[i] != '\t') {
        if (n < cap - 1) out[n++] = line[i];
        i++;
    }
    out[n] = 0;
    return n;
}

/* 首词是否逐字命中命令名（大小写敏感 —— 游戏就是这样） */
static int is_exact_command(const char* w)
{
    int i;

    if (!w || !w[0] || !g_cmd_names_n) return 0;
    for (i = 0; i < g_cmd_names_n; i++) {
        if (!strcmp(g_cmd_names[i], w)) return 1;
    }
    return 0;
}

/* 该不该删、删几个字。返回 0 = 不删，>0 = 删这么多个字。
 * why / noteworthy 只服务日志和单测：noteworthy=1 表示"本来可以删、但因为没把握放弃了"，值得记一行。 */
static int erase_decide(const char* line, int len, int trust, int nonascii,
                        int will_resend, int leftover, const char** why, int* noteworthy)
{
    char w[CMD_LEN];

    if (why) *why = "";
    if (noteworthy) *noteworthy = 0;
    if (!g_erase_on) { if (why) *why = "EraseRejected=0"; return 0; }
    if (!g_cmd_names_n) { if (why) *why = "no command-name list"; return 0; }
    if (will_resend) { if (why) *why = "case fix will resend"; return 0; }
    if (len <= 0) { if (why) *why = "empty line"; return 0; }
    /* v3.7t3: trust=0 只说明「框里可能还有我们没抓到的字」（Tab 补全 / ↑↓ 历史 / Insert / Delete）。
       以前这里直接放弃 —— 被拒的行就一直留在输入框里，玩家看到的是「回车没反应、字还在」。
       erase_now 本来就按 2n+12 过冲，多出来的退格落在空行上不产生效果，所以照删更符合预期；
       框里若确实比抓到的更长，尾部可能剩一点，日志里记 trust_vk 便于追查。 */
    if (!trust) { if (why) *why = "line not fully captured (clearing anyway)"; if (noteworthy) *noteworthy = 1; }
    if (len > ERASE_TOTAL_MAX) { if (why) *why = "line too long"; if (noteworthy) *noteworthy = 1; return 0; }

    /* 框里还留着上次没删掉的残留：这一行的首词其实接在残留后面，游戏必然拒绝 → 整框一起删 */
    if (leftover > 0) {
        if (why) *why = "box still holds an earlier rejected line";
        return len;
    }

    if (nonascii) { if (why) *why = "line has non-ASCII"; if (noteworthy) *noteworthy = 1; }   /* 只记，不拦 */

    if (!first_word_of(line, w, sizeof(w))) { if (why) *why = "no first word"; return 0; }
    if (is_exact_command(w)) { if (why) *why = "first word is a command"; return 0; }
    if (why) *why = "first word is not a command";
    return len;
}

/* 回车后调用；will_resend = 大小写补正是否已经排了补发 */
static void erase_try(int will_resend)
{
    const char* why = "";
    int noteworthy = 0;
    int len = g_len_chars + g_box_leftover;      /* 框里实际有多少字节 */
    int n;

    /* 框里有残留时不能补发：补发只删本行，残留还在，补出去的命令会接在垃圾后面、再被拒一次 */
    if (g_box_leftover > 0 && will_resend) {
        g_resend_at = 0;
        g_resend_back = 0;
        will_resend = 0;
        logf_("erase: cancelled the case fix, the box still holds an earlier rejected line");
    }

    n = erase_decide(g_line, len, g_len_trust, g_len_nonascii,
                     will_resend, g_box_leftover, &why, &noteworthy);

    if (n <= 0) {
        if (noteworthy) logf_("erase: left \"%s\" alone (%s, %d byte(s) still in the box)",
                              g_line, why, g_box_leftover);
        return;
    }
    g_erase_n = n;
    g_erase_chars0 = g_char_seen;
    g_erase_at = GetTickCount64() + (ULONGLONG)g_erase_delay;
    g_box_leftover = 0;                          /* 现在由 g_erase_n 记着，删多少算多少 */
    logf_("erase: \"%s\" rejected (%s) -> clearing %d char(s) in %d ms",
          g_line, why, n, g_erase_delay);
}

/* 真正动手：先把光标推到行尾，再退格。每退一格之前检查玩家有没有开始打字。
 *
 * v3.6 S3f 两个关键修正：
 * 1) **静音窗口只覆盖注入本身**。以前是 700 ms + 20 ms/键（一次删 20 个字就静音 1.1 秒），
 *    玩家紧接着敲下一条命令时，前几百毫秒的字符全被当成"自己注入的键"丢掉了 —— 于是下一条
 *    只抓到几个字符，只删掉几个。这正是用户 2026-11-21 观察到的现象。
 * 2) **按固定量多退**：抓到的字数可能少于框里真实字数（粘贴 76 个只抓到 64 个），所以多发
 *    n+12 个退格，多出来的落在空行上不产生效果。v3.8.5 从 2n+12 收到 n+12（快一倍）：
 *    注入变快之后 2 倍余量已不必要；真出现"删不干净"再回退。 */
static void erase_now(int n)
{
    int i, total, arrows, mute, dropped = 0;

    if (n <= 0) return;
    if (n > ERASE_TOTAL_MAX) n = ERASE_TOTAL_MAX;
    total = n + ERASE_OVERSHOOT;             /* v3.8.6: 12 -> 5 */
    if (total > ERASE_TOTAL_MAX * 2) total = ERASE_TOTAL_MAX * 2;
    /* v3.6.2: 右方向键**不能**省。它必须过冲（比框里真实字数多按）才算安全 ——
       插件数到的字数可能少于框里实际字节数（实测粘贴 76 个只抓到 64 个，原因是那时丢了抓取记录），
       按少了光标顶不到行尾，退格就只删掉光标左边一半、右半截留在框里，比不删更糟。
       所以首次实现里的 n+2 已撤回，这里仍用 total 当过冲量。省下来的记数问题交给下面抽水。 */
    arrows = total;
    /* v3.8.6: 静音 = 实际发键时间（每键 g_key_delay_ms）+ ini 余量（MuteMarginMs）。
       玩家要是把余量调到 0，尾巴可能漏出静音期 —— 那时看日志里 dropped 和 storm 两行。 */
    mute = (arrows + total) * key_gap_ms() + g_mute_margin_ms;
    g_cap_mute_until = GetTickCount64() + (ULONGLONG)mute;   /* 只盖住注入本身 */
    for (i = 0; i < arrows; i++) {
        if (!type_right()) dropped++;                /* v2.5: 光标可能不在行尾 */
        Sleep(g_key_delay_ms);
        if ((i & 31) == 31) cap_drain();             /* v3.6.2: 边发边抽，别灌爆环形缓冲 */
    }
    for (i = 0; i < total; i++) {
        if (g_char_seen != g_erase_chars0) {
            g_box_leftover = total - i;              /* 没删完的部分留给下一行一起删 */
            logf_("erase: aborted after %d of %d char(s) - you started typing (%d left in the box)",
                  i, total, g_box_leftover);
            return;
        }
        if (!type_backspace()) dropped++;
        Sleep(g_key_delay_ms);
        /* v3.6.2: 抽缓冲和发键跑在同一个工作线程上，发键这段时间没人抽水，环就被自己的按键灌满
           （实机掉过 580 条记录，整行因此不敢删）。每发 32 键自己抽一次，环里就攒不住。 */
        if ((i & 31) == 31) cap_drain();
    }
    g_box_leftover = 0;
    logf_("erase: cleared %d char(s) -> %d right-arrows + %d backspaces (+%d overshoot, dropped %d), mute %d ms",
          n, arrows, total, total - n, dropped, mute);
}

/* worker 调用：到点就删；中间有任何不确定就放弃（放弃时把没删掉的字节数记下来） */
static void erase_tick(void)
{
    int n;

    if (!g_erase_at) return;
    if (g_char_seen != g_erase_chars0) {
        g_box_leftover = g_erase_n;              /* 玩家已经开始敲下一行了：整条都还在框里 */
        logf_("erase: cancelled - new keystrokes arrived while waiting (%d byte(s) left in the box)",
              g_box_leftover);
        g_erase_at = 0;
        g_erase_n = 0;
        return;
    }
    if (!g_console_visible) {
        logf_("erase: cancelled - console closed");
        g_erase_at = 0;
        g_erase_n = 0;
        g_box_leftover = 0;                      /* 控制台关掉，行也没了 */
        return;
    }
    if (!g_active_wanted()) {
        g_box_leftover = g_erase_n;
        logf_("erase: cancelled - game not in foreground (%d byte(s) left in the box)", g_box_leftover);
        g_erase_at = 0;
        g_erase_n = 0;
        return;
    }
    if (GetTickCount64() < g_erase_at) return;
    g_erase_at = 0;
    n = g_erase_n;
    g_erase_n = 0;
    if (n <= 0) return;
    if (any_modifier_down()) {
        g_box_leftover = n;
        logf_("erase: cancelled - a modifier key is held (%d byte(s) left in the box)", n);
        return;
    }
    erase_now(n);
}

/* ================= v2.6 LEGACY poll path — part 2/2 =================
 * g_watch(50 键) / g_poison(31 键) / edge_down / capture_prime / capture_tick 只服务轮询模式。
 * 20 ms 采样、污染表、「按到就整行作废」都是 v2.6 的历史包袱 —— 不要再往里加键；
 * 消息法（v2.7）不需要这些表，它直接读 WM_CHAR。
 * ================================================================== */

static void cap_line_reset(void);   /* v3.6 S2: 定义在消息法那段，轮询法也要用 */

static void handle_capture_key(UINT vk, int shift, int caps)
{
    int c;
    switch (vk) {
    case VK_RETURN:
        if (g_line_n > 0 && !g_line_bad) {
            if (!bethesda_dispatch(g_line)) erase_try(queue_resend());   
        } else if (g_line_bad) {
            erase_try(0);                                                 /* v3.6 S3c: 坏行也要清 */
        }
        if (!g_len_trust || g_len_nonascii || g_len_chars != g_line_n) {
            logf_("line: %d char(s) counted, buffer %d, trust=%d, nonascii=%d, trust_vk=0x%02X (poll mode)",
                  g_len_chars, g_line_n, g_len_trust, g_len_nonascii, g_trust_vk);
        }
        cap_line_reset();
        return;
    case VK_BACK:
        if (g_line_n > 0) g_line[--g_line_n] = 0;
        if (g_len_chars > 0) g_len_chars--;
        return;
    case VK_ESCAPE:
        cap_line_reset();
        return;
    case VK_TAB:      /* 补全 */
    case VK_UP:       /* 历史 */
    case VK_DOWN:
        g_line_bad = 1;   /* 这一行不是我们抓的，整行作废 */
        g_len_trust = 0;
        g_trust_vk = vk;  /* v3.7t3: 记下是哪个键 */
        return;
    }
    if (is_ignorable_vk(vk)) return;
    c = vk_to_char(vk, shift ^ caps);
    if (!c) { g_line_bad = 1; g_len_trust = 0; g_trust_vk = vk; return; }
    g_len_chars++;
    if (g_line_n < LINE_CAP) {
        g_line[g_line_n++] = (char)c;
        g_line[g_line_n] = 0;
    } else {
        g_line_bad = 1;
    }
}

/* 要抓的键（命令里会出现的那些） */
static const UINT g_watch[] = {
    'A','B','C','D','E','F','G','H','I','J','K','L','M',
    'N','O','P','Q','R','S','T','U','V','W','X','Y','Z',
    '0','1','2','3','4','5','6','7','8','9',
    VK_SPACE, VK_OEM_MINUS, VK_OEM_PERIOD, VK_OEM_COMMA,
    VK_OEM_1, VK_OEM_7, VK_OEM_4, VK_OEM_6,
    VK_RETURN, VK_BACK, VK_ESCAPE, VK_TAB, VK_UP, VK_DOWN
};
/* 会往输入框里插字符、但我们不还原的键：按到就把整行作废 */
static const UINT g_poison[] = {
    VK_OEM_5, VK_OEM_2, VK_OEM_102,
    VK_NUMPAD0, VK_NUMPAD1, VK_NUMPAD2, VK_NUMPAD3, VK_NUMPAD4,
    VK_NUMPAD5, VK_NUMPAD6, VK_NUMPAD7, VK_NUMPAD8, VK_NUMPAD9,
    VK_MULTIPLY, VK_ADD, VK_SUBTRACT, VK_DECIMAL, VK_DIVIDE,
    VK_HOME, VK_END, VK_PRIOR, VK_NEXT, VK_INSERT, VK_DELETE,
    VK_LEFT, VK_RIGHT,
    /* v2.4: 点鼠标会把光标挪走，退格就删错位置了 → 按到就作废整行 */
    VK_LBUTTON, VK_RBUTTON, VK_MBUTTON, VK_XBUTTON1, VK_XBUTTON2
};

/* 上升沿检测：本 tick 刚按下就返回 1。
   必须用 GetAsyncKeyState（全局），不能用 GetKeyboardState —— 后者只反映
   调用线程自己的按键状态，工作线程没有输入焦点，永远是旧值（v2.3 就是栽在这）。 */
static int edge_down(UINT vk)
{
    int down = (GetAsyncKeyState((int)vk) & 0x8000) ? 1 : 0;
    int was = g_prev_key[vk & 0xFF] ? 1 : 0;
    g_prev_key[vk & 0xFF] = (BYTE)down;
    return (down && !was) ? 1 : 0;
}

/* 控制台刚打开时先「预置」一遍按键状态，避免把手里的键当成新按下 */
static void capture_prime(void)
{
    unsigned i;
    ZeroMemory(g_prev_key, sizeof(g_prev_key));
    for (i = 0; i < sizeof(g_watch) / sizeof(g_watch[0]); i++)
        g_prev_key[g_watch[i] & 0xFF] = (GetAsyncKeyState((int)g_watch[i]) & 0x8000) ? 1 : 0;
    for (i = 0; i < sizeof(g_poison) / sizeof(g_poison[0]); i++)
        g_prev_key[g_poison[i] & 0xFF] = (GetAsyncKeyState((int)g_poison[i]) & 0x8000) ? 1 : 0;
}

static void capture_tick(void)
{
    unsigned i;
    int shift, caps;
    static int was_visible = 0;

    if (!g_cmd_ok || !g_case_fix) return;
    if (!g_console_visible) {
        cap_line_reset();          /* v3.6 S2: 计数器一起清 */
        was_visible = 0;
        return;
    }
    if (GetTickCount64() < g_cap_mute_until) return;
    if (!was_visible) {
        was_visible = 1;
        cap_line_reset();
        capture_prime();
        logf_("capture: console opened, watching input");
        return;
    }
    shift = (GetAsyncKeyState(VK_SHIFT) & 0x8000) ? 1 : 0;
    caps = (GetKeyState(VK_CAPITAL) & 1) ? 1 : 0;
    for (i = 0; i < sizeof(g_watch) / sizeof(g_watch[0]); i++) {
        if (edge_down(g_watch[i])) handle_capture_key(g_watch[i], shift, caps);
    }
    for (i = 0; i < sizeof(g_poison) / sizeof(g_poison[0]); i++) {
        if (edge_down(g_poison[i])) {
            if (!g_line_bad) logf_("capture: unsupported key 0x%02X -> this line will be skipped", g_poison[i]);
            g_line_bad = 1;
        }
    }
}

/* ================= v2.6 LEGACY poll path — end ================= */

static int type_key(UINT vk)
{
    INPUT in[2];
    ZeroMemory(in, sizeof(in));
    in[0].type = INPUT_KEYBOARD;
    in[0].ki.wVk = (WORD)vk;
    in[1] = in[0];
    in[1].ki.dwFlags = KEYEVENTF_KEYUP;
    return SendInput(2, in, sizeof(INPUT)) == 2;
}

static int type_backspace(void) { return type_key(VK_BACK); }
static int type_right(void)     { return type_key(VK_RIGHT); }

static int type_enter(void)
{
    INPUT in[2];
    ZeroMemory(in, sizeof(in));
    in[0].type = INPUT_KEYBOARD;
    in[0].ki.wVk = VK_RETURN;
    in[1] = in[0];
    in[1].ki.dwFlags = KEYEVENTF_KEYUP;
    return SendInput(2, in, sizeof(INPUT)) == 2;
}

/* 到点补发：整行重新打一遍 + 回车 */
static void resend_tick(void)
{
    int i, len, sent, dropped = 0;

    if (!g_resend_at || GetTickCount64() < g_resend_at) return;
    /* v3.3: 窗口不在前台时绝不往控制台打字 —— 否则会打到你切过去的那个程序里 */
    if (!g_active_wanted()) return;
    if (any_modifier_down()) {                 /* 手还按着修饰键：等等再看 */
        g_resend_at = GetTickCount64() + 100;
        return;
    }
    g_resend_at = 0;
    if (!g_console_visible) { logf_("case: console gone, resend dropped"); return; }
    len = (int)strlen(g_resend);
    if (len <= 0) return;
    /* v3.8.6: 静音 = 实际发键时间（方向键、退格各 g_key_delay_ms，逐字 paste_delay）+ ini 余量。 */
    g_cap_mute_until = GetTickCount64()
        + (ULONGLONG)g_resend_back * 2ULL * (ULONGLONG)key_gap_ms()
        + (ULONGLONG)len * (ULONGLONG)char_gap_ms()
        + (ULONGLONG)g_mute_margin_ms;
    logf_("case: resend now (del %d, type %d)", g_resend_back, len);
    /* v2.5: 游戏有时会把输入光标挪到行首，那样退格什么都删不掉 → 先把光标推到行尾 */
    for (i = 0; i < g_resend_back; i++) {
        if (!type_right()) dropped++;
        Sleep(g_key_delay_ms);                   /* v3.8.6: 6 -> 1 ms */
        if ((i & 31) == 31) cap_drain();           /* v3.6.2: 边发边抽，别灌爆环形缓冲 */
    }
    for (i = 0; i < g_resend_back; i++) {          /* 失败的命令会留在输入框里，删掉 */
        if (!type_backspace()) dropped++;
        Sleep(g_key_delay_ms);                   /* v3.8.6: 8 -> 1 ms */
        if ((i & 31) == 31) cap_drain();
    }
    sent = 0;
    for (i = 0; i < len; i++) {
        if (type_char((wchar_t)(unsigned char)g_resend[i])) sent++;
        Sleep(g_paste_delay);
        if ((i & 31) == 31) cap_drain();
    }
    /* v2.5: 少发一个字符也不按回车——半条命令比不发更危险
       （Weather 参数为空时游戏会默认套用 *PlayerPos*，正是用户踩到的情况） */
    if (sent != len) {
        logf_("case: only %d/%d chars sent -> NO Enter (avoid a half-baked command)", sent, len);
        return;
    }
    type_enter();
    logf_("case: resend done (cleared %d, sent %d, dropped %d)", g_resend_back, sent, dropped);
}

/* ---------------- v2.7: message-based line capture / 从窗口消息取字符 ----------------
 *
 * v2.6 and older rebuilt the console line by polling GetAsyncKeyState every 20 ms and guessing
 * Shift. Shift down/up are only a few dozen milliseconds apart, so the sample lands on the wrong
 * side: '_' came out as '-', '1' as '!' (exactly the two bugs v2.5/v2.6 kept chasing).
 *
 * The read-only probe (..\RisenConsoleProbe\RisenConsoleProbe_v11.c) proved the console really does
 * receive window messages: a thread-level WH_GETMESSAGE hook on the game's UI thread sees WM_CHAR
 * carrying the exact character. It also proved every message is seen exactly twice with an
 * identical MSG.time and target window (904/904 pairs, callback-seq delta 1), while key auto-repeat
 * always carries a different MSG.time. So the de-duplication key is
 *     (MSG.time, message, wParam) equal to the previous accepted record  ->  drop.
 *
 * v2.6 及更早靠 20ms 轮询 GetAsyncKeyState 推断 Shift，采样必然错位：'_' 变 '-'、'1' 变 '!'。
 * 只读探针实测：控制台确实收窗口消息，WM_CHAR 带真字符；每条消息都被看见两次，两次的
 * MSG.time 与目标窗口完全相同（904/904 对、回调序号差 1），而键盘自动重复每次 MSG.time 都不同。
 * 因此去重键 = (MSG.time, message, wParam) 与上一条被接受的记录全等。
 *
 * 回调只往环形缓冲写三个整数（无 IO、无分配、不碰引擎），其余全部在工作线程做。
 */

/* v3.6.2: 256 -> 1024。清空一行时抽缓冲的工作线程正忙着发键，环会被自己灌满；
 * 1024 槽是配合 erase_now() 里"每 32 键自己抽一次"的余量（单槽 24 B，共 24 KB）。 */
#define CAP_RING 1024

typedef struct {
    UINT   msg;
    WPARAM wp;
    DWORD  t;        /* MSG.time：消息投递时刻，去重键的一部分 */
} CapRec;

static CapRec g_cap_ring[CAP_RING];
static volatile LONG g_cap_next = 0;      /* 槽位分配（只在游戏 UI 线程） */
static volatile LONG g_cap_w = 0;         /* 已填满的记录数（工作线程只读到这个） */
static LONG g_cap_r = 0;
static HHOOK g_cap_hook = NULL;
static DWORD g_cap_tid = 0;
static DWORD g_cap_seen_t = 0;            /* 去重：上一条被接受的记录 */
static UINT g_cap_seen_msg = 0;
static WPARAM g_cap_seen_wp = 0;
static int g_cap_seen_valid = 0;
static int g_cap_was_visible = 0;
static ULONGLONG g_con_hid_at = 0;      /* v3.8.8: 第一次看到「控制台不可见」的时刻 */
static ULONGLONG g_flap_log_at = 0;     /* v3.8.8: 抖动日志节流 */
/* v3.6 S2b2: 消息风暴闸门。2026-11-21 21:32 实机：钩子改消息引发了约 1.5 万条/秒的消息流，
 * UI 线程被淹、画面不再出帧、游戏卡死。这里兜一道底：任何 1 秒内抓到超过 STORM_PER_SEC 条
 * 消息，就立刻摘掉钩子（60 秒内不再装），宁可少功能也不能把游戏卡死。 */
#define STORM_PER_SEC 5000
static volatile ULONGLONG g_cap_holdoff = 0;

/* v3.6 S2b2: 只记数，不改消息（S2b 的拦截会引发消息风暴、把游戏卡死，已撤回）。
 * 抽成独立函数是为了能离线单测：test_cap 里造一个假 MSG 直接调，不用装钩子。 */
static void ime_note_msg(MSG* m)
{
    if (!m) return;

    if (m->message == WM_CHAR && (m->wParam > 0x7E || m->wParam == 0x7F)) {
        InterlockedIncrement(&g_ime_chars);
        InterlockedExchange(&g_ime_last_code, (LONG)m->wParam);
    }
    if (m->message >= 0x0281 && m->message <= 0x0291) {
        InterlockedIncrement(&g_ime_msgs);
        InterlockedExchange(&g_ime_last_msg, (LONG)m->message);
    }
}

static LRESULT CALLBACK cap_getmsg_proc(int code, WPARAM wParam, LPARAM lParam)
{
    MSG* m;

    InterlockedIncrement(&g_ui_beat);   /* v3.4: 看门狗心跳，只在游戏 UI 线程上递增 */

    if (code == HC_ACTION && lParam) {
        m = (MSG*)lParam;

        ime_note_msg(m);    /* v3.6 S2b2: 只统计，不动消息 */

        /* v3.6 S3: 只把「真字符」算成玩家在打字；退格(0x08)/回车/Tab 这类不算，
           否则我们自己注入的退格会把清空动作自己打断。 */
        if (m->message == WM_CHAR && m->wParam >= 0x20) InterlockedIncrement(&g_char_seen);

        if (m->message == WM_CHAR || m->message == WM_KEYDOWN ||
            m->message == WM_LBUTTONDOWN || m->message == WM_RBUTTONDOWN) {
            LONG i = InterlockedIncrement(&g_cap_next) - 1;
            CapRec* r = &g_cap_ring[i & (CAP_RING - 1)];
            r->msg = m->message;
            r->wp = m->wParam;
            r->t = m->time;
            InterlockedIncrement(&g_cap_w);
        }
    }
    return CallNextHookEx(g_cap_hook, code, wParam, lParam);
}

static void cap_teardown(void)
{
    if (g_cap_hook) {
        UnhookWindowsHookEx(g_cap_hook);
        g_cap_hook = NULL;
        g_cap_tid = 0;
        logf_("capture: hook removed");
    }
}

/* 装上/重装线程级消息钩子。游戏重建窗口（切窗口化/全屏）会换 tid，所以每次都比对一遍。 */
static void cap_ensure_hook(ULONGLONG now)
{
    static ULONGLONG last_try = 0;
    DWORD tid;

    if (now < g_cap_holdoff) return;     /* v3.6 S2b2: 刚闹过消息风暴，先凉一会儿 */
    if (g_cap_hook) {
        if (g_game_hwnd && IsWindow(g_game_hwnd)) {
            tid = GetWindowThreadProcessId(g_game_hwnd, NULL);
            if (tid == g_cap_tid) return;
        }
        cap_teardown();
    }
    if (!g_game_hwnd || !IsWindow(g_game_hwnd)) return;
    if (now - last_try < 2000) return;
    last_try = now;
    g_cap_tid = GetWindowThreadProcessId(g_game_hwnd, NULL);
    if (!g_cap_tid) return;
    g_cap_hook = SetWindowsHookExA(WH_GETMESSAGE, cap_getmsg_proc, g_hinst, g_cap_tid);
    if (g_cap_hook) logf_("capture: WH_GETMESSAGE installed on tid=%lu (mode=message)",
                          (unsigned long)g_cap_tid);
    else logf_("capture: WH_GETMESSAGE FAILED err=%lu -> falling back to polling "
               "(legacy sampling: '_' may be recorded as '-')", GetLastError());
}

/* v3.6 S2b2: 输入法观察结果每 10 秒最多写一行（钩子回调里不做 IO，这里由 worker 代写）。
 * 只报"这段时间多了几条"，正常没人用输入法时一行都不会有。 */
static void ime_tick(void)
{
    static ULONGLONG last = 0;
    static LONG last_c = 0, last_m = 0;
    ULONGLONG now = GetTickCount64();
    LONG c, mm;

    if (!last) { last = now; return; }
    if (now - last < 10000) return;
    last = now;
    c = g_ime_chars;
    mm = g_ime_msgs;
    if (c == last_c && mm == last_m) return;
    logf_("ime: %ld non-ASCII WM_CHAR (total %ld, last 0x%04X); %ld WM_IME_* (total %ld, last 0x%04X)",
          (long)(c - last_c), (long)c, (unsigned)g_ime_last_code,
          (long)(mm - last_m), (long)mm, (unsigned)g_ime_last_msg);
    last_c = c;
    last_m = mm;
}

/* ---------------- v3.6 S2c: 输入法从源头掐掉（把游戏窗口的键盘布局切成英文） ----------------
 *
 * 实机证据（2026-11-21 21:39，s2b2 观察版）：开着中文输入法开控制台，日志里每 10 秒出现
 * 10 条非 ASCII WM_CHAR，码值是 0x00B7 / 0x009A / 0x009C，全是单字节；而控制台显示出来的字
 * 是「贩」——GBK 里 0xB7 0xB7 正好就是「贩」。结论：
 *   这是个 ANSI（GBK）窗口，输入法提交的中文被系统拆成两字节、各发一条 WM_CHAR，
 *   控制台把两个字节拼成一个汉字显示出来。
 * 所以「拦单个字节」必然把汉字拆坏、输入法还会重投（2026-11-21 21:32 那次 10 万条/秒卡死就是它）。
 * 正确做法是从源头掐掉：把游戏窗口的输入语言切到英文键盘布局，输入法在这个窗口上不激活，
 * 就没有提交、也没有字节。游戏内按键走扫描码，换布局不影响任何调试键。
 *
 * 只动游戏窗口自己的输入语言（Windows 是按窗口记的），不碰系统默认布局，也不碰别的程序；
 * ini 里 DisableImeInGame=0 可关掉。
 */
static HKL find_english_layout(void)
{
    HKL list[64];
    int n, i;

    n = GetKeyboardLayoutList(64, list);
    for (i = 0; i < n; i++) {
        if (LOWORD((DWORD_PTR)list[i]) == 0x0409) return list[i];
    }
    return LoadKeyboardLayoutA("00000409", 0);   /* 只加载、不激活 */
}

/* 每 2 秒看一次：游戏窗口的输入语言不是英文就请求切过去。
 * 只请求 10 次 —— 万一游戏自己又把布局拨回去（它的控制台可能就干这事），不要跟它打架。
 * v3.6 S2c 第二次尝试：请求由 game_wndproc 亲自执行（ActivateKeyboardLayout + 解绑输入上下文），
 * 因为游戏自己的窗口过程会吞掉这条消息。 */
static void lang_tick(void)
{
    HKL cur;
    DWORD tid;
    static LONG_PTR ctx_logged = 0;
    static LONG handled_logged = 0;

    if (!g_lang_guard) return;

    /* v3.6 S2c3: 只在游戏是前台时锁英文；切出去已由 game_wndproc 还原，这里不要抢回来 */
    if (!game_is_foreground()) { g_lang_ok = 0; g_lang_tries = 0; return; }

    /* 解绑输入上下文由 UI 线程做，这里只负责把结果写进日志 */
    if (g_ime_ctx_hwnd && g_ime_ctx_hwnd != ctx_logged) {
        ctx_logged = g_ime_ctx_hwnd;
        logf_("ime: detached the IME context from the game window %p (previous context %p)",
              (void*)g_ime_ctx_hwnd, (void*)g_ime_ctx_old);
    }
    if (g_lang_handled != handled_logged) {
        handled_logged = g_lang_handled;
        if (handled_logged <= 3)
            logf_("ime: wndproc applied the layout switch (%ld time(s) so far)", (long)handled_logged);
    }

    if (!g_game_hwnd || !IsWindow(g_game_hwnd)) { g_lang_hwnd = NULL; g_lang_ok = 0; return; }
    if (g_lang_hwnd != g_game_hwnd) {          /* 换窗口（切窗口化/全屏会重建）→ 重新来一遍 */
        g_lang_hwnd = g_game_hwnd;
        g_lang_tries = 0;
        g_lang_ok = 0;
    }
    tid = GetWindowThreadProcessId(g_game_hwnd, NULL);
    if (!tid) return;
    if (!g_hkl_us) {
        g_hkl_us = find_english_layout();
        if (!g_hkl_us) {
            logf_("ime: no English keyboard layout available -> cannot keep the IME out of the console");
            g_lang_guard = 0;
            return;
        }
    }
    cur = GetKeyboardLayout(tid);
    if ((DWORD_PTR)cur == (DWORD_PTR)g_hkl_us) {
        if (!g_lang_ok) {
            g_lang_ok = 1;
            logf_("ime: game window now uses the English layout (0x%04X) -> IME cannot type into the console",
                  (unsigned)(DWORD_PTR)g_hkl_us);
        }
        return;
    }
    if (g_lang_ok) {                           /* 被拨回去了 */
        g_lang_ok = 0;
        g_lang_tries = 0;
        logf_("ime: game window layout went back to 0x%04X -> requesting the English one again",
              (unsigned)(DWORD_PTR)cur);
    }
    if (g_lang_tries >= 10) return;
    g_lang_tries++;
    PostMessageA(g_game_hwnd, WM_INPUTLANGCHANGEREQUEST, 0, (LPARAM)g_hkl_us);
    if (g_lang_tries == 1)
        logf_("ime: asked the game window to switch layout 0x%04X -> 0x%04X (IME off for this window only)",
              (unsigned)(DWORD_PTR)cur, (unsigned)(DWORD_PTR)g_hkl_us);
    else if (g_lang_tries == 10)
        logf_("ime: layout request did not take effect after 10 tries (current 0x%04X) -> giving up",
              (unsigned)(DWORD_PTR)cur);
}

/* ---------------- v2.9/v3.0: Bethesda 命令接管（tcl / tfc） ----------------
 * 只接管这两个词，其余行原样交给大小写补正（queue_resend）。
 * tcl 两段式且**不记状态**：每次现查 IsExternalCamera —— 玩家中途自己按 Ctrl+Insert
 * 进出过也不会错乱（记状态的话，下一次 tcl 会把"关"做成"开"）。
 *
 * v3.0 的两个硬约束（用户 2026-11-12 定）：
 *   1) 顺序不可换 —— 先把主角送到镜头位置，**最后**才退出自由镜头。反了的话相机已经回到
 *      主角身上，再传送就没有意义（v2.9 就是这个毛病：先关相机，再打一条不存在的 gotocamera）。
 *   2) 传送只能用游戏自己的调试键。控制台里没有这条命令：
 *      - gotocamera 只存在于游戏自带的 keyboard_and_console.txt，而且那一行是被 ';' 注释掉的，
 *        四个二进制里都搜不到这个名字 → 不是命令；
 *      - OnDebugMovePlayerToCamera 是 ge_debug_events.cpp 里的调试事件名，也不是控制台命令。
 *      唯一的入口就是 <DebugKeys> 里绑的那个键，所以这里发按键（组合从玩家配置现读）。
 */

static int bethesda_which(const char* line)
{
    char w[24];
    int i = 0;

    if (!line) return 0;
    while (line[i] && line[i] != ' ' && line[i] != '\t' && i < 23) {
        char c = line[i];
        if (c >= 'A' && c <= 'Z') c = (char)(c + 32);
        w[i] = c;
        i++;
    }
    w[i] = 0;
    if (!strcmp(w, "tcl")) return 1;
    if (!strcmp(w, "tfc")) return 2;
    if (!strcmp(w, "rcpdiag")) return 3;   /* v3.3: 打一份自查块 */
    return 0;
}

/* v3.8.9: 等游戏把注入的键真的收下。
 * 静音期里钩子照样能看见这些消息（cap_drain 把它们记进 g_inj_right / g_inj_back），
 * 所以这里数的不是"我发了几个"，而是"游戏收到了几个"。有钩子时通常一两帧就齐（<20 ms）；
 * 30 ms 还没齐就记一行继续走，绝不干等 —— 慢的代价只落在诊断日志上。 */
static int wait_injected_landed(int rights, int backs, int timeout_ms)
{
    ULONGLONG t0;

    if (!g_capture_msg || !g_cap_hook) return 1;    /* 没有钩子就没法数，别白等 */
    t0 = GetTickCount64();
    for (;;) {
        if ((int)g_inj_right >= rights && (int)g_inj_back >= backs) return 1;
        if (GetTickCount64() - t0 >= (ULONGLONG)timeout_ms) return 0;
        cap_drain();                                /* 抽一次环：静音期里只计数，不回放 */
        Sleep(1);
    }
}

/* v3.8.9: 等控制台真的不可见（Hide 是同步引擎调用，通常一次就够）。
 * 返回 1 = 已经不可见；0 = 超时。原来的 Sleep(150) 就是替它蹲着，现在改成问一次。 */
static int wait_console_hidden(int timeout_ms)
{
    ULONGLONG t0 = GetTickCount64();

    for (;;) {
        void* app, *con;
        int vis = -1;

        if (resolve_console()) {
            app = safe_getinst();
            if (app && (con = safe_getcon(app)) != NULL) vis = safe_isvis(con);
        }
        if (vis == 0) return 1;
        if (GetTickCount64() - t0 >= (ULONGLONG)timeout_ms) return 0;
        Sleep(1);
    }
}

/* v3.8.9: 等 n 帧。有帧样本就按 n × 实测帧时长，没有就 80 ms 兜底（原来是固定 250 ms）。 */
static void wait_frames(int n)
{
    LONG f = g_frame_ms;
    int ms = (f > 0) ? (int)(f * (LONG)n) : 80;

    if (ms < 20) ms = 20;
    if (ms > 250) ms = 250;
    Sleep(ms);
}

/* v3.8.9: 传送键按住多久 —— 按 3 帧算，60 fps 约 50 ms（原来是固定 120 ms）。
 * 没有帧样本（AVS 没装/帧停滞看门狗关了）就退回 ini 的 TeleportHoldMs。
 * v3.9.0 实测：AVS v61 不上报帧号，selfcheck 写 `no peer frame source`，所以实际一直走这条兜底 ——
 * 有帧源的那天才用得上 3 帧。 */
static int tele_hold_ms(void)
{
    LONG f = g_frame_ms;
    int h;

    if (f <= 0) return g_tele_hold;
    h = (int)(f * 3);
    if (h < 40) h = 40;
    if (h > 120) h = 120;
    return h;
}

/* v3.9.0: 清行之后、动控制台状态之前再等一小会儿。
 * 钩子（WH_GETMESSAGE）只能证明「消息已经从队列里取出来了」，不能证明「控制台已经把它吃掉了」：
 * 取出来之后还要派发、再由引擎在它自己的输入处理里改文本。v3.8.9 实测偶尔就差最后一下退格，
 * 框里剩个 t —— 收控制台 / 切镜头发生在这中间。
 * 有帧样本就等 1 帧（8~30 ms），没有就 15 ms 兜底；这点代价只在清行后付一次。 */
static void settle_after_erase(void)
{
    LONG f = g_frame_ms;
    int ms = (f > 0) ? (int)f : 15;

    if (ms < 8) ms = 8;
    if (ms > 30) ms = 30;
    Sleep(ms);
}

/* v3.0: 把输入框里"你敲的那一行"清掉，再往下走。
 * 不清的话：游戏从不执行这行（我们接管了回车），文字就一直留在输入框里，
 * 下次打开控制台直接回车会因为插件缓冲区是空的而毫无反应 —— 这正是 v2.9 的现象①和②。
 * v3.8.9: 发完还要确认游戏真的收下了（wait_injected_landed），不再"发完就撒手"。
 * v3.9.0: 多发 TCL_ERASE_OVERSHOOT 下（吃掉偶发少删一次），并在返回前 settle_after_erase()。 */
static void console_erase(int n)
{
    int i, total;

    if (n <= 0) return;
    if (n > LINE_CAP) n = LINE_CAP;
    total = n + TCL_ERASE_OVERSHOOT;
    if (total > LINE_CAP) total = LINE_CAP;
    InterlockedExchange(&g_inj_right, 0);                       /* v3.8.9: 从零开始数到的键 */
    InterlockedExchange(&g_inj_back, 0);
    for (i = 0; i < total; i++) {                               /* 光标先推到行尾（v2.5 的教训） */
        type_right();
        Sleep(g_key_delay_ms);                                   /* v3.8.6: 6 -> 1 ms */
        if ((i & 31) == 31) cap_drain();                       /* v3.6.2: 边发边抽，别灌爆环形缓冲 */
    }
    for (i = 0; i < total; i++) {
        type_backspace();
        Sleep(g_key_delay_ms);                                   /* v3.8.6: 8 -> 1 ms */
        if ((i & 31) == 31) cap_drain();
    }
    logf_("console: cleared %d char(s) from the input box (%d right-arrow + %d backspace, +%d overshoot)",
          n, total, total, TCL_ERASE_OVERSHOOT);
    if (!wait_injected_landed(total, total, 40))    /* v3.8.9: 不发完就撒手，确认游戏收下再走 */
        logf_("console: only %ld/%d right-arrow and %ld/%d backspace reached the game (40 ms timeout)",
              (long)g_inj_right, total, (long)g_inj_back, total);
    settle_after_erase();                           /* v3.9.0: 让最后一下来得及处理 */
}

/* 接管这一行之后的统一收尾：静音捕获（别把自己注入的键当成打字）、清空输入框 */
static void bethesda_consume_line(void)
{
    int n = g_line_n;

    g_cap_mute_until = GetTickCount64() + 200 + (ULONGLONG)n * 2ULL * (ULONGLONG)key_gap_ms()
                       + (ULONGLONG)g_mute_margin_ms;   /* v3.8.6: 实际发键时间 + 余量 */
    console_erase(n);
}

/* 发游戏自己的 MovePlayerToCamera 调试键。返回 1 = 发出去了，0 = 没发（没绑定/引擎没就绪） */
#define CV_WHAT_MOVE_TO_CAM "OnDebugMovePlayerToCamera"

static int bethesda_move_player_to_cam(void)
{
    BlkKey k;
    int src, sent;

    src = find_game_binding(CV_WHAT_MOVE_TO_CAM, &k);
    if (!src) {
        logf_("map: %s is neither in ConfigDefault.xml nor in the builtin table -> cannot teleport",
              CV_WHAT_MOVE_TO_CAM);
        return 0;
    }
    if (!k.vk) {
        logf_("map: %s is unbound (None) -> cannot teleport", CV_WHAT_MOVE_TO_CAM);
        return 0;
    }
    logf_("map: teleport key = %s (from %s)", k.spec,
          src == 1 ? "ConfigDefault.xml" : "builtin 46");
    sent = send_combo_physical(&k, g_tele_variant, tele_hold_ms());
    if (!sent) logf_("map: teleport key could not be sent");
    return sent ? 1 : 0;
}

/* v3.8.8: tcl/tfc 清行后的静音 = 实际发键时间 + 150 ms（给 hide_console / 焦点收回留余量）
   + ini 余量。旧值：退出自由镜头固定 2500 ms、进入自由镜头 300 + 字数*20 ——
   都太保守，玩家在这段时间里敲的字会被当成"插件自己注入的键"丢掉。 */
static ULONGLONG tcl_quiet_ms(int n)
{
    return (ULONGLONG)n * 2ULL * (ULONGLONG)key_gap_ms()
         + (ULONGLONG)g_mute_margin_ms + 150ULL;
}

static int bethesda_run(int which)
{
    void* cam;
    int in_free, sent;

    /* v3.3: rcpdiag 不是映射命令，只打一份自查块 */
    if (which == 3) {
        selfcheck("on demand");
        bethesda_consume_line();
        hide_console();
        return 1;
    }
    cam = cam_admin();
    if (!cam) {
        /* v3.0: 不再 return 0 让它掉进大小写补正那条"静默跳过"的路，而是消费掉并清行 */
        logf_("map: %s -> engine unavailable; line consumed and cleared", which == 1 ? "tcl" : "tfc");
        bethesda_consume_line();
        if (which == 1) hide_console();
        return 1;
    }
    in_free = safe_isext(cam);
    if (in_free < 0) {
        logf_("map: IsExternalCamera threw; line consumed and cleared");
        bethesda_consume_line();
        if (which == 1) hide_console();
        return 1;
    }
    logf_("map: %s (in_free=%d, line_len=%d)", which == 1 ? "tcl" : "tfc", in_free, g_line_n);

    if (which == 1 && in_free) {
        /* ★ tcl 第二步：顺序不可换 —— 先传送，最后退自由镜头。
           v3.8.9: 清行提到最前面，清完等游戏真的收下退格，再收控制台。
           旧顺序是「清行 -> 同一毫秒收控制台 -> 盲等 150 ms」，退格还没被处理，控制台就没了；
           2026-12-04 实测第二次 tcl 三个字一个都没删掉。 */
        g_cap_mute_until = GetTickCount64() + tcl_quiet_ms(g_line_n);
        console_erase(g_line_n);                      /* ① 控制台还开着时清掉你敲的 tcl */
        if (!hide_console()) logf_("map: tcl exit -> console hide failed (the key may be eaten)");
        if (!wait_console_hidden(50))                 /* ② 原来固定 Sleep(150)，现在改成问一次 */
            logf_("map: tcl exit -> console still visible after 50 ms (continuing anyway)");
        sent = bethesda_move_player_to_cam();         /* ③ 把主角送到镜头位置 */
        wait_frames(2);                               /* ④ 等传送落地（原来固定 Sleep(250)） */
        if (safe_togff(cam) < 0) {                    /* ⑤ 最后才退出自由镜头 */
            logf_("map: tcl exit -> free camera toggle threw (player already moved: %s)",
                  sent ? "yes" : "no");
        } else {
            logf_("map: tcl -> player moved to camera, then free camera off (teleport key %s)",
                  sent ? "sent" : "NOT sent");
        }
        return 1;
    }

    /* tcl 第一段 / tfc 进出：只开关自由镜头，不动主角 */
    g_cap_mute_until = GetTickCount64() + tcl_quiet_ms(g_line_n);
    console_erase(g_line_n);                          /* v3.8.9: 先清行 —— 此刻控制台还开着 */
    if (safe_togff(cam) < 0) {
        logf_("map: %s toggle threw; line consumed and cleared", which == 1 ? "tcl" : "tfc");
        return 1;
    }
    if (!in_free) hide_console();                     /* v3.8.9: 去掉 Sleep(80)，清行已经确认过了 */
    logf_("map: %s -> %s free camera", which == 1 ? "tcl" : "tfc", in_free ? "left" : "entered");
    return 1;
}

/* ---------------- v3.7: RCP_MAP.txt 别名层 ----------------
 * 玩家打一行 → 查表 → 换成游戏真正认的命令，再交给补发那条路打进去。
 * 表在 asi 同目录，改完重开控制台就重新读，不用重启游戏。
 *
 * 查表顺序（和 RCP_MAP.txt 开头写的一致）：
 *   1) 首词是调试功能关键词（snapshot / levitate …）→ 按游戏自己的调试键，不进控制台；
 *   2) 首词是 coc / tp / cs / goto → 后面整段当地名查 [传送]，命中就换成 goto 实体名；
 *   3) 首词是 fw / tq / Weather → 后面整段当天气词查 [天气]，命中就换成 Weather 状态名；
 *   4) 其余情况，首词若是 [指令] 里的词，换成对应命令，参数照抄。
 * 查不到一律返回 0，交给原来的大小写补正那条路，行为跟 v3.6.4 一样。
 */
#define MAP_SEC_TELE 1
#define MAP_SEC_WEA  2
#define MAP_SEC_CMD  3
#define MAP_SEC_DBG  4
#define MAP_SEC_SPE  5
#define MAP_KEY 28
#define MAP_VAL 56
#define MAP_CAP 400

typedef struct {
    char key[MAP_KEY];
    char val[MAP_VAL];
    unsigned char sec;
} MapEnt;

static MapEnt g_map[MAP_CAP];
static int g_map_n = 0;
static int g_map_dup = 0;

/* v1.0: 标题识别改成三层——中英文关键词、大小写不敏感；没关键词再按条目内容猜。
 * 旧实现只认五个英文小写词，标题改一点整段就失效，太脆。 */
static int map_starts_ci(const char* s, const char* pre)
{
    size_t i;
    if (!s || !pre) return 0;
    for (i = 0; pre[i]; i++) {
        char a = s[i], b = pre[i];
        if (a >= 'A' && a <= 'Z') a = (char)(a - 'A' + 'a');
        if (b >= 'A' && b <= 'Z') b = (char)(b - 'A' + 'a');
        if (!a || a != b) return 0;
    }
    return 1;
}

/* 左边别名表里有没有某个词（按 / 拆开，逐词比，大小写不敏感） */
static int map_left_has_token(const char* left, const char* tok)
{
    char buf[256];
    char* p;
    if (!left || !tok) return 0;
    lstrcpynA(buf, left, sizeof(buf));
    p = buf;
    for (;;) {
        char* sl = strchr(p, '/');
        char* e;
        if (sl) *sl = 0;
        while (*p == ' ' || *p == '\t') p++;
        e = p + strlen(p);
        while (e > p && (e[-1] == ' ' || e[-1] == '\t')) *--e = 0;
        if (!lstrcmpiA(p, tok)) return 1;
        if (!sl) break;
        p = sl + 1;
    }
    return 0;
}

static int map_count_lines(const char* start, const char* end)
{
    int n = 0;
    const char* p = start;
    while (p < end) {
        char line[256];
        int k = 0;
        char* q;
        while (p < end && (*p == '\r' || *p == '\n')) p++;
        if (p >= end) break;
        while (p < end && *p != '\r' && *p != '\n' && k < (int)sizeof(line) - 1) line[k++] = *p++;
        while (p < end && *p != '\r' && *p != '\n') p++;
        line[k] = 0;
        q = line;
        while (*q == ' ' || *q == '\t') q++;
        if (!*q || *q == ';' || *q == '#') continue;
        n++;
    }
    return n;
}

static unsigned char map_section_of(const char* line)
{
    char low[256];
    if (!line) return 0;
    str_lower(line, low, sizeof(low));
    if (strstr(low, "teleport") || strstr(line, "传送")) return MAP_SEC_TELE;
    if (strstr(low, "weather")  || strstr(line, "天气")) return MAP_SEC_WEA;
    if (strstr(low, "commands") || strstr(line, "指令")) return MAP_SEC_CMD;
    if (strstr(low, "debug")    || strstr(line, "调试")) return MAP_SEC_DBG;
    if (strstr(low, "special")  || strstr(line, "特殊")) return MAP_SEC_SPE;
    return 0;
}

/* 小写 + 空白压成一个空格 + 去首尾空格。"Harbour  Town" 和 "harbour town" 视为同一个词。 */
static void map_norm(const char* in, char* out, int cap)
{
    int o = 0;
    if (!in || !out || cap < 2) return;
    while (*in && o < cap - 1) {
        char c = *in++;
        if (c == '\t' || c == '\r' || c == '\n') c = ' ';
        if (c >= 'A' && c <= 'Z') c = (char)(c + 32);
        if (c == ' ') {
            if (o == 0 || out[o - 1] == ' ') continue;
        }
        out[o++] = c;
    }
    while (o > 0 && out[o - 1] == ' ') o--;
    out[o] = 0;
}

#if defined(CONSOLEQOL_TEST_FIXMAP)
/* 只在 fixmap 离线测试里用；正式 asi 走 map_best_key / map_find_data。 */
static const char* map_find(unsigned char sec, const char* key)
{
    int i;
    if (!key || !key[0]) return NULL;
    for (i = 0; i < g_map_n; i++)
        if (g_map[i].sec == sec && !strcmp(g_map[i].key, key)) return g_map[i].val;
    return NULL;
}
#endif

/* 标题里没有关键词时，按块里的条目猜段。哪类多算哪类；没有或打平返回 0。 */
static unsigned char map_guess_section(const char* start, const char* end)
{
    int votes[MAP_SEC_SPE + 1] = {0};
    const char* p = start;
    int i, best = 0, bestn = 0, tie = 0;

    while (p < end) {
        char line[256];
        int n = 0;
        char* q;
        char* eq;
        char left[256], right[256];
        const char* r;

        while (p < end && (*p == '\r' || *p == '\n')) p++;
        if (p >= end) break;
        while (p < end && *p != '\r' && *p != '\n' && n < (int)sizeof(line) - 1) line[n++] = *p++;
        while (p < end && *p != '\r' && *p != '\n') p++;
        line[n] = 0;

        q = line;
        while (*q == ' ' || *q == '\t') q++;
        if (!*q || *q == ';' || *q == '#') continue;
        eq = strchr(q, '=');
        if (!eq) continue;
        *eq = 0;
        lstrcpynA(left, q, sizeof(left));
        {
            char* le = left + strlen(left);
            while (le > left && (le[-1] == ' ' || le[-1] == '\t')) *--le = 0;
        }
        r = eq + 1;
        while (*r == ' ' || *r == '\t') r++;
        {
            int rn = (int)strlen(r);
            while (rn > 0 && (r[rn - 1] == ' ' || r[rn - 1] == '\t')) rn--;
            if (rn >= (int)sizeof(right)) rn = (int)sizeof(right) - 1;
            memcpy(right, r, (size_t)rn);
            right[rn] = 0;
        }
        if (!right[0]) continue;

        if (map_starts_ci(right, "OnDebug")) { votes[MAP_SEC_DBG]++; continue; }
        if (map_starts_ci(right, "Hlp_Story_Teleporter_")) { votes[MAP_SEC_TELE]++; continue; }
        if ((map_left_has_token(left, "coc") || map_left_has_token(left, "tp") ||
             map_left_has_token(left, "cs")) && !lstrcmpiA(right, "goto")) {
            votes[MAP_SEC_TELE]++; continue;
        }
        if (!lstrcmpiA(right, "Sunny_Full") || !lstrcmpiA(right, "Stormy") ||
            !lstrcmpiA(right, "Foggy")) {
            votes[MAP_SEC_WEA]++; continue;
        }
        if (!lstrcmpiA(right, "TCL") || !lstrcmpiA(right, "TFC") ||
            map_left_has_token(left, "tcl") || map_left_has_token(left, "tfc")) {
            votes[MAP_SEC_SPE]++; continue;
        }
        if (!lstrcmpiA(right, "goto") || !lstrcmpiA(right, "Weather") || is_cmd_name(right)) {
            votes[MAP_SEC_CMD]++; continue;
        }
    }

    for (i = MAP_SEC_TELE; i <= MAP_SEC_SPE; i++) {
        if (votes[i] > bestn) { bestn = votes[i]; best = i; tie = 0; }
        else if (votes[i] == bestn && votes[i] > 0) tie = 1;
    }
    if (!bestn || tie) return 0;
    return (unsigned char)best;
}

static void map_parse_block(const char* start, const char* end, unsigned char sec)
{
    const char* p = start;
    while (p < end && g_map_n < MAP_CAP) {
        char line[256];
        int n = 0;
        char* q;
        char* eq;
        char* rhs;

        while (p < end && (*p == '\r' || *p == '\n')) p++;
        if (p >= end) break;
        while (p < end && *p != '\r' && *p != '\n' && n < (int)sizeof(line) - 1) line[n++] = *p++;
        while (p < end && *p != '\r' && *p != '\n') p++;
        line[n] = 0;

        q = line;
        while (*q == ' ' || *q == '\t') q++;
        if (!*q || *q == ';' || *q == '#' || *q == '[') continue;
        eq = strchr(q, '=');
        if (!eq) continue;
        *eq = 0;
        rhs = eq + 1;
        while (*rhs == ' ' || *rhs == '\t') rhs++;
        n = (int)strlen(rhs);
        while (n > 0 && (rhs[n - 1] == ' ' || rhs[n - 1] == '\t')) rhs[--n] = 0;
        if (!rhs[0] || strlen(rhs) >= MAP_VAL) continue;

        for (;;) {
            char* sl = strchr(q, '/');
            char key[MAP_KEY];
            int j, dup = 0;

            if (sl) *sl = 0;
            map_norm(q, key, sizeof(key));
            if (key[0] && g_map_n < MAP_CAP) {
                for (j = 0; j < g_map_n; j++)
                    if (g_map[j].sec == sec && !strcmp(g_map[j].key, key)) { dup = 1; break; }
                if (dup) {
                    g_map_dup++;
                    logf_("map: duplicate keyword \"%s\" in section %u ignored (the first one wins)", key, sec);
                } else {
                    int other = 0;
                    for (j = 0; j < g_map_n; j++) {
                        if (g_map[j].sec != sec && !strcmp(g_map[j].key, key)) { other = 1; break; }
                    }
                    if (other)
                        logf_("WARN map: keyword \"%s\" also exists in another section; the higher-priority entry wins", key);
                    lstrcpynA(g_map[g_map_n].key, key, MAP_KEY);
                    lstrcpynA(g_map[g_map_n].val, rhs, MAP_VAL);
                    g_map[g_map_n].sec = sec;
                    g_map_n++;
                }
            }
            if (!sl) break;
            q = sl + 1;
        }
    }
}

static void map_load(void)
{
    char path[MAX_PATH];
    char* buf = NULL;
    int len = 0;
    const char* p;
    const char* block_start = NULL;
    unsigned char block_sec = 0;
    char header[256] = "";

    g_map_n = 0;
    g_map_dup = 0;
    if (!g_map_on) {
        logf_("map: alias layer disabled in ini (MapRCP=0)");
        return;
    }
    _snprintf(path, sizeof(path), "%s\\RCP_MAP.txt", g_dir);
    if (!read_text_file(path, &buf, &len)) {
        logf_("map: RCP_MAP.txt missing next to the asi -> alias layer off");
        return;
    }
    p = buf;
    if (len >= 3 && (unsigned char)p[0] == 0xEF && (unsigned char)p[1] == 0xBB &&
        (unsigned char)p[2] == 0xBF) p += 3;      /* UTF-8 BOM */

    while (p < buf + len) {
        const char* line_start;
        char line[256];
        int n = 0;
        char* q;

        while (p < buf + len && (*p == '\r' || *p == '\n')) p++;
        if (p >= buf + len) break;
        line_start = p;
        while (p < buf + len && *p != '\r' && *p != '\n' && n < (int)sizeof(line) - 1) line[n++] = *p++;
        while (p < buf + len && *p != '\r' && *p != '\n') p++;
        line[n] = 0;

        q = line;
        while (*q == ' ' || *q == '\t') q++;
        if (*q != '[') continue;                  /* 段标题只认 '[' 开头的行 */

        if (block_start) {                        /* 上一段到此结束 */
            unsigned char sec = block_sec;
            if (!sec) sec = map_guess_section(block_start, line_start);
            if (!sec) {
                int cnt = map_count_lines(block_start, line_start);
                if (cnt > 0)
                    logf_("WARN map: section \"%s\" not recognized -> %d line(s) skipped",
                          header, cnt);
            } else {
                if (!block_sec)
                    logf_("map: section \"%s\" has no keyword -> guessed section %u from its entries",
                          header, sec);
                map_parse_block(block_start, line_start, sec);
            }
        }
        lstrcpynA(header, q, sizeof(header));
        block_sec = map_section_of(q);
        block_start = p;
    }
    if (block_start) {                            /* 最后一段 */
        unsigned char sec = block_sec;
        if (!sec) sec = map_guess_section(block_start, buf + len);
        if (!sec) {
            int cnt = map_count_lines(block_start, buf + len);
            if (cnt > 0)
                logf_("WARN map: section \"%s\" not recognized -> %d line(s) skipped",
                      header, cnt);
        } else {
            if (!block_sec)
                logf_("map: section \"%s\" has no keyword -> guessed section %u from its entries",
                      header, sec);
            map_parse_block(block_start, buf + len, sec);
        }
    }
    HeapFree(GetProcessHeap(), 0, buf);
    logf_("map: RCP_MAP.txt loaded (%d keyword(s), %d duplicate(s))", g_map_n, g_map_dup);
}


/* 0 = 不认；1 = out 里是控制台命令；2 = out 里是调试动作名 */

/* v3.7t2: 映射词的模糊匹配（第 9 步定的规则，2026-11-24 用户批准）
 *   · 只在精确查表失败时用；
 *   · 关键词（候选）长度 >=5 才参与，<=4 只认完全一致；
 *   · 允许差一个字母：删、插、换、相邻对调；
 *   · 前两个字母必须一样（否则 wrui 打错成 awrui 会被判成 swrui）；
 *   · 必须唯一命中，两个候选就不动。
 * 离线实测（18,064 次单字变异）：纠对 11,856，误判 14（0.08%）。
 */
static int edit_one(const char* a, const char* b)
{
    int la = (int)strlen(a), lb = (int)strlen(b), i, d = 0;

    if (la == lb) {
        for (i = 0; i < la; i++) if (a[i] != b[i]) break;
        if (i == la) return 0;                       /* 一样，不算差一个 */
        if (i + 1 < la && a[i] == b[i + 1] && a[i + 1] == b[i]) {
            for (i += 2; i < la; i++) if (a[i] != b[i]) return 0;
            return 1;                                /* 相邻对调 */
        }
        for (; i < la; i++) if (a[i] != b[i]) { if (++d > 1) return 0; }
        return d == 1;
    }
    if ((la > lb ? la - lb : lb - la) != 1) return 0;
    {
        const char* sh = la < lb ? a : b;            /* 短的 */
        const char* lo = la < lb ? b : a;            /* 长的 */
        int ls = la < lb ? la : lb;
        int k = 0;
        for (i = 0; i < ls; i++) {
            if (sh[i] == lo[i + k]) continue;
            if (++k > 1) return 0;
            if (sh[i] != lo[i + k]) return 0;
        }
        return 1;
    }
}

static int fuzzy_key_ok(const char* k, const char* c)
{
    return strlen(c) >= 5 && strlen(k) >= 5 && c[0] == k[0] && c[1] == k[1] && edit_one(c, k);
}

/* v3.8.3: 左边随便加，右边决定功能。
 * 右边值先归类；同一个左边词在多个段重复时按优先级取一个。 */
#define MAP_KIND_PLACE   0
#define MAP_KIND_WEATHER 1
#define MAP_KIND_CMD     2
#define MAP_KIND_GOTO    3
#define MAP_KIND_WEA     4
#define MAP_KIND_SPE     5
#define MAP_KIND_DBG     6

static int map_kind_of(const MapEnt* e)
{
    if (!e || !e->val[0]) return MAP_KIND_PLACE;
    if (map_starts_ci(e->val, "OnDebug")) return MAP_KIND_DBG;
    if (!lstrcmpiA(e->val, "TCL") || !lstrcmpiA(e->val, "TFC")) return MAP_KIND_SPE;
    if (!lstrcmpiA(e->val, "goto")) return MAP_KIND_GOTO;
    if (!lstrcmpiA(e->val, "Weather")) return MAP_KIND_WEA;
    if (map_starts_ci(e->val, "Hlp_Story_Teleporter_")) return MAP_KIND_PLACE;
    if (!lstrcmpiA(e->val, "Sunny_Full") || !lstrcmpiA(e->val, "Stormy") ||
        !lstrcmpiA(e->val, "Foggy")) return MAP_KIND_WEATHER;
    if (is_cmd_name(e->val)) return MAP_KIND_CMD;
    if (e->sec == MAP_SEC_TELE) return MAP_KIND_PLACE;
    if (e->sec == MAP_SEC_WEA)  return MAP_KIND_WEATHER;
    if (e->sec == MAP_SEC_DBG)  return MAP_KIND_DBG;
    if (e->sec == MAP_SEC_SPE)  return MAP_KIND_SPE;
    return MAP_KIND_CMD;                       /* [指令] 段，未知值按命令发 */
}

static int map_kind_prio(int kind)
{
    switch (kind) {
    case MAP_KIND_DBG:  return 6;
    case MAP_KIND_SPE:  return 5;
    case MAP_KIND_GOTO:
    case MAP_KIND_WEA:  return 4;
    case MAP_KIND_CMD:  return 3;
    default:            return 1;               /* 地名 / 天气名 */
    }
}

static const MapEnt* map_best_key(const char* key, int* kind_out)
{
    const MapEnt* best = NULL;
    int bestp = -1, i;
    if (!key || !key[0]) return NULL;
    for (i = 0; i < g_map_n; i++) {
        int k, p;
        if (strcmp(g_map[i].key, key)) continue;
        k = map_kind_of(&g_map[i]);
        p = map_kind_prio(k);
        if (p > bestp) {
            best = &g_map[i];
            bestp = p;
            if (kind_out) *kind_out = k;
        }
    }
    return best;
}

static const char* map_find_data(unsigned char sec, const char* key)
{
    int i;
    if (!key || !key[0]) return NULL;
    for (i = 0; i < g_map_n; i++) {
        int k;
        if (g_map[i].sec != sec) continue;
        k = map_kind_of(&g_map[i]);
        if (sec == MAP_SEC_TELE && k != MAP_KIND_PLACE) continue;
        if (sec == MAP_SEC_WEA  && k != MAP_KIND_WEATHER) continue;
        if (!strcmp(g_map[i].key, key)) return g_map[i].val;
    }
    return NULL;
}

static const char* map_fuzzy1_data(const char* key, unsigned char sec)
{
    char k[CMD_LEN], c[CMD_LEN];
    const char* hit = NULL;
    int i, n = 0;

    compact(key, k, sizeof(k));
    for (i = 0; i < g_map_n; i++) {
        int kind;
        if (g_map[i].sec != sec) continue;
        kind = map_kind_of(&g_map[i]);
        if (sec == MAP_SEC_TELE && kind != MAP_KIND_PLACE) continue;
        if (sec == MAP_SEC_WEA  && kind != MAP_KIND_WEATHER) continue;
        compact(g_map[i].key, c, sizeof(c));
        if (!strcmp(c, k)) continue;
        if (!fuzzy_key_ok(k, c)) continue;
        hit = g_map[i].key;
        if (++n > 1) return NULL;
    }
    return n == 1 ? hit : NULL;
}

static int map_prefix_lookup(unsigned char sec, const char* rest, char* out, int cap)
{
    const char* v;
    if (!rest || !rest[0]) return 0;
    v = map_find_data(sec, rest);
    if (!v) {
        const char* f = map_fuzzy1_data(rest, sec);
        if (!f) return 0;
        v = map_find_data(sec, f);
        if (!v) return 0;
        logf_("map-fix: \"%s\" -> %s \"%s\" (one letter off)", rest,
              sec == MAP_SEC_TELE ? "teleport" : "weather", f);
    }
    if (sec == MAP_SEC_TELE)
        _snprintf(out, (size_t)cap, "goto %s", v);
    else
        _snprintf(out, (size_t)cap, "Weather %s", v);
    return 1;
}

static const MapEnt* map_fuzzy_any_kind(const char* key)
{
    char k[CMD_LEN], c[CMD_LEN];
    const MapEnt* hit = NULL;
    int i, n = 0;

    compact(key, k, sizeof(k));
    for (i = 0; i < g_map_n; i++) {
        int kind = map_kind_of(&g_map[i]);
        if (kind == MAP_KIND_PLACE || kind == MAP_KIND_WEATHER) continue;
        compact(g_map[i].key, c, sizeof(c));
        if (!strcmp(c, k)) continue;
        if (!fuzzy_key_ok(k, c)) continue;
        hit = &g_map[i];
        if (++n > 1) return NULL;
    }
    return n == 1 ? hit : NULL;
}

static int map_is_builtin_prefix(const char* w)
{
    return !strcmp(w, "coc") || !strcmp(w, "tp") || !strcmp(w, "cs") ||
           !strcmp(w, "goto") || !strcmp(w, "weather") || !strcmp(w, "fw") ||
           !strcmp(w, "tq");
}

static int map_builtin_prefix(const char* w, const char* rest, char* out, int cap)
{
    if (!strcmp(w, "weather") || !strcmp(w, "fw") || !strcmp(w, "tq"))
        return map_prefix_lookup(MAP_SEC_WEA, rest, out, cap);
    return map_prefix_lookup(MAP_SEC_TELE, rest, out, cap);
}

static int map_line(const char* line, char* out, int cap)
{
    char w1[32], rest[LINE_CAP + 1];
    const char* p = line;
    const MapEnt* e;
    int kind = MAP_KIND_PLACE;
    int n = 0;

    out[0] = 0;
    if (!line || !g_map_n || cap < 8) return 0;
    while (*p == ' ' || *p == '\t') p++;
    while (*p && *p != ' ' && *p != '\t' && n < (int)sizeof(w1) - 1) {
        char c = *p++;
        if (c >= 'A' && c <= 'Z') c = (char)(c + 32);
        w1[n++] = c;
    }
    w1[n] = 0;
    while (*p == ' ' || *p == '\t') p++;
    map_norm(p, rest, sizeof(rest));
    if (!w1[0]) return 0;

    /* 整行就是一个多词别名（例如 harbour town）时，直接认 */
    {
        char full[LINE_CAP + 1];
        int fk = MAP_KIND_PLACE;
        const MapEnt* fe;
        map_norm(line, full, sizeof(full));
        if (strchr(full, ' ')) {
            fe = map_best_key(full, &fk);
            if (fe && fk != MAP_KIND_GOTO && fk != MAP_KIND_WEA) {
                if (fk == MAP_KIND_DBG) { lstrcpynA(out, fe->val, cap); return 2; }
                if (fk == MAP_KIND_SPE) { lstrcpynA(out, fe->val, cap); return 3; }
                if (fk == MAP_KIND_CMD) { _snprintf(out, (size_t)cap, "%s", fe->val); return 1; }
                if (fk == MAP_KIND_PLACE) { _snprintf(out, (size_t)cap, "goto %s", fe->val); return 1; }
                if (fk == MAP_KIND_WEATHER) { _snprintf(out, (size_t)cap, "Weather %s", fe->val); return 1; }
            }
        }
    }

    /* 1) 精确命中任意段的左边别名；右边决定功能 */
    e = map_best_key(w1, &kind);
    if (!e && !rest[0]) {
        e = map_fuzzy_any_kind(w1);
        if (e) {
            kind = map_kind_of(e);
            logf_("map-fix: \"%s\" -> keyword \"%s\" (one letter off)", line, e->key);
        }
    }
    if (e) {
        if (kind == MAP_KIND_DBG) { lstrcpynA(out, e->val, cap); return 2; }
        if (kind == MAP_KIND_SPE) { lstrcpynA(out, e->val, cap); return 3; }
        if (kind == MAP_KIND_GOTO || kind == MAP_KIND_WEA) {
            if (!rest[0]) return 0;
            if (is_cmd_name(w1) && strcmp(w1, "goto") && strcmp(w1, "weather")) return 0;
            return map_prefix_lookup(kind == MAP_KIND_GOTO ? MAP_SEC_TELE : MAP_SEC_WEA,
                                     rest, out, cap);
        }
        /* 内置前缀优先于普通命令/地名，和旧版一致 */
        if (map_is_builtin_prefix(w1))
            return map_builtin_prefix(w1, rest, out, cap);
        if (is_cmd_name(w1)) return 0;
        if (kind == MAP_KIND_CMD) {
            _snprintf(out, (size_t)cap, "%s%s%s", e->val, *p ? " " : "", p);
            return 1;
        }
        if (rest[0]) return 0;
        if (kind == MAP_KIND_PLACE) {
            _snprintf(out, (size_t)cap, "goto %s", e->val);
            return 1;
        }
        if (kind == MAP_KIND_WEATHER) {
            _snprintf(out, (size_t)cap, "Weather %s", e->val);
            return 1;
        }
        return 0;
    }

    /* 2) 表里没有这个词：内置前缀兜底（表里删掉那两行也能用） */
    if (map_is_builtin_prefix(w1))
        return map_builtin_prefix(w1, rest, out, cap);

    return 0;
}

/* v3.7t2: 主键自己是不是「扩展键」（扫描码前面带 E0 的那种）。
 * 实测（2026-11-24 用户日志）：INSERT / PAGE_UP 这类按键能触发，F2 / F5 / F6 / 字母全没反应，
 * 原因是这里以前一律按 variant=0（带扩展位）发；非扩展键带上 E0 就变成"不存在的键"。
 * 传送那条链路按 ini 的 TeleportKeyVariant 走（v3.9.0 起默认只发带扩展位的那个 = a；
 * 2026-12-04 实测 PAGE_UP 带扩展位那一下游戏就认，两种都发只是白白多花约 200 ms）。 */
static int vk_is_extended(UINT vk)
{
    switch (vk) {
    case VK_INSERT: case VK_DELETE: case VK_HOME: case VK_END:
    case VK_PRIOR:  case VK_NEXT:   case VK_LEFT: case VK_UP:
    case VK_RIGHT:  case VK_DOWN:   case VK_NUMLOCK: case VK_DIVIDE:
    case VK_SNAPSHOT: case VK_RCONTROL: case VK_RMENU:
        return 1;
    default:
        return 0;
    }
}

static int map_dispatch(const char* line)
{
    char out[LINE_CAP + 1];
    int kind = map_line(line, out, sizeof(out));

    if (!kind) return 0;
    if (kind == 3) {                   /* tcl / tfc：交给原来的自由镜头逻辑 */
        int which = lstrcmpiA(out, "TFC") ? 1 : 2;
        logf_("map: \"%s\" -> bethesda action %s", line, out);
        return bethesda_run(which);
    }
    if (kind == 2) {
        BlkKey k;
        int src;

        src = find_game_binding(out, &k);
        if (!src || !k.vk) {
            logf_("map: debug action %s has no key -> line dropped", out);
            bethesda_consume_line();
            return 1;
        }
        logf_("map: \"%s\" -> debug key %s (ext=%d)", line, k.spec, vk_is_extended(k.vk));
        g_cap_mute_until = GetTickCount64() + 600;
        console_erase(g_line_n);
        Sleep(60);
        if (!hide_console()) logf_("map: console hide failed before the debug key");
        Sleep(120);
        if (!send_combo_physical(&k, vk_is_extended(k.vk) ? 0 : 1, g_tele_hold))
            logf_("map: debug key %s could not be sent", k.spec);
        return 1;
    }
    /* v3.8.5: 映射结果和原行一模一样就不再补发。典型是插件自己注入的 "Weather Stormy"
       被抓回来又映射回自己 —— v3.8.4 实机里 tq/fw storm 就这样每 ~700 ms 补发一轮，
       能连发几十次。返回 0 交回正常流程：首词是真命令时清行逻辑本来就不碰它。 */
    if (!lstrcmpiA(out, line)) {
        logf_("map: \"%s\" is already the mapped form, nothing to resend", line);
        return 0;
    }
    logf_("map: \"%s\" -> \"%s\"", line, out);
    lstrcpynA(g_resend, out, sizeof(g_resend));
    g_resend_back = g_line_n;
    g_resend_at = GetTickCount64() + (ULONGLONG)g_case_delay;
    return 1;
}

static int bethesda_dispatch(const char* line)
{
    int which;

    if (map_dispatch(line)) return 1;
    which = bethesda_which(line);
    if (!which) return 0;
    return bethesda_run(which);
}

static void cap_line_reset(void)
{
    g_line_n = 0;
    g_line_bad = 0;
    g_line[0] = 0;
    g_len_chars = 0;      /* v3.6 S2 */
    g_len_trust = 1;
    g_len_nonascii = 0;
    g_trust_vk = 0;       /* v3.7t3 */
    g_ctrl_seen = 0;      /* v3.6.3 */
    g_box_leftover = 0;   /* v3.6 S3b: 行都换了，残留也归零（ESC/关控制台/回车） */
}

/* WM_CHAR：这才是真正的字符，不需要任何推断 */
static void cap_handle_char(int c)
{
    if (c == 0x08) {                                  /* 退格 */
        if (g_line_n > 0) g_line[--g_line_n] = 0;
        if (g_len_chars > 0) g_len_chars--;           /* v3.6 S2: 退格拿掉一个字 */
        else if (g_box_leftover > 0) g_box_leftover--;/* v3.6 S3b: 玩家自己在删残留 */
        return;
    }
    if (c == 0x0D) {                                  /* 回车 */
        if (g_line_n > 0 && !g_line_bad) {
            if (!bethesda_dispatch(g_line)) erase_try(queue_resend());   
        } else if (g_line_bad) {
            /* v3.0: 以前这里是彻底静默 —— 表现就是"按了回车毫无反应"，日志里一个字都没有。
               现在至少留下证据：这一行是因为什么被丢掉的。 */
            logf_("map: line abandoned (bad=1, %d char(s), trust=%d, trust_vk=0x%02X): \"%s\"",
                  g_line_n, g_len_trust, g_trust_vk, g_line);
            /* v3.6 S3c: 这行内容不能用于补发（含非 ASCII 字节 / Tab 改过），但被拒的文字照样要清。
               粘贴里的全角空格就是这一类 —— 之前因为它被标 bad，整条都不删（用户实测②）。 */
            erase_try(0);
        } else {
            logf_("map: empty line at Enter (nothing captured) - press was ignored");
        }
        /* v3.6 S2: 长度与可信度只在异常时打一行，正常行不刷日志。 */
        if (!g_len_trust || g_len_nonascii || g_len_chars != g_line_n) {
            logf_("line: %d char(s) counted, buffer %d, trust=%d, nonascii=%d, trust_vk=0x%02X%s",
                  g_len_chars, g_line_n, g_len_trust, g_len_nonascii, g_trust_vk,
                  g_len_trust ? "" : " (content may differ)");
        }
        cap_line_reset();
        return;
    }
    if (c == 0x1B) { cap_line_reset(); return; }       /* ESC：控制台关/清行 */
    if (c == 0x60) return;                             /* '`'/'^' = 控制台开关，游戏不插进输入行 */
    if (c == 0x09) { g_line_bad = 1; g_len_trust = 0; g_trust_vk = VK_TAB; return; }   /* Tab = 补全 */
    /* v3.6.3（用户 2026-11-22 实测）：粘贴的行里混进过看不见的控制字符（0x00-0x1F 里除退格/回车/
       Tab/ESC 之外的那些）。控制台自己不把它插进输入行，我们却把它当成"行内容不可信"，于是整行被
       判废 —— 表现就是"复制来的正确命令只清空、不补正"。这里改成忽略掉、不计数、不毒整行。 */
    if (c < 0x20) {
        if (!g_ctrl_seen) {
            g_ctrl_seen = 1;
            logf_("capture: ignored control char 0x%02X in the input line (console ignores it too)", c);
        }
        return;
    }
    if (c > 0x7E) {                                    /* 非 ASCII（GBK/IME 字节）：字节数不可信，整行作废 */
        g_line_bad = 1;
        g_len_nonascii = 1;                            /* v3.6 S2 */
        g_len_chars++;                                 /* 可见字节仍算一格 */
        return;
    }
    g_len_chars++;                                     /* v3.6 S2: 超长行照样计数 */
    if (g_line_n < LINE_CAP) {
        g_line[g_line_n++] = (char)c;
        g_line[g_line_n] = 0;
    } else {
        g_line_bad = 1;
    }
}

/* 少数不产生 WM_CHAR 的键（光标移动/历史/补全）仍要看 KEYDOWN，否则行内容会对不上输入框。
 * v3.0: 只有「真的会改变行内容」的键才作废整行。光标类（Home/End/左右/翻页）只挪光标，
 * 内容没变，而我们发送前本来就会先按 N 次右方向键把光标推到行尾（v2.5 的做法），
 * 所以它们不再让整行作废 —— 否则玩家在控制台里按了一下方向键，整条命令就被静默丢掉。 */
static void cap_handle_keydown(UINT vk)
{
    switch (vk) {
    case VK_UP: case VK_DOWN: case VK_TAB:
    case VK_INSERT: case VK_DELETE:
        g_line_bad = 1;        /* 历史 / 补全 / 改写模式 / 删除：行内容被换掉了，抓的对不上 */
        g_len_trust = 0;       /* v3.6 S2: 字数不再可信 */
        g_trust_vk = vk;       /* v3.7t3: 只记日志，不再因此放弃清行 */
        return;
    case VK_HOME: case VK_END:
    case VK_LEFT: case VK_RIGHT:
    case VK_PRIOR: case VK_NEXT:
        return;                /* 只动光标，不动内容 */
    case VK_ESCAPE:
        cap_line_reset();
        return;
    }
}

static int cap_is_dup(DWORD t, UINT msg, WPARAM wp)
{
    return g_cap_seen_valid && t == g_cap_seen_t && msg == g_cap_seen_msg && wp == g_cap_seen_wp;
}

static void cap_mark(DWORD t, UINT msg, WPARAM wp)
{
    g_cap_seen_valid = 1;
    g_cap_seen_t = t;
    g_cap_seen_msg = msg;
    g_cap_seen_wp = wp;
}

static void cap_drain(void)
{
    LONG w;
    LONG gap;
    ULONGLONG now = GetTickCount64();
    ULONGLONG flap = (ULONGLONG)g_console_flap_ms;

    /* v3.8.8: 控制台可见性去抖。
       轮询偶尔会把「开着的控制台」读成不可见（引擎调用瞬时失败、控制台开关动画帧），
       旧逻辑一看到「不可见 -> 可见」就当刚打开：把队列丢掉 + 清空行。于是玩家刚敲的几个字
       没了、回车时手里空空的（日志 `empty line at Enter`），输入框里的字自然也清不掉。
       现在要求「连续不可见 >= ConsoleFlapMs」才算真的关了；短暂抖动保留行和队列。
       flap=0 时行为和 v3.8.7 完全一致（下一步就会判定为真关/真开）。 */
    if (!g_console_visible) {
        if (g_cap_was_visible) { g_con_hid_at = now; g_cap_was_visible = 0; }
        if (g_con_hid_at && now - g_con_hid_at >= flap) {
            cap_line_reset();                       /* 真的关了：清行 */
            g_con_hid_at = 0;
        }
    } else if (!g_cap_was_visible) {
        if (g_con_hid_at && now - g_con_hid_at < flap) {
            /* 抖动：不算重新打开，行和队列都留着 */
            if (now - g_flap_log_at > 1000) {
                g_flap_log_at = now;
                logf_("capture: console visibility flap (%llu ms) -> line kept",
                      (unsigned long long)(now - g_con_hid_at));
            }
            g_con_hid_at = 0;
        } else {
            /* 真·刚打开：丢掉打开之前积压的消息 */
            /* v3.0: 用「直接把读指针拖到当前写指针」代替 MSG.time 比较。原来的做法拿
               GetTickCount64 去和消息的 MSG.time 比，控制台刚打开那一瞬间投递的消息会被判成
               "打开之前"而丢掉 —— 表现就是刚打开控制台敲的第一个字符消失，整行认不出来，
               回车毫无反应。清队列没有这个误伤。 */
            g_cap_r = g_cap_next;
            g_cap_seen_valid = 0;
            cap_line_reset();
            g_con_hid_at = 0;
            logf_("capture: console opened, reading WM_CHAR");
        }
        g_cap_was_visible = 1;
    }

    w = g_cap_w;                                       /* 快照必须在清队列之后取 */
    gap = (LONG)(g_cap_next - g_cap_r);
    if (gap > CAP_RING) {                              /* 工作线程落后太多：跳过旧的 */
        g_cap_r = g_cap_next - CAP_RING;
        g_line_bad = 1;
        g_trust_vk = 0xFFFF;   /* v3.7t3: 抓取环溢出（掉记录，不是某个键） */
        logf_("capture: ring overrun, %ld record(s) dropped", (long)(gap - CAP_RING));
    }

    while (g_cap_r < w) {
        CapRec* r = &g_cap_ring[g_cap_r & (CAP_RING - 1)];
        g_cap_r++;
        if (!g_console_visible) continue;
        if (GetTickCount64() < g_cap_mute_until) {
            /* v3.8.9: 静音期里收到的键 = 插件自己刚注入的那几个。不回放，但要数下来：
               tcl 清行后靠它确认「游戏真的收到了退格」，不用再靠猜的固定等待。 */
            if (r->msg == WM_CHAR && (int)r->wp == 8) InterlockedIncrement(&g_inj_back);
            else if (r->msg == WM_KEYDOWN && (int)r->wp == VK_RIGHT) InterlockedIncrement(&g_inj_right);
            continue;                                  /* 自己注入的字符（补发/粘贴） */
        }
        if (cap_is_dup(r->t, r->msg, r->wp)) continue;             /* 同一条消息被看见的第二次 */
        cap_mark(r->t, r->msg, r->wp);
        if (r->msg == WM_CHAR) cap_handle_char((int)r->wp);
        else if (r->msg == WM_KEYDOWN) cap_handle_keydown((UINT)r->wp);
        /* v3.0: 鼠标点击不再作废整行 —— 点击只挪光标，内容不变；发送前会先把光标推到行尾。 */
    }
}

/* ---------------- ini hot-reload / ini 热重载 ---------------- */
static FILETIME g_ini_ft;
static int g_ini_ft_valid = 0;

static FILETIME g_map_ft;
static int g_map_ft_valid = 0;

/* v3.7t2: RCP_MAP.txt 也支持热重载（和 ini 一样按修改时间判断） */
static int map_mtime_changed(void)
{
    char path[MAX_PATH];
    WIN32_FILE_ATTRIBUTE_DATA fad;

    _snprintf(path, sizeof(path), "%s\\RCP_MAP.txt", g_dir);
    if (!GetFileAttributesExA(path, GetFileExInfoStandard, &fad)) return 0;
    if (!g_map_ft_valid) {
        g_map_ft = fad.ftLastWriteTime;
        g_map_ft_valid = 1;
        return 0;
    }
    if (CompareFileTime(&fad.ftLastWriteTime, &g_map_ft) == 0) return 0;
    g_map_ft = fad.ftLastWriteTime;
    return 1;
}

static int ini_mtime_changed(void)
{
    WIN32_FILE_ATTRIBUTE_DATA fad;
    if (!GetFileAttributesExA(g_ini, GetFileExInfoStandard, &fad)) return 0;
    if (!g_ini_ft_valid) {
        g_ini_ft = fad.ftLastWriteTime;
        g_ini_ft_valid = 1;
        return 0;
    }
    if (CompareFileTime(&fad.ftLastWriteTime, &g_ini_ft) == 0) return 0;
    g_ini_ft = fad.ftLastWriteTime;
    return 1;
}

/* ---------------- log state / 日志开关 ---------------- */
static void apply_log_state(void)
{
    if (g_log_enabled) {
        if (g_log == INVALID_HANDLE_VALUE) {
            WIN32_FILE_ATTRIBUTE_DATA fad;
            g_log = CreateFileA(g_log_path, FILE_APPEND_DATA,
                                FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                                OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
            /* v3.3: 接着上一局的计数走；用路径查大小（FILE_APPEND_DATA 句柄不保证有读权限） */
            if (g_log != INVALID_HANDLE_VALUE &&
                GetFileAttributesExA(g_log_path, GetFileExInfoStandard, &fad))
                g_log_bytes = ((ULONGLONG)fad.nFileSizeHigh << 32) | fad.nFileSizeLow;
            else
                g_log_bytes = 0;
            g_log_lines = 0;
        }
    } else if (g_log != INVALID_HANDLE_VALUE) {
        CloseHandle(g_log);
        g_log = INVALID_HANDLE_VALUE;
    }
}

/* ---------------- v3.3: selfcheck / 自查 ----------------
 * 出问题时把"每个子系统能不能用"逐条写进日志，一眼看出是哪儿没工作。
 * 触发：启动约 15 秒、ini 热重载、控制台里输入 rcpdiag。
 */
static void selfcheck(const char* when)
{
    int ok = 0, warn = 0, fail = 0;
    int con_ok;
    int loading = (g_game_hwnd == NULL);   /* 窗口还没出现 = 游戏还在加载，不能按"坏了"算 */

    logf_("selfcheck: ===== %s =====", when);
    if (loading) logf_("selfcheck: [INFO] game window not found yet -> engine-dependent checks are WARN");

    if (GetFileAttributesA(g_ini) != INVALID_FILE_ATTRIBUTES) { ok++; logf_("selfcheck: [PASS] ini <game>\\RCP_RisenConsolePlus.ini"); }
    else { char sp[MAX_PATH]; fail++; scrub_path(g_ini, sp, sizeof(sp)); logf_("selfcheck: [FAIL] ini missing: %s", sp); }

    if (g_hk_vk) { ok++; logf_("selfcheck: [PASS] toggle key %s (vk=0x%X)", g_toggle_key, g_hk_vk); }
    else { fail++; logf_("selfcheck: [FAIL] toggle key invalid: %s", g_toggle_key); }
    if (g_sk_vk) { ok++; logf_("selfcheck: [PASS] snapshot key %s (vk=0x%X)", g_snapshot_key, g_sk_vk); }
    else if (lstrcmpiA(g_snapshot_key, "None"))
        { warn++; logf_("selfcheck: [WARN] snapshot key invalid: %s", g_snapshot_key); }
    {
        RcpSlotV1* fp = g_bus_ok ? rcpBusPeer(RCP_ID_RCP, 3000) : NULL;
        if (fp && fp->frame)
            logf_("selfcheck: [INFO] frame source ok (peer frame=%llu, stall %d ms)",
                  fp->frame, g_frame_stall_ms);
        else
            logf_("selfcheck: [INFO] no peer frame source -> frame-stall watchdog inactive");
    }

    if (g_pk_vk) { ok++; logf_("selfcheck: [PASS] paste key %s", g_paste_key); }
    else { warn++; logf_("selfcheck: [WARN] paste key invalid or paste disabled: %s", g_paste_key); }

    if (g_game_n > 0) { ok++; logf_("selfcheck: [PASS] ConfigDefault.xml: %d debug keys", g_game_n); }
    else if (g_game_commented) {
        /* v3.8: publicbeta 把 <DebugKeys> 整段注释掉是常态，不算故障 */
        logf_("selfcheck: [INFO] ConfigDefault.xml: <DebugKeys> commented out (publicbeta) -> builtin 46 for blocking; "
              "debug-key words and the tcl teleport step will not fire");
    }
    else { warn++; logf_("selfcheck: [WARN] ConfigDefault.xml unreadable -> builtin 46-key table"); }
    log_layout();

    if (g_cmd_n > 0) { ok++; logf_("selfcheck: [PASS] RCP_ConsoleCommands.txt: %d entries", g_cmd_n); }
    else { fail++; logf_("selfcheck: [FAIL] RCP_ConsoleCommands.txt missing -> case fix and mapping off"); }

    /* v3.7: 别名表 */
    if (!g_map_on) logf_("selfcheck: [INFO] RCP_MAP.txt disabled (MapRCP=0)");
    else if (g_map_n > 0) logf_("selfcheck: [PASS] RCP_MAP.txt: %d keyword(s)", g_map_n);
    else { warn++; logf_("selfcheck: [WARN] RCP_MAP.txt not loaded -> coc/tp/cs and aliases off"); }

    /* v3.6 S3: 命令名清单（决定"被拒的行"要不要清空） */
    if (g_cmd_names_n > 0)
        logf_("selfcheck: [PASS] command names: %d, rejected-line erase %s (delay %d ms)",
              g_cmd_names_n, g_erase_on ? "on" : "off", g_erase_delay);
    else { warn++; logf_("selfcheck: [WARN] no RCP-COMMANDS block -> rejected lines are left alone"); }

    con_ok = resolve_console();
    if (con_ok) { ok++; logf_("selfcheck: [PASS] eCConsole2 exports resolved"); }
    else if (loading) { warn++; logf_("selfcheck: [WARN] eCConsole2 exports not ready (game still loading)"); }
    else { fail++; logf_("selfcheck: [FAIL] eCConsole2 exports missing -> console features dead"); }

    /* v3.6 S2b2: 输入法观察计数（只统计，不改消息） */
    logf_("selfcheck: [INFO] ime watch: %ld non-ASCII WM_CHAR, %ld WM_IME_* (last 0x%04X/0x%04X)",
          (long)g_ime_chars, (long)g_ime_msgs,
          (unsigned)g_ime_last_code, (unsigned)g_ime_last_msg);
    /* v3.6 S2c: 输入法语言守卫（把游戏窗口切成英文布局） */
    if (!g_lang_guard) {
        logf_("selfcheck: [INFO] ime language guard off (DisableImeInGame=0)");
    } else if (!g_game_hwnd) {
        logf_("selfcheck: [INFO] ime language guard waiting for the game window");
    } else {
        DWORD ltid = GetWindowThreadProcessId(g_game_hwnd, NULL);
        HKL cur_l = ltid ? GetKeyboardLayout(ltid) : NULL;
        if (g_hkl_us && (DWORD_PTR)cur_l == (DWORD_PTR)g_hkl_us) {
            ok++;
            logf_("selfcheck: [PASS] ime language guard: game window layout 0x%04X (English, IME off)",
                  (unsigned)(DWORD_PTR)cur_l);
        } else {
            logf_("selfcheck: [INFO] ime language guard: layout 0x%04X, want 0x%04X (tries=%d, ime ctx detached=%s)",
                  (unsigned)(DWORD_PTR)cur_l, (unsigned)(DWORD_PTR)g_hkl_us, g_lang_tries,
                  g_ime_ctx_hwnd ? "yes" : "no");
        }
    }

    /* v3.7t3: 先真解析一次相机入口再判。这几个指针要到第一次打 tcl/tfc 才被填，
       以前自检只看指针 → 一局都没用过 tcl 时必然报 [FAIL]，把真故障淹掉了
       （2026-11-26 实机日志就是这个误报）。resolve_camera 只做 GetModuleHandle /
       GetProcAddress / RVA 字节校验，不碰游戏状态；失败原因它自己会记 "tcl:" 一行。 */
    if (!loading) resolve_camera();
    if (g_togff && g_isext && g_cam_vtbl && g_conhide) { ok++; logf_("selfcheck: [PASS] tcl engine layer ready"); }
    else if (loading) { warn++; logf_("selfcheck: [WARN] tcl engine layer not ready (game still loading)"); }
    else if (!GetModuleHandleA("Script_Game.dll") || !GetModuleHandleA("Game.dll")) {
        /* v3.7: 主菜单/读档前 Script_Game.dll 还没加载，这时 tcl 当然用不了，不是坏。
           2026-11-26 实机：自检在 00:00:20 报 FAIL（Script_Game=0），00:02:11 打 tcl 一切正常。 */
        warn++;
        logf_("selfcheck: [WARN] tcl waits for Script_Game.dll (not loaded yet; tcl/tfc work after you load a save)");
    }
    else {
        fail++;
        logf_("selfcheck: [FAIL] tcl disabled: togff=%d isext=%d vtbl=%d hide=%d",
              g_togff ? 1 : 0, g_isext ? 1 : 0, g_cam_vtbl ? 1 : 0, g_conhide ? 1 : 0);
    }

    if (g_toggle_live) { ok++; logf_("selfcheck: [PASS] toggle hotkey registered (window active)"); }
    else { warn++; logf_("selfcheck: [WARN] toggle hotkey not registered (window inactive or key busy)"); }

    logf_("selfcheck: [INFO] block_hotkeys=%d dev=%d block=%d devonly=%d focusmode=%d",
          g_bh_n, (int)g_dev_cached, g_block_keys, g_block_dev_only, g_focus_mode);

    if (g_cap_hook) { ok++; logf_("selfcheck: [PASS] capture hook on tid=%lu", (unsigned long)g_cap_tid); }
    else if (loading) { warn++; logf_("selfcheck: [WARN] capture hook not installed yet (game still loading)"); }
    else { fail++; logf_("selfcheck: [FAIL] capture hook not installed -> tcl / case fix / mapping dead"); }

    if (g_game_hwnd) {
        ok++;
        logf_("selfcheck: [PASS] game window %p, active=%d", (void*)g_game_hwnd, (int)g_active);
    } else { warn++; logf_("selfcheck: [WARN] game window not found yet"); }

    if (g_bus_ok) {
        RcpSlotV1* p = rcpBusPeer(RCP_ID_RCP, 3000);
        ok++;
        if (p) logf_("selfcheck: [PASS] bus peer %s %s (pid=%u, act=%s)", p->name, p->pver, p->pid, p->act);
        else logf_("selfcheck: [PASS] bus joined, no peer (single-plugin install is fine)");
    } else if (g_bus_enabled) {
        warn++;
        logf_("selfcheck: [WARN] bus not joined (name taken or layout mismatch) -> no peer link");
    } else {
        logf_("selfcheck: [INFO] bus disabled by ini");
    }

    if (g_hang_watch) {
        ok++;
        logf_("selfcheck: [PASS] hang watchdog on (threshold %d ms, stack=%d, max %d reports)",
              g_hang_ms, g_hang_stack, g_hang_max);
    } else {
        logf_("selfcheck: [INFO] hang watchdog off (HangWatch=0)");
    }

    logf_("selfcheck: ===== %d ok, %d warn, %d fail =====", ok, warn, fail);
}

/* ---------------- v3.4: 卡死看门狗 / hang watchdog ----------------
 * 进程还活着、但游戏不再响应时，先把现场追加到 RCP_RisenConsolePlus_crash.log（和崩溃同一个文件），
 * 这样玩家随后用任务管理器强杀也不丢证据。判定要三条同时成立：
 *   ① 游戏 UI 线程心跳（消息钩子 +1）停在原地  ② 系统认为窗口"未响应"  ③ WM_NULL 探活超时
 * 另外两条"不算卡死"的过滤器（2026-11-16 实机误报后加）：
 *   ④ 进程这 500ms 用了 ≥25ms CPU（在读盘/解压/渲染，是在干活）
 *   ⑤ 启动后 HangGraceMs 之内（读盘慢）
 *
 * 抓栈时"挂起窗口"压到最小：SuspendThread -> GetThreadContext -> ReadProcessMemory 拷 ≤4KB 栈
 * -> 立刻 ResumeThread；格式化、查模块、写文件全在恢复之后做。
 * 这样即使是"卡在 LoadLibrary 里"（持加载器锁）也不会把看门狗自己卡死。
 */
static void snap_thread(HANDLE h, DWORD tid)
{
    static unsigned char stk[4096];         /* 只读窗口，避免大栈/大分配 */
    HANDLE t;
    CONTEXT c;
    DWORD_PTR sp = 0, rip = 0, rbpv = 0;    /* v3.5.1: 指令指针 / 帧指针 */
    SIZE_T got = 0;
    char b[200];
    int i, shown = 0;

    ZeroMemory(stk, sizeof(stk));
    t = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, tid);
    if (!t) { crash_ws(h, "stk: (OpenThread failed)\r\n"); return; }
    if (SuspendThread(t) == (DWORD)-1) { crash_ws(h, "stk: (SuspendThread failed)\r\n"); CloseHandle(t); return; }
    ZeroMemory(&c, sizeof(c));
    c.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
    if (GetThreadContext(t, &c)) {
        MEMORY_BASIC_INFORMATION mbi;
        SIZE_T want = sizeof(stk);
        sp = (DWORD_PTR)c.Rsp;
        rip = (DWORD_PTR)c.Rip;
        rbpv = (DWORD_PTR)c.Rbp;
        /* 只读页内那一段：栈顶附近常紧贴保护页，直接读 4KB 会整块失败 */
        if (VirtualQuery((LPCVOID)sp, &mbi, sizeof(mbi)) == sizeof(mbi)) {
            DWORD_PTR base = (DWORD_PTR)mbi.BaseAddress;
            if (sp < base || (sp - base) >= mbi.RegionSize) want = 0;
            else {
                SIZE_T room = mbi.RegionSize - (SIZE_T)(sp - base);
                if (room < want) want = room;
            }
            if (!(mbi.Protect & (PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY |
                                 PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE |
                                 PAGE_EXECUTE_WRITECOPY))) want = 0;
        } else want = 0;
        if (want >= 64 && !ReadProcessMemory(GetCurrentProcess(), (LPCVOID)sp, stk, want, &got)) got = 0;
    }
    ResumeThread(t);                        /* 立刻恢复，之后的活都在外部做 */
    CloseHandle(t);

    if (!sp) { crash_ws(h, "stk: (GetThreadContext failed)\r\n"); return; }
    _snprintf(b, sizeof(b), "stk: rip=0x%llX rsp=0x%llX rbp=0x%llX\r\n",
              (unsigned long long)rip, (unsigned long long)sp, (unsigned long long)rbpv);
    crash_ws(h, b);
    if (!got) { crash_ws(h, "stk: (stack memory unreadable)\r\n"); return; }
    for (i = 0; i + 8 <= (int)got && shown < 12; i += 8) {
        DWORD_PTR v = *(DWORD_PTR*)(stk + i);
        MEMORY_BASIC_INFORMATION mbi;
        if (v < 0x10000) continue;
        if (VirtualQuery((LPCVOID)v, &mbi, sizeof(mbi)) != sizeof(mbi)) continue;
        if (!(mbi.Protect & (PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE |
                             PAGE_EXECUTE_WRITECOPY))) continue;
        crash_wmod(h, "stk: ", v);
        shown++;
    }
    if (!shown) crash_ws(h, "stk: (nothing on the stack looked like code)\r\n");
}

/* v3.5: who triggered the snapshot / 触发原因（"ui" | "frame" | "manual"） */
static const char* g_hang_reason = "ui";

/* v3.6.2（§3.1，用户 2026-11-21 点名）：读盘只能**推迟**报告，不能永久豁免。
 * v3.6.1 里只要这 500 ms 读到 ≥1 MB 就把 last_prog 往前推；真卡死时如果引擎还在零星读盘，
 * 快照就会永远不写。现在：连续读盘最多 90 秒（用户定 90 秒，理由是这游戏读盘不快），
 * 到点就回到原判据照样判、照样写快照，并在快照里加一行 note 说明当时在读盘。 */
#define LOAD_HOLD_MAX_MS 90000ULL
static volatile int g_load_capped = 0;   /* 1 = 本段连续读盘已超上限（快照要加 note） */
static ULONGLONG g_load_streak = 0;      /* 本段连续读盘的起点（0 = 当前没在读盘） */

/* v3.5: grab one thread -- header (tid / cpu / suspend count) + up to 12 code
 * addresses from its stack. Same suspend -> context -> copy -> resume order as
 * snap_thread(), but with its own formatting: the crash-callback path
 * (snap_thread) stays byte-identical, it runs inside the unhandled-exception
 * filter where ordering and allocations must not change. */
static void snap_one_thread(HANDLE h, DWORD tid, const char* kind, int idx, LONG susp)
{
    static unsigned char stk[4096];
    HANDLE t;
    CONTEXT c;
    DWORD_PTR sp = 0, rip = 0, rbpv = 0;    /* v3.5.1: 指令指针 / 帧指针 */
    SIZE_T got = 0;
    ULONGLONG cpu_ms = 0;
    char b[300];
    int i, shown = 0;

    t = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION,
                   FALSE, tid);
    if (t) {
        FILETIME ct, et, kt, ut;
        ULARGE_INTEGER k, u;
        if (GetThreadTimes(t, &ct, &et, &kt, &ut)) {
            k.LowPart = kt.dwLowDateTime; k.HighPart = kt.dwHighDateTime;
            u.LowPart = ut.dwLowDateTime; u.HighPart = ut.dwHighDateTime;
            cpu_ms = (k.QuadPart + u.QuadPart) / 10000ULL;
        }
    }
    _snprintf(b, sizeof(b), "--- thread #%d %s tid=%lu cpu=%llums suspend=%ld ---\r\n",
              idx, kind, (unsigned long)tid, (unsigned long long)cpu_ms, (long)susp);
    crash_ws(h, b);
    if (!t) { crash_ws(h, "stk: (OpenThread failed)\r\n"); return; }

    ZeroMemory(stk, sizeof(stk));
    if (SuspendThread(t) == (DWORD)-1) {
        crash_ws(h, "stk: (SuspendThread failed)\r\n");
        CloseHandle(t);
        return;
    }
    ZeroMemory(&c, sizeof(c));
    c.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
    if (GetThreadContext(t, &c)) {
        MEMORY_BASIC_INFORMATION mbi;
        SIZE_T want = sizeof(stk);
        sp = (DWORD_PTR)c.Rsp;
        rip = (DWORD_PTR)c.Rip;
        rbpv = (DWORD_PTR)c.Rbp;
        if (VirtualQuery((LPCVOID)sp, &mbi, sizeof(mbi)) == sizeof(mbi)) {
            DWORD_PTR base = (DWORD_PTR)mbi.BaseAddress;
            if (sp < base || (sp - base) >= mbi.RegionSize) want = 0;
            else {
                SIZE_T room = mbi.RegionSize - (SIZE_T)(sp - base);
                if (room < want) want = room;
            }
            if (!(mbi.Protect & (PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY |
                                 PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE |
                                 PAGE_EXECUTE_WRITECOPY))) want = 0;
        } else want = 0;
        if (want >= 64 &&
            !ReadProcessMemory(GetCurrentProcess(), (LPCVOID)sp, stk, want, &got)) got = 0;
    }
    ResumeThread(t);              /* release immediately; formatting happens afterwards */
    CloseHandle(t);

    if (!sp) { crash_ws(h, "stk: (GetThreadContext failed)\r\n"); return; }
    _snprintf(b, sizeof(b), "stk: rip=0x%llX rsp=0x%llX rbp=0x%llX\r\n",
              (unsigned long long)rip, (unsigned long long)sp, (unsigned long long)rbpv);
    crash_ws(h, b);
    if (!got) { crash_ws(h, "stk: (stack memory unreadable)\r\n"); return; }
    for (i = 0; i + 8 <= (int)got && shown < 12; i += 8) {
        DWORD_PTR v = *(DWORD_PTR*)(stk + i);
        MEMORY_BASIC_INFORMATION mbi;
        if (v < 0x10000) continue;
        if (VirtualQuery((LPCVOID)v, &mbi, sizeof(mbi)) != sizeof(mbi)) continue;
        if (!(mbi.Protect & (PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE |
                             PAGE_EXECUTE_WRITECOPY))) continue;
        crash_wmod(h, "stk: ", v);
        shown++;
    }
    if (!shown) crash_ws(h, "stk: (nothing on the stack looked like code)\r\n");
}

/* v3.5: every OTHER thread of this process (the UI thread is written first by
 * snap_thread, exactly like v3.4). Never suspends ourselves -- we are the
 * hangwatch thread -- that would deadlock. */
#define SNAP_MAX_THREADS 48
static void snap_other_threads(HANDLE h, DWORD ui_tid)
{
    HANDLE snap;
    THREADENTRY32 te;
    DWORD me = GetCurrentThreadId(), pid = GetCurrentProcessId(), ui = ui_tid;
    char b[220];
    int idx = 0, seen = 0;

    _snprintf(b, sizeof(b), "--- other threads (ui_tid=%lu, self=%lu) ---\r\n",
              (unsigned long)ui, (unsigned long)me);
    crash_ws(h, b);
    snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snap == INVALID_HANDLE_VALUE) {
        crash_ws(h, "thr: (toolhelp snapshot failed)\r\n");
        return;
    }
    te.dwSize = sizeof(te);
    if (Thread32First(snap, &te)) {
        do {
            if (te.th32OwnerProcessID != pid) continue;
            if (te.th32ThreadID == me || te.th32ThreadID == ui) continue;
            if (idx >= SNAP_MAX_THREADS) {
                crash_ws(h, "thr: (more threads, list truncated)\r\n");
                break;
            }
            snap_one_thread(h, te.th32ThreadID, "thr", idx++, -1L);   /* no suspend count in THREADENTRY32 */
            seen++;
        } while (Thread32Next(snap, &te));
    }
    CloseHandle(snap);
    _snprintf(b, sizeof(b), "thr: %d thread(s) recorded\r\n", seen);
    crash_ws(h, b);
}

static volatile LONG g_hang_manual = 0;   /* v3.5: 1 = SnapshotKey */
static volatile LONG g_snap_busy = 0;     /* v3.5: 防重入（自动与手动不交叉写） */

/* v3.5: SnapshotKey -> grab everything now. No threshold, no report budget. */
/* v3.5: defined further down, used by the snapshot writer above them */
static ULONGLONG cpu_100ns_now(void);
static void hang_snapshot(int n, ULONGLONG dur);

static void manual_snapshot(void)
{
    logf_("snapshot: manual (SnapshotKey) -> writing now");
    g_hang_manual = 1;
    hang_snapshot(0, 0);
    g_hang_manual = 0;
}

static void hang_snapshot(int n, ULONGLONG dur)
{
    char b[420], peer[220], line3[200], dmp[MAX_PATH];
    HANDLE h;
    SYSTEMTIME st;
    ULONGLONG cpu = cpu_100ns_now(), io = 0, frames = 0;
    IO_COUNTERS ioc;
    RcpSlotV1* pp;
    DWORD_PTR res = 0;
    DWORD tid;
    int pump = 0, ish = 0, i, k, thr;
    int manual;
    const char* reason;

    if (InterlockedCompareExchange(&g_snap_busy, 1, 0) != 0) return;   /* already writing */
    manual = g_hang_manual ? 1 : 0;        /* read once: another thread may change it */
    reason = manual ? "manual" : g_hang_reason;
    GetLocalTime(&st);
    thr = (reason[0] == 'f') ? g_frame_stall_ms : g_hang_ms;
    if (manual)
        _snprintf(line3, sizeof(line3),
                  "hang: manual snapshot (SnapshotKey, no threshold)\r\n");
    else
        _snprintf(line3, sizeof(line3),
                  "hang: reason=%s, no progress for %llu ms (threshold %d ms), report %d of %d\r\n",
                  reason, (unsigned long long)dur, thr, n, g_hang_max);
    if (manual)
        log_raw_line("hang: manual snapshot -> RCP_RisenConsolePlus_crash.log");
    else
        log_raw_line("hang: %s (report %d/%d) -> RCP_RisenConsolePlus_crash.log",
                     reason, n, g_hang_max);
    h = diag_open();
    if (h == INVALID_HANDLE_VALUE) { InterlockedExchange(&g_snap_busy, 0); return; }
    bus_peer_line(peer, sizeof(peer));
    if (GetProcessIoCounters(GetCurrentProcess(), &ioc)) io = (ULONGLONG)ioc.ReadTransferCount;
    pp = g_bus_ok ? rcpBusPeer(RCP_ID_RCP, 3000) : NULL;
    if (pp) frames = pp->frame;
    if (g_game_hwnd && IsWindow(g_game_hwnd)) {
        ish = IsHungAppWindow(g_game_hwnd) ? 1 : 0;
        pump = (SendMessageTimeoutA(g_game_hwnd, WM_NULL, 0, 0,
                                    SMTO_ABORTIFHUNG | SMTO_NORMAL, 200, &res) != 0);
    }
    _snprintf(b, sizeof(b),
              "\r\n=== hang ===\r\n"
              "time: %04d-%02d-%02d %02d:%02d:%02d.%03d\r\n"
              "plugin: %s\r\n"
              "%s"
              "window: %p  IsHungAppWindow=%d  pump=%d\r\n",
              st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond, st.wMilliseconds,
              RCP_VERSION, line3, (void*)g_game_hwnd, ish, pump);
    crash_ws(h, b);
    /* v3.6.2（§3.1）：这份快照是在"读盘一直没停、但已经超过豁免上限"的情况下写的，
       看日志的人需要知道这一点，别把它当成普通的"完全没动静"。 */
    if (!manual && g_load_capped)
        crash_ws(h, "note: reported while disk reads were active (loading hold-off capped at 90 s)\r\n");
    _snprintf(b, sizeof(b),
              "sys: cpu=%llums io_read=%lluKB frames=%llu watch=%d frame_stall_ms=%d hb_ms=%d\r\n",
              (unsigned long long)(cpu / 10000ULL), (unsigned long long)(io / 1024ULL),
              frames, g_hang_watch, g_frame_stall_ms, g_heartbeat_ms);
    crash_ws(h, b);
    _snprintf(b, sizeof(b),
              "state: active=%ld dev=%ld console=%ld hotkeys=%d toggle=%d snap=%d cap_hook=%p ui_tid=%lu\r\n",
              (long)g_active, (long)g_dev_cached, (long)g_console_visible, g_bh_n,
              g_toggle_live, g_snap_live, (void*)g_cap_hook, (unsigned long)g_cap_tid);
    crash_ws(h, b);
    _snprintf(b, sizeof(b), "peer: %s\r\n", peer);
    crash_ws(h, b);
    tid = g_cap_tid;
    if (!tid && g_game_hwnd) tid = GetWindowThreadProcessId(g_game_hwnd, NULL);
    if (g_hang_stack) {
        _snprintf(b, sizeof(b), "--- stack of the game UI thread (tid=%lu) ---\r\n",
                  (unsigned long)tid);
        crash_ws(h, b);
        if (tid) snap_thread(h, tid);
        else crash_ws(h, "stk: (no UI thread known)\r\n");
        snap_other_threads(h, tid);
    } else crash_ws(h, "stk: (HangStack=0)\r\n");
    _snprintf(b, sizeof(b), "--- last %d log lines ---\r\n", 40);
    crash_ws(h, b);
    for (i = (g_ring_n > 40 ? g_ring_n - 40 : 0); i < g_ring_n; i++) {
        k = (g_ring_next - g_ring_n + i + LOG_RING_LINES) % LOG_RING_LINES;
        crash_ws(h, g_ring[k]);
        crash_ws(h, "\r\n");
    }
    crash_ws(h, "status: process was still alive when this was written (safe to kill it now)\r\n");
    FlushFileBuffers(h);
    CloseHandle(h);

    /* v3.5: optional minidump. Written after every thread has been resumed and the
     * text is on disk, so a dump problem can never cost us the text snapshot. */
    if (g_crash_dump) {
        if (!g_fn_mdwrite) {
            log_raw_line("hang: CrashDump=1 but dbghelp was not loaded at startup (restart needed)");
        } else {
            HANDLE dh;
            _snprintf(dmp, sizeof(dmp), "%s\\RisenConsolePlus_hang.dmp", g_dir);
            dh = CreateFileA(dmp, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS,
                             FILE_ATTRIBUTE_NORMAL, NULL);
            if (dh != INVALID_HANDLE_VALUE) {
                if (g_fn_mdwrite(GetCurrentProcess(), GetCurrentProcessId(), dh, 0,
                                 NULL, NULL, NULL))
                    log_raw_line("hang: minidump -> RisenConsolePlus_hang.dmp");
                else
                    log_raw_line("hang: MiniDumpWriteDump failed err=%lu", GetLastError());
                CloseHandle(dh);
            } else {
                log_raw_line("hang: minidump create failed err=%lu", GetLastError());
            }
        }
    }
    InterlockedExchange(&g_snap_busy, 0);
}

/* 进程累计 CPU 时间（内核+用户，100ns）。用来区分"卡死"和"正在读盘/解压"。 */
static ULONGLONG cpu_100ns_now(void)
{
    FILETIME ct, et, kt, ut;
    ULARGE_INTEGER k, u;

    if (!GetProcessTimes(GetCurrentProcess(), &ct, &et, &kt, &ut)) return 0;
    k.LowPart = kt.dwLowDateTime; k.HighPart = kt.dwHighDateTime;
    u.LowPart = ut.dwLowDateTime; u.HighPart = ut.dwHighDateTime;
    return k.QuadPart + u.QuadPart;
}

static DWORD WINAPI hangwatch(LPVOID param)
{
    ULONGLONG last_prog, hang_start = 0, next_report = 0, t_start, last_cpu;
    LONG last_beat;
    int reports = 0, hung = 0, stall_reported = 0;
    /* v3.5: frame stall / heartbeat */
    ULONGLONG last_frame = 0, frame_prog = 0, next_frame_report = 0, frame_stall = 0;
    ULONGLONG last_hb = 0, last_hb_cpu = 0, last_hb_io = 0, last_io = 0;
    int frame_have = 0, frame_reports = 0;

    (void)param;
    Sleep(5000);                    /* 让游戏先起来，别把启动慢当卡死 */
    t_start = GetTickCount64();
    last_prog = t_start;
    last_beat = g_ui_beat;
    last_cpu = cpu_100ns_now();
    frame_prog = t_start;
    last_hb = t_start;
    last_hb_cpu = last_cpu;
    {   IO_COUNTERS ioc; if (GetProcessIoCounters(GetCurrentProcess(), &ioc))
            { last_hb_io = (ULONGLONG)ioc.ReadTransferCount; last_io = last_hb_io; } }
    for (;;) {
        ULONGLONG now;
        DWORD_PTR res = 0;
        int loading_now = 0;      /* v3.6.1: 本轮是否在读盘加载（两种卡死判据都让路；v3.6.2 起最多 90 秒） */

        Sleep(500);
        if (g_exiting) return 0;
        if (!g_hang_watch) continue;
        now = GetTickCount64();

        /* ---- v3.5: heartbeat (never gated: it must survive a freeze) ---- */
        if (g_heartbeat_ms > 0 && now - last_hb >= (ULONGLONG)g_heartbeat_ms) {
            ULONGLONG cpu = cpu_100ns_now(), io = 0, fin = 0;
            IO_COUNTERS ioc;
            DWORD_PTR hbres = 0;
            RcpSlotV1* hp = g_bus_ok ? rcpBusPeer(RCP_ID_RCP, 3000) : NULL;
            int pump = 0, ish = 0;
            if (GetProcessIoCounters(GetCurrentProcess(), &ioc))
                io = (ULONGLONG)ioc.ReadTransferCount;
            if (g_game_hwnd && IsWindow(g_game_hwnd)) {
                ish = IsHungAppWindow(g_game_hwnd) ? 1 : 0;
                pump = (SendMessageTimeoutA(g_game_hwnd, WM_NULL, 0, 0,
                                            SMTO_ABORTIFHUNG | SMTO_NORMAL, 200, &hbres) != 0);
            }
            if (hp) fin = hp->frame;
            log_raw_line_once("beat: frames=%llu msg=%ld cpu=%llums io=%lluKB hung=%d pump=%d",
                               fin, (long)g_ui_beat,
                               (unsigned long long)((cpu - last_hb_cpu) / 10000ULL),
                               (unsigned long long)((io - last_hb_io) / 1024ULL), ish, pump);
            last_hb = now;
            last_hb_cpu = cpu;
            last_hb_io = io;
        }

        /* ---- v3.5.1 / v3.6.1: CPU + 读盘闸门（放在帧判据之前） ----
         * v3.5.1：原来的闸门只看 CPU —— 2026-11-17/18 两次实测卡死时 CPU 一直满一个核、
         * 读盘增量为 0，于是它把真卡死当成"在干活"，自动快照一份都没出。
         * 改成 CPU 和读盘增量同时有动作才算在干活。
         *
         * v3.6.1（用户 2026-11-21 实测反馈）：在主菜单没读存档时也会被写一份卡死快照。原因是
         * "卡在等盘"的那十几秒 CPU 反而很低（阻塞在 ReadFile 上），CPU 那道闸门过不去。
         * 现在：**只要读盘还在跑（≥1 MB / 500 ms）就认为在加载，两种卡死判据都让路**。
         * 真卡死的特征是"不读盘也不出帧"（11-17 那次 io 增量就是 0），所以这条不会漏掉真卡死。
         *
         * v3.6.2（§3.1，用户点名）：上面这条豁免最多只给 90 秒 —— 真卡死时引擎若还在零星读盘，
         * 无限豁免就等于永远不写快照。超过 90 秒就回到原判据，快照里加一行 note 说明当时在读盘。 */
        {
            ULONGLONG cpu = cpu_100ns_now();
            IO_COUNTERS ioc;
            ULONGLONG io_now = 0, io_delta = 0;

            if (GetProcessIoCounters(GetCurrentProcess(), &ioc)) io_now = ioc.ReadTransferCount;
            io_delta = io_now - last_io;
            loading_now = (io_delta >= 1048576ULL);          /* 1 MB / 500 ms = 在读盘加载 */

            /* v3.6.2（§3.1）：连续读盘超过 90 秒就不再当"加载"。读盘只能推迟报告，不能永久豁免 ——
               否则真卡死时引擎若还在零星读盘，last_prog 会被一直往前推，快照永远不写。 */
            if (loading_now) {
                if (!g_load_streak) g_load_streak = now;
                if (!g_load_capped && now - g_load_streak >= LOAD_HOLD_MAX_MS) {
                    g_load_capped = 1;
                    logf_("hang: disk reads kept going for %llu s -> no longer treated as loading (judging normally now)",
                          (unsigned long long)((now - g_load_streak) / 1000ULL));
                }
                if (g_load_capped) loading_now = 0;   /* 回原判据；快照里会加一行 note */
            } else if (g_load_streak) {
                if (g_load_capped)
                    logf_("hang: disk reads went quiet after %llu s of loading (hold-off released)",
                          (unsigned long long)((now - g_load_streak) / 1000ULL));
                g_load_streak = 0;
                g_load_capped = 0;
            }

            if ((cpu - last_cpu >= 250000ULL && io_delta >= 262144ULL) || loading_now) {
                if (loading_now && !hung && now - last_prog >= (ULONGLONG)g_hang_ms / 2) {
                    static ULONGLONG last_loading_log = 0;
                    if (now - last_loading_log > 30000) {    /* 加载中最多 30 秒记一行 */
                        last_loading_log = now;
                        logf_("hang: held off, disk reads active (%llu KB in ~500 ms) -> treating as loading",
                              (unsigned long long)(io_delta / 1024));
                    }
                }
                if (hung) {
                    if (stall_reported)
                        logf_("hang: recovered after %llu ms",
                              (unsigned long long)(now - hang_start));
                    else
                        logf_("hang: stalled %llu ms, no snapshot (report interval or cap) -> recovered",
                              (unsigned long long)(now - hang_start));
                    hung = 0;
                }
                last_cpu = cpu;
                last_io = io_now;
                last_prog = now;
                last_beat = g_ui_beat;
                continue;
            }
            last_cpu = cpu;
            last_io = io_now;
        }

        /* ---- v3.5: frame stall ----
         * 2026-11-17: the game froze for over a minute while the window kept answering
         * (the engine was pumping messages inside a wait loop) and the music played on.
         * "window not responding" could never fire, and the CPU gate treats a
         * spinning wait loop as "still working". So: watch the rendered-frame counter
         * that AVS publishes on the bus, and report when it stops. Deliberately independent
         * of IsHungAppWindow; 读盘加载中（loading_now）不算帧停。 */
        if (g_frame_stall_ms > 0 && g_game_hwnd && IsWindow(g_game_hwnd)) {
            RcpSlotV1* fp = g_bus_ok ? rcpBusPeer(RCP_ID_RCP, 3000) : NULL;
            if (fp && fp->frame) {
                if (!frame_have) { frame_have = 1; frame_prog = now; frame_reports = 0; }
                else if (fp->frame != last_frame) {
                    static ULONGLONG last_new_frame_at = 0;   /* v3.8.9: 顺带估一帧多久 */
                    ULONGLONG d = now - last_new_frame_at;

                    frame_prog = now;
                    last_new_frame_at = now;
                    if (d >= 5 && d <= 200) {   /* 5..200 ms 才算样本（200 fps..5 fps） */
                        g_frame_ms = (g_frame_ms > 0) ? (LONG)((g_frame_ms * 3 + (LONG)d) / 4)
                                                      : (LONG)d;
                    }
                }
                last_frame = fp->frame;
            } else {
                frame_have = 0;     /* no frame source -> criterion disabled */
                frame_stall = 0;
                frame_reports = 0;
            }
            if (loading_now) {      /* v3.6.1: 读盘加载中，帧停了是正常的 */
                frame_prog = now;
                frame_stall = 0;
                frame_reports = 0;
            } else if (frame_have && now - frame_prog >= (ULONGLONG)g_frame_stall_ms &&
                       now - t_start >= (ULONGLONG)g_hang_grace) {
                if (frame_stall == 0) {
                    frame_stall = now - frame_prog;
                    logf_("hang: frame stall started (frame=%llu, %llu ms without a new frame)",
                          last_frame, (unsigned long long)frame_stall);
                }
                if (frame_reports < g_hang_max && now >= next_frame_report) {
                    next_frame_report = now + 30000;
                    frame_reports++;
                    g_hang_reason = "frame";
                    hang_snapshot(frame_reports, now - frame_prog);
                }
            } else if (frame_stall && frame_have) {
                logf_("hang: frames resumed after %llu ms", (unsigned long long)frame_stall);
                frame_stall = 0;
                frame_reports = 0;   /* per-episode budget: a later freeze can report again */
            }
        }

        if (!g_game_hwnd || !IsWindow(g_game_hwnd)) {
            last_prog = now;
            last_beat = g_ui_beat;
            hung = 0;
            continue;
        }
        if (now - t_start < (ULONGLONG)g_hang_grace) {   /* 启动宽限期：读盘慢不报 */
            last_prog = now;
            last_beat = g_ui_beat;
            hung = 0;
            continue;
        }
        if (g_cap_hook) {           /* 心跳只在 UI 线程递增；钩子在才可信 */
            LONG b = g_ui_beat;
            if (b != last_beat) { last_beat = b; last_prog = now; }
        }
        /* v3.5.1：帧停滞判据已经在报的时候让位，避免同一局写两份快照 */
        if (frame_have && frame_stall && frame_reports < g_hang_max) continue;
        if (now - last_prog < (ULONGLONG)g_hang_ms) continue;
        if (!IsHungAppWindow(g_game_hwnd) ||
            SendMessageTimeoutA(g_game_hwnd, WM_NULL, 0, 0, SMTO_ABORTIFHUNG | SMTO_NORMAL,
                                200, &res) != 0) {
            if (hung) {             /* 自己恢复了 */
                if (stall_reported)
                    logf_("hang: recovered after %llu ms",
                          (unsigned long long)(now - hang_start));
                else
                    logf_("hang: stalled %llu ms, no snapshot (report interval or cap) -> recovered",
                          (unsigned long long)(now - hang_start));
                hung = 0;
            }
            last_prog = now;
            last_beat = g_ui_beat;
            continue;
        }
        /* v3.6.3（用户 2026-11-22 实测）：窗口 18 秒不回消息、但帧号一直在涨（约 22fps）——
           那不是卡死，是引擎在同步读盘（栈在 FFCore/FileSystem2）时没抽消息。有帧源时，
           必须"帧也停了"才写 UI 快照；没有帧源（AVS 不在）就保持原判据。 */
        if (frame_have && g_frame_stall_ms > 0 &&
            now - frame_prog < (ULONGLONG)g_frame_stall_ms) {
            static ULONGLONG last_frames_hold = 0;
            if (now - last_frames_hold > 30000) {    /* 最多 30 秒记一行 */
                last_frames_hold = now;
                logf_("hang: window not answering but frames still coming (%llu ms since last frame) -> not a freeze",
                      (unsigned long long)(now - frame_prog));
            }
            last_prog = now;
            last_beat = g_ui_beat;
            hung = 0;
            continue;
        }
        if (!hung) { hung = 1; hang_start = last_prog; stall_reported = 0; }
        if (reports >= g_hang_max || now < next_report) continue;
        next_report = now + 30000;
        reports++;
        g_hang_reason = "ui";
        hang_snapshot(reports, now - hang_start);
        stall_reported = 1;
    }
    return 0;
}

/* ---------------- worker / 工作线程 ---------------- */

/* v3.4 热修：窗口已经没了 = 游戏正在拆引擎，此时再去 resolve_core()/dev_mode_get()/safe_getinst()
 * 就是拿悬空指针赌命。S8b 实测：`BlockOnlyInDevMode=1` 时 worker 每秒还会读一次 dev 状态，
 * 退出期 3 局里崩 2 局（`Game.dll+0x970C6E`，固定偏移 = 反复调同一个函数）；把那一次轮询关掉后 4/4 不复发。
 * 注意要区分「还没拿到窗口」（启动早期，照旧给 EnableOnStart 用）和「窗口已销毁」。 */
static int engine_alive(void)
{
    if (!g_win_seen) return 1;
    return (g_game_hwnd && IsWindow(g_game_hwnd)) ? 1 : 0;
}

static DWORD WINAPI worker(LPVOID param)
{
    MSG msg;
    char exe[MAX_PATH];
    ULONGLONG start, last_cfg, last_dev;
    int auto_done = 0;
    int dev_log = 0;

    (void)param;
    Sleep(1000);

    /* v3.8.5: 系统计时器精度提到 1 ms。不这么做 Sleep(2) 实际约 15.6 ms（默认粒度），
       粘贴/补发/清行全都慢约 8 倍，静音窗口也会算短（v3.8.4 实测 143 字粘贴 2,248 ms）。
       DllMain 的 DETACH 里用 timeEndPeriod(1) 还原。 */
    if (timeBeginPeriod(1) == TIMERR_NOERROR) g_timer_res = 1;

    GetModuleFileNameA(g_hinst, exe, MAX_PATH);
    {
        char* slash = strrchr(exe, '\\');
        if (slash) { *slash = 0; lstrcpynA(g_dir, exe, MAX_PATH); }
    }
    _snprintf(g_ini, sizeof(g_ini), "%s\\RCP_RisenConsolePlus.ini", g_dir);
    _snprintf(g_log_path, sizeof(g_log_path), "%s\\RCP_RisenConsolePlus.log", g_dir);

    ensure_ini();
    load_config();

    InitializeCriticalSection(&g_cs);
    g_cs_ready = 1;
    apply_log_state();
    diag_trim_if_needed();   /* v3.4: 上次攒太大就裁一次（>2.4MB 才动） */

    crash_preload();     /* v3.3: 预先取好 version.dll / dbghelp.dll 的地址，崩溃回调里不再加载 */
    crash_install();     /* v3.3: 装崩溃回调，并链回游戏原本的 */

    {
        char sp[MAX_PATH];
        scrub_path(g_ini, sp, sizeof(sp));
        logf_("RisenConsolePlus %s start; ini=%s", RCP_VERSION, sp);
    }
    log_layout();                 /* v3.8: 一开头就说清是 stable 还是 publicbeta */
    note_prev_session();          /* v3.4: 上一局是不是被强杀/没走完 detach */
    logf_("config: ToggleKey=%s PasteKey=%s Mode=%s EnableOnStart=%d Paste=%d Beep=%d Log=%d max=%d delay=%d",
          g_toggle_key, g_paste_key, g_paste_unicode ? "unicode" : "keys",
          g_enable_on_start, g_paste_enabled, g_beep, g_log_enabled, g_paste_max, g_paste_delay);
    logf_("log: DebugLog=%d -> trimming %s", g_debug_log,
          g_debug_log ? "OFF (full detail kept; hard cap 256 MB)"
                      : "on (1.2 MB / 6000 lines, keeps the newest 3000)");
    logf_("capture: mode=%s FixCommandCase=%d CaseFixDelayMs=%d FixTier=%d",
          g_capture_msg ? "message" : "poll", g_case_fix, g_case_delay, g_fix_tier);
    logf_("mute: margin=%d ms, key delay=%d ms, overshoot=%d, console flap=%d ms, timer=1 ms=%s",
          g_mute_margin_ms, g_key_delay_ms, ERASE_OVERSHOOT, g_console_flap_ms,
          g_timer_res ? "ON" : "FAILED");
    logf_("v3.5: FrameStallMs=%d HeartbeatMs=%d SnapshotKey=%s",
          g_frame_stall_ms, g_heartbeat_ms, g_snapshot_key);
    logf_("%s: tcl teleport variant=%s (a=extended only, b=plain only, both), "
          "hold=%d ms (%s), frame=%ld ms, erase overshoot=%d",
          RCP_VERSION,
          g_tele_variant == 0 ? "a" : (g_tele_variant == 1 ? "b" : "both"),
          tele_hold_ms(),
          g_frame_ms > 0 ? "3 frames" : "no frame source -> TeleportHoldMs",
          (long)g_frame_ms, TCL_ERASE_OVERSHOOT);
    if (!g_capture_msg)
        logf_("capture: WARNING poll = v2.6 legacy sampling: '_' may be recorded as '-' and '1' as '!'; "
              "set CaptureMode=message for real characters");

    bus_start();         /* v3.4: 加入插件总线（和 AVS 互认；打不开就静默降级） */
    {
        HANDLE tw = CreateThread(NULL, 0, hangwatch, NULL, 0, NULL);   /* v3.4: 卡死看门狗 */
        if (tw) CloseHandle(tw);
        else logf_("hang: watchdog thread failed to start (err=%lu)", GetLastError());
    }

    parse_hotkey_specs();
    if (!g_hk_vk && lstrcmpiA(g_toggle_key, "None")) logf_("toggle key invalid: %s", g_toggle_key);
    if (!g_pk_vk && g_paste_enabled) logf_("paste key invalid: %s", g_paste_key);
    /* v3.3: 开关键不再在启动时无条件注册 —— 它跟"游戏窗口是否在前台"走，
     * 由 apply_activation_hotkeys() 统一注册/注销（见那里的注释）。 */
    if (g_hk_vk) logf_("toggle hotkey: follows the game window (registered while active)");
    else logf_("toggle hotkey disabled by ini");

    start_blocker();

    start = GetTickCount64();
    last_cfg = start;
    last_dev = start;

    for (;;) {
        while (PeekMessageA(&msg, NULL, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_HOTKEY && msg.wParam == 1) {
                g_fb_pending = 0;
                /* v3.3: 第二道保险 —— 窗口不在前台就忽略（正常路径下热键这时已经注销了） */
                if (!g_active_wanted()) {
                    logf_("toggle: ignored (window not active)");
                } else {
                    logf_("WM_HOTKEY id=1");
                    toggle_dev_mode();
                }
            } else if (msg.message == WM_HOTKEY && msg.wParam == RCP_HOTKEY_SNAPSHOT) {
                /* v3.5: delivered to this thread, never to the game thread */
                manual_snapshot();
            } else if (msg.message == WM_RCP_BLOCK) {
                handle_block_msg((int)msg.wParam, (int)msg.lParam);
            } else if (msg.message == WM_HOTKEY && msg.wParam >= BH_ID_BASE) {
                if (g_diag_hook)
                    logf_("diag: hotkey id=%u fired (the OS took the key, game never saw it)",
                          (unsigned)msg.wParam - BH_ID_BASE);
            }
        }

        if (GetTickCount64() - last_cfg > 1000) {
            last_cfg = GetTickCount64();
            if (map_mtime_changed()) {          /* v3.7t2: RCP_MAP.txt 热重载 */
                map_load();
                /* v3.7t3: 用 "reload:" 前缀，不受 DebugLog=0 过滤 —— 否则玩家改了表也看不到生效证据 */
                logf_("reload: RCP_MAP.txt changed on disk -> applied %d keyword(s)", g_map_n);
                g_map_ft_valid = 0;
                (void)map_mtime_changed();
            }
            if (ini_mtime_changed()) {
                UINT om = g_hk_mods, ov = g_hk_vk;
                load_config();
                apply_log_state();
                bus_sync_caps();            /* v3.4: CrashLog/HangWatch 变了，能力位跟着变 */
                parse_hotkey_specs();
                load_game_debugkeys();      /* v1.6: re-read the game's <DebugKeys> too */
                load_command_table();       /* v2.3: re-read RCP_ConsoleCommands.txt */
                map_load();                 /* v3.7: re-read RCP_MAP.txt */
                parse_allow_list();         /* v2.8: AllowList 跟着 ini 重读 */
                reload_block_table();
                unregister_block_hotkeys();
                g_hotkeys_on = 0;
                g_hotkeys_dev = -1;
                if (g_toggle_live) { UnregisterHotKey(NULL, 1); g_toggle_live = 0; }
                if (g_snap_live) { UnregisterHotKey(NULL, RCP_HOTKEY_SNAPSHOT); g_snap_live = 0; }
                g_hotkey_ok = 0;
                apply_activation_hotkeys();
                g_pending_paste = 0;
                g_prev_key_down = 0;
                if (!g_hk_vk && lstrcmpiA(g_toggle_key, "None")) logf_("toggle key invalid: %s", g_toggle_key);
                if (!g_pk_vk && g_paste_enabled) logf_("paste key invalid: %s", g_paste_key);
                (void)om; (void)ov;
                logf_("config reloaded: ToggleKey=%s PasteKey=%s Mode=%s Paste=%d Beep=%d Log=%d max=%d delay=%d",
                      g_toggle_key, g_paste_key, g_paste_unicode ? "unicode" : "keys",
                      g_paste_enabled, g_beep, g_log_enabled, g_paste_max, g_paste_delay);
                /* v3.7.1: 改了 DebugLog 就写一行，免得不知道裁剪现在开没开 */
                logf_("log: DebugLog=%d -> trimming %s", g_debug_log,
                      g_debug_log ? "OFF (full detail kept; hard cap 256 MB)"
                                  : "on (1.2 MB / 6000 lines, keeps the newest 3000)");
                /* v2.7: 抓行模式可能刚被改过 —— 重新装/摘钩子并清干净状态 */
                g_cap_seen_valid = 0;
                g_cap_was_visible = 0;
                cap_line_reset();     /* v3.6 S2: 行内容 + 计数器一起清 */
                if (!g_capture_msg) cap_teardown();
                logf_("capture: mode=%s FixCommandCase=%d CaseFixDelayMs=%d FixTier=%d",
                      g_capture_msg ? "message" : "poll", g_case_fix, g_case_delay, g_fix_tier);
                if (!g_capture_msg)
                    logf_("capture: WARNING poll = v2.6 legacy sampling: '_' may be recorded as '-' and '1' as '!'; "
                          "set CaptureMode=message for real characters");
            }
        }

        if (g_enable_on_start && !auto_done && engine_alive()) {
            if (GetTickCount64() - start > 4000) {
                if (resolve_core()) {
                    int st = dev_mode_get();
                    if (st == 0) {
                        dev_mode_set(1);
                        logf_("EnableOnStart: advanced test mode set");
                        g_dev_cached = 1;
                    }
                    if (st == 1 || dev_mode_get() == 1) auto_done = 1;
                }
            }
        }
        if (GetTickCount64() - start > 60000 && !auto_done) auto_done = 1;

        {   /* v3.4 热修：窗口没了就记一行，然后不再碰引擎 */
            static int gone_logged = 0;
            int alive = engine_alive();
            if (!gone_logged && g_win_seen && !alive) {
                gone_logged = 1;
                /* v3.5.2: 先置"退出中"，再打日志 —— 退出崩溃就发生在这行之后几十毫秒 */
                InterlockedExchange(&g_shutdown, 1);
                logf_("engine: game window gone -> stop calling engine (shutdown in progress)");
            } else if (gone_logged && alive) {
                /* v3.8.1: 窗口回来了（重建窗口 / 切分辨率）就把标记清掉，
                   否则一次窗口重建会把整局的崩溃报告都静音。 */
                gone_logged = 0;
                InterlockedExchange(&g_shutdown, 0);
                logf_("engine: game window back -> shutdown flag cleared");
            }
        }

        if (g_bt.dev_only && engine_alive()) {          /* keep the cached advanced-test-mode state fresh */
            ULONGLONG now2 = GetTickCount64();
            if (now2 - last_dev > 1000 && now2 - start > 4000) {
                last_dev = now2;
                if (resolve_core()) {
                    int d = dev_mode_get();
                    if (d >= 0) {
                        g_dev_cached = d;
                    } else if (!dev_log) {
                        dev_log = 1;
                        logf_("block: dev mode state unreadable; blocking stays off until it reads");
                    }
                }
            }
        }

        {   /* v3.3: 启动 15 秒后打一份自查；之后每 5 秒把崩溃回调重新装回（防被游戏/别的 mod 顶掉） */
            static int sc_done = 0;
            static ULONGLONG last_crash = 0;
            ULONGLONG nn = GetTickCount64();
            if (!sc_done && nn - start > 15000) { sc_done = 1; selfcheck("startup"); }
            if (nn - last_crash > 5000) { last_crash = nn; crash_install(); }
        }

        {
            static ULONGLONG last_diag = 0;
            ULONGLONG ndg = GetTickCount64();
            if (ndg - last_diag > 60000) { last_diag = ndg; diag_trim_if_needed(); }
        }
        diag_tick();
        if (!g_paste_enabled && g_case_fix && g_cmd_ok && engine_alive()) {
            /* 粘贴被关掉时 poll_paste 不跑，可见性缓存会一直是旧值 → 这里每 100ms 自备一份 */
            static ULONGLONG last_vis = 0;
            ULONGLONG nv = GetTickCount64();
            if (nv - last_vis > 100) {
                void* va;
                void* vc;
                last_vis = nv;
                g_console_visible = 0;
                if (resolve_console() && (va = safe_getinst()) != NULL &&
                    (vc = safe_getcon(va)) != NULL && safe_isvis(vc) == 1)
                    g_console_visible = 1;
            }
        }
        ime_tick();   /* v3.6 S2b2: 输入法观察（每 10 秒最多一行日志） */
        {   /* v3.6 S2b2: 消息风暴闸门（1 秒窗口）。数的是钩子回调次数（g_ui_beat），
               所以不管风暴是什么消息类型都能抓到，不只看 WM_CHAR。 */
            static ULONGLONG last_t = 0;
            static LONG last_n = 0;
            ULONGLONG now_s = GetTickCount64();
            if (now_s - last_t >= 1000) {
                LONG n = g_ui_beat;
                LONG delta = n - last_n;
                last_n = n;
                last_t = now_s;
                /* v3.8.6: 余量调到 5 之后，静音窗口会在注入结束前几毫秒过期，尾巴照样计数
                   （v3.8.5 + margin=10 实测：512 字清行仍触发 `storm: 9500 message(s)`）。
                   所以自己注入结束后再留 1 秒宽限，风暴闸门才算。 */
                if (delta > STORM_PER_SEC && g_cap_hook && GetTickCount64() >= g_cap_mute_until + 1000) {
                    logf_("storm: %ld message(s) in ~1 s -> removing the capture hook "
                          "(reinstall in 60 s)", (long)delta);
                    cap_teardown();
                    g_cap_holdoff = now_s + 60000;
                }
            }
        }
        if (g_case_fix && g_cmd_ok) {
            static ULONGLONG last_cap = 0;
            ULONGLONG nc = GetTickCount64();
            if (g_capture_msg) {
                cap_ensure_hook(nc);
                if (g_cap_hook) cap_drain();
                else if (nc - last_cap > 20) { last_cap = nc; capture_tick(); }  /* 钩子没装上：退回轮询 */
            } else {
                cap_teardown();
                if (nc - last_cap > 20) { last_cap = nc; capture_tick(); }
            }
            resend_tick();
            erase_tick();      /* v3.6 S3: 到点清空被拒的那一行 */
        }
        {
            static ULONGLONG last_focus = 0;
            ULONGLONG nf = GetTickCount64();
            if (nf - last_focus > 150) {
                last_focus = nf;
                poll_activation();
                apply_activation_hotkeys();
            }
        }
        {
            static ULONGLONG last_lang = 0;      /* v3.6 S2c: 每 2 秒确认游戏窗口是英文布局 */
            ULONGLONG nl = GetTickCount64();
            if (nl - last_lang > 2000) { last_lang = nl; lang_tick(); }
        }

        if (g_paste_enabled) poll_paste();
        poll_fallback_hotkey();
        bus_tick(GetTickCount64());   /* v3.4: 心跳 + 对端上下线日志 */
        Sleep(10);
    }
    return 0;
}

BOOL WINAPI DllMain(HINSTANCE hinst, DWORD reason, LPVOID reserved)
{
    HANDLE t;
    (void)reserved;
    if (reason == DLL_PROCESS_ATTACH) {
        g_hinst = hinst;
        DisableThreadLibraryCalls(hinst);
        t = CreateThread(NULL, 0, worker, NULL, 0, NULL);
        if (t) CloseHandle(t);
    } else if (reason == DLL_PROCESS_DETACH) {
        /* 钩子必须在 DLL 卸载前摘掉，否则系统会回调已经失效的代码（这里不打日志，避免 loader lock） */
        g_exiting = 1;                  /* v3.4: 之后若崩在游戏侧 = 已知的退出析构崩溃 */
        if (g_timer_res) { timeEndPeriod(1); g_timer_res = 0; }   /* v3.8.5: 还原系统计时器 */
        if (g_cap_hook) { UnhookWindowsHookEx(g_cap_hook); g_cap_hook = NULL; }
        if (g_rcpBus) g_rcpBus->slot[RCP_ID_RCP - 1].used = 0;   /* v3.4: 让对端立刻看到我们走了 */
        /* v3.3: 正常退出留一行标记 —— 日志末尾没有它就说明不是正常退出（崩溃/被杀）。
         * 只用 WriteFile，不做格式化、不进临界区，避免 loader lock。崩溃时 g_crashed=1，不写。 */
        if (!g_crashed && g_log != INVALID_HANDLE_VALUE) {
            DWORD w = 0;
            const char* s = "-- exit: normal --\r\n";
            WriteFile(g_log, s, (DWORD)strlen(s), &w, NULL);
            FlushFileBuffers(g_log);
        }
    }
    return TRUE;
}

/* ---------------- offline unit test / 离线单元测试 ---------------- */
#ifdef CONSOLEQOL_TEST
struct test_case { const char* spec; UINT mods; UINT vk; int ok; };

static int run_tests(void)
{
    const struct test_case cases[] = {
        { "F6",              0,                          VK_F6,      1 },
        { "F12",             0,                          VK_F12,     1 },
        { "F13",             0,                          0,          0 },
        { "F24",             0,                          0,          0 },
        { "Ctrl+F6",         MOD_CONTROL,                VK_F6,      1 },
        { " Ctrl + F6 ",     MOD_CONTROL,                VK_F6,      1 },
        { "Ctrl+Shift+V",    MOD_CONTROL | MOD_SHIFT,    'V',        1 },
        { "CTRL_L+F6",       MOD_CONTROL,                VK_F6,      1 },
        { "NUM_9",           0,                          VK_NUMPAD9, 1 },
        { "PLUS",            0,                          VK_OEM_PLUS,1 },
        { "CURSOR_UP",       0,                          VK_UP,      1 },
        { "Shift+Insert",    MOD_SHIFT,                  VK_INSERT,  1 },
        { "Alt+PageUp",      MOD_ALT,                    VK_PRIOR,   1 },
        { "None",            0,                          0,          0 },
        { "F0",              0,                          0,          0 },
        { "Ctrl+",           0,                          0,          0 },
        { "Bogus+F6",        0,                          0,          0 },
    };
    int i, fails = 0;
    for (i = 0; i < (int)(sizeof(cases) / sizeof(cases[0])); i++) {
        UINT m = 0xDEAD, v = 0xBEEF;
        int ok = parse_key_spec(cases[i].spec, &m, &v);
        int pass = (ok == cases[i].ok);
        if (ok && cases[i].ok) pass = pass && (m == cases[i].mods && v == cases[i].vk);
        if (!pass) {
            fails++;
            printf("FAIL  %-16s ok=%d mods=0x%X vk=0x%X\n", cases[i].spec, ok, m, v);
        } else {
            printf("PASS  %-16s ok=%d mods=0x%X vk=0x%X\n", cases[i].spec, ok, m, v);
        }
    }
    printf("tests: %d, fails: %d\n", (int)(sizeof(cases) / sizeof(cases[0])), fails);
    return fails;
}

/* v1.5: debug-key blocker / 调试键拦截 */
static int run_block_tests(void)
{
    int fails = 0, checked = 0;
    BlkKey k, paste;
    ModState s;
    BlkTable t;
    int bad, dropped, total;

    /* ---- side-aware parsing / 左右修饰键解析 ---- */
    checked++; if (!parse_combo_spec("CTRL_L+S", &k) || k.ctrl != 2 || k.vk != 'S')
        { fails++; printf("FAIL  parse CTRL_L+S ctrl=%d vk=%u\n", k.ctrl, k.vk); }
    checked++; if (!parse_combo_spec("ALT_R+F12", &k) || k.alt != 3 || k.vk != VK_F12)
        { fails++; printf("FAIL  parse ALT_R+F12 alt=%d vk=%u\n", k.alt, k.vk); }
    checked++; if (!parse_combo_spec("F1", &k) || k.ctrl || k.alt || k.shift || k.win || k.vk != VK_F1)
        { fails++; printf("FAIL  parse F1\n"); }
    checked++; if (!parse_combo_spec("CTRL_L+UE", &k) || k.vk != VK_OEM_4)
        { fails++; printf("FAIL  parse CTRL_L+UE vk=%u (expect %u)\n", k.vk, (unsigned)VK_OEM_4); }
    checked++; if (!parse_combo_spec("Ctrl+Shift+V", &k) || k.ctrl != 1 || k.shift != 1 || k.vk != 'V')
        { fails++; printf("FAIL  parse Ctrl+Shift+V\n"); }
    checked++; if (parse_combo_spec("CTRL_L+BOGUS", &k))
        { fails++; printf("FAIL  parse CTRL_L+BOGUS should fail\n"); }

    /* ---- matching / 匹配语义 ---- */
    parse_combo_spec("CTRL_L+S", &k);
    ZeroMemory(&s, sizeof(s)); s.ctrl_l = 1;
    checked++; if (!combo_match(&k, &s, 'S')) { fails++; printf("FAIL  match left ctrl + S\n"); }
    checked++; if (combo_match(&k, &s, 'T')) { fails++; printf("FAIL  match wrong vk\n"); }
    ZeroMemory(&s, sizeof(s)); s.ctrl_r = 1;
    checked++; if (combo_match(&k, &s, 'S')) { fails++; printf("FAIL  right ctrl must not match CTRL_L\n"); }
    ZeroMemory(&s, sizeof(s)); s.ctrl_l = 1; s.shift_l = 1;
    checked++; if (combo_match(&k, &s, 'S')) { fails++; printf("FAIL  extra modifier must not match\n"); }
    parse_combo_spec("F1", &k);
    ZeroMemory(&s, sizeof(s));
    checked++; if (!combo_match(&k, &s, VK_F1)) { fails++; printf("FAIL  match bare F1\n"); }
    s.shift_l = 1;
    checked++; if (combo_match(&k, &s, VK_F1)) { fails++; printf("FAIL  bare F1 with shift\n"); }

    /* ---- builtin table / 内置表 ---- */
    checked++; if ((int)(sizeof(g_builtin) / sizeof(g_builtin[0])) != 46)
        { fails++; printf("FAIL  builtin count=%d (expect 46)\n", (int)(sizeof(g_builtin) / sizeof(g_builtin[0]))); }
    parse_combo_spec("CTRL_L+V", &paste);

    /* ---- list building / 名单构建 ---- */
    lstrcpynA(g_block_list, "default", sizeof(g_block_list));
    build_block_table(&t, &bad, &dropped, &total);
    checked++; if (total != 46 || bad || dropped)
        { fails++; printf("FAIL  default -> %d combos bad=%d dropped=%d\n", total, bad, dropped); }
    checked++; if (!blk_contains(&t, &paste)) { fails++; printf("FAIL  default must contain CTRL_L+V\n"); }
    /* 运行期真正走的是这条：ini 写 Ctrl+V（任意边），表里是 CTRL_L+V（左） */
    checked++; if (!blk_contains(&t, &t.paste))
        { fails++; printf("FAIL  ini Ctrl+V must be covered by table CTRL_L+V\n"); }
    checked++; if (!combo_overlap(&t.paste, &paste))
        { fails++; printf("FAIL  combo_overlap(Ctrl+V, CTRL_L+V)\n"); }

    lstrcpynA(g_block_list, "default,-CTRL_L+V", sizeof(g_block_list));
    build_block_table(&t, &bad, &dropped, &total);
    checked++; if (total != 45) { fails++; printf("FAIL  default-ctl+v -> %d\n", total); }
    checked++; if (blk_contains(&t, &paste)) { fails++; printf("FAIL  CTRL_L+V must be removed\n"); }

    lstrcpynA(g_block_list, "F9,CTRL_L+S", sizeof(g_block_list));
    build_block_table(&t, &bad, &dropped, &total);
    checked++; if (total != 2) { fails++; printf("FAIL  custom list -> %d\n", total); }

    lstrcpynA(g_block_list, "none", sizeof(g_block_list));
    build_block_table(&t, &bad, &dropped, &total);
    checked++; if (total != 0) { fails++; printf("FAIL  none -> %d\n", total); }

    lstrcpynA(g_block_list, "CTRL_L+S,BOGUS", sizeof(g_block_list));
    build_block_table(&t, &bad, &dropped, &total);
    checked++; if (total != 1 || bad != 1) { fails++; printf("FAIL  bad token -> n=%d bad=%d\n", total, bad); }

    lstrcpynA(g_block_list, "default", sizeof(g_block_list));

    /* ---- v1.6: VK numbers, OEM names, game tokens ---- */
    checked++; if (!key_name_to_vk("0xA2", &k.vk) || k.vk != 0xA2)
        { fails++; printf("FAIL  0xA2 -> %u\n", k.vk); }
    checked++; if (!key_name_to_vk("187", &k.vk) || k.vk != VK_OEM_PLUS)
        { fails++; printf("FAIL  187 -> %u\n", k.vk); }
    checked++; if (!key_name_to_vk("OEM_PLUS", &k.vk) || k.vk != VK_OEM_PLUS)
        { fails++; printf("FAIL  OEM_PLUS -> %u\n", k.vk); }
    checked++; if (!key_name_to_vk("9", &k.vk) || k.vk != '9')
        { fails++; printf("FAIL  single 9 must stay the 9 key, got %u\n", k.vk); }
    checked++; if (!key_name_to_vk("0", &k.vk) || k.vk != '0')
        { fails++; printf("FAIL  single 0 must stay the 0 key, got %u\n", k.vk); }
    {
        UINT m2 = 0, v2 = 0;
        checked++; if (!parse_key_spec("0xA2+F6", &m2, &v2) || m2 != MOD_CONTROL || v2 != VK_F6)
            { fails++; printf("FAIL  parse_key_spec 0xA2+F6 mods=0x%X vk=0x%X\n", m2, v2); }
    }
    checked++; if (!parse_combo_spec("0xA3+F6", &k) || k.ctrl != 3 || k.vk != VK_F6)
        { fails++; printf("FAIL  parse_combo_spec 0xA3+F6 ctrl=%d\n", k.ctrl); }
    checked++; if (!parse_combo_spec(g_toggle_key, &k) || k.vk != VK_OEM_PLUS || k.ctrl)
        { fails++; printf("FAIL  default ToggleKey (%s) -> vk=0x%X\n", g_toggle_key, k.vk); }
    {
        UINT v3 = 0;
        checked++; if (!game_token_to_vk("PLUS", &v3) || v3 != 0xDD)
            { fails++; printf("FAIL  game PLUS -> 0x%X (expect 0xDD)\n", v3); }
        checked++; if (!game_token_to_vk("AKUT", &v3) || v3 != 0xBB)
            { fails++; printf("FAIL  game AKUT -> 0x%X (expect 0xBB)\n", v3); }
        checked++; if (!game_token_to_vk("S", &v3) || v3 != 'S')
            { fails++; printf("FAIL  game letter S -> 0x%X\n", v3); }
    }
    checked++; if (!parse_game_combo("CTRL_R+F10", &k) || k.ctrl != 3 || k.vk != VK_F10)
        { fails++; printf("FAIL  parse_game_combo CTRL_R+F10 ctrl=%d vk=0x%X\n", k.ctrl, k.vk); }
    checked++; if (!parse_game_combo("ALT_R+F12", &k) || k.alt != 3 || k.vk != VK_F12)
        { fails++; printf("FAIL  parse_game_combo ALT_R+F12 alt=%d\n", k.alt); }
    checked++; if (!parse_game_combo("CTRL_R+UE", &k) || k.vk != VK_OEM_4)
        { fails++; printf("FAIL  parse_game_combo CTRL_R+UE vk=0x%X\n", k.vk); }
    checked++; if (parse_game_combo("NOPE+F1", &k))
        { fails++; printf("FAIL  parse_game_combo NOPE+F1 should fail\n"); }

    /* ---- v2.8: AllowList（只给玩家放行，插件注入不受影响） ---- */
    lstrcpynA(g_allow_list, "CTRL_L+S,F9", sizeof(g_allow_list));
    parse_allow_list();
    checked++; if (g_alw_n != 2) { fails++; printf("FAIL  AllowList parse n=%d (expect 2)\n", g_alw_n); }
    parse_combo_spec("CTRL_L+S", &k);
    checked++; if (!is_allowed(&k)) { fails++; printf("FAIL  CTRL_L+S must be allowed\n"); }
    parse_combo_spec("CTRL_R+S", &k);
    checked++; if (!is_allowed(&k)) { fails++; printf("FAIL  CTRL_R+S must overlap allowed CTRL_L+S\n"); }
    parse_combo_spec("F9", &k);
    checked++; if (!is_allowed(&k)) { fails++; printf("FAIL  F9 must be allowed\n"); }
    parse_combo_spec("CTRL_L+T", &k);
    checked++; if (is_allowed(&k)) { fails++; printf("FAIL  CTRL_L+T must NOT be allowed\n"); }
    lstrcpynA(g_allow_list, "BOGUS+X", sizeof(g_allow_list));
    parse_allow_list();
    checked++; if (g_alw_n != 0) { fails++; printf("FAIL  bad AllowList must parse to 0, got %d\n", g_alw_n); }
    lstrcpynA(g_allow_list, "  ", sizeof(g_allow_list));
    parse_allow_list();
    parse_combo_spec("CTRL_L+S", &k);
    checked++; if (is_allowed(&k)) { fails++; printf("FAIL  blank AllowList must allow nothing\n"); }

    /* ---- v2.9: Bethesda 命令行识别 ---- */
    checked++; if (bethesda_which("tcl") != 1) { fails++; printf("FAIL  bethesda tcl\n"); }
    checked++; if (bethesda_which("TCL") != 1) { fails++; printf("FAIL  bethesda TCL (case)\n"); }
    checked++; if (bethesda_which("tfc") != 2) { fails++; printf("FAIL  bethesda tfc\n"); }
    checked++; if (bethesda_which("tcl 5") != 1) { fails++; printf("FAIL  bethesda tcl with args\n"); }
    checked++; if (bethesda_which("tcll") != 0) { fails++; printf("FAIL  bethesda tcll must not match\n"); }
    checked++; if (bethesda_which("god") != 0) { fails++; printf("FAIL  bethesda god must not match\n"); }
    checked++; if (bethesda_which("") != 0) { fails++; printf("FAIL  bethesda empty\n"); }

    /* ---- v3.0: 按动作名找绑定（tcl 第二步靠它） ---- */
    {
        /* builtin 兜底：玩家配置读不到时，OnDebugMovePlayerToCamera 的内置组合必须是 CTRL_L+PAGE_UP */
        BlkKey b;
        int src = find_game_binding("OnDebugMovePlayerToCamera", &b);
        checked++;
        if (src != 2 || b.vk != VK_PRIOR || b.ctrl != 2)
            { fails++; printf("FAIL  builtin binding src=%d vk=0x%X ctrl=%d\n", src, b.vk, b.ctrl); }
        checked++; if (find_game_binding("OnDebugNotAThing", &b) != 0)
            { fails++; printf("FAIL  unknown action must not resolve\n"); }
        /* 玩家配置里的写法优先于内置表；动作名必须留得住（v3.0 之前它被 (void)name 丢掉了） */
        {
            const char* xml = " OnDebugMovePlayerToCamera=\"CTRL_R+NUM_9\""
                              " OnDebugToggleFreeFlyCam=\"CTRL_R+INSERT\" ";
            g_game_n = 0;
            parse_debugkeys_tag(xml, 0, (int)strlen(xml));
            checked++; if (g_game_n != 2) { fails++; printf("FAIL  parse_debugkeys_tag n=%d\n", g_game_n); }
            src = find_game_binding("OnDebugMovePlayerToCamera", &b);
            checked++;
            if (src != 1 || b.vk != VK_NUMPAD9 || b.ctrl != 3)
                { fails++; printf("FAIL  xml binding src=%d spec=%s vk=0x%X ctrl=%d\n",
                                  src, b.spec, b.vk, b.ctrl); }
            checked++; if (!g_game[0].what || strcmp(g_game[0].what, "OnDebugMovePlayerToCamera"))
                { fails++; printf("FAIL  action name not kept: %s\n",
                                  g_game[0].what ? g_game[0].what : "(null)"); }
            g_game_n = 0;   /* 后面的用例要靠内置 46 条 */
        }
    }

    printf("block tests: checked %d, fails %d\n", checked, fails);
    return fails;
}

int main(void)
{
    return (run_tests() + run_block_tests()) ? 1 : 0;
}
#endif

/* v3.8.7: 离线验证「整份 ini 按键名读」：
   zig cc -target x86_64-windows-gnu -O1 -fms-extensions -DCONSOLEQOL_TEST_INI \
       -o 编译\test_ini.exe RisenConsolePlus.c -lkernel32 -luser32 -lwinmm
   test_ini.exe <ini>   → 打印键数、重复数、几个样例值 */
#ifdef CONSOLEQOL_TEST_INI
int main(int argc, char** argv)
{
    char s[512];
    if (argc < 2) { printf("usage: test_ini.exe <ini>\n"); return 2; }
    lstrcpynA(g_ini, argv[1], MAX_PATH);
    ini_map_load();
    printf("keys=%d dups=%d\n", g_ini_n, g_ini_dups);
    printf("PasteDelayMs=%d KeyDelayMs=%d MuteMarginMs=%d EraseDelayMs=%d CaseFixDelayMs=%d\n",
           ini_int("PasteDelayMs", -1), ini_int("KeyDelayMs", -1), ini_int("MuteMarginMs", -1),
           ini_int("EraseDelayMs", -1), ini_int("CaseFixDelayMs", -1));
    ini_str("ToggleKey", "(none)", s, sizeof(s));
    printf("ToggleKey=%s\n", s);
    ini_str("BlockList", "(none)", s, sizeof(s));
    printf("BlockList=%s\n", s);
    ini_str("FixTier", "(none)", s, sizeof(s));
    printf("FixTier=%s\n", s);
    return 0;
}
#endif

/* Offline check of the ConfigDefault.xml reader against a real install:
   zig cc ... -DCONSOLEQOL_TEST_XML -o 编译\test_xml.exe RisenConsolePlus.c -lkernel32 -luser32 -lwinmm
   test_xml.exe "E:\...\Risen\bin"        (reads <bin>\..\data\ini\ConfigDefault.xml, read-only)
   只为离线验证解析器；不含任何写操作。 */
#ifdef CONSOLEQOL_TEST_XML
int main(int argc, char** argv)
{
    int i;
    if (argc < 2) { printf("usage: test_xml.exe <bin dir>\n"); return 2; }
    lstrcpynA(g_dir, argv[1], MAX_PATH);
    load_game_debugkeys();
    printf("keys=%d skipped=%d\npath=%s\n", g_game_n, g_game_skipped, g_game_path);
    for (i = 0; i < g_game_n; i++) {
        printf("  %2d  %-14s vk=0x%02X ctrl=%d alt=%d shift=%d\n",
               i + 1, g_game[i].spec, g_game[i].vk, g_game[i].ctrl, g_game[i].alt, g_game[i].shift);
    }
    return g_game_n > 0 ? 0 : 1;
}
#endif

/* Offline check of the RCP_ConsoleCommands.txt parser + the word normalizer (v2.3):
   zig cc ... -DCONSOLEQOL_TEST_CMD -o 编译\test_cmd.exe RisenConsolePlus.c -lkernel32 -luser32 -lwinmm
   test_cmd.exe .            (目录里要有 RCP_ConsoleCommands.txt) */
#ifdef CONSOLEQOL_TEST_CMD
static int t_checked = 0, t_fails = 0;

static void chk_fix(const char* typed, const char* want, int want_ok, const char* what)
{
    char out[LINE_CAP + 1];
    int words = 0, ok;
    t_checked++;
    ok = build_corrected(typed, out, sizeof(out), &words);
    if (ok != want_ok || (ok && strcmp(out, want))) {
        t_fails++;
        printf("FAIL  %-34s typed=%-22s ok=%d got=%s want=%s\n",
               what, typed, ok, ok ? out : "(none)", want);
    } else {
        printf("ok    %-34s %-22s -> %s\n", what, typed, ok ? out : "(not sent)");
    }
}

int main(int argc, char** argv)
{
    if (argc < 2) { printf("usage: test_cmd.exe <dir with RCP_ConsoleCommands.txt>\n"); return 2; }
    lstrcpynA(g_dir, argv[1], MAX_PATH);
    load_command_table();
    printf("entries=%d ok=%d ambiguous=%d\n\n", g_cmd_n, g_cmd_ok, g_cmd_ambig);

    /* 用户点名的四种写法 */
    chk_fix("Weather SunnyFull",  "Weather Sunny_Full", 1, "camel no sep");
    chk_fix("Weather Sunny Full", "Weather Sunny_Full", 1, "space instead of _");
    chk_fix("weather sunnyfull",  "Weather Sunny_Full", 1, "all lower");
    chk_fix("weather sunny full", "Weather Sunny_Full", 1, "all lower + spaces");

    /* 用户实际踩到的两种 */
    chk_fix("WEATHER SUNNY_FULL", "Weather Sunny_Full", 1, "upper (was '-')");
    chk_fix("GIVE IT_1H_CLUB",    "give It_1H_Club",   1, "upper (was '-!')");

    chk_fix("give it_1h_club",    "give It_1H_Club",   1, "lower arg");
    chk_fix("give it_1h_club 3",  "give It_1H_Club 3", 1, "with count");
    chk_fix("give It_1H_Club",    "give It_1H_Club",   1, "already canonical");
    chk_fix("help",               "help",              1, "help");
    chk_fix("HELP",               "help",              1, "HELP");

    /* 不该补的 */
    chk_fix("CameraDump weather x", "CameraDump weather x", 1, "freeform keeps args");
    chk_fix("blablah",            "",                  0, "unknown");
    /* v3.6: 词表 2026-11-21 07:27 重新生成后 it_staff_warspear 已经能唯一解析（不再有大小写歧义），
       这条断言原来还期望"歧义 → 不补"，红了两天。现在按实际行为断言。 */
    chk_fix("it_staff_warspear",  "It_Staff_WarSpear", 1, "was ambiguous, now resolvable");

    /* ---- v3.6.3: 别名（用户 2026-11-22 只定了这三条） ---- */
    chk_fix("weather sunny",      "Weather Sunny_Full", 1, "alias sunny -> Sunny_Full");
    chk_fix("weather storm",      "Weather Stormy",     1, "alias storm -> Stormy");
    chk_fix("weather fog",        "Weather Foggy",      1, "alias fog -> Foggy");
    chk_fix("weather sunny_full", "Weather Sunny_Full", 1, "alias not needed");

    /* ---- v3.6.3: 首词容错（拼错一位 / 唯一前缀）；多候选一律不补 ---- */
    {
        static const struct { const char* in; const char* want; int ok; const char* what; } lx[] = {
            { "weathe sunny",      "Weather Sunny_Full", 1, "prefix 'weathe'" },
            { "wether sunny_full", "Weather Sunny_Full", 1, "dropped a letter" },
            { "weathr storm",      "Weather Stormy",     1, "dropped a letter + alias" },
            { "wweather fog",      "Weather Foggy",      1, "one extra letter" },
            { "weathr sunny",      "Weather Sunny_Full", 1, "typo + alias" },
            { "wetherx sunny",     "Weather Sunny_Full", 1, "two letters off -> fixed" },
            { "sunny",             "",                   0, "param word is not a command" },
            { "blablah sunny",     "",                   0, "unknown head -> refuse" },
        };
        int k, n = (int)(sizeof(lx) / sizeof(lx[0]));
        for (k = 0; k < n; k++) {
            char out[LINE_CAP + 1];
            int words = 0, ok;
            t_checked++;
            ok = build_corrected_loose(lx[k].in, out, sizeof(out), &words);
            if (ok != lx[k].ok || (ok && strcmp(out, lx[k].want))) {
                t_fails++;
                printf("FAIL  %-30s typed=%-20s ok=%d got=%s want=%s\n",
                       lx[k].what, lx[k].in, ok, ok ? out : "(none)", lx[k].want);
            } else {
                printf("ok    %-30s %-20s -> %s\n", lx[k].what, lx[k].in, ok ? out : "(not sent)");
            }
        }
    }

    /* ---- v3.6.4: 别名前三字母 + 纠错档位（normal 默认 / strong 有误判风险 / off） ---- */
    chk_fix("weather sun",        "Weather Sunny_Full", 1, "alias prefix 'sun'");
    chk_fix("weather sto",        "Weather Stormy",     1, "alias prefix 'sto'");
    chk_fix("weather fog",        "Weather Foggy",      1, "alias prefix 'fog'");
    {
        char out[LINE_CAP + 1];
        int words = 0;

        g_fix_tier = 0;
        t_checked++;
        if (build_corrected_loose("wethr sunny", out, sizeof(out), &words)) {
            t_fails++; printf("FAIL  tier off must not guess past a typo (%s)\n", out);
        } else printf("ok    tier off: no guessing past a typo\n");

        g_fix_tier = 1;
        t_checked++;
        if (!build_corrected_loose("wethr sunny", out, sizeof(out), &words) ||
            strcmp(out, "Weather Sunny_Full")) {
            t_fails++; printf("FAIL  tier normal: weathe -> %s\n", out);
        } else printf("ok    tier normal: weathe -> \"%s\"\n", out);

        t_checked++;
        if (build_corrected_loose("shadrqulty", out, sizeof(out), &words)) {
            t_fails++; printf("FAIL  tier normal must not fix 3 typos (%s)\n", out);
        } else printf("ok    tier normal: 3 typos rejected\n");

        g_fix_tier = 2;
        t_checked++;
        if (!build_corrected_loose("shadrqulty", out, sizeof(out), &words) ||
            strcmp(out, "ShaderQuality")) {
            t_fails++; printf("FAIL  tier strong should fix shadrqulty -> %s\n", out);
        } else printf("ok    tier strong: shadrqulty -> \"%s\"\n", out);
        g_fix_tier = 1;      /* 后面的用例回到默认档 */
    }

    /* ---- v3.6.4: 危险命令不自动补发 ---- */
    {
        int r;
        g_line_bad = 0;
        lstrcpynA(g_line, "quitt", sizeof(g_line));
        g_line_n = (int)strlen(g_line);
        r = queue_resend();
        t_checked++;
        if (r) {
            t_fails++; printf("FAIL  'quitt' must not be auto-resent as quit (got=%s)\n", g_resend);
        } else printf("ok    danger list: 'quitt' not resent\n");
        g_resend_at = 0;
    }
    {
        int r;

        g_line_bad = 0;
        lstrcpynA(g_line, "weather sunny", sizeof(g_line));
        g_line_n = (int)strlen(g_line);
        r = queue_resend();
        t_checked++;
        if (!r || strcmp(g_resend, "Weather Sunny_Full")) {
            t_fails++;
            printf("FAIL  queue_resend should schedule \"Weather Sunny_Full\" (r=%d got=%s)\n", r, g_resend);
        } else {
            printf("ok    queue_resend -> \"%s\"\n", g_resend);
        }
        g_resend_at = 0;

        lstrcpynA(g_line, "sunny", sizeof(g_line));
        g_line_n = (int)strlen(g_line);
        r = queue_resend();
        t_checked++;
        if (r) {
            t_fails++;
            printf("FAIL  queue_resend must not send a bare param word (got=%s)\n", g_resend);
        } else {
            printf("ok    queue_resend refuses a bare param word\n");
        }
        g_resend_at = 0;
    }

    /* ---- v3.6 S3: 命令名清单 + 清空判定 ---- */
    {
        char w[CMD_LEN];
        const char* why = "";
        int note = 0;

        printf("\ncommand names=%d\n", g_cmd_names_n);
        t_checked++;
        if (g_cmd_names_n < 40) { t_fails++; printf("FAIL  command-name block too short (got %d, want >=40)\n", g_cmd_names_n); }
        else printf("ok    command-name block loaded        %d name(s)\n", g_cmd_names_n);

        t_checked++; if (!is_exact_command("Weather")) { t_fails++; printf("FAIL  exact 'Weather' must hit\n"); }
        else printf("ok    exact 'Weather' hits\n");
        t_checked++; if (is_exact_command("weather")) { t_fails++; printf("FAIL  lowercase 'weather' must miss\n"); }
        else printf("ok    lowercase 'weather' misses\n");
        t_checked++; if (!is_exact_command("give")) { t_fails++; printf("FAIL  exact 'give' must hit\n"); }
        else printf("ok    exact 'give' hits\n");
        t_checked++; if (is_exact_command("tgm")) { t_fails++; printf("FAIL  'tgm' must miss\n"); }
        else printf("ok    'tgm' misses\n");
        t_checked++; if (is_exact_command("Hlp_Story_Teleporter_Harbour")) { t_fails++; printf("FAIL  entity name must miss\n"); }
        else printf("ok    entity name misses\n");

        t_checked++; if (first_word_of("  Weather  Sunny_Full", w, sizeof(w)) != 7 || strcmp(w, "Weather")) {
            t_fails++; printf("FAIL  first_word_of leading spaces -> '%s'\n", w);
        } else printf("ok    first word with leading spaces     '%s'\n", w);
        t_checked++; if (first_word_of("give aaa", w, sizeof(w)) != 4 || strcmp(w, "give")) {
            t_fails++; printf("FAIL  first_word_of 'give aaa' -> '%s'\n", w);
        } else printf("ok    first word of 'give aaa'           '%s'\n", w);

        /* 判定表：命中命令 → 不删；大小写不对/未知 → 删；没把握（Tab/超长）→ 不删；
           有残留 → 整框一起删；非 ASCII 只记不拦（粘贴行也要能清）。 */
        t_checked++; if (erase_decide("god 1", 5, 1, 0, 0, 0, &why, &note) != 0) { t_fails++; printf("FAIL  'god 1' must not be erased (%s)\n", why); }
        else printf("ok    'god 1' kept (%s)\n", why);

        t_checked++; if (erase_decide("weather aaa", 11, 1, 0, 0, 0, &why, &note) != 11) { t_fails++; printf("FAIL  'weather aaa' must be erased (%s)\n", why); }
        else printf("ok    'weather aaa' erased, n=11\n");

        t_checked++; if (erase_decide("tgm", 3, 1, 0, 0, 0, &why, &note) != 3) { t_fails++; printf("FAIL  'tgm' must be erased (%s)\n", why); }
        else printf("ok    'tgm' erased\n");

        t_checked++; if (erase_decide("weather aaa", 11, 1, 0, 1, 0, &why, &note) != 0) { t_fails++; printf("FAIL  resend pending must skip erase (%s)\n", why); }
        else printf("ok    resend pending -> no erase (%s)\n", why);

        /* v3.7t3: trust=0 不再放弃清行（否则被拒的行留在框里，表现为"回车没反应"），只打 noteworthy 标记 */
        t_checked++; if (erase_decide("tgm", 3, 0, 0, 0, 0, &why, &note) != 3 || !note) { t_fails++; printf("FAIL  untrusted line must still be erased (%s)\n", why); }
        else printf("ok    untrusted line erased, still flagged (%s)\n", why);

        /* v3.6 S3b: 非 ASCII 不再拦（粘贴行要能清），只打 noteworth 标记 */
        t_checked++; if (erase_decide("tgm", 3, 1, 1, 0, 0, &why, &note) != 3 || !note) { t_fails++; printf("FAIL  non-ASCII line must still be erased (%s)\n", why); }
        else printf("ok    non-ASCII line erased, still flagged (%s)\n", why);

        /* v3.6 S3b: 框里有残留 → 整框一起删（残留 + 本行） */
        t_checked++; if (erase_decide("god 1", 8, 1, 0, 0, 11, &why, &note) != 8) { t_fails++; printf("FAIL  leftover must force erase (%s)\n", why); }
        else printf("ok    leftover forces erase of the whole box (%s)\n", why);

        t_checked++; if (erase_decide("tgm", 14, 1, 0, 0, 11, &why, &note) != 14) { t_fails++; printf("FAIL  leftover+line total must be erased (%s)\n", why); }
        else printf("ok    leftover + line -> %d byte(s)\n", 14);

        g_erase_on = 0;
        t_checked++; if (erase_decide("tgm", 3, 1, 0, 0, 0, &why, &note) != 0) { t_fails++; printf("FAIL  EraseRejected=0 must disable\n"); }
        else printf("ok    EraseRejected=0 disables erase\n");
        g_erase_on = 1;
    }

    /* ---- v3.8: publicbeta 适配用的三个纯函数 ---- */
    {
        unsigned char sig[CAM_SIG_LEN] = {
            0x48, 0x83, 0xEC, 0x38, 0xFF, 0x15, 0x11, 0x22, 0x33, 0x44,
            0x3C, 0x01, 0x75, 0x2F, 0x65, 0x48, 0x8B, 0x04, 0x25, 0x58, 0x00, 0x00, 0x00
        };
        t_checked++; if (!cam_sig_ok(sig)) { t_fails++; printf("FAIL  cam sig: real prologue not recognised\n"); }
        else printf("ok    cam sig: real prologue recognised\n");
        sig[10] = 0x3D;
        t_checked++; if (cam_sig_ok(sig)) { t_fails++; printf("FAIL  cam sig: mutated byte still matches\n"); }
        else printf("ok    cam sig: mutated byte rejected\n");
        t_checked++; if (cam_sig_ok(NULL)) { t_fails++; printf("FAIL  cam sig: NULL accepted\n"); }
        else printf("ok    cam sig: NULL rejected\n");
    }
    t_checked++; if (layout_from_ts(TS_STABLE_ENGINE, TS_STABLE_GAME, TS_STABLE_SG) != 1) { t_fails++; printf("FAIL  layout: stable\n"); }
    else printf("ok    layout: stable\n");
    t_checked++; if (layout_from_ts(TS_BETA_ENGINE, TS_BETA_GAME, TS_BETA_SG) != 2) { t_fails++; printf("FAIL  layout: publicbeta\n"); }
    else printf("ok    layout: publicbeta\n");
    t_checked++; if (layout_from_ts(TS_BETA_ENGINE, TS_BETA_GAME, 0) != 2) { t_fails++; printf("FAIL  layout: beta before Script_Game loads\n"); }
    else printf("ok    layout: beta before Script_Game loads\n");
    t_checked++; if (layout_from_ts(TS_STABLE_ENGINE, TS_BETA_GAME, TS_STABLE_SG) != 0) { t_fails++; printf("FAIL  layout: mixed modules must be unknown\n"); }
    else printf("ok    layout: mixed modules -> unknown\n");
    t_checked++; if (layout_from_ts(0, 0, 0) != 0) { t_fails++; printf("FAIL  layout: no modules must be unknown\n"); }
    else printf("ok    layout: no modules -> unknown\n");
    {
        const char* live = "<Game><Controls><DebugKeys OnDebug_Foo=\"F5\"></DebugKeys></Controls></Game>";
        const char* dead = "<Game><Controls><!--<DebugKeys OnDebug_Foo=\"F5\"></DebugKeys>--></Controls></Game>";
        int pl = (int)(strstr(live, "<DebugKeys") - live);
        int pd = (int)(strstr(dead, "<DebugKeys") - dead);
        t_checked++; if (pos_in_xml_comment(live, (int)strlen(live), pl)) { t_fails++; printf("FAIL  xml comment: live tag flagged as commented\n"); }
        else printf("ok    xml comment: live tag not flagged\n");
        t_checked++; if (!pos_in_xml_comment(dead, (int)strlen(dead), pd)) { t_fails++; printf("FAIL  xml comment: commented tag missed\n"); }
        else printf("ok    xml comment: commented tag detected\n");
    }

    printf("\ncmd tests: checked %d, fails %d\n", t_checked, t_fails);
    return t_fails ? 1 : 0;
}
#endif

/* Offline check of the v2.7 message capture (character filter + de-dup key), no game needed:
   zig cc ... -DCONSOLEQOL_TEST_CAP -o 编译\test_cap.exe RisenConsolePlus.c -lkernel32 -luser32 -lwinmm
   test_cap.exe        (纯逻辑，不读文件、不进游戏) */
#ifdef CONSOLEQOL_TEST_CAP
static int c_checked = 0, c_fails = 0;

static void cap_line_expect(const char* want, int want_bad, const char* what)
{
    c_checked++;
    if (strcmp(g_line, want) || (g_line_bad ? 1 : 0) != want_bad) {
        c_fails++;
        printf("FAIL  %-38s line=\"%s\" bad=%d  want=\"%s\" bad=%d\n",
               what, g_line, g_line_bad ? 1 : 0, want, want_bad);
    } else {
        printf("ok    %-38s \"%s\"%s\n", what, g_line, g_line_bad ? "  (bad)" : "");
    }
}

static void feed(const char* s)
{
    int i;
    for (i = 0; s[i]; i++) cap_handle_char((unsigned char)s[i]);
}

/* v3.6 S2: 行长度计数器 */
static void cap_len_expect(int len, int trust, int nonascii, const char* what)
{
    c_checked++;
    if (g_len_chars != len || g_len_trust != trust || g_len_nonascii != nonascii) {
        c_fails++;
        printf("FAIL  %-38s len=%d trust=%d nonascii=%d  want len=%d trust=%d nonascii=%d\n",
               what, g_len_chars, g_len_trust, g_len_nonascii, len, trust, nonascii);
    } else {
        printf("ok    %-38s len=%d trust=%d nonascii=%d\n",
               what, g_len_chars, g_len_trust, g_len_nonascii);
    }
}

/* v3.6 S2b2: 输入法观察计数（假 MSG 直接喂给 ime_note_msg，不装钩子；并确认消息本身不被改动） */
static void ime_expect(int want_hit, UINT msg, WPARAM wp, const char* what)
{
    MSG m;
    LONG c0 = g_ime_chars;
    LONG m0 = g_ime_msgs;
    LONG dc, dm;

    ZeroMemory(&m, sizeof(m));
    m.message = msg;
    m.wParam = wp;
    ime_note_msg(&m);
    dc = g_ime_chars - c0;
    dm = g_ime_msgs - m0;
    c_checked++;
    if ((dc || dm) != want_hit || m.message != msg || m.wParam != wp) {
        c_fails++;
        printf("FAIL  %-38s chars=+%ld ime=+%ld msg=0x%04X wp=0x%04X\n",
               what, (long)dc, (long)dm, m.message, (unsigned)m.wParam);
    } else {
        printf("ok    %-38s chars=+%ld ime=+%ld\n", what, (long)dc, (long)dm);
    }
}

int main(void)
{
    g_case_fix = 0;               /* 不让回车触发补发（这里没有控制台） */

    cap_line_reset();
    feed("HELP");
    cap_line_expect("HELP", 0, "uppercase kept exactly as typed");

    cap_line_reset();
    feed("it_1h_club!");
    cap_line_expect("it_1h_club!", 0, "underscore and bang survive");

    cap_line_reset();
    feed("abc");
    cap_handle_char(0x08);
    cap_handle_char(0x08);
    feed("xy");
    cap_line_expect("axy", 0, "backspace removes one char each");

    cap_line_reset();
    feed("abc");
    cap_handle_char(0x60);        /* '`' = 控制台开关 */
    feed("d");
    cap_line_expect("abcd", 0, "console toggle char ignored");

    cap_line_reset();
    feed("abc");
    cap_handle_char(0x1B);
    cap_line_expect("", 0, "ESC clears the line");

    cap_line_reset();
    feed("abc");
    cap_handle_char(0x09);
    cap_line_expect("abc", 1, "TAB (completion) invalidates");

    cap_line_reset();
    feed("abc");
    cap_handle_char(0xE4);        /* 非 ASCII（德语 a-umlaut） */
    cap_line_expect("abc", 1, "non-ascii invalidates");

    cap_line_reset();
    feed("abc");
    cap_handle_keydown(VK_UP);
    cap_line_expect("abc", 1, "history key invalidates");

    /* v3.0: 只挪光标 / 只滚屏的键不再作废整行（它们不改内容），否则按一下方向键就静默丢命令 */
    cap_line_reset();
    feed("abc");
    cap_handle_keydown(VK_LEFT);
    cap_handle_keydown(VK_RIGHT);
    cap_handle_keydown(VK_HOME);
    cap_handle_keydown(VK_END);
    cap_handle_keydown(VK_PRIOR);
    cap_handle_keydown(VK_NEXT);
    cap_line_expect("abc", 0, "caret-only keys keep the line");

    cap_line_reset();
    feed("abc");
    cap_handle_keydown(VK_INSERT);
    cap_line_expect("abc", 1, "INSERT (overwrite mode) still invalidates");

    cap_line_reset();
    feed("abc");
    cap_handle_keydown(VK_DELETE);
    cap_line_expect("abc", 1, "DELETE still invalidates");

    cap_line_reset();
    feed("abc");
    cap_handle_keydown(VK_TAB);
    cap_line_expect("abc", 1, "TAB (completion) still invalidates");

    /* ---- v3.6 S2: 行长度计数器（S3 按它决定退格几次）---- */
    cap_line_reset();
    feed("HELP");
    cap_len_expect(4, 1, 0, "counter: plain ascii");

    cap_handle_char(0x08);
    cap_len_expect(3, 1, 0, "counter: backspace takes one off");

    cap_line_reset();
    cap_handle_char(0x08);
    cap_len_expect(0, 1, 0, "counter: backspace on empty stays 0");

    cap_line_reset();
    feed("abc");
    cap_handle_char(0x09);
    cap_len_expect(3, 0, 0, "counter: TAB drops trust");

    cap_line_reset();
    feed("abc");
    cap_handle_keydown(VK_UP);
    cap_len_expect(3, 0, 0, "counter: history drops trust");

    cap_line_reset();
    feed("abc");
    cap_handle_char(0xE4);
    cap_len_expect(4, 1, 1, "counter: non-ascii flagged, still counted");

    /* v3.6.3: 看不见的控制字符（粘贴/输入法混进来的）忽略掉，不计数、不毒整行 */
    cap_line_reset();
    feed("abc");
    cap_handle_char(0x02);
    cap_len_expect(3, 1, 0, "counter: control char ignored (v3.6.3)");

    cap_line_reset();
    feed("abc");
    cap_handle_keydown(VK_LEFT);      /* 只挪光标：内容没变，trust 必须保住 */
    cap_len_expect(3, 1, 0, "counter: caret key keeps trust");

    {   /* 超长行：缓冲区只留前 LINE_CAP 个字，但计数必须跟到底 */
        int i;
        cap_line_reset();
        for (i = 0; i < LINE_CAP + 60; i++) cap_handle_char('a');
        c_checked++;
        if (g_len_chars != LINE_CAP + 60 || g_line_n != LINE_CAP || !g_line_bad) {
            c_fails++;
            printf("FAIL  %-38s len=%d buffer=%d bad=%d\n",
                   "counter: overlong line counts past buffer", g_len_chars, g_line_n, g_line_bad ? 1 : 0);
        } else {
            printf("ok    %-38s len=%d buffer=%d (bad)\n",
                   "counter: overlong line counts past buffer", g_len_chars, g_line_n);
        }
    }

    {   /* 轮询法（legacy）也要记同一套数 */
        cap_line_reset();
        cap_handle_char(0x1B);        /* ESC 清行 */
        handle_capture_key('A', 0, 0);
        handle_capture_key('B', 0, 0);
        handle_capture_key('C', 0, 0);
        c_checked++;
        if (strcmp(g_line, "abc") || g_len_chars != 3 || g_len_trust != 1) {
            c_fails++;
            printf("FAIL  %-38s line=\"%s\" len=%d\n", "counter: poll path mirrors counters", g_line, g_len_chars);
        } else {
            printf("ok    %-38s line=\"%s\" len=%d\n", "counter: poll path mirrors counters", g_line, g_len_chars);
        }
    }

    /* ---- v3.6 S2b2: 输入法观察（只统计，消息不被改动） ---- */
    {
        ime_expect(0, WM_CHAR, 'a',    "ime watch: ascii 'a' not counted");
        ime_expect(0, WM_CHAR, 0x0D,   "ime watch: Enter not counted");
        ime_expect(1, WM_CHAR, 0x4E2D, "ime watch: CJK counted");
        ime_expect(1, WM_CHAR, 0xE4,   "ime watch: latin-1 counted");
        ime_expect(1, WM_CHAR, 0x7F,   "ime watch: 0x7F counted");
        ime_expect(0, WM_KEYDOWN, 0xE4, "ime watch: keydown ignored");
        ime_expect(1, 0x0286, 0x4E2D,  "ime watch: WM_IME_CHAR counted");
    }

    /* 去重键：只有 (MSG.time, message, wParam) 全等才算同一条消息的第二次 */
    g_cap_seen_valid = 0;
    c_checked++; if (cap_is_dup(100, WM_CHAR, 'a')) { c_fails++; printf("FAIL  first record must not be dup\n"); }
    cap_mark(100, WM_CHAR, 'a');
    c_checked++; if (!cap_is_dup(100, WM_CHAR, 'a')) { c_fails++; printf("FAIL  same triple must be dup\n"); }
    c_checked++; if (cap_is_dup(101, WM_CHAR, 'a')) { c_fails++; printf("FAIL  auto-repeat (new MSG.time) must not be dup\n"); }
    c_checked++; if (cap_is_dup(100, WM_CHAR, 'b')) { c_fails++; printf("FAIL  different char must not be dup\n"); }
    c_checked++; if (cap_is_dup(100, WM_KEYDOWN, 'a')) { c_fails++; printf("FAIL  different message must not be dup\n"); }

    printf("\ncap tests: checked %d, fails %d\n", c_checked, c_fails);
    return c_fails ? 1 : 0;
}
#endif

/* ---------------- v3.3: log rotation offline test / 日志轮转离线测试 ----------------
 * 只写 编译\_trimtest.log（工作区内、自建文件），绝不碰 bin 里的真日志。
 * 期望：写到 6000 行触发一次轮转，保留最新 3000 行，文件小于 600 KB，
 *       带 "trimmed" 标记，且最后一行仍是第 6099 行（最新内容没丢）。
 */
#ifdef CONSOLEQOL_TEST_LOG
int main(void)
{
    HANDLE h;
    DWORD sz = 0, got = 0;
    char* buf;
    int i, fails = 0;

    lstrcpynA(g_log_path, "编译\\_trimtest.log", sizeof(g_log_path));
    g_log_enabled = 1;
    g_log = CreateFileA(g_log_path, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
                        NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (g_log == INVALID_HANDLE_VALUE) { printf("FAIL  cannot create test log\n"); return 1; }

    for (i = 0; i < 6100; i++)
        logf_("trim test line %04d 0123456789012345678901234567890123456789", i);

    if (g_log != INVALID_HANDLE_VALUE) { CloseHandle(g_log); g_log = INVALID_HANDLE_VALUE; }
    h = CreateFileA(g_log_path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                    NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) { printf("FAIL  cannot reopen test log\n"); return 1; }
    sz = GetFileSize(h, NULL);
    buf = (char*)malloc(sz + 1);
    if (buf) {
        ReadFile(h, buf, sz, &got, NULL);
        buf[got] = 0;
    }
    CloseHandle(h);

    if (sz > 600u * 1024u) { fails++; printf("FAIL  size=%lu (>600KB) - trim did not run\n", (unsigned long)sz); }
    else printf("ok    size=%lu bytes\n", (unsigned long)sz);
    if (buf) {
        if (!strstr(buf, "trimmed")) { fails++; printf("FAIL  no 'trimmed' marker\n"); }
        else printf("ok    trim marker present\n");
        if (!strstr(buf, "trim test line 6099")) { fails++; printf("FAIL  newest line lost\n"); }
        else printf("ok    newest line kept\n");
        if (strstr(buf, "trim test line 0000")) { fails++; printf("FAIL  oldest line should have been dropped\n"); }
        else printf("ok    oldest line dropped\n");
        free(buf);
        buf = NULL;
    }

    /* v3.7.1: DebugLog=1 时不许裁（只有 256 MB 硬上限才动手）—— 重写一份再灌 6100 行看有没有被裁 */
    g_log = CreateFileA(g_log_path, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
                        NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (g_log == INVALID_HANDLE_VALUE) { printf("FAIL  cannot recreate test log\n"); return 1; }
    g_log_bytes = 0;
    g_log_lines = 0;
    g_debug_log = 1;
    for (i = 0; i < 6100; i++)
        logf_("trim test line %04d 0123456789012345678901234567890123456789", i);
    if (g_log != INVALID_HANDLE_VALUE) { CloseHandle(g_log); g_log = INVALID_HANDLE_VALUE; }

    h = CreateFileA(g_log_path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                    NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) { printf("FAIL  cannot reopen test log (DebugLog=1)\n"); return 1; }
    sz = GetFileSize(h, NULL);
    buf = (char*)malloc(sz + 1);
    got = 0;
    if (buf) { ReadFile(h, buf, sz, &got, NULL); buf[got] = 0; }
    CloseHandle(h);

    if (!buf || !strstr(buf, "trim test line 0000")) { fails++; printf("FAIL  DebugLog=1: log was trimmed anyway\n"); }
    else printf("ok    DebugLog=1: nothing trimmed (%lu bytes)\n", (unsigned long)sz);
    if (buf && strstr(buf, "trimmed")) { fails++; printf("FAIL  DebugLog=1: trim marker found\n"); }
    else printf("ok    DebugLog=1: no trim marker\n");
    if (buf) free(buf);
    printf("\nlog tests: fails %d\n", fails);
    return fails ? 1 : 0;
}
#endif

/* v3.4 离线检查：退出崩溃降噪的"引擎模块白名单"（纯逻辑，不读文件、不进游戏）
   zig cc ... -DCONSOLEQOL_TEST_CRASH -o 编译\test_crash.exe RisenConsolePlus.c -lkernel32 -luser32 -lwinmm */
#ifdef CONSOLEQOL_TEST_CRASH
static int k_checked = 0, k_fails = 0;

static void kn(const char* name, int want)
{
    int got = is_engine_name(name);
    k_checked++;
    if (got != want) {
        k_fails++;
        printf("FAIL  %-34s got=%d want=%d\n", name ? name : "(null)", got, want);
    } else {
        printf("ok    %-34s %s\n", name ? name : "(null)", want ? "engine" : "not engine");
    }
}

int main(void)
{
    kn("Risen.exe", 1);
    kn("SharedBase.dll", 1);
    kn("Engine.dll", 1);
    kn("Game.dll", 1);
    kn("Script.dll", 1);
    kn("Script_Game.dll", 1);
    kn("sharedbase.DLL", 1);              /* 大小写不敏感 */
    kn("AmbientVoiceSubtitles.asi", 0);   /* 第三方插件不许被当成已知噪声 */
    kn("RisenFontScale.asi", 0);
    kn("RisenConsolePlus_v3.4.asi", 0);
    kn("script_block_fix.dll", 0);
    kn("dxgi.dll", 0);
    kn("d3d9.dll", 0);
    kn("Script_Game.dll.bak", 0);         /* 只认完整文件名 */
    kn("", 0);
    kn(NULL, 0);
    /* v3.6.1: 退出期的系统模块白名单（2026-11-21 实测退出崩在 ntdll.dll+0x1A12D） */
    {
        const char* teardown_yes[] = { "ntdll.dll", "KERNELBASE.dll", "kernel32.dll",
                                       "ucrtbase.dll", "msvcrt.dll", "RPCRT4.dll", "NTDLL.DLL" };
        const char* teardown_no[]  = { "Risen.exe", "Engine.dll", "dxgi.dll", "d3d9.dll",
                                       "AmbientVoiceSubtitles.asi", "ntdll.dll.bak", "", NULL };
        unsigned i;
        for (i = 0; i < sizeof(teardown_yes) / sizeof(teardown_yes[0]); i++) {
            k_checked++;
            if (!is_system_teardown_name(teardown_yes[i])) {
                k_fails++;
                printf("FAIL  teardown %-22s should be system-teardown\n", teardown_yes[i]);
            } else {
                printf("ok    teardown %-22s system-teardown\n", teardown_yes[i]);
            }
        }
        for (i = 0; i < sizeof(teardown_no) / sizeof(teardown_no[0]); i++) {
            k_checked++;
            if (is_system_teardown_name(teardown_no[i])) {
                k_fails++;
                printf("FAIL  teardown %-22s must NOT be system-teardown\n", teardown_no[i] ? teardown_no[i] : "(null)");
            } else {
                printf("ok    teardown %-22s not system-teardown\n", teardown_no[i] ? teardown_no[i] : "(null)");
            }
        }
    }
    /* 脱敏：路径里的用户名/盘符不能出现在日志里 */
    lstrcpynA(g_dir, "E:\\Steam\\steamapps\\common\\Risen\\bin", MAX_PATH);
    {
        const char* cases[][2] = {
            { "E:\\Steam\\steamapps\\common\\Risen\\bin\\RCP_RisenConsolePlus.ini", "<game>\\RCP_RisenConsolePlus.ini" },
            { "C:\\Users\\Alice\\Documents\\Risen\\save.dat", "<user>\\Documents\\Risen\\save.dat" },
            { "D:\\Games\\Foo\\bar.dll", "<path>\\bar.dll" },
            { "relative.txt", "relative.txt" },
            { "", "(none)" }
        };
        char out[MAX_PATH];
        int i;
        for (i = 0; i < (int)(sizeof(cases) / sizeof(cases[0])); i++) {
            scrub_path(cases[i][0], out, sizeof(out));
            k_checked++;
            if (lstrcmpA(out, cases[i][1])) {
                k_fails++;
                printf("FAIL  scrub %-52s -> %s\n", cases[i][0], out);
            } else {
                printf("ok    scrub %-52s -> %s\n", cases[i][0], out);
            }
        }
    }

    printf("\ncrash-whitelist tests: checked %d, fails %d\n", k_checked, k_fails);
    return k_fails ? 1 : 0;
}
#endif

/* v3.4 离线检查：上一局是否被强杀 + 卡死看门狗端到端
   zig cc ... -DCONSOLEQOL_TEST_HANG -o 编译\test_hang.exe RisenConsolePlus.c -lkernel32 -luser32 -lwinmm
   约 25 秒：先用"会泵消息的窗口"确认不误报，再用"停止泵消息的窗口"确认能判出并写出快照。 */
#ifdef CONSOLEQOL_TEST_HANG
static HWND  g_test_hwnd = NULL;
static int   g_test_fails = 0;

static void tf(const char* what, int ok)
{
    if (!ok) { g_test_fails++; printf("FAIL  %s\n", what); }
    else printf("ok    %s\n", what);
}

static void write_text(const char* path, const char* s)
{
    HANDLE h = CreateFileA(path, GENERIC_WRITE, FILE_SHARE_READ, NULL, CREATE_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL, NULL);
    DWORD w = 0;
    if (h != INVALID_HANDLE_VALUE) { WriteFile(h, s, (DWORD)strlen(s), &w, NULL); CloseHandle(h); }
}

static int file_has(const char* path, const char* needle)
{
    char buf[16384];
    DWORD got = 0;
    HANDLE h = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) return 0;
    ReadFile(h, buf, sizeof(buf) - 1, &got, NULL);
    CloseHandle(h);
    buf[got] = 0;
    return strstr(buf, needle) != NULL;
}

static DWORD WINAPI stuck_thread(LPVOID p)
{
    MSG m;
    HWND w;
    WNDCLASSA wc;
    DWORD t0;

    (void)p;
    ZeroMemory(&wc, sizeof(wc));
    wc.lpfnWndProc = DefWindowProcA;
    wc.hInstance = GetModuleHandleA(NULL);
    wc.lpszClassName = "RcpHangTestStuck";
    RegisterClassA(&wc);
    w = CreateWindowExA(0, "RcpHangTestStuck", "stuck", WS_OVERLAPPEDWINDOW,
                        0, 0, 200, 100, NULL, NULL, wc.hInstance, NULL);
    g_test_hwnd = w;
    t0 = GetTickCount();
    while (GetTickCount() - t0 < 300) {          /* 先泵一会儿，让窗口"刚响应过" */
        while (PeekMessageA(&m, NULL, 0, 0, PM_REMOVE)) { TranslateMessage(&m); DispatchMessageA(&m); }
        Sleep(10);
    }
    Sleep(30000);                                 /* 然后卡死：完全不泵消息 */
    return 0;
}

static DWORD WINAPI pump_thread(LPVOID p)
{
    MSG m;
    HWND w;
    WNDCLASSA wc;
    DWORD t0;

    (void)p;
    ZeroMemory(&wc, sizeof(wc));
    wc.lpfnWndProc = DefWindowProcA;
    wc.hInstance = GetModuleHandleA(NULL);
    wc.lpszClassName = "RcpHangTestOk";
    RegisterClassA(&wc);
    w = CreateWindowExA(0, "RcpHangTestOk", "ok", WS_OVERLAPPEDWINDOW,
                        0, 0, 200, 100, NULL, NULL, wc.hInstance, NULL);
    g_test_hwnd = w;
    t0 = GetTickCount();
    while (GetTickCount() - t0 < 9000) {
        while (PeekMessageA(&m, NULL, 0, 0, PM_REMOVE)) { TranslateMessage(&m); DispatchMessageA(&m); }
        Sleep(10);
    }
    return 0;
}

int main(void)
{
    const char* hangfile = "编译\\RCP_RisenConsolePlus_crash.log";
    HANDLE th;
    DWORD t0;

    InitializeCriticalSection(&g_cs);
    g_cs_ready = 1;
    lstrcpynA(g_dir, "编译", sizeof(g_dir));
    lstrcpynA(g_log_path, "编译\\_hangtest.log", sizeof(g_log_path));
    g_log_enabled = 1;
    g_hang_watch = 1;
    g_hang_ms = 1000;          /* 测试用短阈值 */
    g_hang_max = 1;
    g_hang_stack = 1;
    g_hang_grace = 0;          /* 测试用：关掉启动宽限 */

    /* --- 1) 上一局正常退出：不应出现告警 --- */
    write_text(g_log_path, "old tail\r\n-- exit: normal --\r\n");
    g_log = CreateFileA(g_log_path, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
                        NULL, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    note_prev_session();
    fflush(NULL);
    tf("clean previous run -> no session warning",
       !file_has(g_log_path, "previous run ended without a clean exit"));
    CloseHandle(g_log);
    g_log = INVALID_HANDLE_VALUE;

    /* --- 2) 上一局被强杀：必须出现告警 --- */
    write_text(g_log_path, "old tail, no marker\r\n");
    g_log = CreateFileA(g_log_path, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
                        NULL, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    note_prev_session();
    fflush(NULL);
    tf("unclean previous run -> warning written",
       file_has(g_log_path, "previous run ended without a clean exit"));
    CloseHandle(g_log);
    g_log = INVALID_HANDLE_VALUE;

    /* --- 3) 会泵消息的窗口：看门狗不许误报 --- */
    DeleteFileA(hangfile);
    th = CreateThread(NULL, 0, pump_thread, NULL, 0, NULL);
    t0 = GetTickCount();
    while (!g_test_hwnd && GetTickCount() - t0 < 3000) Sleep(20);
    g_game_hwnd = g_test_hwnd;
    {
        HANDLE wd = CreateThread(NULL, 0, hangwatch, NULL, 0, NULL);
        (void)wd;
    }
    t0 = GetTickCount();
    while (GetTickCount() - t0 < 9000) Sleep(50);     /* 覆盖看门狗 5s 启动 + 4s 观察 */
    tf("responsive window -> no snapshot", !file_has(hangfile, "=== hang ==="));
    g_test_hwnd = NULL;
    WaitForSingleObject(th, 15000);

    /* --- 4) 停止泵消息的窗口：必须判出并写出快照 --- */
    g_game_hwnd = NULL;
    th = CreateThread(NULL, 0, stuck_thread, NULL, 0, NULL);
    t0 = GetTickCount();
    while (!g_test_hwnd && GetTickCount() - t0 < 3000) Sleep(20);
    g_game_hwnd = g_test_hwnd;
    t0 = GetTickCount();
    while (GetTickCount() - t0 < 14000) Sleep(100);
    tf("hung window -> snapshot written", file_has(hangfile, "=== hang ==="));
    /* v3.6: 断言跟着快照措辞走 —— v3.5 起写的是「hang: reason=<ui|frame|manual>, no progress for N ms」，
       原来这里还写死 v3.4 的 "hang: unresponsive"，2026-11-21 重新跑就已经红了。 */
    tf("snapshot has hang line",
       file_has(hangfile, "hang: reason=") && file_has(hangfile, "no progress for"));
    tf("snapshot says process was alive", file_has(hangfile, "still alive when this was written"));
    tf("snapshot has stack section", file_has(hangfile, "stack of the game UI thread"));
    tf("snapshot has peer line", file_has(hangfile, "peer: (none)"));
    g_exiting = 1;
    Sleep(1200);

    printf("\nhang tests: fails %d\n", g_test_fails);
    return g_test_fails ? 1 : 0;
}
#endif

/* v3.4 离线检查：诊断文件的"2.4MB 才裁、裁到 1.6MB"逻辑
   zig cc ... -DCONSOLEQOL_TEST_TRIM -o 编译\test_trim.exe RisenConsolePlus.c -lkernel32 -luser32 -lwinmm */
#ifdef CONSOLEQOL_TEST_TRIM
static int t_fails = 0;

static ULONGLONG fsize(const char* path)
{
    WIN32_FIND_DATAA fd;
    HANDLE f = FindFirstFileA(path, &fd);
    ULONGLONG sz = 0;
    if (f != INVALID_HANDLE_VALUE) {
        sz = ((ULONGLONG)fd.nFileSizeHigh << 32) | fd.nFileSizeLow;
        FindClose(f);
    }
    return sz;
}

static int fhas(const char* path, const char* needle)
{
    HANDLE h = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    LARGE_INTEGER sz;
    char* b;
    DWORD got = 0;
    int hit = 0;

    if (h == INVALID_HANDLE_VALUE) return 0;
    if (!GetFileSizeEx(h, &sz) || sz.QuadPart <= 0) { CloseHandle(h); return 0; }
    b = (char*)malloc((size_t)sz.QuadPart + 1);
    if (!b) { CloseHandle(h); return 0; }
    ReadFile(h, b, (DWORD)sz.QuadPart, &got, NULL);
    CloseHandle(h);
    b[got] = 0;
    hit = strstr(b, needle) != NULL;
    free(b);
    return hit;
}

static void seed(const char* path, int from, int to)
{
    char line[128];
    DWORD w = 0;
    int i;
    HANDLE h = CreateFileA(path, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                           OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) return;
    for (i = from; i < to; i++) {
        _snprintf(line, sizeof(line),
                  "line %06d 0123456789012345678901234567890123456789012345678901234567890123456789\r\n", i);
        WriteFile(h, line, (DWORD)strlen(line), &w, NULL);
    }
    CloseHandle(h);
}

int main(void)
{
    const char* path = "编译\\RCP_RisenConsolePlus_crash.log";
    ULONGLONG sz;

    lstrcpynA(g_dir, "编译", sizeof(g_dir));
    DeleteFileA(path);

    /* 1) 低于上限：一次都不许动 */
    seed(path, 0, 14000);
    sz = fsize(path);
    diag_trim_if_needed();
    if (fsize(path) != sz) { t_fails++; printf("FAIL  trimmed below threshold (%llu -> %llu)\n",
                                               (unsigned long long)sz, (unsigned long long)fsize(path)); }
    else printf("ok    below threshold: untouched (%llu bytes)\n", (unsigned long long)sz);
    if (fhas(path, "=== trimmed")) { t_fails++; printf("FAIL  unexpected trim header\n"); }

    /* 2) 超过 2.4MB：裁到约 1.6MB，保留最新、丢掉最旧 */
    seed(path, 14000, 42000);
    sz = fsize(path);
    printf("      seeded %llu bytes (trim at %u)\n", (unsigned long long)sz, (unsigned)DIAG_TRIM_AT);
    diag_trim_if_needed();
    printf("      after trim %llu bytes\n", (unsigned long long)fsize(path));
    if (fsize(path) > (ULONGLONG)DIAG_MAX_BYTES) { t_fails++; printf("FAIL  still above cap\n"); }
    else printf("ok    trimmed under cap\n");
    if (!fhas(path, "=== trimmed")) { t_fails++; printf("FAIL  no trim header\n"); }
    else printf("ok    trim header present\n");
    if (!fhas(path, "line 041999")) { t_fails++; printf("FAIL  newest line lost\n"); }
    else printf("ok    newest line kept\n");
    if (fhas(path, "line 000000")) { t_fails++; printf("FAIL  oldest line kept\n"); }
    else printf("ok    oldest line dropped\n");

    printf("\ntrim tests: fails %d\n", t_fails);
    return t_fails ? 1 : 0;
}
#endif


/* ---------------- v3.7 离线自测：RCP_MAP 别名层（不参与 asi 构建） ----------------
 * 构建：zig cc -O1 -o 编译\test_map.exe RisenConsolePlus.c -DCONSOLEQOL_TEST_MAP
 * 运行：test_map.exe <含 RCP_MAP.txt 与 RCP_ConsoleCommands.txt 的目录>
 */
#ifdef CONSOLEQOL_TEST_MAP
static int t_checked = 0, t_fails = 0;

static void chk_map(const char* typed, int want_kind, const char* want, const char* what)
{
    char out[LINE_CAP + 1];
    int k;

    t_checked++;
    out[0] = 0;
    k = map_line(typed, out, sizeof(out));
    if (k != want_kind || (k && (want_kind == 3 ? lstrcmpiA(out, want) : strcmp(out, want)))) {
        t_fails++;
        printf("FAIL  %-28s typed=%-24s kind=%d got=%s\n", what, typed, k, k ? out : "(none)");
    } else {
        printf("ok    %-28s %-24s -> %d %s\n", what, typed, k, k ? out : "");
    }
}

int main(int argc, char** argv)
{
    if (argc < 2) { printf("usage: test_map.exe <dir with RCP_MAP.txt>\n"); return 2; }
    lstrcpynA(g_dir, argv[1], MAX_PATH);
    load_command_table();
    map_load();
    printf("map keywords=%d dup=%d\n\n", g_map_n, g_map_dup);
    if (g_map_n < 50) { printf("FAIL  RCP_MAP.txt not parsed\n"); return 1; }

    chk_map("coc harbour",        1, "goto Hlp_Story_Teleporter_Harbour",     "coc + full name");
    chk_map("tp hgz",             1, "goto Hlp_Story_Teleporter_Harbour",     "tp + abbr");
    chk_map("cs dzyd",            1, "goto Hlp_Story_Teleporter_TempleDon",   "cs + abbr");
    chk_map("goto camp",          1, "goto Hlp_Story_Teleporter_TempleDon",   "goto + alias");
    chk_map("GOTO HARBOUR TOWN",  1, "goto Hlp_Story_Teleporter_Harbour",     "upper, two words");
    chk_map("coc  harbour   town",1, "goto Hlp_Story_Teleporter_Harbour",     "extra spaces");
    chk_map("goto Barry",         0, "",                                      "unknown place");
    chk_map("tp",                 0, "",                                      "shell word only");
    chk_map("fw sunny",           1, "Weather Sunny_Full",                    "fw + sunny");
    chk_map("tq wu",              1, "Weather Foggy",                         "tq + abbr");
    chk_map("Weather storm",      1, "Weather Stormy",                        "Weather + alias");
    chk_map("weather sunny",      1, "Weather Sunny_Full",                    "weather lower");
    chk_map("wd",                 1, "god",                                   "cmd alias");
    chk_map("sj 12",              1, "time 12",                               "cmd alias + arg");
    chk_map("qp",                 1, "clear",                                 "clear alias");
    chk_map("snapshot",           2, "OnDebugTakeSnapshot",                   "debug action");
    chk_map("god",                0, "",                                      "real command untouched");
    chk_map("give It_1H_Club",    0, "",                                      "give untouched");
    chk_map("tcl",                3, "TCL",                                   "tcl -> special");
    chk_map("fullscren",          2, "OnDebugToggleFullscreen",                "fuzzy: one letter off");
    chk_map("snapsho",            2, "OnDebugTakeSnapshot",                    "fuzzy: missing letter");
    chk_map("goto harbour twn",   1, "goto Hlp_Story_Teleporter_Harbour",      "fuzzy: two-word alias");
    chk_map("fw suny",            0, "",                                       "4-letter key: no fuzzy");
    chk_map("goto campx",         0, "",                                       "5-letter input, no unique key");
    chk_map("goto aruins",        0, "",                                       "prefix guard blocks wruins");
    /* v3.8: RCP_MAP 在 2026-11-27 把 tfc 从 [特殊] 挪成了 [调试] 里的 freeflycam 别名，
       所以这里改用 tcl 验"特殊词大写也认"，不再把 tfc 的归属写死在测试里 */
    chk_map("TCL",                3, "TCL",                                   "special word upper");

    /* v1.0: 标题识别 / 内容兜底（不依赖文件语法） */
    {
        static const char* const tel = "a = Hlp_Story_Teleporter_X\r\nb = Hlp_Story_Teleporter_Y\r\n";
        static const char* const tel2 = "coc/tp/cs = goto\r\na = Hlp_Story_Teleporter_X\r\n";
        static const char* const dbg = "a = OnDebugToggleX\r\nb = OnDebug_ToggleHUD\r\n";
        static const char* const wea = "a = Sunny_Full\r\nb = Stormy\r\n";
        static const char* const cmd = "a = god\r\nb = time\r\n";
        static const char* const spe = "a = tcl\r\n";
        static const char* const unk = "a = something_unknown\r\n";
        static const char* const tie = "a = god\r\nb = Sunny_Full\r\n";

        t_checked++; if (map_section_of("[传送 | teleport]") != MAP_SEC_TELE) { t_fails++; printf("FAIL  header: bilingual teleport\n"); }
        t_checked++; if (map_section_of("[传送]") != MAP_SEC_TELE) { t_fails++; printf("FAIL  header: Chinese only\n"); }
        t_checked++; if (map_section_of("[传送 | TELEPORT]") != MAP_SEC_TELE) { t_fails++; printf("FAIL  header: uppercase\n"); }
        t_checked++; if (map_section_of("[天气]") != MAP_SEC_WEA) { t_fails++; printf("FAIL  header: weather\n"); }
        t_checked++; if (map_section_of("[指令]") != MAP_SEC_CMD) { t_fails++; printf("FAIL  header: commands\n"); }
        t_checked++; if (map_section_of("[调试]") != MAP_SEC_DBG) { t_fails++; printf("FAIL  header: debug\n"); }
        t_checked++; if (map_section_of("[特殊]") != MAP_SEC_SPE) { t_fails++; printf("FAIL  header: special\n"); }
        t_checked++; if (map_section_of("[foo | bar]") != 0) { t_fails++; printf("FAIL  header: unknown\n"); }

        t_checked++; if (map_guess_section(tel, tel + strlen(tel)) != MAP_SEC_TELE) { t_fails++; printf("FAIL  guess: teleport\n"); }
        t_checked++; if (map_guess_section(tel2, tel2 + strlen(tel2)) != MAP_SEC_TELE) { t_fails++; printf("FAIL  guess: coc marker\n"); }
        t_checked++; if (map_guess_section(dbg, dbg + strlen(dbg)) != MAP_SEC_DBG) { t_fails++; printf("FAIL  guess: debug\n"); }
        t_checked++; if (map_guess_section(wea, wea + strlen(wea)) != MAP_SEC_WEA) { t_fails++; printf("FAIL  guess: weather\n"); }
        t_checked++; if (map_guess_section(cmd, cmd + strlen(cmd)) != MAP_SEC_CMD) { t_fails++; printf("FAIL  guess: commands\n"); }
        t_checked++; if (map_guess_section(spe, spe + strlen(spe)) != MAP_SEC_SPE) { t_fails++; printf("FAIL  guess: special\n"); }
        t_checked++; if (map_guess_section(unk, unk + strlen(unk)) != 0) { t_fails++; printf("FAIL  guess: unknown\n"); }
        t_checked++; if (map_guess_section(tie, tie + strlen(tie)) != 0) { t_fails++; printf("FAIL  guess: tie\n"); }
    }

    /* v3.8.3: 左边随便加，右边决定功能 */
    chk_map("harbour",            1, "goto Hlp_Story_Teleporter_Harbour",     "bare place name");
    chk_map("harbour town",       1, "goto Hlp_Story_Teleporter_Harbour",     "bare multi-word place");
    chk_map("bandit camp",        1, "goto Hlp_Story_Teleporter_TempleDon",   "bare multi-word alias");
    chk_map("camp",               1, "goto Hlp_Story_Teleporter_TempleDon",   "bare place alias");
    chk_map("sunny",              1, "Weather Sunny_Full",                    "bare weather word");
    chk_map("wu",                 1, "Weather Foggy",                         "bare weather alias");

    /* v3.7t2: 扩展位判定 */
    t_checked++; if (!vk_is_extended(VK_INSERT)) { t_fails++; printf("FAIL  ext: INSERT must be extended\n"); }
    t_checked++; if (!vk_is_extended(VK_PRIOR))  { t_fails++; printf("FAIL  ext: PAGE_UP must be extended\n"); }
    t_checked++; if (!vk_is_extended(VK_HOME))   { t_fails++; printf("FAIL  ext: HOME must be extended\n"); }
    t_checked++; if (vk_is_extended(VK_F5))      { t_fails++; printf("FAIL  ext: F5 must NOT be extended\n"); }
    t_checked++; if (vk_is_extended('L'))        { t_fails++; printf("FAIL  ext: L must NOT be extended\n"); }
    t_checked++; if (vk_is_extended(VK_F2))      { t_fails++; printf("FAIL  ext: F2 must NOT be extended\n"); }
    t_checked++; if (vk_is_extended(0xDB))       { t_fails++; printf("FAIL  ext: UE key must NOT be extended\n"); }

    printf("\nmap tests: %d checked, %d failed\n", t_checked, t_fails);
    return t_fails ? 1 : 0;
}
#endif


/* ---------------- v3.7 离线实验：把 RCP_MAP 关键词也纳入纠错，看误判多少 ----------------
 * 构建：zig cc -O1 -o 编译\test_fixmap.exe RisenConsolePlus.c -DCONSOLEQOL_TEST_FIXMAP
 * 运行：test_fixmap.exe <目录，需 RCP_MAP.txt + RCP_ConsoleCommands.txt>
 *
 * 语料：把命令名和 RCP_MAP 关键词各做一次单字变异（删、插、换、相邻交换），
 * 然后跑插件自己的纠错函数。判定：
 *   纠成原词        -> right
 *   纠成别的词      -> WRONG（静默执行别的东西，这就是误判）
 *   纠不动          -> 不补发，安全
 */
#ifdef CONSOLEQOL_TEST_FIXMAP
#define FM_EX 12
static char fm_ex[FM_EX][2][64];
static int  fm_exn = 0;

static void fm_note(const char* typed, const char* got, const char* ra, const char* rb)
{
    if (fm_exn >= FM_EX) return;
    _snprintf(fm_ex[fm_exn][0], 64, "%s -> %s", typed, got);
    _snprintf(fm_ex[fm_exn][1], 64, "[%s] want [%s]", ra, rb);
    fm_exn++;
}


/* 这个词最终会“变成什么”：先查 RCP_MAP 四个分区，再看是不是命令名，都不是就原样。
   用来判断“纠错后的效果”跟“原本想要的效果”是不是同一个东西。 */
static void fm_route(const char* s, char* out, int cap)
{
    char k[CMD_LEN];
    const char* v;
    map_norm(s, k, sizeof(k));
    if ((v = map_find(MAP_SEC_TELE, k)) != NULL) { _snprintf(out, cap, "goto %s", v); return; }
    if ((v = map_find(MAP_SEC_WEA, k)) != NULL)  { _snprintf(out, cap, "Weather %s", v); return; }
    if ((v = map_find(MAP_SEC_CMD, k)) != NULL)  { _snprintf(out, cap, "%s", v); return; }
    if ((v = map_find(MAP_SEC_DBG, k)) != NULL)  { _snprintf(out, cap, "debug %s", v); return; }
    if ((v = map_find(MAP_SEC_SPE, k)) != NULL)  { _snprintf(out, cap, "special %s", v); return; }
    {   /* 纠错输出可能正好是映射的“值”（Sunny_Full / Hlp_…），也算同一个去处 */
        int i;
        for (i = 0; i < g_map_n; i++) {
            char v[CMD_LEN];
            compact(g_map[i].val, v, sizeof(v));
            if (!strcmp(v, k)) {
                if (g_map[i].sec == MAP_SEC_TELE) _snprintf(out, cap, "goto %s", g_map[i].val);
                else if (g_map[i].sec == MAP_SEC_WEA) _snprintf(out, cap, "Weather %s", g_map[i].val);
                else _snprintf(out, cap, "%s", g_map[i].val);
                return;
            }
        }
    }
    if (is_cmd_name(s)) { _snprintf(out, cap, "cmd %s", s); return; }
    _snprintf(out, cap, "raw %s", k);
}

static int fm_first(const char* line, char* out, int cap)
{
    int i = 0;
    while (line[i] && line[i] != ' ' && line[i] != '\t' && i < cap - 1) { out[i] = line[i]; i++; }
    out[i] = 0;
    return i;
}

static void fm_run(const char* tag, char words[][CMD_LEN], int nw)
{
    int i, right = 0, wrong = 0, none = 0;
    char out[LINE_CAP + 1], fw[CMD_LEN], want[CMD_LEN];
    static const char ins[] = "aeiost";
    int total = 0;

    fm_exn = 0;
    for (i = 0; i < nw; i++) {
        const char* w = words[i];
        int L = (int)strlen(w), p, k;
        if (L < 2) continue;
        for (p = 0; p < L; p++) {                 /* 删一个字 */
            char m[CMD_LEN];
            int j = 0, o;
            for (o = 0; o < L; o++) if (o != p) m[j++] = w[o];
            m[j] = 0;
            total++;
            if (build_corrected(m, out, sizeof(out), NULL)) {
                { char ra[128], rb[128];
                  fm_route(out, ra, sizeof(ra)); fm_route(w, rb, sizeof(rb));
                  if (!strcmp(ra, rb)) right++; else { wrong++; fm_note(m, out, ra, rb); } }
            } else none++;
        }
        for (p = 0; p <= L; p++) {                /* 插一个字母 */
            for (k = 0; ins[k]; k++) {
                char m[CMD_LEN];
                int o;
                if (L + 1 >= CMD_LEN) continue;
                for (o = 0; o < p; o++) m[o] = w[o];
                m[p] = ins[k];
                for (o = p; o < L; o++) m[o + 1] = w[o];
                m[L + 1] = 0;
                total++;
                if (build_corrected(m, out, sizeof(out), NULL)) {
                    { char ra[128], rb[128];
                      fm_route(out, ra, sizeof(ra)); fm_route(w, rb, sizeof(rb));
                      if (!strcmp(ra, rb)) right++; else { wrong++; fm_note(m, out, ra, rb); } }
                } else none++;
            }
        }
        for (p = 0; p < L; p++) {                 /* 换一个字 */
            for (k = 0; ins[k]; k++) {
                char m[CMD_LEN];
                if (w[p] == ins[k]) continue;
                lstrcpynA(m, w, sizeof(m));
                m[p] = ins[k];
                total++;
                if (build_corrected(m, out, sizeof(out), NULL)) {
                    { char ra[128], rb[128];
                      fm_route(out, ra, sizeof(ra)); fm_route(w, rb, sizeof(rb));
                      if (!strcmp(ra, rb)) right++; else { wrong++; fm_note(m, out, ra, rb); } }
                } else none++;
            }
        }
        for (p = 0; p + 1 < L; p++) {             /* 相邻交换 */
            char m[CMD_LEN], t;
            lstrcpynA(m, w, sizeof(m));
            t = m[p]; m[p] = m[p + 1]; m[p + 1] = t;
            total++;
            if (build_corrected(m, out, sizeof(out), NULL)) {
                { char ra[128], rb[128];
                  fm_route(out, ra, sizeof(ra)); fm_route(w, rb, sizeof(rb));
                  if (!strcmp(ra, rb)) right++; else { wrong++; fm_note(m, out, ra, rb); } }
            } else none++;
        }
    }
    printf("\n== %s: words=%d attempts=%d  correct=%d  WRONG=%d  no-fix=%d\n", tag, nw, total, right, wrong, none);
    for (i = 0; i < fm_exn; i++) printf("   wrong: %-40s %s\n", fm_ex[i][0], fm_ex[i][1]);
}


/* ---- 方案 C：按第 9 步的规则做「映射词专用模糊匹配」，只在测试里跑 ----
 * 规则：关键词长度 <=4 只认完全一致；>=5 才允许差一个字母；必须全局唯一命中。 */
static int fm_dist1(const char* a, const char* b)
{
    int la = (int)strlen(a), lb = (int)strlen(b), i = 0, j = 0, diff = 0;

    if (la > lb + 1 || lb > la + 1) return 0;
    while (i < la && j < lb) {
        if (a[i] == b[j]) { i++; j++; continue; }
        if (++diff > 1) return 0;
        if (la > lb) i++;
        else if (lb > la) j++;
        else { i++; j++; }
    }
    if (i < la || j < lb) diff++;
    return diff <= 1;
}

static const char* fm_fuzzy(const char* key, int sec)
{
    char k[CMD_LEN];
    const char* hit = NULL;
    int i, n = 0;

    compact(key, k, sizeof(k));
    if (strlen(k) < 5) return NULL;
    for (i = 0; i < g_map_n; i++) {
        char c[CMD_LEN];
        if (sec && g_map[i].sec != sec) continue;
        if (strlen(g_map[i].key) < 5) continue;
        compact(g_map[i].key, c, sizeof(c));
        if (!strcmp(c, k)) continue;
        /* 额外护栏：前两个字母必须一样，免得 wrui 打错成 awrui 被判成 swrui */
        if (strlen(c) < 2 || strlen(k) < 2 || c[0] != k[0] || c[1] != k[1]) continue;
        if (fm_dist1(c, k)) { hit = g_map[i].key; if (++n > 1) return NULL; }
    }
    return n == 1 ? hit : NULL;
}

static int fm_sec_of(const char* w)
{
    char k[CMD_LEN];
    int i;
    compact(w, k, sizeof(k));
    for (i = 0; i < g_map_n; i++) {
        char c[CMD_LEN];
        compact(g_map[i].key, c, sizeof(c));
        if (!strcmp(c, k)) return g_map[i].sec;
    }
    return 0;
}

static void fm_run_fuzzy(char words[][CMD_LEN], int nw)
{
    int i, right = 0, wrong = 0, ambig = 0, exact = 0, none = 0, total = 0;
    int shown = 0;
    static const char ins[] = "aeiost";
    char out[256];

    for (i = 0; i < nw; i++) {
        const char* w = words[i];
        int L = (int)strlen(w), p, k, sec;
        if (L < 2) continue;
        sec = fm_sec_of(w);
        if (!sec) continue;            /* 游戏命令不归这层管 */
        for (p = -1; p < L; p++) {                 /* p<0 只跑相邻交换那一类 */
            int mode;
            (void)mode;
        }
        /* 与 fm_run 相同的四类变异 */
        for (p = 0; p < L; p++) {
            char m[CMD_LEN]; int j = 0, o;
            for (o = 0; o < L; o++) if (o != p) m[j++] = w[o];
            m[j] = 0; total++;
            { const char* f; char ra[128], rb[128];
              fm_route(m, ra, sizeof(ra)); fm_route(w, rb, sizeof(rb));
              if (!strcmp(ra, rb)) { exact++; continue; }
              f = fm_fuzzy(m, sec);
              if (!f) { none++; continue; }
              _snprintf(out, sizeof(out), "%s", f);
              fm_route(out, ra, sizeof(ra));
              if (!strcmp(ra, rb)) right++;
              else { wrong++; if (shown < 10) { printf("   C-wrong: %-22s -> %-18s want %s\n", m, f, rb); shown++; } }
            }
        }
        for (p = 0; p <= L; p++) {
            for (k = 0; ins[k]; k++) {
                char m[CMD_LEN]; int o;
                if (L + 1 >= CMD_LEN) continue;
                for (o = 0; o < p; o++) m[o] = w[o];
                m[p] = ins[k];
                for (o = p; o < L; o++) m[o + 1] = w[o];
                m[L + 1] = 0; total++;
                { const char* f; char ra[128], rb[128];
                  fm_route(m, ra, sizeof(ra)); fm_route(w, rb, sizeof(rb));
                  if (!strcmp(ra, rb)) { exact++; continue; }
                  f = fm_fuzzy(m, sec);
                  if (!f) { none++; continue; }
                  fm_route(f, ra, sizeof(ra));
                  if (!strcmp(ra, rb)) right++;
                  else { wrong++; if (shown < 10) { printf("   C-wrong: %-22s -> %-18s want %s\n", m, f, rb); shown++; } }
                }
            }
        }
        for (p = 0; p < L; p++) {
            for (k = 0; ins[k]; k++) {
                char m[CMD_LEN];
                if (w[p] == ins[k]) continue;
                lstrcpynA(m, w, sizeof(m)); m[p] = ins[k]; total++;
                { const char* f; char ra[128], rb[128];
                  fm_route(m, ra, sizeof(ra)); fm_route(w, rb, sizeof(rb));
                  if (!strcmp(ra, rb)) { exact++; continue; }
                  f = fm_fuzzy(m, sec);
                  if (!f) { none++; continue; }
                  fm_route(f, ra, sizeof(ra));
                  if (!strcmp(ra, rb)) right++;
                  else { wrong++; if (shown < 10) { printf("   C-wrong: %-22s -> %-18s want %s\n", m, f, rb); shown++; } }
                }
            }
        }
        for (p = 0; p + 1 < L; p++) {
            char m[CMD_LEN], t;
            lstrcpynA(m, w, sizeof(m)); t = m[p]; m[p] = m[p + 1]; m[p + 1] = t; total++;
            { const char* f; char ra[128], rb[128];
              fm_route(m, ra, sizeof(ra)); fm_route(w, rb, sizeof(rb));
              if (!strcmp(ra, rb)) { exact++; continue; }
              f = fm_fuzzy(m, sec);
              if (!f) { none++; continue; }
              fm_route(f, ra, sizeof(ra));
              if (!strcmp(ra, rb)) right++;
              else { wrong++; if (shown < 10) { printf("   C-wrong: %-22s -> %-18s want %s\n", m, f, rb); shown++; } }
            }
        }
        (void)ambig;
    }
    printf("\n== C. 模糊层（<=4 不纠、>=5 距离1、必须唯一）: attempts=%d  exact=%d  fixed=%d  WRONG=%d  no-match=%d\n",
           total, exact, right, wrong, none);
}

int main(int argc, char** argv)
{
    static char words[600][CMD_LEN];
    int nw = 0, i, added = 0;

    if (argc < 2) { printf("usage: test_fixmap.exe <dir with RCP_MAP.txt>\n"); return 2; }
    lstrcpynA(g_dir, argv[1], MAX_PATH);
    load_command_table();
    map_load();
    /* 语料只放「命令名 + 映射关键词」：道具名/模板名不是玩家会手滑的对象，放进来会淹没结果 */
    for (i = 0; i < g_cmd_names_n && nw < 600; i++) lstrcpynA(words[nw++], g_cmd_names[i], CMD_LEN);
    for (i = 0; i < g_map_n && nw < 600; i++) {
        int dup = 0, j;
        char k[CMD_LEN];
        compact(g_map[i].key, k, sizeof(k));
        for (j = 0; j < nw; j++) { char kb[CMD_LEN]; compact(words[j], kb, sizeof(kb)); if (!strcmp(k, kb)) { dup = 1; break; } }
        if (!dup) lstrcpynA(words[nw++], g_map[i].key, CMD_LEN);
    }
    printf("dictionary=%d  command names=%d  map keywords=%d  corpus=%d\n",
           g_cmd_n, g_cmd_names_n, g_map_n, nw);
    fm_run("A. only ConsoleCommands", words, nw);

    for (i = 0; i < g_map_n && g_cmd_n < CMD_CAP; i++) {
        char k[CMD_LEN];
        int dup = 0, j;
        compact(g_map[i].key, k, sizeof(k));
        for (j = 0; j < g_cmd_n; j++) if (!strcmp(g_cmdk[j], k)) { dup = 1; break; }
        if (dup) continue;
        lstrcpynA(g_cmd[g_cmd_n], g_map[i].key, CMD_LEN);
        lstrcpynA(g_cmdk[g_cmd_n], k, CMD_LEN);
        g_badkey[g_cmd_n] = 0;
        g_ord[g_cmd_n] = g_cmd_n;
        g_cmd_n++;
        added++;
    }
    qsort(g_ord, (size_t)g_cmd_n, sizeof(g_ord[0]), cmp_ord);
    printf("\nadded %d map keyword(s) into the dictionary -> %d\n", added, g_cmd_n);
    fm_run("B. + RCP_MAP keywords", words, nw);
    fm_run_fuzzy(words, nw);
    return 0;
}
#endif


/* v3.7t2: 自定义/冲突规则离线自测（用 编译\mapfix 里改过的 RCP_MAP.txt）
 * 构建：zig cc -O1 -o 编译\test_mapfix.exe RisenConsolePlus.c -DCONSOLEQOL_TEST_MAPFIX */
#ifdef CONSOLEQOL_TEST_MAPFIX
static int t2_checked = 0, t2_fails = 0;

static void chk2(const char* typed, int want_kind, const char* want, const char* what)
{
    char out[LINE_CAP + 1];
    int k;
    t2_checked++;
    out[0] = 0;
    k = map_line(typed, out, sizeof(out));
    if (k != want_kind || (k && strcmp(out, want))) {
        t2_fails++;
        printf("FAIL  %-30s typed=%-18s kind=%d got=%s\n", what, typed, k, k ? out : "(none)");
    } else {
        printf("ok    %-30s %-18s -> %d %s\n", what, typed, k, k ? out : "");
    }
}

int main(int argc, char** argv)
{
    if (argc < 2) { printf("usage: test_mapfix.exe <dir with fixture RCP_MAP.txt>\n"); return 2; }
    lstrcpynA(g_dir, argv[1], MAX_PATH);
    load_command_table();
    map_load();
    printf("map keywords=%d dup(ignored)=%d\n\n", g_map_n, g_map_dup);
    chk2("coc home",   1, "goto Hlp_Story_Teleporter_TempleDon",   "custom word home (first wins)");
    chk2("tp homy",    0, "",                                       "unknown word homy (not fuzzy at 4)");
    chk2("fly camp",   1, "goto Hlp_Story_Teleporter_TempleDon",   "custom shell word fly = goto");
    chk2("fly harbour",1, "goto Hlp_Story_Teleporter_Harbour",     "custom shell word 2");
    chk2("give It_1H_Club", 0, "",                                  "real command give not shadowed");
    chk2("god",        0, "",                                       "real command god untouched");
    chk2("flyx camp",  1, "goto Hlp_Story_Teleporter_TempleDon",   "custom prefix in [teleport]");
    chk2("tianqi sunny", 1, "Weather Sunny_Full",                    "custom prefix in [weather]");
    chk2("snap2",      2, "OnDebugTakeSnapshot",                     "debug alias in [commands]");
    chk2("godx",       1, "god",                                     "command alias in [weather]");
    chk2("harbour",    1, "goto Hlp_Story_Teleporter_Harbour",       "bare place name");
    chk2("harbour town", 1, "goto Hlp_Story_Teleporter_Harbour",     "bare multi-word place");
    chk2("sunny",      1, "Weather Sunny_Full",                      "bare weather word");
    chk2("dupkey",     1, "god",                                     "cross-section: command beats weather");
    chk2("dupkey2",    2, "OnDebugTakeSnapshot",                     "cross-section: debug beats command");
    chk2("time 12",    0, "",                                       "real command time not shadowed by prefix");
    printf("\nmapfix tests: %d checked, %d failed\n", t2_checked, t2_fails);
    return t2_fails ? 1 : 0;
}
#endif
