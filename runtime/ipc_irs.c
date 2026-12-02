// 《健身环大冒险》适配：irs（红外传感器 / 心率）后端。
//
// Ring Fit 使用右侧 Joy-Con 的红外摄像头做心率检测。游戏通过 "irs" 服务访问：
//   cmd 302 ActivateIrsensor                        激活
//   cmd 303 DeactivateIrsensor                      停用
//   cmd 304 GetIrsensorSharedMemoryHandle           0x8000 共享内存 copy handle
//   cmd 305 StopImageProcessor                      停止处理器
//   cmd 306 RunMomentProcessor                      力矩/亮度统计（心率算法常用）
//   cmd 307 RunClusteringProcessor                  聚类
//   cmd 308 RunImageTransferProcessor               图像传输
//   cmd 309 GetImageTransferProcessorState          读取图像/采样状态
//   cmd 310 RunTeraPluginProcessor
//   cmd 311 GetNpadIrCameraHandle                   返回右 Joy-Con 的相机句柄
//   cmd 312 RunPointingProcessor
//   cmd 313 SuspendImageProcessor
//   cmd 314 CheckFirmwareVersion
//   cmd 315 SetFunctionLevel
//   cmd 316 RunImageTransferExProcessor
//   cmd 317 RunIrLedProcessor
//   cmd 318 StopImageProcessorAsync
//   cmd 319 ActivateIrsensorWithFunctionLevel
//
// 本实现不接触真实红外硬件：
//   - 共享内存按 yuzu irsensor/irs_types.h 的 StatusManager 布局初始化：9 个 DeviceFormat，
//     每个 0xE30，camera_status=Available(0)、camera_internal_status=Ready(7)；
//   - RunMomentProcessor 在 DeviceFormat.state 的 Moment Lifo 中写入一个“中心亮斑”的
//     48 个 MomentStatistic（average_intensity=0.5，centroid=(160,120)）；
//   - GetImageTransferProcessorState/图像传输会把 transfer memory/输出缓冲区填成随时间脉动的
//     合法灰度图，避免心率界面读到全 0 或非法长度而卡死。
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "host.h"
#include "ipc.h"
#include "platform/platform.h"

#define IRS_SHARED_SIZE 0x8000u
#define IRS_DEVICE_COUNT 9u
#define IRS_DEVICE_SIZE 0xE30u
#define IRS_MOMENT_LIFO 0x10u       // DeviceFormat.state.processor_raw_data 起点
#define IRS_MOMENT_ENTRY 0x258u
#define IRS_MOMENT_ENTRIES 6u
#define IRS_IMAGE_MAX 0x10000u

static uint8_t *g_irs_shared;        // 0x8000 字节 StatusManager
static PlatMutex g_lock = PLAT_MUTEX_INIT;
static uint64_t g_irs_transfer;      // RunImageTransferProcessor 的 transfer memory 地址
static uint64_t g_irs_transfer_size;
static uint32_t g_irs_sample = 1;

static void poke32(uint8_t *p, uint32_t off, uint32_t v) { memcpy(p + off, &v, 4); }
static void poke64(uint8_t *p, uint32_t off, uint64_t v) { memcpy(p + off, &v, 8); }

static uint8_t *irs_shared(void) {
    plat_mutex_lock(&g_lock);
    if (!g_irs_shared) {
        g_irs_shared = mem_kernel_alloc(IRS_SHARED_SIZE, 0x1000);
        memset(g_irs_shared, 0, IRS_SHARED_SIZE);
        for (unsigned i = 0; i < IRS_DEVICE_COUNT; i++) {
            uint8_t *d = g_irs_shared + i * IRS_DEVICE_SIZE;
            poke32(d, 0x00, 0);   // IrCameraStatus::Available
            poke32(d, 0x04, 7);   // IrCameraInternalStatus::Ready
            poke64(d, 0x08, 0);   // IrSensorMode::None
        }
        rt_log("[HLE_INFO] irs: shared memory 0x%x bytes at %#llx (9 cameras Available/Ready, 0x8000)",
               IRS_SHARED_SIZE, (unsigned long long)(uintptr_t)g_irs_shared);
    }
    uint8_t *p = g_irs_shared;
    plat_mutex_unlock(&g_lock);
    return p;
}

static uint32_t arg_u32(const IpcRequest *rq, uint32_t off) {
    uint32_t v = 0;
    if (rq->data_size >= off + 4) memcpy(&v, rq->data + off, 4);
    return v;
}

static const IpcBuffer *write_buffer(const IpcRequest *rq, unsigned index) {
    if (index < rq->nb && rq->b[index].size) return &rq->b[index];
    if (index < rq->nc) return &rq->c[index];
    return NULL;
}

static void return_irs_shmem(IpcResponse *rs) {
    uint8_t *p = irs_shared();
    IpcTransferMemory *t = calloc(1, sizeof *t);
    if (!t) rt_fatal("irs: shared memory handle allocation");
    t->addr = (uint64_t)(uintptr_t)p;
    t->size = IRS_SHARED_SIZE;
    t->perm = 3;
    uint32_t h = kern_handle_new(KERN_TMEM, t);
    rs->copy[rs->ncopy++] = h;
    rt_log("[HLE_INFO] irs: GetIrsensorSharedMemoryHandle -> copy handle=%#x (%#llx+%#x)", h,
           (unsigned long long)(uintptr_t)p, IRS_SHARED_SIZE);
}

// 相机句柄来自低字节 npad_id；DeviceFormat 数组按 NpadIdTypeToIndex 的顺序，Player1 -> 0。
static unsigned device_index_from_handle(uint32_t handle) {
    unsigned id = handle & 0xff;
    return id < IRS_DEVICE_COUNT ? id : 0;
}

// 填一个“中心亮斑”的 MomentProcessorState。Lifo 的当前条目是 sampling_number % 6，
// 所以 sampling_number=1 时写 entries[1]（yuzu 的 WriteNextEntry 也是先自增再写）。
static void fill_moment(uint8_t *device) {
    uint8_t *lifo = device + IRS_MOMENT_LIFO;
    uint32_t sample = g_irs_sample++;
    poke64(lifo, 0x00, sample);      // Lifo.sampling_number
    uint64_t count = sample < IRS_MOMENT_ENTRIES ? sample : IRS_MOMENT_ENTRIES;
    poke64(lifo, 0x08, count);       // Lifo.buffer_count
    uint8_t *entry = lifo + 0x10 + (sample % IRS_MOMENT_ENTRIES) * IRS_MOMENT_ENTRY;
    poke64(entry, 0x00, sample);     // MomentProcessorState.sampling_number
    poke64(entry, 0x08, (uint64_t)kern_now_ns());   // timestamp
    poke32(entry, 0x10, 0);          // CameraAmbientNoiseLevel::Low
    // 48 个 MomentStatistic：average_intensity=0.5f, centroid=(160,120)，模拟画面中心有一个稳定的红外亮斑。
    uint8_t *stat = entry + 0x18;
    for (unsigned i = 0; i < 48; i++, stat += 0x0c) {
        float v[3] = {0.5f, 160.0f, 120.0f};
        memcpy(stat, v, sizeof v);
    }
}

// 生成一张会随时间轻微脉动的灰度图，写入 transfer memory 和可选输出缓冲区。
// 数值范围 32..159，既不会全 0，也不会触发“图像过曝/全黑”一类校验。
static void fill_image(uint64_t addr, uint64_t size, uint32_t sample) {
    if (!addr || !size) return;
    uint64_t n = size > IRS_IMAGE_MAX ? IRS_IMAGE_MAX : size;
    if (!plat_mem_readable(addr, n)) return;
    uint8_t *p = (uint8_t *)(uintptr_t)addr;
    uint32_t base = 96 + (sample % 32);
    for (uint64_t i = 0; i < n; i++) p[i] = (uint8_t)(base + ((i * 17 + sample * 13) & 0x1f));
}

void irs_server_handler(IpcSession *s, const IpcRequest *rq, IpcResponse *rs) {
    (void)s;
    switch (rq->cmd) {
    case 302:   // ActivateIrsensor(aruid)
        rt_log("[HLE_INFO] irs: ActivateIrsensor -> 0");
        return;
    case 303:   // DeactivateIrsensor(aruid)
        rt_log("[HLE_INFO] irs: DeactivateIrsensor -> 0");
        return;
    case 304:   // GetIrsensorSharedMemoryHandle(aruid)
        return_irs_shmem(rs);
        return;
    case 305:   // StopImageProcessor(handle, aruid)
        rt_log("[HLE_INFO] irs: StopImageProcessor(handle=%#x) -> 0", arg_u32(rq, 0));
        return;
    case 306: {   // RunMomentProcessor(handle, aruid, config) -> 心率常用的亮度矩
        uint32_t handle = arg_u32(rq, 0);
        unsigned idx = device_index_from_handle(handle);
        uint8_t *d = irs_shared() + idx * IRS_DEVICE_SIZE;
        plat_mutex_lock(&g_lock);
        poke32(d, 0x00, 0);   // Available
        poke32(d, 0x04, 7);   // Ready
        poke64(d, 0x08, 1);   // IrSensorMode::MomentProcessor
        fill_moment(d);
        plat_mutex_unlock(&g_lock);
        rt_log("[HLE_INFO] irs: RunMomentProcessor(handle=%#x, camera=%u) -> Moment data", handle, idx);
        return;
    }
    case 307: {   // RunClusteringProcessor
        uint32_t handle = arg_u32(rq, 0);
        unsigned idx = device_index_from_handle(handle);
        uint8_t *d = irs_shared() + idx * IRS_DEVICE_SIZE;
        plat_mutex_lock(&g_lock);
        poke64(d, 0x08, 2);   // ClusteringProcessor
        plat_mutex_unlock(&g_lock);
        rt_log("[HLE_INFO] irs: RunClusteringProcessor(handle=%#x, camera=%u) -> 0", handle, idx);
        return;
    }
    case 308:   // RunImageTransferProcessor
    case 316: { // RunImageTransferExProcessor
        uint32_t handle = arg_u32(rq, 0);
        unsigned idx = device_index_from_handle(handle);
        uint32_t h = rq->ncopy ? rq->copy[0] : (rq->nmove ? rq->move[0] : 0);
        IpcTransferMemory *tm = h ? kern_handle_get(h, KERN_TMEM) : NULL;
        uint8_t *d = irs_shared() + idx * IRS_DEVICE_SIZE;
        plat_mutex_lock(&g_lock);
        poke64(d, 0x08, 3);   // ImageTransferProcessor
        g_irs_transfer = tm ? tm->addr : 0;
        g_irs_transfer_size = tm ? tm->size : 0;
        if (g_irs_transfer) fill_image(g_irs_transfer, g_irs_transfer_size, g_irs_sample);
        plat_mutex_unlock(&g_lock);
        rt_log("[HLE_INFO] irs: %s(handle=%#x, camera=%u, tmem=%#llx+%#llx) -> 0",
               rq->cmd == 308 ? "RunImageTransferProcessor" : "RunImageTransferExProcessor", handle, idx,
               (unsigned long long)(tm ? tm->addr : 0), (unsigned long long)(tm ? tm->size : 0));
        return;
    }
    case 309: {   // GetImageTransferProcessorState(Out<state>, handle, aruid, OutBuffer)
        uint32_t handle = arg_u32(rq, 0);
        unsigned idx = device_index_from_handle(handle);
        uint32_t sample;
        plat_mutex_lock(&g_lock);
        sample = g_irs_sample++;
        if (g_irs_transfer) fill_image(g_irs_transfer, g_irs_transfer_size, sample);
        plat_mutex_unlock(&g_lock);
        // ImageTransferProcessorState { u64 sampling_number; u32 ambient_noise_level; u32 pad; } = 0x10
        uint8_t state[16] = {0};
        poke64(state, 0, sample);
        poke32(state, 8, 0);   // CameraAmbientNoiseLevel::Low
        ipc_out(rs, state, sizeof state);
        const IpcBuffer *out = write_buffer(rq, 0);
        if (out && out->size) {
            uint64_t n = out->size > IRS_IMAGE_MAX ? IRS_IMAGE_MAX : out->size;
            if (plat_mem_readable(out->addr, n)) {
                uint8_t *p = (uint8_t *)(uintptr_t)out->addr;
                uint32_t base = 96 + (sample % 32);
                for (uint64_t i = 0; i < n; i++) p[i] = (uint8_t)(base + ((i * 17 + sample * 13) & 0x1f));
            }
        }
        rt_log("[HLE_INFO] irs: GetImageTransferProcessorState(handle=%#x, camera=%u, sample=%u) -> image", handle,
               idx, sample);
        return;
    }
    case 310: {   // RunTeraPluginProcessor：开场“把拇指放到红外摄像头上”的同步步骤
        // 《健身环大冒险》适配：与 yuzu TeraPluginProcessor 的构造函数完全一致。
        // 旧实现只返回成功、不写 DeviceFormat：设备仍停在 Available/Ready/None，
        // 游戏以为红外相机已就绪，会一直轮询 TeraPlugin 的 plugin_data（未公开协议，
        // 无法伪造），于是同步步骤永远没有反应。这里把相机标成 Unconnected、
        // 处理器 Stopped、mode 写 TeraPluginProcessor(5)：游戏按“红外相机不可用”
        // 走降级/跳过分支（yuzu 上可以正常通过这一步）。
        uint32_t handle = arg_u32(rq, 0);
        unsigned idx = device_index_from_handle(handle);
        uint8_t *d = irs_shared() + idx * IRS_DEVICE_SIZE;
        plat_mutex_lock(&g_lock);
        poke32(d, 0x00, 2);   // IrCameraStatus::Unconnected
        poke32(d, 0x04, 0);   // IrCameraInternalStatus::Stopped
        poke64(d, 0x08, 5);   // IrSensorMode::TeraPluginProcessor
        plat_mutex_unlock(&g_lock);
        rt_log("[HLE_INFO] irs: RunTeraPluginProcessor(handle=%#x, camera=%u) -> camera unavailable "
               "(Unconnected/Stopped; yuzu-compatible)", handle, idx);
        return;
    }
    case 312:   // RunPointingProcessor
    case 317:   // RunIrLedProcessor
        rt_log("[HLE_INFO] irs: cmd %u -> 0 (processor stub)", rq->cmd);
        return;
    case 311: {   // GetNpadIrCameraHandle(Out<IrCameraHandle>, npad_id)
        uint32_t npad = arg_u32(rq, 0);
        uint8_t out[4] = {(uint8_t)npad, 7 /* NpadStyleIndex::JoyconRight */, 0, 0};
        uint32_t handle_out = 0;
        memcpy(&handle_out, out, sizeof handle_out);
        ipc_out(rs, out, sizeof out);
        rt_log("[HLE_INFO] irs: GetNpadIrCameraHandle(npad=%u) -> handle=%#x (right Joy-Con)", npad, handle_out);
        return;
    }
    case 313:   // SuspendImageProcessor
    case 318:   // StopImageProcessorAsync
        rt_log("[HLE_INFO] irs: cmd %u -> 0 (suspended/stopped)", rq->cmd);
        return;
    case 314:   // CheckFirmwareVersion(handle, packed_mcu_version, aruid)
        rt_log("[HLE_INFO] irs: CheckFirmwareVersion(handle=%#x) -> 0", arg_u32(rq, 0));
        return;
    case 315:   // SetFunctionLevel
    case 319:   // ActivateIrsensorWithFunctionLevel
        rt_log("[HLE_INFO] irs: cmd %u (function level) -> 0", rq->cmd);
        return;
    default:
        rt_log("[HLE_WARN] irs: unimplemented cmd=%u (type %u, data %u bytes); returning ResultSuccess", rq->cmd,
               rq->type, rq->data_size);
        return;
    }
}
