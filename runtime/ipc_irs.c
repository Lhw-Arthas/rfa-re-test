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
// 《健身环大冒险》适配（2026-12-02）：TeraPlugin（心率 / 手部分析）现在接入真实
// 红外相机。RunTeraPluginProcessor 会把右侧 Joy-Con 切到 MCU 手部分析模式
// （0x08/0x09/0x0A），相机输出的每个 300 字节插件包由 ringcon_hid.c 原样追加到
// 共享内存的 TeraPlugin Lifo；游戏自己的 jaimev2 解码器与心率算法照常运行。
// 相机不在线/初始化失败时仍保持 yuzu 的降级路径（Unconnected/Stopped）。
//
// 其它处理器仍是台架实现：
//   - 共享内存按 StatusManager 布局初始化：9 个 DeviceFormat × 0xE30，
//     初始 Unconnected/Stopped/None，Run*Processor 成功后才写 Available/Ready/mode；
//   - RunMomentProcessor 在 Moment Lifo 中写入 48 个 MomentStatistic；
//   - GetImageTransferProcessorState/图像传输把 transfer memory 填成随时间脉动的
//     合法灰度图（TeraPlugin 路径不再使用这张合成图）。
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "dispatch.h"      // rt_dispatch_hook：心率管理器观察器
#include "host.h"
#include "ipc.h"
#include "platform/platform.h"
#include "ringcon_hid.h"   // 原生 IR 相机：开始/结束会话、状态查询

#define IRS_SHARED_SIZE 0x8000u
#define IRS_DEVICE_COUNT 9u
#define IRS_DEVICE_SIZE 0xE30u
#define IRS_MOMENT_LIFO 0x10u       // DeviceFormat.state.processor_raw_data 起点
#define IRS_MOMENT_ENTRY 0x258u
#define IRS_MOMENT_ENTRIES 6u
#define IRS_IMAGE_MAX 0x10000u

static uint8_t *g_irs_shared;        // 0x8000 字节 StatusManager（服务端规范副本）
// 《健身环大冒险》适配：本运行时的 svcMapSharedMemory 是“复制”而不是物理页别名
// （见 ipc.c 的 map_transfer_memory）。客户端映射后读的是它自己地址上的一份副本；
// 服务端继续写 g_irs_shared 源缓冲区时 guest 看不到。因此映射完成后把 guest 副本
// 地址记录在 g_irs_view，以下 poke32/poke64 在写规范副本的同时镜像到 guest 副本。
// 保留规范副本还能保证“客户端再次映射”时 map_transfer_memory 复制到的是最新状态。
static uint8_t *g_irs_view;          // guest 映射出来的那份副本（0 = 尚未映射）
static PlatMutex g_lock = PLAT_MUTEX_INIT;
static uint64_t g_irs_transfer;      // RunImageTransferProcessor 的 transfer memory 地址
static uint64_t g_irs_transfer_size;
static uint32_t g_irs_sample = 1;

// 写 32/64 位字段。若 p 位于 irs 共享内存的规范副本内，同时镜像到 guest 映射副本。
// g_irs_view 用原子读写发布，设备线程/服务线程都不需要额外加锁即可看到最新地址。
static void poke32(uint8_t *p, uint32_t off, uint32_t v) {
    memcpy(p + off, &v, 4);
    uint8_t *view = __atomic_load_n(&g_irs_view, __ATOMIC_ACQUIRE);
    uintptr_t base = (uintptr_t)g_irs_shared, a = (uintptr_t)p;
    if (view && base && a >= base && a + off + 4 <= base + IRS_SHARED_SIZE)
        __atomic_store_n((uint32_t *)(view + (a - base) + off), v, __ATOMIC_RELEASE);
}

static void poke64(uint8_t *p, uint32_t off, uint64_t v) {
    memcpy(p + off, &v, 8);
    uint8_t *view = __atomic_load_n(&g_irs_view, __ATOMIC_ACQUIRE);
    uintptr_t base = (uintptr_t)g_irs_shared, a = (uintptr_t)p;
    if (view && base && a >= base && a + off + 8 <= base + IRS_SHARED_SIZE)
        __atomic_store_n((uint64_t *)(view + (a - base) + off), v, __ATOMIC_RELEASE);
}

// 把“规范副本内的地址”换算成 guest 映射副本里的对应地址（未映射返回 NULL）。
// Lifo 的条目/计数器是整段 memcpy/原子写，不能走 poke32/64，所以需要这个辅助。
static uint8_t *irs_mirror_ptr(const uint8_t *src) {
    uint8_t *view = __atomic_load_n(&g_irs_view, __ATOMIC_ACQUIRE);
    uintptr_t base = (uintptr_t)g_irs_shared, a = (uintptr_t)src;
    if (!view || !base || a < base || a >= base + IRS_SHARED_SIZE) return NULL;
    return view + (a - base);
}

// ---- 《健身环大冒险》适配：TeraPlugin 共享内存 Lifo -----------------------------------
//
// 参考 switchbrew HID services 与 SDK（sdk.i64）的 StatusManager/RingLifo 实现：
//   DeviceFormat +0x00 camera_status (u32)
//                +0x04 camera_internal_status (u32)
//                +0x08 IrSensorMode (u64；TeraPluginProcessor = 5)
//                +0x10 ProcessorStateRingLifo
// Lifo：+0x00 Start (u64，最新写入序号)
//       +0x08 Count (u32，可读条目数，最大 5)
//       +0x10 6 个物理槽 × 0x140 字节（SDK 以 6 取模，一次最多返回 5 条）
// 每个 TeraPluginProcessorState：+0x00 sampling_number / +0x08 timestamp /
// +0x10 ambient_noise_level / +0x14 plugin_data[0x12C]。
//
// 关键点：相机在 MCU IR mode 0x08/0x09/0x0A 下输出的每个 300 字节数据片就是
// 一个完整的 plugin_data。这里只做“追加状态”，不解析、不合成；游戏自己的
// jaimev2 解码器与心率算法负责剩余全部工作。
#define IRS_TERA_LIFO_OFF 0x10u
#define IRS_TERA_ENTRY    0x140u
#define IRS_TERA_SLOTS    6u     // 物理槽数（RingLifo 取模 6）
#define IRS_TERA_MAX_READ 5u     // RingLifo<TeraPluginProcessorState,5> 一次最多 5 条

static uint8_t *g_tera_dev;         // 当前 TeraPlugin 的 DeviceFormat 块
static volatile int32_t g_tera_active;
static uint64_t g_tera_seq;         // 跨测量单调递增（游戏解码器按序号去重）
static uint32_t g_tera_written;     // 本次会话已写入的条目数（Count 只覆盖这些）
static uint32_t g_tera_blobs;       // 已追加的状态数
static uint32_t g_tera_mode_hist[4];// 包模式位统计（诊断）
static uint64_t g_tera_next_log_ns;

// 相机驱动每收到一个 300 字节插件包调用一次（右手柄设备线程）。
void irs_hle_tera_push(const uint8_t *data, unsigned len) {
    if (!data || !len) return;
    if (!__atomic_load_n(&g_tera_active, __ATOMIC_ACQUIRE)) return;
    unsigned n = len > 0x12Cu ? 0x12Cu : len;
    // jaimev2 包模式位：bit0*2 + bit1（LSB first）。只统计日志，过滤由游戏完成。
    unsigned pm = (((data[0] & 1u) << 1) | ((data[0] >> 1) & 1u)) & 3u;

    plat_mutex_lock(&g_lock);
    uint8_t *dev = g_tera_dev;
    if (!dev || !__atomic_load_n(&g_tera_active, __ATOMIC_RELAXED)) {
        plat_mutex_unlock(&g_lock);
        return;
    }
    // SDK 的 RingLifo::ReadFiltered 把 Start 当作“下一个写入位置”：
    //   有效区间 = [Start-Count, Start-1]，条目地址 = index % 6。
    // 因此环形索引必须从 0 开始按会话递增，Start 发布的是 idx+1；
    // 而条目里的 sampling_number 仍然使用跨会话单调序号（游戏按它去重）。
    uint64_t s = ++g_tera_seq;
    uint32_t idx = g_tera_written;   // 本次会话的环形索引（0 基）
    uint64_t ts = kern_now_ns();
    uint8_t *lifo = dev + IRS_TERA_LIFO_OFF;
    uint8_t *entry = lifo + 0x10 + (idx % IRS_TERA_SLOTS) * IRS_TERA_ENTRY;
    // 先写条目，再发布 Start/Count：SDK 端看到新序号时条目已经完整。
    memcpy(entry + 0x00, &s, 8);
    memcpy(entry + 0x08, &ts, 8);
    uint32_t ambient = 0;   // CameraAmbientNoiseLevel::Low
    memcpy(entry + 0x10, &ambient, 4);
    memset(entry + 0x14, 0, IRS_TERA_ENTRY - 0x14);
    memcpy(entry + 0x14, data, n);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    // 同步镜像到 guest 真正读取的那份副本（本运行时的共享内存映射是复制语义）。
    uint8_t *m_entry = irs_mirror_ptr(entry);
    if (m_entry) memcpy(m_entry, entry, IRS_TERA_ENTRY);
    g_tera_written++;   // 现在 g_tera_written 是“下一个写入位置”（SDK 的 Start 语义）
    uint32_t count = g_tera_written < IRS_TERA_MAX_READ ? g_tera_written : IRS_TERA_MAX_READ;
    uint64_t start = g_tera_written;
    uint8_t *m_lifo = irs_mirror_ptr(lifo);
    // 发布顺序必须是 Start 先、Count 后。SDK 的读窗口是 [Start-Count, Start-1]：
    // 如果先写 Count（Start 还是旧值），窗口下界会变成负数，读取端可能访问环形
    // 缓冲区之前的地址。先写 Start 的最大瞬时窗口只会少一条旧数据，始终非负。
    __atomic_store_n((uint64_t *)lifo, start, __ATOMIC_RELEASE);
    __atomic_store_n((uint32_t *)(lifo + 8), count, __ATOMIC_RELEASE);
    if (m_lifo) {
        __atomic_store_n((uint64_t *)m_lifo, start, __ATOMIC_RELEASE);
        __atomic_store_n((uint32_t *)(m_lifo + 8), count, __ATOMIC_RELEASE);
    }

    g_tera_blobs++;
    g_tera_mode_hist[pm]++;
    if (g_tera_blobs == 1) {
        // 第一个插件包的头部快照：jaimev2 ROK 包按位打包，模式位是前 2 bit。
        // 这行日志能在实机上直接看出相机是否真的在输出手部分析包。
        rt_log("[IR] tera-lifo: first plugin packet %02x %02x %02x %02x %02x %02x %02x %02x "
               "%02x %02x %02x %02x (mode bits=%u)", data[0], n > 1 ? data[1] : 0,
               n > 2 ? data[2] : 0, n > 3 ? data[3] : 0, n > 4 ? data[4] : 0,
               n > 5 ? data[5] : 0, n > 6 ? data[6] : 0, n > 7 ? data[7] : 0,
               n > 8 ? data[8] : 0, n > 9 ? data[9] : 0, n > 10 ? data[10] : 0,
               n > 11 ? data[11] : 0, pm);
    }
    uint64_t now = kern_now_ns();
    if (now >= g_tera_next_log_ns) {
        g_tera_next_log_ns = now + 1000000000ull;
        rt_log("[IR] tera-lifo: pushed=%u mode_hist m0=%u m1=%u m2=%u m3=%u first=%02x %02x %02x %02x "
               "(sampling=%llu)", g_tera_blobs, g_tera_mode_hist[0], g_tera_mode_hist[1],
               g_tera_mode_hist[2], g_tera_mode_hist[3], data[0], n > 1 ? data[1] : 0,
               n > 2 ? data[2] : 0, n > 3 ? data[3] : 0, (unsigned long long)s);
    }
    plat_mutex_unlock(&g_lock);
}

// 相机初始化失败/设备断开：把 DeviceFormat 标成 Unconnected/Stopped。游戏在
// sub_7100C47D20 里检查 GetIrCameraStatus()==0，会立刻走“红外不可用”的降级分支，
// 不会卡在测量界面。
void irs_hle_tera_fail(void) {
    plat_mutex_lock(&g_lock);
    if (__atomic_load_n(&g_tera_active, __ATOMIC_RELAXED)) {
        __atomic_store_n(&g_tera_active, 0, __ATOMIC_RELEASE);
        if (g_tera_dev) {
            poke32(g_tera_dev, 0x00, 2);   // IrCameraStatus::Unconnected
            // 注意不能写 Stopped(0)：SDK 的 StopImageProcessor 会轮询
            // GetImageProcessorStatus，其判据是 (internal_status - 5) > 2；
            // internal=0 会被当成“尚未停止”并空转约 5 秒（实机日志已复现）。
            // 5..7 都视为已停止，其中只有 Ready(7) 是相机的正常空闲状态。
            poke32(g_tera_dev, 0x04, 7);   // IrCameraInternalStatus::Ready（空闲）
        }
        g_tera_dev = NULL;
        rt_log("[HLE_WARN] irs: IR camera session failed; TeraPlugin device marked Unconnected");
    }
    plat_mutex_unlock(&g_lock);
}

// 开始一次 TeraPlugin 会话：清空 Lifo（Start/Count 都归零，SDK 会把它当作空环形
// 缓冲；条目里的 sampling_number 才是跨会话单调的），设置 DeviceFormat 的
// Available/Ready/mode=5，并登记当前设备块。调用方必须持有 g_lock。
static void tera_begin_locked(uint8_t *dev, uint32_t host_mode) {
    uint8_t *lifo = dev + IRS_TERA_LIFO_OFF;
    size_t lifo_bytes = 0x10 + IRS_TERA_SLOTS * IRS_TERA_ENTRY;
    memset(lifo, 0, lifo_bytes);
    // RingLifo 的 Start/Count 是“本会话环形缓冲的位置”，每次启动处理器都从 0 开始。
    // 条目里的采样号（entry.sampling_number）才需要跨会话单调递增——游戏按它去重；
    // 如果 Start 也用全局序号，SDK 的 [Start-Count, Start-1] 窗口会指向错的槽位。
    uint32_t zero = 0;
    uint64_t start0 = 0;
    memcpy(lifo + 8, &zero, 4);
    memcpy(lifo, &start0, 8);
    uint8_t *m_lifo = irs_mirror_ptr(lifo);
    if (m_lifo) {
        memset(m_lifo, 0, lifo_bytes);
        memcpy(m_lifo + 8, &zero, 4);
        memcpy(m_lifo, &start0, 8);
    }
    g_tera_dev = dev;
    g_tera_written = 0;
    g_tera_blobs = 0;
    (void)host_mode;   // 模式已由驱动与日志记录；Lifo 内容与主机模式无关
    memset(g_tera_mode_hist, 0, sizeof g_tera_mode_hist);
    g_tera_next_log_ns = kern_now_ns() + 1000000000ull;
    __atomic_store_n(&g_tera_active, 1, __ATOMIC_RELEASE);
}

// 停止 TeraPlugin 会话。unconnect=1 时同时把相机标成 Unconnected（Deactivate 路径）；
// 正常 StopImageProcessor 只把内部状态改成 Stopped，相机仍算 Available。
// 返回 1 表示确实有一个正在运行的 TeraPlugin 会话被停掉。
static int tera_stop(int unconnect) {
    int was = 0;
    plat_mutex_lock(&g_lock);
    if (__atomic_load_n(&g_tera_active, __ATOMIC_RELAXED)) {
        was = 1;
        __atomic_store_n(&g_tera_active, 0, __ATOMIC_RELEASE);
        if (g_tera_dev) {
            if (unconnect) poke32(g_tera_dev, 0x00, 2);   // Unconnected
            // 与 irs_hle_tera_fail 相同：必须写 Ready(7) 而不是 Stopped(0)，
            // SDK 的 StopImageProcessor 才会立即返回，不会空转约 5 秒。
            poke32(g_tera_dev, 0x04, 7);                  // Ready（相机空闲）
        }
        g_tera_dev = NULL;
    }
    plat_mutex_unlock(&g_lock);
    if (was) ringcon_hid_ir_end();
    return was;
}

// ---- 《健身环大冒险》适配：游戏侧心率管理器观察 ---------------------------------------
//
// main.i64 的 sub_7100C47D20（心率系统每帧更新）经由虚表入口 sub_710011E310 调用；
// 该入口是间接调用，可以用 rt_dispatch_hook 观察。管理器单例指针存放在
// main+0x22D9E48（运行时 = IDA - 0x100000000），字段（IDA 反编译核对）：
//   +0x10 state（0 Invalid / 1 WaitingForUser / 2/3 Measuring / 4 Completed / 5 Aborted）
//   +0x20 最近处理的采样序号
//   +0x24 progress（float，完成时 == 1.0）
//   +0x28 BPM（float）
//   +0x2C quality（float）
//   +0x1489 已启动 / +0x148A 中止 / +0x148B “插件数据已到达”
// 观察器只打印，不修改任何字段；它是判断“相机插件包是否被 jaimev2 接受”的关键日志。
#define RT_HR_MANAGER_SLOT 0x70022D9E48ull
#define RT_HR_UPDATE_FN    0x700011E310ull

static GuestFn g_hr_orig;

static uint64_t hr_manager_ptr(void) {
    if (!kern_readable_cached(RT_HR_MANAGER_SLOT, 8)) return 0;
    uint64_t p = 0;
    memcpy(&p, (const void *)(uintptr_t)RT_HR_MANAGER_SLOT, 8);
    return p;
}

static void obs_heart_rate(Cpu *c) {
    static uint64_t next_log_ns;
    static uint32_t last_state = 0xFFFFFFFFu;
    static uint32_t last_data = 0xFFFFFFFFu;
    // 先执行原函数：sub_710011E310 -> sub_7100C64520 -> sub_7100C47D20 才是本帧
    // 真正更新管理器字段的地方。观察放在后面，读到的是当前帧的结果（而不是上一帧）。
    int active = __atomic_load_n(&g_tera_active, __ATOMIC_ACQUIRE);
    if (g_hr_orig) g_hr_orig(c);
    if (active) {
        uint64_t m = hr_manager_ptr();
        if (m && kern_readable_cached(m + 0x10, 0x40) && kern_readable_cached(m + 0x1488, 4)) {
            uint32_t state = 0, sampling = 0;
            float progress = 0.0f, bpm = 0.0f, quality = 0.0f;
            uint8_t run = 0, abortf = 0, dataf = 0;
            memcpy(&state, (const void *)(uintptr_t)(m + 0x10), 4);
            memcpy(&sampling, (const void *)(uintptr_t)(m + 0x20), 4);
            memcpy(&progress, (const void *)(uintptr_t)(m + 0x24), 4);
            memcpy(&bpm, (const void *)(uintptr_t)(m + 0x28), 4);
            memcpy(&quality, (const void *)(uintptr_t)(m + 0x2C), 4);
            memcpy(&run, (const void *)(uintptr_t)(m + 0x1489), 1);
            memcpy(&abortf, (const void *)(uintptr_t)(m + 0x148A), 1);
            memcpy(&dataf, (const void *)(uintptr_t)(m + 0x148B), 1);
            uint64_t now = kern_now_ns();
            if (state != last_state || dataf != last_data || now >= next_log_ns) {
                last_state = state;
                last_data = dataf;
                next_log_ns = now + 500000000ull;
                rt_log("[IR] game heart-rate: state=%u bpm=%.1f progress=%.2f quality=%.2f "
                       "sampling=%u flags(run=%u abort=%u data=%u)", state, (double)bpm,
                       (double)progress, (double)quality, sampling, run, abortf, dataf);
            }
        }
    }
}

// hostfn_seal() 之后、guest 线程启动之前调用一次（boot.c）。
void irs_observe_heart_rate(void) {
    g_hr_orig = rt_dispatch_hook(RT_HR_UPDATE_FN, obs_heart_rate);
    if (g_hr_orig)
        rt_log("[HLE_INFO] irs: heart-rate manager observer installed at main+0x11E310 "
               "(reports state/BPM/progress/quality while the IR session is active)");
    else
        rt_log("[HLE_WARN] irs: cannot hook the heart-rate manager at main+0x11E310 (no dispatch slot); "
               "IR packet acceptance will not be visible in the log");
}

static uint8_t *irs_shared(void) {
    plat_mutex_lock(&g_lock);
    if (!g_irs_shared) {
        g_irs_shared = mem_kernel_alloc(IRS_SHARED_SIZE, 0x1000);
        memset(g_irs_shared, 0, IRS_SHARED_SIZE);
        // 与真实 StatusManager 构造函数一致：9 个 DeviceFormat 初始为
        // Unconnected/Stopped/None；只有 Run*Processor 成功后才变成 Available/Ready
        // 并写入对应 mode。这样游戏在处理器启动前查询 GetIrCameraStatus 会得到
        // “红外不可用”，不会误以为相机已就绪。
        for (unsigned i = 0; i < IRS_DEVICE_COUNT; i++) {
            uint8_t *d = g_irs_shared + i * IRS_DEVICE_SIZE;
            poke32(d, 0x00, 2);   // IrCameraStatus::Unconnected
            poke32(d, 0x04, 0);   // IrCameraInternalStatus::Stopped
            poke64(d, 0x08, 0);   // IrSensorMode::None
        }
        rt_log("[HLE_INFO] irs: shared memory 0x%x bytes at %#llx (9 cameras Unconnected/Stopped, 0x8000)",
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

// 客户端映射共享内存后的回调（ipc.c 的 map_transfer_memory 在复制完成后调用）。
// 把 guest 副本地址记录下来，后续所有 poke32/poke64 都会同时写规范副本和它。
static void irs_on_map(void *ctx, uint64_t addr) {
    (void)ctx;
    uint8_t *view = (uint8_t *)(uintptr_t)addr;
    plat_mutex_lock(&g_lock);
    __atomic_store_n(&g_irs_view, view, __ATOMIC_RELEASE);
    if (g_irs_shared && view && view != g_irs_shared)
        memcpy(view, g_irs_shared, IRS_SHARED_SIZE);   // 覆盖复制窗口内发生的更新
    plat_mutex_unlock(&g_lock);
    rt_log("[HLE_INFO] irs: client mapped the 0x%x-byte StatusManager at %#llx; "
           "service writes now mirror to that copy", IRS_SHARED_SIZE, (unsigned long long)addr);
}

static void return_irs_shmem(IpcResponse *rs) {
    uint8_t *p = irs_shared();
    IpcTransferMemory *t = calloc(1, sizeof *t);
    if (!t) rt_fatal("irs: shared memory handle allocation");
    t->addr = (uint64_t)(uintptr_t)p;
    t->size = IRS_SHARED_SIZE;
    t->perm = 3;
    t->on_map = irs_on_map;
    t->map_ctx = NULL;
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
        // 共享内存是复制映射：统计块也要镜像到 guest 读的那份副本。
        uint8_t *mstat = irs_mirror_ptr(stat);
        if (mstat) memcpy(mstat, v, sizeof v);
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
    case 303: {   // DeactivateIrsensor(aruid)
        int was = tera_stop(1);
        rt_log("[HLE_INFO] irs: DeactivateIrsensor -> 0%s", was ? " (IR camera stopped, device Unconnected)" : "");
        return;
    }
    case 304:   // GetIrsensorSharedMemoryHandle(aruid)
        return_irs_shmem(rs);
        return;
    case 305: {   // StopImageProcessor(handle, aruid)
        int was = tera_stop(0);
        rt_log("[HLE_INFO] irs: StopImageProcessor(handle=%#x) -> 0%s", arg_u32(rq, 0),
               was ? " (IR camera stopped, Ring-Con polling will resume)" : "");
        return;
    }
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
        poke32(d, 0x00, 0);   // Available
        poke32(d, 0x04, 7);   // Ready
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
        poke32(d, 0x00, 0);   // Available
        poke32(d, 0x04, 7);   // Ready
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
    case 310: {   // RunTeraPluginProcessor：心率 / 手部分析（RunHandAnalysis 走这里）
        // IPC 原始参数布局（sdk.i64 的 CoreMethodInfo 已核对）：
        //   [0..3]   IrCameraHandle
        //   [4..11]  PackedTeraPluginProcessorConfig
        //            { u16 major; u16 minor; u8 mode; u8 unk1; u8 unk2; u8 unk3 }
        //   [16..23] AppletResourceUserId
        // RunHandAnalysis 把 HandAnalysisMode 1..4 映射成 mode 5/6/7/0xA（switchbrew
        // HID services 与 sdk.i64 的 nn::irsensor::RunHandAnalysis 一致）。
        uint32_t handle = arg_u32(rq, 0);
        unsigned idx = device_index_from_handle(handle);
        uint8_t cfg[8] = {0};
        if (rq->data_size >= 12) memcpy(cfg, rq->data + 4, 8);
        uint32_t mode = cfg[4];
        uint32_t major = (uint32_t)cfg[0] | ((uint32_t)cfg[1] << 8);
        uint32_t minor = (uint32_t)cfg[2] | ((uint32_t)cfg[3] << 8);
        uint8_t *d = irs_shared() + idx * IRS_DEVICE_SIZE;
        // 新 RunTera 会话会取代旧 IR 请求。先使旧设备线程请求序号失效，
        // 避免旧初始化失败回调在新 Tera Lifo 登记后把新会话标成 Unconnected。
        ringcon_hid_ir_end();
        // 先把 DeviceFormat/Lifo 准备好，再通知驱动启动相机。顺序很重要：如果
        // 先 begin、后登记 g_tera_dev，驱动在极短的窗口内初始化失败时
        // irs_hle_tera_fail() 会看到 active=0 而不把相机标成 Unconnected。
        plat_mutex_lock(&g_lock);
        poke32(d, 0x00, 0);   // IrCameraStatus::Available
        poke32(d, 0x04, 7);   // IrCameraInternalStatus::Ready
        poke64(d, 0x08, 5);   // IrSensorMode::TeraPluginProcessor
        tera_begin_locked(d, mode);
        plat_mutex_unlock(&g_lock);
        int accepted = ringcon_hid_ir_begin(mode, major, minor);
        if (!accepted) {
            // 右侧 Joy-Con 不在线：保持与 yuzu 相同的“相机不可用”降级路径。
            plat_mutex_lock(&g_lock);
            __atomic_store_n(&g_tera_active, 0, __ATOMIC_RELEASE);
            if (g_tera_dev == d) {
                poke32(d, 0x00, 2);   // Unconnected
                // internal 状态必须是 Ready(7) 而不是 Stopped(0)：SDK 的
                // StopImageProcessor 轮询 GetImageProcessorStatus 时，(status-5)>2
                // 只有 5..7 才算“已停止”；写 0 会让跳过按钮空转约 5 秒。
                poke32(d, 0x04, 7);   // Ready（空闲）
                g_tera_dev = NULL;
            }
            plat_mutex_unlock(&g_lock);
        }
        rt_log("[HLE_INFO] irs: RunTeraPluginProcessor(handle=%#x, camera=%u, mode=%u, mcu=%u.%u, "
               "cfg=%02x %02x %02x %02x %02x %02x %02x %02x) -> %s", handle, idx, mode, major, minor,
               cfg[0], cfg[1], cfg[2], cfg[3], cfg[4], cfg[5], cfg[6], cfg[7],
               accepted ? "real IR camera starting" : "camera unavailable (no right Joy-Con)");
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
    case 313:   // SuspendImageProcessor：保留相机流，游戏恢复后还能继续读共享内存
        rt_log("[HLE_INFO] irs: SuspendImageProcessor -> 0 (IR camera keeps streaming)");
        return;
    case 318: {   // StopImageProcessorAsync
        int was = tera_stop(0);
        rt_log("[HLE_INFO] irs: StopImageProcessorAsync -> 0%s",
               was ? " (IR camera stopped, Ring-Con polling will resume)" : "");
        return;
    }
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
