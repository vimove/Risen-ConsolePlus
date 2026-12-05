/* rcp_bus_v2.h -- Risen plugin bus v2 (shared by RCP / AVS; layout is frozen)
 *
 * Purpose: the two plugins recognise each other inside the running game process,
 * without checking files in bin\ (renaming the asi keeps working).
 *
 * v1 -> v2 (2026-11-17): one field appended to the end of RcpSlotV1 -- `frame`,
 * the rendered-frame counter written by the plugin that hooks the render thread
 * (AVS). RCP reads it to detect "the picture stopped" instead of "the window
 * stopped answering", which is what a nested message-pumping wait loop looks
 * like (game frozen, window still responding). Nothing else changed: same
 * magic/version/size checks, same claim/beat/act semantics.
 * Old v1 builds map a different name (Local\RisenPlugins.v1) and a different
 * magic, so v1 and v2 never share memory and never fight.
 *
 * Red lines (unchanged from v1):
 *   1) no pointers / function pointers inside the struct (shared memory + code
 *      pointer = code injection hole)
 *   2) POD reads/writes only, no locks (single writer, x64 64-bit aligned access)
 *   3) fields may only be appended; any layout change bumps the version AND the
 *      name (.v3)
 */

#ifndef RCP_BUS_V2_H
#define RCP_BUS_V2_H

#include <windows.h>

#define RCP_BUS_NAME   "Local\\RisenPlugins.v2"
#define RCP_BUS_MAGIC  0x32425550u   /* 'P','U','B','2' */
#define RCP_BUS_VER    2u
#define RCP_BUS_SLOTS  2

#define RCP_ID_RCP     1u            /* 槽位 = id-1 */
#define RCP_ID_AVS     2u

#define RCP_CAP_CRASH  0x01u         /* 会写崩溃日志 */
#define RCP_CAP_HANG   0x02u         /* 有卡死看门狗 */
#define RCP_CAP_CONSOLE 0x04u        /* 控制台开关 */
#define RCP_CAP_SUB    0x08u         /* 头顶字幕 */

#define RCP_ACT_LEN    48
#define RCP_NAME_LEN   64

typedef struct RcpSlotV1 {
    volatile unsigned int  used;       /* 0=绌?1=鍗犵敤 */
    unsigned int  id;                  /* RCP_ID_* */
    unsigned int  ver;                 /* 总线协议版本，非插件版本 */
    unsigned int  pid;
    unsigned int  caps;                /* RCP_CAP_* */
    unsigned int  prio;                /* 宕╂簝褰掑睘浼樺厛绾э紝鏁板瓧灏忕殑璐熻矗鍐?*/
    unsigned int  act_seq;
    volatile unsigned long long beat;  /* GetTickCount64()锛?50ms 涓€娆?*/
    char          act[RCP_ACT_LEN];    /* 褰撳墠鍦ㄥ仛浠€涔堬紝濡?"say_svm" */
    char          name[RCP_NAME_LEN];  /* 自报插件名 */
    char          file[RCP_NAME_LEN];  /* 自报 asi 文件名 */
    unsigned long long base;           /* 自模块基址 */
    unsigned long long size;           /* 自模块大小，0=未知 */
    char          pver[16];            /* 自报插件版本，如 "v3.4" */
    /* v2: rendered-frame counter. Only the plugin that actually hooks the render
       thread writes it (AVS does, once per OnBeginFrame). 0 = no frame source, so
       peers have to fall back to the v3.4 "window not responding" criteria.
       Written with a plain 64-bit store, read with a plain 64-bit load. */
    volatile unsigned long long frame;
} RcpSlotV1;

typedef struct RcpBusV1 {
    unsigned int  magic;
    unsigned int  ver;
    unsigned int  size;                /* sizeof(RcpBusV1)；对不上就停用总线 */
    unsigned int  nslots;
    volatile unsigned int crash_owner; /* 0=鏃犱汉, RCP_ID_* = 璋佸湪鍐?*/
    unsigned int  reserved;
    RcpSlotV1     slot[RCP_BUS_SLOTS]; /* slot[0]=RCP, slot[1]=AVS */
    volatile unsigned int req;         /* 预留：最小邮箱（v1 未使用） */
    unsigned int  req_arg;
    volatile unsigned int ack;
} RcpBusV1;

static RcpBusV1* g_rcpBus    = NULL;
static HANDLE    g_rcpBusMap = NULL;

/* 头文件里全是 static，两个插件各用各的子集；标上 unused 免得没用到的那些报错 */
#if defined(__GNUC__)
#  define RCP_BUS_UNUSED __attribute__((unused))
#else
#  define RCP_BUS_UNUSED
#endif

/* 从 PE 头算镜像大小，避免为了一个尺寸去依赖 psapi.dll */
static RCP_BUS_UNUSED unsigned long long rcpBusImageSize(HMODULE hm)
{
    unsigned char* p = (unsigned char*)hm;
    unsigned char* nt;
    unsigned short nsec, optsz;
    unsigned char* sec;
    unsigned int i, end = 0;

    if (!p || p[0] != 'M' || p[1] != 'Z') return 0;
    nt = p + *(unsigned int*)(p + 0x3C);
    if (*(unsigned int*)nt != 0x00004550u) return 0;      /* 'PE\0\0' */
    nsec  = *(unsigned short*)(nt + 6);
    optsz = *(unsigned short*)(nt + 20);
    sec   = nt + 24 + optsz;
    for (i = 0; i < nsec; i++) {
        unsigned int vsz = *(unsigned int*)(sec + i * 40 + 8);
        unsigned int va  = *(unsigned int*)(sec + i * 40 + 12);
        if (va + vsz > end) end = va + vsz;
    }
    return (unsigned long long)end;
}

/* 打开/创建总线并登记自己。1=成功，0=没有总线（插件照常工作，只是不联动）。 */
static RCP_BUS_UNUSED int rcpBusOpen(unsigned id, const char* pver, const char* name, const char* file,
                      unsigned caps, unsigned prio)
{
    RcpSlotV1* s;
    int existing = 1;

    if (g_rcpBus) return 1;
    if (id < 1 || id > RCP_BUS_SLOTS) return 0;
    g_rcpBusMap = CreateFileMappingA(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, 0,
                                     (DWORD)sizeof(RcpBusV1), RCP_BUS_NAME);
    if (!g_rcpBusMap) return 0;
    if (GetLastError() != ERROR_ALREADY_EXISTS) existing = 0;
    g_rcpBus = (RcpBusV1*)MapViewOfFile(g_rcpBusMap, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(RcpBusV1));
    if (!g_rcpBus) { CloseHandle(g_rcpBusMap); g_rcpBusMap = NULL; return 0; }

    if (!existing) {
        unsigned int i;
        for (i = 0; i < sizeof(RcpBusV1); i++) ((unsigned char*)g_rcpBus)[i] = 0;
        g_rcpBus->magic  = RCP_BUS_MAGIC;
        g_rcpBus->ver    = RCP_BUS_VER;
        g_rcpBus->size   = (unsigned int)sizeof(RcpBusV1);
        g_rcpBus->nslots = RCP_BUS_SLOTS;
    } else {
        /* 两个插件几乎同时启动时，先创建的那个可能还没写完头部：等它一下（≤200ms） */
        int tries = 0;
        while ((g_rcpBus->magic != RCP_BUS_MAGIC || g_rcpBus->ver != RCP_BUS_VER ||
                g_rcpBus->size != (unsigned int)sizeof(RcpBusV1)) && tries++ < 20)
            Sleep(10);
        if (g_rcpBus->magic != RCP_BUS_MAGIC || g_rcpBus->ver != RCP_BUS_VER ||
            g_rcpBus->size != (unsigned int)sizeof(RcpBusV1)) {
            UnmapViewOfFile(g_rcpBus); g_rcpBus = NULL;
            CloseHandle(g_rcpBusMap);  g_rcpBusMap = NULL;
            return 0;                          /* 同名被别人占了 / 版本不同：安静退场 */
        }
    }

    s = &g_rcpBus->slot[id - 1];
    s->used = 0;                               /* 先落 used=0，再写身份，避免对端读到半截 */
    s->id   = id;
    s->ver  = RCP_BUS_VER;
    s->pid  = GetCurrentProcessId();
    s->caps = caps;
    s->prio = prio;
    s->act_seq = 0;
    s->act[0]  = 0;
    lstrcpynA(s->name, name ? name : "?", RCP_NAME_LEN);
    lstrcpynA(s->file, file ? file : "?", RCP_NAME_LEN);
    lstrcpynA(s->pver, pver ? pver : "?", sizeof(s->pver));
    {
        HMODULE hm = NULL;
        if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                   GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               (LPCSTR)(void*)&rcpBusOpen, &hm) && hm) {
            s->base = (unsigned long long)(DWORD_PTR)hm;
            s->size = rcpBusImageSize(hm);
        }
    }
    s->beat = GetTickCount64();
    s->used = 1;
    return 1;
}

static RCP_BUS_UNUSED void rcpBusBeat(unsigned id)
{
    if (g_rcpBus && id >= 1 && id <= RCP_BUS_SLOTS)
        g_rcpBus->slot[id - 1].beat = GetTickCount64();
}

static RCP_BUS_UNUSED void rcpBusAct(unsigned id, const char* s)
{
    RcpSlotV1* sl;
    int i;

    if (!g_rcpBus || id < 1 || id > RCP_BUS_SLOTS) return;
    sl = &g_rcpBus->slot[id - 1];
    for (i = 0; i < RCP_ACT_LEN - 1 && s && s[i]; i++) sl->act[i] = s[i];
    sl->act[i] = 0;
    sl->act_seq++;
}

/* 对端槽位；不在线（未登记或心跳过期）返回 NULL。 */
/* v2: set the rendered-frame counter (called once per frame on the render thread). */
static RCP_BUS_UNUSED void rcpBusFrame(unsigned id, unsigned long long n)
{
    if (g_rcpBus && id >= 1 && id <= RCP_BUS_SLOTS)
        g_rcpBus->slot[id - 1].frame = n;
}

static RCP_BUS_UNUSED RcpSlotV1* rcpBusPeer(unsigned id, unsigned fresh_ms)
{
    unsigned other = (id == RCP_ID_RCP) ? RCP_ID_AVS : RCP_ID_RCP;
    RcpSlotV1* sl;

    if (!g_rcpBus || id < 1 || id > RCP_BUS_SLOTS) return NULL;
    sl = &g_rcpBus->slot[other - 1];
    if (!sl->used) return NULL;
    if (GetTickCount64() - sl->beat > (unsigned long long)fresh_ms) return NULL;
    return sl;
}

/* 崩溃归属：谁先抢到 crash_owner 谁写。1=该我写；0=让给对方（对方已在写）。 */
static RCP_BUS_UNUSED int rcpBusClaim(unsigned id)
{
    unsigned prev;

    if (!g_rcpBus) return 1;                   /* 娌℃€荤嚎锛氳嚜宸卞啓 */
    prev = (unsigned)InterlockedCompareExchange((LONG*)&g_rcpBus->crash_owner, (LONG)id, 0);
    return (prev == 0 || prev == id) ? 1 : 0;
}

static RCP_BUS_UNUSED void rcpBusClose(void)
{
    if (g_rcpBus)    { UnmapViewOfFile(g_rcpBus); g_rcpBus = NULL; }
    if (g_rcpBusMap) { CloseHandle(g_rcpBusMap);  g_rcpBusMap = NULL; }
}

#endif /* RCP_BUS_V2_H */
