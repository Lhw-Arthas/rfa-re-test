// Adapted from MacNativeGames games/totk/runtime/threads.c @ b75be8c (MIT, Copyright (c) 2026 MacNativeGames
// contributors; itself from d2r-mobile dm/host/hle_thread.c), d2r-mobile dm/host/thread.c @ 53e7c5b (MIT, Copyright
// (c) 2026 jhaizhou) and LAS Recomp runtime/kernel.c @ da35b83 (MIT, Copyright (c) 2026 Peiikai); the preemption of
// virtual cores from MacNativeGames threads.c @ 33e8fa8 (MIT, as above).
// Threads, synchronization, virtual cores and fibers of the Horizon kernel.
//
// One guest thread = one Windows thread with a 256 MiB reserved host stack (every guest BL is a host call) and its own
// Cpu. The SDK's nn::os runs as lifted code; only the kernel under it is the host. Every wait hangs on one global lock
// G with one condition variable per thread; wake order is the kernel's: lower priority value first, then first come.
// Semantics follow the public Horizon kernel (KConditionVariable, KAddressArbiter, KSynchronization).
#ifdef _WIN32
#define __USE_MINGW_SETJMP_NON_SEH   // setjmp(b) = _setjmp(b, NULL): longjmp restores registers, no SEH unwinding
#endif
#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cfg.h"
#include "gfx.h"     // gfx_stats(): 已提交画面数，主线程停帧诊断用它判断“没有新画面”
#include "host.h"
#include "kernel.h"
#include "platform/platform.h"
// 《健身环大冒险》适配：Present 计数（runtime/nvn_api.h 的全局量，图形后端每次 Present 时原子递增）。
// 3D 主菜单阶段延迟解锁只读这个字段，不复制整个 GfxStats：该检查在调度热路径上（每次 block/wake
// 都可能经过 cores_enabled()），只做一次 relaxed 原子读。
extern GfxStats gfx_counters;
#ifdef _WIN32
#include <windows.h>
#endif

#define R_OK 0u
#define R_TIMEOUT KERN_R_TIMEOUT
#define R_CANCELLED KERN_R_CANCELLED
#define R_BAD_HANDLE KERN_R_BAD_HANDLE
#define R_BAD_STATE KERN_R_BAD_STATE
#define R_INVALID_ENUM KERN_R_INVALID_ENUM
#define WAITERS_BIT KERN_WAITERS_BIT
#define H_CUR_THREAD KERN_H_CURRENT_THREAD

#define MAX_H 4096
#define NCORE 3
#define HOST_STACK (256ull << 20)        // reserved, committed on demand
#define TLR_SIZE 0x200
#define THREAD_OBJ_SIZE 0x400            // "current thread object" at TLR+0x1F8 (d2r-mobile thread.c)
#define TLS_SIZE 0x2000
#define MAIN_STACK (1ull << 20)          // main.npdm META+0x1C
#define MAIN_PRIO 44                     // META+0xE
#define MAIN_CORE 0                      // META+0xF
#define FIBER_MAX 1024

enum { O_FREE, O_THREAD, O_EVENT_R, O_EVENT_W, O_SESSION = KERN_SESSION, O_TMEM = KERN_TMEM };
_Static_assert(O_EVENT_W < O_SESSION, "handle kinds");
enum { W_NONE = KERN_WAIT_NONE, W_LOCK = KERN_WAIT_LOCK, W_CONDVAR = KERN_WAIT_CONDVAR, W_ADDRESS = KERN_WAIT_ADDRESS,
       W_SYNC = KERN_WAIT_SYNC };

// Scheduler accounting states (XC3_TRACE=sched).
enum { S_OFF, S_RUN, S_CORE, S_HOST, S_SLEEP, S_SYNC, S_CV, S_LOCK, S_ADDR, S_N };
static const char *const s_name[S_N] = {"off", "run", "core", "host", "sleep", "sync", "cv", "lock", "addr"};

typedef struct Event { int signaled, refs; } Event;
typedef struct Fiber Fiber;

struct RtThread {
    int preempt;               // first member: rt_dispatch reads it (host.h kern_preempt_pending)
    int host_depth;            // second member: host calls and SVCs in progress, while kern_host_track (host.h)
    uint32_t handle;
    uint64_t id;
    Cpu *cpu;                  // the thread's own context
    Cpu *cur;                  // the context running now: cpu, or the current fiber's
    uint64_t entry, arg, stack_top;
    int prio, core;
    uint64_t mask;
    int mask_relaxed;          // 《健身环大冒险》适配：纯 Job 工作线程的掩码已放宽为 0x7（日志只打一次）
    int mask_block_logged;     // 《健身环大冒险》适配：已打印过“有空闲核但被掩码排除”的诊断（每线程一次）
    uint64_t nudged_saved_mask;   // 《健身环大冒险》适配：job-wake 定向放宽前的原始核心掩码（0 = 无待恢复）
    int started, exited, closed, cancel, is_main;
    PlatCond cv;
    // current wait
    int wkind, woke;
    uint64_t waddr, wkey;
    uint32_t wtag, wres;
    uint64_t wseq;             // registration order: equal priority wakes first come first
    RtThread *next;            // wait list
    RtThread *all;             // every thread
    // virtual core
    int cur_core;              // core held while running guest code, -1 while blocked
    uint64_t cseq;
    RtThread *cnext;
    uint8_t *tlr, *tls;
    jmp_buf exit_jmp;          // the thread start; ExitThread longjmps to it
    // fibers
    PlatFiber *base_fiber;     // the host thread as a host fiber, after the first switch
    Fiber *fiber;              // current guest fiber, NULL on the thread's own context
    Fiber *leaving;            // fiber just switched away from, released by whoever resumes next
    int exit_pending;          // ExitThread on a fiber: unwind once back on the thread's own context
    // XC3_TRACE=sched accounting (holding G)
    uint32_t tid;              // host thread id
    int st;                    // S_* state since st_since
    uint64_t st_since, st_ns[S_N], nblk, npre, pre_since, cpu_last;
    uint64_t wobj;             // what the current wait is on: owner handle, key, address or first handle
    uint32_t waker;            // the thread whose signal ended the last wait (0: a host thread or a timeout)
    uint64_t wake_at, grant_at;   // when a wait was signalled and a core granted, until the thread runs again
    uint64_t lw_ns, lw_n, lw_max, lg_ns, lg_n, lg_max, sl_n, sl_req, sl_act;   // those latencies; SleepThread asked/took
    uint64_t sp_n, sp_ho, sp_site;   // spin wait passes and core handoffs, the last loop head (the thread writes them)
    RtThread *target;          // as a core waiter: the owner core_kick asked to give its core up for it (holding G)
    // XC3_ASYNC_PREEMPT (holding G)
    PlatIntr *hthr;            // the host thread, for plat_intr_stop / resume; open while it may own a core
    uint64_t ap_rip;           // the interrupted host rip kern_ap_stub returns to
    uint64_t ap_last;          // the last redirect attempt on this owner
    int ap_pending;            // redirected to kern_ap_stub, which has not reached kern_ap_yield yet
    // XC3_CORE_DIAG (holding G, except dg_host_end, which only the thread itself writes)
    uint64_t dg_since;         // as a waiter: core wait start
    int dg_cls;                // as a waiter: DG_* class at the start of the wait
    uint64_t dg_kick;          // as an owner: the preempt request
    uint64_t dg_host_end;      // as an owner: the return from the host call or SVC it was in at the request
    uint64_t dg_pc, dg_lr;     // as an owner: guest pc and lr at the checkpoint that gave the core up
    int dg_host_kick;          // as an owner: in a host call or SVC at the request
    uint32_t dg_svc;           // the thread's latest SVC (XC3_CORE_DIAG: what an owner in a host call is in)
    struct DgRel { uint64_t kick, host_end, pc, lr; int host, pre, prio; uint32_t h; } dg_rel;   // as a waiter: the
                                                                                                 // owner that released
    // 《健身环大冒险》适配：停帧诊断用的“最后一条 SVC”。写者是线程自己，读者是停药看门狗，
    // 因此用原子读写（不需要 G 锁），这样主线程完全阻塞时其他线程仍能给出一致采样。
    uint32_t last_svc;         // 最新的 SVC 号（见 svc.c 的 svc_body）
    uint64_t last_svc_pc;      // 该 SVC 的 Guest PC（main+offset，可直接查 gen 代码）
    // 《健身环大冒险》适配：等虚拟核心的累计耗时。
    // 之前只能开 XC3_CORE_DIAG（每条等待都做分类/采样，开销大）才能看到“谁在等核心”；
    // 3D 主界面掉帧需要常态数据，所以在 core_take 的慢路径只记两个时钟：
    //   cw_t0 = 本次开始排队的时刻（0 = 当前没在等）；
    //   cw_ns / cw_n = 本统计窗口内累计等待纳秒 / 次数（每 600 帧由 kern_core_diag_frame 汇总并清零）。
    // 写者是线程自己（core_take），读者只在持有内核锁 G 时遍历，正常路径没有任何额外加锁。
    uint64_t cw_t0, cw_ns;
    uint32_t cw_n;
    // 《健身环大冒险》诊断：本统计窗口内“有核心空闲、但该空闲核不在本线程掩码内”的等待次数。
    // 用来回答“Core 0/1/2 是否因为单核掩码而空转”：例如 0x101e（p43，mask=0x4）在 3D 主菜单
    // 等待 6448.99 ms，如果它的 miss 计数很大，就说明它的单核掩码把空闲核挡在了外面。
    uint32_t cw_ml;
};

static PlatMutex G = PLAT_MUTEX_INIT;
static struct { int type; void *obj; } g_h[MAX_H];
static _Thread_local RtThread *tcur;
_Static_assert(offsetof(RtThread, preempt) == 0, "host.h kern_preempt_pending reads the first int");
_Static_assert(offsetof(RtThread, host_depth) == sizeof(int), "host.h kern_host_depth reads the second int");
static RtThread *g_all, *g_wait, *g_main;
static uint64_t g_next_id = 0x51, g_wseq, g_created;
static uint64_t g_main_stack;

// ---- 《健身环大冒险》适配：XC3_FNPROF 下的主线程 SVC 分阶段诊断 ----
// 现象：主菜单 8~10 fps 时，主线程 0x1001 的 CPU 有 ~80 ms/帧，fnprof 显示其中 98%
// 在 SVC 里（0x34 WaitForAddress / 0x35 SignalToAddress）。这两个处理函数本身只有
// 少量 Guest 字段读取和链表操作，正常情况下每次应是微秒级；要判断这 80 ms 到底花在
// “抢全局锁 G / 救援判定里的 VirtualQuery / block 睡眠 / 唤醒后的收尾”哪一段，
// 需要在主线程上分阶段计时。这里只在 XC3_FNPROF 打开时记录（正常游玩零开销），
// 每 120 帧由 kern_sched_report 汇总成“每帧毫秒”并打印一次，然后清零。
static uint64_t g_wa_lock_ns, g_wa_check_ns, g_wa_block_ns, g_wa_post_ns, g_wa_calls;
static uint64_t g_sig_lock_ns, g_sig_scan_ns, g_sig_wake_ns, g_sig_post_ns, g_sig_calls;
static uint64_t g_memq_ns, g_memq_n;         // 主线程在 dbg_readable 里做可读性查询的墙钟时间/次数
static uint64_t g_memq_all;                  // 所有线程真正进入 plat_mem_readable 的次数
static uint64_t g_memq_hit;                  // 所有线程被每线程可读区间缓存挡下的次数
static uint32_t g_teb_n, g_walk_n;           // 主线程执行的 task_executor_busy / Guest 帧链遍历次数

// 当前宿主线程是否是“被 fnprof 采样的主线程”。主线程完全阻塞时其它线程调用为假，
// 因此计数器只会被主线程自己累加，读端（呈现线程）无需加锁，个别采样偏差可忽略。
static inline int svc_diag(void) {
    return __builtin_expect(g_fnprof != 0, 0) && tcur &&
           tcur == __atomic_load_n(&g_main, __ATOMIC_RELAXED);
}

// ---- 《健身环大冒险》适配：Guest 自旋锁持有者登记表 ----
// gen/main 的 Job 工作线程在 f_7000f40420 里用 Guest LDXR/STXR 自旋锁保护任务队列
// （任务对象 +0x1c、Job/Worker 对象 +0x120 等）。这些自旋不经过任何 SVC，停帧日志里只会看到
// 工作线程“一直在跑”。cpu.h 的 stx32 在成功写入非零值时调用这里，把一个 64 项的直接映射表
// 更新为“地址 -> 最后持有者线程/PC”。不拿 G 锁、只做原子写，允许并发，仅用于诊断读取。
#define EXCL_NOTE_N 64
typedef struct ExclNote {
    uint64_t addr;
    uint64_t owner;   // 指向 RtThread 的裸指针（诊断时再映射成 handle）
    uint64_t pc;      // 写入锁时的 Guest PC（Cpu->pc，可能停留在上一次间接调用处）
} ExclNote;
static ExclNote g_excl_note[EXCL_NOTE_N];

void kern_excl_note(uint64_t addr, uint64_t owner, uint64_t pc) {
    // 地址低位做索引；不同地址碰撞时后写覆盖先写。先写 owner/pc，最后 release 写 addr，
    // 这样读取端只在 addr 匹配时采信 owner/pc。
    unsigned i = (unsigned)((addr >> 2) & (EXCL_NOTE_N - 1));
    __atomic_store_n(&g_excl_note[i].owner, owner, __ATOMIC_RELAXED);
    __atomic_store_n(&g_excl_note[i].pc, pc, __ATOMIC_RELAXED);
    __atomic_store_n(&g_excl_note[i].addr, addr, __ATOMIC_RELEASE);
}

// 查询某个自旋地址最后被哪个 Guest 线程写入非零锁值。诊断代码在持有 G 时调用。
static int excl_note_lookup(uint64_t addr, uint64_t *owner, uint64_t *pc) {
    unsigned i = (unsigned)((addr >> 2) & (EXCL_NOTE_N - 1));
    uint64_t a = __atomic_load_n(&g_excl_note[i].addr, __ATOMIC_ACQUIRE);
    if (a != addr) return 0;
    *owner = __atomic_load_n(&g_excl_note[i].owner, __ATOMIC_RELAXED);
    *pc = __atomic_load_n(&g_excl_note[i].pc, __ATOMIC_RELAXED);
    return 1;
}

static void lock(void) { plat_mutex_lock(&G); }
static void unlock(void) { plat_mutex_unlock(&G); }

uint64_t kern_now_ns(void) { return plat_now_ns(); }

// ---- XC3_CRIT=<first>-<last frame> with XC3_TRACE=sched: every state change and wake of the guest threads and
// every present over those frames, written to XC3_CRIT_OUT (default crit.bin) at the last one, for
// tools/crit_path.py, which walks the chain of waits back from each present (holding G). XC3_CRIT=w<lo>-<hi> takes
// world-clock seconds instead (frame_step_world_us): from the first present at or after lo to the first after hi, so a
// session covers the same game time at any frame rate.
typedef struct { uint64_t ts, obj; uint32_t a, b; uint16_t kind, st; uint32_t pad; } CritEv;
enum { CRIT_STATE, CRIT_WAKE, CRIT_FRAME };   // a: thread; b: its waker (STATE), the waker (WAKE); st: new S_* state
#define CRIT_N (1u << 22)                // 128 MiB, about 2000 fight frames
static CritEv *g_crit;
static uint32_t g_crit_n;
static int g_crit_on;
static uint64_t g_crit_lo, g_crit_hi;   // frames; UINT64_MAX in world mode until the world clock fixes them
static int64_t g_crit_wlo, g_crit_whi;  // world mode: the window in microseconds of world clock, else 0

static void crit_add(int kind, uint32_t a, uint32_t b, int st, uint64_t obj, uint64_t ts) {
    if (g_crit_n < CRIT_N) g_crit[g_crit_n++] = (CritEv){ts, obj, a, b, (uint16_t)kind, (uint16_t)st, 0};
}

// ---- XC3_TRACE=sched accounting (holding G)
#define RW_N 32
static RtThread *g_render;                               // the thread that presents (sched trace, core diag)
typedef struct { int st; uint32_t waker; uint64_t obj, ns; } WaitRec;
static WaitRec g_rw[RW_N], g_mw[RW_N];                   // the render and main thread's waits by object and waker
static uint64_t g_pre_req, g_pre_n, g_pre_ns, g_pre_max, g_pre_stale;  // preempt requests; releases after one and their latency
static uint64_t g_sync_calls, g_sync_blocks;              // WaitSynchronization calls and the blocks inside them

static void wait_add(WaitRec *w, int st, uint64_t obj, uint32_t waker, uint64_t ns) {
    for (int i = 0; i < RW_N; i++)
        if (!w[i].ns || (w[i].st == st && w[i].obj == obj && w[i].waker == waker)) {
            w[i].st = st;
            w[i].obj = obj;
            w[i].waker = waker;
            w[i].ns += ns;
            return;
        }
}

// Close the current state's interval and enter st.
static void acct(RtThread *t, int st) {
    if (!(rt_trace & RT_TRACE_SCHED)) return;
    uint64_t now = kern_now_ns();
    if (t->st_since) {
        t->st_ns[t->st] += now - t->st_since;
        if (t->st >= S_HOST && (t == g_render || t->is_main)) {
            uint32_t waker = t->st == S_HOST || t->st == S_SLEEP ? 0 : t->waker;
            wait_add(t == g_render ? g_rw : g_mw, t->st, t->wobj, waker, now - t->st_since);
        }
    }
    if (g_crit_on) crit_add(CRIT_STATE, t->handle, t->waker, st, t->wobj, now);
    t->st = st;
    t->st_since = now;
}

static int st_of(int kind) {
    return kind == W_LOCK ? S_LOCK : kind == W_CONDVAR ? S_CV : kind == W_ADDRESS ? S_ADDR : S_SYNC;
}

// ---- handles (caller holds G)
static uint32_t h_new(int type, void *obj) {
    for (int i = 1; i < MAX_H; i++)
        if (!g_h[i].type) {
            g_h[i].type = type;
            g_h[i].obj = obj;
            return 0x1000 + i;
        }
    rt_fatal("kernel: handle table full (%d handles)", MAX_H);
}

static void *h_peek(uint32_t h, int type) {
    if (h == H_CUR_THREAD && type == O_THREAD) return tcur;
    unsigned i = h - 0x1000;
    if (i == 0 || i >= MAX_H || g_h[i].type != type) return NULL;
    return g_h[i].obj;
}

static void *h_get(uint32_t h, int type) {
    void *o = h_peek(h, type);
    if (!o) rt_log("kernel: invalid handle %#x (want kind %d)", h, type);
    return o;
}

static RtThread *cur(uint32_t svc) {
    if (!tcur) rt_fatal("kernel: svc %#x on a host thread (no guest thread)", svc);
    return tcur;
}

// ---- wait primitives (holding G)
static void wait_unlink(RtThread *t) {
    for (RtThread **p = &g_wait; *p; p = &(*p)->next)
        if (*p == t) {
            *p = t->next;
            break;
        }
    t->next = NULL;
}

// The waiter to wake in kernel order. Lock waits match by lock address, condvar waits by key, arbiter waits by
// address.
static RtThread *pick(int kind, uint64_t a) {
    RtThread *b = NULL;
    for (RtThread *t = g_wait; t; t = t->next) {
        if (t->wkind != kind || (kind == W_CONDVAR ? t->wkey : t->waddr) != a) continue;
        if (!b || t->prio < b->prio || (t->prio == b->prio && t->wseq < b->wseq)) b = t;
    }
    return b;
}

static void core_offer(RtThread *w);   // 《健身环大冒险》适配：唤醒时立即分配空闲虚拟核心（定义见虚拟核心一节）

static void wake(RtThread *t, uint32_t res) {
    wait_unlink(t);
    t->wkind = W_NONE;
    t->woke = 1;
    t->wres = res;
    t->waker = tcur ? tcur->handle : 0;
    if (rt_trace & RT_TRACE_SCHED) t->wake_at = kern_now_ns();
    if (g_crit_on) crit_add(CRIT_WAKE, t->handle, t->waker, 0, 0, t->wake_at);
    plat_cond_signal(&t->cv);
    // 《健身环大冒险》适配：线程已经“就绪”，但还要等宿主调度器把它切回来才会走 block() ->
    // core_take() 去抢虚拟核心。此刻若有空闲核心，立即替它占好，避免在宿主唤醒延迟里被
    // 别的线程（例如音频 p43）抢走。SVC 0x35 (SignalToAddress) 与 SVC 0x11 (SignalEvent)
    // 的唤醒都经过这里。
    core_offer(t);
}

static void wake_sync_waiters(void) {
    for (RtThread *w = g_wait; w;) {
        RtThread *n = w->next;
        if (w->wkind == W_SYNC) wake(w, (uint32_t)-1);
        w = n;
    }
}

// SleepConditionVariableSRW counts milliseconds: round up (late is legal, early is not) and re-check the deadline
// against the performance counter, because the wait may also end early.
static uint32_t block_inner(RtThread *t, int kind, int64_t ns) {
    t->wkind = kind;
    t->woke = 0;
    t->wseq = ++g_wseq;
    t->next = g_wait;
    g_wait = t;
    if (ns == 0) {
        wait_unlink(t);
        t->wkind = W_NONE;
        return R_TIMEOUT;
    }
    uint64_t now = kern_now_ns();
    int forever = ns < 0 || (uint64_t)ns > UINT64_MAX - now;
    uint64_t deadline = forever ? 0 : now + (uint64_t)ns;
    while (!t->woke) {
        if (forever) {
            plat_cond_wait(&t->cv, &G);
            continue;
        }
        now = kern_now_ns();
        if (now >= deadline) {
            wait_unlink(t);
            t->wkind = W_NONE;
            return R_TIMEOUT;
        }
        uint64_t ms = (deadline - now + 999999) / 1000000;
        plat_cond_wait_ms(&t->cv, &G, ms > 0xFFFFFFF0u ? 0xFFFFFFF0u : (uint32_t)ms);
    }
    if (t->wake_at) {
        uint64_t d = kern_now_ns() - t->wake_at;
        t->lw_ns += d;
        t->lw_n++;
        if (d > t->lw_max) t->lw_max = d;
        t->wake_at = 0;
    }
    return t->wres;
}

// ---- virtual cores
// Horizon runs at most one thread per core, and XC3 keys per-core data (allocators, job queues) by the current core
// number without locks. A guest thread therefore holds one of the three application cores while it runs guest code
// and gives it up only where Horizon would switch threads (waits, sleep, yield, exit, blocking host calls); a free
// core goes to the best waiting thread. A waiter better than a holder asks one holder to give its core up (core_kick),
// which it does at its next SVC or indirect call (kern_checkpoint, rt_dispatch), as Horizon runs the better thread at
// once; guest code without either keeps the core until it reaches one. XC3_FREE_CORES=1 turns the gate off;
// 《健身环大冒险》默认改用 XC3_LATE_FREE_CORES：启动期保持门控，进入 3D 主菜单后自动关闭（见下）。
static RtThread *g_core_owner[NCORE], *g_core_wait;
static int g_cores_on = -1, g_held_max;

static void diag_init(void);
static void ap_init(void);

// ---- 《健身环大冒险》适配：3D 主菜单阶段延迟解锁全核心（XC3_LATE_FREE_CORES，默认开启） ----
// 实机 A/B 对比（2026-12-02）：
//   1) 启动 / 安装指南视频期（frame < 1400）如果关掉虚拟核心门控（free_cores = 1），尚未完成
//      单核初始化的 main+0xfe9c10 会发生并发竞争：闪退、画面闪烁。
//   2) 跨过安装指南、绑腿与 Ring-Con 推压检测、进入 3D 主菜单后（frame >= 1400），所有初始化器
//      都已完成；此时真正限速的是 0x101e / 0x1031 / 0x1018 这类单核掩码线程被挡在 3 个虚拟
//      核心门外，core-waits 日志里表现为大 miss 的 SVC 级联等待。
// 加固版实现（2026-12-02，frame=1 崩溃修复）：除下方一次性初始化块外，调度路径上只做原子读写
//   ——不取 cfg、不打印日志、不遍历或操作任何链表。上一版在 core_take/core_offer 入口调用了
//   late_free_announce_locked()，在 frame=1 的非 Guest 宿主线程上触发了 xc3+0x66cafb5 的写
//   访问冲突；这些入口调用已全部移除：
//   - 启动期（frames < 1400）：cores_enabled() 返回 1，保持虚拟核心门控（避开 main+0xfe9c10 竞态）；
//   - frames >= 1400：原子置位 g_late_free_unlocked 并永久返回 0（free_cores 生效），此后每个
//     Guest 线程直接在自己的宿主线程上运行，不再为 3 个虚拟核心排队；
//   - 已经排在 g_core_wait 里的线程不需要被主动唤醒：它们要么被 core_grant 正常授予核心，要么
//     在下一次唤醒时由等待循环顶部的 cores_enabled() 发现门控已关闭，自行摘链退出；
//   - 解锁日志放在 kern_core_diag_frame()（Present 路径，本来就会打印 core waits），不在调度
//     热路径上执行任何日志或链表遍历。
// 关闭方式：XC3_LATE_FREE_CORES=0（环境变量或 xc3.ini），恢复旧的 XC3_FREE_CORES 行为。
#define LATE_FREE_CORES_FRAME 1400u
static _Atomic int g_late_free_unlocked = 0;   // 0：未解锁；1：3D 主菜单阶段已解锁（原子置位，永久保持）
static int g_late_free_off;                    // 1 = 玩家设置 XC3_LATE_FREE_CORES=0，关闭延迟解锁
static int g_late_free_logged;                 // 解锁日志已打印（只在 Present 路径原子读写）

// 门控是否开启（1 = 继续用 3 个虚拟核心；0 = free_cores 生效，线程直接运行）。
// 调用者可能不持 G（ap_open_self），因此这里只做原子读写，绝不调用 cfg/日志/链表操作。
static int cores_enabled(void) {
    if (g_cores_on < 0) {
        // 只在这里读一次配置：与原有的 cfg_bool 同一时机、同一路径，不新增任何早期调用。
        const char *e = cfg_get("XC3_LATE_FREE_CORES");
        int off = e && (!strcmp(e, "0") || !strcmp(e, "off") || !strcmp(e, "OFF"));
        __atomic_store_n(&g_late_free_off, off, __ATOMIC_RELAXED);
        g_cores_on = !cfg_bool("XC3_FREE_CORES");   // "0" keeps the gate, like unset
        diag_init();
        ap_init();
    }
    if (!__atomic_load_n(&g_late_free_off, __ATOMIC_RELAXED)) {
        // 纯原子判断：已解锁，或 Present 帧数达到 3D 主菜单门限 → 永久解锁（free_cores 生效）。
        // g_late_free_unlocked 是 _Atomic int：普通读/写即 C11 原子访问（x86 上就是一条 mov）。
        if (g_late_free_unlocked ||
            __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED) >= (uint64_t)LATE_FREE_CORES_FRAME) {
            g_late_free_unlocked = 1;
            return 0;
        }
        return 1;   // 启动 / 安装指南：强制保持门控（即使 XC3_FREE_CORES=1 也不放开）
    }
    return g_cores_on;   // 延迟解锁关闭：完全由 XC3_FREE_CORES 决定
}

static int core_allowed(const RtThread *t, int c) { return (int)((t->mask >> c) & 1); }

// ---- 《健身环大冒险》适配：精准放宽纯 Job 工作线程的核心掩码（默认开启） ----
// 现场日志：Job 工作线程 0x100c（p44）创建时固定成 mask=0x2（只许 Core 1），0x100d
// 固定成 mask=0x4（只许 Core 2），与音频线程 0x1019（p43）在同一核心上抢时间片；
// 同一时刻 Core 0 却完全空闲（"core 0 free"），主线程在 ActorCalcList 入队任务后仍要
// 等 worker 很久，帧率掉到个位数。
// 决定性实验（2026-12-01）：全局 XC3_RELAX_WORKER_MASK=1 把所有 p40+ 单核线程都放宽，
// 虽然能打破停帧，但连带放宽了音频（p43）与资产/渲染录制线程，导致画面闪烁和
// main+0xfe9c10 的并发竞争。因此这里只放宽 0x100c 与 0x100d 这一对纯 Job 工作线程
// （共同服务 t20 mask=7 的 ActorCalcList 任务）：
//   - 运行日志证实：它们由 SDK 统一线程跳板创建，t->entry == sdk+0xd42c0，并不是游戏
//     函数 main+0xf35360，所以按入口地址识别会全部漏掉。改为按“句柄 + 原始优先级”：
//     t->prio == 44（JOB_WORKER_PRIO）且 t->handle 为 0x100c / 0x100d。
//   - 兼容判定：若句柄分配顺序变化，t->arg 指向本作两个 Job slot 对象
//     （0x1350ce390 / 0x1351cf390）附近时也认定是纯 Job 工作线程。
//   - 其他所有线程（渲染录制、音频 p43、资产解析等）严格保持原始掩码不变。
// 该放宽不再受 XC3_RELAX_WORKER_MASK 控制（配置项保留兼容，本函数不再读取它）。
// t->core（理想核）保持不变：core_take 仍会先试理想核，理想核被占时自动改拿其它
// 空闲核；掩码只会变宽，不会变窄。每个线程首次放宽打印一条 [HLE_INFO]。
#define JOB_WORKER_PRIO 44                 // 本作 Job worker 的原始优先级（日志里的 p44，与 MAIN_PRIO 相同）
#define JOB_WORKER_HANDLE_A 0x100cu        // 纯 Job 工作线程 0x100c（对应 Job slot 0x1350ce390）
#define JOB_WORKER_HANDLE_B 0x100du        // 纯 Job 工作线程 0x100d（对应 Job slot 0x1351cf390）
#define JOB_SLOT_A 0x1350ce390ull          // 观察到的 Job slot 对象 A（仅作句柄变化的兼容兜底）
#define JOB_SLOT_B 0x1351cf390ull          // 观察到的 Job slot 对象 B（仅作句柄变化的兼容兜底）
#define JOB_SLOT_WINDOW 0x1000ull          // “附近布局”的判定窗口（4 KiB）
// 《健身环大冒险》适配（2026-12-01）：启动画面零闪烁门控。
// 前 60 个 Present 帧（约 1 秒）是开场 Logo / 片头视频的初始化阶段：单核 Job worker 已经足够
// 跑通，此时若把 0x100c/0x100d 永久放宽到 0x7，worker 会跑到渲染/音频核心上与它们并发，
// 产生可见的画面闪烁（并触发 main+0xfe9c10 的并发竞争）。因此放宽必须等到
// “渲染帧数 > 60”、启动初始化结束后才生效；门控通过后仍然永久放宽，保证主场景的
// ActorCalcList / RenderDisplay 任务不会因单核掩码而卡死。
// 实机反馈（2026-12-01）：安装指南动画允许玩家在早期按键跳过，跳过动画后主场景的
// 多核任务立刻开始；旧的 340 帧门控会让“跳过动画”的玩家仍卡顿数秒。60 帧（约 1 秒）
// 足以覆盖启动初始化，又不会让任何时机的跳过操作遇到停帧。
#define RELAX_GATE_FRAMES 60u

// 《健身环大冒险》适配：启动期门控的墙钟兜底（2026-12-01 实机反馈）。
// 只按“已提交画面数 > 60”放开门控，在跳过片头视频后会形成反馈死循环：
// 场景切换的 Job 停帧把帧率压到十几帧，60 个 Present 需要 4~5 秒才能走完，
// 这段时间 0x100c/0x100d 又保持单核掩码，卡顿持续到第 60 帧才解除。
// 因此再加一条墙钟条件：第一次观察到已提交画面时记下时间，超过 2 秒即视为
// 启动初始化结束。正常 60 fps 时 2 秒 ≈ 120 帧，比原门控更保守；只有在帧率
// 异常低时才提前解除，正好覆盖“跳过视频后立刻卡顿”的场景，也不会在开场
// Logo/片头（约 1 秒）期间提前放宽掩码。
#define RELAX_GATE_FALLBACK_NS 2000000000ull
static volatile int64_t g_first_present_ns;   // 第一次看到 frames > 0 的时刻（0 = 还没提交过画面）

// 启动初始化是否结束：帧数门控（60 个 Present）或墙钟兜底（首个画面后 2 秒）。
// 只读取原子量，可在持有 G 的调度路径里安全调用。
static int startup_over(void) {
    uint64_t frames = gfx_stats().frames;
    if (frames > (uint64_t)RELAX_GATE_FRAMES) return 1;
    if (!frames) return 0;   // 还没有提交过画面：不开始计时
    uint64_t now = kern_now_ns();
    int64_t t0 = __atomic_load_n(&g_first_present_ns, __ATOMIC_RELAXED);
    if (!t0) {
        __atomic_store_n(&g_first_present_ns, (int64_t)now, __ATOMIC_RELAXED);
        return 0;
    }
    return now - (uint64_t)t0 > RELAX_GATE_FALLBACK_NS;
}

// 持有 G 调用。t->handle 在 thr_link 里由 h_new() 分配，早于 relax_worker_mask；
// SetThreadCoreMask 路径上 handle 也已就绪。
static int is_pure_job_worker(const RtThread *t) {
    if (t->prio != JOB_WORKER_PRIO) return 0;   // 只认 p44：音频 p43、资产线程不会被误放宽
    if (t->handle == JOB_WORKER_HANDLE_A || t->handle == JOB_WORKER_HANDLE_B) return 1;
    uint64_t a = t->arg;                        // 兜底：arg 落在两个 Job slot 对象附近（前后 4 KiB 内）
    uint64_t da = a >= JOB_SLOT_A ? a - JOB_SLOT_A : JOB_SLOT_A - a;
    uint64_t db = a >= JOB_SLOT_B ? a - JOB_SLOT_B : JOB_SLOT_B - a;
    return da < JOB_SLOT_WINDOW || db < JOB_SLOT_WINDOW;
}

static void relax_worker_mask(RtThread *t) {
    if (!is_pure_job_worker(t)) return;         // 其他线程：一律不动，维持原始掩码
    // 《健身环大冒险》适配：只有跨过第 60 个 Present 帧（启动 Logo / 片头约 1 秒的初始化结束）
    // 后才允许永久放宽。gfx_stats().frames 由图形后端在每次 Present 时原子递增；
    // 启动初始化期间这里直接返回，保持 0x100c/0x100d 的原始单核掩码，画面零闪烁。
    // 墙钟兜底见 startup_over()：帧率被停帧压到十几帧时，不再等“慢速的 60 帧”。
    if (!startup_over()) return;
    uint64_t app = t->mask & ((1ull << NCORE) - 1);
    if (app == ((1ull << NCORE) - 1)) return;   // 已经是 0x7：无需放宽
    uint64_t old = t->mask;
    t->mask = (1ull << NCORE) - 1;              // 0x7：Core 0/1/2
    if (!t->mask_relaxed) {
        t->mask_relaxed = 1;
        rt_log("[HLE_INFO] kernel: relaxed pure job-worker thread %#x core mask 0x%llx -> 0x7",
               t->handle, (unsigned long long)old);
    }
}

// ---- 《健身环大冒险》适配：启动结束后放宽主线程 0x1001 的核心掩码（默认开启） ----
// 现场数据（2026-12-02，3D 主菜单，120 帧窗口，新增的 mask/miss 统计）：
//   main 0x1001 p44 mask=0x1 等核心 5385–5719 ms，miss 255
//   （miss = “有核心空闲、但空闲核不在本线程掩码内”的等待次数）
// 主线程的 SDK 掩码是 0x1（只允许 Core 0）。Core 0 被 Job worker / 呈现线程占用时，即使
// Core 1/2 完全空闲，主线程也只能死等 Core 0，主循环掉到 6 fps；推压 Ring-Con 的轮询
// 状态机同样跑在主线程上，于是实机表现为“推压没反应”。core_take 本来就先试理想核
// （Core 0），所以放宽掩码不会改变主线程的偏好，只是在 Core 0 被占时允许它使用其它空闲核。
// 处理：startup_over() 之后把主线程掩码永久放宽为 0x7，并在三个时机重新检查：
//   1) 启动结束后的补放宽扫描（relax_job_workers_sweep）；
//   2) SetThreadCoreMask：游戏若再次把主线程改窄，立即重新放宽；
//   3) core_take 入口（掩码不是 0x7 时）：兜底，保证任何遗漏的改窄都不会让主线程空等。
// 主线程等核心期间的有效优先级提升（wait_prio，p44 -> p43）保持不变；0x100c/0x100d 的
// 优先级维持原始 p44，因此它们永远不会抢占主线程 0x1001 或呈现线程 0x1004。
// XC3_MAIN_MASK_RELAX=0（环境变量或 xc3.ini）关闭，便于 A/B 对比。
static int g_main_mask_relax = -1;   // -1 = 还没读配置
static int32_t g_main_mask_logs;     // 放宽日志限流

static int main_mask_relax_on(void) {
    if (g_main_mask_relax < 0) {
        const char *e = cfg_get("XC3_MAIN_MASK_RELAX");
        g_main_mask_relax = !(e && (!strcmp(e, "0") || !strcmp(e, "off") || !strcmp(e, "OFF")));
        rt_log("[HLE_INFO] kernel: the main thread 0x1001 may use any idle core after startup "
               "(XC3_MAIN_MASK_RELAX=%d)", g_main_mask_relax);
    }
    return g_main_mask_relax;
}

// 持有 G 调用。只处理主线程；掩码已经是 0x7 时是几条比较的快路径。
static void relax_main_mask(RtThread *t) {
    if (!t || !t->is_main) return;
    uint64_t all = (1ull << NCORE) - 1;
    if ((t->mask & all) == all) return;     // 已经是 0x7：无需放宽
    if (!main_mask_relax_on() || !startup_over()) return;
    uint64_t old = t->mask;
    t->mask = all;                          // 0x7：Core 0/1/2（core_take 仍优先理想核 Core 0）
    if (plat_inc32(&g_main_mask_logs) <= 8)
        rt_log("[HLE_INFO] kernel: relaxed the main thread %#x core mask 0x%llx -> 0x7 (Core 0/1/2; ideal core %d "
               "kept)", t->handle, (unsigned long long)old, t->core);
}

// 《健身环大冒险》适配：启动期门控解除后的“补放宽”扫描。
// relax_worker_mask 只在“线程创建（thr_link）”和“SetThreadCoreMask”两个时机被调用；
// 0x100c/0x100d 通常在前 60 帧的启动阶段就已创建，当时被 RELAX_GATE_FRAMES 挡下，
// 之后不会再有 SetThreadCoreMask 调用。因此由 kern_job_poll()（每个 SVC 入口和每次
// unlock 之后都会调用）在跨过第 60 帧后补一次全线程扫描，把这两个线程的掩码放宽。
// 快路径只读一个原子标志（g_relax_swept）：扫描只发生一次，之后各 SVC 不再有额外开销。
static volatile int32_t g_relax_swept;      // 0 = 尚未补放宽；1 = 已扫描过（含没有任何候选线程）

static void relax_job_workers_sweep(void) {   // 不持有 G；命中门限时短暂拿 G
    if (__atomic_load_n(&g_relax_swept, __ATOMIC_RELAXED)) return;       // 已补过：快路径直接返回
    if (!startup_over()) return;                                         // 仍在启动画面：继续等待（含墙钟兜底）
    lock();
    if (!__atomic_load_n(&g_relax_swept, __ATOMIC_RELAXED)) {            // 双重检查：并发调用只扫描一次
        int n = 0, nm = 0;
        for (RtThread *t = g_all; t; t = t->all) {                       // g_all 的增删都在 G 下，遍历安全
            uint64_t before = t->mask;
            relax_worker_mask(t);                                        // 内部再次校验句柄/优先级与帧数门控
            if (t->mask != before) n++;
        }
        // 《健身环大冒险》适配：同一门控下也放宽主线程的 0x1 掩码（见 relax_main_mask 的说明）。
        RtThread *m = __atomic_load_n(&g_main, __ATOMIC_RELAXED);
        if (m) {
            uint64_t before = m->mask;
            relax_main_mask(m);
            if (m->mask != before) nm = 1;
        }
        __atomic_store_n(&g_relax_swept, 1, __ATOMIC_RELAXED);
        if (n || nm)
            rt_log("[HLE_INFO] kernel: frame %llu > %u (startup video over), relaxed %d pure job-worker "
                   "core mask(s) 0x100c/0x100d%s to 0x7",
                   (unsigned long long)gfx_stats().frames, RELAX_GATE_FRAMES, n,
                   nm ? " and the main thread 0x1001" : "");
    }
    unlock();
}

// ---- 《健身环大冒险》适配：job-wake 停帧现场的“定向、临时”核心掩码放宽 ----
// 背景（2026-12-01 决定性实验）：全局 XC3_RELAX_WORKER_MASK=1 能打破第 825 帧的
// Job 死锁（Job worker 被单核掩码 0x2/0x4 钉死，抢不到空闲核心），但永久放宽所有
// p40+ 单核线程会在启动界面产生可见闪烁，并触发 main+0xfe9c10 的并发空指针竞争
// （多个 worker 同时访问 NVN 录制/资源）。因此除纯 Job 工作线程（句柄
// 0x100c/0x100d，跨过第 60 帧后由 relax_worker_mask / relax_job_workers_sweep
// 永久放宽为 0x7）外，默认路径保持每个
// 线程的原始掩码不变；只有 job-wake 救援确认“slot 已投递、worker 未被唤醒
// （f8=1/q118>=1 且任务环 c4<c0）持续 >= 2 ms”时，才在唤醒现场对那一个 p44 worker
// 临时放宽：
//   1) 把原掩码保存到 nudged_saved_mask，把 t->mask 写成 0x7（Core 0/1/2 都可调度）；
//   2) 紧接着的 lock_acquire_for()->wake()->core_offer() 就能把空闲的 Core 0（或
//      其它空闲核）当场分给它，让它把被耽误的 kick/队列工作跑完；
//   3) 线程下一次交出虚拟核心（core_put：阻塞等待、让出、被抢占、退出）时立即恢复
//      原掩码并清零 nudged_saved_mask。多核并发窗口被压缩到“这一轮工作”之内，
//      后续帧不会保持放宽，从而避开启动界面的闪烁与 main+0xfe9c10 竞争。
// 两个函数都在持有内核锁 G 时调用（与 relax_worker_mask 相同），只改内核线程对象，
// 绝不改写 Guest 的 slot/task 字段。
static volatile int32_t g_relax_logs, g_unrelax_logs;

// 持有 G：对即将被 job-wake 唤醒的 worker 做一次定向放宽。重复调用无副作用。
static void job_relax_worker_mask(RtThread *t) {
    if (t->nudged_saved_mask) return;                    // 本轮已放宽：保留最早保存的原掩码
    uint64_t app = t->mask & ((1ull << NCORE) - 1);
    if (app == ((1ull << NCORE) - 1)) return;            // 本来就是 0x7：无需放宽
    uint64_t old = t->mask;                              // 有效线程掩码至少含一个应用核位，必然非 0
    t->nudged_saved_mask = old;
    t->mask = (1ull << NCORE) - 1;                       // 0x7：Core 0/1/2
    if (plat_xadd32(&g_relax_logs, 1) < 8)
        rt_log("[HLE_INFO] job-wake: temporarily relaxed stalled worker thread %#x core mask %#llx -> 0x7",
               t->handle, (unsigned long long)old);
}

// 持有 G：恢复 job-relax 保存的原掩码。core_put() 在每次交出虚拟核心时调用它，
// 因此放宽只在“从被唤醒到下一次阻塞/让出/被抢占/退出”这一段内生效。
static void job_unrelax_worker_mask(RtThread *t) {
    if (!t->nudged_saved_mask) return;                   // 没有待恢复的放宽
    uint64_t old = t->mask;
    t->mask = t->nudged_saved_mask;
    t->nudged_saved_mask = 0;
    if (plat_xadd32(&g_unrelax_logs, 1) < 8)
        rt_log("[HLE_INFO] job-wake: restored worker thread %#x core mask %#llx -> %#llx", t->handle,
               (unsigned long long)old, (unsigned long long)t->mask);
}

// ---- asynchronous preemption (XC3_ASYNC_PREEMPT, on unless 0)
// Adapted from MacNativeGames games/totk/runtime/threads.c @ 33e8fa8 (8bf0893, PR #488; MIT, Copyright (c) 2026
// MacNativeGames contributors): Horizon gives a core to a strictly better thread the moment that thread is ready.
// Here a better waiter only marks the owner, which gives the core up at its next SVC or indirect call; an owner in a
// stretch of game code with neither keeps it (XC3_CORE_DIAG: 0.5-1.1 ms of thread-time per frame, waits to 16 ms and
// more). With it on, three parts, all of which MacNativeGames found necessary:
// - The waiter interrupts the owner (plat_intr_stop) when it has waited AP_FIRST_NS, then every
//   millisecond: if the owner's host rip is in the lifted modules' code (g_gen_lo..g_gen_hi) and its host depth is 0
//   (not in a host call or SVC, nor in game code a host call made), it holds no host lock, so its rip is moved to
//   kern_ap_stub, which saves every volatile register, gives the core up like a checkpoint (kern_ap_yield) and jumps
//   back. Otherwise it is only marked, as before.
// - Priority inheritance (eff_prio): a thread owning a guest mutex counts at the priority of the best thread blocked on
//   it, for granting, kicking, preempting and yielding. Without it MacNativeGames' game stopped at its first
//   "Continue" (a better thread took the core of the low-priority owner of a mutex it then waited for).
// - Horizon's preemption disable: the SDK's spin locks (1.2.1 sdk f_70051242a8, f_7005124360 and siblings) count
//   TLR+0x100 (disable_count) while they try or hold the lock, and after clearing it call SVC 0x36 when TLR+0x102
//   (interrupt_flag) is set. Such an owner is not preempted, at a checkpoint either: interrupt_flag is set and the
//   switch happens at that SVC. Preempting it anyway hung MacNativeGames' game at "Continue" (the lock holder lost its
//   core to a thread that then spun on that lock).
// XC3_ASYNC_PREEMPT=0 keeps the old scheduling exactly: raw priorities, no interruption, no disable_count; =2 keeps
// inheritance and the preemption disable without interrupting owners.
#define AP_FIRST_NS 250000ull   // the waiter spins this long before the first interruption (most waits end sooner)
#define AP_GAP_NS 1000000ull    // and interrupts the same owner at most this often
// 《健身环大冒险》perf：first-spin 里每这么多次 pause 主动让出一次宿主 CPU（约 10–20 µs）。
// 取 2 的幂，循环里用 & (AP_SPIN_YIELD-1) 判断。
#define AP_SPIN_YIELD 1024u
static int g_ap = -1, g_ap_int;   // g_ap_int: interrupt owners (XC3_ASYNC_PREEMPT=2: inheritance and disable only)
static int g_ap_log;              // redirects logged so far (AP_LOG_N)
#define AP_LOG_N 40
static uintptr_t g_gen_lo, g_gen_hi;   // host code of the lifted modules: first and last function start
static uint64_t g_ap_sent, g_ap_taken, g_ap_host, g_ap_pc, g_ap_deferred, g_ap_fail, g_ap_spin_ok;
// 《健身环大冒险》perf：first-spin 内主动让出宿主 CPU 的次数。写者不在 G 下（自旋期间已解锁），
// 因此用 relaxed 原子加；600 帧汇总行读取它，用来判断自旋降耗是否生效、以及宿主是否真的超订。
static uint64_t g_ap_spin_yields;
// 《健身环大冒险》适配：最近一次被异步抢占重定向的 owner 现场（诊断用，原子写）。
// ap_try 成功把某个 owner 的 Host RIP 重定向到 kern_ap_stub 时记录线程句柄和该 RIP；
// job-watchdog 每秒读一次，用于在“task+0x1c=0 但 slot 仍为 f8=3”的停帧里指出
// 工作线程到底停在哪个 lifted 函数内（预期是 f_7000f40420 的普通 load test 循环）。
static uint32_t g_ap_last_owner;
static uint64_t g_ap_last_rip;
void kern_ap_stub(void);

static void ap_init(void) {
    if (g_ap >= 0) return;
    const char *e = cfg_value("XC3_ASYNC_PREEMPT");
    g_ap = strcmp(e, "0") != 0;
    g_ap_int = g_ap && strcmp(e, "2") != 0;
    if (g_ap) {
        RtModule m[16];
        int n = rt_linked_modules(m, 16);
        uintptr_t lo = UINTPTR_MAX, hi = 0;
        for (int i = 0; i < n; i++)
            for (uint64_t k = 0; k < m[i].count; k++) {
                uintptr_t f = (uintptr_t)m[i].fns[k];
                if (f < lo) lo = f;
                if (f > hi) hi = f;
            }
        const uintptr_t host[] = {(uintptr_t)kern_ap_stub, (uintptr_t)kern_checkpoint, (uintptr_t)rt_svc,
                                  (uintptr_t)rt_dispatch, (uintptr_t)rt_call};
        int bad = !n || lo >= hi;
        for (unsigned i = 0; i < sizeof host / sizeof *host; i++) bad |= host[i] >= lo && host[i] <= hi;
        if (bad) {
            rt_log("kernel: asynchronous preemption off: the lifted code range %#llx-%#llx holds host code",
                   (unsigned long long)lo, (unsigned long long)hi);
            g_ap = 0;
        } else {
            g_gen_lo = lo;
            g_gen_hi = hi;
            kern_host_track = 1;
        }
    }
    rt_log("kernel: asynchronous preemption of virtual cores %s, priority inheritance and preemption disable %s; lifted "
           "code exe+%#llx-exe+%#llx", g_ap_int ? "on" : "off", g_ap ? "on (XC3_ASYNC_PREEMPT=0 turns all off)" : "off",
           (unsigned long long)(g_gen_lo ? g_gen_lo - plat_exe_base() : 0),
           (unsigned long long)(g_gen_hi ? g_gen_hi - plat_exe_base() : 0));
}

// Horizon's priority inheritance: o counts at the priority of the best thread blocked on a guest mutex it owns (the
// owner is read from the mutex word, so it follows hand-offs). Holding G.
static int eff_prio(const RtThread *o) {
    int p = o->prio;
    for (const RtThread *w = g_wait; w; w = w->next)
        if (w->wkind == W_LOCK && w->prio < p && w->waddr &&
            (__atomic_load_n((const uint32_t *)(uintptr_t)w->waddr, __ATOMIC_RELAXED) & ~WAITERS_BIT) == o->handle)
            p = w->prio;
    return p;
}

// The priority the virtual cores go by: raw with XC3_ASYNC_PREEMPT=0, as before.
static int prio_of(const RtThread *t) { return g_ap > 0 ? eff_prio(t) : t->prio; }

// ---- 《健身环大冒险》适配：主线程“等核心”期间的临时优先级提升（默认开启） ----
// 现场机制（《健身环大冒险》专有，和《异度神剑3》的线程布局不同）：
//   - 主线程 0x1001 的核心掩码是 0x1，只能跑虚拟 Core 0，优先级 p44；
//   - 纯 Job 工作线程 0x100c/0x100d 启动后被放宽为 0x7（也能跑 Core 0），同样是 p44；
//   - 主线程等 Job 完成事件时会让出 Core 0；worker 完成收尾并 signal 完成事件后仍会继续
//     执行一段 Guest 代码，此时主线程被唤醒，但 core_offer() 只能把 Core 0 给它；
//   - core_kick() 只抢“严格更差”的持有者（op[i] <= wp[k] 直接跳过，优先级相等也不抢），
//     于是主线程必须等 worker 自己阻塞/让出核心，等待时间在一个任务阶段内没有上界。
// Horizon 的调度器对同优先级线程做时间片轮转，不会这样无限等待；这里用“等待期间按
// 高 1 级计算”（p44 -> p43）近似这一语义：
//   - 只在“主线程已排进 g_core_wait、cur_core < 0”时生效（见 wait_prio）；
//   - 主线程拿到核心后立即恢复原始优先级，不改变任何 Guest 字段，也不放宽任何线程的
//     核心掩码，因此不会引入新的并发（旧实验里“永久放宽掩码”才导致启动界面闪烁和
//     main+0xfe9c10 的并发竞争）；
//   - 被抢占的持有者仍然只在检查点（SVC / 间接调用）让出，和现有的异步抢占语义一致。
// XC3_MAIN_CORE_BOOST=0（环境变量或 xc3.ini）可关闭，用于对比验证。
static int g_main_boost = -1;   // -1 = 还没读配置
static int main_boost_on(void) {
    if (g_main_boost < 0) {
        const char *e = cfg_get("XC3_MAIN_CORE_BOOST");
        g_main_boost = !(e && (!strcmp(e, "0") || !strcmp(e, "off") || !strcmp(e, "OFF")));
        // 只打一次（第一次被调度路径调用时），方便对照 XC3_MAIN_CORE_BOOST=0 的日志。
        rt_log("[HLE_INFO] kernel: main thread displaces equal-priority core holders while it waits for a core "
               "(XC3_MAIN_CORE_BOOST=%d)", g_main_boost);
    }
    return g_main_boost;
}

// ---- 《健身环大冒险》适配：呈现线程“等核心”期间的临时优先级提升（默认开启） ----
// 现场日志（2026-12-01，保存中过渡期）：
//   kernel: frame 840: core waits: render 100 waits 266.91 ms, worst 0x100d p44 763 waits 3945.64 ms
// 呈现线程（调用 nvnQueuePresentTexture 的 Guest 线程，见 kern_core_diag_frame 对 g_render 的记录）
// 与纯 Job 工作线程同为 p44，而 core_kick() 只抢“严格更差”的持有者（op[i] <= wp[k] 直接跳过，
// 优先级相等也不抢），于是呈现线程在 core_take 慢路径里只能等 worker 自己阻塞/让出，一帧内
// 累积上百次等待。这里沿用主线程提升已经验证有效的规则：呈现线程排进 g_core_wait、尚未拿到
// 核心（cur_core < 0）期间，按高 1 级参与核心分配（p44 -> p43），同优先级的 p44 工作线程在
// 下一个检查点让出核心，消除 “render 100 waits 266.91 ms” 这类核心排队延迟。
// 与主线程提升相同：拿到核心后立即恢复原始优先级；不改任何 Guest 字段，也不放宽任何线程的
// 核心掩码，因此不会引入新的并发（旧实验里“永久放宽掩码”才导致启动界面闪烁和 main+0xfe9c10
// 的并发竞争）。XC3_RENDER_CORE_BOOST=0（环境变量或 xc3.ini）可单独关闭，用于 A/B 对比。
static int g_render_boost = -1;   // -1 = 还没读配置
static int render_boost_on(void) {
    if (g_render_boost < 0) {
        const char *e = cfg_get("XC3_RENDER_CORE_BOOST");
        g_render_boost = !(e && (!strcmp(e, "0") || !strcmp(e, "off") || !strcmp(e, "OFF")));
        // 只打印一次（第一次被调度路径调用时），方便和 XC3_MAIN_CORE_BOOST 的日志对照。
        rt_log("[HLE_INFO] kernel: the presenting thread displaces equal-priority core holders while it waits for a "
               "core (XC3_RENDER_CORE_BOOST=%d)", g_render_boost);
    }
    return g_render_boost;
}

// 等待者的“调度优先级”：主线程或呈现线程等核心时临时高 1 级（见上）。只在比较等待者时使用；
// 持有者的优先级仍用 prio_of()，保持“只有更差的持有者才让出”的原有语义。
static int wait_prio(const RtThread *w) {
    int p = prio_of(w);
    if (p > 1 && __atomic_load_n(&w->cur_core, __ATOMIC_RELAXED) < 0) {
        int boost = 0;
        RtThread *mt = __atomic_load_n(&g_main, __ATOMIC_RELAXED);
        if (mt && w == mt && main_boost_on()) boost = 1;
        if (!boost) {   // 呈现线程与主线程可能是同一个线程：只降 1 级，不重复叠加
            RtThread *rt = __atomic_load_n(&g_render, __ATOMIC_RELAXED);
            if (rt && w == rt && render_boost_on()) boost = 1;
        }
        if (boost) p--;
    }
    return p;
}

// TLR+0x100 disable_count, +0x102 interrupt_flag (any thread may read them; the flag is set from outside as the
// kernel does).
static volatile uint16_t *ap_tlr(const RtThread *t) { return (volatile uint16_t *)(t->tlr + 0x100); }
static int ap_disabled(const RtThread *t) { return g_ap > 0 && ap_tlr(t)[0]; }

// The vector registers kern_ap_stub keeps: YMM0-15 in a build for x86-64-v3, where the lifted code uses AVX; XMM0-15
// in one for x86-64-v2 (tools/build_game.py --cpu v2, for CPUs without AVX2), which may run on a CPU without AVX at all
// and whose code never touches the upper halves. Slot n is at 64 + 32n either way.
#define AP_VEC_SLOTS(X) X(0, 64) X(1, 96) X(2, 128) X(3, 160) X(4, 192) X(5, 224) X(6, 256) X(7, 288) X(8, 320) \
    X(9, 352) X(10, 384) X(11, 416) X(12, 448) X(13, 480) X(14, 512) X(15, 544)
#ifdef __AVX__
#define AP_SAVE_ONE(n, off) "    vmovdqa %ymm" #n ", " #off "(%rsp)\n"
#define AP_LOAD_ONE(n, off) "    vmovdqa " #off "(%rsp), %ymm" #n "\n"
#define AP_VZEROUPPER "    vzeroupper\n"
#else
#define AP_SAVE_ONE(n, off) "    movdqa %xmm" #n ", " #off "(%rsp)\n"
#define AP_LOAD_ONE(n, off) "    movdqa " #off "(%rsp), %xmm" #n "\n"
#define AP_VZEROUPPER ""
#endif
#define AP_SAVE_VECTORS AP_VEC_SLOTS(AP_SAVE_ONE)
#define AP_LOAD_VECTORS AP_VEC_SLOTS(AP_LOAD_ONE)

// kern_ap_stub: entered in place of the interrupted instruction of top-level game code. It keeps every register the
// game code may have live (volatile GPRs, flags, the vector registers, MXCSR; the C calls preserve the rest), gives the core up
// in kern_ap_yield and jumps back to kern_ap_rip(), whose value it first stores in the return slot it reserved at
// entry, so a stack walk sees the interrupted function as its caller. No ret: the jump keeps call/return pairs
// balanced. The waiter never writes the owner's stack.
#ifdef _WIN32
__asm__(".text\n"
        ".globl kern_ap_stub\n"
        ".def kern_ap_stub; .scl 2; .type 32; .endef\n"
        ".p2align 4\n"
        "kern_ap_stub:\n"
        ".seh_proc kern_ap_stub\n"
        "    leaq -8(%rsp), %rsp\n"   // not sub: the flags are still the interrupted code's until pushfq
        ".seh_stackalloc 8\n"
        "    pushfq\n"
        ".seh_stackalloc 8\n"
        "    pushq %rax\n"
        ".seh_pushreg %rax\n"
        "    pushq %rcx\n"
        ".seh_pushreg %rcx\n"
        "    pushq %rdx\n"
        ".seh_pushreg %rdx\n"
        "    pushq %r8\n"
        ".seh_pushreg %r8\n"
        "    pushq %r9\n"
        ".seh_pushreg %r9\n"
        "    pushq %r10\n"
        ".seh_pushreg %r10\n"
        "    pushq %r11\n"
        ".seh_pushreg %r11\n"
        "    pushq %rbp\n"
        ".seh_pushreg %rbp\n"
        "    movq %rsp, %rbp\n"
        ".seh_setframe %rbp, 0\n"
        ".seh_endprologue\n"
        "    andq $-32, %rsp\n"
        "    subq $576, %rsp\n"   // 0: shadow space, 32: MXCSR saved, 36: MXCSR default, 64: vector registers
        AP_SAVE_VECTORS
        "    stmxcsr 32(%rsp)\n"
        "    movl $0x1f80, 36(%rsp)\n"
        "    ldmxcsr 36(%rsp)\n"
        "    cld\n"
        AP_VZEROUPPER
        "    call kern_ap_rip\n"
        "    movq %rax, 72(%rbp)\n"   // the return slot: rbp + 8 pushes + pushfq
        "    call kern_ap_yield\n"
        "    ldmxcsr 32(%rsp)\n"
        AP_LOAD_VECTORS
        "    movq %rbp, %rsp\n"
        "    popq %rbp\n"
        "    popq %r11\n"
        "    popq %r10\n"
        "    popq %r9\n"
        "    popq %r8\n"
        "    popq %rdx\n"
        "    popq %rcx\n"
        "    popq %rax\n"
        "    popfq\n"
        "    leaq 8(%rsp), %rsp\n"
        "    jmpq *-8(%rsp)\n"
        ".seh_endproc\n");
#else
// The System V version: rsi and rdi are volatile there too, and the interrupted code may keep data in the 128 bytes
// below its stack pointer (the red zone), so the return slot and the saves go below that. Without a red zone in the
// way the slot is at entry - 136; the exit restores rsp to the entry value and jumps through the slot.
__asm__(".text\n"
        ".globl kern_ap_stub\n"
        ".type kern_ap_stub, @function\n"
        ".p2align 4\n"
        "kern_ap_stub:\n"
        "    .cfi_startproc\n"
        "    leaq -136(%rsp), %rsp\n"   // not sub: the flags are still the interrupted code's until pushfq
        "    pushfq\n"
        "    pushq %rax\n"
        "    pushq %rcx\n"
        "    pushq %rdx\n"
        "    pushq %rsi\n"
        "    pushq %rdi\n"
        "    pushq %r8\n"
        "    pushq %r9\n"
        "    pushq %r10\n"
        "    pushq %r11\n"
        "    pushq %rbp\n"
        "    movq %rsp, %rbp\n"
        "    andq $-32, %rsp\n"
        "    subq $576, %rsp\n"   // 32: MXCSR saved, 36: MXCSR default, 64: vector registers
        AP_SAVE_VECTORS
        "    stmxcsr 32(%rsp)\n"
        "    movl $0x1f80, 36(%rsp)\n"
        "    ldmxcsr 36(%rsp)\n"
        "    cld\n"
        AP_VZEROUPPER
        "    call kern_ap_rip\n"
        "    movq %rax, 88(%rbp)\n"   // the return slot: rbp + 10 pushes + pushfq
        "    call kern_ap_yield\n"
        "    ldmxcsr 32(%rsp)\n"
        AP_LOAD_VECTORS
        "    movq %rbp, %rsp\n"
        "    popq %rbp\n"
        "    popq %r11\n"
        "    popq %r10\n"
        "    popq %r9\n"
        "    popq %r8\n"
        "    popq %rdi\n"
        "    popq %rsi\n"
        "    popq %rdx\n"
        "    popq %rcx\n"
        "    popq %rax\n"
        "    popfq\n"
        "    leaq 136(%rsp), %rsp\n"
        "    jmpq *-136(%rsp)\n"
        "    .cfi_endproc\n"
        ".size kern_ap_stub, .-kern_ap_stub\n");
#endif

enum { AP_NONE, AP_RETRY, AP_SENT };

// The waiter w interrupts its target owner if that runs top-level game code (holding G; the owner is stopped only
// between plat_intr_stop and plat_intr_resume, during which nothing here takes a lock).
static int ap_try(RtThread *w) {
    RtThread *o = w->target;
    if (!o || o->cur_core < 0 || !o->preempt) return AP_NONE;
    if (!o->hthr || o->ap_pending) return AP_RETRY;
    volatile uint16_t *tl = ap_tlr(o);
    if (__atomic_load_n(&o->host_depth, __ATOMIC_RELAXED) > 0) {
        g_ap_host++;
        return AP_RETRY;
    }
    if (tl[0]) {   // preemption disabled: SVC 0x36 switches
        tl[1] = 1;
        g_ap_deferred++;
        return AP_RETRY;
    }
    uint64_t now = kern_now_ns();
    if (o->ap_last && now - o->ap_last < AP_GAP_NS) return AP_RETRY;
    o->ap_last = now;
    uint64_t rip, rsp;
    if (!plat_intr_stop(o->hthr, &rip, &rsp)) {
        g_ap_fail++;
        return AP_RETRY;
    }
    int r = AP_RETRY;
    uint64_t to = 0;
    if (rip < g_gen_lo || rip > g_gen_hi)
        g_ap_pc++;
    else if (__atomic_load_n(&o->host_depth, __ATOMIC_RELAXED) > 0)
        g_ap_host++;
    else if (tl[0]) {
        tl[1] = 1;
        g_ap_deferred++;
    } else {
        o->ap_rip = rip;
        o->ap_pending = 1;
        to = (uint64_t)(uintptr_t)kern_ap_stub;
    }
    if (!plat_intr_resume(o->hthr, to)) {
        o->ap_pending = 0;
        g_ap_fail++;
    } else if (to) {
        g_ap_sent++;
        // 《健身环大冒险》适配：记录被抢占的 owner 现场，供 job-watchdog 的停帧诊断使用。
        // 这里在持有 G 时写、读端用原子读；只存两个标量，不影响抢占路径。
        __atomic_store_n(&g_ap_last_owner, o->handle, __ATOMIC_RELAXED);
        __atomic_store_n(&g_ap_last_rip, rip, __ATOMIC_RELAXED);
        r = AP_SENT;
    }
    if (r == AP_SENT && g_ap_log < AP_LOG_N) {
        g_ap_log++;
        // 《健身环大冒险》适配：把被中断的 Host RIP 反查成 Guest 函数起点，并给出
        // “在生成函数内的 Host 偏移”。以前只有 exe+0x...，无法区分工作线程停在
        // f_7000f40420 的入口（GetTlsValue thunk）还是环形队列自旋锁。
        char gs[160] = "?";
        uint64_t gfn = rt_host_fn_guest(o->ap_rip);
        uintptr_t hstart = rt_host_fn_start(o->ap_rip);
        if (gfn) ldr_describe(gfn, gs, sizeof gs);
        // 如果被中断的是 Job 任务体（x21=task、x20=slot 正是 f_7000f40420 的寄存器布局），
        // 顺便读取 task+0x1c 自旋锁和 slot+0xf8 状态。这样每条 interrupt 日志都能回答
        // “worker 被踢下核心时锁到底是 0 还是 1”：
        //   - task+0x1c=1 → 它正在锁上自旋/持锁，重点查释放路径；
        //   - task+0x1c=0 → 锁已经释放。如果 slot+0xf8 仍为 3，说明工作线程不是被锁挡住，
        //     而是卡在 f_7000f40420 的普通 LDR test 循环里（main+0xf404a8）：宿主 clang
        //     把循环里的普通 Guest load 当成 loop-invariant 提升到了循环外（LICM），
        //     第一次读到 1 之后就永远读不到释放后的 0。runtime/cpu.h 已把 LDn 改成
        //     relaxed 原子读来阻止这种提升；这条日志在修复后只应在真正的锁竞争时出现。
        const Cpu *oc = o->cur;
        int t1c = -1, sf8 = -1;
        if (oc && gfn == 0x7000f40420ull) {   // 只对 Job 任务体 f_7000f40420 解释 x20/x21
            if (oc->x[21] && plat_mem_readable(oc->x[21] + 0x1c, 4))
                t1c = (int)__atomic_load_n((const uint32_t *)(uintptr_t)(oc->x[21] + 0x1c), __ATOMIC_RELAXED);
            if (oc->x[20] && plat_mem_readable(oc->x[20] + 0xf8, 4))
                sf8 = (int)__atomic_load_n((const uint32_t *)(uintptr_t)(oc->x[20] + 0xf8), __ATOMIC_RELAXED);
        }
        rt_log("kernel: interrupt %#x p%d at exe+%#llx (~%s+%#llx) rsp %#llx for %#x p%d; slot f8=%d task+0x1c=%d",
               o->handle, o->prio, (unsigned long long)(o->ap_rip - plat_exe_base()), gs,
               (unsigned long long)(hstart ? o->ap_rip - hstart : 0), (unsigned long long)rsp, w->handle, w->prio,
               sf8, t1c);
    }
    return r;
}

// ---- XC3_CORE_DIAG=1: why ready threads wait for a virtual core, and for how long
// Each core wait is split into classes: the owner asked to give the core up ran game code (DG_GAME, the part an
// asynchronous preemption would remove), was in a host call or SVC that kept the core (DG_HOST), every owner the waiter
// may displace was of better or equal priority (DG_EQ: Horizon waits too), or the worse owners were claimed by better
// waiters (DG_NOCORE). Per 60 presents: time per frame and a wait-length histogram per class, the owners that cost
// most; a line per present over 25 ms; a line per wait with over 2 ms of DG_GAME (where the owner reached its
// checkpoint), and one host RIP sample of the owner per such wait (exe RVA, for xc3.map).
enum { DG_GAME, DG_HOST, DG_EQ, DG_NOCORE, DG_N };
static const char *const dg_name[DG_N] = {"game", "host", "eq", "nocore"};
#define DG_NB 8   // wait lengths: < 0.05, 0.25, 1, 2, 4, 8, 16 ms, longer
static const uint64_t dg_edge[DG_NB - 1] = {50000, 250000, 1000000, 2000000, 4000000, 8000000, 16000000};
#define DG_LONG_LINES 400
#define DG_SAMPLES 600
#define DG_OWN 32
int kern_host_track;
static int g_diag = -1;
typedef struct {
    uint64_t ns[DG_N], n[DG_N], hist[DG_N][DG_NB];                    // this window
    struct { uint32_t h; int prio, cls; uint64_t ns; } own[DG_OWN];   // this window: owners by class
    uint64_t long_frames, long_game_frames;
} DgWindow;
static DgWindow g_dgw;
static uint64_t g_dgf[DG_N], g_dgfr[DG_N];   // this frame: all threads, the render thread
static uint64_t g_dg_samples, g_dg_lines, g_sync36, g_sync36_flag;

static void diag_init(void) {
    if (g_diag >= 0) return;
    const char *e = cfg_get("XC3_CORE_DIAG");
    g_diag = e && *e && strcmp(e, "0");
    if (g_diag) {
        kern_host_track = 1;
        rt_log("core-diag: on (XC3_CORE_DIAG)");
    }
}

int kern_core_diag_on(void) { return g_diag > 0; }

// A tracked host call or SVC returned to depth 0 with a preempt request pending (host.h); on the thread itself.
void kern_host_left(void *thread) {
    RtThread *t = thread;
    if (g_diag > 0 && t->dg_kick && t->dg_host_kick && !t->dg_host_end) t->dg_host_end = kern_now_ns();
}

static int dg_in_host(const RtThread *o) { return __atomic_load_n(&o->host_depth, __ATOMIC_RELAXED) > 0; }

static void dg_add(const RtThread *w, int cls, uint64_t ns, uint32_t oh, int oprio) {
    if (!ns) return;
    g_dgw.ns[cls] += ns;
    g_dgf[cls] += ns;
    if (w == g_render) g_dgfr[cls] += ns;
    if (!oh) return;
    int i = 0;
    for (; i < DG_OWN && g_dgw.own[i].ns; i++)
        if (g_dgw.own[i].h == oh && g_dgw.own[i].cls == cls) break;
    if (i == DG_OWN) return;
    g_dgw.own[i].h = oh;
    g_dgw.own[i].prio = oprio;
    g_dgw.own[i].cls = cls;
    g_dgw.own[i].ns += ns;
}

// The waiter's class at the start of its wait, after core_kick claimed (or did not claim) an owner for it.
static int dg_class0(const RtThread *t) {
    if (t->target) return dg_in_host(t->target) ? DG_HOST : DG_GAME;
    for (int i = 0; i < NCORE; i++)
        if (core_allowed(t, i) && g_core_owner[i] && g_core_owner[i]->prio > t->prio) return DG_NOCORE;
    return DG_EQ;
}

// The waiter got a core: split [dg_since, now] by what the owner that released it did after its preempt request.
static void dg_done(RtThread *t) {
    uint64_t now = kern_now_ns(), t0 = t->dg_since, w = now - t0;
    t->dg_since = 0;
    if (!t0) return;
    const struct DgRel *r = &t->dg_rel;
    uint64_t part[DG_N] = {0};
    uint32_t oh = t->target ? t->target->handle : r->h;
    int oprio = t->target ? t->target->prio : r->prio;
    if (r->pre && r->kick) {
        uint64_t k = r->kick > t0 ? (r->kick < now ? r->kick : now) : t0;
        part[t->dg_cls] += k - t0;
        if (r->host) {
            uint64_t he = r->host_end > k && r->host_end < now ? r->host_end : now;
            part[DG_HOST] += he - k;
            part[DG_GAME] += now - he;
        } else
            part[DG_GAME] += now - k;
        oh = r->h;
        oprio = r->prio;
    } else
        part[t->dg_cls] += w;
    int top = 0;
    for (int c = 0; c < DG_N; c++) {
        dg_add(t, c, part[c], oh, oprio);
        if (part[c] > part[top]) top = c;
    }
    int b = 0;
    while (b < DG_NB - 1 && w >= dg_edge[b]) b++;
    g_dgw.n[top]++;
    g_dgw.hist[top][b]++;
    if ((part[DG_GAME] >= 2000000 || part[DG_HOST] >= 2000000) && g_dg_lines < DG_LONG_LINES) {
        g_dg_lines++;
        char a[128], l[128];
        rt_log("core-diag: wait %.2f ms (game %.2f host %.2f): %#x p%d mask %llx; released by %#x p%d%s at %s lr %s",
               w / 1e6, part[DG_GAME] / 1e6, part[DG_HOST] / 1e6, t->handle, t->prio, (unsigned long long)t->mask, r->h,
               r->prio, r->pre ? " (preempted)" : "", r->pc ? ldr_describe(r->pc, a, sizeof a) : "-",
               r->lr ? ldr_describe(r->lr, l, sizeof l) : "-");
    }
    t->target = NULL;
    memset(&t->dg_rel, 0, sizeof t->dg_rel);
}

// Once per long DG_GAME or DG_HOST wait: where the owner's host thread runs (module and offset), its latest SVC and
// its guest lr. Holding G; the owner is resumed before anything that could take a lock it holds.
static void dg_sample(RtThread *t) {
    RtThread *o = t->target;
    if (!o || o->cur_core < 0 || !o->hthr || g_dg_samples >= DG_SAMPLES) return;
    uint64_t rip, rsp;
    if (!plat_intr_stop(o->hthr, &rip, &rsp)) return;
    int depth = __atomic_load_n(&o->host_depth, __ATOMIC_RELAXED);
    plat_intr_resume(o->hthr, 0);
    g_dg_samples++;
    char mn[256] = "?";
    uintptr_t m = 0;
    plat_module_of((uintptr_t)rip, mn, sizeof mn, &m);
    char lr[128];
    rt_log("core-diag: sample owner %#x p%d depth %d rip %s+%#llx, last svc %#x, guest lr %s (waiter %#x p%d, %s, "
           "%.2f ms)", o->handle, o->prio, depth, mn, (unsigned long long)(rip - m), o->dg_svc,
           o->cur ? ldr_describe(o->cur->x[30], lr, sizeof lr) : "-", t->handle, t->prio,
           t->dg_cls == DG_HOST ? "host" : "game", (kern_now_ns() - t->dg_since) / 1e6);
}


// perf_present, every present: a line for a present over 25 ms, the 60-present summary.
void kern_core_diag_frame(uint64_t frame, uint64_t interval_ns) {
    // 《健身环大冒险》perf 归因：每个 Present 都记住呈现线程（调用 nvnQueuePresentTexture 的 Guest
    // 线程）。原来只有 XC3_CORE_DIAG / trace=sched 打开时才设置 g_render，perf 运行下无法把
    // “核心等待”归到呈现线程身上；这里只在变化时原子写一次（诊断读取者可能不持有 G）。
    if (tcur && __atomic_load_n(&g_render, __ATOMIC_RELAXED) != tcur)
        __atomic_store_n(&g_render, tcur, __ATOMIC_RELAXED);
    // 《健身环大冒险》：延迟解锁的日志放在 Present 路径（调度热路径只做原子读写，见 cores_enabled）。
    // g_late_free_unlocked 由 cores_enabled() 在 frames >= 1400 时原子置位；这里只打印一次。
    if (g_late_free_unlocked && !__atomic_exchange_n(&g_late_free_logged, 1, __ATOMIC_RELAXED))
        rt_log("[HLE_INFO] kernel: frame %llu: late free_cores enabled for 3D scene (virtual-core gate off; every "
               "guest thread runs on its own host thread)", (unsigned long long)frame);
    // 《健身环大冒险》适配：每 120 个 Present 汇总一次“谁在为虚拟核心排队、排了多久”。
    // core_take 的慢路径只在开始/结束各读一次时钟，这里（持有 G）遍历线程表汇总并清零，
    // 正常路径没有日志和格式化开销。窗口取 120 帧而不是异步抢占统计的 600 帧：3D 主界面
    // 掉到 8.5 fps 时 600 帧要 70 秒，一次测试可能一行都打不出来；120 帧在 8.5 fps 下约
    // 14 秒、60 fps 下约 2 秒，足够定位且不会刷屏。判读方法：
    //   - main 的等待时间接近帧间隔 → 主线程确实被核心调度卡住（本次 wait_prio 提升
    //     针对的就是这种场景，可用 XC3_MAIN_CORE_BOOST=0 对比）；
    //   - render 的等待时间接近帧间隔 → 呈现线程被核心调度卡住（wait_prio 对 g_render 的
    //     提升针对这种场景，可用 XC3_RENDER_CORE_BOOST=0 对比）；这一行同时给出呈现线程的
    //     句柄与优先级，用来确认它确实与 Job worker 同为 p44、提升后能抢占同优先级持有者；
    //   - main 接近 0、某个 worker 很大 → 瓶颈在 worker 拿不到核心，继续按该线程的
    //     掩码/优先级分析（掩码受限会同时打印 mask-limited 警告）；行内新增的 mask / miss
    //     给出该线程的核心掩码，以及“有核心空闲、但空闲核在该掩码之外”的等待次数——
    //     0x101e（p43，mask=0x4）若 miss 很大，说明它的 6 秒等待来自单核掩码，而不是被
    //     更高优先级长期占核；
    //   - 全部接近 0 → 掉帧不是虚拟核心调度造成的，应转向 Guest 计算量或 GPU 方向。
    if (frame && frame % 120 == 0) {
        struct { uint32_t h; int prio; uint64_t mask; uint64_t ns; uint32_t n, ml; } top[2] = {{0}};
        uint64_t all_ns = 0, main_ns = 0, render_ns = 0;
        uint32_t all_n = 0, main_n = 0, render_n = 0;
        RtThread *rt = __atomic_load_n(&g_render, __ATOMIC_RELAXED);
        uint32_t render_h = 0;   // 《健身环大冒险》诊断：呈现线程的句柄/优先级/掩码，配合等待时间判断提升是否生效
        int render_p = 0;
        uint64_t render_m = 0;
        lock();
        for (RtThread *tt = g_all; tt; tt = tt->all) {
            if (tt == rt) render_h = tt->handle, render_p = tt->prio, render_m = tt->mask;   // 没等待也记录身份
            uint32_t n = tt->cw_n;
            if (!n && !tt->cw_ns) continue;
            all_ns += tt->cw_ns, all_n += n;
            if (tt->is_main) main_ns = tt->cw_ns, main_n = n;
            // 《健身环大冒险》perf：呈现线程自己等核心的时间——如果它接近帧间隔，
            // 8 fps 就是虚拟核心调度造成的，而不是 Guest 计算量。
            if (tt == rt) render_ns = tt->cw_ns, render_n = n;
            for (int i = 0; i < 2; i++) {   // 只保留等待时间最长的两个线程
                if (tt->cw_ns <= top[i].ns) continue;
                for (int k = 1; k > i; k--) top[k] = top[k - 1];
                top[i].h = tt->handle, top[i].prio = tt->prio, top[i].mask = tt->mask;
                top[i].ns = tt->cw_ns, top[i].n = n, top[i].ml = tt->cw_ml;
                break;
            }
            tt->cw_ns = 0, tt->cw_n = 0, tt->cw_ml = 0;
        }
        unlock();
        rt_log("kernel: frame %llu: core waits: main %u waits %.2f ms, render %#x p%d mask %#llx %u waits %.2f ms, "
               "worst %#x p%d mask %#llx miss %u %u waits %.2f ms, %#x p%d mask %#llx miss %u %u waits %.2f ms; "
               "all %u waits %.2f ms",
               (unsigned long long)frame, main_n, main_ns / 1e6,
               render_h, render_p, (unsigned long long)render_m, render_n, render_ns / 1e6,
               top[0].h, top[0].prio, (unsigned long long)top[0].mask, top[0].ml, top[0].n, top[0].ns / 1e6,
               top[1].h, top[1].prio, (unsigned long long)top[1].mask, top[1].ml, top[1].n, top[1].ns / 1e6,
               all_n, all_ns / 1e6);
    }
    if (g_ap > 0 && frame && frame % 600 == 0) {   // XC3_ASYNC_PREEMPT counters since the start
        lock();
        uint64_t v[9] = {g_ap_sent, g_ap_taken, g_ap_host, g_ap_pc, g_ap_deferred, g_ap_fail, g_ap_spin_ok, g_sync36,
                         __atomic_load_n(&g_ap_spin_yields, __ATOMIC_RELAXED)};
        unlock();
        rt_log("kernel: frame %llu: asynchronous preemption: %llu interrupted, %llu cores given up there; refused: "
               "%llu in a host call, %llu outside game code, %llu preemption disabled, %llu failed; %llu waits ended "
               "in the first spin (%llu host yields); SVC 0x36 %llu",
               (unsigned long long)frame, (unsigned long long)v[0], (unsigned long long)v[1], (unsigned long long)v[2],
               (unsigned long long)v[3], (unsigned long long)v[4], (unsigned long long)v[5], (unsigned long long)v[6],
               (unsigned long long)v[8], (unsigned long long)v[7]);
    }
    if (g_diag <= 0) return;
    DgWindow w;
    uint64_t f[DG_N], fr[DG_N], s36, s36f;
    lock();
    g_render = tcur;
    memcpy(f, g_dgf, sizeof f);
    memcpy(fr, g_dgfr, sizeof fr);
    memset(g_dgf, 0, sizeof g_dgf);
    memset(g_dgfr, 0, sizeof g_dgfr);
    int lng = interval_ns > 25000000ull;
    if (lng) {
        g_dgw.long_frames++;
        if (f[DG_GAME] > 1000000) g_dgw.long_game_frames++;
    }
    int rep = frame && frame % 60 == 0;
    if (rep) {
        w = g_dgw;
        memset(&g_dgw, 0, sizeof g_dgw);
    }
    s36 = g_sync36;
    s36f = g_sync36_flag;
    unlock();
    if (lng)
        rt_log("core-diag: frame %llu: %.1f ms; core wait game %.2f host %.2f eq %.2f nocore %.2f ms; render thread game "
               "%.2f host %.2f eq %.2f nocore %.2f ms",
               (unsigned long long)frame, interval_ns / 1e6, f[0] / 1e6, f[1] / 1e6, f[2] / 1e6, f[3] / 1e6,
               fr[0] / 1e6, fr[1] / 1e6, fr[2] / 1e6, fr[3] / 1e6);
    if (!rep) return;
    char s[1024];
    int o = 0;
    for (int c = 0; c < DG_N; c++) {
        o += snprintf(s + o, sizeof s - o, "%s %.3f ms/frame %llu waits [", dg_name[c], w.ns[c] / 60e6,
                      (unsigned long long)w.n[c]);
        for (int b = 0; b < DG_NB; b++)
            o += snprintf(s + o, sizeof s - o, "%s%llu", b ? " " : "", (unsigned long long)w.hist[c][b]);
        o += snprintf(s + o, sizeof s - o, "]%s", c < DG_N - 1 ? "; " : "");
    }
    rt_log("core-diag: frames %llu-%llu: %s; long frames %llu (game wait > 1 ms in %llu); SVC 0x36 %llu (flag set %llu)",
           (unsigned long long)frame - 59, (unsigned long long)frame, s, (unsigned long long)w.long_frames,
           (unsigned long long)w.long_game_frames, (unsigned long long)s36, (unsigned long long)s36f);
    o = 0;
    for (int k = 0; k < 6; k++) {
        int bi = -1;
        for (int i = 0; i < DG_OWN; i++)
            if (w.own[i].ns && (bi < 0 || w.own[i].ns > w.own[bi].ns)) bi = i;
        if (bi < 0) break;
        o += snprintf(s + o, sizeof s - o, " %#x p%d %s %.3f;", w.own[bi].h, w.own[bi].prio, dg_name[w.own[bi].cls],
                      w.own[bi].ns / 60e6);
        w.own[bi].ns = 0;
    }
    if (o) rt_log("core-diag: owners (ms/frame):%s", s);
}

static void core_count(void) {
    int n = 0;
    for (int i = 0; i < NCORE; i++) n += g_core_owner[i] != NULL;
    if (n > g_held_max) g_held_max = n;
}

// ---- 《健身环大冒险》适配：唤醒时立即分配空闲虚拟核心 ----
// wake() 把线程从等待队列摘下后，该线程还要等宿主调度器把它切回来，才会在
// block() -> core_take() 里挑一个虚拟核心。主线程 signal Job 完成事件的现场里，
// 这段宿主唤醒延迟足够别的线程（例如音频 p43）把刚空闲的核心抢走，被唤醒的
// worker 只能继续排队，一帧里累积几次就是掉帧。
// 这里在唤醒的同一时刻、持有 G 锁，直接替被唤醒线程占好一个允许的空闲核心
// （理想核优先）。SVC 0x35 (SignalToAddress) 和 SVC 0x11 (SignalEvent) 的唤醒
// 都经过 wake()，所以两者都会立即获得这一行为；core_take() 看到 cur_core >= 0
// 就直接开始运行，不再重新竞争核心。
static void core_offer(RtThread *w) {
    // cores_enabled() 现在只做原子读写（不再在唤醒路径打印日志或遍历核心等待链表）。
    if (w->cur_core >= 0 || !cores_enabled()) return;   // 已持有核心 / 虚拟核心门控关闭
    int c = w->core >= 0 && w->core < NCORE && core_allowed(w, w->core) && !g_core_owner[w->core] ? w->core : -1;
    for (int i = 0; c < 0 && i < NCORE; i++)
        if (core_allowed(w, i) && !g_core_owner[i]) c = i;
    if (c < 0) return;   // 没有允许它的空闲核心：照旧在 core_take 里排队
    w->cur_core = c;
    g_core_owner[c] = w;
    core_count();
    if (rt_trace & RT_TRACE_SCHED) w->grant_at = kern_now_ns();
}

static struct DgRel g_dg_rel;   // XC3_CORE_DIAG: the owner core_put is releasing, for core_grant

static void core_grant(int c) {
    RtThread *b = NULL, **bp = NULL;
    int bpri = 0;
    for (RtThread **p = &g_core_wait; *p; p = &(*p)->cnext) {
        if (!core_allowed(*p, c)) continue;
        int pr = wait_prio(*p);   // 主线程等核心期间按高 1 级参与核心分配（见 wait_prio）
        if (!b || pr < bpri || (pr == bpri && (*p)->cseq < b->cseq)) {
            b = *p;
            bp = p;
            bpri = pr;
        }
    }
    if (!b) return;
    *bp = b->cnext;
    b->cnext = NULL;
    b->cur_core = c;
    g_core_owner[c] = b;
    core_count();
    if (g_diag > 0) b->dg_rel = g_dg_rel;
    if (rt_trace & RT_TRACE_SCHED) b->grant_at = kern_now_ns();
    plat_cond_signal(&b->cv);
}

static void core_put(RtThread *t) {
    if (t->cur_core < 0) return;
    // 《健身环大冒险》适配：本轮工作结束/交出核心时恢复 job-wake 定向放宽前的掩码，
    // 把多核并发窗口限制在“这一轮工作”内（见 job_relax_worker_mask 的说明）。
    job_unrelax_worker_mask(t);
    int c = t->cur_core;
    if (t->preempt && t->pre_since) {   // sched trace: time from the preempt request to this release
        uint64_t d = kern_now_ns() - t->pre_since;
        g_pre_n++;
        g_pre_ns += d;
        if (d > g_pre_max) g_pre_max = d;
        t->npre++;
    }
    t->pre_since = 0;
    if (g_diag > 0) {
        g_dg_rel = (struct DgRel){.kick = t->dg_kick, .host_end = t->dg_host_end, .pc = t->dg_pc, .lr = t->dg_lr,
                                  .host = t->dg_host_kick, .pre = t->preempt, .prio = t->prio, .h = t->handle};
        t->dg_kick = t->dg_host_end = t->dg_pc = t->dg_lr = 0;
        t->dg_host_kick = 0;
    }
    t->cur_core = -1;
    t->preempt = 0;
    g_core_owner[c] = NULL;
    core_grant(c);
}

// Whether a waiter better than t may run on core c.
static int core_better_waiter(const RtThread *t, int c) {
    int tp = prio_of(t);
    for (const RtThread *w = g_core_wait; w; w = w->cnext)
        // 等待者用 wait_prio：主线程等核心期间视为高 1 级（见 wait_prio 的说明），
        // 这样同优先级的 p44 Job worker 也会在下一个检查点让出 Core 0。
        if (core_allowed(w, c) && wait_prio(w) < tp) return 1;
    return 0;
}

// Asks holders to give their cores up, one holder per waiter: waiters best first, each claims the worst holder worse
// than itself on a core it may run on that no better waiter claimed (a request already pending is reused). Asking
// every worse holder made several drop their cores for one waiter; the spare cores went to worse waiters, which asked
// again.
static void core_kick(void) {
    RtThread *w[64];
    int wp[64], op[NCORE], n = 0, claimed = 0;
    for (int i = 0; i < NCORE; i++) op[i] = g_core_owner[i] ? prio_of(g_core_owner[i]) : 0;
    for (RtThread *p = g_core_wait; p && n < 64; p = p->cnext) {
        int i = n++, pp = wait_prio(p);   // 主线程等核心期间按高 1 级排序/认领（见 wait_prio）
        for (; i > 0 && (wp[i - 1] > pp || (wp[i - 1] == pp && w[i - 1]->cseq > p->cseq)); i--) {
            w[i] = w[i - 1];
            wp[i] = wp[i - 1];
        }
        w[i] = p;
        wp[i] = pp;
    }
    for (int k = 0; k < n && claimed != (1 << NCORE) - 1; k++) {
        int v = -1;
        for (int i = 0; i < NCORE; i++) {
            RtThread *o = g_core_owner[i];
            if ((claimed >> i & 1) || !core_allowed(w[k], i) || !o || op[i] <= wp[k]) continue;
            RtThread *b = v < 0 ? NULL : g_core_owner[v];
            if (!b || op[i] > op[v] || (op[i] == op[v] && o->preempt && !b->preempt)) v = i;
        }
        if (v < 0) continue;
        claimed |= 1 << v;
        RtThread *o = g_core_owner[v];
        w[k]->target = o;
        if (o->preempt) continue;
        if (rt_trace & RT_TRACE_SCHED) {
            o->pre_since = kern_now_ns();
            g_pre_req++;
        }
        if (g_diag > 0) {
            o->dg_kick = kern_now_ns();
            o->dg_host_kick = dg_in_host(o);
            o->dg_host_end = 0;
        }
        __atomic_store_n(&o->preempt, 1, __ATOMIC_RELEASE);
    }
}

// 《健身环大冒险》适配：结算一次“等虚拟核心”的耗时（core_take 慢路径开始计时）。
// 只在拿到核心时累加两个整数，不打印日志；每 120 帧由 kern_core_diag_frame 汇总，
// 用来回答“3D 主界面掉帧时，主线程/哪个线程真的在为虚拟核心排队”。
static void cw_end(RtThread *t) {
    if (!t->cw_t0) return;
    t->cw_ns += kern_now_ns() - t->cw_t0;
    t->cw_n++;
    t->cw_t0 = 0;
}

// 《健身环大冒险》适配：把线程从虚拟核心等待链表中摘下（持有 G）。
// 3D 主菜单帧门限到达后，排队中的线程不再需要虚拟核心；等待循环发现门控已关闭时调用。
static void core_wait_unlink(RtThread *t) {
    for (RtThread **p = &g_core_wait; *p; p = &(*p)->cnext)
        if (*p == t) {
            *p = t->cnext;
            t->cnext = NULL;
            return;
        }
    t->cnext = NULL;   // 正常不会走到：若 core_grant 已授予核心，等待循环会先看到 cur_core >= 0
}

static void core_take(RtThread *t) {
    if (t->cur_core >= 0) {
        // 《健身环大冒险》适配：唤醒路径 core_offer() 已经替本线程占好核心，这里不再重新竞争，
        // 只补上 sched/core-diag 的记账（dg_since 为 0 时 dg_done 什么也不做，授予延迟照常统计）。
        if (g_diag > 0) dg_done(t);
        if (t->grant_at) {
            uint64_t d = kern_now_ns() - t->grant_at;
            t->lg_ns += d;
            t->lg_n++;
            if (d > t->lg_max) t->lg_max = d;
            t->grant_at = 0;
        }
        t->target = NULL;
        acct(t, S_RUN);
        return;
    }
    if (!cores_enabled()) {
        acct(t, S_RUN);
        return;
    }
    // 《健身环大冒险》适配：主线程在启动后允许使用任意空闲核（见 relax_main_mask 的说明）。
    // 放在理想核 / 空闲核搜索之前：即使游戏在 SetThreadCoreMask 里又把主线程改窄，这里也会
    // 在下一次拿核心时立即恢复 0x7；非主线程在这里只有一次 is_main 比较的开销。
    relax_main_mask(t);
    if (!(t->mask & ((1u << NCORE) - 1)))
        rt_fatal("kernel: thread %#x core mask %#llx has no application core", t->handle, (unsigned long long)t->mask);
    int c = t->core >= 0 && t->core < NCORE && core_allowed(t, t->core) && !g_core_owner[t->core] ? t->core : -1;
    for (int i = 0; c < 0 && i < NCORE; i++)
        if (core_allowed(t, i) && !g_core_owner[i]) c = i;
    if (c >= 0) {
        t->cur_core = c;
        g_core_owner[c] = t;
        core_count();
        acct(t, S_RUN);
        return;
    }
    // 《健身环大冒险》适配：诊断“有核心空闲、但该线程的掩码不允许”的等待。
    // 这是“单核掩码阻塞”的直接证据（例如异步加载线程只能跑 Core 1，而 Core 0
    // 已空闲）。每个线程只打印一次；这里不改变调度行为，真正的放宽仍只对
    // 0x100c/0x100d 等纯 Job 工作线程执行（见 relax_worker_mask）。
    // 每次这样的等待都计入 cw_ml，core-waits 汇总行会把它作为 miss 列出，用来判断
    // 0x101e 这类单核掩码线程的 6 秒等待是否真的来自“空闲核在掩码之外”。
    int idle_disallowed = 0;
    for (int i = 0; i < NCORE; i++)
        if (!g_core_owner[i] && !core_allowed(t, i)) { idle_disallowed = 1; break; }
    if (idle_disallowed) {
        t->cw_ml++;
        if (!t->mask_block_logged) {
            t->mask_block_logged = 1;
            rt_log("[HLE_WARN] kernel: thread %#x p%d mask=%#llx waits for a core while an idle core is "
                   "outside its mask (mask-limited; all allowed cores busy)", t->handle, t->prio,
                   (unsigned long long)t->mask);
        }
    }
    acct(t, S_CORE);
    t->cw_t0 = kern_now_ns();   // 开始为虚拟核心排队（见 cw_end 的说明）
    t->cseq = ++g_wseq;
    t->cnext = g_core_wait;
    g_core_wait = t;
    t->target = NULL;
    if (g_diag > 0) {
        t->dg_since = kern_now_ns();
        memset(&t->dg_rel, 0, sizeof t->dg_rel);
    }
    core_kick();
    if (g_diag > 0) t->dg_cls = dg_class0(t);
    if (g_ap_int && t->target && t->cur_core < 0) {   // most waits end within microseconds: spin before interrupting
        uint64_t end = kern_now_ns() + AP_FIRST_NS;
        unsigned spins = 0;
        unlock();
        // 《健身环大冒险》perf：这是 runtime/kernel.c 里唯一的忙等循环（kern_ap_yield 等调用点
        // 的 core_take 内联副本也走这里）。它最多纯 pause 250 µs；XC3_PROFILE 显示 3D 主菜单下
        // 进程有约 100 个宿主线程、96.7% 的线程采样都在 ntdll 的等待原语里，宿主核心明显超订。
        // 持续 pause 会烧掉本该给持核线程的宿主时间片，所以每 AP_SPIN_YIELD 次 pause 调一次
        // plat_yield()（SwitchToThread）：没有其它就绪线程时立即返回，因此不改变 250 µs 的等待
        // 预算；核心授予只写 t->cur_core，线程被短暂换下后再回来也能立刻看到，不会丢授予。
        while (__atomic_load_n(&t->cur_core, __ATOMIC_RELAXED) < 0 && kern_now_ns() < end) {
            plat_pause();
            if ((++spins & (AP_SPIN_YIELD - 1)) == 0) {
                plat_yield();
                __atomic_add_fetch(&g_ap_spin_yields, 1, __ATOMIC_RELAXED);
            }
        }
        lock();
        if (t->cur_core >= 0) g_ap_spin_ok++;
    }
    int sampled = 0;
    while (t->cur_core < 0) {
        // 《健身环大冒险》适配：排队期间门控被关闭（3D 主菜单帧门限到达）时，把自己从
        // g_core_wait 摘下并直接运行：不再等一个已经不需要的虚拟核心。此处持有 G
        // （plat_cond_wait 返回时已重新加锁），链表操作安全；等待账本在循环之后统一收尾。
        if (!cores_enabled()) {
            core_wait_unlink(t);
            t->target = NULL;
            break;
        }
        uint32_t ms = 0;   // 0: until signalled
        if (g_ap_int && ap_try(t) != AP_NONE) ms = 1;   // the owner keeps its core: again in a millisecond
        int sample = g_diag > 0 && !sampled && (t->dg_cls == DG_GAME || t->dg_cls == DG_HOST);
        if (sample && !ms) ms = 2;
        if (ms) plat_cond_wait_ms(&t->cv, &G, ms);
        else plat_cond_wait(&t->cv, &G);
        if (sample && t->cur_core < 0 && kern_now_ns() - t->dg_since >= 2000000) {
            sampled = 1;
            dg_sample(t);
        }
    }
    cw_end(t);   // 拿到虚拟核心：结算本次排队耗时（每 600 帧汇总一次）
    if (g_diag > 0) dg_done(t);
    if (t->grant_at) {
        uint64_t d = kern_now_ns() - t->grant_at;
        t->lg_ns += d;
        t->lg_n++;
        if (d > t->lg_max) t->lg_max = d;
        t->grant_at = 0;
    }
    t->target = NULL;
    acct(t, S_RUN);
}

// ---- 《健身环大冒险》适配：虚拟核心账本一致性检查与修复 ----
// 正常运行时不变量：
//   - g_core_owner[c] 非空时，owner->cur_core 必须等于 c；
//   - 只有“没有任何允许它的空闲核心”的线程才会留在 g_core_wait。
// 停帧现场却可能看到：Job 工作线程 0x100d core=-1、wait=none、宿主栈停在 plat_cond_wait
// （core_take 的等待），而 core 0/1 看起来空闲。如果这是 core_grant 的唤醒丢失或
// g_core_owner[] 留下脏记录，线程会永远等一个本该拿到的核心，主线程也就永远等不到
// RenderDisplay::calcGPU 的完成事件。
//
// 每个宿主看门狗周期（以及每次停帧转储）在持有 G 时调用本函数：
//   1) 清掉 cur_core 与 g_core_owner[c] 不一致的脏记录；
//   2) 如果某个核心空闲、且有等待者允许该核心，直接 core_grant 补发唤醒。
// 账本一致时只做几次原子读，开销可忽略；任何修复都打印 [HLE_WARN]，便于确认根因。
static int g_core_repairs;
static void core_audit_locked(const char *why) {
    int fixed = 0;
    for (int c = 0; c < NCORE; c++) {
        RtThread *o = g_core_owner[c];
        if (o) {
            // 先确认 owner 仍在 g_all 里：极端的退出/释放竞态下 g_core_owner 可能指向
            // 已释放的线程，直接读 cur_core 会访问已释放内存。正常路径下这个扫描只有
            // 几十个指针比较，开销可忽略。
            int alive = 0;
            for (RtThread *x = g_all; x; x = x->all)
                if (x == o) { alive = 1; break; }
            if (!alive) {
                rt_log("[HLE_WARN] kernel: core %d owner %p is not a live thread; releasing (%s)", c, (void *)o, why);
                g_core_owner[c] = NULL;
                fixed++;
            } else {
                int cur = __atomic_load_n(&o->cur_core, __ATOMIC_RELAXED);
                if (cur == c) continue;   // 账本一致：该核心确实被这个线程持有
                rt_log("[HLE_WARN] kernel: core %d owner thread %#x p%d cur_core=%d (stale); releasing (%s)",
                       c, o->handle, o->prio, cur, why);
                g_core_owner[c] = NULL;
                fixed++;
            }
        }
        // 核心现在空闲：如果有等待者允许它，却还没被 core_grant 唤醒，就是丢失唤醒。
        // 防御：已经在列表里却已持有核心的线程不再分配第二个核心（正常不会出现）。
        for (RtThread *w = g_core_wait; w; w = w->cnext) {
            if (__atomic_load_n(&w->cur_core, __ATOMIC_RELAXED) >= 0) continue;
            if (!core_allowed(w, c)) continue;
            rt_log("[HLE_WARN] kernel: core %d is free while thread %#x p%d mask=%#llx waits; granting (%s)",
                   c, w->handle, w->prio, (unsigned long long)w->mask, why);
            core_grant(c);
            fixed++;
            break;
        }
    }
    if (fixed) __atomic_add_fetch(&g_core_repairs, fixed, __ATOMIC_RELAXED);
}

static uint32_t block(RtThread *t, int kind, int64_t ns) {
    t->waker = 0;
    if (ns == 0) return block_inner(t, kind, ns);
    core_put(t);
    acct(t, st_of(kind));
    t->nblk++;
    uint32_t r = block_inner(t, kind, ns);
    core_take(t);
    return r;
}

int kern_core_away(void) {
    RtThread *t = tcur;
    if (!t || t->cur_core < 0) return 0;
    lock();
    core_put(t);
    acct(t, S_HOST);
    if (rt_trace & RT_TRACE_SCHED)   // the caller as an exe RVA (xc3.map)
        t->wobj = (uintptr_t)__builtin_return_address(0) - plat_exe_base();
    unlock();
    return 1;
}

void kern_core_back(int *away) {
    RtThread *t = tcur;
    if (!*away || !t) return;
    lock();
    core_take(t);
    unlock();
    *away = 0;
}

// ---- spin waits (recomp/patches.py `spin` lines, found by tools/spin_waits.py)
// Adapted from MacNativeGames games/totk/runtime/threads.c runtime_spin_wait @ a038e6b and nxnative dm/host/hle_thread.c
// dm_spin_wait @ 6d34984 (MIT, Copyright (c) 2026 MacNativeGames contributors, Copyright (c) 2026 seedds).
// A pass of a guest loop that polls memory until another thread changes it. On the Switch it fills only its own core,
// where a better thread pinned there preempts it; here it holds a virtual core and a host core, and pollers that take a
// lock on every pass hand its cache line between their host cores so the thread whose item it is rarely gets it
// (nxnative found this in Breath of the Wild's job queue). Every pass pauses the host core once. A wait is a run of
// passes through the same loop at most SPIN_GAP_NS apart; once one has lasted XC3_SPIN_HANDOFF_US (default 50) and a
// thread waits for a virtual core, each pass gives the core to the waiter, whatever its priority, yields the host CPU
// and takes a core again. Shorter waits keep the core: a lock held for a moment would otherwise make the next pass wait
// for another thread's next SVC (MacNativeGames). XC3_SPIN=0 keeps the core always (the gate's own cost only).
#define SPIN_GAP_NS 20000ull
#define YIELD_PAUSE_NS 1000ull   // a yield with no thread waiting for a core (SleepThread 0, -1, -2)
static int g_spin_on = -1;
static uint64_t g_spin_handoff_ns;
static _Thread_local uint64_t sw_head, sw_t0, sw_last;
// 《健身环大冒险》适配：观察“某个 guest 自旋锁/轮询循环是否长时间不退出”。如果工作线程
// 一直在同一个循环头打转，这里会打印循环的 guest 地址（main+offset），可直接对照 gen 源码。
// 每个等待最多 5 条、每秒最多 1 条，避免刷屏。
static _Thread_local uint64_t sw_log_at;
static _Thread_local int sw_logs;

void rt_spin_gate(Cpu *c, uint64_t head) {
    (void)c;
    plat_pause();
    RtThread *t = tcur;
    if (!t) return;
    if (g_spin_on < 0) {
        const char *e = cfg_get("XC3_SPIN_HANDOFF_US");
        g_spin_handoff_ns = (uint64_t)(e && *e ? atoll(e) : 50) * 1000;
        g_spin_on = !(cfg_get("XC3_SPIN") && !cfg_bool("XC3_SPIN"));
    }
    t->sp_n++;
    t->sp_site = head;
    uint64_t now = kern_now_ns();
    if (head != sw_head || now - sw_last > SPIN_GAP_NS) {   // a new wait
        sw_head = head;
        sw_t0 = now;
        sw_logs = 0;
        sw_log_at = 0;
    }
    sw_last = now;
    if (now - sw_t0 >= 1000000000ull && now - sw_log_at >= 1000000000ull && sw_logs < 5) {
        sw_log_at = now;
        sw_logs++;
        char d[160];
        rt_log("[HLE_WARN] kernel: spin wait stuck %.1f s at %s (thread %#x p%d, %llu passes)",
               (double)(now - sw_t0) / 1e9, ldr_describe(head, d, sizeof d), t->handle, t->prio,
               (unsigned long long)t->sp_n);
    }
    if (!g_spin_on || t->cur_core < 0 || now - sw_t0 < g_spin_handoff_ns ||
        !__atomic_load_n(&g_core_wait, __ATOMIC_RELAXED))   // a racy look: a waiter missed now is seen at the next pass
        return;
    t->sp_ho++;
    int away = kern_core_away();
    plat_yield();
    // 《健身环大冒险》适配：光 yield 后，长自旋的 p44 线程可能立刻又拿回宿主 CPU，
    // 使等待核心的更高优先级线程（日志中的 0x1012 p32 / 0x101e p43）只被插一下就继续等，
    // 而自旋锁的持有者可能正是这些线程。这里在移交虚拟核心后额外睡 10 µs，保证 waiter
    // 至少获得一个实际的宿主时间片去释放锁/推进任务；只在“已有核心等待者且本线程已自旋
    // 超过 50 µs”的分支执行，不影响普通短自旋。
    plat_wait_ns(10000ull);
    kern_core_back(&away);
    sw_last = kern_now_ns();
}

// ---- 《健身环大冒险》适配：Guest LDXR/STXR 自旋锁的虚拟核心让出 ----
// cpu.h 的 ldxN 每连续 EXCL_SPIN_SAMPLE（64）次访问同一地址调用这里（2026-12-02 由
// 1024 降为 64）。生成代码里的 Job 自旋锁（gen/main f_7000f40420 的 task+0x1c）就是
// 反复 LDXR 等待锁值变 0；如果自旋的工作线程（p44）一直占着宿主核心，而释放锁的线程
// （例如日志里的 0x1012 p32 / 0x101e p43）反而拿不到虚拟核心，就会形成优先级反转。
//
// 交接策略（只在“确实有线程在等虚拟核心”时生效）：
//   1. 首次交接：同一地址连续 LDXR 达到 XC3_SPIN_GATE_LIMIT（默认 64，约 < 1 µs）就
//      让出虚拟核心（core_put 直接把核心授予最合适的等待者并唤醒它），再 SwitchToThread
//      把本宿主时间片交出去；不再像旧实现那样先自旋 1024 次、再等 50 µs 才肯交接。
//   2. 退避：同一地址已经交接过之后，两次交接之间至少间隔 XC3_EXCL_WAIT_MIN_US（默认
//      50 µs），避免把 core_put/core_take（内核锁 + 条件变量）的调度开销变成每条自旋
//      指令都要付的代价。
//   3. 短睡眠：同一地址连续交接两次以上仍未拿到锁时，才按 XC3_EXCL_WAIT_NS 睡一会儿
//      （默认 0 = 不睡，只用 SwitchToThread）。旧实现固定 plat_wait_ns(10000)，在
//      Windows 高分辨率定时器上实际会晚 0.1~0.5 ms 才醒，普通锁争用每帧会累加几十毫秒。
// 让出不会破坏 LDXR/STXR 语义：期间若别人改了内存，随后的 STXR CAS 会失败，Guest 本来
// 就会重试；虚拟核心由 core_grant 直接转交给等待者，不依赖自旋线程睡多久。
//
// 每 1 秒最多打印一条 [HLE_WARN]，带上锁地址、当前值、最后写入者和 Guest PC，
// 这样即使游戏再次停帧，最后几行日志也能直接指出卡在哪个自旋锁上。
static int g_excl_limit = -1;      // 连续 LDXR 达到多少次才尝试交接（XC3_SPIN_GATE_LIMIT）
static uint64_t g_excl_min_ns;     // 首次交接之后两次交接的最小间隔（XC3_EXCL_WAIT_MIN_US）
static uint64_t g_excl_wait_ns;    // 连续多次交接仍失败后的短睡眠（XC3_EXCL_WAIT_NS，0 = 不睡）
static void excl_cfg_init(void) {
    if (g_excl_limit >= 0) return;   // 多线程同时首次进入时最多重复解析一次，写入的值相同
    const char *e = cfg_get("XC3_SPIN_GATE_LIMIT");
    long v = e && *e ? atol(e) : 64;
    if (v <= 0) v = 64;
    if (v > (1L << 20)) v = 1L << 20;
    const char *m = cfg_get("XC3_EXCL_WAIT_MIN_US");
    long mu = m && *m ? atol(m) : 50;
    const char *w = cfg_get("XC3_EXCL_WAIT_NS");
    long long wn = w && *w ? atoll(w) : 0;
    if (mu < 0) mu = 0;
    if (wn < 0) wn = 0;
    if (wn > 1000000) wn = 1000000;
    g_excl_min_ns = (uint64_t)mu * 1000ull;
    g_excl_wait_ns = (uint64_t)wn;
    g_excl_limit = (int)v;   // 最后写入：其它线程看到 -1 时会自己重新解析
    rt_log("[HLE_INFO] kernel: guest spin handoff: limit %d LDXR, re-handoff every %llu us, sleep %llu ns "
           "(XC3_SPIN_GATE_LIMIT / XC3_EXCL_WAIT_MIN_US / XC3_EXCL_WAIT_NS)", g_excl_limit,
           (unsigned long long)mu, (unsigned long long)wn);
}
void kern_excl_spin_wait(Cpu *c, uint64_t addr, uint64_t val) {
    if (!c) return;
    RtThread *t = tcur;
    if (!t || t->cur_core < 0) return;
    excl_cfg_init();
    // 没到 XC3_SPIN_GATE_LIMIT：立刻返回，不读时钟、不碰内核锁。
    // cpu.h 每 64 次连续 LDXR 调用一次，默认配置下第一次调用正好达到阈值。
    if (c->ex_spin_n < (uint64_t)g_excl_limit) return;
    // 有线程在等虚拟核心：每个采样点（64 次 LDXR）都读一次时钟，用于首次交接和退避判断；
    // 没有等待者：退回旧的 1024 次节奏，只保留“自旋卡死”诊断，避免把 QPC 读取放大 16 倍。
    if (!__atomic_load_n(&g_core_wait, __ATOMIC_RELAXED) && (c->ex_spin_n & 1023u)) return;
    uint64_t now = kern_now_ns();
    // 同一地址的一次连续自旋单独计时/计数；地址变化即重新开始（普通原子 CAS 不会误触发）。
    static _Thread_local uint64_t exw_addr, exw_since, exw_log;
    static _Thread_local unsigned exw_ho;   // 本地址上已交接虚拟核心的次数（退避/短睡眠用）
    if (exw_addr != addr) {
        exw_addr = addr;
        exw_since = now;
        exw_ho = 0;
    }
    uint64_t held = now - exw_since;
    if (held >= 1000000000ull && now - exw_log >= 1000000000ull) {
        exw_log = now;
        char pc_s[128] = "-";
        char own_s[160] = "no owner note (never written as 1 by stx)";
        uint64_t owner = 0, opc = 0;
        if (excl_note_lookup(addr, &owner, &opc)) {
            snprintf(own_s, sizeof own_s, "last owner=%#llx pc=%s", (unsigned long long)owner,
                     ldr_describe(opc, pc_s, sizeof pc_s));
        }
        char site_s[128] = "-";
        ldr_describe(c->ex_spin_pc, site_s, sizeof site_s);
        rt_log("[HLE_WARN] kernel: guest spin stuck %.1f s at %#llx value=%#llx (thread %#x p%d, %llu passes, "
               "site=%s); %s", (double)held / 1e9, (unsigned long long)addr, (unsigned long long)val, t->handle,
               t->prio, (unsigned long long)c->ex_spin_n, site_s, own_s);
    }
    // 没有核心等待者时不让出：短时间的锁竞争不应该付出宿主调度开销。
    if (!__atomic_load_n(&g_core_wait, __ATOMIC_RELAXED)) return;
    // 首次交接在阈值处立即执行；之后同一地址按 XC3_EXCL_WAIT_MIN_US 退避，避免短锁竞争
    // 反复付出 core_put/core_take（内核锁 + 条件变量）的调度开销。
    if (exw_ho && held < g_excl_min_ns) return;
    t->sp_ho++;
    t->sp_site = addr;   // 让 sched 报表的“自旋等待”也能看到这把锁
    int away = kern_core_away();   // 交出虚拟核心：core_grant 直接把它转交给最合适的等待者
    plat_yield();                  // SwitchToThread：把本宿主时间片交给刚被唤醒的等待者
    // 只有同一地址连续交接 2 次以上仍未拿到锁，才考虑短睡眠。默认 0 = 不睡：Windows 的
    // 高分辨率等待计时器会晚 0.1~0.5 ms 才醒来，放在普通锁争用路径上会直接放大帧时间。
    if (exw_ho >= 2 && g_excl_wait_ns) plat_wait_ns(g_excl_wait_ns);
    kern_core_back(&away);
    exw_ho++;
}

// ---- 《健身环大冒险》适配：0 µs Job 完成信号检查 ----
// 见 kernel.h 的 kern_job_poll() 说明。上一版只在宿主看门狗的 2 ms 定时器里检查：
// 主线程比 worker 早几微秒睡下时，worker 随后把 slot+0xf8 写 0（并且它的 signal 恰好
// 落在“主线程已把事件字设为 1、但还没登记进内核等待队列”的窗口里）时，主线程仍要
// 等 0~2 ms 的定时器，Windows 唤醒抖动下每帧累计 20~30 ms，帧率被压到 23 FPS。
//
// 下面几个函数都是“worker 刚跑完一段 guest 代码、交出虚拟核心/内核锁”的位置。它们
// 在 unlock() 之后立刻调用 kern_job_poll()：kern_job_poll 的快路径只做几次无锁原子读
// （g_main 的等待类型/地址、事件字、slot+0xf8/+0x118），只有确认丢失信号时才短暂拿 G
// 补发，所以这里不会引入可观的 CPU 开销；而 worker 完成收尾的瞬间就能把主线程唤醒，
// 不再依赖任何定时器。
// 注意：这些调用点必须严格位于 unlock() 之后 —— kern_job_poll 命中时需要自己拿 G，
// 若在持锁状态下调用会与全局锁死锁。
static void job_poll_after_unlock(void) { kern_job_poll(); }

// A pending preempt request, at an SVC or an indirect call. The core goes over only if a better thread still waits
// for it, so core_put grants it to a waiter better than t; a stale request (that waiter got another core) is dropped.
void kern_checkpoint(void) {
    RtThread *t = tcur;
    if (!t || !__atomic_load_n(&t->preempt, __ATOMIC_RELAXED)) return;
    lock();
    if (g_diag > 0 && t->cur) {
        t->dg_pc = t->cur->pc;
        t->dg_lr = t->cur->x[30];
    }
    int better = t->cur_core >= 0 && core_better_waiter(t, t->cur_core);
    if (better && ap_disabled(t)) {   // preemption disabled: the switch comes at SVC 0x36
        ap_tlr(t)[1] = 1;
        t->preempt = 0;
        g_ap_deferred++;
    } else if (better) {
        core_put(t);   // clears preempt (after the sched trace reads it)
        core_take(t);
    } else {
        t->preempt = 0;
        t->pre_since = 0;
        t->dg_kick = t->dg_host_end = 0;
        t->dg_host_kick = 0;
        g_pre_stale++;
    }
    unlock();
    // 刚让出过核心：worker 可能正好在此时写完 slot+0xf8 = 0，立即检查一次。
    job_poll_after_unlock();
}

// kern_ap_stub, on the interrupted owner: where to jump back to, then the core given up as at a checkpoint.
uint64_t kern_ap_rip(void) { return tcur->ap_rip; }

void kern_ap_yield(void) {
    RtThread *t = tcur;
    lock();
    t->ap_pending = 0;
    if (t->preempt && t->cur_core >= 0 && !ap_disabled(t) && core_better_waiter(t, t->cur_core)) {
        if (g_diag > 0) {
            t->dg_pc = t->cur->pc;
            t->dg_lr = t->cur->x[30];
        }
        g_ap_taken++;
        core_put(t);
        core_take(t);
    }
    unlock();
    // 异步抢占让出核心后立即补查：这是 worker 收尾后最快的一个宿主侧观察点。
    job_poll_after_unlock();
}

// SVC 0x36 SynchronizePreemptionState: a preemption deferred by disable_count happens here.
static void ap_sync(RtThread *t) {
    lock();
    if (g_ap > 0 && t->cur_core >= 0 && core_better_waiter(t, t->cur_core)) {
        core_put(t);
        core_take(t);
    }
    unlock();
    job_poll_after_unlock();
}

void kern_core_stats(int *held_now, int *held_max) {
    lock();
    int n = 0;
    for (int i = 0; i < NCORE; i++) n += g_core_owner[i] != NULL;
    *held_now = n;
    *held_max = g_held_max;
    unlock();
}

void kern_core_stats_reset(void) {
    lock();
    g_held_max = 0;
    core_count();
    unlock();
}

// XC3_TRACE=sched: every 120 presents, the time split of the busiest threads (running, waiting for a core, host
// calls) and of the render thread, the render and the main thread's longest waits by object and by the thread whose
// signal ended them, and the preemption latency.
#define REP_N 8
// At each present (holding G): starts recording at XC3_CRIT's first frame, stops and writes the file at its last.
// File: "CRIT", thread count, event count (u32 each); per thread handle, priority, flags (1 main, 2 presents), host
// tid (u32 each); then the CritEv records.
static void crit_frame(RtThread *self, uint64_t frame) {
    static int parsed;
    if (!parsed) {
        parsed = 1;
        const char *e = cfg_get("XC3_CRIT");
        unsigned long long lo, hi;
        double wl, wh;
        if (e && e[0] == 'w' && sscanf(e + 1, "%lf-%lf", &wl, &wh) == 2 && wl >= 0 && wl < wh &&
            (g_crit = malloc(CRIT_N * sizeof *g_crit))) {
            g_crit_wlo = (int64_t)(wl * 1e6), g_crit_whi = (int64_t)(wh * 1e6);
            g_crit_lo = g_crit_hi = UINT64_MAX;
            rt_log("crit: recording world seconds %g-%g", wl, wh);
        } else if (e && sscanf(e, "%llu-%llu", &lo, &hi) == 2 && lo < hi && (g_crit = malloc(CRIT_N * sizeof *g_crit))) {
            g_crit_lo = lo;
            g_crit_hi = hi;
            rt_log("crit: recording frames %llu-%llu", lo, hi);
        }
    }
    if (g_crit && g_crit_whi && g_crit_hi == UINT64_MAX) {   // world mode: fix the frames as the clock passes lo and hi
        int64_t w = frame_step_world_us();
        if (g_crit_lo == UINT64_MAX) {
            if (w < g_crit_wlo) return;
            g_crit_lo = frame;
        }
        if (w > g_crit_whi) g_crit_hi = frame;
    }
    if (!g_crit || frame < g_crit_lo || frame > g_crit_hi) return;
    g_crit_on = 1;
    crit_add(CRIT_FRAME, self ? self->handle : 0, 0, 0, frame, kern_now_ns());
    if (frame < g_crit_hi) return;
    g_crit_on = 0;
    const char *path = cfg_get("XC3_CRIT_OUT");
    FILE *f = fopen(path && *path ? path : "crit.bin", "wb");
    if (!f) {
        rt_log("crit: cannot write %s", path && *path ? path : "crit.bin");
        return;
    }
    uint32_t nt = 0;
    for (RtThread *t = g_all; t; t = t->all) nt++;
    fwrite("CRIT", 1, 4, f);
    fwrite(&nt, 4, 1, f);
    fwrite(&g_crit_n, 4, 1, f);
    for (RtThread *t = g_all; t; t = t->all) {
        uint32_t row[4] = {t->handle, (uint32_t)t->prio, (uint32_t)(t->is_main | (t == g_render) << 1), t->tid};
        fwrite(row, 4, 4, f);
    }
    fwrite(g_crit, sizeof *g_crit, g_crit_n, f);
    fclose(f);
    rt_log("crit: %u events, %u threads, frames %llu-%llu%s", g_crit_n, nt, (unsigned long long)g_crit_lo,
           (unsigned long long)g_crit_hi, g_crit_n >= CRIT_N ? " (buffer full: the last frames are incomplete)" : "");
}

// XC3_HANG_DUMP (runtime/boot.c hang_watch): every guest thread's state and its guest call chain, read without stopping
// anything. A blocked thread's registers are the ones it entered its SVC or host call with; a running thread's only say
// where it last dispatched.
static int dump_readable(uint64_t a) { return plat_mem_readable(a, 16); }

// The host stack of thread tid: suspended for the read, unwound through the exe's unwind tables, as exe+offsets.
// Windows only: elsewhere the dump gives the guest chain alone.
#ifdef _WIN32
static void dump_host_stack(uint32_t tid) {
    if (tid == GetCurrentThreadId()) return;
    HANDLE h = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, tid);
    if (!h) return;
    CONTEXT ctx = {.ContextFlags = CONTEXT_FULL};
    int ok = SuspendThread(h) != (DWORD)-1;
    if (ok) {
        ok = GetThreadContext(h, &ctx);
        ResumeThread(h);   // the copy is unwound; the stack it points to stays put while the thread is in a wait
    }
    CloseHandle(h);
    if (!ok) return;
    uintptr_t exe = (uintptr_t)GetModuleHandleW(NULL);
    char line[512];
    int n = snprintf(line, sizeof line, "hang:   host");
    for (int i = 0; i < 12 && ctx.Rip; i++) {
        HMODULE m = NULL;
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           (LPCWSTR)(uintptr_t)ctx.Rip, &m);
        if (n < (int)sizeof line - 120) {
            n += snprintf(line + n, sizeof line - (size_t)n, (uintptr_t)m == exe ? " exe+%#llx" : " %p",
                          (uintptr_t)m == exe ? (unsigned long long)(ctx.Rip - exe) : (unsigned long long)ctx.Rip);
            // 《健身环大冒险》适配：把 lifted Host 代码反查成 Guest 函数，便于从同一份日志
            // 直接知道主线程卡在 f_7000... 的哪一个函数（例如 f_40420 还是渲染回调）。
            if ((uintptr_t)m == exe) {
                uint64_t g = rt_host_fn_guest(ctx.Rip);
                char gb[80];
                if (g && n < (int)sizeof line - 100)
                    n += snprintf(line + n, sizeof line - (size_t)n, " (~%s)", ldr_describe(g, gb, sizeof gb));
            }
        }
        DWORD64 base;
        PRUNTIME_FUNCTION f = RtlLookupFunctionEntry(ctx.Rip, &base, NULL);
        if (!f) {   // a leaf function: the return address is on top of the stack
            if (!ctx.Rsp) break;
            ctx.Rip = *(DWORD64 *)(uintptr_t)ctx.Rsp;
            ctx.Rsp += 8;
            continue;
        }
        void *hd;
        DWORD64 est;
        RtlVirtualUnwind(UNW_FLAG_NHANDLER, base, ctx.Rip, f, &ctx, &hd, &est, NULL);
    }
    rt_log("%s", line);
}
#else
static void dump_host_stack(uint32_t tid) { (void)tid; }
#endif

// ---- 《健身环大冒险》适配：Guest 内存/对象的安全读取与字符串提取 ----
// 停帧/挂起诊断会在 Guest 正在运行时读取它的堆对象，任何一次读取都必须先确认宿主可读，
// 否则会触发访问异常。下面的函数只用于日志，失败时返回 0，不修改 Guest 内存。
// XC3_FNPROF 打开时，主线程上的可读性查询（VirtualQuery）单独计时：SVC 0x34 的救援判定
// 每个等待会做十几次这样的查询，若地址空间锁争用严重，它们就是“每次等待 5~8 ms CPU”
// 的主要嫌疑；计数结果由 kern_sched_report 打印。
//
// 《健身环大冒险》适配：每线程的可读区间缓存。实测慢状态里单次 VirtualQuery 会从 ~0.6 µs
// 涨到 300~400 µs（进程地址空间锁被驱动分配/写监视长时间占用），而同一个任务/slot 对象
// 会被连续验证成百上千次；只缓存“整段可读”的成功结果，命中时零系统调用：
//   - generation = mem_unmap_count()：decommit / 权限变更（memory.c 的 decommit/protect）
//     都会推进它，缓存整体失效；只缓存成功结果，失败可能只是暂未 commit。
//   - mem_freeze 只会把页面改成只读，读取仍然安全，不需要失效。
//   - 命中只说明“区间可读”，字段内容仍由调用方每次直接读取。
#define DBG_RD_CACHE 32
typedef struct {
    uint64_t lo, hi;
    uint32_t gen;
} DbgReadCache;
static _Thread_local DbgReadCache dbg_rd_cache[DBG_RD_CACHE];
static _Thread_local unsigned dbg_rd_next;

static int dbg_readable(uint64_t a, uint64_t n) {
    uint64_t end = a + n;
    if (__builtin_expect(n != 0 && end > a, 1)) {
        uint32_t gen = mem_unmap_count();
        for (unsigned i = 0; i < DBG_RD_CACHE; i++) {
            const DbgReadCache *c = &dbg_rd_cache[i];
            if (c->gen == gen && a >= c->lo && end <= c->hi) {
                if (__builtin_expect(g_fnprof != 0, 0)) __atomic_fetch_add(&g_memq_hit, 1, __ATOMIC_RELAXED);
                return 1;
            }
        }
        if (__builtin_expect(g_fnprof != 0, 0)) __atomic_fetch_add(&g_memq_all, 1, __ATOMIC_RELAXED);
        int meas = svc_diag();
        uint64_t t0 = meas ? kern_now_ns() : 0;
        int ok = plat_mem_readable(a, n);
        if (meas) {
            g_memq_ns += kern_now_ns() - t0;
            g_memq_n++;
        }
        if (ok) {
            DbgReadCache *c = &dbg_rd_cache[dbg_rd_next++ & (DBG_RD_CACHE - 1)];
            c->lo = a;
            c->hi = end;
            c->gen = gen;
        }
        return ok;
    }
    // 0 长度/地址回绕的极端输入：不缓存，沿用原来的检查。
    if (__builtin_expect(g_fnprof != 0, 0)) __atomic_fetch_add(&g_memq_all, 1, __ATOMIC_RELAXED);
    int meas = svc_diag();
    uint64_t t0 = meas ? kern_now_ns() : 0;
    int ok = plat_mem_readable(a, n);
    if (meas) {
        g_memq_ns += kern_now_ns() - t0;
        g_memq_n++;
    }
    return ok;
}

// 《健身环大冒险》适配：带缓存的 Guest 可读性检查，供其它模块的热诊断使用
// （ipc_hid.c 的 InstallGuide/控制器观察者）。语义与 plat_mem_readable 相同，
// 但命中每线程可读区间缓存时零系统调用。教程场景里观察者每帧被调用两次、
// 每次检查约 20 个字段；未缓存的 VirtualQuery 在慢状态下会变成每帧十几毫秒。
// 声明在 host.h。
int kern_readable_cached(uint64_t a, uint64_t n) { return dbg_readable(a, n); }

static int dbg_u32(uint64_t a, uint32_t *out) {
    if (!dbg_readable(a, 4)) return 0;
    *out = __atomic_load_n((const uint32_t *)(uintptr_t)a, __ATOMIC_RELAXED);
    return 1;
}

static int dbg_u64(uint64_t a, uint64_t *out) {
    if (!dbg_readable(a, 8)) return 0;
    *out = __atomic_load_n((const uint64_t *)(uintptr_t)a, __ATOMIC_RELAXED);
    return 1;
}

// 《健身环大冒险》适配：整段验证后的直接读取（不再逐字段调用 VirtualQuery）。
// 救援判定要读同一个任务/slot 对象的十几个字段，逐字段做可读性检查时每次等待会触发
// 十几次 VirtualQuery；慢状态里地址空间锁争用会让单次查询涨到几十~几百微秒，直接
// 变成主线程每帧几十毫秒的 CPU。这些对象在等待期间不会被释放，先用 dbg_readable
// 验证整段 [base, base+size)，随后用 memcpy（x86-64 上编译成普通加载，允许非对齐）
// 读字段即可。Guest 可能在两次读取之间改写字段——判定对竞态的容忍方式与原来一致。
static inline uint32_t rd32_u(uint64_t a) {
    uint32_t v;
    memcpy(&v, (const void *)(uintptr_t)a, 4);
    return v;
}

static inline uint64_t rd64_u(uint64_t a) {
    uint64_t v;
    memcpy(&v, (const void *)(uintptr_t)a, 8);
    return v;
}

// 从 Guest 地址读一个以 NUL 结尾的可打印 ASCII 字符串。返回长度；0 表示不是字符串。
// 只接受 0x20..0x7e，避免把二进制对象/UTF-8 误当成名字刷进日志。
static int dbg_string(uint64_t a, char *out, int cap) {
    if (!a || cap < 2 || !plat_mem_readable(a, 1)) return 0;
    int n = 0;
    while (n < cap - 1 && plat_mem_readable(a + (uint64_t)n, 1)) {
        char ch = *(const char *)(uintptr_t)(a + (uint64_t)n);
        if (!ch) break;
        if ((unsigned char)ch < 0x20 || (unsigned char)ch > 0x7e) return 0;
        out[n++] = ch;
    }
    out[n] = 0;
    return n >= 2 ? n : 0;   // 单字符/空串可能是误判，不用
}

// 打印一个 Guest 对象的常见字段。字段偏移来自 gen/main 的 Job/Worker 类：
//   +0x00 vtable, +0x18 state, +0x1c spinlock, +0x68 worker/job count, +0x70 array,
//   +0x78 key string, +0x8c/+0x8d mode bytes, +0xf4 index, +0xf8 status,
//   +0x118 queued task count, +0x120 submit lock, +0x128 current task, +0x130 task key。
// 只打印这个对象读得通的字段；不是 Job 对象时会显示成一组无关值，但不会崩溃。
static void dbg_dump_guest_object(const char *tag, uint64_t obj, char *vs, size_t vcap) {
    if (!plat_mem_readable(obj, 0x18)) return;
    uint64_t vt = 0;
    if (!dbg_u64(obj, &vt)) return;
    // 只对 vtable 落在 Guest 模块地址范围内的对象做展开，避免把普通指针当对象。
    if (vt - 0x7000000000ull >= 0x40000000ull) return;
    uint32_t state18 = 0, lock1c = 0, f8 = 0, c118 = 0, lock120 = 0, cnt68 = 0, idxf4 = 0;
    uint64_t arr70 = 0, task128 = 0, key130 = 0, key78 = 0;
    dbg_u32(obj + 0x18, &state18);
    dbg_u32(obj + 0x1c, &lock1c);
    dbg_u32(obj + 0x68, &cnt68);
    dbg_u64(obj + 0x70, &arr70);
    dbg_u64(obj + 0x78, &key78);
    dbg_u32(obj + 0xf4, &idxf4);
    dbg_u32(obj + 0xf8, &f8);
    dbg_u32(obj + 0x118, &c118);
    dbg_u32(obj + 0x120, &lock120);
    dbg_u64(obj + 0x128, &task128);
    dbg_u64(obj + 0x130, &key130);
    char keybuf[96] = "";
    if (!dbg_string(key78, keybuf, (int)sizeof keybuf)) keybuf[0] = 0;
    char tk[96] = "";
    if (!dbg_string(key130, tk, (int)sizeof tk)) tk[0] = 0;
    // 虚函数表关键槽：+0x8 是 Job Task::Execute（应指向 f_7000f40420），
    // +0x98 是 f_41040 在“主线程内联执行 slot0”时调用的入口。
    uint64_t v8 = 0, v10 = 0, v18 = 0, v98 = 0;
    dbg_u64(vt + 0x8, &v8);
    dbg_u64(vt + 0x10, &v10);
    dbg_u64(vt + 0x18, &v18);
    dbg_u64(vt + 0x98, &v98);
    rt_log("%s   vtable +8=%s +10=%s +18=%s +98=%s", tag, ldr_describe(v8, vs, vcap),
           ldr_describe(v10, vs, vcap), ldr_describe(v18, vs, vcap), ldr_describe(v98, vs, vcap));
    rt_log("%s obj=%#llx vt=%s state18=%u lock1c=%#x cnt68=%u arr70=%#llx key78=\"%s\"", tag,
           (unsigned long long)obj, ldr_describe(vt, vs, vcap), state18, lock1c, cnt68,
           (unsigned long long)arr70, keybuf);
    uint8_t m8c = 0, m8d = 0;
    if (plat_mem_readable(obj + 0x8c, 1)) m8c = *(const uint8_t *)(uintptr_t)(obj + 0x8c);
    if (plat_mem_readable(obj + 0x8d, 1)) m8d = *(const uint8_t *)(uintptr_t)(obj + 0x8d);
    rt_log("%s   f4=%u f8=%u lock120=%#x q118=%u task128=%#llx taskkey130=\"%s\" 8c=%u 8d=%u", tag, idxf4, f8,
           lock120, c118, (unsigned long long)task128, tk, m8c, m8d);
    // 如果 +0x128 是当前任务，展开任务对象：vtable、+0x78 名字、+0xb0/+0xb8 条目队列，
    // 以及条目 vtable+0x10 的“业务回调”。下一行日志就能把工作线程真正执行的函数地址打出来。
    if (task128 && plat_mem_readable(task128, 0xc0)) {
        uint64_t tvt = 0, tkey = 0, qb = 0, t58 = 0;
        uint32_t qcnt = 0, tc0 = 0, tc4 = 0;
        dbg_u64(task128, &tvt);
        dbg_u64(task128 + 0x78, &tkey);
        dbg_u64(task128 + 0x58, &t58);
        dbg_u32(task128 + 0xb0, &qcnt);
        dbg_u64(task128 + 0xb8, &qb);
        dbg_u32(task128 + 0xc0, &tc0);
        dbg_u32(task128 + 0xc4, &tc4);
        char tks[96] = "";
        if (!dbg_string(tkey, tks, (int)sizeof tks)) tks[0] = 0;
        rt_log("%s   task vt=%s key=\"%s\" qcount=%u qbase=%#llx batch58=%#llx ring c0=%u c4=%u", tag,
               ldr_describe(tvt, vs, vcap), tks, qcnt, (unsigned long long)qb, (unsigned long long)t58, tc0, tc4);
        // 《健身环大冒险》适配：f_7000f40420 在 task+0x1c 上用 LDXR/STXR 自旋锁保护
        // 环形队列索引 c0/c4。slot+0xf8==3 表示工作线程刚写 3、正在等这把锁从 1 变 0；
        // 把锁值、最后写入者和任务状态一起打印，就能区分“锁被泄漏”与“锁已释放但线程
        // 没被调度”。注意这是 task（+0x128），不是 slot 自己的 +0x1c（上面那行 lock1c）。
        uint32_t t1c = 0, t18 = 0, t20 = 0, t74 = 0;
        dbg_u32(task128 + 0x1c, &t1c);
        dbg_u32(task128 + 0x18, &t18);
        dbg_u32(task128 + 0x20, &t20);
        dbg_u32(task128 + 0x74, &t74);
        uint64_t low = 0, lpc = 0;
        int lreg = excl_note_lookup(task128 + 0x1c, &low, &lpc);
        char lpc_s[128] = "-";
        if (lreg) ldr_describe(lpc, lpc_s, sizeof lpc_s);
        rt_log("%s   task lock1c=%u (task+0x1c) t18=%u t20=%u t74=%u note_owner=%#llx note_pc=%s%s", tag, t1c, t18,
               t20, t74, (unsigned long long)(lreg ? low : 0), lpc_s,
               lreg ? "" : " (no stx note: never written as 1)");
        // 把队列里的每个业务条目及其 vtable+0x10 回调都列出来。主线程如果卡在某一个
        // RenderDisplay 条目里，这一组地址就是下一轮精读的范围；配合 x26（当前索引）
        // 可以直接定位到具体条目。
        if (qb && qcnt) {
            uint32_t n = qcnt < 64 ? qcnt : 64;
            for (uint32_t i = 0; i < n; i++) {
                uint64_t it = 0, ivt = 0, icb = 0;
                if (!dbg_u64(qb + 8ull * i, &it) || !it) continue;
                dbg_u64(it, &ivt);
                dbg_u64(ivt + 0x10, &icb);
                rt_log("%s   item[%u]=%#llx itemvt=%s callback+0x10=%s", tag, i, (unsigned long long)it,
                       ldr_describe(ivt, vs, vcap), ldr_describe(icb, vs, vcap));
            }
        }
    }
    // 如果这个对象自己带 +0x70 数组（主线程等待的 Job 常是这种“worker slot”），列出前几项。
    if (arr70 && cnt68 && plat_mem_readable(arr70, 8ull * (cnt68 < 8 ? cnt68 : 8))) {
        uint32_t n = cnt68 < 8 ? cnt68 : 8;
        for (uint32_t i = 0; i < n; i++) {
            uint64_t child = 0, ctask = 0, ckey = 0;
            uint32_t cf4 = 0, cf8 = 0, cq = 0;
            if (!dbg_u64(arr70 + 8ull * i, &child) || !child) continue;
            dbg_u32(child + 0xf4, &cf4);
            dbg_u32(child + 0xf8, &cf8);
            dbg_u32(child + 0x118, &cq);
            dbg_u64(child + 0x128, &ctask);
            dbg_u64(child + 0x130, &ckey);
            char cks[96] = "";
            if (!dbg_string(ckey, cks, (int)sizeof cks)) cks[0] = 0;
            rt_log("%s   child[%u]=%#llx f4=%u f8=%u q118=%u task=%#llx key=\"%s\"", tag, i,
                   (unsigned long long)child, cf4, cf8, cq, (unsigned long long)ctask, cks);
        }
    }
}

// 打印 W_ADDRESS 等待地址前后各 8 个 qword，并对其中像字符串指针的值打印字符串。
// 这是用户要求的“无条件相邻字符串/上下文”：不依赖 Job 对象布局是否被识别。
static void dbg_dump_wait_context(uint64_t waddr) {
    const int before = 8, after = 8;
    for (int row = -before; row <= after; row++) {
        uint64_t a = waddr + (int64_t)row * 8;
        if (!plat_mem_readable(a, 8)) continue;
        uint64_t v = __atomic_load_n((const uint64_t *)(uintptr_t)a, __ATOMIC_RELAXED);
        rt_log("[HLE_INFO] main-idle: waitctx %+04d @%#llx = %#llx%s", row * 8, (unsigned long long)a,
               (unsigned long long)v, a == waddr ? "  <-- wait word" : "");
        // 只对相邻窗口里的 qword 做字符串探测；这是停帧诊断，不在热路径。
        char s[96];
        if (dbg_string(v, s, (int)sizeof s))
            rt_log("[HLE_INFO] main-idle: waitctx %+04d -> \"%s\"", row * 8, s);
    }
}

// ---- 《健身环大冒险》适配：LightEvent 等待现场按“任务完成事件”布局展开 ----
//
// 背景（第 946 帧首次出现的死锁）：主线程 0x1001 与两个 Job 工作线程 0x100c/0x100d
// 同时阻塞在 nn::os::detail::WaitLightEventImpl，等待地址 0x171558af8，事件字 = 1
// （有等待者、从未 signal）。对照 gen/main 的代码，这个地址不是 worker slot 的完成事件
// （slot+0x168），而是**任务对象自己的完成事件**：
//
//   f_7000f41630(slot)                  // slot 执行器：从 slot+0x108 环形队列取出 task
//     -> f_7000f403a0(task, stage)      // 清 task+0x64+stage*4，检查 task+0x18 状态
//        -> f_7000f35120(task+0x28)     // 该包装函数先 +0x20，再 WaitLightEvent
//           -> WaitLightEventImpl(task+0x48)
//
// 所以 waddr-0x48 就是任务对象；waddr-0x20 是任务里内嵌的“事件包装对象”
// （它的 +0x00 是 main 模块里的 vtable，+0x20 起是 LightEventType）。
// 任务对象字段（全部来自 gen/main，偏移已在 f_7000f41630/f_7000f403a0/f_7000f402b0 中核对）：
//   +0x00 vtable                     +0x08/+0x10 任务自己的两个指针
//   +0x18 u32 state（f_402b0 在 Begin 时写成 1；1/2 表示任务仍在执行，f_403a0 据此决定是否等待）
//   +0x1c u32 任务自身使用的 LDXR/STXR 自旋锁（本局日志里三个执行器都写过它）
//   +0x20 u32 worker mask（f_402b0 把 f_40d90 的 mask 写到这里；本局是 7，即 slot 0/1/2 全部参与）
//   +0x28 事件包装对象：它的 +0x00 是 vtable，+0x20 起是 LightEventType，
//         即任务的 +0x48（也就是宿主侧的等待地址 waddr）
//   +0x58 u32 arg[stage]             // f_41630 把它作为 x1 传给任务的 vt+0x8，本局为 1/1/1
//   +0x64 u32 active[stage]          // f_402b0 按 mask 置 1；f_403a0 进入等待前清掉自己那一位
//   +0x70 u32 progress               // 三个执行器用 LDXR/STXR 累加（本局停在 0）
//   +0x74 u32 phase                  // f_402b0 置 6，f_40250 置 5
//   +0x78 char *key                  // 任务名/键（f_41520 把 "ActorCalcList" 写到这里）
//   +0x80 u32 条目数 / +0x88 条目数组 // 本局为 3 / task+0xf0（三个 stage 条目）
//   +0xb0 ... +0xc4                  // 任务条目环（qcount/qbase/c0/c4，若该类使用）
//
// 这一段只读 Guest 内存、只用于日志；即使 waddr 不是任务事件也只是打印一些无关字段，
// 不会崩溃、不会修改任何状态。
static void dbg_dump_wait_owner(uint64_t waddr) {
    if (!waddr || !plat_mem_readable(waddr, 8)) return;

    // 事件自身的状态字、auto-clear 标志和名字指针（nn::os::LightEvent 的约定：
    // 状态 0=空闲，1=有等待者未 signal，2=已 signal；+4 字节非 0 表示 auto-clear）。
    uint32_t state = 0;
    dbg_u32(waddr, &state);
    uint8_t autoclear = 0;
    if (plat_mem_readable(waddr + 4, 1)) autoclear = *(const uint8_t *)(uintptr_t)(waddr + 4);
    uint64_t namep = 0;
    char nm[96] = "";
    dbg_u64(waddr + 0x30, &namep);
    if (!dbg_string(namep, nm, (int)sizeof nm)) nm[0] = 0;
    rt_log("[HLE_INFO] main-idle: waitowner event=%#llx state=%u auto_clear=%u name=\"%s\"",
           (unsigned long long)waddr, state, (unsigned)autoclear, nm);

    // 任务对象（waddr-0x48）。dbg_dump_guest_object 的字段偏移是 worker slot 的，
    // 不能直接套在 task 上，所以这里按 task 的真实布局单独打印。
    if (waddr >= 0x48 && plat_mem_readable(waddr - 0x48, 0xc8)) {
        uint64_t task = waddr - 0x48, vt = 0;
        dbg_u64(task, &vt);
        uint32_t state18 = 0, lock1c = 0, u20 = 0, prog = 0;
        uint32_t tgt[3] = {0, 0, 0}, clr[3] = {0, 0, 0};
        uint32_t qcnt = 0, c0 = 0, c4 = 0, cnt80 = 0;
        uint64_t key = 0, qbase = 0, arr88 = 0;
        dbg_u32(task + 0x18, &state18);
        dbg_u32(task + 0x1c, &lock1c);
        dbg_u32(task + 0x20, &u20);
        for (int i = 0; i < 3; i++) {
            dbg_u32(task + 0x58 + 4ull * (uint32_t)i, &tgt[i]);
            dbg_u32(task + 0x64 + 4ull * (uint32_t)i, &clr[i]);
        }
        dbg_u32(task + 0x70, &prog);
        dbg_u64(task + 0x78, &key);
        dbg_u32(task + 0x80, &cnt80);
        dbg_u64(task + 0x88, &arr88);
        dbg_u32(task + 0xb0, &qcnt);
        dbg_u64(task + 0xb8, &qbase);
        dbg_u32(task + 0xc0, &c0);
        dbg_u32(task + 0xc4, &c4);
        char kb[96] = "";
        if (!dbg_string(key, kb, (int)sizeof kb)) kb[0] = 0;
        // 虚表各槽：+0 是第一个虚函数，f_40d90/f_40e90 调它；+8/+0x10/+0x18 是
        // f_7000f41630/f_7000f403a0 调用的“跑一批/取目标进度/是否完成”。每槽用独立
        // 缓冲区，避免 ldr_describe 复用同一块内存导致四个值显示成同一个字符串。
        char b0[128], b1[128], b2[128], b3[128], b4[128];
        uint64_t s0 = 0, s1 = 0, s2 = 0, s3 = 0;
        dbg_u64(vt + 0x0, &s0);
        dbg_u64(vt + 0x8, &s1);
        dbg_u64(vt + 0x10, &s2);
        dbg_u64(vt + 0x18, &s3);
        rt_log("[HLE_INFO] main-idle: waitowner task=%#llx vt=%s +0=%s +8=%s +10=%s +18=%s",
               (unsigned long long)task, ldr_describe(vt, b0, sizeof b0), ldr_describe(s0, b1, sizeof b1),
               ldr_describe(s1, b2, sizeof b2), ldr_describe(s2, b3, sizeof b3),
               ldr_describe(s3, b4, sizeof b4));
        rt_log("[HLE_INFO] main-idle: waitowner task state18=%u lock1c=%u mask20=%#x progress=%u key=\"%s\"",
               state18, lock1c, u20, prog, kb);
        rt_log("[HLE_INFO] main-idle: waitowner task arg=%u/%u/%u active=%u/%u/%u ring qcount=%u qbase=%#llx c0=%u c4=%u",
               tgt[0], tgt[1], tgt[2], clr[0], clr[1], clr[2], qcnt, (unsigned long long)qbase, c0, c4);
        // task+0x80 是条目数、task+0x88 是条目数组（本局日志里是 3 / task+0xf0）。
        // 把每个条目的指针和第一个 qword（通常是 vtable）打出来：下一轮就能确定
        // “3 个 stage 各自对应的对象类”，以及它们是否为空/未初始化。
        rt_log("[HLE_INFO] main-idle: waitowner task list count80=%u arr88=%#llx", cnt80, (unsigned long long)arr88);
        if (arr88 && cnt80 && cnt80 <= 8 && plat_mem_readable(arr88, 8ull * cnt80)) {
            for (uint32_t i = 0; i < cnt80; i++) {
                uint64_t e = 0, evt = 0;
                char eb[128];
                if (!dbg_u64(arr88 + 8ull * i, &e) || !e) continue;
                dbg_u64(e, &evt);
                rt_log("[HLE_INFO] main-idle: waitowner task list[%u]=%#llx first=%s", i, (unsigned long long)e,
                       ldr_describe(evt, eb, sizeof eb));
            }
        }
    } else {
        rt_log("[HLE_INFO] main-idle: waitowner task=%#llx unreadable (not a task+0x48 event?)",
               (unsigned long long)(waddr - 0x48));
    }

    // 事件包装对象（waddr-0x20）：它的 vtable 槽就是“任务完成事件”这类同步对象的成员函数，
    // 下一轮日志可以直接把这些地址拿到 gen/main 里精读。
    if (waddr >= 0x20 && plat_mem_readable(waddr - 0x20, 0x20)) {
        uint64_t holder = waddr - 0x20, hvt = 0;
        dbg_u64(holder, &hvt);
        if (hvt - 0x7000000000ull < 0x40000000ull) {
            char b0[128], b1[128], b2[128], b3[128], b4[128];
            uint64_t s0 = 0, s1 = 0, s2 = 0, s3 = 0;
            dbg_u64(hvt + 0x0, &s0);
            dbg_u64(hvt + 0x8, &s1);
            dbg_u64(hvt + 0x10, &s2);
            dbg_u64(hvt + 0x18, &s3);
            rt_log("[HLE_INFO] main-idle: waitowner holder=%#llx vt=%s +0=%s +8=%s +10=%s +18=%s",
                   (unsigned long long)holder, ldr_describe(hvt, b0, sizeof b0), ldr_describe(s0, b1, sizeof b1),
                   ldr_describe(s1, b2, sizeof b2), ldr_describe(s2, b3, sizeof b3),
                   ldr_describe(s3, b4, sizeof b4));
        } else {
            rt_log("[HLE_INFO] main-idle: waitowner holder=%#llx first=%#llx (not a module vtable)",
                   (unsigned long long)holder, (unsigned long long)hvt);
        }
    }
}

// 自旋锁诊断：在挂起转储里打印本线程最近连续 LDXR 的地址/次数，以及登记的最后加锁者。
// 只对自旋次数足够大的线程打印，避免普通原子操作噪声。
static void dbg_dump_excl_spin(const Cpu *c, char *d, size_t dcap) {
    if (!c) return;
    // 即使没有形成“连续 LDXR 自旋”，也打印本线程最后一次成功写入 1 的锁。
    // 这能直接回答“obj+0x1c=1 到底是谁加的锁”，不需要等它进入 ldx 循环。
    if (c->ex_lock_addr)
        rt_log("hang:   last lock written by this thread: addr=%#llx val=%#llx", (unsigned long long)c->ex_lock_addr,
               (unsigned long long)c->ex_lock_val);
    if (c->ex_spin_n < 1000) return;
    uint32_t cur = 0;
    int cur_ok = dbg_u32(c->ex_spin_addr, &cur);
    rt_log("hang:   exclusive spin: %llu passes at %#llx current=%s%#x last_pc=%s", (unsigned long long)c->ex_spin_n,
           (unsigned long long)c->ex_spin_addr, cur_ok ? "" : "?", cur, ldr_describe(c->ex_spin_pc, d, dcap));
    uint64_t owner = 0, opc = 0;
    if (excl_note_lookup(c->ex_spin_addr, &owner, &opc)) {
        RtThread *ot = (RtThread *)(uintptr_t)owner;
        RtThread *found = NULL;
        for (RtThread *x = g_all; x; x = x->all)
            if (x == ot) { found = x; break; }
        if (found)
            rt_log("hang:   exclusive owner: thread %#x p%d state=%s pc=%s (last_svc=%#x at %s)", found->handle,
                   found->prio, (unsigned)found->st < S_N ? s_name[found->st] : "?", ldr_describe(opc, d, dcap),
                   found->last_svc, ldr_describe(found->last_svc_pc, d, dcap));
        else
            rt_log("hang:   exclusive owner: host pointer %#llx pc=%s", (unsigned long long)owner,
                   ldr_describe(opc, d, dcap));
    } else {
        rt_log("hang:   exclusive owner: no registration (lock value was not written as a nonzero 1 by stx)");
    }
}

void kern_hang_dump(void) {
    static const char *const wk[] = {"none", "lock", "condvar", "address", "sync"};
    static const char *const st[S_N] = {"off", "run", "core", "host", "sleep", "sync", "condvar", "lock", "address"};
    char d[128], vs[128];
    lock();
    // 《健身环大冒险》适配：打印几个关键宿主函数的 exe 偏移。挂起栈里的 exe+0x... 如果和
    // 这些值相同/接近，就能区分“卡在 Guest 函数”还是“卡在宿主调度/条件变量/锁”。
    {
        uintptr_t base = plat_exe_base();
        rt_log("hang: hostfn kern_checkpoint=exe+%#llx kern_ap_yield=exe+%#llx rt_svc=exe+%#llx "
               "rt_dispatch=exe+%#llx plat_cond_wait=exe+%#llx kern_excl_spin_wait=exe+%#llx "
               "core_take=exe+%#llx core_put=exe+%#llx kern_core_away=exe+%#llx kern_core_back=exe+%#llx",
               (unsigned long long)((uintptr_t)kern_checkpoint - base),
               (unsigned long long)((uintptr_t)kern_ap_yield - base),
               (unsigned long long)((uintptr_t)rt_svc - base),
               (unsigned long long)((uintptr_t)rt_dispatch - base),
               (unsigned long long)((uintptr_t)plat_cond_wait - base),
               (unsigned long long)((uintptr_t)kern_excl_spin_wait - base),
               (unsigned long long)((uintptr_t)core_take - base),
               (unsigned long long)((uintptr_t)core_put - base),
               (unsigned long long)((uintptr_t)kern_core_away - base),
               (unsigned long long)((uintptr_t)kern_core_back - base));
    }
    // 先检查虚拟核心账本：如果 0x100d 这类工作线程停在 core_take 的 condvar 上，
    // 而某个允许它的核心其实空闲/脏记录，这里会在转储前修好并打印 [HLE_WARN]。
    core_audit_locked("hang dump");
    rt_log("hang:   ---- virtual cores (NCORE=%d, repairs=%d) ----", NCORE,
           (int)__atomic_load_n(&g_core_repairs, __ATOMIC_RELAXED));
    for (int ci = 0; ci < NCORE; ci++) {
        RtThread *o = g_core_owner[ci];
        if (o)
            rt_log("hang:   core %d owner thread %#x p%d mask=%#llx cur_core=%d", ci, o->handle, o->prio,
                   (unsigned long long)o->mask, o->cur_core);
        else
            rt_log("hang:   core %d free", ci);
    }
    {
        int nw = 0;
        for (RtThread *w = g_core_wait; w && nw < 32; w = w->cnext, nw++)
            rt_log("hang:   core waiter thread %#x p%d mask=%#llx target=%#x entry=%s", w->handle, w->prio,
                   (unsigned long long)w->mask, w->target ? w->target->handle : 0,
                   ldr_describe(w->entry, d, sizeof d));
        if (!nw) rt_log("hang:   core waiters: (none)");
    }
    for (RtThread *t = g_all; t; t = t->all) {
        if (t->exited) continue;
        const Cpu *c = t->cur ? t->cur : t->cpu;
        rt_log("hang: thread %#x p%d mask=%#llx core %d %s, state %s, wait %s addr %#llx key %#llx obj %#llx, entry %s",
               t->handle, t->prio, (unsigned long long)t->mask, t->cur_core,
               t->is_main ? "main" : t == g_render ? "render" : "", st[t->st],
               (unsigned)t->wkind < 5 ? wk[t->wkind] : "?", (unsigned long long)t->waddr, (unsigned long long)t->wkey,
               (unsigned long long)t->wobj, ldr_describe(t->entry, d, sizeof d));
        dump_host_stack(t->tid);
        if (t->wkind == W_CONDVAR && dump_readable(t->wkey - 0x28)) {   // the nn::os object around the condition variable
            const uint32_t *w = (const uint32_t *)(uintptr_t)(t->wkey - 0x28);
            rt_log("hang:   words before key: %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x", w[0], w[1], w[2],
                   w[3], w[4], w[5], w[6], w[7], w[8], w[9], w[10]);
        }
        if (!c) continue;
        rt_log("hang:   x19 %#llx x20 %#llx x21 %#llx x22 %#llx x23 %#llx x24 %#llx", (unsigned long long)c->x[19],
               (unsigned long long)c->x[20], (unsigned long long)c->x[21], (unsigned long long)c->x[22],
               (unsigned long long)c->x[23], (unsigned long long)c->x[24]);
        // Job 的条目循环把“当前批次计数/环形队列索引”放在 x25/x26/x27；f_40420 在调用
        // 业务回调前会把 x26 写进 Cpu，因此这三个寄存器能指出主线程正在处理第几个 item。
        rt_log("hang:   x25 %#llx x26 %#llx x27 %#llx x28 %#llx", (unsigned long long)c->x[25],
               (unsigned long long)c->x[26], (unsigned long long)c->x[27], (unsigned long long)c->x[28]);
        rt_log("hang:   pc %s", ldr_describe(c->pc, d, sizeof d));
        rt_log("hang:   lr %s", ldr_describe(c->x[30], d, sizeof d));
        uint64_t fp = c->x[29];
        for (int n = 0; n < 16 && fp && !(fp & 7) && dump_readable(fp); n++) {
            uint64_t next = LD64(fp), lr = LD64(fp + 8);
            rt_log("hang:   frame %2d %s", n, ldr_describe(lr, d, sizeof d));
            if (next <= fp || next - fp > (64u << 20)) break;
            fp = next;
        }
        // 《健身环大冒险》适配：如果本线程正在自旋（Job 工作线程很常见），打印自旋地址、
        // 当前锁值以及 x19/x20/x21 里可能指向的 Job/Worker/Task 对象。这样即使 PC 停在
        // GetTlsValue 之类的叶子函数上，也能从对象字段看出它卡在哪一把锁、哪个任务。
        dbg_dump_excl_spin(c, d, sizeof d);
        // 《健身环大冒险》适配：原条件依赖 t->st，但 t->st 只在 XC3_TRACE=sched 时更新，
        // 默认构建里所有线程都是 "off"，导致恰好卡在 core_take/宿主等待里的工作线程
        // （如 0x100d：wait=none、core=-1）对象字段被跳过。W_NONE 的阻塞线程正是
        // “不在任何 Guest 内核对象上”的核心等待/宿主等待候选，必须展开 x19/x20/x21。
        int active = t->cur_core >= 0 || c->ex_spin_n > 1000 || t->wkind == W_NONE;
        if (active) {
            dbg_dump_guest_object("hang:   x19", c->x[19], vs, sizeof vs);
            dbg_dump_guest_object("hang:   x20", c->x[20], vs, sizeof vs);
            dbg_dump_guest_object("hang:   x21", c->x[21], vs, sizeof vs);
        }
    }
    // 列出所有“最后被 stx32 写 1、当前仍为非 0”的 Guest 锁，并把 owner 映射回线程句柄。
    // 这能直接回答 slot+0x1c=1 是不是某个工作线程持有；如果 owner 是主线程自己，
    // 说明是同一线程重入/自我等待，而不是 0x100d/0x100c。
    rt_log("hang:   ---- guest locks currently held (stx32 value 1) ----");
    for (int i = 0; i < EXCL_NOTE_N; i++) {
        uint64_t a = __atomic_load_n(&g_excl_note[i].addr, __ATOMIC_ACQUIRE);
        if (!a) continue;
        uint32_t val = 0;
        if (!dbg_u32(a, &val) || val == 0) continue;
        uint64_t owner = __atomic_load_n(&g_excl_note[i].owner, __ATOMIC_RELAXED);
        uint64_t pc = __atomic_load_n(&g_excl_note[i].pc, __ATOMIC_RELAXED);
        RtThread *ot = (RtThread *)(uintptr_t)owner, *found = NULL;
        for (RtThread *x = g_all; x; x = x->all)
            if (x == ot) { found = x; break; }
        rt_log("hang:   lock %#llx value=%#x owner=%s pc=%s", (unsigned long long)a, val,
               found ? "guest thread" : "host/unknown", ldr_describe(pc, d, sizeof d));
        if (found)
            rt_log("hang:   lock owner thread %#x p%d state=%s last_svc=%#x at %s", found->handle, found->prio,
                   (unsigned)found->st < S_N ? s_name[found->st] : "?", found->last_svc,
                   ldr_describe(found->last_svc_pc, d, sizeof d));
    }
    unlock();
}

// ---- 《健身环大冒险》适配：Job 完成事件丢失的主动补救 ----
// 现象（gen/main f_7000f415e0 / f_41630 / f_41990）：
//   - 主线程把任务放进 worker slot（slot+0x108，计数 slot+0x118）后，调用 f_40e90；
//   - f_40e90 只在 slot+0x118 != 0 时调用 f_415e0 去 signal slot+0x148 的 LightEvent；
//   - 工作线程如果先一步把任务从队列取走，slot+0x118 已经减到 0，f_415e0 就跳过 signal；
//   - 工作线程做完后在 f_41990 把 slot+0xf8 清 0，并 **Clear** slot+0x148 事件；
//   - 主线程已经用 1 登记在 slot+0x168 上等待，于是永久停住。
// 这是“生产者检查队列计数”与实际消费顺序的竞态。宿主侧看到的确凿状态是：
//   slot+0xf8 == 0（worker 空闲）、slot+0x118 == 0（没有排队任务）、事件字 == 1（主线程在等）。
// 此时补发一次与 nn::os::LightEvent 等价的 1 -> 2 signal，并唤醒等待者。
// 环境变量 XC3_JOB_RESCUE=0/off 可以关闭这次补发（用于确认 Guest 侧是否还有别的问题）。
// 《健身环大冒险》适配：任务是否已经“没有未认领条目、无锁、且没有任何线程仍在执行它”。
// 与 kern_task_event_all_asleep 使用同一组任务字段（定义在文件后部，这里先声明）：
//   - task+0x18 state 必须是 1/2（任务活跃）；
//   - task+0x1c 自旋锁空闲；
//   - task+0xc0（已入队条目数）<= task+0xc4（已被 worker 认领数）；
//   - task+0x28 的事件包装对象存在；
//   - 没有任何 g_all 线程仍在任务调用栈上，**除了**停在任务完成事件 task+0x48 上的
//     执行器——它们正是等待这次补发的 worker（f_7000f403a0 的等待帧）。
// 调用者必须持有 G（task_executor_busy 遍历 g_all 需要 G 保护）。
static int task_executor_busy(uint64_t task, uint64_t addr, RtThread *self);   // 定义见下

static int task_finished_no_executor(uint64_t task) {
    // 《健身环大冒险》适配：一次验证整个任务头 [task, task+0x140)，随后直接读字段。
    if (!task || (task & 7) || !dbg_readable(task, 0x140)) return 0;
    uint64_t vt = rd64_u(task), hvt = rd64_u(task + 0x28);
    if (vt - 0x7000000000ull >= 0x40000000ull) return 0;
    if (hvt - 0x7000000000ull >= 0x40000000ull) return 0;
    uint32_t state = rd32_u(task + 0x18);
    if (state != 1 && state != 2) return 0;
    if (rd32_u(task + 0x1c) != 0) return 0;
    if (rd32_u(task + 0xc4) < rd32_u(task + 0xc0)) return 0;
    if (task_executor_busy(task, task + 0x48, NULL)) return 0;
    return 1;
}

// 《健身环大冒险》适配：slot 停在 f8=9 时，worker 正睡在任务完成事件 task+0x48 上。
// 只伪造 slot 完成会把 worker 永久留在这个 slot 上（slot+0x128 仍指向任务、队列为空），
// 下一帧排给该 slot 的工作就没人处理。这里在确认任务确实没有执行者后，把任务完成事件
// 按 1 -> 2 补发一次并唤醒其上的执行器：worker 从 f_7000f403a0 返回后走
// f_7000f41630 的正常收尾，队列为空时进入 f_7000f41990，清 slot+0x128、把 slot+0xf8
// 写 0 并 signal slot 自己的完成事件。必须持有 G；补发只在前 8 次打印现场。
static void job_release_task_of_slot(uint64_t job) {
    uint64_t task = 0;
    if (!job || !dbg_u64(job + 0x128, &task) || task == 0) return;
    if (!task_finished_no_executor(task)) return;
    uint32_t expect = 1;
    int released = __atomic_compare_exchange_n((uint32_t *)(uintptr_t)(task + 0x48), &expect, 2, 0,
                                               __ATOMIC_SEQ_CST, __ATOMIC_RELAXED);
    int woke = 0;
    if (released)
        for (RtThread *w; (w = pick(W_ADDRESS, task + 0x48)) != NULL;) {
            wake(w, 0);
            woke++;
        }
    static volatile int32_t logs;
    if (plat_xadd32(&logs, 1) < 8)
        rt_log("[HLE_INFO] job-slot: f8=9 worker was waiting on task %#llx (ring fully claimed, no executor); "
               "%s, woke %d waiter(s) (the worker then finishes slot+0x128/f8 itself)",
               (unsigned long long)task, released ? "released the task completion event" : "task event already changed",
               woke);
}

// 《健身环大冒险》适配：slot 完成事件的就绪判定。返回：
//   0 = 未就绪（继续正常等待）；
//   1 = f8==0（worker 已把状态字清回空闲；本作收尾时不会清零 slot+0x128，故不再要求它）；
//   2 = f8==9（worker 在 f_7000f41630 里把 f8 写成 9 后停在 f_7000f403a0 等任务完成事件）。
// f8==9 的现场（最新日志）：slot 0x1351cf390、task=0x171558ab0("ActorCalcList")、
// ring c0=c4=5、task+0x1c=0、q118=0，但 worker 永远等不到任务事件，主线程在 slot
// 完成事件上白等 23 秒。旧代码只认 f8==0，既不补发 slot 事件也不认任务事件。
// 这里只做 Guest 内存层面的安全确认（无 G）；线程扫描 task_executor_busy 需要 G，
// 由调用方在 G 之下用 task_finished_no_executor 做最终确认后再补发。
static int job_event_ready(uint64_t addr, uint64_t *job_out) {
    if (addr <= 0x168) return 0;
    uint64_t job = addr - 0x168;
    // 《健身环大冒险》适配：slot 的 vtable/f8/q118/task(+0x128) 都在 [job, job+0x16c) 内，
    // 先整段验证一次，随后直接读字段（原来每个字段一次 VirtualQuery）。
    if (!dbg_readable(job, 0x16c)) return 0;
    uint64_t vt = rd64_u(job);
    if (vt - 0x7000000000ull >= 0x40000000ull) return 0;
    uint32_t f8 = rd32_u(job + 0xf8);
    if (rd32_u(job + 0x118) != 0) return 0;   // 队列必须为空
    if (f8 != 0) {
        if (f8 != 9) return 0;
        uint64_t task = rd64_u(job + 0x128);
        if (task) {
            if ((task & 7) || !dbg_readable(task, 0x140)) return 0;
            // 任务对象与事件包装对象的第一个 qword 都是模块内 vtable：排除 slot+0x128
            // 恰好是普通堆指针的误判（与 task_event_layout 相同的证据）。
            uint64_t tvt = rd64_u(task), hvt = rd64_u(task + 0x28);
            if (tvt - 0x7000000000ull >= 0x40000000ull) return 0;
            if (hvt - 0x7000000000ull >= 0x40000000ull) return 0;
            uint32_t state = rd32_u(task + 0x18);
            if (state != 1 && state != 2) return 0;
            if (rd32_u(task + 0x1c) != 0) return 0;
            if (rd32_u(task + 0xc4) < rd32_u(task + 0xc0)) return 0;
        }
        if (job_out) *job_out = job;
        return 2;
    }
    // 回退说明：上一轮曾要求 slot+0x128（当前任务指针）必须为 0 才认为 worker 已退出，
    // 依据是 f_7000f41990 的收尾顺序“清 0x128 → 写 f8=0 → signal 完成事件”。但《健身环
    // 大冒险》实际收尾时并不会清零 0x128（该字段保留上一次任务指针），于是 f8 已经为 0
    // 仍被判定为“未就绪”，看门狗 job-slot 救援被永久阻断，主线程在 slot 完成事件上白等。
    // 现恢复旧行为：f8==0 即视为 worker 空闲，允许补发完成信号。
    // 画面闪烁 / dead_handle 已通过“只放宽纯 Job 工作线程（0x100c/0x100d）的
    // 核心掩码为 0x7”解决，不再依赖这里的 0x128 窗口检查。
    if (job_out) *job_out = job;
    return 1;
}

static int job_rescue_enabled(void) {
    const char *env = cfg_get("XC3_JOB_RESCUE");
    return !(env && (!strcmp(env, "0") || !strcmp(env, "off") || !strcmp(env, "OFF")));
}

// 补发 LightEvent signal：持有 G，CAS 1 -> 2，然后按优先级唤醒一个 WaitForAddress 等待者。
// 返回值（调用方必须区分，不能把 -1 当成“已补发”）：
//   1  = 确实补发了（CAS 1 -> 2 成功；f8=9 时还释放了任务完成事件）；
//   0  = CAS 失败：事件字已经变了（别的线程先 signal/consume，本次无需补发）；
//   -1 = 拒绝补发：f8=9 的任务仍有真正的执行者，让 worker 自己推进。
// 上一版把 -1 和 0 混在一起返回 0，main-idle 因此打印“word changed (word now 0x1)”，
// 看起来像 CAS 笔误；实际上 CAS 根本没执行，是 task_executor_busy() 把被抢占在
// IsComplete 里等虚拟核的 worker 误判成了执行者（见 thread_in_task_bookkeeping）。
static int job_signal_event(uint64_t addr) {
    lock();
    uint64_t job = addr > 0x168 ? addr - 0x168 : 0;
    uint32_t f8 = 0;
    int was9 = 0;
    if (job && dbg_u32(job + 0xf8, &f8) && f8 == 9) {
        // f8=9 的形态必须先确认任务已经没有执行者（需要 G 的线程扫描）；
        // 任务仍在跑就保持等待，让 worker 自己推进。
        uint64_t task = 0;
        if (!dbg_u64(job + 0x128, &task) || (task && !task_finished_no_executor(task))) {
            unlock();
            return -1;
        }
        was9 = 1;
    }
    uint32_t expect = 1;
    int ok = __atomic_compare_exchange_n((uint32_t *)(uintptr_t)addr, &expect, 2, 0, __ATOMIC_SEQ_CST,
                                         __ATOMIC_RELAXED);
    if (ok) {
        // f_415e0 的正常路径在 signal 后会把 slot+0xf8 置 1；主线程的 f_41040 之后会扫描
        // 这个字段来决定哪个 worker 完成了。这里同步写上，避免“事件醒了但找不到完成槽位”。
        if (job && dbg_readable(job + 0xf8, 4))
            __atomic_store_n((uint32_t *)(uintptr_t)(job + 0xf8), 1, __ATOMIC_RELAXED);
        // f8=9：任务完成事件也补发一次，释放停在 f_7000f403a0 的 worker。
        // 顺序必须在槽事件 CAS 之后：先让主线程的完成条件成立，再放 worker 去收尾。
        if (was9) job_release_task_of_slot(job);
        RtThread *w = pick(W_ADDRESS, addr);
        if (w) wake(w, 0);
    } else if (was9) {
        // 槽事件在这几微秒里被别的线程 signal（主线程会自动被唤醒），但 f8=9 的 worker
        // 仍然停在任务完成事件上；这里同样要释放它，否则这个 slot 会被永久占住。
        // job_release_task_of_slot 内部会重新确认“任务没有执行者”，重复调用是安全的。
        job_release_task_of_slot(job);
    }
    unlock();
    return ok;
}

// 每个 SVC 采样周期（以及 1 秒一次的宿主看门狗）检查主线程是否卡在“已经空闲的 Job”上。
// 最多每 1 秒打印一次 WARN，但每一次都执行补发，避免连续帧都卡 3 秒。
// ---- 《健身环大冒险》适配：主线程等待“进行中”Job 的现场采样 ----
// f_7000f40420 写 slot+0xf8 的顺序：
//   3 = 刚看到队列非空，准备等 task+0x1c 自旋锁；
//   4 = 已进入 task+0x1c 临界区并更新环形索引 c0/c4；
//   5 = 索引更新完毕，准备逐个执行条目回调；
//   6 = 条目回调执行完。
// 主线程这时等的是“任务完成事件”，任务确实还没完成，绝不能像 f8=0 那样补发 signal：
// 提前唤醒会让主线程在 worker 仍操作同一 task 时重置/复用任务对象（f_40250 会清 c0/c4），
// 造成更隐蔽的数据竞争。这里只做诊断：每秒最多一条 [HLE_WARN]，打印 slot 状态、
// task+0x1c 锁值/最后写入者、环形索引和任务名。下一次日志就能区分：
//   - task+0x1c == 1 且最后写入者是别的线程 → 锁泄漏/持有者卡住；
//   - task+0x1c == 0 且 f8 == 3 → 锁已经释放，但工作线程仍停在 f_7000f40420 的
//     “普通 LDR 轮询”里没有重新读内存（宿主 clang -O1 的 LICM 把 Guest load 提升
//     出了循环）。这不是调度问题；修复在 runtime/cpu.h：LDn 使用 relaxed 原子读，
//     LLVM 不会提升 atomic load。下面的 [HLE_INFO] 会打印采样到的 worker 现场，
//     修复生效后这组日志不应再持续出现。
static uint64_t g_inflight_job, g_inflight_since_ms, g_inflight_log_ms;
static uint32_t g_inflight_stuck3;   // 连续观察到 “f8=3 且 task+0x1c=0” 的秒数（见下）

// 《健身环大冒险》适配：把最近一次异步抢占（ap_try 重定向到 kern_ap_stub）采样到的
// owner 现场格式化成一行可读文本。ap_try 已经知道被中断线程的 Host RIP，这里用
// rt_host_fn_guest/rt_host_fn_start 反查出 Guest 函数和函数内偏移。只用于停帧诊断，
// 每秒最多调用一次（读两个原子标量；没有采样时直接返回，不做全模块扫描）。
static void job_ap_owner_site(char *buf, size_t cap) {
    uint32_t h = __atomic_load_n(&g_ap_last_owner, __ATOMIC_RELAXED);
    uint64_t rip = __atomic_load_n(&g_ap_last_rip, __ATOMIC_RELAXED);
    if (!rip) {
        snprintf(buf, cap, "no asynchronous-preemption sample yet");
        return;
    }
    uint64_t gfn = rt_host_fn_guest(rip);
    uintptr_t hstart = rt_host_fn_start(rip);
    char gs[96];
    ldr_describe(gfn, gs, sizeof gs);
    snprintf(buf, cap, "thread %#x host exe+%#llx at %s+%#llx", h, (unsigned long long)(rip - plat_exe_base()), gs,
             (unsigned long long)(hstart ? rip - hstart : 0));
}

static void job_inflight_note(uint64_t job, uint32_t f8) {
    uint64_t now = plat_now_ms();
    if (g_inflight_job != job) {
        g_inflight_job = job;
        g_inflight_since_ms = now;
        g_inflight_log_ms = 0;
        g_inflight_stuck3 = 0;
    }
    if (now - g_inflight_since_ms < 1000 || now - g_inflight_log_ms < 1000) return;
    g_inflight_log_ms = now;
    uint64_t task = 0, key = 0, qbase = 0, low = 0, lpc = 0;
    uint32_t qcnt = 0, c0 = 0, c4 = 0, t1c = 0, t74 = 0;
    char kb[96] = "", lpc_s[128] = "(no stx note)";
    dbg_u64(job + 0x128, &task);
    if (task) {
        dbg_u64(task + 0x78, &key);
        dbg_u32(task + 0xb0, &qcnt);
        dbg_u64(task + 0xb8, &qbase);
        dbg_u32(task + 0xc0, &c0);
        dbg_u32(task + 0xc4, &c4);
        dbg_u32(task + 0x1c, &t1c);
        dbg_u32(task + 0x74, &t74);
        if (!dbg_string(key, kb, (int)sizeof kb)) kb[0] = 0;
    }
    int lreg = task && excl_note_lookup(task + 0x1c, &low, &lpc);
    if (lreg) ldr_describe(lpc, lpc_s, sizeof lpc_s);
    rt_log("[HLE_WARN] job-watchdog: main waited %llu ms on in-flight job %#llx (worker status f8=%u, not "
           "completed); task=%#llx key=\"%s\" t74=%u qcount=%u qbase=%#llx ring c0=%u c4=%u task+0x1c=%u "
           "lock_owner=%#llx lock_pc=%s",
           (unsigned long long)(now - g_inflight_since_ms), (unsigned long long)job, f8, (unsigned long long)task,
           kb, t74, qcnt, (unsigned long long)qbase, c0, c4, t1c, (unsigned long long)(lreg ? low : 0), lpc_s);
    // 《健身环大冒险》适配：f8=3 是 f_7000f40420 “刚写完准备取 task+0x1c 锁”的状态。
    // 如果此时锁值已经是 0，说明工作线程不是被锁挡住，而是卡在普通的 LDR 轮询
    // （main+0xf404a8）里：宿主编译器把这个循环不变的读提升到了循环外，锁释放后
    // 它永远不会再读内存。runtime/cpu.h 的 LDn 已改为 relaxed 原子读来阻止提升。
    // 只有连续 3 次（约 3 秒）采样都停在同一个状态才下结论：真正的锁竞争或慢任务
    // 会让 f8 在一秒内变化，不会累积到 3。修复生效后这组 [HLE_INFO] 不应再出现。
    if (!(task && f8 == 3 && t1c == 0)) {
        g_inflight_stuck3 = 0;
        return;
    }
    if (g_inflight_stuck3 < 3 && ++g_inflight_stuck3 < 3) return;
    {
        static uint64_t explained_job;
        static uint32_t last_owner;
        char site[192];
        job_ap_owner_site(site, sizeof site);
        uint32_t owner = __atomic_load_n(&g_ap_last_owner, __ATOMIC_RELAXED);
        if (explained_job != job) {
            explained_job = job;
            rt_log("[HLE_INFO] job-watchdog: worker status f8=3 with task+0x1c=0: the worker is not "
                   "waiting on the job lock; it spins in the plain-LDR test loop of f_7000f40420 "
                   "(main+0xf404a8) without re-reading guest memory (host compiler LICM hoisted the "
                   "load). runtime/cpu.h lifts LDn as relaxed atomic loads so the poll re-executes.");
        }
        if (last_owner != owner) {
            last_owner = owner;
            rt_log("[HLE_INFO] job-watchdog: %s; job=%#llx task=%#llx lock %#llx=0 slot f8=3", site,
                   (unsigned long long)job, (unsigned long long)task, (unsigned long long)(task + 0x1c));
        }
    }
}

// ---- 《健身环大冒险》适配：slot 已投递但 Job worker 未被唤醒（f8=1, q118>=1）----
//
// 2026-12-01 停帧现场（E:\rft-install\testgame\logs\xc3.log 第 757-799 行）：
//   - 主线程 0x1001 睡在 slot 0x1351cf390 的完成事件（slot+0x168，事件字=1）上；
//   - slot+0xf8 == 1：f_7000f415e0 已经把 job 投进 slot 环形队列并置“已投递”，
//     但 worker 始终没有进入 f_7000f41630 把状态推进到 2/9；
//   - slot+0x118 == 1：slot 自己的环形队列里确实还有 1 个待处理 job；
//   - slot+0x128 -> 0x171558ab0（"ActorCalcList" 任务），任务环 c0=5 / c4=0：
//     5 个 Actor 计算条目已经入队，一个都没被 worker 取走；
//   - 所有 Job worker（本作原始优先级 p44）都睡在 ReceiveMessageQueue 的条件变量
//     （W_CONDVAR）上，主线程在 W_ADDRESS 上等 slot 完成事件。
// 结论：主线程投递 job 之后，负责叫醒 worker 的那次条件变量 signal 丢了。
// 这时绝不能沿用 job_event_ready 的 f8=0/9 完成信号补发：那会让主线程直接跳过
// 5 个尚未执行的 Actor 条目，UI/控制器状态机（f_70000fe510 -> f_700010d1c0）
// 永远不会前进。正确做法是给 worker 的条件变量补一次广播，让 ReceiveMessageQueue
// 的等待返回，worker 重新检查消息队列/槽位后自然会取走 q118 里的 job 并执行全部条目，
// 最后由 worker 自己正常 signal slot 完成事件。
//
// 安全边界（宁可少做，不可误伤）：
//   1) 只处理“主线程明确睡在 slot+0x168 完成事件、事件字=1”的现场（kern_job_poll
//      已经做过这层过滤），并且 slot 的 f8/q118/task 布局必须通过只读校验；
//   2) 任务必须处于运行态（task+0x18=1/2）、任务自旋锁空闲（task+0x1c=0）、且任务
//      环里确实还有未取走条目（c4 < c0）——三者缺一不发；
//   3) 同一 slot 的该形态必须连续存在 >= 2 ms 才动手。正常帧里 f8=1 只存在几微秒，
//      2 ms 轮询第一次只记录，第二次（>= 2 ms）才广播，不会干扰正常投递；
//   4) 广播只使用与 SVC 0x1D（SignalProcessWideKey）完全相同的 lock_acquire_for()
//      交接方式，绝不直接 wake()——直接 wake 会让等待者在没有拿到 user-mode 锁的
//      情况下从 WaitProcessWideKeyAtomic 返回，破坏游戏的锁协议；同时绝不改写
//      slot/task 的任何 Guest 字段；
//   5) 候选 key 只取“原始优先级 == JOB_WORKER_PRIO(44) 且处于 W_CONDVAR”的线程：本作
//      Job worker 都是 p44；主线程自己睡在 W_ADDRESS，不会被这里碰到。每个 key 按
//      广播语义唤醒其上的全部等待者（与游戏自己 signal 的行为一致），上限 8 个 key /
//      16 个线程，防止异常现场把整个等待队列掀翻；
//   6) 前 8 次打印 [HLE_INFO] job-wake 日志，之后静默（与 job rescue 的限速一致）；
//   7) 定向放宽掩码（2026-12-01 追加）：对被唤醒的 p44 worker 临时把掩码放宽为 0x7，
//      让紧接着的 core_offer() 能分配原本被掩码排除的空闲核心；该线程下一次
//      core_put() 时立即恢复原掩码。全局默认掩码保持不变（启动期零改动），避免
//      永久放宽导致的启动界面闪烁与 main+0xfe9c10 并发空指针竞争。
//      实现与恢复点见 job_relax_worker_mask() / job_unrelax_worker_mask()。
//
// 顺带审计（用户要求）：本 runtime 里条件变量的等待/广播是 SVC 0x1C/0x1D，
// SignalToAddress 是 0x35、WaitForAddress 是 0x34。0x1C 的既有顺序已经是
// “先写 key=1 -> lock_handoff 释放用户锁 -> 仍在 G 之下把线程挂进 g_wait ->
// plat_cond_wait 才释放 G”，而 0x1D 必须先拿 G 才能 pick 等待者，所以两者之间
// 不存在可插入的丢失唤醒窗口（kernel.c 的 0x1C 注释已记录这个顺序的来由）。
// 这里不重复改动那条热路径，只复用同一套 lock_acquire_for 协议。
// JOB_WORKER_PRIO 定义在文件前部 relax_worker_mask 一节，这里直接复用，避免重复定义。
static uint64_t g_nudge_job;        // 正在观察的 slot（0 = 没有）
static uint64_t g_nudge_since_ms;   // 第一次看到 f8=1/q118>=1 形态的时间（毫秒）
static uint64_t g_nudge_last_ms;    // 上次实际广播的时间（毫秒）
static volatile int32_t g_nudge_logs;

static void lock_acquire_for(RtThread *t, uint64_t addr, uint32_t tag);   // 定义在文件后部

// 只读校验：“slot 已投递、worker 尚未开始处理”。返回 1 时填出任务与任务环计数。
static int job_post_stalled(uint64_t job, uint64_t *task_out, uint32_t *c0_out, uint32_t *c4_out) {
    if (!job || !dbg_readable(job, 0x16c)) return 0;   // 一次验证 slot 对象（f8/q118/task 都在内）
    uint32_t f8 = rd32_u(job + 0xf8);
    if (f8 != 1) return 0;                            // 只认“已投递、未开始”
    if (rd32_u(job + 0x118) == 0) return 0;           // slot 队列里必须有 job
    uint64_t task = rd64_u(job + 0x128);
    if (!task || (task & 7) || !dbg_readable(task, 0x140)) return 0;   // 当前关联的任务
    // 任务对象和事件包装对象的第一个 qword 都应是模块内 vtable：排除 slot+0x128
    // 恰好是普通堆指针的误判（与 job_event_ready 使用同一证据）。
    uint64_t tvt = rd64_u(task), hvt = rd64_u(task + 0x28);
    if (tvt - 0x7000000000ull >= 0x40000000ull) return 0;
    if (hvt - 0x7000000000ull >= 0x40000000ull) return 0;
    // 0 = 刚构造/尚未开跑（f8=1 的 worker 还没进入 f_7000f41630 时就可能是 0），
    // 1/2 = f_7000f403a0 的执行/汇总态。>2 不是有效任务状态，直接拒绝。
    uint32_t state = rd32_u(task + 0x18);
    if (state > 2) return 0;
    if (rd32_u(task + 0x1c) != 0) return 0;           // 任务自旋锁必须空闲
    uint32_t c0 = rd32_u(task + 0xc0), c4 = rd32_u(task + 0xc4);
    if (c4 >= c0) return 0;   // 没有“已入队但未被取走”的条目：不是本次形态
    if (task_out) *task_out = task;
    if (c0_out) *c0_out = c0;
    if (c4_out) *c4_out = c4;
    return 1;
}

// 持有 G：对 key 做一次与 SVC 0x1D 相同的广播。返回唤醒/交接的线程数。
// lock_acquire_for 的语义：用户锁空闲 -> 直接把锁交给该线程并 wake()（wake() 内部
// 会调用 core_offer()，被唤醒线程当场拿到一个允许的空闲虚拟核心）；锁被占 ->
// 该线程转成 W_LOCK 排到锁等待队列，由锁的持有者在 lock_handoff 时叫醒。
static int job_nudge_broadcast_locked(uint64_t key, uint32_t *handles, int max_handles) {
    int woke = 0;
    for (RtThread *w; woke < 8 && (w = pick(W_CONDVAR, key)) != NULL;) {
        // 《健身环大冒险》适配：只对即将唤醒的 p44 Job worker 做定向、临时放宽，
        // 让它能拿到原本单核掩码不允许的空闲核心（例如 Core 0）。恢复点在 core_put。
        if (w->prio == JOB_WORKER_PRIO) job_relax_worker_mask(w);
        if (handles && woke < max_handles) handles[woke] = w->handle;
        lock_acquire_for(w, w->waddr, w->wtag);
        woke++;
    }
    int left = 0;
    for (RtThread *w = g_wait; w && !left; w = w->next) left = w->wkind == W_CONDVAR && w->wkey == key;
    if (!left) __atomic_store_n((uint32_t *)(uintptr_t)key, 0, __ATOMIC_SEQ_CST);  // 与 SVC 0x1D 一致
    return woke;
}

// 持有 G：找出空闲 Job worker 的条件变量 key，逐个广播。返回被唤醒/交接的线程数。
static int job_nudge_workers_locked(uint32_t *handles, int max_handles) {
    uint64_t keys[8];
    int nk = 0, nw = 0;
    for (RtThread *w = g_wait; w && nk < 8; w = w->next) {
        // 只认本作 Job worker：原始优先级 44，且正睡在条件变量上（ReceiveMessageQueue）。
        // 主线程自己也是 p44，但它睡在 W_ADDRESS，不会被这个过滤命中。
        if (w == __atomic_load_n(&g_main, __ATOMIC_RELAXED)) continue;
        if (w->wkind != W_CONDVAR || w->prio != JOB_WORKER_PRIO) continue;
        // 防御：key/锁地址必须仍可读，否则下面的广播会写坏宿主内存。
        if (!w->wkey || !plat_mem_readable(w->wkey, 4)) continue;
        if (!w->waddr || !plat_mem_readable(w->waddr, 4)) continue;
        int seen = 0;
        for (int i = 0; i < nk; i++)
            if (keys[i] == w->wkey) { seen = 1; break; }
        if (!seen) keys[nk++] = w->wkey;
    }
    for (int i = 0; i < nk && nw < max_handles; i++)
        nw += job_nudge_broadcast_locked(keys[i], handles + nw, max_handles - nw);
    return nw;
}

// 《健身环大冒险》适配：单执行器任务事件的丢失唤醒救援（2026-12-02 新冒险开场动画）。
//
// 停帧现场（logs/xc3.log 第 14154 行起）：
//   主线程 0x1001 在 slot 0x1350ce390 的完成事件 slot+0x168 上等待（事件字=1，f8=1，q118=1）；
//   执行器 0x100c 在同一个 slot 当前任务 actorAddJob 的完成事件 task+0x48 上等待；
//   任务环 c0=1（一个新条目已入队）、c4=0（还没人认领）、task+0x1c 自旋锁空闲。
//   产生者把新条目入环后，f_7000f41630 里的执行器已经跑完上一轮批处理、进了
//   f_7000f403A0 的“等任务完成”；Clear/Signal 竞态把这次的唤醒信号丢掉了。
//   f_403A0 被唤醒后 f_41630 会重新从 slot 环取出同一个任务跑批处理（把 c4 追上 c0），
//   所以只要补发一次任务完成事件，执行器就会自己把条目处理掉。
//
// 判定（全部成立才补发，任何一项不成立都保持原状）：
//   1) slot 仍是“已投递、未开始”（f8=1）且 slot 环非空（q118!=0）；
//   2) 任务仍活跃（state 1/2）、任务自旋锁空闲、存在未认领条目（c4 < c0）；
//   3) 确实有执行器（W_ADDRESS 等待者）睡在任务完成事件 task+0x48 上；
//   4) 没有其它线程仍在任务调用栈上（task_executor_busy，已睡在事件上的执行器除外），
//      避免在别人正常跑批处理时提前唤醒、破坏任务生命周期。
// 执行器醒来后重新取 slot 环里的任务；如果没有这条救援，主线程会一直等到 4 秒看门狗。
// 持有 G 调用。返回 1 表示确实 CAS 了事件字（1 -> 2）。
static int job_kick_pending_task_locked(uint64_t job) {
    if (!job || !dbg_readable(job, 0x16c)) return 0;
    if (rd32_u(job + 0xf8) != 1) return 0;              // 只认“已投递、未开始”
    if (rd32_u(job + 0x118) == 0) return 0;             // slot 环必须非空，执行器醒来才有活可干
    uint64_t task = rd64_u(job + 0x128);
    if (!task || (task & 7) || !dbg_readable(task, 0x140)) return 0;
    uint32_t state = rd32_u(task + 0x18);
    if (state != 1 && state != 2) return 0;             // 任务必须仍活跃
    if (rd32_u(task + 0x1c) != 0) return 0;             // 任务自旋锁空闲
    uint32_t c0 = rd32_u(task + 0xc0), c4 = rd32_u(task + 0xc4);
    if (c4 >= c0) return 0;                             // 没有“已入队、未认领”的条目
    uint64_t ev = task + 0x48;                          // 任务完成事件（LightEvent 的等待字）
    if (!pick(W_ADDRESS, ev)) return 0;                 // 没有执行器睡在任务事件上
    if (task_executor_busy(task, ev, tcur)) return 0;   // 还有执行者在跑，不要提前唤醒
    uint32_t expect = 1;
    int released = __atomic_compare_exchange_n((uint32_t *)(uintptr_t)ev, &expect, 2, 0, __ATOMIC_SEQ_CST,
                                               __ATOMIC_RELAXED);
    int woke = 0;
    if (released)
        for (RtThread *w; (w = pick(W_ADDRESS, ev)) != NULL;) {
            wake(w, 0);
            woke++;
        }
    static volatile int32_t kick_logs;
    if (plat_xadd32(&kick_logs, 1) < 8)
        rt_log("[HLE_INFO] job-wake: task %#llx has unclaimed item(s) (ring c0=%u c4=%u) while executor(s) "
               "sleep on task event; %s, woke %d (slot %#llx q118=1)",
               (unsigned long long)task, c0, c4,
               released ? "signalled the task completion event" : "task event already changed",
               woke, (unsigned long long)job);
    return released;
}

// 2 ms 周期的判定与执行入口（宿主看门狗或任意 unlock() 之后调用，不持有 G）。
// 同一 slot 的 f8=1/q118>=1 形态必须连续存在 >= 2 ms 才广播。
static void job_nudge_poll(uint64_t job) {
    uint64_t task = 0;
    uint32_t c0 = 0, c4 = 0;
    if (!job_post_stalled(job, &task, &c0, &c4)) {
        g_nudge_job = 0;   // 形态消失：下一次重新计时
        return;
    }
    uint64_t now = plat_now_ms();
    if (g_nudge_job != job) {   // 新现场：先记录首次出现时间，下一次轮询再决定
        g_nudge_job = job;
        g_nudge_since_ms = now;
        g_nudge_last_ms = 0;
        return;
    }
    if (now - g_nudge_since_ms < 2) return;                       // 正常帧的微秒级投递窗口
    if (g_nudge_last_ms && now - g_nudge_last_ms < 2) return;     // 限速：2 ms 内最多广播一次
    uint32_t handles[16];
    int woke, kicked;
    lock();
    woke = job_nudge_workers_locked(handles, 16);
    // 《健身环大冒险》适配：除了广播空闲 worker，还要处理“执行器本身睡在任务完成
    // 事件上、任务环里已有未认领条目”的单执行器丢唤醒（见上面函数说明）。
    kicked = job_kick_pending_task_locked(job);
    unlock();
    if (!woke && !kicked) return;
    g_nudge_last_ms = now;
    if (woke > 16) woke = 16;   // 一次广播最多记录 16 个句柄；多出的只计入唤醒数
    for (int i = 0; i < woke; i++)
        if (plat_xadd32(&g_nudge_logs, 1) < 8)
            rt_log("[HLE_INFO] job-wake: nudged idle worker thread %#x for slot %#llx "
                   "(f8=1, q118=1, c4 < c0; ring c0=%u c4=%u, task=%#llx)",
                   handles[i], (unsigned long long)job, c0, c4, (unsigned long long)task);
}

// 《健身环大冒险》适配：worker slot 完成事件丢失的主动补救（宿主看门狗，每 2 ms 调用）。
// kernel.h 有对外声明；boot.c 的 idle_watch 以 2 ms 周期调用，命中时才短暂拿 G，
// 其他情况下只做几次无锁原子读和可读性检查，开销可以忽略。
// 《健身环大冒险》适配：任务完成事件布局判定（定义在文件后部；kern_job_poll 需要
// 先用它排除“waddr-0x48 是任务对象”的等待，避免把 waddr-0x168 的无关堆内存当成 slot）。
static int task_event_layout(uint64_t addr, uint64_t *task_out);

// 《健身环大冒险》适配：丢失信号补发是每帧都可能发生的常态竞态（worker 与主线程的
// 微秒级调度窗口），补发本身已经被提速到 0 µs；同步写日志（尤其是 Windows 控制台/
// 文件 I/O）反而成了每帧的主要开销。这里只保留前 5 次完整现场，之后完全静默救援，
// 需要排查时设置 XC3_JOB_RESCUE=0 关闭补发（本函数直接返回、不改 Guest 内存），改用
// kern_main_idle_note 的 5 秒停帧现场诊断观察。
static volatile int32_t g_job_rescue_logs;

void kern_job_poll(void) {
    // 《健身环大冒险》适配：启动初始化（<= 60 帧，约 1 秒）期间 0x100c/0x100d 保持原始
    // 单核掩码，避免永久放宽导致开场 Logo 视频闪烁；跨过 60 帧后在这里补一次放宽，
    // 确保玩家无论何时按键跳过安装指南动画，主场景都不会遇到 Job worker 停帧。
    // 该函数在每个 SVC 入口 / 每次 unlock 之后都会调用，快路径只有一条原子读。
    relax_job_workers_sweep();
    RtThread *m = __atomic_load_n(&g_main, __ATOMIC_RELAXED);
    if (!m) return;
    uint32_t wk = __atomic_load_n(&m->wkind, __ATOMIC_RELAXED);
    uint64_t waddr = __atomic_load_n(&m->waddr, __ATOMIC_RELAXED);
    if (wk != W_ADDRESS || !waddr || !dbg_readable(waddr, 4)) {
        g_inflight_job = 0;
        return;
    }
    uint32_t word = __atomic_load_n((const uint32_t *)(uintptr_t)waddr, __ATOMIC_RELAXED);
    if (word != 1) {   // 主线程已不在这个事件上等待：清掉“进行中”计时
        g_inflight_job = 0;
        return;
    }
    uint32_t f8 = 0;
    uint64_t waiting_job = waddr > 0x168 ? waddr - 0x168 : 0;
    if (waiting_job && dbg_u32(waiting_job + 0xf8, &f8) && f8 >= 3 && f8 <= 6) {
        job_inflight_note(waiting_job, f8);
        return;   // 任务仍在 worker 手里，绝不能补发完成事件
    }
    // 任务完成事件（waddr-0x48 布局）不是 slot 事件：它的 waddr-0x168 指向无关堆内存，
    // 按 slot 逻辑写 job+0xf8 会破坏游戏数据。任务事件由 WaitForAddress 的“全员入睡”
    // 快路径和 4 秒死锁看门狗处理。
    if (task_event_layout(waddr, NULL)) return;
    // 《健身环大冒险》适配：f8=1 且 q118>=1 = job 已进入 slot 队列，但 worker 没被
    // 叫醒（条件变量 signal 丢失）。这里只给空闲 Job worker 补一次条件变量广播；
    // 绝不能补发完成事件——那会让 q118 里尚未执行的 Actor 条目被整体跳过。
    // 详见 job_nudge_poll 上方的现场与安全边界说明；XC3_JOB_RESCUE=0 时同样只观察。
    if (waiting_job && f8 == 1) {
        if (job_rescue_enabled()) job_nudge_poll(waiting_job);
        return;
    }
    uint64_t job = 0;
    if (!job_event_ready(waddr, &job) || !job_rescue_enabled()) return;
    // 注意：job_signal_event 的 -1（任务仍有真正的执行者）不是错误，下一次 2 ms 轮询会重试；
    // 只有 > 0（确实 CAS 成功）才记账/打印，避免把“拒绝补发”误当成“已救援”。
    if (job_signal_event(waddr) > 0) {
        // 只打印前 5 次完整现场；之后静默补发（见 g_job_rescue_logs 的说明）。
        if (plat_xadd32(&g_job_rescue_logs, 1) < 5) {
            // 同时打印该 slot 当前 task 的名字和条目队列状态：如果 qcount 很大或是
            // RenderDisplay::draw(Middle)，主线程被唤醒后会亲自进入这个任务的条目循环；
            // 下一次停帧就可以把这个任务和新的主线程卡住位置对应起来。
            uint64_t task = 0, key = 0, qbase = 0;
            uint32_t qcnt = 0, c0 = 0, c4 = 0;
            char keybuf[96] = "";
            dbg_u64(job + 0x128, &task);
            if (task) {
                dbg_u64(task + 0x78, &key);
                dbg_u32(task + 0xb0, &qcnt);
                dbg_u64(task + 0xb8, &qbase);
                dbg_u32(task + 0xc0, &c0);
                dbg_u32(task + 0xc4, &c4);
                if (!dbg_string(key, keybuf, (int)sizeof keybuf)) keybuf[0] = 0;
            }
            rt_log("[HLE_WARN] job-watchdog: job %#llx worker is idle (f8=0, q118=0) but completion event %#llx "
                   "was never signalled; injected LightEvent signal (further rescues are silent; "
                   "XC3_JOB_RESCUE=0 disables)",
                   (unsigned long long)job, (unsigned long long)waddr);
            rt_log("[HLE_INFO] job-watchdog: slot task=%#llx key=\"%s\" qcount=%u qbase=%#llx ring c0=%u c4=%u",
                   (unsigned long long)task, keybuf, qcnt, (unsigned long long)qbase, c0, c4);
        }
    }
}

// ---- 《健身环大冒险》适配：多等待者 LightEvent 死锁的自动破解 ----
//
// 与上面的 job_event_ready 不同，这里处理的是**任务对象自己的完成事件**（task+0x48）。第 946 帧
// 的现场是：
//   - 主线程 0x1001 在 f_7000f41040（Job::WaitAll）里调用 slot[0] 的 vt+0x98，
//     进入 f_7000f41630 执行 ActorCalcList 任务的 stage 0；
//   - 工作线程 0x100c/0x100d 在各自的 f_7000f360a0 工作循环里调用同一个 vt+0x88/0x98，
//     执行**同一个任务对象**的 stage 1/2（三个 slot 的 +0xf4 分别是 0/1/2）；
//   - 三个线程都跑完自己的批处理，进入 f_7000f403a0：任务 state(+0x18)=1/2 且
//     任务虚表 +0x18 返回“未完成”，于是都在 f_7000f35120(task+0x28) 上等待任务事件；
//   - 任务完成只可能由这三个执行器在“progress(+0x70) 达到 target(+0x58+stage*4)”时
//     调用 f_7000f35160 发出。三个执行器全部睡下后，进程里再也不存在能发信号的线程
//     （其余线程都在 ReceiveMessageQueue / 音频休眠），事件字永远停在 1。
// 这和游戏自身的 Clear/Signal 竞态有关（f_7000f41630 每个执行器开头都会
// f_7000f35170 Clear 任务事件；另一个执行器在 Clear 与等待之间发出的 signal 会被清掉），
// 我们比 Switch 更快的调度正好踩中了它。现有 job_event_ready 只认 slot+0x168 的事件布局、
// 且要求 slot+0xf8==0，任务事件（task+0x48、slot+0xf8==9）完全不在它的识别范围内。
//
// 破解判定（宁可慢，也不误伤）：
//   1) 画面已经 3 秒没有变化（调用方只在 idle_ms >= 3000 时调用）；
//   2) 同一地址上有 >= 2 个 W_ADDRESS 等待者，且事件字 == 1（有等待者、未 signal）；
//   3) 该地址符合任务事件布局：waddr-0x48（任务对象）或 waddr-0x20（事件包装对象）的
//      第一个 qword 是 main/subsdk 模块内的 vtable 指针；普通 futex 不满足，交给别处处理；
//   4) 这个“等待者集合 + 事件字 + 任务 state/进度”的现场连续 **4 秒**完全不变。
//      Job 完成事件正常在毫秒级解决；连续 4 秒无人推进只可能是死锁。即使用户在加载慢的
//      硬盘上等待 I/O，执行 I/O 的工作线程也会运行、任务进度会变，计时会自动重置。
// 动作：CAS 事件字 1 -> 2（等价于一次 LightEvent signal），并按优先级唤醒该地址上的
// **全部**等待者。三个执行器从 f_7000f403a0 返回后各自把 slot 状态写成 0xa/2，环形队列
// 已空时再走 f_7000f41990：清 slot+0x128、slot+0xf8=0 并 signal slot 的完成事件
// (slot+0x168)，f_7000f41040 等待 slot[1]/slot[2] 的那一步才能继续。
// 这里**不修改**任务/worker 的任何字段（不能套用 job_signal_event 的 job+0xf8=1，
// 因为 waddr-0x168 对任务事件来说是无关内存）。任务事件是 auto-clear，留下的 2 会在下一次
// f_7000f35170(task+0x28) 时被清掉，不影响后续帧。
// 环境变量 XC3_DEADLOCK_BREAK=0/off 可关闭：只打印现场，不修改 Guest 内存。
// 注意：task+0x48 布局、>=(2) 个执行器已入睡且 progress==0 的情况，已经在
// WaitForAddress 的 SVC 入口由 kern_task_event_all_asleep() 在 0 ms 直接补发：
//   - active 标志全 0 的正常路径在“最后一位执行器入队”的瞬间触发；
//   - 某个 stage 本轮没有条目、worker 未经过 f_7000f403a0 而留下陈旧 active 位的
//     变体，在第二位执行器入队时触发（额外检查任务锁/认领队列/没有线程仍在任务里）。
// 本看门狗只兜底 progress!=0、mask 高位或其它布局的变体。
static uint64_t g_dlb_addr;        // 正在观察的等待地址（0 表示没有）
static uint64_t g_dlb_sig;         // 现场指纹：等待者集合 + 事件字 + 任务 state/进度
static uint64_t g_dlb_since;       // 同一现场第一次被看到的时间（毫秒）
static uint64_t g_dlb_log_ms;      // “开始观察”日志的限速时间
static uint64_t g_dlb_last_ms;     // 上次补发时间（两次补发至少间隔 5 秒）
static int g_dlb_breaks;           // 已补发次数（日志编号）

static int dlb_enabled(void) {
    // 该开关现在会被 WaitForAddress 的快路径按 LightEvent 等待频繁查询（正常情况下可到
    // 每帧上百次），所以第一次读取 config 后缓存结果；环境变量/ini 在进程启动后不再变化。
    static int cached = -1;
    int v = __atomic_load_n(&cached, __ATOMIC_RELAXED);
    if (v < 0) {
        const char *env = cfg_get("XC3_DEADLOCK_BREAK");
        v = !(env && (!strcmp(env, "0") || !strcmp(env, "off") || !strcmp(env, "OFF")));
        __atomic_store_n(&cached, v, __ATOMIC_RELAXED);
    }
    return v;
}

// 由宿主看门狗（每秒一次）调用。返回 1 表示本次真的注入了完成信号。
static int kern_deadlock_break(uint64_t idle_ms) {
    if (idle_ms < 3000 || !dlb_enabled()) return 0;
    uint64_t now = plat_now_ms();
    if (g_dlb_last_ms && now - g_dlb_last_ms < 5000) return 0;

    lock();
    // 1) 找等待人数最多的 W_ADDRESS 组（只统计事件字仍为 1 的地址）。
    uint64_t addr = 0;
    int nbest = 0;
    for (RtThread *t = g_wait; t; t = t->next) {
        if (t->wkind != W_ADDRESS || !t->waddr) continue;
        int n = 0;
        for (RtThread *u = g_wait; u; u = u->next)
            if (u->wkind == W_ADDRESS && u->waddr == t->waddr) n++;
        if (n > nbest) {
            nbest = n;
            addr = t->waddr;
        }
    }
    if (nbest < 2 || !addr || !plat_mem_readable(addr, 4)) {
        g_dlb_addr = 0;
        unlock();
        return 0;
    }
    uint32_t word = __atomic_load_n((const uint32_t *)(uintptr_t)addr, __ATOMIC_RELAXED);
    if (word != 1) {
        g_dlb_addr = 0;
        unlock();
        return 0;
    }

    // 2) 只接管“任务完成事件”的两种布局；其它等待地址（例如普通 futex 或 slot 事件）
    //    不在这里处理，避免误伤。
    uint64_t task = addr >= 0x48 ? addr - 0x48 : 0;
    uint64_t holder = addr >= 0x20 ? addr - 0x20 : 0;
    uint64_t tvt = 0, hvt = 0;
    int is_task = task && dbg_u64(task, &tvt) && tvt - 0x7000000000ull < 0x40000000ull;
    int is_holder = holder && dbg_u64(holder, &hvt) && hvt - 0x7000000000ull < 0x40000000ull;
    if (!is_task && !is_holder) {
        g_dlb_addr = 0;
        unlock();
        return 0;
    }

    // 3) 现场指纹：等待者句柄集合 + 事件字 + 任务 state/进度。
    //    任何一项变化都说明系统还在推进（有人 signal、有人醒来、任务进度变了），
    //    4 秒计时重新开始。
    uint64_t sig = (uint64_t)nbest * 0x9E3779B97F4A7C15ull ^ (uint64_t)word;
    uint64_t handles = 0;
    for (RtThread *t = g_wait; t; t = t->next)
        if (t->wkind == W_ADDRESS && t->waddr == addr) {
            sig ^= 0xBF58476D1CE4E5B9ull * ((uint64_t)t->handle + 1);
            handles |= 1ull << (t->handle & 63);
        }
    if (is_task) {
        uint32_t s18 = 0, prog = 0;
        dbg_u32(task + 0x18, &s18);
        dbg_u32(task + 0x70, &prog);
        sig ^= ((uint64_t)s18 << 32) | prog;
    }
    if (addr != g_dlb_addr || sig != g_dlb_sig) {
        g_dlb_addr = addr;
        g_dlb_sig = sig;
        g_dlb_since = now;
        if (!g_dlb_log_ms || now - g_dlb_log_ms >= 2000) {
            g_dlb_log_ms = now;
            rt_log("[HLE_INFO] deadlock-watch: %d threads wait on LightEvent %#llx (word=1, handles=%#llx, task=%s); "
                   "if nothing changes for 4 s the completion signal will be injected",
                   nbest, (unsigned long long)addr, (unsigned long long)handles,
                   is_task ? "task+0x48 layout" : "event wrapper");
        }
        unlock();
        return 0;
    }
    if (now - g_dlb_since < 4000) {   // 现场稳定但还没到 4 秒：继续观察
        unlock();
        return 0;
    }

    // 4) 达到破解条件：先打印任务现场，再 CAS 1 -> 2 并唤醒该地址上的全部等待者。
    g_dlb_last_ms = now;
    g_dlb_addr = 0;
    int no = ++g_dlb_breaks;
    rt_log("[HLE_WARN] deadlock-break #%d: %d threads waited %llu ms on LightEvent %#llx without a signal "
           "(word=1, task=%#llx, %s); injecting the completion signal and waking all "
           "(XC3_DEADLOCK_BREAK=0 disables)",
           no, nbest, (unsigned long long)(now - g_dlb_since), (unsigned long long)addr,
           (unsigned long long)(is_task ? task : 0), is_task ? "task+0x48 layout" : "event wrapper");
    dbg_dump_wait_owner(addr);
    uint32_t expect = 1;
    int ok = __atomic_compare_exchange_n((uint32_t *)(uintptr_t)addr, &expect, 2, 0, __ATOMIC_SEQ_CST,
                                         __ATOMIC_RELAXED);
    int woke = 0;
    char pc[160];
    for (RtThread *w; (w = pick(W_ADDRESS, addr)) != NULL;) {
        rt_log("[HLE_INFO] deadlock-break: waking thread %#x p%d%s, last SVC %#x at %s", w->handle, w->prio,
               __atomic_load_n(&w->is_main, __ATOMIC_RELAXED) ? " (main)" : "", w->last_svc,
               ldr_describe(w->last_svc_pc, pc, sizeof pc));
        wake(w, 0);
        woke++;
    }
    unlock();
    // 读出最终事件字：CAS 成功时应为 2；若 CAS 失败（期间别人先 signal 了）则保持原值。
    uint32_t after = plat_mem_readable(addr, 4)
                         ? __atomic_load_n((const uint32_t *)(uintptr_t)addr, __ATOMIC_RELAXED)
                         : 0;
    rt_log("[HLE_INFO] deadlock-break #%d: %s (event word now %#x), woke %d of %d waiters", no,
           ok ? "signal injected" : "not needed (word changed)", after, woke, nbest);
    return ok;
}

// ---- 《健身环大冒险》适配：ActorCalcList 任务事件“全员已入睡”的即时判定 ----
//
// 第 946 帧之后，背景画面的世界更新（gen/main 的 f_7000056490，调用链见
// f_70006c1600 -> f_7000056490 -> f_700125a1a0 -> f_70012596c0）会按 phase 逐个提交
// “ActorCalcList” 任务。实测死锁的 phase 任务满足：
//   - task+0x20 worker mask = 7：slot 0/1/2 三个执行器参与（slot 的 +0xf4 = 0/1/2）；
//   - task+0x18 state = 1；task+0x70 progress = 0；
//   - task+0x64/+0x68/+0x6c 的 per-stage active 标志全部为 0（每个执行器在
//     f_7000f403a0 里、进入等待之前把自己那一位清 0）；
//   - 三个执行器全部阻塞在 task+0x48 的 LightEvent 上，事件字 = 1。
//
// 任务完成信号只可能由这些执行器自己在 f_7000f41630 里、当 progress >= 目标时
// 调用 f_7000f35160 发出。三个执行器全部入睡后，进程里已经**绝对不可能**再出现
// 任何 signal 者 —— 这是确定性死锁，不需要像看门狗那样等 4 秒。
//
// 本函数在 WaitForAddress(type=2, value=1) 的 SVC 入口、持有 G 时调用。它统计当前
// 已经睡在该地址上的 W_ADDRESS 等待者，加上**本线程**（马上也要睡）正好达到
// popcount(mask) 时返回 1，调用方立即注入 1 -> 2 并唤醒全部等待者，让三个执行器
// 立刻从 f_7000f403a0 返回、各自 signal 自己的 slot 事件，恢复每帧 60 次世界更新。
//
// 为避免误伤，任何一项布局证据不成立都返回 0（保持正常的阻塞等待）：
//   - waddr-0x48（任务）和 waddr-0x20（事件包装对象）的第一个 qword 都必须是模块内
//     vtable 指针；
//   - mask 只能是低 8 位的非零值、参与 slot 数 2..8（本作实测 3）；
//   - state 必须是 1/2（f_403a0 只在 1/2 时等待）、progress 必须为 0（与用户现场一致）；
//   - 正常变体：所有参与 stage 的 active 标志已经清 0（证明它们都完成了批处理收尾），
//     且等待者数量（不含本线程）+ 1 >= 参与 slot 数。
//
// ---- 陈旧 active 标志变体（最新日志里的 0 帧冻结） ----
// 现场：main-idle 打印 active=0/1/0、mask=0x7、state=1、progress=0、lock1c=0、
// ring c0=1 c4=1；主线程 0x1001 与 0x100d 已睡在 LightEvent 0x171510390 上，
// 而第三个执行器（0x100c）已经去执行别的 Job（hang 转储里 pc=main+0x1554a90，
// x20 指向另一个任务对象，已经不在本任务的调用栈上）。
//
// 原因在 gen/main 的 f_7000f41630：某个 stage 本轮没有分到条目时，工作线程在函数
// 顶部的“队列为空”分支（L_7000f41990）直接返回消息队列，**不经过 f_7000f403a0**，
// 而清理 active[stage] 的代码只在 f_7000f403a0 里。于是该 stage 的 active 位永远
// 留 1，旧判据“标志必须全 0”永远不成立，只能等 4 秒看门狗 —— 表现就是每帧冻结
// 4 秒、声音卡顿。
//
// 当 active 未全清时，改用下面的证据链判定“标志只是陈旧，任务里已经没有任何
// 执行者”（任何一项不成立都保持正常等待）：
//   1) 至少 2 个参与执行器已经睡在 addr 上（本线程 + 已有等待者 >= 2）；
//   2) 任务自旋锁 task+0x1c == 0（没有 worker 正在批处理临界区里）；
//   3) task+0xc0（已入队条目数）<= task+0xc4（已被 worker 认领的条目数）：
//      不存在“已经排队、但还没被任何执行器取走”的条目；
//   4) g_all 里没有任何线程仍在该任务的调用栈上（task_executor_busy：任务指针
//      在 f_7000f40420/f_7000f41630 中保存在 callee-saved 的 x20/x21 里，任务
//      回调执行期间不会改变；已睡在 addr 上的执行器与本线程除外）。
// progress != 0、mask 高位或其它布局的变体仍由 4 秒看门狗兜底。
// 任务完成事件布局判定：waddr-0x48 是任务对象（vtable 在模块内）、任务 +0x28 是
// 事件包装对象（vtable 也在模块内）。只有这种布局才允许走“全员入睡”的即时补发；
// worker slot 的完成事件（waddr-0x168）不满足 task+0 的 vtable 检查，由 SVC 0x34
// 里下面的 job_event_ready 快路径单独处理，两者互不误判。
static int task_event_layout(uint64_t addr, uint64_t *task_out) {
    if (addr < 0x48) return 0;
    uint64_t task = addr - 0x48;
    // 《健身环大冒险》适配：一次验证整个任务头 [task, task+0x140)（后续判定要读的所有
    // 字段都在其中），而不是每个字段一次 VirtualQuery。两个 vtable 都在模块内才算任务
    // 完成事件布局；worker slot 的 waddr-0x48（slot+0x120 锁字）不满足该检查。
    if (!dbg_readable(task, 0x140)) return 0;
    uint64_t vt = rd64_u(task), hvt = rd64_u(task + 0x28);
    if (vt - 0x7000000000ull >= 0x40000000ull) return 0;
    if (hvt - 0x7000000000ull >= 0x40000000ull) return 0;
    if (task_out) *task_out = task;
    return 1;
}

// 《健身环大冒险》适配：线程是否只是被抢占在任务的“只读收尾判定”里、正在等虚拟核心。
//
// 28.5 秒主线程冻结的停帧现场（main-idle / hang: 段）：
//   工作线程 0x100c 被抢占时 pc=main+0x134f80（f_7000134f80，任务的 IsComplete 判定），
//   lr=main+0xf403f8（f_7000f403a0 的等待调用点），x20=task、x21=task+0x28；
//   它已经不在任何虚拟核上（core=-1、排在 g_core_wait，mask=0x2 只允许 core 1，
//   而 core 1 当时被音频线程 0x1019 占着），wkind==W_NONE。
// 这段代码只读 task+0x70（progress）并调用任务虚表 +0x10（f_7000f40690，返回
// task+0xc0 的完成目标），既不写队列/回调状态，也不执行任务回调。它的“工作”已经
// 全部完成，只是在等一个虚拟核来做最后一次只读比较。把它算作“仍在执行任务”会让
// task_finished_no_executor() 一直为假，任何补发都被拒绝——这就是那 28.5 秒。
//
// 判定条件（宁可误判为忙也不误伤回调）：
//   - 不在虚拟核上（cur_core < 0）：在核上运行说明它随时可能继续推进，交给它自己完成；
//   - 不在 Guest 等待里（wkind == W_NONE）：排除真正阻塞在锁/事件上的线程；
//   - 下面两种收尾现场之一。
//
// 现场 A：被抢占在 main 的只读收尾判定里（pc 是函数入口；间接调用会把目标写进
// c->pc，见 rt_dispatch）。
#define GUEST_TASK_WAIT_FN     0x7000f403a0ull   // f_7000f403a0：等待前/返回后的收尾（只读任务状态）
#define GUEST_TASK_ISCOMPLETE  0x7000134f80ull   // f_7000134f80：任务 IsComplete 判定（读 progress/target）
#define GUEST_TASK_TARGET_FN   0x7000f40690ull   // f_7000f40690：虚表 +0x10，返回 task+0xc0 完成目标

// 现场 B：被抢占在 sdk 的 LightEvent/TLS 小函数里，但**发起调用的返回地址**仍在
// main 的任务收尾函数体内。11 秒冻结的现场（logs 第 2149/3337/3961 行）：
//   pc=sdk+0xca690 WaitLightEventImpl 时 lr 已经是函数内部（+0x100），
//       但 Guest 帧链 frame 0 = main+0xf417c8，仍在 f_7000f41630 内；
//   pc=sdk+0xca4f0 SignalLightEvent 时 lr=main+0xf419a4，直接在 f_7000f41630 内。
// 这两个调用的发起者都是 slot 分发器的收尾路径（等任务完成事件 / signal 完成事件），
// 不是任务回调。任务回调同样可能调用这些 sdk 函数（例如回调里 SignalLightEvent），
// 那时 lr 和 frame 0 都在回调/f_40420 里，不会落入下面的区间，因此不会被误豁免。
// 收尾函数区间（右端是 gen/main 中下一个函数的起始地址）：
#define GUEST_FIN_403A0_LO      0x7000f403a0ull
#define GUEST_FIN_403A0_HI      0x7000f40420ull   // 下一个函数 f_7000f40420
#define GUEST_FIN_ISCOMPLETE_LO 0x7000134f80ull
#define GUEST_FIN_ISCOMPLETE_HI 0x7000134fb0ull   // 下一个函数 f_7000134fb0
#define GUEST_FIN_TARGET_LO     0x7000f40690ull
#define GUEST_FIN_TARGET_HI     0x7000f406a0ull   // 下一个函数 f_7000f406a0
#define GUEST_FIN_41630_LO      0x7000f41630ull
#define GUEST_FIN_41630_HI      0x7000f419d0ull   // 下一个函数 f_7000f419d0（f_41990 是它的内部标签）

// sdk 模块（装载后查询一次；RFA 1.2.0 基址 0x7002c00000、大小 0x1296000）里，任务
// 收尾路径会直接调用的四个小函数。偏移来自实测日志：
//   sdk+0xca690 WaitLightEventImpl, sdk+0xca4f0 SignalLightEvent,
//   sdk+0xcd5f0 GetTlsValue,        sdk+0xcd2f0 GetCurrentThread。
// 用 ldr_module("sdk") 动态取基址而不是硬编码：模块布局变化时这里自动失效，
// 退回到原来的保守行为（只认 main 的只读收尾现场），不会误豁免。
static uint64_t g_sdk_base, g_sdk_size;

static int guest_sdk_finalize_pc(uint64_t pc) {
    if (!__atomic_load_n(&g_sdk_base, __ATOMIC_RELAXED)) {
        uint64_t base = 0, size = 0;
        for (int i = 0; i < ldr_count(); i++) {
            const RtLoaded *m = ldr_module(i);
            if (m && m->name && !strcmp(m->name, "sdk")) {
                base = m->base;
                size = m->size;
                break;
            }
        }
        __atomic_store_n(&g_sdk_size, size, __ATOMIC_RELAXED);
        __atomic_store_n(&g_sdk_base, base ? base : 1, __ATOMIC_RELAXED);   // 1 = 未找到，只查一次
    }
    uint64_t base = __atomic_load_n(&g_sdk_base, __ATOMIC_RELAXED);
    uint64_t size = __atomic_load_n(&g_sdk_size, __ATOMIC_RELAXED);
    if (base <= 1 || pc < base || pc - base >= size) return 0;
    uint64_t off = pc - base;
    return off == 0xca690ull || off == 0xca4f0ull || off == 0xcd5f0ull || off == 0xcd2f0ull;
}

static int guest_lr_in_task_finalize(uint64_t lr) {
    return (lr >= GUEST_FIN_403A0_LO && lr < GUEST_FIN_403A0_HI) ||
           (lr >= GUEST_FIN_ISCOMPLETE_LO && lr < GUEST_FIN_ISCOMPLETE_HI) ||
           (lr >= GUEST_FIN_TARGET_LO && lr < GUEST_FIN_TARGET_HI) ||
           (lr >= GUEST_FIN_41630_LO && lr < GUEST_FIN_41630_HI);
}

// lr 是否在 sdk 模块内。sdk 地址带用 ldr_module("sdk") 的基址/大小判断（见上）。
static int guest_addr_in_sdk(uint64_t a) {
    uint64_t base = __atomic_load_n(&g_sdk_base, __ATOMIC_RELAXED);
    uint64_t size = __atomic_load_n(&g_sdk_size, __ATOMIC_RELAXED);
    return base > 1 && a >= base && a - base < size;
}

// 沿 Guest 帧链（x29: [fp]=上一层 fp，[fp+8]=返回地址）向上找**第一个非 sdk 模块**
// 的返回地址：它才是这次 sdk 调用的“真正调用者”。
//   - 是任务收尾函数（f_403a0/f_41630/...）→ 线程确实在收尾，允许豁免；
//   - 在 main/subsdk0 的其它位置（任务回调、f_40420 批处理）→ 拒绝，绝不误伤回调；
//   - 帧链坏掉/超过 12 层 → 拒绝（保守）。
// WaitLightEventImpl 这类函数内部会改写 x30，所以必须看帧链里保存的返回地址。
static int guest_sdk_callers_in_task_finalize(Cpu *c) {
    if (svc_diag()) g_walk_n++;   // 《健身环大冒险》诊断：主线程沿 Guest 帧链回溯的次数
    uint64_t fp = __atomic_load_n(&c->x[29], __ATOMIC_RELAXED);
    // 《健身环大冒险》适配：帧链在一次回溯里通常只跨几百字节，全部落在同一段可读栈页内。
    // 先用一次 dbg_readable 验证一个 256 字节窗口，窗口内的后续帧直接读；窗口不够
    // （fp 继续向高地址走）时再验证下一段。窗口验证失败（例如 fp 已接近栈顶/区域末尾）
    // 就退回原来“每帧验证 16 字节”的方式，行为与旧代码完全一致，只是不再每次回溯都做
    // 12 次 VirtualQuery。
    uint64_t hi = 0;
    for (int n = 0; n < 12; n++) {
        if (!fp || (fp & 7)) return 0;
        if (fp + 16 > hi || hi < fp) {
            if (dbg_readable(fp, 0x100)) hi = fp + 0x100;
            else if (dbg_readable(fp, 16)) hi = fp + 16;
            else return 0;
        }
        uint64_t next = rd64_u(fp), lr = rd64_u(fp + 8);
        if (lr && !guest_addr_in_sdk(lr)) {
            // 第一个不属于 sdk 的返回地址：只接受收尾函数内的地址。
            return guest_lr_in_task_finalize(lr);
        }
        // 帧链必须向高地址单调增长；坏链/环（或超过 16 MB）立即停止。
        if (next <= fp || next - fp > (16u << 20)) return 0;
        fp = next;
    }
    return 0;
}

static int thread_in_task_bookkeeping(RtThread *t) {
    if (__atomic_load_n(&t->cur_core, __ATOMIC_RELAXED) >= 0) return 0;
    if (__atomic_load_n(&t->wkind, __ATOMIC_RELAXED) != W_NONE) return 0;
    Cpu *c = t->cur ? t->cur : t->cpu;
    if (!c) return 0;
    uint64_t pc = __atomic_load_n(&c->pc, __ATOMIC_RELAXED);
    if (pc == GUEST_TASK_WAIT_FN || pc == GUEST_TASK_ISCOMPLETE || pc == GUEST_TASK_TARGET_FN) return 1;
    if (!guest_sdk_finalize_pc(pc)) return 0;
    // sdk 辅助函数：只有调用者仍在任务收尾函数体内才算收尾空闲线程（见上面说明）。
    //   - SignalLightEvent 一般不建栈帧，x30 直接就是 f_41630 里的返回地址；
    //   - WaitLightEventImpl 内部把 x30 改成自己的返回地址，要沿帧链找调用者。
    // 不能只看 pc：任务回调同样可以调用这些 sdk 函数，那样会在回调执行到一半时
    // 提前释放任务事件，引发数据竞争。调用者地址是唯一可靠的区分证据。
    uint64_t lr = __atomic_load_n(&c->x[30], __ATOMIC_RELAXED);
    if (guest_lr_in_task_finalize(lr)) return 1;
    if (lr && !guest_addr_in_sdk(lr)) return 0;   // 直接调用者在 main/subsdk0 的别处：拒绝
    return guest_sdk_callers_in_task_finalize(c);
}

// 诊断：最近一次 task_executor_busy() 判定为“忙”的线程现场。只在持有 G 的判定路径
// 写入（纯诊断用，不参与逻辑）；main-idle 拒绝补发时把它打印出来，就能直接看出是
// 哪个线程、停在哪个 Guest 函数，而不必再等一次 hang 转储。
static uint32_t g_task_busy_handle;
static uint64_t g_task_busy_pc, g_task_busy_lr;
static int g_task_busy_core;

// 《健身环大冒险》适配：是否还有线程仍在执行指定的 actor 计算任务。
//
// f_7000f40420（批处理）和 f_7000f41630（slot 分发器）都把当前任务对象保存在
// Guest 的 x21 / x20 里（x21 = task，x20 = 当前 work 项 task），而 ARM64 的
// x19..x28 是 callee-saved：任务回调执行期间这些寄存器由回调保存，值不会改变。
// 因此只要某个线程的 Guest 上下文里 x20 或 x21 仍等于 task（或 x21 等于事件包装
// 对象 task+0x28），它就在该任务的调用栈上——可能在跑回调，也可能在回调里阻塞。
//
// 已睡在完成事件 addr 上的执行器（wkind == W_ADDRESS 且 waddr == addr）和本线程
// 不算“仍在执行”。调用时持有全局锁 G：g_all / t->cur 的链表结构受 G 保护；寄存器
// 值用原子读，允许与正在运行的线程轻微竞争（只用于判定，不写 Guest 内存）。
static int task_executor_busy(uint64_t task, uint64_t addr, RtThread *self) {
    if (svc_diag()) g_teb_n++;   // 《健身环大冒险》诊断：主线程每执行一次全线程扫描就计数
    // 先清空诊断现场：如果本次没有找到执行者（task_finished_no_executor 因为
    // state/lock/环形计数不满足而失败），日志里的“executor thread”应显示 0，
    // 而不是上一次判定留下的旧线程。
    g_task_busy_handle = 0;
    g_task_busy_pc = 0;
    g_task_busy_lr = 0;
    g_task_busy_core = -1;
    for (RtThread *t = g_all; t; t = t->all) {
        if (t == self || t->exited) continue;
        if (t->wkind == W_ADDRESS && t->waddr == addr) continue;       // 已睡在完成事件上
        if (t->wkind == W_LOCK && t->waddr == task + 0x1c) {           // 等任务锁：还在任务里
            g_task_busy_handle = t->handle;
            g_task_busy_pc = 0;
            g_task_busy_lr = 0;
            g_task_busy_core = t->cur_core;
            return 1;
        }
        Cpu *c = t->cur ? t->cur : t->cpu;
        if (!c) continue;
        uint64_t r20 = __atomic_load_n(&c->x[20], __ATOMIC_RELAXED);
        uint64_t r21 = __atomic_load_n(&c->x[21], __ATOMIC_RELAXED);
        if (r20 != task && r21 != task && r21 != task + 0x28) continue;
        // 寄存器命中后还要排除“只是被抢占、停在只读收尾判定里等虚拟核”的线程：
        // 见 thread_in_task_bookkeeping() 的 28.5 秒现场说明。
        if (thread_in_task_bookkeeping(t)) continue;
        g_task_busy_handle = t->handle;
        g_task_busy_pc = __atomic_load_n(&c->pc, __ATOMIC_RELAXED);
        g_task_busy_lr = __atomic_load_n(&c->x[30], __ATOMIC_RELAXED);
        g_task_busy_core = t->cur_core;
        return 1;
    }
    return 0;
}

// 调用者已经用 task_event_layout(addr) 确认过布局并给出 task；本函数不再逐字段做
// VirtualQuery，只在入口整段验证一次 [task, task+0x140)，随后直接读字段。
static int kern_task_event_all_asleep(uint64_t addr, uint64_t task) {
    if (!task || !dbg_readable(task, 0x140)) return 0;

    uint32_t mask = rd32_u(task + 0x20), state18 = rd32_u(task + 0x18);
    uint32_t prog = rd32_u(task + 0x70), lock1c = rd32_u(task + 0x1c);
    if (mask == 0 || (mask >> 8) != 0) return 0;   // 最多 8 个 slot；超出范围不去猜
    int n = __builtin_popcount(mask);
    if (n < 2 || n > 8) return 0;
    if (state18 != 1 && state18 != 2) return 0;    // f_403a0 只在 state 1/2 时等待
    if (prog != 0) return 0;                       // 与现场一致：批处理一个条目都没处理

    // 读取每个参与 stage 的 active 标志。全 0 = 正常路径（每个执行器都已进入
    // f_7000f403a0 并清掉自己的位）；非 0 = 可能是“陈旧标志”变体（见函数上方注释）。
    uint32_t active[8] = {0, 0, 0, 0, 0, 0, 0, 0};
    int any_active = 0;
    for (int i = 0; i < 8; i++) {
        if (!((mask >> i) & 1)) continue;
        uint32_t flag = rd32_u(task + 0x64 + 4ull * (uint32_t)i);
        active[i] = flag;
        any_active |= flag != 0;
    }

    // 统计已经睡在同一事件上的等待者（本线程尚未入队，所以 +1 后与参与数比较）。
    int nw = 0;
    for (RtThread *w = g_wait; w; w = w->next)
        if (w->wkind == W_ADDRESS && w->waddr == addr) nw++;

    if (!any_active) {
        if (nw + 1 < n) return 0;   // 还有参与 slot 没到：继续正常等待
        return 1;
    }

    // ---- 陈旧 active 标志变体 ----
    // 证据链（任何一项不成立都保持正常等待，交给 4 秒看门狗）：
    //   1) 至少两个执行器已经/即将睡在同一事件上；
    //   2) 任务自旋锁空闲；
    //   3) 没有未认领的条目（c0 = 已入队，c4 = 已被 worker 取走）；
    //   4) 没有任何线程仍在该任务的调用栈上。
    if (nw + 1 < 2) return 0;
    if (lock1c != 0) return 0;
    uint32_t c0 = rd32_u(task + 0xc0), c4 = rd32_u(task + 0xc4);
    if (c4 < c0) return 0;
    if (task_executor_busy(task, addr, tcur)) return 0;
    // 只打印前 8 次，说明这次是“陈旧标志”而不是正常全员入睡路径；之后静默。
    static volatile int32_t stale_logs;
    if (plat_xadd32(&stale_logs, 1) < 8)
        rt_log("[HLE_INFO] actor-calc: active flags %u/%u/%u are stale (a stage worker left the task "
               "without clearing its bit); %d executors asleep, task lock free, ring c0=%u c4=%u; "
               "completing the task event immediately (no 4 s watchdog wait)",
               active[0], active[1], active[2], nw + 1, c0, c4);
    return 1;
}

// 即时补发的日志限速：正常运行时可能每帧都会触发（60 次/秒），任务事件和 slot 事件
// 分开计数、各自每 5 秒最多打印一条；并且总共只打印前 10 条。
//
// 《健身环大冒险》适配（卡顿排查）：0 µs 补发本身是必需的（主线程与 worker 的完成
// 信号存在微秒级竞态，不补发就会退化成 1~4 秒的停帧），但救援日志是**同步** stderr +
// 日志文件写入。连接健身环等状态里每帧会命中 3~5 次，长时间运行会持续产生 I/O；
// 前 10 条足够确认救援在正常工作，之后完全静默，把 I/O 从帧循环里拿掉。
// 需要完整现场时设置 XC3_JOB_RESCUE=0 关闭补发，用停帧诊断观察 Guest 自己的行为。
typedef struct {
    uint64_t last_ms;
    uint32_t count;
} FastBreakLog;
static FastBreakLog g_fb_task, g_fb_slot;

static void kern_fastbreak_log(FastBreakLog *st, const char *kind, uint64_t addr, int injected, int woke) {
    st->count++;
    if (st->count > 10) return;   // 前 10 条之后彻底静默（不读时钟、不写日志）
    uint64_t now = plat_now_ms();
    if (st->last_ms && now - st->last_ms < 5000) return;
    st->last_ms = now;
    rt_log("[HLE_INFO] %s fast break #%u: %d waiters were asleep on LightEvent %#llx; "
           "%s, woke %d (last arrival returned directly), no watchdog wait",
           kind, st->count, woke + 1, (unsigned long long)addr,
           injected ? "injected LightEvent signal (word 1 -> 2)" : "event word changed (already signalled)",
           woke);
}

// ---- 《健身环大冒险》适配：默认的主线程停帧诊断（不依赖 XC3_HANG_DUMP）
//
// 背景：游戏提交第 13 帧（启动 Logo/UI 全屏四边形）后可能停住；日志里主线程 0x100c 不再
// 调用 nvnQueuePresentTexture，音频线程 0x1019 仍定时抢占。此时只看“没有新 present”无法
// 区分主线程是在反复轮询、阻塞在一个无限等待，还是在游戏代码里自旋。
//
// 这里在每个 SVC 入口采样（svc.c 调用）：
//   - 记录当前线程最后一条 SVC 和 Guest PC（原子写，不拿全局锁）；
//   - 每 32 条 SVC 检查一次 gfx_stats().frames（已提交画面数）；
//   - 画面数超过 3 秒没有变化时，打印主线程的 kernel 等待类型/对象、最后 SVC、当前 PC 和 LR；
//   - 若主线程自己反复调用 SleepThread / WaitSynchronization 达到 8 次，也立即打印；
//   - 最多打印 6 次、间隔至少 5 秒，避免加载慢时刷屏。
//
// 采样主体刻意不拿内核全局锁 G：主线程可能正持有 G（或已阻塞），拿锁会让诊断本身卡住。
// 这些字段只用于日志，允许轻微竞争；标量都用原子读。只有两个例外，且都发生在宿主看门狗
// （c == NULL，idle_watch 线程，不在任何 guest SVC 内）路径：
//   - core_audit_locked 修复虚拟核心账本；
//   - kern_deadlock_break 在“多等待者任务事件连续 4 秒无人 signal”时补发完成信号。
// 两者都只短暂拿 G，SVC 入口本身不持有 G，且 WaitForAddress 阻塞时也已释放 G，
// 因此不会与主线程的等待互相死锁。
static uint64_t g_idle_start_ms;        // 第一次 SVC 采样的时间（进程启动 3 秒内不诊断）
static uint64_t g_idle_frames;          // 最近一次观察到的 gfx_stats().frames
static uint64_t g_idle_since_ms;        // 画面数上次变化的时间（ms）
static uint64_t g_idle_last_dump_ms;    // 上次打印诊断的时间（ms）
static uint64_t g_idle_main_calls;      // 停帧期间主线程 SleepThread/WaitSynchronization 次数
static int g_idle_dumps;                // 已打印次数
static _Thread_local uint32_t g_idle_tick;   // 每线程 SVC 采样节流

void kern_main_idle_note(Cpu *c, uint32_t imm, uint64_t pc) {
    // c == NULL：宿主看门狗线程（boot.c 的 idle_watch，每 1 秒调用一次，不在任何 guest SVC 内）。
    // 它保证“主线程完全阻塞、其他 guest 线程也不再进 SVC”时仍能采样；此时不做 32 次节流。
    int force = c == NULL;
    RtThread *t = tcur;
    if (t) {
        __atomic_store_n(&t->last_svc, imm, __ATOMIC_RELAXED);
        __atomic_store_n(&t->last_svc_pc, pc, __ATOMIC_RELAXED);
    }
    // 《健身环大冒险》适配：每条 SVC 入口都做一次轻量、无锁的“Job 完成信号是否丢失”检查。
    // 快路径只读 g_main 的等待类型/地址和事件字（两个原子量，主线程不在地址等待时立即
    // 返回）；命中丢失信号时才短暂拿 G 补发。Job worker 跑完封包/回调后必然要执行下一条
    // SVC（SignalToAddress、YieldThread、SleepThread、消息队列等待……），因此这是
    // “worker 刚写完 slot+0xf8 = 0”之后最早的宿主观察点，不需要等 2 ms 定时器。
    kern_job_poll();
    // 每 32 条 SVC 才读一次时钟和画面计数：音频线程每秒有大量 SVC，不能在这里增加明显开销。
    if (!force && (++g_idle_tick & 31u) != 0) return;
    // 宿主看门狗每秒一次：核对虚拟核心账本。若 Job 工作线程停在 core_take 的 condvar 上，
    // 而某个允许它的核心其实空闲（core_grant 丢失唤醒/脏记录），这里会立即补发核心，
    // 让 RenderDisplay::calcGPU 的 worker 继续推进，并打印 [HLE_WARN]。
    if (force) {
        lock();
        core_audit_locked("watchdog");
        unlock();
    }
    // 先做一次轻量的 Job 完成事件检查：主线程若卡在“worker 已经空闲”的 Job 上，
    // 这里会在几十毫秒内补发 signal，而不是等 3 秒后的停帧诊断。
    kern_job_poll();
    uint64_t now = plat_now_ms();
    uint64_t start = __atomic_load_n(&g_idle_start_ms, __ATOMIC_RELAXED);
    if (!start) {
        __atomic_store_n(&g_idle_start_ms, now, __ATOMIC_RELAXED);
        start = now;
    }
    uint64_t frames = gfx_stats().frames;
    // 《健身环大冒险》适配：启动里程碑采样（每 600 帧一行，最多 6 行）。
    // 背景：账号选择之后游戏若仍不请求 hidbus、也不显示健身环检测界面，只靠“停帧
    // 3 秒”的诊断看不到正常出帧时的主线程位置。这里在 600/1200/.../3600 帧时各打印
    // 一次主线程的 Guest PC/LR 与最后一条 SVC，可直接回到 gen/main 查它停在哪个
    // 场景状态机（ActorCalcList 等待 / 标题场景 / hidbus 初始化之前的分支）。
    // 位于 32 条 SVC 的节流之后；用 CAS 保证同一里程碑只打印一次。
    // 与 main-idle 相同，只读 m->cpu（生命周期稳定），不读可能指向已释放 fiber 的 m->cur。
    {
        static uint64_t ms_next = 600;
        uint64_t target = __atomic_load_n(&ms_next, __ATOMIC_RELAXED);
        if (frames >= target && target <= 3600 &&
            __atomic_compare_exchange_n(&ms_next, &target, target + 600, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
            RtThread *ms_main = __atomic_load_n(&g_main, __ATOMIC_RELAXED);
            Cpu *ms_cpu = ms_main ? __atomic_load_n(&ms_main->cpu, __ATOMIC_RELAXED) : NULL;
            uint64_t ms_pc = ms_cpu ? __atomic_load_n(&ms_cpu->pc, __ATOMIC_RELAXED) : 0;
            uint64_t ms_lr = ms_cpu ? __atomic_load_n(&ms_cpu->x[30], __ATOMIC_RELAXED) : 0;
            uint32_t ms_svc = ms_main ? __atomic_load_n(&ms_main->last_svc, __ATOMIC_RELAXED) : 0;
            uint64_t ms_svc_pc = ms_main ? __atomic_load_n(&ms_main->last_svc_pc, __ATOMIC_RELAXED) : 0;
            char ms_a[160], ms_b[160], ms_c[160];
            rt_log("[HLE_INFO] milestone: frame=%llu main pc=%s lr=%s; last SVC=%#x at %s",
                   (unsigned long long)frames, ldr_describe(ms_pc, ms_a, sizeof ms_a),
                   ldr_describe(ms_lr, ms_b, sizeof ms_b), ms_svc,
                   ldr_describe(ms_svc_pc, ms_c, sizeof ms_c));
        }
    }
    uint64_t seen = __atomic_load_n(&g_idle_frames, __ATOMIC_RELAXED);
    if (frames != seen) {   // 有新画面：重置停帧计时与本次停帧的诊断次数
        __atomic_store_n(&g_idle_frames, frames, __ATOMIC_RELAXED);
        __atomic_store_n(&g_idle_since_ms, now, __ATOMIC_RELAXED);
        __atomic_store_n(&g_idle_main_calls, 0, __ATOMIC_RELAXED);
        __atomic_store_n(&g_idle_dumps, 0, __ATOMIC_RELAXED);
        // 《健身环大冒险》适配：画面在推进，说明系统是活的；作废此前的死锁现场观察，
        // 下一次真正停帧时必须重新连续稳定 4 秒才会补发完成信号。
        g_dlb_addr = 0;
        g_dlb_since = 0;
        return;
    }
    // 还没提交过任何画面（仍在早期加载）时不诊断；进程启动 3 秒内也不诊断。本次问题是 frame 13 之后。
    if (!frames || now - start < 3000) return;
    uint64_t since = __atomic_load_n(&g_idle_since_ms, __ATOMIC_RELAXED);
    if (!since || now - since < 3000) return;
    // 《健身环大冒险》适配：宿主看门狗（每秒一次）在这里检查“多等待者任务事件死锁”。
    // 只在 force（c == NULL，idle_watch 宿主线程）路径做，每个 SVC 采样不做扫描；
    // 第 946 帧的 ActorCalcList 死锁就是靠这个函数在 4 秒稳定后补发完成信号的。
    if (force) kern_deadlock_break(now - since);
    int is_main = t && __atomic_load_n(&t->is_main, __ATOMIC_RELAXED);
    if (is_main && (imm == 0x0B || imm == 0x18))
        __atomic_add_fetch(&g_idle_main_calls, 1, __ATOMIC_RELAXED);
    uint64_t calls = __atomic_load_n(&g_idle_main_calls, __ATOMIC_RELAXED);
    // 主线程自己反复轮询时至少 8 次才报；主线程一直阻塞时由音频线程等 SVC 在 3 秒后触发。
    if (is_main && calls < 8) return;
    uint64_t last = __atomic_load_n(&g_idle_last_dump_ms, __ATOMIC_RELAXED);
    if (last && now - last < 5000) return;
    if (!__atomic_compare_exchange_n(&g_idle_last_dump_ms, &last, now, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) return;
    int dump_no = __atomic_add_fetch(&g_idle_dumps, 1, __ATOMIC_RELAXED);
    if (dump_no > 6) return;

    // 采样主线程状态（不拿 G 锁；见上面的说明）。
    RtThread *m = __atomic_load_n(&g_main, __ATOMIC_RELAXED);
    uint32_t mhandle = m ? __atomic_load_n(&m->handle, __ATOMIC_RELAXED) : 0;
    int mprio = m ? __atomic_load_n(&m->prio, __ATOMIC_RELAXED) : 0;
    int mstate = m ? __atomic_load_n(&m->st, __ATOMIC_RELAXED) : S_OFF;
    int mcore = m ? __atomic_load_n(&m->cur_core, __ATOMIC_RELAXED) : -1;
    uint32_t wk = m ? __atomic_load_n(&m->wkind, __ATOMIC_RELAXED) : W_NONE;
    uint64_t wobj = m ? __atomic_load_n(&m->wobj, __ATOMIC_RELAXED) : 0;
    uint64_t waddr = m ? __atomic_load_n(&m->waddr, __ATOMIC_RELAXED) : 0;
    uint64_t wkey = m ? __atomic_load_n(&m->wkey, __ATOMIC_RELAXED) : 0;
    // 只读线程自己的 Cpu（m->cpu）：它随 RtThread 一起分配，生命周期稳定。
    // 不读 m->cur：fiber 切换后 cur 指向的 Cpu 可能被释放，无锁读取会有悬空风险；
    // 真正“最后执行到哪”的精确位置由下面原子读出的 last_svc_pc 提供。
    Cpu *mc = m ? __atomic_load_n(&m->cpu, __ATOMIC_RELAXED) : NULL;
    uint64_t mpc = mc ? __atomic_load_n(&mc->pc, __ATOMIC_RELAXED) : 0;
    uint64_t mlr = mc ? __atomic_load_n(&mc->x[30], __ATOMIC_RELAXED) : 0;
    uint32_t msvc = m ? __atomic_load_n(&m->last_svc, __ATOMIC_RELAXED) : 0;
    uint64_t msvc_pc = m ? __atomic_load_n(&m->last_svc_pc, __ATOMIC_RELAXED) : 0;

    static const char *const wk_name[] = {"none", "lock", "condvar", "address", "sync"};
    char svc_s[160], mpc_s[160], mlr_s[160], trig_s[160], vs[128], busy_s[160], busy_lr_s[160];
    const char *trigger = !t ? "host watchdog (idle_watch)" : is_main ? "main" : "background";
    uint32_t t_handle = t ? __atomic_load_n(&t->handle, __ATOMIC_RELAXED) : 0;
    rt_log("[HLE_INFO] main-idle: frames=%llu unchanged for %llu ms; main %#x p%d state=%s core=%d wait=%s obj=%#llx "
           "addr=%#llx key=%#llx; last SVC=%#x at %s; pc=%s lr=%s; trigger=%s thread=%#x SVC %#x at %s",
           (unsigned long long)frames, (unsigned long long)(now - since), mhandle, mprio,
           (unsigned)mstate < S_N ? s_name[mstate] : "?", mcore, (unsigned)wk < 5 ? wk_name[wk] : "?",
           (unsigned long long)wobj, (unsigned long long)waddr, (unsigned long long)wkey,
           msvc, ldr_describe(msvc_pc, svc_s, sizeof svc_s), ldr_describe(mpc, mpc_s, sizeof mpc_s),
           ldr_describe(mlr, mlr_s, sizeof mlr_s), trigger, t_handle, imm,
           ldr_describe(pc, trig_s, sizeof trig_s));
    if (wk == W_SYNC && wobj) {
        // WaitSynchronization 的 wobj 编码：低 32 位第一个句柄、高 32 位句柄数。
        rt_log("[HLE_INFO] main-idle: wait handles first=%#x count=%u (kind: thread/event/session/tmem)",
               (uint32_t)wobj, (uint32_t)(wobj >> 32));
    }
    if (wk == W_ADDRESS && waddr && plat_mem_readable(waddr, 4)) {
        // LightEvent/地址仲裁等待：把被等待的 32 位状态字打出来。
        // nn::os::LightEvent 的约定：0=空闲，1=有等待者，2=已 signal。
        //   - 值 1 且主线程仍阻塞：signal 根本没有发生；
        //   - 值 2 且主线程仍阻塞：signal 发生过但唤醒/消费链路丢了（宿主内核 bug）。
        // 这一条能直接把“游戏没信号”和“宿主漏唤醒”区分开。
        uint32_t word = __atomic_load_n((const uint32_t *)(uintptr_t)waddr, __ATOMIC_RELAXED);
        rt_log("[HLE_INFO] main-idle: WaitForAddress word @%#llx = %#x (%s)", (unsigned long long)waddr, word,
               word == 1 ? "waiters, not signalled" : word == 2 ? "SIGNALLED but still blocked" : "other state");
        // 《健身环大冒险》适配：无条件打印等待地址前后 8 个 qword 以及其中的字符串指针。
        // 之前的版本要求 waddr-0x168 的 +0x78 是模块内 key 才展开，结果最新一次日志里
        // 关键对象字段全被跳过；这里不再做任何“像不像 Job”的前置判断。
        dbg_dump_wait_context(waddr);
        // 《健身环大冒险》适配：任务完成事件（waddr = task+0x48）的专用展开。
        // 第 946 帧的 ActorCalcList 死锁就属于这种布局：主线程与 0x100c/0x100d 三个执行器
        // 都睡在同一个任务对象的事件上，事件字停在 1。这里无条件打印任务虚表/状态/进度，
        // 即使 XC3_DEADLOCK_BREAK=0 也能从日志定位到具体任务类。
        dbg_dump_wait_owner(waddr);
        // Job 完成事件约定：等待地址 = Job/Worker 对象 +0x168（f_41040 等 job+0x148，
        // f_35120/f_35170 再 +0x20）。按这个偏移展开对象本身、它的工作线程数组、
        // 当前任务以及任务条目 vtable+0x10 的业务回调。
        if (waddr > 0x168) {
            uint64_t job = waddr - 0x168;
            dbg_dump_guest_object("[HLE_INFO] main-idle: waitjob", job, vs, sizeof vs);
            // 救场条件（只在证据充分时触发）：
            //   - 对象 vtable 在 Guest 模块内（确实是一个 C++ Job/Worker 对象）；
            //   - 工作线程状态 +0xf8 == 0（f_41990：worker 没有任务，已回到空闲）；
            //   - 队列计数 +0x118 == 0（该 worker 已经没有排队的任务）；
            //   - 完成事件字仍为 1（主线程已登记等待，但没有任何线程 signal）。
            // 这正好对应 f_415e0 的竞态：工作线程先消费掉队列，主线程随后看到 q118==0
            // 而跳过 signal。补发一次 LightEvent signal 让主线程继续；如果 XC3_JOB_RESCUE=0
            // 则只打印现场，不做任何 Guest 内存修改。
            uint64_t rescue_job = 0;
            if (word == 1 && job_event_ready(waddr, &rescue_job) && job_rescue_enabled()) {
                // f8=0（worker 空闲）与 f8=9（worker 停在任务汇总收尾）都是“完成信号已丢”的
                // 形态；后者还会把任务完成事件一起补发，让 worker 走正常收尾。
                rt_log("[HLE_WARN] main-idle: job %#llx is ready (f8=0 idle or f8=9 task wrap-up, q118=0) but %#llx "
                       "stayed 1; injecting LightEvent signal (set XC3_JOB_RESCUE=0 to disable)",
                       (unsigned long long)rescue_job, (unsigned long long)waddr);
                int ok = job_signal_event(waddr);
                uint32_t wnow = __atomic_load_n((const uint32_t *)(uintptr_t)waddr, __ATOMIC_RELAXED);
                if (ok > 0) {
                    rt_log("[HLE_INFO] main-idle: job rescue: signal injected (CAS 1 -> 2 succeeded, word now %#x)", wnow);
                } else if (ok == 0) {
                    // CAS 真的没执行成功：事件字在这几微秒里被别的线程改了（正常竞态）。
                    rt_log("[HLE_INFO] main-idle: job rescue skipped: completion word already changed (word now %#x)", wnow);
                } else {
                    // -1：f8=9 的任务仍有真正的执行者。上一版误报成 "word changed (word now 0x1)"，
                    // 掩盖了“CAS 从未执行”；这里把任务字段和判定为忙的线程现场一并打印出来。
                    uint64_t ttask = 0;
                    uint32_t st18 = 0, lk1c = 0, c0 = 0, c4 = 0;
                    if (dbg_u64(rescue_job + 0x128, &ttask) && ttask && plat_mem_readable(ttask, 0xd0)) {
                        dbg_u32(ttask + 0x18, &st18);
                        dbg_u32(ttask + 0x1c, &lk1c);
                        dbg_u32(ttask + 0xc0, &c0);
                        dbg_u32(ttask + 0xc4, &c4);
                    }
                    rt_log("[HLE_WARN] main-idle: job rescue deferred: task %#llx state=%u lock=%u ring c0=%u c4=%u; "
                           "executor thread %#x core=%d pc=%s lr=%s; not injecting (worker will finish it)",
                           (unsigned long long)ttask, st18, lk1c, c0, c4, g_task_busy_handle, g_task_busy_core,
                           ldr_describe(g_task_busy_pc, busy_s, sizeof busy_s),
                           ldr_describe(g_task_busy_lr, busy_lr_s, sizeof busy_lr_s));
                }
            }
        }
    }
    // 第一次停帧时再给一份全部 guest 线程的快照（hang: 行）。这样即使真正卡住的是
    // 游戏自建线程（例如日志里的 0x100c）而不是进程主线程，也能一眼看到它的等待对象、
    // PC/LR 和 Guest 调用链。
    if (dump_no == 1) kern_hang_dump();
    // 后续每次停帧采样再抓一次主线程的 Host 调用栈：如果主线程卡在 Guest 函数内部，
    // 第一帧的 hang 转储可能已经过去很久；连续两次 top RIP 与 Guest 反查地址相同，
    // 就能确认它是在哪个 lifted 函数里自旋，而不是等待某个 LightEvent。
    if (dump_no > 1 && m) dump_host_stack(__atomic_load_n(&m->tid, __ATOMIC_RELAXED));
    // 前两次附带主线程的 Guest 调用链；后续只打采样行，避免刷屏。
    if (dump_no <= 2 && mc) kern_backtrace(mc);
}

void kern_sched_report(uint64_t frame) {
    static uint64_t last;
    typedef struct {
        uint32_t h;
        int prio, render;
        uint64_t mask, entry, ns[S_N], nblk, npre, cpu, lw_ns, lw_n, lw_max, lg_ns, lg_n, lg_max, sl_n, sl_req, sl_act;
        uint64_t sp_n, sp_ho, sp_site;
    } Row;
    Row rows[REP_N + 1];
    WaitRec rw[2][4] = {0};   // the render and the main thread's longest waits
    int nr = 0;
    RtThread *self = tcur;
    lock();
    if (g_render != self) {
        g_render = self;
        memset(g_rw, 0, sizeof g_rw);
    }
    crit_frame(self, frame);
    if (frame % 120) {
        unlock();
        return;
    }
    uint64_t now = kern_now_ns(), span = last ? now - last : 0;
    last = now;
    RtThread *top[REP_N + 1] = {0};
    uint64_t busy[REP_N + 1] = {0}, all_run = 0, all_core = 0;
    for (RtThread *t = g_all; t; t = t->all) {
        acct(t, t->st);   // close the open interval
        uint64_t b = t->st_ns[S_RUN] + t->st_ns[S_CORE] + t->st_ns[S_HOST];
        all_run += t->st_ns[S_RUN];
        all_core += t->st_ns[S_CORE];
        if (t == self) continue;
        for (int i = 0; i < REP_N; i++)
            if (!top[i] || b > busy[i]) {
                memmove(top + i + 1, top + i, (REP_N - 1 - i) * sizeof *top);
                memmove(busy + i + 1, busy + i, (REP_N - 1 - i) * sizeof *busy);
                top[i] = t;
                busy[i] = b;
                break;
            }
    }
    if (self) {   // the render thread first
        memmove(top + 1, top, REP_N * sizeof *top);
        top[0] = self;
    }
    for (int i = 0; i <= REP_N && top[i]; i++) {
        RtThread *t = top[i];
        Row *r = &rows[nr++];
        r->h = t->handle;
        r->prio = t->prio;
        r->render = t == self;
        r->mask = t->mask;
        r->entry = t->entry;
        memcpy(r->ns, t->st_ns, sizeof r->ns);
        r->nblk = t->nblk;
        r->npre = t->npre;
        r->lw_ns = t->lw_ns, r->lw_n = t->lw_n, r->lw_max = t->lw_max;
        r->lg_ns = t->lg_ns, r->lg_n = t->lg_n, r->lg_max = t->lg_max;
        r->sl_n = t->sl_n, r->sl_req = t->sl_req, r->sl_act = t->sl_act;
        r->sp_n = t->sp_n, r->sp_ho = t->sp_ho, r->sp_site = t->sp_site;
        r->cpu = 0;
        uint64_t c = t->tid ? plat_thread_cpu_ns(t->tid) : 0;
        if (c) {
            r->cpu = t->cpu_last ? c - t->cpu_last : 0;
            t->cpu_last = c;
        }
    }
    for (int k = 0; k < 2; k++) {
        const WaitRec *src = k ? g_mw : g_rw;
        for (int i = 0; i < RW_N && src[i].ns; i++)
            for (int j = 0; j < 4; j++)
                if (src[i].ns > rw[k][j].ns) {
                    memmove(rw[k] + j + 1, rw[k] + j, (3 - j) * sizeof **rw);
                    rw[k][j] = src[i];
                    break;
                }
    }
    uint64_t pre_stale = g_pre_stale, pre_req = g_pre_req, pre_n = g_pre_n, pre_ns = g_pre_ns, pre_max = g_pre_max;
    uint64_t sc = g_sync_calls, sb = g_sync_blocks;
    for (RtThread *t = g_all; t; t = t->all) {
        memset(t->st_ns, 0, sizeof t->st_ns);
        t->nblk = t->npre = 0;
        t->lw_ns = t->lw_n = t->lw_max = t->lg_ns = t->lg_n = t->lg_max = t->sl_n = t->sl_req = t->sl_act = 0;
        t->sp_n = t->sp_ho = 0;   // racy against the thread's own increments: a few passes may be lost
    }
    memset(g_rw, 0, sizeof g_rw);
    memset(g_mw, 0, sizeof g_mw);
    g_pre_req = g_pre_n = g_pre_ns = g_pre_max = g_pre_stale = 0;
    g_sync_calls = g_sync_blocks = 0;
    unlock();
    if (!span) return;
    // 《健身环大冒险》适配：XC3_FNPROF 下的主线程 SVC 分阶段汇总（每 120 帧一行）。
    // 四个阶段相加 ≈ 主线程在 SVC 0x34 里花掉的墙钟时间；“checks”里的 memory queries
    // 是 dbg_readable 的 VirtualQuery 总耗时，executor scans / frame walks 是救援判定
    // （task_executor_busy / Guest 帧链回溯）在 120 帧里执行的次数。见文件上方 svc_diag。
    if (__builtin_expect(g_fnprof != 0, 0)) {
        uint64_t wa_n = g_wa_calls, sg_n = g_sig_calls, mq_n = g_memq_n;
        double wa_l = (double)g_wa_lock_ns / 1e6 / 120.0, wa_c = (double)g_wa_check_ns / 1e6 / 120.0;
        double wa_b = (double)g_wa_block_ns / 1e6 / 120.0, wa_p = (double)g_wa_post_ns / 1e6 / 120.0;
        double sg_l = (double)g_sig_lock_ns / 1e6 / 120.0, sg_s = (double)g_sig_scan_ns / 1e6 / 120.0;
        double sg_w = (double)g_sig_wake_ns / 1e6 / 120.0, sg_p = (double)g_sig_post_ns / 1e6 / 120.0;
        double mq = (double)g_memq_ns / 1e6 / 120.0;
        unsigned teb = g_teb_n, walks = g_walk_n;
        uint64_t mq_all = g_memq_all, mq_hit = g_memq_hit;
        g_wa_lock_ns = g_wa_check_ns = g_wa_block_ns = g_wa_post_ns = g_wa_calls = 0;
        g_sig_lock_ns = g_sig_scan_ns = g_sig_wake_ns = g_sig_post_ns = g_sig_calls = 0;
        g_memq_ns = g_memq_n = 0;
        g_memq_all = g_memq_hit = 0;
        g_teb_n = g_walk_n = 0;
        rt_log("kernel: main SVC profile per frame: WaitForAddress %llu calls: lock %.2f ms, checks %.2f ms, "
               "block %.2f ms, post %.2f ms; SignalToAddress %llu calls: lock %.2f, scan %.2f, wake %.2f, post %.2f; "
               "memory queries %.2f ms (%llu on main, %llu all threads, %llu cache hits), executor scans %u, "
               "frame walks %u",
               (unsigned long long)wa_n, wa_l, wa_c, wa_b, wa_p, (unsigned long long)sg_n, sg_l, sg_s, sg_w, sg_p,
               mq, (unsigned long long)mq_n, (unsigned long long)mq_all, (unsigned long long)mq_hit, teb, walks);
    }
    rt_log("sched: frame %llu: %.2f s, cores busy %.2f of %d, core wait %.2f thread-s, preempt req %llu released %llu "
           "avg %.2f ms max %.2f ms, WaitSynchronization %llu calls %llu blocks, stale preempt %llu%s",
           (unsigned long long)frame, span / 1e9, (double)all_run / span, NCORE, all_core / 1e9,
           (unsigned long long)pre_req, (unsigned long long)pre_n, pre_n ? pre_ns / 1e6 / pre_n : 0.0, pre_max / 1e6,
           (unsigned long long)sc, (unsigned long long)sb, (unsigned long long)pre_stale, self ? "" : " (render thread is not a guest thread)");
    for (int i = 0; i < nr; i++) {
        Row *r = &rows[i];
        char d[128], s[256];
        int o = 0;
        for (int k = S_RUN; k < S_N; k++)
            o += snprintf(s + o, sizeof s - o, " %s %.0f%%", s_name[k], 100.0 * r->ns[k] / span);
        ldr_describe(r->entry, d, sizeof d);
        rt_log("sched: %s%#x p%d m%llx%s cpu %.0f%% blocks %llu preempted %llu (%s)", r->render ? "render " : "",
               r->h, r->prio, (unsigned long long)r->mask, s, 100.0 * r->cpu / span, (unsigned long long)r->nblk,
               (unsigned long long)r->npre, r->entry ? d : "main");
        rt_log("sched:   %#x wake to run avg %.1f us max %.0f us (%llu), core grant to run avg %.1f us max %.0f us "
               "(%llu), sleep %llu asked avg %.1f us took avg %.1f us", r->h, r->lw_n ? r->lw_ns / 1e3 / r->lw_n : 0.0,
               r->lw_max / 1e3, (unsigned long long)r->lw_n, r->lg_n ? r->lg_ns / 1e3 / r->lg_n : 0.0, r->lg_max / 1e3,
               (unsigned long long)r->lg_n, (unsigned long long)r->sl_n, r->sl_n ? r->sl_req / 1e3 / r->sl_n : 0.0,
               r->sl_n ? r->sl_act / 1e3 / r->sl_n : 0.0);
        if (r->sp_n) {
            ldr_describe(r->sp_site, d, sizeof d);
            rt_log("sched:   %#x spin wait passes %llu, core handoffs %llu, last at %s", r->h,
                   (unsigned long long)r->sp_n, (unsigned long long)r->sp_ho, d);
        }
    }
    for (int k = 0; k < 2; k++)
        for (int j = 0; j < 4 && rw[k][j].ns; j++) {
            char by[32] = "";
            if (rw[k][j].waker) snprintf(by, sizeof by, ", woken by %#x", rw[k][j].waker);
            rt_log("sched: %s wait %d: %s on %s%#llx%s: %.1f%%", k ? "main" : "render", j + 1, s_name[rw[k][j].st],
                   rw[k][j].st == S_HOST ? "exe+" : "", (unsigned long long)rw[k][j].obj, by, 100.0 * rw[k][j].ns / span);
        }
}

// ---- locks: tag word = owner handle | WAITERS_BIT
static inline uint32_t ld32(uint64_t a) { return __atomic_load_n((uint32_t *)(uintptr_t)a, __ATOMIC_SEQ_CST); }
static inline void st32(uint64_t a, uint32_t v) { __atomic_store_n((uint32_t *)(uintptr_t)a, v, __ATOMIC_SEQ_CST); }
static inline int cas32(uint64_t a, uint32_t *exp, uint32_t v) {
    return __atomic_compare_exchange_n((uint32_t *)(uintptr_t)a, exp, v, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
}

// Release the lock at addr: hand it to the best waiter, or clear it.
static void lock_handoff(uint64_t addr) {
    RtThread *w = pick(W_LOCK, addr);
    int more = 0;
    if (!w) {
        st32(addr, 0);
        return;
    }
    for (RtThread *t = g_wait; t; t = t->next)
        if (t != w && t->wkind == W_LOCK && t->waddr == addr) {
            more = 1;
            break;
        }
    st32(addr, w->wtag | (more ? WAITERS_BIT : 0));
    wake(w, 0);
}

// A condvar waiter takes its lock: directly if free (and wakes), else it becomes a lock waiter behind the others.
static void lock_acquire_for(RtThread *t, uint64_t addr, uint32_t tag) {
    uint32_t v = ld32(addr);
    for (;;) {
        if (v == 0) {
            if (cas32(addr, &v, tag)) {
                wake(t, 0);
                return;
            }
            continue;
        }
        if (cas32(addr, &v, v | WAITERS_BIT)) break;
    }
    acct(t, S_LOCK);
    t->wobj = v & ~WAITERS_BIT;
    t->wkind = W_LOCK;
    t->waddr = addr;
    t->wtag = tag;
    t->wseq = ++g_wseq;
}

// ---- threads
static RtThread *thr_new(int prio, int core, uint64_t mask) {
    RtThread *t = calloc(1, sizeof *t);
    Cpu *c = plat_aligned_alloc(sizeof(Cpu), 64);
    if (!t || !c) rt_fatal("kernel: thread allocation");
    memset(c, 0, sizeof *c);
    plat_cond_init(&t->cv);
    t->prio = prio;
    t->core = core;
    t->mask = mask;
    t->cur_core = -1;
    // TLR (0x200) and the "current thread object" the SDK reads through TLR+0x1F8, in one guest-visible block.
    t->tlr = mem_kernel_alloc(TLR_SIZE + THREAD_OBJ_SIZE, TLR_SIZE);
    *(uint64_t *)(t->tlr + 0x1F8) = (uint64_t)(uintptr_t)(t->tlr + TLR_SIZE);
    t->tls = mem_kernel_alloc(TLS_SIZE, 16);
    c->tpidrro = (uint64_t)(uintptr_t)t->tlr;
    c->tpidr = (uint64_t)(uintptr_t)t->tls;
    c->excl_addr = ~0ull;
    c->thread = t;
    t->cpu = t->cur = c;
    return t;
}

static void thr_link(RtThread *t) {   // holding G
    t->handle = h_new(O_THREAD, t);
    t->id = g_next_id++;
    t->all = g_all;
    g_all = t;
    g_created++;
    relax_worker_mask(t);   // 《健身环大冒险》适配：纯 Job 工作线程（0x100c/0x100d）放宽为 0x7
}

static void thr_free(RtThread *t) {   // holding G; t has exited and its handle is closed
    for (RtThread **p = &g_all; *p; p = &(*p)->all)
        if (*p == t) {
            *p = t->all;
            break;
        }
    mem_kernel_free(t->tlr, TLR_SIZE + THREAD_OBJ_SIZE);
    mem_kernel_free(t->tls, TLS_SIZE);
    plat_aligned_free(t->cpu);
    free(t);
}

// The end of every guest thread, on its own host context after the unwind: give the core up, signal the thread
// object, free it if its handle is already closed. t is not touched after the unlock.
static void thread_finish(RtThread *t) {
    if (t->base_fiber) plat_fiber_unself();
    t->base_fiber = NULL;
    tcur = NULL;
    lock();
    core_put(t);
    acct(t, S_OFF);
    if (t->hthr) plat_intr_free(t->hthr);   // no waiter interrupts a thread without a core
    t->hthr = NULL;
    t->exited = 1;
    wake_sync_waiters();
    if (t->closed) thr_free(t);
    unlock();
    // 线程退出、核心已交还：如果它刚在 guest 里写完 slot+0xf8 = 0，这里立即补查一次。
    job_poll_after_unlock();
}

// ExitThread: back to the thread start with a non-unwinding longjmp; no SEH unwinding through lifted frames.
// (__builtin_setjmp is not usable: on Win64 LLVM saves the frame address, which is not rbp when the frame register
// is offset, and the landing code then reads its locals through the wrong base.)
static __attribute__((noreturn)) void exit_now(RtThread *t) { longjmp(t->exit_jmp, 1); }

// The calling host thread, for ap_try (XC3_ASYNC_PREEMPT) and dg_sample (XC3_CORE_DIAG).
static PlatIntr *ap_open_self(void) {
    if (!cores_enabled() || (!g_ap_int && g_diag <= 0)) return NULL;
    PlatIntr *h = plat_intr_self();
    if (!h) rt_log("kernel: no interruption handle for this thread: it is not preempted asynchronously");
    return h;
}

static void thread_main(void *p) {
    RtThread *t = p;
    tcur = t;
    t->tid = plat_thread_id();
    PlatIntr *self = ap_open_self();
    lock();
    t->hthr = self;
    while (!t->started) plat_cond_wait(&t->cv, &G);
    core_take(t);
    unlock();
    Cpu *c = t->cpu;
    c->sp = t->stack_top & ~15ull;
    if (!setjmp(t->exit_jmp)) {
        rt_call(c, t->entry, 1, t->arg);
        char d[128];
        rt_fatal("guest thread %#x: entry %s returned (Horizon threads end with ExitThread)", t->handle,
                 ldr_describe(t->entry, d, sizeof d));
    }
    thread_finish(tcur);
    return;
}

uint64_t kern_threads_created(void) {
    lock();
    uint64_t n = g_created;
    unlock();
    return n;
}

// 《健身环大冒险》适配：返回当前宿主线程正在执行的 Guest 线程句柄。
// tcur 是 _Thread_local，始终指向本宿主线程当前正在跑的 RtThread；宿主线程不在 Guest
// 代码里（例如看门狗/采样器）时返回 0。fnprof 用它判断“是不是要采样的 worker”。
uint32_t kern_current_handle(void) { return tcur ? tcur->handle : 0; }

// 《健身环大冒险》诊断（仅 XC3_FNPROF）：当前宿主线程是否正在执行 Guest 主线程 0x1001。
// hostfn.c 用它给“nnMain observer 内部（host 深度始终为 1）”的 host 调用单独计时。
int kern_is_main_thread(void) {
    RtThread *m = __atomic_load_n(&g_main, __ATOMIC_RELAXED);
    return m && tcur == m;
}

Cpu *kern_cpu(void) { return tcur ? tcur->cur : NULL; }

uint32_t kern_main_thread(Cpu **cpu) {
    if (tcur) {
        if (!tcur->is_main) rt_fatal("kern_main_thread on guest thread %#x, not the main thread", tcur->handle);
        *cpu = tcur->cpu;
        return tcur->handle;
    }
    if (__atomic_load_n(&g_main, __ATOMIC_ACQUIRE))
        rt_fatal("kern_main_thread: the main thread already runs on another host thread");
    const RtGuestLayout *L = mem_layout();
    uint64_t stack = L->stack.base + L->stack.size - MAIN_STACK;
    if (!plat_mem_commit(stack, MAIN_STACK))
        rt_fatal("kernel: commit the main thread stack at %#llx failed", (unsigned long long)stack);
    RtThread *t = thr_new(MAIN_PRIO, MAIN_CORE, 7);
    t->started = 1;
    t->is_main = 1;
    t->stack_top = stack + MAIN_STACK;
    t->cpu->sp = t->stack_top;
    t->tid = plat_thread_id();
    perf_main_thread();
    PlatIntr *self = ap_open_self();
    lock();
    t->hthr = self;
    thr_link(t);
    __atomic_store_n(&g_main, t, __ATOMIC_RELEASE);
    g_main_stack = stack;
    core_take(t);
    unlock();
    tcur = t;
    *cpu = t->cpu;
    return t->handle;
}

void kern_main_stack(uint64_t *base, uint64_t *size) {
    uint64_t b = __atomic_load_n(&g_main_stack, __ATOMIC_ACQUIRE);
    *base = b;
    *size = b ? MAIN_STACK : 0;
}

static void guest_main(void *p) {
    void (*fn)(Cpu *) = (void (*)(Cpu *))p;
    Cpu *c;
    kern_main_thread(&c);
    if (!setjmp(tcur->exit_jmp)) fn(c);
    thread_finish(tcur);
    return;
}

void kern_run_on_guest_main(void (*fn)(Cpu *c)) {
    PlatThread *h = plat_thread_new_ex(guest_main, (void *)fn, "guest main", HOST_STACK);
    if (!h) rt_fatal("kernel: cannot start the guest main thread");
    plat_thread_join(h);
}

// The OS timer ends a wait late by up to PLAT_WAIT_LATE_NS (Windows' high-resolution waitable timer: 0.3-0.5 ms; the
// SDK's 20 us polling sleeps, main thread and job workers, about 1.5 per frame each, took 460-515 us). Sleeps up to
// twice that spin on the clock instead (1 ms on Windows, 120 us on Linux); the virtual core is already given up.
#define SLEEP_SPIN_NS (2 * PLAT_WAIT_LATE_NS)
static void sleep_ns(RtThread *t, int64_t ns) {
    (void)t;
    if (ns <= SLEEP_SPIN_NS) {
        uint64_t end = kern_now_ns() + (uint64_t)ns;
        while (kern_now_ns() < end) plat_pause();
        return;
    }
    plat_wait_ns((uint64_t)ns);
}

// ---- synchronization objects
static int sig_obj(uint32_t h, int *bad) {   // 1 = signaled (holding G)
    unsigned i = h - 0x1000;
    if (h == H_CUR_THREAD) return 0;
    if (i == 0 || i >= MAX_H) {
        *bad = 1;
        return 0;
    }
    switch (g_h[i].type) {
    case O_THREAD: return ((RtThread *)g_h[i].obj)->exited;
    case O_EVENT_R: return ((Event *)g_h[i].obj)->signaled;
    default: *bad = 1; return 0;
    }
}

int kern_thread_state(uint32_t h) {
    lock();
    RtThread *t = h_peek(h, O_THREAD);
    int r = !t ? -1 : t->exited ? KERN_THREAD_EXITED : t->wkind;
    unlock();
    return r;
}

// CloseHandle: an event goes with its last end; a thread object once it has also exited.
static uint32_t handle_close(uint32_t h) {
    unsigned i = h - 0x1000;
    int ok = 0, kind = 0;
    void *ipc = NULL;
    lock();
    if (i > 0 && i < MAX_H) {
        int type = g_h[i].type;
        void *o = g_h[i].obj;
        if (type == O_EVENT_R || type == O_EVENT_W) {
            Event *e = o;
            if (--e->refs == 0) free(e);
            ok = 1;
        } else if (type == O_SESSION || type == O_TMEM) {
            kind = type;
            ipc = o;
            ok = 1;
        } else if (type == O_THREAD) {
            RtThread *t = o;
            t->closed = 1;
            if (t->exited) thr_free(t);
            ok = 1;
        }
        if (ok) {
            g_h[i].type = O_FREE;
            g_h[i].obj = NULL;
        }
    }
    unlock();
    if (ipc) ipc_handle_closed(kind, ipc);
    return ok ? R_OK : R_BAD_HANDLE;
}

void kern_handle_close(uint32_t h) {
    if (handle_close(h)) rt_fatal("kern_handle_close(%#x): bad handle", h);
}

// Hooks of the probe's condvar negative control.
volatile int kern_test_cv_old_order;
void (*volatile kern_test_cv_hook)(void);

static void cv_hook(void) {
    void (*h)(void) = kern_test_cv_hook;
    if (h) h();
}

int kern_svc(Cpu *c, uint32_t imm) {
    uint64_t *x = c->x;
    if (g_diag > 0 && tcur) tcur->dg_svc = imm;
    switch (imm) {
    case 0x08: {   // CreateThread(-> w1 handle; x1 entry, x2 arg, x3 stack top, w4 priority, w5 core)
        int prio = (int)x[4], core = (int)x[5];
        if (!x[1] || !x[3] || prio < 28 || prio > 59 || core < -3 || core > 2) {
            x[0] = R_BAD_STATE;
            return 1;
        }
        RtThread *t = thr_new(prio, core >= 0 ? core : MAIN_CORE, core >= 0 ? 1ull << core : 7);
        t->entry = x[1];
        t->arg = x[2];
        t->stack_top = x[3] & ~15ull;
        lock();
        thr_link(t);
        unlock();
        if (!plat_thread_spawn(thread_main, t, "guest", HOST_STACK)) rt_fatal("kernel: cannot start a guest thread");
        if (rt_trace & RT_TRACE_SVC) {
            char d[128];
            rt_log("CreateThread %#x entry %s stack %#llx prio %d core %d", t->handle,
                   ldr_describe(t->entry, d, sizeof d), (unsigned long long)t->stack_top, prio, core);
        }
        x[0] = R_OK;
        x[1] = t->handle;
        return 1;
    }
    case 0x09: {   // StartThread(w0)
        lock();
        RtThread *t = h_get((uint32_t)x[0], O_THREAD);
        if (t) {
            t->started = 1;
            plat_cond_signal(&t->cv);
        }
        unlock();
        x[0] = t ? R_OK : R_BAD_HANDLE;
        return 1;
    }
    case 0x0A: {   // ExitThread
        RtThread *t = cur(imm);
        if (t->fiber) {   // on a guest fiber: unwind from the thread's own context (kern_fiber_switch resumes it)
            t->exit_pending = 1;
            t->leaving = t->fiber;
            t->fiber = NULL;
            t->cur = t->cpu;
            plat_fiber_switch(t->base_fiber);
            rt_fatal("kernel: ExitThread on a fiber came back");
        }
        exit_now(t);
    }
    case 0x0B: {   // SleepThread(x0 ns)
        // 《健身环大冒险》适配：Horizon 的 SleepThread 负数参数是 yield 类型，不是时长：
        //    0  = YieldWithoutCoreMigration（只在本核同优先级之间轮转，不跨核）
        //   -1  = YieldWithCoreMigration （同优先级轮转，并允许把线程迁到其它核心）
        //   -2  = YieldToAnyThread       （把核心让给任意优先级的就绪线程）
        // 旧实现把所有 ns<=0 都当作“只让给同/更高优先级的等待者”。VfxMgr 卡死现场
        // （xc3.log：core 1 owner=0x1019 p43，core waiter=0x100c p44，主线程等
        // VfxMgr::calc 超过 23 秒）正是 p43 空闲 worker 在 core1 上反复调用
        // YieldToAnyThread：它应该把核心交给 p44 的 Job worker，旧实现却一直占着
        // core1（p44 比它“更低优先级”，被拒绝），于是 Job worker 永远拿不到核心。
        int64_t ns = (int64_t)x[0];
        RtThread *t = cur(imm);
        if (ns > 0) {
            // 《健身环大冒险》适配：帧耗时 300~500 ms 时先确认“是不是游戏主线程自己
            // 在 SleepThread”。连接健身环/联网检查的轮询经常用几百毫秒的休眠；如果
            // 日志里出现这行，说明卡顿是 Guest 主动节拍，不是内核调度或信号丢失。
            // 只记录主线程 >=100 ms 的休眠，且最多 8 条，不影响正常帧。
            if (ns >= 100000000 && t == __atomic_load_n(&g_main, __ATOMIC_RELAXED)) {
                static volatile int32_t main_sleep_logs;
                if (plat_xadd32(&main_sleep_logs, 1) < 8) {
                    uint64_t lr = __atomic_load_n(&c->x[30], __ATOMIC_RELAXED);
                    char d[160];
                    rt_log("[HLE_INFO] kernel: main thread SleepThread(%lld ms) at %s; a 300-500 ms frame "
                           "caused by this is Guest pacing, not a kernel stall",
                           (long long)(ns / 1000000), ldr_describe(lr, d, sizeof d));
                }
            }
            lock();
            core_put(t);
            acct(t, S_SLEEP);
            t->wobj = (uint64_t)ns;
            t->nblk++;
            unlock();
            // 让出核心、即将睡眠之前补查一次：这是空闲 Job worker 收尾后的必经之路。
            job_poll_after_unlock();
            uint64_t t0 = kern_now_ns();
            sleep_ns(t, ns);
            uint64_t took = kern_now_ns() - t0;
            lock();
            t->sl_n++;
            t->sl_req += (uint64_t)ns;
            t->sl_act += took;
            core_take(t);
            unlock();
            return 1;
        }
        if (ns != 0 && ns != -1 && ns != -2)   // Horizon：其它负值什么也不做
            return 1;
        int to_any = (ns == -2);
        // Yield：把核心交给一个符合条件的等待者。没有线程等核心时（允许轻微竞争：
        // 现在漏看的等待者会在下一次 yield 看到）跳过内核锁，只 pause YIELD_PAUSE_NS，
        // 约等于 Switch 上一次 SVC 的代价，避免轮询循环把 Job 队列缓存行抢走。
        if (!__atomic_load_n(&g_core_wait, __ATOMIC_RELAXED)) {
            uint64_t until = kern_now_ns() + YIELD_PAUSE_NS;
            do plat_pause();
            while (kern_now_ns() < until);
            return 1;
        }
        lock();
        int tp = prio_of(t);
        RtThread *best = NULL;
        int bestp = 0, lower_waiter = 0;
        for (RtThread *w = g_core_wait; w; w = w->cnext) {
            if (!(t->cur_core >= 0 && core_allowed(w, t->cur_core))) continue;
            int wp = prio_of(w);
            // YieldToAnyThread 不看优先级；0/-1 只让给同或更高优先级（数值 <=）。
            if (!to_any && wp > tp) {
                lower_waiter = 1;   // 有更低优先级的同核等待者被优先级规则挡下
                continue;
            }
            if (!best || wp < bestp || (wp == bestp && w->cseq < best->cseq)) {
                best = w;
                bestp = wp;
            }
        }
        int give = best != NULL;
        // 每条最多打印一次：确认 yield 类型与核心去向。VfxMgr 修复与否就看
        // “YieldToAnyThread ... gave core 1 to waiter 0x100c p44” 是否出现。
        static uint64_t ylog_ms;
        uint64_t nowms = plat_now_ms();
        int logit = !ylog_ms || nowms - ylog_ms >= 1000;
        // 公平性兜底：0/-1 的严格优先级规则在“固定核 + 高优先级线程反复 yield”这种
        // 组合下会让低优先级 Job worker 永久饿死——这正是 VfxMgr::calc 卡 23 秒的
        // 形态。如果同一线程在同一核心上连续 1000 次拒绝让给更低优先级的等待者，
        // 强制让出一次（core_grant 仍会挑最高优先级的等待者），给它一个时间片。
        // 高优先级线程让出后会在 target 的下一个检查点拿回核心，语义损失很小。
        static _Thread_local uint32_t yno_core, yno_n;
        if (!give && lower_waiter) {
            if (yno_core != (uint32_t)t->cur_core) {
                yno_core = (uint32_t)t->cur_core;
                yno_n = 0;
            }
            if (++yno_n >= 1000) {
                yno_n = 0;
                give = 1;
                best = NULL;   // 由 core_grant 选择等待者
                if (logit) {
                    ylog_ms = nowms;
                    rt_log("[HLE_WARN] kernel: SleepThread(%lld) thread %#x p%d starved a lower-priority waiter on "
                           "core %d for 1000 yields; forcing one handoff", (long long)ns, t->handle, t->prio,
                           t->cur_core);
                }
            }
        }
        if (logit && t->cur_core >= 0 && best) {
            ylog_ms = nowms;
            rt_log("[HLE_INFO] kernel: SleepThread(%lld) thread %#x p%d %s core %d to waiter %#x p%d",
                   (long long)ns, t->handle, t->prio, to_any ? "YieldToAnyThread gives" : "yield gives",
                   t->cur_core, best->handle, bestp);
        } else if (logit && !give && t->cur_core >= 0 && !best) {
            // 也记录“按优先级规则拒绝”的情况：如果这里显示 ns=-1 且等待者是 p44，
            // 说明游戏用的是 YieldWithCoreMigration 而不是 YieldToAnyThread，
            // 下一轮就需要按 -1 的跨核语义处理，而不是继续加大让步范围。
            for (RtThread *w = g_core_wait; w; w = w->cnext)
                if (core_allowed(w, t->cur_core)) {
                    ylog_ms = nowms;
                    rt_log("[HLE_INFO] kernel: SleepThread(%lld) thread %#x p%d keeps core %d; waiter %#x p%d "
                           "is lower priority", (long long)ns, t->handle, t->prio, t->cur_core, w->handle,
                           prio_of(w));
                    break;
                }
        }
        if (give) {
            core_put(t);
            core_take(t);
        }
        unlock();
        // Yield/YieldToAnyThread 交出核心后立即补查：空闲 worker 最常用的收尾路径。
        job_poll_after_unlock();
        if (!give) plat_yield();
        return 1;
    }
    case 0x0C: {   // GetThreadPriority(w1 handle -> w1)
        lock();
        RtThread *t = h_get((uint32_t)x[1], O_THREAD);
        x[0] = t ? R_OK : R_BAD_HANDLE;
        if (t) x[1] = (uint64_t)t->prio;
        unlock();
        return 1;
    }
    case 0x0D: {   // SetThreadPriority(w0 handle, w1 priority)
        if ((uint32_t)x[1] < 28 || (uint32_t)x[1] > 59) {
            x[0] = R_BAD_STATE;
            return 1;
        }
        lock();
        RtThread *t = h_get((uint32_t)x[0], O_THREAD);
        if (t) t->prio = (int)x[1];
        x[0] = t ? R_OK : R_BAD_HANDLE;
        unlock();
        return 1;
    }
    case 0x0E: {   // GetThreadCoreMask(w2 handle -> w1 core, x2 mask)
        lock();
        RtThread *t = h_get((uint32_t)x[2], O_THREAD);
        x[0] = t ? R_OK : R_BAD_HANDLE;
        if (t) {
            x[1] = (uint64_t)(uint32_t)t->core;
            x[2] = t->mask;
        }
        unlock();
        return 1;
    }
    case 0x0F: {   // SetThreadCoreMask(w0 handle, w1 ideal core, x2 mask): -1 process default, -2/-3 keep the ideal core
        lock();
        RtThread *t = h_get((uint32_t)x[0], O_THREAD);
        if (t) {
            int core = (int)x[1];
            if (core >= 0) t->core = core;
            else if (core == -1) t->core = MAIN_CORE;
            if (x[2]) t->mask = x[2];
            relax_worker_mask(t);   // 《健身环大冒险》适配：纯 Job 工作线程（0x100c/0x100d）重新放宽为 0x7
            // 《健身环大冒险》适配：若游戏在启动后把主线程重新改窄，立即恢复 0x7（见 relax_main_mask）。
            relax_main_mask(t);
            if (t == tcur && t->cur_core >= 0 && !core_allowed(t, t->cur_core)) {   // move off a forbidden core
                core_put(t);
                core_take(t);
            }
        }
        x[0] = t ? R_OK : R_BAD_HANDLE;
        unlock();
        return 1;
    }
    case 0x10: {   // GetCurrentProcessorNumber: the virtual core held
        RtThread *t = cur(imm);
        x[0] = (uint64_t)(uint32_t)(t->cur_core >= 0 ? t->cur_core : t->core);
        return 1;
    }
    case 0x36: {   // SynchronizePreemptionState: the SDK's spin locks call it after clearing TLR+0x100 (disable_count)
                   // when TLR+0x102 (interrupt_flag) is set; rt_svc's checkpoint has already honoured a pending preempt
        RtThread *t = cur(imm);
        volatile uint16_t *flag = (volatile uint16_t *)(t->tlr + 0x102);
        __atomic_fetch_add(&g_sync36, 1, __ATOMIC_RELAXED);
        if (*flag) __atomic_fetch_add(&g_sync36_flag, 1, __ATOMIC_RELAXED);
        *flag = 0;
        ap_sync(t);
        x[0] = R_OK;
        return 1;
    }
    case 0x25: {   // GetThreadId(w1 handle -> x1)
        lock();
        RtThread *t = h_get((uint32_t)x[1], O_THREAD);
        x[0] = t ? R_OK : R_BAD_HANDLE;
        if (t) x[1] = t->id;
        unlock();
        return 1;
    }

    case 0x1A: {   // ArbitrateLock(w0 owner handle, x1 address, w2 tag)
        RtThread *t = cur(imm);
        uint64_t addr = x[1];
        uint32_t r = R_OK;
        lock();
        if (ld32(addr) == ((uint32_t)x[0] | WAITERS_BIT)) {
            t->waddr = addr;
            t->wtag = (uint32_t)x[2];
            t->wobj = (uint32_t)x[0];
            r = block(t, W_LOCK, -1);
        }
        unlock();
        x[0] = r;
        return 1;
    }
    case 0x1B:   // ArbitrateUnlock(x0 address)
        lock();
        lock_handoff(x[0]);
        unlock();
        x[0] = R_OK;
        return 1;
    case 0x1C: {   // WaitProcessWideKeyAtomic(x0 lock, x1 key, w2 tag, x3 timeout)
        // The key is set before the lock is released. The SDK's Signal reads the key in user mode and skips svc 0x1D
        // when it is 0, and user mode takes the lock without G: releasing first lets another thread take the lock,
        // change the condition, read key 0 and wake nobody, after which this thread waits forever (MNG threads.c
        // 439-446). Linking into the wait list happens in block, still holding G, so svc 0x1D cannot come between.
        RtThread *t = cur(imm);
        uint64_t addr = x[0], key = x[1];
        lock();
        if (!kern_test_cv_old_order) {
            st32(key, 1);
            t->wkey = key;
            t->waddr = addr;
            t->wtag = (uint32_t)x[2];
            lock_handoff(addr);
            cv_hook();
        } else {   // the probe's negative control: MNG's pre-fix order
            lock_handoff(addr);
            cv_hook();
            st32(key, 1);
            t->wkey = key;
            t->waddr = addr;
            t->wtag = (uint32_t)x[2];
        }
        t->wobj = key;
        uint32_t r = block(t, W_CONDVAR, (int64_t)x[3]);   // on timeout user mode takes the lock itself
        unlock();
        x[0] = r;
        return 1;
    }
    case 0x1D: {   // SignalProcessWideKey(x0 key, w1 count; <= 0 all)
        uint64_t key = x[0];
        int cnt = (int)x[1], n = 0;
        lock();
        for (RtThread *w; (cnt <= 0 || n < cnt) && (w = pick(W_CONDVAR, key)); n++) lock_acquire_for(w, w->waddr, w->wtag);
        int left = 0;
        for (RtThread *w = g_wait; w && !left; w = w->next) left = w->wkind == W_CONDVAR && w->wkey == key;
        if (!left) st32(key, 0);
        unlock();
        x[0] = R_OK;
        return 1;
    }

    case 0x34: {   // WaitForAddress(x0 address, w1 type, w2 value, x3 timeout): 0 if less, 1 decrement if less, 2 if equal
        RtThread *t = cur(imm);
        uint64_t addr = x[0];
        int type = (int)x[1];
        int32_t val = (int32_t)x[2];
        if (type < 0 || type > 2) {
            x[0] = R_INVALID_ENUM;
            return 1;
        }
        int wd = svc_diag();   // XC3_FNPROF：主线程才记录下面四段耗时
        uint64_t w0 = wd ? kern_now_ns() : 0;
        lock();
        uint64_t w1 = wd ? kern_now_ns() : 0;
        uint32_t r, v = ld32(addr);
        int ok = type == 2 ? (int32_t)v == val : (int32_t)v < val;
        if (ok && type == 1)
            while (!cas32(addr, &v, v - 1))
                if (!((int32_t)v < val)) {
                    ok = 0;
                    break;
                }
        // 《健身环大冒险》适配：两种“完成信号已经丢失”的 LightEvent 等待，在等待者
        // 进入 SVC 的瞬间直接补发，不再依赖 1 秒/4 秒看门狗：
        //   1) ActorCalcList 任务完成事件（waddr-0x48 布局）：所有参与 slot 都已经入睡、
        //      进度仍为 0，任务事件不可能再被 signal —— 判定见 kern_task_event_all_asleep；
        //   2) worker slot 完成事件（waddr-0x168 布局）：worker 已空闲 (f8=0) 且没有排队
        //      任务 (q118=0)，f_415e0 的“先看队列再 signal”竞态已经丢掉本次完成信号 ——
        //      与看门狗 job_event_ready 使用完全相同的判定，只是提前到本线程入睡之前，
        //      让 0x1350ce390 / 0x1351cf390 这类 slot 的 1 秒救援变成 0 ms；
        //      f8=9（worker 停在任务汇总收尾、队列已空、任务无执行者）也按同一路径
        //      补发，并额外释放任务完成事件让 worker 走正常收尾（见 job_event_ready）。
        // 两者布局互斥（任务事件 addr-0x48 是 vtable；slot 事件 addr-0x48 是 slot+0x120
        // 的锁字），所以先用 task_event_layout 区分，再选择对应的判定。
        if (ok && type == 2 && val == 1 && dlb_enabled()) {
            uint64_t te_task = 0;
            int is_task_event = task_event_layout(addr, &te_task);
            if (is_task_event && kern_task_event_all_asleep(addr, te_task)) {
                uint32_t expect = 1;
                int injected = __atomic_compare_exchange_n((uint32_t *)(uintptr_t)addr, &expect, 2, 0,
                                                           __ATOMIC_SEQ_CST, __ATOMIC_RELAXED);
                int woke = 0;
                for (RtThread *w; (w = pick(W_ADDRESS, addr)) != NULL;) {
                    wake(w, 0);
                    woke++;
                }
                uint64_t w2 = wd ? kern_now_ns() : 0;
                unlock();
                uint64_t w3 = wd ? kern_now_ns() : 0;
                if (wd) {
                    g_wa_lock_ns += w1 - w0;
                    g_wa_check_ns += w2 - w1;
                    g_wa_post_ns += w3 - w2;
                    g_wa_calls++;
                }
                kern_fastbreak_log(&g_fb_task, "actor-calc", addr, injected, woke);
                x[0] = R_OK;
                return 1;
            }
            uint64_t job = 0;
            int ready = is_task_event ? 0 : job_event_ready(addr, &job);
            if (ready == 2) {
                // f8==9：worker 停在任务汇总收尾（f_7000f41630 写完 f8=9 后调用
                // f_7000f403a0 等任务完成事件）。task_executor_busy 遍历 g_all 需要 G，
                // 在这里做最终确认；任务仍有执行者就落回正常等待，让 worker 自己推进。
                // 注意：被抢占在只读收尾判定（IsComplete 等）里等虚拟核的 worker 不算
                // 执行者（见 thread_in_task_bookkeeping 的 28.5 秒现场），否则这里和
                // job_signal_event 都会永远拒绝补发。
                uint64_t task = 0;
                if (!dbg_u64(job + 0x128, &task) || (task && !task_finished_no_executor(task)))
                    ready = 0;
            }
            if (ready) {
                uint32_t expect = 1;
                int injected = __atomic_compare_exchange_n((uint32_t *)(uintptr_t)addr, &expect, 2, 0,
                                                           __ATOMIC_SEQ_CST, __ATOMIC_RELAXED);
                // 与 job_signal_event 一致：只有真的注入成功（CAS 1 -> 2）才把
                // slot+0xf8 置 1；若事件字已被别的线程改动，则保持 Guest 自己的状态。
                if (injected && job && dbg_readable(job + 0xf8, 4))
                    __atomic_store_n((uint32_t *)(uintptr_t)(job + 0xf8), 1, __ATOMIC_RELAXED);
                // f8=9：worker 正睡在任务完成事件上。补发该事件，让 worker 从
                // f_7000f403a0 返回并走 f_7000f41990 的正常收尾（清 slot+0x128、
                // f8=0、signal slot 自己的完成事件），而不是永久占住这个 slot。
                if (ready == 2) job_release_task_of_slot(job);
                int woke = 0;
                for (RtThread *w; (w = pick(W_ADDRESS, addr)) != NULL;) {
                    wake(w, 0);
                    woke++;
                }
                uint64_t w2 = wd ? kern_now_ns() : 0;
                unlock();
                uint64_t w3 = wd ? kern_now_ns() : 0;
                if (wd) {
                    g_wa_lock_ns += w1 - w0;
                    g_wa_check_ns += w2 - w1;
                    g_wa_post_ns += w3 - w2;
                    g_wa_calls++;
                }
                kern_fastbreak_log(&g_fb_slot, "job-slot", addr, injected, woke);
                x[0] = R_OK;
                return 1;
            }
        }
        uint64_t w2 = wd ? kern_now_ns() : 0;
        if (!ok) r = R_BAD_STATE;
        else {
            t->waddr = addr;
            t->wobj = addr;
            r = block(t, W_ADDRESS, (int64_t)x[3]);
        }
        uint64_t w3 = wd ? kern_now_ns() : 0;
        unlock();
        uint64_t w4 = wd ? kern_now_ns() : 0;
        if (wd) {
            g_wa_lock_ns += w1 - w0;
            g_wa_check_ns += w2 - w1;
            g_wa_block_ns += w3 - w2;
            g_wa_post_ns += w4 - w3;
            g_wa_calls++;
        }
        x[0] = r;
        return 1;
    }
    case 0x35: {   // SignalToAddress(x0 address, w1 type, w2 value, w3 count): 0 wake, 1 increment if equal,
                   // 2 if equal modify by the number of waiters
        uint64_t addr = x[0];
        int type = (int)x[1], cnt = (int)x[3];
        int32_t val = (int32_t)x[2];
        if (type < 0 || type > 2) {
            x[0] = R_INVALID_ENUM;
            return 1;
        }
        int wd = svc_diag();   // XC3_FNPROF：主线程才记录这四段耗时
        uint64_t s0 = wd ? kern_now_ns() : 0;
        lock();
        uint64_t s1 = wd ? kern_now_ns() : 0;
        int nw = 0;
        for (RtThread *w = g_wait; w; w = w->next) nw += w->wkind == W_ADDRESS && w->waddr == addr;
        uint32_t r = R_OK;
        if (type != 0) {
            int32_t nv = val + 1;
            if (type == 2) {
                // Waking all (count <= 0) with waiters subtracts 2, not 1 (mesosphere
                // KAddressArbiter::SignalAndModifyByWaitingCountIfEqual; yuzu, LAS Recomp and nxnative agree).
                if (cnt <= 0) nv = nw > 0 ? val - 2 : val + 1;
                else nv = nw == 0 ? val + 1 : nw <= cnt ? val - 1 : val;
            }
            uint32_t e = (uint32_t)val;
            if (!cas32(addr, &e, (uint32_t)nv)) r = R_BAD_STATE;
        }
        uint64_t s2 = wd ? kern_now_ns() : 0;
        // 《健身环大冒险》适配：这里每次 wake() 都会调用 core_offer()，被唤醒的 core=-1
        // 等待者当场拿到一个允许的空闲虚拟核心，不再等宿主调度之后才去 core_take 竞争。
        if (!r)
            for (int n = 0; cnt <= 0 || n < cnt; n++) {
                RtThread *w = pick(W_ADDRESS, addr);
                if (!w) break;
                wake(w, 0);
            }
        uint64_t s3 = wd ? kern_now_ns() : 0;
        unlock();
        // 刚完成一次 SignalToAddress（Job 完成事件的 signal 就走这里）：如果这次 signal
        // 因为等待者尚未登记而丢失，worker 侧此刻 slot+0xf8 已经落 0，立即补查并补发。
        job_poll_after_unlock();
        uint64_t s4 = wd ? kern_now_ns() : 0;
        if (wd) {
            g_sig_lock_ns += s1 - s0;
            g_sig_scan_ns += s2 - s1;
            g_sig_wake_ns += s3 - s2;
            g_sig_post_ns += s4 - s3;
            g_sig_calls++;
        }
        x[0] = r;
        return 1;
    }

    case 0x45: {   // CreateEvent(-> w1 writable, w2 readable)
        Event *e = calloc(1, sizeof *e);
        if (!e) rt_fatal("kernel: event allocation");
        e->refs = 2;
        lock();
        uint32_t hw = h_new(O_EVENT_W, e), hr = h_new(O_EVENT_R, e);
        unlock();
        x[0] = R_OK;
        x[1] = hw;
        x[2] = hr;
        return 1;
    }
    case 0x11: case 0x12: case 0x17: {   // SignalEvent(writable), ClearEvent(either end), ResetSignal(readable)
        uint32_t h = (uint32_t)x[0];
        uint32_t r = R_OK;
        lock();
        Event *e = imm == 0x11 ? h_peek(h, O_EVENT_W) : imm == 0x17 ? h_peek(h, O_EVENT_R)
                 : h_peek(h, O_EVENT_W) ? h_peek(h, O_EVENT_W) : h_peek(h, O_EVENT_R);
        if (!e) {
            r = imm == 0x17 && h_peek(h, O_THREAD) ? R_BAD_STATE : R_BAD_HANDLE;
            if (r == R_BAD_HANDLE) rt_log("kernel: event svc %#x: invalid handle %#x", imm, h);
        } else if (imm == 0x11) {   // 《健身环大冒险》适配：本运行时的 SignalEvent 是 SVC 0x11（0x18 是 WaitSynchronization）
            e->signaled = 1;
            // 唤醒路径 wake() -> core_offer()：被唤醒的等待者若有空闲虚拟核心就立即分配，
            // 消除“信号已发出、工作线程还没被宿主调度起来”的延迟。
            wake_sync_waiters();
        } else if (imm == 0x17 && !e->signaled) {
            r = R_BAD_STATE;
        } else {
            e->signaled = 0;
        }
        unlock();
        x[0] = r;
        return 1;
    }
    case 0x18: {   // WaitSynchronization(-> w1 index; x1 handles, w2 count, x3 timeout)
        RtThread *t = cur(imm);
        const uint32_t *hs = (const uint32_t *)(uintptr_t)x[1];
        int n = (int)x[2];
        int64_t ns = (int64_t)x[3];
        if (n < 0 || n > 64 || (!hs && n)) {
            x[0] = R_BAD_STATE;
            return 1;
        }
        uint64_t start = kern_now_ns();
        uint32_t r;
        int idx = -1;
        lock();
        g_sync_calls++;
        // Horizon's order (mesosphere KSynchronizationObject::Wait): a signalled object, then timeout 0, then a pending
        // CancelSynchronization. The cancel is for the next wait that would block: a poll or a wait on a signalled
        // object leaves it pending. A cancel that wakes this wait (CancelSynchronization wakes it with R_CANCELLED; a
        // signal wakes it with -1 to look again) ends it cancelled, signalled objects or not.
        uint32_t woke = 0;
        int main_block_logged = 0;   // 每次 WaitSynchronization 只在第一次真正阻塞时打一条主线程日志
        for (;;) {
            if (woke == R_CANCELLED) {
                t->cancel = 0;
                r = R_CANCELLED;
                break;
            }
            int bad = 0;
            for (int i = 0; i < n && idx < 0; i++)
                if (sig_obj(hs[i], &bad)) idx = i;
            if (bad) {
                r = R_BAD_HANDLE;
                break;
            }
            if (idx >= 0) {
                r = R_OK;
                break;
            }
            if (ns == 0) {
                r = R_TIMEOUT;
                break;
            }
            if (t->cancel) {
                t->cancel = 0;
                r = R_CANCELLED;
                break;
            }
            int64_t left = ns;
            if (ns > 0) {
                uint64_t spent = kern_now_ns() - start;
                if (spent >= (uint64_t)ns) {
                    r = R_TIMEOUT;
                    break;
                }
                left = ns - (int64_t)spent;
            }
            t->wobj = n ? hs[0] | (uint64_t)n << 32 : 0;
            g_sync_blocks++;
            // 《健身环大冒险》适配：主线程一进入真正的阻塞等待就记录它等的句柄和超时。
            // 这条日志先于 3 秒停帧看门狗出现，能立刻回答“frame 13 之后是不是卡在
            // WaitSynchronization（例如等待输入/音频/hidbus 事件）”；每次等待只打一次，最多 16 条。
            // 只记录“疑似长时间等待”的主线程等待：无限等待（ns < 0）或超时 >= 100 ms。
            // 普通每帧的小超时轮询不打印，避免 16 条预算在启动阶段被用光。
            if (t->is_main && !main_block_logged && (ns < 0 || ns >= 100000000)) {
                main_block_logged = 1;
                static volatile int32_t main_sync_logs;
                if (plat_xadd32(&main_sync_logs, 1) < 16)
                    rt_log("[HLE_INFO] kernel: main thread %#x WaitSynchronization blocks on %d handle(s), first=%#x, "
                           "timeout=%lld ns", t->handle, n, n ? hs[0] : 0, (long long)ns);
            }
            woke = block(t, W_SYNC, left);
            if (woke == R_TIMEOUT) {
                r = R_TIMEOUT;
                break;
            }
        }
        unlock();
        // 《健身环大冒险》适配：一个线程如果反复用无效句柄调用 WaitSynchronization，SDK 的
        // InterProcessEventImplByHorizon::Wait 会以无限超时重试，表现为高优先级线程空转并把
        // 其他工作线程挤掉（frame 22 的线程 0x1012 就有这个嫌疑）。这里打印前 16 次错误，
        // 给出句柄和 Result，便于确认是不是我们某个 HLE 服务返回了错误的 event/copy handle。
        if (r == R_BAD_HANDLE || r == R_BAD_STATE) {
            static volatile int32_t bad_logs;
            if (plat_xadd32(&bad_logs, 1) < 16) {
                char at[160];
                rt_log("[HLE_WARN] kernel: WaitSynchronization(%d handle(s), first=%#x) on thread %#x -> %#x at %s",
                       n, n ? hs[0] : 0, t->handle, r, ldr_describe(c->pc, at, sizeof at));
            }
        }
        x[0] = r;
        x[1] = idx >= 0 ? (uint64_t)idx : 0;
        return 1;
    }
    case 0x19: {   // CancelSynchronization(w0 thread)
        lock();
        RtThread *t = h_get((uint32_t)x[0], O_THREAD);
        if (t) {
            t->cancel = 1;
            if (t->wkind == W_SYNC) wake(t, R_CANCELLED);
        }
        unlock();
        x[0] = t ? R_OK : R_BAD_HANDLE;
        return 1;
    }
    case 0x16:   // CloseHandle(w0)
        x[0] = handle_close((uint32_t)x[0]);
        return 1;
    }
    return 0;
}

// ---- handles and events for host services (ipc.c and the service overrides)
uint32_t kern_handle_new(int kind, void *obj) {
    if (kind != KERN_SESSION && kind != KERN_TMEM) rt_fatal("kern_handle_new: kind %d", kind);
    lock();
    uint32_t h = h_new(kind, obj);
    unlock();
    return h;
}

void *kern_handle_get(uint32_t h, int kind) {
    lock();
    void *o = h_peek(h, kind);
    unlock();
    return o;
}

uint32_t kern_event_new(void) {
    Event *e = calloc(1, sizeof *e);
    if (!e) rt_fatal("kernel: event allocation");
    e->refs = 1;
    lock();
    uint32_t hw = h_new(O_EVENT_W, e);
    unlock();
    return hw;
}

// Copy-handle transfer of the readable end: each call gives the client its own handle to the same event.
uint32_t kern_event_readable(uint32_t hw) {
    lock();
    Event *e = h_peek(hw, O_EVENT_W);
    if (!e) rt_fatal("kern_event_readable: %#x is not a writable event handle", hw);
    e->refs++;
    uint32_t hr = h_new(O_EVENT_R, e);
    unlock();
    return hr;
}

void kern_event_signal(uint32_t hw) {
    lock();
    Event *e = h_peek(hw, O_EVENT_W);
    if (!e) rt_fatal("kern_event_signal: %#x is not a writable event handle", hw);
    e->signaled = 1;
    wake_sync_waiters();
    unlock();
}

// System events of host services: the SDK's own nn::os::CreateSystemEvent creates the kernel event (SVC 0x45) on a
// guest thread; the writable handle is kept, so any thread (host audio tick included) can signal it later.
static struct { uint64_t ev; uint32_t wh; } g_se[512];
static int g_nse;
static PlatMutex g_se_lock = PLAT_MUTEX_INIT;

static uint32_t se_find(uint64_t ev) {
    plat_mutex_lock_shared(&g_se_lock);
    uint32_t wh = 0;
    for (int i = 0; i < g_nse && !wh; i++)
        if (g_se[i].ev == ev) wh = g_se[i].wh;
    plat_mutex_unlock_shared(&g_se_lock);
    return wh;
}

void kern_bind_system_event(Cpu *c, uint64_t ev, int autoclear) {
    if (se_find(ev)) return;
    if (!tcur || !c) rt_fatal("kern_bind_system_event(%#llx) on a host thread", (unsigned long long)ev);
    static uint64_t create, getw;
    if (!create) {
        create = ldr_symbol("_ZN2nn2os17CreateSystemEventEPNS0_15SystemEventTypeENS0_14EventClearModeEb");
        getw = ldr_symbol("_ZN2nn2os30GetWritableHandleOfSystemEventEPKNS0_15SystemEventTypeE");
        if (!create || !getw) rt_fatal("kern_bind_system_event: the SDK's system event functions are not loaded");
    }
    uint32_t r = (uint32_t)rt_call(c, create, 3, ev, (uint64_t)(autoclear ? 1 : 0), (uint64_t)1);
    if (r) rt_fatal("kern_bind_system_event: CreateSystemEvent(%#llx) failed %#x", (unsigned long long)ev, r);
    uint32_t wh = (uint32_t)rt_call(c, getw, 1, ev);
    plat_mutex_lock(&g_se_lock);
    if (g_nse == (int)(sizeof g_se / sizeof *g_se)) rt_fatal("kern_bind_system_event: table full");
    g_se[g_nse].ev = ev;
    g_se[g_nse++].wh = wh;
    plat_mutex_unlock(&g_se_lock);
}

// An event not bound yet is bound on the spot with manual clear, which needs a guest thread.
void kern_signal_system_event(uint64_t ev) {
    uint32_t wh = se_find(ev);
    if (!wh) {
        kern_bind_system_event(kern_cpu(), ev, 0);
        wh = se_find(ev);
    }
    kern_event_signal(wh);
}

// ---- fibers
// The SDK switches fibers by swapping register context, which breaks "RET = C return". Each guest fiber gets a host
// fiber (own 256 MiB reserved host stack) and its own Cpu, so a suspended fiber's registers and host frames stay
// untouched while others run, and a fiber may resume on another thread. A switch carries the thread state (TLR, TLS
// pointer, FPCR/FPSR) over to the target's Cpu and clears the exclusive monitor.
enum { F_NEW, F_STARTED, F_DONE };
struct Fiber {
    uint64_t addr, func, arg, stack, size;
    Cpu *cpu;
    PlatFiber *host;
    int state;
    volatile int running;
};
static Fiber *g_fibers[FIBER_MAX];
static PlatMutex g_fiber_lock = PLAT_MUTEX_INIT;

static Fiber *fiber_find(uint64_t addr) {
    Fiber *f = NULL;
    plat_mutex_lock_shared(&g_fiber_lock);
    for (int i = 0; i < FIBER_MAX && !f; i++)
        if (g_fibers[i] && g_fibers[i]->addr == addr) f = g_fibers[i];
    plat_mutex_unlock_shared(&g_fiber_lock);
    return f;
}

static void fiber_switch_to(RtThread *t, const Cpu *from, Fiber *to);

// After a host fiber switch: release the context left behind, and finish an ExitThread issued on a fiber.
static void fiber_resumed(void) {
    RtThread *t = tcur;
    rt_fpcr_sync(t->cur);   // the host fiber resumes with its own MXCSR (platform.h fibers switch it)
    if (t->leaving) {
        __atomic_store_n(&t->leaving->running, 0, __ATOMIC_RELEASE);
        t->leaving = NULL;
    }
    if (t->exit_pending && !t->fiber) exit_now(t);
}

static void fiber_main(void *p) {
    Fiber *f = p;
    fiber_resumed();
    Cpu *c = f->cpu;
    tcur->host_depth = 0;   // a new fiber starts at the top level; each context restores its own depth on resume
    uint64_t next = rt_call(c, f->func, 1, f->arg);
    f->state = F_DONE;
    Fiber *n = NULL;
    if (next && !(n = fiber_find(next)))
        rt_fatal("fiber %#llx returned %#llx, which is not an initialized fiber", (unsigned long long)f->addr,
                 (unsigned long long)next);
    fiber_switch_to(tcur, c, n);   // NULL: back to the thread's own context
    rt_fatal("fiber %#llx resumed after it finished", (unsigned long long)f->addr);
}

static void fiber_switch_to(RtThread *t, const Cpu *from, Fiber *to) {
    if (!t->base_fiber) {
        t->base_fiber = plat_fiber_self();
        if (!t->base_fiber) rt_fatal("kernel: cannot make the thread a fiber");
    }
    Cpu *dst = to ? to->cpu : t->cpu;
    if (to) {
        if (to->state == F_DONE) rt_fatal("SwitchToFiber(%#llx): the fiber has finished", (unsigned long long)to->addr);
        int idle = 0;
        if (!__atomic_compare_exchange_n(&to->running, &idle, 1, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
            rt_fatal("SwitchToFiber(%#llx): the fiber is running", (unsigned long long)to->addr);
        if (to->state == F_NEW) {
            dst->sp = (to->stack + to->size) & ~15ull;
            to->state = F_STARTED;
        }
    }
    dst->tpidr = from->tpidr;
    dst->tpidrro = from->tpidrro;
    dst->fpcr = from->fpcr;
    dst->fpsr = from->fpsr;
    dst->excl_addr = ~0ull;
    dst->thread = t;
    t->leaving = t->fiber;
    t->fiber = to;
    t->cur = dst;
    int depth = t->host_depth;
    plat_fiber_switch(to ? to->host : t->base_fiber);
    t->host_depth = depth;
    fiber_resumed();
}

// InitializeFiber(x0 FiberType*, x1 function, x2 argument, x3 stack, x4 stack size, w5 flags)
void kern_fiber_initialize(Cpu *c) {
    uint64_t addr = c->x[0];
    Fiber *f = fiber_find(addr);
    if (f && f->running) rt_fatal("InitializeFiber(%#llx): the fiber is running", (unsigned long long)addr);
    if (!f) {
        f = calloc(1, sizeof *f);
        Cpu *fc = plat_aligned_alloc(sizeof(Cpu), 64);
        if (!f || !fc) rt_fatal("kernel: fiber allocation");
        f->cpu = fc;
        plat_mutex_lock(&g_fiber_lock);
        int i = 0;
        while (i < FIBER_MAX && g_fibers[i]) i++;
        if (i == FIBER_MAX) rt_fatal("kernel: more than %d fibers", FIBER_MAX);
        g_fibers[i] = f;
        plat_mutex_unlock(&g_fiber_lock);
    } else if (f->host) {
        plat_fiber_free(f->host);
    }
    memset(f->cpu, 0, sizeof *f->cpu);
    f->cpu->excl_addr = ~0ull;
    f->addr = addr;
    f->func = c->x[1];
    f->arg = c->x[2];
    f->stack = c->x[3];
    f->size = c->x[4];
    f->state = F_NEW;
    f->running = 0;
    f->host = plat_fiber_new(HOST_STACK, fiber_main, f);
    if (!f->host) rt_fatal("kernel: cannot create a host fiber");
}

// FinalizeFiber(x0 FiberType*)
void kern_fiber_finalize(Cpu *c) {
    uint64_t addr = c->x[0];
    plat_mutex_lock(&g_fiber_lock);
    Fiber *f = NULL;
    for (int i = 0; i < FIBER_MAX && !f; i++)
        if (g_fibers[i] && g_fibers[i]->addr == addr) {
            f = g_fibers[i];
            g_fibers[i] = NULL;
        }
    plat_mutex_unlock(&g_fiber_lock);
    if (!f) rt_fatal("FinalizeFiber(%#llx): not an initialized fiber", (unsigned long long)addr);
    if (f->running) rt_fatal("FinalizeFiber(%#llx): the fiber is running", (unsigned long long)addr);
    plat_fiber_free(f->host);
    plat_aligned_free(f->cpu);
    free(f);
}

// SwitchToFiber(x0 FiberType*)
void kern_fiber_switch(Cpu *c) {
    RtThread *t = tcur;
    if (!t) rt_fatal("SwitchToFiber on a host thread");
    // XC3 switches to NULL to return to the thread's own context, as a fiber function returning NULL does (fiber_main).
    if (!c->x[0]) {
        if (t->fiber) fiber_switch_to(t, c, NULL);
        return;
    }
    Fiber *to = fiber_find(c->x[0]);
    if (!to) rt_fatal("SwitchToFiber(%#llx): not an initialized fiber", (unsigned long long)c->x[0]);
    if (to == t->fiber) return;
    fiber_switch_to(t, c, to);
}

// GetCurrentFiber() -> x0, NULL on the thread's own context
void kern_fiber_current(Cpu *c) {
    RtThread *t = tcur;
    c->x[0] = t && t->fiber ? t->fiber->addr : 0;
}

HOST_OVERRIDE(KERN_SYM_INITIALIZE_FIBER, kern_fiber_initialize);
HOST_OVERRIDE(KERN_SYM_FINALIZE_FIBER, kern_fiber_finalize);
HOST_OVERRIDE(KERN_SYM_SWITCH_TO_FIBER, kern_fiber_switch);
HOST_OVERRIDE(KERN_SYM_GET_CURRENT_FIBER, kern_fiber_current);
