// 《健身环大冒险》“个人菜单”（nn::web 离线网页）宿主替代实现的共享接口。
//
// 原版流程（由 rfa 1.2.0 的 main.i64 反编译确认）：
//   1. 游戏把当前存档/配置拼成 "ToolMenu.htdocs/index.html?data=[...]"；
//   2. nn::web::OfflineWebSession::Start 启动 Web Applet，网页负责绘制菜单；
//   3. 网页通过 content message 发纯文本命令（"BgmVolume75"、"Age30"、
//      "ExitReason1" + "exit" ...），游戏每帧 TryReceiveContentMessage 读取；
//   4. 网页退出后游戏 WaitForExit/Finalize，并按 ExitReason 切换场景。
//
// 本运行时没有 Web Applet，也没有把独立 HtmlDocument 内容接入 WebSession：
//   - runtime/ov_web.c 用宿主实现接管 nn::web::OfflineWebSession 接口，
//     解析 URL 的初始配置、维护“菜单 -> 游戏”的消息队列、模拟退出事件；
//   - runtime/ui/rfa_menu.cpp 用运行时自带的 Dear ImGui 绘制等价的原生菜单。
// 两边只通过本头文件通信（C / C++ 都能包含）。
//
// 注意：这里的 RfaMenuValues 字段下标与原版网页 URL 的 data[] 下标一一对应，
// 具体来源写在 ov_web.c 的 parse_url() 里。修改下标前请先核对那边的注释。
#pragma once
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct RfaMenuValues {
    int valid;            // 1 = URL 解析成功，至少拿到部分字段
    int outgame;          // [1]  菜单是否在冒险外（OutGame）打开：0/1
    int exercise_load;    // [3]  运动强度（游戏内部 0 基 0-29；原版显示为 +1 的 1-30）
    int bgm;              // [6]  BGM 音量（0-100）
    int se;               // [7]  效果音量（0-100，游戏 +676）
    int voice;            // [8]  语音音量（0-100，游戏 +680）
    int ring_vib;         // [13] Ring-Con 振动档位：0=关、1=弱、2=强
    int leg_vib;          // [14] 腿部固定带振动档位：0=关、1=弱、2=强
    int leg_mode_state;   // [15] 原版模式存档状态：0=可直接保存、1=无普通模式存档、2=无静音模式存档
    int leg_mode;         // [16] 普通/静音跑步模式：0/1（原版消息名 LegModeChange）
    int weight_unit;      // [17] 体重单位：0=kg，1=lb，2=stone + lb
    int weight_a;         // [18] 体重（kg）
    int weight_b;         // [19] 体重（lb；stone+lb 模式存储总磅数）
    int language;         // [20] 系统语言 id（只读展示用）
    int support_mask;     // [22..25] 肩/腹/腰/膝辅助开关，bit0..3 与原网页字段顺序一致
    int high_setting;     // [26] 原版 HighSettingSlider 的百分比（只读）
    int age;              // [27] 年龄
    int voice_gender;     // [33] 灵环语音类型：0=男声、1=女声（原版 VoiceMode 消息）
    int voice_language;   // [34] 语音语言枚举：0..10
    int staff_credit;     // [35] 原网页 StaffCredit：0=无、1=主、2=额外、3=大师
    int fit_battle;       // [36] FitBattle 网页枚举：0/1/2，已是网页顺序
} RfaMenuValues;

// ---- runtime/ui/rfa_menu.cpp ----
int rfa_menu_active(void);                                   // 会话进行中：Present 路径应绘制本菜单
void rfa_menu_begin(const RfaMenuValues *v, const char *url); // Start：保存初始值并激活
void rfa_menu_end(void);                                     // Finalize：清除激活状态
void rfa_menu_layout(uint32_t w, uint32_t h, float scale);   // ImGui::NewFrame 之后布局窗口

// ---- runtime/ov_web.c ----
void rfa_web_queue(const char *msg, int len);   // 菜单控件 -> 游戏（content message）
void rfa_web_finish(int reason);                // 请求退出：排入 "ExitReason<reason>" + "exit"

// ---- runtime/ui/menu.cpp ----
// 强制打开/关闭运行时菜单，并在打开期间屏蔽游戏输入。ov_web.c 直接声明，
// 避免这个纯 C 文件为了两个函数去包含 Vulkan 头。
void menu_game_menu_open(void);
void menu_game_menu_close(void);

#ifdef __cplusplus
}
#endif
