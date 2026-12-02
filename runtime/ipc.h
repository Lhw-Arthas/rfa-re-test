// Adapted from MacNativeGames games/totk/runtime/ipc.h @ b75be8c (MIT, Copyright (c) 2026 MacNativeGames
// contributors). Message framing per libnx sf/hipc.h, cmif.h, tipc.h (ISC), read for the layout only.
// In-process Horizon IPC: HIPC messages with CMIF or TIPC payloads, answered in
// place in the caller's message buffer. Services are host implementations looked up by name through sm:.
#pragma once
#include <stdint.h>

#include "host.h"

#define IPC_MAX_BUF 8
#define IPC_MSG_BYTES 0x100
#define IPC_R_BAD_HANDLE 0xE401u           // kernel: invalid handle
#define IPC_R_UNKNOWN_COMMAND 0xF601u      // sf: unknown command (module 10, description 123)

typedef struct { uint64_t addr, size; unsigned index; } IpcBuffer;

typedef struct {
    unsigned type, cmd;                    // HIPC type (4/5/6/7 CMIF, >= 16 TIPC) and command id
    int has_pid;
    uint64_t pid;
    uint32_t copy[8], move[8];
    unsigned ncopy, nmove;
    IpcBuffer x[IPC_MAX_BUF], a[IPC_MAX_BUF], b[IPC_MAX_BUF], w[IPC_MAX_BUF], c[IPC_MAX_BUF];
    unsigned nx, na, nb, nw, nc;
    const uint8_t *data;                   // command arguments after the CMIF header (TIPC: after the HIPC header)
    uint32_t data_size;
} IpcRequest;

typedef struct {
    uint32_t result;
    uint8_t data[0x100];
    uint32_t data_size;
    uint32_t copy[8], move[8];
    unsigned ncopy, nmove;
    // 《健身环大冒险》适配：Domain 响应里 move[] 默认会变成 domain_object_id（写在 SFCO 数据
    // 末尾），但少数命令返回的是真正的内核会话句柄（sm::GetServiceHandle、CloneCurrentObject），
    // 必须继续放在 HIPC handle descriptor 里。real_moves 表示 move[] 末尾有多少个这样的
    // “真实句柄”；其余 move[] 条目才是 domain 对象。
    unsigned real_moves;
    IpcBuffer xout[IPC_MAX_BUF];           // pointer data the service placed into the client's C buffers
    unsigned nxout;
} IpcResponse;

typedef struct IpcSession IpcSession;
typedef void (*IpcHandler)(IpcSession *s, const IpcRequest *rq, IpcResponse *rs);

// 《健身环大冒险》适配：hid 服务后端（ipc_hid.c）。sm: 服务表的 "hid" 项指向它；
// 它再通过 CreateAppletResource 返回 IAppletResource 子会话。
void hid_server_handler(IpcSession *s, const IpcRequest *rq, IpcResponse *rs);
// 在 ldr_load 之后、hostfn_seal 之前调用：把 sdk 模块里三个 HID 低层 getter 的 GOT 槽
// （GetNpadJoyAssignment sdk+0x11E4468、GetNpadControllerColor sdk+0x11E4348、左右双色
// 变体 sdk+0x11E4350）换成宿主实现。原因见 ipc_hid.c 顶部注释：SDK 会清零客户端映射的
// HID 共享内存，或把颜色属性重置成 NoController，低层 getter 因此返回 0x58cca
// (ResultNpadNotConnected)，包装层随即 NN_ABORT（本次崩溃点在 sdk+0x355f1c）。
// 注意 0x11E4468 的符号是 detail::GetNpadJoyAssignment，返回值是 0/1 的分配模式，
// 不是 GetNpadStyleSet 的样式位；游戏用它轮询左右 Joy-Con 是否已切到 Dual。
void hid_patch_sdk_style_get(void);
// 诊断：把当前 HID 共享内存里的 Player1 style_tag / JoyDual 连接位打印到日志。
// ov_diag.c 在 NN_ABORT 时调用，用来确认异常发生时共享内存是否已被 SDK 清零。
void hid_debug_dump_state(const char *why);
// 《健身环大冒险》适配：控制器管理器运行时探针（ipc_hid.c），只读诊断：
//   1) 打印当前 Guest 帧链（定位调用 GetNpadControllerColor 的更新函数）；
//   2) 首次调用时扫描 main 模块里指向 f_700010d350/f_700010d480（hidbus 包装）
//      的虚表槽。
// ov_input.c 的 GetNpadControllerColor HOST_OVERRIDE 是游戏实际命中的入口
// （主模块导入被 override 后不会再进入 sdk 包装层），所以由那里调用。
void hid_probe_controller_query(Cpu *c);

// 《健身环大冒险》适配：控制器状态分发 main+0x10d1c0（f_700010d1c0）入口观察。
// 在 hostfn_seal()（分派表已建立）之后、guest 线程启动之前调用一次。把分派表里
// f_700010d1c0 以及三个“直接尾调 d1c0”的同族入口（f_700010bbf0 / f_700010bd40 /
// f_700010c490）替换成观察者：前 8 次进入打印
//   this+0x10（状态机阶段）、this+0x184（上级模式）、C+0xa34（hidbus 订阅槽，-1=未注册），
// 然后原样执行原函数，不改变游戏行为。
// 只覆盖经 rt_dispatch 的间接入口；直接 BL 在生成代码里已静态链接，观察不到。
void hid_observe_controller_dispatch(void);

// 《健身环大冒险》适配：安装指南状态机逐帧回调观察器（ipc_hid.c，RFA 1.2.0 / IDA 核对）。
// 在 hostfn_seal() 之后、guest 线程启动之前调用一次（boot.c）。把
// cSequenceState_LegConSlow / cCalibrationState_Explain / _Guide / _Calibration
// 四个逐帧回调（经 std::function 虚表间接调用，走 rt_dispatch）的入口换成观察者：
// 只读取序列对象里的序列状态、校准子状态、跳过/显示标志，然后原样转调原函数。
// HID 采样线程同时每 500 ms 读取两个 UI 消息窗单例（id 1 与 id 0x29）的 +0x1C0
// 状态，打印 [InstallGuide] 行。Explain 页只有在 state1 < 2 且 state29 == 3 时才会
// 推进到 Guide；这些日志用于区分“页面条件未满足”和“状态机没有运行（调度停帧）”。
void hid_observe_install_guide(void);

// 《健身环大冒险》适配：立即刷新 guest 可见的 Npad Lifo（ipc_hid.c）。
// 物理蓝牙 Joy-Con 驱动检测到按键状态变化（按下/抬起沿）时调用，把本次按键
// 立刻写进共享内存，而不是等 125 Hz 采样线程的下一个 8 ms 周期。
void hid_push_input_sample_now(void);

// ---- 《健身环大冒险》适配：irs（红外 / 心率）与原生 IR 相机 --------------------------
// 游戏通过 RunTeraPluginProcessor（irs cmd 310）启动心率/手部分析时，ipc_irs.c 在
// 共享内存里维护 SDK 客户端读取的 TeraPlugin Lifo。右侧 Joy-Con 驱动每收到一个
// 300 字节插件包就调用 irs_hle_tera_push() 追加一个状态；初始化失败或设备断开时
// 调用 irs_hle_tera_fail() 把相机标成 Unconnected，让游戏走“红外不可用”的降级分支。
void irs_hle_tera_push(const uint8_t *data, unsigned len);
void irs_hle_tera_fail(void);
// 运行时观察游戏侧心率管理器的状态（main+0x1016d0 的调用链经由虚表 main+0x11e310），
// 只打印 state/BPM/进度/质量，不修改游戏行为。用于确认相机插件包是否被 jaimev2
// 解码器接受。在 hostfn_seal() 之后、guest 线程启动之前调用一次（boot.c）。
void irs_observe_heart_rate(void);

// 《健身环大冒险》适配：Npad 分配模式 / 样式查询（ipc_hid.c，供 ov_input.c 使用）。
//   hid_npad_split_active()：1 = 游戏已按 Ring-Con 方式拆分：
//       Player1(0) = JoyRight(0x10) 单手柄（右手/Ring-Con），
//       Player2(1) = JoyDual(0x4) 左半（左手/腿部固定带）；
//   hid_npad_style_for_id(id)：当前模式下该 NpadId 的 NpadStyleSet（0 表示未连接）；
//   hid_npad_assignment_mode_for_id(id)：GetNpadJoyAssignment 的结果
//       （拆分后必须是 Player1=1(Single)、Player2=0(Dual)，默认 0/0）。
// 这些函数只读原子状态，不拿 HID 全局锁，可在输入热路径调用。
int hid_npad_split_active(void);
uint32_t hid_npad_style_for_id(uint32_t npad_id);
uint32_t hid_npad_assignment_mode_for_id(uint32_t npad_id);

// 《健身环大冒险》适配：pl:u 平台共享字体后端（ipc_pl.c）。
// 共享内存里依次放 6 个 key=0 的 BFTTF 条目（8 字节头 + 明文 TTF），
// offset 已跳过头部，size 是明文 TTF 字节数；缺失字体用最小合法 TTF 占位。
#define PL_SHARED_FONT_COUNT 6u
#define PL_SHARED_FONT_MEM_SIZE 0x1100000u
void pl_server_handler(IpcSession *s, const IpcRequest *rq, IpcResponse *rs);
const uint8_t *pl_shared_font_memory(uint64_t *size);   // guest 可见的整个共享内存
int pl_shared_font_region(unsigned type, uint32_t *offset, uint32_t *size);   // 0..5 -> 明文 TTF 区域
uint32_t pl_shared_font_handle(void);                   // 新的 KERN_TMEM copy handle，调用方负责响应/关闭

// 《健身环大冒险》适配：健身环扩展总线与红外/心率服务。
void hidbus_server_handler(IpcSession *s, const IpcRequest *rq, IpcResponse *rs);
void irs_server_handler(IpcSession *s, const IpcRequest *rq, IpcResponse *rs);

// 《健身环大冒险》适配：系统通知/闹钟服务（ipc_system.c）。
// notif:a / notif:s 共用；ListAlarmSettings 固定返回数量 0，其余命令安全成功。
void notif_server_handler(IpcSession *s, const IpcRequest *rq, IpcResponse *rs);
// 次要系统服务（bcat / acc / friend / prepo / caps / time / set / apm / nifm 等）的
// 统一安全存根：未识别命令打印 [HLE_WARN] 后返回 ResultSuccess 和全零输出。
void system_stub_handler(IpcSession *s, const IpcRequest *rq, IpcResponse *rs);

// 《健身环大冒险》适配：fsp-srv 存档文件系统（ipc_system.c）。
// cmd 51/52/53 返回一个映射到 <profile>/save/<uid>/ 的 IFileSystem 子会话；
// IFileSystem / IFile / IDirectory 的命令在 ipc_system.c 中实现，避免游戏停在“等待存档就绪”。
void fsp_server_handler(IpcSession *s, const IpcRequest *rq, IpcResponse *rs);

// 《健身环大冒险》适配：HIPC CMIF Domain（域）对象表大小。
// 域会话的主对象固定是 object_id = 1（就是 IpcSession 自身）；服务 handler 通过
// rs->move 返回的子会话会依次注册为 2、3、...，最多 16 个。
#define IPC_MAX_DOMAIN_OBJECTS 16u

// One server object. Every kernel handle to it (the first one, CloneCurrentObject copies) holds a reference; the
// last CloseHandle calls close(state).
struct IpcSession {
    const char *name;
    IpcHandler handler;
    void *state;
    void (*close)(void *state);
    int32_t refs;
    // ---- HIPC CMIF Domain 状态（《健身环大冒险》适配）
    // 游戏 SDK 在 ConvertSessionToDomain 之后，会把发给服务的 CMIF Request 包上一层
    // CmifDomainInHeader；响应也要带 CmifDomainOutHeader。is_domain 标记本会话是否已转换。
    int is_domain;
    // domain_children[i] 是 object_id = i + 2 对应的子会话内核句柄；0 表示该 id 已关闭。
    // 域对象不经过客户端的 HIPC handle descriptor，因此句柄由服务端持有，直到
    // CloseDomainObject 或父会话销毁。
    unsigned domain_child_count;
    uint32_t domain_children[IPC_MAX_DOMAIN_OBJECTS];
};

uint32_t ipc_session_new(const char *name, IpcHandler handler, void *state, void (*close)(void *state));   // handle
void ipc_out(IpcResponse *rs, const void *p, uint32_t n);
const void *ipc_arg(const IpcRequest *rq, uint32_t off, uint32_t n);
void *ipc_guest(uint64_t addr, uint64_t size);   // a client buffer as a host pointer (identity map), range checked
__attribute__((noreturn)) void ipc_unimplemented(const IpcSession *s, const IpcRequest *rq);
#define IPC_OUT(rs, v) ipc_out((rs), &(v), sizeof(v))
#define IPC_ARG(rq, T, off) (*(const T *)ipc_arg((rq), (off), sizeof(T)))

// Transfer memory from svcCreateTransferMemory (0x15), a KERN_TMEM handle object.
//
// 《健身环大冒险》适配：本运行时的 svcMapSharedMemory(0x13)/svcMapTransferMemory(0x51) 目前是
// “把源缓冲区复制到客户端地址”，而不是真正的物理页别名。因此映射完成后，客户端（guest）看到的是
// 另一份副本，服务端继续写 addr 指向的源缓冲区时 guest 看不到；反之 guest 写副本时服务端也看不到。
// on_map 在复制完成后回调，让共享内存服务把内部指针切到客户端地址（hid 就是这样处理 Npad 状态的）。
// 非 NULL 时由 map_transfer_memory 在复制完成后调用 on_map(map_ctx, 客户端地址)。
typedef struct {
    uint64_t addr, size;
    // 《健身环大冒险》适配：客户端 svcMapTransferMemory / MapSharedMemory 把内容复制到的
    // guest 地址（0 = 还没映射）。hidbus 的 JoyPolling 环形缓冲必须持续写“客户端真正读的
    // 那一份”，而本运行时的映射是复制而非物理页别名；有了这个字段，服务端不用 on_map
    // 回调也能在每次写入时选对目标。map_transfer_memory 用原子写发布。
    uint64_t mapped_addr;
    uint32_t perm;
    void (*on_map)(void *ctx, uint64_t addr);
    void *map_ctx;
} IpcTransferMemory;

// Server objects alive now and closed so far (the probe checks CloseHandle releases them).
long ipc_sessions_live(void);
uint64_t ipc_sessions_released(void);

// The guest frame chain of the request being served, for fatal reports from services.
void ipc_backtrace(void);
