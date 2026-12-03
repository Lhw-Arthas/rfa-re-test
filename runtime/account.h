// 《健身环大冒险》多用户账号系统：持久化存储 + 宿主 ImGui 账号面板 + nn::account HLE 的公共接口。
//
// 设计要点（对应 profile 目录）：
//   profile/users.json          全部本地用户的元数据（Uid、用户名、头像配置、最后活跃用户）
//   profile/avatars/<uid>.png   每个用户的头像（预设头像在创建/修改时也会生成一张 PNG）
//   profile/account.uid         当前活跃用户的 16 字节二进制 Uid（兼容旧运行时与存档目录映射）
//   profile/save/<uid>/         该用户的游戏存档（沿用原有目录命名，Uid 的高 64 位在前）
//
// 这个头文件只声明 C 接口，account.c（存储）与 ui/account_ui.cpp（面板）分别实现，
// 两边都不直接依赖对方的数据结构，避免 C 文件为了 UI 去包含 C++ / ImGui 头。
#pragma once
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Switch 一个账号最多 8 个用户；游戏自己的用户选择界面也按 8 个槽位准备。
#define ACCOUNT_MAX_USERS 8
// nn::account::Nickname 是 33 字节缓冲区：32 字节 UTF-8 + NUL。这里也按同样的上限存储，
// 保证 GetNickname 永远不需要二次截断。
#define ACCOUNT_NAME_BYTES 32
#define ACCOUNT_NAME_CAP (ACCOUNT_NAME_BYTES + 1)
// 预设头像数量（纯色 + 白色健身环图标）。
#define ACCOUNT_PRESET_COUNT 8

// 账号面板“保存头像”的三种模式：保持原头像 / 换成预设 / 换成导入图片。
enum { ACCOUNT_AVATAR_KEEP = 0, ACCOUNT_AVATAR_PRESET = 1, ACCOUNT_AVATAR_IMAGE = 2 };

typedef struct AccountUser {
    uint64_t lo, hi;                  // nn::account::Uid 的两个 64 位半部（与 account.uid 一致）
    char name[ACCOUNT_NAME_CAP];      // UTF-8 用户名，最多 32 字节
    int preset;                       // 0..ACCOUNT_PRESET_COUNT-1，自定义图片时作为回退样式
    int custom;                       // 1 = avatars/<uid>.png 来自用户导入；0 = 由预设生成
    int open_count;                   // 游戏内 OpenUser 打开的句柄数（删除用户时保护）
} AccountUser;

// ---- 存储生命周期 ---------------------------------------------------------
// fs_host.c 的 --probe-fs 会切换 profile；必须在第一次存储访问前调用。
void account_store_set_profile(const char *dir);
// main.c 在正常交互启动时调用；--boot / --probe-* / --seconds 不调用。
// 非交互运行时若没有任何用户，会自动创建一个默认用户，避免无窗口模式卡住。
void account_store_set_interactive(int on);
int account_store_interactive(void);

// 读取 users.json（不存在时尝试旧 account.uid / save/<uid> 迁移）；返回用户数。
int account_store_init(void);
// 阻塞直到至少存在一个用户。首次无用户启动时，账号面板在 Present 线程创建用户后
// 通过同一个条件变量唤醒这里。调用方不能持有 account_lock 之外的运行时代码锁。
void account_store_wait_first_user(void);

// ---- 查询 ----------------------------------------------------------------
int account_store_count(void);
int account_store_list(AccountUser *out, int max);          // 拷贝最多 max 个用户，返回实际写入数
int account_store_find(const uint64_t uid[2], AccountUser *out);   // 1 = 找到
int account_store_active(uint64_t uid[2]);                  // 1 = 存在活跃用户
int account_store_is_user(const uint64_t uid[2]);
int account_store_is_open(const uint64_t uid[2]);
int account_store_note_open(const uint64_t uid[2], int delta);   // HLE OpenUser/CloseUser 记账
int account_store_save_exists(const uint64_t uid[2]);       // save/<uid> 目录是否存在

// ---- 修改 ----------------------------------------------------------------
int account_store_set_active(const uint64_t uid[2]);        // 写 users.json 的 last_user 与 account.uid
int account_store_create(const char *name, int preset, const uint8_t *rgba, int w, int h, uint64_t out_uid[2]);
int account_store_update(const uint64_t uid[2], const char *name, int preset, int avatar_mode,
                         const uint8_t *rgba, int w, int h);
int account_store_delete(const uint64_t uid[2], int delete_save);

// ---- 头像 ----------------------------------------------------------------
int account_store_avatar_path(const uint64_t uid[2], char *out, size_t cap);
// 解码 avatars/<uid>.png；文件不存在或解码失败时按 preset 现场生成。返回的 RGBA 由调用方 free。
int account_store_avatar_rgba(const uint64_t uid[2], uint8_t **pixels, int *w, int *h);
// 把头像转成 JPEG（nn::account::LoadProfileImage 需要 JPEG）。结果由调用方 free。
int account_store_avatar_jpeg(const uint64_t uid[2], uint8_t **out, size_t *size);
// 把任意尺寸的 RGBA 中心裁切并缩放到 256x256；结果由调用方 free。
int account_image_square_rgba(const uint8_t *src, int sw, int sh, uint8_t **out, int *out_w, int *out_h);
// 预设头像的显示色（RGBA 0..1），面板与存储共用。
void account_store_preset_color(int preset, float rgba[4]);

// ---- 版本号（面板纹理 / 字体图集刷新用） ---------------------------------
unsigned account_store_version(void);        // 任意元数据或头像变化
unsigned account_store_avatar_version(void); // 头像或用户名变化
unsigned account_store_font_version(void);   // 用户名变化

// 把所有用户名拼成一段文本（空格分隔），供 ImGui 字体图集合并 CJK 字形。
void account_store_font_text(char *out, size_t cap);
int account_store_uid_text(const uint64_t uid[2], char *out, size_t cap);   // 32 个十六进制字符
int account_store_uid_from_text(const char *text, uint64_t out[2]);         // 解析 32 个十六进制字符

// ---- 账号面板（ui/account_ui.cpp） ---------------------------------------
// 首次启动没有用户时由 load_uid() 调用：强制打开独立的账号面板并进入创建视图。
void account_ui_require_creation(void);
// 游戏内“新建用户”（_ZN2nn7account15ShowUserCreatorEv）使用：打开创建视图并阻塞
// 调用线程，直到用户创建成功（1）或取消（0）。界面仍由 Present 线程绘制。
int account_ui_show_creator(void);
int account_ui_active(void);
int account_ui_blocking(void);
void account_ui_open(void);    // F1 设置菜单的“账号管理”按钮
void account_ui_close(void);
// 用户名可能包含 CJK；menu.cpp 用这两个函数把用户名字形合并进 ImGui 字体图集。
int account_ui_font_revision(void);
const char *account_ui_font_names(void);

#ifdef __cplusplus
}
#endif
