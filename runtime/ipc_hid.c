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
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "host.h"
#include "ipc.h"
#include "platform/platform.h"

#define HID_SHARED_SIZE 0x40000u   // nn::hid::detail::SharedMemoryFormat（yuzu 静态断言 0x40000）
#define HID_PERM_RW 3u
#define HID_STYLE_FULL_KEY 1u      // NpadStyleSet::Fullkey = 1<<0
#define HID_STYLE_JOY_DUAL 4u      // NpadStyleSet::JoyDual = 1<<2（不是 0x10；0x10 是 JoyRight）

// nn::hid::detail::SharedMemoryFormat 中 NPad 段的偏移/尺寸（yuzu shared_memory_format.h）：
//   npad            0x9A00，每个 NpadSharedMemoryEntry 0x5000，共 10 个
//   NpadInternalState 内各 Lifo 偏移（每个 Lifo 0x350：头 0x20 + 17 * 0x30 条目）：
//     fullkey 0x28, handheld 0x378, joy_dual 0x6C8, joy_left 0xA18, joy_right 0xD68
//   DeviceType 0x4188，SystemProperties 0x4190（6 个 SixAxis Lifo 各 0x708 之后）。
#define HID_NPAD_BASE 0x9A00u
#define HID_NPAD_ENTRY 0x5000u
#define HID_NPAD_FULLKEY_LIFO 0x28u
#define HID_NPAD_HANDHELD_LIFO 0x378u
#define HID_NPAD_JOY_DUAL_LIFO 0x6C8u
#define HID_NPAD_JOY_LEFT_LIFO 0xA18u
#define HID_NPAD_JOY_RIGHT_LIFO 0xD68u
#define HID_NPAD_DEVICE_TYPE 0x4188u
#define HID_NPAD_SYSTEM_PROPERTIES 0x4190u

typedef struct {
    uint8_t *shared;               // guest 可见的 0x40000 字节共享内存
    uint32_t style_set;            // 游戏最近一次 SetSupportedNpadStyleSet 的值
} HidState;

static HidState g_hid = {.style_set = HID_STYLE_JOY_DUAL};
static PlatMutex g_lock = PLAT_MUTEX_INIT;

static void hid_applet_handler(IpcSession *s, const IpcRequest *rq, IpcResponse *rs);
static void hid_dummy_handler(IpcSession *s, const IpcRequest *rq, IpcResponse *rs);

// 向共享内存写小端整数。直接 memcpy，避免对未对齐的 guest 地址做 *(uint32_t*) 访问。
static void hid_poke32(uint8_t *p, uint32_t off, uint32_t v) { memcpy(p + off, &v, sizeof v); }
static void hid_poke64(uint8_t *p, uint32_t off, uint64_t v) { memcpy(p + off, &v, sizeof v); }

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

// 《健身环大冒险》在硬件上强制使用双 Joy-Con（右手 Ring-Con、左手腿部固定带），
// 即 NpadStyleTag 的 JoyDual 位。注意位掩码来自 pineapple-src/src/core/hid/hid_types.h：
//   Fullkey=1<<0=0x01, Handheld=1<<1=0x02, JoyDual=1<<2=0x04,
//   JoyLeft=1<<3=0x08, JoyRight=1<<4=0x10。
// 0x58cca 是 HID 模块的 ResultNpadNotConnected(710)，就是因为之前只给了 FullKey 位。
static void hid_init_shared(uint8_t *p) {
    uint8_t *e = p + HID_NPAD_BASE;                 // Player1 的 NpadSharedMemoryEntry
    hid_poke32(e, 0x00, HID_STYLE_JOY_DUAL);        // style_tag = JoyDual(0x04)
    hid_poke32(e, 0x04, 0);                         // NpadJoyAssignmentMode::Dual
    hid_poke32(e, 0x08, 0);                         // FullKeyColor.attribute = Ok
    hid_poke32(e, 0x14, 0);                         // JoyColor.attribute = Ok
    // JoyDual 当前样本：连接 + 左右 Joy-Con 都连接（0x15）。
    hid_init_lifo(e + HID_NPAD_JOY_DUAL_LIFO, 0x15);
    // 同时填左/右单手柄 LIFO，部分 SDK 会回退查询这两种样式。
    hid_init_lifo(e + HID_NPAD_JOY_LEFT_LIFO, 0x05);
    hid_init_lifo(e + HID_NPAD_JOY_RIGHT_LIFO, 0x11);
    // DeviceType: joycon_left(bit4) | joycon_right(bit5) = 0x30；
    // SystemProperties: is_vertical/use_plus/use_minus/use_directional_buttons = 0xF000。
    hid_poke32(e, HID_NPAD_DEVICE_TYPE, 0x30);
    hid_poke64(e, HID_NPAD_SYSTEM_PROPERTIES, 0xF000);
    rt_log("[HLE_INFO] hid: initialized Player1 as JoyDual (Left + Right Joy-Con connected)");
}

// 分配（只分配一次）并返回 HID 共享内存。mem_kernel_alloc 返回 guest 可见、已清零的页面；
// hid_init_shared 随后写入合法的 Npad 连接状态，客户端 svcMapSharedMemory 后即可读取。
static uint8_t *hid_shared(void) {
    plat_mutex_lock(&g_lock);
    if (!g_hid.shared) {
        void *p = mem_kernel_alloc(HID_SHARED_SIZE, 0x1000);
        if (!p) {
            plat_mutex_unlock(&g_lock);
            rt_fatal("hid: cannot allocate %#x bytes of shared memory", HID_SHARED_SIZE);
        }
        memset(p, 0, HID_SHARED_SIZE);
        hid_init_shared(p);
        g_hid.shared = p;
        rt_log("[HLE_INFO] hid: shared memory 0x%x bytes at %#llx (Npad state initialized, guest-visible)",
               HID_SHARED_SIZE, (unsigned long long)(uintptr_t)p);
    }
    uint8_t *p = g_hid.shared;
    plat_mutex_unlock(&g_lock);
    return p;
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
static void hid_return_event(IpcResponse *rs, const char *what) {
    uint32_t hw = kern_event_new();
    kern_event_signal(hw);
    uint32_t hr = kern_event_readable(hw);
    kern_handle_close(hw);
    rs->copy[rs->ncopy++] = hr;
    rt_log("[HLE_INFO] hid: %s -> event handle=%#x (signaled once)", what, hr);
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
    // 每条激活命令只打印一次，避免游戏每帧重复调用时刷屏。
    static volatile int32_t log_debug_pad, log_touch, log_mouse, log_keyboard, log_ids, log_npad, log_style;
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
        hid_return_event(rs, "AcquireNpadStyleSetUpdateEventHandle");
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
    case 122: case 123: case 124: case 125:   // JoyAssignment / Merge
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
