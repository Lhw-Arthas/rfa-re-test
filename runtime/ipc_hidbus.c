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

#include "host.h"
#include "ipc.h"
#include "platform/platform.h"
#include "ringcon_hid.h"   // 原装蓝牙 Ring-Con 的实时压力值

#define HIDBUS_SHARED_SIZE 0x1000u
#define HIDBUS_MAX_DEVICES 0x13u
#define HIDBUS_ENTRY_SIZE 0x80u
#define HIDBUS_DEVICE_ID_RINGCON 0x20u

// Ring-Con 轮询数据（RingConData.data）的数值约定：
// 游戏把 transfer memory 里的值当作“设备原始压力值”，并用 hidbus 命令回复里的
// 标定（静止约 2280、有效行程约 ±2500）解释它。原生驱动给出的是 -1..1 的归一化
// 力度，这里映射回 2280 ± 2500，与 pineapple ring_controller.cpp 的
// RingController::GetSensorValue（idle_value=2280、range=2500）完全一致。
#define RINGCON_IDLE_VALUE 2280
#define RINGCON_RANGE 2500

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
    uint64_t tmem_addr;      // transfer memory 的原始 guest 地址（tm->addr）
    uint64_t tmem_size;
    // 《健身环大冒险》适配：客户端传入的 transfer memory 对象。本运行时的映射是
    // “复制到客户端地址”，tm->mapped_addr 才是 guest 真正读的那份；后台 8 ms
    // 采样线程在每次写入前读取它。客户端在轮询期间会一直持有这个句柄，因此指针
    // 在 polling 置位期间有效（与 audren 保存 tm 指针的做法相同）。
    IpcTransferMemory *tmem;
    uint32_t command;        // 最近一次 Ring-Con 命令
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

// 初始化 hidbus 共享内存。每个 entry 0x80：
//   +0 is_connected, +4 is_connected_result, +8 is_enabled, +9 is_in_focus,
//   +A is_polling_mode, +C polling_mode。游戏按 BusHandle.internal_index 读取对应 entry。
static uint8_t *hidbus_shared(void) {
    plat_mutex_lock(&g_lock);
    if (!g_shared) {
        g_shared = mem_kernel_alloc(HIDBUS_SHARED_SIZE, 0x1000);
        memset(g_shared, 0, HIDBUS_SHARED_SIZE);
        for (unsigned i = 0; i < HIDBUS_MAX_DEVICES; i++) {
            uint8_t *e = g_shared + i * HIDBUS_ENTRY_SIZE;
            e[0] = 1;                    // is_connected
            poke32(e, 4, 0);             // ResultSuccess
            e[8] = 1;                    // is_enabled
            e[9] = 1;                    // is_in_focus
            e[10] = 0;                   // is_polling_mode
            poke32(e, 0x0c, 0);          // polling_mode
        }
        rt_log("[HLE_INFO] hidbus: shared memory 0x%x bytes at %#llx (all entries connected)",
               HIDBUS_SHARED_SIZE, (unsigned long long)(uintptr_t)g_shared);
    }
    uint8_t *p = g_shared;
    plat_mutex_unlock(&g_lock);
    return p;
}

static void update_entry(const HidbusSlot *slot, unsigned index) {
    if (!g_shared || index >= HIDBUS_MAX_DEVICES) return;
    uint8_t *e = g_shared + index * HIDBUS_ENTRY_SIZE;
    e[0] = slot && slot->initialized ? 1 : 0;
    poke32(e, 4, 0);
    e[8] = slot && slot->enabled ? 1 : 0;
    e[9] = 1;
    e[10] = slot && slot->polling ? 1 : 0;
    poke32(e, 0x0c, slot ? slot->polling_mode : 0);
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
        reply_u16(r + 4, 2500);
        reply_u16(r + 6, 228);
        reply_u16(r + 8, (uint16_t)-2500);
        reply_u16(r + 10, 239);
        reply_u16(r + 12, 2280);
        reply_u16(r + 14, 225);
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
// 读取当前 Ring-Con 力度并映射到设备原始值轴：
//   normalized -1..1 -> idle(2280) ± range(2500)。
// 没有物理 Ring-Con（还没连上/拔掉）时返回 idle 值，保证游戏每 8 ms 仍能拿到
// sampling_number 递增的合法样本（否则 SDK 会以为轮询停了）。
static int16_t ringcon_poll_value(int16_t *raw_out, float *norm_out, int *have_out) {
    int16_t raw = 0;
    float norm = 0.0f;
    int have = ringcon_hid_force(&raw, &norm);
    if (raw_out) *raw_out = raw;
    if (norm_out) *norm_out = norm;
    if (have_out) *have_out = have;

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
static void store_ringcon_data(uint8_t *entry, int16_t force) {
    uint16_t uf = (uint16_t)force;
    uint8_t data[8] = {0, 0, 0, 0, (uint8_t)(uf & 0xFF), (uint8_t)(uf >> 8), 0, 0};
    memcpy(entry + 0x08, data, sizeof data);   // polling_data.data
    entry[0x10] = 8;                           // out_size = sizeof(RingConData)
}

// RingConData：status=0(Valid)，force 取当前物理值；尾部 2 字节 padding。
static void fill_polling_data(uint64_t addr, uint64_t size) {
    if (!addr || size < 0x190) return;
    if (!plat_mem_readable(addr, 0x190)) return;
    uint8_t *p = (uint8_t *)(uintptr_t)addr;
    memset(p, 0, 0x190);
    poke32(p, 0x00, 0);            // DataAccessorHeader.result = Success
    poke64(p, 0x20, 9);            // latest_entry：指向最后写入的条目
    poke64(p, 0x28, 10);           // total_entries：与 yuzu 一致（条目数组共 11 个）
    int16_t force = ringcon_poll_value(NULL, NULL, NULL);
    for (unsigned i = 0; i < 10; i++) {
        uint8_t *e = p + 0x30 + i * 0x20;   // JoyEnableSixAxisPollingEntry
        uint64_t sample = i + 1;
        poke64(e, 0x00, sample);            // entry.sampling_number
        store_ringcon_data(e, force);
        poke64(e, 0x18, sample);            // polling_data.sampling_number
    }
}

// 《健身环大冒险》适配：JoyPolling 实时写入。
//
// 游戏/SDK 在 EnableJoyPollingReceiveMode 之后按 JoyEnableSixAxisDataAccessor 的
// ring LIFO 读样本：header.latest_entry 指向最新条目，条目 = 0x20 字节
// （sampling_number, RingConData[8], out_size, pad, polling sampling_number）。
// 这里严格按 pineapple hidbus_base.h / ring_controller.cpp OnUpdate 的顺序：
//   1) 先写 next 条目的内容（sampling_number 取上一条 + 1）；
//   2) 内存屏障；
//   3) 最后发布 header.latest_entry，保证 guest 不会读到半写入的条目。
static void hidbus_poll_write(HidbusSlot *slot) {
    uint64_t dst = slot->tmem_addr;
    if (slot->tmem) {
        uint64_t mapped = __atomic_load_n(&slot->tmem->mapped_addr, __ATOMIC_RELAXED);
        if (mapped) dst = mapped;
    }
    if (!dst || slot->tmem_size < 0x190 || !plat_mem_readable(dst, 0x190)) return;
    uint8_t *p = (uint8_t *)(uintptr_t)dst;

    uint64_t latest = peek64(p, 0x20);
    if (latest >= 11) latest = 0;               // 越界/未初始化：从头开始
    uint64_t next = (latest + 1) % 10;
    uint64_t sampling = peek64(p, 0x30 + latest * 0x20) + 1;
    if (!sampling) sampling = 1;

    int16_t raw = 0;
    float norm = 0.0f;
    int have = 0;
    int16_t force = ringcon_poll_value(&raw, &norm, &have);

    uint8_t *e = p + 0x30 + next * 0x20;
    poke64(e, 0x00, sampling);                  // entry.sampling_number
    store_ringcon_data(e, force);
    poke64(e, 0x18, sampling);                  // polling_data.sampling_number
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    poke64(p, 0x20, next);                      // 最后发布 latest_entry
    poke64(p, 0x28, 10);                        // total_entries（10 条有效条目）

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
            if (!s->handle || !s->polling || !s->tmem_addr) continue;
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
            hidbus_poll_write(s);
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
        uint8_t connected = slot && slot->initialized ? 1 : 0;
        ipc_out(rs, &connected, sizeof connected);
        rt_log("[HLE_INFO] hidbus: IsExternalDeviceConnected(handle=%#llx) -> %u", (unsigned long long)h,
               connected);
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
        rt_log("[HLE_INFO] hidbus: Initialize(handle=%#llx, npad=%u, bus=%u) -> connected", (unsigned long long)h,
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
            slot->tmem = NULL;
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
            plat_mutex_lock(&g_lock);
            slot->enabled = enable;
            update_entry(slot, handle_slot(h));
            plat_mutex_unlock(&g_lock);
        }
        rt_log("[HLE_INFO] hidbus: EnableExternalDevice(enable=%u, handle=%#llx)", enable,
               (unsigned long long)h);
        return;
    }
    case 6: {   // GetExternalDeviceId(BusHandle) -> u32 0x20
        uint64_t h = 0;
        if (rq->data_size >= 8) memcpy(&h, rq->data, 8);
        uint32_t id = HIDBUS_DEVICE_ID_RINGCON;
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
        if (slot) {
            plat_mutex_lock(&g_lock);
            slot->command = command;
            make_ringcon_reply(slot);
            reply_size = slot->reply_size;
            if (reply_size > sizeof reply) reply_size = sizeof reply;
            memcpy(reply, slot->reply, reply_size);
            // 命令回复就绪：唤醒等待 SetEventForSendCommandAsycResult 的客户端。
            if (slot->event_w) kern_event_signal(slot->event_w);
            plat_mutex_unlock(&g_lock);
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
        uint32_t handle = rq->ncopy ? rq->copy[0] : (rq->nmove ? rq->move[0] : 0);
        IpcTransferMemory *tm = handle ? kern_handle_get(handle, KERN_TMEM) : NULL;
        // 除了在 Enable 时写一份完整初始缓冲，还要启动 8 ms 后台线程持续更新
        // latest_entry / sampling_number 并把真实 Ring-Con 力度写进去。
        hidbus_start_polling_thread();
        if (slot) {
            plat_mutex_lock(&g_lock);
            slot->polling = 1;
            slot->polling_mode = mode;
            slot->tmem = tm;
            slot->tmem_addr = tm ? tm->addr : 0;
            slot->tmem_size = tm ? tm->size : tmem_size;
            update_entry(slot, handle_slot(h));
            if (slot->tmem_addr) {
                // 客户端可能在 Enable 之前就已经映射好了；优先写它真正读的那份副本。
                uint64_t mapped = tm ? __atomic_load_n(&tm->mapped_addr, __ATOMIC_RELAXED) : 0;
                fill_polling_data(mapped ? mapped : slot->tmem_addr, slot->tmem_size);
            }
            plat_mutex_unlock(&g_lock);
        }
        rt_log("[HLE_INFO] hidbus: EnableJoyPollingReceiveMode(size=%u, mode=%u, handle=%#llx, tmem=%#llx+%#llx)",
               tmem_size, mode, (unsigned long long)h, (unsigned long long)(tm ? tm->addr : 0),
               (unsigned long long)(tm ? tm->size : 0));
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
