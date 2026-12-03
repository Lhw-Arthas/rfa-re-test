// Adapted from MacNativeGames games/totk/runtime/services.c (lines 208-302), applet_host.c, account.c, time_host.c and
// shared_font.c @ b75be8cf (MIT, Copyright (c) 2026 MacNativeGames contributors).
// System service overrides: nn::oe, applet, am, prepo, nfp, err, aoc, pctl, diag,
// account, time and pl, and the six observers. Nothing here talks to a Horizon service; each call is answered by the
// host. Stub rule: queries and initialisation succeed with neutral values, data paths stop with a named fatal.
//
// Environment:
//   XC3_LANG=<Switch language code>   the game's language as given ("ja", "en-GB", "zh-Hant", ...)
//   XC3_LOCALE=<BCP 47 tag>           else the language for this locale ("pt-BR"), else the Windows user locale;
//                                      a language the game does not ship becomes en-US
//   XC3_OPERATION_MODE=docked|handheld   operation and performance mode reported to the game (default docked)
//   XC3_ASSUME_FOCUS=1                GetCurrentFocusState always reports in focus, whatever the window says; the
//                                      window opens without taking focus (gfx_window_win.c), for scripted runs
//   XC3_SHARED_FONTS=<dir>            nn::pl shared-fonts directory (the installer's fonts/ is its sibling), default
//                                      <romfs>/../../firmware/shared-fonts
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

#include "account.h"
#include "cfg.h"
#include "fs.h"
#include "host.h"
#include "ipc.h"
#include "ov.h"
#include "platform/platform.h"

#define NFP_R_DEVICE_NOT_FOUND 0x8073u     // nfp: no NFC reader on the host
#define ACCOUNT_R_INVALID 0x7c67u          // MacNativeGames' result for an unknown user handle or uid
#define TIME_R_INVALID 0x74u
#define TIME_R_SOURCE_MISMATCH 0x18074u

static void need(int ok, const char *what) {
    if (!ok) rt_fatal("%s", what);
}

static const char *caller(Cpu *c, char *buf, int n) { return ldr_describe(c->x[30] - 4, buf, n); }

// ==== nn::oe (services.c)
// XC3_OPERATION_MODE, read once: 1 handheld (OperationMode 0, PerformanceMode Normal 0), 0 docked (1, Boost 1).
int ov_handheld(void) {
    static volatile int32_t v = -1;
    int32_t h = v;
    if (h < 0) {
        const char *e = cfg_value("XC3_OPERATION_MODE");
        if (!strcmp(e, "docked")) h = 0;
        else if (!strcmp(e, "handheld")) h = 1;
        else rt_fatal("XC3_OPERATION_MODE must be docked or handheld, not '%s'", e);
        if (plat_cas32(&v, h, -1) == -1)
            rt_log("oe: operation mode reported to the game: %s", h ? "handheld (performance normal)"
                                                                  : "docked (performance boost)");
    }
    return (int)h;
}

// The Switch language for a BCP 47 tag; en-US for a language the game does not ship.
static const char *switch_language(const char *tag) {
    char lang[8] = "", region[4] = "", script[8] = "";
    size_t n = strcspn(tag, "-_");
    if (n < sizeof lang)
        for (size_t i = 0; i < n; i++) lang[i] = (char)tolower((unsigned char)tag[i]);
    for (const char *p = tag + n; *p;) {
        p += strspn(p, "-_");
        size_t k = strcspn(p, "-_");
        if (k == 2 && isalpha((unsigned char)p[0]) && isalpha((unsigned char)p[1])) {
            region[0] = (char)toupper((unsigned char)p[0]);
            region[1] = (char)toupper((unsigned char)p[1]);
        } else if (k == 3 && isdigit((unsigned char)p[0])) {
            memcpy(region, p, 3);   // UN M.49 area, e.g. es-419
        } else if (k == 4 && !*script) {
            for (size_t i = 0; i < 4; i++) script[i] = (char)(i ? tolower((unsigned char)p[i]) : toupper((unsigned char)p[i]));
        }
        p += k;
    }
    if (!strcmp(lang, "ja") || !strcmp(lang, "de") || !strcmp(lang, "it") || !strcmp(lang, "nl") ||
        !strcmp(lang, "ru") || !strcmp(lang, "ko") || !strcmp(lang, "pt"))
        return !strcmp(lang, "ja") ? "ja" : !strcmp(lang, "de") ? "de" : !strcmp(lang, "it") ? "it"
             : !strcmp(lang, "nl") ? "nl" : !strcmp(lang, "ru") ? "ru" : !strcmp(lang, "ko") ? "ko"
             : !strcmp(region, "BR") ? "pt-BR" : "pt";
    if (!strcmp(lang, "fr")) return !strcmp(region, "CA") ? "fr-CA" : "fr";
    if (!strcmp(lang, "es")) return *region && strcmp(region, "ES") ? "es-419" : "es";
    if (!strcmp(lang, "zh"))
        return !strcmp(script, "Hant") || !strcmp(region, "TW") || !strcmp(region, "HK") || !strcmp(region, "MO")
                   ? "zh-Hant" : "zh-Hans";
    if (!strcmp(lang, "en"))
        return !strcmp(region, "GB") || !strcmp(region, "IE") || !strcmp(region, "AU") || !strcmp(region, "NZ")
                   ? "en-GB" : "en-US";
    return "en-US";
}

// The game's language as a Switch language code (XC3_LANG, else XC3_LOCALE, else the Windows user locale).
const char *ov_language(void) {
    static const char *const codes[] = {"ja", "en-US", "fr", "de", "it", "es", "zh-CN", "ko", "nl", "pt", "ru",
                                        "zh-TW", "en-GB", "fr-CA", "es-419", "zh-Hans", "zh-Hant", "pt-BR"};
    const char *code = cfg_get("XC3_LANG");   // no fixed default: XC3_LOCALE or the Windows user locale decides when unset
    if (code && *code) {
        for (size_t i = 0; i < sizeof codes / sizeof *codes; i++)
            if (!strcmp(code, codes[i])) return codes[i];
        rt_fatal("XC3_LANG '%s' is not a Switch language code", code);
    }
    const char *tag = cfg_get("XC3_LOCALE");
    char sys[85] = "en-US";
    if (!tag || !*tag) {
        if (*plat_user_locale()) snprintf(sys, sizeof sys, "%s", plat_user_locale());
        tag = sys;
    }
    return switch_language(tag);
}

// ---- language packs
const char *ov_language_pack(const char *code, char *out, size_t cap) {
    if (!code || !*code || strchr(code, '/') || strchr(code, '\\') || strstr(code, "..")) return NULL;
    char exe[2048];
    if (!plat_exe_path(exe, sizeof exe)) return NULL;
    char *sep = plat_last_sep(exe);
    if (sep) sep[1] = 0;
    else exe[0] = 0;
    if (snprintf(out, cap, "%slanguages/%s", exe, code) >= (int)cap) return NULL;
    return plat_dir_exists(out) ? out : NULL;
}

// The bdat language folders of the shipped languages and their Switch codes.
static const struct { const char *folder, *code; } bdat_langs[] = {
    {"gb", "en-GB"}, {"jp", "ja"}, {"fr", "fr"}, {"ge", "de"}, {"it", "it"}, {"sp", "es"}, {"kr", "ko"},
    {"cn", "zh-Hans"}, {"tw", "zh-Hant"},
};

typedef struct { char found[16]; int depth; } PackScan;

static int pack_entry(const char *name, int kind, uint64_t size, void *ctx);

// Looks for <dir>/.../romfs/bdat/<folder>: the shipped language whose text the pack replaces.
static void pack_scan(const char *dir, PackScan *s) {
    plat_fs_list(dir, pack_entry, &(struct { const char *dir; PackScan *s; }){dir, s});
}

static int pack_entry(const char *name, int kind, uint64_t size, void *ctx) {
    (void)size;
    struct { const char *dir; PackScan *s; } *c = ctx;
    if (kind != PLAT_FS_DIR || *c->s->found) return 1;
    char path[2400];
    if (snprintf(path, sizeof path, "%s/%s", c->dir, name) >= (int)sizeof path) return 1;
    if (!strcasecmp(name, "romfs")) {
        for (size_t i = 0; i < sizeof bdat_langs / sizeof *bdat_langs && !*c->s->found; i++) {
            char b[2500];
            snprintf(b, sizeof b, "%s/bdat/%s", path, bdat_langs[i].folder);
            if (plat_dir_exists(b)) snprintf(c->s->found, sizeof c->s->found, "%s", bdat_langs[i].code);
        }
    } else if (c->s->depth < 4 && strcasecmp(name, "exefs") && strcasecmp(name, "skyline")) {
        c->s->depth++;
        pack_scan(path, c->s);
        c->s->depth--;
    }
    return 1;
}

// The shipped language a pack for code stands in for, or NULL without a pack. Read once: the language takes a restart.
static const char *pack_base(const char *code) {
    static char code_seen[16], base[16];
    static int done;
    if (done && !strcmp(code_seen, code)) return *base ? base : NULL;
    char dir[2100];
    snprintf(code_seen, sizeof code_seen, "%s", code);
    base[0] = 0;
    done = 1;
    if (!ov_language_pack(code, dir, sizeof dir)) return NULL;
    PackScan s = {"", 0};
    pack_scan(dir, &s);
    snprintf(base, sizeof base, "%s", *s.found ? s.found : "en-GB");
    rt_log("oe: language pack %s (%s): the game runs in %s, whose text the pack replaces", code, dir, base);
    return base;
}

// The console's pick among the languages the game declares in its NACP: XC3 ships en-GB, ja, fr, de, es, it, ko, zh-Hant
// and zh-Hans (SupportedLanguageFlag 0x70de). Its file names carry the result (menu/font/bf3_gb.wisty), so a language
// without data ends in a null font at the first text.
static const char *game_language(const char *code) {
    const char *pack = pack_base(code);
    if (pack) return pack;
    static const char *const shipped[] = {"ja", "fr", "de", "it", "es", "ko", "en-GB", "zh-Hans", "zh-Hant"};
    static const struct { const char *from, *to; } near[] = {{"fr-CA", "fr"}, {"es-419", "es"}, {"zh-CN", "zh-Hans"},
                                                             {"zh-TW", "zh-Hant"}, {"pt-BR", "es"}, {"pt", "es"}};
    for (size_t i = 0; i < sizeof shipped / sizeof *shipped; i++)
        if (!strcmp(code, shipped[i])) return code;
    for (size_t i = 0; i < sizeof near / sizeof *near; i++)
        if (!strcmp(code, near[i].from)) return near[i].to;
    return "en-GB";
}

// LanguageCode GetDesiredLanguage(): char[8] in x0
static void ov_desired_language(Cpu *c) {
    const char *code = game_language(ov_language());
    uint64_t v = 0;
    memcpy(&v, code, strlen(code));
    ret_x(c, v);
}

static void ov_oe_initialize(Cpu *c) { (void)c; rt_log("oe: application environment: a local host process"); }

// void SetPerformanceConfiguration(PerformanceMode mode, int config)
static void ov_performance_config(Cpu *c) {
    int64_t mode = (int32_t)arg_x(c, 0);
    if (mode < 0 || mode > 1) rt_fatal("nn::oe::SetPerformanceConfiguration: invalid mode %lld", (long long)mode);
    rt_log("oe: performance request mode %lld configuration %#x: the host OS schedules the CPU", (long long)mode,
           (uint32_t)arg_x(c, 1));
}

// void SetCpuBoostMode(CpuBoostMode mode)
static void ov_cpu_boost(Cpu *c) {
    int64_t mode = (int32_t)arg_x(c, 0);
    if (mode < 0 || mode > 2) rt_fatal("nn::oe::SetCpuBoostMode: unknown mode %lld", (long long)mode);
}

static void ov_operation_mode(Cpu *c) { ret_x(c, ov_handheld() ? 0 : 1); }
static void ov_performance_mode(Cpu *c) { ret_x(c, ov_handheld() ? 0 : 1); }

// void SetFocusHandlingMode(FocusHandlingMode mode): the nnMain checkpoint of --boot
static volatile int32_t focus_mode;
static void ov_focus_mode(Cpu *c) {
    int64_t mode = (int32_t)arg_x(c, 0);
    if (mode < 0 || mode > 3) rt_fatal("nn::oe::SetFocusHandlingMode: unknown mode %lld", (long long)mode);
    plat_xchg32(&focus_mode, (int32_t)mode);
    if (rt_config()->boot) {
        rt_boot_event("checkpoint", c, "SetFocusHandlingMode");
    } else {
        char lr[96];
        rt_log("oe: focus handling mode %lld from %s", (long long)mode, caller(c, lr, sizeof lr));
    }
}

// FocusState GetCurrentFocusState(): 1 in focus, 2 out of focus (nn::oe::FocusState). In focus until the window
// reports otherwise through oe_set_focus; XC3_ASSUME_FOCUS=1 (unattended runs) pins it to 1. The caller of
// oe_set_focus also pushes OE_MSG_FOCUS_STATE_CHANGED.
static volatile int32_t focus_state = 1;
static int assume_focus(void) {
    static volatile int32_t v = -1;
    int32_t a = v;
    if (a < 0) {
        const char *e = cfg_get("XC3_ASSUME_FOCUS");
        a = e && atoi(e) ? 1 : 0;
        plat_xchg32(&v, a);
    }
    return (int)a;
}
void oe_set_focus(int in_focus) { plat_xchg32(&focus_state, in_focus || assume_focus() ? 1 : 2); }
static void ov_focus_state(Cpu *c) { ret_x(c, (uint64_t)focus_state); }

static volatile int32_t notify_resume, notify_operation, notify_performance;
static void ov_resume_enabled(Cpu *c) { plat_xchg32(&notify_resume, (int32_t)(arg_x(c, 0) & 0xff)); }
static void ov_operation_enabled(Cpu *c) { plat_xchg32(&notify_operation, (int32_t)(arg_x(c, 0) & 0xff)); }
static void ov_performance_enabled(Cpu *c) { plat_xchg32(&notify_performance, (int32_t)(arg_x(c, 0) & 0xff)); }

// ==== nn::oe, applet, am, prepo, nfp, err (applet_host.c)
static PlatMutex lock = PLAT_MUTEX_INIT;
static PlatCond message_cv = PLAT_COND_INIT;
static uint32_t messages[32];
static unsigned head, tail;
static float balance[2] = {1.0f, 1.0f};
static uint64_t start_ticks;
__attribute__((constructor)) static void started(void) { start_ticks = rt_ticks(); }

void oe_push_message(uint32_t message) {
    plat_mutex_lock(&lock);
    if (tail - head < 32) {
        messages[tail++ % 32] = message;
        plat_cond_broadcast(&message_cv);
    }
    plat_mutex_unlock(&lock);
}

// void GetExpectedVolumeBalance(float *left, float *right)
static void ov_get_balance(Cpu *c) {
    float *l = arg_p(c, 0), *r = arg_p(c, 1);
    plat_mutex_lock_shared(&lock);
    if (l) *l = balance[0];
    if (r) *r = balance[1];
    plat_mutex_unlock_shared(&lock);
}

// void SetExpectedVolumeBalance(float left, float right)
static void ov_set_balance(Cpu *c) {
    float l = arg_s(c, 0), r = arg_s(c, 1);
    if (!(l >= 0 && l <= 1 && r >= 0 && r <= 1))
        rt_fatal("nn::oe::SetExpectedVolumeBalance: balance %g/%g out of range", (double)l, (double)r);
    plat_mutex_lock(&lock);
    balance[0] = l;
    balance[1] = r;
    plat_mutex_unlock(&lock);
}

// TimeSpan GetProgramTotalActiveTime(): nanoseconds since the process started (19.2 MHz ticks * 625 / 12)
static void ov_active_time(Cpu *c) {
    ret_x(c, (uint64_t)((unsigned __int128)(rt_ticks() - start_ticks) * 625 / 12));
}

// void SetUserInactivityDetectionTimeExtended[Unsafe](bool): the host never puts the console to sleep
static void ov_inactivity_extended(Cpu *c) { (void)c; }

// void FinishStartupLogo(): no system logo is drawn on the host
static void ov_finish_logo(Cpu *c) { (void)c; rt_log("oe: the game finished its startup logo"); }

// bool TryPopLaunchParameter(size_t *size, void *buffer, size_t capacity): launched directly, no parameter
static void ov_launch_parameter(Cpu *c) {
    uint64_t *size = arg_p(c, 0);
    if (size) *size = 0;
    ret_x(c, 0);
}

// bool TryPopNotificationMessage(Message *out)
static void ov_try_pop(Cpu *c) {
    uint32_t *out = arg_p(c, 0);
    plat_mutex_lock(&lock);
    int ok = head != tail;
    if (ok) {
        uint32_t m = messages[head++ % 32];
        if (out) *out = m;
    }
    plat_mutex_unlock(&lock);
    ret_x(c, (uint64_t)ok);
}

// Message PopNotificationMessage(): blocks like a Horizon wait, so the thread gives its virtual core up meanwhile
static void ov_pop(Cpu *c) {
    int away = kern_core_away();
    plat_mutex_lock(&lock);
    while (head == tail) plat_cond_wait(&message_cv, &lock);
    uint32_t m = messages[head++ % 32];
    plat_mutex_unlock(&lock);
    kern_core_back(&away);
    ret_x(c, m);
}

// int applet::GetPreviousProgramIndex(): started directly, not from an ExecuteProgram chain
static void ov_previous_program(Cpu *c) { ret_x(c, (uint64_t)(int64_t)-1); }
// AppletResourceUserId applet:: / am::GetAppletResourceUserId(): one application, one stable non-zero id
static void ov_aruid(Cpu *c) { ret_x(c, 1); }

// nn::prepo: play reports stay local (no Nintendo servers)
static volatile int64_t reports;
static void ov_report_save(Cpu *c) {   // Result PlayReport::Save() and Save(const account::Uid &)
    int64_t n = plat_inc64(&reports);
    if (n % 100 == 1) rt_log("prepo: play report kept local (not sent), %lld so far", (long long)n);
    ret_x(c, 0);
}
static void ov_result_ok(Cpu *c) { ret_x(c, 0); }   // RequestImmediateTransmission, AddInternetConnectionStatus, AddSessionId

// nn::nfp: no NFC reader
static volatile int32_t nfp_state;
static void ov_nfp_initialize(Cpu *c) { plat_xchg32(&nfp_state, 1); ret_x(c, 0); }
static void ov_nfp_finalize(Cpu *c) { plat_xchg32(&nfp_state, 0); ret_x(c, 0); }
static void ov_nfp_state(Cpu *c) { ret_x(c, (uint64_t)nfp_state); }
// Result ListDevices(DeviceHandle *out, int *count, int max)
static void ov_nfp_list(Cpu *c) {
    int32_t *count = arg_p(c, 1);
    if (count) *count = 0;
    ret_x(c, NFP_R_DEVICE_NOT_FOUND);
}
// Result AttachAvailabilityChangeEvent(os::SystemEventType *event)
static void ov_nfp_availability(Cpu *c) {
    uint64_t ev = arg_x(c, 0);
    if (!ev) rt_fatal("nn::nfp::AttachAvailabilityChangeEvent: null event");
    kern_bind_system_event(c, ev, 0);
    ret_x(c, 0);
}
static void ov_nfp_no_device(Cpu *c) { ret_x(c, NFP_R_DEVICE_NOT_FOUND); }
static void ov_nfp_device_state(Cpu *c) { ret_x(c, 0); }   // DeviceState GetDeviceState(const DeviceHandle &): none

// void err::ShowError(Result): the game's error dialog, logged
static void ov_show_error(Cpu *c) {
    uint32_t r = (uint32_t)arg_x(c, 0);
    char lr[96];
    rt_log("err: game error dialog %04u-%04u (result %#x) from %s", 2000 + (r & 0x1ff), (r >> 9) & 0x1fff, r,
           caller(c, lr, sizeof lr));
}

// ==== SDK-internal initialisation (services.c)
static void ov_diag_startup(Cpu *c) { (void)c; rt_log("diag: host diagnostics"); }
static void ov_aoc_initialize(Cpu *c) { (void)c; rt_log("aoc: %d add-on content present", fs_aoc_list(NULL, 0, 0)); }
// The add-on content installed beside the RomFS (fs_host.c fs_aoc_list); XC3 1.4.3 and XC3 list it.
// int ListAddOnContent(AddOnContentIndex *out, int offset, int count)
static void ov_aoc_list(Cpu *c) {
    int offset = (int)arg_x(c, 1), count = (int)arg_x(c, 2);
    if (offset < 0 || count < 0) rt_fatal("aoc: ListAddOnContent range %d+%d", offset, count);
    ret_x(c, (uint64_t)fs_aoc_list(arg_p(c, 0), offset, count));
}
static void ov_err_context(Cpu *c) { (void)c; rt_log("err: error contexts stay local"); }
static void ov_pctl_initialize(Cpu *c) { (void)c; rt_log("pctl: no parental controls"); }
static void ov_abort_observer(Cpu *c) { (void)c; rt_log("diag: the host crash reporter observes aborts"); }

// ==== observers (services.c): log, then the guest definition
static void observe(Cpu *c, const char *name) {
    rt_log("ENTER %s", name);
    rt_original(c);
    rt_log("RETURN %s", name);
}
static void obs_os_initialize(Cpu *c) { observe(c, "nnosInitialize"); }
static void obs_sdk_initialize(Cpu *c) { observe(c, "nninitInitializeSdkModule"); }
static void obs_startup(Cpu *c) { observe(c, "nninitStartup"); }
static void obs_main(Cpu *c) { observe(c, "nnMain"); }

// Result os::AllocateAddressRegion(uintptr_t *out, size_t size)
static void obs_address_region(Cpu *c) {
    uint64_t *out = arg_p(c, 0), size = arg_x(c, 1);
    uint32_t r = (uint32_t)rt_original(c);
    if (rt_trace & RT_TRACE_HOSTCALL)   // 20,000 lines a session otherwise, each a write on a game thread
        rt_log("AllocateAddressRegion size %#llx result %#x address %#llx", (unsigned long long)size, r,
           (unsigned long long)(r || !out ? 0 : *out));
}

// Result os::AllocateMemoryPages(uintptr_t address, size_t size)
static void obs_memory_pages(Cpu *c) {
    uint64_t a = arg_x(c, 0), size = arg_x(c, 1);
    uint32_t r = (uint32_t)rt_original(c);
    if (rt_trace & RT_TRACE_HOSTCALL)
        rt_log("AllocateMemoryPages address %#llx size %#llx result %#x", (unsigned long long)a, (unsigned long long)size, r);
}

// ==== nn::account：多用户账号（持久化在 runtime/account.c，界面在 ui/account_ui.cpp）
//
// 旧的运行时只有一个写死在 <profile>/account.uid 的用户。现在：
//   - users.json 列出全部用户，account.uid 仍同步写入“最后活跃用户”，兼容存档目录与旧逻辑；
//   - 每个 OpenUser 句柄记住自己的 Uid，GetUserId/CloseUser 不再假定只有一个用户；
//   - 游戏内选择不同用户后，OpenUser 立刻把该 Uid 设为活跃用户，fs_host.c 的 MountSaveData
//     按这个 Uid 动态挂载 profile/save/<uid>；
//   - 首次启动没有任何用户时，load_uid 会阻塞并打开独立的账号创建面板。
typedef struct { uint64_t lo, hi; } Uid;
typedef struct { Uid uid; uint64_t token; } UserHandle;
typedef struct { uint64_t token; Uid uid; } OpenAccount;
static PlatMutex account_lock = PLAT_MUTEX_INIT;
static Uid local;                       // 最近一次同步的活跃用户（保存目录命名用）
static OpenAccount opens[64];
static uint64_t next_token = 1;

static void refresh_local_locked(void) {
    uint64_t a[2];
    if (account_store_active(a)) {
        local.lo = a[0];
        local.hi = a[1];
    }
}

// Holding account_lock. 第一次调用会加载 users.json；没有用户且是交互启动时，
// 打开账号面板并释放锁等待面板创建用户。
static void load_uid(void) {
    if (local.lo || local.hi) return;
    account_store_init();
    if (account_store_count() == 0 && account_store_interactive()) {
        account_ui_require_creation();
        plat_mutex_unlock(&account_lock);
        account_store_wait_first_user();
        plat_mutex_lock(&account_lock);
    }
    refresh_local_locked();
    if (!local.lo && !local.hi)
        rt_fatal("account: no local user could be created; the game cannot start");
}

// host.h: the save directory of fs_host.c is named after this Uid.
void account_uid(uint64_t out[2]) {
    plat_mutex_lock(&account_lock);
    load_uid();
    refresh_local_locked();   // 面板/HLE 可能刚切换过活跃用户
    out[0] = local.lo;
    out[1] = local.hi;
    plat_mutex_unlock(&account_lock);
}

static int user_known(const Uid *u) {
    if (!u) return 0;
    uint64_t a[2] = {u->lo, u->hi};
    return account_store_is_user(a);
}

// Holding account_lock.
static int valid_handle_locked(const UserHandle *h) {
    if (!h || !user_known(&h->uid)) return 0;
    for (int i = 0; i < 64; i++)
        if (opens[i].token && opens[i].token == h->token) return 1;
    return 0;
}

// void Initialize()
static void ov_account_initialize(Cpu *c) {
    uint64_t uid[2];
    (void)c;
    account_uid(uid);
    // 《健身环大冒险》适配：确认本地存档账号已经生成。hi 在前、lo 在后，拼起来就是
    // 存档目录名使用的 128 位 Uid。现在这里还可能列出 users.json 里的多个用户。
    rt_log("[HLE_INFO] nn::account::Initialize: %d local user(s), active uid=%016llx%016llx (offline, persisted)",
           account_store_count(), (unsigned long long)uid[1], (unsigned long long)uid[0]);
}

// bool TryOpenPreselectedUser(UserHandle *out)
static void ov_open_user(Cpu *c) {
    UserHandle *out = arg_p(c, 0);
    // 《健身环大冒险》适配：输出指针判空。以前这里直接 rt_fatal，但玩家选择/账号切换
    // 流程里 SDK 或游戏有可能用 NULL 探测“是否有预选用户”；返回 false 让调用方走
    // “没有预选用户”的分支，比整局崩溃更安全。
    if (!out) {
        static volatile int32_t once;
        if (plat_xadd32(&once, 1) < 4)
            rt_log("[HLE_WARN] nn::account::TryOpenPreselectedUser: null UserHandle -> false");
        ret_x(c, 0);
        return;
    }
    plat_mutex_lock(&account_lock);
    load_uid();
    int ok = 0;
    uint64_t a[2];
    if (account_store_active(a))
        for (int i = 0; i < 64 && !ok; i++)
            if (!opens[i].token) {
                opens[i].token = next_token++;
                opens[i].uid = (Uid){a[0], a[1]};
                *out = (UserHandle){opens[i].uid, opens[i].token};
                ok = 1;
            }
    plat_mutex_unlock(&account_lock);
    // 《健身环大冒险》适配：UserHandle 不是内核句柄，而是 {Uid, token} 结构。这里打印 token 与 Uid，
    // 便于确认游戏拿到的是有效用户；若游戏随后崩溃且 x0 为 0，至少能排除“这里返回了 false/空用户”。
    if (ok) {
        account_store_note_open(a, 1);
        rt_log("[HLE_INFO] nn::account::TryOpenPreselectedUser -> true (uid=%016llx%016llx, token=%llu)",
               (unsigned long long)out->uid.hi, (unsigned long long)out->uid.lo,
               (unsigned long long)out->token);
    }
    ret_x(c, (uint64_t)ok);
}

// void CloseUser(const UserHandle &)
static void ov_close_user(Cpu *c) {
    const UserHandle *h = arg_p(c, 0);
    plat_mutex_lock(&account_lock);
    if (!valid_handle_locked(h)) rt_fatal("nn::account::CloseUser: not an open user handle");
    for (int i = 0; i < 64; i++)
        if (opens[i].token == h->token) opens[i].token = 0;
    Uid u = h->uid;
    plat_mutex_unlock(&account_lock);
    uint64_t a[2] = {u.lo, u.hi};
    account_store_note_open(a, -1);
}

// Result GetUserId(Uid *out, const UserHandle &)
static void ov_user_id(Cpu *c) {
    Uid *out = arg_p(c, 0);
    const UserHandle *h = arg_p(c, 1);
    plat_mutex_lock_shared(&account_lock);
    int ok = out && valid_handle_locked(h);
    if (ok) *out = h->uid;
    plat_mutex_unlock_shared(&account_lock);
    ret_x(c, ok ? 0 : ACCOUNT_R_INVALID);
}

// Result GetUserExistence(bool *out, const Uid &)
static void ov_user_existence(Cpu *c) {
    uint8_t *out = arg_p(c, 0);
    const Uid *u = arg_p(c, 1);
    if (!out || !u) { ret_x(c, ACCOUNT_R_INVALID); return; }
    *out = (uint8_t)user_known(u);
    ret_x(c, 0);
}

// ---- XC3: account calls XC3 never makes. The host has one local user and no network service account.
#define ACCOUNT_R_NSA_UNAVAILABLE 0x2307cu   // module 124 (account), description 280: no network service account

// Result OpenUser(UserHandle *out, const Uid &)：游戏内选择用户后打开对应句柄，
// 并把该用户设为“最后活跃”，后续 MountSaveData 会按这个 Uid 动态挂载存档目录。
static void ov_open_user_uid(Cpu *c) {
    UserHandle *out = arg_p(c, 0);
    const Uid *u = arg_p(c, 1);
    if (!out || !user_known(u)) { ret_x(c, ACCOUNT_R_INVALID); return; }
    uint64_t a[2] = {u->lo, u->hi};
    plat_mutex_lock(&account_lock);
    load_uid();
    int ok = 0;
    for (int i = 0; i < 64 && !ok; i++)
        if (!opens[i].token) {
            opens[i].token = next_token++;
            opens[i].uid = *u;
            *out = (UserHandle){*u, opens[i].token};
            local = *u;
            ok = 1;
        }
    plat_mutex_unlock(&account_lock);
    if (ok) {
        account_store_set_active(a);
        account_store_note_open(a, 1);
        rt_log("[HLE_INFO] nn::account::OpenUser -> true (uid=%016llx%016llx, token=%llu)",
               (unsigned long long)u->hi, (unsigned long long)u->lo, (unsigned long long)out->token);
    }
    ret_x(c, ok ? 0 : ACCOUNT_R_INVALID);
}

// 《健身环大冒险》适配：用户列表接口的公共实现。
//   ListAllUsers / ListOpenUsers / ListQualifiedUsers 的参数与语义完全一致：
//     Result f(int *out_count, Uid *out_uids, int max_uids)
//   现在列表来自 users.json（最多 ACCOUNT_MAX_USERS = 8 个本地用户）：
//     - out_uids && max_uids > 0：按 users.json 顺序写入 Uid，未用槽位清零。
//       Switch 一个账号最多保存 8 个用户，这里把 max 截到 8，防止调用方传入异常大的 max
//       时对 guest 内存越界写；
//     - *out_count 只在 out_count 非空时才写。玩家账号选择界面实际调用
//       ListQualifiedUsers 时传入了 x0 = NULL（崩溃日志），SDK 自带实现会在成功路径末尾
//       无条件 ST32 到 x0（gen/sdk/sdk_0005.c f_7002d11140 的 L_7002d112bc），这是第一个
//       危险点；
//     - 所有输出指针都判空，返回 ResultSuccess(0)。
//
// 更根本的原因：SDK 自带的 account 客户端实现依赖 nn::account::Initialize 创建的内部
// 服务客户端对象（sdk 数据区 0x7003dfb128）。本运行时的 Initialize 是宿主 stub
// （ov_account_initialize），该指针从未被赋值，于是 SDK 实现一进入就 `LD64(0)`——
// 崩溃日志里“读取地址 0、x0 = 0”正是这一步（x0 此时是对象指针，不是 out_count）。
// 所以这些客户端接口必须整体由宿主实现接管，不能只依赖判空。
static void list_users(Cpu *c, const char *name) {
    int32_t *count = arg_p(c, 0);
    Uid *out = arg_p(c, 1);
    int32_t max = (int32_t)arg_x(c, 2);
    uint64_t boot[2];
    account_uid(boot);   // 确保首次启动的用户面板已经放行（非交互运行会自建用户）
    AccountUser list[ACCOUNT_MAX_USERS];
    int total = account_store_list(list, ACCOUNT_MAX_USERS);
    int32_t written = 0;
    if (out && max > 0) {
        written = total < max ? total : max;
        for (int32_t i = 0; i < written; i++) {
            out[i].lo = list[i].lo;
            out[i].hi = list[i].hi;
        }
        for (int32_t i = written; i < max && i < ACCOUNT_MAX_USERS; i++) memset(&out[i], 0, sizeof out[i]);
    }
    if (count) *count = out && max > 0 ? written : total;
    static volatile int32_t logs;   // 三个接口共用计数，玩家选择界面反复调用也不会刷屏
    if (plat_xadd32(&logs, 1) < 8)
        rt_log("[HLE_INFO] nn::account::%s -> %d user(s) (out_uids=%p, max_uids=%d, out_count=%s)", name, total,
               (void *)out, max, count ? "set" : "NULL");
    ret_x(c, 0);
}

// Result ListAllUsers(int *count, Uid *out, int max)
static void ov_list_users(Cpu *c) { list_users(c, "ListAllUsers"); }
// Result ListQualifiedUsers(int *count, Uid *out, int max): 玩家账号选择界面使用
static void ov_list_qualified_users(Cpu *c) { list_users(c, "ListQualifiedUsers"); }
// Result ListOpenUsers(int *count, Uid *out, int max)
static void ov_list_open_users(Cpu *c) { list_users(c, "ListOpenUsers"); }

// Result GetUserCount(int *out): users.json 中的用户数；out 判空。
static void ov_user_count(Cpu *c) {
    int32_t *out = arg_p(c, 0);
    uint64_t boot[2];
    account_uid(boot);   // 与 Initialize 一样，确保用户面板已经放行后再报数
    int n = account_store_count();
    if (out) *out = n;
    static volatile int32_t logs;
    if (plat_xadd32(&logs, 1) < 4)
        rt_log("[HLE_INFO] nn::account::GetUserCount -> %d (out=%p)", n, (void *)out);
    ret_x(c, 0);
}

// Result IsUserRegistrationRequestPermitted(bool *out): 离线运行时没有系统账号注册界面，
// 返回 false（未许可）。输出指针判空——绝不写 0 地址。
static void ov_registration_permitted(Cpu *c) {
    uint8_t *out = arg_p(c, 0);
    if (out) *out = 0;
    static volatile int32_t logs;
    if (plat_xadd32(&logs, 1) < 4)
        rt_log("[HLE_INFO] nn::account::IsUserRegistrationRequestPermitted -> false (offline)");
    ret_x(c, 0);
}

// 《健身环大冒险》适配：nn::account::LoadProfileImage 返回的合法 JPEG 头像。
//
// 背景：玩家账号选择界面的“用户卡片”除了昵称，还要从 LoadProfileImage 读取一张 JPEG
// 头像。gen/main 的 f_700082d710 就是这段逻辑：先为每个用户分配 0x20000 字节缓冲区并
// memset 0，再以 (out_size, buf, 0x20000, &Uid) 调用本接口；随后把 {buf, out_size}
// 交给 f_7000f1f270 / f_70014ee9c0 的纹理/解码路径。上一版返回 *out_size = 0，
// 相当于解码器拿到 0 字节流，UI 的“头像就绪”状态无法完成，前景玩家卡片/主菜单因此
// 一直不出现（3D 背景仍在渲染）。这里改为返回一张自包含的最小合法 baseline JPEG。
//
// 图像内容：64x64、Y/Cb/Cr 三分量、所有采样值 128（纯中灰）、三分量采样因子均为 1x1。
//   - 量化表 id 0：8-bit、64 个系数全为 1（最高质量）；
//   - Huffman 表只包含这一条数据流真正用到的两个码字（JPEG 允许自定义最小表）：
//       DC 表(id 0)：码长 1、码字 0 = category 0（DC 差分 0）
//       AC 表(id 0)：码长 1、码字 0 = EOB（块结束）
//   - 每个 8x8 块编码为“0”+“0”两个 bit；8x8 个 MCU × 3 分量 = 192 块 = 384 bit，
//     正好 48 字节全 0 的熵数据，段内不会出现 0xFF，无需字节填充；
//   - 各段长度已在行内注释中逐段核对（SOI 2 + APP0 18 + DQT 69 + DHT 40 + SOF0 19
//     + SOS 14 + 熵数据 48 + EOI 2 = 212 字节）。
// 解码结果是纯灰头像；游戏会缩放/裁切到卡片尺寸，不会再因为缺失头像而卡住状态机。
static const unsigned char k_profile_jpeg[] = {
    // SOI
    0xff, 0xd8,
    // APP0 / JFIF 1.1：长度 0x0010 = 16（含 2 字节长度 + 14 字节负载）
    0xff, 0xe0, 0x00, 0x10, 'J', 'F', 'I', 'F', 0x00, 0x01, 0x01, 0x00, 0x00, 0x01, 0x00, 0x01, 0x00, 0x00,
    // DQT：长度 0x0043 = 67；表信息 0x00（8-bit、id 0）+ 64 个系数（全 1）
    0xff, 0xdb, 0x00, 0x43, 0x00,
    0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01,
    0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01,
    0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01,
    0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01,
    0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01,
    0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01,
    0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01,
    0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01,
    // DHT：长度 0x0026 = 38；两张表各 1 信息字节 + 16 长度计数 + 1 符号
    //   DC id 0：bits[1..16] 只有 bits[1]=1（码长 1 上有 1 个码字），符号 0x00（category 0）
    0xff, 0xc4, 0x00, 0x26,
    0x00,
    0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00,
    //   AC id 0：同样 bits[1]=1，符号 0x00（EOB）
    0x10,
    0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00,
    // SOF0：长度 0x0011 = 17；8-bit、高 64、宽 64、3 分量，全部 1x1 采样、量化表 0
    0xff, 0xc0, 0x00, 0x11, 0x08, 0x00, 0x40, 0x00, 0x40, 0x03,
    0x01, 0x11, 0x00,
    0x02, 0x11, 0x00,
    0x03, 0x11, 0x00,
    // SOS：长度 0x000c = 12；3 分量都使用 DC0/AC0；Ss=0、Se=63、Ah/Al=0
    0xff, 0xda, 0x00, 0x0c, 0x03,
    0x01, 0x00,
    0x02, 0x00,
    0x03, 0x00,
    0x00, 0x3f, 0x00,
    // 熵编码数据：192 个块 × 2 bit（DC0 + EOB）= 384 bit = 48 字节全 0
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    // EOI
    0xff, 0xd9,
};

// Result LoadProfileImage(size_t *out_size, void *out, size_t size, const Uid &uid):
//   - *out_size 总是写入真实图像大小，调用方可以先用 out = NULL、size = 0 查询；
//   - out 非空且 size 足够时复制该用户的 JPEG 头像（avatars/<uid>.png 由 WIC 转码；
//     没有头像文件/转码失败时退回上面的合法灰色 JPEG）；
//   - 打印调用方 Guest 返回地址（c->x[30]），下一轮日志可直接确认是哪段 UI 在取头像。
static void ov_profile_image(Cpu *c) {
    size_t *out_size = arg_p(c, 0);
    void *out = arg_p(c, 1);
    size_t size = (size_t)arg_x(c, 2);
    const Uid *u = arg_p(c, 3);
    const unsigned char *img = k_profile_jpeg;
    size_t n = sizeof k_profile_jpeg;
    uint8_t *owned = NULL;
    // 每个用户有独立头像：avatars/<uid>.png 转成 JPEG 后直接给游戏的解码器。
    // 没有自定义头像/转换失败时退回灰色 JPEG，保证 UI 的“头像就绪”状态机不会卡住。
    if (u) {
        uint64_t a[2] = {u->lo, u->hi};
        size_t jn = 0;
        if (account_store_avatar_jpeg(a, &owned, &jn) && owned && jn) {
            img = owned;
            n = jn;
        }
    }
    int copied = out && size >= n;
    if (copied) memcpy(out, img, n);
    if (out_size) *out_size = n;
    free(owned);
    static volatile int32_t logs;
    if (plat_xadd32(&logs, 1) < 8) {
        char at[128];
        rt_log("[HLE_INFO] nn::account::LoadProfileImage -> %llu bytes JPEG (copied=%d, out=%p, "
               "size=%llu, out_size=%s, uid=%p, caller=%s)",
               (unsigned long long)n, copied, out, (unsigned long long)size, out_size ? "set" : "NULL", (void *)u,
               ldr_describe(c->x[30], at, sizeof at));
    }
    ret_x(c, 0);
}

// 《健身环大冒险》适配：Result LoadCachedNintendoAccountInfo(CachedNintendoAccountInfo *out,
//     const UserHandle &user, void *buffer, size_t size)
//
// 实机崩溃（进入冒险地图后打开“个人菜单”时 100% 复现）：
//   FATAL: access violation at host ... reading address 0x1
//   in lifted function sdk+0x1216b0
//     (_ZN2nn7account29LoadCachedNintendoAccountInfoEPNS0_25CachedNintendoAccountInfoERKNS0_10UserHandleEPvm)
//   x1 = UserHandle 指针，pc 在 sdk 的该函数内。
//
// 根因：本运行时的 UserHandle 是宿主伪造的 {Uid, token}（24 字节，token 在 +0x10）；
// SDK 自带的实现把 +0x10 当作内部 account 客户端对象指针直接解引用。Initialize 是宿主
// stub，该内部对象从未创建，于是 token=1 时读到地址 0x1。与上面 Finalize /
// IsNetworkServiceAccountAvailable 的说明完全同源。
//
// CachedNintendoAccountInfo 的公开布局由 sdk 的 GetBirthday/GetGender/GetCountry/GetRegion
// 反编译确认（rfa 1.2.0 的 sdk）：
//   +0x00 birthday[16]  +0x10 gender[8]  +0x20 country[4]  +0x24 region[4]
// 游戏 f_7100255970 只调用 GetBirthday，并把生日的前 4 个字符（出生年份）写进存档配置；
// 因此这里填 "1990-01-01" 即可让菜单拿到一个合法年份。其余字段也一并填好，避免将来
// 其他 UI 路径读取到未初始化内存。
//
// 注意：out 是调用方栈上的 104 字节缓冲区（f_7100255970 的 v15[104]），CachedNintendoAccountInfo
// 的构造函数是空实现，所以这里必须把整块清零后再写字符串。
static void ov_cached_account_info(Cpu *c) {
    uint8_t *out = arg_p(c, 0);
    const void *user = arg_p(c, 1);
    if (out) {
        memset(out, 0, 0x68);                    // 游戏为该结构预留 104 字节
        memcpy(out + 0x00, "1990-01-01", 10);    // 生日：前四位 1990 即出生年份
        out[0x10] = '0';                         // 性别代码（字符串，NUL 结尾）
        out[0x20] = 'J'; out[0x21] = 'P';        // 国家代码
        out[0x24] = 'J'; out[0x25] = 'P';        // 地区代码
    }
    static volatile int32_t logs;
    if (plat_xadd32(&logs, 1) < 4) {
        char at[128];
        rt_log("[HLE_INFO] nn::account::LoadCachedNintendoAccountInfo -> offline birthday 1990-01-01 "
               "(out=%p, user=%p, caller=%s)", (void *)out, (void *)user, caller(c, at, sizeof at));
    }
    ret_x(c, 0);   // ResultSuccess
}

// void Finalize(): 与 Initialize 配对。SDK 实现会销毁内部服务客户端对象，而该对象在
// 本运行时里从未创建（Initialize 也是宿主 stub），因此必须一并接管为安全的空操作。
static void ov_account_finalize(Cpu *c) {
    (void)c;
    static volatile int32_t once;
    if (plat_xadd32(&once, 1) < 2) rt_log("[HLE_INFO] nn::account::Finalize (no-op)");
}

// Result GetLastOpenedUser(Uid *out)：users.json 的 last_user（并与 account.uid 同步）。
static void ov_last_user(Cpu *c) {
    Uid *out = arg_p(c, 0);
    if (!out) { ret_x(c, ACCOUNT_R_INVALID); return; }
    uint64_t a[2];
    if (!account_store_active(a)) { ret_x(c, ACCOUNT_R_INVALID); return; }
    out->lo = a[0];
    out->hi = a[1];
    ret_x(c, 0);
}

// Result ShowUserCreator()：游戏内“新建用户”入口。SDK 客户端会打开系统账号创建 Applet；
// 本运行时改为打开宿主账号面板的创建视图，并阻塞调用线程直到创建或取消。
// 取消返回 0x27C：游戏 wrapper（main 的 ShowUserCreator 调用点）把低 22 位为 0x27C
// 视为普通取消，其余非零结果会走断言/错误路径，这正是之前 NN_ABORT 的原因。
#define ACCOUNT_R_SHOW_USER_CREATOR_CANCELLED 0x27cu
static void ov_show_user_creator(Cpu *c) {
    rt_log("[HLE_INFO] nn::account::ShowUserCreator: opening the host account panel");
    // 等用户操作期间把虚拟核心让给其它 Guest 线程（渲染/作业线程），否则选择界面会停住。
    int away = kern_core_away();
    int created = account_ui_show_creator();
    kern_core_back(&away);
    rt_log("[HLE_INFO] nn::account::ShowUserCreator -> %s", created ? "created" : "cancelled");
    ret_x(c, created ? 0 : ACCOUNT_R_SHOW_USER_CREATOR_CANCELLED);
}

// Result ShowUserSelector(Uid *out)：没有系统账号选择 Applet，直接返回当前活跃用户。
// 游戏真正的“选择以哪个用户游玩”用的是 ListQualifiedUsers/OpenUser；这个接口只作为
// SDK 客户端调用时的安全兜底，避免它掉进需要内部服务对象的 SDK 实现而崩溃。
static void ov_show_user_selector(Cpu *c) {
    Uid *out = arg_p(c, 0);
    uint64_t a[2];
    int ok = account_store_active(a);
    if (ok && out) {
        out->lo = a[0];
        out->hi = a[1];
    }
    static volatile int32_t logs;
    if (plat_xadd32(&logs, 1) < 4)
        rt_log("[HLE_INFO] nn::account::ShowUserSelector -> %s (out=%p)", ok ? "active user" : "no user", (void *)out);
    ret_x(c, ok ? 0 : ACCOUNT_R_INVALID);
}

// EnsureNetworkServiceAccountAvailable, GetNetworkServiceAccountId, LoadNetworkServiceAccountIdTokenCache: offline.
static void ov_no_nsa(Cpu *c) { ret_x(c, ACCOUNT_R_NSA_UNAVAILABLE); }

// 《健身环大冒险》适配：Result IsNetworkServiceAccountAvailable(bool *out, const UserHandle &user)
//
// 实机崩溃（点击“开始新冒险”、创建存档时 100% 复现）：
//   FATAL: access violation at host ... (xc3+0x59a0128), reading address 0x1
//   in lifted function sdk+0x121340
//     (_ZN2nn7account32IsNetworkServiceAccountAvailableEPbRKNS0_10UserHandleE+0)
//     x0 = 000000011ffffc8c (bool *out), x1 = 000000013e7a38e0 (const UserHandle &)
//
// 根因与上面 list_users / Finalize 的说明相同：SDK 自带的 account 客户端实现依赖
// nn::account::Initialize 创建的内部服务客户端对象（sdk 数据区 0x7003dfb128）。
// 本运行时的 Initialize 是宿主 stub（ov_account_initialize），该对象从未被创建；
// 于是 SDK 实现一进入就解引用空对象，读到了地址 0x1 而不是合法的 bool 输出。
// 该符号此前没有登记 HOST_OVERRIDE，所以 100% 落入 SDK 客户端实现 → 必崩。
//
// 离线语义：本机没有网络服务账号（NSA）。out 非空时写 false（uint8_t 0），并返回
// ResultSuccess(0)，调用方会正常走“无网络账号”的离线分支（例如跳过排行榜/联网
// 检查），既不会卡在联网检测，也不会读取未写入的栈内存。
// out 为 NULL 时只返回 0：绝不能像 SDK 那样无条件 ST32 到 x0。
static void ov_nsa_is_available(Cpu *c) {
    uint8_t *out = arg_p(c, 0);
    if (out) *out = 0;
    static volatile int32_t logs;   // 创建存档流程可能反复查询，限制日志条数避免刷屏
    if (plat_xadd32(&logs, 1) < 8)
        rt_log("[HLE_INFO] nn::account::IsNetworkServiceAccountAvailable -> false (offline host, "
               "out=%s)", out ? "set to 0" : "NULL");
    ret_x(c, 0);   // ResultSuccess：bool 已明确写成“无网络账号”
}

// Result GetNickname(Nickname *out, const Uid &): 33 bytes, NUL-terminated UTF-8
static void ov_nickname(Cpu *c) {
    char *out = arg_p(c, 0);
    const Uid *u = arg_p(c, 1);
    AccountUser au;
    memset(&au, 0, sizeof au);
    uint64_t a[2] = {u ? u->lo : 0, u ? u->hi : 0};
    int ok = out && u && account_store_find(a, &au);
    if (ok) {
        memset(out, 0, 33);
        memcpy(out, au.name, ACCOUNT_NAME_BYTES);
        out[ACCOUNT_NAME_BYTES] = 0;
    }
    ret_x(c, ok ? 0 : ACCOUNT_R_INVALID);
}

// ==== nn::time (time_host.c): the host clock and time zone. User and network clocks follow the host wall clock; the
// steady clock counts seconds since Windows started, with one random source id per process. ClockSnapshot has the
// public 0xD0-byte layout, because game code reads its fields through inline accessors.
typedef struct { int64_t value; uint8_t source[16]; } SteadyClockTimePoint;
typedef struct { int64_t offset; SteadyClockTimePoint point; } SystemClockContext;
typedef struct { int16_t year; int8_t month, day, hour, minute, second, pad; } CalendarTime;
typedef struct { int32_t day_of_week, day_of_year; char name[8]; uint8_t dst, pad[3]; int32_t utc_offset; } CalendarInfo;
typedef struct {
    SystemClockContext user, network;
    int64_t user_time, network_time;
    CalendarTime user_calendar, network_calendar;
    CalendarInfo user_info, network_info;
    SteadyClockTimePoint steady;
    char location[0x24];
    uint8_t automatic_correction, type, pad[2];
} ClockSnapshot;
_Static_assert(sizeof(SteadyClockTimePoint) == 0x18 && sizeof(CalendarTime) == 8 && sizeof(CalendarInfo) == 0x18,
               "nn::time types");
_Static_assert(sizeof(ClockSnapshot) == 0xd0, "nn::time::ClockSnapshot");

static uint8_t source_id[16];
static volatile int32_t time_ready;
static PlatOnce source_once = PLAT_ONCE_INIT;

static void make_source(void *param) {
    (void)param;
    need(plat_random(source_id, sizeof source_id), "time: source id");
    plat_tz_west();   // reads the zone once, before the first localtime
    return;
}

static SteadyClockTimePoint steady_now(void) {
    plat_once(&source_once, make_source, NULL);
    SteadyClockTimePoint p = {(int64_t)(plat_now_ms() / 1000), {0}};
    memcpy(p.source, source_id, 16);
    return p;
}

static int64_t posix_now(void) { return (int64_t)time(NULL); }

// Days since 1970-01-01 of a proleptic Gregorian date, and back (H. Hinnant's civil calendar algorithms).
static int64_t days_from_civil(int64_t y, unsigned m, unsigned d) {
    y -= m <= 2;
    int64_t era = (y >= 0 ? y : y - 399) / 400;
    unsigned yoe = (unsigned)(y - era * 400);
    unsigned doy = (153 * (m > 2 ? m - 3 : m + 9) + 2) / 5 + d - 1;
    unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + (int64_t)doe - 719468;
}

static void civil_from_days(int64_t z, int64_t *y, unsigned *m, unsigned *d) {
    z += 719468;
    int64_t era = (z >= 0 ? z : z - 146096) / 146097;
    unsigned doe = (unsigned)(z - era * 146097);
    unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    unsigned mp = (5 * doy + 2) / 153;
    *d = doy - (153 * mp + 2) / 5 + 1;
    *m = mp < 10 ? mp + 3 : mp - 9;
    *y = (int64_t)yoe + era * 400 + (*m <= 2);
}

static int64_t floor_div(int64_t a, int64_t b) { return a / b - (a % b != 0 && (a < 0) != (b < 0)); }

// UTC calendar fields of a POSIX time. 0 if the year does not fit CalendarTime.
static int utc_calendar(int64_t t, CalendarTime *c, CalendarInfo *info) {
    int64_t days = floor_div(t, 86400), sec = t - days * 86400, y;
    unsigned m, d;
    civil_from_days(days, &y, &m, &d);
    *c = (CalendarTime){(int16_t)y, (int8_t)m, (int8_t)d, (int8_t)(sec / 3600), (int8_t)(sec / 60 % 60),
                        (int8_t)(sec % 60), 0};
    if (info) {
        memset(info, 0, sizeof *info);
        info->day_of_week = (int32_t)(days + 4 - floor_div(days + 4, 7) * 7);   // 1970-01-01 was a Thursday
        info->day_of_year = (int32_t)(days - days_from_civil(y, 1, 1));
        memcpy(info->name, "UTC", 3);
    }
    return y >= -32768 && y <= 32767;
}

// Local calendar fields of a POSIX time in the Windows time zone. The zone name is "UTC" or the UTC offset ("+03",
// "-0330"), as tzdata names zones without an abbreviation; Windows has no abbreviations. 0 outside localtime's range.
static int local_calendar(int64_t t, CalendarTime *c, CalendarInfo *info) {
    plat_once(&source_once, make_source, NULL);
    struct tm tm;
    if (!plat_localtime(t, &tm)) return 0;
    int64_t as_utc = days_from_civil(tm.tm_year + 1900, (unsigned)tm.tm_mon + 1, (unsigned)tm.tm_mday) * 86400 +
                     tm.tm_hour * 3600 + tm.tm_min * 60 + tm.tm_sec;
    int32_t offset = (int32_t)(as_utc - t);
    *c = (CalendarTime){(int16_t)(tm.tm_year + 1900), (int8_t)(tm.tm_mon + 1), (int8_t)tm.tm_mday, (int8_t)tm.tm_hour,
                        (int8_t)tm.tm_min, (int8_t)tm.tm_sec, 0};
    if (info) {
        memset(info, 0, sizeof *info);
        info->day_of_week = tm.tm_wday;
        info->day_of_year = tm.tm_yday;
        int a = offset < 0 ? -offset : offset;
        if (!offset) memcpy(info->name, "UTC", 3);
        else if (a % 3600) snprintf(info->name, sizeof info->name, "%c%02d%02d", offset < 0 ? '-' : '+', a / 3600, a / 60 % 60);
        else snprintf(info->name, sizeof info->name, "%c%02d", offset < 0 ? '-' : '+', a / 3600);
        info->dst = tm.tm_isdst > 0;
        info->utc_offset = offset;
    }
    return 1;
}

// IANA name of the standard offset: Etc/GMT+5 is UTC-5 (POSIX sign); "UTC" for a zone off whole hours.
static void location_name(char out[0x24]) {
    long west = plat_tz_west();
    memset(out, 0, 0x24);
    if (!west || west % 3600) snprintf(out, 0x24, "UTC");
    else snprintf(out, 0x24, "Etc/GMT%+ld", west / 3600);
}

static void ov_time_initialize(Cpu *c) {
    plat_once(&source_once, make_source, NULL);
    plat_xchg32(&time_ready, 1);
    ret_x(c, 0);
}
static void ov_time_finalize(Cpu *c) { plat_xchg32(&time_ready, 0); ret_x(c, 0); }
static void ov_time_ready(Cpu *c) { ret_x(c, (uint64_t)time_ready); }

// Result StandardUserSystemClock / StandardNetworkSystemClock::GetCurrentTime(PosixTime *out)
static void ov_current_time(Cpu *c) {
    int64_t *out = arg_p(c, 0);
    if (!out) { ret_x(c, TIME_R_INVALID); return; }
    *out = posix_now();
    ret_x(c, 0);
}

// time_point StandardSteadyClock::now(): the int64 seconds in x0 only. The SDK caller (sdk+0x3d1d88) reads x0;
// returning the 0x18-byte struct through x8 would write through a stale pointer (time_host.c).
static void ov_steady_now(Cpu *c) { ret_x(c, (uint64_t)steady_now().value); }

// Result ToCalendarTime(CalendarTime *out, CalendarAdditionalInfo *info, const PosixTime &t): local time
static void ov_to_calendar(Cpu *c) {
    CalendarTime *out = arg_p(c, 0);
    CalendarInfo *info = arg_p(c, 1);
    const int64_t *t = arg_p(c, 2);
    if (!out || !t) { ret_x(c, TIME_R_INVALID); return; }
    CalendarTime ct;
    CalendarInfo ci;
    if (!local_calendar(*t, &ct, &ci)) { ret_x(c, TIME_R_INVALID); return; }
    *out = ct;
    if (info) *info = ci;
    ret_x(c, 0);
}

// CalendarTime ToCalendarTimeInUtc(const PosixTime &t): 8 bytes in x0
static void ov_to_calendar_utc(Cpu *c) {
    const int64_t *t = arg_p(c, 0);
    CalendarTime ct;
    utc_calendar(t ? *t : 0, &ct, NULL);
    uint64_t v;
    memcpy(&v, &ct, 8);
    ret_x(c, v);
}

// PosixTime ToPosixTimeFromUtc(const CalendarTime &c): months out of 1..12 carry into the year, like timegm
static void ov_to_posix_utc(Cpu *c) {
    const CalendarTime *ct = arg_p(c, 0);
    if (!ct) rt_fatal("nn::time::ToPosixTimeFromUtc: null calendar time");
    int64_t mon = ct->month - 1, y = ct->year + floor_div(mon, 12);
    mon -= floor_div(mon, 12) * 12;
    int64_t t = (days_from_civil(y, (unsigned)mon + 1, 1) + ct->day - 1) * 86400 + ct->hour * 3600 + ct->minute * 60 +
                ct->second;
    ret_x(c, (uint64_t)t);
}

// ClockSnapshot::ClockSnapshot()
static void ov_snapshot_init(Cpu *c) {
    ClockSnapshot *s = arg_p(c, 0);
    if (s) memset(s, 0, sizeof *s);
}

// static Result ClockSnapshot::CreateWithStandardSystemClock(ClockSnapshot *out)
static void ov_snapshot_create(Cpu *c) {
    ClockSnapshot *s = arg_p(c, 0);
    if (!s) { ret_x(c, TIME_R_INVALID); return; }
    SteadyClockTimePoint steady = steady_now();
    int64_t now = posix_now();
    ClockSnapshot n = {0};
    n.user = (SystemClockContext){now - steady.value, steady};
    n.network = n.user;
    n.user_time = n.network_time = now;
    if (!local_calendar(now, &n.user_calendar, &n.user_info)) rt_fatal("nn::time: the host clock is out of range");
    n.network_calendar = n.user_calendar;
    n.network_info = n.user_info;
    n.steady = steady;
    location_name(n.location);
    n.automatic_correction = 1;
    *s = n;
    ret_x(c, 0);
}

// Result CalculateSpanBetween(TimeSpan *out, const ClockSnapshot &a, const ClockSnapshot &b): nanoseconds
static void ov_span_between(Cpu *c) {
    int64_t *out = arg_p(c, 0);
    const ClockSnapshot *a = arg_p(c, 1), *b = arg_p(c, 2);
    if (!out || !a || !b) { ret_x(c, TIME_R_INVALID); return; }
    if (memcmp(a->steady.source, b->steady.source, 16)) { ret_x(c, TIME_R_SOURCE_MISMATCH); return; }
    *out = (b->steady.value - a->steady.value) * 1000000000ll;
    ret_x(c, 0);
}

// TimeSpan CalculateStandardUserSystemClockDifferenceByUser(const ClockSnapshot &a, const ClockSnapshot &b): the
// change of the user clock offset between the snapshots (manual adjustments) in nanoseconds
static void ov_user_difference(Cpu *c) {
    const ClockSnapshot *a = arg_p(c, 0), *b = arg_p(c, 1);
    if (!a || !b) rt_fatal("nn::time::CalculateStandardUserSystemClockDifferenceByUser: null snapshot");
    if (memcmp(a->user.point.source, b->user.point.source, 16)) { ret_x(c, 0); return; }
    ret_x(c, (uint64_t)((b->user.offset - a->user.offset) * 1000000000ll));
}

// PeriodicBenefitClaimResult ClaimPeriodicBenefitWithUserSystemClock(PeriodicBenefitClaimContext *ctx, const
// ClockSnapshot &now, const TimeSpan &max_penalty, const TimeSpan &acceptable_diff, const CheckCalendarTimeCallback *cb):
// the SDK's wrapper aborts unless nn::time::g_pStaticService is set, which only the SDK's Initialize does (ours
// replaces it). Loading a save with a periodic benefit context (saves imported from a Switch or an emulator) hit that
// abort. The claim logic itself, nn::time::detail::ClaimPeriodicBenefitWithUserSystemClock, works on the snapshots and
// the context and runs as the game's code; its two service queries are answered below.
static void ov_claim_benefit(Cpu *c) {
    static uint64_t detail;
    if (!detail &&
        !(detail = ldr_symbol("_ZN2nn4time6detail39ClaimPeriodicBenefitWithUserSystemClockEPNS0_27PeriodicBenefitClaimContext"
                              "ERKNS0_13ClockSnapshotERKNS_8TimeSpanES9_PKNS0_25CheckCalendarTimeCallbackE")))
        rt_fatal("nn::time::ClaimPeriodicBenefitWithUserSystemClock: no nn::time::detail definition in the SDK");
    ret_x(c, rt_call(c, detail, 5, arg_x(c, 0), arg_x(c, 1), arg_x(c, 2), arg_x(c, 3), arg_x(c, 4)) & 0xffffffffu);
}

// Result detail::GetStandardUserSystemClockAutomaticCorrectionUpdatedTime(SteadyClockTimePoint *out): automatic
// correction (always on here) was last set when the steady clock started.
static void ov_correction_updated(Cpu *c) {
    SteadyClockTimePoint *out = arg_p(c, 0);
    if (!out) { ret_x(c, TIME_R_INVALID); return; }
    *out = steady_now();
    out->value = 0;
    ret_x(c, 0);
}

// Result detail::GetDeviceLocationNameAndUpdatedTime(LocationName *name, SteadyClockTimePoint *updated): the host zone,
// set when the steady clock started.
static void ov_location_updated(Cpu *c) {
    char *name = arg_p(c, 0);
    SteadyClockTimePoint *out = arg_p(c, 1);
    if (name) location_name(name);
    if (out) {
        *out = steady_now();
        out->value = 0;
    }
    ret_x(c, 0);
}

// ==== nn::pl shared fonts (ipc_pl.c). Ring Fit asks the pl:u service for the six system fonts
// (RequestLoad / GetSize / GetSharedMemoryAddressOffset / GetSharedMemoryNativeHandle /
// GetSharedFontInOrderOfPriority). ipc_pl.c owns one 0x1100000-byte guest-visible image holding the fonts as
// key=0 BFTTF entries: an 8-byte header followed by the *plain* TrueType payload. The three SDK functions
// below are overrides that bypass IPC; they must return the same image, because the raw BFTTF payload in
// firmware is XOR-encrypted and pointing Address at file+8 would hand the game ciphertext, not a font.
// ipc_pl.c also reads the installer's sibling fonts/*.ttf and falls back to a minimal valid TTF when a
// firmware was not extracted. XC3_SHARED_FONTS=<dir> overrides the shared-fonts directory.
#define BFTTF_MAGIC 0x7f9a0218u

const char *ov_shared_font_dir(char *buf, size_t n) {
    const char *e = cfg_get("XC3_SHARED_FONTS");
    if (e && *e) snprintf(buf, n, "%s", e);
    else {
        char exe[PLAT_PATH_MAX], probe[PLAT_PATH_MAX + 40];   // shared-fonts next to xc3.exe (tools/package_build.py), else the repo's
        int len = plat_exe_path(exe, sizeof exe);
        char *cut = len && len < sizeof exe ? plat_last_sep(exe) : NULL;
        if (cut) *cut = 0;
        snprintf(probe, sizeof probe, "%s/shared-fonts/0-standard.bfttf", exe);
        if (cut && plat_file_exists(probe)) snprintf(buf, n, "%s/shared-fonts", exe);
        else snprintf(buf, n, "%s/../../firmware/shared-fonts", rt_config()->romfs);
    }
    return buf;
}

static uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }

// The decoded font size of a BFTTF image, 0 if it is not one: big-endian words XORed with key = word0 ^ BFTTF_MAGIC,
// word1 = font size, then an sfnt (TrueType or OpenType) font (MNG extract_shared_fonts.py bfttf_size).
uint64_t ov_bfttf_size(const uint8_t *p, uint64_t len) {
    if (len < 12) return 0;
    uint32_t key = be32(p) ^ BFTTF_MAGIC, size = be32(p + 4) ^ key, first = be32(p + 8) ^ key;
    return (uint64_t)size + 8 == len && (first == 0x00010000u || first == 0x4f54544fu) ? size : 0;
}

static int64_t font_type(Cpu *c, const char *fn) {
    int64_t t = (int32_t)arg_x(c, 0);
    if (t < 0 || t >= PL_SHARED_FONT_COUNT) rt_fatal("nn::pl::%s: invalid shared font type %lld", fn, (long long)t);
    return t;
}
static void ov_font_state(Cpu *c) { font_type(c, "GetSharedFontLoadState"); ret_x(c, 1); }

// ipc_pl.c 的共享内存中每个字体是 “8 字节 key=0 BFTTF 头 + 明文 TTF”；这里返回明文负载地址，
// 与 pl:u 的 GetSharedMemoryAddressOffset + 客户端映射基址得到的是同一块数据。缺字体时 ipc_pl.c
// 已用最小合法 TTF 占位，所以不会返回空指针/0 长度。
static void ov_font_address(Cpu *c) {
    int64_t t = font_type(c, "GetSharedFontAddress");
    uint32_t offset = 0, size = 0;
    pl_shared_font_region((unsigned)t, &offset, &size);
    uint64_t bytes = 0;
    const uint8_t *base = pl_shared_font_memory(&bytes);
    if (!base || !size || (uint64_t)offset + size > bytes)
        rt_fatal("nn::pl::GetSharedFontAddress(%lld): shared font image is not available", (long long)t);
    ret_x(c, (uint64_t)(uintptr_t)(base + offset));
}
static void ov_font_size(Cpu *c) {
    int64_t t = font_type(c, "GetSharedFontSize");
    uint32_t offset = 0, size = 0;
    pl_shared_font_region((unsigned)t, &offset, &size);
    ret_x(c, size);
}

// ---- XC3: oe calls XC3 never makes
static void ov_nop(Cpu *c) { (void)c; }   // Enter/LeaveExitRequestHandlingSection: the host never asks the game to exit
static void ov_ret_zero(Cpu *c) { ret_x(c, 0); }   // inactivity extension getters: not extended
// void GetPseudoDeviceId(util::Uuid *out): one fixed id per host, as the console gives one per application
static void ov_pseudo_device_id(Cpu *c) {
    uint8_t *out = arg_p(c, 0);
    static const uint8_t id[16] = {0x78, 0x63, 0x78, 0x2d, 0x72, 0x65, 0x63, 0x6f, 0x6d, 0x70, 0x2d, 0x68, 0x6f, 0x73, 0x74, 0x31};
    if (out) memcpy(out, id, 16);
}

// ---- XC3: nifm. The host is offline: the game's online features (NPLN) see no network and stay off.
#define NIFM_R_NO_NETWORK 0x6a46eu   // module 110 (nifm), description 3400: network not available
static void ov_nifm_unavailable(Cpu *c) { ret_x(c, NIFM_R_NO_NETWORK); }

// Result nn::nifm::Initialize()
// 《健身环大冒险》适配：Switch SDK 的 nifm::Initialize 只负责建立客户端库的内部对象，即使主机离线/
// 飞行模式也必须返回 0（成功）。真正表示“没有网络”的是 IsNetworkAvailable()/GetInternetConnectionStatus()。
// 上一版这里返回 NIFM_R_NO_NETWORK，导致游戏在 main+0x125d764 跳过某个子系统对象的创建，随后在
// main+0xf388f0 解引用空指针的 +0x20 偏移。因此恢复 ResultSuccess=0，并打印日志确认客户端库已初始化。
static void ov_nifm_initialize(Cpu *c) {
    rt_log("[HLE_INFO] nn::nifm::Initialize -> 0 (client initialized; offline mode)");
    ret_x(c, 0);
}

// void nn::nifm::Finalize(): 本机没有真实的 nifm:u 会话需要关闭，只打印一次日志。
static void ov_nifm_finalize(Cpu *c) {
    (void)c;
    rt_log("[HLE_INFO] nn::nifm::Finalize (offline client)");
}

// bool nn::nifm::IsNetworkAvailable(): 本机始终离线，返回 false。
// 游戏可能每帧轮询，因此只打印第一次，避免日志被刷屏。
static void ov_nifm_is_available(Cpu *c) {
    static int logged;
    if (!__atomic_exchange_n(&logged, 1, __ATOMIC_RELAXED))
        rt_log("[HLE_INFO] nn::nifm::IsNetworkAvailable -> false (offline host)");
    ret_x(c, 0);
}

// bool nn::nifm::IsNetworkRequestOnHold(): 没有提交任何网络请求，返回 false。
static void ov_nifm_request_on_hold(Cpu *c) {
    static int logged;
    if (!__atomic_exchange_n(&logged, 1, __ATOMIC_RELAXED))
        rt_log("[HLE_INFO] nn::nifm::IsNetworkRequestOnHold -> false (offline host)");
    ret_x(c, 0);
}

// 其他 bool 查询（IsAnyInternetRequestAccepted / IsWirelessCommunicationEnabled / 未来 SDK 新增的
// Is* 接口）统一返回 false；绑定日志里会打印真实函数名，这里只写一次通用说明。
static void ov_nifm_bool_false(Cpu *c) {
    static int logged;
    if (!__atomic_exchange_n(&logged, 1, __ATOMIC_RELAXED))
        rt_log("[HLE_INFO] nn::nifm bool query -> false (offline host)");
    ret_x(c, 0);
}

// Result nn::nifm::SubmitNetworkRequest() 及 *AndWait* 变体：离线主机不发起请求，立即返回
// NIFM_R_NO_NETWORK，避免游戏线程等待一个永远不会完成的网络请求而卡死。
static void ov_nifm_submit_request(Cpu *c) {
    static int logged;
    if (!__atomic_exchange_n(&logged, 1, __ATOMIC_RELAXED))
        rt_log("[HLE_WARN] nn::nifm::SubmitNetworkRequest -> %#x (offline: no request is sent)",
               NIFM_R_NO_NETWORK);
    ret_x(c, NIFM_R_NO_NETWORK);
}

// Result nn::nifm::CancelNetworkRequest(): 没有请求可取消，返回成功即可。
static void ov_nifm_cancel_request(Cpu *c) {
    static int logged;
    if (!__atomic_exchange_n(&logged, 1, __ATOMIC_RELAXED))
        rt_log("[HLE_INFO] nn::nifm::CancelNetworkRequest -> 0 (nothing to cancel; offline)");
    ret_x(c, 0);
}

// GetInternetConnectionStatus 在 SDK 中可能有两种 ABI 形态：
//   1) 无参数，3 字节状态结构体直接放在 x0 返回；
//   2) Result GetInternetConnectionStatus(InternetConnectionStatus *out)，通过 out 指针写出。
// 参考 pineapple-src nifm.cpp：输出是 {u8 type; u8 wifi_strength; u8 state}，state=4 才是 Connected。
// 离线统一写成 type=0 (Invalid)、wifi_strength=0、state=0（非 Connected），并返回 0，让游戏读到
// 明确的“未连接”状态而不是未初始化栈数据。
static void ov_nifm_connection_status_log(void) {
    static int logged;
    if (!__atomic_exchange_n(&logged, 1, __ATOMIC_RELAXED))
        rt_log("[HLE_INFO] nn::nifm::GetInternetConnectionStatus -> offline status "
               "(type=0 Invalid, strength=0, state=0)");
}
static void ov_nifm_connection_status_value(Cpu *c) {
    ov_nifm_connection_status_log();
    ret_x(c, 0);   // x0=0 同时是 ResultSuccess 和三字节全零状态
}
static void ov_nifm_connection_status_out(Cpu *c) {
    uint8_t *out = arg_p(c, 0);
    // 参数编码已确认第一个参数是 out 指针；再检查 guest 内存可读，避免异常指针把宿主一起带崩。
    // 3 字节布局与 pineapple-src nifm.cpp 的 {u8 type; u8 wifi_strength; u8 state} 一致。
    if (out && plat_mem_readable((uint64_t)(uintptr_t)out, 3)) memset(out, 0, 3);
    else if (out) rt_log("[HLE_WARN] nn::nifm::GetInternetConnectionStatus: out pointer %p is not readable", out);
    ov_nifm_connection_status_log();
    ret_x(c, 0);
}

// 《健身环大冒险》适配：只匹配顶层自由函数 `_ZN2nn4nifm<长度><名字>E<参数...>`，
// 例如 `_ZN2nn4nifm18IsNetworkAvailableEv`。
// Ring Fit 1.2.0 使用的 SDK 版本与 XC3 不同，部分 nifm 公开接口的 mangled 名/参数列表可能变化；
// 按“函数名”匹配可以避免为每个签名写死 HOST_OVERRIDE，同时不会误拦截内部命名空间。
// 返回 0 的情况：
//   - `_ZN2nn4nifm6detail...` 等嵌套命名空间/类方法（E 前还有下一段）；
//   - E 后直接结束的数据符号（不是函数）。
// 这些都由 guest 自己实现，避免像 nn::vi 那样误接管内部对象初始化。
static int nifm_top_level_function(const char *mangled, const char **fn, size_t *fn_len, const char **params) {
    static const char prefix[] = "_ZN2nn4nifm";
    size_t plen = sizeof prefix - 1;
    if (strncmp(mangled, prefix, plen)) return 0;
    const char *p = mangled + plen;
    if (*p < '1' || *p > '9') return 0;
    size_t n = 0;
    while (*p >= '0' && *p <= '9') {
        n = n * 10 + (size_t)(*p - '0');
        if (n > 1024) return 0;
        p++;
    }
    // 至少要有“名字 + E + 一个参数编码字符”；E 后为空说明是数据符号。
    if (!n || strlen(p) < n + 2) return 0;
    const char *name = p;
    p += n;
    if (*p != 'E') return 0;   // 后面还有嵌套段：detail/类方法，不是顶层自由函数
    p++;
    if (!*p) return 0;
    *fn = name;
    *fn_len = n;
    *params = p;
    return 1;
}

// loader resolve() 的精确 HOST_OVERRIDE / nn::vi 别名都未命中时调用。
// 这里为 Ring Fit 的顶层 nn::nifm 查询接口提供统一的离线实现；未列出的顶层接口返回
// NIFM_R_NO_NETWORK 兜底，避免它去访问并不存在的 nifm:u 会话（空服务对象会在 +0x20 崩溃）。
GuestFn ov_system_alias(const char *name) {
    const char *fn, *params;
    size_t len;
    if (!nifm_top_level_function(name, &fn, &len, &params)) return NULL;

    // 按函数名匹配已知的 nn::nifm 公开接口。每个符号只在加载重定位时绑定一次，日志量很小。
    static const struct { const char *name; GuestFn fn; } offline[] = {
        {"Initialize", ov_nifm_initialize},
        {"Finalize", ov_nifm_finalize},
        {"IsNetworkAvailable", ov_nifm_is_available},
        {"IsNetworkRequestOnHold", ov_nifm_request_on_hold},
        // 以下 bool 查询在离线主机上都返回 false。
        {"IsAnyInternetRequestAccepted", ov_nifm_bool_false},
        {"IsAnyForegroundRequestAccepted", ov_nifm_bool_false},
        {"IsWirelessCommunicationEnabled", ov_nifm_bool_false},
        {"IsEthernetCommunicationEnabled", ov_nifm_bool_false},
        {"SubmitNetworkRequest", ov_nifm_submit_request},
        {"SubmitNetworkRequestAndWait", ov_nifm_submit_request},
        {"SubmitNetworkRequestAndWaitForHighPriority", ov_nifm_submit_request},
        {"CancelNetworkRequest", ov_nifm_cancel_request},
        // 所有带 out 参数的查询都返回 NIFM_R_NO_NETWORK，游戏应据此跳过联网分支，而不是读取
        // 未写入的输出缓冲区。真正的 GetInternetConnectionStatus 在下面单独按 ABI 处理。
        {"HandleNetworkRequestErrorResult", ov_nifm_unavailable},
        {"GetCurrentProxySetting", ov_nifm_unavailable},
        {"GetCurrentPrimaryIpAddress", ov_nifm_unavailable},
        {"GetCurrentIpAddress", ov_nifm_unavailable},
        {"GetCurrentSubnetMask", ov_nifm_unavailable},
        {"GetCurrentDefaultGateway", ov_nifm_unavailable},
        {"GetCurrentDnsSetting", ov_nifm_unavailable},
        {"GetCurrentIpConfigInfo", ov_nifm_unavailable},
        {"GetCurrentNetworkProfile", ov_nifm_unavailable},
        {"GetNetworkProfile", ov_nifm_unavailable},
        {"GetNetworkStatus", ov_nifm_unavailable},
        {"GetSignalStrength", ov_nifm_unavailable},
        {"GetMacAddress", ov_nifm_unavailable},
        {"CreateRequest", ov_nifm_unavailable},
        {"CreateScanRequest", ov_nifm_unavailable},
        {"CreateTemporaryNetworkProfile", ov_nifm_unavailable},
        {"SetNetworkProfile", ov_nifm_unavailable},
        {"RemoveNetworkProfile", ov_nifm_unavailable},
        {"EnumerateNetworkInterfaces", ov_nifm_unavailable},
        {"EnumerateNetworkProfiles", ov_nifm_unavailable},
        {"GetScanData", ov_nifm_unavailable},
        {"GetScanDataOld", ov_nifm_unavailable},
    };
    for (unsigned i = 0; i < sizeof offline / sizeof *offline; i++)
        if (len == strlen(offline[i].name) && !memcmp(fn, offline[i].name, len)) {
            rt_log("[HLE_INFO] loader: nn::nifm::%.*s bound by offline alias", (int)len, fn);
            return offline[i].fn;
        }

    // GetInternetConnectionStatus 需要按参数形态选择“x0 返回值”或“写 out 指针”的存根。
    // params[0]=='v' 表示无参数（返回结构体/枚举），'P'/'R' 表示第一个参数是 out 指针/引用。
    static const char status_name[] = "GetInternetConnectionStatus";
    if (len == sizeof status_name - 1 && !memcmp(fn, status_name, len)) {
        if (*params == 'v') {
            rt_log("[HLE_INFO] loader: nn::nifm::GetInternetConnectionStatus() -> offline value stub");
            return ov_nifm_connection_status_value;
        }
        if (*params == 'P' || *params == 'R') {
            rt_log("[HLE_INFO] loader: nn::nifm::GetInternetConnectionStatus(out) -> offline out stub");
            return ov_nifm_connection_status_out;
        }
        rt_log("[HLE_WARN] loader: nn::nifm::GetInternetConnectionStatus has unexpected params '%s'; "
               "binding the error stub", params);
        return ov_nifm_unavailable;
    }

    // 其他 Is* 查询（未来 SDK 新增的布尔查询）统一返回 false，避免错误码被当成 true 而误判“有网络”。
    if (len >= 2 && fn[0] == 'I' && fn[1] == 's') {
        rt_log("[HLE_INFO] loader: nn::nifm::%.*s -> false (offline Is* fallback)", (int)len, fn);
        return ov_nifm_bool_false;
    }

    // 未列出的顶层 nifm API：Ring Fit 若调用到，返回 NIFM_R_NO_NETWORK 而不是继续访问空服务对象。
    // 日志包含完整 mangled 名和参数编码，下一轮可按真实签名补精确行为。
    rt_log("[HLE_WARN] loader: nn::nifm::%.*s has no offline stub (params %s); "
           "binding NIFM_R_NO_NETWORK fallback", (int)len, fn, params);
    return ov_nifm_unavailable;
}

// ---- XC3: int clock_gettime(clockid_t, struct timespec *), musl in sdk. Its CLOCK_REALTIME path reads a time service
// session the host never opens, so std::chrono::system_clock::now threw. Every clock comes from the host instead:
// CLOCK_REALTIME (0) from the host's wall clock, the others from its monotonic clock.
static void ov_clock_gettime(Cpu *c) {
    int64_t *ts = arg_p(c, 1);
    if (!ts) { ret_x(c, (uint64_t)-1); return; }
    uint64_t t = (int32_t)arg_x(c, 0) == 0 ? plat_unix_time_ns() : plat_now_ns();
    ts[0] = (int64_t)(t / 1000000000u), ts[1] = (int64_t)(t % 1000000000u);
    ret_x(c, 0);
}

// ---- XC3: add-on content count, the language list, the profanity filter, screenshots
static void ov_aoc_count(Cpu *c) { ret_x(c, (uint64_t)fs_aoc_list(NULL, 0, 0)); }   // int CountAddOnContent()

// The languages a console offers, in nn::settings::Language order; each LanguageCode is 8 bytes.
static const char languages[][8] = {"ja", "en-US", "fr", "de", "it", "es", "zh-CN", "ko", "nl", "pt", "ru", "zh-TW",
                                    "en-GB", "fr-CA", "es-419", "zh-Hans", "zh-Hant", "pt-BR"};
#define NLANG ((int)(sizeof languages / sizeof *languages))
static void ov_language_count(Cpu *c) { ret_x(c, NLANG); }   // int GetAvailableLanguageCodeCount()
// int GetAvailableLanguageCodes(LanguageCode *out, int count)
static void ov_language_codes(Cpu *c) {
    char *out = arg_p(c, 0);
    int n = (int)arg_x(c, 1);
    if (n > NLANG) n = NLANG;
    if (!out || n < 0) n = 0;
    for (int i = 0; i < n; i++) memcpy(out + 8 * i, languages[i], 8);
    ret_x(c, (uint64_t)n);
}

// Result detail::MakeLanguageCode(LanguageCode *out, Language): XC3 compares its text languages through
// nn::settings::operator==, which ends here instead of in the settings service.
static void ov_make_language_code(Cpu *c) {
    int lang = (int)arg_x(c, 1);
    if (lang < 0 || lang >= NLANG) rt_fatal("settings: MakeLanguageCode(%d)", lang);
    memcpy(arg_p(c, 0), languages[lang], 8);
    ret_x(c, 0);
}

// ngc::ProfanityFilter: Initialize and SetMaskMode succeed; MaskProfanityWordsInText(int *count, char *, uint32)
// leaves the text alone and counts nothing.
static void ov_profanity_mask(Cpu *c) {
    int32_t *count = arg_p(c, 0);
    if (count) *count = 0;
    ret_x(c, 0);
}

// Result album::SaveCurrentScreenshot(AlbumReportOption): the host has no album
#define ALBUM_R_UNAVAILABLE 0x3cfu   // module 207 (capsrv), description 1
static void ov_screenshot(Cpu *c) { ret_x(c, ALBUM_R_UNAVAILABLE); }

// ==== registration
HOST_OVERRIDE("_ZN2nn2oe10InitializeEv", ov_oe_initialize);
HOST_OVERRIDE("_ZN2nn2oe18GetDesiredLanguageEv", ov_desired_language);
HOST_OVERRIDE("_ZN2nn2oe27SetPerformanceConfigurationENS0_15PerformanceModeEi", ov_performance_config);
HOST_OVERRIDE("_ZN2nn2oe15SetCpuBoostModeENS0_12CpuBoostModeE", ov_cpu_boost);
HOST_OVERRIDE("_ZN2nn2oe16GetOperationModeEv", ov_operation_mode);
HOST_OVERRIDE("_ZN2nn2oe18GetPerformanceModeEv", ov_performance_mode);
HOST_OVERRIDE("_ZN2nn2oe20SetFocusHandlingModeENS0_17FocusHandlingModeE", ov_focus_mode);
HOST_OVERRIDE("_ZN2nn2oe20GetCurrentFocusStateEv", ov_focus_state);
HOST_OVERRIDE("_ZN2nn2oe28SetResumeNotificationEnabledEb", ov_resume_enabled);
HOST_OVERRIDE("_ZN2nn2oe42SetOperationModeChangedNotificationEnabledEb", ov_operation_enabled);
HOST_OVERRIDE("_ZN2nn2oe44SetPerformanceModeChangedNotificationEnabledEb", ov_performance_enabled);

HOST_OVERRIDE("_ZN2nn6applet23GetPreviousProgramIndexEv", ov_previous_program);
HOST_OVERRIDE("_ZN2nn6applet23GetAppletResourceUserIdEv", ov_aruid);
HOST_OVERRIDE("_ZN2nn2am23GetAppletResourceUserIdEv", ov_aruid);
HOST_OVERRIDE("_ZN2nn2oe21TryPopLaunchParameterEPmPvm", ov_launch_parameter);
HOST_OVERRIDE("_ZN2nn2oe24GetExpectedVolumeBalanceEPfS1_", ov_get_balance);
HOST_OVERRIDE("_ZN2nn2oe24SetExpectedVolumeBalanceEff", ov_set_balance);
HOST_OVERRIDE("_ZN2nn2oe25GetProgramTotalActiveTimeEv", ov_active_time);
HOST_OVERRIDE("_ZN2nn2oe38SetUserInactivityDetectionTimeExtendedEb", ov_inactivity_extended);
HOST_OVERRIDE("_ZN2nn2oe44SetUserInactivityDetectionTimeExtendedUnsafeEb", ov_inactivity_extended);
HOST_OVERRIDE("_ZN2nn2oe17FinishStartupLogoEv", ov_finish_logo);
HOST_OVERRIDE("_ZN2nn2oe25TryPopNotificationMessageEPj", ov_try_pop);
HOST_OVERRIDE("_ZN2nn2oe22PopNotificationMessageEv", ov_pop);
HOST_OVERRIDE("_ZN2nn5prepo10PlayReport4SaveEv", ov_report_save);
HOST_OVERRIDE("_ZN2nn5prepo10PlayReport4SaveERKNS_7account3UidE", ov_report_save);
// void GetDisplayVersion(DisplayVersion *): a 16-byte string, read for the version the title screen shows.
static void ov_display_version(Cpu *c) {
    char *out = arg_p(c, 0);
    memset(out, 0, 16);
    memcpy(out, "2.2.1", 5);
}
HOST_OVERRIDE("_ZN2nn2oe17GetDisplayVersionEPNS0_14DisplayVersionE", ov_display_version);
HOST_OVERRIDE("_ZN2nn2oe33EnableAlbumImageTakenNotificationEv", ov_nop);
HOST_OVERRIDE("_ZN2nn2oe34DisableAlbumImageTakenNotificationEv", ov_nop);
HOST_OVERRIDE("_ZN2nn5prepo10InitializeEv", ov_nop);   // XC3: would open the prepo:u service
HOST_OVERRIDE("_ZN2nn5prepo28RequestImmediateTransmissionEv", ov_result_ok);
HOST_OVERRIDE("_ZN2nn5prepo27AddInternetConnectionStatusEPNS0_10PlayReportEPKcS4_S4_", ov_result_ok);
HOST_OVERRIDE("_ZN2nn5prepo12AddSessionIdEPNS0_10PlayReportEPKc", ov_result_ok);   // XC3: would open the prepo:u session
HOST_OVERRIDE("_ZN2nn3nfp10InitializeEv", ov_nfp_initialize);
HOST_OVERRIDE("_ZN2nn3nfp8FinalizeEv", ov_nfp_finalize);
HOST_OVERRIDE("_ZN2nn3nfp8GetStateEv", ov_nfp_state);
HOST_OVERRIDE("_ZN2nn3nfp11ListDevicesEPNS0_12DeviceHandleEPii", ov_nfp_list);
HOST_OVERRIDE("_ZN2nn3nfp29AttachAvailabilityChangeEventEPNS_2os15SystemEventTypeE", ov_nfp_availability);
HOST_OVERRIDE("_ZN2nn3nfp14GetDeviceStateERKNS0_12DeviceHandleE", ov_nfp_device_state);
HOST_OVERRIDE("_ZN2nn3nfp5MountERKNS0_12DeviceHandleENS0_9ModelTypeENS0_11MountTargetE", ov_nfp_no_device);
HOST_OVERRIDE("_ZN2nn3nfp9GetNpadIdEPjRKNS0_12DeviceHandleE", ov_nfp_no_device);
HOST_OVERRIDE("_ZN2nn3nfp19AttachActivateEventEPNS_2os15SystemEventTypeERKNS0_12DeviceHandleE", ov_nfp_no_device);
HOST_OVERRIDE("_ZN2nn3nfp21AttachDeactivateEventEPNS_2os15SystemEventTypeERKNS0_12DeviceHandleE", ov_nfp_no_device);
HOST_OVERRIDE("_ZN2nn3nfp14StartDetectionERKNS0_12DeviceHandleE", ov_nfp_no_device);
HOST_OVERRIDE("_ZN2nn3nfp13StopDetectionERKNS0_12DeviceHandleE", ov_nfp_no_device);
HOST_OVERRIDE("_ZN2nn3nfp10GetTagInfoEPNS0_7TagInfoERKNS0_12DeviceHandleE", ov_nfp_no_device);
HOST_OVERRIDE("_ZN2nn3nfp12GetModelInfoEPNS0_9ModelInfoERKNS0_12DeviceHandleE", ov_nfp_no_device);
HOST_OVERRIDE("_ZN2nn3err9ShowErrorENS_6ResultE", ov_show_error);

HOST_OVERRIDE("nndiagStartup", ov_diag_startup);
HOST_OVERRIDE("_ZN2nn3aoc10InitializeEv", ov_aoc_initialize);
HOST_OVERRIDE("_ZN2nn3aoc16ListAddOnContentEPiii", ov_aoc_list);
HOST_OVERRIDE("_ZN2nn3aoc17CountAddOnContentEv", ov_aoc_count);
HOST_OVERRIDE("_ZN2nn8settings29GetAvailableLanguageCodeCountEv", ov_language_count);
HOST_OVERRIDE("_ZN2nn8settings25GetAvailableLanguageCodesEPNS0_12LanguageCodeEi", ov_language_codes);
HOST_OVERRIDE("_ZN2nn8settings6detail16MakeLanguageCodeEPNS0_12LanguageCodeENS0_8LanguageE", ov_make_language_code);
HOST_OVERRIDE("_ZN2nn3ngc15ProfanityFilter10InitializeEPvm", ov_ret_zero);
HOST_OVERRIDE("_ZN2nn3ngc15ProfanityFilter11SetMaskModeENS1_8MaskModeE", ov_ret_zero);
HOST_OVERRIDE("_ZN2nn3ngc15ProfanityFilter24MaskProfanityWordsInTextEPiPcj", ov_profanity_mask);
HOST_OVERRIDE("_ZN2nn5album21SaveCurrentScreenshotENS0_17AlbumReportOptionE", ov_screenshot);
HOST_OVERRIDE("_ZN2nn3err26InitializeContextWriterApiEv", ov_err_context);
HOST_OVERRIDE("_ZN2nn4pctl10InitializeEv", ov_pctl_initialize);
HOST_OVERRIDE("_ZN2nn4diag34InitializeApplicationAbortObserverEv", ov_abort_observer);

HOST_OBSERVER("_ZN2nn2os21AllocateAddressRegionEPmm", obs_address_region);
HOST_OBSERVER("_ZN2nn2os19AllocateMemoryPagesEmm", obs_memory_pages);
HOST_OBSERVER("nnosInitialize", obs_os_initialize);
HOST_OBSERVER("nninitInitializeSdkModule", obs_sdk_initialize);
HOST_OBSERVER("nninitStartup", obs_startup);
HOST_OBSERVER("nnMain", obs_main);

HOST_OVERRIDE("_ZN2nn7account10InitializeEv", ov_account_initialize);
HOST_OVERRIDE("_ZN2nn7account22TryOpenPreselectedUserEPNS0_10UserHandleE", ov_open_user);
HOST_OVERRIDE("_ZN2nn7account9CloseUserERKNS0_10UserHandleE", ov_close_user);
HOST_OVERRIDE("_ZN2nn7account9GetUserIdEPNS0_3UidERKNS0_10UserHandleE", ov_user_id);
HOST_OVERRIDE("_ZN2nn7account16GetUserExistenceEPbRKNS0_3UidE", ov_user_existence);
HOST_OVERRIDE("_ZN2nn7account11GetNicknameEPNS0_8NicknameERKNS0_3UidE", ov_nickname);
HOST_OVERRIDE("_ZN2nn7account8OpenUserEPNS0_10UserHandleERKNS0_3UidE", ov_open_user_uid);
HOST_OVERRIDE("_ZN2nn7account12ListAllUsersEPiPNS0_3UidEi", ov_list_users);
// 《健身环大冒险》适配：玩家账号选择界面。ListQualifiedUsers 是本次崩溃的入口
// （sdk+0x355f1c 的 GetNpadControllerColor 修复后，游戏进入玩家选择界面时调用）。
// 见上方 list_users 的说明：SDK 自带实现既会无条件写 *out_count（游戏传入 NULL），
// 又会解引用从未创建的内部服务客户端对象。
HOST_OVERRIDE("_ZN2nn7account18ListQualifiedUsersEPiPNS0_3UidEi", ov_list_qualified_users);
HOST_OVERRIDE("_ZN2nn7account13ListOpenUsersEPiPNS0_3UidEi", ov_list_open_users);
HOST_OVERRIDE("_ZN2nn7account12GetUserCountEPi", ov_user_count);
HOST_OVERRIDE("_ZN2nn7account34IsUserRegistrationRequestPermittedEPb", ov_registration_permitted);
HOST_OVERRIDE("_ZN2nn7account16LoadProfileImageEPmPvmRKNS0_3UidE", ov_profile_image);
HOST_OVERRIDE("_ZN2nn7account8FinalizeEv", ov_account_finalize);
// 《健身环大冒险》个人菜单：必须先于 SDK 客户端实现接管，否则会按伪 UserHandle 的
// token 字段解引用内部对象（token=1 → 读地址 0x1，见函数上方注释）。
HOST_OVERRIDE("_ZN2nn7account29LoadCachedNintendoAccountInfoEPNS0_25CachedNintendoAccountInfoERKNS0_10UserHandleEPvm",
              ov_cached_account_info);
HOST_OVERRIDE("_ZN2nn7account44EnsureNetworkServiceAccountIdTokenCacheAsyncEPNS0_12AsyncContextERKNS0_10UserHandleE", ov_no_nsa);
HOST_OVERRIDE("_ZN2nn7account17GetLastOpenedUserEPNS0_3UidE", ov_last_user);
// 《健身环大冒险》适配：SDK 的系统账号选择 Applet 在本运行时不存在。返回活跃用户而不是
// 落入需要内部 account 客户端对象的 SDK 实现。游戏自身的用户选择走 ListQualifiedUsers/OpenUser。
HOST_OVERRIDE("_ZN2nn7account16ShowUserSelectorEPNS0_3UidE", ov_show_user_selector);
// 游戏内“新建用户”：必须由宿主接管，SDK 实现是在线/系统 Applet 客户端，会 NN_ABORT。
HOST_OVERRIDE("_ZN2nn7account15ShowUserCreatorEv", ov_show_user_creator);
HOST_OVERRIDE("_ZN2nn7account36EnsureNetworkServiceAccountAvailableERKNS0_10UserHandleE", ov_no_nsa);
// 《健身环大冒险》适配：创建存档时游戏会查询“是否有网络服务账号”。必须由宿主接管，
// 否则 SDK 实现会解引用 Initialize stub 从未创建的服务客户端对象（实机 reading 0x1 崩溃）。
HOST_OVERRIDE("_ZN2nn7account32IsNetworkServiceAccountAvailableEPbRKNS0_10UserHandleE", ov_nsa_is_available);
HOST_OVERRIDE("_ZN2nn7account26GetNetworkServiceAccountIdEPNS0_23NetworkServiceAccountIdERKNS0_10UserHandleE", ov_no_nsa);
HOST_OVERRIDE("_ZN2nn7account37LoadNetworkServiceAccountIdTokenCacheEPmPcmRKNS0_10UserHandleE", ov_no_nsa);

HOST_OVERRIDE("_ZN2nn2oe31EnterExitRequestHandlingSectionEv", ov_nop);
HOST_OVERRIDE("_ZN2nn2oe31LeaveExitRequestHandlingSectionEv", ov_nop);
HOST_OVERRIDE("_ZN2nn2oe43GetUserInactivityDetectionTimeExtensionModeEv", ov_ret_zero);
HOST_OVERRIDE("_ZN2nn2oe37IsUserInactivityDetectionTimeExtendedEv", ov_ret_zero);
HOST_OVERRIDE("_ZN2nn2oe17GetPseudoDeviceIdEPNS_4util4UuidE", ov_pseudo_device_id);

HOST_OVERRIDE("_ZN2nn4nifm10InitializeEv", ov_nifm_initialize);
HOST_OVERRIDE("_ZN2nn4nifm18IsNetworkAvailableEv", ov_nifm_is_available);
HOST_OVERRIDE("_ZN2nn4nifm22IsNetworkRequestOnHoldEv", ov_nifm_request_on_hold);
HOST_OVERRIDE("_ZN2nn4nifm20SubmitNetworkRequestEv", ov_nifm_submit_request);
HOST_OVERRIDE("_ZN2nn4nifm31HandleNetworkRequestErrorResultEv", ov_nifm_unavailable);
HOST_OVERRIDE("_ZN2nn4nifm22GetCurrentProxySettingEPNS0_12ProxySettingE", ov_nifm_unavailable);
HOST_OVERRIDE("_ZN2nn4nifm26GetCurrentPrimaryIpAddressEPNS_6socket6InAddrE", ov_nifm_unavailable);

HOST_OVERRIDE("clock_gettime", ov_clock_gettime);
HOST_OVERRIDE("_ZN2nn4time10InitializeEv", ov_time_initialize);
HOST_OVERRIDE("_ZN2nn4time8FinalizeEv", ov_time_finalize);
HOST_OVERRIDE("_ZN2nn4time13IsInitializedEv", ov_time_ready);
HOST_OVERRIDE("_ZN2nn4time23StandardUserSystemClock14GetCurrentTimeEPNS0_9PosixTimeE", ov_current_time);
HOST_OVERRIDE("_ZN2nn4time26StandardNetworkSystemClock14GetCurrentTimeEPNS0_9PosixTimeE", ov_current_time);
HOST_OVERRIDE("_ZN2nn4time19StandardSteadyClock3nowEv", ov_steady_now);
HOST_OVERRIDE("_ZN2nn4time14ToCalendarTimeEPNS0_12CalendarTimeEPNS0_22CalendarAdditionalInfoERKNS0_9PosixTimeE",
              ov_to_calendar);
HOST_OVERRIDE("_ZN2nn4time19ToCalendarTimeInUtcERKNS0_9PosixTimeE", ov_to_calendar_utc);
HOST_OVERRIDE("_ZN2nn4time18ToPosixTimeFromUtcERKNS0_12CalendarTimeE", ov_to_posix_utc);
HOST_OVERRIDE("_ZN2nn4time13ClockSnapshotC1Ev", ov_snapshot_init);
HOST_OVERRIDE("_ZN2nn4time13ClockSnapshot29CreateWithStandardSystemClockEPS1_", ov_snapshot_create);
HOST_OVERRIDE("_ZN2nn4time20CalculateSpanBetweenEPNS_8TimeSpanERKNS0_13ClockSnapshotES5_", ov_span_between);
HOST_OVERRIDE("_ZN2nn4time48CalculateStandardUserSystemClockDifferenceByUserERKNS0_13ClockSnapshotES3_",
              ov_user_difference);
HOST_OVERRIDE("_ZN2nn4time39ClaimPeriodicBenefitWithUserSystemClockEPNS0_27PeriodicBenefitClaimContextERKNS0_13ClockSnapshotERKN"
              "S_8TimeSpanES8_PKNS0_25CheckCalendarTimeCallbackE",
              ov_claim_benefit);
HOST_OVERRIDE("_ZN2nn4time6detail56GetStandardUserSystemClockAutomaticCorrectionUpdatedTimeEPNS0_20SteadyClockTimePointE",
              ov_correction_updated);
HOST_OVERRIDE("_ZN2nn4time6detail35GetDeviceLocationNameAndUpdatedTimeEPNS0_12LocationNameEPNS0_20SteadyClockTimePointE",
              ov_location_updated);

HOST_OVERRIDE("_ZN2nn2pl22GetSharedFontLoadStateENS0_14SharedFontTypeE", ov_font_state);
HOST_OVERRIDE("_ZN2nn2pl20GetSharedFontAddressENS0_14SharedFontTypeE", ov_font_address);
HOST_OVERRIDE("_ZN2nn2pl17GetSharedFontSizeENS0_14SharedFontTypeE", ov_font_size);
