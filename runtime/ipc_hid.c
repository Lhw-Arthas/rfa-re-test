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
// 副本整体清零、重建所有 Npad LIFO；随后 nn::hid::GetNpadStyleSet 的低层实现
// （sdk+0x357290，经 GOT 0x7003DE4468 调用导入函数）从副本读到 style_tag=0，返回 0x58CCA，
// 包装层在 sdk+0x357318 断言退出。之前服务端只写 mem_kernel_alloc 的源缓冲区，SDK 根本看不到，
// 所以把 Player1 从 FullKey 改成 JoyDual 也不会改变结果。
//
// 修复分两层，缺一不可：
//   1) ipc.c 在复制完成后调用 IpcTransferMemory.on_map → hid_on_mapped：把 g_hid.shared 切到
//      客户端副本。之后我们的 Npad 状态读写与 SDK 看到的是同一份内存。
//   2) boot.c 在 ldr_load 之后、hostfn_seal 之前调用 hid_patch_sdk_style_get()：只替换
//      sdk 模块 0x7003DE4468 这个导入槽（唯一调用者是 sdk+0x357290），用 host 函数按
//      NpadIdType 返回 JoyDual/Handheld/未连接，直接绕过低层 getter 的 0x58CCA。
// 另外 hid_repair_npad_state() 会在发现 SDK 把 style_tag 清零后恢复 Player1/Handheld 状态，
// 并在 NN_ABORT 诊断时打印当前共享内存视图，便于后续排查。
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "host.h"
#include "input.h"    // input_poll：把宿主键盘/手柄合并成 Switch npad 按键与摇杆
#include "ipc.h"
#include "ov.h"       // ov_handheld()：把当前运行模式（docked/handheld）映射成 Npad 样式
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
// 10 个 NpadSharedMemoryEntry 的下标：0..7 = Player1..8，8 = Other，9 = Handheld（NpadIdType 0x20）。
#define HID_NPAD_ID_HANDHELD 9u
#define HID_NPAD_FULLKEY_LIFO 0x28u
#define HID_NPAD_HANDHELD_LIFO 0x378u
#define HID_NPAD_JOY_DUAL_LIFO 0x6C8u
#define HID_NPAD_JOY_LEFT_LIFO 0xA18u
#define HID_NPAD_JOY_RIGHT_LIFO 0xD68u
#define HID_NPAD_DEVICE_TYPE 0x4188u
#define HID_NPAD_SYSTEM_PROPERTIES 0x4190u
// Lifo<NPadGenericState,17>：头 0x20（timestamp/total/tail/count），随后 17 个
// AtomicStorage<NPadGenericState>，每个 8 字节 sampling + 0x28 字节状态 = 0x30。
// 共享内存布局取自 pineapple-src hid/ring_lifo.h 与 npad_types.h。
#define HID_LIFO_ENTRIES 17u
#define HID_LIFO_ENTRY_SIZE 0x30u

// sdk 模块 f_70031380e0 从 0x7003DE4000 + 0x468 读取导入函数指针，唯一的调用者是
// sdk+0x357290（f_7002f57290，即 nn::hid::GetNpadStyleSet 的低层包装）。
// 换算成模块内偏移：0x7003DE4000 - sdk 模块基址(0x7002C00000) = 0x11E4000；再加 0x468。
// 该低层 getter 返回 ResultNpadNotConnected(0x58cca)——SDK 把客户端映射的 HID 共享内存
// 清空后，从里面读到的 Player1 style_tag 是 0。直接替换这个 GOT 槽即可绕过它。
//
// 注意：这里只保存“sdk 模块内偏移”，不能写 MOD_SDK_BASE / MOD_SDK_SIZE。原因是发布用的
// libxc3rt.a 由 tools/build_game.py --make-runtime-lib 编译，它的 include 路径指向
// tools/runtime-layout/layout.h；该头文件按设计只暴露 MOD_MAIN_BASE 和 MOD_COUNT，
// 其余 MOD_* 宏在发布构建里根本不存在（会报 use of undeclared identifier）。
// 真正的 sdk 基址/大小在 ldr_load 之后用 ldr_module() 按模块名动态查询。
#define HID_SDK_GET_STYLE_GOT_OFF 0x11e4468ull

typedef struct {
    uint8_t *shared;               // guest 可见的 0x40000 字节 HID 共享内存（映射后切到客户端地址）
    uint32_t style_set;            // 游戏最近一次 SetSupportedNpadStyleSet 的值
    int shared_mapped;             // 1 = shared 指向 guest 通过 svcMapSharedMemory 映射出的副本
} HidState;

static HidState g_hid = {.style_set = HID_STYLE_JOY_DUAL};
static PlatMutex g_lock = PLAT_MUTEX_INIT;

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

// 当前运行模式对应的 NpadIdType 在 10 个共享内存条目中的下标：
//   docked   -> Player1 = 下标 0
//   handheld -> Handheld = 下标 9（NpadIdType 0x20）
static uint32_t hid_active_entry_index(void) { return ov_handheld() ? HID_NPAD_ID_HANDHELD : 0u; }
static uint8_t *hid_active_entry(uint8_t *p) { return p + HID_NPAD_BASE + hid_active_entry_index() * HID_NPAD_ENTRY; }

// 《健身环大冒险》在硬件上强制使用双 Joy-Con（右手 Ring-Con、左手腿部固定带），
// 即 NpadStyleTag 的 JoyDual 位。注意位掩码来自 pineapple-src/src/core/hid/hid_types.h：
//   Fullkey=1<<0=0x01, Handheld=1<<1=0x02, JoyDual=1<<2=0x04,
//   JoyLeft=1<<3=0x08, JoyRight=1<<4=0x10。
// 0x58cca 是 HID 模块的 ResultNpadNotConnected(710)；SDK 低层 getter 在共享内存 style_tag
// 为 0 时就会返回这个错误，而不是返回样式 0。下面这组值是 sdk 自己的共享内存初始化函数
// f_7002f48b80 使用的同一套偏移（npad 0x9A00，handheld 0x378，joy_dual 0x6C8，...），
// 已与 gen/sdk/sdk_0020.c 第 54927 行起的初始化代码逐项核对。
static void hid_fill_active_pad(uint8_t *p) {
    if (ov_handheld()) {
        // 掌机模式：游戏查询 NpadIdType::Handheld(0x20)，对应共享内存下标 9。
        // 该条目的 style_tag 写 Handheld(2)，handheld LIFO 写“已连接”。
        uint8_t *e = hid_active_entry(p);
        hid_poke32(e, 0x00, 2);                      // style_tag = Handheld(0x02)
        hid_poke32(e, 0x04, 0);                      // NpadJoyAssignmentMode::Dual
        hid_init_lifo(e + HID_NPAD_HANDHELD_LIFO, 0x01);   // NpadAttribute::Connected
        return;
    }

    uint8_t *e = hid_active_entry(p);                // docked：Player1 的 NpadSharedMemoryEntry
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
}

// 当前活动条目在整块共享内存中的 style_tag 偏移；用于判断 SDK 是否把共享内存清零。
static uint32_t hid_active_style_offset(void) { return HID_NPAD_BASE + hid_active_entry_index() * HID_NPAD_ENTRY; }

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
// 把键盘/手柄的按键和摇杆写进当前活动 Npad（docked=Player1 JoyDual，handheld=Handheld）
// 的 Lifo。写法严格遵循 ring_lifo.h 的 WriteNextEntry：先填 next 条目，最后才发布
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

static void hid_push_input_sample(void) {
    uint64_t buttons = 0;
    int32_t lx = 0, ly = 0, rx = 0, ry = 0;
    input_poll(&buttons, &lx, &ly, &rx, &ry);   // 菜单打开时返回全 0，不会把菜单操作传给游戏
    plat_mutex_lock(&g_lock);
    uint8_t *p = g_hid.shared;
    if (!p || !g_hid.shared_mapped) {
        plat_mutex_unlock(&g_lock);
        return;
    }
    int handheld = ov_handheld();
    uint8_t *e = p + HID_NPAD_BASE + (handheld ? HID_NPAD_ID_HANDHELD : 0u) * HID_NPAD_ENTRY;
    uint32_t conn = handheld ? 0x01u : 0x15u;   // Connected / 左右 Joy-Con 都连接
    hid_lifo_write_sample(e + (handheld ? HID_NPAD_HANDHELD_LIFO : HID_NPAD_JOY_DUAL_LIFO), buttons, lx, ly, rx, ry,
                          conn);
    plat_mutex_unlock(&g_lock);
    // 第一条样本单独打印，确认 125 Hz 采样线程真的在写 guest 可见的 Lifo。
    static volatile int32_t first;
    if (!plat_xchg32(&first, 1))
        rt_log("[HLE_INFO] hid: live Npad Lifo sampling started (%s, buttons=%#llx)",
               handheld ? "Handheld" : "Player1 JoyDual", (unsigned long long)buttons);
    // 前几次按键样本打印出来，确认键盘/手柄真的进入了 guest 共享内存（不打印每帧的空样本）。
    static volatile int32_t logs;
    if (buttons && plat_xadd32(&logs, 1) < 16)
        rt_log("[HLE_INFO] hid: guest Npad sample buttons=%#llx stick L=(%d,%d) R=(%d,%d) (%s)",
               (unsigned long long)buttons, lx, ly, rx, ry, handheld ? "Handheld" : "Player1 JoyDual");
}

static void hid_input_main(void *arg) {
    (void)arg;
    for (;;) {
        plat_wait_ns(8000000ull);   // 8 ms ≈ 125 Hz；高于游戏 60 fps 的采样需求，延迟也足够低
        hid_push_input_sample();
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
    rt_log("[HLE_INFO] hid: guest Npad input sampler started (125 Hz; writes the active JoyDual/Handheld Lifo)");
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
        rt_log("[HLE_INFO] hid: initialized %s Npad state (docked Player1=JoyDual / handheld=Handheld)",
               ov_handheld() ? "Handheld" : "Player1 JoyDual");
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
    plat_mutex_unlock(&g_lock);
    rt_log("[HLE_INFO] hid: client mapped HID shared memory at %#llx; service now reads/writes that copy",
           (unsigned long long)addr);
    // 映射完成后才能安全写入 guest 真正读取的那份副本；从这一刻开始周期性刷新 Npad Lifo。
    hid_start_input_thread();
}

// SDK 的 nn::hid::Initialize / CreateAppletResource 客户端路径会在映射后把整块 HID 共享内存
// 重新初始化（gen/sdk/sdk_0020.c f_7002f48b80：清零各段并把所有 Npad LIFO 清空）。这会抹掉
// 我们在 GetSharedMemoryHandle 时填好的 Npad 连接状态，导致随后的 GetNpadStyleSet 读到
// style_tag=0 并返回 0x58cca。这里检查当前活动条目（Player1 或 Handheld）的 style_tag，
// 只要被清掉就重新写入连接状态；已经是目标样式时不写，避免每帧重置 LIFO 的 sampling_number。
static void hid_repair_npad_state(const char *why) {
    plat_mutex_lock(&g_lock);
    uint8_t *p = g_hid.shared;
    if (!p || !plat_mem_readable((uint64_t)(uintptr_t)p + HID_NPAD_BASE, 10ull * HID_NPAD_ENTRY)) {
        plat_mutex_unlock(&g_lock);
        return;
    }
    uint32_t style_off = hid_active_style_offset();
    uint32_t want_style = ov_handheld() ? 2u : HID_STYLE_JOY_DUAL;
    uint32_t before = hid_peek32(p, style_off);
    if (before == want_style) {
        plat_mutex_unlock(&g_lock);
        return;
    }
    hid_fill_active_pad(p);
    uint32_t after = hid_peek32(p, style_off);
    plat_mutex_unlock(&g_lock);
    rt_log("[HLE_INFO] hid: restored %s Npad state after SDK shared-memory init (%s): style_tag %#x -> %#x",
           ov_handheld() ? "Handheld" : "Player1 JoyDual", why, before, after);
}

// sdk 模块 GOT 槽 0x11E4468 的替换函数。sdk+0x357290 的调用约定是：
//   x0 = NpadStyleSet* 输出（u32*）
//   x1 = const NpadIdType* 输入（u32*）
//   返回 w0 = Result（0 = 成功）
// 真正的 SDK 低层实现会去读共享内存并在未连接时返回 710；这里直接按运行模式给出结果：
//   Player1（docked id 0 / handheld id 0x20）返回 JoyDual(4) / Handheld(2)
//   其它 Player2..8 返回样式 0 + ResultSuccess，让游戏的“可选第二玩家”探测正常结束，
//   而不是在 SDK 内部断言 0x58cca。
static void ov_sdk_hid_style_get(Cpu *c) {
    uint32_t *out = (uint32_t *)arg_p(c, 0);
    const uint32_t *idp = (const uint32_t *)arg_p(c, 1);
    uint32_t id = 0xffffffffu;
    if (idp) memcpy(&id, idp, sizeof id);

    // 先修复共享内存：即使 SDK 在我们最后一次 hid IPC 之后又初始化过，这里也能把它恢复，
    // 保证随后真正读取 Npad 状态的 SDK 代码看到的是已连接状态。
    hid_repair_npad_state("SDK GetNpadStyleSet");

    uint32_t want_id = ov_handheld() ? 0x20u : 0u;
    uint32_t want_style = ov_handheld() ? 2u : HID_STYLE_JOY_DUAL;
    uint32_t style = (id == want_id) ? want_style : 0;
    if (out) memcpy(out, &style, sizeof style);

    // 该函数可能在游戏主循环里被反复调用：只打印前 8 次，足够看到启动阶段的
    // Player1(0) / Player2(1) / Handheld(0x20) 查询，又不会刷屏。
    static volatile int32_t calls;
    if (plat_xadd32(&calls, 1) < 8) {
        rt_log("[HLE_INFO] hid: SDK detail GetNpadStyleSet(id=%#x) -> style=%#x (ResultSuccess); "
               "Player1=%s, other Npad ids unconnected", id, style,
               want_style == HID_STYLE_JOY_DUAL ? "JoyDual" : "Handheld");
    }
    ret_x(c, 0);
}

// 《健身环大冒险》适配：在 ldr_load 之后、hostfn_seal 之前调用。
// 只替换 sdk 模块里 GetNpadStyleSet 的导入槽（f_70031380e0 专用），不碰其它 HID API；
// 这样既保留 SDK 的共享内存访问器，又绕过它把“未连接”当成 0x58cca 的断言。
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
    if (!sdk) {
        rt_log("[HLE_WARN] hid: sdk module is not loaded; GetNpadStyleSet GOT not patched");
        return;
    }

    uint64_t slot = sdk->base + HID_SDK_GET_STYLE_GOT_OFF;
    if (slot + sizeof(uint64_t) > sdk->base + sdk->size) {
        rt_log("[HLE_WARN] hid: SDK GetNpadStyleSet GOT slot %#llx is outside the sdk module "
               "(%#llx+%#llx); not patched",
               (unsigned long long)slot, (unsigned long long)sdk->base, (unsigned long long)sdk->size);
        return;
    }
    if (!plat_mem_readable(slot, sizeof(uint64_t))) {
        rt_log("[HLE_WARN] hid: SDK GetNpadStyleSet GOT slot %#llx is not readable; not patched",
               (unsigned long long)slot);
        return;
    }

    uint64_t fn = hostfn_register("<hid SDK detail GetNpadStyleSet>", ov_sdk_hid_style_get);
    uint64_t old = 0;
    memcpy(&old, (const void *)(uintptr_t)slot, sizeof old);

    // loader 在 ldr_load 末尾把 text+rodata 设成只读；绝大多数情况下 GOT 在可写 data 段，
    // 但不同版本 NSO 的段布局可能把 GOT 页放进只读区。写之前做一次保护状态检查：
    // 只读页临时改成 RW，写完立刻恢复，避免在只读页上 memcpy 触发访问异常。
    uint64_t page = slot & ~0xfffull, end = 0;
    int st = plat_mem_state(page, page + 0x1000, &end);
    if (st != PLAT_PROT_RW && st != PLAT_PROT_READ) {
        rt_log("[HLE_WARN] hid: SDK GOT page %#llx is not committed (state %d); not patched",
               (unsigned long long)page, st);
        return;
    }
    if (st == PLAT_PROT_READ && !plat_mem_protect(page, 0x1000, PLAT_PROT_RW)) {
        rt_log("[HLE_WARN] hid: cannot make SDK GOT page %#llx writable; not patched",
               (unsigned long long)page);
        return;
    }
    memcpy((void *)(uintptr_t)slot, &fn, sizeof fn);
    if (st == PLAT_PROT_READ) plat_mem_protect(page, 0x1000, PLAT_PROT_READ);

    char desc[160];
    rt_log("[HLE_INFO] hid: patched SDK GetNpadStyleSet import at %#llx (was %s) -> host getter",
           (unsigned long long)slot, ldr_describe(old, desc, (int)sizeof desc));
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
    uint32_t p1_style = hid_peek32(p, HID_NPAD_BASE);
    uint32_t hh_style = hid_peek32(p, HID_NPAD_BASE + HID_NPAD_ID_HANDHELD * HID_NPAD_ENTRY);
    // JoyDual Lifo 的当前样本：Lifo 头 0x20 + AtomicStorage 0x8 + NPadGenericState.connection_status 0x20。
    uint32_t conn = hid_peek32(p, HID_NPAD_BASE + HID_NPAD_JOY_DUAL_LIFO + 0x48);
    uint64_t sampling = hid_peek64(p, HID_NPAD_BASE + HID_NPAD_JOY_DUAL_LIFO + 0x28);
    rt_log("[HLE_INFO] hid state (%s): view=%s Player1.style_tag=%#x Handheld.style_tag=%#x "
           "Player1.joy_dual.connection=%#x sampling=%llu",
           why, mapped ? "client mapping" : "kernel buffer", p1_style, hh_style, conn,
           (unsigned long long)sampling);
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
