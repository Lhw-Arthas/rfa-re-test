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
