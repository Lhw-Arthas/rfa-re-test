// 《健身环大冒险》“个人菜单”宿主实现：接管 nn::web::OfflineWebSession。
//
// 背景（rfa 1.2.0 main.i64 反编译结论）：
//   游戏打开个人菜单时把全部配置拼成
//     "ToolMenu.htdocs/index.html?data=[...]"
//   交给 nn::web::OfflineWebSession::Start，由 Web Applet 显示网页。网页用纯文本
//   content message 回传设置：
//     "BgmVolume75" "VoiceVolume100" "SeVolume80"
//     "RingVibrationLevel2" "LegVibrationLevel2" "LegModeChange1"
//     "Shoulder1" "Stomach0" "Waist1" "Knee0"
//     "Age30" "Weight60" "SetExerciseLoad22"
//     "VoiceMode1" "VoiceLanguage0" "FitBattle1"
//     "ExitReason1" + "exit"
//   游戏逐条处理；读到 ExitReason 后按该值切换场景，并等待 Web Applet 的退出
//   事件来收尾（WaitForExit/Finalize）。"exit"/"ExitEnd" 是另一条关闭握手的兜底。
//
// 本运行时没有 Web Applet，RomFS 里也没有 ToolMenu.htdocs。因此这里：
//   - 接管所有 nn::web::OfflineWebSession 接口，不再落到依赖 applet 服务的 SDK 实现；
//   - 从 URL 的 ?data=[...] 解析当前存档配置（下标见 parse_url）；
//   - 打开运行时自带的 ImGui “个人菜单”（ui/rfa_menu.cpp）；
//   - 维护菜单 -> 游戏的 content message 队列；
//   - 收到游戏的 "ExitEnd" 后 signaling 自己创建的 guest os::SystemEventType，
//     让游戏的菜单循环正常走完 WaitForExit/Finalize，不会卡住。
//
// 线程：Start/Try*/WaitForExit/Finalize 在 guest 主线程；菜单控件在 Present 线程。
// 共享数据统一由 g_lock 保护；UI 侧的激活标志在 ui/rfa_menu.cpp 里用原子量。
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "host.h"
#include "ov.h"
#include "platform/platform.h"
#include "rfa_menu.h"

#define RFA_URL_MAX 8192          // 原版 ShowOfflineHtmlPageArg 的栈缓冲区是 8192 字节
#define RFA_MSG_MAX 64            // 设置命令去重后最多十几条；64 足够宽裕
#define RFA_MSG_LEN 64            // 例如 "RingVibrationLevel2" 只有 23 字节
static PlatMutex g_lock = PLAT_MUTEX_INIT;
static int g_active;              // 1 = Web 会话进行中（Start 到 Finalize）
static int g_ui_open;             // 1 = 本次会话打开了宿主 ImGui 菜单
static int g_exit_queued;         // 菜单已经排入 ExitReason + exit
static int g_exit_signaled;       // 已向 guest 事件发过信号，避免重复
static int g_exit_reason;         // 写入 OfflineHtmlPageReturnValue 的退出原因
static uint64_t g_event;          // guest 可见的 os::SystemEventType 地址
static void *g_event_mem;         // 上面这个事件对象的宿主/guest 同址内存（复用）
static char g_url[RFA_URL_MAX];   // ShowOfflineHtmlPageArg 构造函数记录的 URL

// “菜单 -> 游戏”的消息环形队列。同类命令（键相同、数字不同）就地覆盖，
// 这样拖动音量滑条时每秒产生的大量数值不会淹没退出命令。
static char g_q[RFA_MSG_MAX][RFA_MSG_LEN];
static int g_head, g_count;

// 键 = 开头的非数字、非负号前缀："BgmVolume75" -> "BgmVolume"。
static int msg_key_len(const char *s) {
    int n = 0;
    while (s[n] && !(s[n] >= '0' && s[n] <= '9') && s[n] != '-') n++;
    return n;
}

// 调用方已持有 g_lock。
static void q_push_locked(const char *msg) {
    int n = (int)strlen(msg);
    if (n >= RFA_MSG_LEN) n = RFA_MSG_LEN - 1;
    int key = msg_key_len(msg);
    if (key <= 0) key = n;
    for (int i = 0; i < g_count; i++) {
        int at = (g_head + i) % RFA_MSG_MAX;
        if (msg_key_len(g_q[at]) == key && !memcmp(g_q[at], msg, (size_t)key)) {
            memcpy(g_q[at], msg, (size_t)n);   // 同键命令：保留位置，替换数值
            g_q[at][n] = 0;
            return;
        }
    }
    if (g_count == RFA_MSG_MAX) {   // 队列满：丢最旧的一条，保证退出命令仍能进入
        g_head = (g_head + 1) % RFA_MSG_MAX;
        g_count--;
    }
    int at = (g_head + g_count) % RFA_MSG_MAX;
    memcpy(g_q[at], msg, (size_t)n);
    g_q[at][n] = 0;
    g_count++;
}

// 菜单控件调用（Present 线程）：排入一条 content message。
void rfa_web_queue(const char *msg, int len) {
    char buf[RFA_MSG_LEN];
    if (!msg) return;
    if (len < 0) len = (int)strlen(msg);
    if (len >= RFA_MSG_LEN) len = RFA_MSG_LEN - 1;
    memcpy(buf, msg, (size_t)len);
    buf[len] = 0;
    plat_mutex_lock(&g_lock);
    if (g_active && !g_exit_queued) {
        q_push_locked(buf);
        static volatile int32_t qlogs;   // 记录 UI 确实排队了哪些设置命令
        if (plat_xadd32(&qlogs, 1) < 128) rt_log("[RFA_MENU] ui queue: %s", buf);
    }
    plat_mutex_unlock(&g_lock);
}

// 菜单控件调用（Present 线程）：请求关闭菜单。
// 顺序必须与原版网页一致：先 "ExitReason<n>" 设置游戏的 v22，再 "exit" 触发退出握手。
void rfa_web_finish(int reason) {
    char buf[32];
    // 原版 ExitReason 语义（网页 exitType 与 cPause 状态机）：
    //   1 -> State::cFinish（结束/返回标题，会走 closing-save 流程）；
    //   3 -> 关闭网页后进入 Ring-Con 校准，4 -> 关闭网页后进入腿部固定带校准；
    //   7 -> 腿部模式变更流程（静音/普通模式切换后重新校准）；
    //   其它值（0/2、5..6、8..11）-> State::cToClose（普通关闭或对应的本地菜单动作）。
    // 普通“关闭菜单”默认用 0，绝不能再用 1。XC3_RFA_EXIT_REASON=<n> 仍可用于运行时试验。
    const char *env = getenv("XC3_RFA_EXIT_REASON");
    if (env && *env) {
        int v = atoi(env);
        if (v >= 0 && v <= 11) reason = v;
    }
    if (reason < 0) reason = 0;
    plat_mutex_lock(&g_lock);
    if (!g_active || g_exit_queued) {
        plat_mutex_unlock(&g_lock);
        return;
    }
    snprintf(buf, sizeof buf, "ExitReason%d", reason);
    q_push_locked(buf);
    q_push_locked("exit");
    g_exit_queued = 1;
    g_exit_reason = reason;
    plat_mutex_unlock(&g_lock);
    rt_log("[RFA_MENU] requested exit reason=%d (queued ExitReason + exit)", reason);
}

static int clamp_int(int x, int lo, int hi) { return x < lo ? lo : x > hi ? hi : x; }

// 解析 URL 的 ?data=[...]。原版 URL 由 main 的 f_7100C7C990 拼出，下面列出
// 每个下标对应的游戏 getter（rfa 1.2.0）：
//   [0]  常量 0
//   [1]  OutGame 标志（菜单在冒险外打开）
//   [2]  存档内某项计数（本菜单不用）
//   [3]  sub_71002B9CD0：当前运动强度（0 基 0..29；原版网页显示时 +1 成 1..30）
//   [4]  sub_71002B9D20：上一次运动强度（同样是 0 基）
//   [5]  sub_71002B9D50：是否存在上一次强度
//   [6]  BGM 音量百分比（sub_7100818010 -> +672）
//   [7]  效果音量百分比（sub_7100818020 -> +676，SeVolume 消息写这里）
//   [8]  语音音量百分比（sub_7100818030 -> +680，VoiceVolume 消息写这里）
//   [9]  联网可用标志（本运行时恒离线）
//   [10] 训练记录：已完成数
//   [11] 训练记录：当前项
//   [12] 训练记录：总计
//   [13] Ring-Con 振动强度（sub_71002C5180(ctrl, 0)）
//   [14] 腿部固定带振动强度（sub_71002C5180(ctrl, 1)）
//   [15] 普通/静音跑步模式存档状态：0=ON_SAVE、1=NO_NOMAL、2=NO_SILENT
//   [16] 腿部固定带模式开关（sub_71002B9DB0 != 0）
//   [17] 体重单位（sub_71002BA1A0：0/1/2）
//   [18] 体重 +108 字段（公制时使用）
//   [19] 体重 +112 字段（英制时使用）
//   [20] 系统语言 id（sub_7100C48B90）
//   [21] 菜单上下文参数 a4
//   [22..25] 肩/腹/腰/膝支撑开关（sub_71002B9DD0 的 bit0..3）
//   [26] HighSettingSlider 百分比（sub_7100103370，原版仅网页侧使用）
//   [27] 年龄（sub_71002B9BA0，+100 字段）
//   [28] 训练记录标志（是否有 result==3）
//   [29] 菜单上下文参数 a3
//   [30] 账号生日年份（sub_7100255A80，来自 LoadCachedNintendoAccountInfo）
//   [31] 简单游戏联网公开设置
//   [32] 游戏外记录公开设置
//   [33] Ring-Con 语音类型（VoiceMode）：0=男声，1=女声
//   [34] 语音语言枚举（0=默认，最高 10）
//   [35] StaffCredit 选择（0=无、1=主、2=额外、3=大师）
//   [36] FitBattle 网页值（游戏内部 1/2 会互换，这里已经是网页值）
static void parse_url(const char *url, RfaMenuValues *v) {
    long f[64];
    int n = 0;
    memset(v, 0, sizeof *v);

    const char *p = strstr(url, "?data=[");
    if (p) {
        p += 7;   // 跳过 "?data=["
    } else {
        p = strchr(url, '[');
        if (p) p++;
    }
    if (p) {
        while (*p && *p != ']' && n < (int)(sizeof f / sizeof *f)) {
            while (*p == ',' || *p == ' ') p++;
            if (*p == ']') break;
            char *end = NULL;
            long x = strtol(p, &end, 10);
            if (end == p) {   // 非数字字符：跳过，保持解析稳健
                p++;
                continue;
            }
            f[n++] = x;
            p = end;
        }
    }

#define FIELD(i, dflt) ((i) < n ? (int)f[(i)] : (dflt))
    v->valid = n > 0;
    v->outgame = FIELD(1, 0) ? 1 : 0;
    // 运动强度在存档/游戏内部是 0 基（0..29），原版网页显示为 +1 后的 1..30。
    // 用户存档显示 2 -> URL data[3]=1；这里保留 0 基，UI 层负责显示 +1。
    v->exercise_load = clamp_int(FIELD(3, 0), 0, 29);
    v->bgm = clamp_int(FIELD(6, 100), 0, 100);
    v->se = clamp_int(FIELD(7, 100), 0, 100);     // [7] 是效果音（+676）
    v->voice = clamp_int(FIELD(8, 100), 0, 100);  // [8] 是语音（+680）
    v->ring_vib = clamp_int(FIELD(13, 2), 0, 2); // 原版只有关/弱/强三档
    v->leg_vib = clamp_int(FIELD(14, 2), 0, 2);
    v->leg_mode_state = clamp_int(FIELD(15, 2), 0, 2);
    v->leg_mode = FIELD(16, 0) ? 1 : 0;
    v->weight_unit = clamp_int(FIELD(17, 0), 0, 2);
    v->weight_a = clamp_int(FIELD(18, 60), 0, 299);  // kg
    v->weight_b = clamp_int(FIELD(19, 130), 0, 699); // lb 或 stone×14+lb
    v->language = FIELD(20, 0);
    // 原网页 URL 顺序：Shoulder、Stomach、Waist、Knee。
    v->support_mask = (FIELD(22, 0) ? 1 : 0) | (FIELD(23, 0) ? 2 : 0) |
                      (FIELD(24, 0) ? 4 : 0) | (FIELD(25, 0) ? 8 : 0);
    v->high_setting = FIELD(26, 0);
    v->age = clamp_int(FIELD(27, 30), 0, 99);
    v->voice_gender = FIELD(33, 0) ? 1 : 0;
    v->voice_language = clamp_int(FIELD(34, 0), 0, 10);
    v->staff_credit = clamp_int(FIELD(35, 0), 0, 3);
    v->fit_battle = clamp_int(FIELD(36, 0), 0, 2);
#undef FIELD

    // 把解析结果打进日志：用户下一次运行就能直接从 xc3.log 核对下标是否与
    // 自己的存档一致（这是后续修正字段含义的唯一可靠依据）。
    rt_log("[RFA_MENU] data[%d] outgame=%d load=%d(display %d) bgm=%d voice=%d se=%d ring=%d leg=%d "
           "legmode_state=%d legmode=%d unit=%d wA=%d wB=%d lang=%d support=%d age=%d voicegender=%d voicelang=%d "
           "staffcredit=%d fitbattle=%d",
           n, v->outgame, v->exercise_load, v->exercise_load + 1, v->bgm, v->voice, v->se, v->ring_vib,
           v->leg_vib, v->leg_mode_state,
           v->leg_mode, v->weight_unit, v->weight_a, v->weight_b, v->language, v->support_mask,
           v->age, v->voice_gender, v->voice_language, v->staff_credit, v->fit_battle);
}

// ---- nn::web::ShowOfflineHtmlPageArg ------------------------------------------------
// 原版 Arg 是 8192 字节的序列化参数缓冲区。本运行时根本不会把它交给 Web Applet，
// 所以构造函数只负责记下 URL，所有 Set* 都做空操作。这样也不会调用 SDK 里
// 需要 applet 服务的实现。
static void ov_web_arg_ctor(Cpu *c) {
    uint64_t self = arg_x(c, 0);
    const char *url = arg_p(c, 1);
    char local[RFA_URL_MAX];
    plat_mutex_lock(&g_lock);
    if (url) {
        size_t n = strlen(url);
        if (n >= sizeof g_url) n = sizeof g_url - 1;
        memcpy(g_url, url, n);
        g_url[n] = 0;
    } else {
        g_url[0] = 0;
    }
    memcpy(local, g_url, sizeof local);
    plat_mutex_unlock(&g_lock);
    rt_log("[RFA_MENU] ShowOfflineHtmlPageArg url=%s", local);
    ret_x(c, self);   // C1 构造函数返回 this；游戏不读取返回值
}

static void ov_web_noop(Cpu *c) {
    (void)c;
    ret_x(c, 0);
}

// size_t GetWorkBufferSize(): SDK 返回 208 字节（WebSessionImpl 的尺寸）。
// 我们的 Initialize/Start 不使用该缓冲区，但返回值保持与原版一致，避免游戏
// 分配出大小不同的堆块影响后续内存布局。
static void ov_web_work_size(Cpu *c) { ret_x(c, 208); }

// Result Initialize(void *work, size_t size): 不构造 WebSessionImpl，避免 SDK 内部初始化。
static void ov_web_initialize(Cpu *c) {
    rt_log("[RFA_MENU] OfflineWebSession::Initialize(work=%p, size=%llu) -> host stub",
           arg_p(c, 1), (unsigned long long)arg_x(c, 2));
    ret_x(c, 0);
}

// Result Start(os::SystemEventType **outEvent, const ShowOfflineHtmlPageArg &arg)
static void ov_web_start(Cpu *c) {
    uint64_t *out = arg_p(c, 1);
    RfaMenuValues v;
    char url[RFA_URL_MAX];

    plat_mutex_lock(&g_lock);
    memcpy(url, g_url, sizeof url);
    g_active = 1;
    g_ui_open = 0;
    g_exit_queued = 0;
    g_exit_signaled = 0;
    g_exit_reason = 0;
    g_head = 0;
    g_count = 0;
    plat_mutex_unlock(&g_lock);

    parse_url(url, &v);

    // [33] 就是原版语音性别；不可再用玩家性别覆盖。
    int is_tool_menu = strncmp(url, "ToolMenu.htdocs", 15) == 0;

    // 只有“个人菜单”页面才绘制原生设置页。rfa 里 nn::web 还可能被用来显示
    // 法务信息等离线页面（"htmlcontents.htdocs/..."）；这些页面本运行时无法
    // 显示，直接按“用户关闭了页面”处理，避免游戏卡在等待 Web Applet。
    // 创建 guest 可见的 SystemEventType，并交给 SDK 的 CreateSystemEvent 初始化。
    // 该事件对应原版 Web Applet 的“退出事件”：Start 时未置位，网页退出后置位。
    // kern_bind_system_event 必须在 guest 线程上调用，本函数正是 guest 线程。
    //
    // 事件对象跨会话复用：kern_bind_system_event 的绑定表最多 512 项，每次开菜单
    // 新建一个事件会让长时间游玩最终耗尽；这里在每次 Start 时用 SDK 的
    // nn::os::ClearSystemEvent 把上一次的置位清掉，再复用同一个对象。
    void *ev = g_event_mem;
    if (ev) {
        uint64_t clear = ldr_symbol("_ZN2nn2os16ClearSystemEventEPNS0_15SystemEventTypeE");
        uint32_t r = clear ? (uint32_t)rt_call(c, clear, 1, (uint64_t)(uintptr_t)ev) : (uint32_t)-1;
        if (r != 0) {
            rt_log("[HLE_WARN] [RFA_MENU] ClearSystemEvent(%p) failed %#x; allocating a fresh event",
                   ev, r);
            ev = NULL;
        }
    }
    if (!ev) {
        ev = mem_kernel_alloc(0x100, 16);
        kern_bind_system_event(c, (uint64_t)(uintptr_t)ev, 0);
        g_event_mem = ev;
    }
    plat_mutex_lock(&g_lock);
    g_event = (uint64_t)(uintptr_t)ev;
    plat_mutex_unlock(&g_lock);
    if (out) {
        *out = (uint64_t)(uintptr_t)ev;
    } else {
        rt_log("[HLE_WARN] [RFA_MENU] Start: NULL outEvent pointer");
    }

    if (is_tool_menu) {
        // 先建立 UI 状态，再强制打开 ImGui 菜单；open 会同时屏蔽游戏输入。
        rfa_menu_begin(&v, url);
        menu_game_menu_open();
        plat_mutex_lock(&g_lock);
        g_ui_open = 1;
        plat_mutex_unlock(&g_lock);
        rt_log("[HLE_INFO] [RFA_MENU] OfflineWebSession::Start -> native menu (event=%p, url=%s)",
               ev, url);
    } else {
        // 不支持的离线页面：不显示菜单，立刻走与原版“用户关闭页面”相同的退出路径。
        rt_log("[HLE_WARN] [RFA_MENU] unsupported offline page, closing immediately: %s", url);
        rfa_web_finish(1);
    }
    ret_x(c, 0);
}

// bool NeedsWaitForExit(): 会话未 Finalize 前一直为真。
static void ov_web_needs_wait(Cpu *c) {
    plat_mutex_lock_shared(&g_lock);
    int active = g_active;
    plat_mutex_unlock_shared(&g_lock);
    ret_x(c, active ? 1 : 0);
}

// Result WaitForExit(OfflineHtmlPageReturnValue *out)
// 原版结构：+0x000 u32 exit reason；+0x008 最后 URL（4104 字节）；
//            +0x1008 u64 URL 长度；总计 4112 (0x1010) 字节。
// 游戏的主菜单逻辑用 content message 里的 ExitReason 决定后续场景，这里写入
// 同样的原因，保证任何读取该结构的路径也得到一致结果。
static void ov_web_wait_exit(Cpu *c) {
    uint8_t *rv = arg_p(c, 1);
    uint32_t reason;
    plat_mutex_lock(&g_lock);
    reason = (uint32_t)g_exit_reason;
    plat_mutex_unlock(&g_lock);
    if (rv) {
        memset(rv, 0, 0x1010);
        memcpy(rv, &reason, sizeof reason);
    }
    rt_log("[HLE_INFO] [RFA_MENU] OfflineWebSession::WaitForExit -> reason=%u (out=%p)",
           reason, (void *)rv);
    ret_x(c, 0);
}

// Result Finalize(): 关闭会话并让 ImGui 菜单消失。
static void ov_web_finalize(Cpu *c) {
    plat_mutex_lock(&g_lock);
    int was = g_active;
    int ui = g_ui_open;
    g_active = 0;
    g_ui_open = 0;
    g_event = 0;
    g_head = 0;
    g_count = 0;
    plat_mutex_unlock(&g_lock);
    if (ui) {
        rfa_menu_end();
        menu_game_menu_close();
    }
    if (was) rt_log("[HLE_INFO] [RFA_MENU] OfflineWebSession::Finalize -> session closed");
    ret_x(c, 0);
}

// 退出事件只应发一次，并且要在游戏已经读到 "ExitReason" 之后发。
//
// 关键（main f_7100C8E750 的主循环）：
//   - 游戏收到 ExitReason<n> 后把 v22 置为 n；下一轮循环看到 v22 >= 0 时，
//     如果 GetCurrentFocusState() == 1（本运行时默认在焦点内），会直接跳到
//     退出块 LABEL_504，把剩余消息（包括我们排队的 "exit"）全部排空丢弃，
//     然后按 v22 切换场景；
//   - 之后场景状态机调用 sub_7100C7E1D0 时，会先看 NeedsWaitForExit，再用
//     TryWaitSystemEvent 等待 Web Applet 的“退出事件”。如果该事件一直不置位，
//     游戏就会卡在等待里。
// 所以不能只在收到 "ExitEnd" 时才发信号（焦点在内时游戏根本不会发 ExitEnd），
// 必须在游戏消费掉 ExitReason 的那一刻就置位退出事件。ExitEnd 分支保留作为
// 另一条路径的兜底（例如页面只发 "exit" 的流程）。
static void signal_exit_once(const char *why) {
    uint64_t ev = 0;
    int ui = 0;
    plat_mutex_lock(&g_lock);
    if (g_active && !g_exit_signaled) {
        g_exit_signaled = 1;
        ev = g_event;
        ui = g_ui_open;
        g_ui_open = 0;
    }
    plat_mutex_unlock(&g_lock);
    if (!ev) return;
    rt_log("[HLE_INFO] [RFA_MENU] %s -> signaling exit event", why);
    kern_signal_system_event(ev);
    // 退出原因已经被游戏读取：立刻撤掉宿主菜单，让玩家看到游戏场景。
    // 事件保持置位，后续 NeedsWaitForExit/WaitForExit/Finalize 照常工作。
    if (ui) {
        rfa_menu_end();
        menu_game_menu_close();
    }
}

// bool TrySendContentMessage(const char *msg, size_t len)：游戏 -> 网页。
// 正常设置流程不需要处理；保留 ExitEnd 兜底并限制日志条数。
static void ov_web_try_send(Cpu *c) {
    const char *msg = arg_p(c, 1);
    uint64_t len = arg_x(c, 2);

    if (msg && len >= 7 && !memcmp(msg, "ExitEnd", 7)) {
        signal_exit_once("game sent ExitEnd");
    } else {
        // 游戏会回应网页的 UserName / WorkoutList / 好友列表等请求，消息多为 JSON。
        // 限制日志条数，避免整篇日志被这些响应淹没；但前 16 条保留，便于排查协议。
        static volatile int32_t sends;
        int k = plat_xadd32(&sends, 1);
        if (k < 16 && msg)
            rt_log("[RFA_MENU] game -> page: %.*s", (int)(len > 160 ? 160 : len), msg);
    }
    ret_x(c, 1);
}

// bool TryReceiveContentMessage(size_t *outSize, char *buf, size_t size)：网页 -> 游戏。
// 每次返回一条消息（与 Web Applet 的行为一致），游戏的主循环会逐条处理。
static void ov_web_try_receive(Cpu *c) {
    size_t *out_size = arg_p(c, 1);
    char *buf = arg_p(c, 2);
    size_t cap = (size_t)arg_x(c, 3);
    int got = 0;
    int exit_reason = 0;
    if (out_size) *out_size = 0;

    plat_mutex_lock(&g_lock);
    if (g_active && g_count > 0 && buf && cap > 0) {
        int at = g_head;
        size_t n = strlen(g_q[at]);
        if (n + 1 > cap) n = cap - 1;
        memcpy(buf, g_q[at], n);
        buf[n] = 0;
        g_head = (g_head + 1) % RFA_MSG_MAX;
        g_count--;

        // 性别直接使用原版 VoiceMode0/1，由游戏自己的消息分发器提交设置。
        if (out_size) *out_size = n;
        got = 1;
        exit_reason = n >= 10 && !memcmp(buf, "ExitReason", 10);
        static volatile int32_t recvs;
        if (n < 48 || plat_xadd32(&recvs, 1) < 24)
            rt_log("[RFA_MENU] page -> game: %s", g_q[at]);
    }
    plat_mutex_unlock(&g_lock);

    if (exit_reason) signal_exit_once("ExitReason delivered to the game");
    ret_x(c, got ? 1 : 0);
}

// ---- 符号登记 ------------------------------------------------------------------
// 函数名来自 main 模块的导入符号（rfa 1.2.0）。nn::web 的公开接口全部接管，
// 避免 SDK 实现调用不存在的 Web Applet 服务。
HOST_OVERRIDE("_ZN2nn3web22ShowOfflineHtmlPageArgC1EPKc", ov_web_arg_ctor);
HOST_OVERRIDE("_ZN2nn3web22ShowOfflineHtmlPageArg18SetBootDisplayKindENS0_22OfflineBootDisplayKindE", ov_web_noop);
HOST_OVERRIDE("_ZN2nn3web22ShowOfflineHtmlPageArg17SetBackgroundKindERKNS0_21OfflineBackgroundKindE", ov_web_noop);
HOST_OVERRIDE("_ZN2nn3web22ShowOfflineHtmlPageArg16SetFooterEnabledEb", ov_web_noop);
HOST_OVERRIDE("_ZN2nn3web22ShowOfflineHtmlPageArg17SetPointerEnabledEb", ov_web_noop);
HOST_OVERRIDE("_ZN2nn3web22ShowOfflineHtmlPageArg21SetJsExtensionEnabledEb", ov_web_noop);
HOST_OVERRIDE("_ZN2nn3web22ShowOfflineHtmlPageArg25SetTouchEnabledOnContentsEb", ov_web_noop);
HOST_OVERRIDE("_ZN2nn3web22ShowOfflineHtmlPageArg25SetBootLoadingIconEnabledEb", ov_web_noop);
HOST_OVERRIDE("_ZN2nn3web11SetBootModeEPNS0_22ShowOfflineHtmlPageArgENS0_18WebSessionBootModeE", ov_web_noop);
HOST_OVERRIDE("_ZN2nn3web17OfflineWebSession17GetWorkBufferSizeEv", ov_web_work_size);
HOST_OVERRIDE("_ZN2nn3web17OfflineWebSession10InitializeEPvm", ov_web_initialize);
HOST_OVERRIDE("_ZN2nn3web17OfflineWebSession5StartEPPNS_2os15SystemEventTypeERKNS0_22ShowOfflineHtmlPageArgE", ov_web_start);
HOST_OVERRIDE("_ZN2nn3web17OfflineWebSession6AppearEv", ov_web_noop);
HOST_OVERRIDE("_ZNK2nn3web17OfflineWebSession16NeedsWaitForExitEv", ov_web_needs_wait);
HOST_OVERRIDE("_ZN2nn3web17OfflineWebSession11WaitForExitEPNS0_26OfflineHtmlPageReturnValueE", ov_web_wait_exit);
HOST_OVERRIDE("_ZN2nn3web17OfflineWebSession8FinalizeEv", ov_web_finalize);
HOST_OVERRIDE("_ZN2nn3web17OfflineWebSession21TrySendContentMessageEPKcm", ov_web_try_send);
HOST_OVERRIDE("_ZN2nn3web17OfflineWebSession24TryReceiveContentMessageEPmPcm", ov_web_try_receive);
