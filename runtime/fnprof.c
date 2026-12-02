// 《健身环大冒险》适配：低开销的 Guest 函数“自耗时”统计（XC3_FNPROF=1）。
//
// 背景（2026-12-02 实机）：3D 主菜单下主线程 0x1001 每帧约 60 ms 的 CPU 全部花在 Guest
// 生成代码里（sched: main run 89–91%, cpu 61–63%）；XC3_PROFILE 的 1 ms SuspendThread
// 采样会明显扰动 Job/呈现线程的同步节奏，把“CPU 忙”推成“等事件”，不能用于定位热点。
//
// 生成的每个 f_7000... 函数入口都有 FN_ENTER(addr)；g_fnprof 为 0 时只有一条可预测分支。
// 打开后，本文件在主线程上记录“相邻两次函数入口之间的 TSC 间隔”，并归到上一次进入的
// 函数。没有返回钩子，所以调用者/被调用者之间的归属是近似的：
//   - 不调用其它生成函数的叶子函数：整段执行时间归它（正是要找的热点）；
//   - 调用其它函数时：调用前的时间归调用者（近似自耗时），被调函数执行期间归被调者；
//   - 进入 SVC 时（rt_svc 调用 fnprof_pause）清空“上一函数”，等待时间不算给任何函数。
// 每 60 个 Present 由 perf.c 打印耗时前 10 名，不 SuspendThread、不分配内存。
//
// 注意：统计包含“上一次 fnprof_hit 的处理时间”之外的一切 Guest 执行；调用次数极多时
// profiler 自身的 rdtsc/哈希开销会摊进热点函数，读数时结合 entries 一起看。
#include <stdio.h>
#include <string.h>

#include "cfg.h"
#include "cpu.h"
#include "fnprof.h"
#include "host.h"
#include "prof.h"
#include "platform/platform.h"

extern volatile int g_fnprof;   // 定义在 main.c；FN_ENTER 在生成代码里检查它

// 4 路组相联：热函数不会因为一次哈希冲突被冷函数立刻挤掉。
#define FNP_SETS (1u << 13)
#define FNP_WAYS 4
typedef struct {
    uint64_t addr;     // Guest 函数起始地址（生成代码里的 f_7000...）
    uint64_t ticks;    // 归到该函数的 TSC 计数（只由主线程累加）
    uint64_t entries;  // 进入该函数的次数
    uint64_t caller;   // 最近一次进入时的 LR（Guest 返回地址，用于打印调用者）
} FnpSlot;

static FnpSlot fnp_tab[FNP_SETS][FNP_WAYS];
static volatile int fnp_busy;      // 汇总/清零期间让 fnprof_hit 直接返回
static int fnp_ready;              // fnp_hz 已校准
static uint64_t fnp_hz;            // 每秒的计数器刻度数（启动时用 QPC 校准）
static _Thread_local int fnp_is_main = -1;   // 本宿主线程是否 Guest 主线程（懒判断）
static _Thread_local uint64_t fnp_last_t, fnp_last_fn;

// 优先用 TSC：rdtsc 比 QPC 便宜得多。非 x86 平台退化为纳秒时钟。
#if defined(__x86_64__) || defined(__i386__)
static inline uint64_t fnp_now(void) { return __builtin_ia32_rdtsc(); }
#else
static inline uint64_t fnp_now(void) { return kern_now_ns(); }
#endif

static inline uint32_t fnp_set(uint64_t addr) {
    return (uint32_t)((addr * 0x9E3779B97F4A7C15ull) >> (64 - 13));
}

// 查找/创建 addr 的槽位。create=0 只查找；create=1 时若组内没有该地址，覆盖最冷的
// 一路（ticks + entries 加权）。热点函数因此能稳定留在自己的组里。
static FnpSlot *fnp_slot(uint64_t addr, int create) {
    FnpSlot *set = fnp_tab[fnp_set(addr)];
    for (int w = 0; w < FNP_WAYS; w++)
        if (__atomic_load_n(&set[w].addr, __ATOMIC_RELAXED) == addr) return &set[w];
    if (!create) return NULL;
    int victim = 0;
    for (int w = 1; w < FNP_WAYS; w++) {
        uint64_t a = set[w].ticks + set[w].entries * 1000;
        uint64_t b = set[victim].ticks + set[victim].entries * 1000;
        if (a < b) victim = w;
    }
    FnpSlot *s = &set[victim];
    s->ticks = 0;
    s->entries = 0;
    __atomic_store_n(&s->addr, addr, __ATOMIC_RELAXED);
    return s;
}

void fnprof_init(void) {
    const char *e = cfg_get("XC3_FNPROF");
    if (!e || !*e || !strcmp(e, "0")) return;
    // 用 QPC 校准计数器频率：启动阶段还没有其它 Guest 线程，2 ms 的自旋没有副作用。
    uint64_t n0 = kern_now_ns(), t0 = fnp_now();
    while (kern_now_ns() - n0 < 2000000ull) {
    }
    uint64_t n1 = kern_now_ns(), t1 = fnp_now();
    uint64_t dt = t1 - t0, dn = n1 - n0;
    fnp_hz = dt && dn ? dt * 1000000000ull / dn : 1000000000ull;
    fnp_ready = 1;
    g_fnprof = 1;
    rt_log("[fnprof] on: main-thread guest self-time per function, %.1f MHz counter (XC3_FNPROF)",
           (double)fnp_hz / 1e6);
}

void fnprof_pause(void) {
    // 进入 SVC：上一段 Guest 执行到此为止；SVC 里的等待/阻塞不算给任何函数。
    fnp_last_fn = 0;
}

void fnprof_hit(uint64_t addr, uint64_t lr, uint64_t x0) {
    (void)x0;
    if (__builtin_expect(__atomic_load_n(&fnp_busy, __ATOMIC_RELAXED), 0)) return;
    if (__builtin_expect(fnp_is_main < 0, 0)) fnp_is_main = plat_thread_id() == prof_main_tid;
    if (!fnp_is_main) return;   // 只统计 Guest 主线程 0x1001
    uint64_t now = fnp_now();
    uint64_t prev = fnp_last_fn;
    if (prev) {
        uint64_t dt = now - fnp_last_t;
        // 单段最长按 20 ms 计：一个真正跑 60 ms 的叶子函数仍会以 20 ms 高居榜首；
        // 而宿主调度/页错误造成的长停顿不会把某个无关函数抬到第一。SVC 内的等待
        // 已由 fnprof_pause 清掉，主线程的 host 调用接近 0，因此这里只需防外部停顿。
        uint64_t cap = fnp_hz / 50ull + 1;
        if (dt > cap) dt = cap;
        if (dt) {
            FnpSlot *s = fnp_slot(prev, 1);
            if (s) s->ticks += dt;
        }
    }
    FnpSlot *s = fnp_slot(addr, 1);
    if (s) {
        s->entries++;
        s->caller = lr;   // 只用于报告里打印“谁调用它”，允许被后续调用覆盖
    }
    fnp_last_fn = addr;
    // 在统计更新之后再取时间：本函数（profiler）自身的开销不算进下一个间隔。
    fnp_last_t = fnp_now();
}

void fnprof_report(uint64_t frame, uint64_t span_ns) {
    if (!fnp_ready || !span_ns) return;
    __atomic_store_n(&fnp_busy, 1, __ATOMIC_RELAXED);
    enum { TOPN = 10 };
    struct Top {
        uint64_t addr, ticks, entries, caller;
    } top[TOPN];
    memset(top, 0, sizeof top);
    uint64_t total = 0;
    for (int i = 0; i < FNP_SETS; i++)
        for (int w = 0; w < FNP_WAYS; w++) {
            FnpSlot *s = &fnp_tab[i][w];
            uint64_t a = __atomic_load_n(&s->addr, __ATOMIC_RELAXED);
            if (!a || !s->ticks) continue;
            total += s->ticks;
            for (int k = 0; k < TOPN; k++) {
                if (s->ticks > top[k].ticks) {
                    memmove(&top[k + 1], &top[k], (TOPN - 1 - k) * sizeof top[0]);
                    top[k].addr = a;
                    top[k].ticks = s->ticks;
                    top[k].entries = s->entries;
                    top[k].caller = s->caller;
                    break;
                }
            }
        }
    double span_ms = (double)span_ns / 1e6;
    double total_ms = (double)total * 1e3 / (double)fnp_hz;
    rt_log("[fnprof] frame %llu: main guest self-time %.1f ms of %.1f ms window (%.1f%%), top functions:",
           (unsigned long long)frame, total_ms, span_ms, span_ms > 0 ? 100.0 * total_ms / span_ms : 0.0);
    for (int k = 0; k < TOPN && top[k].addr; k++) {
        char d[128], c[160];
        ldr_describe(top[k].addr, d, sizeof d);
        ldr_describe(top[k].caller, c, sizeof c);
        double ms = (double)top[k].ticks * 1e3 / (double)fnp_hz;
        rt_log("  %8.2f ms %5.1f%% %10llu entries  %s  <- %s", ms, span_ms > 0 ? 100.0 * ms / span_ms : 0.0,
               (unsigned long long)top[k].entries, d, top[k].caller ? c : "?");
    }
    memset(fnp_tab, 0, sizeof fnp_tab);
    __atomic_store_n(&fnp_busy, 0, __ATOMIC_RELAXED);
}
