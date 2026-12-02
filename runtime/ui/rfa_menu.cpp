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
//   “保存并关闭” -> 直接结束；“不保存关闭” -> 先把改过的项恢复为初始值再结束；
//   结束 -> rfa_web_finish(1) 排入 "ExitReason1" + "exit"；游戏读到 ExitReason 后
//   ov_web.c 立即 signaling 退出事件并撤掉菜单，游戏随后走 WaitForExit/Finalize。
//
// 注意：这里只使用 ASCII 标签。运行时的 ImGui 字体只合并了 CJK 字体的少量
// 语言名字形，直接写中文会显示成方块；英文标签在任何宿主字体下都可读。
#include <atomic>
#include <stdio.h>
#include <string.h>

#include "imgui.h"
#include "imgui_internal.h"   // ImMin / ImMax
#include "rfa_menu.h"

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

// 把用户改过的项恢复成打开菜单时的值。只发送真正变化的项，避免无谓地
// 触碰其它设置。游戏收到这些命令后会立刻写回内存，达到“不保存”的效果。
static void restore_changed(void) {
    if (g_cur.bgm != g_init.bgm) send_int("BgmVolume", g_init.bgm);
    if (g_cur.voice != g_init.voice) send_int("VoiceVolume", g_init.voice);
    if (g_cur.se != g_init.se) send_int("SeVolume", g_init.se);
    if (g_cur.ring_vib != g_init.ring_vib) send_int("RingVibrationLevel", g_init.ring_vib);
    if (g_cur.leg_vib != g_init.leg_vib) send_int("LegVibrationLevel", g_init.leg_vib);
    if (g_cur.leg_mode != g_init.leg_mode) send_int("LegModeChange", g_init.leg_mode);
    if (g_cur.exercise_load != g_init.exercise_load) send_int("SetExerciseLoad", g_init.exercise_load);
    if (g_cur.age != g_init.age) send_int("Age", g_init.age);
    if (weight_of(g_cur) != weight_of(g_init)) send_int("Weight", weight_of(g_init));
    if (g_cur.voice_on != g_init.voice_on) send_int("VoiceMode", g_init.voice_on);
    if (g_cur.voice_language != g_init.voice_language) send_int("VoiceLanguage", g_init.voice_language);
    if (g_cur.fit_battle != g_init.fit_battle) send_int("FitBattle", g_init.fit_battle);

    unsigned changed = (unsigned)(g_cur.support_mask ^ g_init.support_mask);
    if (changed & 1) send_int("Shoulder", (g_init.support_mask & 1) ? 1 : 0);
    if (changed & 2) send_int("Stomach", (g_init.support_mask & 2) ? 1 : 0);
    if (changed & 4) send_int("Waist", (g_init.support_mask & 4) ? 1 : 0);
    if (changed & 8) send_int("Knee", (g_init.support_mask & 8) ? 1 : 0);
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

    ImGui::TextColored(ImVec4(0.35f, 0.86f, 0.96f, 1), "Ring Fit Adventure - Personal Menu");
    ImGui::SameLine();
    ImGui::TextDisabled("(host-rendered, replaces ToolMenu.htdocs)");
    ImGui::TextDisabled("Changes are sent to the game as you edit them. "
                        "\"Save & Close\" keeps them; \"Discard & Close\" restores the values "
                        "the menu opened with.");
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
        if (ImGui::CollapsingHeader("Sound", ImGuiTreeNodeFlags_DefaultOpen)) {
            slider("BGM volume", &g_cur.bgm, 0, 100, "BgmVolume");
            slider("Voice volume", &g_cur.voice, 0, 100, "VoiceVolume");
            slider("Sound effects volume", &g_cur.se, 0, 100, "SeVolume");
        }

        if (ImGui::CollapsingHeader("Controllers", ImGuiTreeNodeFlags_DefaultOpen)) {
            int vib_hi = ImMax(3, ImMax(g_cur.ring_vib, g_cur.leg_vib));
            slider("Ring-Con vibration", &g_cur.ring_vib, 0, vib_hi, "RingVibrationLevel");
            slider("Leg strap vibration", &g_cur.leg_vib, 0, vib_hi, "LegVibrationLevel");
            toggle("Leg strap mode", &g_cur.leg_mode, "LegModeChange");
        }

        if (ImGui::CollapsingHeader("Profile and exercise", ImGuiTreeNodeFlags_DefaultOpen)) {
            // 运动强度：游戏/存档是 0 基（0..29），原版个人菜单显示 +1 后的 1..30。
            // 用户存档显示 2 时 URL data[3] 是 1。界面显示 1 基，回传仍用 0 基，
            // 因为游戏的 SetExerciseLoad 处理函数把消息里的数值直接存进存档字段。
            int load_ui = g_cur.exercise_load + 1;
            if (ImGui::SliderInt("Exercise load", &load_ui, 1, 30)) {
                g_cur.exercise_load = load_ui - 1;
                send_int("SetExerciseLoad", g_cur.exercise_load);
            }
            int age_hi = ImMax(120, g_cur.age);
            if (ImGui::SliderInt("Age (0 = not set)", &g_cur.age, 0, age_hi))
                send_int("Age", g_cur.age);
            const char *unit = g_cur.weight_unit == 1 ? "lb" : g_cur.weight_unit == 2 ? "unit" : "kg";
            int weight = weight_of(g_cur);
            int weight_hi = g_cur.weight_unit == 1 ? 440 : 220;
            weight_hi = ImMax(weight_hi, weight);
            char label[64];
            snprintf(label, sizeof label, "Weight (%s)", unit);
            // 游戏用两条独立的 setter 更新公制/英制字段；原版网页只发一个数值，
            // 游戏会根据当前单位选择对应字段，所以这里也只需要发一个 Weight 命令。
            if (ImGui::SliderInt(label, &weight, 1, weight_hi)) {
                if (g_cur.weight_unit)
                    g_cur.weight_b = weight;
                else
                    g_cur.weight_a = weight;
                send_int("Weight", weight);
            }
            if (ImGui::Combo("Fit Battle", &g_cur.fit_battle, "Off\0Mode 1\0Mode 2\0"))
                send_int("FitBattle", g_cur.fit_battle);
        }

        if (ImGui::CollapsingHeader("Voice", ImGuiTreeNodeFlags_DefaultOpen)) {
            toggle("Voice guidance", &g_cur.voice_on, "VoiceMode");
            if (g_cur.voice_lang_count > 0 || g_cur.voice_language > 0) {
                // 原版 URL 的 [35] 是“可选语音语言状态”：0 表示没有可选语言，
                // 1/2/3 表示可用数量。不要把它当成上界开放，否则会多给出一档
                // 可能越界的索引；同时保证当前的存档值仍在滑条范围内。
                int hi = ImMax(g_cur.voice_language,
                               g_cur.voice_lang_count > 0 ? g_cur.voice_lang_count - 1 : 0);
                if (ImGui::SliderInt("Voice language index", &g_cur.voice_language, 0, hi,
                                     "Index %d"))
                    send_int("VoiceLanguage", g_cur.voice_language);
                ImGui::TextDisabled("The game reports voice-language state %d.",
                                    g_cur.voice_lang_count);
            }
        }

        if (ImGui::CollapsingHeader("Support (avoid strain)", ImGuiTreeNodeFlags_DefaultOpen)) {
            support_toggle("Shoulder support", 1, "Shoulder");
            support_toggle("Stomach support", 2, "Stomach");
            support_toggle("Waist support", 4, "Waist");
            support_toggle("Knee support", 8, "Knee");
        }

        if (ImGui::CollapsingHeader("Read-only values")) {
            ImGui::TextDisabled("OutGame=%d  language=%d  HighSettingSlider=%d  data.valid=%d",
                                g_cur.outgame, g_cur.language, g_cur.high_setting, g_cur.valid);
            ImGui::TextDisabled("Ring Fit Adventure 1.2.0 - the original menu is an offline web page; "
                                "this page mirrors the settings it edits.");
        }
        ImGui::EndDisabled();
    }
    ImGui::EndChild();

    ImGui::Separator();
    if (g_done) {
        ImGui::TextDisabled("Waiting for the game to close the menu...");
    } else {
        float bw = 190.0f * scale;
        if (ImGui::Button("Save & Close", ImVec2(bw, 0))) {
            g_done = true;
            rfa_web_finish(1);   // 原版 case 1 = 关闭菜单/继续冒险
        }
        ImGui::SameLine();
        if (ImGui::Button("Discard & Close", ImVec2(bw, 0))) {
            restore_changed();
            g_done = true;
            rfa_web_finish(1);
        }
        ImGui::SameLine();
        ImGui::TextDisabled("Use the gamepad to select a button");
        // 不把 B / Esc 直接映射成“不保存关闭”：ImGui 自己用它们取消下拉框/导航，
        // 同一帧的按键状态会同时触发这里，导致误关整个菜单。底部两个按钮已经
        // 可以用 D-pad + A 完整操作。
    }
    ImGui::End();
}
