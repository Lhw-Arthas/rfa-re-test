// Adapted from MacNativeGames games/totk/runtime/services.c @ b75be8c (MIT, Copyright (c) 2026 MacNativeGames
// contributors), lines 304-382.
// The SVC entry of the lifted code: preemption checkpoint, trace, then the thread and
// synchronization SVCs (kernel.c), IPC (ipc.c), memory (memory.c), Break, OutputDebugString, GetInfo and ExitProcess. The 21 SVCs
// XC3 has but never reaches on MNG's boot path stop with a named fatal, the caller and the guest backtrace.
#include <stdio.h>
#include <string.h>

#include "fs.h"
#include "fnprof.h"
#include "host.h"
#include "kernel.h"
#include "vk.h"
#include "platform/platform.h"

#define R_OK 0u
#define ST_FREE 0u
#define ST_STACK 0xBu
#define PERM_RW 3u
// 《健身环大冒险》1.2.0 的 Title ID（与 fs_host.c 的 RINGFIT_APPLICATION_ID 保持一致）。
// 来源：../rom/exefs/main.npdm 的 ACID/ACI0 头（小端字节 00 40 C2 08 F0 2F 00 01）。
// svcGetInfo(InfoType 18 = ProgramId) 返回它，游戏据此确认“自己是谁”；错误的值会影响存档与内容判断。
#define PROGRAM_ID 0x01002FF008C24000ull

static uint64_t g_svcs;
void (*volatile svc_test_exit_hook)(unsigned code);

RtStats rt_stats(void) {
    return (RtStats){__atomic_load_n(&g_svcs, __ATOMIC_RELAXED), kern_threads_created(), hostfn_calls()};
}

static int readable(uint64_t a, uint64_t n) { return plat_mem_readable(a, n); }

void kern_backtrace(const Cpu *c) {
    char d[160];
    rt_logf("  lr %s\n", ldr_describe(c->x[30], d, sizeof d));
    uint64_t fp = c->x[29];
    for (int n = 0; n < 32 && fp && !(fp & 7) && readable(fp, 16); n++) {
        uint64_t next = LD64(fp), lr = LD64(fp + 8);
        rt_logf("  guest frame %2d: %s\n", n, ldr_describe(lr, d, sizeof d));
        if (next <= fp || next - fp > (64u << 20)) break;
        fp = next;
    }
}

static const struct { uint32_t imm; const char *name; } unimplemented[] = {
    {0x13, "MapSharedMemory"}, {0x14, "UnmapSharedMemory"},
    {0x23, "SendAsyncRequestWithUserBuffer"}, {0x28, "ReturnFromException"}, {0x2A, "FlushEntireDataCache"},
    {0x2F, "GetLastThreadInfo"}, {0x32, "SetThreadActivity"}, {0x33, "GetThreadContext3"},
    {0x36, "SynchronizePreemptionState"}, {0x40, "CreateSession"}, {0x41, "AcceptSession"},
    {0x43, "ReplyAndReceive"}, {0x44, "ReplyAndReceiveWithUserBuffer"}, {0x48, "MapPhysicalMemoryUnsafe"},
    {0x49, "UnmapPhysicalMemoryUnsafe"}, {0x4B, "CreateCodeMemory"}, {0x50, "CreateSharedMemory"},
    {0x51, "MapTransferMemory"}, {0x52, "UnmapTransferMemory"}, {0x70, "CreatePort"}, {0x72, "ConnectToPort"},
};

static __attribute__((noreturn)) void svc_fatal(Cpu *c, uint32_t imm, uint64_t pc, const char *why) {
    const char *name = "unknown";
    for (unsigned i = 0; i < sizeof unimplemented / sizeof *unimplemented; i++)
        if (unimplemented[i].imm == imm) name = unimplemented[i].name;
    char at[160];
    fflush(stdout);
    rt_logf("FATAL: svc #%#x %s at %s: %s\n  x0 %#llx x1 %#llx x2 %#llx x3 %#llx\n", imm, name,
            ldr_describe(pc, at, sizeof at), why, (unsigned long long)c->x[0], (unsigned long long)c->x[1],
            (unsigned long long)c->x[2], (unsigned long long)c->x[3]);
    kern_backtrace(c);
    rt_fatal("svc #%#x %s is not implemented", imm, name);
}

// QueryMemory sees the guest main thread's stack, which memory.c does not know: Stack inside it, free ranges
// around it clipped (the way memory.c clips moved stacks).
static void main_stack_query(uint64_t a, RtMemoryInfo *r) {
    uint64_t mb, ms;
    kern_main_stack(&mb, &ms);
    if (!ms) return;
    uint64_t me = mb + ms;
    if (a >= mb && a < me) {
        *r = (RtMemoryInfo){.base = mb, .size = ms, .state = ST_STACK, .perm = PERM_RW};
        return;
    }
    if (r->state != ST_FREE) return;
    uint64_t lo = r->base, hi = r->base + r->size;
    if (me <= a && me > lo) lo = me;
    if (mb > a && mb < hi) hi = mb;
    r->base = lo;
    r->size = hi - lo;
}

static int on_main_stack(uint64_t a, uint64_t n) {
    uint64_t mb, ms;
    kern_main_stack(&mb, &ms);
    return ms && a < mb + ms && mb < a + n;
}

static uint64_t user_exception_context(void) {
    static void *page;
    void *p = __atomic_load_n(&page, __ATOMIC_ACQUIRE);
    if (!p) {
        void *mine = mem_kernel_alloc(0x1000, 0x1000), *expected = NULL;
        if (__atomic_compare_exchange_n(&page, &expected, mine, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) p = mine;
        else {
            mem_kernel_free(mine, 0x1000);
            p = expected;
        }
    }
    return (uint64_t)(uintptr_t)p;
}

// GetInfo(w1 id, w2 handle, x3 sub id -> x1)
static void get_info(Cpu *c, uint64_t pc) {
    uint32_t id = (uint32_t)c->x[1];
    uint64_t v = 0;
    if (mem_info(id, &v)) {
        c->x[0] = R_OK;
        c->x[1] = v;
        return;
    }
    switch (id) {
    case 0: v = 7; break;                       // core mask
    case 1: v = 0x0ffffffff0000000ull; break;   // priority mask
    case 8: v = 0; break;                       // debugger attached
    case 10: v = 0; break;                      // idle tick count
    case 11:                                    // random entropy
        if (!plat_random(&v, sizeof v)) rt_fatal("GetInfo 11: no random bytes from the system");
        break;
    case 18:
        // 《健身环大冒险》适配：打印一次 ProgramId，方便从日志确认游戏读到的是 Ring Fit 的 Title ID。
        // 该 case 可能被多个线程调用，用原子“先读后写”保证只打印一次。
        v = PROGRAM_ID;
        {
            static int warned;
            if (!__atomic_load_n(&warned, __ATOMIC_RELAXED) && !__atomic_exchange_n(&warned, 1, __ATOMIC_RELAXED))
                rt_log("svc: GetInfo(ProgramId) = %#llx (Ring Fit Adventure 1.2.0)",
                       (unsigned long long)PROGRAM_ID);
        }
        break;
    case 20: v = user_exception_context(); break;   // the SDK keeps e.g. the dying message at +0x1C0
    case 23: v = 1; break;
    default: {
        char why[64];
        snprintf(why, sizeof why, "GetInfo id %u (handle %#x, sub id %#llx)", id, (uint32_t)c->x[2],
                 (unsigned long long)c->x[3]);
        svc_fatal(c, 0x29, pc, why);
    }
    }
    c->x[0] = R_OK;
    c->x[1] = v;
}

static void svc_body(Cpu *c, uint32_t imm, uint64_t pc);

void rt_svc(Cpu *c, uint32_t imm, uint64_t pc) {
    // 《健身环大冒险》适配：XC3_FNPROF 开启时，先结算进入 SVC 前的 Guest 自耗时，并把
    // SVC 处理/等待时间单独记到该立即数名下（见 runtime/fnprof.c）。
    if (__builtin_expect(g_fnprof != 0, 0)) fnprof_pause(0, imm);
    // 《健身环大冒险》perf 归因：给“最外层 SVC”计时，归入 PERF_OCC_OS。SVC 里的阻塞等待
    // （WaitSynchronization、SleepThread、互斥量/条件变量等）都发生在 svc_body 内，因此一并计入；
    // 嵌套 SVC（host_depth 非 0）属于外层 host 调用的一部分，不重复计。正常游玩 rt_trace 没有
    // PERF 位，这条分支不会被走到，热路径没有额外时钟读取。
    int occ_slot = -1;
    uint64_t occ_t0 = 0;
    if (c->thread && kern_host_track && !*kern_host_depth(c->thread) &&
        __builtin_expect((rt_trace & RT_TRACE_PERF) != 0, 0)) {
        occ_slot = perf_occ_slot(plat_thread_id());
        if (occ_slot >= 0) occ_t0 = perf_begin();
    }
    kern_checkpoint();
    if (__builtin_expect(!kern_host_track || !c->thread, 1)) {
        svc_body(c, imm, pc);
        if (__builtin_expect(g_fnprof != 0, 0)) fnprof_resume(0);
        return;
    }
    void *t = c->thread;   // kern_host_track: the SVC counted in the thread's host depth (hostfn.c hostfn_tracked)
    int *d = kern_host_depth(t);
    __atomic_store_n(d, *d + 1, __ATOMIC_RELAXED);
    svc_body(c, imm, pc);
    if (__builtin_expect(g_fnprof != 0, 0)) fnprof_resume(0);
    if (occ_slot >= 0) perf_occ_add(occ_slot, PERF_OCC_OS, kern_now_ns() - occ_t0);
    int n = *d - 1;
    __atomic_store_n(d, n, __ATOMIC_RELAXED);
    if (!n && kern_preempt_pending(t)) kern_host_left(t);
}

static void svc_body(Cpu *c, uint32_t imm, uint64_t pc) {
    __atomic_fetch_add(&g_svcs, 1, __ATOMIC_RELAXED);
    // 《健身环大冒险》适配：每条 SVC 采样“最后 SVC + Guest PC”。当已提交画面数 3 秒没有变化时，
    // kernel.c 的 kern_main_idle_note 会打印主线程的等待对象、PC/LR 和 Guest 调用链，
    // 用来判断 frame 13 之后主线程到底停在哪个函数（例如等待输入/音频/hidbus 事件）。
    // 该调用在主线程阻塞时也能由音频线程触发采样，不依赖主线程继续执行。
    kern_main_idle_note(c, imm, pc);
    // 《健身环大冒险》适配：XC3_TRACE=hle 时也追踪与 IPC/共享内存相关的 SVC（0x13/0x14 映射共享内存、
    // 0x15 创建传输内存、0x1F 连接命名端口、0x21/0x22 发送同步请求、0x51/0x52 映射传输内存）。
    // 日志里的 at main+... 就是发起 sm:/服务请求的 guest 地址，与 ipc.c 的服务名/命令号行配合，
    // 可定位崩溃前最后一条 IPC。其他 SVC 仍只在 svc 位打印。
    int trace_svc = (rt_trace & RT_TRACE_SVC) != 0;
    if (!trace_svc && (rt_trace & RT_TRACE_HLE) &&
        (imm == 0x13 || imm == 0x14 || imm == 0x15 || imm == 0x1F || imm == 0x21 || imm == 0x22 ||
         imm == 0x51 || imm == 0x52))
        trace_svc = 1;
    if (trace_svc) {
        char at[160];
        rt_log("svc %#x at %s x0=%#llx x1=%#llx x2=%#llx x3=%#llx", imm, ldr_describe(pc, at, sizeof at),
               (unsigned long long)c->x[0], (unsigned long long)c->x[1], (unsigned long long)c->x[2],
               (unsigned long long)c->x[3]);
    }
    if (kern_svc(c, imm)) return;
    uint64_t *x = c->x;
    switch (imm) {
    case 0x13: case 0x14: case 0x15: case 0x1F: case 0x21: case 0x22: case 0x51: case 0x52:
        if (ipc_svc(c, imm)) return;
        svc_fatal(c, imm, pc, "not handled by ipc.c");
    case 0x01: {   // SetHeapSize(x1 size -> x1 address)
        uint64_t a = 0;
        uint32_t r = mem_set_heap_size(x[1], &a);
        x[0] = r;
        if (!r) x[1] = a;
        return;
    }
    case 0x02: x[0] = mem_set_permission(x[0], x[1], (uint32_t)x[2]); return;
    case 0x03: x[0] = mem_set_attribute(x[0], x[1], (uint32_t)x[2], (uint32_t)x[3]); return;
    case 0x04:   // MapMemory(x0 dst, x1 src, x2 size)
        x[0] = on_main_stack(x[0], x[2]) ? KERN_R_INVALID_STATE_MEM : mem_map(x[0], x[1], x[2]);
        return;
    case 0x05: x[0] = mem_unmap(x[0], x[1], x[2]); return;
    case 0x06: {   // QueryMemory(x0 MemoryInfo*, x2 address -> w1 page info)
        RtMemoryInfo mi;
        uint32_t r = mem_query(x[2], &mi);
        main_stack_query(x[2], &mi);
        if (!r && x[0]) memcpy((void *)(uintptr_t)x[0], &mi, sizeof mi);
        x[0] = r;
        x[1] = 0;
        return;
    }
    case 0x2C: x[0] = mem_map_physical(x[0], x[1]); return;
    case 0x2D: x[0] = mem_unmap_physical(x[0], x[1]); return;
    case 0x26: {   // Break(x0 reason, x1 info, x2 info size); bit 31 of the reason: notification only
        uint32_t result = 0;
        if (x[1] && x[2] >= 4 && readable(x[1], 4)) memcpy(&result, (const void *)(uintptr_t)x[1], 4);
        char at[160];
        rt_log("guest Break reason %#llx result %#x at %s", (unsigned long long)x[0], result,
               ldr_describe(pc, at, sizeof at));
        if (x[0] & 0x80000000ull) {
            x[0] = R_OK;
            return;
        }
        svc_fatal(c, imm, pc, "Break (the SDK aborted)");
    }
    case 0x27: {   // OutputDebugString(x0 text, x1 size)
        uint64_t n = x[1];
        if (n > 65536) svc_fatal(c, imm, pc, "debug string longer than 64 KiB");
        if (n) {
            fflush(stdout);
            rt_log_raw((const char *)(uintptr_t)x[0], n);
        }
        x[0] = R_OK;
        return;
    }
    case 0x29: get_info(c, pc); return;
    case 0x07: {   // ExitProcess, as closing the window (gfx_window_closed): pipeline cache, shader records and
                   // profile saved, logs flushed, exit code 0
        char at[160];
        rt_log("guest ExitProcess at %s; exiting", ldr_describe(pc, at, sizeof at));
        fs_save_flush();
        vk_pipeline_save();
        prof_write();
        fflush(NULL);
        if (svc_test_exit_hook) return svc_test_exit_hook(0);
        plat_exit(0);
    }
    }
    svc_fatal(c, imm, pc, "not implemented");
}
