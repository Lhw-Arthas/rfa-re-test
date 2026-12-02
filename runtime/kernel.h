// Kernel internals shared by kernel.c, svc.c and the kernel probe (kernel_probe.c). Not part of the host.h contract.
#pragma once
#include "host.h"

// Horizon kernel results (module 1).
#define KERN_R_OUT_OF_RESOURCE 0xCE01u
#define KERN_R_INVALID_STATE_MEM 0xD401u
#define KERN_R_BAD_HANDLE 0xE401u
#define KERN_R_TIMEOUT 0xEA01u
#define KERN_R_CANCELLED 0xEC01u
#define KERN_R_INVALID_ENUM 0xF001u
#define KERN_R_BAD_STATE 0xFA01u
#define KERN_H_CURRENT_THREAD 0xFFFF8000u
#define KERN_WAITERS_BIT 0x40000000u

// Fiber overrides, linked as HOST_OVERRIDE entries in kernel.c.
#define KERN_SYM_INITIALIZE_FIBER "_ZN2nn2os15InitializeFiberEPNS0_9FiberTypeEPFS2_PvES3_S3_mi"
#define KERN_SYM_FINALIZE_FIBER "_ZN2nn2os13FinalizeFiberEPNS0_9FiberTypeE"
#define KERN_SYM_SWITCH_TO_FIBER "_ZN2nn2os13SwitchToFiberEPNS0_9FiberTypeE"
#define KERN_SYM_GET_CURRENT_FIBER "_ZN2nn2os15GetCurrentFiberEv"
void kern_fiber_initialize(Cpu *c);
void kern_fiber_finalize(Cpu *c);
void kern_fiber_switch(Cpu *c);
void kern_fiber_current(Cpu *c);

uint64_t kern_threads_created(void);
// 《健身环大冒险》适配：当前宿主线程正在执行的 Guest 线程句柄（不在 Guest 代码里时返回 0）。
// XC3_FNPROF_THREAD 用它按 Guest 句柄（例如 0x100d）选择要采样的 worker 线程。
uint32_t kern_current_handle(void);

// The guest frame-pointer chain from c->x[29] to stderr.
void kern_backtrace(const Cpu *c);

// 《健身环大冒险》适配：主线程停帧诊断。svc.c 在每个 SVC 入口调用；kernel.c 用已提交画面数
// （gfx_stats().frames）判断“超过 3 秒没有新画面”，然后打印主线程当前的等待对象、最后 SVC 和
// Guest PC/LR，便于直接到 E:\rft-install\gen 对应模块偏移查看它在等什么。
// 由音频线程等周期性 SVC 触发时，读的是主线程的采样状态（主线程完全阻塞时也能看到）。
void kern_main_idle_note(Cpu *c, uint32_t imm, uint64_t pc);

// 《健身环大冒险》适配：检查主线程是否卡在“worker 已空闲 (slot+0xf8==0、+0x118==0)
// 但完成事件字仍为 1”的 Job 上，并在确认时补发一次 LightEvent signal。
// 设计为可在任意线程高频调用：只做几次无锁原子/可读性检查和 Guest 字段读取，只有真正
// 命中丢失信号时才短暂拿内核全局锁 G（因此调用点必须在 unlock() 之后）。
// 当前调用点：
//   - 0 µs 路径：worker 交出虚拟核心/内核锁之后（kern_checkpoint、kern_ap_yield、ap_sync、
//     thread_finish、SleepThread 睡眠/让出、SVC 0x35 SignalToAddress 之后），以及每条
//     Guest SVC 入口（kern_main_idle_note）——这是 worker 刚写完 slot+0xf8=0 后最早的
//     宿主观察点，不再依赖任何定时器；
//   - 兜底路径：boot.c 的 idle_watch 每 2 ms 调一次（宿主看门狗，主线程完全阻塞时仍有效）。
// 这样“主线程比 worker 早几微秒进入 WaitForAddress”时不再有任何 2 ms 的定时器等待。
void kern_job_poll(void);

// ---- probe support
enum { KERN_WAIT_NONE, KERN_WAIT_LOCK, KERN_WAIT_CONDVAR, KERN_WAIT_ADDRESS, KERN_WAIT_SYNC };
#define KERN_THREAD_EXITED 100
int kern_thread_state(uint32_t handle);               // KERN_WAIT_*, KERN_THREAD_EXITED, or -1 for a bad handle
void kern_core_stats(int *held_now, int *held_max);   // virtual-core holders now and the most ever at once
void kern_core_stats_reset(void);
extern volatile int kern_test_cv_old_order;           // WaitProcessWideKeyAtomic: release the lock before setting
                                                      // the key (MNG's pre-fix order, the negative control)
extern void (*volatile kern_test_cv_hook)(void);      // called right after the lock release, holding the kernel lock
extern void (*volatile svc_test_exit_hook)(unsigned code);   // svc 0x07 calls it instead of ExitProcess (probes)
