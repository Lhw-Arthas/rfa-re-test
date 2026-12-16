// 《健身环大冒险》适配：Windows 原生蓝牙 Joy-Con / Ring-Con HID 驱动实现。
//
// 协议参考（只读参考、独立重写）：
//   - pineapple-src 的 src/input_common/helpers/joycon_protocol/ 下：
//       common_protocol.cpp  SendSubCommand / ReadRawSPI / EnableMCU / ConfigureMCU
//       ringcon.cpp          EnableRingCon / StartRingconPolling / IsRingConnected
//       poller.cpp           Input Report 0x30 的按键、摇杆、六轴解析
//       calibration.cpp      SPI 里的摇杆 / IMU 工厂校准与用户校准
//       generic_functions.cpp EnableImu(0x40)
//   - 这些文件是 GPL-2.0-or-later 的 yuzu 代码，本项目只依据它们描述的硬件报文
//     格式重新实现，不复制其源码。
//
// 报文格式（原装 Joy-Con，蓝牙 HID）：
//   输出：Report 0x01（Rumble + SubCommand），共 49 字节：
//         [0]=0x01 [1]=包计数器 [2..9]=8 字节中性震动 [10]=子命令
//         [11..48]=子命令数据（最多 0x26 字节）
//   输入 0x21 = 子命令回复：
//         [0]=0x21 [1]=计数器 [2]=电量 [3..5]=按键 [6..11]=摇杆
//         [0x0E]=回显的子命令号 [0x0F..]=回复数据
//   输入 0x30 = 标准全速模式（60 Hz）：
//         [0]=0x30 [1]=计数器 [2]=电量
//         [3..5]=按键（右手字节、共享字节、左手字节）
//         [6..8]=左摇杆 12 位 X/Y（低 12 位拼装）
//         [9..11]=右摇杆
//         [0x0D..0x30]=三组 IMU 样本（本驱动只用第一组：加速度 + 陀螺仪）
//         Ring-Con 压力：原始有符号 16 位，位于第三组 IMU 帧的 accel-Y 字段，
//                        即 report[39..40]（小端；见 RINGCON_FORCE_OFFSET 的说明）
//
// 线程：左右各一个后台线程，循环执行“枚举 -> 打开 -> 初始化 -> 读报告”，
// 设备消失后写回 disconnected 并重新枚举，因此支持随时插拔/重连。
#if defined(_WIN32)

#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#include "cfg.h"    // XC3_RINGCON_SQUEEZE_RANGE / XC3_RINGCON_PULL_RANGE 固定行程配置
#include "host.h"
#include "input.h"
#include "ipc.h"   // hid_push_input_sample_now：按键状态变化时立即刷新 guest Npad Lifo
#include "platform/platform.h"
#include "ringcon_hid.h"

// Windows 头文件放在项目头之后：避免 windows.h 里的 min/max 宏污染项目代码。
// _WIN32_WINNT >= 0x0601 才会声明 CancelIoEx（overlapped 超时取消需要）。
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0601
#endif
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <setupapi.h>
#include <hidsdi.h>
#include <hidpi.h>
// 《健身环大冒险》适配：gfx_window_handle() 用来判断游戏窗口是否在前台，
// 保证 F6/F7/F9 校准热键只在游戏窗口聚焦时生效（避免在桌面/其它程序里误触发）。
// 该头文件本身包含 windows.h，所以必须放在上面的 Windows 头之后。
#include "input_win.h"

#define JOYCON_VID 0x057Eu
#define JOYCON_L_PID 0x2006u
#define JOYCON_R_PID 0x2007u

// Ring-Con 原始压力值在 0x30 报告里的字节偏移（小端有符号 16 位）。
//
// 依据（三处独立实现互相印证）：
//   1) 0x30 报告布局：IMU 数据从 byte 13 开始，共 3 帧 × 12 字节；第三帧从
//      13 + 24 = 37 开始，帧内 accel 依次是 X(0..1)、Y(2..3)、Z(4..5)；
//      插上 Ring-Con 后，第三帧的 accel Y 被替换成压力值。
//      因此压力值 = 第三帧 byte 2..3 = 报告 byte 39..40（低字节在前）。
//   2) Yamakaky/joy 的 joycon-sys `raw_ringcon()` 明确返回
//      `u16::from_le_bytes([frame[2], frame[3]])`，即第三帧的第二个 s16。
//   3) yuzu 的 InputReportActive 里 ring_input 位于 0x27（39），同样是 16 位小端。
// 用户最初给出的 38..39 少算了一个字节（把振动字节也算进了 IMU 帧）；
// 首帧日志仍会同时打印 38 与 39 两组候选值，方便现场复核。
#define RINGCON_FORCE_OFFSET 39u

// ---- 《健身环大冒险》实机修复：固定标准行程（2026-12-02 实机反馈） -------------------
//
// 实机确认“推压 Ring-Con 一开始有效、之后越来越没反应”的物理根因：
//   旧实现把“历史上见过的最大/最小原始力值”当作量程两端（ring_min/ring_max 动态
//   扩张）。玩家只要用力挤压过一次（例如原始增量 5088），满格行程就被永久撑大；
//   之后正常力度的推压（约 +450）归一化后只剩 450/5088 ≈ 0.09，远低于游戏判定
//   阈值，表现就是“越玩越推不动”，只有重启（重新锁零点）才恢复。
// 新方案：行程完全固定，推压（正方向）与拉伸（负方向）各有一个默认满格增量；
// 任何一次正常推压都能稳定到达 1.0，不再被历史峰值影响。两个值可以通过环境变量或
// xc3.ini 覆盖（cfg_get 会先查环境变量，再查 xc3.ini）：
//   XC3_RINGCON_SQUEEZE_RANGE = 推压满格行程（相对静止零点的原始力值增量）
//   XC3_RINGCON_PULL_RANGE    = 拉伸满格行程（相对静止零点的原始力值增量）
// 另外提供 F6/F7/F9 三个实时校准热键（见下方热键说明与 ringcon_hotkeys_poll）。
//
// 2026-12-02 第二次实机标定（用户反馈“稍微动一下就判定为推压/拉开，强度直接满”）：
//   旧默认 320 / 650 明显太小。Ringcon-Driver（ringrunnermg/Ringcon-Driver，读取
//   同一个 Ring-Con 压力字段的高字节）给出的中性带是 0x08..0x0B、重推 >= 0x11、
//   重拉 <= 0x03；换算回本驱动的 16 位原始值（idle≈2864）约等于 +1500 / -1800。
//   现在默认改为 squeeze 1500 / pull 1800：轻碰只有 10~30%，正常推压/拉开
//   60~100% 才满格。仍可用 XC3_RINGCON_SQUEEZE_RANGE / XC3_RINGCON_PULL_RANGE
//   或 F7/F9 按个人力度重新标定。
#define RINGCON_SQUEEZE_RANGE_DEFAULT 1500
#define RINGCON_PULL_RANGE_DEFAULT    1800
#define RINGCON_RANGE_MIN             50     // 允许的最小行程（防止误校准把量程设成 0）
#define RINGCON_RANGE_MAX             8000   // 允许的最大行程（原始 s16 力值的合理上限）

// ---- Ring-Con 实时校准 / 冷重连热键（仅游戏窗口聚焦时生效；上升沿触发一次） ----
//
// 热键冲突核查（Grep 全 runtime，排除 third_party）：
//   F1  = 游戏内菜单开关（runtime/ui/menu_win.cpp）
//   F5  = 未占用：input_map.c 的 DEFAULT_KEYS 没有绑定，也没有其它宿主功能使用；
//         input_win.c / input_sdl.c 里的 KEY_F5 只是“可重映射键位”的编号。
//   F8  = 飞行记录热键（runtime/input_win.c 的 input_flight_key），不能用；
//   F10 = 性能图层切换（runtime/ui/menu_win.cpp）
//   F11 = 全屏切换（runtime/gfx_window_win.c）
//   F6/F7/F9 = 默认键位表（runtime/input_map.c 的 DEFAULT_KEYS）里没有任何绑定，
//              也没有其它宿主功能使用 —— 因此选作 Ring-Con 校准热键，绝不与现有
//              快捷键冲突。F2-F4/F12 虽然默认也未绑定，但保留给玩家自定义键位。
// 说明：input_win.c 的 key_vk 里出现 F5/F6/F7/F9 只是因为它们可以作为“可重映射
// 键位”出现在键位表里，并不代表有默认游戏绑定或宿主快捷键。
#define RINGCON_HK_RECONNECT   VK_F5   // 一键冷重连：关闭左右 HID 句柄并重新初始化 MCU
#define RINGCON_HK_IDLE_ZERO   VK_F6   // 一键静止归零：把当前力值设为新的 idle
#define RINGCON_HK_SQUEEZE_CAL VK_F7   // 一键推压满格标定：2 秒内采集最大增量
#define RINGCON_HK_RESET       VK_F9   // 重置校准：idle 重新 2 帧自动锁定，行程恢复默认

// 推压满格标定窗口：按 F7 后 2 秒内采集“相对静止零点的最大增量”。
#define RINGCON_CAL_PEAK_NS  2000000000ull
#define RINGCON_CAL_MIN_RISE 150   // 增量低于该值视为“没有真正推压”，不采用

// 《健身环大冒险》适配：Ring-Con 外部总线假死看门狗（2026-12-02 实机日志 xc3.2）。
// 实机现象：刚唤醒休眠的蓝牙 Joy-Con 时，外部总线 MCU 偶尔会反复重连握手或直接
// 假死；此时右手柄的 0x30 报告仍在 60 Hz 到来，但压力字段冻结在同一个整数（或 0）。
// 真实 Ring-Con 即使平放静止，应变片 ADC 每秒也会有 ±1..4 的自然热噪声跳动，
// 因此“连续 120 帧一比特未变”可以作为外部轮询断流的可靠判据。
// 触发后作废零点并重新执行 MCU 外部总线初始化（0x22 -> 0x21 -> 0x59 -> 0x5C -> 0x5A），
// 重新握手最多每 RINGCON_REINIT_COOLDOWN_NS（3 秒）一次，避免持续假死时刷屏/刷握手。
#define RINGCON_FROZEN_FRAMES       120              // 60 Hz 下约 2 秒
#define RINGCON_REINIT_COOLDOWN_NS  3000000000ull    // 自动重初始化限流：3 秒
#define RINGCON_FORCE_STALE_NS     1000000000ull    // 超过 1 秒无有效压力样本，禁止读数/归零
#define RINGCON_REPORT_STALL_NS    2000000000ull    // 超过 2 秒无压力报告，触发总线重初始化
#define RINGCON_IR_WAIT_RIGHT_TIMEOUT_NS 30000000000ull // 等待右 Joy-Con 最多 30 秒，避免游戏无限等相机

// 《健身环大冒险》适配：Ring-Con 静止零点（idle）的锁定窗口（2026-12-02 实机反馈）。
// 实机多份日志测得物理 Ring-Con 的静止零点稳定在 2788..2868 左右。
// 2026-12-02 第二次调整：旧窗口 2100..3400 + 2 帧会把“玩家正在推压/拉伸时的值”
// 误锁成零点（多见于安装后第一次启动：玩家正握着/按着健身环）。零点锁低以后，
// 松手静止时的 2860 会被当成“满格推压”，标题界面一直显示强度 100、进度不涨，
// 只能重启才恢复。现在要求连续 4 帧（约 66 ms）都在 2650..3000 的静止窗口内、
// 极差 < 100：明显推压（>3000）或拉伸（<2650）期间不会锁零点；手持微颤仍能
// 在几十毫秒内锁定，不影响“秒连、秒推压”。
#define RINGCON_IDLE_LOCK_FRAMES 4
#define RINGCON_IDLE_MIN 2650
#define RINGCON_IDLE_MAX 3000
#define RINGCON_IDLE_SPREAD 100

// 摇杆死区：与 runtime/input.c 的 STICK_DEAD 一致，避免原装摇杆回中抖动。
#define RINGCON_STICK_DEAD 2500

// HID 报告缓冲区大小与最小接收长度（《健身环大冒险》适配）。
// 原装 Joy-Con 的 0x30 输入报告与 0x01 输出报告都是 49 字节；蓝牙 bthhid 驱动
// 报告的 Input/OutputReportByteLength 可能不同。这里统一预留 512 字节缓冲区，
// 实际读写长度在打开设备时按 HidP_GetCaps 的值设置：
//   - 接收长度至少 64 字节（ReadFile 允许缓冲区大于实际报告，返回真实字节数）；
//   - 发送长度严格取 caps.OutputReportByteLength（bthhid 会校验），未使用的尾部
//     由 send_sub_n 的 memset 补 0。
#define JOYCON_HID_BUF_MAX 512u
#define JOYCON_HID_MIN_LEN 64u

// ---- 《健身环大冒险》适配：红外相机 / TeraPlugin（心率） --------------------------------
//
// 右侧 Joy-Con 的 IR 相机在蓝牙 HID 上使用输入报告 0x31（362 字节）：
//   [0]=0x31；[1..48] 与 0x30 相同的按键/摇杆/六轴布局（yuzu 的 ReadNfcIRMode
//   明确按 active mode 解析）；[49]=MCU 数据类型（0x01 状态 / 0x03 数据片）；
//   数据片号在 [52]；300 字节插件数据从 [59] 开始。
//
// TeraPlugin 处理器在台架侧（ipc_irs.c）表现为共享内存里的 300 字节状态 Lifo。
// 相机在 MCU IR mode 0x08/0x09/0x0A（Silhouette / TeraImage / 两者）下直接输出
// jaimev2 ROK 包，本驱动只负责把每个 300 字节片原样转发，不做任何解码或伪造。
#define RINGCON_IR_FRAG_BYTES 300u
#define RINGCON_IR_MAX_FRAGS  8u                       // 最多 8 片（插件包通常只用 1 片）
#define RINGCON_IR_FRAG_LIMIT (RINGCON_IR_FRAG_BYTES * RINGCON_IR_MAX_FRAGS)
#define RINGCON_IR_MCU_MAJOR 0x0005u                   // 回退值：与 yuzu/jctool 相同的 5.24 要求
#define RINGCON_IR_MCU_MINOR 0x0018u
// 注意：游戏提供的版本号是“数值”（SDK RunHandAnalysis = 8 / 27），
// ConfigureIR 线上写的是版本号 << 8（0x0800 / 0x1b00），见 ir_mcu_version_wire()。
#define RINGCON_IR_ACK_TIMEOUT_NS 400000000ull         // 单条 MCU 命令回复窗口
#define RINGCON_IR_MODE_TIMEOUT_NS 2000000000ull       // 等待 MCU 进入 IR 模式（相机上电可能较慢）
// 相机插件可能只在检测到手时才输出数据片（用户需要时间把拇指放上去），
// 因此 3 秒没数据不能立刻判失败：5 秒打一次警告、20 秒仍无数据才回退。
#define RINGCON_IR_FRAG_WARN_NS 5000000000ull
#define RINGCON_IR_FRAG_STALL_NS 20000000000ull
// 当前分片数下连续 2.5 s 没有任何数据片：重发 ConfigureIR 换下一个分片数候选。
#define RINGCON_IR_FRAG_RETRY_NS 2500000000ull
// 相机在出 0x31 数据片、但连续 3 s 没有任何“全帧形状”包（游戏解码器唯一接受的
// 手形包）：说明当前模式/寄存器组合下插件没识别到手指，换下一个变体。
#define RINGCON_IR_SHAPE_RETRY_NS 2500000000ull

// 手部分析自适应变体。实机日志（2026-12）显示：相机在 mode 0x08 + 0x0009=7 下
// 以 ~67 Hz 持续输出 mode-1 包，但 jaimev2 包头里 HasFullFrameShape 一直是 0，
// 游戏因此停在 WaitingForUser。游戏解码器要求：HasNextHand=0、HasNextShape=0、
// HasFullFrameShape=1（见 main.i64 的 sub_7101566180/7101566390）。
// 下面按“最可疑的差异点”排序，每 3 s 没有手形包就换一个：
//   cam    : MCU IR 模式（8=Silhouette, 9=TeraImage, 10=SilhouetteTeraImage）
//   frags  : ConfigureIR 的 no_of_frags
//   res    : 寄存器 0x002E 分辨率（0x69=40x30, 0x64=80x60）
//   reg09  : 寄存器 0x0009（6=图像+手部分析, 7=仅手部分析）
//   c2     : 1 = 额外写 0x000C=2（更新手部分析缓冲）
//   exp/gain/leds/led_int: 0 / 0 / 0xFF / 0xFFFF 表示沿用环境变量默认值。
typedef struct {
    uint8_t cam, frags, res, reg09, c2;
    uint16_t exp;
    uint8_t gain, leds;
    uint16_t led_int;
} IrVariant;

static const IrVariant k_ir_variants[] = {
    // 1) 手部分析缓冲更新（0x0006=0 + 0x000C=2）——冻结包最可疑的原因
    {0x08, 0x03, 0x69, 7, 1, 0, 0, 0xFF, 0xFFFF},
    // 2) “图像 + 手部分析数据”（0x0009=6）——插件可能需要图像通路才会输出手形
    {0x08, 0x03, 0x69, 6, 0, 0, 0, 0xFF, 0xFFFF},
    {0x08, 0x03, 0x69, 6, 1, 0, 0, 0xFF, 0xFFFF},
    // 3) 图像太暗：最大数字增益 / 600 us 曝光
    {0x08, 0x03, 0x69, 7, 1, 0, 0x0F, 0xFF, 0xFFFF},
    {0x08, 0x03, 0x69, 7, 1, 0x4920, 0, 0xFF, 0xFFFF},
    // 4) 图像过曝：128 us
    {0x08, 0x03, 0x69, 7, 1, 0x0FA0, 0, 0xFF, 0xFFFF},
    // 5) 分辨率（寄存器 0x002E；不改 ConfigureIR 分片数）
    {0x08, 0x03, 0x64, 7, 1, 0, 0, 0xFF, 0xFFFF},
    {0x08, 0x03, 0x50, 7, 1, 0, 0, 0xFF, 0xFFFF},
    // 6) LED 组（近距离只用 Near/Wide）与频闪（bit7；同时关闭外部光滤波）
    {0x08, 0x03, 0x69, 7, 1, 0, 0, 0x10, 0x0F10},
    {0x08, 0x03, 0x69, 7, 1, 0, 0, 0x80, 0x0F10},
};
#define RINGCON_IR_VARIANTS (sizeof k_ir_variants / sizeof k_ir_variants[0])

// 2π：motion_feed 要 rad/s，而 Joy-Con 解算出来的是 revolutions/s。
#define RINGCON_TWO_PI 6.283185307179586476925286766559

// ---- 六轴静止零偏自适应校准（《健身环大冒险》绑腿静立标定的关键） ----
//
// 原装 Joy-Con 的陀螺仪即使完全静止也有约 0.002..0.006 rev/s 的零偏。MotionFusion
// 会把它逐帧积分进 angle，方向矩阵 dir 也会绕重力轴缓慢偏航（实测站立约 100 s 后
// dir.diag 从 1.0 漂到 0.49、angle 累计到 0.4 rev）。游戏的“静立标定”页面用
// SixAxisSensorState 的 accel/gyro/dir 做静默判定，这段漂移会让页面误以为腿还在动。
//
// 处理办法（左右手柄各自独立）：
//   1) 静止判定：| |acc|-1g | < 0.20g（不是失重/甩动），相邻报告 |dAcc| < 0.015g，
//      且三轴原始 |gyro| < 0.025 rev/s；
//   2) 零偏估计：静止时 gyro_bias[i] += alpha*(gyro[i]-gyro_bias[i])；初始收敛用
//      alpha=0.10，收敛后用 0.02（约 1 s 时间常数）持续跟踪温漂；
//   3) 去偏 + 静止噪声底：交给 motion_feed 之前减去 gyro_bias；三轴残余都小于
//      0.008 rev/s（确实静止）时输出 ±0.010 rev/s 的零均值噪声底，而不是精确 0
//      （原因见下方 RINGCON_GYRO_NOISE_RPS 的说明）；
//   4) 首次收敛时对该侧重置一次 MotionFusion：angle 从 0 重新积分、dir 按当前重力
//      重新对齐，把启动阶段累积的漂移清零（之后不再重复重启）。
#define RINGCON_GYRO_REST_RPS 0.025f    // 静止判定的原始角速度上限（rev/s）
#define RINGCON_GYRO_DEAD_RPS 0.008f    // 去偏后的死区（rev/s）
#define RINGCON_ACC_REST_DG 0.015f      // 静止判定的相邻加速度差上限（g）
#define RINGCON_ACC_REST_BAND 0.20f     // 静止判定的 | |acc|-1g | 上限（g）
#define RINGCON_GYRO_BIAS_SAMPLES 40    // 连续静止多少条报告后认为零偏收敛
// 《健身环大冒险》适配：静止时发布给游戏的陀螺仪噪声底（rev/s，约 3.6°/s）。
//
// 为什么需要它（IDA 9.5 反编译 main.i64 + 三份实机日志 2026-12-01 联合核对）：
// 安装指南“把左手 Joy-Con 固定在左大腿固定带上”页 = LegConSlow 的静立标定。
// 该页每帧要求游戏自己的运动量（sub_71000F2660：最近 30 帧 |Δgyro| 之和 ×4，
// docked 分支读记录体的 +0x18/+0x1C/+0x20）大于 5.0，满足才把进度 +1，
// 满 300 帧（约 5 s）才通过。真实 Joy-Con 静止时陀螺仪自带 0.002~0.01 rev/s
// 的传感器噪声，而我们的“去偏 + 死区”把它清成了精确 0，于是该指标恒为 0：
//   - 第 1 份日志（xc3.2，垂直启动）：原始噪声偶尔超过死区，指标非 0，自动通过；
//   - 第 2/3 份日志（xc3.1 / xc3，水平启动后再竖直绑腿）：陀螺仪几乎全是 0，
//     扫描号/加速度都正常但页面永远不推进。
// 这里在“确实静止”时输出 ±RINGCON_GYRO_NOISE_RPS 的确定性伪随机抖动（均值 0），
// 复现真实传感器噪声；运动时仍使用去偏后的真实角速度。
#define RINGCON_GYRO_NOISE_RPS 0.010f

// 每 0x30 报告解析一次六轴，但只在有报告时更新融合；60 Hz 足够游戏使用。

typedef struct {
    int side;                       // RINGCON_SIDE_LEFT / RIGHT
    HANDLE h;                       // CreateFileW 打开的 HID 句柄
    HANDLE read_ev, write_ev;       // overlapped 读写事件
    uint16_t in_len, out_len;       // HID 报告的字节长度（含 Report ID）
    uint8_t counter;                // 子命令包计数器（低 4 位循环）
    // 《健身环大冒险》适配：HD 震动上报状态（只由该手柄自己的设备线程访问）。
    //   rumble_last_gen  ：上一次发送的震动代次（游戏每次更新震动都会 +1）；
    //   rumble_last_ns   ：上一次发送录音报告的时间（限制到 60 Hz 左右）；
    //   rumble_sent_active：1 = 电机正在震动，到期后必须补发一次中性波形让它停下。
    uint32_t rumble_last_gen;
    uint64_t rumble_last_ns;
    int rumble_sent_active;
    uint8_t in_buf[JOYCON_HID_BUF_MAX], out_buf[JOYCON_HID_BUF_MAX];   // 512 字节：>= 64，且容得下 bthhid 报告的较大长度
    DWORD last_error;               // 最近一次失败的 GetLastError（诊断日志用）
    int logged_first_report;
    int logged_imu;                 // 每侧第一次 0x30 报告时打印原始/换算后的六轴（诊断）
    uint64_t next_log_ns;           // 周期性诊断日志的时间点
    uint64_t next_button_log_ns;    // 按键“按下沿”诊断日志的时间点（确认 UI 输入是否到达游戏）

    // 六轴静止零偏自适应校准（只由该手柄自己的设备线程访问，不需要加锁）。
    //   gyro_bias      ：学习到的静态零偏，单位 rev/s（与 gyro_value 的输出一致）；
    //   last_acc       ：上一条 0x30 报告的加速度（g），用来算相邻样本差 |dAcc|；
    //   gyro_static_run：连续满足静止条件的报告数；
    //   gyro_bias_ready：1 = 零偏已收敛，可以放心去偏、并重置一次姿态融合。
    double gyro_bias[3];
    double last_acc[3];    // 用 double：与 feed_motion 里的 acc[3] 同类型，可直接 memcpy
    int have_last_acc;
    int gyro_static_run;
    int gyro_bias_ready;

    // 摇杆 SPI 校准：center 是 0..4095 的中心，min/max 是“向下/向上的有效行程”。
    uint16_t stick_center[2], stick_min[2], stick_max[2];

    // IMU SPI 校准（s16 原始单位，与 Joy-Con SPI 0x6020/0x8028 一致）。
    int16_t acc_off[3], acc_scale[3];
    int16_t gyro_off[3], gyro_scale[3];

    int ring_enabled;               // 右手柄：Ring-Con 外部设备轮询已成功配置
    uint64_t ring_poll_started_ns;   // 最近一次成功配置的起点，覆盖从未收到首帧压力的停流情况
    uint64_t next_ring_try_ns;      // 还没检测到 Ring-Con 时的下一次重试时间

    // 《健身环大冒险》适配：Ring-Con MCU 会话状态（详见 ring_setup 的说明）。
    //   mcu_ready     ：0x22/0x21 已经成功；之后的重试只查询 0x59，不再反复复位 MCU；
    //   ring_fail_run ：连续多少轮 ring_setup 没找到设备（达到 6 轮后重新初始化 MCU）；
    //   noise_seed    ：静止噪声底的伪随机种子（每侧独立，重连时重新播种）；
    //   noise_logged  ：噪声底日志只打印一次；
    //   other_reply_logs：等待目标子命令回复期间收到的“其它 0x21 echo”诊断次数。
    int mcu_ready;
    int ring_fail_run;
    // 设备线程私有：累计完整握手失败（不仅是 0x59），用于滑轨拔插后的冷重连兜底。
    // seen_active 与冷却截止时间跨 HID 会话保留：从未接过环时不自动关闭手柄，
    // 而环一直未插回时，自动冷重连最多每 30 秒一次，避免频繁中断按键/六轴。
    int ring_seen_active;
    int ring_setup_failures;
    // 握手虽成功、压力却连续冻结的恢复次数；真正收到变化样本才清零。
    // 这样“永远为 0、永远锁不了零点”也能升级为右侧冷重连。
    int ring_stall_recoveries;
    uint64_t ring_cold_retry_ns;
    uint64_t noise_seed;
    int noise_logged;
    int other_reply_logs;

    // 《健身环大冒险》适配：F5/F6/F7/F9 热键的上升沿状态（只有该手柄自己的
    // 设备线程访问，不需要加锁）。prev 保存上一帧“按住”状态，用于只在按下瞬间
    // 触发一次，按住不放不会反复校准/重连。
    int hk_reconnect_prev, hk_idle_prev, hk_squeeze_prev, hk_reset_prev;
    // F5 冷重连的全局序号在本设备线程里“已处理到”的值（见 g_reconnect_seq）。
    // 左右两个线程各自保存一份，互不干扰。
    uint32_t reconnect_seen;
    // 外部总线假死看门狗：handle_report（右手柄线程）在锁内置 1，device_thread
    // 在安全点读取并执行 ring_setup。两者始终是同一个线程，不需要原子操作。
    int ring_watchdog_reinit;

    // ---- 《健身环大冒险》适配：红外相机会话（只有右手柄设备线程访问这些字段） ----
    int ir_comm;                    // 1 = 已切到 0x31/IR 模式，0x31 数据片需要 ACK
    int ir_session;                 // 1 = 红外会话已建立（MCU 在 IR 模式，正在收 0x31）
    uint32_t ir_request_seq;         // 本次初始化绑定的 IR 请求序号，防止取消/切换后沿用旧配置
    int ir_stream_ready;            // 1 = 寄存器配置完成，0x31 数据片可以转发给游戏
    unsigned ir_host_mode;          // 游戏请求的 TeraPlugin 模式（5/6/7/0xA）
    unsigned ir_cam_mode;           // 实际下发的 MCU IR 模式（8/9/10）
    unsigned ir_frag_total;         // 每个数据 blob 的最后一片索引（0 起）
    // 游戏在 cmd 310 配置里要求的 IR MCU 版本（SDK RunHandAnalysis 固定 8.27）。
    // ConfigureIR 会把它原样写给相机；固件据此判断是否具备所需功能。
    unsigned ir_mcu_major, ir_mcu_minor;
    // 红外寄存器配置（ConfigureIR 之后可能因“无数据/无手形包”重配，寄存器要重写，
    // 因此把这些值从 ir_start_session 的局部变量提升为会话状态）。
    unsigned ir_res, ir_exp, ir_leds, ir_led_int, ir_gain, ir_exf, ir_denoise;
    // 环境变量给的初始值；自适应变体只改 ir_*，这些默认值用来做“变体没指定时”的回退。
    unsigned ir_res_default, ir_exp_default, ir_leds_default, ir_led_int_default, ir_gain_default;
    unsigned ir_exf_default;
    // 手部分析相关寄存器：0x0009 的取值（5=普通图像, 6=图像+手部分析, 7=仅手部分析），
    // 以及是否额外写 0x000C=2（“更新手部分析缓冲”）。这两个是实机最可疑的差异点。
    unsigned ir_reg09;
    int ir_ha_buf;
    unsigned ir_ha_thresh;          // 寄存器 0x0020 手部分析阈值（默认 0x10）
    // 自适应变体搜索：当前配置能收到 0x31 数据片，但一个“全帧形状”包都没有时，
    // 说明相机没把手/手指识别出来；依次尝试不同的模式/分辨率/寄存器/曝光组合。
    // 一旦收到游戏解码器需要的手形包，就锁定当前配置，不再打扰测量。
    uint32_t ir_variant_tries;      // 已尝试的变体次数（循环使用变体表，直到出现手形包）
    int ir_config_locked;
    int ir_soft_variants;           // 1 = 启用运行中 live 写寄存器的变体循环（XC3_IR_SOFTVARIANTS）
    uint32_t ir_shape_packets;      // 满足游戏解码条件（无 hand/shape、有 full frame shape）的包数
    uint32_t ir_blobs_since_switch; // 本次变体切换后转发的包数（至少收一批再判断）
    // 最近一个 mode-1 插件包的解码头（jaimev2：2 bit 模式 + 18 bit 强度 + 3 bit 标志）。
    unsigned ir_last_mode, ir_last_has_hand, ir_last_has_shape, ir_last_has_ffs;
    unsigned ir_last_intensity;     // SDK 公式解码出的强度（诊断/曝光判据）
    uint32_t ir_last_hash;          // 300 字节载荷的 FNV-1a，用来判断图像是否在变化
    unsigned ir_last_payload_nonzero; // 载荷里非零字节数（判断是否真的带图像/形状）
    unsigned ir_last_payload_max;     // 载荷最大字节值
    // 分片数候选序列（默认 3 / 0 / 0x0F）：仅用于会话初始化时找相机能接受的配置。
    uint8_t ir_frag_cand[3];
    uint8_t ir_frag_ncand;
    // 相机模式候选（目标手部分析模式 / 0x09 纯 Tera 图像 / 0x0A 两者 /
    // 0x07 图像传输诊断）：仅用于会话初始化时的 ConfigureIR 回退。
    uint8_t ir_cam_cand[4];
    uint8_t ir_cam_ncand;
    unsigned ir_last_frag;          // 上一次 ACK 的片号（诊断）
    uint32_t ir_blobs;              // 已转发的插件包数量
    uint32_t ir_frag_errors;        // 片号不连续/短报告次数
    uint32_t ir_packet_modes[4];    // 插件包模式位统计（bit0*2+bit1，0..3）
    // 诊断：0x31 报告类型统计。type=0x01 是 MCU 状态，0x03 是数据片，
    // 0xFF（及其它）是“暂时没有数据”的空报告。实机日志里初始化后曾看到
    // 连续 0xFF 报告，因此这里持续计数，用来区分“相机完全静默”和
    // “相机在回空报告但插件不产出数据”。
    uint32_t ir_stat_reports;       // type=0x01 的 MCU 状态报告数
    uint32_t ir_empty_reports;      // type!=0x01/0x03 的空/其它报告数
    // 传输探针：用 ImageTransfer(0x07) 的 jctool/yuzu 已验证配置测试
    // MCU->HID 数据片/ACK 链路。探针期间只计数，不向游戏转发。
    int ir_probe_active;
    uint32_t ir_probe_frags;        // 探针期间收到的 0x03 数据片数
    uint64_t ir_last_empty_ack_ns;  // 最近一次为空报告补发 ACK 的时间
    uint64_t ir_session_ns;         // 会话开始时间
    uint64_t ir_last_frag_ns;       // 最近一次收到 0x31 数据片的时间（变体切换时重置）
    uint64_t ir_last_data_ns;       // 真正收到数据片的最后时间（变体切换不重置，用于 20 s 判死）
    uint64_t ir_last_req_ns;        // 最近一次发送“请求数据片”ACK 的时间
    uint64_t ir_last_reconfig_ns;   // 最近一次自适应重配的时间（流着但无可接受包时也重配）
    uint64_t ir_next_buf_req_ns;    // 下一次补发“更新手部分析缓冲”命令的时间
    uint32_t ir_buf_reqs;           // 已补发的缓冲刷新命令数（诊断）
    uint64_t ir_next_log_ns;        // 会话内低频统计日志的下一时间点
    uint64_t ir_next_warn_ns;       // “暂无数据片”警告的下一时间点
    int ir_ack_write_logs;          // 数据片 ACK 写失败的前几次诊断计数
    int ir_req_logs;                // 重发首片请求的前几次诊断计数
    int ir_other_type_logs;         // 非 0x03 数据片类型的前几次诊断日志计数
    int ir_reply_logs;              // 初始化阶段 0x21 回复字节的前几次诊断日志计数
    int ir_hdr_logs;                // 数据片头部统计（亮度/白像素/环境光）日志计数
} JoyDev;

// 红外会话的跨线程请求/状态（ipc_irs 服务线程登记请求，右手柄线程执行）。
// 只用原子读写，不需要 g_lock：这些值都是单个 32 位字，且没有复合不变量。
static volatile int32_t g_ir_want;          // 1 = 请求进入红外数据流
static volatile uint32_t g_ir_request_seq;  // 每次开始/取消都递增，拒绝过期初始化结果
static PlatMutex g_ir_request_lock = PLAT_MUTEX_INIT; // 串行化新请求与旧会话失败提交
static uint64_t g_ir_wait_right_deadline_ns; // 请求排队等右 Joy-Con 的截止时间，受 g_ir_request_lock 保护
static volatile int32_t g_ir_right_connected; // 右侧 Joy-Con 是否在线（publish_* 维护）
static volatile int32_t g_ir_state;         // 0=idle 1=setup 2=stream 3=failed
static volatile int32_t g_ir_host_mode;     // 游戏请求的 TeraPlugin 模式
static volatile int32_t g_ir_cam_mode;      // 实际 MCU IR 模式
static volatile uint32_t g_ir_mcu_major;    // 游戏要求的 IR MCU 主版本（默认 8）
static volatile uint32_t g_ir_mcu_minor;    // 游戏要求的 IR MCU 次版本（默认 27）
static volatile uint32_t g_ir_blobs;        // 已转发插件包数量
static volatile uint32_t g_ir_frag_errors;  // 数据片错误数

// 一侧的最新输入快照，受 g_lock 保护。
typedef struct {
    int connected;
    uint64_t buttons;
    int32_t stick_x, stick_y;
    int ring_valid;                 // 右手柄：Ring-Con 零点已确认，可以发布力度
    int ring_ready;                 // 右手柄：Ring-Con 轮询配置成功
    int16_t ring_raw;               // 最近一次原始压力值
    uint64_t ring_sample_ns;         // 最近一次真实压力样本时间，用于拒绝陈旧读数/F6 归零
    int16_t ring_idle;              // 稳定静止窗口的均值（归一化零点）
    // 《健身环大冒险》适配：固定标准行程（归一化的分母），不再是历史峰值的 min/max。
    //   squeeze_range：推压（force > idle）从 0 到满格所需的原始增量，默认 1500；
    //   pull_range   ：拉伸（force < idle）从 0 到满格所需的原始增量，默认 1800。
    // 0 表示尚未初始化（例如刚重连），读取时回退到环境变量/默认值。
    int32_t squeeze_range, pull_range;
    // F7 推压满格标定窗口（2 秒）：active=1 时每个样本更新 rise（相对 idle 的正增量），
    // 截止时间到后取窗口内最大值作为新的 squeeze_range（至少 RINGCON_CAL_MIN_RISE）。
    int ring_calpeak_active;
    uint64_t ring_calpeak_deadline_ns;   // 标定窗口的绝对截止时间（kern_now_ns）
    int ring_calpeak_rise;               // 窗口内见过的最大正增量
    int ring_raw_seen;                   // 至少收到过一帧真实 Ring-Con 压力值（热键前提）
    // 《健身环大冒险》适配：外部总线假死看门狗的逐帧状态（受 g_lock 保护）。
    //   ring_frozen_run    ：连续多少帧原始 force 与上一帧一比特不差；
    //   ring_frozen_last   ：上一帧的原始 force；
    //   ring_reinit_last_ns：上一次自动重初始化的时间（3 秒限流）。
    int ring_frozen_run;
    int16_t ring_frozen_last;
    uint64_t ring_reinit_last_ns;
    // 《健身环大冒险》适配：idle 零点防误锁。旧实现把“第一帧压力值”直接当零点，如果玩家
    // 在第一次采样时正握着/推着健身环，零点就被锁到了施力值上，之后游戏的推压方向/幅度
    // 全部错位（实机表现：首次启动推压无反应，重启后玩家手松开了就正常）。
    // 现在要求连续 RINGCON_IDLE_LOCK_FRAMES（4）帧原始值都落在 RINGCON_IDLE_MIN..MAX 的
    // 合理静止区间且极差 < RINGCON_IDLE_SPREAD，取均值锁零点；实机静止零点约
    // 2788..2868，手持微颤也能在约 66 ms 内锁定，不会错过“推压进入 3D 主菜单”的输入窗口。
    int16_t ring_cal[RINGCON_IDLE_LOCK_FRAMES];   // 最近 4 帧候选原始值（环形缓冲）
    int ring_cal_n;                 // 已收集帧数（0..RINGCON_IDLE_LOCK_FRAMES）
    int ring_cal_pos;               // 下一次写入位置
    int ring_cal_logs;              // “尚未锁定”诊断日志次数（限流）
    uint32_t reports;               // 收到的 0x30 报告数（诊断）
    // 《健身环大冒险》适配：HD 震动（Joy-Con 的 0x10 输出报告）。
    //   rumble_blk        ：该侧当前要发送的 4 字节 HD 震动块（编码后的两个频带）；
    //   rumble_until_ns   ：震动截止时间（游戏每帧刷新，停止发送后 250 ms 到期）；
    //   rumble_active     ：1 = 正在震动，0 = 应发送中性波形；
    //   rumble_gen        ：每次更新 +1，设备线程据此立即发送新值。
    uint8_t rumble_blk[4];
    uint64_t rumble_until_ns;
    int rumble_active;
    uint32_t rumble_gen;
} SideState;

static PlatMutex g_lock = PLAT_MUTEX_INIT;
static SideState g_side[2];

// 每侧独立的姿态融合器：左手柄（腿部）和右手柄（Ring-Con）的朝向不能混在一起，
// 否则抬腿/挤压的六轴会互相污染。
static MotionFusion *g_motion[2];

// 连接状态日志只打印状态跃迁，避免每次热插拔重试刷屏。
static volatile int32_t g_logged_pair, g_logged_pair_ring;

// 《健身环大冒险》适配：F5 冷重连请求序号。右手柄线程检测到热键后 +1；左右两个
// 设备线程各自与自己的 reconnect_seen 比较，命中后关闭自己的 HID 句柄并立即重新
// 枚举/打开。用“全局序号 + 各线程自行关闭”的方式，而不是从一个线程直接关闭另一个
// 线程的句柄：OVERLAPPED 结构的读写仍在对方线程栈上，跨线程 CloseHandle 容易与
// 未完成的 ReadFile 竞争。
static volatile int32_t g_reconnect_seq;

static const char *side_name(int side) { return side == RINGCON_SIDE_LEFT ? "Left" : "Right"; }
static uint16_t side_pid(int side) { return side == RINGCON_SIDE_LEFT ? JOYCON_L_PID : JOYCON_R_PID; }

// 本设备线程是否还有未处理的 F5 冷重连请求。
// send_sub_n / pump_reports 在等待窗口里也检查它：正在进行的 MCU 握手可以尽快退出，
// 不必等完最长 42 次 × 400 ms 的 0x59 重试周期，玩家按下 F5 后能立刻重连。
static int ringcon_reconnect_pending(const JoyDev *d) {
    return (uint32_t)__atomic_load_n(&g_reconnect_seq, __ATOMIC_ACQUIRE) != d->reconnect_seen;
}

// ---- 《健身环大冒险》固定行程配置 ----------------------------------------------------
// 进程级默认行程：启动时从 cfg_get 读取一次（环境变量优先，其次 xc3.ini），
// 之后作为“未单独校准”时的回退值与 F9 重置的目标值。
static int g_default_squeeze = RINGCON_SQUEEZE_RANGE_DEFAULT;
static int g_default_pull = RINGCON_PULL_RANGE_DEFAULT;
static int g_sensitivity = 1000;             // 千分比；1000 表示默认灵敏度 100%
static volatile int32_t g_defaults_loaded;   // 保证只读取/打印一次
static volatile int32_t g_hotkey_hint_logged; // 首次连接成功时只打印一次热键提示

// 解析一个行程环境变量。返回合法的原始力值增量；未设置/解析失败/超出合理范围时
// 打印警告并回退到默认值，避免手滑把量程设成 0 或负数导致归一化异常。
static int ringcon_range_env(const char *name, int def) {
    const char *s = cfg_get(name);
    if (!s || !*s) return def;
    char *end = NULL;
    long v = strtol(s, &end, 10);
    if (end == s || *end || v < RINGCON_RANGE_MIN || v > RINGCON_RANGE_MAX) {
        rt_log("[HLE_WARN] ringcon-hid: %s=%s is not an integer in %d..%d; using default %d",
               name, s, RINGCON_RANGE_MIN, RINGCON_RANGE_MAX, def);
        return def;
    }
    return (int)v;
}

// 读取固定行程配置（只在启动时执行一次）。日志里会打印最终生效的两个行程，
// 实机上可以直接核对是不是 1500 / 1800 或玩家自定义的值。
static void ringcon_defaults_load(void) {
    if (plat_xchg32(&g_defaults_loaded, 1)) return;
    g_default_squeeze = ringcon_range_env("XC3_RINGCON_SQUEEZE_RANGE", RINGCON_SQUEEZE_RANGE_DEFAULT);
    g_default_pull = ringcon_range_env("XC3_RINGCON_PULL_RANGE", RINGCON_PULL_RANGE_DEFAULT);
    g_sensitivity = ringcon_range_env("XC3_RINGCON_SENSITIVITY", 1000);
    if (g_sensitivity < 250) g_sensitivity = 250;
    if (g_sensitivity > 2000) g_sensitivity = 2000;
    rt_log("[HLE_INFO] ringcon-hid: Ring-Con fixed travel: squeeze +%d (push), pull -%d (stretch), sensitivity %d%% "
           "(override with XC3_RINGCON_SQUEEZE_RANGE / XC3_RINGCON_PULL_RANGE / XC3_RINGCON_SENSITIVITY)",
           g_default_squeeze, g_default_pull, g_sensitivity / 10);
}

// 首次检测到 Ring-Con 时打印最终绑定的（零冲突）热键提示。
// 只在游戏窗口位于前台时生效；F5/F6/F7/F9 均未被宿主菜单/全屏/飞行记录等快捷键占用。
static void ringcon_log_hotkey_hint(void) {
    if (plat_xchg32(&g_hotkey_hint_logged, 1)) return;
    rt_log("[HLE_INFO] ringcon-hid: Ring-Con hotkeys (only while the game window is focused): "
           "F5 = force a cold reconnect of both Joy-Cons and the Ring-Con MCU, "
           "F6 = take the current force as the idle zero, "
           "F7 = squeeze fully within 2 s to set the full-scale squeeze travel, "
           "F9 = reset calibration (idle re-locks automatically; travel %d/%d)",
           g_default_squeeze, g_default_pull);
}

// 读取“游戏窗口在前台时”某个虚拟键是否按住。
// GetForegroundWindow 与 gfx_window_handle 的比较与 input_win.c 的 input_flight_key 一致：
// 只有本程序窗口拥有焦点时热键才生效，避免玩家在桌面或其它程序里按 F6/F7/F9 误校准。
static int ringcon_hotkey_down(HWND w, int vk) {
    if (!w || w != GetForegroundWindow()) return 0;
    return (GetAsyncKeyState(vk) & 0x8000) != 0;   // bit 15：当前是否按下
}

// F5 与菜单按钮共用的请求入口：只广播序号，不从 UI/报告回调直接关闭设备句柄。
// 不在这里调用 start，避免设备初始化期间热键回调重复进入 plat_once。
static void ringcon_request_reconnect(void) {
    plat_add32(&g_reconnect_seq, 1);
    rt_log("[HLE_INFO] ringcon-hid: [menu/F5] manual Joy-Con + Ring-Con reconnect requested");
}

// 右设备线程可能在定义之前调用；调用时须持有 g_lock。
static int ringcon_calibrate_idle_locked(int16_t *idle_out);

// F5/F6/F7/F9 热键轮询：只在右手柄的设备线程里调用（handle_report 每收到一帧 0x30
// 报告调用一次，约 60 Hz），因此不需要额外的线程。
//
//   F5 一键强制冷重连：递增全局重连序号；左右两个设备线程在下一次循环安全检查点
//      关闭自己的 HID 句柄、清空会话/校准状态并立即重新枚举打开，完整重走
//      joy_init: 0x03 -> 0x40 -> SPI 校准 -> MCU 0x22/0x21 -> 0x59 -> 0x5C -> 0x5A，
//      零点随后由 2 帧自动锁定重新建立。用于唤醒休眠 Joy-Con 后 MCU 反复握手/假死、
//      F6 已无法恢复的场合（不必重启整个游戏）。只检测右手柄报告的热键是因为
//      Ring-Con/MCU 挂在右侧；若右手柄 HID 本身断开，设备线程本来就会每秒自动重连。
//   F6 一键静止归零：把当前原始力值立即设为新的静止零点 ring_idle，并强制
//      ring_valid = 1（跳过 2 帧自动锁定）。适合“连接瞬间手扶着健身环导致零点锁偏”
//      的场景：玩家松手后按一下 F6 即可立即纠正。
//   F7 一键推压满格标定：开启 2 秒峰值窗口，采集玩家接下来正常推压的相对增量，
//      窗口结束后取最大值（至少 150）作为新的 squeeze_range。玩家只要正常推压一次
//      就能让满格行程贴合自己的力度，不再依赖默认的 320。
//   F9 重置校准：零点重新进入 4 帧自动锁定流程，推压/拉伸行程恢复默认 1500/1800。
//
// 四个动作都是上升沿触发（按住不放只执行一次），日志打印在执行结果之后，
// 便于实机运行时通过最后一行日志确认热键确实被接收。
static void ringcon_hotkeys_poll(JoyDev *d) {
    if (!d || d->side != RINGCON_SIDE_RIGHT) return;   // 只由右手柄（Ring-Con）线程处理

    HWND w = gfx_window_handle();
    int k_rec = ringcon_hotkey_down(w, RINGCON_HK_RECONNECT);
    int k_idle = ringcon_hotkey_down(w, RINGCON_HK_IDLE_ZERO);
    int k_sq = ringcon_hotkey_down(w, RINGCON_HK_SQUEEZE_CAL);
    int k_rst = ringcon_hotkey_down(w, RINGCON_HK_RESET);
    int e_rec = k_rec && !d->hk_reconnect_prev;   // 上升沿：上一帧没按、这一帧按下
    int e_idle = k_idle && !d->hk_idle_prev;
    int e_sq = k_sq && !d->hk_squeeze_prev;
    int e_rst = k_rst && !d->hk_reset_prev;
    d->hk_reconnect_prev = k_rec;
    d->hk_idle_prev = k_idle;
    d->hk_squeeze_prev = k_sq;
    d->hk_reset_prev = k_rst;
    if (!e_rec && !e_idle && !e_sq && !e_rst) return;

    // F5 一键冷重连：这里只递增全局序号并打印触发日志；真正的关闭句柄与重新枚举
    // 由左右两个设备线程在各自的安全点完成（见 device_thread 的循环开头）。
    // 这样即使热键是在 ring_setup 的等待窗口里检测到的，也不会递归重入握手。
    if (e_rec) ringcon_request_reconnect();

    int warn_no_raw = 0;      // F6/F7：还没有收到过真实压力值
    int warn_no_idle = 0;     // F7：还没有静止零点
    int16_t idle_zero = 0;    // F6 执行后的新零点（日志用）
    int32_t reset_sq = 0, reset_pull = 0;   // F9 执行后的默认行程（日志用）
    const uint64_t now = kern_now_ns();

    plat_mutex_lock(&g_lock);
    SideState *st = &g_side[RINGCON_SIDE_RIGHT];
    if (e_idle && !ringcon_calibrate_idle_locked(&idle_zero)) warn_no_raw = 1;
    if (e_sq) {
        if (!st->ring_raw_seen)
            warn_no_raw = 1;
        else if (!st->ring_valid)
            warn_no_idle = 1;
        else {
            st->ring_calpeak_active = 1;
            st->ring_calpeak_deadline_ns = now + RINGCON_CAL_PEAK_NS;
            st->ring_calpeak_rise = 0;
        }
    }
    if (e_rst) {
        // 重新触发 2 帧自动锁定：invalid + 清空候选缓冲/计数。
        st->ring_valid = 0;
        st->ring_cal_n = 0;
        st->ring_cal_pos = 0;
        st->ring_cal_logs = 0;
        st->ring_calpeak_active = 0;
        st->squeeze_range = g_default_squeeze;
        st->pull_range = g_default_pull;
        reset_sq = st->squeeze_range;
        reset_pull = st->pull_range;
    }
    plat_mutex_unlock(&g_lock);

    if (e_idle) {
        if (warn_no_raw)
            rt_log("[HLE_WARN] ringcon-hid: F6 idle-zero ignored: no Ring-Con force sample has arrived yet "
                   "(is the Ring-Con attached and polling active?)");
        else
            rt_log("[HLE_INFO] ringcon-hid: [F6] calibrated idle zero = %d", (int)idle_zero);
    }
    if (e_sq) {
        if (warn_no_raw)
            rt_log("[HLE_WARN] ringcon-hid: F7 squeeze calibration ignored: no Ring-Con force sample has arrived yet");
        else if (warn_no_idle)
            rt_log("[HLE_WARN] ringcon-hid: F7 squeeze calibration needs an idle zero first; "
                   "release the ring and press F6, then press F7 again");
        else
            rt_log("[HLE_INFO] ringcon-hid: [F7] squeeze calibration started: squeeze the Ring-Con fully "
                   "within 2.0 s (need a rise of at least %d over idle)", RINGCON_CAL_MIN_RISE);
    }
    if (e_rst)
        rt_log("[HLE_INFO] ringcon-hid: [F9] reset Ring-Con calibration to defaults "
               "(idle re-locks from the next 2 quiet frames; squeeze=%d pull=%d)", (int)reset_sq,
               (int)reset_pull);
}

// 0x30 报告解析（定义在文件后面）。send_sub_n / pump_reports 在等待子命令回复、
// 等待 MCU 稳定的窗口里也要把收到的 0x30 按键/六轴/压力报告正常发布出去，
// 否则这些窗口里的输入会被整段丢弃（实机表现为吞键、力度冻结）。
static void handle_report(JoyDev *d, const uint8_t *buf, int n);

// 红外报告的统一入口（定义在 handle_report 之后）。初始化子命令的等待窗口里也会
// 收到 0x31 数据片，必须在这里 ACK/转发，否则 MCU 会因为没人确认而停止发送。
static void ir_note_report(JoyDev *d, const uint8_t *r, int n);

// 小端 s16 读取（报告缓冲区未对齐，不能用 *(int16_t*)）。
static int16_t rd16(const uint8_t *p) {
    return (int16_t)(uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

// ---- overlapped HID 读写 ---------------------------------------------------------------
// 返回实际字节数；0 = 超时（设备还在，只是暂时没有报告）；-1 = 设备错误/断开。
static int dev_read(JoyDev *d, uint8_t *buf, DWORD cap, DWORD timeout_ms) {
    OVERLAPPED ov;
    memset(&ov, 0, sizeof ov);
    ov.hEvent = d->read_ev;
    ResetEvent(d->read_ev);
    DWORD got = 0;
    if (!ReadFile(d->h, buf, cap, &got, &ov)) {
        DWORD e = GetLastError();
        if (e != ERROR_IO_PENDING) {
            d->last_error = e;
            return -1;
        }
        DWORD w = WaitForSingleObject(d->read_ev, timeout_ms);
        if (w == WAIT_TIMEOUT) {
            // 取消这次挂起的读。必须等内核真正完成这次 IO 后才 return：OVERLAPPED
            // 结构在调用者的栈上，若内核还引用它就返回，下一次 ReadFile 会踩坏栈。
            // CancelIoEx 在设备已经拔掉时可能失败，此时同样等待完成；等不到就让
            // 调用者按“设备错误”关闭句柄。
            CancelIoEx(d->h, &ov);
            if (WaitForSingleObject(d->read_ev, 500) != WAIT_OBJECT_0) {
                d->last_error = ERROR_OPERATION_ABORTED;
                return -1;
            }
            DWORD drained = 0;
            GetOverlappedResult(d->h, &ov, &drained, FALSE);   // 清掉完成状态
            return 0;
        }
        if (w != WAIT_OBJECT_0 || !GetOverlappedResult(d->h, &ov, &got, FALSE)) {
            d->last_error = GetLastError();
            return -1;
        }
    }
    return (int)got;
}

// 返回写入字节数；-1 表示失败。
static int dev_write(JoyDev *d, const uint8_t *buf, DWORD len) {
    OVERLAPPED ov;
    memset(&ov, 0, sizeof ov);
    ov.hEvent = d->write_ev;
    ResetEvent(d->write_ev);
    DWORD wrote = 0;
    if (!WriteFile(d->h, buf, len, &wrote, &ov)) {
        DWORD e = GetLastError();
        if (e != ERROR_IO_PENDING) {
            d->last_error = e;
            return -1;
        }
        if (WaitForSingleObject(d->write_ev, 1000) != WAIT_OBJECT_0 ||
            !GetOverlappedResult(d->h, &ov, &wrote, FALSE)) {
            CancelIoEx(d->h, &ov);
            // 同上：等到内核完成（或取消）这次写，避免栈上的 OVERLAPPED 仍被引用。
            if (WaitForSingleObject(d->write_ev, 500) != WAIT_OBJECT_0) {
                d->last_error = ERROR_OPERATION_ABORTED;
                return -1;
            }
            d->last_error = GetLastError();
            return -1;
        }
    }
    return (int)wrote;
}

// ---- 《健身环大冒险》适配：Joy-Con HD 震动（输出报告 0x10） -----------------------------
//
// 游戏通过 nn::hid::detail::SendVibrationValues 每帧送来 {低频幅度/频率, 高频幅度/频率}。
// 原实现只把合并后的马达强度交给 SDL（原生 ringcon_hid 接管 Joy-Con 后 SDL 手柄不存在），
// 所以蓝牙 Joy-Con 完全不震。这里按任天堂公开逆向资料（dekuNukem/Nintendo_Switch_Reverse_
// Engineering 的 rumble_data_table.md，MIT）把幅度/频率编码成 Joy-Con 的 4 字节 HD 震动块，
// 用输出报告 0x10（只带震动、不带子命令）在设备线程里发送；报告里的左右两份数据相同
// （每只 Joy-Con 只读取自己那一半，与 yuzu 的做法一致）。
//
// 4 字节编码：
//   [0] = 高频频率低 8 位
//   [1] = 高频幅度码(0..0xC8，偶数) | 高频频率第 9 位
//   [2] = 低频频率(0x01..0x7F) | 低频幅度码 bit8
//   [3] = 低频幅度码低 8 位
// 频率刻度是 32*log2(f/10) 的指数曲线；幅度用 101 级安全表，超过表中最大值
// （0x80 0x72）可能损伤线性马达，Switch 自己的 HID 库同样限制在这个范围。
static const uint16_t k_rumble_amp_milli[101] = {
    0,    10,   12,   14,   17,   20,   24,   28,   33,   40,   47,   56,   67,   80,   95,
    112,  117,  123,  128,  134,  140,  146,  152,  159,  166,  173,  181,  189,  198,  206,
    215,  225,  230,  235,  240,  245,  251,  256,  262,  268,  273,  279,  286,  292,  298,
    305,  311,  318,  325,  332,  340,  347,  355,  362,  370,  378,  387,  395,  404,  413,
    422,  431,  440,  450,  460,  470,  480,  491,  501,  512,  524,  535,  547,  559,  571,
    584,  596,  609,  623,  636,  650,  665,  679,  694,  709,  725,  741,  757,  773,  790,
    808,  825,  843,  862,  881,  900,  920,  940,  960,  981,  1003,
};

// 幅度 -> 0..100 的等级（安全表里的下标）。表按升序排列，二分即可。
static int rumble_amp_index(float a) {
    if (!(a > 0.0f)) return 0;
    int lo = 0, hi = 100;
    while (lo < hi) {
        int mid = (lo + hi) / 2;
        if (a <= (float)k_rumble_amp_milli[mid] / 1000.0f) hi = mid;
        else lo = mid + 1;
    }
    return lo;
}

// 高频频率 -> 9 位编码（低字节 + bit8）。范围 81.75..1252.57 Hz。
static uint16_t rumble_freq_high(float f) {
    if (!(f > 81.75f)) f = 81.75f;
    if (f > 1252.57f) f = 1252.57f;
    int n = (int)lrintf(log2f(f / 10.0f) * 32.0f);
    int code = (n - 0x60) * 4;
    if (code < 0) code = 0;
    if (code > 0x1FC) code = 0x1FC;
    return (uint16_t)code;
}

// 低频频率 -> 7 位编码（0x01..0x7F）。范围 40.87..626.28 Hz。
static uint8_t rumble_freq_low(float f) {
    if (!(f > 40.87f)) f = 40.87f;
    if (f > 626.28f) f = 626.28f;
    int n = (int)lrintf(log2f(f / 10.0f) * 32.0f);
    int code = n - 0x40;
    if (code < 1) code = 1;
    if (code > 0x7F) code = 0x7F;
    return (uint8_t)code;
}

// 把两个频带的幅度/频率编码成 4 字节。幅度和超过 1 时按比例缩小（保护马达）。
static void rumble_encode(float amp_lo, float freq_lo, float amp_hi, float freq_hi, uint8_t out[4]) {
    float sum = amp_lo + amp_hi;
    float scale = sum > 1.0f ? 1.0f / sum : 1.0f;
    int i_hi = rumble_amp_index(amp_hi * scale);
    int i_lo = rumble_amp_index(amp_lo * scale);
    uint16_t hf = rumble_freq_high(freq_hi);
    uint8_t lf = rumble_freq_low(freq_lo);
    uint8_t ha = (uint8_t)(2 * i_hi);                                          // 0x00..0xC8
    // 低频幅度码是 16 位“高字节 = 0x80 | 低字节 = 0x40+i/2”的形式（奇数为中间档）：
    // 0x0040、0x8040、0x0041、0x8041 ... 0x0072。
    uint16_t la = (uint16_t)((0x40 + i_lo / 2) | ((i_lo & 1) ? 0x8000u : 0u));
    out[0] = (uint8_t)(hf & 0xFF);
    out[1] = (uint8_t)(ha | ((hf >> 8) & 0x01));
    out[2] = (uint8_t)(lf | ((la >> 8) & 0x80));
    out[3] = (uint8_t)(la & 0xFF);
}

// 公开接口：游戏线程调用。只把编码后的块和截止时间放进 SideState（受 g_lock 保护），
// 真正的 HID 写由该手柄自己的设备线程在 rumble_pump 里完成，避免跨线程操作 HID 句柄。
void ringcon_hid_rumble(int side, float amp_lo, float freq_lo, float amp_hi, float freq_hi, uint32_t ms) {
    if (!isfinite(amp_lo)) amp_lo = 0.0f;
    if (!isfinite(freq_lo)) freq_lo = 0.0f;
    if (!isfinite(amp_hi)) amp_hi = 0.0f;
    if (!isfinite(freq_hi)) freq_hi = 0.0f;
    int active = ms > 0 && (amp_lo > 0.001f || amp_hi > 0.001f);
    uint8_t blk[4] = {0x00, 0x01, 0x40, 0x40};   // 中性波形（0 幅度，160/320 Hz）
    if (active) rumble_encode(amp_lo, freq_lo, amp_hi, freq_hi, blk);
    uint64_t until = kern_now_ns() + (uint64_t)ms * 1000000ull;
    plat_mutex_lock(&g_lock);
    for (int s = 0; s < 2; s++) {
        if (side >= 0 && side != s) continue;
        SideState *st = &g_side[s];
        memcpy(st->rumble_blk, blk, sizeof blk);
        st->rumble_until_ns = until;
        st->rumble_active = active;
        st->rumble_gen++;
    }
    plat_mutex_unlock(&g_lock);
}

// 设备线程每个 0x30 报告之后调用：游戏值变化（gen 改变）时立即发；持续震动时每
// 50 ms 补发一次；到期或幅度归零后补发一次中性波形让马达停下。
static void rumble_pump(JoyDev *d) {
    if (!d || !d->h) return;
    uint8_t blk[4];
    uint64_t until;
    int active;
    uint32_t gen;
    plat_mutex_lock(&g_lock);
    SideState *st = &g_side[d->side];
    memcpy(blk, st->rumble_blk, sizeof blk);
    until = st->rumble_until_ns;
    active = st->rumble_active;
    gen = st->rumble_gen;
    plat_mutex_unlock(&g_lock);
    uint64_t now = kern_now_ns();
    if (active && now < until) {
        if (gen != d->rumble_last_gen || now - d->rumble_last_ns >= 50000000ull) {
            uint8_t o[JOYCON_HID_BUF_MAX];
            memset(o, 0, sizeof o);
            o[0] = 0x10;                                   // Output Report: Rumble only
            o[1] = (uint8_t)(d->counter++ & 0x0F);
            memcpy(o + 2, blk, 4);
            memcpy(o + 6, blk, 4);
            if (dev_write(d, o, d->out_len) >= 0) {
                d->rumble_last_gen = gen;
                d->rumble_last_ns = now;
                d->rumble_sent_active = 1;
            }
        }
    } else if (d->rumble_sent_active) {
        static const uint8_t neutral[4] = {0x00, 0x01, 0x40, 0x40};
        uint8_t o[JOYCON_HID_BUF_MAX];
        memset(o, 0, sizeof o);
        o[0] = 0x10;
        o[1] = (uint8_t)(d->counter++ & 0x0F);
        memcpy(o + 2, neutral, 4);
        memcpy(o + 6, neutral, 4);
        if (dev_write(d, o, d->out_len) >= 0) d->rumble_sent_active = 0;
    }
}

// 部分 Windows HID 栈会在报告前面多补一个 0x00（非编号报告的习惯）。Joy-Con 的
// 0x30/0x21 都是编号报告，正常不应出现；这里做一次归一化，兼容两种驱动行为。
static const uint8_t *trim_report(const uint8_t *r, int *len) {
    // 0x31 是红外相机（TeraPlugin）数据报告：蓝牙栈同样可能在前面补一个 0x00。
    if (*len >= 2 && r[0] == 0x00 && (r[1] == 0x30 || r[1] == 0x31 || r[1] == 0x21 || r[1] == 0x3F)) {
        (*len)--;
        return r + 1;
    }
    return r;
}

// ---- 子命令与会话初始化 ----------------------------------------------------------------
// 发送一个 Report 0x01 子命令并等待 0x21 回复。reply 可为 NULL。
// report 0x21 的回复数据从 0x0F 开始；SPI 读取时前 5 字节是地址/长度头。
//
// 等待策略（《健身环大冒险》实机修复）：
//   tries 现在表示“最多等待多少个 100 ms 时间片”，而不是“最多读多少帧报告”。
//   旧实现每读到一帧就消耗一次重试（不论是不是目标回复）：Joy-Con 正常以 60 Hz
//   推送 0x30 报告，10 帧只要约 167 ms 就把窗口耗尽。实机日志显示 0x59 查询能立刻
//   收到 Ring-Con 的 “00 20” 回复，但 37 字节的 0x5C（外部设备格式配置）需要 MCU
//   与 Ring-Con 通信，0x21 回复明显更晚才到；回复还没到达时等待预算就被 0x30 帧
//   吃光，于是 0x5C/0x5A 永远判失败，Ring-Con 轮询无法激活（force@39..40 一直
//   还是 IMU 的原始值）。
//   现在改为绝对截止时间：
//     - 截止前收到的 0x30 帧照常解析并发布（不消耗等待预算，也不再丢输入）；
//     - 只要在截止前收到“0x21 + 回显子命令号”的帧就算成功；
//     - 为防止异常设备无限刷帧，累计处理 tries*32 帧后提前放弃。
static int send_sub_n(JoyDev *d, uint8_t sub, const uint8_t *data, unsigned n,
                      uint8_t *reply, unsigned reply_cap, int tries) {
    if (n > 0x26 || d->out_len > sizeof d->out_buf || d->in_len > sizeof d->in_buf) return 0;
    uint8_t *o = d->out_buf;
    memset(o, 0, sizeof d->out_buf);
    o[0] = 0x01;                                   // Output Report: Rumble + SubCommand
    o[1] = (uint8_t)(d->counter++ & 0x0F);         // 包计数器
    // 中性 HD 震动波形：不震动，但让手柄的震动状态保持合法（与 yuzu 的
    // DefaultVibrationBuffer 相同的 8 字节）。
    static const uint8_t neutral_vib[8] = {0x00, 0x01, 0x40, 0x40, 0x00, 0x01, 0x40, 0x40};
    memcpy(o + 2, neutral_vib, sizeof neutral_vib);
    o[10] = sub;
    if (n) memcpy(o + 11, data, n);

    if (dev_write(d, o, d->out_len) < 0) return 0;

    if (tries < 1) tries = 1;
    const uint64_t deadline = kern_now_ns() + (uint64_t)tries * 100000000ull;  // 100 ms × tries
    int dropped = 0;
    const int max_dropped = tries * 32;   // 最多处理这么多条非目标报告，防止异常设备占死线程
    for (;;) {
        // 《健身环大冒险》适配：F5 冷重连请求一到就立刻放弃本次子命令等待，
        // 让玩家不必等完整个握手周期（0x59 最多 42 次 × 400 ms）才看到重连生效。
        if (ringcon_reconnect_pending(d)) return 0;
        uint64_t now = kern_now_ns();
        if (now >= deadline) break;
        uint64_t left_ms = (deadline - now) / 1000000ull;
        DWORD wait_ms = left_ms < 1 ? 1 : left_ms > 100 ? 100 : (DWORD)left_ms;
        int got = dev_read(d, d->in_buf, d->in_len, wait_ms);
        if (got < 0) return 0;
        if (got <= 0) continue;
        int len = got;
        const uint8_t *r = trim_report(d->in_buf, &len);
        if (len >= 0x10 && r[0] == 0x21 && r[0x0E] == sub) {
            if (reply && reply_cap) {
                unsigned copy = (unsigned)len > 0x0Fu ? (unsigned)len - 0x0Fu : 0;
                if (copy > 0x30u) copy = 0x30u;    // 子命令数据区固定 0x30 字节
                if (copy > reply_cap) copy = reply_cap;
                memset(reply, 0, reply_cap);
                memcpy(reply, r + 0x0F, copy);
            }
            return 1;
        }
        // 不是目标回复：0x30 是正常的按键/六轴报告，必须照常解析并发布，不能丢。
        // 旧实现直接丢弃，导致 Ring-Con MCU 握手/校准（每次可能持续数百毫秒到
        // 数秒）期间右手柄的按键、体感和 Ring-Con 力度全部冻结——实机反馈的
        // “吞键”以及推压无响应有一部分就来自这里。0x21 但不是目标子命令时打印
        // 前 4 次 echo，便于区分“设备回了别的命令”与“设备完全没回”。
        if (len >= 0x28 && r[0] == 0x30) {
            handle_report(d, r, len);
        } else if (len >= 0x28 && r[0] == 0x31) {
            ir_note_report(d, r, len);
        } else if (len >= 0x10 && r[0] == 0x21 && d->other_reply_logs < 4) {
            d->other_reply_logs++;
            rt_log("[RingCon] %s: 0x21 reply echo=0x%02x while waiting for 0x%02x (%d bytes)",
                   side_name(d->side), r[0x0E], sub, len);
        }
        if (++dropped > max_dropped) break;
    }
    return 0;
}

// 普通子命令：给约 1 秒的回复时间窗（10 × 100 ms；0x30 报告不消耗时间窗），
// 覆盖 HID 栈/固件以及 Ring-Con MCU 的正常延迟。
static int send_sub(JoyDev *d, uint8_t sub, const uint8_t *data, unsigned n,
                    uint8_t *reply, unsigned reply_cap) {
    return send_sub_n(d, sub, data, n, reply, reply_cap, 10);
}

// MCU 上电/配置后的稳定等待（原来是纯 plat_wait_ns）同样要持续读取 0x30 报告，
// 否则这 140 ms 里的按键/体感也会丢。这里只解析报告，不发送任何命令；读超时
// 用 1~10 ms 的小片，保证总时长贴近请求值。
static void pump_reports(JoyDev *d, uint64_t ns) {
    uint64_t end = kern_now_ns() + ns;
    for (;;) {
        if (ringcon_reconnect_pending(d)) return;   // F5：尽快退出稳定等待窗口
        uint64_t now = kern_now_ns();
        if (now >= end) return;
        uint64_t left_ms = (end - now) / 1000000ull;
        DWORD wait_ms = left_ms < 1 ? 1 : left_ms > 10 ? 10 : (DWORD)left_ms;
        int got = dev_read(d, d->in_buf, d->in_len, wait_ms);
        if (got < 0) return;   // 设备断开：交给调用者按失败处理
        if (got <= 0) continue;
        int len = got;
        const uint8_t *r = trim_report(d->in_buf, &len);
        if (len >= 0x28 && r[0] == 0x30) handle_report(d, r, len);
        else if (len >= 0x28 && r[0] == 0x31) ir_note_report(d, r, len);
    }
}

// SPI 读取：子命令 0x10，数据头是 {addr_lo, addr_hi, 0, 0, size}。
// 回复的 [0..1] 是回显地址，[4] 是 size，真正的数据从 [5] 开始。
static int read_spi(JoyDev *d, uint16_t addr, uint8_t *out, unsigned n) {
    if (n == 0 || n > 0x30u - 5u) return 0;
    uint8_t cmd[5] = {(uint8_t)(addr & 0xFF), (uint8_t)(addr >> 8), 0, 0, (uint8_t)n};
    uint8_t rep[0x30];
    if (!send_sub(d, 0x10, cmd, sizeof cmd, rep, sizeof rep)) return 0;
    uint16_t echo = (uint16_t)((uint16_t)rep[0] | ((uint16_t)rep[1] << 8));
    if (echo != addr) return 0;
    memcpy(out, rep + 5, n);
    return 1;
}

// SPI 里的 12 位摇杆校准值：X = b0 | ((b1 & 0xF) << 8)，Y = (b1 >> 4) | (b2 << 4)。
static void cal_pair(const uint8_t *b, uint16_t *x, uint16_t *y) {
    *x = (uint16_t)((uint16_t)b[0] | (((uint16_t)b[1] & 0x0Fu) << 8));
    *y = (uint16_t)(((uint16_t)b[1] >> 4) | ((uint16_t)b[2] << 4));
}

// 摇杆中心校准：0 / 0xFFF 表示这块 SPI 没写（第三方手柄常见），用 0x800 兜底。
static uint16_t cal_center_valid(uint16_t v) {
    return (v == 0 || v == 0x0FFFu) ? 0x800u : v;
}

static void load_stick_cal(JoyDev *d, const uint8_t *spi) {
    uint16_t max_x, max_y, center_x, center_y, min_x, min_y;
    if (d->side == RINGCON_SIDE_LEFT) {
        // 左手柄工厂/用户校准块的三段顺序：max、center、min。
        cal_pair(spi + 0, &max_x, &max_y);
        cal_pair(spi + 3, &center_x, &center_y);
        cal_pair(spi + 6, &min_x, &min_y);
    } else {
        // 右手柄顺序：center、min、max（见 pineapple calibration.cpp 的
        // GetRightJoyStickCalibration 与 JoystickRightSpiCalibration）。
        cal_pair(spi + 0, &center_x, &center_y);
        cal_pair(spi + 3, &min_x, &min_y);
        cal_pair(spi + 6, &max_x, &max_y);
    }
    d->stick_center[0] = cal_center_valid(center_x);
    d->stick_center[1] = cal_center_valid(center_y);
    // min/max 在这里表示“中心到一端的有效行程”，不是绝对坐标；默认 0x6CC。
    d->stick_min[0] = (min_x == 0 || min_x == 0x0FFFu) ? 0x6CCu : min_x;
    d->stick_min[1] = (min_y == 0 || min_y == 0x0FFFu) ? 0x6CCu : min_y;
    d->stick_max[0] = (max_x == 0 || max_x == 0x0FFFu) ? 0x6CCu : max_x;
    d->stick_max[1] = (max_y == 0 || max_y == 0x0FFFu) ? 0x6CCu : max_y;
}

static void load_motion_cal(JoyDev *d, const uint8_t *spi) {
    // ImuSpiCalibration（0x18 字节）：accel offset[3]、accel scale[3]、
    // gyro offset[3]、gyro scale[3]，全部小端 s16。
    for (int i = 0; i < 3; i++) {
        d->acc_off[i] = rd16(spi + 2 * i);
        d->acc_scale[i] = rd16(spi + 6 + 2 * i);
        d->gyro_off[i] = rd16(spi + 12 + 2 * i);
        d->gyro_scale[i] = rd16(spi + 18 + 2 * i);
    }
    // 与 yuzu 的 ValidateCalibration 一致：0 / 0xFFF 用默认值。
    // 注意 0xFFF 是 4095，作为 s16 正数比较即可。
    for (int i = 0; i < 3; i++) {
        if (d->acc_scale[i] == 0 || d->acc_scale[i] == (int16_t)0x0FFF)
            d->acc_scale[i] = (int16_t)0x4000;
        if (d->gyro_scale[i] == 0 || d->gyro_scale[i] == (int16_t)0x0FFF)
            d->gyro_scale[i] = (int16_t)0x3BE7;
        if (d->acc_off[i] == (int16_t)0x0FFF) d->acc_off[i] = 0;
        if (d->gyro_off[i] == (int16_t)0x0FFF) d->gyro_off[i] = 0;
    }
}

static void load_calibration(JoyDev *d) {
    // 默认值先填好；SPI 读失败时仍然能工作。
    for (int i = 0; i < 2; i++) {
        d->stick_center[i] = 0x800;
        d->stick_min[i] = 0x6CC;
        d->stick_max[i] = 0x6CC;
    }
    for (int i = 0; i < 3; i++) {
        d->acc_off[i] = 0;
        d->acc_scale[i] = (int16_t)0x4000;
        d->gyro_off[i] = 0;
        d->gyro_scale[i] = (int16_t)0x3BE7;
    }

    uint8_t magic[2] = {0};
    uint8_t data[24] = {0};
    // 用户摇杆校准：左手柄 magic 0x8010 / data 0x8012，右手柄 0x801B / 0x801D；
    // magic 为 B2 A1 才说明用户校准存在，否则读工厂校准。
    int user = read_spi(d, d->side == RINGCON_SIDE_LEFT ? 0x8010 : 0x801B, magic, sizeof magic) &&
               magic[0] == 0xB2 && magic[1] == 0xA1;
    int ok = read_spi(d, user ? (d->side == RINGCON_SIDE_LEFT ? 0x8012u : 0x801Du)
                              : (d->side == RINGCON_SIDE_LEFT ? 0x603Du : 0x6046u),
                      data, 9);
    if (ok) load_stick_cal(d, data);
    else rt_log("[HLE_WARN] ringcon-hid: Joy-Con %s stick calibration unavailable; using defaults", side_name(d->side));

    // 用户 IMU 校准：magic 0x8026 / data 0x8028；否则工厂 0x6020。
    user = read_spi(d, 0x8026, magic, sizeof magic) && magic[0] == 0xB2 && magic[1] == 0xA1;
    ok = read_spi(d, user ? 0x8028u : 0x6020u, data, 24);
    if (ok) load_motion_cal(d, data);
    else rt_log("[HLE_WARN] ringcon-hid: Joy-Con %s IMU calibration unavailable; using defaults", side_name(d->side));

    rt_log("[HLE_INFO] ringcon-hid: Joy-Con %s calibration: stick center=(%u,%u) range=(%u,%u)/(%u,%u), "
           "accel scale=%d, gyro scale=%d", side_name(d->side), (unsigned)d->stick_center[0],
           (unsigned)d->stick_center[1], (unsigned)d->stick_min[0], (unsigned)d->stick_min[1],
           (unsigned)d->stick_max[0], (unsigned)d->stick_max[1], (int)d->acc_scale[0],
           (int)d->gyro_scale[0]);
}

// CRC-8-CCITT（多项式 0x07），用于 MCU 配置报文第 37 字节。
static uint8_t mcu_crc8(const uint8_t *data, unsigned n) {
    uint8_t crc = 0;
    for (unsigned i = 0; i < n; i++) {
        crc ^= data[i];
        for (int b = 0; b < 8; b++) crc = (uint8_t)((crc & 0x80) ? ((crc << 1) ^ 0x07) : (crc << 1));
    }
    return crc;
}

// 右手柄 + Ring-Con 的 MCU 外部设备初始化（对照 pineapple-src ringcon.cpp）：
//   EnableRingCon()：
//     0x03(0x30)   已在 joy_init 里完成：标准全速报告模式
//     0x22(1)      打开 MCU
//     0x21         配置 MCU 为 Standby（外部设备模式的前置状态）
//   StartRingconPolling()：
//     0x59         查询外部设备 ID，0x2000 = Ring-Con（yuzu 最多轮询 42 次）
//     0x5C(37 字节) 设置 Ring-Con 外部设备格式
//     0x5A(4 字节)  使能外部设备轮询，之后 0x30 报告里才会带真实压力值
// 实机日志证明 MCU 刚开启时不会立即应答：0x22 与 0x21 之后各等待 70 ms
// （用户要求的 60–80 ms 区间），给 MCU 固件足够时间进入 Standby 并准备外部总线，
// 然后再用 0x59 查询设备 ID；否则 0x59 全部超时，游戏提示“Ring-Con 未应答”。
static int ring_setup_attempt(JoyDev *d) {
    uint8_t rep[0x30];
    // 《健身环大冒险》适配：MCU 会话只在“第一次”建立（0x22 打开 + 0x21 配置
    // Standby）。之后每 1 秒的重试只做 0x59 查询，理由（三份实机日志对比）：
    //   1) 每轮重试都重新 0x22 会把 MCU 复位，Ring-Con 的外部设备枚举永远来不及
    //      完成，日志里就是“SET_MCU_STATE/CONFIG 都成功，但 0x59 一直没答复”；
    //   2) 这段初始化阻塞期间旧代码不读 0x30 报告，右手柄按键/体感/力度全部丢；
    //   3) pineapple 的 IsRingConnected 也是先 EnableRingCon 一次，再连续查询
    //      0x59 最多 42 次，不会每次查询前重新上电。
    // 连续 6 轮都查不到设备时才重新初始化 MCU（见下方失败分支），
    // 兼顾“晚插入健身环”的热插拔。
    if (!d->mcu_ready) {
        uint8_t on = 1;
        int ok = send_sub(d, 0x22, &on, 1, rep, sizeof rep);
        if (ok)
            rt_log("[RingCon] right: SET_MCU_STATE(1) ok (reply %02x %02x %02x %02x)",
                   rep[0], rep[1], rep[2], rep[3]);
        else {
            rt_log("[RingCon] right: SET_MCU_STATE(1) failed; will retry in 1 s");
            return 0;
        }
        // MCU 上电/复位后需要时间稳定：立即发送 0x21 在实机上会被丢弃。
        // pump_reports：稳定等待期间收到的 0x30 报告照常解析（输入不丢）。
        pump_reports(d, 70000000ull);

        // MCUConfig{command=0x21, sub=0x01(SetDeviceMode), mode=1(Standby), pad[0x22], crc}
        uint8_t cfg[0x26];
        memset(cfg, 0, sizeof cfg);
        cfg[0] = 0x21;   // MCUCommand::ConfigureMCU
        cfg[1] = 0x01;   // MCUSubCommand::SetDeviceMode
        cfg[2] = 0x01;   // MCUMode::Standby
        cfg[37] = mcu_crc8(cfg + 1, 36);
        ok = send_sub(d, 0x21, cfg, sizeof cfg, rep, sizeof rep);
        if (ok)
            rt_log("[RingCon] right: SET_MCU_CONFIG(Standby) ok (reply %02x %02x %02x %02x)",
                   rep[0], rep[1], rep[2], rep[3]);
        else {
            rt_log("[RingCon] right: SET_MCU_CONFIG(Standby) failed; will retry in 1 s");
            return 0;
        }
        // 等待 MCU 状态字进入 Standby；不等待时紧接着的 0x59 会得到“未应答”。
        pump_reports(d, 70000000ull);
        d->mcu_ready = 1;
    }

    // 外部设备可能刚上电还没准备好：按 yuzu IsRingConnected 的做法最多查询 42 次；
    // 若连续 6 次连匹配的 0x21 回复都没有（没有 Ring-Con / MCU 没起来），提前放弃，
    // 避免没有健身环时右手柄线程被初始化阻塞太久（之后每 1 秒仍会重试）。
    int found = 0, misses = 0, raw_logs = 0;
    // 首次找设备：42 次 × 400 ms（与 pineapple IsRingConnected 一致），期间收到的
    // 0x30 报告由 send_sub_n 正常解析。后续每 1 秒的重试只需要较短窗口
    // （8 次 × 200 ms），避免右手柄线程长时间停在查询里；即使停住，报告也不会丢。
    const int max_tries = d->ring_fail_run > 0 ? 8 : 42;
    const int window = d->ring_fail_run > 0 ? 2 : 4;
    for (int i = 0; i < max_tries && !found && misses < 6; i++) {
        if (send_sub_n(d, 0x59, NULL, 0, rep, sizeof rep, window)) {
            misses = 0;
            // 打印原始回复前 12 字节：不同固件/蓝牙栈上外部设备 ID 的字节序可能不同。
            if (raw_logs < 4) {
                raw_logs++;
                rt_log("[RingCon] right: 0x59 reply raw[0..11]=%02x %02x %02x %02x %02x %02x "
                       "%02x %02x %02x %02x %02x %02x",
                       rep[0], rep[1], rep[2], rep[3], rep[4], rep[5],
                       rep[6], rep[7], rep[8], rep[9], rep[10], rep[11]);
            }
            uint16_t id = (uint16_t)((uint16_t)rep[0] | ((uint16_t)rep[1] << 8));
            // 兼容两种字节序：0x2000（ExternalDeviceId::RingController，小端）与
            // 0x0020（同样两个字节被大端解释/交换）。
            if (id == 0x2000u || id == 0x0020u) {
                found = 1;
                break;
            }
        } else {
            misses++;
        }
        if (!found) pump_reports(d, 30000000ull);   // 30 ms：给 MCU/外部总线一点时间（期间照常收报告）
    }
    if (!found) {
        d->ring_fail_run++;
        // 连续 6 轮都找不到设备：很可能是 MCU/外部总线状态异常，
        // 下一轮重新走 0x22 -> 0x21（重置会话），然后继续用 0x59 查询。
        if (d->ring_fail_run >= 6) d->mcu_ready = 0;
        rt_log("[RingCon] right: no external device answered 0x59 after MCU setup; will retry in 1 s "
               "(consecutive failures=%d%s)", d->ring_fail_run,
               d->mcu_ready ? "" : "; MCU will be re-initialized on the next attempt");
        return 0;
    }
    d->ring_fail_run = 0;

    // 0x59 已经确认 Ring-Con 在外部总线上。实机上 MCU 刚完成设备枚举后立刻发送
    // 37 字节的 0x5C 时，偶尔会完全不应答；给 MCU/外部总线约 80 ms 稳定时间，
    // 再进入格式配置与轮询使能。
    rt_log("[RingCon] right: external device id confirmed (Ring-Con); settling 80 ms before 0x5C");
    pump_reports(d, 80000000ull);   // 稳定期间继续解析 0x30（输入不丢）

    // Ring-Con 外部格式配置：37 字节固定报文（硬件协议常量，见参考实现
    // ringcon.cpp 的 ConfigureRing；这里按协议重排，不复制其源码结构）。
    static const uint8_t ring_format[37] = {
        0x06, 0x03, 0x25, 0x06, 0x00, 0x00, 0x00, 0x00, 0x1C, 0x16, 0xED, 0x34, 0x36,
        0x00, 0x00, 0x00, 0x0A, 0x64, 0x0B, 0xE6, 0xA9, 0x22, 0x00, 0x00, 0x04, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x90, 0xA8, 0xE1, 0x34, 0x36};
    if (!send_sub(d, 0x5C, ring_format, sizeof ring_format, rep, sizeof rep)) {
        // send_sub_n 现在按时间窗等待（约 1 s）；仍然失败说明 MCU 没有接受/回复
        // 格式配置，下一轮重试会重新初始化 MCU 会话（0x22 -> 0x21 -> 0x59）。
        d->mcu_ready = 0;
        rt_log("[RingCon] right: SET_EXTERNAL_FORMAT_CONFIG(0x5C) failed (no 0x21 echo within the reply window)");
        return 0;
    }
    // 成功时把 MCU 的回复前 4 字节打印出来，便于实机核对（通常为 00 00 00 00）。
    rt_log("[RingCon] right: SET_EXTERNAL_FORMAT_CONFIG(0x5C) ok (reply %02x %02x %02x %02x)",
           rep[0], rep[1], rep[2], rep[3]);
    pump_reports(d, 30000000ull);   // 等外部总线使能时继续解析 0x30（输入不丢）
    static const uint8_t poll_enable[4] = {0x04, 0x01, 0x01, 0x02};
    if (!send_sub(d, 0x5A, poll_enable, sizeof poll_enable, rep, sizeof rep)) {
        d->mcu_ready = 0;
        rt_log("[RingCon] right: ENABLE_EXTERNAL_POLLING(0x5A) failed (no 0x21 echo within the reply window)");
        return 0;
    }
    rt_log("[RingCon] right: ENABLE_EXTERNAL_POLLING(0x5A) ok (reply %02x %02x %02x %02x)",
           rep[0], rep[1], rep[2], rep[3]);
    // 握手全部成功：这是用户要求的固定日志，方便在实机上一眼确认。
    rt_log("[HLE_INFO] ringcon-hid: Ring-Con MCU polling active!");
    return 1;
}

// 撤销当前压力会话：握手/红外切换期间不能把旧样本交给菜单、F6 或游戏。
// 只清力度与校准状态，不影响 Joy-Con 按键、六轴和用户行程设置。
static void ringcon_force_invalidate(void) {
    plat_mutex_lock(&g_lock);
    SideState *st = &g_side[RINGCON_SIDE_RIGHT];
    st->ring_ready = 0;
    st->ring_valid = 0;
    st->ring_raw_seen = 0;
    st->ring_sample_ns = 0;
    st->ring_cal_n = 0;
    st->ring_cal_pos = 0;
    st->ring_calpeak_active = 0;
    st->ring_frozen_run = 0;
    plat_mutex_unlock(&g_lock);
}

// 完整握手的统一入口：无论失败发生在 MCU 配置、0x59、0x5C 还是 0x5A，
// 都计入连续失败次数。旧 ring_fail_run 仅统计 0x59，无法覆盖其它阶段卡住的情况。
static int ring_setup(JoyDev *d) {
    ringcon_force_invalidate();
    int ok = ring_setup_attempt(d);
    if (ok) {
        d->ring_seen_active = 1;
        d->ring_setup_failures = 0;
        d->ring_poll_started_ns = kern_now_ns();
    } else if (!ringcon_reconnect_pending(d)) {
        // F5 中断握手不算硬件故障；饱和计数避免长时间拔环时整数溢出。
        if (d->ring_setup_failures < 3) d->ring_setup_failures++;
    }
    return ok;
}

// Ring-Con 外部轮询从未连接/重连转为成功时，只重置本轮力度零点和 F7 校准状态。
// 冻结计数的比较基准 ring_frozen_last 则保留：连续恢复失败时，只有新压力值真正变化
// 才能清空设备线程的冷重连升级计数，避免握手成功后首帧把“仍冻结”误判为恢复。
static void ringcon_force_reset_on_attach(void) {
    plat_mutex_lock(&g_lock);
    SideState *st = &g_side[RINGCON_SIDE_RIGHT];
    st->ring_valid = 0;
    st->ring_ready = 1;
    st->ring_raw = 0;
    st->ring_idle = 0;
    st->ring_raw_seen = 0;
    st->ring_sample_ns = 0;
    st->ring_cal_n = 0;
    st->ring_cal_pos = 0;
    st->ring_cal_logs = 0;
    st->ring_calpeak_active = 0;
    st->ring_calpeak_rise = 0;
    st->ring_frozen_run = 0;
    if (st->squeeze_range <= 0) st->squeeze_range = g_default_squeeze;
    if (st->pull_range <= 0) st->pull_range = g_default_pull;
    plat_mutex_unlock(&g_lock);
    rt_log("[HLE_INFO] ringcon-hid: Ring-Con polling became active; force zero/calibration state reset once, "
           "release the ring until the neutral zero is locked before squeezing");
}

// 打开设备后的初始化：0x30 报告模式、IMU 打开、校准读取；右手柄再做 Ring-Con 初始化。
static int joy_init(JoyDev *d) {
    uint8_t rep[0x30];
    const uint8_t mode = 0x30;   // ReportMode::STANDARD_FULL_60HZ
    if (!send_sub(d, 0x03, &mode, 1, rep, sizeof rep)) {
        rt_log("[HLE_WARN] ringcon-hid: Joy-Con %s: SET_REPORT_MODE(0x30) failed", side_name(d->side));
        return 0;
    }
    const uint8_t imu_on = 1;
    if (!send_sub(d, 0x40, &imu_on, 1, rep, sizeof rep))
        rt_log("[HLE_WARN] ringcon-hid: Joy-Con %s: ENABLE_IMU(1) failed; six-axis reads at rest",
               side_name(d->side));

    // 《健身环大冒险》适配：启用 HD 震动（子命令 0x48 = EnableVibration）。真实 Switch
    // 的系统层会先打开震动马达；不发送时部分固件会忽略后续的 0x10 震动报告。
    const uint8_t vib_on = 1;
    if (!send_sub(d, 0x48, &vib_on, 1, rep, sizeof rep))
        rt_log("[HLE_WARN] ringcon-hid: Joy-Con %s: ENABLE_VIBRATION failed; HD rumble may stay off",
               side_name(d->side));

    load_calibration(d);

    if (d->side == RINGCON_SIDE_RIGHT) {
        d->ring_enabled = ring_setup(d);
        if (d->ring_enabled) ringcon_force_reset_on_attach();
        if (d->ring_enabled) {
            rt_log("[HLE_INFO] ringcon-hid: Ring-Con detected on the right Joy-Con (MCU polling enabled)");
            // 首次连接成功：打印最终绑定的热键（只打印一次，F6/F7/F9 与现有快捷键无冲突）。
            ringcon_log_hotkey_hint();
        } else
            rt_log("[HLE_WARN] ringcon-hid: right Joy-Con is up, but no Ring-Con answered on the external bus; "
                   "will retry every 1 s");
    }
    return 1;
}

// ---- 设备枚举 / 打开 --------------------------------------------------------------------
// 打开一个 HID 接口句柄用于真实收发（仅对路径匹配确认过的 Joy-Con 调用）。
//   - GENERIC_READ | GENERIC_WRITE：收发 Report 0x01/0x21（初始化子命令）与 0x30 输入报告；
//   - FILE_SHARE_READ | FILE_SHARE_WRITE：允许 Steam、手柄工具或另一个 xc3 实例同时持有
//     句柄，不会因为我们已经打开而让它们失败，反之亦然；
//   - FILE_FLAG_OVERLAPPED：读写用 overlapped + 超时，线程不会卡死在 ReadFile 上。
// 失败时在**任何堆操作之前**抓取 GetLastError：HeapFree 等 API 可能覆盖 LastError，
// 旧日志里出现过误导性的错误码，就是因为在 free() 之后才读 GetLastError。
static HANDLE open_hid_path(const wchar_t *path, DWORD *err) {
    HANDLE h = CreateFileW(path, GENERIC_READ | GENERIC_WRITE,
                           FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                           OPEN_EXISTING, FILE_FLAG_OVERLAPPED, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        *err = GetLastError();
        return INVALID_HANDLE_VALUE;
    }
    return h;
}

// 把 Windows 设备接口路径按 ASCII 转小写（只用于字符串匹配）。
// 路径里的字母都是 ASCII，不需要完整的 Unicode 大小写折叠。
// 返回 0 = 路径超出固定缓冲区（宁可跳过，也不截断后误匹配）；1 = 成功。
static int path_lower_copy(const wchar_t *src, wchar_t *dst, size_t cap) {
    size_t n = wcslen(src);
    if (n + 1 > cap) return 0;
    for (size_t i = 0; i <= n; i++) {
        wchar_t c = src[i];
        dst[i] = (c >= L'A' && c <= L'Z') ? (wchar_t)(c - L'A' + L'a') : c;
    }
    return 1;
}

// 判断接口路径是否为目标的 Joy-Con HID 顶层接口（左手 PID 0x2006 / 右手 0x2007）。
// 设备管理器实测的两种真实路径格式：
//   USB:      \\?\hid#vid_057e&pid_2006#...
//   蓝牙 HID: \\?\hid#{00001124-0000-1000-8000-00805f9b34fb}_vid&0002057e_pid&2006\...
// 蓝牙路径的 VID 带 0002 前缀（vid&0002057e），并且部分 Windows 蓝牙栈上
// HidD_GetAttributes 会返回 VendorID = 0，因此匹配只看路径字符串，不看设备属性。
// 必须以 "\\?\hid#" 开头：SetupAPI 还会枚举到父级 bthenum 等节点，它们没有
// HID 报告通道，打开只会失败或收不到 0x30 报告。
// 匹配规则：路径转小写后同时包含 "057e" 与 "2006"/"2007" 两个子串。
static int is_joycon_iface(const wchar_t *path, uint16_t pid) {
    wchar_t low[1024];
    if (!path_lower_copy(path, low, sizeof low / sizeof low[0])) return 0;
    static const wchar_t prefix[] = L"\\\\?\\hid#";   // 即 \\?\hid#
    if (wcsncmp(low, prefix, sizeof prefix / sizeof prefix[0] - 1) != 0) return 0;
    // VID 0x057E：USB 写作 "vid_057e"，蓝牙写作 "vid&0002057e"，两者都包含 "057e"。
    if (!wcsstr(low, L"057e")) return 0;
    return wcsstr(low, pid == JOYCON_L_PID ? L"2006" : L"2007") != NULL;
}

// 在 SetupAPI 里找 VID=0x057E、PID=0x2006/0x2007 的 HID 接口，打开第一个可用的。
static int open_joycon(JoyDev *d) {
    // 已经持有通信句柄时绝不枚举（device_thread 也只在 d->h == NULL 时才调用本函数）。
    // 这一条保证连接成功后的日常运行中，程序不会每秒去扫描系统 HID 设备。
    if (d->h) return 1;

    GUID guid;
    HidD_GetHidGuid(&guid);
    HDEVINFO set = SetupDiGetClassDevsW(&guid, NULL, NULL, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
    if (set == INVALID_HANDLE_VALUE) return 0;

    uint16_t want_pid = side_pid(d->side);
    uint64_t now = kern_now_ns();
    static uint64_t last_fail_log[2];
    static uint64_t last_match_log[2];   // “matched HID interface”日志的限流时间点（每侧独立）
    int ok = 0;

    for (DWORD i = 0; !ok; i++) {
        SP_DEVICE_INTERFACE_DATA iface;
        memset(&iface, 0, sizeof iface);
        iface.cbSize = sizeof iface;
        if (!SetupDiEnumDeviceInterfaces(set, NULL, &guid, i, &iface)) break;

        DWORD need = 0;
        SetupDiGetDeviceInterfaceDetailW(set, &iface, NULL, 0, &need, NULL);
        if (!need) continue;
        SP_DEVICE_INTERFACE_DETAIL_DATA_W *detail = malloc(need);
        if (!detail) break;
        memset(detail, 0, need);
        detail->cbSize = sizeof *detail;
        if (!SetupDiGetDeviceInterfaceDetailW(set, &iface, detail, need, NULL, NULL)) {
            free(detail);
            continue;
        }

        // 《健身环大冒险》适配：直接按设备接口路径匹配 Joy-Con，不再使用
        // HidD_GetAttributes（原因见 is_joycon_iface 的说明：蓝牙路径的 VID 带
        // 0002 前缀，且部分蓝牙栈返回 VendorID = 0）。路径转小写后要求：
        //   1) 以 "\\?\hid#" 开头（跳过父级 bthenum 等节点）；
        //   2) 同时包含 "057e" 与 "2006"（左手）/ "2007"（右手）。
        if (!is_joycon_iface(detail->DevicePath, want_pid)) {
            free(detail);
            continue;                      // 不是目标 Joy-Con 的 HID 接口：静默跳过
        }

        // 命中目标接口：打印一次匹配日志（每侧 10 秒限流，避免手柄被其他程序
        // 占用时每秒刷屏），然后直接打开读写句柄。这里绝不能再做属性过滤：
        // 蓝牙 Joy-Con 的 VendorID 可能为 0，属性判断会把刚匹配到的设备又丢弃。
        if (now - last_match_log[d->side] > 10000000000ull) {
            last_match_log[d->side] = now;
            rt_log("[HLE_INFO] ringcon-hid: matched HID interface %ls (Joy-Con %s)",
                   detail->DevicePath, side_name(d->side));
        }

        DWORD err = 0;
        HANDLE h = open_hid_path(detail->DevicePath, &err);
        free(detail);
        if (h == INVALID_HANDLE_VALUE) {
            d->last_error = err;   // 诊断：后续线程日志可引用
            // 限制打印频率（每侧 10 秒一条），避免程序每秒重试时刷屏。
            if (now - last_fail_log[d->side] > 10000000000ull) {
                last_fail_log[d->side] = now;
                if (err == ERROR_ACCESS_DENIED)
                    // 明确告诉用户该检查什么：这种错误码几乎都是别的程序以独占方式
                    // 打开了同一个 HID 设备（SDL 的抢占已经被 input.c 的 Hint 关闭）。
                    rt_log("[HLE_WARN] ringcon-hid: cannot open Joy-Con %s (PID %#x, GetLastError=5 ACCESS_DENIED): "
                           "another program holds the HID device exclusively. Close Steam (Steam Input), "
                           "BetterJoy, JoyToKey or any other Joy-Con tool, then unplug/replug the controller "
                           "(xc3's own SDL HIDAPI Switch driver is already disabled)",
                           side_name(d->side), (unsigned)want_pid);
                else
                    rt_log("[HLE_WARN] ringcon-hid: cannot open Joy-Con %s (PID %#x, GetLastError=%lu); "
                           "retrying", side_name(d->side), (unsigned)want_pid, (unsigned long)err);
            }
            continue;
        }

        // 《健身环大冒险》适配：不再用 HidP_GetCaps 的 UsagePage / Usage / 报告长度
        // 淘汰设备。路径已经精确匹配 \\?\hid#...057e...2006/2007，打开成功即无条件
        // 保留句柄进入初始化流程；蓝牙 bthhid 驱动报告的 Usage 或长度与 USB 不同，
        // 旧检查会把合法蓝牙 Joy-Con 静默 CloseHandle 并每秒重试。
        // caps 的实际值只打印一次供记录（诊断用），绝不据此拒绝设备。
        PHIDP_PREPARSED_DATA prep = NULL;
        HIDP_CAPS caps;
        memset(&caps, 0, sizeof caps);
        int caps_ok = HidD_GetPreparsedData(h, &prep) && prep &&
                      HidP_GetCaps(prep, &caps) == HIDP_STATUS_SUCCESS;
        if (prep) HidD_FreePreparsedData(prep);

        // 读写长度按驱动报告设置：
        //   - 接收：至少 64 字节，避免 bthhid 把 InputReportByteLength 报小/报 0 时
        //     读不满 0x30 报告；ReadFile 缓冲区大于实际报告是允许的；
        //   - 发送：严格等于 caps.OutputReportByteLength（bthhid 要求 WriteFile 长度
        //     精确匹配），但绝不能小于完整的 0x01 子命令包 0x31 字节，否则命令会被
        //     截断；send_sub_n 在每次发送前把整个 out_buf 清零，多余字节自然补 0；
        //   - 两者都钳制到 512 字节缓冲区上限，防止异常驱动给出超大长度导致越界。
        //     正常 Joy-Con 的报告长度远小于该上限。
        uint32_t in_len = caps_ok ? (uint32_t)caps.InputReportByteLength : 0;
        uint32_t out_len = caps_ok ? (uint32_t)caps.OutputReportByteLength : 0;
        if (in_len < JOYCON_HID_MIN_LEN) in_len = JOYCON_HID_MIN_LEN;
        // 《健身环大冒险》适配：红外数据报告 0x31 是 362 字节（49 字节标准头 +
        // 13 字节 MCU 头 + 300 字节数据）。部分蓝牙 HID 栈把 InputReportByteLength
        // 报成 49（只按 0x30 计算）；ReadFile 的缓冲区大于报告是允许的，所以右侧
        // 至少预留 0x170 字节，否则 0x31 报告会被截断，红外片全部读不到。
        if (d->side == RINGCON_SIDE_RIGHT && in_len < 0x170u) in_len = 0x170u;
        if (out_len < 0x31u) out_len = 0x31u;
        if (in_len > sizeof d->in_buf) in_len = (uint32_t)sizeof d->in_buf;
        if (out_len > sizeof d->out_buf) out_len = (uint32_t)sizeof d->out_buf;

        d->h = h;
        d->in_len = (uint16_t)in_len;
        d->out_len = (uint16_t)out_len;
        rt_log("[HLE_INFO] ringcon-hid: Joy-Con %s HID caps (kept without capability filtering): "
               "caps_ok=%d UsagePage=%#x Usage=%#x raw_in=%u raw_out=%u; using in=%u out=%u bytes",
               side_name(d->side), caps_ok, (unsigned)caps.UsagePage, (unsigned)caps.Usage,
               (unsigned)caps.InputReportByteLength, (unsigned)caps.OutputReportByteLength,
               (unsigned)d->in_len, (unsigned)d->out_len);
        d->read_ev = CreateEventW(NULL, TRUE, FALSE, NULL);
        d->write_ev = CreateEventW(NULL, TRUE, FALSE, NULL);
        if (!d->read_ev || !d->write_ev) {
            // 只清句柄相关字段：d->side 在进入本函数前就已确定，不能整体 memset，
            // 否则右手柄线程会被误当成左手柄。
            if (d->read_ev) CloseHandle(d->read_ev);
            if (d->write_ev) CloseHandle(d->write_ev);
            CloseHandle(h);
            d->h = NULL;
            d->read_ev = d->write_ev = NULL;
            break;
        }
        HidD_SetNumInputBuffers(h, 64);
        // 丢掉可能残留的初始化报告（上一次打开时的旧 0x30/0x21）。
        while (dev_read(d, d->in_buf, d->in_len, 0) > 0) {}
        ok = 1;
        // 打开成功：立即打印连接日志（Left / Right 由 side_name 给出），随后
        // device_thread 会马上执行 joy_init：SET_REPORT_MODE(0x30) -> ENABLE_IMU(1)
        // -> SPI 摇杆/IMU 校准 -> 右手柄 Ring-Con MCU 外部设备初始化。
        rt_log("[HLE_INFO] ringcon-hid: connected native Joy-Con %s (opened HID interface, VID %#x PID %#x, "
               "in=%u out=%u bytes)", side_name(d->side), (unsigned)JOYCON_VID, (unsigned)want_pid,
               (unsigned)d->in_len, (unsigned)d->out_len);
    }

    SetupDiDestroyDeviceInfoList(set);
    return ok;
}

static void close_dev(JoyDev *d) {
    if (d->h) {
        CancelIoEx(d->h, NULL);
        CloseHandle(d->h);
        d->h = NULL;
    }
    if (d->read_ev) { CloseHandle(d->read_ev); d->read_ev = NULL; }
    if (d->write_ev) { CloseHandle(d->write_ev); d->write_ev = NULL; }
}

// ---- 输入报告解析 ----------------------------------------------------------------------
// 12 位摇杆原始值 -> -32767..32767。向上为 +y（与 libnx HidNpadState.l_stick.y 一致）。
static int32_t stick_axis(uint16_t raw, uint16_t center, uint16_t neg_range, uint16_t pos_range) {
    int32_t v = (int32_t)raw - (int32_t)center;
    float f;
    if (v >= 0)
        f = pos_range ? (float)v / (float)pos_range : 0.0f;
    else
        f = neg_range ? (float)v / (float)neg_range : 0.0f;
    if (f > 1.0f) f = 1.0f;
    if (f < -1.0f) f = -1.0f;
    int32_t out = (int32_t)(f * 32767.0f);
    // 小抖动直接归零，避免原装摇杆的回中偏差让菜单光标自己移动。
    if (out > -RINGCON_STICK_DEAD && out < RINGCON_STICK_DEAD) out = 0;
    return out;
}

// 加速度计：raw * 4 / (scale - offset)，G8 默认量程；与 yuzu JoyconPoller::GetAccelerometerValue
// 的 G8 分支一致（该实现没有使用 offset 参与减法，这里保持同样的换算）。
static float accel_value(int16_t raw, int16_t off, int16_t scale) {
    int32_t denom = (int32_t)scale - (int32_t)off;
    if (denom == 0) denom = 0x4000;
    return (float)raw * 4.0f / (float)denom;
}

// 陀螺仪：(raw - offset) * (936 / (scale - offset)) / 360，DPS2000 默认量程，输出
// revolutions/s。乘 2π 后交给 motion_feed（rad/s）。
static float gyro_value(int16_t raw, int16_t off, int16_t scale) {
    int32_t denom = (int32_t)scale - (int32_t)off;
    if (denom == 0) denom = 0x3BE7;
    return (float)((int32_t)raw - (int32_t)off) * (936.0f / (float)denom) / 360.0f;
}

// 六轴：只用 0x30 报告里的第一组样本（InputReportActive.motion_input[0..5]，偏移 0x0D）。
// 与 pineapple-src helpers/joycon_protocol/poller.cpp 的 JoyconPoller::GetMotionInput 完全一致：
//   - motion_input[0] = accel Y，[1] = accel X，[2] = accel Z；
//   - motion_input[3] = gyro Y， [4] = gyro X， [5] = gyro Z；
//   - 因此 accel 的校准索引是 1/0/2，gyro 同样是 1/0/2（不是直觉上的 0/1/2）。
// 随后按 UpdateActiveLeftPadInput / UpdateActiveRightPadInput 做相同的符号翻转，
// 换算到 Switch 原生六轴坐标系：
//   左手柄：accel_y = -accel_y、accel_z = -accel_z、gyro_x = -gyro_x；
//   右手柄：accel_x = -accel_x、accel_y = -accel_y、gyro_z = -gyro_z。
// 左手柄竖直绑在大腿正面时，Switch 坐标系下的重力读数约为 (0, -1, 0) 或 (0, 0, -1)
// （取决于滑轨朝向）；每侧第一次解析 0x30 时会打印原始值与换算值，供实机核对。
static void feed_motion(JoyDev *d, const uint8_t *r, uint64_t now_ns) {
    int16_t rax = rd16(r + 15), ray = rd16(r + 13), raz = rd16(r + 17);
    int16_t rgx = rd16(r + 21), rgy = rd16(r + 19), rgz = rd16(r + 23);
    float ax = accel_value(rax, d->acc_off[1], d->acc_scale[1]);
    float ay = accel_value(ray, d->acc_off[0], d->acc_scale[0]);
    float az = accel_value(raz, d->acc_off[2], d->acc_scale[2]);
    float gx = gyro_value(rgx, d->gyro_off[1], d->gyro_scale[1]);
    float gy = gyro_value(rgy, d->gyro_off[0], d->gyro_scale[0]);
    float gz = gyro_value(rgz, d->gyro_off[2], d->gyro_scale[2]);
    if (d->side == RINGCON_SIDE_LEFT) {
        ay = -ay;
        az = -az;
        gx = -gx;
    } else {
        ax = -ax;
        ay = -ay;
        gz = -gz;
    }
    // 诊断：《健身环大冒险》安装指南第一步靠左手柄的重力方向判断大腿姿态。
    // 这里打印每侧第一个样本的原始值与换算值，确认：
    //   1) 原始字节序没有错位（原始 accel 三轴不应全是 0）；
    //   2) 符号翻转与 pineapple-src 一致（静止时 |accel| 应在 1 G 附近）。
    if (!d->logged_imu) {
        d->logged_imu = 1;
        rt_log("[HLE_INFO] ringcon-hid: Joy-Con %s IMU raw accel=(%d,%d,%d) gyro=(%d,%d,%d) -> "
               "accel=(%.3f, %.3f, %.3f) g, gyro=(%.3f, %.3f, %.3f) rev/s "
               "(pineapple JoyconPoller axis signs)",
               side_name(d->side), (int)rax, (int)ray, (int)raz, (int)rgx, (int)rgy, (int)rgz,
               (double)ax, (double)ay, (double)az, (double)gx, (double)gy, (double)gz);
    }
    double acc[3] = {ax, ay, az};
    double gyro_rev[3] = {gx, gy, gz};   // rev/s：静止判定与零偏估计都用这个单位

    // ---- 静止零偏自适应校准（每个手柄独立；常量说明见文件顶部） ----
    // 静止判定使用“相邻报告差”而不是单纯阈值，避免把缓慢转动误判成静止：
    //   |dAcc| < 0.015 g 且 | |acc|-1 g | < 0.20 g 且三轴 |gyro| < 0.025 rev/s。
    int is_static = 0;
    if (d->have_last_acc) {
        double dx = acc[0] - d->last_acc[0];
        double dy = acc[1] - d->last_acc[1];
        double dz = acc[2] - d->last_acc[2];
        double dacc = sqrt(dx * dx + dy * dy + dz * dz);
        double an = sqrt(acc[0] * acc[0] + acc[1] * acc[1] + acc[2] * acc[2]);
        double gmax = fmax(fabs(gyro_rev[0]), fmax(fabs(gyro_rev[1]), fabs(gyro_rev[2])));
        if (dacc < RINGCON_ACC_REST_DG && fabs(an - 1.0) < RINGCON_ACC_REST_BAND &&
            gmax < RINGCON_GYRO_REST_RPS)
            is_static = 1;
    }
    memcpy(d->last_acc, acc, sizeof acc);
    d->have_last_acc = 1;

    if (is_static) {
        if (d->gyro_static_run < 1000000) d->gyro_static_run++;
        // 首次收敛快（0.10），收敛后慢（0.02），持续跟踪温度带来的缓慢漂移。
        double alpha = d->gyro_bias_ready ? 0.02 : 0.10;
        for (int i = 0; i < 3; i++)
            d->gyro_bias[i] += alpha * (gyro_rev[i] - d->gyro_bias[i]);
        if (!d->gyro_bias_ready && d->gyro_static_run >= RINGCON_GYRO_BIAS_SAMPLES) {
            d->gyro_bias_ready = 1;
            double mag = sqrt(d->gyro_bias[0] * d->gyro_bias[0] +
                              d->gyro_bias[1] * d->gyro_bias[1] +
                              d->gyro_bias[2] * d->gyro_bias[2]);
            rt_log("[HLE_INFO] ringcon-hid: Joy-Con %s gyro static bias settled after %d reports: "
                   "bias=(%.4f, %.4f, %.4f) rev/s (|bias|=%.4f, deadzone %.4f); "
                   "MotionFusion restarted to clear the startup drift",
                   side_name(d->side), d->gyro_static_run,
                   d->gyro_bias[0], d->gyro_bias[1], d->gyro_bias[2], mag,
                   (double)RINGCON_GYRO_DEAD_RPS);
            // 把启动阶段（零偏尚未学会时）积分出来的 angle 和 dir 偏航清零，让游戏
            // 从“当前真实重力方向”重新开始；只在首次收敛时执行一次。
            if (g_motion[d->side]) motion_restart(g_motion[d->side]);
        }
    } else {
        d->gyro_static_run = 0;   // 一旦有真实运动就重新计数（零偏本身保留）
    }

    // 去偏 + 静止噪声底（安装指南绑腿页的关键；常量说明见文件顶部）：
    //   - 运动时：正常减去零偏估计（未收敛时从 0 逐步逼近），真实角速度原样输出；
    //   - 静止时（三轴残余都 < 0.008 rev/s）：不再输出精确 0，而是 ±0.010 rev/s
    //     的确定性伪随机噪声（约 3.6°/s，与真实 Joy-Con 静止噪声同量级）。
    // 为什么不能输出 0：游戏的静立标定要求它自己每帧累积的 30 帧 |Δgyro| 之和
    // ×4 大于 5.0；死区把陀螺仪清成 0 后该指标恒为 0，水平启动时页面永远不推进。
    // 噪声均值为 0，对 MotionFusion 的 angle/dir 只造成约 0.5° 的随机游走；
    // 系统性零偏仍然被减去，不会回到之前那种几十秒持续漂移的状态。
    int still = 1;
    for (int i = 0; i < 3; i++)
        if (fabs(gyro_rev[i] - d->gyro_bias[i]) >= RINGCON_GYRO_DEAD_RPS) still = 0;
    if (still) {
        if (!d->noise_seed)
            d->noise_seed = 0x9E3779B97F4A7C15ull ^ (uint64_t)(uintptr_t)d->side;
        for (int i = 0; i < 3; i++) {
            // xorshift64：每个样本推进一次；取高 32 位映射到 [-1, 1)。
            uint64_t x = d->noise_seed;
            x ^= x << 13;
            x ^= x >> 7;
            x ^= x << 17;
            d->noise_seed = x;
            int32_t rv = (int32_t)(uint32_t)(x >> 32);
            gyro_rev[i] = (double)rv * ((double)RINGCON_GYRO_NOISE_RPS / 2147483648.0);
        }
        if (!d->noise_logged) {
            d->noise_logged = 1;
            rt_log("[HLE_INFO] ringcon-hid: Joy-Con %s still; publishing a %.3f rev/s gyro noise floor "
                   "(the game's leg calibration needs live gyro deltas)", side_name(d->side),
                   (double)RINGCON_GYRO_NOISE_RPS);
        }
    } else {
        for (int i = 0; i < 3; i++) gyro_rev[i] -= d->gyro_bias[i];
    }

    double gyro[3] = {gyro_rev[0] * RINGCON_TWO_PI, gyro_rev[1] * RINGCON_TWO_PI,
                      gyro_rev[2] * RINGCON_TWO_PI};
    if (g_motion[d->side]) motion_feed(g_motion[d->side], acc, gyro, now_ns);
}

// 解析一帧 0x30 报告并发布快照。n 是有效字节数（不含 Report ID 之后可能的多余填充）。
static void handle_report(JoyDev *d, const uint8_t *buf, int n) {
    const uint8_t *r = trim_report(buf, &n);
    // 0x31（红外模式报告）的前 49 字节与 0x30 的按键/摇杆/六轴布局兼容
    // （yuzu 的 JoyconPoller::ReadNfcIRMode 直接复用 ReadActiveMode），因此红外
    // 会话期间游戏界面仍能收到按键和体感；只是不能再从 39..40 读 Ring-Con 压力
    // （那是外部总线覆盖到 0x30 第三帧 accel-Y 的字段，0x31 模式下没有）。
    if (n < 0x28 || (r[0] != 0x30 && r[0] != 0x31)) return;
    int is_standard = r[0] == 0x30;

    uint64_t buttons = 0;
    int32_t sx = 0, sy = 0;

    if (d->side == RINGCON_SIDE_LEFT) {
        // 左手柄按键：report[5] 是方向键/L/ZL，report[4] 共享 Minus/Capture/StickL。
        if (r[5] & 0x01) buttons |= 1ull << 15;   // Down
        if (r[5] & 0x02) buttons |= 1ull << 13;   // Up
        if (r[5] & 0x04) buttons |= 1ull << 14;   // Right
        if (r[5] & 0x08) buttons |= 1ull << 12;   // Left
        if (r[5] & 0x40) buttons |= 1ull << 6;    // L
        if (r[5] & 0x80) buttons |= 1ull << 8;    // ZL
        if (r[4] & 0x01) buttons |= 1ull << 11;   // Minus
        if (r[4] & 0x08) buttons |= 1ull << 4;    // StickL
        uint16_t raw_x = (uint16_t)((uint16_t)r[6] | (((uint16_t)r[7] & 0x0Fu) << 8));
        uint16_t raw_y = (uint16_t)(((uint16_t)r[7] >> 4) | ((uint16_t)r[8] << 4));
        sx = stick_axis(raw_x, d->stick_center[0], d->stick_min[0], d->stick_max[0]);
        sy = stick_axis(raw_y, d->stick_center[1], d->stick_min[1], d->stick_max[1]);
    } else {
        // 右手柄按键：report[3] 是 Y/X/B/A/SR/SL/R/ZR，report[4] 共享 Plus/StickR/Home。
        if (r[3] & 0x01) buttons |= 1ull << 3;    // Y
        if (r[3] & 0x02) buttons |= 1ull << 2;    // X
        if (r[3] & 0x04) buttons |= 1ull << 1;    // B
        if (r[3] & 0x08) buttons |= 1ull << 0;    // A
        if (r[3] & 0x40) buttons |= 1ull << 7;    // R
        if (r[3] & 0x80) buttons |= 1ull << 9;    // ZR
        if (r[4] & 0x02) buttons |= 1ull << 10;   // Plus
        if (r[4] & 0x04) buttons |= 1ull << 5;    // StickR
        uint16_t raw_x = (uint16_t)((uint16_t)r[9] | (((uint16_t)r[10] & 0x0Fu) << 8));
        uint16_t raw_y = (uint16_t)(((uint16_t)r[10] >> 4) | ((uint16_t)r[11] << 4));
        sx = stick_axis(raw_x, d->stick_center[0], d->stick_min[0], d->stick_max[0]);
        sy = stick_axis(raw_y, d->stick_center[1], d->stick_min[1], d->stick_max[1]);
    }

    uint64_t now = kern_now_ns();
    feed_motion(d, r, now);

    int16_t force = 0;
    int ring_now = 0;
    // 压力值占 39..40 两个字节，短报告（<41 字节）时宁可不发布，也不越界读取。
    if (is_standard && d->side == RINGCON_SIDE_RIGHT && d->ring_enabled &&
        n >= (int)RINGCON_FORCE_OFFSET + 2) {
        force = rd16(r + RINGCON_FORCE_OFFSET);
        ring_now = 1;
    }

    int first_ring = 0;
    int first_sq = 0, first_pull = 0;
    int ring_moved = 0;
    int16_t idle = 0;
    int cal_wait = 0, cal_lo = 0, cal_hi = 0;
    // F7 推压满格标定窗口的结束标志（锁内计算，解锁后再打印日志，避免持锁写日志）。
    int calpeak_done = 0, calpeak_rise = 0, calpeak_kept = 0;
    // 外部总线假死看门狗：本帧触发时记录冻结的力值，解锁后再打印日志。
    int frozen_trigger = 0, frozen_force = 0;

    plat_mutex_lock(&g_lock);
    SideState *st = &g_side[d->side];
    uint64_t prev_buttons = st->buttons;
    st->connected = 1;
    st->buttons = buttons;
    st->stick_x = sx;
    st->stick_y = sy;
    st->reports++;
    if (ring_now) {
        st->ring_raw_seen = 1;   // 热键校准的前提：至少收到过一帧真实压力值
        st->ring_sample_ns = now;
        if (!st->ring_valid) {
            // 《健身环大冒险》适配：idle 零点防误锁（常量说明见文件顶部的 RINGCON_IDLE_*）。
            // 只要最近 4 帧原始压力值都落在 RINGCON_IDLE_MIN..RINGCON_IDLE_MAX、且极差
            // < RINGCON_IDLE_SPREAD，就把 4 帧均值锁成零点；否则继续等待（玩家正捏着/推着
            // 健身环时不会误锁）。实机静止零点约 2788..2868，4 帧（约 66 ms）即可锁定。
            st->ring_cal[st->ring_cal_pos] = force;
            st->ring_cal_pos = (st->ring_cal_pos + 1) % RINGCON_IDLE_LOCK_FRAMES;
            if (st->ring_cal_n < RINGCON_IDLE_LOCK_FRAMES) st->ring_cal_n++;
            if (st->ring_cal_n == RINGCON_IDLE_LOCK_FRAMES) {
                int sum = 0, lo = st->ring_cal[0], hi = st->ring_cal[0];
                for (int i = 0; i < RINGCON_IDLE_LOCK_FRAMES; i++) {
                    int v = st->ring_cal[i];
                    if (v < lo) lo = v;
                    if (v > hi) hi = v;
                    sum += v;
                }
                if (hi - lo < RINGCON_IDLE_SPREAD && lo >= RINGCON_IDLE_MIN && hi <= RINGCON_IDLE_MAX) {
                    int base = (sum + RINGCON_IDLE_LOCK_FRAMES / 2) / RINGCON_IDLE_LOCK_FRAMES;   // 4 帧均值（四舍五入）
                    st->ring_valid = 1;
                    st->ring_idle = (int16_t)base;
                    // 《健身环大冒险》适配：固定标准行程。零点锁定时只补默认值（1500/1800），
                    // 绝不再按历史峰值扩大量程 —— 这是“推压一开始有效、之后越来越没反应”的根因。
                    if (st->squeeze_range <= 0) st->squeeze_range = g_default_squeeze;
                    if (st->pull_range <= 0) st->pull_range = g_default_pull;
                    first_sq = (int)st->squeeze_range;
                    first_pull = (int)st->pull_range;
                    first_ring = 1;
                } else if (st->ring_cal_logs < 4) {
                    // 限流诊断：说明是“抖动太大”还是“不在静止区间”。等待期间不发布力度，
                    // 玩家松手后窗口自然变干净并锁定。
                    st->ring_cal_logs++;
                    cal_wait = 1, cal_lo = lo, cal_hi = hi;
                }
            }
        }
        // F7 推压满格标定窗口：ring_valid 时持续记录“相对 idle 的最大正增量”，
        // 2 秒截止后取窗口峰值作为新的 squeeze_range（至少 150、至多 8000）。
        // 这里不再跟踪任何历史 min/max，旧实现的“峰值撑大量程”逻辑已彻底移除。
        if (st->ring_calpeak_active) {
            if (!st->ring_valid) {
                st->ring_calpeak_active = 0;   // 零点被 F6/F9 重置：本次标定作废
            } else {
                int rise = (int)force - (int)st->ring_idle;
                if (rise > st->ring_calpeak_rise) st->ring_calpeak_rise = rise;
                if (now >= st->ring_calpeak_deadline_ns) {
                    st->ring_calpeak_active = 0;
                    calpeak_done = 1;
                    calpeak_rise = st->ring_calpeak_rise;
                    if (calpeak_rise >= RINGCON_CAL_MIN_RISE) {
                        // 上限保护：原始 s16 增量再大也不把整个行程撑到离谱的值。
                        int adopt = calpeak_rise > RINGCON_RANGE_MAX ? RINGCON_RANGE_MAX : calpeak_rise;
                        st->squeeze_range = adopt;
                        calpeak_kept = adopt;
                    } else {
                        calpeak_kept = st->squeeze_range > 0 ? (int)st->squeeze_range : g_default_squeeze;
                    }
                }
            }
        }
        // ---- 外部总线假死看门狗（《健身环大冒险》适配，2026-12-02 实机反馈） ----
        // 真实 Ring-Con 即使平放静止，应变片 ADC 每秒也有 ±1..4 的自然热噪声跳动；
        // 轮询开启后若连续 RINGCON_FROZEN_FRAMES（120）帧原始 force 一比特未变
        // （完全卡在同一整数，或 0），说明 MCU 外部轮询已断流（假死）。此时作废零点
        // 并置位重新握手请求；真正的 ring_setup 由 device_thread 在安全点执行
        // （不能在本函数里调用：handle_report 可能正被 ring_setup 的等待窗口调用，
        // 递归重入会破坏 MCU 会话状态）。
        // 不依赖 ring_valid：握手后恒为 0 的样本无法锁零点，但同样必须被看门狗检测。
        // 真实变化样本才清除连续冻结恢复计数；仅握手成功不能证明压力通道已恢复。
        {
            // 压力值相对上次观测发生变化即证明通道恢复；不能依赖 frozen_run>0，
            // 因为触发重握手时 frozen_run 会先清零。
            if (force != st->ring_frozen_last) d->ring_stall_recoveries = 0;
            if (st->ring_frozen_run > 0 && force == st->ring_frozen_last) {
                if (st->ring_frozen_run < 1000000) st->ring_frozen_run++;
            } else {
                st->ring_frozen_last = force;   // 新值（含从施力回到静止）：重新计数
                st->ring_frozen_run = 1;
            }
            // 3 秒限流：持续假死时每 3 秒最多重新握手一次，避免刷屏和频繁打断输入。
            if (st->ring_frozen_run >= RINGCON_FROZEN_FRAMES &&
                now >= st->ring_reinit_last_ns + RINGCON_REINIT_COOLDOWN_NS) {
                st->ring_reinit_last_ns = now;
                st->ring_frozen_run = 0;
                st->ring_valid = 0;             // 作废零点，重新走 4 帧自动锁定
                st->ring_raw_seen = 0;          // F6 不得在恢复前使用冻结样本
                st->ring_calpeak_active = 0;    // 冻结期间的推压标定同样作废
                if (d->ring_stall_recoveries < 3) d->ring_stall_recoveries++;
                d->ring_enabled = 0;           // 安全点重握手前暂停压力解析/发布
                frozen_trigger = 1;
                frozen_force = (int)force;
                d->ring_watchdog_reinit = 1;    // 右线程：稍后在 device_thread 重新握手
            }
        }
        st->ring_raw = force;
        idle = st->ring_idle;
        ring_moved = st->ring_valid && (force > st->ring_idle + 150 || force < st->ring_idle - 150);
    }
    st->ring_ready = d->ring_enabled;
    plat_mutex_unlock(&g_lock);

    // 《健身环大冒险》适配：右手柄线程每个 0x30 报告轮询一次 F5/F6/F7/F9 热键
    // （约 60 Hz，上升沿触发；只有游戏窗口聚焦时生效）。放在解锁之后调用：热键处理
    // 内部会自己加 g_lock，也保证它读取的是本帧刚写入的 ring_raw。
    ringcon_hotkeys_poll(d);

    // 外部总线假死看门狗：用户要求的固定日志。下一轮 device_thread 会重新执行
    // MCU 外部总线初始化（0x22 -> 0x21 -> 0x59 -> 0x5C -> 0x5A），玩家无需重启游戏。
    if (frozen_trigger)
        rt_log("[HLE_WARN] ringcon-hid: Ring-Con force frozen at %d for 2 s; re-initializing MCU polling",
               frozen_force);

    if (!d->logged_first_report) {
        d->logged_first_report = 1;
        // 诊断：同时打印候选偏移 38 与 39 的 s16 值。正确的一组应是
        // 39..40（第三 IMU 帧的 accel Y 字段，静止约 2280）；38..39 会混入
        // 第三帧 accel X 的高字节，数值通常完全不对。0x30 报告实际为 49 字节，
        // 这里仍做长度保护，避免短报告越界。
        int cand38 = n >= 40 ? rd16(r + 38) : 0;
        int cand39 = n >= 41 ? rd16(r + 39) : 0;
        rt_log("[HLE_INFO] ringcon-hid: Joy-Con %s first 0x30 report: buttons=%#llx stick=(%d,%d) "
               "force@38..39=%d force@39..40=%d (using 39)", side_name(d->side),
               (unsigned long long)buttons, sx, sy, d->side == RINGCON_SIDE_RIGHT ? cand38 : 0,
               d->side == RINGCON_SIDE_RIGHT ? cand39 : 0);
    }
    if (first_ring)
        rt_log("[HLE_INFO] ringcon-hid: Ring-Con idle force=%d; fixed travel squeeze +%d / pull -%d "
               "(no peak expansion; F6 zero / F7 squeeze calibration / F9 reset)", (int)idle,
               first_sq, first_pull);
    // F7 标定窗口结束：打印最终采用的行程，实机上可以通过这一行确认标定是否成功。
    if (calpeak_done) {
        if (calpeak_rise >= RINGCON_CAL_MIN_RISE)
            rt_log("[HLE_INFO] ringcon-hid: [F7] calibrated squeeze range = %d "
                   "(peak rise over idle = %d; full squeeze now reaches 1.0)", calpeak_kept,
                   calpeak_rise);
        else
            rt_log("[HLE_WARN] ringcon-hid: [F7] squeeze calibration got only %d (need >= %d); "
                   "keeping squeeze range %d", calpeak_rise, RINGCON_CAL_MIN_RISE, calpeak_kept);
    }
    if (cal_wait)
        rt_log("[HLE_INFO] ringcon-hid: Ring-Con idle zero not locked yet: last 2 raw samples %d..%d "
               "(need %d..%d with spread < %d); let the ring rest", cal_lo, cal_hi,
               RINGCON_IDLE_MIN, RINGCON_IDLE_MAX, RINGCON_IDLE_SPREAD);
    // 《健身环大冒险》诊断：安装指南的说明页（cSequenceState_LegConSlow 里的
    // cCalibrationState_Explain，见 main+0x461230 / main+0x463670）在真机上是
    // “读完说明后按 A 关闭消息窗口”才进入下一步。若按键按下了但页面不推进，
    // 这一行可以区分：
    //   1) 日志里没有 button down —— 蓝牙报告里没有该按键，输入链路问题；
    //   2) 日志里有 button down 但页面不动 —— 门控在游戏逻辑（六轴/静立标定）。
    // 只在“按下沿”打印，300 ms 内最多一行，按住不放不会刷屏。
    if (buttons && buttons != prev_buttons && now >= d->next_button_log_ns) {
        d->next_button_log_ns = now + 300000000ull;
        rt_log("[HLE_INFO] ringcon-hid: %s button down mask=%#llx (A=%d B=%d X=%d Y=%d "
               "L=%d R=%d ZL=%d ZR=%d Plus=%d Minus=%d StickL=%d StickR=%d)",
               side_name(d->side), (unsigned long long)buttons,
               (int)((buttons >> 0) & 1), (int)((buttons >> 1) & 1),
               (int)((buttons >> 2) & 1), (int)((buttons >> 3) & 1),
               (int)((buttons >> 6) & 1), (int)((buttons >> 7) & 1),
               (int)((buttons >> 8) & 1), (int)((buttons >> 9) & 1),
               (int)((buttons >> 10) & 1), (int)((buttons >> 11) & 1),
               (int)((buttons >> 4) & 1), (int)((buttons >> 5) & 1));
    }
    // 《健身环大冒险》适配：按键状态一变化（按下或抬起沿）就立刻刷新一次 guest
    // 可见的 Npad Lifo，而不是等 HID 采样线程的下一个 8 ms 周期。
    // 为什么需要：视频播放/场景切换（右上角“保存中”）期间游戏轮询会临时降频，
    // 125 Hz 采样线程写出的最新样本可能正好落在游戏两次读取之间；蓝牙报告线程
    // 在这里同步写一次，能把按 A 关说明窗、按 + 跳过视频这类操作立即发布出去。
    // 注意：本函数在 g_lock 之外调用（handle_report 已在上面解锁），
    // hid_push_input_sample 内部会重新加锁，与采样线程串行，不会破坏 Lifo 顺序。
    if (buttons != prev_buttons) hid_push_input_sample_now();
    // 每 5 秒一次低频诊断：只在有按键/明显摇杆/明显压力变化时打印，避免刷日志。
    if (now >= d->next_log_ns) {
        d->next_log_ns = now + 5000000000ull;
        if (buttons || sx > 8000 || sx < -8000 || sy > 8000 || sy < -8000 || ring_moved)
            rt_log("[RingCon] %s: buttons=%#llx stick=(%d,%d)%s%d", side_name(d->side),
                   (unsigned long long)buttons, sx, sy, ring_now ? " force=" : "",
                   ring_now ? (int)force : 0);
    }
}

// ---- 《健身环大冒险》适配：红外相机（TeraPlugin / 心率） ------------------------------
//
// 协议来源（均为只读参考，代码为独立重写）：
//   - pineapple-src input_common/helpers/joycon_protocol/irs.cpp：MCU 命令顺序
//     （DisableRingCon -> SetReportMode(0x31) -> EnableMCU -> Standby -> IR ->
//      ConfigureIR -> WriteRegistersStep1/2）与 0x31 分片格式；
//   - jc_toolkit（MIT）：寄存器值、0x11/0x03 ACK 报文、300 字节分片；
//   - CTCaer Nintendo_Switch_Reverse_Engineering（MIT）：hand analysis 需要的
//     寄存器 0x0009=7 与阈值 0x0020=0x10。
//
// 数据流：
//   MCU IR mode 0x08（Silhouette）/0x09（TeraImage）/0x0A（两者）下，相机直接把
//   jaimev2 ROK 插件包放进 0x31 报告的 300 字节数据片。台架（ipc_irs.c）把每一片
//   原样写进 irsensor 共享内存的 TeraPlugin Lifo；游戏自己的 jaimev2 解码器与
//   心率算法完全照常运行。驱动不做任何解码/合成，因此这里不存在“假心率”。

// 读取一个可选的十六进制/十进制环境变量（cfg_get 同时支持 xc3.ini 与进程环境）。
static unsigned ir_env_u32(const char *name, unsigned def, unsigned lo, unsigned hi) {
    const char *s = cfg_get(name);
    if (!s || !*s) return def;
    char *end = NULL;
    long v = strtol(s, &end, 0);
    if (end == s || *end || v < (long)lo || v > (long)hi) {
        rt_log("[HLE_WARN] ringcon-hid: %s=%s is not an integer in %u..%u; using %#x", name, s, lo, hi, def);
        return def;
    }
    return (unsigned)v;
}

// HandAnalysis 主机模式 -> MCU IR 模式。公开资料只给出了相机端模式名
// （Silhouette=0x08 / TeraImage=0x09 / SilhouetteTeraImage=0x0A），服务端没有文档；
// 这里按“分析类型”一一对应。可用 XC3_IR_MCU_MODE 强制覆盖，方便实机排查：
//   TeraPlugin mode 5 (Silhouette)          -> 0x08
//   TeraPlugin mode 6 (Image)               -> 0x09
//   TeraPlugin mode 7 (SilhouetteAndImage)  -> 0x0A
//   TeraPlugin mode 0xA (SilhouetteOnly)    -> 0x08
static unsigned ir_cam_mode_for_host(unsigned host) {
    unsigned ov = ir_env_u32("XC3_IR_MCU_MODE", 0, 0, 0xFF);
    if (ov >= 2 && ov <= 0x0A) return ov;
    switch (host) {
    case 6: return 0x09;
    case 7: return 0x0A;
    case 5:
    case 0x0A:
    default: return 0x08;
    }
}

// 发送一个 0x01（Rumble + SubCommand）报告，不等待回复。用于 MCU 配置/寄存器写入。
static int ir_write_output01(JoyDev *d, uint8_t sub, const uint8_t *data, unsigned n) {
    if (n > 0x26) return 0;
    uint8_t *o = d->out_buf;
    memset(o, 0, sizeof d->out_buf);
    o[0] = 0x01;
    o[1] = (uint8_t)(d->counter++ & 0x0F);
    static const uint8_t neutral_vib[8] = {0x00, 0x01, 0x40, 0x40, 0x00, 0x01, 0x40, 0x40};
    memcpy(o + 2, neutral_vib, sizeof neutral_vib);
    o[10] = sub;
    if (n) memcpy(o + 11, data, n);
    return dev_write(d, o, d->out_len) >= 0;
}

// 发送一个 0x11（MCU 数据）报告。payload 最多 36 字节，CRC 覆盖 [11..46]，
// [47]=CRC、[48]=0xFF（与 jctool/yuzu 的 0x11 报文一致）。
static int ir_write_output11(JoyDev *d, uint8_t sub, const uint8_t *payload, unsigned n) {
    if (n > 36) return 0;
    uint8_t o[JOYCON_HID_BUF_MAX];
    memset(o, 0, sizeof o);
    o[0] = 0x11;
    o[1] = (uint8_t)(d->counter++ & 0x0F);
    o[10] = sub;
    if (n) memcpy(o + 11, payload, n);
    o[47] = mcu_crc8(o + 11, 36);
    o[48] = 0xFF;
    return dev_write(d, o, d->out_len) >= 0;
}

// 读取 0x21 回复，直到回复数据区的第一个字节命中 accept[] 集合。
// 返回 1=命中，0=超时，-1=设备错误。期间收到的 0x30/0x31 报告照常解析
// （0x31 数据片必须 ACK，否则 MCU 会在寄存器配置阶段停流）。
static int ir_wait_reply_set(JoyDev *d, uint8_t echo_sub, const uint8_t *accept, unsigned naccept,
                             uint64_t timeout_ns) {
    uint64_t deadline = kern_now_ns() + timeout_ns;
    for (;;) {
        uint64_t now = kern_now_ns();
        if (now >= deadline) return 0;
        uint64_t left_ms = (deadline - now) / 1000000ull;
        DWORD wait_ms = left_ms < 1 ? 1 : left_ms > 20 ? 20 : (DWORD)left_ms;
        int got = dev_read(d, d->in_buf, d->in_len, wait_ms);
        if (got < 0) return -1;
        if (got <= 0) continue;
        int len = got;
        const uint8_t *r = trim_report(d->in_buf, &len);
        if (len >= 0x10 && r[0] == 0x21) {
            // 诊断：IR 初始化命令的回复在部分固件上与普通子命令回复的 echo/数据
            // 布局不同。这里把前几次 0x21 回复原样打印出来（echo + 数据区前 8 字节），
            // 失败时可以直接看出固件到底回了什么，而不是只看到超时。
            if (len >= 0x17 && d->ir_reply_logs < 8) {
                d->ir_reply_logs++;
                rt_log("[RingCon] right: IR 0x21 reply echo=%02x data=%02x %02x %02x %02x %02x %02x %02x %02x",
                       r[0x0E], r[0x0F], r[0x10], r[0x11], r[0x12], r[0x13], r[0x14], r[0x15], r[0x16]);
            }
            if (r[0x0E] == echo_sub) {
                for (unsigned i = 0; i < naccept; i++) {
                    if (r[0x0F] == accept[i]) return 1;
                }
            }
        } else if (len >= 0x28 && r[0] == 0x31) {
            ir_note_report(d, r, len);
        } else if (len >= 0x28 && r[0] == 0x30) {
            handle_report(d, r, len);
        }
    }
}

// MCU 状态请求（0x11 报告 + 子命令 0x01）。jctool 的这一步不写 CRC/0xFF 尾部
// （整个载荷保持 memset 的 0），与分片 ACK（0x03）的 0x11 报告不同；照抄其真实报文。
static int ir_send_mcu_status(JoyDev *d) {
    uint8_t o[JOYCON_HID_BUF_MAX];
    memset(o, 0, sizeof o);
    o[0] = 0x11;
    o[1] = (uint8_t)(d->counter++ & 0x0F);
    o[10] = 0x01;   // 请求 MCU 状态
    return dev_write(d, o, d->out_len) >= 0;
}

// 等待 0x31 状态报告里的 MCU 模式等于 mode。
// 0x31 状态报告布局（jctool）：[49]=0x01 状态类型，[56]=当前 MCU 模式。
static int ir_wait_mcu_mode(JoyDev *d, uint8_t mode, uint64_t timeout_ns) {
    uint64_t deadline = kern_now_ns() + timeout_ns;
    uint64_t next_req = 0;
    int last_mode = -1;
    for (;;) {
        uint64_t now = kern_now_ns();
        if (now >= deadline) {
            // 超时也打印最后看到的模式，区分“命令被忽略（仍为 1）”和“进了别的状态”。
            if (last_mode >= 0)
                rt_log("[RingCon] right: MCU mode query timed out: last state report mode=%d (wanted %u)",
                       last_mode, mode);
            return 0;
        }
        if (now >= next_req) {
            if (!ir_send_mcu_status(d)) return -1;
            next_req = now + 200000000ull;   // 200 ms 重发一次状态请求
        }
        uint64_t left_ms = (deadline - now) / 1000000ull;
        DWORD wait_ms = left_ms < 1 ? 1 : left_ms > 20 ? 20 : (DWORD)left_ms;
        int got = dev_read(d, d->in_buf, d->in_len, wait_ms);
        if (got < 0) return -1;
        if (got <= 0) continue;
        int len = got;
        const uint8_t *r = trim_report(d->in_buf, &len);
        if (len >= 0x3A && r[0] == 0x31) {
            if (r[49] == 0x01) {
                last_mode = r[56];
                if (last_mode == mode) {
                    // jctool 的注释：状态报告 [52..53] 与 [54..55] 是 MCU/IR 固件版本字。
                    // 记录一次，便于判断 Joy-Con 固件是否支持 hand analysis 模式。
                    rt_log("[RingCon] right: MCU entered mode %u (fw bytes %02x %02x %02x %02x)",
                           mode, r[52], r[53], r[54], r[55]);
                    return 1;
                }
            }
            ir_note_report(d, r, len);
        } else if (len >= 0x13 && r[0] == 0x21) {
            if (d->ir_reply_logs < 8) {
                d->ir_reply_logs++;
                rt_log("[RingCon] right: IR 0x21 reply (waiting for MCU mode %u) echo=%02x data=%02x %02x %02x %02x",
                       mode, r[0x0E], r[0x0F], r[0x10], r[0x11], r[0x12]);
            }
        } else if (len >= 0x28 && r[0] == 0x30) {
            handle_report(d, r, len);
        }
    }
}

// 给一片 0x31 数据发 ACK/请求（0x11/0x03，片号在报告的 [14]，CRC 覆盖 [11..46]）。
// 返回 1 表示 HID 写成功；0 表示写失败（调用方用于诊断/重试）。
static int ir_ack_frag(JoyDev *d, uint8_t frag) {
    uint8_t p[36];
    memset(p, 0, sizeof p);
    p[3] = frag;
    return ir_write_output11(d, 0x03, p, sizeof p);
}

// 写入一组 IR 寄存器（MCU 命令 0x23/0x04）。regs 是 {addr_lo, addr_hi, value}
// 的三元组序列（地址字节序与 jctool 的 u16 值一致，例如 map 0x002e -> 00 2e）。
// 命令之后按 jctool 的做法补一个 0x11/0x03 0x02 “请求 IR 状态”，再等 0x21
// 回复的数据首字节为 0x13（寄存器已生效）或 0x23（中间状态）。
static int ir_write_regs_step(JoyDev *d, const uint8_t *regs, unsigned nreg) {
    if (nreg < 1 || nreg > 9) return 0;
    static const uint8_t accept[2] = {0x13, 0x23};
    for (int attempt = 0; attempt < 3; attempt++) {
        uint8_t cfg[0x26];
        memset(cfg, 0, sizeof cfg);
        cfg[0] = 0x23;   // MCUCommand::ConfigureIR
        cfg[1] = 0x04;   // MCUSubCommand::WriteDeviceRegisters
        cfg[2] = (uint8_t)nreg;
        unsigned off = 3;
        for (unsigned i = 0; i < nreg; i++) {
            cfg[off++] = regs[i * 3 + 0];
            cfg[off++] = regs[i * 3 + 1];
            cfg[off++] = regs[i * 3 + 2];
        }
        cfg[37] = mcu_crc8(cfg + 1, 36);
        if (!ir_write_output01(d, 0x21, cfg, sizeof cfg)) return 0;

        uint8_t query[36];
        memset(query, 0, sizeof query);
        query[0] = 0x02;   // “IR mode status” 查询（jctool 在等待 ack 前必须发送）
        ir_write_output11(d, 0x03, query, sizeof query);

        int r = ir_wait_reply_set(d, 0x21, accept, sizeof accept, RINGCON_IR_ACK_TIMEOUT_NS);
        if (r > 0) return 1;
        if (r < 0) return 0;
        rt_log("[RingCon] right: IR register step timed out (attempt %d/%d, %u regs); retrying",
               attempt + 1, 3, nreg);
    }
    return 0;
}

// IR MCU 版本的线上编码：u16 小端，高字节是版本号。
//   jctool：required FW 5.24 -> major 0x0500、minor 0x1800（线上字节 00 05 00 18）；
//   相机 0x31 状态报告里的 fw bytes 00 08 00 1b 也是同一编码（8.27）。
// 游戏 config（PackedTeraPluginProcessorConfig）里存的是“人类版本号” 8 / 27，
// 真实 irs 服务在发给相机前要左移 8 位；这里按同样规则转换。
static uint16_t ir_mcu_version_wire(unsigned v) {
    if (v > 0xFF) return (uint16_t)v;   // 已经是线上编码（如默认回退值 0x0500）
    return (uint16_t)(v << 8);
}

// 发送 ConfigureIR（0x23/0x01）：选择 MCU 红外模式与每个 blob 的分片数。
// 成功回复的数据首字节是 0x0b（jctool/yuzu 的 mode-set ack）。可重复调用，
// 用于“相机静默时换一个分片数重配”。
static int ir_send_configure_ir(JoyDev *d, uint8_t cam, uint8_t frags) {
    static const uint8_t mode_ok = 0x0b;
    uint8_t cfg[0x26];
    memset(cfg, 0, sizeof cfg);
    cfg[0] = 0x23;   // MCUCommand::ConfigureIR
    cfg[1] = 0x01;   // MCUSubCommand::SetDeviceMode
    cfg[2] = cam;
    cfg[3] = frags;
    // required MCU version：游戏要求 8.27（SDK RunHandAnalysis 固定值）。必须按
    // 线上格式写成 0x0800/0x1b00，而不是 0x0008/0x001b：相机固件用高字节比较
    // 版本，写错会退化成 0.0 或旧版协议，手部分析插件就不会输出 NERD 脉搏包。
    uint16_t wire_major = ir_mcu_version_wire(d->ir_mcu_major);
    uint16_t wire_minor = ir_mcu_version_wire(d->ir_mcu_minor);
    cfg[4] = (uint8_t)(wire_major & 0xFF);
    cfg[5] = (uint8_t)(wire_major >> 8);
    cfg[6] = (uint8_t)(wire_minor & 0xFF);
    cfg[7] = (uint8_t)(wire_minor >> 8);
    cfg[37] = mcu_crc8(cfg + 1, 36);
    for (int attempt = 0; attempt < 3; attempt++) {
        if (!ir_write_output01(d, 0x21, cfg, sizeof cfg)) return 0;
        int r = ir_wait_reply_set(d, 0x21, &mode_ok, 1, RINGCON_IR_ACK_TIMEOUT_NS);
        if (r > 0) return 1;
        if (r < 0) return 0;
        rt_log("[RingCon] right: ConfigureIR mode=0x%02x frags=0x%02x timed out (attempt %d/3); retrying",
               cam, frags, attempt + 1);
    }
    return 0;
}

// 直播式寄存器写（jctool 的 ir_sensor_config_live 做法）：只发 0x23/0x04 命令，
// 不等待 0x21 ack（实机日志显示相机在出流时回 0x03 并让 ack 超时），
// 留 30 ms 让 MCU 处理，同时继续解析/ACK 0x31 数据片。
// 返回 0 仅表示 HID 写失败。
static int ir_write_regs_step_soft(JoyDev *d, const uint8_t *regs, unsigned nreg) {
    if (nreg < 1 || nreg > 9) return 0;
    uint8_t cfg[0x26];
    memset(cfg, 0, sizeof cfg);
    cfg[0] = 0x23;   // MCUCommand::ConfigureIR
    cfg[1] = 0x04;   // MCUSubCommand::WriteDeviceRegisters
    cfg[2] = (uint8_t)nreg;
    unsigned off = 3;
    for (unsigned i = 0; i < nreg; i++) {
        cfg[off++] = regs[i * 3 + 0];
        cfg[off++] = regs[i * 3 + 1];
        cfg[off++] = regs[i * 3 + 2];
    }
    cfg[37] = mcu_crc8(cfg + 1, 36);
    if (!ir_write_output01(d, 0x21, cfg, sizeof cfg)) return 0;
    // 与初始配置一致的“请求 IR 模式状态”（0x11/0x03 0x02）。jctool 在等待
    // 寄存器 ack 之前必须发这一条，可能也是 MCU 提交/刷新寄存器配置的触发点。
    uint8_t query[36];
    memset(query, 0, sizeof query);
    query[0] = 0x02;
    ir_write_output11(d, 0x03, query, sizeof query);
    pump_reports(d, 30000000ull);
    return 1;
}

static int ir_write_regs_step_auto(JoyDev *d, const uint8_t *regs, unsigned nreg, int soft) {
    return soft ? ir_write_regs_step_soft(d, regs, nreg) : ir_write_regs_step(d, regs, nreg);
}

// 写入红外会话的全部寄存器（标准 step1/step2 + 手部分析专用寄存器）。
// soft=0：初始配置，逐条等待 0x13/0x23 ack（可靠但慢）。
// soft=1：运行中调参，使用 jctool 的 live 写法（不等待 ack，避免出流时被拒）。
static int ir_write_ir_registers_ex(JoyDev *d, int soft) {
    uint8_t regs1[9 * 3] = {
        0x00, 0x2E, (uint8_t)d->ir_res,
        0x01, 0x30, (uint8_t)(d->ir_exp & 0xFF),
        0x01, 0x31, (uint8_t)(d->ir_exp >> 8),
        0x01, 0x32, 0x00,                       // 手动曝光
        0x00, 0x10, (uint8_t)d->ir_leds,
        0x01, 0x2E, (uint8_t)((d->ir_gain & 0x0F) << 4),
        0x01, 0x2F, (uint8_t)((d->ir_gain & 0xF0) >> 4),
        0x00, 0x0E, (uint8_t)d->ir_exf,
        0x01, 0x43, 0xC8,                       // white pixel 阈值
    };
    if (!ir_write_regs_step_auto(d, regs1, 9, soft)) return 0;

    uint8_t regs2[8 * 3] = {
        0x00, 0x11, (uint8_t)(d->ir_led_int >> 8),
        0x00, 0x12, (uint8_t)(d->ir_led_int & 0xFF),
        0x00, 0x2D, 0x00,                       // 不翻转
        0x01, 0x67, (uint8_t)((d->ir_denoise >> 16) & 0xFF),
        0x01, 0x68, (uint8_t)((d->ir_denoise >> 8) & 0xFF),
        0x01, 0x69, (uint8_t)(d->ir_denoise & 0xFF),
        0x00, 0x04, (uint8_t)(d->ir_res == 0x69 ? 0x2D : 0x32),
        0x00, 0x07, 0x01,                       // finalize
    };
    if (!ir_write_regs_step_auto(d, regs2, 8, soft)) return 0;

    // hand analysis 专用寄存器（CTCaer 的寄存器表）：
    //   0x0009 = ir_reg09（5=普通图像, 6=图像+手部分析, 7=仅手部分析）
    //   0x0006 = 0（“更新缓冲”；实机包冻结时这一对 0x0006/0x000C 最可疑）
    //   0x000C = 2（可选，“更新手部分析缓冲”）
    //   0x0020 = ir_ha_thresh（手部分析阈值，默认 0x10）
    //   0x0007 = 1（finalize，寄存器才生效）
    // 0x07（ImageTransfer）是纯图像诊断模式，不写这批寄存器。
    if (d->ir_cam_mode != 0x07) {
        uint8_t regs_ha[6 * 3];
        unsigned nreg = 0;
        regs_ha[nreg * 3 + 0] = 0x00;
        regs_ha[nreg * 3 + 1] = 0x09;
        regs_ha[nreg * 3 + 2] = (uint8_t)d->ir_reg09;
        nreg++;
        regs_ha[nreg * 3 + 0] = 0x00;
        regs_ha[nreg * 3 + 1] = 0x06;
        regs_ha[nreg * 3 + 2] = 0x00;
        nreg++;
        if (d->ir_ha_buf) {
            regs_ha[nreg * 3 + 0] = 0x00;
            regs_ha[nreg * 3 + 1] = 0x0C;
            regs_ha[nreg * 3 + 2] = 0x02;
            nreg++;
        }
        regs_ha[nreg * 3 + 0] = 0x00;
        regs_ha[nreg * 3 + 1] = 0x20;
        regs_ha[nreg * 3 + 2] = (uint8_t)d->ir_ha_thresh;
        nreg++;
        regs_ha[nreg * 3 + 0] = 0x00;
        regs_ha[nreg * 3 + 1] = 0x07;
        regs_ha[nreg * 3 + 2] = 0x01;
        nreg++;
        if (!ir_write_regs_step_auto(d, regs_ha, nreg, soft) && !soft)
            rt_log("[HLE_WARN] ringcon-hid: hand-analysis registers (0x0009=%u, 0x000C=%s, "
                   "0x0020=%02x) were not acknowledged; continuing with the camera defaults",
                   d->ir_reg09, d->ir_ha_buf ? "2" : "default", d->ir_ha_thresh);
    }
    return 1;
}

static int ir_write_ir_registers(JoyDev *d) { return ir_write_ir_registers_ex(d, 0); }
static int ir_write_ir_registers_soft(JoyDev *d) { return ir_write_ir_registers_ex(d, 1); }

// 显式关闭 IR 模式（ConfigureIR 0x23/0x01，IR mode 0x02 = disable）。jctool 的
// TODO 指出应在关闭 MCU 前发这一条；否则相机会保留上一次的分析配置，下一次
// MCU 重入后会直接按旧配置出流，ConfigureIR 再被拒绝。best-effort：不要求 ack。
static void ir_disable_ir_mode(JoyDev *d) {
    uint8_t cfg[0x26];
    memset(cfg, 0, sizeof cfg);
    cfg[0] = 0x23;   // MCUCommand::ConfigureIR
    cfg[1] = 0x01;   // MCUSubCommand::SetDeviceMode
    cfg[2] = 0x02;   // IR mode: disable / no mode
    uint16_t wmaj = ir_mcu_version_wire(d->ir_mcu_major);
    uint16_t wmin = ir_mcu_version_wire(d->ir_mcu_minor);
    cfg[4] = (uint8_t)(wmaj & 0xFF);
    cfg[5] = (uint8_t)(wmaj >> 8);
    cfg[6] = (uint8_t)(wmin & 0xFF);
    cfg[7] = (uint8_t)(wmin >> 8);
    cfg[37] = mcu_crc8(cfg + 1, 36);
    if (ir_write_output01(d, 0x21, cfg, sizeof cfg)) {
        static const uint8_t mode_ok = 0x0b;
        ir_wait_reply_set(d, 0x21, &mode_ok, 1, 150000000ull);
    }
    rt_log("[RingCon] right: IR mode disable (0x23/0x01 mode=0x02) sent");
}

// 应用一个自适应变体。本版只做“运行中调寄存器”（jctool live 写法）：
// 实机日志证明 MCU 重入后 ConfigureIR 会被出流状态拒绝，反而把相机切到默认
// 全分辨率图像流，所以先不做模式/分片数切换，保持已经工作的 0x08 手部分析模式。
// 返回 1 表示寄存器命令已发出（软写不等待 ack）。
static int ir_apply_variant(JoyDev *d, const IrVariant *v) {
    if ((uint8_t)v->cam != (uint8_t)d->ir_cam_mode ||
        (uint8_t)v->frags != (uint8_t)d->ir_frag_total) {
        rt_log("[HLE_WARN] ringcon-hid: variant cam=0x%02x frags=0x%02x needs an IR mode switch; "
               "skipping in this build (mode switching is deferred)", v->cam, v->frags);
        return 0;
    }
    d->ir_res = v->res;
    d->ir_exp = v->exp ? v->exp : d->ir_exp_default;
    d->ir_gain = v->gain ? v->gain : d->ir_gain_default;
    d->ir_leds = (v->leds == 0xFF) ? d->ir_leds_default : v->leds;
    d->ir_led_int = (v->led_int == 0xFFFF) ? d->ir_led_int_default : v->led_int;
    // jctool：启用 LED 频闪（bit7）时应关闭外部光滤波（暗帧相减与频闪互斥）。
    d->ir_exf = (d->ir_leds & 0x80) ? 0x00 : d->ir_exf_default;
    d->ir_reg09 = v->reg09;
    d->ir_ha_buf = v->c2;
    return ir_write_ir_registers_soft(d);
}

// 传输诊断探针：用 ImageTransfer(0x07) 配置相机。0x07 是 jctool/yuzu 完整验证过的
// 图像传输模式；如果它在我们的运行时里也收不到任何 0x31 数据片，就说明问题在
// MCU/HID 传输层（请求/ACK/读帧），而不是手部分析插件。探针期间只统计，不向游戏
// 转发；结束后相机停在 0x07，由调用方立即重配成手部分析模式。
// 返回探针期间收到的数据片数量。
static unsigned ir_probe_transport(JoyDev *d, uint8_t cam, uint8_t frags, uint64_t timeout_ns) {
    uint8_t saved_cam = (uint8_t)d->ir_cam_mode;
    uint8_t saved_frags = (uint8_t)d->ir_frag_total;
    unsigned saved_major = d->ir_mcu_major;
    unsigned saved_minor = d->ir_mcu_minor;
    // 探针刻意使用 jctool/yuzu 在实机上验证过的 5.24 要求版本，保证 0x07 图像
    // 配置与它们逐字节一致；手部分析配置仍用游戏提供的 8.27。
    d->ir_mcu_major = RINGCON_IR_MCU_MAJOR;
    d->ir_mcu_minor = RINGCON_IR_MCU_MINOR;
    d->ir_cam_mode = cam;         // ir_write_ir_registers 依据它决定是否写手部分析寄存器
    d->ir_frag_total = frags;
    d->ir_probe_active = 1;
    d->ir_probe_frags = 0;
    d->ir_last_frag = 0xFF;
    int cfg_ok = ir_send_configure_ir(d, cam, frags);
    int reg_ok = cfg_ok ? ir_write_ir_registers(d) : 0;
    if (reg_ok) {
        uint64_t now = kern_now_ns();
        uint64_t deadline = now + timeout_ns;
        uint64_t next_req = now + 200000000ull;
        if (ir_ack_frag(d, 0)) d->ir_last_req_ns = now;
        while (kern_now_ns() < deadline) {
            int got = dev_read(d, d->in_buf, d->in_len, 20);
            if (got < 0) break;
            if (got > 0) {
                int len = got;
                const uint8_t *r = trim_report(d->in_buf, &len);
                if (len >= 0x28 && r[0] == 0x31) ir_note_report(d, r, len);
                else if (len >= 0x28 && r[0] == 0x30) handle_report(d, r, len);
            }
            if (d->ir_probe_frags > 0) break;   // 链路已验证，不必等满
            uint64_t t = kern_now_ns();
            if (t >= next_req) {
                if (ir_ack_frag(d, (d->ir_last_frag == 0xFF) ? 0 : (uint8_t)d->ir_last_frag))
                    d->ir_last_req_ns = t;
                next_req = t + 200000000ull;
            }
        }
    }
    rt_log("[HLE_INFO] ringcon-hid: IR transport probe (ImageTransfer mode=0x%02x frags=0x%02x): "
           "%s; fragments=%u empty_reports=%u", cam, frags,
           !cfg_ok ? "ConfigureIR failed"
                   : (!reg_ok ? "register writes failed"
                              : (d->ir_probe_frags ? "camera streams" : "no data")),
           d->ir_probe_frags, d->ir_empty_reports);
    d->ir_probe_active = 0;
    d->ir_cam_mode = saved_cam;    // 恢复目标模式，后续 ConfigureIR 重新下发
    d->ir_frag_total = saved_frags;
    d->ir_mcu_major = saved_major;
    d->ir_mcu_minor = saved_minor;
    d->ir_last_frag = 0xFF;
    d->ir_last_req_ns = 0;
    return d->ir_probe_frags;
}

// 初始化失败/设备断开时的统一出口：标记失败、通知 irs 服务（让游戏回退），
// 并尽力把 MCU/报告模式恢复成 Ring-Con 轮询所需的状态。
static void ir_restore_after_ir(JoyDev *d, int hard) {
    d->ir_session = 0;
    d->ir_stream_ready = 0;                        // 先停止向游戏转发
    if (!hard && d->h) {
        ir_disable_ir_mode(d);                     // 先显式关 IR 模式（jctool 的 TODO）
        uint8_t off = 0;
        send_sub(d, 0x22, &off, 1, NULL, 0);      // 关闭 MCU（同时停止 IR/NFC）
        uint8_t m30 = 0x30;
        send_sub(d, 0x03, &m30, 1, NULL, 0);      // 回到标准 0x30 报告
        pump_reports(d, 50000000ull);
    }
    d->ir_comm = 0;                                // 之后不再需要 ACK 0x31
    d->mcu_ready = 0;                              // 下一次由 ring_setup 重新 0x22/0x21/0x59...
    d->ring_enabled = 0;
    d->next_ring_try_ns = kern_now_ns();           // 外循环立即重试 Ring-Con
    // 失败状态（3）保留给服务端读取；正常停止回到 idle（0）。
    plat_mutex_lock(&g_ir_request_lock);
    if (__atomic_load_n(&g_ir_state, __ATOMIC_RELAXED) != 3 &&
        !__atomic_load_n(&g_ir_want, __ATOMIC_ACQUIRE))
        __atomic_store_n(&g_ir_state, 0, __ATOMIC_RELEASE);
    plat_mutex_unlock(&g_ir_request_lock);
}

// 声明位于失败出口之前：过期会话的失败不能清除/覆盖更新的 IR 请求。
static int ir_cancelled(JoyDev *d);
static int ir_request_is_current(const JoyDev *d);

// 检查序号与提交失败必须在同一临界区，不能在检查之后被 begin/end 插入。
// 此锁不覆盖 HID 命令/等待，避免设备线程长时间阻塞服务端登记请求。
static int ir_commit_failure(JoyDev *d) {
    plat_mutex_lock(&g_ir_request_lock);
    int current = ir_request_is_current(d);
    if (current) {
        __atomic_store_n(&g_ir_want, 0, __ATOMIC_RELEASE);
        __atomic_store_n(&g_ir_state, 3, __ATOMIC_RELEASE);
        g_ir_wait_right_deadline_ns = 0;
        irs_hle_tera_fail();
    }
    plat_mutex_unlock(&g_ir_request_lock);
    return current;
}

static int ir_expire_waiting_request(void) {
    uint64_t now = kern_now_ns();
    int expired = 0;
    plat_mutex_lock(&g_ir_request_lock);
    uint64_t deadline = g_ir_wait_right_deadline_ns;
    if (__atomic_load_n(&g_ir_want, __ATOMIC_ACQUIRE) &&
        !__atomic_load_n(&g_ir_right_connected, __ATOMIC_ACQUIRE) && deadline && now >= deadline) {
        __atomic_store_n(&g_ir_want, 0, __ATOMIC_RELEASE);
        __atomic_store_n(&g_ir_state, 3, __ATOMIC_RELEASE);
        g_ir_wait_right_deadline_ns = 0;
        irs_hle_tera_fail();
        expired = 1;
    }
    plat_mutex_unlock(&g_ir_request_lock);
    if (expired)
        rt_log("[HLE_WARN] ringcon-hid: IR request expired after 30 s waiting for the right Joy-Con; "
               "camera marked unavailable");
    return expired;
}

static void ir_fail_session(JoyDev *d, const char *why) {
    if (!ir_commit_failure(d)) {
        ir_cancelled(d);
        return;
    }
    rt_log("[HLE_WARN] ringcon-hid: IR session failed (%s); host mode=%u cam mode=%u; "
           "camera marked unavailable so the game can fall back", why, d->ir_host_mode, d->ir_cam_mode);
    ir_restore_after_ir(d, 0);
}

// 读错误导致的失败：HID 句柄已经不可用，不再尝试发恢复命令（hard=1）。
static void ir_hard_fail(JoyDev *d, const char *why) {
    if (!ir_commit_failure(d)) {
        ir_restore_after_ir(d, 1);   // 句柄已坏，即使请求过期也不能尝试软恢复命令
        return;
    }
    rt_log("[HLE_WARN] ringcon-hid: IR session aborted (%s, GetLastError=%lu); "
           "camera marked unavailable", why, d->last_error);
    ir_restore_after_ir(d, 1);
}

// 初始化/流循环只允许当前仍有效的请求继续；序号变化代表停止或新模式请求已取代它。
static int ir_request_is_current(const JoyDev *d) {
    return __atomic_load_n(&g_ir_want, __ATOMIC_ACQUIRE) &&
           __atomic_load_n(&g_ir_request_seq, __ATOMIC_ACQUIRE) == d->ir_request_seq;
}

// 取消旧初始化而不把相机标记为硬件故障，也不覆盖更新请求的 setup 状态。
static int ir_cancelled(JoyDev *d) {
    if (ir_request_is_current(d)) return 0;
    rt_log("[HLE_INFO] ringcon-hid: IR setup cancelled or superseded; discarding stale request");
    d->ir_session = 0;
    d->ir_stream_ready = 0;
    ir_restore_after_ir(d, 0);
    return 1;
}

// 打开红外会话：完整的 MCU 握手 + 寄存器配置。成功返回 1 并开始 0x31 数据流。
// 失败返回 0（内部已调用 ir_fail_session 做清理）。
static int ir_start_session(JoyDev *d) {
    d->ir_request_seq = __atomic_load_n(&g_ir_request_seq, __ATOMIC_ACQUIRE);
    if (ir_cancelled(d)) return 0;
    // IR 独占 MCU，0x31 报告不含有效压力。先停用压力解析，再撤销旧样本，
    // 防止初始化等待窗口收到残留 0x30 报告时重新发布旧力度。
    d->ring_enabled = 0;
    d->ring_watchdog_reinit = 0;
    ringcon_force_invalidate();
    rt_log("[HLE_INFO] ringcon-hid: IR setup suspends Ring-Con force; fresh polling/calibration required after IR");
    d->ir_host_mode = (unsigned)__atomic_load_n(&g_ir_host_mode, __ATOMIC_ACQUIRE);
    d->ir_cam_mode = ir_cam_mode_for_host(d->ir_host_mode);
    // 游戏要求的 IR MCU 版本（SDK RunHandAnalysis = 8.27）。为 0 时退回
    // jctool/yuzu 的 5.24，保证旧游戏或直接调用 TeraPlugin 的路径仍能工作。
    d->ir_mcu_major = __atomic_load_n(&g_ir_mcu_major, __ATOMIC_ACQUIRE);
    d->ir_mcu_minor = __atomic_load_n(&g_ir_mcu_minor, __ATOMIC_ACQUIRE);
    if (d->ir_mcu_major == 0 && d->ir_mcu_minor == 0) {
        d->ir_mcu_major = RINGCON_IR_MCU_MAJOR;
        d->ir_mcu_minor = RINGCON_IR_MCU_MINOR;
    }
    d->ir_blobs = 0;
    d->ir_frag_errors = 0;
    d->ir_last_frag = 0xFF;
    d->ir_other_type_logs = 0;
    d->ir_reply_logs = 0;
    d->ir_hdr_logs = 0;
    d->ir_ack_write_logs = 0;
    d->ir_req_logs = 0;
    d->ir_last_req_ns = 0;
    d->ir_stat_reports = 0;
    d->ir_empty_reports = 0;
    d->ir_probe_active = 0;
    d->ir_probe_frags = 0;
    d->ir_last_empty_ack_ns = 0;
    d->ir_variant_tries = 0;
    d->ir_config_locked = 0;
    // 上一版出流后的 live 写寄存器（未补发 0x11/0x03 0x02 查询）完全没有效果：
    // 10 个变体循环两轮，包哈希/强度/非零字节完全不变。本版在每条软写后补上该
    // 查询（与 jctool 初始配置一致），重新默认开启变体循环验证；关闭用
    // XC3_IR_SOFTVARIANTS=0。
    d->ir_soft_variants = (int)ir_env_u32("XC3_IR_SOFTVARIANTS", 1, 0, 1);
    d->ir_shape_packets = 0;
    d->ir_blobs_since_switch = 0;
    d->ir_last_mode = 0;
    d->ir_last_has_hand = 0;
    d->ir_last_has_shape = 0;
    d->ir_last_has_ffs = 0;
    d->ir_last_intensity = 0;
    d->ir_last_hash = 0;
    d->ir_last_payload_nonzero = 0;
    d->ir_last_payload_max = 0;
    memset(d->ir_packet_modes, 0, sizeof d->ir_packet_modes);
    d->ir_stream_ready = 0;
    d->ir_session_ns = kern_now_ns();
    d->ir_last_frag_ns = d->ir_session_ns;
    d->ir_last_data_ns = d->ir_session_ns;
    d->ir_last_reconfig_ns = d->ir_session_ns;
    d->ir_next_buf_req_ns = 0;
    d->ir_buf_reqs = 0;
    d->ir_next_log_ns = d->ir_session_ns + 1000000000ull;
    d->ir_next_warn_ns = 0;
    __atomic_store_n(&g_ir_state, 1, __ATOMIC_RELEASE);   // 1 = setup

    d->ir_res = d->ir_res_default = ir_env_u32("XC3_IR_RES", 0x69, 0, 0xFF);          // 0x69 = 40x30
    d->ir_exp = d->ir_exp_default = ir_env_u32("XC3_IR_EXPOSURE", 0x2490, 0, 0xFFFF); // 0x2490 = 300 us
    d->ir_leds = d->ir_leds_default = ir_env_u32("XC3_IR_LEDS", 0x00, 0, 0xFF);       // 0 = 两组都开
    d->ir_led_int = d->ir_led_int_default = ir_env_u32("XC3_IR_LED_INTENSITY", 0x0F10, 0, 0xFFFF);
    d->ir_gain = d->ir_gain_default = ir_env_u32("XC3_IR_GAIN", 0x01, 0, 0xFF);
    d->ir_exf = d->ir_exf_default = ir_env_u32("XC3_IR_EXT_LIGHT_FILTER", 0x03, 0, 0xFF);
    d->ir_denoise = ir_env_u32("XC3_IR_DENOISE", 0x012344, 0, 0xFFFFFF);
    // 手部分析寄存器初始配置（可在 xc3.ini / 环境变量里覆盖，不必重新编译）：
    //   XC3_IR_REG09     : 0x0009（5=普通图像, 6=图像+手部分析, 7=仅手部分析；默认 7）
    //   XC3_IR_HA_BUF    : 1 = 额外写 0x0006=0 + 0x000C=2（更新手部分析缓冲；默认 1）
    //   XC3_IR_HA_THRESH : 0x0020 手部分析阈值（默认 0x10）
    // 初始配置会逐条等待 0x13 ack，因此能确认寄存器确实被相机接受；实机日志证明
    // 出流之后的 live 写寄存器不会生效，所以后续测试请通过这里/环境变量下发。
    d->ir_reg09 = ir_env_u32("XC3_IR_REG09", 7, 0, 7);
    d->ir_ha_buf = (int)ir_env_u32("XC3_IR_HA_BUF", 1, 0, 1);
    d->ir_ha_thresh = ir_env_u32("XC3_IR_HA_THRESH", 0x10, 0, 0xFF);

    // 分片数候选：XC3_IR_FRAGS（默认 3）优先，然后 0（TeraPlugin 的 plugin_data
    // 固定 300 字节，1 片/包最自然），最后 0x0F。40x30 灰度图 = 1200 字节 = 4 片，
    // 所以 3 是 jctool/yuzu 图像传输的标准值，先按它配；流循环在 2.5 s 无数据时切
    // 下一个候选。
    uint8_t first_frags = (uint8_t)ir_env_u32("XC3_IR_FRAGS", 0x03, 0, RINGCON_IR_MAX_FRAGS - 1);
    d->ir_frag_ncand = 0;
    d->ir_frag_cand[d->ir_frag_ncand++] = first_frags;
    if (first_frags != 0x00) d->ir_frag_cand[d->ir_frag_ncand++] = 0x00;
    if (first_frags != 0x0F) d->ir_frag_cand[d->ir_frag_ncand++] = 0x0F;
    d->ir_frag_total = first_frags;

    // 相机模式候选：目标模式优先，其次 0x0A（SilhouetteTeraImage，包含游戏需要的
    // silhouette 包），再 0x09（TeraImage，仅有图像/插件数据），最后 0x07
    // （ImageTransfer，仅用于验证传输/ACK 链路；游戏端会按包模式位过滤掉原始图像）。
    // 这些组合用于“相机静默 2.5 s”后的自适应重配。
    d->ir_cam_ncand = 0;
    d->ir_cam_cand[d->ir_cam_ncand++] = (uint8_t)d->ir_cam_mode;
    if (d->ir_cam_mode != 0x0A) d->ir_cam_cand[d->ir_cam_ncand++] = 0x0A;
    if (d->ir_cam_mode != 0x09) d->ir_cam_cand[d->ir_cam_ncand++] = 0x09;
    if (d->ir_cam_mode != 0x07) d->ir_cam_cand[d->ir_cam_ncand++] = 0x07;

    rt_log("[HLE_INFO] ringcon-hid: IR session starting (TeraPlugin mode=%u -> MCU IR mode=0x%02x; "
           "required MCU %u.%u; res=0x%02x exposure=0x%04x leds=0x%02x led_int=0x%04x gain=0x%02x "
           "frags=%u; reg09=%u ha_buf=%d thresh=0x%02x)", d->ir_host_mode, d->ir_cam_mode,
           d->ir_mcu_major, d->ir_mcu_minor, d->ir_res, d->ir_exp, d->ir_leds, d->ir_led_int,
           d->ir_gain, d->ir_frag_total, d->ir_reg09, d->ir_ha_buf, d->ir_ha_thresh);
    {
        // 打印 ConfigureIR 实际写到线上的 required MCU 版本字节（大端 u16）。
        // 游戏要求 8.27 时必须是 00 08 00 1b；如果这里变成 08 00 1b 00，
        // 说明版本编码有误，相机很可能据此禁用新功能。
        uint16_t wmaj = ir_mcu_version_wire(d->ir_mcu_major);
        uint16_t wmin = ir_mcu_version_wire(d->ir_mcu_minor);
        rt_log("[HLE_INFO] ringcon-hid: ConfigureIR required-MCU wire bytes %02x %02x %02x %02x "
               "(version %u.%u)", (unsigned)(wmaj & 0xFF), (unsigned)(wmaj >> 8),
               (unsigned)(wmin & 0xFF), (unsigned)(wmin >> 8), d->ir_mcu_major, d->ir_mcu_minor);
    }

    uint8_t rep[0x30];
    uint8_t cfg[0x26];   // MCUConfig 命令缓冲区（下面多处复用）

    // 1) 输入报告切到 0x31（NFC/IR 模式）。必须在 MCU 使能之前完成。
    uint8_t mode31 = 0x31;
    if (!send_sub(d, 0x03, &mode31, 1, rep, sizeof rep)) {
        ir_fail_session(d, "SET_REPORT_MODE(0x31)");
        return 0;
    }
    d->ir_comm = 1;   // 从这里开始，所有 0x31 数据片都必须 ACK

    // 2) 先关 MCU（停止 Ring-Con 外部总线轮询），再重新使能并回到 Standby。
    //    与 yuzu 的 SetIrMode -> EnableIrs 顺序一致：DisableRingCon (0x22=0) 后
    //    EnableMCU (0x22=1)，再 ConfigureMCU(Standby)。
    uint8_t off = 0;
    int off_ok = send_sub(d, 0x22, &off, 1, rep, sizeof rep);
    rt_log("[RingCon] right: IR setup: MCU disable (0x22=0) -> %s", off_ok ? "acked" : "no ack (continuing)");
    pump_reports(d, 40000000ull);
    if (ir_cancelled(d)) return 0;
    uint8_t on = 1;
    if (!send_sub(d, 0x22, &on, 1, rep, sizeof rep)) {
        ir_fail_session(d, "ENABLE_MCU");
        return 0;
    }
    rt_log("[RingCon] right: IR setup: MCU enable (0x22=1) -> acked");
    pump_reports(d, 70000000ull);
    if (ir_cancelled(d)) return 0;
    // jctool step2：使能后先等 MCU 状态报告进入 Standby（模式 1），再下发模式配置。
    // 某些固件在 MCU 刚上电时会丢弃紧接着的 0x21 配置包。
    if (ir_wait_mcu_mode(d, 0x01, 800000000ull) <= 0)
        rt_log("[HLE_WARN] ringcon-hid: MCU did not report Standby within 800 ms; continuing with the IR "
               "mode request anyway");
    if (ir_cancelled(d)) return 0;
    // 给 MCU/IR 相机 100 ms 稳定时间（期间照常收键/六轴报告）。
    pump_reports(d, 100000000ull);
    if (ir_cancelled(d)) return 0;
    // 注意：不再额外发送一遍 Standby 配置。jctool 在 0x22 复位后直接等待状态
    // 报告进入 Standby，然后下发 SetMCUMode(IR)；多发的 0x21 配置包在实机上
    // 可能让 MCU 忙于回包，导致紧随其后的 IR 模式命令被丢弃。

    // 3) MCU 模式 -> IR (5)。实机日志证明部分固件对 SetMCUMode 的 0x21 ack
    //    布局/时序与 jctool 的观察不同（只收到 0x31 type=0xff 的空闲报告，
    //    0x21 ack 数据不是 0x01）。因此不再依赖 ack 字节，而是直接以 0x31 状态
    //    报告的 mcu_mode == 5 为权威判据；命令可能被忙于上一条配置的 MCU 丢弃，
    //    失败就重发（最多 3 次），每次内部每 200 ms 重新发一次状态查询。
    int mode_ir = 0;
    for (int attempt = 0; attempt < 3 && !mode_ir; attempt++) {
        // 前两次用标准 SetMCUMode(0x00)；最后一次退而尝试 SetDeviceMode(0x01,
        // 与 ring_setup 设置 Standby 用的是同一个子命令)，覆盖子命令差异的固件。
        uint8_t mcu_sub = (attempt == 2) ? 0x01 : 0x00;
        memset(cfg, 0, sizeof cfg);
        cfg[0] = 0x21;    // ConfigureMCU
        cfg[1] = mcu_sub;
        cfg[2] = 0x05;    // MCUMode::IR
        cfg[37] = mcu_crc8(cfg + 1, 36);
        if (!ir_write_output01(d, 0x21, cfg, sizeof cfg)) {
            rt_log("[RingCon] right: IR setup: failed to write MCU mode command (attempt %d/3)", attempt + 1);
            break;
        }
        if (ir_wait_mcu_mode(d, 0x05, RINGCON_IR_MODE_TIMEOUT_NS) > 0) {
            mode_ir = 1;
            rt_log("[RingCon] right: IR setup: MCU mode 5 accepted via SetMCU%s (attempt %d/3)",
                   mcu_sub == 0x00 ? "Mode(0x00)" : "DeviceMode(0x01)", attempt + 1);
        } else {
            rt_log("[RingCon] right: MCU did not report IR mode 5 within %llu ms (attempt %d/3, subcmd 0x%02x)",
                   (unsigned long long)(RINGCON_IR_MODE_TIMEOUT_NS / 1000000ull), attempt + 1, mcu_sub);
        }
    }
    if (!mode_ir) {
        ir_fail_session(d, "MCU did not enter IR mode 5");
        return 0;
    }
    if (ir_cancelled(d)) return 0;

    // 3.5) 传输诊断探针（可选）：用图像传输模式 0x07 + 4 片（jctool/yuzu 在实机
    //      上验证过的配置）先试一帧。它能明确区分两种失败：
    //        - 探针有数据片：HID/ACK/请求链路正常，手部分析静默是相机配置问题；
    //        - 探针也无数据：问题在传输层（则下一轮集中查请求/ACK/MCU 时序）。
    //      默认关闭（xc3.ini / 环境变量 XC3_IR_PROBE=1 才启用）：探针会让相机
    //      先在 0x07 跑一段，再切回手部分析模式；为了不干扰本版最关键的
    //      “required MCU 8.27” 首测，默认直接进手部分析。自适应搜索里仍包含
    //      0x07 组合，会在持续无数据时自动测到。
    if ((uint8_t)d->ir_cam_mode != 0x07 && ir_env_u32("XC3_IR_PROBE", 0, 0, 1))
        ir_probe_transport(d, 0x07, 0x03, 1500000000ull);

    // 4) ConfigureIR：模式 0x08/0x09/0x0A + 每 blob 的分片数 + MCU 版本要求。
    //    先用“游戏模式对应的相机模式 + XC3_IR_FRAGS（默认 3）”配一次。required
    //    version 是全局属性：如果相机连首选组合都拒绝 8.27，换模式/分片数也不会
    //    通过，因此立刻退回 jctool/yuzu 的 5.24，而不是 12 个组合各等 3 次超时。
    //    5.24 下再按候选顺序尝试全部组合（相机模式 0x0A / 0x09 / 0x07，
    //    分片数 0 / 0x0F）。
    int configured = 0;
    uint8_t first_cam = d->ir_cam_cand[0];
    uint8_t tried_major = d->ir_mcu_major, tried_minor = d->ir_mcu_minor;
    if (ir_send_configure_ir(d, first_cam, first_frags)) {
        configured = 1;
        d->ir_cam_mode = first_cam;
        d->ir_frag_total = first_frags;
    } else {
        rt_log("[HLE_WARN] ringcon-hid: camera rejected mode 0x%02x with required MCU %u.%u; "
               "retrying all modes with the jctool fallback 5.24", first_cam, tried_major, tried_minor);
        d->ir_mcu_major = RINGCON_IR_MCU_MAJOR;
        d->ir_mcu_minor = RINGCON_IR_MCU_MINOR;
    }
    for (int ci = 0; ci < d->ir_cam_ncand && !configured; ci++) {
        uint8_t cam = d->ir_cam_cand[ci];
        for (int fi = 0; fi < d->ir_frag_ncand && !configured; fi++) {
            uint8_t frags = d->ir_frag_cand[fi];
            if (!ir_send_configure_ir(d, cam, frags)) continue;
            configured = 1;
            d->ir_frag_total = frags;
            if (cam != d->ir_cam_mode)
                rt_log("[HLE_INFO] ringcon-hid: IR camera accepted MCU mode 0x%02x as a fallback "
                       "(requested 0x%02x)", cam, d->ir_cam_mode);
            if (frags != first_frags)
                rt_log("[HLE_INFO] ringcon-hid: IR camera accepted fragment count 0x%02x "
                       "(requested 0x%02x)", frags, first_frags);
            d->ir_cam_mode = cam;
        }
    }
    if (!configured) {
        ir_fail_session(d, "ConfigureIR (mode not acknowledged)");
        return 0;
    }
    if (ir_cancelled(d)) return 0;

    // 5) 寄存器（分辨率/曝光/LED/增益/外部光滤波/白像素阈值 + LED 强度/降噪/
    //    finalize + hand analysis 专用寄存器）。
    if (!ir_write_ir_registers(d)) {
        ir_fail_session(d, "IR register configuration");
        return 0;
    }
    if (ir_cancelled(d)) return 0;

    // 成功发布、状态置为 streaming 与首个 ACK 和 begin/end 使用同一把锁。
    // 这样 stop/new request 不会插入最后一次序号检查与成功发布之间。
    plat_mutex_lock(&g_ir_request_lock);
    if (!ir_request_is_current(d)) {
        plat_mutex_unlock(&g_ir_request_lock);
        ir_cancelled(d);
        return 0;
    }
    d->ir_session = 1;
    d->ir_stream_ready = 1;
    d->ir_last_frag_ns = kern_now_ns();
    d->ir_last_data_ns = d->ir_last_frag_ns;
    // 初始配置也要完整观察 3 s 再判断“没有手形包”，否则初始化耗时会把计时器
    // 提前耗尽，刚开流就立刻切走。
    d->ir_last_reconfig_ns = d->ir_last_frag_ns;
    d->ir_blobs_since_switch = 0;
    __atomic_store_n(&g_ir_cam_mode, (int32_t)d->ir_cam_mode, __ATOMIC_RELEASE);
    __atomic_store_n(&g_ir_state, 2, __ATOMIC_RELEASE);   // 2 = streaming
    // 主动请求第 0 片，避免某些固件要等第一个 ACK 才开始输出。请求失败也无妨：
    // 流循环每 200 ms 会重发一次，直到相机开始回数据。
    if (ir_ack_frag(d, 0)) d->ir_last_req_ns = d->ir_last_frag_ns;
    plat_mutex_unlock(&g_ir_request_lock);
    rt_log("[HLE_INFO] ringcon-hid: IR camera streaming (MCU IR mode 0x%02x, %u-byte plugin packets); "
           "place the right thumb on the Joy-Con IR window", d->ir_cam_mode,
           (unsigned)RINGCON_IR_FRAG_BYTES);
    return 1;
}

// 流式循环：只在右手柄设备线程里跑。返回时 d->ir_session 已被清理。
static void ir_stream_loop(JoyDev *d) {
    while (d->ir_session) {
        if (!ir_request_is_current(d)) {
            rt_log("[HLE_INFO] ringcon-hid: IR stream request cancelled or superseded");
            ir_restore_after_ir(d, 0);
            return;
        }
        if (ringcon_reconnect_pending(d)) {
            ir_restore_after_ir(d, 0);
            return;
        }
        // 50 ms 超时：有数据时 ReadFile 立即返回，不影响 ACK 延迟；没有数据时
        // 减少 CancelIoEx 的频率（20 ms 会在相机静默时每秒取消 50 次读）。
        int got = dev_read(d, d->in_buf, d->in_len, 50);
        if (got < 0) {
            ir_hard_fail(d, "read error");
            return;
        }
        if (got > 0) {
            int len = got;
            const uint8_t *r = trim_report(d->in_buf, &len);
            if (len >= 0x28 && r[0] == 0x30) handle_report(d, r, len);
            else if (len >= 0x28 && r[0] == 0x31) ir_note_report(d, r, len);
        }
        rumble_pump(d);
        uint64_t now = kern_now_ns();
        // 与 yuzu 的 IrsProtocol::RequestImage 行为一致：没有新数据时持续重发
        // “请求当前片/第 0 片”的 0x11/0x03 ACK。实机日志显示：模式 5、ConfigureIR、
        // 寄存器都成功，但只发一次首片请求时相机可能静默（请求在 MCU 还没准备好
        // 接收数据请求时被丢弃）。每 200 ms 重发一次即可把相机拉起来。
        if (d->ir_stream_ready && now - d->ir_last_req_ns >= 200000000ull) {
            uint8_t frag = (d->ir_last_frag == 0xFF) ? 0 : (uint8_t)d->ir_last_frag;
            if (ir_ack_frag(d, frag)) {
                d->ir_last_req_ns = now;
                if (d->ir_last_frag == 0xFF && d->ir_req_logs < 5) {
                    d->ir_req_logs++;
                    rt_log("[RingCon] right: IR: re-requesting first data fragment (no data yet)");
                }
            } else if (d->ir_ack_write_logs < 4) {
                d->ir_ack_write_logs++;
                rt_log("[HLE_WARN] ringcon-hid: IR fragment request write failed (frag=%u, GetLastError=%lu)",
                       frag, d->last_error);
            }
        }
        // 手部分析缓冲刷新：0x0006=0 / 0x000C=2 / 0x0007=1 可能不是持久配置，而是
        // “更新并提交一帧分析缓冲”的触发命令。只写一次的话，插件可能分析启动时
        // （手指还没放上去）的那一帧后永远冻结——正好符合实机 3 字节常量包的现像。
        // 流式期间每 250 ms 用软写补发一次（带 0x11/0x03 0x02 查询），尝试驱动新帧。
        if (d->ir_stream_ready && d->ir_ha_buf && d->ir_cam_mode != 0x07 &&
            now >= d->ir_next_buf_req_ns) {
            d->ir_next_buf_req_ns = now + 250000000ull;
            d->ir_buf_reqs++;
            // 不补 finalize（0x0007=1）：担心每 250 ms 提交一次会把脉冲分析
            // 累积重置；只发“更新缓冲/更新手部分析缓冲”两个命令。
            static const uint8_t buf_regs[2 * 3] = {
                0x00, 0x06, 0x00,
                0x00, 0x0C, 0x02,
            };
            ir_write_regs_step_soft(d, buf_regs, 2);
            now = kern_now_ns();   // 软写内部会读报告并更新 ir_last_frag_ns
        }
        if (d->ir_stream_ready) {
            uint64_t silent_ns = now - d->ir_last_frag_ns;
            // 自适应判据（实机 2026-12 日志）：相机以 ~67 Hz 输出 mode-1 包，
            // 但 jaimev2 包头 HasFullFrameShape 一直是 0，游戏停在 WaitingForUser。
            //  1) 完全静默 >2.5 s：当前变体把相机弄停或配置无效，换下一个；
            //  2) 有数据但 3 s 内没有任何“全帧形状”包：插件没识别到手指，换下一个。
            // 一旦出现全帧形状包（游戏解码器唯一接受的形式），锁定配置不再切换。
            int need_switch = 0;
            if (!d->ir_config_locked && d->ir_soft_variants) {
                if (silent_ns > RINGCON_IR_FRAG_RETRY_NS) {
                    need_switch = 1;
                } else if (d->ir_blobs_since_switch >= 24 && d->ir_shape_packets == 0 &&
                           now - d->ir_last_reconfig_ns >= RINGCON_IR_SHAPE_RETRY_NS) {
                    need_switch = 1;
                }
            }
            if (need_switch) {
                // 变体表循环使用：用户可能比测量界面晚几秒才把拇指放上去，
                // 单次遍历可能错过正确配置；循环到出现手形包/游戏停止为止。
                unsigned vidx = (unsigned)(d->ir_variant_tries % RINGCON_IR_VARIANTS);
                unsigned vtry = d->ir_variant_tries + 1;
                const IrVariant *v = &k_ir_variants[vidx];
                d->ir_variant_tries++;
                d->ir_next_warn_ns = 0;
                silent_ns = 0;
                rt_log("[HLE_INFO] ringcon-hid: IR no full-frame shape yet (shapes=%u blobs=%u); "
                       "trying variant %u/%u (try %u): cam=0x%02x frags=0x%02x res=0x%02x reg09=%u "
                       "c2=%u exp=0x%04x gain=%u leds=0x%02x", d->ir_shape_packets, d->ir_blobs,
                       vidx + 1, (unsigned)RINGCON_IR_VARIANTS, vtry, v->cam, v->frags, v->res,
                       v->reg09, v->c2, v->exp ? v->exp : d->ir_exp_default,
                       v->gain ? v->gain : d->ir_gain_default,
                       (v->leds == 0xFF) ? d->ir_leds_default : v->leds);
                int applied = ir_apply_variant(d, v);
                // 计时器从配置真正生效之后开始算：ConfigureIR/寄存器写入本身可能
                // 花 1~3 s，若从切换前开始计时，新配置只有不到 1 s 的观察窗口。
                uint64_t done_ns = kern_now_ns();
                d->ir_last_reconfig_ns = done_ns;
                d->ir_last_frag_ns = done_ns;
                d->ir_blobs_since_switch = 0;
                if (applied) {
                    d->ir_last_frag = 0xFF;
                    d->ir_last_req_ns = 0;   // 下一轮立即重发首片请求
                    d->ir_hdr_logs = 0;      // 每个变体都打印一次片头统计，便于对比
                    rt_log("[HLE_INFO] ringcon-hid: IR variant applied (cam=0x%02x frags=0x%02x "
                           "res=0x%02x reg09=%u c2=%u); re-requesting data", d->ir_cam_mode,
                           d->ir_frag_total, d->ir_res, d->ir_reg09, d->ir_ha_buf);
                } else {
                    rt_log("[HLE_WARN] ringcon-hid: IR variant switch failed; the next silence "
                           "timeout will try another one");
                }
            }
            // 变体切换里的 ConfigureIR/寄存器等待可能持续数秒，期间仍会收到数据片，
            // ir_last_*_ns 会晚于本轮的 now；继续用旧 now 做无符号相减会下溢成
            // 巨大值，误判成“20 s 没数据”。切换后重新取时间并重算 silent_ns。
            now = kern_now_ns();
            silent_ns = now - d->ir_last_frag_ns;
            // 变体切换会重置 silent_ns，这里改用“距最后一个真实数据片的绝对时间”，
            // 避免相机彻底死掉时无限循环切换配置：20 s 没有任何数据片就让游戏回退。
            if (now - d->ir_last_data_ns > RINGCON_IR_FRAG_STALL_NS) {
                ir_fail_session(d, "no IR fragments for 20 s (variant cycling)");
                return;
            }
            if (silent_ns > RINGCON_IR_FRAG_WARN_NS && now >= d->ir_next_warn_ns) {
                d->ir_next_warn_ns = now + RINGCON_IR_FRAG_WARN_NS;
                rt_log("[HLE_WARN] ringcon-hid: IR camera is streaming but no 300-byte plugin packets have "
                       "arrived for %llu s; check XC3_IR_MCU_MODE/XC3_IR_FRAGS or the camera firmware",
                       (unsigned long long)(silent_ns / 1000000000ull));
            }
        }
        if (now >= d->ir_next_log_ns) {
            d->ir_next_log_ns = now + 1000000000ull;
            __atomic_store_n(&g_ir_blobs, d->ir_blobs, __ATOMIC_RELAXED);
            __atomic_store_n(&g_ir_frag_errors, d->ir_frag_errors, __ATOMIC_RELAXED);
            rt_log("[HLE_INFO] ringcon-hid: IR stream: blobs=%u shapes=%u packet_modes m0=%u m1=%u "
                   "m2=%u m3=%u last(mode=%u hand=%u shape=%u ffs=%u inten=%u hash=%08x nz=%u max=%u) "
                   "bufreq=%u frag_errors=%u last_frag=0x%02x stat_reports=%u empty_reports=%u",
                   d->ir_blobs, d->ir_shape_packets, d->ir_packet_modes[0], d->ir_packet_modes[1],
                   d->ir_packet_modes[2], d->ir_packet_modes[3], d->ir_last_mode, d->ir_last_has_hand,
                   d->ir_last_has_shape, d->ir_last_has_ffs, d->ir_last_intensity, d->ir_last_hash,
                   d->ir_last_payload_nonzero, d->ir_last_payload_max, d->ir_buf_reqs,
                   d->ir_frag_errors, d->ir_last_frag, d->ir_stat_reports, d->ir_empty_reports);
        }
    }
}

// 处理 0x31（红外模式）报告：前半段照常发布按键/体感；数据片则 ACK 并把 300 字节
// 插件包转交给 irs 服务。初始化阶段（ir_stream_ready=0）只 ACK，不转发。
static void ir_note_report(JoyDev *d, const uint8_t *r, int n) {
    if (n < 0x28 || r[0] != 0x31) return;
    handle_report(d, r, n);   // 0x31 的前 49 字节与 0x30 兼容（按键/摇杆/六轴）

    if (n < 0x3B) return;   // 至少到 [58]（空报告的相机统计区末尾）
    if (r[49] != 0x03) {
        // 0x01 = MCU 状态报告（初始化时由 ir_wait_mcu_mode 消费）。如果相机在
        // 手部分析模式下改用其它类型承载插件包，这里会把类型打印出来，便于下一轮
        // 调整解析（每个会话最多 6 行，不会刷屏）。
        if (r[49] == 0x01) {
            d->ir_stat_reports++;
        } else {
            d->ir_empty_reports++;
            // jctool 的关键行为：每收到一条空 IR 报告（0xFF/0x00）都要立即补发
            // 一次 ACK，否则相机会退回 30 ms/片的高延迟模式，甚至停在“等主机取数”
            // 状态。我们在流/探针期间也照做；10 ms 限流避免同一批报告刷爆 HID 写队列。
            uint64_t empty_now = kern_now_ns();
            if ((d->ir_stream_ready || d->ir_probe_active) && d->ir_comm &&
                empty_now - d->ir_last_empty_ack_ns >= 10000000ull) {
                d->ir_last_empty_ack_ns = empty_now;
                uint8_t last = (d->ir_last_frag == 0xFF) ? 0 : (uint8_t)d->ir_last_frag;
                if (ir_ack_frag(d, last)) d->ir_last_req_ns = empty_now;
            }
            if (d->ir_other_type_logs < 6) {
                d->ir_other_type_logs++;
                // 打印类型及其后 9 字节：空报告也可能带着相机统计（[53] 平均亮度、
                // [55..56] 白像素、[57..58] 环境光），可据此判断是不是画面全黑/过曝
                // 导致手部分析插件不产出数据。
                rt_log("[RingCon] right: IR 0x31 report type=0x%02x len=%d bytes=%02x %02x %02x %02x "
                       "%02x %02x %02x %02x %02x %02x (not a 0x03 data fragment)",
                       r[49], n, r[49], r[50], r[51], r[52], r[53], r[54], r[55], r[56], r[57], r[58]);
            }
        }
        return;
    }

    // 数据片头：0x31 + 49 字节标准区 + [49] 类型 + [50..51] 保留 + [52] 片号
    // + [53] 平均亮度 + [54] 外部光滤波统计 + [55..56] 白像素 + [57..58] 环境光
    // + [59..358] 300 字节数据。报告总长 362。
    if (n < 59 + RINGCON_IR_FRAG_BYTES) {
        d->ir_frag_errors++;
        return;
    }
    uint8_t frag = r[52];
    if (d->ir_probe_active) {
        // 传输探针只计数，不转发；但前几片仍打印相机统计，用来判断我们借用的
        // jctool 默认曝光/LED 强度在“手指贴近镜头”场景下是否过曝。
        d->ir_probe_frags++;
        if (d->ir_probe_frags <= 4) {
            unsigned avg = r[53];
            unsigned white = (unsigned)r[55] | ((unsigned)r[56] << 8);
            unsigned ambient = (unsigned)r[57] | ((unsigned)r[58] << 8);
            rt_log("[RingCon] right: IR probe fragment frag=%u avg=%u white=%u ambient=%u",
                   frag, avg, white, ambient);
        }
    }
    if (d->ir_comm) {
        // 只要 MCU 处于 IR 模式就必须逐片 ACK（初始化阶段也一样），否则相机会
        // 认为主机没有取走数据而停止发送；初始化阶段只是不把数据转发给游戏。
        uint64_t now_ns = kern_now_ns();
        if (ir_ack_frag(d, frag))
            d->ir_last_req_ns = now_ns;
        else if (d->ir_ack_write_logs < 4) {
            d->ir_ack_write_logs++;
            rt_log("[HLE_WARN] ringcon-hid: IR fragment ACK write failed (frag=%u, GetLastError=%lu)",
                   frag, d->last_error);
        }
        d->ir_last_frag = frag;
        d->ir_last_frag_ns = now_ns;
        d->ir_last_data_ns = now_ns;
        if (frag > d->ir_frag_total) {
            // 片号超出配置通常意味着固件把 no_of_frags 当成了别的含义。这里不丢数据：
            // 每个 300 字节片本身就是一条 TeraPluginProcessorState 的 plugin_data，
            // 仍然原样转发（游戏端按包模式位过滤）。只做计数便于诊断。
            d->ir_frag_errors++;
        }
    }
    if (!d->ir_stream_ready) return;

    // 每个 300 字节片 = 一个 TeraPluginProcessorState.plugin_data。
    // jaimev2 ROK 包头（main.i64 的 DecodePacketModeROK/DecodeIntensityROK/
    // DecodeHasNextHandROK/... 已核对）：
    //   bit0..1  : 2 bit 模式，游戏过滤条件 = 低两位 10b（mode 1）
    //   bit2..19 : 18 bit 强度（首 bit 为最高位）
    //   bit20    : HasNextHand   bit21: HasNextShape   bit22: HasFullFrameShape
    // 游戏解码器只有在 HasNextHand=0 && HasNextShape=0 && HasFullFrameShape=1 时
    // 才会产出一条手形（sub_7101566180）；这是判断插件是否看到手指的关键。
    const uint8_t *p = r + 59;
    unsigned pm = (((p[0] & 1u) << 1) | ((p[0] >> 1) & 1u)) & 3u;
    d->ir_packet_modes[pm]++;
    d->ir_blobs++;
    d->ir_blobs_since_switch++;
    d->ir_last_frag = frag;
    d->ir_last_mode = pm;
    // 载荷指纹与非零/最大值统计：如果图像在变化，hash 会每个包都不同；
    // 如果 nonzero 很少且 max 很小，说明插件输出的只是包头，没有真实图像/形状。
    uint32_t h = 2166136261u;
    unsigned nz = 0, mx = 0;
    for (unsigned i = 0; i < RINGCON_IR_FRAG_BYTES; i++) {
        uint8_t b = p[i];
        h ^= b;
        h *= 16777619u;
        if (b) nz++;
        if (b > mx) mx = b;
    }
    d->ir_last_hash = h;
    d->ir_last_payload_nonzero = nz;
    d->ir_last_payload_max = mx;
    if (pm == 1) {
        unsigned has_hand = (p[20 >> 3] >> (20 & 7)) & 1u;
        unsigned has_shape = (p[21 >> 3] >> (21 & 7)) & 1u;
        unsigned has_ffs = (p[22 >> 3] >> (22 & 7)) & 1u;
        uint32_t iv = 0;
        for (unsigned i = 0; i < 18; i++) {
            unsigned bp = 2 + i;
            iv = (iv << 1) | ((p[bp >> 3] >> (bp & 7)) & 1u);
        }
        d->ir_last_has_hand = has_hand;
        d->ir_last_has_shape = has_shape;
        d->ir_last_has_ffs = has_ffs;
        // 强度 = v/2^18 * 143900 + 100（SDK 的 jaimev1 Serialize 公式）。
        d->ir_last_intensity = 100u + (unsigned)((uint64_t)iv * 143900u / 262144u);
        if (!has_hand && !has_shape && has_ffs) {
            if (d->ir_shape_packets == 0) {
                rt_log("[HLE_INFO] ringcon-hid: IR packet has a FULL-FRAME SHAPE (hand detected)! "
                       "intensity=%u hash=%08x cam=0x%02x frags=0x%02x res=0x%02x reg09=%u c2=%u",
                       d->ir_last_intensity, h, d->ir_cam_mode, d->ir_frag_total, d->ir_res,
                       d->ir_reg09, d->ir_ha_buf);
            }
            d->ir_shape_packets++;
            if (!d->ir_config_locked) {
                d->ir_config_locked = 1;
                rt_log("[HLE_INFO] ringcon-hid: IR hand shape seen; locking the working camera "
                       "configuration for this measurement");
            }
        }
    }
    if (d->ir_hdr_logs < 8) {
        // 前 8 片打印 0x31 头里的相机统计：平均亮度（0..255）、白像素数、外部光
        // （环境红外）计数。即使手部分析模式下没有原始图像，也能据此判断曝光是否
        // 过曝/过暗——这是调 XC3_IR_EXPOSURE / XC3_IR_LED_INTENSITY 的依据。
        d->ir_hdr_logs++;
        unsigned avg = r[53];
        unsigned white = (unsigned)r[55] | ((unsigned)r[56] << 8);
        unsigned ambient = (unsigned)r[57] | ((unsigned)r[58] << 8);
        rt_log("[RingCon] right: IR fragment frag=%u avg=%u white=%u ambient=%u packet_mode=%u "
               "hand=%u shape=%u ffs=%u inten=%u payload=%02x %02x %02x %02x %02x %02x %02x %02x",
               frag, avg, white, ambient, pm, d->ir_last_has_hand, d->ir_last_has_shape,
               d->ir_last_has_ffs, d->ir_last_intensity, p[0], p[1], p[2], p[3], p[4], p[5],
               p[6], p[7]);
    }
    // 停止/替换 IR 请求后，不把旧流包写入新会话的 Lifo。
    // 与 ringcon_hid_ir_end()/begin 共用请求锁，确保取消返回后旧包不能再提交。
    plat_mutex_lock(&g_ir_request_lock);
    if (d->ir_stream_ready && ir_request_is_current(d))
        irs_hle_tera_push(p, RINGCON_IR_FRAG_BYTES);
    plat_mutex_unlock(&g_ir_request_lock);
}

// ---- 连接状态发布 ----------------------------------------------------------------------
// connected=0 时把该侧所有输入清零，防止拔掉手柄后按键卡在“按下”状态。
static void publish_disconnected(int side) {
    plat_mutex_lock(&g_lock);
    memset(&g_side[side], 0, sizeof g_side[side]);
    int left = g_side[RINGCON_SIDE_LEFT].connected;
    int right = g_side[RINGCON_SIDE_RIGHT].connected;
    plat_mutex_unlock(&g_lock);
    if (side == RINGCON_SIDE_RIGHT) {
        plat_mutex_lock(&g_ir_request_lock);
        __atomic_store_n(&g_ir_right_connected, 0, __ATOMIC_RELEASE);
        if (__atomic_load_n(&g_ir_want, __ATOMIC_ACQUIRE) && !g_ir_wait_right_deadline_ns)
            g_ir_wait_right_deadline_ns = kern_now_ns() + RINGCON_IR_WAIT_RIGHT_TIMEOUT_NS;
        plat_mutex_unlock(&g_ir_request_lock);
    }
    rt_log("[HLE_WARN] ringcon-hid: native Joy-Con %s disconnected (L=%d R=%d)", side_name(side), left, right);
    // 重新插拔后允许再次打印“左右都连上”的汇总行。
    if (!left || !right) {
        g_logged_pair = 0;
        g_logged_pair_ring = 0;
    }
}

// 该侧初始化完成后调用：打印单侧连接日志，并在左右两侧都到位时打印用户要求的汇总行。
// ring_ready：右手柄的 Ring-Con 外部轮询是否已在本次初始化中配置成功。
static void publish_connected(int side, int ring_ready) {
    plat_mutex_lock(&g_lock);
    g_side[side].connected = 1;
    g_side[side].ring_ready = ring_ready;
    int left = g_side[RINGCON_SIDE_LEFT].connected;
    int right = g_side[RINGCON_SIDE_RIGHT].connected;
    int ring = g_side[RINGCON_SIDE_RIGHT].ring_ready;
    plat_mutex_unlock(&g_lock);
    if (side == RINGCON_SIDE_RIGHT) {
        plat_mutex_lock(&g_ir_request_lock);
        __atomic_store_n(&g_ir_right_connected, 1, __ATOMIC_RELEASE);
        if (__atomic_load_n(&g_ir_want, __ATOMIC_ACQUIRE)) g_ir_wait_right_deadline_ns = 0;
        plat_mutex_unlock(&g_ir_request_lock);
    }
    rt_log("[HLE_INFO] ringcon-hid: connected native Joy-Con %s (PID %#x)", side_name(side),
           (unsigned)side_pid(side));
    if (left && right && ring && !plat_xchg32(&g_logged_pair_ring, 1)) {
        rt_log("[HLE_INFO] ringcon-hid: connected native Joy-Con Left / Right + Ring-Con");
        g_logged_pair = 1;
    } else if (left && right && !ring && !plat_xchg32(&g_logged_pair, 1)) {
        rt_log("[HLE_WARN] ringcon-hid: both Joy-Cons are connected, but the Ring-Con has not answered yet");
    }
}

// 《健身环大冒险》适配：把一次“设备会话”的全部运行状态清零。
// 打开新设备、连接断开、F5 强制冷重连、看门狗重初始化都会用到，保证 MCU 会话
// （0x22/0x21）、Ring-Con 重试计数、静止噪声底、首帧日志开关与陀螺仪零偏学习
// 全部从头开始，不会把上一次会话的残留状态带进新的握手。
static void reset_session_state(JoyDev *d) {
    d->mcu_ready = 0;
    d->ring_enabled = 0;
    d->ring_poll_started_ns = 0;
    d->ring_fail_run = 0;
    d->ring_setup_failures = 0;
    d->ring_stall_recoveries = 0;
    // ring_seen_active / ring_cold_retry_ns 有意保留，冷重连不能重置自身的限流状态。
    d->other_reply_logs = 0;
    d->noise_seed = 0;
    d->noise_logged = 0;
    d->logged_first_report = 0;
    d->logged_imu = 0;
    memset(d->gyro_bias, 0, sizeof d->gyro_bias);
    d->have_last_acc = 0;
    d->gyro_static_run = 0;
    d->gyro_bias_ready = 0;
    d->ring_watchdog_reinit = 0;
}

static void ringcon_check_report_silence(JoyDev *d) {
    if (d->side != RINGCON_SIDE_RIGHT || !d->ring_enabled || d->ir_session ||
        __atomic_load_n(&g_ir_want, __ATOMIC_ACQUIRE))
        return;
    uint64_t now = kern_now_ns();
    int stalled = 0;
    plat_mutex_lock(&g_lock);
    SideState *st = &g_side[RINGCON_SIDE_RIGHT];
    uint64_t sample_ns = st->ring_sample_ns ? st->ring_sample_ns : d->ring_poll_started_ns;
    if (sample_ns && now >= sample_ns && now - sample_ns >= RINGCON_REPORT_STALL_NS) {
        st->ring_valid = 0;
        st->ring_ready = 0;
        st->ring_raw_seen = 0;
        st->ring_sample_ns = 0;
        st->ring_frozen_run = 0;
        st->ring_cal_n = 0;
        st->ring_calpeak_active = 0;
        stalled = 1;
    }
    plat_mutex_unlock(&g_lock);
    if (stalled) {
        d->ring_enabled = 0;
        d->ring_watchdog_reinit = 1;
        if (d->ring_stall_recoveries < 3) d->ring_stall_recoveries++;
        rt_log("[HLE_WARN] ringcon-hid: no Ring-Con force report for 2 s; suspending stale input and reinitializing polling");
    }
}

// ---- 后台线程 --------------------------------------------------------------------------
// 每侧一个线程。打开失败时静默等 1 s 再枚举（没有手柄时不刷日志）；
// 读报告出错视为断开，写回 disconnected 后重新进入枚举循环。
static void device_thread(void *arg) {
    int side = (int)(intptr_t)arg;
    JoyDev *d = calloc(1, sizeof *d);
    if (!d) rt_fatal("ringcon-hid: cannot allocate the Joy-Con %s state", side_name(side));
    d->side = side;

    for (;;) {
        // 右 Joy-Con 尚未就绪的 IR 排队请求限时 30 秒；超时通知 IRS 降级，
        // 避免游戏因一直没有相机硬件而无限等待。手柄就绪后截止时间会清零。
        if (side == RINGCON_SIDE_RIGHT) ir_expire_waiting_request();
        // 《健身环大冒险》适配：F5 一键冷重连（热键检测见 ringcon_hotkeys_poll）。
        // 左右两个设备线程各自比较全局序号；命中后关闭自己的 HID 句柄、清空会话
        // 状态并立即重新枚举/打开（下一轮 if (!d->h) 分支会重走 joy_init 和完整
        // MCU 握手 0x22 -> 0x21 -> 0x59 -> 0x5C -> 0x5A，随后 2 帧自动归零）。
        // 注意这里关闭的是“本线程自己”的句柄，避免跨线程关闭 OVERLAPPED 句柄。
        if (ringcon_reconnect_pending(d)) {
            d->reconnect_seen = (uint32_t)__atomic_load_n(&g_reconnect_seq, __ATOMIC_ACQUIRE);
            if (d->h) {
                rt_log("[HLE_INFO] ringcon-hid: Joy-Con %s: F5 cold reconnect, closing the HID handle",
                       side_name(side));
                publish_disconnected(side);
                close_dev(d);
            }
            reset_session_state(d);
            continue;   // 立即重新枚举，不等待 1 s 重试间隔
        }
        if (!d->h) {
            if (!open_joycon(d)) {
                plat_wait_ns(1000000000ull);
                continue;
            }
            // 新打开的设备是一颗“新”的 MCU/传感器：MCU 会话、Ring-Con 重试计数
            // 与静止噪声底都从头开始（否则旧的 mcu_ready=1 会让新连接跳过 0x22/0x21）。
            d->mcu_ready = 0;
            d->ring_fail_run = 0;
            d->other_reply_logs = 0;
            d->noise_seed = 0;
            d->noise_logged = 0;
            if (!joy_init(d)) {
                rt_log("[HLE_WARN] ringcon-hid: Joy-Con %s initialization failed; retrying in 2 s",
                       side_name(side));
                close_dev(d);
                plat_wait_ns(2000000000ull);
                continue;
            }
            d->logged_first_report = 0;
            d->logged_imu = 0;          // 重连后重新打印首个 IMU 样本（核对轴/符号）
            // 《健身环大冒险》适配：新连接的 Joy-Con 可能还保留上一次的震动状态，
            // 让第一次 rumble_pump 先补发一次中性波形。
            d->rumble_sent_active = 1;
            d->rumble_last_gen = 0;
            d->rumble_last_ns = 0;
            // 重新连接后陀螺仪的静态零偏可能不同（温度/装配差异），必须重新学习；
            // 否则会把上一次手柄的零偏继续减掉，静立标定反而更不稳。
            memset(d->gyro_bias, 0, sizeof d->gyro_bias);
            d->have_last_acc = 0;
            d->gyro_static_run = 0;
            d->gyro_bias_ready = 0;
            d->next_log_ns = kern_now_ns() + 5000000000ull;
            d->next_ring_try_ns = kern_now_ns() + 1000000000ull;   // 《健身环大冒险》：1 s 后重试（原 5 s，首次启动太慢）
            publish_connected(side, side == RINGCON_SIDE_RIGHT ? d->ring_enabled : 0);
        }

        // 《健身环大冒险》适配：红外相机会话（只有右手柄）。ipc_irs 服务在 cmd 310
        // 登记 g_ir_want；真正的 MCU 握手在这里的设备线程里执行。红外会话会独占
        // 这个 HID 句柄（MCU 从外部总线切到 IR 模式），因此期间不跑 Ring-Con 轮询；
        // 会话结束后 ir_restore_after_ir 会把报告模式/MCU 恢复并让下面的重试块
        // 重新执行 0x22 -> 0x21 -> 0x59 -> 0x5C -> 0x5A。
        if (side == RINGCON_SIDE_RIGHT && d->h) {
            int want = __atomic_load_n(&g_ir_want, __ATOMIC_ACQUIRE);
            if (want && !d->ir_session) {
                ir_start_session(d);   // 失败时内部已调用 ir_fail_session 清理并通知 irs
            } else if (!want && d->ir_session) {
                ir_restore_after_ir(d, 0);
            }
            if (d->ir_session) {
                ir_stream_loop(d);     // 返回时 d->ir_session 已被清理
                rumble_pump(d);
                continue;              // 回到线程顶部：处理断开/重连/热键
            }
        }

        // 滑轨拔插后，握手失败或握手成功但压力反复冻结，都可能需要 F5 式冷重连。
        // 在重握手前检查冻结升级请求，避免握手成功立刻掩盖第三次冻结。
        // 只关闭本线程的右侧句柄；不递增全局 F5 序号，左侧绑腿不受影响。
        // IR 请求/会话期间不关闭句柄；30 秒冷却跨会话保留，防止重连风暴。
        if (side == RINGCON_SIDE_RIGHT && !d->ring_enabled && d->ring_seen_active &&
            (d->ring_setup_failures >= 3 || d->ring_stall_recoveries >= 3) && !d->ir_session &&
            !__atomic_load_n(&g_ir_want, __ATOMIC_ACQUIRE) && !ringcon_reconnect_pending(d)) {
            uint64_t now = kern_now_ns();
            if (now >= d->ring_cold_retry_ns) {
                d->ring_cold_retry_ns = now + 30000000000ull;
                rt_log("[HLE_WARN] ringcon-hid: Ring-Con recovery escalation (handshake failures=%d, freezes=%d); "
                       "automatically cold-reconnecting the right Joy-Con only (30 s cooldown)",
                       d->ring_setup_failures, d->ring_stall_recoveries);
                publish_disconnected(side);
                close_dev(d);
                reset_session_state(d);
                continue;
            }
        }

        // 《健身环大冒险》适配：外部总线假死看门狗（handle_report 在 g_lock 内置位）。
        // 这里在设备线程的安全点重新执行完整 MCU 初始化，避免在报告解析内部递归
        // 调用 ring_setup。只有右手柄（Ring-Con 所在侧）需要。
        if (side == RINGCON_SIDE_RIGHT && d->ring_watchdog_reinit) {
            d->ring_watchdog_reinit = 0;
            if (d->h) {
                d->ring_enabled = 0;
                d->mcu_ready = 0;    // 强制重新 0x22 -> 0x21 -> 0x59 -> 0x5C -> 0x5A
                d->ring_fail_run = 0;
                d->next_ring_try_ns = kern_now_ns() + 1000000000ull;   // 失败后由下方每秒重试
                if (ring_setup(d)) {
                    d->ring_enabled = 1;
                    ringcon_force_reset_on_attach();
                    rt_log("[HLE_INFO] ringcon-hid: Ring-Con MCU polling re-initialized by the frozen-force watchdog");
                    plat_mutex_lock(&g_lock);
                    g_side[RINGCON_SIDE_RIGHT].ring_ready = 1;
                    plat_mutex_unlock(&g_lock);
                } else {
                    rt_log("[HLE_WARN] ringcon-hid: Ring-Con MCU re-initialization after the frozen-force "
                           "watchdog failed; will retry every 1 s");
                }
            }
        }

        // Ring-Con 可能晚于 Joy-Con 上电/卡入滑轨：每 1 秒重试一次外部设备初始化。
        if (side == RINGCON_SIDE_RIGHT && !d->ring_enabled) {
            uint64_t now = kern_now_ns();
            if (now >= d->next_ring_try_ns) {
                d->next_ring_try_ns = now + 1000000000ull;
                if (ring_setup(d)) {
                    d->ring_enabled = 1;
                    ringcon_force_reset_on_attach();
                    rt_log("[HLE_INFO] ringcon-hid: Ring-Con detected on the right Joy-Con (MCU polling enabled)");
                    // 晚插入/热插拔场景同样补一次热键提示（内部原子标志保证只打印一次）。
                    ringcon_log_hotkey_hint();
                    plat_mutex_lock(&g_lock);
                    g_side[RINGCON_SIDE_RIGHT].ring_ready = 1;
                    int left = g_side[RINGCON_SIDE_LEFT].connected;
                    int right = g_side[RINGCON_SIDE_RIGHT].connected;
                    int ring = g_side[RINGCON_SIDE_RIGHT].ring_ready;
                    plat_mutex_unlock(&g_lock);
                    if (left && right && ring && !plat_xchg32(&g_logged_pair_ring, 1))
                        rt_log("[HLE_INFO] ringcon-hid: connected native Joy-Con Left / Right + Ring-Con");
                }
            }
        }


        int got = dev_read(d, d->in_buf, d->in_len, 250);
        if (got < 0) {
            rt_log("[HLE_WARN] ringcon-hid: Joy-Con %s read failed (GetLastError=%lu): disconnected",
                   side_name(side), d->last_error);
            publish_disconnected(side);
            d->ring_enabled = 0;
            d->ring_poll_started_ns = 0;
            d->ring_setup_failures = 0;
            d->ring_stall_recoveries = 0;
            // MCU/传感器会话随连接一起失效：重连后必须重新 0x22 -> 0x21，
            // 噪声底也要用新传感器的种子重新播种。
            d->mcu_ready = 0;
            d->ring_fail_run = 0;
            d->other_reply_logs = 0;
            d->noise_seed = 0;
            d->noise_logged = 0;
            d->logged_first_report = 0;
            d->logged_imu = 0;          // 断开重连后重新打印首个 IMU 样本
            // 零偏状态同样清零：新连接是一颗“新”陀螺仪，需要重新做静止校准。
            memset(d->gyro_bias, 0, sizeof d->gyro_bias);
            d->have_last_acc = 0;
            d->gyro_static_run = 0;
            d->gyro_bias_ready = 0;
            close_dev(d);
            plat_wait_ns(500000000ull);
            continue;
        }
        if (got > 0) handle_report(d, d->in_buf, got);
        // 《健身环大冒险》适配：设备静默（0x30 不再到来但句柄未报错）时也轮询一次
        // 热键。F5 因此可以在“MCU 假死且报告停流”的情况下强制关闭/重开 HID 句柄；
        // F6/F7 会按“还没有压力样本”给出警告，F9 仍可重置校准状态。
        else if (side == RINGCON_SIDE_RIGHT) {
            ringcon_check_report_silence(d);
            ringcon_hotkeys_poll(d);
        }
        // 《健身环大冒险》适配：在每个 0x30 报告之后发送 HD 震动。设备线程通常
        // 60 Hz 循环一次，正好与 Joy-Con 的震动刷新节奏一致；跨线程只传 SideState
        // 里的 4 字节块和截止时间，HID 写永远由本线程完成。
        rumble_pump(d);
    }
}

// ---- 对外接口（Windows） ----------------------------------------------------------------
static void start_once(void *arg) {
    (void)arg;
    // 先读取固定行程配置（环境变量/xc3.ini），保证两个设备线程启动时默认值已就绪。
    ringcon_defaults_load();
    // 左右各一个独立融合器：腿部（左）和 Ring-Con（右）的姿态互不影响。
    g_motion[RINGCON_SIDE_LEFT] = motion_new();
    g_motion[RINGCON_SIDE_RIGHT] = motion_new();
    if (!plat_thread_spawn(device_thread, (void *)(intptr_t)RINGCON_SIDE_LEFT, "joycon-L", 0))
        rt_log("[HLE_WARN] ringcon-hid: cannot start the left Joy-Con thread");
    if (!plat_thread_spawn(device_thread, (void *)(intptr_t)RINGCON_SIDE_RIGHT, "joycon-R", 0))
        rt_log("[HLE_WARN] ringcon-hid: cannot start the right Joy-Con thread");
    rt_log("[HLE_INFO] ringcon-hid: native Bluetooth Joy-Con driver started "
           "(VID %#x, PID %#x left / %#x right); hot-plug reconnects every 1 s",
           JOYCON_VID, JOYCON_L_PID, JOYCON_R_PID);
}

void ringcon_hid_start(void) {
    static PlatOnce once = PLAT_ONCE_INIT;
    plat_once(&once, start_once, NULL);
}

void ringcon_hid_reconnect(void) {
    ringcon_hid_start();
    ringcon_request_reconnect();
}

int ringcon_hid_side(int side, RingconHidSide *out) {
    if (!out) return 0;
    memset(out, 0, sizeof *out);
    if (side != RINGCON_SIDE_LEFT && side != RINGCON_SIDE_RIGHT) return 0;
    ringcon_hid_start();
    plat_mutex_lock(&g_lock);
    SideState *st = &g_side[side];
    if (st->connected) {
        out->connected = 1;
        out->buttons = st->buttons;
        out->stick_x = st->stick_x;
        out->stick_y = st->stick_y;
    }
    plat_mutex_unlock(&g_lock);
    return out->connected != 0;
}

// 统一计算 UI 与游戏实际使用的力度，先施加灵敏度再做最终钳位，避免两个读数口径不一致。
static float ringcon_normalize_force(int16_t raw, int16_t idle, int squeeze_range, int pull_range, int sensitivity) {
    int32_t delta = (int32_t)raw - (int32_t)idle;
    int32_t range = delta >= 0 ? squeeze_range : pull_range;
    // 调用者持有 g_lock；未单独校准时仍使用菜单/配置指定的行程，而非直接跳回编译期值。
    if (range <= 0) range = delta >= 0 ? g_default_squeeze : g_default_pull;
    if (range <= 0) range = delta >= 0 ? RINGCON_SQUEEZE_RANGE_DEFAULT : RINGCON_PULL_RANGE_DEFAULT;
    float value = (float)delta / (float)range;
    value *= (float)sensitivity / 1000.0f;
    if (value > 1.0f) value = 1.0f;
    if (value < -1.0f) value = -1.0f;
    return value;
}

int ringcon_hid_force(int16_t *raw, float *normalized) {
    int ok = 0;
    uint64_t now = kern_now_ns();
    ringcon_hid_start();
    plat_mutex_lock(&g_lock);
    SideState *st = &g_side[RINGCON_SIDE_RIGHT];
    int fresh = st->ring_sample_ns && now >= st->ring_sample_ns &&
                now - st->ring_sample_ns <= RINGCON_FORCE_STALE_NS;
    if (st->connected && st->ring_valid && st->ring_ready && fresh) {
        ok = 1;
        if (raw) *raw = st->ring_raw;
        if (normalized) {
            *normalized = ringcon_normalize_force(st->ring_raw, st->ring_idle, st->squeeze_range, st->pull_range,
                                                  g_sensitivity);
        }
    }
    plat_mutex_unlock(&g_lock);
    return ok;
}

int ringcon_hid_motion_read(int side, MotionState *out, int max, uint64_t now_ns) {
    if (side != RINGCON_SIDE_LEFT && side != RINGCON_SIDE_RIGHT) return 0;
    ringcon_hid_start();
    MotionFusion *m = g_motion[side];
    return m ? motion_read(m, out, max, now_ns) : 0;
}

void ringcon_hid_motion_restart(int side) {
    ringcon_hid_start();
    if (side < 0 || side > 1) {
        for (int i = 0; i < 2; i++)
            if (g_motion[i]) motion_restart(g_motion[i]);
    } else if (g_motion[side]) {
        motion_restart(g_motion[side]);
    }
}

int ringcon_hid_any_connected(void) {
    int any = 0;
    ringcon_hid_start();
    plat_mutex_lock(&g_lock);
    any = g_side[RINGCON_SIDE_LEFT].connected || g_side[RINGCON_SIDE_RIGHT].connected;
    plat_mutex_unlock(&g_lock);
    return any;
}

void ringcon_hid_status(RingconHidStatus *out) {
    if (!out) return;
    memset(out, 0, sizeof *out);
    uint64_t now = kern_now_ns();
    ringcon_hid_start();
    plat_mutex_lock(&g_lock);
    SideState *left = &g_side[RINGCON_SIDE_LEFT];
    SideState *right = &g_side[RINGCON_SIDE_RIGHT];
    out->left_connected = (uint8_t)left->connected;
    out->right_connected = (uint8_t)right->connected;
    out->ring_ready = (uint8_t)right->ring_ready;
    int fresh = right->ring_sample_ns && now >= right->ring_sample_ns &&
                now - right->ring_sample_ns <= RINGCON_FORCE_STALE_NS;
    out->force_valid = (uint8_t)(right->connected && right->ring_ready && right->ring_valid && fresh);
    out->raw = right->ring_raw;
    out->idle = right->ring_idle;
    out->squeeze_range = right->squeeze_range > 0 ? right->squeeze_range : g_default_squeeze;
    out->pull_range = right->pull_range > 0 ? right->pull_range : g_default_pull;
    out->sensitivity = g_sensitivity;
    if (out->force_valid) {
        out->normalized = ringcon_normalize_force(right->ring_raw, right->ring_idle, out->squeeze_range,
                                                  out->pull_range, g_sensitivity);
    }
    plat_mutex_unlock(&g_lock);
}

void ringcon_hid_set_config(int squeeze_range, int pull_range, int sensitivity) {
    if (squeeze_range < RINGCON_RANGE_MIN) squeeze_range = RINGCON_RANGE_MIN;
    if (squeeze_range > RINGCON_RANGE_MAX) squeeze_range = RINGCON_RANGE_MAX;
    if (pull_range < RINGCON_RANGE_MIN) pull_range = RINGCON_RANGE_MIN;
    if (pull_range > RINGCON_RANGE_MAX) pull_range = RINGCON_RANGE_MAX;
    if (sensitivity < 250) sensitivity = 250;
    if (sensitivity > 2000) sensitivity = 2000;
    ringcon_hid_start();
    plat_mutex_lock(&g_lock);
    g_default_squeeze = squeeze_range;
    g_default_pull = pull_range;
    g_sensitivity = sensitivity;
    // 立即覆盖右手柄当前行程；后续零点重锁/F9 也以菜单当前值为基准。
    g_side[RINGCON_SIDE_RIGHT].squeeze_range = squeeze_range;
    g_side[RINGCON_SIDE_RIGHT].pull_range = pull_range;
    plat_mutex_unlock(&g_lock);
}

// F6 的共用实现：将最新真实压力样本作为新的中性点，并清掉旧自动校准候选。
// 调用者必须已经持有 g_lock；这样设备线程的热键路径不会发生重复加锁。
static int ringcon_calibrate_idle_locked(int16_t *idle_out) {
    SideState *st = &g_side[RINGCON_SIDE_RIGHT];
    uint64_t now = kern_now_ns();
    if (!st->connected || !st->ring_ready || !st->ring_raw_seen || !st->ring_sample_ns ||
        now < st->ring_sample_ns || now - st->ring_sample_ns > RINGCON_FORCE_STALE_NS)
        return 0;
    int16_t idle = st->ring_raw;
    st->ring_idle = idle;
    st->ring_valid = 1;
    st->ring_cal_n = 0;
    st->ring_cal_pos = 0;
    st->ring_cal_logs = 0;
    st->ring_calpeak_active = 0;
    if (idle_out) *idle_out = idle;
    return 1;
}

// F6 的公开入口：UI 按钮和其它线程调用时由这里负责加锁。
int ringcon_hid_calibrate_idle(void) {
    int16_t idle = 0;
    ringcon_hid_start();
    plat_mutex_lock(&g_lock);
    int ok = ringcon_calibrate_idle_locked(&idle);
    plat_mutex_unlock(&g_lock);
    if (ok)
        rt_log("[HLE_INFO] ringcon-hid: idle zero recalibrated from the Ring-Con menu/F6: %d", (int)idle);
    else
        rt_log("[HLE_WARN] ringcon-hid: idle-zero calibration ignored: no live Ring-Con force sample is available");
    return ok;
}

// ---- 红外相机对外接口（Windows） --------------------------------------------------------
int ringcon_hid_ir_begin(unsigned tera_mode, unsigned mcu_major, unsigned mcu_minor) {
    ringcon_hid_start();
    // 将 IR 请求先记录下来，即使右侧 Joy-Con 仍在枚举/初始化中也不丢弃。
    // 设备线程会在右侧 HID 句柄完成 joy_init 后读取 g_ir_want 并启动 IR 会话；
    // 拒绝早到请求会让 irs 将相机永久标为 Unconnected，游戏不会自动重试。
    plat_mutex_lock(&g_ir_request_lock);
    int right_ready = __atomic_load_n(&g_ir_right_connected, __ATOMIC_ACQUIRE);
    __atomic_store_n(&g_ir_host_mode, (int32_t)tera_mode, __ATOMIC_RELEASE);
    __atomic_store_n(&g_ir_mcu_major, mcu_major, __ATOMIC_RELEASE);
    __atomic_store_n(&g_ir_mcu_minor, mcu_minor, __ATOMIC_RELEASE);
    __atomic_store_n(&g_ir_blobs, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&g_ir_frag_errors, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&g_ir_state, 1, __ATOMIC_RELEASE);   // 1 = setup / waiting for right Joy-Con
    __atomic_add_fetch(&g_ir_request_seq, 1, __ATOMIC_RELEASE);
    g_ir_wait_right_deadline_ns = right_ready ? 0 : kern_now_ns() + RINGCON_IR_WAIT_RIGHT_TIMEOUT_NS;
    __atomic_store_n(&g_ir_want, 1, __ATOMIC_RELEASE);
    plat_mutex_unlock(&g_ir_request_lock);
    if (right_ready)
        rt_log("[HLE_INFO] ringcon-hid: IR session requested by irs (TeraPlugin mode=%u, required MCU %u.%u)",
               tera_mode, mcu_major, mcu_minor);
    else
        rt_log("[HLE_INFO] ringcon-hid: IR request queued until the right Joy-Con is ready "
               "(TeraPlugin mode=%u, required MCU %u.%u)", tera_mode, mcu_major, mcu_minor);
    return 1;
}

void ringcon_hid_ir_end(void) {
    // 递增序号立即使初始化中的旧请求失效；未被设备线程消费的排队请求也回到 idle。
    plat_mutex_lock(&g_ir_request_lock);
    __atomic_add_fetch(&g_ir_request_seq, 1, __ATOMIC_RELEASE);
    __atomic_store_n(&g_ir_want, 0, __ATOMIC_RELEASE);
    g_ir_wait_right_deadline_ns = 0;
    if (__atomic_load_n(&g_ir_state, __ATOMIC_ACQUIRE) == 1)
        __atomic_store_n(&g_ir_state, 0, __ATOMIC_RELEASE);
    plat_mutex_unlock(&g_ir_request_lock);
}

int ringcon_hid_ir_status(RingconIrStatus *out) {
    if (!out) return 0;
    memset(out, 0, sizeof *out);
    int st = __atomic_load_n(&g_ir_state, __ATOMIC_ACQUIRE);
    out->streaming = st == 2;
    out->failed = st == 3;
    out->host_mode = (unsigned)__atomic_load_n(&g_ir_host_mode, __ATOMIC_RELAXED);
    out->cam_mode = (unsigned)__atomic_load_n(&g_ir_cam_mode, __ATOMIC_RELAXED);
    out->blobs = __atomic_load_n(&g_ir_blobs, __ATOMIC_RELAXED);
    out->frag_errors = __atomic_load_n(&g_ir_frag_errors, __ATOMIC_RELAXED);
    return __atomic_load_n(&g_ir_right_connected, __ATOMIC_ACQUIRE);
}

#else   // !_WIN32

// 非 Windows 平台（Linux/SDL 构建）：没有 SetupAPI/HID 头文件，编译成安全的空实现。
// 输入继续走原有 SDL 路径，hidbus 写入静态 idle 2280，游戏流程不受影响。
#include <string.h>

#include "host.h"
#include "ringcon_hid.h"
// 空实现的启动日志同样依赖平台层原子操作，不能仅在 Windows 分支包含声明。
#include "platform/platform.h"

void ringcon_hid_start(void) {
    static int32_t logged;
    if (!plat_xchg32(&logged, 1))
        rt_log("[HLE_INFO] ringcon-hid: native Joy-Con driver is Windows-only; input stays on SDL");
}

int ringcon_hid_side(int side, RingconHidSide *out) {
    (void)side;
    if (out) memset(out, 0, sizeof *out);
    return 0;
}

int ringcon_hid_force(int16_t *raw, float *normalized) {
    (void)raw;
    (void)normalized;
    return 0;
}

int ringcon_hid_motion_read(int side, MotionState *out, int max, uint64_t now_ns) {
    (void)side;
    (void)out;
    (void)max;
    (void)now_ns;
    return 0;
}

void ringcon_hid_motion_restart(int side) { (void)side; }

int ringcon_hid_any_connected(void) { return 0; }
// 非 Windows 没有原生 HID 设备线程；保留接口供跨平台菜单链接，按钮在 UI 中禁用。
void ringcon_hid_reconnect(void) {}
void ringcon_hid_status(RingconHidStatus *out) { if (out) memset(out, 0, sizeof *out); }
void ringcon_hid_set_config(int squeeze_range, int pull_range, int sensitivity) {
    (void)squeeze_range; (void)pull_range; (void)sensitivity;
}
int ringcon_hid_calibrate_idle(void) { return 0; }

// 非 Windows：没有原生红外相机通道；irs 服务继续走“相机不可用”的降级分支。
int ringcon_hid_ir_begin(unsigned tera_mode, unsigned mcu_major, unsigned mcu_minor) {
    (void)tera_mode;
    (void)mcu_major;
    (void)mcu_minor;
    return 0;
}
void ringcon_hid_ir_end(void) {}
int ringcon_hid_ir_status(RingconIrStatus *out) {
    if (out) memset(out, 0, sizeof *out);
    return 0;
}

// 非 Windows：没有原生 HID 通道，震动继续由 SDL 手柄路径处理。
void ringcon_hid_rumble(int side, float amp_lo, float freq_lo, float amp_hi, float freq_hi, uint32_t ms) {
    (void)side;
    (void)amp_lo;
    (void)freq_lo;
    (void)amp_hi;
    (void)freq_hi;
    (void)ms;
}

#endif   // _WIN32

// 平台无关的输入合并：把某一侧物理输入叠加到宿主输入上。
// 放在两种平台之外，保证 ipc_hid.c / ov_input.c 只需要调用这一个函数。
void ringcon_hid_merge_side(int side, uint64_t host_buttons, int32_t host_x, int32_t host_y,
                            uint64_t *buttons, int32_t *x, int32_t *y) {
    if (!buttons || !x || !y) return;
    *buttons = host_buttons;
    *x = host_x;
    *y = host_y;

    RingconHidSide s;
    if (!ringcon_hid_side(side, &s) || !s.connected) return;

    // 按键永远合并（键盘/普通手柄仍可用于菜单和辅助操作）。
    *buttons |= s.buttons;

    // 摇杆取偏移更大的一侧：原装摇杆回中时的微小偏移不会覆盖键盘方向键。
    int64_t host = (int64_t)host_x * host_x + (int64_t)host_y * host_y;
    int64_t dev = (int64_t)s.stick_x * s.stick_x + (int64_t)s.stick_y * s.stick_y;
    if (dev > host) {
        *x = s.stick_x;
        *y = s.stick_y;
    }
}
