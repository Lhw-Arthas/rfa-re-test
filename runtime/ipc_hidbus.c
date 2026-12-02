// 《健身环大冒险》适配：hidbus（Joy-Con 扩展总线 / 健身环）后端。
//
// Ring Fit 通过 "hidbus" 服务访问右侧 Joy-Con 上的 Ring-Con：
//   cmd 1  GetBusHandle(npad_id, bus_type)                  -> bool valid + BusHandle
//   cmd 2  IsExternalDeviceConnected(BusHandle)             -> bool
//   cmd 3  Initialize(BusHandle, aruid)                     -> 建立扩展设备
//   cmd 4  Finalize(BusHandle, aruid)
//   cmd 5  EnableExternalDevice(enable, BusHandle, inval, aruid)
//   cmd 6  GetExternalDeviceId(BusHandle)                   -> u32 0x20 (Ring-Con)
//   cmd 7  SendCommandAsync(BusHandle, InBuffer)            -> 异步命令，回复由 cmd 8 取
//   cmd 8  GetSendCommandAsynceResult(BusHandle, OutBuffer) -> u64 长度 + 回复字节
//   cmd 9  SetEventForSendCommandAsycResult(BusHandle)      -> copy event
//   cmd 10 GetSharedMemoryHandle()                          -> 0x1000 共享内存 copy handle
//   cmd 11 EnableJoyPollingReceiveMode(...)                 -> 把 Ring-Con 压力值写进 transfer memory
//   cmd 12 DisableJoyPollingReceiveMode(BusHandle)
//   cmd 14 SetStatusManagerType(u32)
//
// 本实现即使没有真实蓝牙也能完成握手：BusHandle 由服务按 (player_number, bus_type) 分配；
// Initialize 后立即报告“已连接”；SendCommandAsync/GetSendCommandAsynceResult 按
// pineapple-src/ring_controller.cpp 的命令表返回固件版本、设备 ID、标定值、计数等静态回复。
// JoyPolling 的 transfer memory 由 8 ms 后台线程持续追加样本：原装蓝牙 Ring-Con 在线时
// 写入真实挤压/拉开力度，否则写 idle=2280，游戏不会因为空数据或采样号不前进而卡死。
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cfg.h"
#include "host.h"
#include "ipc.h"
#include "platform/platform.h"
#include "ringcon_hid.h"   // 原装蓝牙 Ring-Con 的实时压力值

// 《健身环大冒险》适配：键盘辅助双保险（空格 = 满格推压 / PageUp = 满格拉伸）。
// 只在 Windows 构建启用；其它平台保持“物理 Ring-Con 或静态 idle”的原有行为。
// Windows 头文件放在项目头之后，避免 min/max 宏污染项目代码。
#if defined(_WIN32)
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0601
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include "input_win.h"   // gfx_window_handle：判断游戏窗口是否在前台
#endif

// 《健身环大冒险》适配：高频手柄诊断默认关闭，只有 XC3_HID_DIAG=1（环境变量或 xc3.ini
// 的同名键）才输出。hidbus 的轮询写入线程每秒都会检查一次 diag，格式化一整行 11 槽位
// 环形缓冲会让这个 125 Hz 线程多做一次字符串/整数格式化并写日志；设备连接/错误等
// 一次性日志不受影响。
static int hid_diag_on(void) {
    static int on = -1;   // -1 = 还没读过配置
    if (on < 0) {
        const char *e = cfg_get("XC3_HID_DIAG");
        on = e && *e && strcmp(e, "0") && strcmp(e, "off") && strcmp(e, "OFF");
    }
    return on;
}

#define HIDBUS_SHARED_SIZE 0x1000u
#define HIDBUS_MAX_DEVICES 0x13u
#define HIDBUS_ENTRY_SIZE 0x80u
#define HIDBUS_DEVICE_ID_RINGCON 0x20u
// 《健身环大冒险》适配（与 pineapple-src hidbus/stubbed.cpp 对齐）：非 Ring-Con 的
// 外部设备总线返回 0xFF（HidbusStubbed::GetDeviceId），并保持“未连接”状态。
#define HIDBUS_DEVICE_ID_STUBBED 0xFFu

// JoyEnableSixAxisDataAccessor 的布局（sdk.i64 的
// nn::hidbus::detail::GetJoyPollingReceivedData @0x710036C6F0 与
// GetJoyEnableSixAxisPollingDataAccessor @0x710036D140 反编译核对）：
//   header 0x30 字节：result@0x00 / latest_entry@0x20 / total_entries@0x28
//   entry 0x20 字节 × 11：sampling_number@0x00 / RingConData[8]@0x08 /
//                         out_size@0x10 / polling_data.sampling_number@0x18
// SDK 读取时用 (latest_entry + 12 - count) % 11 作为窗口起点，并**要求窗口内
// 相邻条目的 polling sampling_number 恰好 +1**（sdk+0x36c8c0 的 SUB/CMP #1）。
// 因此服务端必须把 11 个条目全部写满并保持它们是一个连续环，否则窗口一旦
// 覆盖到未写槽位/断点，SDK 的读取循环就会一直重试（主线程 pc 停在
// sdk+0x36d140 / lr=sdk+0x36c814 的就是这个循环）。
#define HIDBUS_ACCESSOR_HEADER 0x30u
#define HIDBUS_ACCESSOR_ENTRY 0x20u
#define HIDBUS_ACCESSOR_ENTRIES 11u
#define HIDBUS_ACCESSOR_SIZE 0x190u

// Ring-Con 轮询数据（RingConData.data）的数值约定：
// 游戏把 transfer memory 里的值当作“设备原始压力值”，并用 hidbus 命令回复里的
// 标定（静止约 2280、有效行程约 ±2500）解释它。原生驱动给出的是 -1..1 的归一化
// 力度，这里映射回 2280 ± 2500，与 pineapple ring_controller.cpp 的
// RingController::GetSensorValue（idle_value=2280、range=2500）完全一致。
#define RINGCON_IDLE_VALUE 2280
#define RINGCON_RANGE 2500

// 默认用户标定字节（与 pineapple-src ring_controller.h 的 user_calibration 一致）：
//   os_max {2500, crc 228}, hk_max {-2500, crc 239}, zero {2280, crc 225}
// 游戏进入新冒险/角色创建时会先 SaveCalData 再 ReadUserCal 校验；保存命令会覆盖这组值。
static const uint8_t k_default_user_cal[12] = {
    0xc4, 0x09, 0xe4, 0x00,   // 2500, 228
    0x3c, 0xf6, 0xef, 0x00,   // -2500, 239
    0xe8, 0x08, 0xe1, 0x00,   // 2280, 225
};

// pineapples-src ring_controller.cpp 的命令码（小端 u32）。
enum {
    RINGCON_GET_FIRMWARE = 0x00020000u,
    RINGCON_READ_ID = 0x00020100u,
    RINGCON_JOY_POLLING = 0x00020101u,
    RINGCON_C20105 = 0x00020105u,
    RINGCON_READ_UNK_CAL = 0x00020504u,
    RINGCON_READ_FACTORY_CAL = 0x00020a04u,
    RINGCON_READ_USER_CAL = 0x00021a04u,
    RINGCON_READ_REP_COUNT = 0x00023104u,
    RINGCON_READ_TOTAL_PUSH = 0x00023204u,
    RINGCON_RESET_REP_COUNT = 0x04013104u,
    RINGCON_SAVE_CAL_DATA = 0x10011a04u,
};

typedef struct {
    uint64_t handle;         // 最近一次 GetBusHandle 返回的 BusHandle
    uint8_t initialized;     // Initialize 成功后为 1
    uint8_t enabled;         // EnableExternalDevice
    uint8_t polling;         // EnableJoyPollingReceiveMode
    uint8_t reserved;
    uint32_t polling_mode;   // JoyPollingMode
    uint64_t tmem_addr;      // transfer memory 的原始 guest 地址（tm->addr 快照，已校验页对齐）
    uint64_t tmem_size;
    // 《健身环大冒险》适配（2026-12-02，修复“推压 Ring-Con 没反应”）：
    // 客户端传入的是 transfer memory 的**内核句柄**，不是地址；句柄必须在每次使用时
    // 通过 kern_handle_get(..., KERN_TMEM) 重新解析。旧实现缓存 IpcTransferMemory*
    // 裸指针，而 ipc.c 的 ipc_handle_closed() 会在客户端 CloseHandle 时 free() 这个
    // 对象，8 ms 写入线程随后读取的就是已释放内存（use-after-free）。实机日志里
    // “transfer memory 0x10000002b+0x1000 is not writable” 中的 0x10000002b 既没有
    // 4 KiB 对齐、也不在 guest 堆范围内，正是“句柄/垃圾值被当成地址”的典型特征。
    // 现在只保存句柄 + 两个经过页对齐/范围/可读性校验的地址快照：
    //   - 任何非页对齐/越界的值都不会被当作写入目标；
    //   - 句柄失效（CloseHandle 后）时回退到最近一次确认有效的映射副本或源地址，
    //     合法地址（如 0x13eae6000）绝不会被无效句柄覆盖成 0/垃圾值。
    uint32_t tmem_handle;    // 客户端传入的 transfer memory 内核句柄（0 = 尚未解析成功）
    uint32_t tmem_pad;       // 对齐填充，保证后面的 64 位字段自然对齐
    uint64_t tmem_mapped;    // 客户端真正读写的映射副本地址快照（0 = 未知/非法）
    uint32_t command;        // 最近一次 Ring-Con 命令
    // 《健身环大冒险》适配：用户标定（ReadUserCal 回复 / SaveCalData 写入）。
    // yuzu 的 RingController 在 SaveCalData 时把 payload 里的 3 个 {s16 value, u16 crc}
    // 保存下来，之后 ReadUserCal 原样返回；否则“写入→回读校验”会失败。
    // 本作的流程正是 SaveCalData(0x10011A04) 之后立刻 ReadUserCal(0x00021A04) 比对，
    // 固定回复默认值会让游戏提示 “Ring-Con 写入错误”。
    uint8_t user_cal[12];    // 3 × {value s16, crc u16}，小端原始字节
    uint8_t reply[64];
    uint32_t reply_size;
    uint32_t event_w;        // SetEventForSendCommandAsycResult 的服务端可写事件句柄
} HidbusSlot;

static HidbusSlot g_slots[HIDBUS_MAX_DEVICES];
static uint8_t *g_shared;                  // 0x1000 字节 hidbus StatusManager
static PlatMutex g_lock = PLAT_MUTEX_INIT;

static void poke32(uint8_t *p, uint32_t off, uint32_t v) { memcpy(p + off, &v, 4); }
static void poke64(uint8_t *p, uint32_t off, uint64_t v) { memcpy(p + off, &v, 8); }
static uint64_t peek64(const uint8_t *p, uint32_t off) {
    uint64_t v;
    memcpy(&v, p + off, 8);
    return v;
}

// BusHandle 位域（与 yuzu hidbus.h 一致）：abstracted_pad_id:0..31, internal_index:32..39,
// player_number:40..47, bus_type_id:48..55, is_valid:56。
static uint64_t make_bus_handle(unsigned slot, uint8_t npad_id, uint8_t bus_type) {
    return (uint64_t)(slot & 0xff) |
           ((uint64_t)(slot & 0xff) << 32) |
           ((uint64_t)npad_id << 40) |
           ((uint64_t)bus_type << 48) |
           ((uint64_t)1 << 56);
}

static unsigned handle_slot(uint64_t h) { return (unsigned)((h >> 32) & 0xff); }
static uint8_t handle_npad(uint64_t h) { return (uint8_t)((h >> 40) & 0xff); }
static uint8_t handle_bus(uint64_t h) { return (uint8_t)((h >> 48) & 0xff); }
static int handle_valid(uint64_t h) { return ((h >> 56) & 1) != 0 && handle_slot(h) < HIDBUS_MAX_DEVICES; }

// 《健身环大冒险》适配（与 pineapple-src hidbus.cpp::Initialize 对齐）：
// 只有**第一个分配到的总线句柄**（internal_index == 0，日志里是 Player1 的
// RightJoyRail，也就是插着健身环的那条滑轨）才是真正的 Ring-Con；其余总线
// （第二个 GetBusHandle 请求，例如 npad=1/bus=0）在参考实现里是 HidbusStubbed：
//   - GetExternalDeviceId 返回 0xFF
//   - IsExternalDeviceConnected / 共享内存 is_connected 一直是 false
//   - EnableExternalDevice 不会让它变成“可用设备”
//   - EnableJoyPollingReceiveMode 不写 transfer memory
// 实机日志里游戏在检测到第一个 Ring-Con 之后又创建了 (npad=1,bus=0) 的句柄，
// 并对它调用 EnableJoyPollingReceiveMode + 每帧 GetJoyPollingReceivedData(..., 9)。
// 旧实现把这条本不存在的外部设备也伪装成 Ring-Con 并持续喂数据；SDK 于是去
// 读一条不该存在的轮询总线。按参考实现把它标成“未连接”，游戏就不会再走
// 这条读取路径（xc3.log 里主线程卡死在 sdk+0x36d140 的现场正是 index=1）。
static int slot_is_ringcon(unsigned index) { return index == 0; }

// 初始化 hidbus 共享内存。每个 entry 0x80（与 pineapple-src hidbus.h 的
// HidbusStatusManagerEntry 一致）：
//   +0 is_connected, +4 is_connected_result, +8 is_enabled, +9 is_in_focus,
//   +A is_polling_mode, +C polling_mode。游戏按 BusHandle.internal_index 读取对应 entry。
// 与 yuzu 一致：共享内存创建时所有条目都是“未连接”；Initialize 之后由服务端把
// 真正激活的条目改成 is_connected = true（非 Ring-Con 的 stub 总线保持 false）。
static uint8_t *hidbus_shared(void) {
    plat_mutex_lock(&g_lock);
    if (!g_shared) {
        g_shared = mem_kernel_alloc(HIDBUS_SHARED_SIZE, 0x1000);
        memset(g_shared, 0, HIDBUS_SHARED_SIZE);
        for (unsigned i = 0; i < HIDBUS_MAX_DEVICES; i++) {
            uint8_t *e = g_shared + i * HIDBUS_ENTRY_SIZE;
            e[0] = 0;                    // is_connected：Initialize 后再置 1
            poke32(e, 4, 0);             // ResultSuccess
            e[8] = 0;                    // is_enabled
            e[9] = 0;                    // is_in_focus
            e[10] = 0;                   // is_polling_mode
            poke32(e, 0x0c, 0);          // polling_mode
        }
        rt_log("[HLE_INFO] hidbus: shared memory 0x%x bytes at %#llx (entries start disconnected; "
               "Initialize activates the Ring-Con bus)", HIDBUS_SHARED_SIZE,
               (unsigned long long)(uintptr_t)g_shared);
    }
    uint8_t *p = g_shared;
    plat_mutex_unlock(&g_lock);
    return p;
}

static void update_entry(const HidbusSlot *slot, unsigned index) {
    if (!g_shared || index >= HIDBUS_MAX_DEVICES) return;
    uint8_t *e = g_shared + index * HIDBUS_ENTRY_SIZE;
    // 只有 internal_index 0 且 Initialize 成功的总线才是“已连接的 Ring-Con”。
    uint8_t ring = slot && slot->initialized && slot_is_ringcon(index) ? 1 : 0;
    e[0] = ring;                     // is_connected
    poke32(e, 4, 0);                 // is_connected_result = ResultSuccess
    e[8] = ring && slot->enabled ? 1 : 0;   // is_enabled
    e[9] = 1;                        // is_in_focus
    e[10] = ring && slot->polling ? 1 : 0;  // is_polling_mode
    poke32(e, 0x0c, ring ? slot->polling_mode : 0);
}

static HidbusSlot *slot_for_handle(uint64_t h) {
    if (!handle_valid(h)) return NULL;
    unsigned i = handle_slot(h);
    if (g_slots[i].handle != h) return NULL;
    return &g_slots[i];
}

static HidbusSlot *find_or_make_slot(uint8_t npad_id, uint8_t bus_type, uint64_t *out_handle) {
    for (unsigned i = 0; i < HIDBUS_MAX_DEVICES; i++) {
        if (g_slots[i].handle && handle_npad(g_slots[i].handle) == npad_id &&
            handle_bus(g_slots[i].handle) == bus_type) {
            *out_handle = g_slots[i].handle;
            return &g_slots[i];
        }
    }
    for (unsigned i = 0; i < HIDBUS_MAX_DEVICES; i++) {
        if (g_slots[i].handle) continue;
        if (g_slots[i].event_w) kern_handle_close(g_slots[i].event_w);
        memset(&g_slots[i], 0, sizeof g_slots[i]);
        memcpy(g_slots[i].user_cal, k_default_user_cal, sizeof g_slots[i].user_cal);
        g_slots[i].handle = make_bus_handle(i, npad_id, bus_type);
        *out_handle = g_slots[i].handle;
        return &g_slots[i];
    }
    *out_handle = 0;
    return NULL;
}

// --- 输出缓冲区/输入缓冲区 ---------------------------------------------------------------
static const IpcBuffer *write_buffer(const IpcRequest *rq, unsigned index) {
    if (index < rq->nb && rq->b[index].size) return &rq->b[index];
    if (index < rq->nc) return &rq->c[index];
    return NULL;
}

static int read_buffer(const IpcRequest *rq, unsigned index, IpcBuffer *out) {
    if (index < rq->na && rq->a[index].size) *out = rq->a[index];
    else if (index < rq->nx && rq->x[index].size) *out = rq->x[index];
    else if (index < rq->nw && rq->w[index].size) *out = rq->w[index];
    else return 0;
    return 1;
}

static void write_bytes(const IpcBuffer *b, const void *data, uint64_t n, const char *what) {
    if (!b || !n) return;
    uint64_t bytes = n;
    if (bytes > b->size) bytes = b->size;
    if (!bytes || !plat_mem_readable(b->addr, bytes)) {
        rt_log("[HLE_WARN] hidbus: %s output buffer %#llx+%#llx is not writable", what,
               (unsigned long long)(b ? b->addr : 0), (unsigned long long)bytes);
        return;
    }
    memcpy((void *)(uintptr_t)b->addr, data, (size_t)bytes);
}

// 客户端 svcMapSharedMemory(0x13)/svcMapTransferMemory(0x51) 完成后由 ipc.c 回调。
// 本运行时的映射不是物理页别名，而是把源缓冲区复制到客户端地址一次（见 ipc.h 的
// IpcTransferMemory 说明）。hidbus 的状态字段（is_connected / is_enabled /
// is_polling_mode / polling_mode）要在 Initialize、EnableExternalDevice、
// EnableJoyPollingReceiveMode 之后继续更新，因此必须像 hid 共享内存那样把
// g_shared 切到客户端副本；否则游戏永远读到映射瞬间的旧值（polling 位一直是 0，
// SDK 可能因此不读 transfer memory 里的 Ring-Con 采样）。
// 客户端（SDK）可能在映射后把副本清零，所以这里再把已 Initialize 的槽位状态重写一遍。
static void hidbus_on_mapped(void *ctx, uint64_t addr) {
    (void)ctx;
    plat_mutex_lock(&g_lock);
    g_shared = (uint8_t *)(uintptr_t)addr;
    for (unsigned i = 0; i < HIDBUS_MAX_DEVICES; i++)
        if (g_slots[i].handle && g_slots[i].initialized) update_entry(&g_slots[i], i);
    plat_mutex_unlock(&g_lock);
    rt_log("[HLE_INFO] hidbus: client mapped the status manager at %#llx; shared view switched",
           (unsigned long long)addr);
}

static void return_shmem(IpcResponse *rs) {
    uint8_t *p = hidbus_shared();
    IpcTransferMemory *t = calloc(1, sizeof *t);
    if (!t) rt_fatal("hidbus: shared memory handle allocation");
    t->addr = (uint64_t)(uintptr_t)p;
    t->size = HIDBUS_SHARED_SIZE;
    t->perm = 3;
    // 映射完成后切到客户端副本（见 hidbus_on_mapped）。
    t->on_map = hidbus_on_mapped;
    uint32_t h = kern_handle_new(KERN_TMEM, t);
    rs->copy[rs->ncopy++] = h;
    rt_log("[HLE_INFO] hidbus: GetSharedMemoryHandle -> copy handle=%#x (%#llx+%#x)", h,
           (unsigned long long)(uintptr_t)p, HIDBUS_SHARED_SIZE);
}

// SetEventForSendCommandAsycResult：创建一个服务端可写事件并保存，客户端拿到 read copy。
// 先 signal 一次，避免“命令已经发出、事件还没创建”的竞态；之后每次 cmd 7 完成回复都会再 signal。
static void set_command_event(HidbusSlot *slot, IpcResponse *rs, const char *what) {
    if (!slot) return;
    if (slot->event_w) kern_handle_close(slot->event_w);
    uint32_t hw = kern_event_new();
    slot->event_w = hw;
    kern_event_signal(hw);
    uint32_t hr = kern_event_readable(hw);
    rs->copy[rs->ncopy++] = hr;
    rt_log("[HLE_INFO] hidbus: %s -> event handle=%#x (signaled once, further replies signal it)", what, hr);
}

// --- Ring-Con 回复 ------------------------------------------------------------------------
static void reply_u32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
static void reply_u16(uint8_t *p, uint16_t v) { memcpy(p, &v, 2); }

// 按 pineapple-src ring_controller.cpp 的静态回复构造。返回值写入 slot->reply。
static void make_ringcon_reply(HidbusSlot *slot) {
    uint8_t *r = slot->reply;
    memset(r, 0, sizeof slot->reply);
    slot->reply_size = 8;
    switch (slot->command) {
    case RINGCON_GET_FIRMWARE:   // FirmwareVersionReply: status, sub, main, pad
        reply_u32(r, 0);          // DataValid::Valid
        r[4] = 0x00;              // sub
        r[5] = 0x2c;              // main
        slot->reply_size = 8;
        break;
    case RINGCON_READ_ID: {      // ReadIdReply: status + 6 * u16
        static const uint16_t ids[6] = {8, 41, 22294, 19777, 13621, 8245};
        reply_u32(r, 0);
        for (unsigned i = 0; i < 6; i++) reply_u16(r + 4 + 2 * i, ids[i]);
        slot->reply_size = 16;
        break;
    }
    case RINGCON_C20105:         // Cmd020105Reply: status, data=1
        reply_u32(r, 0);
        r[4] = 1;
        slot->reply_size = 8;
        break;
    case RINGCON_READ_UNK_CAL:   // ReadUnkCalReply: status, u16 data=0
        reply_u32(r, 0);
        slot->reply_size = 8;
        break;
    case RINGCON_READ_FACTORY_CAL: {   // ReadFactoryCalReply: status + 4 * s32
        reply_u32(r, 0);
        int32_t cal[4] = {4900, -340, 2160, 2400};   // idle 2280, range 2500, deadzone 120
        memcpy(r + 4, cal, sizeof cal);
        slot->reply_size = 20;
        break;
    }
    case RINGCON_READ_USER_CAL: {      // ReadUserCalReply: status + 3 * {s16 value, u16 crc} + pad
        reply_u32(r, 0);
        // 《健身环大冒险》适配：返回最近一次 SaveCalData 写入的用户标定（初始为默认值），
        // 让游戏“写入→回读校验”通过。旧实现固定返回默认值，新冒险会提示写入错误。
        memcpy(r + 4, slot->user_cal, sizeof slot->user_cal);
        slot->reply_size = 20;
        break;
    }
    case RINGCON_READ_REP_COUNT:
    case RINGCON_READ_TOTAL_PUSH:
    case RINGCON_RESET_REP_COUNT:      // GetThreeByteReply: status, 3 bytes, crc
        reply_u32(r, 0);
        slot->reply_size = 8;
        break;
    case RINGCON_SAVE_CAL_DATA:        // StatusReply
        reply_u32(r, 0);
        slot->reply_size = 4;
        break;
    default:
        // 《健身环大冒险》适配（协议对齐）：pineapple-src ringcon.cpp 的 SetCommand
        // 成功命令表里没有 0x00020101（JoyPolling）及其它未列出的命令，yuzu 会把它们
        // 记为 Error 并返回 GetErrorReply()（status=BadCRC=1，8 字节）。之前这里给
        // 0x00020101 单独返回成功状态，与参考实现不符。
        // SendCommandAsync 在生成 reply 后会 signal 命令事件，客户端不会因为等回复卡死。
        reply_u32(r, 1);
        slot->reply_size = 8;
        break;
    }
}

// JoyEnableSixAxisDataAccessor（0x190）：header 0x30 + 11 个 0x20 条目
// （pineapple-src/src/core/hle/service/hid/hidbus/hidbus_base.h）：
//   DataAccessorHeader:            result@0x00, latest_entry@0x20, total_entries@0x28
//   JoyEnableSixAxisPollingEntry:  sampling_number@0x00, data[8]@0x08, out_size@0x10,
//                                  polling_data.sampling_number@0x18
// yuzu 每 15 ms 写一条新样本，并让 latest_entry 在 0..9 轮转（total_entries=10）。
// Enable 时先填满 0..9 号条目（sampling_number 1..10，latest_entry=9），保证客户端
// 第一次读取就是完整合法的历史缓冲；之后由 8 ms 后台线程持续追加真实 Ring-Con 力度。
//
// ---- 键盘辅助双保险（《健身环大冒险》适配，用户要求保留） --------------------------
//
// 即使物理 Ring-Con 没连上、或者现场校准失败，玩家仍然可以完成需要推压/拉伸的
// 动作（例如 3D 主菜单前的“推压进入”）：
//   Space  （VK_SPACE）按住 -> RingConData.data 直接写满格推压 3500
//   PageUp （VK_PRIOR）按住 -> RingConData.data 直接写满格拉伸 1100
// 只有在游戏窗口位于前台时生效（与 input_win.c 的 input_flight_key 相同的判定），
// 否则保持实时物理 Ring-Con 的校准后力值。两个数值是 RingConData 的原始轴：
// 静止 2280，3500 相当于 +1220（远高于游戏判定阈值），1100 相当于 -1180。
#define RINGCON_KB_SQUEEZE_VALUE 3500
#define RINGCON_KB_PULL_VALUE    1100

// 0 = 无键盘覆盖，1 = 满格推压，2 = 满格拉伸；只在状态跃迁时打印日志，
// 避免 8 ms 轮询线程刷屏（通过 plat_xchg32 原子交换并比较旧值）。
static volatile int32_t g_kb_override;

static int ringcon_keyboard_override(int16_t *out) {
#if defined(_WIN32)
    HWND w = gfx_window_handle();
    int mode = 0;
    if (w && w == GetForegroundWindow()) {
        // 两个键同时按住时推压优先；GetAsyncKeyState bit 15 = 当前按下。
        if (GetAsyncKeyState(VK_SPACE) & 0x8000)
            mode = 1;
        else if (GetAsyncKeyState(VK_PRIOR) & 0x8000)
            mode = 2;
    }
    int32_t prev = plat_xchg32(&g_kb_override, mode);
    if (mode != prev) {
        if (mode == 1)
            rt_log("[HLE_INFO] hidbus: keyboard Ring-Con override: Space held -> full squeeze "
                   "(RingConData=%d)", RINGCON_KB_SQUEEZE_VALUE);
        else if (mode == 2)
            rt_log("[HLE_INFO] hidbus: keyboard Ring-Con override: PageUp held -> full stretch "
                   "(RingConData=%d)", RINGCON_KB_PULL_VALUE);
        else
            rt_log("[HLE_INFO] hidbus: keyboard Ring-Con override released; back to the native "
                   "calibrated force");
    }
    if (mode == 1) {
        if (out) *out = RINGCON_KB_SQUEEZE_VALUE;
        return 1;
    }
    if (mode == 2) {
        if (out) *out = RINGCON_KB_PULL_VALUE;
        return 1;
    }
    return 0;
#else
    (void)out;
    return 0;
#endif
}

// 读取当前 Ring-Con 力度并映射到设备原始值轴：
//   normalized -1..1 -> idle(2280) ± range(2500)。
// 没有物理 Ring-Con（还没连上/拔掉）时返回 idle 值，保证游戏每 8 ms 仍能拿到
// sampling_number 递增的合法样本（否则 SDK 会以为轮询停了）。
// 键盘覆盖（空格/PageUp）优先级最高：命中时直接返回 3500 / 1100。
static int16_t ringcon_poll_value(int16_t *raw_out, float *norm_out, int *have_out) {
    int16_t raw = 0;
    float norm = 0.0f;
    int have = ringcon_hid_force(&raw, &norm);
    if (raw_out) *raw_out = raw;
    if (norm_out) *norm_out = norm;
    if (have_out) *have_out = have;

    int16_t kb = 0;
    if (ringcon_keyboard_override(&kb)) return kb;

    int32_t v = RINGCON_IDLE_VALUE;
    if (have) {
        float scaled = norm * (float)RINGCON_RANGE;
        v += (int32_t)(scaled >= 0.0f ? scaled + 0.5f : scaled - 0.5f);
    }
    if (v < -32768) v = -32768;
    if (v > 32767) v = 32767;
    return (int16_t)v;
}

// 把 8 字节 RingConData{status=0(Valid), data=s16, padding} 写进条目。
// 注意：只写 data/out_size，不碰 sampling_number 字段——序号由调用方按
// “数据先写、序号最后写”的顺序发布（SDK 把 entry+0x00 当 seqlock 用）。
static void store_ringcon_data(uint8_t *entry, int16_t force) {
    uint16_t uf = (uint16_t)force;
    uint8_t data[8] = {0, 0, 0, 0, (uint8_t)(uf & 0xFF), (uint8_t)(uf >> 8), 0, 0};
    memcpy(entry + 0x08, data, sizeof data);   // polling_data.data
    entry[0x10] = 8;                           // out_size = sizeof(RingConData)
}

// ---- SDK 侧 accessor 诊断（日志驱动调试用） -------------------------------------------
//
// 目的：把 SDK 自己保存的 accessor 指针读出来，和我们后台线程写入的 tmem
// 逐项比对，直接回答三个问题：
//   1) GetJoyEnableSixAxisPollingDataAccessor(index) 指向的是不是我们写的那块内存？
//      （sdk 客户端在 Enable 成功时由 SetTransferdBuffer 存下用户传进来的缓冲区地址）
//   2) header.total_entries / latest_entry 是否在前进？
//   3) SDK 读取窗口（latest 往前数 count 条，模 11）里的 polling sampling_number
//      是否始终恰好 +1？这是 sdk+0x36c8c0 处 SUB/CMP #1 的硬性要求，也是主线程
//      停在 sdk+0x36d140 重试循环的唯一原因候选。
//
// sdk.i64 依据：
//   GetJoyEnableSixAxisPollingDataAccessor @0x710036D140 返回
//   *(u64 *)(&byte_710125CFC0[8 * index + 0x50])；
//   byte_710125CFC0 在 sdk 模块内的偏移是 0x125CFC0（IDA 基址 0x7100000000），
//   所以运行期指针数组地址 = ldr_module("sdk")->base + 0x125D010 + 8*index。
#define SDK_ACCESSOR_ARRAY_OFF 0x125D010ull

static uint64_t sdk_module_base(void) {
    // 只缓存“找到了”的结果：如果第一次查询发生在模块装载完成之前，
    // 下一次诊断仍会重新查找（诊断每秒最多一次，开销可以忽略）。
    static volatile uint64_t cached;
    uint64_t b = __atomic_load_n(&cached, __ATOMIC_RELAXED);
    if (b) return b;
    uint64_t base = 0;
    for (int i = 0; i < ldr_count(); i++) {
        const RtLoaded *m = ldr_module(i);
        if (m && m->name && !strcmp(m->name, "sdk")) {
            base = m->base;
            break;
        }
    }
    if (base) __atomic_store_n(&cached, base, __ATOMIC_RELAXED);
    return base;
}

// ---- 《健身环大冒险》适配（2026-12-02）：transfer memory 句柄/地址解析 -----------------
//
// 实机症状：EnableJoyPollingReceiveMode 日志报告了合法地址 0x13eae6000，但 8 ms
// 写入线程随后一直警告目标 “0x10000002b+0x1000 不可写”——环形缓冲一个字节都没
// 写进去，推压 Ring-Con 毫无反应。0x10000002b 没有 4 KiB 对齐，也不是 guest 堆
// 地址，是把句柄/垃圾值误当成地址的典型特征。下面三条规则从结构上杜绝它：
//   1) 传给服务的 t_mem 是内核句柄，一律用 kern_handle_get(..., KERN_TMEM) 解析出
//      IpcTransferMemory，再取 tm->addr；绝不把句柄本身存进 tmem_addr/mapped；
//   2) 不缓存 IpcTransferMemory*（客户端 CloseHandle 后 ipc_handle_closed() 会
//      free 它），只保存句柄，每次写入前重新解析，避免 use-after-free；
//   3) 所有候选地址必须 4 KiB 对齐、低于 RT_ADDRESS_LIMIT 且可读，否则丢弃。
#define HIDBUS_ADDR_PAGE 0x1000ull

// 判断一个 64 位值能否作为 guest 可写地址使用。
// svcCreateTransferMemory / svcMapTransferMemory 都要求页对齐，所以“未对齐”本身
// 就足以判定它是句柄或损坏数据（例如 0x10000002b），绝不能拿去做 memcpy 目标。
static int hidbus_addr_usable(uint64_t addr, uint64_t size) {
    if (!addr || (addr & (HIDBUS_ADDR_PAGE - 1))) return 0;   // 空/未页对齐：不是合法地址
    if (addr >= RT_ADDRESS_LIMIT || size > RT_ADDRESS_LIMIT - addr) return 0;   // 越界
    return plat_mem_readable(addr, size);
}

// 通过客户端句柄重新解析它对应的 IpcTransferMemory。
// 只有对象的大小和源地址都与 Enable 时记录的一致，才认为句柄仍指向同一个轮询
// 缓冲区；如果句柄被客户端关闭后又被内核表复用给别的 transfer memory，这里会
// 返回 NULL，写入线程改用地址快照，而不会误写别人的内存。
static IpcTransferMemory *hidbus_slot_tmem(const HidbusSlot *slot) {
    if (!slot->tmem_handle) return NULL;
    IpcTransferMemory *tm = kern_handle_get(slot->tmem_handle, KERN_TMEM);
    if (!tm) return NULL;                       // 客户端已 CloseHandle（旧指针此刻已悬空）
    // addr/size 在 CreateTransferMemory 之后不可变，普通读取即可。
    if (tm->addr != slot->tmem_addr || tm->size != slot->tmem_size) return NULL;
    return tm;
}

// 每 1000 ms 打一行（force=1 时立即打）。index 必须等于 BusHandle.internal_index。
// 《健身环大冒险》适配：默认不输出（XC3_HID_DIAG=1 才输出），避免轮询线程周期性地
// 扫描 11 个槽位并格式化日志；开启后仍保持原来的 1 秒限频。
static void hidbus_diag_slot(const HidbusSlot *slot, unsigned index, int force) {
    static volatile int64_t last_ms;
    if (!hid_diag_on()) return;   // 默认关闭，见函数上方说明
    uint64_t now = plat_now_ms();
    int64_t last = __atomic_load_n(&last_ms, __ATOMIC_RELAXED);
    if (!force && last && now - (uint64_t)last < 1000) return;
    __atomic_store_n(&last_ms, (int64_t)now, __ATOMIC_RELAXED);

    uint64_t base = sdk_module_base();
    uint64_t acc = 0;
    if (base) {
        uint64_t pa = base + SDK_ACCESSOR_ARRAY_OFF + 8ull * index;
        if (plat_mem_readable(pa, 8)) memcpy(&acc, (const void *)(uintptr_t)pa, 8);
    }
    uint64_t dst = slot ? slot->tmem_addr : 0;
    // 诊断打印必须和写入线程使用同一个目标：优先显示经过校验的映射副本快照，
    // 否则显示原始 transfer memory 地址；未校验的 tmem->mapped_addr 不再直接采用。
    if (slot && slot->tmem_mapped && hidbus_addr_usable(slot->tmem_mapped, HIDBUS_ACCESSOR_SIZE))
        dst = slot->tmem_mapped;
    if (!acc) {
        rt_log("[HidBus] diag slot=%u: sdk accessor pointer is %s (sdk_base=%#llx, writer=%#llx)",
               index, base ? "NULL" : "unknown (sdk module not found)", (unsigned long long)base,
               (unsigned long long)dst);
        return;
    }
    if (!plat_mem_readable(acc, HIDBUS_ACCESSOR_SIZE)) {
        rt_log("[HidBus] diag slot=%u: sdk accessor %#llx is not readable (writer=%#llx)", index,
               (unsigned long long)acc, (unsigned long long)dst);
        return;
    }
    uint32_t result = 0;
    memcpy(&result, (const void *)(uintptr_t)acc, 4);
    uint64_t total = peek64((const uint8_t *)(uintptr_t)acc, 0x28);
    uint64_t latest = peek64((const uint8_t *)(uintptr_t)acc, 0x20);
    uint64_t s[HIDBUS_ACCESSOR_ENTRIES];
    for (unsigned i = 0; i < HIDBUS_ACCESSOR_ENTRIES; i++)
        s[i] = peek64((const uint8_t *)(uintptr_t)acc, HIDBUS_ACCESSOR_HEADER + i * HIDBUS_ACCESSOR_ENTRY + 0x18);

    // 复刻 SDK 的读取窗口：count = min(请求数=9, 10)；起点 = (latest + 12 - count) % 11；
    // 窗口内相邻条目的 polling sampling_number 必须恰好 +1。
    unsigned count = total >= 9 ? 9 : (unsigned)total;
    if (count > HIDBUS_ACCESSOR_ENTRIES) count = HIDBUS_ACCESSOR_ENTRIES;
    int window_ok = count >= 2 ? 1 : 0;
    unsigned start = count ? (unsigned)((latest + 12 - count) % HIDBUS_ACCESSOR_ENTRIES) : 0;
    for (unsigned k = 1; k < count; k++) {
        unsigned cur = (start + k) % HIDBUS_ACCESSOR_ENTRIES;
        unsigned prev = (start + k - 1) % HIDBUS_ACCESSOR_ENTRIES;
        if (s[cur] != s[prev] + 1) {
            window_ok = 0;
            break;
        }
    }
    rt_log("[HidBus] diag slot=%u: sdk_acc=%#llx writer=%#llx match=%d result=%u total=%llu latest=%llu "
           "window[%u..]%s=%s | s=%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu",
           index, (unsigned long long)acc, (unsigned long long)dst,
           acc == dst ? 1 : 0, result, (unsigned long long)total, (unsigned long long)latest,
           start, count >= 2 ? "" : "(n/a)", window_ok ? "CONTIGUOUS" : "BROKEN",
           (unsigned long long)s[0], (unsigned long long)s[1], (unsigned long long)s[2],
           (unsigned long long)s[3], (unsigned long long)s[4], (unsigned long long)s[5],
           (unsigned long long)s[6], (unsigned long long)s[7], (unsigned long long)s[8],
           (unsigned long long)s[9], (unsigned long long)s[10]);
}

// RingConData：status=0(Valid)，force 取当前物理值；尾部 2 字节 padding。
// EnableJoyPollingReceiveMode 时先把整个 11 条目的环形缓冲填成合法初始状态。
static void fill_polling_data(uint64_t addr, uint64_t size) {
    if (!addr || size < HIDBUS_ACCESSOR_SIZE) return;
    if (!plat_mem_readable(addr, HIDBUS_ACCESSOR_SIZE)) return;
    uint8_t *p = (uint8_t *)(uintptr_t)addr;
    memset(p, 0, HIDBUS_ACCESSOR_SIZE);
    poke32(p, 0x00, 0);            // DataAccessorHeader.result = Success
    int16_t force = ringcon_poll_value(NULL, NULL, NULL);
    // 11 个条目全部填满。SDK 的读取窗口是 latest_entry 往前数的连续 count 条
    // （sdk+0x36c880 用 (latest+12-count)%11 定位起点），只要 11 条都在环里、
    // 且相邻条目的 polling sampling_number 恰好 +1，任何窗口都能通过检查。
    // yuzu 的 RingController::OnUpdate 只用 %10，第 11 个槽位永远保持 0；SDK
    // 的窗口一旦覆盖到它就会出现“9 后面是 0”的断点，读取循环只能重试。这里
    // 按环形缓冲的真实容量（11）填满，消除这个断点。
    for (unsigned i = 0; i < HIDBUS_ACCESSOR_ENTRIES; i++) {
        uint8_t *e = p + HIDBUS_ACCESSOR_HEADER + i * HIDBUS_ACCESSOR_ENTRY;
        uint64_t sample = i + 1;
        store_ringcon_data(e, force);       // data + out_size（先写数据）
        poke64(e, 0x18, sample);            // polling_data.sampling_number
        poke64(e, 0x00, sample);            // entry.sampling_number（序号锁，最后写）
    }
    poke64(p, 0x28, HIDBUS_ACCESSOR_ENTRIES);   // total_entries = 环形缓冲容量
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    poke64(p, 0x20, HIDBUS_ACCESSOR_ENTRIES - 1);   // latest_entry：最后写入的条目
}

// 《健身环大冒险》适配：JoyPolling 实时写入。
//
// 游戏/SDK 在 EnableJoyPollingReceiveMode 之后按 JoyEnableSixAxisDataAccessor 的
// ring LIFO 读样本：header.latest_entry 指向最新条目，条目 = 0x20 字节
// （sampling_number, RingConData[8], out_size, pad, polling sampling_number）。
//
// SDK 的读取循环（sdk+0x36c88c..sdk+0x36c8c8）：
//   1) LDAR entry.sampling_number (+0x00)        —— 读前序号
//   2) LDP entry+0x08 / +0x10 / +0x18            —— 数据、out_size、polling 采样号
//   3) LDAR entry.sampling_number (+0x00) 再读一次 —— 序号变了就重试（seqlock）
//   4) 相邻条目的 polling sampling_number 必须恰好 +1，否则重试
// 所以写入顺序必须是：data/out_size → polling sampling → entry.sampling_number
// → 发布 header.latest_entry。旧实现把 entry.sampling_number 放在最前面，读到
// “序号已更新、数据还没写完”的条目时两次 LDAR 看到的序号相同，seqlock 失效，
// 撕裂数据会被当成合法样本（然后触发第 4 步的断点重试）。
//
// ---- 《健身环大冒险》适配：F5 冷重连后的持续推送审计（2026-12-02） --------------------
//
// 结论：JoyPolling 写入线程与 Joy-Con HID 会话彼此独立，F5 不会让它停下。
//   1) F5 冷重连只关闭/重开 ringcon_hid.c 的蓝牙句柄；本线程不感知、不停止。
//   2) 重连期间 ringcon_hid_force() 返回 0（没有有效零点），本线程继续每 8 ms 写入
//      idle 2280，并让 11 槽环形缓冲的 sampling_number 单调递增；游戏不会因为
//      “采样号停住”而认为轮询断流。
//   3) 新 MCU 会话完成 2 帧自动归零后，ringcon_hid_force() 自动恢复返回真实力值，
//      下一次写入即切回 native 数据，无需游戏重新调用 EnableJoyPollingReceiveMode。
//   4) 命令回复事件（SetEventForSendCommandAsycResult 保存的 event_w）由 cmd 7
//      SendCommandAsync 在生成回复时 signal，与轮询写入线程互不影响；游戏在 F5 后
//      若重新初始化 hidbus，会自己重新 SetEvent。
// 注意：hidbus 协议本身没有单独的“轮询数据就绪事件”（参考 yuzu Hidbus，只有
// SetEventForSendCommandAsycResult 用于命令回复）；SDK 直接读 transfer memory 的
// 环形缓冲。因此这里的“通知”就是持续发布 latest_entry / sampling_number。
// 下面的“数据源跃迁日志 + 10 秒心跳”把这段行为写进日志，实机按 F5 后可直接核对：
//   [RingCon] hidbus: force source lost ...   （蓝牙句柄关闭/重连中，idle 续命）
//   [RingCon] hidbus: force source resumed ...（新 MCU 会话归零完成，恢复真实力值）
//   [HidBus] polling writer alive ...         （采样号仍在递增）
#define HIDBUS_POLL_HEARTBEAT_NS 10000000000ull   // 10 秒一行轮询线程心跳
static int32_t g_poll_last_have[HIDBUS_MAX_DEVICES];        // 上一帧数据源：0=idle，1=物理 Ring-Con
static uint64_t g_poll_heartbeat_ns[HIDBUS_MAX_DEVICES];    // 下一次心跳时间（0=立即打印第一条）
static uint64_t g_poll_unwritable_ns[HIDBUS_MAX_DEVICES];   // “目标不可写”警告限流
static uint64_t g_poll_badmapped_ns[HIDBUS_MAX_DEVICES];    // “映射地址非法”警告限流

// 刷新并返回 slot 当前可写的目标地址（调用方持有 g_lock）。
// 顺序：客户端映射副本（guest 真正读的那份）→ 原始 transfer memory 地址。
// 每次都用句柄重新解析对象，绝不解引用可能已经被 CloseHandle 释放的旧指针。
static uint64_t hidbus_refresh_target(HidbusSlot *slot, unsigned index) {
    IpcTransferMemory *tm = hidbus_slot_tmem(slot);
    if (tm) {
        uint64_t mapped = __atomic_load_n(&tm->mapped_addr, __ATOMIC_RELAXED);
        if (mapped) {
            if (hidbus_addr_usable(mapped, HIDBUS_ACCESSOR_SIZE)) {
                // 校验通过：这是客户端映射后真正读写的那份副本，记入快照。
                slot->tmem_mapped = mapped;
                g_poll_badmapped_ns[index] = 0;
            } else {
                // 实机日志里的 0x10000002b 就是走到这里：未对齐/越界/不可读。
                // 丢弃它，绝不作为 memcpy 目标；继续使用上一轮确认有效的地址。
                uint64_t now = plat_now_ns();
                if (!g_poll_badmapped_ns[index] || now - g_poll_badmapped_ns[index] >= 2000000000ull) {
                    g_poll_badmapped_ns[index] = now;
                    rt_log("[HLE_WARN] hidbus: slot %u transfer memory handle=%#x reports mapped "
                           "address %#llx, which is not a page-aligned readable guest address; "
                           "ignoring it (src=%#llx, cached mapped=%#llx)",
                           index, slot->tmem_handle, (unsigned long long)mapped,
                           (unsigned long long)slot->tmem_addr,
                           (unsigned long long)slot->tmem_mapped);
                }
            }
        }
    }
    if (slot->tmem_mapped && hidbus_addr_usable(slot->tmem_mapped, HIDBUS_ACCESSOR_SIZE))
        return slot->tmem_mapped;
    if (slot->tmem_addr && slot->tmem_size >= HIDBUS_ACCESSOR_SIZE &&
        hidbus_addr_usable(slot->tmem_addr, HIDBUS_ACCESSOR_SIZE))
        return slot->tmem_addr;
    return 0;
}

static void hidbus_poll_write(HidbusSlot *slot, unsigned index) {
    if (index >= HIDBUS_MAX_DEVICES) return;
    // 《健身环大冒险》适配（2026-12-02）：写入目标必须由“句柄 → IpcTransferMemory →
    // 经过校验的地址快照”这条链路得出。旧实现直接信任 cached 的 tmem 裸指针，
    // 客户端 CloseHandle 后这里读到的是已释放内存，可能把 0x10000002b 这类句柄值
    // 当成地址；现在非法值会在 hidbus_refresh_target() 里被丢弃并回退到合法地址。
    uint64_t dst = hidbus_refresh_target(slot, index);
    uint64_t now = plat_now_ns();
    if (!dst) {
        // 审计要点：这里以前是静默 return。如果重连流程让客户端重新映射了 transfer
        // memory、而 slot 仍指向旧地址，写入线程会“活着但什么都没写”。现在每 2 秒
        // 打一条警告并继续每 8 ms 重试，直到下一次 EnableJoyPollingReceiveMode 更新
        // tmem 记录或映射恢复可写——不会悄悄停掉轮询。
        // 日志同时打印句柄、源地址和映射快照，下一轮实机日志可以直接判断是哪一项
        // 变成了非法值（句柄绝不应该出现在这两个地址字段里）。
        if (!g_poll_unwritable_ns[index] || now - g_poll_unwritable_ns[index] >= 2000000000ull) {
            g_poll_unwritable_ns[index] = now;
            rt_log("[HLE_WARN] hidbus: polling enabled on slot %u but transfer memory is not writable "
                   "(handle=%#x src=%#llx mapped=%#llx size=%#llx); writer keeps retrying every 8 ms "
                   "(waiting for the client mapping)",
                   index, slot->tmem_handle, (unsigned long long)slot->tmem_addr,
                   (unsigned long long)slot->tmem_mapped, (unsigned long long)slot->tmem_size);
        }
        return;
    }
    g_poll_unwritable_ns[index] = 0;   // 恢复可写：下一次故障重新开始限流
    uint8_t *p = (uint8_t *)(uintptr_t)dst;

    uint64_t latest = peek64(p, 0x20);
    if (latest >= HIDBUS_ACCESSOR_ENTRIES) latest = 0;   // 越界/未初始化：从头开始
    uint64_t next = (latest + 1) % HIDBUS_ACCESSOR_ENTRIES;
    uint64_t sampling = peek64(p, HIDBUS_ACCESSOR_HEADER + latest * HIDBUS_ACCESSOR_ENTRY) + 1;
    if (!sampling) sampling = 1;

    int16_t raw = 0;
    float norm = 0.0f;
    int have = 0;
    int16_t force = ringcon_poll_value(&raw, &norm, &have);

    // 《健身环大冒险》适配（F5 冷重连审计）：数据源跃迁日志。
    //   have 1 -> 0：蓝牙句柄正在重连 / 零点作废；写入线程不停，继续用 idle 续命，
    //                游戏看到的采样号仍然递增，不会判定轮询断流。
    //   have 0 -> 1：新 MCU 会话完成 2 帧自动归零；下一帧自动切回真实力值。
    // 这两行配合 10 秒心跳，实机按 F5 后可以直接从日志确认“写入线程没有停”。
    if (have != g_poll_last_have[index]) {
        if (have)
            rt_log("[RingCon] hidbus: force source resumed on slot %u (native raw=%d normalized=%.2f -> "
                   "polling value=%d, sampling=%llu); ring buffer keeps advancing",
                   index, raw, (double)norm, force, (unsigned long long)sampling);
        else
            rt_log("[HLE_WARN] hidbus: force source lost on slot %u (Joy-Con reconnect / F5?); writer keeps "
                   "advancing the ring buffer with idle %d (sampling=%llu)",
                   index, RINGCON_IDLE_VALUE, (unsigned long long)sampling);
        g_poll_last_have[index] = have;
    }

    uint8_t *e = p + HIDBUS_ACCESSOR_HEADER + next * HIDBUS_ACCESSOR_ENTRY;
    // 序号锁两阶段发布：先写 0（非法采样号，0 永远不会是合法样本）让并发读者
    // 一定能看到“这条目正在被改写”，然后写数据，最后才发布真实 sampling。
    // SDK 在 entry+0x00 处前后两次 LDAR 比较（seqlock），这样即使读者正好在
    // 写入过程中进入，也会因为两次序号不同而重试，不会接受撕裂数据。
    poke64(e, 0x00, 0);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    store_ringcon_data(e, force);               // 1) data + out_size
    poke64(e, 0x18, sampling);                  // 2) polling_data.sampling_number
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    poke64(e, 0x00, sampling);                  // 3) entry.sampling_number（序号锁最后发布）
    poke64(p, 0x28, HIDBUS_ACCESSOR_ENTRIES);   // total_entries（容量，恒定）
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    poke64(p, 0x20, next);                      // 4) 最后发布 latest_entry

    // 10 秒心跳：直接证明写入线程在 F5 前后都持续发布采样号，而不是停在 Enable
    // 那一刻。第一帧写入时立即打印（heartbeat_ns 初始为 0），之后每 10 秒一行。
    if (!g_poll_heartbeat_ns[index] || now - g_poll_heartbeat_ns[index] >= HIDBUS_POLL_HEARTBEAT_NS) {
        g_poll_heartbeat_ns[index] = now;
        rt_log("[HidBus] polling writer alive: slot=%u sampling=%llu latest=%llu mode=%u source=%s force=%d",
               index, (unsigned long long)sampling, (unsigned long long)next, slot->polling_mode,
               have ? "native" : "idle", force);
    }

    // 日志：物理数据第一次进入轮询缓冲时打印一条汇总，之后前 8 个物理样本各打印一条，
    // 便于用户确认挤压/拉开确实被采集到了；没有物理设备时只提示一次 idle 兜底。
    static volatile int32_t physical_announced, physical_logs, idle_announced;
    if (have) {
        if (!plat_xchg32(&physical_announced, 1))
            rt_log("[HLE_INFO] hidbus: live Ring-Con polling now uses native Bluetooth force data "
                   "(raw=%d normalized=%.2f -> polling value=%d)", raw, (double)norm, force);
        if (plat_xadd32(&physical_logs, 1) < 8)
            rt_log("[RingCon] polling sample: raw=%d normalized=%.2f value=%d sampling=%llu", raw,
                   (double)norm, force, (unsigned long long)sampling);
    } else if (!plat_xchg32(&idle_announced, 1)) {
        rt_log("[HLE_INFO] hidbus: JoyPolling writer running without native Ring-Con force; "
               "writing idle %d until the device connects", RINGCON_IDLE_VALUE);
    }
    // 每秒一次：把 SDK 自己看到的 accessor 与我们的环形缓冲逐项比对（见函数注释）。
    hidbus_diag_slot(slot, index, 0);
}

// 后台写入线程：约 125 Hz（8 ms）。yuzu 的 RingController::OnUpdate 约 15 ms 一次，
// 这里取更快的一档，让挤压/拉开的力度延迟低于一帧。所有 slot 都共用这一个线程，
// 没有设备/没有启用轮询时是空转。
static void hidbus_polling_main(void *arg) {
    (void)arg;
    for (;;) {
        plat_wait_ns(8000000ull);
        plat_mutex_lock(&g_lock);
        for (unsigned i = 0; i < HIDBUS_MAX_DEVICES; i++) {
            HidbusSlot *s = &g_slots[i];
            // 《健身环大冒险》适配（F5 审计 + 2026-12-02 句柄/地址修复）：只要 polling
            // 开启就继续写，不因为 Joy-Con 蓝牙会话重连而跳过。目标地址由
            // hidbus_poll_write -> hidbus_refresh_target 每帧用句柄重新解析：
            // 优先客户端映射副本（tmem_mapped），原始 tmem_addr 只作兜底。这里只做
            // 粗筛，三种来源任一存在就让写入线程进去校验；即使全部非法，也会按
            // 2 秒限频打印带 handle/src/mapped 的诊断警告，而不是悄悄停摆。
            if (!s->handle || !s->polling || (!s->tmem_addr && !s->tmem_mapped && !s->tmem_handle))
                continue;
            // 只有 internal_index 0 的真实 Ring-Con 总线才写轮询数据；其余总线是
            // HidbusStubbed（见 slot_is_ringcon 处的中文说明）。
            if (!slot_is_ringcon(i)) continue;
            // 《健身环大冒险》适配（“推压 Ring-Con 没反应”的直接根因，实机日志核对）：
            // nn::hidbus::JoyPollingMode 的取值是
            //   0 = SixAxisSensorDisable，1 = SixAxisSensorEnable，2 = ButtonOnly
            // （pineapple-src hidbus_base.h）。游戏调用 EnableJoyPollingReceiveMode
            // 时传的是 mode=1（日志：EnableJoyPollingReceiveMode(size=4096, mode=1)），
            // 旧实现只处理 mode==0，于是 8 ms 线程每次都跳过该 slot：
            // transfer memory 永远停在 Enable 那一刻写的 idle 2280，玩家推压健身环时
            // 游戏读到的 RingConData.data 一动不动（日志里从未出现
            // "[RingCon] polling sample" 就是这个原因）。
            // 现在只处理 1（JoyEnableSixAxisDataAccessor 布局）；其它模式保留静态数据。
            if (s->polling_mode != 1) {
                static volatile int32_t other_mode_logged;
                if (!plat_xchg32(&other_mode_logged, 1))
                    rt_log("[HLE_WARN] hidbus: polling mode %u is not SixAxisSensorEnable(1); "
                           "RingConData stays static", s->polling_mode);
                continue;
            }
            hidbus_poll_write(s, i);
        }
        plat_mutex_unlock(&g_lock);
    }
}

static volatile int32_t g_poll_thread_started;

static void hidbus_start_polling_thread(void) {
    if (plat_xchg32(&g_poll_thread_started, 1)) return;
    if (!plat_thread_spawn(hidbus_polling_main, NULL, "hidbus-poll", 0)) {
        rt_log("[HLE_WARN] hidbus: cannot start the JoyPolling writer thread; polling data stays static");
        return;
    }
    rt_log("[HLE_INFO] hidbus: JoyPolling writer thread started (8 ms; RingConData follows the native "
           "Ring-Con force when connected)");
}

// --- 命令处理 -----------------------------------------------------------------------------
void hidbus_server_handler(IpcSession *s, const IpcRequest *rq, IpcResponse *rs) {
    (void)s;
    // 《健身环大冒险》适配：hidbus 服务一被打开就开始枚举原装蓝牙 Joy-Con，
    // 让 Ring-Con 在游戏的连接检测开始前就有足够时间完成 MCU 初始化。
    ringcon_hid_start();
    switch (rq->cmd) {
    case 1: {   // GetBusHandle(NpadIdType, BusType)
        uint32_t npad = 0;
        uint64_t bus = 0;
        if (rq->data_size >= 4) memcpy(&npad, rq->data, 4);
        if (rq->data_size >= 16) memcpy(&bus, rq->data + 8, 8);
        plat_mutex_lock(&g_lock);
        uint64_t h = 0;
        HidbusSlot *slot = find_or_make_slot((uint8_t)npad, (uint8_t)bus, &h);
        plat_mutex_unlock(&g_lock);
        uint8_t out[16] = {0};
        out[0] = slot ? 1 : 0;
        memcpy(out + 8, &h, 8);
        ipc_out(rs, out, sizeof out);
        rt_log("[HLE_INFO] hidbus: GetBusHandle(npad=%u, bus=%llu) -> valid=%u handle=%#llx", npad,
               (unsigned long long)bus, out[0], (unsigned long long)h);
        return;
    }
    case 2: {   // IsExternalDeviceConnected(BusHandle) -> bool
        uint64_t h = 0;
        if (rq->data_size >= 8) memcpy(&h, rq->data, 8);
        HidbusSlot *slot = slot_for_handle(h);
        // 与 yuzu Hidbus::IsExternalDeviceConnected 一致：返回设备的 is_activated。
        // 非 Ring-Con 的 stub 总线永远不会被激活，所以这里恒为 false——游戏因此
        // 不会对它发起 JoyPolling 读取。
        uint8_t connected = slot && slot->initialized && slot_is_ringcon(handle_slot(h)) ? 1 : 0;
        ipc_out(rs, &connected, sizeof connected);
        rt_log("[HLE_INFO] hidbus: IsExternalDeviceConnected(handle=%#llx%s) -> %u", (unsigned long long)h,
               slot_is_ringcon(handle_slot(h)) ? ", Ring-Con" : ", stubbed bus", connected);
        return;
    }
    case 3: {   // Initialize(BusHandle, aruid)
        uint64_t h = 0;
        if (rq->data_size >= 8) memcpy(&h, rq->data, 8);
        HidbusSlot *slot = slot_for_handle(h);
        if (!slot) {
            rt_log("[HLE_WARN] hidbus: Initialize(unknown handle %#llx); returning ResultSuccess",
                   (unsigned long long)h);
            return;
        }
        plat_mutex_lock(&g_lock);
        slot->initialized = 1;
        // 《健身环大冒险》适配（协议对齐）：与 pineapple-src Hidbus::Initialize 一致，
        // Initialize 只创建/激活设备，共享内存里的 is_enabled 仍为 0；真正的“使能”
        // 由随后的 EnableExternalDevice(enable=true) 完成（yuzu 的 RingController::OnUpdate
        // 也要求 device_enabled 为真才写 polling 数据）。
        slot->enabled = 0;
        slot->polling = 0;
        update_entry(slot, handle_slot(h));
        plat_mutex_unlock(&g_lock);
        if (slot_is_ringcon(handle_slot(h)))
            rt_log("[HLE_INFO] hidbus: Initialize(handle=%#llx, npad=%u, bus=%u) -> connected Ring-Con",
                   (unsigned long long)h, handle_npad(h), handle_bus(h));
        else
            rt_log("[HLE_INFO] hidbus: Initialize(handle=%#llx, npad=%u, bus=%u) -> stubbed bus "
                   "(not connected, device id 0xFF; mirror of yuzu HidbusStubbed)", (unsigned long long)h,
                   handle_npad(h), handle_bus(h));
        return;
    }
    case 4: {   // Finalize(BusHandle, aruid)
        uint64_t h = 0;
        if (rq->data_size >= 8) memcpy(&h, rq->data, 8);
        HidbusSlot *slot = slot_for_handle(h);
        if (slot) {
            plat_mutex_lock(&g_lock);
            slot->initialized = 0;
            slot->enabled = 0;
            slot->polling = 0;
            // 《健身环大冒险》适配（2026-12-02）：Finalize 后整组 transfer memory
            // 记录一起清空。这里只清快照，不 close 客户端句柄（句柄由客户端自己
            // CloseHandle）；写入线程随后看到的 tmem_handle=0，不会再解引用对象。
            slot->tmem_handle = 0;
            slot->tmem_mapped = 0;
            slot->tmem_addr = 0;
            slot->tmem_size = 0;
            if (slot->event_w) {
                kern_handle_close(slot->event_w);
                slot->event_w = 0;
            }
            update_entry(slot, handle_slot(h));
            plat_mutex_unlock(&g_lock);
        }
        rt_log("[HLE_INFO] hidbus: Finalize(handle=%#llx)", (unsigned long long)h);
        return;
    }
    case 5: {   // EnableExternalDevice(enable, BusHandle, inval, aruid)
        uint8_t enable = 0;
        uint64_t h = 0;
        if (rq->data_size >= 1) enable = rq->data[0] != 0;
        if (rq->data_size >= 16) memcpy(&h, rq->data + 8, 8);
        HidbusSlot *slot = slot_for_handle(h);
        if (slot) {
            // 非 Ring-Con 的 stub 总线不接受使能：保持 is_connected/is_enabled 为 0，
            // 游戏看到的就是“这条滑轨上没有外部设备”（与 yuzu HidbusStubbed 一致）。
            uint8_t effective = enable && slot_is_ringcon(handle_slot(h)) ? 1 : 0;
            plat_mutex_lock(&g_lock);
            slot->enabled = effective;
            update_entry(slot, handle_slot(h));
            plat_mutex_unlock(&g_lock);
            if (effective != enable)
                rt_log("[HLE_WARN] hidbus: EnableExternalDevice(enable=%u) ignored on stubbed bus %#llx",
                       enable, (unsigned long long)h);
        }
        rt_log("[HLE_INFO] hidbus: EnableExternalDevice(enable=%u, handle=%#llx)", enable,
               (unsigned long long)h);
        return;
    }
    case 6: {   // GetExternalDeviceId(BusHandle) -> u32 0x20 (Ring-Con) / 0xFF (stub)
        uint64_t h = 0;
        if (rq->data_size >= 8) memcpy(&h, rq->data, 8);
        HidbusSlot *slot = slot_for_handle(h);
        uint32_t id = slot && slot_is_ringcon(handle_slot(h)) ? HIDBUS_DEVICE_ID_RINGCON
                                                              : HIDBUS_DEVICE_ID_STUBBED;
        ipc_out(rs, &id, sizeof id);
        rt_log("[HLE_INFO] hidbus: GetExternalDeviceId(handle=%#llx) -> 0x%x", (unsigned long long)h, id);
        return;
    }
    case 7: {   // SendCommandAsync(BusHandle, InBuffer)
        uint64_t h = 0;
        if (rq->data_size >= 8) memcpy(&h, rq->data, 8);
        HidbusSlot *slot = slot_for_handle(h);
        IpcBuffer in = {0};
        if (!read_buffer(rq, 0, &in)) {
            rt_log("[HLE_WARN] hidbus: SendCommandAsync(handle=%#llx) without an input buffer",
                   (unsigned long long)h);
            return;
        }
        uint32_t command = 0;
        uint64_t n = in.size < sizeof command ? in.size : sizeof command;
        if (n && plat_mem_readable(in.addr, n)) memcpy(&command, (const void *)(uintptr_t)in.addr, (size_t)n);
        uint32_t reply_size = 0;
        uint8_t reply[64] = {0};
        int cal_saved = 0;              // 本次命令保存了用户标定；日志放到解锁之后写
        int16_t cal_v[3] = {0, 0, 0};
        uint16_t cal_c[3] = {0, 0, 0};
        if (slot) {
            plat_mutex_lock(&g_lock);
            slot->command = command;
            // 《健身环大冒险》适配：保存用户标定。payload 布局与 pineapple-src 的
            // SaveCalData 一致：4 字节命令 + 12 字节 UserCalibration
            // （3 × {s16 value, u16 crc}）+ 4 字节填充。这里只保存原始字节，
            // 随后 ReadUserCal 原样返回；游戏会立刻回读比对，固定返回默认值会让它
            // 提示 “Ring-Con 写入错误，请从 Ring-Con 中取出 Joy-Con，重新连接”。
            if (command == RINGCON_SAVE_CAL_DATA && in.size >= 0x14 && plat_mem_readable(in.addr, 0x14)) {
                uint8_t save[0x14];
                memcpy(save, (const void *)(uintptr_t)in.addr, sizeof save);
                memcpy(slot->user_cal, save + 4, sizeof slot->user_cal);
                cal_saved = 1;
                memcpy(&cal_v[0], save + 4, 2);
                memcpy(&cal_c[0], save + 6, 2);
                memcpy(&cal_v[1], save + 8, 2);
                memcpy(&cal_c[1], save + 10, 2);
                memcpy(&cal_v[2], save + 12, 2);
                memcpy(&cal_c[2], save + 14, 2);
            }
            if (slot_is_ringcon(handle_slot(h))) {
                make_ringcon_reply(slot);
            } else {
                // yuzu HidbusStubbed::GetReply() 返回空 vector。stub 总线不要编造
                // Ring-Con 的标定回复，否则游戏可能把它当成真实设备去轮询。
                memset(slot->reply, 0, sizeof slot->reply);
                slot->reply_size = 0;
            }
            reply_size = slot->reply_size;
            if (reply_size > sizeof reply) reply_size = sizeof reply;
            memcpy(reply, slot->reply, reply_size);
            // 命令回复就绪：唤醒等待 SetEventForSendCommandAsycResult 的客户端。
            if (slot->event_w) kern_event_signal(slot->event_w);
            plat_mutex_unlock(&g_lock);
        }
        if (cal_saved) {   // 不在 g_lock 内写日志，避免拖住 8 ms 轮询写入线程
            static volatile int32_t cal_logs;
            if (plat_xadd32(&cal_logs, 1) < 8)
                rt_log("[RingCon] right: SAVE_CAL_DATA stored os_max=%d/crc %u hk_max=%d/crc %u zero=%d/crc %u",
                       cal_v[0], (unsigned)cal_c[0], cal_v[1], (unsigned)cal_c[1], cal_v[2], (unsigned)cal_c[2]);
        }
        // 部分 SDK 版本把 cmd 7 直接实现为同步 SendAndReceive：如果客户端带了输出缓冲区，
        // 就把回复写进去（响应数据是 u64 长度）；没有输出缓冲区时按异步命令处理，等 cmd 8 取。
        // 诊断日志只保留前 24 条：游戏每次初始化 hidbus 都会连续发送十几条标定命令，
        // 第二次初始化恰好发生在跳过安装指南视频的转场里；逐条同步写 stderr 会叠加到
        // 那几帧的耗时上（见 ipc_hid.c 的 hid_log_color_caller 说明）。
        static volatile int32_t cmd_logs;
        int log_cmd = plat_xadd32(&cmd_logs, 1) < 24;
        const IpcBuffer *out = write_buffer(rq, 0);
        if (out) {
            uint64_t n = reply_size;
            ipc_out(rs, &n, sizeof n);
            write_bytes(out, reply, reply_size, "SendAndReceive reply");
            if (log_cmd)
                rt_log("[HLE_INFO] hidbus: SendAndReceive(handle=%#llx) cmd=0x%08x -> %u bytes (sync)",
                       (unsigned long long)h, command, reply_size);
        } else if (log_cmd) {
            rt_log("[HLE_INFO] hidbus: SendCommandAsync(handle=%#llx) cmd=0x%08x -> %u-byte reply",
                   (unsigned long long)h, command, reply_size);
        }
        return;
    }
    case 8: {   // GetSendCommandAsynceResult(BusHandle, OutBuffer) -> u64 size + bytes
        uint64_t h = 0;
        if (rq->data_size >= 8) memcpy(&h, rq->data, 8);
        HidbusSlot *slot = slot_for_handle(h);
        uint32_t n = 0;
        uint8_t reply[64] = {0};
        if (slot) {
            plat_mutex_lock(&g_lock);
            n = slot->reply_size;
            if (n > sizeof reply) n = sizeof reply;
            memcpy(reply, slot->reply, n);
            plat_mutex_unlock(&g_lock);
        }
        uint64_t out_size = n;
        ipc_out(rs, &out_size, sizeof out_size);
        write_bytes(write_buffer(rq, 0), reply, n, "command reply");
        static volatile int32_t result_logs;   // 与 SendCommandAsync 同理：只保留前 24 条
        if (plat_xadd32(&result_logs, 1) < 24)
            rt_log("[HLE_INFO] hidbus: GetSendCommandAsynceResult(handle=%#llx) -> %u bytes",
                   (unsigned long long)h, n);
        return;
    }
    case 9: {   // SetEventForSendCommandAsycResult(BusHandle)
        uint64_t h = 0;
        if (rq->data_size >= 8) memcpy(&h, rq->data, 8);
        HidbusSlot *slot = slot_for_handle(h);
        set_command_event(slot, rs, "SetEventForSendCommandAsycResult");
        if (!slot) rt_log("[HLE_WARN] hidbus: SetEventForSendCommandAsycResult(unknown handle %#llx)",
                          (unsigned long long)h);
        return;
    }
    case 10:   // GetSharedMemoryHandle
        return_shmem(rs);
        return;
    case 11: {   // EnableJoyPollingReceiveMode(t_mem_size, polling_mode, BusHandle, t_mem)
        uint32_t tmem_size = 0, mode = 0;
        uint64_t h = 0;
        if (rq->data_size >= 4) memcpy(&tmem_size, rq->data, 4);
        if (rq->data_size >= 8) memcpy(&mode, rq->data + 4, 4);
        if (rq->data_size >= 16) memcpy(&h, rq->data + 8, 8);
        HidbusSlot *slot = slot_for_handle(h);
        // ---- 《健身环大冒险》适配（2026-12-02）：t_mem 是内核句柄，不是地址 ----
        // 客户端（SDK）通过 HIPC copy handle 传入 transfer memory 的**内核句柄**，
        // 例如日志里的 handle=0x10000002b；它必须经 kern_handle_get(..., KERN_TMEM)
        // 解析成 IpcTransferMemory，再取 tm->addr（真正的 guest 地址，例如
        // 0x13eae6000）。旧实现只盲取 copy[0]，且对解析结果不做任何校验；一旦
        // SDK 把句柄放进 move 列表、或 copy[0] 是别的对象，后续写入线程就可能
        // 把句柄/垃圾值当成地址（“transfer memory 0x10000002b+0x1000 is not
        // writable” 的由来）。这里改为：
        //   1) copy 列表 + move 列表里的候选句柄逐个解析，只接受 transfer memory；
        //   2) 对象大小至少覆盖 JoyEnableSixAxisDataAccessor（0x190 字节）；
        //   3) 对象 addr 必须 4 KiB 对齐并位于 guest 地址空间内；
        //   4) 绝不把句柄值本身写进 tmem_addr / tmem_mapped。
        uint32_t cand[16];
        unsigned ncand = 0;
        for (unsigned i = 0; i < rq->ncopy && ncand < 16; i++) cand[ncand++] = rq->copy[i];
        for (unsigned i = 0; i < rq->nmove && ncand < 16; i++) cand[ncand++] = rq->move[i];
        IpcTransferMemory *tm = NULL;
        uint32_t tmem_handle = 0;
        for (unsigned i = 0; i < ncand; i++) {
            IpcTransferMemory *t = kern_handle_get(cand[i], KERN_TMEM);
            if (!t) continue;   // 不是 transfer memory（事件/会话等句柄）：跳过
            if (t->size < HIDBUS_ACCESSOR_SIZE) continue;   // 装不下 11 槽访问器
            if ((t->addr & (HIDBUS_ADDR_PAGE - 1)) || t->addr >= RT_ADDRESS_LIMIT) {
                // 对象里的 addr 未页对齐：数据不可信，绝不能拿它当写入目标。
                rt_log("[HLE_WARN] hidbus: transfer memory handle=%#x resolved to non-page-aligned "
                       "address %#llx (size %#llx); ignoring this candidate", cand[i],
                       (unsigned long long)t->addr, (unsigned long long)t->size);
                continue;
            }
            tm = t;
            tmem_handle = cand[i];
            break;
        }
        if (slot && !slot_is_ringcon(handle_slot(h))) {
            // yuzu HidbusStubbed::OnUpdate 对轮询只打印 “Polling mode not supported”。
            // stub 总线不写 transfer memory，也不启动任何后台写入；游戏看到
            // IsExternalDeviceConnected=false / device id=0xFF 后本就不该走到这里。
            rt_log("[HLE_WARN] hidbus: EnableJoyPollingReceiveMode(handle=%#llx) on stubbed bus "
                   "ignored (yuzu HidbusStubbed: polling mode not supported); no data will be written",
                   (unsigned long long)h);
            return;
        }
        // 除了在 Enable 时写一份完整初始缓冲，还要启动 8 ms 后台线程持续更新
        // latest_entry / sampling_number 并把真实 Ring-Con 力度写进去。
        hidbus_start_polling_thread();
        uint64_t log_src = 0, log_size = 0, log_mapped = 0;
        if (slot) {
            plat_mutex_lock(&g_lock);
            // 竞态保护：从解析句柄到进入锁之间，其它 guest 线程可能已经 CloseHandle
            // 了这个 transfer memory（ipc_handle_closed 会 free 掉对象）。进入锁后
            // 用句柄重新确认对象仍存在且身份一致，避免读取已释放的 tm。
            if (tmem_handle) {
                IpcTransferMemory *live = kern_handle_get(tmem_handle, KERN_TMEM);
                if (!live || live != tm || live->addr != tm->addr || live->size != tm->size)
                    tm = NULL;
            }
            slot->polling = 1;
            slot->polling_mode = mode;
            if (tm) {
                // 解析成功：整组“句柄 + 源地址 + 大小 + 映射快照”必须来自同一个对象，
                // 因此一起替换，避免新旧会话字段混搭。
                slot->tmem_handle = tmem_handle;
                slot->tmem_addr = tm->addr;
                slot->tmem_size = tm->size;
                // 客户端通常先 MapTransferMemory 再 Enable；映射副本地址只有通过
                // 页对齐/范围/可读性校验才采纳，否则留 0，由写入线程在句柄仍有效
                // 期间继续刷新（客户端也可能在 Enable 之后才映射）。
                uint64_t mapped = __atomic_load_n(&tm->mapped_addr, __ATOMIC_RELAXED);
                slot->tmem_mapped =
                    (mapped && hidbus_addr_usable(mapped, HIDBUS_ACCESSOR_SIZE)) ? mapped : 0;
            } else if (!slot->tmem_addr) {
                // 解析失败且没有历史合法地址：清掉句柄（大小只用于诊断）。
                // 若已有历史合法地址（例如 F5 前会话的 0x13eae6000），绝不覆盖它，
                // 无效句柄不能把好地址冲掉，否则轮询会彻底停摆。
                slot->tmem_handle = 0;
                slot->tmem_size = 0;
            }
            unsigned idx = handle_slot(h);
            if (idx < HIDBUS_MAX_DEVICES) {
                // 《健身环大冒险》适配：每一轮 EnableJoyPollingReceiveMode（游戏重新初始化
                // hidbus、或 F5 后重新握手）都让下一帧写入立即打印一次心跳，日志里可以直接
                // 看到新会话第一帧的 sampling/source，确认写入线程没有停在旧会话。
                g_poll_heartbeat_ns[idx] = 0;
                g_poll_unwritable_ns[idx] = 0;
                g_poll_badmapped_ns[idx] = 0;
            }
            update_entry(slot, handle_slot(h));
            // 客户端可能在 Enable 之前就已经映射好了；优先写它真正读的那份副本。
            // 目标地址统一走 hidbus_refresh_target() 的校验链路，非法值一律回退。
            uint64_t target = hidbus_refresh_target(slot, idx);
            if (target) fill_polling_data(target, slot->tmem_size);
            log_src = slot->tmem_addr;
            log_size = slot->tmem_size;
            log_mapped = slot->tmem_mapped;
            plat_mutex_unlock(&g_lock);
        }
        rt_log("[HLE_INFO] hidbus: EnableJoyPollingReceiveMode(size=%u, mode=%u, handle=%#llx, "
               "tmem_handle=%#x, tmem=%#llx+%#llx, mapped=%#llx)",
               tmem_size, mode, (unsigned long long)h, tmem_handle, (unsigned long long)log_src,
               (unsigned long long)log_size, (unsigned long long)log_mapped);
        if (slot && !tm)
            rt_log("[HLE_WARN] hidbus: EnableJoyPollingReceiveMode(handle=%#llx) could not resolve a "
                   "transfer memory from the request handles (copy=%u move=%u, copy[0]=%#x, move[0]=%#x); "
                   "keeping the previous validated target (src=%#llx, mapped=%#llx)",
                   (unsigned long long)h, rq->ncopy, rq->nmove,
                   rq->ncopy ? rq->copy[0] : 0, rq->nmove ? rq->move[0] : 0,
                   (unsigned long long)log_src, (unsigned long long)log_mapped);
        // 诊断（《健身环大冒险》力值核对）：把轮询启动这一刻真正会送进
        // RingConData.data 的数值打印出来。have=0 表示原装 Ring-Con 还没连上，
        // 游戏看到的是 idle 2280；have=1 时 raw 是手柄原始压力值（本机静止约
        // 2788），normalized 是相对第一次采到的零点归一化后的 -1..1，最终
        // value 才写进 transfer memory（游戏自己的标定会把 2280 当零点）。
        {
            int16_t raw = 0;
            float norm = 0.0f;
            int have = ringcon_hid_force(&raw, &norm);
            rt_log("[HLE_INFO] hidbus: polling start value: %s force raw=%d normalized=%.3f -> "
                   "RingConData.data=%d (mode=%u)", have ? "native Ring-Con" : "idle", raw,
                   (double)norm, ringcon_poll_value(NULL, NULL, NULL), mode);
        }
        // 立即打一份 SDK accessor 诊断：确认 GetJoyEnableSixAxisPollingDataAccessor
        // 返回的指针就是我们刚填的 transfer memory，并确认 11 条采样号连续。
        if (slot) hidbus_diag_slot(slot, handle_slot(h), 1);
        return;
    }
    case 12: {   // DisableJoyPollingReceiveMode(BusHandle)
        uint64_t h = 0;
        if (rq->data_size >= 8) memcpy(&h, rq->data, 8);
        HidbusSlot *slot = slot_for_handle(h);
        if (slot) {
            plat_mutex_lock(&g_lock);
            slot->polling = 0;
            update_entry(slot, handle_slot(h));
            plat_mutex_unlock(&g_lock);
        }
        rt_log("[HLE_INFO] hidbus: DisableJoyPollingReceiveMode(handle=%#llx)", (unsigned long long)h);
        return;
    }
    case 14: {   // SetStatusManagerType(u32)
        uint32_t type = 0;
        if (rq->data_size >= 4) memcpy(&type, rq->data, 4);
        rt_log("[HLE_INFO] hidbus: SetStatusManagerType(%u) -> 0", type);
        return;
    }
    default:
        rt_log("[HLE_WARN] hidbus: unimplemented cmd=%u (type %u, data %u bytes); returning ResultSuccess", rq->cmd,
               rq->type, rq->data_size);
        return;
    }
}
