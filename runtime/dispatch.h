// Guest address -> host function lookup for indirect branches (rt_dispatch, declared in cpu.h).
//
// One flat table covers every module's code range: slot (pc - lo) >> 2 holds the host function for a guest
// function start, as a 32-bit offset from an anchor address. Lookup is one range check and one load. The table is
// built once by rt_dispatch_init and never written again, so threads read it without locks.
#pragma once
#include <stdbool.h>
#include <stdint.h>

#include "cpu.h"

// A lifted module: its place in the guest layout and the generator's sorted function table.
typedef struct RtModule {
    const char *name;
    uint64_t base, size;      // guest image (layout.h MOD_<NAME>_BASE / _SIZE)
    const uint64_t *addrs;    // <mod>_fn_addrs: guest function starts, strictly ascending
    const GuestFn *fns;       // <mod>_fn_ptrs: the lifted function for each start
    uint64_t count;           // <mod>_fn_count
} RtModule;

// The module glue that tools/build_game.py writes for each build (build/<version>/modules.c), from layout.json and
// layout.h: every module of the layout, and the modules linked into this executable.
typedef struct RtLayoutEntry { const char *name; uint64_t base, size; } RtLayoutEntry;
extern const RtLayoutEntry rt_layout[];
extern const int rt_layout_count;
int rt_linked_modules(RtModule *out, int max);

// Register a host function at a guest address outside every module (HLE entry points). Allowed only before
// rt_dispatch_init; the registry is fixed afterwards.
void rt_register_host(uint64_t addr, GuestFn fn);

// Build the table from the modules (kept by pointer; they must outlive the process). Call it once, before any guest
// thread starts: thread creation publishes the table to the threads. Fatal on a malformed table:
// unsorted or duplicate starts, a start outside its module, overlapping modules, host code spread over 4 GiB.
void rt_dispatch_init(const RtModule *mods, int count);

// The host function for a guest address, or NULL when nothing is there. Does not run guest code.
GuestFn rt_dispatch_lookup(uint64_t pc);

// 《健身环大冒险》适配：运行期探针——把某个客机函数起点的分派目标替换成宿主函数。
// 返回被替换掉的宿主函数指针（调用方用它转调原实现）；guest 地址不是函数起点、
// 表未建立、或该地址已经被挂钩时返回 NULL（不 fatal）。
// 实现：把 fn 登记进 host 函数哈希表，并把扁平分派表对应槽清零；之后 rt_dispatch
// 在这个地址上走 dispatch_slow -> host_lookup，命中观察者。这样不要求观察者的链接
// 地址落在 anchor 上方 4 GiB 内（普通 runtime C 函数可能位于 lifted 代码之前）。
// 只影响经 rt_dispatch 的**间接**调用（虚表 / 函数指针 / BLR）；重编译代码里的
// 直接 BL（生成 C 的 musttail 调用）在编译期已链接到原函数，不经过分派表。
// 必须在 rt_dispatch_init 之后、guest 线程启动之前调用，安装过程才不需要考虑并发。
GuestFn rt_dispatch_hook(uint64_t guest_addr, GuestFn fn);

// 《健身环大冒险》适配：把 lifted 代码里的 Host RIP 反查成最接近的 Guest 函数起始地址。
// 仅用于停帧/挂起诊断（runtime/kernel.c 的 dump_host_stack），不在热路径使用。
uint64_t rt_host_fn_guest(uint64_t rip);

// 《健身环大冒险》适配：返回包含该 Host RIP 的 lifted 函数的 Host 起始地址。
// 与 rt_host_fn_guest 配套使用：两者相减得到“在这个生成函数内的 Host 偏移”，
// 停帧日志里可以据此判断线程停在函数开头（GetTlsValue thunk）还是末尾（条目循环）。
// 同样只用于诊断，不在热路径使用。
uintptr_t rt_host_fn_start(uint64_t rip);

// "0x7000001234 (main+0x1234)" for a guest address inside a module, else the bare address. Returns buf.
const char *rt_guest_name(uint64_t pc, char *buf, int size);

typedef struct RtDispatchStats {
    uint64_t lo, hi;          // guest range the table covers
    uint64_t slots;           // (hi - lo) / 4
    uint64_t table_bytes;     // reserved for the table
    uint64_t functions;       // filled slots
    uint64_t host_fns;        // rt_register_host entries
} RtDispatchStats;
RtDispatchStats rt_dispatch_stats(void);

// Runtime fatal error: message to stderr, then exit. Used by the dispatcher and the stubs.
void rt_fatal(const char *fmt, ...) __attribute__((noreturn, format(printf, 1, 2)));
