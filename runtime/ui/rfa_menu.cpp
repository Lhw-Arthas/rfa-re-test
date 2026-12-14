// 《健身环大冒险》原生“个人菜单”。
//
// 原版菜单是 nn::web 加载的 ToolMenu.htdocs 网页；本运行时没有 Web Applet，
// 由 runtime/ov_web.c 接管会话后调用这里，用运行时自带的 Dear ImGui 画出
// 等价的原生设置页。布局/绘制发生在 Present 线程（menu.cpp 的 ImGui 帧内），
// 会话状态由 ov_web.c 在 guest 线程写入。
//
// 数据方向：
//   ov_web.c Start -> rfa_menu_begin()：URL 里解析出的当前存档配置；
//   控件变化 -> rfa_web_queue("BgmVolume75")：与原版网页完全相同的纯文本命令；
//   “保存并关闭” -> 发送完整最终值快照；“不保存关闭” -> 发送打开菜单时的完整快照；
//   结束 -> rfa_web_finish(0) 排入 "ExitReason0" + "exit"（0=普通关闭，返回原场景；
//   原版的 1 是 State::cFinish 返回标题，不能用于关闭菜单）。游戏读到 ExitReason 后
//   ov_web.c 立即 signaling 退出事件并撤掉菜单，游戏随后走 WaitForExit/Finalize。
//
// All visible text comes from ui_text.c through the runtime menu language. The menu font atlas merges the glyphs required
// by its selected catalog, so non-Latin labels remain readable when a translation is present.
#include <atomic>
#include <stdio.h>
#include <string.h>

#include "imgui.h"
#include "imgui_internal.h"   // ImMin / ImMax
#include "rfa_menu.h"

extern "C" {
#include "ui_text.h"
}

static RfaMenuValues g_init;      // Start 时 URL 里的原始值（用于“不保存”恢复）
static RfaMenuValues g_cur;       // 当前控件值（控件只在 Present 线程修改）
static std::atomic<int> g_active; // 1 = 会话进行中；在 begin/end 与布局之间同步
static bool g_done;               // 已请求退出，等待游戏 Finalize

extern "C" int rfa_menu_active(void) { return g_active.load(std::memory_order_acquire); }

extern "C" void rfa_menu_begin(const RfaMenuValues *v, const char *url) {
    if (v) {
        g_init = *v;
        g_cur = *v;
    } else {
        memset(&g_init, 0, sizeof g_init);
        memset(&g_cur, 0, sizeof g_cur);
    }
    g_done = false;
    (void)url;
    g_active.store(1, std::memory_order_release);
}

extern "C" void rfa_menu_end(void) { g_active.store(0, std::memory_order_release); }

// 发送一条与原版网页格式一致的 content message：键名直接拼十进制数值。
static void send_int(const char *key, int value) {
    char buf[64];
    int n = snprintf(buf, sizeof buf, "%s%d", key, value);
    if (n > 0) rfa_web_queue(buf, n);
}

// 游戏内部与网页的 FitBattle 值互换：网页 1 <-> 游戏 2，网页 2 <-> 游戏 1。
// URL 字段 [36] 已经是网页值，因此这里直接原样回传即可。

static int weight_of(const RfaMenuValues &v) { return v.weight_unit ? v.weight_b : v.weight_a; }

// 退出前发送一整套最终值。原版网页是逐项实时发送的；这里仍然保留实时发送，
// 但退出时再发送一次完整快照，原因有两个：
//   1. 菜单只在 Present 帧推进，用户可能在最后一帧才改完控件，实时消息还
//      没被游戏读走；
//   2. 之前实测发现只改运动强度时，游戏日志里根本没收到 SetExerciseLoad，
//      说明实时发送路径可能被漏掉。完整快照能保证游戏一定拿到最终值。
// “保存”发送 g_cur，“不保存”发送 g_init（打开菜单时的值），语义分别是
// 保留修改和恢复原值。
static void apply_all(const RfaMenuValues &v) {
    send_int("BgmVolume", v.bgm);
    send_int("VoiceVolume", v.voice);
    send_int("SeVolume", v.se);
    send_int("RingVibrationLevel", v.ring_vib);
    send_int("LegVibrationLevel", v.leg_vib);
    send_int("LegModeChange", v.leg_mode);
    send_int("SetExerciseLoad", v.exercise_load);   // 0 基，游戏/存档内部值
    send_int("Age", v.age);
    send_int("Weight", weight_of(v));
    // 语音语言/模式会触发音频重载或试听，未改动时不要无谓地重发。
    if (g_cur.voice_on != g_init.voice_on) send_int("VoiceMode", v.voice_on);
    if (g_cur.voice_language != g_init.voice_language)
        send_int("VoiceLanguage", v.voice_language);
    if (g_cur.fit_battle != g_init.fit_battle) send_int("FitBattle", v.fit_battle);
    send_int("Shoulder", (v.support_mask & 1) ? 1 : 0);
    send_int("Stomach", (v.support_mask & 2) ? 1 : 0);
    send_int("Waist", (v.support_mask & 4) ? 1 : 0);
    send_int("Knee", (v.support_mask & 8) ? 1 : 0);
}

// 滑条：变化时立即发送。ov_web.c 的队列会对同键命令就地覆盖，所以拖动时
// 每个 Present 帧发一次也不会堆积。
static void slider(const char *label, int *v, int lo, int hi, const char *key) {
    if (ImGui::SliderInt(label, v, lo, hi)) send_int(key, *v);
}

// 0/1 开关：用 Checkbox 表现。
static void toggle(const char *label, int *v, const char *key) {
    bool b = *v != 0;
    if (ImGui::Checkbox(label, &b)) {
        *v = b ? 1 : 0;
        send_int(key, *v);
    }
}

// 支撑开关（bit0..3）：原版网页也是四个独立的 0/1 消息。
static void support_toggle(const char *label, int bit, const char *key) {
    bool b = (g_cur.support_mask & bit) != 0;
    if (ImGui::Checkbox(label, &b)) {
        unsigned m = (unsigned)g_cur.support_mask;
        m = b ? (m | (unsigned)bit) : (m & ~(unsigned)bit);
        g_cur.support_mask = (int)m;
        send_int(key, b ? 1 : 0);
    }
}

extern "C" void rfa_menu_layout(uint32_t w, uint32_t h, float scale) {
    ImGui::GetBackgroundDrawList()->AddRectFilled(ImVec2(0, 0), ImVec2((float)w, (float)h),
                                                  IM_COL32(0, 0, 0, 150));
    float ww = ImMin((float)w * 0.88f, 980.0f * scale);
    float wh = ImMin((float)h * 0.88f, 760.0f * scale);
    ImGui::SetNextWindowPos(ImVec2((float)w * 0.5f, (float)h * 0.5f), ImGuiCond_Always,
                            ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(ww, wh), ImGuiCond_Always);
    ImGui::Begin("##rfa_personal_menu", nullptr,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
                     ImGuiWindowFlags_NoSavedSettings);

    ImGui::TextColored(ImVec4(0.35f, 0.86f, 0.96f, 1), "%s", menu_text(UI_RFA_TITLE));
    ImGui::SameLine();
    ImGui::TextDisabled("%s", menu_text(UI_RFA_SUBTITLE));
    ImGui::TextDisabled("%s", menu_text(UI_RFA_DESCRIPTION));
    ImGui::Separator();

    // 底部按钮先预留高度，滚动区占满剩余空间。
    const ImGuiStyle &st = ImGui::GetStyle();
    float footer = ImGui::GetFrameHeight() + st.ItemSpacing.y * 2;
    // NavFlattened：让 D-pad 能从滚动区内的控件移动到下面的“保存/不保存”按钮。
    // 与 menu.cpp 的 layout_menu 使用同样的技巧。
    if (ImGui::BeginChild("##rfa_scroll", ImVec2(0, -footer), ImGuiChildFlags_NavFlattened,
                          ImGuiWindowFlags_AlwaysVerticalScrollbar)) {
        // 已经按下“保存/不保存”后不再接受编辑；退出消息已经排队，
        // 此时再改控件只会改本地值而不会送达游戏。
        ImGui::BeginDisabled(g_done);
        if (ImGui::CollapsingHeader(menu_text(UI_RFA_SOUND), ImGuiTreeNodeFlags_DefaultOpen)) {
            slider(menu_text(UI_RFA_BGM), &g_cur.bgm, 0, 100, "BgmVolume");
            slider(menu_text(UI_RFA_VOICE_VOLUME), &g_cur.voice, 0, 100, "VoiceVolume");
            slider(menu_text(UI_RFA_EFFECTS_VOLUME), &g_cur.se, 0, 100, "SeVolume");
        }

        if (ImGui::CollapsingHeader(menu_text(UI_RFA_CONTROLLERS), ImGuiTreeNodeFlags_DefaultOpen)) {
            int vib_hi = ImMax(3, ImMax(g_cur.ring_vib, g_cur.leg_vib));
            slider(menu_text(UI_RFA_RING_VIBRATION), &g_cur.ring_vib, 0, vib_hi, "RingVibrationLevel");
            slider(menu_text(UI_RFA_LEG_VIBRATION), &g_cur.leg_vib, 0, vib_hi, "LegVibrationLevel");
            toggle(menu_text(UI_RFA_LEG_MODE), &g_cur.leg_mode, "LegModeChange");
        }

        if (ImGui::CollapsingHeader(menu_text(UI_RFA_PROFILE), ImGuiTreeNodeFlags_DefaultOpen)) {
            // 运动强度：游戏/存档是 0 基（0..29），原版个人菜单显示 +1 后的 1..30。
            // 用户存档显示 2 时 URL data[3] 是 1。界面显示 1 基，回传仍用 0 基，
            // 因为游戏的 SetExerciseLoad 处理函数把消息里的数值直接存进存档字段。
            int load_ui = g_cur.exercise_load + 1;
            if (ImGui::SliderInt(menu_text(UI_RFA_EXERCISE_LOAD), &load_ui, 1, 30)) {
                g_cur.exercise_load = load_ui - 1;
                send_int("SetExerciseLoad", g_cur.exercise_load);
            }
            int age_hi = ImMax(120, g_cur.age);
            if (ImGui::SliderInt(menu_text(UI_RFA_AGE_NOT_SET), &g_cur.age, 0, age_hi))
                send_int("Age", g_cur.age);
            const char *unit = g_cur.weight_unit == 1 ? "lb" : g_cur.weight_unit == 2 ? "unit" : "kg";
            int weight = weight_of(g_cur);
            int weight_hi = g_cur.weight_unit == 1 ? 440 : 220;
            weight_hi = ImMax(weight_hi, weight);
            char label[64];
            snprintf(label, sizeof label, menu_text(UI_RFA_WEIGHT), unit);
            // 游戏用两条独立的 setter 更新公制/英制字段；原版网页只发一个数值，
            // 游戏会根据当前单位选择对应字段，所以这里也只需要发一个 Weight 命令。
            if (ImGui::SliderInt(label, &weight, 1, weight_hi)) {
                if (g_cur.weight_unit)
                    g_cur.weight_b = weight;
                else
                    g_cur.weight_a = weight;
                send_int("Weight", weight);
            }
            char modes[96];
            snprintf(modes, sizeof modes, "%s%c%s%c%s%c", menu_text(UI_RFA_OFF), 0, menu_text(UI_RFA_MODE_1), 0,
                     menu_text(UI_RFA_MODE_2), 0);
            if (ImGui::Combo(menu_text(UI_RFA_FIT_BATTLE), &g_cur.fit_battle, modes))
                send_int("FitBattle", g_cur.fit_battle);
        }

        if (ImGui::CollapsingHeader(menu_text(UI_RFA_VOICE), ImGuiTreeNodeFlags_DefaultOpen)) {
            toggle(menu_text(UI_RFA_VOICE_GUIDANCE), &g_cur.voice_on, "VoiceMode");
            if (g_cur.voice_lang_count > 0 || g_cur.voice_language > 0) {
                // 原版 URL 的 [35] 是“可选语音语言状态”：0 表示没有可选语言，
                // 1/2/3 表示可用数量。不要把它当成上界开放，否则会多给出一档
                // 可能越界的索引；同时保证当前的存档值仍在滑条范围内。
                int hi = ImMax(g_cur.voice_language,
                               g_cur.voice_lang_count > 0 ? g_cur.voice_lang_count - 1 : 0);
                if (ImGui::SliderInt(menu_text(UI_RFA_VOICE_LANGUAGE_INDEX), &g_cur.voice_language, 0, hi,
                                     menu_text(UI_RFA_INDEX_FMT)))
                    send_int("VoiceLanguage", g_cur.voice_language);
                ImGui::TextDisabled(menu_text(UI_RFA_VOICE_STATE_FMT), g_cur.voice_lang_count);
            }
        }

        if (ImGui::CollapsingHeader(menu_text(UI_RFA_SUPPORT), ImGuiTreeNodeFlags_DefaultOpen)) {
            support_toggle(menu_text(UI_RFA_SHOULDER), 1, "Shoulder");
            support_toggle(menu_text(UI_RFA_STOMACH), 2, "Stomach");
            support_toggle(menu_text(UI_RFA_WAIST), 4, "Waist");
            support_toggle(menu_text(UI_RFA_KNEE), 8, "Knee");
        }

        if (ImGui::CollapsingHeader(menu_text(UI_RFA_READ_ONLY))) {
            ImGui::TextDisabled(menu_text(UI_RFA_READ_ONLY_FMT), g_cur.outgame, g_cur.language, g_cur.high_setting,
                                g_cur.valid);
            ImGui::TextDisabled("%s", menu_text(UI_RFA_READ_ONLY_NOTE));
        }
        ImGui::EndDisabled();
    }
    ImGui::EndChild();

    ImGui::Separator();
    if (g_done) {
        ImGui::TextDisabled("%s", menu_text(UI_RFA_WAITING));
    } else {
        float bw = 190.0f * scale;
        if (ImGui::Button(menu_text(UI_RFA_SAVE_CLOSE), ImVec2(bw, 0))) {
            apply_all(g_cur);   // 完整最终快照，保证每一项都送达游戏
            g_done = true;
            // ExitReason 1 在原版里是“结束/返回标题”（State::cFinish）；普通
            // 关闭必须用其它值，cPause 状态才会进入 State::cToClose 返回原场景。
            rfa_web_finish(0);
        }
        ImGui::SameLine();
        if (ImGui::Button(menu_text(UI_RFA_DISCARD_CLOSE), ImVec2(bw, 0))) {
            apply_all(g_init);   // 完整恢复打开菜单时的快照
            g_done = true;
            rfa_web_finish(0);
        }
        ImGui::SameLine();
        ImGui::TextDisabled("%s", menu_text(UI_RFA_GAMEPAD_HINT));
        // 不把 B / Esc 直接映射成“不保存关闭”：ImGui 自己用它们取消下拉框/导航，
        // 同一帧的按键状态会同时触发这里，导致误关整个菜单。底部两个按钮已经
        // 可以用 D-pad + A 完整操作。
    }
    ImGui::End();
}
