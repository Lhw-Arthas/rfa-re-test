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
// 所有可见文字均从 ui_text.c 的运行时语言目录读取；菜单字体图集会合并所需字形，
// 因此已有翻译的非拉丁文字也能正常显示。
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
static int g_leg_mode_pending = -1; // 腿部模式切换需先确认；-1 表示当前没有待确认值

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
    g_leg_mode_pending = -1;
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

// FitBattle 网页枚举为 0=不设置、1=全部运动、2=左右互换运动；游戏存档中的
// 1/2 顺序相反，但 URL data[36] 已由原版网页转换，因此宿主菜单直接使用网页值。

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
    if (g_cur.leg_mode != v.leg_mode || v.leg_mode != g_init.leg_mode)
        send_int("LegModeChange", v.leg_mode);
    send_int("SetExerciseLoad", v.exercise_load);   // 0 基，游戏/存档内部值
    send_int("Age", v.age);
    send_int("Weight", weight_of(v));
    // 原版 VoiceMode 是 Ring-Con 语音类型：0 男声，1 女声，不是语音指导开关。
    if (g_cur.voice_gender != g_init.voice_gender) send_int("VoiceMode", v.voice_gender);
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

// 原版切换普通/静音跑步模式前会提示：腿部固定带需要重新校准。
// 等玩家确认后才发送 LegModeChange，避免不小心改变训练动作识别模式。
static void leg_mode_toggle(const char *label) {
    bool silent = g_cur.leg_mode != 0;
    if (ImGui::Checkbox(label, &silent)) {
        g_leg_mode_pending = silent ? 1 : 0;
        ImGui::OpenPopup("##rfa_leg_mode_confirm");
    }

    if (ImGui::BeginPopupModal("##rfa_leg_mode_confirm", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
        if (g_cur.leg_mode_state != 0)
            ImGui::TextWrapped("%s", menu_text(UI_RFA_LEG_MODE_WARNING));
        if (ImGui::Button(menu_text(UI_MENU_CONTINUE))) {
            g_cur.leg_mode = g_leg_mode_pending;
            apply_all(g_cur);
            // data[15] 表示另一跑步模式是否已有存档：非 ON_SAVE 时原网页退出到
            // ExitReason7，由游戏创建/切换该模式并处理腿部固定带校准；有存档时
            // 原网页留在菜单中，不能无条件退出。
            if (g_cur.leg_mode_state != 0) {
                g_done = true;
                rfa_web_finish(7);
            } else {
                // 存档状态允许原地保存；原版网页也不会因这次切换退出。
                // 后续“不保存”仍可撤销其它设置，但不撤销已即时提交的跑步模式。
                g_init.leg_mode = g_cur.leg_mode;
            }
            g_leg_mode_pending = -1;
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine();
        if (ImGui::Button(menu_text(UI_ACCOUNT_CANCEL))) {
            g_leg_mode_pending = -1;
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }
}

// 校准按钮对应原版网页退出原因，不是 Ring-Con/腿带驱动的宿主零点校准：
// 原因 3 返回游戏内 Ring-Con 校准流程，原因 4 返回腿部固定带校准流程。
static void calibration_button(const char *label, int exit_reason) {
    if (!ImGui::Button(label)) return;
    apply_all(g_cur);
    g_done = true;
    rfa_web_finish(exit_reason);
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

// 原版振动级别不是连续百分比：仅有 0=关、1=弱、2=强三档。
static void vibration_level(const char *label, int *value, const char *key) {
    int current = *value;
    const char *items[] = {menu_text(UI_MENU_OFF), menu_text(UI_RFA_VIBRATION_WEAK),
                           menu_text(UI_RFA_VIBRATION_STRONG)};
    if (ImGui::Combo(label, &current, items, 3)) {
        *value = current;
        send_int(key, current);
    }
}

// 原版网页的语音语言枚举：默认、日/英/法/德/西欧/西美/意/荷/韩/中文。
// 使用各语言的自称名，避免把内部枚举编号误当成语言名称显示。
static const char *voice_language_label(int index) {
    static const char *const names[] = {
        nullptr, "日本語", "English", "Français", "Deutsch", "Español (EU)",
        "Español (US)", "Italiano", "Nederlands", "한국어", "中文",
    };
    if (index == 0) return menu_text(UI_RFA_VOICE_LANG_DEFAULT);
    if (index < 0 || index >= (int)(sizeof names / sizeof names[0])) return menu_text(UI_RFA_VOICE_LANG_DEFAULT);
    return names[index];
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
            vibration_level(menu_text(UI_RFA_RING_VIBRATION), &g_cur.ring_vib, "RingVibrationLevel");
            vibration_level(menu_text(UI_RFA_LEG_VIBRATION), &g_cur.leg_vib, "LegVibrationLevel");
            leg_mode_toggle(menu_text(UI_RFA_LEG_MODE));
            calibration_button(menu_text(UI_RFA_RING_CALIBRATION), 3);
            calibration_button(menu_text(UI_RFA_LEG_CALIBRATION), 4);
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
            if (ImGui::SliderInt(menu_text(UI_RFA_AGE_NOT_SET), &g_cur.age, 0, 99))
                send_int("Age", g_cur.age);

            // 原版上限：kg 299、lb 699；stone/pound 用总磅数存储，再拆成 st + lb 显示。
            if (g_cur.weight_unit == 2) {
                int stone = weight_of(g_cur) / 14;
                int pound = weight_of(g_cur) % 14;
                char stone_label[64], pound_label[64];
                snprintf(stone_label, sizeof stone_label, menu_text(UI_RFA_WEIGHT), "st");
                snprintf(pound_label, sizeof pound_label, menu_text(UI_RFA_WEIGHT), "lb");
                if (ImGui::SliderInt(stone_label, &stone, 1, 49, "%d st")) {
                    g_cur.weight_b = stone * 14 + pound;
                    send_int("Weight", g_cur.weight_b);
                }
                if (ImGui::SliderInt(pound_label, &pound, 0, 13, "%d lb")) {
                    g_cur.weight_b = stone * 14 + pound;
                    send_int("Weight", g_cur.weight_b);
                }
            } else {
                const char *unit = g_cur.weight_unit == 1 ? "lb" : "kg";
                int weight = weight_of(g_cur);
                int min_weight = g_cur.weight_unit == 1 ? 21 : 11;
                int max_weight = g_cur.weight_unit == 1 ? 699 : 299;
                char label[64];
                snprintf(label, sizeof label, menu_text(UI_RFA_WEIGHT), unit);
                if (ImGui::SliderInt(label, &weight, min_weight, max_weight)) {
                    if (g_cur.weight_unit == 1)
                        g_cur.weight_b = weight;
                    else
                        g_cur.weight_a = weight;
                    send_int("Weight", weight);
                }
            }
            // 使用字符串数组，完整保留较长的原版翻译，不拼接进定长缓冲区。
            const char *modes[] = {menu_text(UI_RFA_OFF), menu_text(UI_RFA_MODE_1),
                                   menu_text(UI_RFA_MODE_2)};
            if (ImGui::Combo(menu_text(UI_RFA_FIT_BATTLE), &g_cur.fit_battle, modes, 3))
                send_int("FitBattle", g_cur.fit_battle);
        }

        if (ImGui::CollapsingHeader(menu_text(UI_RFA_VOICE), ImGuiTreeNodeFlags_DefaultOpen)) {
            int language = ImClamp(g_cur.voice_language, 0, 10);
            if (ImGui::BeginCombo(menu_text(UI_RFA_VOICE_LANGUAGE_INDEX), voice_language_label(language))) {
                for (int i = 0; i <= 10; ++i) {
                    bool selected = i == language;
                    if (ImGui::Selectable(voice_language_label(i), selected)) {
                        language = i;
                        g_cur.voice_language = i;
                        // VoiceLanguage 修改存档设置；PreviewVoiceLanguage 立即试听新语言。
                        send_int("VoiceLanguage", i);
                        send_int("PreviewVoiceLanguage", i);
                    }
                    if (selected) ImGui::SetItemDefaultFocus();
                }
                ImGui::EndCombo();
            }
            const char *genders[] = {menu_text(UI_RFA_VOICE_MALE), menu_text(UI_RFA_VOICE_FEMALE)};
            if (ImGui::Combo(menu_text(UI_RFA_VOICE_GENDER), &g_cur.voice_gender, genders, 2)) {
                // 调整时试听 PreviewVoiceType；保存快照时使用原版 VoiceMode 持久化。
                send_int("PreviewVoiceType", g_cur.voice_gender);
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
