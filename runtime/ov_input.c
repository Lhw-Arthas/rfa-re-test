// Adapted from MacNativeGames games/totk/runtime/input.c and hid_feedback.c @ b75be8cf (MIT, Copyright (c) 2026
// MacNativeGames contributors).
// nn::hid overrides: one connected controller fed by input_poll (gamepad and keyboard,
// runtime/input_win.c; nothing pressed with XC3_INPUT=none). Docked (default) it is a full-key controller as player 1 (id 0, style bit 0); with
// XC3_OPERATION_MODE=handheld it is the handheld controller (id 0x20, style bit 1) and player 1 is not connected,
// which is the controller the game reads in that mode. Mouse and keyboard report no input. The controller has two
// vibration devices (left, right) played on the gamepad's motors (XC3_RUMBLE=0: none) and a six-axis sensor fed by
// the gamepad's gyro and accelerometer (XC3_MOTION=0, live: reads at rest). State layouts follow libnx HID.
#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "cfg.h"
#include "host.h"
#include "input.h"
#include "ipc.h"      // hid_probe_controller_query：颜色查询的帧链/虚表探针
#include "ov.h"
#include "platform/platform.h"
#include "ringcon_hid.h"   // 原装蓝牙 Joy-Con (L)/(R) 的按键/摇杆/六轴

// 《健身环大冒险》适配：高频手柄诊断默认关闭，只有 XC3_HID_DIAG=1（环境变量或 xc3.ini
// 的同名键）才输出。[LegCheck] 每读一次左手六轴都会调用 six_leg_diag()，关闭后连
// 逐样本差值的 sqrt 统计都不做，只保留设备连接/状态切换等一次性日志。
static int hid_diag_on(void) {
    static int on = -1;   // -1 = 还没读过配置
    if (on < 0) {
        const char *e = cfg_get("XC3_HID_DIAG");
        on = e && *e && strcmp(e, "0") && strcmp(e, "off") && strcmp(e, "OFF");
    }
    return on;
}

typedef struct { int64_t sampling; uint64_t buttons; int32_t lx, ly, rx, ry; uint32_t attributes, pad; } NpadState;
typedef struct { int64_t sampling; int32_t x, y, dx, dy, wx, wy; uint32_t buttons, attributes; } MouseState;
typedef struct { int64_t sampling; uint32_t modifiers, attributes; uint64_t keys[4]; } KeyboardState;
typedef struct { int8_t players; uint8_t pad[3]; uint32_t selected; } ControllerSupportResult;
_Static_assert(sizeof(NpadState) == 40 && sizeof(MouseState) == 40 && sizeof(KeyboardState) == 48, "hid state ABI");
_Static_assert(sizeof(ControllerSupportResult) == 8, "controller support result ABI");

// NpadStyleSet（pineapple-src/src/core/hid/hid_types.h）：
//   Fullkey=1<<0=0x01, Handheld=1<<1=0x02, JoyDual=1<<2=0x04,
//   JoyLeft=1<<3=0x08, JoyRight=1<<4=0x10。
// 《健身环大冒险》在硬件上强制双 Joy-Con（右手 Ring-Con + 左手腿部固定带），因此默认是 JoyDual；
// 之前默认 FullKey 会让 SDK 查询 JoyDual 状态时返回 ResultNpadNotConnected(0x58cca)。
// 游戏随后会调用 SetNpadJoyAssignmentModeSingle(id=0, Right)：本文件按 ipc_hid.c
// 的 Ring-Con 拆分状态把 Player1/JoyRight(0x10)（右手/Ring-Con）与
// Player2/JoyDual(0x4) 左半（左手/腿部固定带）都视为已连接，GetNpadStates 的
// JoyRight/JoyDual 两条状态填充同一份宿主输入（保证左右按键都能响应）。
enum {
    STYLE_FULL_KEY = 1,
    STYLE_HANDHELD = 2,
    STYLE_JOY_DUAL = 4,
    STYLE_JOY_LEFT = 8,
    STYLE_JOY_RIGHT = 0x10,
    ATTR_CONNECTED = 1,
    ATTR_LEFT_CONNECTED = 4,
    ATTR_RIGHT_CONNECTED = 0x10,
};

static PlatMutex lock = PLAT_MUTEX_INIT;
static uint32_t styles = STYLE_JOY_DUAL;
static int enabled, allowed = 1, mouse_ready, keyboard_ready;
static int64_t sample;

static uint32_t pad_id(void) { return ov_handheld() ? 0x20u : 0u; }
static uint32_t pad_style(void) { return ov_handheld() ? STYLE_HANDHELD : STYLE_JOY_DUAL; }

// 《健身环大冒险》适配：当前模式下某个 NpadId 是否算“已连接”。
// Ring-Con 拆分（SetNpadJoyAssignmentModeSingle(id=0, Right)）下
// Player1(0)=JoyRight（右手/Ring-Con）、Player2(1)=JoyDual 左半（左手/腿部固定带），
// 两者都属于当前虚拟手柄；即使游戏的 SetSupportedNpadIdType 只列了 Player1，
// 也必须让 id=1 可用，否则 GetNpadStyleSet(id=1)/GetNpadStates(id=1) 会返回未连接，
// 控制器管理器会一直认为左手柄缺失。
static int id_supported(uint32_t id) {
    if (ov_handheld()) return allowed && id == 0x20u;
    if (hid_npad_split_active()) return id == 0 || id == 1;
    return allowed && id == pad_id();
}

static const uint32_t *need_id(Cpu *c, int i, const char *fn) {
    const uint32_t *id = arg_p(c, i);
    if (!id) rt_fatal("nn::hid::%s: null controller id", fn);
    return id;
}

// void InitializeNpad()
static void ov_initialize_npad(Cpu *c) {
    (void)c;
    plat_mutex_lock(&lock);
    enabled = 1;
    plat_mutex_unlock(&lock);
    rt_log("hid: controllers initialized (base %s controller; assignment mode follows "
           "SetNpadJoyAssignmentMode*, Single(0, Right) will split into Player1 JoyRight + "
           "Player2 JoyDual left half)",
           ov_handheld() ? "handheld" : "dual Joy-Con (JoyDual)");
}

// void SetSupportedNpadIdType(const NpadIdType *ids, size_t count)
static void ov_supported_ids(Cpu *c) {
    const uint32_t *ids = arg_p(c, 0);
    uint64_t n = arg_x(c, 1);
    if (n > 10 || (!ids && n)) rt_fatal("nn::hid::SetSupportedNpadIdType: invalid id list (%llu ids)", (unsigned long long)n);
    int ok = 0;
    for (uint64_t i = 0; i < n; i++) ok |= ids[i] == pad_id();
    plat_mutex_lock(&lock);
    allowed = ok;
    plat_mutex_unlock(&lock);
}

// void SetSupportedNpadStyleSet(NpadStyleSet styles)
static void ov_supported_styles(Cpu *c) {
    plat_mutex_lock(&lock);
    styles = (uint32_t)arg_x(c, 0);
    plat_mutex_unlock(&lock);
}

// NpadStyleSet GetNpadStyleSet(const NpadIdType &id)
//
// 《健身环大冒险》适配：Ring-Con 拆分模式下的样式必须与共享内存一致：
//   id 0 -> JoyRight(0x10)（右手/Ring-Con 单手柄）；
//   id 1 -> JoyDual(0x4)（左手/腿部固定带的 JoyDual 左半）。
// 游戏用这个接口确认左右手柄都已连接；id=1 不能返回 0（未连接），也不应
// 返回 JoyLeft(0x8)：游戏的 SDK 类型字节按 style_tag 位序号计算，JoyDual(0x4)
// 才对应“左滑轨”类型 2。Split 模式不要求 SetSupportedNpadStyleSet 的掩码
// 包含 0x4/0x10（游戏通常只声明 JoyDual），否则会在自己的掩码上再次卡住。
static void ov_style_set(Cpu *c) {
    uint32_t id = *need_id(c, 0, "GetNpadStyleSet");
    int split = hid_npad_split_active();
    plat_mutex_lock_shared(&lock);
    uint32_t v = 0;
    if (enabled) {
        if (split) {
            v = hid_npad_style_for_id(id);
        } else if (allowed && id == pad_id()) {
            v = styles & pad_style();
        }
    }
    plat_mutex_unlock_shared(&lock);
    static volatile int32_t logs;
    if (plat_xadd32(&logs, 1) < 16) {
        const char *name = v == STYLE_JOY_LEFT ? "JoyLeft"
                         : v == STYLE_JOY_RIGHT ? "JoyRight"
                         : v == STYLE_JOY_DUAL ? "JoyDual"
                         : v == STYLE_HANDHELD ? "Handheld"
                         : v == STYLE_FULL_KEY ? "FullKey" : "none";
        rt_log("[HLE_INFO] hid: GetNpadStyleSet(id=%#x) -> %#x (%s, %s)", id, v, name,
               split ? "Split P1/P2" : "single controller");
    }
    ret_x(c, v);
}

// 《健身环大冒险》适配：手柄确认界面（安装指南结束后）会调用
//   _ZN2nn3hid22GetNpadControllerColorEPNS0_19NpadControllerColorERKj
// SDK 的真实实现从 HID 共享内存读颜色；一旦 SDK 自己重新初始化过共享内存
// （style_tag 被清零，或颜色 attribute 被重置成 NoController），低层 getter 返回
// 0x58cca（HID 模块 ResultNpadNotConnected，描述 710），包装层在 sdk+0x355f1c 断言退出。
// 这里用宿主实现兜底，参数与返回约定（生成代码 sdk+0x355e60 已核对）：
//   x0 = NpadControllerColor* 输出：NpadColor body{r,g,b,a} + NpadColor button{r,g,b,a}
//   x1 = const NpadIdType*（u32*）
//   返回 w0 = Result（0 = ResultSuccess）
// 颜色与 ipc_hid.c 写进共享内存的完全一致：Ring-Con 拆分下 id=0 右手电光红、
// id=1（JoyDual 左半）电光蓝；Dual/Handheld 仍返回左手蓝。
// 注意 NpadColor 在内存里是 4 个独立字节（不是小端 u32），颜色编码是 0xAARRGGBB，
// 因此这里按字节写 1E 90 FF FF（蓝）、FF 3C 28 FF（红）与 00 00 00 FF（黑）。
static void ov_controller_color(Cpu *c) {
    uint8_t *out = arg_p(c, 0);
    const uint32_t *idp = arg_p(c, 1);
    uint32_t id = 0xffffffffu;
    if (idp) memcpy(&id, idp, sizeof id);
    // 《健身环大冒险》适配：游戏调用颜色查询时命中的是这个 override（主模块导入被
    // 直接替换），不会再进 sdk 包装层，因此 ipc_hid.c 低层 getter 里的探针不会执行。
    // 在这里调用同一组探针：打印 Guest 帧链 + 首次调用时扫描 main 里的 hidbus 虚表槽。
    // 只读诊断，内部有次数/一次性保护，不改变颜色返回值。
    hid_probe_controller_query(c);
    int right = hid_npad_split_active() && id == 0;   // Ring-Con 拆分下 Player1 是右手
    static const uint8_t left_pair[8] = {0x1E, 0x90, 0xFF, 0xFF, 0x00, 0x00, 0x00, 0xFF};
    static const uint8_t right_pair[8] = {0xFF, 0x3C, 0x28, 0xFF, 0x00, 0x00, 0x00, 0xFF};
    if (out) memcpy(out, right ? right_pair : left_pair, sizeof left_pair);
    // 该调用只出现在手柄确认/系统界面切换时，打印前 8 次即可。
    static volatile int32_t logs;
    if (plat_xadd32(&logs, 1) < 8)
        rt_log("[HLE_INFO] hid: GetNpadControllerColor(id=%#x) -> %s Joy-Con body, black buttons (ResultSuccess)",
               id, right ? "right red" : "left blue");
    ret_x(c, 0);
}

// int GetNpadStates(<State> *out, int count, const NpadIdType &id): the newest state only.
// want: the style of the overload。
//
// 《健身环大冒险》适配：Ring-Con 拆分下游戏会分别请求
//   GetNpadStates<NpadJoyRightState>(id=0) -> JoyRight(0x10)（右手/Ring-Con）
//   GetNpadStates<NpadJoyDualState>(id=1)  -> JoyDual(0x4) 左半（左手/腿部固定带）
// 之前两者返回同一个宿主“虚拟手柄”的合并按键/摇杆；现在如果原装蓝牙 Joy-Con
// 在线，就按物理侧拆分：Player1 只拿右手柄的按键/右摇杆（Ring-Con 侧），
// Player2 只拿左手柄的按键/左摇杆（腿部固定带侧）。键盘/普通手柄仍然合并进去
// 作为兜底（按键 OR、摇杆取偏移更大的一侧）。属性按侧设置连接位；
// Player2 的 JoyDual 只带左连接位（0x05），与共享内存里的 JoyDual 左半一致。
static void npad_states(Cpu *c, uint32_t want) {
    NpadState *out = arg_p(c, 0);
    int max = (int)arg_x(c, 1);
    uint32_t id = *need_id(c, 2, "GetNpadStates");
    if (max <= 0) { ret_x(c, 0); return; }
    if (!out) rt_fatal("nn::hid::GetNpadStates: null output");
    int split = hid_npad_split_active();
    plat_mutex_lock(&lock);
    NpadState s = {.sampling = ++sample};
    uint32_t connected_style = hid_npad_style_for_id(id);
    int supported = id_supported(id);
    // Split 模式下不要求 styles 掩码包含 0x4/0x10：游戏通常只声明 JoyDual，
    // 但在 SetNpadJoyAssignmentModeSingle 之后按 JoyRight/JoyDual 轮询状态。
    // 兼容（《健身环大冒险》按键被吞问题）：安装指南的说明窗口、标题菜单等
    // 通用 UI 代码可能仍用切换前的 FullKey/JoyDual/JoyLeft 等旧重载去轮询
    // Player1/Player2。只要该 id 在当前拆分布局里存在，就返回 live 状态，
    // 否则这些路径会一直读到“未连接→无按键”，表现为 A/Plus 时灵时不灵。
    // 样式/分配模式门控仍由 GetNpadStyleSet/GetNpadJoyAssignment 决定。
    int want_live = connected_style == want || (split && (id == 0 || id == 1));
    int live = want && enabled && supported && want_live && (split || (styles & want));
    plat_mutex_unlock(&lock);
    if (live) {
        s.attributes = ATTR_CONNECTED;
        if (want == STYLE_JOY_DUAL) {
            // Ring-Con 拆分下 Player2 是 JoyDual 的“左半”：只带左连接位。
            if (split && id == 1)
                s.attributes |= ATTR_LEFT_CONNECTED;                       // 0x05
            else
                s.attributes |= ATTR_LEFT_CONNECTED | ATTR_RIGHT_CONNECTED; // 0x15
        } else if (want == STYLE_JOY_LEFT) {
            s.attributes |= ATTR_LEFT_CONNECTED;                           // 0x05
        } else if (want == STYLE_JOY_RIGHT) {
            s.attributes |= ATTR_RIGHT_CONNECTED;                          // 0x11
        }
        // 《健身环大冒险》适配：原装蓝牙 Joy-Con 在线时按“物理侧”拆分输入：
        //   Ring-Con 拆分下 id=0 是右手柄（Player1/JoyRight），只取右手物理数据；
        //   id=1 是左手柄（Player2/JoyDual 左半），只取左手物理数据。
        // 其它模式（Dual/Handheld/FullKey）把左右两侧合并到同一份状态。
        // 键盘/普通手柄仍作为兜底：按键 OR，摇杆取偏移更大的一侧。
        uint64_t hostb = 0;
        int32_t hlx = 0, hly = 0, hrx = 0, hry = 0;
        input_poll(&hostb, &hlx, &hly, &hrx, &hry);
        if (split && id == 0) {
            uint64_t b = 0;
            int32_t x = hrx, y = hry;
            ringcon_hid_merge_side(RINGCON_SIDE_RIGHT, hostb, hrx, hry, &b, &x, &y);
            s.buttons = b;
            s.lx = 0; s.ly = 0;               // JoyRight 单手柄没有左摇杆
            s.rx = x; s.ry = y;
        } else if (split && id == 1) {
            uint64_t b = 0;
            int32_t x = hlx, y = hly;
            ringcon_hid_merge_side(RINGCON_SIDE_LEFT, hostb, hlx, hly, &b, &x, &y);
            s.buttons = b;
            s.lx = x; s.ly = y;               // Player2 的 JoyDual 左半只有左摇杆
            s.rx = 0; s.ry = 0;
        } else {
            uint64_t lb = 0, rb = 0;
            int32_t lx = hlx, ly = hly, rx = hrx, ry = hry;
            ringcon_hid_merge_side(RINGCON_SIDE_LEFT, hostb, hlx, hly, &lb, &lx, &ly);
            ringcon_hid_merge_side(RINGCON_SIDE_RIGHT, hostb, hrx, hry, &rb, &rx, &ry);
            s.buttons = lb | rb;              // 两侧按键都保留
            s.lx = lx; s.ly = ly;
            s.rx = rx; s.ry = ry;
        }
        // 《健身环大冒险》适配：防漏读按键保持（见 input.h / input_hold_buttons）。
        // 必须放在所有合并之后：物理蓝牙 Joy-Con 的按键是在上面的
        // ringcon_hid_merge_side 里才并进 s.buttons 的。按来源分通道，避免右手柄
        // 的 A 被镜像到左手柄（Player2）状态上。
        input_hold_buttons(split && id == 0 ? 1 : split && id == 1 ? 0 : 2, &s.buttons);
        // 《健身环大冒险》诊断：打印“游戏实际读到的按键”（只在掩码变化时打印，
        // 总限 40 行）。与 ringcon_hid.c 的 "button down" 对照即可区分：
        //   有 button down、没有这一行 -> 按键没有走到游戏读取的这条 Npad 路径；
        //   两行都有但页面不动       -> 门控在页面状态机（消息窗口/静立标定）。
        if (s.buttons) {
            static uint64_t last_mask;
            uint64_t prev = __atomic_exchange_n(&last_mask, s.buttons, __ATOMIC_RELAXED);
            static volatile int32_t btn_logs;
            if (s.buttons != prev && plat_xadd32(&btn_logs, 1) < 40)
                rt_log("[HLE_INFO] hid: game read buttons=%#llx via GetNpadStates(id=%#x, want=%s)",
                       (unsigned long long)s.buttons, id,
                       want == STYLE_JOY_DUAL ? "JoyDual" : want == STYLE_JOY_LEFT ? "JoyLeft"
                       : want == STYLE_JOY_RIGHT ? "JoyRight" : want == STYLE_HANDHELD ? "Handheld"
                                                                                   : "FullKey");
        }
    }
    static volatile int32_t split_logs;
    if (live && split && (want == STYLE_JOY_DUAL || want == STYLE_JOY_LEFT || want == STYLE_JOY_RIGHT) &&
        plat_xadd32(&split_logs, 1) < 8)
        rt_log("[HLE_INFO] hid: GetNpadStates(id=%#x, style=%s) -> live %s (buttons=%#llx stick L=(%d,%d) "
               "R=(%d,%d))", id, want == STYLE_JOY_DUAL ? "JoyDual(left half)"
                                : want == STYLE_JOY_LEFT ? "JoyLeft" : "JoyRight",
               id == 0 ? "P1 JoyRight(Ring-Con)" : "P2 JoyDual(left half)",
               (unsigned long long)s.buttons, s.lx, s.ly, s.rx, s.ry);
    *out = s;
    ret_x(c, 1);
}
static void ov_states_full_key(Cpu *c) { npad_states(c, STYLE_FULL_KEY); }
static void ov_states_handheld(Cpu *c) { npad_states(c, STYLE_HANDHELD); }
static void ov_states_joy_dual(Cpu *c) { npad_states(c, STYLE_JOY_DUAL); }
static void ov_states_joy_left(Cpu *c) { npad_states(c, STYLE_JOY_LEFT); }
static void ov_states_joy_right(Cpu *c) { npad_states(c, STYLE_JOY_RIGHT); }

// XC3. void GetNpadState(<State> *out, const NpadIdType &id): GetNpadStates with a count of one.
static void npad_state(Cpu *c, uint32_t want) {
    Cpu one = *c;
    one.x[2] = c->x[1];
    one.x[1] = 1;
    npad_states(&one, want);
}
static void ov_state_full_key(Cpu *c) { npad_state(c, STYLE_FULL_KEY); }
static void ov_state_handheld(Cpu *c) { npad_state(c, STYLE_HANDHELD); }
static void ov_state_joy_dual(Cpu *c) { npad_state(c, STYLE_JOY_DUAL); }
static void ov_state_joy_left(Cpu *c) { npad_state(c, STYLE_JOY_LEFT); }
static void ov_state_joy_right(Cpu *c) { npad_state(c, STYLE_JOY_RIGHT); }

// XC3: the touch screen. The host has none, so every sample holds no touches.
// void InitializeTouchScreen()
static void ov_initialize_touch(Cpu *c) { (void)c; }
// int GetTouchScreenStates<16>(TouchScreenState<16> *out, int count): the newest sample only. A state is the
// sampling number (8 bytes), the touch count (4), padding (4) and 16 touches of 0x28 bytes.
static void ov_touch_states(Cpu *c) {
    uint8_t *out = arg_p(c, 0);
    int max = (int)arg_x(c, 1);
    static volatile int64_t touch_sample;
    if (!out || max <= 0) { ret_x(c, 0); return; }
    memset(out, 0, 0x10 + 16 * 0x28);
    int64_t n = plat_inc64(&touch_sample);
    memcpy(out, &n, 8);
    ret_x(c, 1);
}

// void SetNpadJoyHoldType(NpadJoyHoldType type)
static void ov_hold_type(Cpu *c) {
    int64_t t = (int32_t)arg_x(c, 0);
    if (t < 0 || t > 1) rt_fatal("nn::hid::SetNpadJoyHoldType: invalid hold type %lld", (long long)t);
}

// void DisconnectNpad(const NpadIdType &id): only the controller in use (handheld mode disconnects player 1)
static void ov_disconnect(Cpu *c) {
    uint32_t id = *need_id(c, 0, "DisconnectNpad");
    if (id != pad_id()) return;
    plat_mutex_lock(&lock);
    allowed = 0;
    plat_mutex_unlock(&lock);
}

// Result ShowControllerSupport(ControllerSupportResultInfo *out, const ControllerSupportArg &arg): the one controller
// is already connected, so the applet returns at once with one player on it.
static void ov_controller_support(Cpu *c) {
    ControllerSupportResult *out = arg_p(c, 0);
    if (out) *out = (ControllerSupportResult){.players = 1, .selected = pad_id()};
    // 《健身环大冒险》适配：这个接口就是系统级的“请按 L+R 确认手柄”对话框。
    // 游戏一旦调用它，说明流程已经走到手柄确认阶段（Ring-Con 检测通常紧随其后）；
    // 如果日志里完全没有这一行，那么“卡在等 L+R”的假设就不成立，门控在更早的游戏逻辑里。
    // 只打印前 4 次，避免重复进入时刷屏；直接返回已确认，不让对话框阻塞无人值守运行。
    static volatile int32_t logs;
    if (plat_xadd32(&logs, 1) < 4)
        rt_log("[HLE_INFO] hid: ShowControllerSupport called -> return 1 player (selected=%#x); "
               "the game reached the controller-confirmation step", pad_id());
    ret_x(c, 0);
}

static void ov_initialize_mouse(Cpu *c) {
    (void)c;
    plat_mutex_lock(&lock);
    mouse_ready = 1;
    plat_mutex_unlock(&lock);
}

static void ov_initialize_keyboard(Cpu *c) {
    (void)c;
    plat_mutex_lock(&lock);
    keyboard_ready = 1;
    plat_mutex_unlock(&lock);
}

// int GetMouseStates(MouseState *out, int count): a mouse that is not connected
static void ov_mouse_states(Cpu *c) {
    MouseState *out = arg_p(c, 0);
    int max = (int)arg_x(c, 1);
    if (max <= 0) { ret_x(c, 0); return; }
    if (!out) rt_fatal("nn::hid::GetMouseStates: null output");
    plat_mutex_lock(&lock);
    if (!mouse_ready) rt_fatal("nn::hid::GetMouseStates before InitializeMouse");
    *out = (MouseState){.sampling = ++sample};
    plat_mutex_unlock(&lock);
    ret_x(c, 1);
}

// void GetKeyboardState(KeyboardState *out): a keyboard with no key down
static void ov_keyboard_state(Cpu *c) {
    KeyboardState *out = arg_p(c, 0);
    if (!out) rt_fatal("nn::hid::GetKeyboardState: null output");
    plat_mutex_lock(&lock);
    if (!keyboard_ready) rt_fatal("nn::hid::GetKeyboardState before InitializeKeyboard");
    *out = (KeyboardState){.sampling = ++sample};
    plat_mutex_unlock(&lock);
}

// ---- vibration and six-axis sensor (MacNativeGames hid_feedback.c)
// Handles are the SDK's (nn::hid::utility, sdk+0x4a6e00 and sdk+0x4a6ab0): byte 0 the style index (3 full-key,
// 4 handheld), byte 1 the controller id, byte 2 the device (vibration 0 left / 1 right, six-axis 2). Every call under
// the public functions goes through nn::hid::detail (sdk's PLT), answered here instead of by the hid service, including
// the batches VibrationTarget queues through detail::EnqueueVibrationValue into detail::SendVibrationValues.
// VibrationValue {amplitude low, frequency low, amplitude high, frequency high}: 0..1 and Hz, neutral 0/160/0/320.
typedef struct { float amp_low, freq_low, amp_high, freq_high; } VibrationValue;
typedef struct { uint32_t type, position; } VibrationDeviceInfo;   // type 1 linear resonant actuator; position 1 left, 2 right
_Static_assert(sizeof(VibrationValue) == 16 && sizeof(VibrationDeviceInfo) == 8, "vibration ABI");

// Handle 的 byte0 是 SDK 的 style index：
//   3 FullKey、4 Handheld、5 JoyDual、6 JoyLeft、7 JoyRight；
// byte1 是 NpadId，byte2 是设备号（振动 0 左 / 1 右，六轴某些版本写 2，
// 但本作实测 JoyDual 六轴 handle 就是 0x5/0x10005，因此六轴解析不能强制检查 byte2）。
enum {
    STYLE_INDEX_FULL_KEY = 3,
    STYLE_INDEX_HANDHELD = 4,
    STYLE_INDEX_JOY_DUAL = 5,
    STYLE_INDEX_JOY_LEFT = 6,
    STYLE_INDEX_JOY_RIGHT = 7,
    RUMBLE_MS = 250
};
#define RUMBLE_STALE_NS 250000000ull     // a side the game has not updated for 250 ms is silent
#define RUMBLE_REFRESH_NS 50000000ull    // an unchanged value is sent again every 50 ms (its 250 ms start over)
#define RUMBLE_MIN_GAP_NS 10000000ull    // a changed value at most every 10 ms (the game streams every few ms)
static const VibrationValue vib_neutral = {0, 160, 0, 320};

static int env_zero(const char *name) {
    const char *e = cfg_get(name);
    return e && !strcmp(e, "0");
}

static void once(volatile int32_t *flag, const char *fmt, uint32_t v) {
    if (!plat_xchg32(flag, 1)) rt_log(fmt, v);
}

// XC3_RUMBLE_STRENGTH (percent, 0..300, default 130; 0 = off) and XC3_RUMBLE_CURVE (exponent on the amplitude, 0.2..1.5,
// default 0.6). HD rumble is strong at low amplitude, an ERM motor hardly turns there, so weak values are lifted by the
// curve (0.1 -> 0.25) and the strength scales the result (saturating at 65535; 0.66 and up reach full drive at 130 %).
// Both are live settings (the menu): read again whenever cfg_version changes.
static float rumble_strength = 1.3f, rumble_curve = 0.6f;
static volatile int32_t rumble_cfg_logged;
static unsigned rumble_cfg_seen = ~0u;
static float cfg_float(const char *name, float lo, float hi) {
    double v = cfg_double(name);
    return (float)(v < lo ? lo : v > hi ? hi : v);
}
static void rumble_cfg(void) {
    unsigned v = cfg_version();
    if (v == rumble_cfg_seen) return;
    rumble_cfg_seen = v;
    rumble_strength = cfg_float("XC3_RUMBLE_STRENGTH", 0, 300) / 100;
    rumble_curve = cfg_float("XC3_RUMBLE_CURVE", 0.2f, 1.5f);
    int trig = input_rumble_triggers_enabled();
    if (!plat_xchg32(&rumble_cfg_logged, 1))
        rt_log("hid: rumble strength %.0f%%, curve %.2f, triggers %s", rumble_strength * 100, rumble_curve, trig ? "on" : "off");
}
static uint16_t motor(float a) { return rumble_motor(a, rumble_curve, rumble_strength); }

// 《健身环大冒险》适配：解析游戏传回来的振动/六轴 handle。
// 返回值：-1 = 不属于当前连接的手柄；0 = 左；1 = 右；2 = FullKey/Handheld（无方向）。
//   Dual      ：style index 5 (JoyDual)，id 0，byte2 区分左右振动设备；
//   Ring-Con 拆分：style index 7 (JoyRight, id 0, 右手) /
//                  style index 5 (JoyDual 左半, id 1, 左手)，左右由样式决定；
//   Handheld  ：style index 4，id 0x20；
//   FullKey   ：style index 3，id 0。
// 旧代码只接受 style index 3/4，导致实测 handle 0x5（JoyDual）的六轴/振动全部被
// 拒绝（日志 "six-axis call for handle 0x5 ... reads at rest"），振动也没到 Ring-Con。
static int handle_side(uint32_t v) {
    uint32_t style = v & 0xffu, id = (v >> 8) & 0xffu, dev = (v >> 16) & 0xffu;
    if (ov_handheld()) {
        if (style == STYLE_INDEX_HANDHELD && id == 0x20u) return dev < 2 ? (int)dev : 2;
        return -1;
    }
    if (hid_npad_split_active()) {
        // Ring-Con 拆分：Player1(0) = 右手 JoyRight，Player2(1) = JoyDual 左半。
        if (style == STYLE_INDEX_JOY_RIGHT && id == 0) return 1;   // 右手/Ring-Con 电机
        if (style == STYLE_INDEX_JOY_DUAL && id == 1) return 0;    // 左手/腿部固定带电机
        // 游戏可能在 SetNpadJoyAssignmentModeSingle 之前就拿到了旧 handle
        // （JoyDual/FullKey id0，或旧拆分方向的 JoyLeft id0 / JoyRight id1）。
        // 为不让体感/振动因此失效，拆分模式下继续接受这些旧 handle。
        if (style == STYLE_INDEX_JOY_LEFT && id == 0) return 0;
        if (style == STYLE_INDEX_JOY_RIGHT && id == 1) return 1;
        if ((style == STYLE_INDEX_JOY_DUAL || style == STYLE_INDEX_FULL_KEY) && id == 0)
            return dev < 2 ? (int)dev : 2;
        return -1;
    }
    if ((style == STYLE_INDEX_JOY_DUAL || style == STYLE_INDEX_FULL_KEY) && id == 0)
        return dev < 2 ? (int)dev : 2;
    return -1;
}

// The SDK's id check (utility functions): players 1-8, other (0x10) and handheld (0x20); the public functions abort
// on another id.
static uint32_t handle_id(Cpu *c, const char *fn) {
    uint32_t id = *need_id(c, 2, fn);
    if (id >= 8 && id != 0x10 && id != 0x20) rt_fatal("nn::hid::%s: invalid controller id %#x", fn, id);
    return id;
}

// int GetVibrationDeviceHandles(VibrationDeviceHandle *out, int count, const NpadIdType &id, NpadStyleSet style):
// utility::GetVibrationDeviceHandles' table, the first style bit in its order; none with XC3_RUMBLE=0.
static void ov_vibration_handles(Cpu *c) {
    uint32_t *out = arg_p(c, 0), style = (uint32_t)arg_x(c, 3);
    int max = (int)arg_x(c, 1);
    uint32_t id = handle_id(c, "GetVibrationDeviceHandles");
    // 《健身环大冒险》适配：Split 模式下 style 可能是 0x18（JoyLeft|JoyRight）或
    // 单个 0x8/0x10；旧检查要求 popcount==1，会在多样式集合上直接 rt_fatal。
    // 这里只拒绝空集合，仍按表格顺序取第一个匹配的样式（与 SDK utility 的行为一致）。
    if (!out || max <= 0 || style == 0)
        rt_fatal("nn::hid::GetVibrationDeviceHandles: invalid arguments (count %d, styles %#x)", max, style);
    static volatile int32_t asked;
    rumble_cfg();
    // strength 0 keeps the devices (silent), so the menu can turn rumble up again
    if (env_zero("XC3_RUMBLE")) { once(&asked, "hid: no vibration devices (XC3_RUMBLE=%u)", 0); ret_x(c, 0); return; }
    static const struct { uint8_t bit, n; uint32_t base; } t[] = {
        {0, 2, 0x3}, {1, 2, 0x4}, {2, 2, 0x5}, {3, 1, 0x6}, {4, 1, 0x10007}, {5, 1, 0x8}, {10, 1, 0xd}, {8, 2, 0x4},
        {30, 2, 0x21}, {29, 2, 0x20}};
    int n = 0;
    for (size_t i = 0; i < sizeof t / sizeof *t && !n; i++) {
        if (!(style >> t[i].bit & 1)) continue;
        n = t[i].n < max ? t[i].n : max;
        for (int k = 0; k < n; k++) out[k] = (t[i].base | id << 8) + ((uint32_t)k << 16);
    }
    once(&asked, "hid: the game asked for its vibration devices (first handle %#x)", n ? out[0] : 0);
    ret_x(c, (uint64_t)n);
}

// int GetSixAxisSensorHandles(SixAxisSensorHandle *out, int count, const NpadIdType &id, NpadStyleSet style):
// utility::GetSixAxisSensorHandle's order (one sensor per style, two for the Joy-Con pair). Also with XC3_MOTION=0: the
// sensor then reads at rest (six_fill), so the menu can turn motion on while the game runs.
static void ov_six_axis_handles(Cpu *c) {
    uint32_t *out = arg_p(c, 0), style = (uint32_t)arg_x(c, 3);
    int max = (int)arg_x(c, 1);
    uint32_t id = handle_id(c, "GetSixAxisSensorHandles");
    if (!out || max <= 0) rt_fatal("nn::hid::GetSixAxisSensorHandles: invalid arguments (count %d)", max);
    static volatile int32_t asked;
    uint32_t base = 0, n = 1;
    if (style & 1) base = 0x20003;
    else if (style & 2) base = 0x20004;
    else if (style & 4) base = 0x5, n = 2;
    else if (style & 8) base = 0x6;
    else if (style & 0x10) base = 0x10007;
    else if (style & 0x20) base = 0x20003;
    else if (style & 0xe80) n = 0;
    else if (style & 0x100) base = 0x20004;
    else if ((style & 0x60000040) == 0x40) base = 0x20003;
    else n = 0;
    if (n > (uint32_t)max) n = (uint32_t)max;
    for (uint32_t k = 0; k < n; k++) out[k] = (base | id << 8) + (k << 16);
    once(&asked, "hid: the game asked for its six-axis sensor (first handle %#x)", n ? out[0] : 0);
    ret_x(c, n);
}

static const uint32_t *need_handle(const void *p, const char *fn) {
    if (!p) rt_fatal("nn::hid::detail::%s: null handle", fn);
    return p;
}

// The vibration device (0 left, 1 right) a handle names on the connected controller, or -1 (logged once).
// 《健身环大冒险》适配：用 handle_side 解析 JoyDual(0x5)/JoyLeft(0x6)/JoyRight(0x10007)；
// Single 模式下右手 Ring-Con 的振动会正确走 side=1（宿主右手柄/右电机）。
static int vibration_side(const uint32_t *h, const char *fn) {
    uint32_t v = *need_handle(h, fn);
    int side = handle_side(v);
    if (side == 0 || side == 1) return side;
    static volatile int32_t warned;
    once(&warned, "hid: vibration call for handle %#x, not a device of the connected controller: ignored", v);
    return -1;
}

static PlatMutex vib_lock = PLAT_MUTEX_INIT;
static VibrationValue vib_last[2] = {{0, 160, 0, 320}, {0, 160, 0, 320}};   // vib_lock
static uint64_t vib_at[2], sent_at;                                          // vib_lock
static uint16_t sent_low, sent_high;                                         // vib_lock
static int vib_allowed = 1;                                                  // vib_lock: PermitVibration

static float clamp01(float v) { return v > 0 ? (v < 1 ? v : 1) : 0; }   // NaN -> 0
// Share of a band at f Hz that goes to the light (high-frequency, right) motor: none at 160 Hz and below (the low band's
// neutral frequency), all at 320 Hz and above (the high band's), log scale between.
static float light_share(float f) { return f > 160 ? (f < 320 ? log2f(f / 160) : 1) : 0; }

// Switch HD rumble -> SDL_RumbleGamepad. Each side's two bands split by frequency between the heavy (low) and the light
// (high) motor (light_share) and add up as energy per motor (root of the summed squares); the stronger side drives each
// motor. A side the game has not updated for 250 ms is silent. Each send lasts 250 ms and is renewed every 50 ms while
// the game streams, so the pad stops by itself when the game stops sending (pause, freeze). Under vib_lock.
static void rumble_update(uint64_t now) {
    float heavy = 0, light = 0;
    rumble_cfg();
    for (int s = 0; s < 2 && vib_allowed; s++) {
        if (!vib_at[s] || now - vib_at[s] > RUMBLE_STALE_NS) continue;
        const VibrationValue *v = &vib_last[s];
        float al = clamp01(v->amp_low), ah = clamp01(v->amp_high), sl = light_share(v->freq_low), sh = light_share(v->freq_high);
        float h = sqrtf(al * (1 - sl) * al * (1 - sl) + ah * (1 - sh) * ah * (1 - sh));
        float l = sqrtf(al * sl * al * sl + ah * sh * ah * sh);
        if (h > heavy) heavy = h;
        if (l > light) light = l;
    }
    uint16_t lo = motor(clamp01(heavy)), hi = motor(clamp01(light));
    int changed = lo != sent_low || hi != sent_high, on = lo || hi;
    if (changed ? on && now - sent_at < RUMBLE_MIN_GAP_NS : !on || now - sent_at < RUMBLE_REFRESH_NS) return;
    input_rumble(lo, hi, on ? RUMBLE_MS : 0);
    sent_low = lo, sent_high = hi, sent_at = now;
}

static void play(int side, const VibrationValue *v) {
    if (!v) rt_fatal("nn::hid::detail::SendVibrationValue: null value");
    if (side < 0) return;
    VibrationValue c = *v;
    if (!isfinite(c.amp_low) || !isfinite(c.amp_high) || !isfinite(c.freq_low) || !isfinite(c.freq_high)) c = vib_neutral;
    static volatile int32_t first, first_on;
    if (!plat_xchg32(&first, 1))
        rt_log("hid: first vibration value from the game: %s %.2f@%.0f Hz %.2f@%.0f Hz", side ? "right" : "left",
               (double)c.amp_low, (double)c.freq_low, (double)c.amp_high, (double)c.freq_high);
    if ((c.amp_low > 0.01f || c.amp_high > 0.01f) && !plat_xchg32(&first_on, 1))
        rt_log("hid: first non-zero vibration from the game: %s %.2f@%.0f Hz %.2f@%.0f Hz", side ? "right" : "left",
               (double)c.amp_low, (double)c.freq_low, (double)c.amp_high, (double)c.freq_high);
    uint64_t now = kern_now_ns();
    plat_mutex_lock(&vib_lock);
    vib_last[side] = c;
    vib_at[side] = now;
    rumble_update(now);
    plat_mutex_unlock(&vib_lock);
    // 《健身环大冒险》适配：同一组 VibrationValue 也交给原生蓝牙 Joy-Con 的 HD 震动
    // 编码器。ringcon_hid 接管 Joy-Con 后 SDL 手柄不存在，input_rumble 走不到；
    // 幅度都为 0 时发送中性波形停止震动，250 ms 内没有新值也会自动回中性。
    int vib_on = c.amp_low > 0.001f || c.amp_high > 0.001f;
    ringcon_hid_rumble(side, c.amp_low, c.freq_low, c.amp_high, c.freq_high, vib_on ? RUMBLE_MS : 0);
}

// Result detail::InitializeVibrationDevice(const VibrationDeviceHandle &)
static void ov_vib_init(Cpu *c) {
    static volatile int32_t logged;
    const uint32_t *h = arg_p(c, 0);
    if (vibration_side(h, "InitializeVibrationDevice") >= 0)
        once(&logged, "hid: the game initialized its vibration devices (handle %#x)", *h);
    ret_x(c, 0);
}

// Result detail::SendVibrationValue(const VibrationDeviceHandle &, const VibrationValue &)
static void ov_vib_send(Cpu *c) {
    play(vibration_side(arg_p(c, 0), "SendVibrationValue"), arg_p(c, 1));
    ret_x(c, 0);
}

// Result detail::SendVibrationValues(const VibrationDeviceHandle *, const VibrationValue *, int count)
static void ov_vib_send_many(Cpu *c) {
    const uint32_t *h = arg_p(c, 0);
    const VibrationValue *v = arg_p(c, 1);
    int n = (int)arg_x(c, 2);
    if (n < 0 || (n && (!h || !v))) rt_fatal("nn::hid::detail::SendVibrationValues: invalid batch (%d values)", n);
    for (int i = 0; i < n; i++) play(vibration_side(&h[i], "SendVibrationValues"), &v[i]);
    ret_x(c, 0);
}

// Result detail::GetActualVibrationValue(VibrationValue *out, const VibrationDeviceHandle &): the last value sent
static void ov_vib_actual(Cpu *c) {
    VibrationValue *out = arg_p(c, 0);
    if (!out) rt_fatal("nn::hid::detail::GetActualVibrationValue: null output");
    int side = vibration_side(arg_p(c, 1), "GetActualVibrationValue");
    VibrationValue v = vib_neutral;
    plat_mutex_lock_shared(&vib_lock);
    if (side >= 0) v = vib_last[side];
    plat_mutex_unlock_shared(&vib_lock);
    *out = v;
    ret_x(c, 0);
}

// Result detail::GetVibrationDeviceInfo(VibrationDeviceInfo *out, const VibrationDeviceHandle &)
static void ov_vib_info(Cpu *c) {
    VibrationDeviceInfo *out = arg_p(c, 0);
    if (!out) rt_fatal("nn::hid::detail::GetVibrationDeviceInfo: null output");
    int side = vibration_side(arg_p(c, 1), "GetVibrationDeviceInfo");
    *out = side >= 0 ? (VibrationDeviceInfo){1, (uint32_t)side + 1} : (VibrationDeviceInfo){0, 0};
    ret_x(c, 0);
}

// Result detail::IsVibrationDeviceMounted(bool *out, const VibrationDeviceHandle &)
static void ov_vib_mounted(Cpu *c) {
    uint8_t *out = arg_p(c, 0);
    if (!out) rt_fatal("nn::hid::detail::IsVibrationDeviceMounted: null output");
    *out = vibration_side(arg_p(c, 1), "IsVibrationDeviceMounted") >= 0;
    ret_x(c, 0);
}

// Result detail::IsVibrationPermitted(bool *out)
static void ov_vib_permitted(Cpu *c) {
    uint8_t *out = arg_p(c, 0);
    if (!out) rt_fatal("nn::hid::detail::IsVibrationPermitted: null output");
    plat_mutex_lock_shared(&vib_lock);
    *out = (uint8_t)vib_allowed;
    plat_mutex_unlock_shared(&vib_lock);
    ret_x(c, 0);
}

// Result detail::PermitVibration(bool): off silences the gamepad at once
static void ov_vib_permit(Cpu *c) {
    int on = (arg_x(c, 0) & 0xff) != 0;
    plat_mutex_lock(&vib_lock);
    vib_allowed = on;
    rumble_update(kern_now_ns());
    plat_mutex_unlock(&vib_lock);
    ret_x(c, 0);
}

// 《健身环大冒险》适配：六个轴按“侧”记录运行状态。
//   [0] = 左 / Player2(JoyDual 左半) / FullKey / Handheld，[1] = 右。
// 旧代码只有一个全局 six_running，且要求 handle 的 byte2 == 2；本作实测 JoyDual
// 六轴 handle 是 0x5/0x10005（byte2=0/1），旧检查永远失败，所以体感一直返回“静止”。
// 现在由 six_handle_side 只按 NpadId/style 匹配（六轴 API 不区分振动设备号），
// Ring-Con 拆分下 Player2(id=1) 固定落到左手（腿部固定带）。
static volatile int32_t six_running[2];

// 《健身环大冒险》适配：六轴 handle 的“侧”解析（只用于六轴，振动仍走 handle_side）。
// handle 的 byte0 = style index、byte1 = NpadId、byte2 = 设备序号（JoyDual 的一对传感器）。
// Ring-Con 拆分（SetNpadJoyAssignmentModeSingle(id=0, Right)）后：
//   Player1(id=0) = JoyRight（右手/Ring-Con）      -> side 1；
//   Player2(id=1) = JoyDual 左半（左手/腿部固定带） -> side 0。
// 关键：Player2 只按 NpadId 判断即可。游戏在不同阶段可能拿旧 handle
// （JoyDual/JoyLeft/FullKey）查询 Player2；旧实现只接受“JoyDual id=1”，一旦
// handle 是 JoyLeft(6) 或 FullKey(3) id=1 就会返回 -1，六轴变成静止数据，
// 安装指南第一步（左 Joy-Con 绑腿）因此完全不响应。
static int six_handle_side(uint32_t v) {
    uint32_t style = v & 0xffu, id = (v >> 8) & 0xffu, dev = (v >> 16) & 0xffu;
    if (ov_handheld()) {
        if (style == STYLE_INDEX_HANDHELD && id == 0x20u) return dev < 2 ? (int)dev : 2;
        return -1;
    }
    if (hid_npad_split_active()) {
        if (id == 1) return 0;                  // Player2：无论 style/dev，都读左手（腿部固定带）
        if (style == STYLE_INDEX_JOY_LEFT) return 0;    // 拆分前的旧方向：JoyLeft id=0
        if (style == STYLE_INDEX_JOY_RIGHT) return 1;   // Player1：右手（Ring-Con）
        if (style == STYLE_INDEX_JOY_DUAL || style == STYLE_INDEX_FULL_KEY)
            return dev < 2 ? (int)dev : 2;      // 拆分前的旧联合 handle：设备序号 0 左 / 1 右
        return -1;
    }
    if ((style == STYLE_INDEX_JOY_DUAL || style == STYLE_INDEX_FULL_KEY) && id == 0)
        return dev < 2 ? (int)dev : 2;
    if (style == STYLE_INDEX_JOY_LEFT) return 0;
    if (style == STYLE_INDEX_JOY_RIGHT) return 1;
    return -1;
}

static int six_axis_side(const uint32_t *h, const char *fn) {
    uint32_t v = *need_handle(h, fn);
    int side = six_handle_side(v);
    if (side < 0) {
        static volatile int32_t warned;
        once(&warned, "hid: six-axis call for handle %#x, not a connected controller's sensor: reads at rest", v);
    }
    return side;
}
static int six_side_index(int side) { return side == 1 ? 1 : 0; }

// 《健身环大冒险》适配：六轴 handle 应该取哪一侧的原装 Joy-Con。
//   - Ring-Con 拆分：Player2(id=1) 永远是左手柄（腿部固定带），Player1(id=0) 是
//     右手柄（Ring-Con）；不依赖 style index 与设备序号，JoyDual(5)/JoyLeft(6)/
//     JoyRight(7)/FullKey(3) 都能落到正确的一侧；
//   - 拆分前的旧 JoyDual/FullKey id=0 handle 仍按设备序号 dev 0 左 / 1 右；
//   - 非拆分模式：JoyLeft -> 左，JoyRight -> 右，其它按 six_handle_side 的结果。
static int six_native_side(uint32_t handle, int side) {
    uint32_t style = handle & 0xffu, id = (handle >> 8) & 0xffu;
    if (hid_npad_split_active()) {
        if (id == 1) return RINGCON_SIDE_LEFT;
        if (style == STYLE_INDEX_JOY_LEFT) return RINGCON_SIDE_LEFT;
        if (style == STYLE_INDEX_JOY_RIGHT) return RINGCON_SIDE_RIGHT;
        if (style == STYLE_INDEX_JOY_DUAL || style == STYLE_INDEX_FULL_KEY)
            return ((handle >> 16) & 0x1u) ? RINGCON_SIDE_RIGHT : RINGCON_SIDE_LEFT;
        return -1;
    }
    if (style == STYLE_INDEX_JOY_LEFT) return RINGCON_SIDE_LEFT;
    if (style == STYLE_INDEX_JOY_RIGHT) return RINGCON_SIDE_RIGHT;
    if (side == 0) return RINGCON_SIDE_LEFT;
    if (side == 1) return RINGCON_SIDE_RIGHT;
    return -1;   // FullKey/Handheld：先试右手柄，再试左手柄
}

// ---- 安装指南第一步（左 Joy-Con 绑腿）六轴诊断 -----------------------------------------
// IDA 9.5（main.i64 / sdk.i64）核对结论：
//   1) sub_710045F890 是标题场景健身序列状态机的构造函数，注册了
//      Wait(0) → Start(1) → RingConPush(2) → RingConPull(3) → RingConSave(4) →
//      RingConEnd(5) → LegConSlow(6) → LegConFast(7) → LegConSave(8) → LegConEnd(9)…
//      共 15 个状态；“把左手 Joy-Con 固定在左大腿固定带上”这一页是 LegConSlow
//      （进入函数 sub_7100461230），它给标题/内容文本写入
//      T_Title_00+LegSilentCalibration_000 等键，并把共享校准子状态机
//      （对象 +0x60）切到 cCalibrationState_Explain(1)。
//   2) 子状态机 Explain(1) → Guide(2) → Calibration(3) → Okey(4)：
//      Explain 的每帧函数 sub_7100463670 在消息窗口进入关闭态（UI 标志 < 2）后前进；
//      Guide 的每帧函数 sub_7100463C50 由通用“帧时钟正常/可推进”判定
//      sub_710001A8F0(根单例) 把关（数百处调用的通用门控，不是腿部传感器专用）；
//      Calibration 的完成判定 sub_7100465D00 → sub_7100467540 → sub_7100100480 →
//      sub_7100100570：把游戏每帧内部“运动记录”里 accel 等字段的逐帧差累加，
//      与 5.0 / 10.0 等阈值比较——也就是“静立标定”：传感器必须足够安静。
//   3) sdk.i64 的 nn::hid::detail::GetSixAxisSensorStates（0x7100349810）已确认：
//      SixAxisSensorState 就是 0x60 字节，偏移为
//        +0x00 delta_time(s64)   +0x08 sampling_number(s64)
//        +0x10 accel.xyz(3×f32)  +0x1C gyro.xyz(3×f32)
//        +0x28 angle/rotation.xyz +0x34 direction[9](3×3)
//        +0x58 attributes(u32, bit0=connected) +0x5C reserved
//      与 runtime/input.h 的 MotionState 完全一致（静态断言 0x60）。共享内存 Lifo
//      条目为 0x68 字节（sampling_number@+0x00、state@+0x08），SDK 从 Lifo+0x28
//      起线性拷贝 0x60 字节，输出 newest-first。**因此字段偏移不需要修改**。
//   4) 真正需要实机验证的是“数值本身是否安静”：如果左手柄 accel 噪声大、gyro 有
//      偏置、或方向矩阵退化，静立标定的量化指标会一直高于阈值，页面永远不推进。
//      下面在左手（腿部固定带）六轴读取时打印前 5 次完整样本和之后每 2 秒一次摘要。
static void six_leg_diag(uint32_t handle, const MotionState *s, int n, int live) {
    static volatile int32_t reads;
    static volatile int64_t next_summary_ns;
    // 《健身环大冒险》适配：诊断默认关闭（XC3_HID_DIAG=1 开启）。关闭时直接返回，
    // 下面的时钟读取、逐样本差值统计（最多 15 次 sqrt）与整行格式化都不再执行。
    if (!hid_diag_on()) return;
    uint64_t now = kern_now_ns();
    int idx = (int)plat_xadd32(&reads, 1);
    if (idx >= 5) {
        int64_t next = (int64_t)next_summary_ns;
        if (next != 0 && (int64_t)now < next) return;
        next_summary_ns = (int64_t)now + 2000000000ll;   // 前 5 次之后每 2 秒一行摘要
    }
    float ax = s[0].acc[0], ay = s[0].acc[1], az = s[0].acc[2];
    float gx = s[0].gyro[0], gy = s[0].gyro[1], gz = s[0].gyro[2];
    float an = sqrtf(ax * ax + ay * ay + az * az);
    float da = 0.0f, dg = 0.0f;
    // 只用真实样本统计逐帧差；n<16 时尾部是重复填充，差值恒为 0，不计入。
    for (int i = 0; i + 1 < live; i++) {
        float ex = s[i].acc[0] - s[i + 1].acc[0];
        float ey = s[i].acc[1] - s[i + 1].acc[1];
        float ez = s[i].acc[2] - s[i + 1].acc[2];
        float d = sqrtf(ex * ex + ey * ey + ez * ez);
        if (d > da) da = d;
        ex = s[i].gyro[0] - s[i + 1].gyro[0];
        ey = s[i].gyro[1] - s[i + 1].gyro[1];
        ez = s[i].gyro[2] - s[i + 1].gyro[2];
        d = sqrtf(ex * ex + ey * ey + ez * ez);
        if (d > dg) dg = d;
    }
    rt_log("[HLE_INFO] hid: [LegCheck] read#%d handle=%#x live=%d/%d newest: sampling=%lld "
           "delta=%.2fms accel=(%.3f,%.3f,%.3f)g |a|=%.3f gyro=(%.3f,%.3f,%.3f)rev/s "
           "angle=(%.4f,%.4f,%.4f)rev dir.diag=(%.3f,%.3f,%.3f) attr=%#x; "
           "max|dAcc|=%.4fg max|dGyro|=%.3frev/s",
           idx + 1, handle, live, n, (long long)s[0].sampling,
           (double)s[0].delta_ns / 1e6, (double)ax, (double)ay, (double)az, (double)an,
           (double)gx, (double)gy, (double)gz,
           (double)s[0].angle[0], (double)s[0].angle[1], (double)s[0].angle[2],
           (double)s[0].dir[0], (double)s[0].dir[4], (double)s[0].dir[8],
           (unsigned)s[0].attributes, (double)da, (double)dg);
}

// Result detail::StartSixAxisSensor(const SixAxisSensorHandle &): angle and direction start over
static void ov_six_start(Cpu *c) {
    const uint32_t *h = arg_p(c, 0);
    int side = six_axis_side(h, "StartSixAxisSensor");
    if (side >= 0) {
        static volatile int32_t logged;
        if (!plat_xchg32(&logged, 1))
            rt_log("[HLE_INFO] hid: the game started the six-axis sensor (handle %#x, %s)", *h,
                   side == 0 ? "left/JoyLeft" : side == 1 ? "right/JoyRight" : "FullKey/Handheld");
        if (side == 2) {
            plat_xchg32(&six_running[0], 1);
            plat_xchg32(&six_running[1], 1);
        } else {
            plat_xchg32(&six_running[side], 1);
        }
        // 原装 Joy-Con 与 SDL 手柄各有一套融合器；启动传感器时把对应侧的姿态清零，
        // 保证角度从这一帧重新开始积分（与 motion_restart(motion_global()) 的语义一致）。
        if (side == 0) ringcon_hid_motion_restart(RINGCON_SIDE_LEFT);
        else if (side == 1) ringcon_hid_motion_restart(RINGCON_SIDE_RIGHT);
        else ringcon_hid_motion_restart(-1);
        motion_restart(motion_global());
        input_motion_start();
    }
    ret_x(c, 0);
}

// Result detail::StopSixAxisSensor(const SixAxisSensorHandle &)
static void ov_six_stop(Cpu *c) {
    int side = six_axis_side(arg_p(c, 0), "StopSixAxisSensor");
    if (side == 2) {
        plat_xchg32(&six_running[0], 0);
        plat_xchg32(&six_running[1], 0);
    } else if (side >= 0) {
        plat_xchg32(&six_running[side], 0);
    }
    ret_x(c, 0);
}

// All max entries, newest first: the game reads all 16 it asks for and ignores the count (main+0x2a268e0). A short
// history repeats its oldest sample. No motion (sensor not started, no gamepad, one without a gyro, XC3_MOTION=0):
// a controller lying still, not marked connected.
static int six_fill(MotionState *s, int max, const uint32_t *h, const char *fn) {
    if (max <= 0) return 0;
    if (!s) rt_fatal("nn::hid::detail::%s: null output", fn);
    int side = six_axis_side(h, fn);
    int native = six_native_side(*h, side);
    int running = side >= 0 && __atomic_load_n(&six_running[six_side_index(side)], __ATOMIC_RELAXED);
    // 《健身环大冒险》适配：原装 Joy-Con 在线时，即使 StartSixAxisSensor 是用拆分前的
    // 旧 handle 调用的（six_running 没落到这一侧），也让该侧的实时数据通过。
    // 安装指南第一步要求左手柄（腿部固定带）从第一帧起就有重力方向；否则游戏
    // 认为大腿传感器没有数据，界面完全不响应。StopSixAxisSensor 的语义仍优先：
    // 这里只在手柄真实在线时补数据，不会凭空造出六轴。
    int native_connected = 0;
    if (native >= 0) {
        RingconHidSide st;
        native_connected = ringcon_hid_side(native, &st) && st.connected;
    }
    uint64_t now = kern_now_ns();
    // 《健身环大冒险》适配：优先使用原装蓝牙 Joy-Con 自己的六轴融合器：
    //   side 0（左/腿部固定带）-> 左手柄，side 1（右/Ring-Con）-> 右手柄，
    //   side 2（FullKey/Handheld）先试右手柄，没有再试左手柄。
    // 原装手柄没有在线时（ringcon_hid_motion_read 返回 0），回退到 SDL 手柄的全局融合器。
    int n = 0;
    if (running || native_connected) {
        if (native >= 0) n = ringcon_hid_motion_read(native, s, max, now);
        if (!n) {
            // Ring-Con 拆分下若另一侧还没上线，给出 0 让下面回退到全局融合器；
            // FullKey/Handheld（-1）先试右手柄再试左手柄。
            int first = side == 0 ? RINGCON_SIDE_LEFT : RINGCON_SIDE_RIGHT;
            n = ringcon_hid_motion_read(first, s, max, now);
            if (!n && side == 2) n = ringcon_hid_motion_read(RINGCON_SIDE_LEFT, s, max, now);
        }
    }
    if (!n && running && input_motion_enabled()) n = motion_read(motion_global(), s, max, now);
    if (!n) {
        static const MotionState rest = {.acc = {0, 0, -1}, .dir = {1, 0, 0, 0, 1, 0, 0, 0, 1}};
        for (int i = 0; i < max; i++) s[i] = rest;
    } else
        for (int i = n; i < max; i++) s[i] = s[n - 1];
    static volatile int32_t first_rest, first_live;
    if (!n && running) once(&first_rest, "hid: six-axis read with no motion samples: at rest (%u states)", (uint32_t)max);
    if (n) once(&first_live, "hid: first six-axis read with live motion (%u samples)", (uint32_t)n);
    // 《健身环大冒险》适配：只对“左手/腿部固定带”一侧打印绑腿页面的六轴诊断。
    // native 是 handle 解析出的物理侧：Ring-Con 拆分下 Player2(id=1)、JoyLeft、
    // JoyDual 左半都会落到 RINGCON_SIDE_LEFT，正好是绑在左大腿上的那只手柄。
    if (native == RINGCON_SIDE_LEFT) six_leg_diag(*h, s, max, n);
    return max;
}

// 《健身环大冒险》适配：打印前 8 次六轴调用，确认游戏查询 Player2(id=1) 时
// handle 没有漏掉、返回的是左手 Joy-Con 的实时重力加速度而不是全 0 的静止数据。
static void six_log_read(uint32_t handle, const MotionState *s, int n, const char *fn) {
    static volatile int32_t logs;
    if (!s || n <= 0 || plat_xadd32(&logs, 1) >= 8) return;
    int side = six_handle_side(handle);
    int native = six_native_side(handle, side);
    rt_log("[HLE_INFO] hid: %s handle=%#x (side=%d, native=%s) -> %d samples, "
           "accel=(%.3f, %.3f, %.3f), gyro=(%.3f, %.3f, %.3f)",
           fn, handle, side,
           native == RINGCON_SIDE_LEFT ? "left" : native == RINGCON_SIDE_RIGHT ? "right" : "none",
           n, (double)s[0].acc[0], (double)s[0].acc[1], (double)s[0].acc[2],
           (double)s[0].gyro[0], (double)s[0].gyro[1], (double)s[0].gyro[2]);
}

// Result detail::GetSixAxisSensorStates(int *count, SixAxisSensorState *out, int max, const SixAxisSensorHandle &)
static void ov_six_states(Cpu *c) {
    int32_t *count = arg_p(c, 0);
    if (!count) rt_fatal("nn::hid::detail::GetSixAxisSensorStates: null count");
    MotionState *out = arg_p(c, 1);
    const uint32_t *hp = arg_p(c, 3);
    *count = six_fill(out, (int)arg_x(c, 2), hp, "GetSixAxisSensorStates");
    if (hp) six_log_read(*hp, out, *count, "GetSixAxisSensorStates");
    ret_x(c, 0);
}

// Result detail::GetSixAxisSensorState(SixAxisSensorState *out, const SixAxisSensorHandle &)
static void ov_six_state(Cpu *c) {
    MotionState *out = arg_p(c, 0);
    const uint32_t *hp = arg_p(c, 1);
    six_fill(out, 1, hp, "GetSixAxisSensorState");
    if (hp) six_log_read(*hp, out, 1, "GetSixAxisSensorState");
    ret_x(c, 0);
}

HOST_OVERRIDE("_ZN2nn3hid14InitializeNpadEv", ov_initialize_npad);
HOST_OVERRIDE("_ZN2nn3hid22SetSupportedNpadIdTypeEPKjm", ov_supported_ids);
HOST_OVERRIDE("_ZN2nn3hid24SetSupportedNpadStyleSetENS_4util10BitFlagSetILi32ENS0_12NpadStyleTagEEE", ov_supported_styles);
HOST_OVERRIDE("_ZN2nn3hid15GetNpadStyleSetERKj", ov_style_set);
// 《健身环大冒险》适配：手柄颜色查询。SDK 实现会读 HID 共享内存并在“未连接/颜色未就绪”时
// 返回 0x58cca，包装层随即 NN_ABORT（本次崩溃点 sdk+0x355f1c）。宿主实现直接给出颜色并返回 0。
HOST_OVERRIDE("_ZN2nn3hid22GetNpadControllerColorEPNS0_19NpadControllerColorERKj", ov_controller_color);
// GetNpadJoyConColor 是同类的单色/双色查询（2 参数形式，mangled 长度 18）。如果 RFA 的 SDK
// 实际使用的是“两个颜色输出 + NpadIdType”的新变体（mangled 名不同），这条 override 不会命中，
// 那种路径由 ipc_hid.c 里 sdk GOT 0x11E4350 的宿主 getter 兜底。
HOST_OVERRIDE("_ZN2nn3hid18GetNpadJoyConColorEPNS0_19NpadControllerColorERKj", ov_controller_color);
HOST_OVERRIDE("_ZN2nn3hid13GetNpadStatesEPNS0_16NpadFullKeyStateEiRKj", ov_states_full_key);
HOST_OVERRIDE("_ZN2nn3hid13GetNpadStatesEPNS0_16NpadJoyDualStateEiRKj", ov_states_joy_dual);
HOST_OVERRIDE("_ZN2nn3hid13GetNpadStatesEPNS0_16NpadJoyLeftStateEiRKj", ov_states_joy_left);
HOST_OVERRIDE("_ZN2nn3hid13GetNpadStatesEPNS0_17NpadJoyRightStateEiRKj", ov_states_joy_right);
HOST_OVERRIDE("_ZN2nn3hid13GetNpadStatesEPNS0_17NpadHandheldStateEiRKj", ov_states_handheld);
HOST_OVERRIDE("_ZN2nn3hid12GetNpadStateEPNS0_16NpadFullKeyStateERKj", ov_state_full_key);
HOST_OVERRIDE("_ZN2nn3hid12GetNpadStateEPNS0_17NpadHandheldStateERKj", ov_state_handheld);
HOST_OVERRIDE("_ZN2nn3hid12GetNpadStateEPNS0_16NpadJoyDualStateERKj", ov_state_joy_dual);
HOST_OVERRIDE("_ZN2nn3hid12GetNpadStateEPNS0_16NpadJoyLeftStateERKj", ov_state_joy_left);
HOST_OVERRIDE("_ZN2nn3hid12GetNpadStateEPNS0_17NpadJoyRightStateERKj", ov_state_joy_right);
HOST_OVERRIDE("_ZN2nn3hid21InitializeTouchScreenEv", ov_initialize_touch);
HOST_OVERRIDE("_ZN2nn3hid20GetTouchScreenStatesILm16EEEiPNS0_16TouchScreenStateIXT_EEEi", ov_touch_states);
HOST_OVERRIDE("_ZN2nn3hid18SetNpadJoyHoldTypeENS0_15NpadJoyHoldTypeE", ov_hold_type);
HOST_OVERRIDE("_ZN2nn3hid14DisconnectNpadERKj", ov_disconnect);
HOST_OVERRIDE("_ZN2nn3hid21ShowControllerSupportEPNS0_27ControllerSupportResultInfoERKNS0_20ControllerSupportArgE",
              ov_controller_support);
HOST_OVERRIDE("_ZN2nn3hid15InitializeMouseEv", ov_initialize_mouse);
HOST_OVERRIDE("_ZN2nn3hid18InitializeKeyboardEv", ov_initialize_keyboard);
HOST_OVERRIDE("_ZN2nn3hid14GetMouseStatesEPNS0_10MouseStateEi", ov_mouse_states);
HOST_OVERRIDE("_ZN2nn3hid16GetKeyboardStateEPNS0_13KeyboardStateE", ov_keyboard_state);
HOST_OVERRIDE("_ZN2nn3hid25GetVibrationDeviceHandlesEPNS0_21VibrationDeviceHandleEiRKjNS_4util10BitFlagSetILi32ENS0_"
              "12NpadStyleTagEEE", ov_vibration_handles);
HOST_OVERRIDE("_ZN2nn3hid23GetSixAxisSensorHandlesEPNS0_19SixAxisSensorHandleEiRKjNS_4util10BitFlagSetILi32ENS0_"
              "12NpadStyleTagEEE", ov_six_axis_handles);
HOST_OVERRIDE("_ZN2nn3hid6detail25InitializeVibrationDeviceERKNS0_21VibrationDeviceHandleE", ov_vib_init);
HOST_OVERRIDE("_ZN2nn3hid6detail18SendVibrationValueERKNS0_21VibrationDeviceHandleERKNS0_14VibrationValueE", ov_vib_send);
HOST_OVERRIDE("_ZN2nn3hid6detail19SendVibrationValuesEPKNS0_21VibrationDeviceHandleEPKNS0_14VibrationValueEi",
              ov_vib_send_many);
HOST_OVERRIDE("_ZN2nn3hid6detail23GetActualVibrationValueEPNS0_14VibrationValueERKNS0_21VibrationDeviceHandleE",
              ov_vib_actual);
HOST_OVERRIDE("_ZN2nn3hid6detail22GetVibrationDeviceInfoEPNS0_19VibrationDeviceInfoERKNS0_21VibrationDeviceHandleE",
              ov_vib_info);
HOST_OVERRIDE("_ZN2nn3hid6detail24IsVibrationDeviceMountedEPbRKNS0_21VibrationDeviceHandleE", ov_vib_mounted);
HOST_OVERRIDE("_ZN2nn3hid6detail20IsVibrationPermittedEPb", ov_vib_permitted);
HOST_OVERRIDE("_ZN2nn3hid6detail15PermitVibrationEb", ov_vib_permit);
HOST_OVERRIDE("_ZN2nn3hid6detail18StartSixAxisSensorERKNS0_19SixAxisSensorHandleE", ov_six_start);
HOST_OVERRIDE("_ZN2nn3hid6detail17StopSixAxisSensorERKNS0_19SixAxisSensorHandleE", ov_six_stop);
HOST_OVERRIDE("_ZN2nn3hid6detail22GetSixAxisSensorStatesEPiPNS0_18SixAxisSensorStateEiRKNS0_19SixAxisSensorHandleE",
              ov_six_states);
HOST_OVERRIDE("_ZN2nn3hid6detail21GetSixAxisSensorStateEPNS0_18SixAxisSensorStateERKNS0_19SixAxisSensorHandleE",
              ov_six_state);
