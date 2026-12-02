// 《健身环大冒险》适配：hid / IAppletResource 服务后端。
//
// Ring Fit 1.2.0 的 SDK 在 nn::hid::InitializeDebugPad() 中并不是直接读宿主手柄，而是走标准
// Horizon IPC：
//   sm::GetServiceHandle("hid")                     -> IHidServer 会话
//   IHidServer::CreateAppletResource (cmd 0)        -> IAppletResource 子会话
//   IAppletResource::GetSharedMemoryHandle (cmd 0)  -> 0x40000 字节 HID 共享内存句柄
//   客户端随后用 svcMapSharedMemory 映射这块内存，再调用 ActivateDebugPad / ActivateNpad 等命令。
//
// 本文件只实现“让 SDK 初始化与输入路径成立”所需的命令：
//   - 真正的 0x40000 字节共享内存（mem_kernel_alloc，零初始化，guest 可见）；
//   - CreateAppletResource / GetSharedMemoryHandle；
//   - DebugPad、TouchScreen、Mouse、Keyboard、Npad 的激活命令；
//   - SetSupportedNpadStyleSet / IdType、AcquireNpadStyleSetUpdateEventHandle、GetPlayerLedPattern；
//   - Joy-Con 持握/分配模式、振动查询等常见命令。
// 未识别的命令打印 [HLE_WARN] 后返回 ResultSuccess，避免可选功能把启动流程打断。
//
// 注意：现有 runtime/ov_input.c 已经把 nn::hid::GetNpadStates / GetNpadState / 六轴传感器等
// 高层 API 直接接到宿主 SDL/Win32 手柄；这里的共享内存主要保证 SDK 低层访问器初始化成功。
// 将来若 Ring Fit 直接读取共享内存中的 DebugPad/Npad 状态，可在此文件里按
// pineapple-src/.../shared_memory_format.h 的布局填充 LIFO。
//
// ==== 0x58CCA（ResultNpadNotConnected, HID 模块描述 710）的根因与修复 ====
// 本运行时的 svcMapSharedMemory(0x13)/svcMapTransferMemory(0x51) 不是物理页别名，而是把源缓冲区
// 复制到客户端地址（见 ipc.h 的 IpcTransferMemory）。SDK 客户端在映射后会调用自己的
// SharedMemoryFormat 初始化函数（gen/sdk/sdk_0020.c 的 f_7002f48b80，npad 段 0x9A00）把这份
// 副本整体清零、重建所有 Npad LIFO；随后 sdk+0x357290 的低层调用
// （经 GOT 0x7003DE4468 进入导入函数）从副本读到的 Npad 状态无效，返回 0x58CCA，
// 包装层随即断言退出。之前服务端只写 mem_kernel_alloc 的源缓冲区，SDK 根本看不到，
// 所以把 Player1 从 FullKey 改成 JoyDual 也不会改变结果。
//
// 修复分两层，缺一不可：
//   1) ipc.c 在复制完成后调用 IpcTransferMemory.on_map → hid_on_mapped：把 g_hid.shared 切到
//      客户端副本。之后我们的 Npad 状态读写与 SDK 看到的是同一份内存。
//   2) boot.c 在 ldr_load 之后、hostfn_seal 之前调用 hid_patch_sdk_style_get()：替换 sdk
//      模块的 HID 低层 getter GOT 槽（0x11E4468、0x11E4348 颜色、0x11E4350 左右双色）。
//
// 更正（后续日志与 gen 代码核对）：0x11E4468 槽导入的符号是
//   nn::hid::detail::GetNpadJoyAssignment(NpadJoyAssignmentMode*, const u32&)，
// 不是 GetNpadStyleSet。它的合法返回只有 0(Dual)/1(Single)；旧 host 实现把 JoyDual
// 样式位 0x4 写进 out，游戏轮询到非法值后停在“连接健身环”之前，hidbus 状态机
// （main f_700010d1c0 的 state 1/8）永远不启动。
//
// 最新 IDA 反编译（main+0xfc380 / main+0xf9520）证明游戏会调用
// SetNpadJoyAssignmentModeSingle(id=0, NpadJoyDeviceType::Right)，随后每帧检查：
//   GetNpadJoyAssignment(Player1/id 0) == 1 (Single)
//   GetNpadJoyAssignment(Player2/id 1) == 0 (Dual)
// 正确的共享内存布局因此是：
//   Player1 (id=0) = JoyRight(0x10) 单手柄 + joy_right Lifo（右手/Ring-Con）；
//   Player2 (id=1) = JoyDual(0x4) 左半 + joy_dual/joy_left Lifo（左手/腿部固定带）。
// g_hid.joy_assignment_mode[0/1] 按 NpadId 分别记录（拆分后为 1/0，默认 0/0），
// SetNpadJoyAssignmentModeSingle/Dual 只改被指定的那个 id，并自动维护另一半。
// 旧实现把两个 id 写成同一个值（1/1 或 0/0），main+0xfc380 永远认为模式又变了，
// 控制器管理器的 cWatch 状态无法推进，hidbus（Ring-Con）永远不会初始化。
//
// 另外 hid_repair_npad_state() 会在发现 SDK 把 style_tag 清零后按当前模式恢复
// Player1+Player2（或 Handheld）状态，并补齐颜色字段、DeviceType、电量与分配模式；
// NN_ABORT 诊断时打印当前共享内存视图（含颜色属性），便于排查。
//
// ==== 颜色接口（安装指南结束后的手柄确认界面） ====
// nn::hid::GetNpadControllerColor 的包装层在 sdk+0x355e60，低层 getter 经 sdk GOT 0x348
// 读取共享内存 NpadInternalState 的 fullkey_color / joycon_color。SDK 把客户端映射重新
// 初始化后，style_tag 与颜色 attribute 都可能被清成 0/NoController，getter 返回 0x58CCA，
// 包装层在 sdk+0x355f1c 触发 NN_ABORT（本次崩溃）。修复：
//   - hid_fill_active_pad() 为 Player1(下标 0) 与 Handheld(下标 9) 两个条目写满颜色：
//     fullkey = 左蓝/黑，joycon.left = 蓝/黑，joycon.right = 红/黑，attribute = Ok(0)；
//   - 替换 sdk GOT 0x348（单色）与 0x350（左右双色）为宿主 getter；
//   - ov_input.c 另加 GetNpadControllerColor / GetNpadJoyConColor 的 HOST_OVERRIDE 兜底。
// 颜色编码是 0xAARRGGBB，但 NpadColor 在内存里是 {r,g,b,a} 四个字节，必须按字节写。
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "cfg.h"
#include "host.h"
#include "input.h"    // input_poll：把宿主键盘/手柄合并成 Switch npad 按键与摇杆
#include "ipc.h"
#include "ov.h"       // ov_handheld()：把当前运行模式（docked/handheld）映射成 Npad 样式
#include "platform/platform.h"
#include "ringcon_hid.h"   // 原装蓝牙 Joy-Con (L)/(R) 的按键/摇杆

// 《健身环大冒险》适配：安装指南 / 腿部校准的周期探针默认关闭，只有 XC3_HID_DIAG=1
// （环境变量或 xc3.ini 的同名键）才输出。这些探针在标定页每帧被调用（内部限频后仍会
// 每 500 ms 格式化一整行状态），装带/校准完成后就不该再产生后台日志开销。
// 观察器安装、致命错误等一次性日志不受影响。
static int hid_diag_on(void) {
    static int on = -1;   // -1 = 还没读过配置
    if (on < 0) {
        const char *e = cfg_get("XC3_HID_DIAG");
        on = e && *e && strcmp(e, "0") && strcmp(e, "off") && strcmp(e, "OFF");
    }
    return on;
}

#define HID_SHARED_SIZE 0x40000u   // nn::hid::detail::SharedMemoryFormat（yuzu 静态断言 0x40000）
#define HID_PERM_RW 3u
#define HID_STYLE_FULL_KEY 1u      // NpadStyleSet::Fullkey = 1<<0
#define HID_STYLE_HANDHELD 2u      // NpadStyleSet::Handheld = 1<<1
#define HID_STYLE_JOY_DUAL 4u      // NpadStyleSet::JoyDual = 1<<2（不是 0x10；0x10 是 JoyRight）
#define HID_STYLE_JOY_LEFT 8u      // NpadStyleSet::JoyLeft = 1<<3
#define HID_STYLE_JOY_RIGHT 0x10u  // NpadStyleSet::JoyRight = 1<<4

// nn::hid::detail::SharedMemoryFormat 中 NPad 段的偏移/尺寸（yuzu shared_memory_format.h）：
//   npad            0x9A00，每个 NpadSharedMemoryEntry 0x5000，共 10 个
//   NpadInternalState 内各 Lifo 偏移（每个 Lifo 0x350：头 0x20 + 17 * 0x30 条目）：
//     fullkey 0x28, handheld 0x378, joy_dual 0x6C8, joy_left 0xA18, joy_right 0xD68
//   DeviceType 0x4188，SystemProperties 0x4190（6 个 SixAxis Lifo 各 0x708 之后）。
#define HID_NPAD_BASE 0x9A00u
#define HID_NPAD_ENTRY 0x5000u
// 10 个 NpadSharedMemoryEntry 的下标：0..7 = Player1..8，8 = Other，9 = Handheld（NpadIdType 0x20）。
#define HID_NPAD_ID_PLAYER1 0u
#define HID_NPAD_ID_PLAYER2 1u
#define HID_NPAD_ID_HANDHELD 9u
#define HID_NPAD_FULLKEY_LIFO 0x28u
#define HID_NPAD_HANDHELD_LIFO 0x378u
#define HID_NPAD_JOY_DUAL_LIFO 0x6C8u
#define HID_NPAD_JOY_LEFT_LIFO 0xA18u
#define HID_NPAD_JOY_RIGHT_LIFO 0xD68u
#define HID_NPAD_DEVICE_TYPE 0x4188u
#define HID_NPAD_SYSTEM_PROPERTIES 0x4190u
// 《健身环大冒险》适配：Single 模式（左右 Joy-Con 拆分）时两个条目的 DeviceType。
// 按本轮日志/游戏期望写 JoyLeft=0x4、JoyRight=0x8；该字段只是“设备形态”描述，
// 真正决定手柄是否连接/用哪条 Lifo 的是 +0x00 的 style_tag。
#define HID_NPAD_DEVICE_JOY_LEFT 0x4u
#define HID_NPAD_DEVICE_JOY_RIGHT 0x8u
// NpadAttribute 的连接位：bit0 is_connected、bit2 is_left_connected、
// bit4 is_right_connected。单手柄条目带上对应的一侧，JoyDual 用 0x15。
#define HID_ATTR_CONNECTED 0x01u
#define HID_ATTR_LEFT_CONNECTED 0x04u
#define HID_ATTR_RIGHT_CONNECTED 0x10u
#define HID_ATTR_JOY_LEFT (HID_ATTR_CONNECTED | HID_ATTR_LEFT_CONNECTED)     // 0x05
#define HID_ATTR_JOY_RIGHT (HID_ATTR_CONNECTED | HID_ATTR_RIGHT_CONNECTED)   // 0x11
#define HID_ATTR_JOY_DUAL (HID_ATTR_CONNECTED | HID_ATTR_LEFT_CONNECTED | HID_ATTR_RIGHT_CONNECTED)  // 0x15
// NPadSystemProperties（s64）的位定义（pineapple types/npad_types.h）：
//   bit0..2  is_charging_joy_dual/left/right，bit3..5 is_powered_joy_dual/left/right，
//   bit11    is_vertical，bit12 is_horizontal，bit13 use_plus，bit14 use_minus，
//   bit15    use_directional_buttons。
// yuzu 的 JoyconDual / Handheld 初始化写的是 is_vertical|use_plus|use_minus|
// use_directional_buttons = 0xE800；旧代码的 0xF000 实际置的是 is_horizontal
// （横握），与 Ring-Con/腿部固定带所需的双手竖握 JoyDual 不符，现改为 0xE800。
// 紧随其后：NpadSystemButtonProperties(0x4198, u32)，然后是三组 NpadBatteryLevel
// （0x419C/0x41A0/0x41A4，u32；Empty=0, Critical=1, Low=2, High=3, Full=4）。
// 《健身环大冒险》的健身环检测/手柄确认界面可能用它们判断手柄是否可用。
#define HID_NPAD_SYSTEM_PROPERTIES_VERTICAL 0xE800u
#define HID_NPAD_BATTERY_DUAL 0x419Cu
#define HID_NPAD_BATTERY_LEFT 0x41A0u
#define HID_NPAD_BATTERY_RIGHT 0x41A4u
#define HID_BATTERY_FULL 4u
// Lifo<NPadGenericState,17>：头 0x20（timestamp/total/tail/count），随后 17 个
// AtomicStorage<NPadGenericState>，每个 8 字节 sampling + 0x28 字节状态 = 0x30。
// 共享内存布局取自 pineapple-src hid/ring_lifo.h 与 npad_types.h。
#define HID_LIFO_ENTRIES 17u
#define HID_LIFO_ENTRY_SIZE 0x30u

// ===== 六轴传感器 Lifo（《健身环大冒险》腿部固定带检测的关键数据通道） =====
//
// IDA（main.i64）核对结果：游戏每帧在 sub_7100EFF2C0 里通过
// nn::hid::GetSixAxisSensorStates 读取 16 条六轴样本，存进自己的每帧输入历史；
// 腿部固定带 / 原地跑步检测（cSequenceState_LegConSlow 的“静音标定”分支）再从这个
// 历史里取加速度帧间差与由 orientation 解算的膝角。除了上面被覆写的
// detail::GetSixAxisSensorStates 之外，游戏的中间件也可能像真机应用一样直接读
// HID 共享内存里的 SixAxisSensorLifo；而旧实现从未写过这 6 条 Lifo，SDK 初始化后
// 它们全是 0，直接读取方永远等不到有效样本。
//
// NpadInternalState 里的 6 条 SixAxis Lifo 偏移可由现有 DeviceType=0x4188 反推：
//   system_ext_lifo 结束于 0x1758，之后每条 = CommonHeader 0x20 +
//   17 × (AtomicStorage.sampling_number 8 + SixAxisSensorState 0x60) = 0x708。
#define HID_NPAD_SIXAXIS_FULLKEY_LIFO 0x1758u
#define HID_NPAD_SIXAXIS_HANDHELD_LIFO 0x1E60u
#define HID_NPAD_SIXAXIS_DUAL_LEFT_LIFO 0x2568u
#define HID_NPAD_SIXAXIS_DUAL_RIGHT_LIFO 0x2C70u
#define HID_NPAD_SIXAXIS_LEFT_LIFO 0x3378u
#define HID_NPAD_SIXAXIS_RIGHT_LIFO 0x3A80u
#define HID_SIXAXIS_ENTRIES 17u
#define HID_SIXAXIS_ENTRY_SIZE 0x68u   // s64 AtomicStorage.sampling + MotionState 0x60
#define HID_SIXAXIS_STATE_OFF 0x08u    // SixAxisSensorState 在条目内的偏移

// 《健身环大冒险》适配：NpadInternalState 里的颜色字段（安装指南结束后的手柄确认界面
// 会调用 nn::hid::GetNpadControllerColor，读的就是这些字段）。
// 布局取自 pineapple-src/src/hid_core/resources/shared_memory_format.h 的 NpadInternalState：
//   0x00 NpadStyleTag          0x04 NpadJoyAssignmentMode
//   0x08 NpadFullKeyColorState { attribute; NpadControllerColor fullkey; }   -> 0x08..0x13
//   0x14 NpadJoyColorState     { attribute; left; right; }                   -> 0x14..0x27
//   0x28 fullkey_lifo（与上面的 HID_NPAD_FULLKEY_LIFO 完全吻合，可用来校验偏移）
// 注意 ColorAttribute 的取值来自 pineapple hid_types.h：
//   Ok = 0、ReadError = 1、NoController = 2 —— 因此“有效颜色”必须写 0，写 1 反而会被
//   SDK 当成读取失败。
#define HID_NPAD_COLOR_FULLKEY_ATTR 0x08u
#define HID_NPAD_COLOR_FULLKEY_BODY 0x0Cu
#define HID_NPAD_COLOR_FULLKEY_BUTTON 0x10u
#define HID_NPAD_COLOR_JOYCON_ATTR 0x14u
#define HID_NPAD_COLOR_JOYCON_LEFT_BODY 0x18u
#define HID_NPAD_COLOR_JOYCON_LEFT_BUTTON 0x1Cu
#define HID_NPAD_COLOR_JOYCON_RIGHT_BODY 0x20u
#define HID_NPAD_COLOR_JOYCON_RIGHT_BUTTON 0x24u
#define HID_COLOR_ATTR_OK 0u

// 颜色值用 nn::hid 的 0xAARRGGBB 形式（与 pineapple settings_input.h 的
// JOYCON_BODY_NEON_BLUE / JOYCON_BODY_NEON_RED 同一编码）。NpadColor 在共享内存里
// 是 { r, g, b, a } 四个独立字节（GetNpadColor：r = (v>>16)&0xFF, g = (v>>8)&0xFF,
// b = v&0xFF, a = 0xFF），所以必须按字节拆开写；直接把 u32 小端写进去会让 R/B 颠倒，
// 蓝色会变成橙红色。
#define HID_JOYCON_LEFT_BODY 0xFF1E90FFu    // 左手 Joy-Con：蓝色机身
#define HID_JOYCON_RIGHT_BODY 0xFFFF3C28u   // 右手 Joy-Con：红色机身
#define HID_JOYCON_BUTTON 0xFF000000u       // 两侧按键：黑色（alpha = 0xFF）

// sdk 模块 f_70031380e0 从 0x7003DE4000 + 0x468 读取导入函数指针，唯一的调用者是
// sdk+0x357290（f_7002f57290）。
//
// 更正：该 GOT 槽导入的符号是
//   _ZN2nn3hid6detail20GetNpadJoyAssignmentEPNS0_21NpadJoyAssignmentModeERKj
// 即 nn::hid::detail::GetNpadJoyAssignment，而不是 GetNpadStyleSet。调用者
// sdk+0x357290 把 out 里的 32 位值直接返回给游戏，所以游戏得到的是
// NpadJoyAssignmentMode（0 = Dual，1 = Single）。旧实现写入了 JoyDual 样式位 0x4，
// 游戏读到非法枚举值后停在连接健身环之前（详见 ov_sdk_hid_joy_assignment_get）。
// 真正的低层 getter 在 Npad 对象缺失时返回 ResultNpadNotConnected(0x58cca)；这里用
// 宿主实现返回 ResultSuccess + 正确模式，既绕过该错误，也保持 enum 合法。
//
// 注意：这里只保存“sdk 模块内偏移”，不能写 MOD_SDK_BASE / MOD_SDK_SIZE。原因是发布用的
// libxc3rt.a 由 tools/build_game.py --make-runtime-lib 编译，它的 include 路径指向
// tools/runtime-layout/layout.h；该头文件按设计只暴露 MOD_MAIN_BASE 和 MOD_COUNT，
// 其余 MOD_* 宏在发布构建里根本不存在（会报 use of undeclared identifier）。
// 真正的 sdk 基址/大小在 ldr_load 之后用 ldr_module() 按模块名动态查询。
#define HID_SDK_JOY_ASSIGN_GOT_OFF 0x11e4468ull

// 《健身环大冒险》适配：手柄颜色 getter 的两个 GOT 槽（安装指南结束后的手柄确认界面崩溃点）。
// 生成代码里每个槽对应一个“从 GOT 取函数指针再尾调用”的桩（gen/sdk/sdk_0034.c）：
//   f_7003137ea0 -> GOT+0x348，调用者是 sdk+0x355e60（nn::hid::GetNpadControllerColor 包装层，
//                   ABI：x0 = NpadControllerColor*, x1 = const NpadIdType*）；
//   f_7003137eb0 -> GOT+0x350，调用者是 sdk+0x355f20（左右双色变体，NpadIdType 在第 3 个参数，
//                   ABI：x0/x1 = 左右两个 NpadControllerColor*, x2 = const NpadIdType*）。
// GOT 区的模块内基址 = 0x7003DE4000 - sdk 基址 0x7002C00000 = 0x11E4000。
#define HID_SDK_COLOR_GOT_OFF 0x11e4348ull
#define HID_SDK_COLOR_PAIR_GOT_OFF 0x11e4350ull

typedef struct {
    uint8_t *shared;               // guest 可见的 0x40000 字节 HID 共享内存（映射后切到客户端地址）
    uint32_t style_set;            // 游戏最近一次 SetSupportedNpadStyleSet 的值
    // 《健身环大冒险》适配：按 NpadId 保存的 NpadJoyAssignmentMode（0 = Dual，1 = Single）。
    // 游戏 main+0xfc380（cWatch/cConSupWait/cLeftCon 等状态的公共检查）要求**同时**满足：
    //   GetNpadJoyAssignment(Player1 / id 0) == 1 (Single)
    //   GetNpadJoyAssignment(Player2 / id 1) == 0 (Dual)
    // 这正是 Switch 的 SetNpadJoyAssignmentModeSingle(id0, NpadJoyDeviceType::Right) 语义：
    //   右手 Joy-Con（Ring-Con）拆成 Player1 单手柄；
    //   左手 Joy-Con（腿部固定带）留给 Player2，作为 JoyDual 的“左半”。
    // 旧实现把两个 id 写成同一个值（1/1 或 0/0），游戏永远读不到 {1,0}，
    // main+0xfc380 每帧都返回“模式又变了”，cWatch 状态机无法推进，hidbus 永不启动，
    // 标题画面也就不会出现“连接 Ring-Con / 挤压开始”的提示。
    uint32_t joy_assignment_mode[2];
    int shared_mapped;             // 1 = shared 指向 guest 通过 svcMapSharedMemory 映射出的副本
} HidState;

static HidState g_hid = {.style_set = HID_STYLE_JOY_DUAL, .joy_assignment_mode = {0u, 0u}};
static PlatMutex g_lock = PLAT_MUTEX_INIT;

// 《健身环大冒险》适配：NpadStyleSetUpdateEvent 的服务端可写句柄。
//
// AcquireNpadStyleSetUpdateEventHandle（cmd 106）返回给客户端的是 KReadableEvent；
// 服务端必须保留同一个 Event 对象的**可写句柄**，否则无法在之后通知“手柄样式变了”。
// Switch 的 nn::hid 客户端状态机在 SetNpadJoyAssignmentModeSingle/Dual 之后等待
// 这个事件确认新的 style；旧实现创建事件后立刻关闭可写句柄，事件永远不会再被
// signal，客户端判定拆分超时，于是立刻 SetDual 回滚，下一帧再 SetSingle —— 形成
// 日志里每帧交替的乒乓死循环，并导致每帧重建共享内存、掉到约 10 FPS。
//
// 这里按客户端 Acquire 次数保存最多 8 个可写句柄（单机 Ring Fit 通常只会 acquire
// Player1/Player2 两个）；模式切换时按顺序全部 signal。句柄满时关闭最旧的一个
// （关闭可写句柄不会影响客户端仍持有的可读句柄，Event 的 refs 还在）。
#define HID_STYLE_EVENT_MAX 8u
static uint32_t g_style_event[HID_STYLE_EVENT_MAX];
static unsigned g_style_event_n;   // 受 g_lock 保护

// 《健身环大冒险》适配：Ring-Con 拆分布局判定。必须在 g_lock 下读时才用这个版本。
// 只要 Player1 被设为 Single(1) 就认为拆分布局生效；Player2 必须同时是 Dual(0)
// （由 hid_set_joy_single 自动写入），这样游戏读到的 {1, 0} 与共享内存完全一致。
static int hid_split_active_locked(void) {
    return g_hid.joy_assignment_mode[HID_NPAD_ID_PLAYER1] == 1;
}

// 供 ov_input.c 的 GetNpadStyleSet / GetNpadStates / 手柄 handle 解析使用。
// 这些函数会被高频调用，只做一次原子读，不拿 HID 全局锁。
//   Ring-Con 拆分：id 0 = JoyRight(0x10)（右手柄 + Ring-Con），
//                  id 1 = JoyDual(0x4) 左半（左手柄 + 腿部固定带）；
//   Dual        ：id 0 = JoyDual(0x4)，id 1 = 未连接(0)。
int hid_npad_split_active(void) {
    return __atomic_load_n(&g_hid.joy_assignment_mode[HID_NPAD_ID_PLAYER1], __ATOMIC_RELAXED) == 1;
}

uint32_t hid_npad_assignment_mode_for_id(uint32_t npad_id) {
    // 掌机模式活动 id 是 0x20；它和 Player1 共用 mode[0]。
    if (npad_id == 0x20u) npad_id = ov_handheld() ? HID_NPAD_ID_PLAYER1 : 0xffffffffu;
    if (npad_id != HID_NPAD_ID_PLAYER1 && npad_id != HID_NPAD_ID_PLAYER2) return 0u;
    return (uint32_t)__atomic_load_n(&g_hid.joy_assignment_mode[npad_id], __ATOMIC_RELAXED);
}

uint32_t hid_npad_style_for_id(uint32_t npad_id) {
    if (ov_handheld()) return npad_id == 0x20u ? HID_STYLE_HANDHELD : 0u;
    if (hid_npad_split_active()) {
        // 《健身环大冒险》适配：Player2 的 style 必须是 JoyDual(0x4) 而不是
        // JoyLeft(0x8)。游戏的 main+0x10d350 用 SDK 控制器对象的类型字节
        // [0x17D]==2 判断“左滑轨”（hidbus BusType 0），而该类型按共享内存
        // style_tag 的位序号得到：0x4 -> 2、0x10 -> 4。若写 JoyLeft(0x8)，
        // 类型会变成 3，游戏会把左手柄错误地当成右滑轨。
        if (npad_id == HID_NPAD_ID_PLAYER1) return HID_STYLE_JOY_RIGHT;
        if (npad_id == HID_NPAD_ID_PLAYER2) return HID_STYLE_JOY_DUAL;
        return 0u;
    }
    return npad_id == HID_NPAD_ID_PLAYER1 ? HID_STYLE_JOY_DUAL : 0u;
}

static void hid_applet_handler(IpcSession *s, const IpcRequest *rq, IpcResponse *rs);
static void hid_dummy_handler(IpcSession *s, const IpcRequest *rq, IpcResponse *rs);

// 向共享内存写小端整数。直接 memcpy，避免对未对齐的 guest 地址做 *(uint32_t*) 访问。
static void hid_poke32(uint8_t *p, uint32_t off, uint32_t v) { memcpy(p + off, &v, sizeof v); }
static void hid_poke64(uint8_t *p, uint32_t off, uint64_t v) { memcpy(p + off, &v, sizeof v); }
// 只读小工具：共享内存可能未按 4/8 字节对齐，同样走 memcpy。
static uint32_t hid_peek32(const uint8_t *p, uint32_t off) {
    uint32_t v;
    memcpy(&v, p + off, sizeof v);
    return v;
}
static uint64_t hid_peek64(const uint8_t *p, uint32_t off) {
    uint64_t v;
    memcpy(&v, p + off, sizeof v);
    return v;
}

// 把 0xAARRGGBB 颜色写成共享内存里的 NpadColor{ r, g, b, a }（4 个独立字节）。
// 不能直接 hid_poke32：那样写的是小端字节序（b,g,r,a），红色/蓝色会互换。
static void hid_poke_color(uint8_t *p, uint32_t off, uint32_t argb) {
    uint8_t c[4] = {(uint8_t)(argb >> 16), (uint8_t)(argb >> 8), (uint8_t)argb, (uint8_t)(argb >> 24)};
    memcpy(p + off, c, sizeof c);
}

// 读回一个 NpadColor 并还原成 0xAARRGGBB（仅用于诊断日志；hid_poke_color 的逆运算）。
static uint32_t hid_peek_color(const uint8_t *p, uint32_t off) {
    const uint8_t *c = p + off;
    return (uint32_t)c[3] << 24 | (uint32_t)c[0] << 16 | (uint32_t)c[1] << 8 | c[2];
}

// 《健身环大冒险》适配：写满一个 NpadSharedMemoryEntry 的颜色状态。
//   fullkey_color：attribute = Ok，fullkey = 左手蓝色机身 + 黑色按键；
//   joycon_color ：attribute = Ok，left = 蓝/黑、right = 红/黑。
// 说明：
//   - attribute 必须是 0（ColorAttribute::Ok）。SDK 初始化函数会把没有手柄的条目写成
//     NoController(2)，低层颜色 getter 读到非 Ok 时会返回 0x58cca(ResultNpadNotConnected)，
//     包装层在 sdk+0x355f1c 断言退出（本次崩溃点）。
//   - fullkey 用左手颜色是 pineapple npad.cpp 对 JoyconDual 的同一做法
//     （shared_memory->fullkey_color.fullkey = body_colors.left），单色接口
//     GetNpadControllerColor 就会返回这一组。
//   - joycon.left/right 分别给左右颜色，双色接口（GetNpadJoyConColor 一类的变体）
//     可以从这里读到两边。
// fullkey_body 是该条目“单色接口”返回的机身颜色：
//   Player1 / Handheld 用左手的电光蓝；Player2（Single 模式下的右手）用右手的电光红。
// joycon.left/right 始终分别写蓝/红，双色接口（GetNpadJoyConColor）两边都能读到。
static void hid_fill_pad_colors_body(uint8_t *e, uint32_t fullkey_body) {
    hid_poke32(e, HID_NPAD_COLOR_FULLKEY_ATTR, HID_COLOR_ATTR_OK);
    hid_poke_color(e, HID_NPAD_COLOR_FULLKEY_BODY, fullkey_body);
    hid_poke_color(e, HID_NPAD_COLOR_FULLKEY_BUTTON, HID_JOYCON_BUTTON);
    hid_poke32(e, HID_NPAD_COLOR_JOYCON_ATTR, HID_COLOR_ATTR_OK);
    hid_poke_color(e, HID_NPAD_COLOR_JOYCON_LEFT_BODY, HID_JOYCON_LEFT_BODY);
    hid_poke_color(e, HID_NPAD_COLOR_JOYCON_LEFT_BUTTON, HID_JOYCON_BUTTON);
    hid_poke_color(e, HID_NPAD_COLOR_JOYCON_RIGHT_BODY, HID_JOYCON_RIGHT_BODY);
    hid_poke_color(e, HID_NPAD_COLOR_JOYCON_RIGHT_BUTTON, HID_JOYCON_BUTTON);
}

static void hid_fill_pad_colors(uint8_t *e) { hid_fill_pad_colors_body(e, HID_JOYCON_LEFT_BODY); }
// Player2 = 右手 Joy-Con：单色接口返回红色机身；对手柄确认界面来说与真实右手柄一致。
static void hid_fill_pad_colors_right(uint8_t *e) { hid_fill_pad_colors_body(e, HID_JOYCON_RIGHT_BODY); }

// 《健身环大冒险》适配：把活动手柄条目的三组 NpadBatteryLevel 写成 Full(4)。
// 真实硬件与 yuzu 的模拟手柄都报告 Full；SDK 初始化把共享内存清零后这里是
// Empty(0)，部分界面会把它当作“手柄电量耗尽/不可用”。和颜色一样，这只是
// 初始化状态，不改变输入路径；重复写也不会影响 LIFO 的 sampling_number。
static void hid_fill_battery(uint8_t *e) {
    hid_poke32(e, HID_NPAD_BATTERY_DUAL, HID_BATTERY_FULL);
    hid_poke32(e, HID_NPAD_BATTERY_LEFT, HID_BATTERY_FULL);
    hid_poke32(e, HID_NPAD_BATTERY_RIGHT, HID_BATTERY_FULL);
}

// Player1（下标 0）和 Handheld（下标 9）两个条目的颜色在**所有模式**下都写满：
// 手柄确认界面会同时探测 Player1 与 Handheld，缺一个都可能再触发 0x58cca 断言。
// Player2（下标 1）只在 Single 模式下才是右手 Joy-Con；Dual 模式下它必须保持
// “未连接”的观感，因此这里不预填它的颜色，由 hid_fill_joy_right_entry /
// hid_repair_npad_state 的 Split 分支单独写电光红。只写颜色字段，不动
// style_tag / LIFO，因此不会把未连接的条目误标成已连接。
static void hid_fill_all_pad_colors(uint8_t *p) {
    hid_fill_pad_colors(p + HID_NPAD_BASE + HID_NPAD_ID_PLAYER1 * HID_NPAD_ENTRY);
    hid_fill_pad_colors(p + HID_NPAD_BASE + HID_NPAD_ID_HANDHELD * HID_NPAD_ENTRY);
}

// 一个 Npad Lifo：头部 timestamp/total/buffer_tail/buffer_count 全部写成合法值，
// 并放入 1 个“已连接、无按键、摇杆居中”的当前样本。
// connection_bits 是 NpadAttribute：bit0 is_connected、bit2 is_left_connected、
// bit4 is_right_connected；JoyDual 双手柄应传 0x15。
static void hid_init_lifo(uint8_t *lifo, uint32_t connection_bits) {
    hid_poke64(lifo, 0x00, kern_now_ns() ? (uint64_t)kern_now_ns() : 1);   // timestamp
    hid_poke64(lifo, 0x08, 17);                                          // total_buffer_count
    hid_poke64(lifo, 0x10, 0);                                           // buffer_tail
    hid_poke64(lifo, 0x18, 1);                                           // buffer_count

    uint8_t *entry = lifo + 0x20;                                        // AtomicStorage
    hid_poke64(entry, 0x00, 1);                                          // sampling_number
    uint8_t *state = entry + 0x08;                                       // NPadGenericState
    hid_poke64(state, 0x00, 1);                                          // state.sampling_number
    hid_poke32(state, 0x20, connection_bits);                            // connection_status
}

// ---- 六轴传感器 Lifo --------------------------------------------------------
// 默认样本与 yuzu SixAxis::OnUpdate 的 default_motion_state 一致：
// 静止平放、加速度 (0, 0, -1) G、方向矩阵单位阵、delta_time 5 ms、连接位为 1。
// （MotionState 与 nn::hid::SixAxisSensorState 同布局，见 input.h 的静态断言。）
static void hid_sixaxis_rest_state(MotionState *s) {
    memset(s, 0, sizeof *s);
    s->delta_ns = 5000000;               // 5 ms：yuzu 对六轴样本使用的固定周期
    s->sampling = 1;
    s->acc[2] = -1.0f;                   // 平放时的重力读数
    s->dir[0] = 1.0f;                    // orientation 3x3 = 单位阵
    s->dir[4] = 1.0f;
    s->dir[8] = 1.0f;
    s->attributes = 1;                   // SixAxisSensorAttribute::is_connected
}

// 保证一条六轴 Lifo 的头部合法。SDK 在 svcMapSharedMemory 之后会把整块共享内存
// （包括六轴 Lifo 的 total/tail/count）清零；这里只在头部不合法时重建，
// 绝不重置已经在递增的采样号。
static void hid_sixaxis_lifo_ensure(uint8_t *lifo) {
    if (hid_peek64(lifo, 0x08) == HID_SIXAXIS_ENTRIES) return;
    MotionState rest;
    hid_sixaxis_rest_state(&rest);
    hid_poke64(lifo, 0x00, (uint64_t)kern_now_ns());   // timestamp
    hid_poke64(lifo, 0x08, HID_SIXAXIS_ENTRIES);       // total_buffer_count
    hid_poke64(lifo, 0x10, 0);                         // buffer_tail
    hid_poke64(lifo, 0x18, 1);                         // buffer_count
    uint8_t *ent = lifo + 0x20;
    hid_poke64(ent, 0x00, 1);                          // AtomicStorage.sampling_number
    memcpy(ent + HID_SIXAXIS_STATE_OFF, &rest, sizeof rest);
}

// 向一条六轴 Lifo 追加一条实时样本。布局与 yuzu ring_lifo.h 的
// Lifo<SixAxisSensorState, 17>::WriteNextEntry 完全一致：
//   CommonHeader 0x20 + 17 × { s64 sampling_number; SixAxisSensorState state; }
// 写法：先填 next 条目（state.sampling_number 取上一条 +1），内存屏障后再发布
// buffer_tail，guest 不会读到半写入的样本。
static void hid_sixaxis_lifo_write(uint8_t *lifo, const MotionState *src) {
    hid_sixaxis_lifo_ensure(lifo);
    uint64_t tail = hid_peek64(lifo, 0x10) % HID_SIXAXIS_ENTRIES;
    uint64_t count = hid_peek64(lifo, 0x18);
    if (count > HID_SIXAXIS_ENTRIES) count = 0;   // 异常头部兜底
    uint8_t *cur = lifo + 0x20 + tail * HID_SIXAXIS_ENTRY_SIZE;
    // IDA（sdk.i64，nn::hid::detail::GetSixAxisSensorLeftStates 0x710033F110）核对：
    // 读取方按 “buffer_tail 往回数” 拷贝条目，并检查相邻样本的 sampling_number
    // 恰好相差 +1（LDR X0,[X16,#8] / LDR X18,[X18,#8] / SUB / CMP #1）；不连续就
    // 减小 count 重试。sampling_number 位于 AtomicStorage 的 +0x00，而 state 的
    // 第一个字段（+0x08）是 delta_time——旧代码从 HID_SIXAXIS_STATE_OFF 读的是
    // delta_time(~15 ms=15000000 ns)，导致采样号几乎不增长，连续性校验失败、
    // guest 直接读 Lifo 时拿到 0 条样本。这里必须读条目的 AtomicStorage 采样号。
    int64_t sampling = (int64_t)hid_peek64(cur, 0x00) + 1;
    if (sampling <= 0) sampling = 1;
    uint64_t next = (tail + 1) % HID_SIXAXIS_ENTRIES;
    uint8_t *ent = lifo + 0x20 + next * HID_SIXAXIS_ENTRY_SIZE;
    MotionState copy = *src;
    copy.sampling = sampling;                      // 状态内的 sampling_number 同样递增
    if (!(copy.attributes & 1)) copy.attributes |= 1;
    hid_poke64(ent, 0x00, (uint64_t)sampling);     // AtomicStorage.sampling_number
    memcpy(ent + HID_SIXAXIS_STATE_OFF, &copy, sizeof copy);
    if (count < HID_SIXAXIS_ENTRIES - 1) count++;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    hid_poke64(lifo, 0x00, (uint64_t)kern_now_ns());   // timestamp
    hid_poke64(lifo, 0x18, count);                     // buffer_count
    hid_poke64(lifo, 0x10, next);                      // 最后发布 buffer_tail
}

// 当前运行模式对应的 NpadIdType 在 10 个共享内存条目中的下标：
//   docked   -> Player1 = 下标 0
//   handheld -> Handheld = 下标 9（NpadIdType 0x20）
static uint32_t hid_active_entry_index(void) { return ov_handheld() ? HID_NPAD_ID_HANDHELD : 0u; }
static uint8_t *hid_pad_entry(uint8_t *p, uint32_t index) { return p + HID_NPAD_BASE + index * HID_NPAD_ENTRY; }
static uint8_t *hid_active_entry(uint8_t *p) { return hid_pad_entry(p, hid_active_entry_index()); }
static uint32_t hid_pad_style_offset(uint32_t index) { return HID_NPAD_BASE + index * HID_NPAD_ENTRY; }

// 《健身环大冒险》适配：Dual 模式（默认）：Player1 = JoyDual(0x4)。
// 左右 Joy-Con 作为一对双手柄；同时保留 joy_left/joy_right 两条 Lifo 的初始样本，
// 部分 SDK 查询会回退到单手柄样式。
static void hid_fill_joy_dual_entry(uint8_t *e) {
    hid_fill_pad_colors(e);
    hid_poke32(e, 0x00, HID_STYLE_JOY_DUAL);
    hid_poke32(e, 0x04, 0);                              // NpadJoyAssignmentMode::Dual
    hid_init_lifo(e + HID_NPAD_JOY_DUAL_LIFO, HID_ATTR_JOY_DUAL);
    hid_init_lifo(e + HID_NPAD_JOY_LEFT_LIFO, HID_ATTR_JOY_LEFT);
    hid_init_lifo(e + HID_NPAD_JOY_RIGHT_LIFO, HID_ATTR_JOY_RIGHT);
    // 六轴 Lifo：Dual 模式下游戏可能用 JoyDual 的两个传感器 handle（左/右），
    // 也可能回退到 JoyLeft/JoyRight；四条的头部都先建好，实时样本由 8 ms 采样线程追加。
    hid_sixaxis_lifo_ensure(e + HID_NPAD_SIXAXIS_DUAL_LEFT_LIFO);
    hid_sixaxis_lifo_ensure(e + HID_NPAD_SIXAXIS_DUAL_RIGHT_LIFO);
    hid_sixaxis_lifo_ensure(e + HID_NPAD_SIXAXIS_LEFT_LIFO);
    hid_sixaxis_lifo_ensure(e + HID_NPAD_SIXAXIS_RIGHT_LIFO);
    // DeviceType: joycon_left(bit4) | joycon_right(bit5) = 0x30；
    // SystemProperties: is_vertical(bit11) | use_plus(bit13) | use_minus(bit14) |
    // use_directional_buttons(bit15) = 0xE800；电池 Full(4)。
    hid_poke32(e, HID_NPAD_DEVICE_TYPE, 0x30);
    hid_poke64(e, HID_NPAD_SYSTEM_PROPERTIES, HID_NPAD_SYSTEM_PROPERTIES_VERTICAL);
    hid_fill_battery(e);
}

// 《健身环大冒险》适配：某个 NpadId 被设为“左手单手柄”时的条目。
// style_tag=JoyLeft(0x8)，assignment=Single(1)，joy_left Lifo 已连接样本；
// 颜色为电光蓝，DeviceType=JoyLeft(0x4)，满电。
// 本作实际只用 SetSingle(id=0, Right)（右手/Ring-Con）；本函数保留给
// SetSingle(id, Left) 的对称兜底，避免协议其它分支没有合法条目。
static void hid_fill_joy_left_entry(uint8_t *e) {
    hid_fill_pad_colors(e);
    hid_poke32(e, 0x00, HID_STYLE_JOY_LEFT);
    hid_poke32(e, 0x04, 1);                              // NpadJoyAssignmentMode::Single
    // 连接状态 = IsConnected | IsLeftConnected = 0x05（与旧 JoyDual 回退用的
    // joy_left 样本一致；游戏至少检查 bit0，左/右位让 SDK 知道是哪一侧）。
    hid_init_lifo(e + HID_NPAD_JOY_LEFT_LIFO, HID_ATTR_JOY_LEFT);
    // 六轴：JoyLeft 样式的 handle 基准是 0x6，对应 sixaxis_left Lifo。
    hid_sixaxis_lifo_ensure(e + HID_NPAD_SIXAXIS_LEFT_LIFO);
    hid_poke32(e, HID_NPAD_DEVICE_TYPE, HID_NPAD_DEVICE_JOY_LEFT);
    hid_poke64(e, HID_NPAD_SYSTEM_PROPERTIES, HID_NPAD_SYSTEM_PROPERTIES_VERTICAL);
    hid_fill_battery(e);
}

// 《健身环大冒险》适配：右手单手柄条目（Ring-Con 拆分后的 Player1）。
// style_tag=JoyRight(0x10)，assignment=Single(1)，joy_right Lifo 已连接样本；
// 颜色为电光红，DeviceType=JoyRight(0x8)，满电。
static void hid_fill_joy_right_entry(uint8_t *e) {
    hid_fill_pad_colors_right(e);
    hid_poke32(e, 0x00, HID_STYLE_JOY_RIGHT);
    hid_poke32(e, 0x04, 1);
    hid_init_lifo(e + HID_NPAD_JOY_RIGHT_LIFO, HID_ATTR_JOY_RIGHT);
    // 六轴：JoyRight 样式的 handle 基准是 0x10007，对应 sixaxis_right Lifo。
    hid_sixaxis_lifo_ensure(e + HID_NPAD_SIXAXIS_RIGHT_LIFO);
    hid_poke32(e, HID_NPAD_DEVICE_TYPE, HID_NPAD_DEVICE_JOY_RIGHT);
    hid_poke64(e, HID_NPAD_SYSTEM_PROPERTIES, HID_NPAD_SYSTEM_PROPERTIES_VERTICAL);
    hid_fill_battery(e);
}

// 《健身环大冒险》适配：JoyDual 的“单半”条目（left=1 左半 / left=0 右半）。
// SetNpadJoyAssignmentModeSingle 把一对 Joy-Con 拆开后，另一半在共享内存里**不是**
// 一个 JoyLeft/JoyRight 单手柄，而是 style_tag=JoyDual(0x4) 的“半对”：
//   assignment_mode = Dual(0)；
//   joy_dual Lifo 的连接位只带 is_left_connected 或 is_right_connected；
//   DeviceType 只带对应的 joycon_left/right 位。
// 游戏（main+0x10d350 / main+0x10ba20）据此把该控制器识别为左/右滑轨（类型 2/4），
// 与 pineapple-src NPad::SetNpadMode 的 UpdateControllerAt(JoyconDual, ...) 一致。
static void hid_fill_joy_dual_half_entry(uint8_t *e, int left) {
    if (left) hid_fill_pad_colors(e);            // 左半：蓝色机身
    else hid_fill_pad_colors_right(e);           // 右半：红色机身
    hid_poke32(e, 0x00, HID_STYLE_JOY_DUAL);
    hid_poke32(e, 0x04, 0);                      // NpadJoyAssignmentMode::Dual
    hid_init_lifo(e + HID_NPAD_JOY_DUAL_LIFO, left ? HID_ATTR_JOY_LEFT : HID_ATTR_JOY_RIGHT);
    // 同时填好对应的单半 Lifo：SDK 在 Dual 样式下优先读 JoyDual Lifo，
    // 但部分查询/旧 handle 会回退到 JoyLeft/JoyRight Lifo。
    hid_init_lifo(e + (left ? HID_NPAD_JOY_LEFT_LIFO : HID_NPAD_JOY_RIGHT_LIFO),
                  left ? HID_ATTR_JOY_LEFT : HID_ATTR_JOY_RIGHT);
    // 六轴：左半对应 sixaxis_dual_left + sixaxis_left，右半对应 dual_right + right。
    // 第一代安装指南里左腿手柄是 Player2(JoyDual 左半)，游戏用 0x105/0x10105
    // 读取它的实时六轴；这条 Lifo 就是为“直接读共享内存”的消费者准备的。
    if (left) {
        hid_sixaxis_lifo_ensure(e + HID_NPAD_SIXAXIS_DUAL_LEFT_LIFO);
        hid_sixaxis_lifo_ensure(e + HID_NPAD_SIXAXIS_LEFT_LIFO);
    } else {
        hid_sixaxis_lifo_ensure(e + HID_NPAD_SIXAXIS_DUAL_RIGHT_LIFO);
        hid_sixaxis_lifo_ensure(e + HID_NPAD_SIXAXIS_RIGHT_LIFO);
    }
    hid_poke32(e, HID_NPAD_DEVICE_TYPE, left ? HID_NPAD_DEVICE_JOY_LEFT : HID_NPAD_DEVICE_JOY_RIGHT);
    hid_poke64(e, HID_NPAD_SYSTEM_PROPERTIES, HID_NPAD_SYSTEM_PROPERTIES_VERTICAL);
    hid_fill_battery(e);
    if (left) hid_poke32(e, HID_NPAD_BATTERY_RIGHT, 0);   // 右半没有连接
    else hid_poke32(e, HID_NPAD_BATTERY_LEFT, 0);        // 左半没有连接
}

// Dual 模式下 Player2 必须显示“未连接”：清 style_tag / assignment / DeviceType /
// SystemProperties / 电量；颜色字段保留（手柄确认界面可能仍会探测 id=1 的颜色，
// 但 style_tag=0 不会被当成已连接），LIFO 不重置以免影响后续 Single 切换。
static void hid_clear_pad_entry(uint8_t *e) {
    hid_poke32(e, 0x00, 0);
    hid_poke32(e, 0x04, 0);
    hid_poke32(e, HID_NPAD_DEVICE_TYPE, 0);
    hid_poke64(e, HID_NPAD_SYSTEM_PROPERTIES, 0);
    hid_poke32(e, HID_NPAD_BATTERY_DUAL, 0);
    hid_poke32(e, HID_NPAD_BATTERY_LEFT, 0);
    hid_poke32(e, HID_NPAD_BATTERY_RIGHT, 0);
}

// 《健身环大冒险》在硬件上强制使用双 Joy-Con（右手 Ring-Con、左手腿部固定带）。
// 默认 Dual 模式写 Player1=JoyDual；游戏调用 SetNpadJoyAssignmentModeSingle 后，
// 本函数按 g_hid.joy_assignment_mode[0/1] 重建为
//   Player1 = 右手 Joy-Con 单手柄（JoyRight 0x10，Ring-Con 侧），
//   Player2 = JoyDual 左半（左手 Joy-Con，腿部固定带）。
// 方向不能反：游戏 main+0xfc380 显式调用 SetNpadJoyAssignmentModeSingle(id=0,
// NpadJoyDeviceType::Right)，并用 FD440(v10,v3) 的 a1==1 && a2==0 分支判断
// “左半在 Player2、右手单柄在 Player1”；反过来会每帧触发控制器重新配置。
// 0x58cca 是 HID 模块的 ResultNpadNotConnected(710)；SDK 低层 getter 在共享内存
// style_tag 为 0 时就会返回这个错误。下面这组偏移来自 sdk 自己的共享内存初始化函数
// f_7002f48b80（npad 0x9A00，handheld 0x378，joy_dual 0x6C8，joy_left 0xA18，
// joy_right 0xD68），已与 gen/sdk/sdk_0020.c 第 54927 行起的代码逐项核对。
static void hid_fill_active_pad(uint8_t *p) {
    // Player1/Handheld 的颜色先写满；Player2 的颜色在 Split 分支由
    // hid_fill_joy_right_entry 写电光红（Dual 下它必须保持未连接）。
    hid_fill_all_pad_colors(p);

    if (ov_handheld()) {
        // 掌机模式：游戏查询 NpadIdType::Handheld(0x20)，对应共享内存下标 9。
        // style_tag=Handheld(2)，handheld LIFO 已连接；DeviceType 的
        // handheld_left|handheld_right = 0x0C；电池 Full。
        uint8_t *e = hid_active_entry(p);
        hid_poke32(e, 0x00, HID_STYLE_HANDHELD);
        hid_poke32(e, 0x04, 0);                          // 掌机：Dual
        hid_init_lifo(e + HID_NPAD_HANDHELD_LIFO, HID_ATTR_CONNECTED);
        hid_sixaxis_lifo_ensure(e + HID_NPAD_SIXAXIS_HANDHELD_LIFO);
        hid_poke32(e, HID_NPAD_DEVICE_TYPE, 0x0C);
        hid_poke64(e, HID_NPAD_SYSTEM_PROPERTIES, HID_NPAD_SYSTEM_PROPERTIES_VERTICAL);
        hid_fill_battery(e);
        // 掌机下 Player1/Player2 不是活动手柄，样式清零，避免残留的拆分状态。
        hid_clear_pad_entry(hid_pad_entry(p, HID_NPAD_ID_PLAYER1));
        hid_clear_pad_entry(hid_pad_entry(p, HID_NPAD_ID_PLAYER2));
        return;
    }

    if (hid_split_active_locked()) {
        // Ring-Con 拆分：Player1 = 右手单柄（Ring-Con），Player2 = JoyDual 左半（腿部固定带）。
        hid_fill_joy_right_entry(hid_pad_entry(p, HID_NPAD_ID_PLAYER1));
        hid_fill_joy_dual_half_entry(hid_pad_entry(p, HID_NPAD_ID_PLAYER2), 1);
        return;
    }

    // Dual：Player1=JoyDual，Player2 未连接。
    hid_fill_joy_dual_entry(hid_pad_entry(p, HID_NPAD_ID_PLAYER1));
    hid_clear_pad_entry(hid_pad_entry(p, HID_NPAD_ID_PLAYER2));
}

// ---------------------------------------------------------------------------
// 《健身环大冒险》适配：Npad Lifo 的实时输入采样
//
// 背景：游戏有一部分输入路径不走 nn::hid::GetNpadStates（ov_input.c 的 HLE 覆盖），
// 而是像 Switch 上的应用一样直接读 HID 共享内存里的 Npad Lifo。我们之前只在初始化时
// 写了 1 个“已连接、无按键”的样本，之后 sampling_number/buffer_tail 永远不变；对于
// 标题/健康提示/“按 A”这类等待输入的界面，游戏的工作线程会认为手柄一直没有新样本，
// 因而不再提交下一帧（本次 frame 22 后主线程等待 job 完成事件的现象与此吻合）。
//
// 这里用独立的宿主线程以约 125 Hz 调 input_poll()（它已经处理菜单打开时的输入屏蔽），
// 把键盘/手柄的按键和摇杆写进当前活动 Npad：
//   docked Dual   -> Player1 JoyDual；
//   Single 拆分   -> Player1 JoyRight + Player2 JoyDual(左半)；两条 Lifo 写同一份
//                    合并输入，保证 Ring-Con 侧（Player1）和腿部固定带（Player2）
//                    都能立即看到按键；
//   handheld      -> Handheld。
// 写法严格遵循 ring_lifo.h 的 WriteNextEntry：先填 next 条目，最后才发布
// buffer_tail，保证 guest 读到的 entry 的 sampling_number 单调递增。
static void hid_lifo_write_sample(uint8_t *lifo, uint64_t buttons, int32_t lx, int32_t ly, int32_t rx, int32_t ry,
                                  uint32_t connection_bits) {
    uint64_t tail = hid_peek64(lifo, 0x10) % HID_LIFO_ENTRIES;
    uint64_t count = hid_peek64(lifo, 0x18);
    uint8_t *cur = lifo + 0x20 + tail * HID_LIFO_ENTRY_SIZE;
    int64_t sampling = (int64_t)hid_peek64(cur, 0x00) + 1;   // 单调递增，SDK 用它判断“有新样本”
    uint64_t next = (tail + 1) % HID_LIFO_ENTRIES;
    uint8_t *ent = lifo + 0x20 + next * HID_LIFO_ENTRY_SIZE;
    hid_poke64(ent, 0x00, (uint64_t)sampling);   // AtomicStorage.sampling_number
    uint8_t *st = ent + 0x08;                    // NPadGenericState
    hid_poke64(st, 0x00, (uint64_t)sampling);    // state.sampling_number
    hid_poke64(st, 0x08, buttons);               // npad_buttons（libnx HidNpadButton 位序）
    hid_poke32(st, 0x10, (uint32_t)lx);          // l_stick.x
    hid_poke32(st, 0x14, (uint32_t)ly);          // l_stick.y
    hid_poke32(st, 0x18, (uint32_t)rx);          // r_stick.x
    hid_poke32(st, 0x1c, (uint32_t)ry);          // r_stick.y
    hid_poke32(st, 0x20, connection_bits);       // NpadAttribute
    hid_poke32(st, 0x24, 0);                     // reserved
    if (count < HID_LIFO_ENTRIES - 1) count++;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    hid_poke64(lifo, 0x00, (uint64_t)kern_now_ns());   // timestamp
    hid_poke64(lifo, 0x18, count);                     // buffer_count
    hid_poke64(lifo, 0x10, next);                      // 最后发布 buffer_tail
}

// 《健身环大冒险》适配：把宿主输入写进 Guest 共享内存 Lifo。
//   handheld    ：只写 Handheld 条目；
//   Single 拆分 ：同时写 Player1 JoyRight 和 Player2 JoyDual(左半) 两条 Lifo。
//                 原装蓝牙 Joy-Con 在线时按物理侧分开：Player1 只拿右手柄的按键/右摇杆
//                 （Ring-Con 侧），Player2 只拿左手柄的按键/左摇杆（腿部固定带侧）；
//                 键盘/普通手柄作为兜底合并进两侧。这样游戏轮询哪一边都能立即看到输入，
//                 而抬腿跑步（左）和按压/拉开健身环（右）不会被混成一套数据；
//   Dual        ：写 Player1 JoyDual（左右手柄合并）。
// 注意：NpadGenericState 本身不含六轴。六轴有两条数据通道，二者都用同一份
// MotionFusion 数据：
//   1) ov_input.c 覆盖 detail::GetSixAxisSensorState/GetSixAxisSensorStates，
//      游戏通过 nn::hid API 读取时直接拿到实时样本；
//   2) 本函数下方的 hid_sixaxis_lifo_write 把同一批样本追加进 HID 共享内存的
//      SixAxisSensorLifo（sixaxis_dual_left / left / right 等），供直接读
//      共享内存的中间件使用——腿带/跑步检测的中间件会读这些 Lifo。
static void hid_push_input_sample(void) {
    uint64_t hostb = 0;
    int32_t lx = 0, ly = 0, rx = 0, ry = 0;
    input_poll(&hostb, &lx, &ly, &rx, &ry);   // 菜单打开时返回全 0，不会把菜单操作传给游戏

    // 《健身环大冒险》适配：把原装蓝牙 Joy-Con 的物理输入按左右侧分别合并。
    //   lbtn/llx/lly = 键鼠/普通手柄 + 左手柄（腿部固定带）
    //   rbtn/rrx/rry = 键鼠/普通手柄 + 右手柄（Ring-Con）
    // 宿主按键同时出现在两侧（键盘菜单在 Split 的哪一半都能用）；摇杆取偏移更大的一侧。
    uint64_t lbtn = 0, rbtn = 0;
    int32_t llx = lx, lly = ly, rrx = rx, rry = ry;
    ringcon_hid_merge_side(RINGCON_SIDE_LEFT, hostb, lx, ly, &lbtn, &llx, &lly);
    ringcon_hid_merge_side(RINGCON_SIDE_RIGHT, hostb, rx, ry, &rbtn, &rrx, &rry);
    uint64_t both = lbtn | rbtn;

    // 《健身环大冒险》适配：读取两侧原装 Joy-Con 的最新六轴样本（与 API 覆盖
    // detail::GetSixAxisSensorStates 使用同一套 MotionFusion）。在进入 g_lock 前读取，
    // 避免持锁时再去拿 MotionFusion 的共享锁。
    //   - API 路径：ov_input.c 的覆盖已经把这些样本返回给游戏；
    //   - 共享内存路径：下面把它们追加进 HID 共享内存的 SixAxisSensorLifo，
    //     供“直接读 Lifo”的中间件使用（腿部固定带检测需要实时加速度/姿态）。
    uint64_t motion_now = kern_now_ns();
    MotionState lm = {0}, rm = {0};
    int have_l = ringcon_hid_motion_read(RINGCON_SIDE_LEFT, &lm, 1, motion_now) > 0;
    int have_r = ringcon_hid_motion_read(RINGCON_SIDE_RIGHT, &rm, 1, motion_now) > 0;

    int handheld, split;
    plat_mutex_lock(&g_lock);
    uint8_t *p = g_hid.shared;
    if (!p || !g_hid.shared_mapped) {
        plat_mutex_unlock(&g_lock);
        return;
    }
    handheld = ov_handheld();
    split = !handheld && hid_split_active_locked();
    // 《健身环大冒险》适配：共享内存 Npad Lifo 的“按键保持”（与 ov_input.c 的
    // GetNpadStates 覆盖同一套语义）。本线程 8 ms 采一次，但游戏以 60 Hz 读 Lifo；
    // 蓝牙 0x30 报告的按键只持续一两帧，快速点按可能整个落在游戏两次读取之间。
    // 这里按 GAME 实际读取的条目分通道补足 120 ms 最短保持（覆盖视频播放/场景切换
    // 期间的低帧率轮询；详见 input.c 的 INPUT_HOLD_NS）：
    //   Split：Player1 = 右手（通道 1），Player2 = 左手（通道 0）；
    //   其它 ：合并输入（通道 2）。
    if (handheld) {
        input_hold_buttons(2, &both);
        uint8_t *e = hid_pad_entry(p, HID_NPAD_ID_HANDHELD);
        hid_lifo_write_sample(e + HID_NPAD_HANDHELD_LIFO, both, llx, lly, rrx, rry, HID_ATTR_CONNECTED);
        // 掌机样式只用 handheld 六轴 Lifo；左手柄优先，缺失时退回右手柄。
        if (have_l || have_r)
            hid_sixaxis_lifo_write(e + HID_NPAD_SIXAXIS_HANDHELD_LIFO, have_l ? &lm : &rm);
    } else if (split) {
        // Ring-Con 拆分：Player1 是右手单柄，Player2 是 JoyDual 左半。
        // 物理输入也按侧分开：右手柄的按键/右摇杆只进 Player1，左手柄的按键/左摇杆只进 Player2，
        // 这样抬腿跑步（左）和按压/拉开健身环（右）不会被合并成同一套数据。
        uint8_t *p1 = hid_pad_entry(p, HID_NPAD_ID_PLAYER1);
        uint8_t *p2 = hid_pad_entry(p, HID_NPAD_ID_PLAYER2);
        // 右手柄（Ring-Con / A、Plus）写 Player1，左手柄（腿带 / Minus）写 Player2；
        // 两个通道独立保持，详见函数头部的说明。
        input_hold_buttons(1, &rbtn);
        input_hold_buttons(0, &lbtn);
        hid_lifo_write_sample(p1 + HID_NPAD_JOY_RIGHT_LIFO, rbtn, 0, 0, rrx, rry, HID_ATTR_JOY_RIGHT);
        // 六轴：右手的 Ring-Con 侧写 sixaxis_right；左腿的固定带侧写
        // sixaxis_dual_left + sixaxis_left（SDK 对 JoyDual 左半的 handle 是 0x105/0x10105）。
        if (have_r)
            hid_sixaxis_lifo_write(p1 + HID_NPAD_SIXAXIS_RIGHT_LIFO, &rm);
        // JoyDual 样式下 SDK 读 JoyDual Lifo；同时刷新 JoyLeft Lifo 供旧 handle 回退。
        hid_lifo_write_sample(p2 + HID_NPAD_JOY_DUAL_LIFO, lbtn, llx, lly, 0, 0, HID_ATTR_JOY_LEFT);
        hid_lifo_write_sample(p2 + HID_NPAD_JOY_LEFT_LIFO, lbtn, llx, lly, 0, 0, HID_ATTR_JOY_LEFT);
        if (have_l) {
            hid_sixaxis_lifo_write(p2 + HID_NPAD_SIXAXIS_DUAL_LEFT_LIFO, &lm);
            hid_sixaxis_lifo_write(p2 + HID_NPAD_SIXAXIS_LEFT_LIFO, &lm);
        }
    } else {
        input_hold_buttons(2, &both);
        uint8_t *e = hid_pad_entry(p, HID_NPAD_ID_PLAYER1);
        hid_lifo_write_sample(e + HID_NPAD_JOY_DUAL_LIFO, both, llx, lly, rrx, rry, HID_ATTR_JOY_DUAL);
        // Dual：与 yuzu SixAxis::OnUpdate 一致，把两只手柄的样本同时写进
        // JoyDual 左/右、JoyLeft/JoyRight 以及 FullKey Lifo。
        if (have_l) {
            hid_sixaxis_lifo_write(e + HID_NPAD_SIXAXIS_DUAL_LEFT_LIFO, &lm);
            hid_sixaxis_lifo_write(e + HID_NPAD_SIXAXIS_LEFT_LIFO, &lm);
            hid_sixaxis_lifo_write(e + HID_NPAD_SIXAXIS_FULLKEY_LIFO, &lm);
        }
        if (have_r) {
            hid_sixaxis_lifo_write(e + HID_NPAD_SIXAXIS_DUAL_RIGHT_LIFO, &rm);
            hid_sixaxis_lifo_write(e + HID_NPAD_SIXAXIS_RIGHT_LIFO, &rm);
        }
    }
    plat_mutex_unlock(&g_lock);
    // 第一次把真实六轴样本写进 Guest 可见的 SixAxis Lifo 时打印一条汇总，
    // 确认共享内存路径与 API 路径都拿到了原装手柄的数据。
    static volatile int32_t six_logged;
    if ((have_l || have_r) && !plat_xchg32(&six_logged, 1))
        rt_log("[HLE_INFO] hid: live SixAxis Lifo sampling started (%s; L=%d R=%d; "
               "accel L=(%.3f, %.3f, %.3f) R=(%.3f, %.3f, %.3f); "
               "Player2 JoyDual-left lifo carries the leg-strap sensor)",
               handheld ? "Handheld" : split ? "Split P1 JoyRight + P2 JoyDual-left" : "Player1 JoyDual",
               have_l, have_r,
               (double)lm.acc[0], (double)lm.acc[1], (double)lm.acc[2],
               (double)rm.acc[0], (double)rm.acc[1], (double)rm.acc[2]);
    const char *what = handheld ? "Handheld"
                     : split    ? "Split: Player1 JoyRight(Ring-Con) + Player2 JoyDual(left half)"
                                : "Player1 JoyDual";
    // 第一条样本单独打印，确认 125 Hz 采样线程真的在写 guest 可见的 Lifo。
    static volatile int32_t first;
    if (!plat_xchg32(&first, 1))
        rt_log("[HLE_INFO] hid: live Npad Lifo sampling started (%s, buttons=%#llx)",
               what, (unsigned long long)both);
    // 前几次按键样本打印出来，确认键盘/手柄真的进入了 guest 共享内存（不打印每帧的空样本）。
    static volatile int32_t logs;
    if (both && plat_xadd32(&logs, 1) < 16)
        rt_log("[HLE_INFO] hid: guest Npad sample buttons=%#llx stick L=(%d,%d) R=(%d,%d) (%s)",
               (unsigned long long)both, llx, lly, rrx, rry, what);
}

// 《健身环大冒险》适配：立即刷新一次 guest 可见的 Npad Lifo。
// 供物理蓝牙 Joy-Con 驱动（ringcon_hid.c）在检测到按键“按下/抬起”沿时调用：
// 125 Hz 采样线程最多有 8 ms 的等待窗口，视频播放/场景切换时游戏轮询会临时
// 降频，快速点按可能整个落在两次采样之间；这里在蓝牙报告线程里同步写一次
// 共享内存，把本次按键立刻发布出去。函数内部与采样线程共用 g_lock，Lifo 的
// 采样号顺序不会被破坏；HID 共享内存还没映射时直接返回。
void hid_push_input_sample_now(void) {
    hid_push_input_sample();
}

// ---- 《健身环大冒险》适配：安装指南页面推进状态观察（IDA 9.5 / main 1.2.0 核对） ----
//
// 实机现象（2026-12-01）：左手 Joy-Con 的六轴样本已经完全达标（accel≈(0,-1,0)g、
// gyro≈0、live=16/16），但跳过安装指南视频后停在“把左手 Joy-Con 固定在左大腿
// 固定带上”的提示页不推进。用 IDA 9.5 F5 反编译 sub_710045F890（标题场景健身
// 序列状态机构造函数）后，真实推进链是：
//   1) 跳过视频时 Wait(0) 的逐帧回调 sub_7100460290 会把后续状态压入对象 +0xB0
//      处的“待推进状态队列”；seq+1185 != 0（表示跳过 Ring-Con 段）时队列只剩
//      6..9，因此游戏直接进入 LegConSlow(6)，不经过 Start(1)；
//   2) LegConSlow 的逐帧回调 sub_7100461750 只做一件事：更新 seq+96 处的
//      “校准子状态机”（0=None 1=Explain 2=Guide 3=Calibration 4=Okey）；
//   3) 第一个提示页是 cCalibrationState_Explain，它的逐帧回调 sub_7100463670
//      只有在“主消息窗管理器（单例 id=1）的 +0x1C0(448) < 2”并且“教程窗管理器
//      （单例 id=0x29）的 +0x1C0(448) == 3”时，才把子状态机推进到 Guide(2)。
// 也就是说：这一页不直接等六轴数值，而是等两个 UI 消息窗的内部状态机。
// 六轴达标后仍卡住时，日志必须回答“卡在哪一步”：
//   - ui1+448 >= 2  ：主消息窗仍在打开/显示中；
//   - ui29+448 != 3 ：教程窗没有到达“完全打开”状态（Explain 的硬条件）；
//   - 两者都满足但 cal_state 仍是 1：状态机的逐帧回调没有继续运行
//     （Job/虚拟核心调度停帧，而不是页面条件）。
//
// 实现：在 hostfn_seal() 之后（boot.c 调用 hid_observe_install_guide）把四个
// 逐帧回调的间接入口换成观察者。它们都是状态对象里 std::function 形式的回调，
// 经状态机虚表间接调用，走 rt_dispatch，所以能像 f_700010d1c0 一样拦截。
// 主模块运行期基址是 0x7000000000（tools/runtime-layout/layout.h 的
// MOD_MAIN_BASE），IDA 数据库里是 0x7100000000，因此：
//   guest 地址 = IDB 地址 - 0x100000000
#define RT_IG_SEQ_WAIT_UPDATE   0x7000460290ull   // Wait(0)：把“后续要经过的状态”压入 seq+0xB0 队列并立即弹出第一个
#define RT_IG_SEQ_START_UPDATE  0x7000460800ull   // Start(1)：等全局管理器虚函数 sub_71014F0760 返回 0 后弹出下一个
#define RT_IG_SEQ_LEGCON_UPDATE 0x7000461750ull   // cSequenceState_LegConSlow 的逐帧回调（驱动校准子状态机）
#define RT_IG_CAL_EXPLAIN       0x7000463670ull   // Explain(1)：等 ui1 关闭 + ui29 == 3
#define RT_IG_CAL_GUIDE         0x7000463C50ull   // Guide(2)：等通用帧时钟 sub_710001A8F0
#define RT_IG_CAL_CALIBRATION   0x7000463F50ull   // Calibration(3)：等静立标定完成（六轴数值）

// 单例注册表（IDA off_7102290988；运行时 = 0x7002290988）：
//   +0x115(277) = 已初始化标志；+0x180(384) = 单例指针数组，每项 8 字节；
//   id 1 = 主消息窗管理器，id 0x29 = 安装指南教程窗管理器。
// 这两个单例都是同一个“窗口状态机”类：+440 是子状态机，+448 是当前状态。
#define RT_IG_UI_REG_SLOT   0x7002290988ull
#define RT_IG_UI_INIT_OFF   0x115u
#define RT_IG_UI_ENTRY_OFF  0x180u
#define RT_IG_UI_STATE_OFF  0x1C0u
#define RT_IG_UI1_ID        1u
#define RT_IG_UI29_ID       0x29u

static int ig_u64(uint64_t a, uint64_t *out) {
    if (!a || !kern_readable_cached(a, 8)) return 0;
    memcpy(out, (const void *)(uintptr_t)a, 8);
    return 1;
}
static int ig_u32(uint64_t a, uint32_t *out) {
    if (!a || !kern_readable_cached(a, 4)) return 0;
    memcpy(out, (const void *)(uintptr_t)a, 4);
    return 1;
}
static int ig_u8(uint64_t a, uint8_t *out) {
    if (!a || !kern_readable_cached(a, 1)) return 0;
    memcpy(out, (const void *)(uintptr_t)a, 1);
    return 1;
}

// 读取一个 UI 管理器单例及其当前状态；返回 0 表示注册表/单例尚不可用。
static int ig_ui_state(uint32_t id, uint64_t *obj, uint32_t *state) {
    uint64_t reg = 0;
    if (!ig_u64(RT_IG_UI_REG_SLOT, &reg) || !reg) return 0;
    uint8_t init = 0;
    if (!ig_u8(reg + RT_IG_UI_INIT_OFF, &init) || !init) return 0;
    uint64_t ui = 0;
    if (!ig_u64(reg + RT_IG_UI_ENTRY_OFF + 8ull * id, &ui) || !ui) return 0;
    uint32_t st = 0xFFFFFFFFu;
    if (!ig_u32(ui + RT_IG_UI_STATE_OFF, &st)) return 0;
    if (obj) *obj = ui;
    if (state) *state = st;
    return 1;
}

// 观察者共享数据。写者是一个 guest 线程（回调），读者是 HID 采样线程（探针），
// 只做诊断；统一用 relaxed 原子读写，避免编译器把多次采样重排成不一致的组合。
static struct {
    volatile uint64_t seq;        // 最近一次回调收到的序列对象（sub_710045F890 构造的对象）
    volatile uint32_t seq_state;  // seq+0x20(32)：序列状态机当前状态（6 = LegConSlow）
    volatile uint32_t cal_state;  // seq+0x68(104)：校准子状态机当前状态（1 = Explain）
    volatile uint32_t mode;       // seq+0xA8(168)：教程分支（0 全流程 / 2 跳过 Ring-Con）
    volatile uint32_t queue;      // seq+0xC0(192)：待推进状态队列长度
    volatile uint32_t f172;       // seq+0xAC：脚本触发标志（Wait 回调消费）
    volatile uint32_t f173;       // seq+0xAD：Explain 是否要求 ui29 打开到 3
    volatile uint32_t f1185;      // 跳过 Ring-Con 段
    volatile uint32_t f1186;      // 暂停标志（sub_7100464610 使用）
    volatile uint32_t f1187;      // Explain 已退出
    volatile uint32_t f1188;      // Explain 文本已完整显示
    volatile int32_t calls;       // 观察到的回调总次数：不再增长 = 状态机没在跑（plat_xadd32 需要 int32_t）
    volatile uint32_t last_cb;    // 最近命中的回调下标（见 ig_cb_names）
    // 《健身环大冒险》适配：标定页 update（sub_7100465D00）的进入次数。它与上面的
    // 序列回调是两条独立证据：如果它 > 0 而 calls 一直为 0，说明页面确实在跑，
    // 但序列回调的挂载地址/调用方式与预期不符（直接 tail-call 不经过 rt_dispatch）。
    volatile int32_t cal_page_calls;
    volatile int32_t logged;      // 已打印的 [InstallGuide] 行数（上限 240）
} g_ig;
static const char *const ig_cb_names[6] = {"Wait", "Start", "LegConSlow", "Explain", "Guide", "Calibration"};

static GuestFn g_ig_orig[6];
static uint64_t g_ig_addr[6];
static int g_ig_count;

// 四个逐帧回调共用的观察者：a1(x0) 就是状态机构造时保存的序列对象。
// 只读对象里的状态字段，然后原样调用被替换掉的原函数，行为不变。
static void obs_install_guide(Cpu *c) {
    GuestFn orig = NULL;
    int idx = -1;
    for (int i = 0; i < g_ig_count; i++)
        if (g_ig_addr[i] == c->pc) {
            orig = g_ig_orig[i];
            idx = i;
            break;
        }
    if (!orig) {
        char d[128];
        rt_fatal("hid: [InstallGuide] observer entered at unexpected pc %s", rt_guest_name(c->pc, d, sizeof d));
    }
    uint64_t seq = arg_x(c, 0);
    // 《健身环大冒险》适配：字段采样限速。教程期间这个回调每帧被调用两次，旧实现
    // 每次都要读约 20 个 Guest 字段（更早是未缓存的 plat_mem_readable，慢状态下
    // 每帧十几毫秒，fnprof 把时间记在分发 thunk 上）；诊断日志本身 500 ms 才一行，
    // 没必要每帧采样。calls/last_cb 仍然每次更新，用来判断回调是否还在运行。
    static volatile int64_t next_sample_ns;
    uint64_t now_ns = kern_now_ns();
    if (now_ns >= (uint64_t)__atomic_load_n(&next_sample_ns, __ATOMIC_RELAXED)) {
        __atomic_store_n(&next_sample_ns, (int64_t)(now_ns + 100000000ull), __ATOMIC_RELAXED);
    } else {
        seq = 0;   // 本帧不采样字段，直接转调原函数
    }
    if (seq) {
        uint32_t v = 0;
        if (ig_u32(seq + 0x20, &v)) __atomic_store_n(&g_ig.seq_state, v, __ATOMIC_RELAXED);
        if (ig_u32(seq + 0x68, &v)) __atomic_store_n(&g_ig.cal_state, v, __ATOMIC_RELAXED);
        if (ig_u32(seq + 0xA8, &v)) __atomic_store_n(&g_ig.mode, v, __ATOMIC_RELAXED);
        if (ig_u32(seq + 0xC0, &v)) __atomic_store_n(&g_ig.queue, v, __ATOMIC_RELAXED);
        uint8_t b = 0;
        if (ig_u8(seq + 0xAC, &b)) __atomic_store_n(&g_ig.f172, b, __ATOMIC_RELAXED);
        if (ig_u8(seq + 0xAD, &b)) __atomic_store_n(&g_ig.f173, b, __ATOMIC_RELAXED);
        if (ig_u8(seq + 0x4A1, &b)) __atomic_store_n(&g_ig.f1185, b, __ATOMIC_RELAXED);
        if (ig_u8(seq + 0x4A2, &b)) __atomic_store_n(&g_ig.f1186, b, __ATOMIC_RELAXED);
        if (ig_u8(seq + 0x4A3, &b)) __atomic_store_n(&g_ig.f1187, b, __ATOMIC_RELAXED);
        if (ig_u8(seq + 0x4A4, &b)) __atomic_store_n(&g_ig.f1188, b, __ATOMIC_RELAXED);
        __atomic_store_n(&g_ig.seq, seq, __ATOMIC_RELAXED);
    }
    __atomic_store_n(&g_ig.last_cb, (uint32_t)(idx < 0 ? 0 : idx), __ATOMIC_RELAXED);
    plat_xadd32(&g_ig.calls, 1);
    orig(c);
}

// 《健身环大冒险》适配：腿部静立标定页（LegConSlow 中的 Calibration 阶段）
// 的逐帧判定探针。main.i64 F5 核对出的完整链路：
//
//   sub_7100465D00(page)                 —— 本探针的挂载点，x0 = 页面对象
//     → sub_7100467540(page)             —— 标定推进
//       → sub_7100100480(helper = *(page+0xF0))
//         → sub_71000F2660(manager = *(helper+0x128))  —— 重算 30 帧运动量 manager+0xC
//         → sub_7100100570(helper)       —— 返回“本帧可采样”，写入 helper+0x120
//       只有 helper+0x120 != 0 时 page+0x3C0 进度才 +1（目标 page+0x3C4 = 300 帧，
//       约 5 秒）；连续 60 帧采不到（page+0x3B4 递增到 page+0x3B8）会把进度清零重来。
//
// sub_7100100570 的完整条件（不需要再猜）：
//   helper->mode (+8) 必须是 1 或 2；
//   mode 1：游戏 30 帧运动量均值 *(float*)(manager+0xC) > 5.0（dock，即
//           sub_71002B9DB0() == 1）或 10.0（handheld），并且（dock 或 六轴样本
//           年龄 < 60 帧）。达标后把 20 帧最大转角×0.5 与 30 帧最大倾角
//           （上限 90°）求均值写进 calOut+0x10..0x1C；
//   mode 2：阈值在已有基线之上再 +0/10，是第二轮“加量”标定；
//   mode 3/4/5：直接返回 0（解释/确认阶段，由窗口状态推进）。
// 它**不检查 Ring-Con 是否握手**，也不要求特定方向或站立动作；只要腿部
// Joy-Con 让运动量持续超过阈值，就会累计到 300 帧。
// 因此页面不走时，下面这行日志能直接区分“mode 不在 1/2”“运动量没到阈值”
// 和“采样其实通过了但窗口/状态机没推进”。
#define RT_LEGCAL_PAGE_UPDATE 0x7000465D00ull

static GuestFn g_legcal_orig;

// 校验候选 page 指针是否真的是标定页：page+0xF0 是 helper，helper+8 是 mode，
// helper+0x128 是运动量管理器。页面委托对象调用时 x0 可能是 page+0x140，
// 所以调用方会再试一次 x0-0x140。
static int legcal_candidate(uint64_t page, uint64_t *helper_out, uint64_t *manager_out, uint32_t *mode_out) {
    uint64_t helper = 0, manager = 0;
    uint32_t mode = 0;
    if (!page || !ig_u64(page + 0xF0, &helper) || !helper) return 0;
    if (!ig_u32(helper + 8, &mode) || mode > 8) return 0;
    if (!ig_u64(helper + 0x128, &manager) || !manager) return 0;
    if (!kern_readable_cached(manager + 0x0C, 4)) return 0;
    if (helper_out) *helper_out = helper;
    if (manager_out) *manager_out = manager;
    if (mode_out) *mode_out = mode;
    return 1;
}

static void obs_leg_calibration(Cpu *c) {
    GuestFn orig = g_legcal_orig;
    if (!orig) {
        char d[128];
        rt_fatal("hid: [LegCal] probe entered without an original entry (%s)",
                 rt_guest_name(c->pc, d, sizeof d));
    }
    // 页面每帧调用；500 ms 限频，避免逐帧 stderr 拖慢标定帧率。
    plat_xadd32(&g_ig.cal_page_calls, 1);   // 供 [InstallGuide] 心跳区分“两条观测链”
    uint64_t now = kern_now_ns();
    static volatile int64_t next_ns;
    // 《健身环大冒险》适配：诊断默认关闭（XC3_HID_DIAG=1 开启），跳到下面直接执行原函数。
    if (hid_diag_on() && now >= (uint64_t)__atomic_load_n(&next_ns, __ATOMIC_RELAXED)) {
        __atomic_store_n(&next_ns, (int64_t)(now + 500000000ull), __ATOMIC_RELAXED);
        uint64_t page = arg_x(c, 0);
        uint64_t helper = 0, manager = 0;
        uint32_t mode = 0;
        int found = legcal_candidate(page, &helper, &manager, &mode);
        if (!found && page > 0x140) {
            found = legcal_candidate(page - 0x140, &helper, &manager, &mode);
            if (found) page -= 0x140;
        }
        if (found) {
            float metric = 0.0f;
            memcpy(&metric, (const void *)(uintptr_t)(manager + 0x0C), 4);
            uint8_t can_sample = 0, big_motion = 0;
            ig_u8(helper + 0x120, &can_sample);   // sub_7100100570 的返回值
            ig_u8(helper + 0x121, &big_motion);   // 运动量 > 100 时的“大幅动作”标记
            uint32_t prog = 0, target = 0, fails = 0, fail_max = 0, started = 0;
            ig_u32(page + 0x3C0, &prog);          // 已计数的可采样帧
            ig_u32(page + 0x3C4, &target);        // 目标 300
            ig_u32(page + 0x3B4, &fails);         // 连续失败帧
            ig_u32(page + 0x3B8, &fail_max);      // 失败上限（60）
            ig_u32(page + 0x3DC, &started);       // 标定已启动
            rt_log("[LegCal] page=%#llx helper=%#llx mode=%u metric=%.3f (mode1 needs > %.1f in %s; dock=5.0, "
                   "handheld=10.0) | can_sample=%u big_motion=%u | progress=%u/%u fails=%u/%u started=%u | "
                   "seq_state=%u cal_state=%u",
                   (unsigned long long)page, (unsigned long long)helper, mode, (double)metric,
                   ov_handheld() ? 10.0 : 5.0, ov_handheld() ? "handheld" : "docked", can_sample, big_motion,
                   prog, target, fails, fail_max, started, __atomic_load_n(&g_ig.seq_state, __ATOMIC_RELAXED),
                   __atomic_load_n(&g_ig.cal_state, __ATOMIC_RELAXED));
        } else {
            rt_log("[LegCal] entry=%#llx: cannot resolve page/helper/manager (not on the leg calibration page yet)",
                   (unsigned long long)page);
        }
    }
    orig(c);
}

// 在 hostfn_seal()（rt_dispatch_init 完成）之后、guest 线程启动之前调用一次。
// 返回的旧入口保存在 g_ig_orig[] 里，观察者读完字段后转调它。
void hid_observe_install_guide(void) {
    static const struct { uint64_t addr; const char *name; } targets[] = {
        {RT_IG_SEQ_WAIT_UPDATE, "cSequenceState_Wait"},
        {RT_IG_SEQ_START_UPDATE, "cSequenceState_Start"},
        {RT_IG_SEQ_LEGCON_UPDATE, "cSequenceState_LegConSlow"},
        {RT_IG_CAL_EXPLAIN, "cCalibrationState_Explain"},
        {RT_IG_CAL_GUIDE, "cCalibrationState_Guide"},
        {RT_IG_CAL_CALIBRATION, "cCalibrationState_Calibration"},
    };
    for (int i = 0; i < (int)(sizeof targets / sizeof targets[0]); i++) {
        GuestFn old = rt_dispatch_hook(targets[i].addr, obs_install_guide);
        if (!old) {
            rt_log("[HLE_WARN] hid: [InstallGuide] cannot hook %s update at %#llx: no dispatch slot; "
                   "the UI-state probe still runs, callback state stays hidden",
                   targets[i].name, (unsigned long long)targets[i].addr);
            continue;
        }
        g_ig_addr[g_ig_count] = targets[i].addr;
        g_ig_orig[g_ig_count] = old;
        g_ig_count++;
        rt_log("[HLE_INFO] hid: [InstallGuide] state observer installed at %s update (%#llx)", targets[i].name,
               (unsigned long long)targets[i].addr);
    }
    // 《健身环大冒险》适配：单独挂标定页的逐帧 update（sub_7100465D00）。
    // 它不由序列状态机直接调用，而是页面对象里的委托函数指针
    // （构造 sub_7100461230 把 sub_7100465D00 存进 page+0x150），调用方是
    // “取函数指针再 blr”的间接分支，因此同样能被 rt_dispatch_hook 拦截。
    // 观察者打印 helper mode、30 帧运动量、可采样标志与 300 帧进度。
    g_legcal_orig = rt_dispatch_hook(RT_LEGCAL_PAGE_UPDATE, obs_leg_calibration);
    if (g_legcal_orig)
        rt_log("[HLE_INFO] hid: [InstallGuide] leg-calibration predicate probe installed at the calibration "
               "page update (%#llx); it logs helper mode / 30-frame motion metric / can-sample flag / progress",
               (unsigned long long)RT_LEGCAL_PAGE_UPDATE);
    else
        rt_log("[HLE_WARN] hid: [InstallGuide] cannot hook the calibration page update at %#llx: no dispatch "
               "slot (the page will not print its predicate state)", (unsigned long long)RT_LEGCAL_PAGE_UPDATE);
    rt_log("[HLE_INFO] hid: [InstallGuide] observer ready (%d/6); UI windows: id 1 and id 0x29, state field +0x1C0; "
           "Explain advances only when state1 < 2 and state29 == 3", g_ig_count);
}

// HID 采样线程里的低频探针（内部 500 ms 限频，变化时立即打印，静默时每 2 s 一行，
// 总上限 240 行）。它独立于游戏回调：即使状态机完全停摆，也能看到两个 UI 窗的
// 状态与回调计数不再增长，从而区分“页面条件未满足”和“状态机没在运行”。
static void hid_install_guide_tick(void) {
    static volatile int64_t next_ns;
    static volatile int64_t last_log_ns;
    static uint64_t last_ui1, last_ui29, last_seq;
    static uint32_t last_s1 = 0xFFFFFFFFu, last_s29 = 0xFFFFFFFFu, last_ss = 0xFFFFFFFFu,
                    last_cs = 0xFFFFFFFFu, last_calls = 0xFFFFFFFFu, last_cal_calls = 0xFFFFFFFFu;
    uint64_t now = kern_now_ns();
    int64_t n = next_ns;
    // 《健身环大冒险》适配：诊断默认关闭（XC3_HID_DIAG=1 开启）。关闭时连 500 ms 的
    // 状态采样与字符串格式化都不做，只保留观察器本身（它不产生日志）。
    if (!hid_diag_on()) return;
    if (n && (int64_t)now < n) return;
    next_ns = (int64_t)now + 500000000ll;   // 500 ms 采样一次

    uint64_t ui1 = 0, ui29 = 0;
    uint32_t s1 = 0xFFFFFFFFu, s29 = 0xFFFFFFFFu;
    int have1 = ig_ui_state(RT_IG_UI1_ID, &ui1, &s1);
    int have29 = ig_ui_state(RT_IG_UI29_ID, &ui29, &s29);
    uint64_t seq = __atomic_load_n(&g_ig.seq, __ATOMIC_RELAXED);
    uint32_t ss = __atomic_load_n(&g_ig.seq_state, __ATOMIC_RELAXED);
    uint32_t cs = __atomic_load_n(&g_ig.cal_state, __ATOMIC_RELAXED);
    uint32_t calls = __atomic_load_n(&g_ig.calls, __ATOMIC_RELAXED);
    uint32_t cal_calls = (uint32_t)__atomic_load_n(&g_ig.cal_page_calls, __ATOMIC_RELAXED);
    if (!have1 && !have29 && !seq && !calls && !cal_calls) {
        // 《健身环大冒险》适配：以前这里直接 return，日志里只剩“observer ready”，
        // 无法区分“安装指南还没开始”和“观察器地址/调用方式不对”。现在给一条
        // 10 秒一次、最多 6 行的低频心跳，下一次运行就能 100% 判断是哪一种。
        static volatile int64_t idle_next_ns;
        static volatile int32_t idle_logs;
        int64_t in = __atomic_load_n(&idle_next_ns, __ATOMIC_RELAXED);
        if ((int64_t)now >= in && plat_xadd32(&idle_logs, 1) < 6) {
            __atomic_store_n(&idle_next_ns, (int64_t)now + 10000000000ll, __ATOMIC_RELAXED);
            rt_log("[InstallGuide] idle: the install-guide sequence has not run yet (ui singletons=%s, seq object=%s, "
                   "state callbacks=%u, calibration page update=%u); observers are installed at "
                   "Wait/Start/LegConSlow/Explain/Guide/Calibration, this line repeats every 10 s (max 6)",
                   have1 || have29 ? "found" : "not found", seq ? "seen" : "not seen", calls, cal_calls);
        }
        return;
    }

    int changed = ui1 != last_ui1 || ui29 != last_ui29 || seq != last_seq || s1 != last_s1 || s29 != last_s29 ||
                  ss != last_ss || cs != last_cs || calls != last_calls || cal_calls != last_cal_calls;
    int64_t ll = last_log_ns;
    if (!changed && ll && (int64_t)now - ll < 2000000000ll) return;   // 2 s 心跳
    if (plat_xadd32(&g_ig.logged, 1) >= 240) return;                  // 日志上限，避免刷屏
    last_ui1 = ui1;
    last_ui29 = ui29;
    last_seq = seq;
    last_s1 = s1;
    last_s29 = s29;
    last_ss = ss;
    last_cs = cs;
    last_calls = calls;
    last_cal_calls = cal_calls;
    last_log_ns = (int64_t)now;
    const char *cb = ig_cb_names[__atomic_load_n(&g_ig.last_cb, __ATOMIC_RELAXED) < 6
                                    ? __atomic_load_n(&g_ig.last_cb, __ATOMIC_RELAXED)
                                    : 0];
    rt_log("[InstallGuide] ui1=%s%#llx state1=%s%d ui29=%s%#llx state29=%s%d | seq=%#llx seq_state=%u cal_state=%u "
           "mode=%u queue=%u flags 172=%u 173=%u skip1185=%u pause1186=%u exit1187=%u shown1188=%u | calls=%u last=%s "
           "cal_page_calls=%u (Explain advances when state1<2 && state29==3)",
           have1 ? "" : "?", (unsigned long long)ui1, have1 ? "" : "?", (int)(int32_t)s1,
           have29 ? "" : "?", (unsigned long long)ui29, have29 ? "" : "?", (int)(int32_t)s29,
           (unsigned long long)seq, ss, cs, __atomic_load_n(&g_ig.mode, __ATOMIC_RELAXED),
           __atomic_load_n(&g_ig.queue, __ATOMIC_RELAXED), __atomic_load_n(&g_ig.f172, __ATOMIC_RELAXED),
           __atomic_load_n(&g_ig.f173, __ATOMIC_RELAXED), __atomic_load_n(&g_ig.f1185, __ATOMIC_RELAXED),
           __atomic_load_n(&g_ig.f1186, __ATOMIC_RELAXED), __atomic_load_n(&g_ig.f1187, __ATOMIC_RELAXED),
           __atomic_load_n(&g_ig.f1188, __ATOMIC_RELAXED), calls, cb, cal_calls);
}

static void hid_input_main(void *arg) {
    (void)arg;
    for (;;) {
        plat_wait_ns(8000000ull);   // 8 ms ≈ 125 Hz；高于游戏 60 fps 的采样需求，延迟也足够低
        hid_push_input_sample();
        hid_install_guide_tick();   // 《健身环大冒险》适配：安装指南页面状态低频探针（内部限频）
    }
}

static void hid_start_input_thread(void) {
    static int started;
    if (started) return;
    started = 1;
    if (!plat_thread_spawn(hid_input_main, NULL, "hid input", 0)) {
        rt_log("[HLE_WARN] hid: cannot start the guest Npad input sampler; shared-memory input stays static");
        return;
    }
    rt_log("[HLE_INFO] hid: guest Npad input sampler started (125 Hz; writes the active JoyDual / Ring-Con split JoyRight+JoyDual-left / Handheld Lifo)");
}

// 分配（只分配一次）并返回 HID 共享内存。mem_kernel_alloc 返回 guest 可见、已清零的页面；
// hid_fill_active_pad 随后写入合法的 Npad 连接状态。注意：客户端 svcMapSharedMemory 之后，
// g_hid.shared 会被 hid_on_mapped 切到客户端副本（见 ipc.h 中 IpcTransferMemory 的说明）。
static uint8_t *hid_shared(void) {
    plat_mutex_lock(&g_lock);
    if (!g_hid.shared) {
        void *p = mem_kernel_alloc(HID_SHARED_SIZE, 0x1000);
        if (!p) {
            plat_mutex_unlock(&g_lock);
            rt_fatal("hid: cannot allocate %#x bytes of shared memory", HID_SHARED_SIZE);
        }
        memset(p, 0, HID_SHARED_SIZE);
        hid_fill_active_pad(p);
        g_hid.shared = p;
        rt_log("[HLE_INFO] hid: initialized %s Npad state (system_properties=%#x -> vertical grip, "
               "battery=Full(%u))",
               ov_handheld() ? "Handheld"
                            : hid_split_active_locked() ? "Split Player1 JoyRight + Player2 JoyDual(left half)"
                                                        : "Player1 JoyDual",
               HID_NPAD_SYSTEM_PROPERTIES_VERTICAL, HID_BATTERY_FULL);
        rt_log("[HLE_INFO] hid: shared memory 0x%x bytes at %#llx (Npad state initialized, guest-visible)",
               HID_SHARED_SIZE, (unsigned long long)(uintptr_t)p);
    }
    uint8_t *p = g_hid.shared;
    plat_mutex_unlock(&g_lock);
    return p;
}

// svcMapSharedMemory/MapTransferMemory 复制完成后由 ipc.c 回调（见 IpcTransferMemory.on_map）。
// 从这里开始，guest/SDK 真正看到的是 addr 这份副本；服务端必须把 g_hid.shared 也切到 addr，
// 否则 SDK 自己初始化（清零）副本、或者我们恢复 Npad 状态时，双方会各写各的，永远对不上。
static void hid_on_mapped(void *ctx, uint64_t addr) {
    (void)ctx;
    plat_mutex_lock(&g_lock);
    g_hid.shared = (uint8_t *)(uintptr_t)addr;
    g_hid.shared_mapped = 1;
    // 《健身环大冒险》适配：如果游戏在映射完成前就调用了
    // SetNpadJoyAssignmentModeSingle，源缓冲区已经切到拆分状态，但复制到客户端
    // 的这份副本可能是在此之前生成的。这里按当前模式重建一次，保证副本里的
    // Player1/JoyRight(0x10)（Ring-Con）与 Player2/JoyDual 左半立即生效。
    if (g_hid.shared) hid_fill_active_pad(g_hid.shared);
    plat_mutex_unlock(&g_lock);
    rt_log("[HLE_INFO] hid: client mapped HID shared memory at %#llx; service now reads/writes that copy",
           (unsigned long long)addr);
    // 映射完成后才能安全写入 guest 真正读取的那份副本；从这一刻开始周期性刷新 Npad Lifo。
    // 同时启动原装蓝牙 Joy-Con 的枚举线程：hidbus/Ring-Con 的初始化在游戏稍后才会发生，
    // 提前打开手柄可以让它赶在“连接健身环”检测之前完成 MCU 外部设备配置。
    ringcon_hid_start();
    hid_start_input_thread();
}

// SDK 的 nn::hid::Initialize / CreateAppletResource 客户端路径会在映射后把整块 HID 共享内存
// 重新初始化（gen/sdk/sdk_0020.c f_7002f48b80：清零各段并把所有 Npad LIFO 清空）。这会抹掉
// 我们在 GetSharedMemoryHandle 时填好的 Npad 连接状态，导致随后的 GetNpadStyleSet 读到
// style_tag=0 并返回 0x58cca。这里按当前模式检查 Player1/Player2（或 Handheld）的
// style_tag；已经被清掉就重建对应条目，样式正确时只补颜色/分配模式/电量/DeviceType，
// 不重置 LIFO 的 sampling_number。
static void hid_repair_npad_state(const char *why) {
    plat_mutex_lock(&g_lock);
    uint8_t *p = g_hid.shared;
    if (!p || !plat_mem_readable((uint64_t)(uintptr_t)p + HID_NPAD_BASE, 10ull * HID_NPAD_ENTRY)) {
        plat_mutex_unlock(&g_lock);
        return;
    }
    hid_fill_all_pad_colors(p);

    if (ov_handheld()) {
        uint8_t *e = hid_active_entry(p);
        uint32_t off = hid_pad_style_offset(HID_NPAD_ID_HANDHELD);
        uint32_t before = hid_peek32(p, off);
        if (before != HID_STYLE_HANDHELD) {
            hid_fill_active_pad(p);
            uint32_t after = hid_peek32(p, off);
            plat_mutex_unlock(&g_lock);
            rt_log("[HLE_INFO] hid: restored Handheld Npad state after SDK shared-memory init (%s): "
                   "style_tag %#x -> %#x", why, before, after);
            return;
        }
        hid_poke32(e, 0x04, 0);
        hid_poke32(e, HID_NPAD_DEVICE_TYPE, 0x0C);
        hid_poke64(e, HID_NPAD_SYSTEM_PROPERTIES, HID_NPAD_SYSTEM_PROPERTIES_VERTICAL);
        hid_fill_battery(e);
        // 掌机下 Player1/Player2 不是活动手柄；若残留拆分样式，清掉。
        hid_clear_pad_entry(hid_pad_entry(p, HID_NPAD_ID_PLAYER1));
        hid_clear_pad_entry(hid_pad_entry(p, HID_NPAD_ID_PLAYER2));
        plat_mutex_unlock(&g_lock);
        return;
    }

    uint32_t off1 = hid_pad_style_offset(HID_NPAD_ID_PLAYER1);
    uint32_t off2 = hid_pad_style_offset(HID_NPAD_ID_PLAYER2);
    uint32_t s1 = hid_peek32(p, off1), s2 = hid_peek32(p, off2);
    if (hid_split_active_locked()) {
        if (s1 == HID_STYLE_JOY_RIGHT && s2 == HID_STYLE_JOY_DUAL) {
            // Ring-Con 拆分状态完好：只刷新需要每帧保持一致的小字段，绝不动 Lifo 头/采样号。
            //   Player1 = 右手单柄（JoyRight, assignment Single, 红色）
            //   Player2 = JoyDual 左半（assignment Dual, 蓝色）
            uint8_t *e1 = hid_pad_entry(p, HID_NPAD_ID_PLAYER1);
            uint8_t *e2 = hid_pad_entry(p, HID_NPAD_ID_PLAYER2);
            hid_fill_pad_colors_right(e1);
            hid_fill_pad_colors(e2);
            hid_poke32(e1, 0x04, 1);
            hid_poke32(e2, 0x04, 0);
            hid_poke32(e1, HID_NPAD_DEVICE_TYPE, HID_NPAD_DEVICE_JOY_RIGHT);
            hid_poke32(e2, HID_NPAD_DEVICE_TYPE, HID_NPAD_DEVICE_JOY_LEFT);
            hid_poke64(e1, HID_NPAD_SYSTEM_PROPERTIES, HID_NPAD_SYSTEM_PROPERTIES_VERTICAL);
            hid_poke64(e2, HID_NPAD_SYSTEM_PROPERTIES, HID_NPAD_SYSTEM_PROPERTIES_VERTICAL);
            hid_fill_battery(e1);
            hid_fill_battery(e2);
            hid_poke32(e2, HID_NPAD_BATTERY_RIGHT, 0);   // 左半没有连接右手柄
            plat_mutex_unlock(&g_lock);
            return;
        }
        hid_fill_active_pad(p);
        uint32_t a1 = hid_peek32(p, off1), a2 = hid_peek32(p, off2);
        plat_mutex_unlock(&g_lock);
        rt_log("[HLE_INFO] hid: rebuilt Ring-Con Npad split (P1 JoyRight/P2 JoyDual left half) after SDK "
               "shared-memory init (%s): styles %#x/%#x -> %#x/%#x", why, s1, s2, a1, a2);
        return;
    }

    if (s1 == HID_STYLE_JOY_DUAL && s2 == 0) {
        // Dual 状态完好：Player1 JoyDual，Player2 未连接；只刷新字段。
        uint8_t *e1 = hid_pad_entry(p, HID_NPAD_ID_PLAYER1);
        uint8_t *e2 = hid_pad_entry(p, HID_NPAD_ID_PLAYER2);
        hid_poke32(e1, 0x04, 0);
        hid_poke32(e2, 0x04, 0);
        hid_poke32(e1, HID_NPAD_DEVICE_TYPE, 0x30);
        hid_poke64(e1, HID_NPAD_SYSTEM_PROPERTIES, HID_NPAD_SYSTEM_PROPERTIES_VERTICAL);
        hid_fill_battery(e1);
        hid_clear_pad_entry(e2);
        plat_mutex_unlock(&g_lock);
        return;
    }
    hid_fill_active_pad(p);
    uint32_t a1 = hid_peek32(p, off1), a2 = hid_peek32(p, off2);
    plat_mutex_unlock(&g_lock);
    rt_log("[HLE_INFO] hid: restored Dual Npad state (P1 JoyDual, P2 none) after SDK shared-memory init "
           "(%s): styles %#x/%#x -> %#x/%#x", why, s1, s2, a1, a2);
}

// 《健身环大冒险》适配：模式切换后通知所有已 Acquire 的 NpadStyleSetUpdateEvent。
//
// 在 g_lock 内直接 signal：HID 侧只允许 g_lock -> 内核 G 的锁序（内核代码不会回头
// 拿 g_lock），这样不会与 hid_return_style_event 替换/关闭旧事件的路径竞争，
// 避免“刚复制出旧句柄、另一线程就把它关闭”导致 kern_event_signal 报错。
// 没有客户端 acquire 过事件时是空操作。
static void hid_signal_style_update(const char *why) {
    unsigned n;
    plat_mutex_lock(&g_lock);
    n = g_style_event_n;
    for (unsigned i = 0; i < n; i++) kern_event_signal(g_style_event[i]);
    plat_mutex_unlock(&g_lock);
    if (n) {
        // 乒乓修复后这里可能每帧触发；只打印前 12 次，之后静默 signal。
        static volatile int32_t logs;
        if (plat_xadd32(&logs, 1) <= 12)
            rt_log("[HLE_INFO] hid: signalled %u NpadStyleSetUpdateEvent(s) after %s", n, why);
    }
}

// 《健身环大冒险》适配：按 NpadId 应用 Joy-Con 分配模式（与真实 HID 服务语义一致）。
//
// IDA 反编译证实游戏 main+0xfc380（cWait/cWatch/cConSupWait/cLeftCon 的公共检查）
// 每帧执行：
//   1) SetNpadJoyAssignmentModeSingle(NpadId=0, NpadJoyDeviceType::Right)；
//   2) SetNpadJoyAssignmentModeDual(NpadId=1)；
//   3) 轮询 GetNpadJoyAssignment(0)==1 且 GetNpadJoyAssignment(1)==0。
// 只要有一边不符，它就再次调用 Set*，并让控制器管理器的 cWatch 状态停住
// （阶段 1 < 3，main+0xfb060 的挤压检测永远不会执行），hidbus（Ring-Con）也
// 永远不会初始化。旧实现把两个 id 写成同一个值（1/1 或 0/0），正是这个循环的根因。
//
// 拆分后的正确共享内存（对齐 pineapple NPad::SetNpadMode）：
//   Player1(id0) = 右手 JoyRight(0x10) 单手柄，assignment=Single(1)；
//   Player2(id1) = JoyDual(0x4) 左半，assignment=Dual(0)，joy_dual Lifo 只带左连接位。
static void hid_set_joy_single(uint32_t npad_id, uint32_t device_type, const char *why) {
    if (npad_id > HID_NPAD_ID_PLAYER2) {
        rt_log("[HLE_WARN] hid: %s: invalid npad_id=%u (only Player1/Player2 are simulated); ignored",
               why, npad_id);
        return;
    }
    int handheld = ov_handheld();
    uint32_t other = npad_id ^ 1u;   // 同一对 Joy-Con 的另一半落到另一个 NpadId
    int rebuilt = 0;
    uint32_t old0, old1, s0 = 0, s1 = 0;

    plat_mutex_lock(&g_lock);
    old0 = g_hid.joy_assignment_mode[HID_NPAD_ID_PLAYER1];
    old1 = g_hid.joy_assignment_mode[HID_NPAD_ID_PLAYER2];
    // 被指定的 id 变 Single；另一半自动变 Dual（与真实服务的拆分行为一致）。
    __atomic_store_n(&g_hid.joy_assignment_mode[npad_id], 1u, __ATOMIC_RELAXED);
    __atomic_store_n(&g_hid.joy_assignment_mode[other], 0u, __ATOMIC_RELAXED);
    uint32_t n0 = g_hid.joy_assignment_mode[HID_NPAD_ID_PLAYER1];
    uint32_t n1 = g_hid.joy_assignment_mode[HID_NPAD_ID_PLAYER2];

    uint8_t *p = g_hid.shared;
    if (p) {
        s0 = hid_peek32(p, hid_pad_style_offset(HID_NPAD_ID_PLAYER1));
        s1 = hid_peek32(p, hid_pad_style_offset(HID_NPAD_ID_PLAYER2));
        if (handheld) {
            // 掌机模式没有 Player1/Player2 拆分；只同步 Handheld 条目的模式字段。
            hid_poke32(hid_active_entry(p), 0x04, 1);
        } else {
            uint8_t *e = hid_pad_entry(p, npad_id);
            uint8_t *eo = hid_pad_entry(p, other);
            uint32_t want = device_type ? HID_STYLE_JOY_RIGHT : HID_STYLE_JOY_LEFT;
            // 乒乓修复：样式已经就位时绝不重建条目 —— 重建会重置 Lifo 的
            // sampling_number，让 125 Hz 采样线程刚写入的输入被清掉并造成掉帧。
            if (hid_peek32(e, 0) != want || hid_peek32(eo, 0) != HID_STYLE_JOY_DUAL) {
                if (device_type) {
                    hid_fill_joy_right_entry(e);            // 单手柄 = 右手（Ring-Con 侧）
                    hid_fill_joy_dual_half_entry(eo, 1);    // 另一半 = JoyDual 左半
                } else {
                    hid_fill_joy_left_entry(e);             // 单手柄 = 左手
                    hid_fill_joy_dual_half_entry(eo, 0);    // 另一半 = JoyDual 右半
                }
                rebuilt = 1;
            } else {
                // 只刷新 assignment 与颜色，不碰 Lifo 头/采样号。
                hid_poke32(e, 0x04, 1);
                hid_poke32(eo, 0x04, 0);
                if (device_type) hid_fill_pad_colors_right(e);
                else hid_fill_pad_colors(e);
            }
        }
    }
    plat_mutex_unlock(&g_lock);

    // 关键：无论样式是否已经就位，每次 Set* 都要 signal 一次 NpadStyleSetUpdateEvent。
    // 客户端的 nn::hid 状态机靠这个事件确认分配模式已经生效。
    hid_signal_style_update(why);

    static volatile int32_t logs;
    if (plat_xadd32(&logs, 1) > 12) return;   // 日志限流：前 12 次，事件/模式照常
    rt_log("[HLE_INFO] hid: %s(id=%u, device_type=%u) -> assignment=%u/%u; style_tag=%#x/%#x "
           "(%s; was %u/%u)", why, npad_id, device_type, (unsigned)n0, (unsigned)n1, s0, s1,
           handheld ? "Handheld mode; Player entries not simulated"
                    : rebuilt ? "rebuilt shared-memory entries + Lifos"
                              : "already in mode; kept shared memory/Lifo sampling",
           old0, old1);
}

// 持有重入锁之外的调用方版本：恢复某个 NpadId 为 Dual。
// 游戏只对 id=1 调用；此时 Player1 仍是右手单柄，Player2 保持 JoyDual 左半，
// 只同步 assignment 字段，绝不重置 Player1 的 Lifo 采样号。
// 若对 id=0 调用 SetDual（或当前没有拆分），则整体回到默认 Dual：P1=JoyDual、P2 未连接。
static void hid_set_joy_dual(uint32_t npad_id, const char *why) {
    if (npad_id > HID_NPAD_ID_PLAYER2) {
        rt_log("[HLE_WARN] hid: %s: invalid npad_id=%u (only Player1/Player2 are simulated); ignored",
               why, npad_id);
        return;
    }
    int handheld = ov_handheld();
    int rebuilt = 0;
    uint32_t old0, old1, s0 = 0, s1 = 0;

    plat_mutex_lock(&g_lock);
    old0 = g_hid.joy_assignment_mode[HID_NPAD_ID_PLAYER1];
    old1 = g_hid.joy_assignment_mode[HID_NPAD_ID_PLAYER2];
    __atomic_store_n(&g_hid.joy_assignment_mode[npad_id], 0u, __ATOMIC_RELAXED);

    uint8_t *p = g_hid.shared;
    if (p) {
        s0 = hid_peek32(p, hid_pad_style_offset(HID_NPAD_ID_PLAYER1));
        s1 = hid_peek32(p, hid_pad_style_offset(HID_NPAD_ID_PLAYER2));
        if (handheld) {
            hid_poke32(hid_active_entry(p), 0x04, 0);
        } else if (npad_id == HID_NPAD_ID_PLAYER2 && g_hid.joy_assignment_mode[0] == 1) {
            // Player1 仍是右手单柄：Player2 保持 JoyDual 左半，只同步 assignment。
            uint8_t *e2 = hid_pad_entry(p, HID_NPAD_ID_PLAYER2);
            if (hid_peek32(e2, 0) != HID_STYLE_JOY_DUAL) {
                hid_fill_joy_dual_half_entry(e2, 1);
                rebuilt = 1;
            } else {
                hid_poke32(e2, 0x04, 0);
            }
        } else {
            // 回到默认 Dual：Player1=JoyDual 整对，Player2 未连接。
            __atomic_store_n(&g_hid.joy_assignment_mode[HID_NPAD_ID_PLAYER2], 0u, __ATOMIC_RELAXED);
            uint8_t *e1 = hid_pad_entry(p, HID_NPAD_ID_PLAYER1);
            uint8_t *e2 = hid_pad_entry(p, HID_NPAD_ID_PLAYER2);
            if (hid_peek32(e1, 0) != HID_STYLE_JOY_DUAL || hid_peek32(e2, 0) != 0) {
                hid_fill_joy_dual_entry(e1);
                hid_clear_pad_entry(e2);
                rebuilt = 1;
            } else {
                hid_poke32(e1, 0x04, 0);
            }
        }
    }
    uint32_t n0 = g_hid.joy_assignment_mode[HID_NPAD_ID_PLAYER1];
    uint32_t n1 = g_hid.joy_assignment_mode[HID_NPAD_ID_PLAYER2];
    plat_mutex_unlock(&g_lock);

    hid_signal_style_update(why);

    static volatile int32_t logs;
    if (plat_xadd32(&logs, 1) > 12) return;   // 日志限流
    rt_log("[HLE_INFO] hid: %s(id=%u) -> assignment=%u/%u; style_tag=%#x/%#x (%s; was %u/%u)", why,
           npad_id, (unsigned)n0, (unsigned)n1, s0, s1,
           handheld ? "Handheld mode; Player entries not simulated"
                    : rebuilt ? "rebuilt shared-memory entries + Lifos"
                              : "already in mode; kept shared memory/Lifo sampling",
           old0, old1);
}

// sdk 模块 GOT 槽 0x11E4468 的替换函数。
//
// 该槽导入的符号是 nn::hid::detail::GetNpadJoyAssignment(NpadJoyAssignmentMode*, const u32&)，
// 不是 GetNpadStyleSet。唯一调用者 sdk+0x357290 是公开 API nn::hid::GetNpadJoyAssignment，
// 它把 out 里的 32 位模式作为返回值交给游戏。
//   x0 = NpadJoyAssignmentMode* 输出（u32*）
//   x1 = const NpadIdType* 输入（u32*）
//   返回 w0 = Result（0 = 成功）
//
// 旧实现把 JoyDual 样式位(0x4)当成模式写进 out，游戏读到 4（enum 只有 0/1），
// 控制器管理器因此认为分配模式无效，停在“连接健身环”提示之前，永远走不到 hidbus。
// 现在严格按 NpadId 返回各自的值（见 g_hid.joy_assignment_mode[2]）：
//   游戏拆分后必须是 Player1(0)=1(Single)、Player2(1)=0(Dual) 的组合；
//   默认未拆分时是 0/0。
// 其它 Npad id 返回 0 + ResultSuccess，让“可选第二玩家”探测正常结束
// （SDK 包装层在 Result != 0 时会 NN_ABORT，所以这里不能返回 0x58cca）。
static void ov_sdk_hid_joy_assignment_get(Cpu *c) {
    uint32_t *out = (uint32_t *)arg_p(c, 0);
    const uint32_t *idp = (const uint32_t *)arg_p(c, 1);
    uint32_t id = 0xffffffffu;
    if (idp) memcpy(&id, idp, sizeof id);

    // 先修复共享内存：即使 SDK 在我们最后一次 hid IPC 之后又初始化过，这里也能把
    // style/颜色/分配模式恢复，保证随后真正读取 Npad 状态的 SDK 代码看到一致的数据。
    hid_repair_npad_state("SDK GetNpadJoyAssignment");

    // 游戏会分别轮询 id=0 和 id=1；Ring-Con 拆分后的稳定组合是 1/0
    // （Player1=Single、Player2=Dual），默认未拆分时是 0/0。
    // 不能用“只有活动 id 才有模式”的旧逻辑，否则 id=1 永远读不到 Dual(0)。
    uint32_t mode = hid_npad_assignment_mode_for_id(id);
    if (out) memcpy(out, &mode, sizeof mode);

    // 该函数在连接流程里会被轮询：只打印前 8 次，确认 id=0/1 都读到期望值。
    static volatile int32_t calls;
    if (plat_xadd32(&calls, 1) < 8) {
        rt_log("[HLE_INFO] hid: SDK detail GetNpadJoyAssignment(id=%#x) -> mode=%u (%s, P1/P2=%u/%u, "
               "ResultSuccess)", id, mode, mode ? "Single" : "Dual",
               hid_npad_assignment_mode_for_id(0), hid_npad_assignment_mode_for_id(1));
    }
    ret_x(c, 0);
}

// ---- 《健身环大冒险》适配：控制器管理器 / hidbus 门控的运行时探针 ----
//
// 静态分析的局限：f_700010d350（hidbus::GetBusHandle 包装）与 f_700010d480
// （hidbus::Initialize 包装）是控制器管理器对象的**虚方法**。它们的地址只出现在游戏
// NSO 的 rodata 虚表里，而 gen/main 只包含被重编译的代码（没有数据段），所以静态搜索
// gen/main 只能找到 main_table.c 的函数分派表，找不到“谁构造了这张虚表、谁按槽位调用”。
// 这里在第一次 GetNpadControllerColor（日志第 714 帧前后那一段）时做两件事：
//   1) 扫描 main 模块内存中等于这两个函数地址的 8 字节槽（虚表项），打印槽地址和相邻
//      两个 qword。拿到槽地址后即可在 gen/main 中反查构造该对象的函数；
//   2) 打印 GetNpadControllerColor 的 Guest 帧链（[fp]=上一层 fp，[fp+8]=返回地址），
//      直接定位“调完颜色后没有继续调 GetBusHandle”的控制器管理器更新函数，再对照
//      gen/main 里的分支条件看它为什么被跳过（JoyDual 还是独立 JoyLeft/JoyRight、
//      是否在等 L+R 确认键等）。
// 两者都只读 Guest 内存，只在启动阶段各打印一次，不改变任何游戏状态。

// v 是否落在某个已加载模块（main/subsdk0/sdk）的地址范围内。虚表项和相邻槽都应是
// 模块内的函数指针（RTTI 指针也可能指向模块内的 rodata，同样满足）。
static int hid_is_guest_ptr(uint64_t v) {
    if (!v || (v & 3)) return 0;
    for (int i = 0; i < ldr_count(); i++) {
        const RtLoaded *m = ldr_module(i);
        if (m && v >= m->base && v - m->base < m->size) return 1;
    }
    return 0;
}

// 代码字节也可能凑巧拼出 0x700010d350 这样的 8 字节常量。真正的虚表项前后也是
// 模块内指针（或 0 填充），用这个条件过滤误报。
static int hid_slot_looks_like_vtable(uint64_t slot, uint64_t lo, uint64_t hi) {
    uint64_t v = 0;
    if (slot >= lo + 8 && plat_mem_readable(slot - 8, 8)) {
        memcpy(&v, (const void *)(uintptr_t)(slot - 8), 8);
        if (v != 0 && !hid_is_guest_ptr(v)) return 0;
    }
    if (slot + 16 <= hi && plat_mem_readable(slot + 8, 8)) {
        memcpy(&v, (const void *)(uintptr_t)(slot + 8), 8);
        if (v != 0 && !hid_is_guest_ptr(v)) return 0;
    }
    return 1;
}

// 打印命中槽前后各两个 qword：相邻槽通常就是同一个控制器类的其它虚方法，
// 据此可以确定虚表基址、槽偏移以及对象类型。
static void hid_log_neighbor_slots(uint64_t slot) {
    for (int k = -2; k <= 2; k++) {
        if (!k) continue;
        uint64_t s = slot + (int64_t)k * 8, v = 0;
        if (!plat_mem_readable(s, 8)) continue;
        memcpy(&v, (const void *)(uintptr_t)s, 8);
        char d[160];
        rt_log("[HLE_INFO] hid:   vtable[%+d] @%#llx -> %#llx %s", k, (unsigned long long)s,
               (unsigned long long)v, ldr_describe(v, d, sizeof d));
    }
}

static void hid_scan_controller_vtables(void) {
    static volatile int32_t done;
    if (plat_xadd32(&done, 1) != 0) return;   // 只扫描一次（扫描本身约几十 ms）
    const RtLoaded *main_mod = NULL;
    for (int i = 0; i < ldr_count(); i++) {
        const RtLoaded *m = ldr_module(i);
        if (m && m->name && !strcmp(m->name, "main")) {
            main_mod = m;
            break;
        }
    }
    if (!main_mod) {
        rt_log("[HLE_WARN] hid: main module not found; controller vtable scan skipped");
        return;
    }
    static const uint64_t want[2] = {0x700010d350ull, 0x700010d480ull};
    static const char *const wname[2] = {"f_700010d350 (hidbus GetBusHandle wrapper)",
                                         "f_700010d480 (hidbus Initialize wrapper)"};
    const uint64_t base = main_mod->base, end = base + main_mod->size;
    int found = 0;
    // 虚表里的函数指针必须经 R_AARCH64_RELATIVE 重定位，而 loader 只允许在 data 段
    // （[base + data_off, base + size)）做重定位；text/rodata 里不可能有指向
    // f_700010d350 的已重定位指针。从 data_off 开始扫描，跳过几十 MB 的代码段，
    // 既快（毫秒级）又几乎不会命中指令字节的误报。
    uint64_t a = main_mod->data_off && main_mod->data_off < main_mod->size ? base + main_mod->data_off : base;
    while (a + 8 <= end && found < 16) {
        if (!plat_mem_readable(a, 8)) {   // 未提交页：直接跳到下一页
            a = (a & ~0xfffull) + 0x1000;
            continue;
        }
        uint64_t page_end = (a & ~0xfffull) + 0x1000;
        if (page_end > end) page_end = end;
        for (; a + 8 <= page_end && found < 16; a += 8) {
            uint64_t v = 0;
            memcpy(&v, (const void *)(uintptr_t)a, 8);
            int w = v == want[0] ? 0 : v == want[1] ? 1 : -1;
            if (w < 0) continue;
            if (!hid_slot_looks_like_vtable(a, base, end)) continue;
            found++;
            rt_log("[HLE_INFO] hid: controller vtable slot #%d @%#llx -> %s", found,
                   (unsigned long long)a, wname[w]);
            hid_log_neighbor_slots(a);
        }
    }
    rt_log("[HLE_INFO] hid: controller vtable scan %s (%d slot(s) in main %#llx+%#llx)",
           found ? "done" : "found no slot", found, (unsigned long long)base,
           (unsigned long long)main_mod->size);
}

// 打印当前 Guest 帧链：x29 是帧指针，[fp]=上一层 fp，[fp+8]=返回地址。
//   - entry pc：最近一次间接调用的目标（HOST_OVERRIDE/观察者的合成地址）；
//   - lr (x30)：发起这次调用后的返回地址——导入 stub 是尾调用分发，所以它直接
//     指向游戏里的调用点（比帧链更直接）；
//   - frame 0/1/…：每层函数保存的返回地址，由内向外。
// which 是日志里的调用名（GetNpadControllerColor / hidbus GetBusHandle / ...）。
static void hid_log_frame_chain(Cpu *c, const char *which) {
    uint64_t fp = __atomic_load_n(&c->x[29], __ATOMIC_RELAXED);
    uint64_t epc = __atomic_load_n(&c->pc, __ATOMIC_RELAXED);
    uint64_t elr = __atomic_load_n(&c->x[30], __ATOMIC_RELAXED);
    char d0[160], d1[160];
    rt_log("[HLE_INFO] hid: %s guest call chain (entry pc=%s, lr=%s, fp=%#llx; inner -> outer):", which,
           ldr_describe(epc, d0, sizeof d0), ldr_describe(elr, d1, sizeof d1), (unsigned long long)fp);
    if (!fp || (fp & 7) || !plat_mem_readable(fp, 16)) return;
    for (int n = 0; n < 16; n++) {
        uint64_t next = 0, lr = 0;
        if ((fp & 7) || !plat_mem_readable(fp, 16)) break;
        memcpy(&next, (const void *)(uintptr_t)fp, 8);
        memcpy(&lr, (const void *)(uintptr_t)(fp + 8), 8);
        if (lr) {
            char d[160];
            rt_log("[HLE_INFO] hid:   frame %2d %s", n, ldr_describe(lr, d, sizeof d));
        }
        // 帧链必须向高地址单调增长；坏链/环（或超过 16 MB）立即停止。
        if (next <= fp || next - fp > (16u << 20)) break;
        fp = next;
    }
}

// GetNpadControllerColor：帧链只在启动后第一次调用时完整打印一次。
//
// 《健身环大冒险》适配（卡顿排查，2026-12-01 三份日志）：这条探针最初用于定位
// 手柄确认界面的颜色查询崩溃。现在颜色已经由 ov_input.c 的 override 直接返回，
// 探针只剩诊断价值；而每次调用会同步写 17 行 stderr（rt_log 是文件 + 非缓冲
// stderr 双写），在跳过安装指南视频后的转场里恰好连续出现 4 次（64 行 I/O），
// 与 frametime 里 370~443 ms 的最差帧完全重叠。这里只保留第一次的完整帧链，
// 其余调用打印一行汇总，避免诊断本身放大转场卡顿。
static void hid_log_color_caller(Cpu *c) {
    static volatile int32_t logs;
    int n = plat_xadd32(&logs, 1);
    if (n == 0) hid_log_frame_chain(c, "GetNpadControllerColor");
    else if (n < 8 && (n & 3) == 0)
        rt_log("[HLE_INFO] hid: GetNpadControllerColor calls so far=%d (frame chains suppressed)", n + 1);
}

// 《健身环大冒险》适配：控制器查询探针的对外入口（声明见 ipc.h）。
// 游戏实际调用的是主模块导入 _ZN2nn3hid22GetNpadControllerColor...，而 ov_input.c
// 已经用 HOST_OVERRIDE 把它整个换掉了（见 ov_input.c 的 ov_controller_color），
// 请求根本到不了 sdk 包装层和下面这个低层 getter。所以两处都调用本函数：
//   - ov_input.c 的 override：一定会执行，负责打印帧链 + 扫描虚表；
//   - 本文件的低层 getter：若某个构建没有装 override，仍有探针输出。
// 内部有计数器/一次性保护，重复调用不会刷屏或重复扫描。
void hid_probe_controller_query(Cpu *c) {
    hid_log_color_caller(c);
    hid_scan_controller_vtables();
}

// ---- 《健身环大冒险》适配：hidbus 导入调用观察（判断游戏是否真正进入 Ring-Con 连接）----
//
// 主模块对 nn::hidbus 的 GetBusHandle / Initialize / Finalize 三个导入都是 JUMP_SLOT
// （启动日志第 4-6 行），HOST_OBSERVER 会为它们安装观察者：游戏一旦通过控制器管理器
// 的虚方法（main f_700010d350/f_700010d480/f_700010c690）走到真正的 SDK 调用，
// 这里就打印参数和 Guest 帧链，然后 rt_original() 执行游戏自己的 sdk 实现，行为不变。
//   - 有日志：说明连接流程已经启动，帧链 frame 0/1 就是启动它的控制器管理器函数；
//   - 整局都没有日志：说明游戏根本没走到 hidbus 初始化，门控在更早的游戏状态机里
//     （结合 hid_scan_controller_vtables 的虚表槽地址继续定位）。
// 只观察前 16 次调用，避免连接成功后逐帧 SendAndReceive 类的调用刷屏（这里只挂
// 三个高层导入，SendAndReceive 等低层 API 不观察）。
static volatile int32_t g_hidbus_obs_logs;

static int hidbus_obs_begin(const char *which, Cpu *c) {
    int n = plat_xadd32(&g_hidbus_obs_logs, 1);
    // 帧链最多打印前 4 次（每次 17 行同步 stderr 写）。Ring-Con 初始化会连续调用
    // GetBusHandle/Initialize/Finalize，且第二次初始化正好发生在跳过安装指南视频的
    // 转场里；限制次数可避免诊断 I/O 叠加到转场的最差帧上（详见 hid_log_color_caller）。
    if (n >= 4) return 0;
    hid_log_frame_chain(c, which);
    return 1;
}

// Result GetBusHandle(BusHandle *out, const u32 &npad_id, BusType type)
//   BusHandle：4 字节位域 {abstracted_pad_id, internal_index, player_number, bus_type_id, is_valid}
//   BusType  ：0 = LeftJoyRail（左滑轨），1 = RightJoyRail（右滑轨，健身环在右手），2 = InternalBus
static void obs_hidbus_get_bus_handle(Cpu *c) {
    int log = hidbus_obs_begin("hidbus GetBusHandle", c);
    // 所有参数指针必须在 rt_original 之前保存：返回后 x0..x7 已被 guest 实现改掉
    // （x0 = Result），不再是最初的 out 指针。
    uint64_t outp = arg_x(c, 0);
    uint32_t id = 0xffffffffu;
    uint64_t idp = arg_x(c, 1);
    if (idp && plat_mem_readable(idp, 4)) memcpy(&id, (const void *)(uintptr_t)idp, 4);
    if (log)
        rt_log("[HLE_INFO] hidbus: GetBusHandle(npad_id=%#x, BusType=%llu); "
               "0=LeftJoyRail, 1=RightJoyRail, 2=InternalBus", id, (unsigned long long)arg_x(c, 2));
    // 观察者必须原样转发参数：rt_original 用当前 x0..x7 调游戏自己的 sdk 实现。
    uint64_t r = rt_original(c);
    if (log) {
        uint32_t handle = 0;
        if (outp && plat_mem_readable(outp, 4)) memcpy(&handle, (const void *)(uintptr_t)outp, 4);
        rt_log("[HLE_INFO] hidbus: GetBusHandle -> result=%#x handle.raw=%#x", (uint32_t)r, handle);
    }
}

// Result Initialize(const BusHandle &handle)
static void obs_hidbus_initialize(Cpu *c) {
    int log = hidbus_obs_begin("hidbus Initialize", c);
    uint32_t handle = 0;
    uint64_t hp = arg_x(c, 0);
    if (hp && plat_mem_readable(hp, 4)) memcpy(&handle, (const void *)(uintptr_t)hp, 4);
    if (log) rt_log("[HLE_INFO] hidbus: Initialize(handle.raw=%#x)", handle);
    uint64_t r = rt_original(c);
    if (log) rt_log("[HLE_INFO] hidbus: Initialize -> result=%#x", (uint32_t)r);
}

// Result Finalize(const BusHandle &handle)
static void obs_hidbus_finalize(Cpu *c) {
    int log = hidbus_obs_begin("hidbus Finalize", c);
    uint32_t handle = 0;
    uint64_t hp = arg_x(c, 0);
    if (hp && plat_mem_readable(hp, 4)) memcpy(&handle, (const void *)(uintptr_t)hp, 4);
    if (log) rt_log("[HLE_INFO] hidbus: Finalize(handle.raw=%#x)", handle);
    uint64_t r = rt_original(c);
    if (log) rt_log("[HLE_INFO] hidbus: Finalize -> result=%#x", (uint32_t)r);
}

HOST_OBSERVER("_ZN2nn6hidbus12GetBusHandleEPNS0_9BusHandleERKjNS0_7BusTypeE", obs_hidbus_get_bus_handle);
HOST_OBSERVER("_ZN2nn6hidbus10InitializeERKNS0_9BusHandleE", obs_hidbus_initialize);
HOST_OBSERVER("_ZN2nn6hidbus8FinalizeERKNS0_9BusHandleE", obs_hidbus_finalize);

// ---- 《健身环大冒险》适配：f_700010d1c0（控制器状态分发）入口观察 ----
//
// 为什么这里不能用 HOST_OBSERVER：HOST_OBSERVER 由装载器按**导入符号名**绑定
// JUMP_SLOT（loader.c 的 resolve()），而 f_700010d1c0 是主模块内部函数，没有动态
// 符号也没有导入槽。这里使用 dispatch.c 新增的 rt_dispatch_hook：在 hostfn_seal()
// 之后把扁平派发表中该函数起点的 32 位宿主偏移替换成观察者。观察者读取三个字段后
// 原样调用被替换掉的原函数，游戏行为不变。
//
// 观察范围（重要）：只覆盖经 rt_dispatch 的**间接**入口（虚表/函数指针/BLR）。
// 生成代码里同族的直接尾调用（例如 f_700010bbf0 结尾的
//   musttail return f_700010d1c0(c);
// ）在编译期已直接链接宿主函数，不经过派发表，运行期无法拦截——这是静态重编译的
// 固有限制。因此额外把三个已知“改完标志后直接尾调 d1c0”的同族入口一起挂上，
// 它们若是控制器管理器的虚方法，就会先经过这里；x0 仍是同一个 this，日志里的
// 三个字段与 d1c0 入口一致（0x180 的前置位修改不影响我们要看的字段）：
//   f_700010bbf0  清 this+0x180 bit3 后进 d1c0
//   f_700010bd40  纯尾调 d1c0
//   f_700010c490  纯尾调 d1c0
//
// 《健身环大冒险》适配（2026-12-01，IDA 手工反汇编结论）：d1c0 的“阶段 → 回调”表里，
// 阶段 1/2/5 只对应 GetBusHandle / Initialize / Finalize 三个总线管理动作；真正开始
// Ring-Con 轮询的是默认阶段的 f_700010d7e0（内部调用 nn::hidbus 的
// EnableExternalDevice(true, 0x20) + EnableJoyPollingReceiveMode，输入命令
// 0x00020101），读取轮询样本的是子模式 2 的 f_700010d4e0。把这两个回调也挂上观察器：
//   - 日志出现 d7e0：游戏已经发出“开始轮询”，Ring-Con 检测链路已启动；
//   - 日志出现 d4e0：游戏正在读 Ring-Con 力值（标题“挤压开始”必须有这一步）；
//   - 两者都没有：门控在更早的游戏状态机（阶段 4 之前），与 runtime HLE 返回值无关。
// 注意 sub_710010C930 是“直接尾调 d1c0”的同族入口，不经过派发表，观察不到；
// 它只在 this+0x10 == 4 且 this+0x184 == 1 时才把子模式切到 2（进入 d4e0 轮询）。
#define RT_MAIN_CONTROLLER_DISPATCH 0x700010d1c0ull
#define RT_MAIN_CONTROLLER_THUNK_BBF0 0x700010bbf0ull
#define RT_MAIN_CONTROLLER_THUNK_BD40 0x700010bd40ull
#define RT_MAIN_CONTROLLER_THUNK_C490 0x700010c490ull
#define RT_MAIN_CONTROLLER_POLL_START 0x700010d7e0ull
#define RT_MAIN_CONTROLLER_POLL_READ 0x700010d4e0ull

static GuestFn g_controller_hook_orig[6];   // 与 g_controller_hook_addr 一一对应
static uint64_t g_controller_hook_addr[6];
static int g_controller_hook_count;
static volatile int32_t g_controller_dispatch_logs;

// 读取 d1c0 关心的控制器对象（与 f_700010d1c0 开头的取链完全一致）：
//   g      = *(u64*)(0x700227c000 + 0xdc8)
//   owner  = *(u64*)g
//   C      = *(u64*)(owner + 0x38)
//   handle = *(i32*)(C + 0xa34)   // hidbus 订阅槽：-1 = 尚未注册（d1c0 用 f_700129c9c0 分配）
// 任意一级指针不可读都返回 -1，避免探针在坏状态下二次崩溃。
static int32_t hid_controller_dispatch_handle(void) {
    uint64_t g = 0, owner = 0, ctl = 0;
    const uint64_t slot = 0x700227c000ull + 0xdc8ull;
    if (!plat_mem_readable(slot, 8)) return -1;
    memcpy(&g, (const void *)(uintptr_t)slot, 8);
    if (!g || !plat_mem_readable(g, 8)) return -1;
    memcpy(&owner, (const void *)(uintptr_t)g, 8);
    if (!owner || !plat_mem_readable(owner + 0x38, 8)) return -1;
    memcpy(&ctl, (const void *)(uintptr_t)(owner + 0x38), 8);
    if (!ctl || !plat_mem_readable(ctl + 0xa34, 4)) return -1;
    int32_t handle = -1;
    memcpy(&handle, (const void *)(uintptr_t)(ctl + 0xa34), 4);
    return handle;
}

// 四个入口共用的观察者。rt_dispatch 进入时 c->pc 就是本次的客机函数起点，
// 用它找回对应的原函数；参数仍在 c->x[0..7]，直接转调原实现。
// 只在前 8 次打印，避免控制器状态机频繁重入时刷屏。
static void obs_main_controller_dispatch(Cpu *c) {
    GuestFn orig = NULL;
    for (int i = 0; i < g_controller_hook_count; i++)
        if (g_controller_hook_addr[i] == c->pc) {
            orig = g_controller_hook_orig[i];
            break;
        }
    if (!orig) {
        char d[160];
        rt_fatal("hid: controller observer entered at unexpected pc %s", rt_guest_name(c->pc, d, sizeof d));
    }
    if (plat_xadd32(&g_controller_dispatch_logs, 1) < 8) {
        uint64_t thisp = arg_x(c, 0);
        uint32_t phase = 0, mode = 0;
        if (thisp && plat_mem_readable(thisp + 0x10, 4))
            memcpy(&phase, (const void *)(uintptr_t)(thisp + 0x10), 4);
        if (thisp && plat_mem_readable(thisp + 0x184, 4))
            memcpy(&mode, (const void *)(uintptr_t)(thisp + 0x184), 4);
        rt_log("[HLE_INFO] hid: controller dispatch/callback: this+0x10=%u this+0x184=%u C+0xa34=%d",
               phase, mode, (int)hid_controller_dispatch_handle());
    }
    orig(c);
}

// 在 hostfn_seal()（rt_dispatch_init 完成）之后、guest 线程启动之前调用一次（boot.c）。
void hid_observe_controller_dispatch(void) {
    static const struct { uint64_t addr; const char *name; } targets[] = {
        {RT_MAIN_CONTROLLER_DISPATCH, "f_700010d1c0"},
        {RT_MAIN_CONTROLLER_THUNK_BBF0, "f_700010bbf0"},
        {RT_MAIN_CONTROLLER_THUNK_BD40, "f_700010bd40"},
        {RT_MAIN_CONTROLLER_THUNK_C490, "f_700010c490"},
        {RT_MAIN_CONTROLLER_POLL_START, "f_700010d7e0 (poll start)"},
        {RT_MAIN_CONTROLLER_POLL_READ, "f_700010d4e0 (poll read)"},
    };
    for (int i = 0; i < (int)(sizeof targets / sizeof targets[0]); i++) {
        GuestFn old = rt_dispatch_hook(targets[i].addr, obs_main_controller_dispatch);
        if (!old) {
            rt_log("[HLE_WARN] hid: cannot hook %s: no dispatch slot at %#llx; observer skipped", targets[i].name,
                   (unsigned long long)targets[i].addr);
            continue;
        }
        g_controller_hook_addr[g_controller_hook_count] = targets[i].addr;
        g_controller_hook_orig[g_controller_hook_count] = old;
        g_controller_hook_count++;
        rt_log("[HLE_INFO] hid: controller dispatch observer installed at %s (%#llx)", targets[i].name,
               (unsigned long long)targets[i].addr);
    }
    rt_log("[HLE_INFO] hid: controller state observer ready: %d entry(s), first 8 indirect entries logged "
           "(direct tail-calls inside main do not pass through rt_dispatch)",
           g_controller_hook_count);
}

// 《健身环大冒险》适配：颜色 getter 的宿主实现，挂在 sdk 模块 GOT 0x11E4348 上。
// 崩溃链（已用生成代码核对）：
//   sdk+0x355e60  nn::hid::GetNpadControllerColor(out, id) 校验 NpadId 后，通过
//   f_7003137ea0 -> GOT+0x348 调用低层 getter；低层 getter 读 HID 共享内存，若对应
//   Npad 未连接（或 SDK 刚刚把客户端映射清零/颜色属性重置成 NoController），返回
//   0x58cca（HID 模块 ResultNpadNotConnected，描述 710）。包装层只接受 0、0x4b8ca、
//   0x4b6ca，于是 sdk+0x355f1c 触发 NN_ABORT。
// 宿主实现直接写出颜色并返回 ResultSuccess：
//   x0 = NpadControllerColor* 输出（NpadColor body{r,g,b,a} + NpadColor button{r,g,b,a}）
//   x1 = const NpadIdType*（u32*）
//   返回 w0 = Result（0 = 成功）
static void ov_sdk_hid_color_get(Cpu *c) {
    uint8_t *out = (uint8_t *)arg_p(c, 0);
    const uint32_t *idp = (const uint32_t *)arg_p(c, 1);
    uint32_t id = 0xffffffffu;
    if (idp) memcpy(&id, idp, sizeof id);

    // 《健身环大冒险》适配：控制器管理器白盒探针（见文件上方的说明）。
    // 第一次调用时扫描 main 里的 hidbus 虚表槽；前 8 次调用打印 Guest 帧链，
    // 用来定位“调完 GetNpadControllerColor 之后没有继续调 hidbus::GetBusHandle”的函数。
    hid_probe_controller_query(c);

    // 先修复共享内存（style_tag + 颜色）：即使还有别的 SDK 代码走真实 getter，
    // 它们看到的也是“已连接、颜色有效”的状态，不会再返回 0x58cca。
    hid_repair_npad_state("SDK GetNpadControllerColor");

    // Ring-Con 拆分下 id=0 是右手 Joy-Con（Ring-Con）：单色接口必须返回电光红；
    // id=1（JoyDual 左半）、Handheld、默认 Dual 仍返回左手电光蓝。
    // 颜色按 NpadColor{r,g,b,a} 写。
    int right = hid_npad_split_active() && id == HID_NPAD_ID_PLAYER1;
    static const uint8_t left_pair[8] = {0x1E, 0x90, 0xFF, 0xFF, 0x00, 0x00, 0x00, 0xFF};
    static const uint8_t right_pair[8] = {0xFF, 0x3C, 0x28, 0xFF, 0x00, 0x00, 0x00, 0xFF};
    if (out) memcpy(out, right ? right_pair : left_pair, sizeof left_pair);
    static volatile int32_t calls;
    if (plat_xadd32(&calls, 1) < 8)
        rt_log("[HLE_INFO] hid: SDK detail GetNpadControllerColor(id=%#x) -> %s Joy-Con body, black buttons "
               "(ResultSuccess)", id, right ? "right red" : "left blue");
    ret_x(c, 0);
}

// 《健身环大冒险》适配：左右双色变体的宿主实现，挂在 sdk 模块 GOT 0x11E4350 上
// （调用者 sdk+0x355f20；NpadIdType 在第 3 个参数）。左手蓝/黑，右手红/黑。
static void ov_sdk_hid_color_get2(Cpu *c) {
    uint8_t *left = (uint8_t *)arg_p(c, 0), *right = (uint8_t *)arg_p(c, 1);
    const uint32_t *idp = (const uint32_t *)arg_p(c, 2);
    uint32_t id = 0xffffffffu;
    if (idp) memcpy(&id, idp, sizeof id);
    hid_repair_npad_state("SDK Npad color pair");
    static const uint8_t l[8] = {0x1E, 0x90, 0xFF, 0xFF, 0x00, 0x00, 0x00, 0xFF};   // 左：蓝色机身 + 黑色按键
    static const uint8_t r[8] = {0xFF, 0x3C, 0x28, 0xFF, 0x00, 0x00, 0x00, 0xFF};   // 右：红色机身 + 黑色按键
    if (left) memcpy(left, l, sizeof l);
    if (right) memcpy(right, r, sizeof r);
    static volatile int32_t calls;
    if (plat_xadd32(&calls, 1) < 8)
        rt_log("[HLE_INFO] hid: SDK detail Npad color pair(id=%#x) -> left blue / right red, black buttons "
               "(ResultSuccess)", id);
    ret_x(c, 0);
}

// 《健身环大冒险》适配：在 ldr_load 之后、hostfn_seal 之前调用。
// 替换 sdk 模块里三个 HID 低层 getter 的 GOT 槽（style 与颜色），不碰其它 HID API：
// 这样既保留 SDK 的共享内存访问器，又绕过它把“未连接/颜色未就绪”当成 0x58cca 的断言。
void hid_patch_sdk_style_get(void) {
    // 《健身环大冒险》适配：不能使用 MOD_SDK_BASE / MOD_SDK_SIZE。
    // 发布版 libxc3rt.a 编译时用的是 tools/runtime-layout/layout.h，那里只有
    // MOD_MAIN_BASE 和 MOD_COUNT（见该文件顶部注释）；sdk 的具体基址/大小只有在
    // 安装时由 recomp 生成的 gen/layout.h 才有。这里与 runtime/boot.c 的做法一致：
    // 在 ldr_load 之后遍历 ldr_module()，按模块名找到 "sdk"，再计算 GOT 绝对地址。
    const RtLoaded *sdk = NULL;
    for (int i = 0; i < ldr_count(); i++) {
        const RtLoaded *m = ldr_module(i);
        if (m && m->name && !strcmp(m->name, "sdk")) {
            sdk = m;
            break;
        }
    }
    // 《健身环大冒险》适配：装载（含重定位）完成后立即扫描一次 main 里的 hidbus 虚表槽。
    // 不依赖游戏是否走到 GetNpadControllerColor：即使颜色查询被 ov_input.c 的
    // HOST_OVERRIDE 截走（它不会再进 sdk 包装层），虚表槽也一定能在启动日志里出现。
    // hid_scan_controller_vtables 内部有一次性保护，颜色探针再次调用也不会重复扫描。
    hid_scan_controller_vtables();
    if (!sdk) {
        rt_log("[HLE_WARN] hid: sdk module is not loaded; HID getter GOT slots not patched");
        return;
    }

    // 《健身环大冒险》适配：需要替换的 sdk GOT 槽表。
    //   what      —— 日志里使用的接口名；
    //   host_name —— hostfn_register 登记的名字（崩溃报告/调用统计里能看到）。
    static const struct {
        uint64_t off;
        GuestFn fn;
        const char *what;
        const char *host_name;
    } patches[] = {
        {HID_SDK_JOY_ASSIGN_GOT_OFF, ov_sdk_hid_joy_assignment_get, "GetNpadJoyAssignment",
         "<hid SDK detail GetNpadJoyAssignment>"},
        {HID_SDK_COLOR_GOT_OFF, ov_sdk_hid_color_get, "GetNpadControllerColor",
         "<hid SDK detail GetNpadControllerColor>"},
        {HID_SDK_COLOR_PAIR_GOT_OFF, ov_sdk_hid_color_get2, "Npad color pair",
         "<hid SDK detail Npad color pair>"},
    };
    for (int i = 0; i < (int)(sizeof patches / sizeof patches[0]); i++) {
        uint64_t slot = sdk->base + patches[i].off;
        if (slot + sizeof(uint64_t) > sdk->base + sdk->size) {
            rt_log("[HLE_WARN] hid: SDK %s GOT slot %#llx is outside the sdk module (%#llx+%#llx); not patched",
                   patches[i].what, (unsigned long long)slot, (unsigned long long)sdk->base,
                   (unsigned long long)sdk->size);
            continue;
        }
        if (!plat_mem_readable(slot, sizeof(uint64_t))) {
            rt_log("[HLE_WARN] hid: SDK %s GOT slot %#llx is not readable; not patched", patches[i].what,
                   (unsigned long long)slot);
            continue;
        }

        uint64_t fn = hostfn_register(patches[i].host_name, patches[i].fn);
        uint64_t old = 0;
        memcpy(&old, (const void *)(uintptr_t)slot, sizeof old);

        // loader 在 ldr_load 末尾把 text+rodata 设成只读；绝大多数情况下 GOT 在可写 data 段，
        // 但不同版本 NSO 的段布局可能把 GOT 页放进只读区。写之前做一次保护状态检查：
        // 只读页临时改成 RW，写完立刻恢复，避免在只读页上 memcpy 触发访问异常。
        uint64_t page = slot & ~0xfffull, end = 0;
        int st = plat_mem_state(page, page + 0x1000, &end);
        if (st != PLAT_PROT_RW && st != PLAT_PROT_READ) {
            rt_log("[HLE_WARN] hid: SDK GOT page %#llx is not committed (state %d); %s not patched",
                   (unsigned long long)page, st, patches[i].what);
            continue;
        }
        if (st == PLAT_PROT_READ && !plat_mem_protect(page, 0x1000, PLAT_PROT_RW)) {
            rt_log("[HLE_WARN] hid: cannot make SDK GOT page %#llx writable; %s not patched",
                   (unsigned long long)page, patches[i].what);
            continue;
        }
        memcpy((void *)(uintptr_t)slot, &fn, sizeof fn);
        if (st == PLAT_PROT_READ) plat_mem_protect(page, 0x1000, PLAT_PROT_READ);

        char desc[160];
        rt_log("[HLE_INFO] hid: patched SDK %s getter at %#llx (was %s) -> host getter", patches[i].what,
               (unsigned long long)slot, ldr_describe(old, desc, (int)sizeof desc));
    }
}

// 诊断用：异常发生时打印当前视图里的 Npad 状态，判断 SDK 是否把共享内存清零。
// ov_diag.c 在 NN_ABORT 路径调用；正常游戏流程不会调用。
void hid_debug_dump_state(const char *why) {
    // 诊断路径故意不加 g_lock：NN_ABORT 可能发生在任何线程、任何持锁时刻，
    // 在致命路径上等锁会死锁。这里只做一次 best-effort 读取，值可能撕裂但足够判断 0/非 0。
    uint8_t *p = g_hid.shared;
    int mapped = g_hid.shared_mapped;
    if (!p) {
        rt_log("[HLE_INFO] hid state (%s): shared memory not allocated", why);
        return;
    }
    if (!plat_mem_readable((uint64_t)(uintptr_t)p + HID_NPAD_BASE, 10ull * HID_NPAD_ENTRY)) {
        rt_log("[HLE_INFO] hid state (%s): shared memory view %p is no longer readable", why, (void *)p);
        return;
    }
    uint32_t p1_style = hid_peek32(p, HID_NPAD_BASE + HID_NPAD_ID_PLAYER1 * HID_NPAD_ENTRY);
    uint32_t p2_style = hid_peek32(p, HID_NPAD_BASE + HID_NPAD_ID_PLAYER2 * HID_NPAD_ENTRY);
    uint32_t p1_assign = hid_peek32(p, HID_NPAD_BASE + HID_NPAD_ID_PLAYER1 * HID_NPAD_ENTRY + 0x04);
    uint32_t p2_assign = hid_peek32(p, HID_NPAD_BASE + HID_NPAD_ID_PLAYER2 * HID_NPAD_ENTRY + 0x04);
    uint32_t hh_style = hid_peek32(p, HID_NPAD_BASE + HID_NPAD_ID_HANDHELD * HID_NPAD_ENTRY);
    // JoyDual Lifo 的当前样本：Lifo 头 0x20 + AtomicStorage 0x8 + NPadGenericState.connection_status 0x20。
    uint32_t conn = hid_peek32(p, HID_NPAD_BASE + HID_NPAD_JOY_DUAL_LIFO + 0x48);
    uint64_t sampling = hid_peek64(p, HID_NPAD_BASE + HID_NPAD_JOY_DUAL_LIFO + 0x28);
    // 《健身环大冒险》适配：颜色属性也打印出来。颜色 getter 在属性 != Ok(0) 时同样会
    // 返回 0x58cca；崩溃日志里能直接看出是“共享内存被 SDK 重置”还是别的原因。
    uint32_t fk_attr = hid_peek32(p, HID_NPAD_BASE + HID_NPAD_COLOR_FULLKEY_ATTR);
    uint32_t jc_attr = hid_peek32(p, HID_NPAD_BASE + HID_NPAD_COLOR_JOYCON_ATTR);
    uint32_t left_body = hid_peek_color(p, HID_NPAD_BASE + HID_NPAD_COLOR_JOYCON_LEFT_BODY);
    uint32_t right_body = hid_peek_color(p, HID_NPAD_BASE + HID_NPAD_COLOR_JOYCON_RIGHT_BODY);
    rt_log("[HLE_INFO] hid state (%s): view=%s P1.style_tag=%#x P2.style_tag=%#x Handheld.style_tag=%#x "
           "P1/P2.assignment=%u/%u Player1.joy_dual.connection=%#x sampling=%llu fullkey_color.attribute=%#x "
           "joycon_color.attribute=%#x left.body=%#08x right.body=%#08x",
           why, mapped ? "client mapping" : "kernel buffer", p1_style, p2_style, hh_style, p1_assign, p2_assign,
           conn, (unsigned long long)sampling, fk_attr, jc_attr, left_body, right_body);
}

// 一次性日志：某些激活命令会被反复调用，只打印第一次。
static void hid_log_once_msg(volatile int32_t *flag, const char *msg) {
    if (!plat_xchg32(flag, 1)) rt_log("%s", msg);
}
static void hid_log_once_value(volatile int32_t *flag, const char *fmt, uint32_t v) {
    if (!plat_xchg32(flag, 1)) rt_log(fmt, v);
}

// OutCopyHandle<KReadableEvent>：创建一个可读事件，先 signal 一次，保证客户端第一次 Wait 立即返回。
// 返回的是 copy handle（rs->copy）；服务侧的可写句柄随即关闭，事件对象由客户端的可读句柄持有。
// 只适用于“之后不需要再通知”的事件（例如 AcquireXpadIdEventHandle）。
static void hid_return_event(IpcResponse *rs, const char *what) {
    uint32_t hw = kern_event_new();
    kern_event_signal(hw);
    uint32_t hr = kern_event_readable(hw);
    kern_handle_close(hw);
    rs->copy[rs->ncopy++] = hr;
    rt_log("[HLE_INFO] hid: %s -> event handle=%#x (signaled once)", what, hr);
}

// 《健身环大冒险》适配：AcquireNpadStyleSetUpdateEventHandle 专用。
//
// 与 hid_return_event 的区别：服务端必须**保留可写句柄**。Switch 的 nn::hid
// 客户端在 SetNpadJoyAssignmentModeSingle/Dual 之后等待这个事件确认新样式；
// 如果服务端创建完就关闭可写句柄，事件永远停在初始的 signalled 状态、之后再也
// 无法被唤醒，客户端会判定拆分超时并回滚，形成日志里的 SetSingle/SetDual 乒乓。
// 这里把可写句柄存进 g_style_event[]，模式切换时由 hid_signal_style_update()
// 逐个 kern_event_signal。初始仍 signal 一次，客户端第一次 Wait 不会阻塞。
static void hid_return_style_event(IpcResponse *rs) {
    uint32_t hw = kern_event_new();
    kern_event_signal(hw);
    uint32_t hr = kern_event_readable(hw);

    uint32_t old = 0;
    unsigned slots;
    plat_mutex_lock(&g_lock);
    if (g_style_event_n >= HID_STYLE_EVENT_MAX) {
        old = g_style_event[0];
        memmove(g_style_event, g_style_event + 1, (HID_STYLE_EVENT_MAX - 1) * sizeof g_style_event[0]);
        g_style_event_n = HID_STYLE_EVENT_MAX - 1;
    }
    g_style_event[g_style_event_n++] = hw;
    slots = g_style_event_n;
    plat_mutex_unlock(&g_lock);
    // 只关闭服务端的旧可写句柄；客户端仍持有的可读句柄引用着同一个 Event，
    // refs 不会归零，因此关闭旧句柄不会让客户端的句柄失效。
    if (old) kern_handle_close(old);

    rs->copy[rs->ncopy++] = hr;
    static volatile int32_t logs;
    if (plat_xadd32(&logs, 1) <= 8)
        rt_log("[HLE_INFO] hid: AcquireNpadStyleSetUpdateEventHandle -> read handle=%#x "
               "(writable kept; %u slot(s); mode changes will signal it)", hr, slots);
}

// OutCopyHandle<KSharedMemory>：返回一个 KERN_TMEM 包装对象，addr 指向真正的 HID 共享内存。
// 客户端会拿这个 handle 调用 svcMapSharedMemory（0x13）或 svcMapTransferMemory（0x51）。
static void hid_return_shmem(IpcResponse *rs) {
    uint8_t *p = hid_shared();
    IpcTransferMemory *t = calloc(1, sizeof *t);
    if (!t) rt_fatal("hid: shared memory handle allocation");
    t->addr = (uint64_t)(uintptr_t)p;
    t->size = HID_SHARED_SIZE;
    t->perm = HID_PERM_RW;
    // 客户端 svcMapSharedMemory/MapTransferMemory 完成后，ipc.c 会调用这个回调，
    // 把 g_hid.shared 切到客户端副本；否则 SDK 后续读写的是另一份内存。
    t->on_map = hid_on_mapped;
    uint32_t h = kern_handle_new(KERN_TMEM, t);
    rs->copy[rs->ncopy++] = h;
    rt_log("[HLE_INFO] hid: GetSharedMemoryHandle -> copy handle=%#x (%#llx+%#x)",
           h, (unsigned long long)t->addr, HID_SHARED_SIZE);
}

// IAppletResource：只有 cmd 0 = GetSharedMemoryHandle。
static void hid_applet_handler(IpcSession *s, const IpcRequest *rq, IpcResponse *rs) {
    (void)s;
    switch (rq->cmd) {
    case 0:
        hid_return_shmem(rs);
        return;
    default:
        rt_log("[HLE_WARN] hid: IAppletResource unimplemented cmd=%u (type %u, data %u bytes); "
               "returning ResultSuccess", rq->cmd, rq->type, rq->data_size);
        return;
    }
}

// CreateActiveVibrationDeviceList 等返回的辅助接口。游戏若调用，给一个成功的空会话即可。
static void hid_dummy_handler(IpcSession *s, const IpcRequest *rq, IpcResponse *rs) {
    (void)s;
    (void)rs;
    rt_log("[HLE_WARN] hid: dummy sub-session unimplemented cmd=%u; returning ResultSuccess", rq->cmd);
}

// IHidServer。所有没有输出参数的命令直接返回 0（rs 已在 dispatch 中清零）。
void hid_server_handler(IpcSession *s, const IpcRequest *rq, IpcResponse *rs) {
    (void)s;
    // SDK 可能在 nn::hid::Initialize 里把客户端映射的共享内存整体清零；每处理一条 hid 命令
    // 前检查一次 Player1 style_tag，被清零就恢复 JoyDual 连接状态（日志会说明是哪条命令发现的）。
    hid_repair_npad_state("hid command");
    // 每条激活命令只打印一次，避免游戏每帧重复调用时刷屏。
    static volatile int32_t log_debug_pad, log_touch, log_mouse, log_keyboard, log_ids, log_npad, log_style,
        log_assign_default, log_npad_props, log_npad_btn_props, log_npad_battery;
    switch (rq->cmd) {
    case 0: {   // CreateAppletResource(aruid) -> OutInterface<IAppletResource>
        uint32_t h = ipc_session_new("IAppletResource", hid_applet_handler, NULL, NULL);
        rs->move[rs->nmove++] = h;
        rt_log("[HLE_INFO] hid: CreateAppletResource -> IAppletResource handle=%#x", h);
        return;
    }
    case 1:   // ActivateDebugPad(aruid)
        hid_log_once_msg(&log_debug_pad, "[HLE_INFO] hid: ActivateDebugPad -> 0");
        return;
    case 11:   // ActivateTouchScreen
        hid_log_once_msg(&log_touch, "[HLE_INFO] hid: ActivateTouchScreen -> 0");
        return;
    case 21:   // ActivateMouse
        hid_log_once_msg(&log_mouse, "[HLE_INFO] hid: ActivateMouse -> 0");
        return;
    case 31:   // ActivateKeyboard
        hid_log_once_msg(&log_keyboard, "[HLE_INFO] hid: ActivateKeyboard -> 0");
        return;
    case 40:   // AcquireXpadIdEventHandle：官方 10.0.0+ 已存根，但给出合法事件更稳。
        hid_return_event(rs, "AcquireXpadIdEventHandle");
        return;
    case 41:   // ReleaseXpadIdEventHandle
    case 51:   // ActivateXpad
    case 56:   // ActivateJoyXpad
        return;
    case 55: {   // GetXpadIds：官方已硬编码为 0 个基础手柄
        uint64_t count = 0;
        IPC_OUT(rs, count);
        return;
    }
    case 58: case 62: case 65:   // GetJoyXpadLifoHandle / GetSixAxisSensorLifoHandle：官方返回空句柄
        rs->copy[rs->ncopy++] = 0;
        return;
    case 59: {   // GetJoyXpadIds：官方已硬编码为 0
        int64_t count = 0;
        IPC_OUT(rs, count);
        return;
    }
    case 60: case 61:   // Activate/DeactivateSixAxisSensor
    case 63: case 64:   // Activate/DeactivateJoySixAxisSensor
    case 66: case 67:   // Start/StopSixAxisSensor
    case 91:   // ActivateGesture
        return;
    // 《健身环大冒险》适配：Npad 系统属性 / 按键属性 / 电量。
    // 这三个命令在日志里被游戏反复调用（第 343-344、488-493 行），旧实现落到 default
    // 分支：返回 ResultSuccess 但输出保持全零。全零意味着“没有竖直握持、没有 +/- 键、
    // 电量 Empty”，连接健身环的界面可能因此认为手柄不可用。这里返回与 HID 共享内存
    // （hid_fill_active_pad 写入的 0xE800 / Full）一致的值。
    //   79 GetNpadSystemProperties       -> Out<s64>：bit11 is_vertical、bit13 use_plus、
    //      bit14 use_minus、bit15 use_directional_buttons = 0xE800。
    //   80 GetNpadSystemButtonProperties -> Out<u32>：没有额外按键限制，0。
    //   81 GetNpadBatteryLevel           -> Out<u32>：Full(4)。
    case 79: {
        int64_t props = (int64_t)HID_NPAD_SYSTEM_PROPERTIES_VERTICAL;
        IPC_OUT(rs, props);
        hid_log_once_value(&log_npad_props, "[HLE_INFO] hid: GetNpadSystemProperties -> %#x (vertical, +/-)",
                           (uint32_t)props);
        return;
    }
    case 80: {
        uint32_t props = 0;
        IPC_OUT(rs, props);
        hid_log_once_value(&log_npad_btn_props, "[HLE_INFO] hid: GetNpadSystemButtonProperties -> %#x", props);
        return;
    }
    case 81: {
        uint32_t level = HID_BATTERY_FULL;
        IPC_OUT(rs, level);
        hid_log_once_value(&log_npad_battery, "[HLE_INFO] hid: GetNpadBatteryLevel -> %u (Full)", level);
        return;
    }
    case 82: {   // IsSixAxisSensorAtRest -> Out<bool>；游戏用它判断体感是否静止
        // 《健身环大冒险》适配：这是每帧都会调用的可选查询。之前落到 default 分支，
        // 每秒打印大量 [HLE_WARN] hid: unimplemented cmd=82。这里静默返回“静止=true/未在动”
        // 的合法 bool，并只打印一次 [HLE_INFO]，避免刷屏。
        uint8_t at_rest = 1;
        IPC_OUT(rs, at_rest);
        static volatile int32_t logged;
        if (!plat_xchg32(&logged, 1))
            rt_log("[HLE_INFO] hid: cmd=82 IsSixAxisSensorAtRest -> true (stubbed, logged once)");
        return;
    }
    case 100: {   // SetSupportedNpadStyleSet(aruid, NpadStyleSet)
        // TIPC/CMIF 输入布局：aruid(u64) 在 data+0，style(u32) 在 data+8（yuzu 的参数顺序）。
        uint32_t style = HID_STYLE_JOY_DUAL;
        if (rq->data_size >= 12) memcpy(&style, rq->data + 8, sizeof style);
        if (style) {
            plat_mutex_lock(&g_lock);
            g_hid.style_set = style;
            plat_mutex_unlock(&g_lock);
        }
        hid_log_once_value(&log_style, "[HLE_INFO] hid: SetSupportedNpadStyleSet %#x -> 0", style);
        return;
    }
    case 101: {   // GetSupportedNpadStyleSet -> Out<NpadStyleSet>
        plat_mutex_lock_shared(&g_lock);
        uint32_t style = g_hid.style_set;
        plat_mutex_unlock_shared(&g_lock);
        IPC_OUT(rs, style);
        return;
    }
    case 102:   // SetSupportedNpadIdType(aruid, id list)：单手柄，直接接受。
        hid_log_once_msg(&log_ids, "[HLE_INFO] hid: SetSupportedNpadIdType -> 0");
        return;
    case 103:   // ActivateNpad(aruid)
    case 109:   // ActivateNpadWithRevision
        hid_log_once_msg(&log_npad, "[HLE_INFO] hid: ActivateNpad -> 0");
        return;
    case 104:   // DeactivateNpad
        return;
    case 105: {   // GetNpadStyleSet(aruid) -> Out<NpadStyleSet>（部分 SDK 版本存在）
        plat_mutex_lock_shared(&g_lock);
        uint32_t style = g_hid.style_set;
        plat_mutex_unlock_shared(&g_lock);
        IPC_OUT(rs, style);
        return;
    }
    case 106:   // AcquireNpadStyleSetUpdateEventHandle -> OutCopyHandle<KReadableEvent>
        // 必须保留可写句柄：SetNpadJoyAssignmentModeSingle/Dual 之后用它 signal，
        // 否则 nn::hid 客户端等不到样式变更事件，会回滚成 SetDual 乒乓。
        hid_return_style_event(rs);
        return;
    case 107:   // DisconnectNpad
        return;
    case 108: {   // GetPlayerLedPattern(npad_id) -> Out<LedPattern>（u64）
        uint64_t led = 1;   // Player1：第 1 颗 LED 常亮（LedPattern{1,0,0,0}）
        IPC_OUT(rs, led);
        return;
    }
    case 120:   // SetNpadJoyHoldType
        return;
    case 121: {   // GetNpadJoyHoldType -> Out<NpadJoyHoldType>（u64，Vertical = 0）
        uint64_t hold = 0;
        IPC_OUT(rs, hold);
        return;
    }
    // 《健身环大冒险》适配：Joy-Con 分配模式（连接健身环的门控之一，详见
    // hid_set_joy_single / ov_sdk_hid_joy_assignment_get 的说明）。
    // 游戏每帧设置并轮询，期望的稳定组合是 {Player1=Single, Player2=Dual}。
    //   122 SetNpadJoyAssignmentModeSingleByDefault：真实实现对 Joy-Con 只把
    //       assignment 字段设为 Single，不拆分；本作没有调用，保持只记录。
    //   123 SetNpadJoyAssignmentModeSingle(id, aruid, device_type)：
    //       In 参数按声明顺序序列化：u32 id @0、u64 aruid @8、s64 device_type @16。
    //       本作固定 id=0、device_type=Right(1)：
    //         Player1 = 右手 JoyRight(0x10) 单手柄（Ring-Con）；
    //         Player2 = JoyDual(0x4) 左半（左手/腿部固定带）。
    //   124 SetNpadJoyAssignmentModeDual(id, aruid)：只把该 id 恢复为 Dual。
    //       本作对 id=1 调用；Player1 仍是右手单柄，Player2 保持 JoyDual 左半。
    //   125 MergeSingleJoyAsDualJoy：把两个单手柄合并回默认 JoyDual 对。
    case 122:
        if (!plat_xchg32(&log_assign_default, 1))
            rt_log("[HLE_INFO] hid: SetNpadJoyAssignmentModeSingleByDefault (Joy-Con keeps its mode)");
        return;
    case 123: {
        uint32_t id = HID_NPAD_ID_PLAYER1;
        uint32_t devtype = 1;   // NpadJoyDeviceType::Right（Ring-Con 所在右手柄）
        if (rq->data_size >= 4) memcpy(&id, rq->data, 4);
        if (rq->data_size >= 24) {
            // 只把非零值归一成 Right；若 SDK 版本把 aruid 放在 +16，也不会
            // 把 Right 误判成 Left（本作实际只用 Right）。
            int64_t t = 0;
            memcpy(&t, rq->data + 16, sizeof t);
            devtype = t != 0;
        }
        hid_set_joy_single(id, devtype, "SetNpadJoyAssignmentModeSingle");
        return;
    }
    case 124: {
        uint32_t id = HID_NPAD_ID_PLAYER1;
        if (rq->data_size >= 4) memcpy(&id, rq->data, 4);
        hid_set_joy_dual(id, "SetNpadJoyAssignmentModeDual");
        return;
    }
    case 125:
        hid_set_joy_dual(HID_NPAD_ID_PLAYER1, "MergeSingleJoyAsDualJoy");
        return;
    case 126: case 127: case 128:             // LrAssignment / HandheldActivation
    case 130: case 132: case 134: case 135: case 136:
        return;
    case 129: {   // GetNpadHandheldActivationMode -> Out<NpadHandheldActivationMode>（u64）
        uint64_t mode = 0;   // Dual
        IPC_OUT(rs, mode);
        return;
    }
    case 131: {   // IsUnintendedHomeButtonInputProtectionEnabled -> Out<bool>
        uint8_t enabled = 0;
        IPC_OUT(rs, enabled);
        return;
    }
    case 133: {   // SetNpadJoyAssignmentModeSingleWithDestination：Out<bool> + Out<NpadIdType>
        uint8_t out[8] = {0};
        ipc_out(rs, out, sizeof out);
        return;
    }
    case 200: {   // GetVibrationDeviceInfo(handle) -> Out<VibrationDeviceInfo>{u32 type, u32 position}
        uint32_t handle = 0;
        if (rq->data_size >= 4) memcpy(&handle, rq->data, sizeof handle);
        uint32_t pos = ((handle >> 16) & 0xff) + 1;
        if (pos < 1 || pos > 2) pos = 1;
        uint32_t out[2] = {1, pos};   // type 1 = linear resonant actuator，position 1/2 = 左/右
        ipc_out(rs, out, sizeof out);
        return;
    }
    case 201:   // SendVibrationValue：现有 ov_input.c 的高层振动已接宿主电机，这里只确认成功。
    case 206:   // SendVibrationValues
        return;
    case 202: {   // GetActualVibrationValue -> Out<VibrationValue>
        float v[4] = {0.0f, 160.0f, 0.0f, 320.0f};   // 中性值，与 nn::hid 默认值一致
        ipc_out(rs, v, sizeof v);
        return;
    }
    case 203: {   // CreateActiveVibrationDeviceList -> OutInterface<IActiveVibrationDeviceList>
        uint32_t h = ipc_session_new("IActiveVibrationDeviceList", hid_dummy_handler, NULL, NULL);
        rs->move[rs->nmove++] = h;
        rt_log("[HLE_INFO] hid: CreateActiveVibrationDeviceList -> handle=%#x", h);
        return;
    }
    case 204:   // PermitVibration
    case 207: case 208: case 209: case 210: case 211: case 212:   // 其余振动命令
        return;
    case 205: {   // IsVibrationPermitted -> Out<bool>
        uint8_t permitted = 1;
        IPC_OUT(rs, permitted);
        return;
    }
    case 300: case 301: case 302: case 303: case 304: case 305: case 306: case 307:
    case 308: case 309: case 310:   // Console/SevenSixAxisSensor：成功即可
        return;
    case 1000:   // SetNpadCommunicationMode
        return;
    case 1001: {   // GetNpadCommunicationMode -> Out<NpadCommunicationMode>（u64，Default = 3）
        uint64_t mode = 3;
        IPC_OUT(rs, mode);
        return;
    }
    case 1002:   // SetTouchScreenConfiguration
    case 1004:   // SetTouchScreenResolution
        return;
    case 1003: {   // IsFirmwareUpdateNeededForNotification -> Out<bool>
        uint8_t needed = 0;
        IPC_OUT(rs, needed);
        return;
    }
    default:
        // 用户要求：未识别的 hid 命令打印清晰日志；返回成功并让 rs->data 保持全零，
        // 避免可选命令（Palma/USB 等）直接中断游戏启动。
        rt_log("[HLE_WARN] hid: unimplemented cmd=%u (type %u, data %u bytes); returning ResultSuccess",
               rq->cmd, rq->type, rq->data_size);
        return;
    }
}
