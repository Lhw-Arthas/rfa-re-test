// Adapted from LAS Recomp runtime/hle.h and runtime/dispatch.c @ da35b83 (MIT, Copyright (c) 2026 Peiikai).
// Host functions at synthetic guest addresses: the HOST_OVERRIDE / HOST_OBSERVER
// linker tables, the registry behind them, and the calls between host and guest (rt_call, rt_original).
//
// Every registered function dispatches through hostfn_entry, which counts the call, traces the first one
// (XC3_TRACE=host) and tail-calls the real function. The registry is fixed by hostfn_seal, which builds the dispatch
// table; guest threads start after that, so lookups need no lock.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "host.h"
#include "fnprof.h"
#include "platform/platform.h"   // plat_thread_id: 《健身环大冒险》perf 归因按 host 线程区分统计槽位

#define MAX_HOSTFN 4096   // dispatch.c holds HOST_CAP / 2 host functions
#define MAX_ADDED 64

#ifdef _WIN32
// PE/COFF: the linker sorts .ovr$a < .ovr$m (entries, host.h) < .ovr$z by the text after '$'.
__attribute__((section(".ovr$a"), used)) static const RtHostEntry ovr_start[1];
__attribute__((section(".ovr$z"), used)) static const RtHostEntry ovr_stop[1];
__attribute__((section(".obs$a"), used)) static const RtHostEntry obs_start[1];
__attribute__((section(".obs$z"), used)) static const RtHostEntry obs_stop[1];
#else
// ELF: the linker defines __start_<section> and __stop_<section> around a section named like a C identifier. Weak: a
// build without observers has no such section, and both bounds are then NULL.
extern const RtHostEntry __start_xc3_ovr[] __attribute__((weak)), __stop_xc3_ovr[] __attribute__((weak));
extern const RtHostEntry __start_xc3_obs[] __attribute__((weak)), __stop_xc3_obs[] __attribute__((weak));
#define ovr_start __start_xc3_ovr
#define ovr_stop __stop_xc3_ovr
#define obs_start __start_xc3_obs
#define obs_stop __stop_xc3_obs
#endif

typedef struct {
    const char *name;
    GuestFn fn;
    uint64_t original;   // observers: the guest definition rt_original calls
    uint64_t calls;
    int blocking;        // runs with the virtual core given up (hostfn_blocking)
    // 《健身环大冒险》perf 归因（XC3_TRACE=perf）：按注册名预先分好类别；occ_ns 是本窗口内
    // “最外层调用”的累计墙钟纳秒，由 hostfn_occ_report 每 60 帧读取并清零。
    int8_t occ_cat;      // host.h 的 PERF_OCC_*
    uint64_t occ_ns;
    // 《健身环大冒险》诊断（XC3_FNPROF）：主线程在 nnMain observer 内部（host 深度 1）
    // 调用该 host 函数的累计墙钟纳秒。occ_ns 只统计“最外层”调用，而主线程的整个生命
    // 周期都在 nnMain observer 里（深度永远 >= 1），所以主线程发起的 host 调用在
    // occ_ns 里全部不可见；这些耗时会被 fnprof 归到最后一个 Guest 函数上。这个字段
    // 单独记录它们，由 hostfn_occ_report 每 60 帧打印一行，用来定位 3D 教程场景里
    // 每帧 30+ ms 的真实 host 调用。
    uint64_t nested_ns;
} Slot;
static Slot slots[MAX_HOSTFN];
static int nslots;
static RtHostEntry added[MAX_ADDED];
static int nadded;
static int sealed;

static GuestFn table_find(const RtHostEntry *start, const RtHostEntry *stop, const char *name) {
    __asm__("" : "+r"(start), "+r"(stop));   // separate objects: keep the compiler from reasoning about them
    for (const RtHostEntry *p = start; p < stop; p++)
        if (p->name && !strcmp(p->name, name)) return p->fn;
    return NULL;
}

GuestFn hostfn_override(const char *name) {
    for (int i = 0; i < nadded; i++)
        if (!strcmp(added[i].name, name)) return added[i].fn;
    return table_find(ovr_start, ovr_stop, name);
}

GuestFn hostfn_observer(const char *name) { return table_find(obs_start, obs_stop, name); }

// Linked HOST_OVERRIDE / HOST_OBSERVER entries (the loader reports how many it installed).
int hostfn_table_size(int observers) {
    const RtHostEntry *p = observers ? obs_start : ovr_start, *e = observers ? obs_stop : ovr_stop;
    __asm__("" : "+r"(p), "+r"(e));
    int n = 0;
    for (; p < e; p++) n += p->name != NULL;
    return n;
}

const char *hostfn_table_name(int observers, int i) {
    const RtHostEntry *p = observers ? obs_start : ovr_start, *e = observers ? obs_stop : ovr_stop;
    __asm__("" : "+r"(p), "+r"(e));
    for (; p < e; p++)
        if (p->name && i-- == 0) return p->name;
    return NULL;
}

void hostfn_add_override(const char *name, GuestFn fn) {
    if (ldr_count()) rt_fatal("hostfn_add_override(%s) after ldr_load", name);
    if (nadded == MAX_ADDED) rt_fatal("hostfn_add_override: more than %d", MAX_ADDED);
    added[nadded++] = (RtHostEntry){name, fn};
}

static void hostfn_entry(Cpu *c);

static uint64_t slot_addr(int i) { return RT_HOSTFN_BASE + 16ull * (uint64_t)i; }

// 《健身环大冒险》perf 归因：按注册名给 host 函数分类（只在注册时算一次）。
// NVN 的录制/提交/等待/上屏各成一类，其它（内存池、纹理、音频、文件、memcpy 覆盖……）
// 归为 other；内核 SVC 不经过这里，在 svc.c 里单独计为 PERF_OCC_OS。
static int8_t occ_category(const char *name) {
    if (!strncmp(name, "nvn:", 4)) {
        const char *n = name + 4;
        if (!strncmp(n, "nvnCommandBuffer", 16)) return PERF_OCC_NVN_REC;   // 录制命令（写 op 流）
        if (!strcmp(n, "nvnQueueSubmitCommands")) return PERF_OCC_NVN_SUBMIT;
        if (!strcmp(n, "nvnSyncWait") || !strcmp(n, "nvnWindowAcquireTexture") ||
            !strcmp(n, "nvnQueueAcquireTexture"))
            return PERF_OCC_NVN_WAIT;
        if (!strcmp(n, "nvnQueuePresentTexture") || !strcmp(n, "nvnWindowPresentTexture"))
            return PERF_OCC_NVN_PRESENT;
        return PERF_OCC_HOST_OTHER;
    }
    return PERF_OCC_HOST_OTHER;
}

uint64_t hostfn_register(const char *name, GuestFn fn) {
    if (sealed) rt_fatal("hostfn_register(%s) after hostfn_seal", name);
    if (!name || !fn) rt_fatal("hostfn_register: empty entry");
    for (int i = 0; i < nslots; i++)
        if (slots[i].fn == fn && !strcmp(slots[i].name, name)) return slot_addr(i);
    if (nslots == MAX_HOSTFN) rt_fatal("hostfn_register: more than %d host functions", MAX_HOSTFN);
    uint64_t a = slot_addr(nslots);
    if (a >= RT_RET_HOST) rt_fatal("hostfn_register: host-function window full");
    slots[nslots] = (Slot){.name = name, .fn = fn, .blocking = !strncmp(name, "_ZN2nn2fs", 9),
                           .occ_cat = occ_category(name)};
    rt_register_host(a, hostfn_entry);
    nslots++;
    return a;
}

// Loader: an observer slot and the guest definition it wraps.
uint64_t hostfn_register_observer(const char *name, GuestFn fn, uint64_t original) {
    uint64_t a = hostfn_register(name, fn);
    slots[(a - RT_HOSTFN_BASE) >> 4].original = original;
    return a;
}

const char *hostfn_name(uint64_t addr) {
    if (addr == RT_RET_HOST) return "<return to host>";
    uint64_t i = (addr - RT_HOSTFN_BASE) >> 4;
    if ((addr & 15) || i >= (uint64_t)nslots) return NULL;
    return slots[i].name;
}

__attribute__((noinline, noreturn, cold)) static void bad_entry(Cpu *c) {
    char lr[96];
    rt_fatal("host function call at %#llx: no host function registered there (lr %s)", (unsigned long long)c->pc,
             ldr_describe(c->x[30], lr, sizeof lr));
}

// kern_host_track: the call counted in the thread's host depth. Not a tail call, so the host stack holds this frame
// while fn runs; longjmp out of fn (ExitThread) leaves the depth raised on a thread that ends.
__attribute__((noinline)) static void hostfn_tracked(Cpu *c, Slot *s) {
    void *t = c->thread;
    int *d = kern_host_depth(t);
    // 《健身环大冒险》perf 归因：只给“最外层” host 调用计时（嵌套调用是外层调用的一部分，重复计会
    // 让 host 总时间超过帧间隔），并按 perf_occ_slot 分到呈现线程 / 主线程 / 其它 Guest 线程三个
    // 槽位（第三槽是“线程时间”，多线程并行时会超过帧间隔，不与呈现线程的分解相加）。
    // 正常游玩 rt_trace 没有 PERF 位，这里只多一次判断；开 perf 时每次最外层调用多两次时钟读取。
    int occ_slot = -1;
    uint64_t occ_t0 = 0;
    int outer = !*d;
    // 《健身环大冒险》诊断（XC3_FNPROF）：主线程的整个游戏过程都包在 HOST_OBSERVER
    // ("nnMain") 里，host 深度从进程启动起就是 1，因此 occ_ns / fnprof host 桶都只
    // 统计深度 0 的“最外层”调用 —— 主线程内部那些真正耗时的 host 调用完全不可见。
    // 对“深度恰好为 1 且当前是 Guest 主线程”的调用单独计时，输出到 nested_ns。
    int nested_main = 0;
    uint64_t nested_t0 = 0;
    if (__builtin_expect(g_fnprof != 0, 0) && *d == 1 && kern_is_main_thread()) {
        nested_main = 1;
        nested_t0 = kern_now_ns();
    }
    if (!*d && __builtin_expect((rt_trace & RT_TRACE_PERF) != 0, 0)) {
        occ_slot = perf_occ_slot(plat_thread_id());
        if (occ_slot >= 0) occ_t0 = perf_begin();
    }
    // 《健身环大冒险》适配：XC3_FNPROF —— 只给最外层 host 调用计时；进入前先结算
    // Guest 自耗时，返回后把 host 调用期间的时间单独记入 host 桶（见 runtime/fnprof.c）。
    // 传入函数名，便于诊断“主线程上某个 host 调用一直不返回”的异常现场。
    if (outer && __builtin_expect(g_fnprof != 0, 0)) fnprof_host_enter(s->name);
    __atomic_store_n(d, *d + 1, __ATOMIC_RELAXED);
    s->fn(c);
    if (nested_main) __atomic_fetch_add(&s->nested_ns, kern_now_ns() - nested_t0, __ATOMIC_RELAXED);
    if (outer && __builtin_expect(g_fnprof != 0, 0)) fnprof_host_leave();
    if (occ_slot >= 0) {
        uint64_t ns = kern_now_ns() - occ_t0;
        perf_occ_add(occ_slot, s->occ_cat, ns);
        __atomic_fetch_add(&s->occ_ns, ns, __ATOMIC_RELAXED);
    }
    int n = *d - 1;
    __atomic_store_n(d, n, __ATOMIC_RELAXED);
    if (!n && kern_preempt_pending(t)) kern_host_left(t);
}

// nn::fs: the call waits for the disk and the OS, and on the Switch it is an IPC request that blocks its thread, so
// the thread gives its virtual core up for it. XC3_CORE_DIAG found the game's loader threads (priority 58) holding
// a core through CloseFile and CreateCacheStorage while job workers and better threads waited 2-6 ms for it.
__attribute__((noinline)) static void hostfn_blocking(Cpu *c, Slot *s) {
    int away = kern_core_away();
    if (kern_host_track && c->thread) hostfn_tracked(c, s);
    else s->fn(c);
    kern_core_back(&away);
}

static void hostfn_entry(Cpu *c) {
    uint64_t i = (c->pc - RT_HOSTFN_BASE) >> 4;
    if (__builtin_expect((c->pc & 15) || i >= (uint64_t)nslots, 0)) bad_entry(c);
    Slot *s = &slots[i];
    // 《健身环大冒险》诊断（仅 XC3_FNPROF）：3D 教程场景里主线程每帧有两次调用被
    // fnprof 记在 main+0x467a60（0x7000467a60，成员函数指针分发 thunk）上，每次约
    // 17 ms，但其真正目标没有 FN_ENTER。该 thunk 由子函数 0x70014f5590 的 BLR 调用，
    // 尾跳转不会改写 X30，所以如果目标是 host 函数，这里看到的 x30 就是 0x70014f55e4。
    // 打印前 16 次即可判定“这 17 ms 是 host 调用还是 Guest 代码”。
    if (__builtin_expect(g_fnprof != 0, 0) && c->x[30] == 0x70014f55e4ull) {
        static volatile int32_t thunk_logs;
        if (plat_xadd32(&thunk_logs, 1) < 16)
            rt_log("[fnprof] host call %s from the 0x14f5590 callable dispatcher (lr=%#llx)", s->name,
                   (unsigned long long)c->x[30]);
    }
    uint64_t n = __atomic_fetch_add(&s->calls, 1, __ATOMIC_RELAXED);
    if (__builtin_expect(!n && (rt_trace & RT_TRACE_HOSTCALL), 0)) {
        char lr[96];
        rt_log("host call %s from %s", s->name, ldr_describe(c->x[30] - 4, lr, sizeof lr));
    }
    // 《健身环大冒险》适配：XC3_TRACE=hle 时逐次记录 host 覆盖/proc 的 ENTER/RETURN、参数和返回值。
    // 图形初始化崩溃时，日志末尾最后一个 RETURN ... x0=0 就是返回 NULL 的存根；若只有 ENTER 没有
    // RETURN，说明函数内部 fatal/崩溃。日志量较大，只建议在定位问题时打开一次。
    if (__builtin_expect((rt_trace & RT_TRACE_HLE) != 0, 0)) {
        char lr[96];
        rt_log("[HLE_TRACE] ENTER %s from %s x0=%#llx x1=%#llx x2=%#llx x3=%#llx x4=%#llx x5=%#llx x6=%#llx x7=%#llx",
               s->name, ldr_describe(c->x[30] - 4, lr, sizeof lr),
               (unsigned long long)c->x[0], (unsigned long long)c->x[1],
               (unsigned long long)c->x[2], (unsigned long long)c->x[3],
               (unsigned long long)c->x[4], (unsigned long long)c->x[5],
               (unsigned long long)c->x[6], (unsigned long long)c->x[7]);
        if (s->blocking) hostfn_blocking(c, s);
        else if (kern_host_track && c->thread) hostfn_tracked(c, s);
        else s->fn(c);
        rt_log("[HLE_TRACE] RETURN %s x0=%#llx x1=%#llx", s->name,
               (unsigned long long)c->x[0], (unsigned long long)c->x[1]);
        return;
    }
    if (s->blocking) {
        hostfn_blocking(c, s);
        return;
    }
    if (__builtin_expect(kern_host_track && c->thread, 0)) {
        hostfn_tracked(c, s);
        return;
    }
    // 《健身环大冒险》perf：没有 host 深度跟踪（XC3_ASYNC_PREEMPT=0）时也要计时；走同一个包装，
    // 它自己维护 host_depth，正常游玩时 rt_trace 无 PERF 位，这条分支不会被走到。
    if (__builtin_expect((rt_trace & RT_TRACE_PERF) != 0 && c->thread, 0)) {
        hostfn_tracked(c, s);
        return;
    }
    __attribute__((musttail)) return s->fn(c);
}

// A guest jump to the rt_call return sentinel: guest code used x30 as data, which a lifted RET never does.
static void return_sentinel(Cpu *c) {
    rt_fatal("guest code jumped to the host return address %#llx (x0 %#llx)", (unsigned long long)RT_RET_HOST,
             (unsigned long long)c->x[0]);
}

void hostfn_seal(void) {
    static RtModule mods[16];   // kept by the dispatcher
    if (sealed) return;
    rt_register_host(RT_RET_HOST, return_sentinel);
    sealed = 1;
    int n = rt_linked_modules(mods, 16);
    rt_dispatch_init(mods, n);
}

uint64_t hostfn_calls(void) {
    uint64_t n = 0;
    for (int i = 0; i < nslots; i++) n += __atomic_load_n(&slots[i].calls, __ATOMIC_RELAXED);
    return n;
}

static int by_calls(const void *a, const void *b) {
    uint64_t x = (*(const Slot *const *)a)->calls, y = (*(const Slot *const *)b)->calls;
    return x < y ? 1 : x > y ? -1 : 0;
}

void hostfn_report(void) {
    static const Slot *order[MAX_HOSTFN];
    int n = 0;
    for (int i = 0; i < nslots; i++)
        if (__atomic_load_n(&slots[i].calls, __ATOMIC_RELAXED)) order[n++] = &slots[i];
    qsort(order, n, sizeof *order, by_calls);
    rt_log("host calls: %llu in %d of %d host functions", (unsigned long long)hostfn_calls(), n, nslots);
    for (int i = 0; i < n; i++) rt_log("  %10llu  %s", (unsigned long long)order[i]->calls, order[i]->name);
}

// 《健身环大冒险》perf：打印本窗口 host 调用耗时最长的几个函数（毫秒/帧），由 perf.c 的 occ_report
// 每 60 帧调用一次。统计的是所有 Guest 线程的最外层调用（呈现线程 / 主线程 / Job worker 都算，
// 并行的线程时间会叠加），正常游玩没有数据。写者可能仍在并发累计：读取用原子交换，个别计数会
// 落到下一窗口，不影响判读。
void hostfn_occ_report(uint64_t frames) {
    if (!frames) return;
    struct Top { const char *name; uint64_t ns; } top[4] = {{0}}, nested[4] = {{0}};
    int ntop = 0, nnest = 0;
    for (int i = 0; i < nslots; i++) {
        uint64_t ns = __atomic_exchange_n(&slots[i].occ_ns, 0, __ATOMIC_RELAXED);
        if (ns) {
            int k = ntop < 4 ? ntop++ : 3;   // 满 4 个时替换最小的一项
            while (k > 0 && top[k - 1].ns < ns) top[k] = top[k - 1], k--;
            top[k] = (struct Top){slots[i].name, ns};
        }
        // 《健身环大冒险》诊断：主线程在 nnMain observer 内部的 host 调用（见 Slot.nested_ns）。
        uint64_t nn = __atomic_exchange_n(&slots[i].nested_ns, 0, __ATOMIC_RELAXED);
        if (nn) {
            int k = nnest < 4 ? nnest++ : 3;
            while (k > 0 && nested[k - 1].ns < nn) nested[k] = nested[k - 1], k--;
            nested[k] = (struct Top){slots[i].name, nn};
        }
    }
    char b[512];
    if (ntop) {
        int o = 0;
        for (int i = 0; i < ntop && o < (int)sizeof b - 160; i++)
            o += snprintf(b + o, sizeof b - (size_t)o, "%s%s %.2f ms", i ? "; " : "", top[i].name,
                          top[i].ns / 1e6 / (double)frames);
        rt_log("perf: host call time per frame (all guest threads, outermost, thread time): %s", b);
    }
    if (nnest) {
        int o = 0;
        for (int i = 0; i < nnest && o < (int)sizeof b - 160; i++)
            o += snprintf(b + o, sizeof b - (size_t)o, "%s%s %.2f ms", i ? "; " : "", nested[i].name,
                          nested[i].ns / 1e6 / (double)frames);
        rt_log("perf: host call time per frame (main thread, inside the nnMain observer, thread time): %s", b);
    }
}

uint64_t rt_call(Cpu *c, uint64_t fn, int n, ...) {
    if (n < 0 || n > 8) rt_fatal("rt_call: %d arguments", n);
    if (!sealed) hostfn_seal();
    va_list ap;
    va_start(ap, n);
    for (int i = 0; i < n; i++) c->x[i] = va_arg(ap, uint64_t);
    va_end(ap);
    uint64_t lr = c->x[30], pc = c->pc;
    c->x[30] = RT_RET_HOST;
    c->pc = fn;
    rt_fpcr_sync(c);   // guest code may start here on a host thread or fiber that has not run it
    rt_dispatch(c);
    c->x[30] = lr;
    c->pc = pc;
    return c->x[0];
}

uint64_t rt_original(Cpu *c) {
    uint64_t i = (c->pc - RT_HOSTFN_BASE) >> 4;
    if ((c->pc & 15) || i >= (uint64_t)nslots || !slots[i].original)
        rt_fatal("rt_original at %#llx: not inside an observer with a guest definition", (unsigned long long)c->pc);
    uint64_t lr = c->x[30], pc = c->pc;
    c->x[30] = RT_RET_HOST;
    c->pc = slots[i].original;
    rt_dispatch(c);
    c->x[30] = lr;
    c->pc = pc;
    return c->x[0];
}
