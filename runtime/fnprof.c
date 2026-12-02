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
//   - 进入 SVC / 最外层 host 调用时先结算已运行的 Guest 时间，返回后恢复同一函数并
//     重新计时；外部调用（尤其是阻塞等待）的时间单独记入 SVC/host 桶，不算给任何函数。
// 每 60 个 Present 由 perf.c 打印 guest/SVC/host 总时间、最耗时的 SVC 立即数和耗时前
// 10 名的函数；不 SuspendThread、不分配内存。
//
// 注意：统计包含“上一次 fnprof_hit 的处理时间”之外的一切 Guest 执行；调用次数极多时
// profiler 自身的 rdtsc/哈希开销会摊进热点函数，读数时结合 entries 一起看。
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cfg.h"
#include "cpu.h"
#include "fnprof.h"
#include "host.h"
#include "kernel.h"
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
    uint64_t owner;    // 缓存：SVC 返回后应归属的 main/subsdk0 游戏调用者（每窗口重算一次）
} FnpSlot;

static FnpSlot fnp_tab[FNP_SETS][FNP_WAYS];
static volatile int fnp_busy;      // 汇总/清零期间让 fnprof_hit 直接返回
static int fnp_ready;              // fnp_hz 已校准
static uint64_t fnp_hz;            // 每秒的计数器刻度数（启动时用 QPC 校准）
static uint32_t fnp_target;        // XC3_FNPROF_THREAD：要采样的 Guest 线程句柄（0 = 主线程）
// SVC / 最外层 host 调用的时间桶：按 SVC 立即数分开，报告里打印前几名。
#define FNP_SVC_N 0x100
static uint64_t fnp_svc_ticks[FNP_SVC_N], fnp_svc_calls[FNP_SVC_N];
static uint64_t fnp_host_ticks;
static _Thread_local int fnp_is_main = -1;   // 本宿主线程是否 Guest 主线程（懒判断）
static _Thread_local uint64_t fnp_last_t, fnp_last_fn;
// SVC 与 host 的嵌套计数分开：一个长期不返回的 host 调用不能把 SVC 计时也吞掉。
static _Thread_local int fnp_svc_depth, fnp_host_depth;
static _Thread_local uint32_t fnp_svc_imm;   // SVC 立即数（& 0xFF）
static _Thread_local uint64_t fnp_svc_t0, fnp_svc_saved;
static _Thread_local uint64_t fnp_svc_owner;  // SVC 返回后真正应归属的游戏函数/返回地址
static _Thread_local uint64_t fnp_host_t0, fnp_host_saved;
static const char *volatile fnp_open_host_name;   // 主线程上仍未返回的最外层 host 调用（诊断）
static uint64_t fnp_open_host_t0;                 // 该调用进入时的 TSC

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
    s->caller = 0;
    s->owner = 0;
    __atomic_store_n(&s->addr, addr, __ATOMIC_RELAXED);
    return s;
}

// 本宿主线程是否要采样的线程：默认是 Guest 主线程（按 prof_main_tid 比较）；设置
// XC3_FNPROF_THREAD=<Guest 句柄> 时改为按句柄匹配（例如 0x100d 这个 Job worker）。
// 第一次调用时判断，之后只读 TLS。_Thread_local 保证每个宿主线程只判断一次。
static int fnp_attached;   // 已打印过“挂到目标线程”的日志（诊断用，允许并发重复一次）
static inline int fnp_on(void) {
    if (__builtin_expect(fnp_is_main < 0, 0)) {
        fnp_is_main = fnp_target ? (kern_current_handle() == fnp_target)
                                 : (plat_thread_id() == prof_main_tid);
        if (fnp_is_main && !__atomic_exchange_n(&fnp_attached, 1, __ATOMIC_RELAXED)) {
            if (fnp_target)
                rt_log("[fnprof] attached to guest thread %#x", (unsigned)fnp_target);
            else
                rt_log("[fnprof] attached to guest main thread tid %u", (unsigned)prof_main_tid);
        }
    }
    return fnp_is_main;
}

// 把“上一个函数入口（或上一次外部调用返回）到 now”的 Guest 执行时间结算给 last_fn。
// 单段最长按 20 ms 计：一个真正跑 60 ms 的叶子函数仍会以 20 ms 高居榜首；而宿主
// 调度/页错误造成的长停顿不会把某个无关函数抬到第一。
static void fnp_flush(uint64_t now) {
    uint64_t prev = fnp_last_fn;
    if (!prev) return;
    uint64_t dt = now - fnp_last_t;
    uint64_t cap = fnp_hz / 50ull + 1;
    if (dt > cap) dt = cap;
    if (dt) {
        FnpSlot *s = fnp_slot(prev, 1);
        if (s) s->ticks += dt;
    }
    fnp_last_fn = 0;
}

// 在已记录的函数起点表里找“不高于 addr 且最近”的函数。SVC 包装函数（sdk+0xfc560 等）
// 的下一个 FN_ENTER 往往在返回地址之后的某个函数里；有了它就能沿“函数 → 最近一次
// 进入时的 LR”这条链回溯到调用者。
static uint64_t fnp_fn_below(uint64_t addr) {
    uint64_t best = 0;
    for (int i = 0; i < FNP_SETS; i++)
        for (int w = 0; w < FNP_WAYS; w++) {
            uint64_t a = __atomic_load_n(&fnp_tab[i][w].addr, __ATOMIC_RELAXED);
            if (!a || a > addr || addr - a > 0x400000ull) continue;
            if (a > best) best = a;
        }
    return best;
}

// 从当前函数沿“最近一次进入时记录的 LR”向上回溯，返回第一个落在 main/subsdk0
// （Guest 地址 < sdk 基址 0x7002c00000）的返回地址。SVC 之后、下一个函数入口之前的
// 时间就是这段游戏代码在处理等待结果，应归给它，而不是归给 SVC 包装函数。
// 例：sdk+0xfc560（WaitForAddress 包装）→ WaitLightEventImpl+0x100 → main+<Job 等待函数>。
static uint64_t fnp_game_owner(uint64_t fn) {
    for (int depth = 0; depth < 8 && fn; depth++) {
        if (fn >= 0x7000000000ull && fn < 0x7002c00000ull) return fn;
        FnpSlot *s = fnp_slot(fn, 0);
        uint64_t ret = s ? s->caller : 0;
        if (!ret) return 0;
        if (ret >= 0x7000000000ull && ret < 0x7002c00000ull) return ret;
        fn = fnp_fn_below(ret);
    }
    return 0;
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
    const char *t = cfg_get("XC3_FNPROF_THREAD");
    if (t && *t) fnp_target = (uint32_t)strtoul(t, NULL, 0);
    g_fnprof = 1;
    rt_log("[fnprof] on: %s guest self-time per function, %.1f MHz counter (XC3_FNPROF)",
           fnp_target ? "worker-thread" : "main-thread", (double)fnp_hz / 1e6);
    if (fnp_target) rt_log("[fnprof] target guest thread %#x (XC3_FNPROF_THREAD)", (unsigned)fnp_target);
}

void fnprof_pause(int kind, uint32_t imm) {
    (void)kind;   // 只为 SVC 调用；host 调用走 fnprof_host_enter
    if (!fnp_on()) return;
    if (fnp_svc_depth++ != 0) return;   // SVC 内部再进 SVC：外层已经计时
    uint64_t now = fnp_now();
    fnp_svc_saved = fnp_last_fn;        // 进入 SVC 前正在执行的 Guest 函数
    // 若当前函数是 SVC 包装（在 sdk 模块里），回溯到调用它的 main/subsdk0 游戏函数；
    // SVC 返回后的处理时间归给这个游戏函数，而不是 "svc #0x34; ret" 包装。
    // 回溯会扫描整张函数表，因此只在每个函数第一次进入 SVC 时做一次，结果缓存在
    // slot->owner。否则 worker 每帧上千次 SVC 会被这些扫描拖死（2026-12-02 实机连续
    // 三次卡在加载阶段的根因）。
    fnp_svc_owner = 0;
    FnpSlot *cur = fnp_last_fn ? fnp_slot(fnp_last_fn, 0) : NULL;
    if (cur) {
        if (!cur->owner) cur->owner = fnp_game_owner(fnp_last_fn);
        fnp_svc_owner = cur->owner;
    } else if (fnp_last_fn >= 0x7000000000ull && fnp_last_fn < 0x7002c00000ull) {
        fnp_svc_owner = fnp_last_fn;   // 直接由游戏代码发起的 SVC（没有包装函数）
    }
    fnp_flush(now);                     // 先结算进入前的 Guest 自耗时
    fnp_svc_imm = imm & (FNP_SVC_N - 1);
    fnp_svc_t0 = now;
}

void fnprof_resume(int kind) {
    (void)kind;
    if (!fnp_on()) return;
    if (fnp_svc_depth <= 0) return;
    if (--fnp_svc_depth != 0) return;
    uint64_t now = fnp_now();
    fnp_svc_ticks[fnp_svc_imm] += now - fnp_svc_t0;
    fnp_svc_calls[fnp_svc_imm]++;
    // SVC 返回后仍在该 Guest 函数里继续执行：恢复计时，但把起点移到返回时刻，
    // SVC 的等待/处理时间不会被算进 Guest 自耗时。若找到了 main/subsdk0 的调用者，
    // 就把后续处理时间归给它（游戏侧的 Job 等待/收尾代码）。
    uint64_t resume_fn = fnp_svc_owner ? fnp_svc_owner : fnp_svc_saved;
    if (resume_fn) {
        fnp_last_fn = resume_fn;
        fnp_last_t = now;
    }
    fnp_svc_saved = 0;
    fnp_svc_owner = 0;
}

void fnprof_host_enter(const char *name) {
    if (!fnp_on()) return;
    if (fnp_host_depth++ != 0) return;   // 嵌套 host 调用：外层已经计时
    uint64_t now = fnp_now();
    fnp_host_saved = fnp_last_fn;
    fnp_flush(now);
    fnp_host_t0 = now;
    fnp_open_host_t0 = kern_now_ns();   // 报告在另一个线程上读，用跨线程一致的 QPC
    __atomic_store_n(&fnp_open_host_name, name, __ATOMIC_RELAXED);
}

void fnprof_host_leave(void) {
    if (!fnp_on()) return;
    if (fnp_host_depth <= 0) return;
    if (--fnp_host_depth != 0) return;
    uint64_t now = fnp_now();
    fnp_host_ticks += now - fnp_host_t0;
    if (fnp_host_saved) {
        fnp_last_fn = fnp_host_saved;
        fnp_last_t = now;
    }
    fnp_host_saved = 0;
    __atomic_store_n(&fnp_open_host_name, NULL, __ATOMIC_RELAXED);
}

void fnprof_hit(uint64_t addr, uint64_t lr, uint64_t x0) {
    if (__builtin_expect(__atomic_load_n(&fnp_busy, __ATOMIC_RELAXED), 0)) return;
    if (!fnp_on()) return;   // 只统计选中的线程（默认 Guest 主线程 0x1001）
    // 《健身环大冒险》诊断：3D 教程场景里主线程每帧有两次调用被记在
    // main+0x467a60（0x7000467a60，成员函数指针分发 thunk）上，每次约 17 ms，但真正
    // 尾调用的目标没有 FN_ENTER。这里从对象 x0+0x20 读出 {fn, adj} 并打印：
    //   - fn 落在 0x7000xxxxxx：Guest 模块内的函数（其 FN_ENTER 缺失，需要再查生成代码）；
    //   - fn >= RT_HOSTFN_BASE：目标是一个 host 函数（rt_dispatch 进入 hostfn_entry，
    //     fnprof 的 host 计时因为 nnMain observer 把深度钉在 1 而没有结算）。
    // 只对这个固定 thunk 生效（每帧 2 次），其它函数入口只多一条比较。
    if (__builtin_expect(addr == 0x7000467a60ull, 0)) {
        uint64_t p = x0 + 0x20;
        if (plat_mem_readable(p, 16)) {
            uint64_t fn = 0, adj = 0;
            memcpy(&fn, (const void *)(uintptr_t)p, 8);
            memcpy(&adj, (const void *)(uintptr_t)(p + 8), 8);
            // 与 thunk 的 ARM64 序列一致：adj 最低位为 1 表示虚函数（fn 是 vtable 偏移），
            // 否则 fn 就是直接函数地址、this += adj/2。
            uint64_t target = fn;
            const char *kind = "direct";
            if (adj & 1) {
                kind = "virtual";
                uint64_t base = 0, self, vt = 0;
                if (plat_mem_readable(x0 + 8, 8)) {
                    memcpy(&base, (const void *)(uintptr_t)(x0 + 8), 8);
                    self = base + (uint64_t)((int64_t)adj >> 1);
                    if (plat_mem_readable(self, 8)) memcpy(&vt, (const void *)(uintptr_t)self, 8);
                    if (vt && plat_mem_readable(vt + fn, 8))
                        memcpy(&target, (const void *)(uintptr_t)(vt + fn), 8);
                }
            }
            static volatile int32_t thunk_logs;
            if (plat_xadd32(&thunk_logs, 1) < 16)
                rt_log("[fnprof] thunk 467a60 %s target=%#llx (fn=%#llx adj=%#llx x0=%#llx)", kind,
                       (unsigned long long)target, (unsigned long long)fn, (unsigned long long)adj,
                       (unsigned long long)x0);
        }
    }
    uint64_t now = fnp_now();
    fnp_flush(now);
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
    // 外部调用（SVC / host）的时间桶：本窗口内最耗时的几个 SVC 立即数。
    enum { SVC_TOP = 5 };
    struct SvcTop {
        uint32_t imm;
        uint64_t ticks, calls;
    } stop[SVC_TOP];
    memset(stop, 0, sizeof stop);
    uint64_t svc_total = 0, svc_calls = 0;
    for (int i = 0; i < FNP_SVC_N; i++) {
        if (!fnp_svc_ticks[i]) continue;
        svc_total += fnp_svc_ticks[i];
        svc_calls += fnp_svc_calls[i];
        for (int k = 0; k < SVC_TOP; k++) {
            if (fnp_svc_ticks[i] > stop[k].ticks) {
                memmove(&stop[k + 1], &stop[k], (SVC_TOP - 1 - k) * sizeof stop[0]);
                stop[k].imm = (uint32_t)i;
                stop[k].ticks = fnp_svc_ticks[i];
                stop[k].calls = fnp_svc_calls[i];
                break;
            }
        }
    }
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
    double svc_ms = (double)svc_total * 1e3 / (double)fnp_hz;
    double host_ms = (double)fnp_host_ticks * 1e3 / (double)fnp_hz;
    char who[40];
    if (fnp_target) snprintf(who, sizeof who, "thread %#x", (unsigned)fnp_target);
    else snprintf(who, sizeof who, "main");
    rt_log("[fnprof] frame %llu: %s window %.1f ms: guest %.1f ms (%.1f%%), SVC %.1f ms (%llu calls), host %.1f ms",
           (unsigned long long)frame, who, span_ms, total_ms, span_ms > 0 ? 100.0 * total_ms / span_ms : 0.0, svc_ms,
           (unsigned long long)svc_calls, host_ms);
    for (int k = 0; k < SVC_TOP && stop[k].ticks; k++)
        rt_log("  svc %#04x: %.1f ms, %llu calls", stop[k].imm, (double)stop[k].ticks * 1e3 / (double)fnp_hz,
               (unsigned long long)stop[k].calls);
    // 诊断：目标线程如果在报告时刻仍在一个 host 调用里，把函数名和已经持续的时间打出来。
    // 这能直接抓住“某个宿主调用整帧/整段都不返回”的情况（主线程的 nnMain 观察者就是一例）。
    const char *host_open = __atomic_load_n(&fnp_open_host_name, __ATOMIC_RELAXED);
    if (host_open)
        rt_log("  host call still open on %s: %.1f ms in %s", who,
               (double)(kern_now_ns() - fnp_open_host_t0) / 1e6, host_open);
    for (int k = 0; k < TOPN && top[k].addr; k++) {
        char d[128], c[160];
        ldr_describe(top[k].addr, d, sizeof d);
        ldr_describe(top[k].caller, c, sizeof c);
        double ms = (double)top[k].ticks * 1e3 / (double)fnp_hz;
        rt_log("  %8.2f ms %5.1f%% %10llu entries  %s  <- %s", ms, span_ms > 0 ? 100.0 * ms / span_ms : 0.0,
               (unsigned long long)top[k].entries, d, top[k].caller ? c : "?");
    }
    memset(fnp_tab, 0, sizeof fnp_tab);
    memset(fnp_svc_ticks, 0, sizeof fnp_svc_ticks);
    memset(fnp_svc_calls, 0, sizeof fnp_svc_calls);
    fnp_host_ticks = 0;
    __atomic_store_n(&fnp_busy, 0, __ATOMIC_RELAXED);
}
