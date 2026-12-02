// 《健身环大冒险》适配：XC3_FNPROF —— 主线程 Guest 函数“自耗时”统计器。
//
// 背景：3D 主菜单里主线程 0x1001 每帧约 60 ms 的 CPU 全部花在 Guest 生成代码中；
// XC3_PROFILE 的 SuspendThread 采样器会扰动 Job/呈现线程的同步节奏，把“CPU 忙”推成
// “等事件”，因此不能用来定位热点。这里利用生成代码本来就有的 FN_ENTER 钩子，在不挂起
// 任何线程的前提下统计主线程在每个 f_7000... 函数里花的时间。
//
// 实现见 runtime/fnprof.c；perf.c 每 60 个 Present 调用 fnprof_report 打印前 10 名。
#pragma once
#include <stdint.h>

void fnprof_init(void);                                            // 读 XC3_FNPROF，校准计数器，打开 g_fnprof
void fnprof_hit(uint64_t addr, uint64_t lr, uint64_t x0);          // FN_ENTER 钩子（cpu.h）
void fnprof_pause(void);                                           // 进入 SVC：不把等待时间算进上一个函数
void fnprof_report(uint64_t frame, uint64_t span_ns);              // 汇总并清零本窗口
