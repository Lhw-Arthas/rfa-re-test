// 《健身环大冒险》适配：Windows 原生蓝牙 Joy-Con / Ring-Con HID 驱动。
//
// 背景：上游 runtime 只通过 SDL 的普通手柄通道读输入。SDL 能识别 Joy-Con，却不知道
// 插在右手柄滑轨上的 Ring-Con（它走 Joy-Con 的 MCU 外部设备总线，需要 0x21/0x59/0x5A
// 等子命令初始化），因此《健身环大冒险》拿不到挤压/拉开力度。本模块用 Windows 原生
// SetupAPI + HID API 直接打开原装手柄：
//   PID 0x2006 = Joy-Con (L)（腿部固定带）
//   PID 0x2007 = Joy-Con (R)（插着 Ring-Con）
// VID 固定为任天堂的 0x057E。
//
// 线程模型：
//   - ringcon_hid_start() 启动左右两个后台线程，各自负责枚举 -> 打开 -> 初始化 ->
//     读取输入报告；设备断开后自动回到枚举循环，实现热插拔重连。
//   - 读到的按键/摇杆、Ring-Con 原始压力值、六轴样本分别以原子快照/独立
//     MotionFusion 的形式提供给 runtime 的输入与 hidbus 后端。
//   - 所有函数都可以从任意线程调用；底层用 PlatMutex 保护快照。
//
// 本文件只暴露平台无关的接口；非 Windows 平台在 ringcon_hid.c 里编译成空实现，
// 保证 Linux/SDL 构建不会因为 Windows 头文件而失败。
#pragma once
#include <stdint.h>

#include "input.h"   // MotionState（六轴样本，与 nn::hid::SixAxisSensorState 同布局）

// 左右侧编号：与 Switch 的 Joy-Con 物理位置一致，也用作 g_side[] 的下标。
enum {
    RINGCON_SIDE_LEFT = 0,    // Joy-Con (L)，PID 0x2006：腿部固定带
    RINGCON_SIDE_RIGHT = 1,   // Joy-Con (R)，PID 0x2007：Ring-Con
};

// 一侧原装 Joy-Con 的最新输入快照。
//   buttons  ：libnx HidNpadButton 位序（A=0、B=1、X=2、Y=3、StickL=4、StickR=5、
//              L=6、R=7、ZL=8、ZR=9、Plus=10、Minus=11、Left=12、Up=13、Right=14、
//              Down=15），只包含该侧手柄上真实存在的按键；
//   stick_x/y：该侧手柄自己的摇杆，范围 -32767..32767，向上为 +y，已按 SPI 校准
//              归一并带死区；左手柄只有左摇杆，右手柄只有右摇杆。
typedef struct {
    uint8_t connected;        // 1 = 设备已打开、初始化完成并正在收报告
    uint64_t buttons;         // libnx HidNpadButton 位
    int32_t stick_x, stick_y; // 该侧摇杆（未连接时恒为 0）
} RingconHidSide;

// F1 Ring-Con 页使用的诊断快照。force_valid 代表零点已锁定并正在输出真实压力数据。
typedef struct {
    uint8_t left_connected, right_connected, ring_ready, force_valid;
    int16_t raw, idle;
    float normalized;          // 推压为正、拉伸为负，范围 -1..1
    int32_t squeeze_range, pull_range;
    int32_t sensitivity;        // 千分比，1000 = 100%
} RingconHidStatus;

// 读取 Ring-Con 页状态；所有字段由驱动快照填充，不阻塞设备线程。
void ringcon_hid_status(RingconHidStatus *out);
// 调整实时量程和灵敏度。范围限制由驱动再次校验；灵敏度以千分比传入。
void ringcon_hid_set_config(int squeeze_range, int pull_range, int sensitivity);
// 触发与 F5 相同的左右 Joy-Con + Ring-Con MCU 冷重连；设备线程在安全点自行关闭和重开句柄。
void ringcon_hid_reconnect(void);
// 执行 F6 的静止归零：将当前真实压力样本设为零点；没有 Ring-Con 样本时返回 0。
int ringcon_hid_calibrate_idle(void);

// 启动后台枚举/读取线程。幂等；重复调用只会在第一次真正创建线程。
// 由 ipc_hid.c 在 HID 共享内存映射完成后调用，ipc_hidbus.c 也会在第一次启用
// JoyPolling 时调用一次作为兜底。
void ringcon_hid_start(void);

// 读取一侧的最新快照。side 为 RINGCON_SIDE_LEFT/RIGHT。
// 返回 1 表示该侧原装 Joy-Con 在线，*out 已填写；0 表示未连接（*out 全部清零）。
int ringcon_hid_side(int side, RingconHidSide *out);

// 把一侧的物理输入合并进宿主输入（键盘 / 普通 SDL 手柄）：
//   - 按键：宿主位与物理位按位 OR，保证键盘在菜单里仍然可用；
//   - 摇杆：取偏移更大的一侧，避免物理摇杆回中时盖住键盘方向键。
// 无论设备是否在线，都会先把 host_* 复制到输出，调用方可以无条件使用。
void ringcon_hid_merge_side(int side, uint64_t host_buttons, int32_t host_x, int32_t host_y,
                            uint64_t *buttons, int32_t *x, int32_t *y);

// Ring-Con 压力值（仅右手柄）。
//   raw        ：Input Report 0x30 里的原始有符号 16 位压力值（report[39..40]）；
//   normalized ：以静止零点为 0，推压按 squeeze_range（默认 1500）、拉伸按
//                pull_range（默认 1800）归一到 -1..1。
// 返回 1 表示右手柄在线且已识别到 Ring-Con；0 表示没有物理数据（调用方应回退到
// 静态 idle 值 2280，保证游戏轮询不会因为没有样本而停住）。
int ringcon_hid_force(int16_t *raw, float *normalized);

// 《健身环大冒险》适配：HD 震动。游戏送来的两个频带（幅度 0..1，频率 Hz）由
// 原生驱动编码成 Joy-Con 的 4 字节震动块，通过输出报告 0x10 发送；ms 为保持时间
// （游戏每帧刷新，停止刷新后到期自动回中性）。side：0 左 / 1 右 / -1 两侧。
// 非 Windows 平台为空实现，震动仍由 SDL 手柄路径负责。
void ringcon_hid_rumble(int side, float amp_low, float freq_low, float amp_high, float freq_high, uint32_t ms);

// 取一侧的六轴样本（newest first），语义与 motion_read() 相同：
// 返回写入 out 的条数，0 表示该侧没有新的物理样本（调用方回退到全局 MotionFusion）。
int ringcon_hid_motion_read(int side, MotionState *out, int max, uint64_t now_ns);

// 让一侧（-1 = 两侧）的融合姿态在下一帧重新对齐，对应游戏 StartSixAxisSensor。
void ringcon_hid_motion_restart(int side);

// 任一侧原装 Joy-Con 在线时返回 1。供日志/诊断用。
int ringcon_hid_any_connected(void);

// ---- 《健身环大冒险》适配：右侧 Joy-Con 红外相机（心率 / 手部分析） ----------------
//
// 游戏通过 irs 服务启动 “TeraPlugin” 处理器后，本驱动把右侧 Joy-Con 的 MCU 切到
// 红外手部分析模式（MCU IR mode 0x08/0x09/0x0A，见 pineapple-src 与 CTCaer 的
// mcu_ir_registers_map.md），并持续读取 0x31 报告里的 300 字节插件数据包。
// 每个包由台架侧（ipc_irs.c）写入 irsensor 共享内存的 TeraPlugin Lifo，游戏自己的
// jaimev2 解码器与心率算法随后照常运行——这里不伪造心率，也不跳过相机。
//
// 该接口不阻塞：begin() 只登记请求，真正的 MCU 握手发生在右手柄设备线程里。
// begin() 返回 1 表示右侧 Joy-Con 在线并已接受请求；0 表示没有相机可用。
typedef struct {
    int streaming;        // 1 = 已进入红外数据流，300 字节包正在转发
    int failed;           // 1 = 本次会话初始化失败/设备断开（游戏应回退）
    unsigned host_mode;   // 游戏请求的 TeraPlugin 模式（HandAnalysis: 5/6/7/0xA）
    unsigned cam_mode;    // 实际下发给 MCU 的红外模式（8/9/10）
    unsigned blobs;       // 已转发的 300 字节插件包数量
    unsigned frag_errors; // 片号异常/短报告次数（诊断用）
} RingconIrStatus;

// tera_mode：TeraPlugin 模式（HandAnalysis 5/6/7/0xA）。
// mcu_major/mcu_minor：游戏在 RunTeraPluginProcessor 配置里要求的 IR MCU 固件版本。
//   SDK 的 RunHandAnalysis 固定填 8.27（0x0008/0x001B），真实 irs 服务会把它原样
//   放进 ConfigureIR 的“required MCU version”字段；这里也照做，避免向相机声明一个
//   比它实际功能更低的版本（某些固件会据此选择兼容/旧版数据通路）。
int ringcon_hid_ir_begin(unsigned tera_mode, unsigned mcu_major, unsigned mcu_minor);
void ringcon_hid_ir_end(void);
int ringcon_hid_ir_status(RingconIrStatus *out);
