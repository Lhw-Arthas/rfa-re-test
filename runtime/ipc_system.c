// 《健身环大冒险》适配：系统通知/闹钟服务（notif:a / notif:s）与次要系统服务安全存根。
//
// 游戏启动后进入自己的业务逻辑，第一件事是查询系统闹钟：
//   nn::notification::ListAlarmSettings(AlarmSetting*, int)
// SDK 会通过 sm: 打开 "notif:a"（INotificationServicesForApplication），之前的运行日志因此
// 停在 `sm: service "notif:a" is not implemented`。本文件提供：
//   1) notif:a / notif:s 的命令级存根：闹钟列表固定返回数量 0，注册闹钟返回合法 id 0，
//      删除/更新/初始化等直接成功；这样游戏会认为“当前没有系统闹钟”，继续启动。
//   2) 一组常见次要系统服务的统一安全存根（bcat / acc / friend / prepo / caps / time /
//      set / apm / nifm 等）：未识别命令只打印一次 [HLE_WARN]，然后返回 ResultSuccess 和
//      全零输出，绝不再用 rt_fatal 把主循环打断。
//
// 注意：这些服务的命令号与参数布局参考 pineapple-src/src/core/hle/service/glue/notif.cpp
// （notif:a 的 500/510/520/530/540/1000）以及 notif:s 的扩展命令表。不同 SDK 版本的小版本
// 命令号可能不同；不在表内的命令统一走安全存根，因此不会因为版本差异直接卡死。
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "fs.h"        // FS_R_* / fs_save_flush
#include "host.h"
#include "ipc.h"
#include "platform/platform.h"

// 每个 notif 会话前 64 条命令打印 [HLE_INFO]，之后静默成功，避免主循环每秒查询时刷屏。
static volatile int32_t g_notif_info_budget = 64;
static volatile int32_t g_notif_warn_budget = 64;
// 其他系统服务的未识别命令总共只打印前 96 条；同一命令反复调用时不会淹没日志。
static volatile int32_t g_system_stub_budget = 96;

// 打印一条 notif 成功日志。plat_xadd32 返回旧值，因此旧值 > 0 时打印。
static void notif_log(const IpcSession *s, const IpcRequest *rq, const char *what) {
    if (plat_xadd32(&g_notif_info_budget, -1) > 0)
        rt_log("[HLE_INFO] %s: cmd=%u (%s) -> 0", s->name, rq->cmd, what);
}

// 未识别的 notif 命令：明确打印命令号后返回成功（响应数据区全零）。
static void notif_unknown(const IpcSession *s, const IpcRequest *rq) {
    if (plat_xadd32(&g_notif_warn_budget, -1) > 0)
        rt_log("[HLE_WARN] %s: unimplemented cmd=%u -> 0 (safe notif stub)", s->name, rq->cmd);
}

// notif:s 的 INotificationSystemEventAccessor：cmd 0 = GetSystemEvent。
// 与 hid 的事件返回方式一致：创建一个已 signal 的可读事件，保证客户端第一次 Wait 立即返回。
// 这样 OpenNotificationSystemEventAccessor 不会返回空句柄，避免 SDK 后续拿 0 句柄崩溃。
static void notif_event_handler(IpcSession *s, const IpcRequest *rq, IpcResponse *rs) {
    if (rq->cmd == 0) {
        uint32_t writable = kern_event_new();
        kern_event_signal(writable);
        uint32_t readable = kern_event_readable(writable);
        kern_handle_close(writable);
        rs->copy[rs->ncopy++] = readable;
        if (plat_xadd32(&g_notif_info_budget, -1) > 0)
            rt_log("[HLE_INFO] %s: GetSystemEvent -> event handle=%#x (signaled once)", s->name, readable);
        return;
    }
    notif_unknown(s, rq);
}

// notif:a（应用通知服务）与 notif:s（系统通知服务）共用的处理器。
//
// 命令号来自 pineapple-src/src/core/hle/service/glue/notif.cpp：
//   notif:a: 500 RegisterAlarmSetting / 510 UpdateAlarmSetting / 520 ListAlarmSettings
//            530 LoadApplicationParameter / 540 DeleteAlarmSetting / 1000 Initialize
//   notif:s 额外有: 1010 ListNotifications / 1020 DeleteNotification / 1030 ClearNotifications
//            1500 SetNotificationPresentationSetting / 1510 GetNotificationPresentationSetting
//            2010 MuteAlarmSetting / 2020 IsAlarmSettingReady / 8000 RegisterAruid
//            8010 UnregisterAruid / 8999 GetCurrentTime / 9000 GetAlarmSettingNextNotificationTime
//
// 本实现只保证“游戏能继续跑”：列表数量为 0、时间值为 0、注册得到的闹钟 id 为 0。
// 真正需要系统闹钟/通知硬件的行为不在静态重编译的可控范围内。
void notif_server_handler(IpcSession *s, const IpcRequest *rq, IpcResponse *rs) {
    (void)rs;
    switch (rq->cmd) {
    case 500: {   // RegisterAlarmSetting -> Out<AlarmSettingId>（u16）
        // 返回 id 0。游戏之后若用 id 0 调用 Update/Delete/AlarmParameter，本处理器都会成功。
        uint16_t alarm_id = 0;
        IPC_OUT(rs, alarm_id);
        notif_log(s, rq, "RegisterAlarmSetting");
        return;
    }
    case 510:   // UpdateAlarmSetting
        notif_log(s, rq, "UpdateAlarmSetting");
        return;
    case 520: {   // ListAlarmSettings -> Out<s32> count（后续 OutArray 由客户端缓冲区承载）
        // 关键：游戏查询的就是这一条。返回 0 表示“没有系统闹钟”，游戏会走无闹钟的正常分支。
        int32_t count = 0;
        IPC_OUT(rs, count);
        notif_log(s, rq, "ListAlarmSettings");
        return;
    }
    case 530: {   // LoadApplicationParameter -> Out<u32> size；缓冲区内容保持全零
        uint32_t size = 0;
        IPC_OUT(rs, size);
        notif_log(s, rq, "LoadApplicationParameter");
        return;
    }
    case 540:   // DeleteAlarmSetting
        notif_log(s, rq, "DeleteAlarmSetting");
        return;
    case 550:   // DeleteAllAlarmSettings（部分 SDK 版本的扩展命令号）
        notif_log(s, rq, "DeleteAllAlarmSettings");
        return;
    case 1000:   // Initialize(aruid)
        notif_log(s, rq, "Initialize");
        return;
    case 1010: {   // ListNotifications -> Out<s32> count
        int32_t count = 0;
        IPC_OUT(rs, count);
        notif_log(s, rq, "ListNotifications");
        return;
    }
    case 1020:   // DeleteNotification
        notif_log(s, rq, "DeleteNotification");
        return;
    case 1030:   // ClearNotifications
        notif_log(s, rq, "ClearNotifications");
        return;
    case 1500:   // SetNotificationPresentationSetting
        notif_log(s, rq, "SetNotificationPresentationSetting");
        return;
    case 1510: {   // GetNotificationPresentationSetting -> Out<0x10 bytes>
        uint8_t setting[0x10] = {0};
        ipc_out(rs, setting, sizeof setting);
        notif_log(s, rq, "GetNotificationPresentationSetting");
        return;
    }
    case 2010:   // MuteAlarmSetting
        notif_log(s, rq, "MuteAlarmSetting");
        return;
    case 2020: {   // IsAlarmSettingReady -> Out<bool>（1 字节，0 = 未就绪）
        uint8_t ready = 0;
        IPC_OUT(rs, ready);
        notif_log(s, rq, "IsAlarmSettingReady");
        return;
    }
    case 8000:   // RegisterAppletResourceUserId
    case 8010:   // UnregisterAppletResourceUserId
        notif_log(s, rq, "Register/UnregisterAppletResourceUserId");
        return;
    case 8999: {   // GetCurrentTime -> Out<s64>（本实现用 0 表示未知/纪元时间）
        int64_t now = 0;
        IPC_OUT(rs, now);
        notif_log(s, rq, "GetCurrentTime");
        return;
    }
    case 9000: {   // GetAlarmSettingNextNotificationTime -> Out<s64>
        // 返回 0：没有下一次闹钟。部分游戏会用“时间 <= 0”判断无需设置提醒。
        int64_t next = 0;
        IPC_OUT(rs, next);
        notif_log(s, rq, "GetAlarmSettingNextNotificationTime");
        return;
    }
    case 1040: {   // OpenNotificationSystemEventAccessor -> OutInterface<INotificationSystemEventAccessor>
        // 游戏主菜单/运动模式通常不打开它；若打开，返回一个可用的 dummy 会话比返回空句柄安全。
        // 该子会话支持 cmd 0 GetSystemEvent，返回已 signal 的事件（见 notif_event_handler）。
        uint32_t handle = ipc_session_new("INotificationSystemEventAccessor", notif_event_handler, NULL, NULL);
        rs->move[rs->nmove++] = handle;
        notif_log(s, rq, "OpenNotificationSystemEventAccessor");
        return;
    }
    default:
        notif_unknown(s, rq);
        return;
    }
}

// 通用次要系统服务存根。
//
// 设计原则（按用户要求）：
//   - 未识别命令绝不 rt_fatal；
//   - 返回 ResultSuccess（rs->result 由 dispatch 初始化为 0）；
//   - 不写任何输出数据，dispatch 已把整个响应缓冲清零，因此列表数量/时间/句柄等字段都是 0；
//   - 每条命令只在前 96 次调用时打印 [HLE_WARN]，避免游戏每帧轮询时刷屏。
//
// 覆盖服务：bcat:u/s、acc:u0/u1、friend:u/s、prepo:u/s、caps:u/su/sc、time:u/s、
// set/set:sys、apm/apm:p、nifm:u/s 等。真正的业务服务（audren:u、hid、pl:u、hidbus、irs、
// notif:a）在 ipc.c 的 services[] 中有专用后端，不会走到这里。
void system_stub_handler(IpcSession *s, const IpcRequest *rq, IpcResponse *rs) {
    (void)rs;
    if (plat_xadd32(&g_system_stub_budget, -1) > 0)
        rt_log("[HLE_WARN] %s: unimplemented cmd=%u -> 0 (safe system stub)", s->name, rq->cmd);
}

// ============================================================================
// 《健身环大冒险》适配：fsp-srv / IFileSystem / IFile 存档文件服务
// ----------------------------------------------------------------------------
// 游戏启动后在"等待存档就绪"的循环里通过 nn::fs 的底层客户端打开 fsp-srv，并调用：
//   cmd 1    Initialize
//   cmd 1005 SetSaveDataSize / 其他初始化命令
//   cmd 51   OpenSaveDataFileSystem -> OutInterface<IFileSystem>
// 之前 fsp-srv 只是通用安全存根，cmd 51 返回成功却没有 IFileSystem 句柄，SDK 拿到
// object_id=0 后一直等待，游戏因此不再提交任何帧（nvnQueuePresentTexture 不再发生），
// 连 F1 的宿主 ImGui 菜单也没有 present 可以叠加绘制。
//
// 这里实现一个最小但真实的文件系统：
//   - 根目录固定为 <profile>/save/<uid hi><uid lo>/（与 fs_host.c 的存档目录一致）；
//   - IFileSystem 的 CreateFile/DeleteFile/CreateDirectory/GetEntryType/OpenFile/
//     GetFreeSpaceSize/GetTotalSpaceSize/GetFileSystemAttribute 等命令直接映射到宿主文件；
//   - OpenFile/OpenDirectory 返回 IFile/IDirectory 子会话（在 Domain 模式下由 ipc.c
//     自动注册为 2、3、... 的 object_id）；
//   - IFile 的 Read/Write/Flush/SetSize/GetSize 使用 PlatFile 做真实读写。
// 命令号参考 pineapple-src/src/core/hle/service/filesystem/fsp（IFileSystem 0..16，
// IFile 0..6）。参数布局不做完整反序列化：路径从 A/X 缓冲区读取，读写偏移/长度尽量
// 兼容 CMIF 布局；不能确定时按 0/整个缓冲区处理，并打印诊断日志。
#define FSP_PATH_MAX 1100
#define FSP_PROFILE_MAX 1024

typedef struct {
    PlatFile *f;       // 宿主文件句柄
    int append;        // nn::fs::OpenMode Append
    int writable;
} FspFile;

static PlatMutex g_fsp_lock = PLAT_MUTEX_INIT;
static char g_fsp_root[FSP_PATH_MAX];
static volatile int32_t g_fsp_logs = 48;
static volatile int32_t g_fsp_warns = 24;
// 《健身环大冒险》适配：存档空间与路径存在性检查是启动卡死的重点，单独给足日志预算，
// 保证这两类回复一定能从日志里看到（最多各打印 8/24 次，避免游戏轮询刷屏）。
static volatile int32_t g_fsp_space_logs = 8;
static volatile int32_t g_fsp_entry_logs = 64;

static void fsp_log(const IpcSession *s, const IpcRequest *rq, const char *what, const char *path) {
    if (plat_xadd32(&g_fsp_logs, -1) > 0)
        rt_log("[HLE_INFO] %s: cmd=%u %s%s%s", s->name, rq->cmd, what,
               path ? " path=" : "", path ? path : "");
}

static void fsp_warn_unknown(const IpcSession *s, const IpcRequest *rq) {
    if (plat_xadd32(&g_fsp_warns, -1) > 0)
        rt_log("[HLE_WARN] %s: unimplemented cmd=%u (data %u bytes) -> 0", s->name, rq->cmd, rq->data_size);
}

// mkdir -p：逐级创建父目录。profile 在 Windows 上可能带盘符，跳过 "C:" 的冒号。
static void fsp_mkdirs(const char *p) {
    char buf[FSP_PATH_MAX];
    if (snprintf(buf, sizeof buf, "%s", p) >= (int)sizeof buf) return;
    for (char *q = buf + 1; *q; q++) {
        if (*q != '/' && *q != '\\') continue;
        if (q[-1] == ':') continue;
        char c = *q;
        *q = 0;
        plat_fs_mkdir(buf);
        *q = c;
    }
    plat_fs_mkdir(buf);
}

// 本作的宿主存档根目录。与 fs_host.c 的 storage_init 保持一致：
//   <profile>/save/<uid hi 16 hex><uid lo 16 hex>/
static const char *fsp_root(void) {
    plat_mutex_lock(&g_fsp_lock);
    if (!g_fsp_root[0]) {
        uint64_t uid[2] = {0, 0};
        account_uid(uid);
        snprintf(g_fsp_root, sizeof g_fsp_root, "%s/save/%016llx%016llx", rt_config()->profile,
                 (unsigned long long)uid[1], (unsigned long long)uid[0]);
        fsp_mkdirs(g_fsp_root);
        rt_log("[HLE_INFO] fsp-srv: host save root %s", g_fsp_root);
    }
    plat_mutex_unlock(&g_fsp_lock);
    return g_fsp_root;
}

// 从请求里取 Sf::Path（0x300 字节的 char 数组）。InLargeData<Path, HipcPointer>
// 在 A 缓冲区；个别版本用 X/B；再不行才退回内联 data。复制到 thread-local 缓冲，
// 避免直接读 guest 指针时越过缓冲区末尾，也避免 rename 的两个路径互相覆盖。
static _Thread_local char g_fsp_path_buf[0x301];
static const char *fsp_path_copy(uint64_t addr, uint64_t size) {
    if (!addr) return NULL;
    size_t cap = size && size < 0x300 ? (size_t)size : 0x300;
    size_t n = 0;
    for (; n < cap; n++) {
        if (!plat_mem_readable(addr + n, 1)) break;
        char c = *(const char *)(uintptr_t)(addr + n);
        if (!c) break;
        g_fsp_path_buf[n] = c;
    }
    g_fsp_path_buf[n] = 0;
    return g_fsp_path_buf;
}
static const char *fsp_path_arg(const IpcRequest *rq) {
    for (unsigned i = 0; i < rq->na; i++)
        if (rq->a[i].addr) return fsp_path_copy(rq->a[i].addr, rq->a[i].size);
    for (unsigned i = 0; i < rq->nx; i++)
        if (rq->x[i].addr) return fsp_path_copy(rq->x[i].addr, rq->x[i].size);
    for (unsigned i = 0; i < rq->nb; i++)
        if (rq->b[i].addr) return fsp_path_copy(rq->b[i].addr, rq->b[i].size);
    if (rq->data_size >= 0x10) return fsp_path_copy((uint64_t)(uintptr_t)rq->data, rq->data_size);
    return NULL;
}

// 把 "save:/foo/bar" 或 "/foo/bar" 映射成 <save root>/foo/bar，并拒绝 ".."、盘符和空组件。
static int fsp_resolve(const char *in, char *out, size_t cap) {
    if (!in) return -1;
    size_t n = 0;
    while (n < 0x300 && in[n]) n++;   // strnlen 不一定在所有 Windows CRT 里有声明
    if (n == 0x300) return -1;
    char rel[0x301];
    memcpy(rel, in, n);
    rel[n] = 0;
    const char *p = rel;
    if (!strncmp(p, "save:/", 6)) p += 6;
    else if (!strncmp(p, "save:", 5)) p += 5;
    while (*p == '/' || *p == '\\') p++;
    for (const char *q = p; *q;) {
        const char *e = strchr(q, '/');
        size_t len = e ? (size_t)(e - q) : strlen(q);
        if (!len || (len == 1 && q[0] == '.') || (len == 2 && q[0] == '.' && q[1] == '.')) return -1;
        if (memchr(q, ':', len)) return -1;
        q = e ? e + 1 : q + len;
    }
    if (snprintf(out, cap, "%s/%s", fsp_root(), p) >= (int)cap) return -1;
    return 0;
}

// 创建 host 路径的父目录（用于 CreateFile/CreateDirectory）。
static void fsp_parent_mkdirs(const char *p) {
    char buf[FSP_PATH_MAX];
    if (snprintf(buf, sizeof buf, "%s", p) >= (int)sizeof buf) return;
    char *slash = strrchr(buf, '/');
    if (!slash) return;
    *slash = 0;
    fsp_mkdirs(buf);
}

static void fsp_file_close(void *p) {
    FspFile *ff = p;
    if (!ff) return;
    if (ff->f) plat_file_close(ff->f);
    free(ff);
}

// ---- IFile：0 Read / 1 Write / 2 Flush / 3 SetSize / 4 GetSize / 5 OperateRange
static void fsp_ifile_handler(IpcSession *s, const IpcRequest *rq, IpcResponse *rs) {
    FspFile *ff = s->state;
    switch (rq->cmd) {
    case 0: {   // Read(ReadOption, Out<s64> out_size, s64 offset, OutBuffer, s64 size)
        const uint8_t *buf = NULL;
        uint32_t cap = 0;
        if (rq->nb) { buf = (const uint8_t *)(uintptr_t)rq->b[0].addr; cap = (uint32_t)rq->b[0].size; }
        else if (rq->na) { buf = (const uint8_t *)(uintptr_t)rq->a[0].addr; cap = (uint32_t)rq->a[0].size; }
        int64_t off = 0, want = cap;
        // CMIF：option(4) + padding + Out<s64> at 8 + offset at 16 + ... + size at 24。
        if (rq->data_size >= 32) {
            memcpy(&off, rq->data + 16, 8);
            memcpy(&want, rq->data + 24, 8);
        }
        if (want < 0) want = 0;
        if ((uint64_t)want > cap) want = cap;
        int64_t got = (ff && ff->f && buf && want) ? plat_file_pread(ff->f, (void *)buf, (uint32_t)want, (uint64_t)off) : 0;
        if (got < 0) got = 0;
        memset(rs->data, 0, 32);
        memcpy(rs->data + 8, &got, 8);
        rs->data_size = 32;
        fsp_log(s, rq, "Read", NULL);
        return;
    }
    case 1: {   // Write(InBuffer, WriteOption, s64 offset, s64 size)
        const uint8_t *buf = NULL;
        uint32_t cap = 0;
        if (rq->nb) { buf = (const uint8_t *)(uintptr_t)rq->b[0].addr; cap = (uint32_t)rq->b[0].size; }
        else if (rq->na) { buf = (const uint8_t *)(uintptr_t)rq->a[0].addr; cap = (uint32_t)rq->a[0].size; }
        int64_t off = 0, want = cap;
        if (rq->data_size >= 24) {
            memcpy(&off, rq->data + 8, 8);
            memcpy(&want, rq->data + 16, 8);
        }
        if (want < 0) want = 0;
        if ((uint64_t)want > cap) want = cap;
        if (ff && ff->f && buf && want) {
            if (ff->append) {
                PlatFileId id;
                if (plat_file_id(ff->f, &id)) off = (int64_t)id.size;
            }
            plat_file_pwrite(ff->f, buf, (uint32_t)want, (uint64_t)off);
        }
        fsp_log(s, rq, "Write", NULL);
        return;
    }
    case 2:   // Flush
        if (ff && ff->f) plat_file_fsync(ff->f);
        fsp_log(s, rq, "Flush", NULL);
        return;
    case 3: {   // SetSize(s64)
        int64_t size = 0;
        if (rq->data_size >= 8) memcpy(&size, rq->data, 8);
        if (ff && ff->f && size >= 0) plat_file_set_size(ff->f, (uint64_t)size);
        fsp_log(s, rq, "SetSize", NULL);
        return;
    }
    case 4: {   // GetSize -> Out<s64>
        int64_t size = 0;
        PlatFileId id;
        if (ff && ff->f && plat_file_id(ff->f, &id)) size = (int64_t)id.size;
        IPC_OUT(rs, size);
        fsp_log(s, rq, "GetSize", NULL);
        return;
    }
    default:
        fsp_warn_unknown(s, rq);
        return;
    }
}

// ---- IDirectory：只支持“空目录”查询，避免存档初始化时卡在目录遍历。
static void fsp_idir_handler(IpcSession *s, const IpcRequest *rq, IpcResponse *rs) {
    switch (rq->cmd) {
    case 0: {   // ReadDirectory -> Out<s64> entries read = 0
        int64_t n = 0;
        IPC_OUT(rs, n);
        fsp_log(s, rq, "ReadDirectory", NULL);
        return;
    }
    case 1: {   // GetEntryCount -> Out<s64> = 0
        int64_t n = 0;
        IPC_OUT(rs, n);
        fsp_log(s, rq, "GetEntryCount", NULL);
        return;
    }
    default:
        fsp_warn_unknown(s, rq);
        return;
    }
}

// ---- IFileSystem：命令号 0..16，参考 fsp/fs_i_filesystem.cpp。
static void fsp_ifilesystem_handler(IpcSession *s, const IpcRequest *rq, IpcResponse *rs) {
    char host[FSP_PATH_MAX];
    const char *path = fsp_path_arg(rq);
    switch (rq->cmd) {
    case 0: {   // CreateFile(path, s32 option, s64 size)
        if (fsp_resolve(path, host, sizeof host)) { rs->result = FS_R_INVALID_PATH; return; }
        fsp_parent_mkdirs(host);
        int err = 0;
        PlatFile *f = plat_fs_create(host, &err);
        if (!f) f = plat_fs_open(host, 1, &err);
        if (!f) {
            rs->result = FS_R_TARGET_NOT_FOUND;
            if (plat_xadd32(&g_fsp_entry_logs, -1) > 0)
                rt_log("[HLE_INFO] %s: CreateFile path=%s -> %#x (TARGET_NOT_FOUND, host err=%d)", s->name,
                       path ? path : "(null)", FS_R_TARGET_NOT_FOUND, err);
            return;
        }
        int64_t size = 0;
        if (rq->data_size >= 16) memcpy(&size, rq->data + 8, 8);
        if (size > 0) plat_file_set_size(f, (uint64_t)size);
        plat_file_close(f);
        fsp_log(s, rq, "CreateFile", host);
        return;
    }
    case 1:   // DeleteFile
        if (fsp_resolve(path, host, sizeof host)) { rs->result = FS_R_INVALID_PATH; return; }
        if (plat_fs_kind(host) == PLAT_FS_MISSING) { rs->result = FS_R_PATH_NOT_FOUND; return; }
        plat_fs_unlink(host);
        fsp_log(s, rq, "DeleteFile", host);
        return;
    case 2:   // CreateDirectory
        if (fsp_resolve(path, host, sizeof host)) { rs->result = FS_R_INVALID_PATH; return; }
        fsp_mkdirs(host);
        fsp_log(s, rq, "CreateDirectory", host);
        return;
    case 3:   // DeleteDirectory
        if (fsp_resolve(path, host, sizeof host)) { rs->result = FS_R_INVALID_PATH; return; }
        plat_fs_rmdir(host);
        fsp_log(s, rq, "DeleteDirectory", host);
        return;
    case 4:   // DeleteDirectoryRecursively
    case 13:  // CleanDirectoryRecursively
        // 保存目录很小；只删除目标文件/空目录，递归清理交给下一次启动前的宿主存档恢复。
        if (fsp_resolve(path, host, sizeof host)) { rs->result = FS_R_INVALID_PATH; return; }
        if (plat_fs_kind(host) == PLAT_FS_FILE) plat_fs_unlink(host);
        else plat_fs_rmdir(host);
        fsp_log(s, rq, rq->cmd == 4 ? "DeleteDirectoryRecursively" : "CleanDirectoryRecursively", host);
        return;
    case 5:   // RenameFile(old, new) / RenameDirectory(6)
    case 6: {
        // path 指向 thread-local 缓冲；先把旧路径拷走，再用同一缓冲取新路径。
        char old_text[0x301];
        snprintf(old_text, sizeof old_text, "%s", path ? path : "");
        const char *new_path = NULL;
        if (rq->na >= 2) new_path = fsp_path_copy(rq->a[1].addr, rq->a[1].size);
        char old_host[FSP_PATH_MAX], new_host[FSP_PATH_MAX];
        if (fsp_resolve(old_text, old_host, sizeof old_host) || !new_path ||
            fsp_resolve(new_path, new_host, sizeof new_host)) { rs->result = FS_R_INVALID_PATH; return; }
        fsp_parent_mkdirs(new_host);
        plat_fs_rename(old_host, new_host, 1);
        fsp_log(s, rq, rq->cmd == 5 ? "RenameFile" : "RenameDirectory", new_host);
        return;
    }
    case 7: {   // GetEntryType(path) -> Out<u32>
        // 《健身环大冒险》适配：命令号以 pineapple fs_i_filesystem.cpp 为准：
        //   7 GetEntryType / 11 GetFreeSpaceSize / 12 GetTotalSpaceSize / 15 QueryEntry。
        // 文件/目录不存在时必须返回 FS_R_PATH_NOT_FOUND (0x202)，不能返回 0 和 type=0；
        // 否则存档代码会以为“文件存在且是目录/空文件”，随后读空数据并进入逻辑死循环。
        if (fsp_resolve(path, host, sizeof host)) { rs->result = FS_R_INVALID_PATH; return; }
        int kind = plat_fs_kind(host);
        if (kind == PLAT_FS_MISSING) {
            rs->result = FS_R_PATH_NOT_FOUND;
            if (plat_xadd32(&g_fsp_entry_logs, -1) > 0)
                rt_log("[HLE_INFO] %s: GetEntryType path=%s -> %#x (PATH_NOT_FOUND)", s->name,
                       path ? path : "(null)", FS_R_PATH_NOT_FOUND);
            return;
        }
        uint32_t type = kind == PLAT_FS_FILE ? 1u : 0u;   // DirectoryEntryType
        IPC_OUT(rs, type);
        if (plat_xadd32(&g_fsp_entry_logs, -1) > 0)
            rt_log("[HLE_INFO] %s: GetEntryType path=%s -> %u (%s)", s->name, path ? path : "(null)",
                   type, type == 1 ? "file" : "directory");
        return;
    }
    case 8: {   // OpenFile(path, u32 mode) -> OutInterface<IFile>
        if (fsp_resolve(path, host, sizeof host)) { rs->result = FS_R_INVALID_PATH; return; }
        uint32_t mode = 0;
        if (rq->data_size >= 4) memcpy(&mode, rq->data, 4);
        int write = (mode & (FS_OPEN_WRITE | FS_OPEN_APPEND)) != 0;
        int err = 0;
        PlatFile *f = plat_fs_open(host, write, &err);
        if (!f && write) {
            // plat_fs_create 只给 GENERIC_WRITE；存档代码随后可能读同一文件，因此创建后
            // 重新用 plat_fs_open(read|write) 打开。
            int cerr = 0;
            PlatFile *created = plat_fs_create(host, &cerr);
            if (created) {
                plat_file_close(created);
                f = plat_fs_open(host, 1, &err);
            }
        }
        if (!f) {
            rs->result = FS_R_PATH_NOT_FOUND;
            if (plat_xadd32(&g_fsp_entry_logs, -1) > 0)
                rt_log("[HLE_INFO] %s: OpenFile path=%s mode=%#x -> %#x (PATH_NOT_FOUND, host err=%d)", s->name,
                       path ? path : "(null)", mode, FS_R_PATH_NOT_FOUND, err);
            return;
        }
        FspFile *ff = calloc(1, sizeof *ff);
        if (!ff) { plat_file_close(f); rs->result = FS_R_INVALID_ARGUMENT; return; }
        ff->f = f;
        ff->append = (mode & FS_OPEN_APPEND) != 0;
        ff->writable = write;
        uint32_t h = ipc_session_new("IFile", fsp_ifile_handler, ff, fsp_file_close);
        rs->move[rs->nmove++] = h;
        fsp_log(s, rq, "OpenFile", host);
        return;
    }
    case 9: {   // OpenDirectory(path, mode) -> OutInterface<IDirectory>
        if (fsp_resolve(path, host, sizeof host)) { rs->result = FS_R_INVALID_PATH; return; }
        if (plat_fs_kind(host) == PLAT_FS_MISSING) {
            rs->result = FS_R_PATH_NOT_FOUND;
            if (plat_xadd32(&g_fsp_entry_logs, -1) > 0)
                rt_log("[HLE_INFO] %s: OpenDirectory path=%s -> %#x (PATH_NOT_FOUND)", s->name,
                       path ? path : "(null)", FS_R_PATH_NOT_FOUND);
            return;
        }
        uint32_t h = ipc_session_new("IDirectory", fsp_idir_handler, NULL, NULL);
        rs->move[rs->nmove++] = h;
        fsp_log(s, rq, "OpenDirectory", host);
        return;
    }
    case 10:   // Commit
        fs_save_flush();
        fsp_log(s, rq, "Commit", NULL);
        return;
    case 11:   // GetFreeSpaceSize(path) -> Out<s64>
    case 12: {   // GetTotalSpaceSize(path) -> Out<s64>
        // 《健身环大冒险》适配：OpenSaveDataFileSystem 之后，游戏常先查剩余空间（至少几十 MB），
        // 再查总空间。这里给出固定且明确足够的值：
        //   GetFreeSpaceSize  = 4 GiB  (0x100000000)
        //   GetTotalSpaceSize = 32 GiB (0x800000000)
        // 之前两者都是 4 GiB；如果 SDK 用 total-free 推算“存档占用”，两者相等可能让某些版本
        // 误判存档需要迁移/空间不足。两个数显式分开并打印日志，便于确认游戏真的收到了。
        int64_t bytes = rq->cmd == 11 ? (int64_t)0x100000000ull : (int64_t)0x800000000ull;
        IPC_OUT(rs, bytes);
        if (plat_xadd32(&g_fsp_space_logs, -1) > 0)
            rt_log("[HLE_INFO] %s: %s path=%s -> %lld bytes (%lld GiB)",
                   s->name, rq->cmd == 11 ? "GetFreeSpaceSize" : "GetTotalSpaceSize",
                   path ? path : "(null)", (long long)bytes, (long long)(bytes >> 30));
        return;
    }
    case 14: {   // GetFileTimeStampRaw(path) -> Out<0x20 bytes>
        // 不存在时同样返回 0x202，而不是“时间戳全 0 的成功”。
        if (path) {
            if (fsp_resolve(path, host, sizeof host)) { rs->result = FS_R_INVALID_PATH; return; }
            if (plat_fs_kind(host) == PLAT_FS_MISSING) {
                rs->result = FS_R_PATH_NOT_FOUND;
                if (plat_xadd32(&g_fsp_entry_logs, -1) > 0)
                    rt_log("[HLE_INFO] %s: GetFileTimeStampRaw path=%s -> %#x (PATH_NOT_FOUND)", s->name, path,
                           FS_R_PATH_NOT_FOUND);
                return;
            }
        }
        uint8_t ts[0x20] = {0};
        ipc_out(rs, ts, sizeof ts);
        fsp_log(s, rq, "GetFileTimeStampRaw", NULL);
        return;
    }
    case 15: {   // QueryEntry(path) -> Out<0x40 bytes>
        // QueryEntry 在 pineapple 中未实现，输出布局也没有可靠参考。这里至少保证：
        //   - 路径存在：返回成功 + 清零的 0x40 字节（类型/大小字段为“未知但合法”）；
        //   - 路径不存在：返回 0x202，避免游戏把“不存在的文件”当成已存在。
        if (path) {
            if (fsp_resolve(path, host, sizeof host)) { rs->result = FS_R_INVALID_PATH; return; }
            if (plat_fs_kind(host) == PLAT_FS_MISSING) {
                rs->result = FS_R_PATH_NOT_FOUND;
                if (plat_xadd32(&g_fsp_entry_logs, -1) > 0)
                    rt_log("[HLE_INFO] %s: QueryEntry path=%s -> %#x (PATH_NOT_FOUND)", s->name, path,
                           FS_R_PATH_NOT_FOUND);
                return;
            }
        }
        uint8_t info[0x40] = {0};
        ipc_out(rs, info, sizeof info);
        fsp_log(s, rq, "QueryEntry", NULL);
        return;
    }
    case 16: {   // GetFileSystemAttribute -> Out<FileSystemAttribute> (0xC0)
        uint8_t attr[0xC0] = {0};
        int32_t max_name = 0x300;
        memcpy(attr + 0x20, &max_name, 4);
        memcpy(attr + 0x24, &max_name, 4);
        memcpy(attr + 0x28, &max_name, 4);
        memcpy(attr + 0x2c, &max_name, 4);
        ipc_out(rs, attr, sizeof attr);
        fsp_log(s, rq, "GetFileSystemAttribute", NULL);
        return;
    }
    default:
        fsp_warn_unknown(s, rq);
        return;
    }
}

// fsp-srv 本身：cmd 51/52/53 打开 IFileSystem；其余初始化命令安全成功。
void fsp_server_handler(IpcSession *s, const IpcRequest *rq, IpcResponse *rs) {
    switch (rq->cmd) {
    case 51:   // OpenSaveDataFileSystem
    case 52:   // OpenSaveDataFileSystemBySystemSaveDataId
    case 53: { // OpenReadOnlySaveDataFileSystem
        uint32_t h = ipc_session_new("IFileSystem", fsp_ifilesystem_handler, NULL, NULL);
        rs->move[rs->nmove++] = h;
        fsp_log(s, rq, rq->cmd == 51 ? "OpenSaveDataFileSystem" :
                       rq->cmd == 52 ? "OpenSaveDataFileSystemBySystemSaveDataId" :
                                       "OpenReadOnlySaveDataFileSystem", fsp_root());
        return;
    }
    case 612: {   // GetFreeSpaceSizeForSaveData -> Out<s64>
        // 《健身环大冒险》适配：部分 SDK 版本在 OpenSaveDataFileSystem 后直接问 fsp-srv
        // “存档空间还剩多少”（而不是 IFileSystem::GetFreeSpaceSize）。之前这里走 default
        // 分支，响应数据区全零 -> 游戏可能认为 0 字节可用而停在黑屏/空间不足分支。
        int64_t bytes = (int64_t)0x100000000ull;   // 4 GiB
        IPC_OUT(rs, bytes);
        if (plat_xadd32(&g_fsp_space_logs, -1) > 0)
            rt_log("[HLE_INFO] %s: cmd=612 GetFreeSpaceSizeForSaveData -> %lld bytes (%lld GiB)",
                   s->name, (long long)bytes, (long long)(bytes >> 30));
        return;
    }
    default:
        // 初始化 / 1005 等命令不需要真实数据；不要刷屏，也不要阻断。
        if (plat_xadd32(&g_fsp_warns, -1) > 0)
            rt_log("[HLE_INFO] %s: cmd=%u -> 0 (save init)", s->name, rq->cmd);
        return;
    }
}
