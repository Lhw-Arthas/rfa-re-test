// Adapted from MacNativeGames games/totk/runtime/loader.c (lines 456-477) and services.c (lines 219-235) @ b75be8cf
// (MIT, Copyright (c) 2026 MacNativeGames contributors) and LAS Recomp runtime/main.c (lines 16-35, 141-159) @
// da35b83 (MIT, Copyright (c) 2026 Peiikai).
// The boot driver: the guest main thread runs the game's own nn::init::Start
// with three host callbacks, the second of which runs DT_INIT of main, subsdk0 and sdk; Start then calls nnMain.
// --boot logs the SetFocusHandlingMode checkpoint and ends at the first nvnBootstrapLoader call:
//   SetFocusHandlingMode   in nnMain; the XC3 return-address check is disabled for Ring Fit (see CHECKPOINT_RET)
//   nvnBootstrapLoader     in the graphics bring-up; logs the run statistics, exits 0
//                          (the XC3 return-address check is disabled for Ring Fit; see NVN_RET)
// With --seconds S the run continues past that call; rt_frame_presented ends it once the world clock passed S.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cfg.h"
#include "fs.h"
#include "gfx.h"
#include "ipc.h"
#include "kernel.h"   // kern_main_idle_note：默认主线程停帧看门狗
#include "nvn_api.h"
#include "vk.h"
#include "platform/platform.h"

#define SYM_INIT_START "_ZN2nn4init5StartEmmPFvvES2_S2_"
// main: return addresses of nnMain's SetFocusHandlingMode call and of the first nvnBootstrapLoader call,
// per game version. XC3 2.2.1: no checkpoint (0); its first nvnBootstrapLoader call returns to main+0xe9906c.
//
// 《健身环大冒险》适配：--boot 的返回地址校验默认关闭（0 = 不校验），因为 Ring Fit 的 nnMain 布局不同，
// 照搬 XC3 的地址只会误触发 fatal。XC3 2.2.1 的参考值保留在注释里：CHECKPOINT_RET = 0、NVN_RET = 0xe9906c；
// 等为 Ring Fit 采到实际返回地址后，把对应宏改成新值即可恢复校验。
#define CHECKPOINT_RET 0ull
#define NVN_RET 0ull
#define CTOR_DONE 2                      // a module's constructor flag after its DT_INIT ran the init_array

// The init_array sizes (1.2.1: counted in the modules; 1.4.3: DT_INIT_ARRAYSZ); MacNativeGames' boot check expects
// the same.
typedef struct { const char *name; uint64_t entries; } InitCount;
// 1.2.1 / 1.4.3 的历史基准值，保留作参考；《健身环大冒险》适配后不再参与硬性校验。
static const InitCount inits_121[] = {{"main", 10673}, {"subsdk0", 45}, {"sdk", 116}};
static const InitCount inits_143[] = {{"main", 10717}, {"subsdk0", 45}, {"sdk", 83}};
// XC3 2.2.1（DT_INIT_ARRAYSZ of its modules）的基准值。
// 《健身环大冒险》适配：这些数字只用于日志对照，不再触发 rt_fatal；Ring Fit 的实际数量会打印在
// boot 日志里，方便我们记录新的基准值。
static const InitCount inits_xc3[] = {{"main", 838}, {"subsdk0", 45}, {"sdk", 112}};

// 按模块名查找 XC3 2.2.1 的 init_array 基准；Ring Fit 多出来的模块（如 subsdk1）返回 NULL，
// 调用方只打印实际值、不做拦截。
static const InitCount *xc3_init_reference(const char *name) {
    (void)inits_121, (void)inits_143;   // 历史基准仅作参考，避免“未使用变量”告警
    for (unsigned k = 0; k < sizeof inits_xc3 / sizeof *inits_xc3; k++)
        if (!strcmp(inits_xc3[k].name, name)) return &inits_xc3[k];
    return NULL;
}

static volatile int32_t inits_done, checkpoint_seen;
uint64_t rt_guest_start_ns;

static const RtLoaded *module_named(const char *name) {
    for (int i = 0; i < ldr_count(); i++)
        if (!strcmp(ldr_module(i)->name, name)) return ldr_module(i);
    rt_fatal("boot: module %s is not loaded", name);
}

static uint32_t ctor_state(const RtLoaded *m) { return LD32(m->ctor_flag); }

static const char *caller(const Cpu *c, char *buf, int n) { return ldr_describe(c->x[30] - 4, buf, n); }

// main.npdm META: the main thread's priority (+0xE), core (+0xF) and stack size (+0x1C). kernel.c builds the main
// thread with the 1.2.1 values, so those three fields were checked. The file's hash is not: dumps that a repacking tool
// re-signed carry a different main.npdm with the same code modules (tools/extract.py report_npdm accepts them too).
//
// 《健身环大冒险》适配：XC3 的 44 / 0 / 0x100000 只作为日志参考，不再硬性拦截。Ring Fit 的 META 参数
// 会原样打印出来，方便我们记录基准；即使缺少 META 头也只告警并放行，避免启动阶段直接退出。
static void check_npdm(void) {
    size_t n = 0;
    uint8_t *npdm = ldr_read(rt_config()->exefs, "main.npdm", &n);
    if (!npdm || n < 0x80 || memcmp(npdm, "META", 4)) {
        rt_log("[HLE_WARN] boot: main.npdm has no META header (size %zu); npdm checks skipped, boot continues", n);
        free(npdm);
        return;
    }
    uint32_t stack;
    memcpy(&stack, npdm + 0x1C, 4);
    int prio = npdm[0xE], core = npdm[0xF];
    free(npdm);
    if (prio != 44 || core != 0 || stack != 0x100000)
        rt_log("[HLE_WARN] boot: main.npdm priority %d, core %d, stack %#x (XC3 reference 44, 0, 0x100000); "
               "boot continues", prio, core, stack);
    else
        rt_log("boot: main.npdm priority %d, core %d, stack %#x (as kernel.c builds)", prio, core, stack);
}

// ---- the three callbacks of nn::init::Start (rtld's job on hardware)
static void cb_loader_ready(Cpu *c) {
    (void)c;
    rt_log("boot: rtld callback: modules linked");
}

// DT_INIT registers the module with musl (__nnmusl_init_dso) and runs its init_array; the constructor flag reads 2
// afterwards (MacNativeGames loader.c:458-462).
//
// 《健身环大冒险》适配：改为遍历实际加载的 NSO 模块（不再只认 XC3 的 main / subsdk0 / sdk 三项）。
// init_array 数量、构造标志与 XC3 基准不符时，只打印 [HLE_WARN] 并继续启动；每个模块的实际
// init_array 数量都会写进日志，方便我们记录 Ring Fit 的基准值。
static void cb_module_inits(Cpu *c) {
    if (plat_cas32(&inits_done, 0, 0)) rt_fatal("boot: module constructors requested twice");
    for (int k = 0; k < ldr_count(); k++) {
        const RtLoaded *m = ldr_module(k);
        if (!m) continue;
        uint64_t entries = m->init_array_size / 8;
        const InitCount *ref = xc3_init_reference(m->name);
        if (!m->init) {
            rt_log("[HLE_WARN] boot: %s has no DT_INIT; skipped (init_array entries %llu)",
                   m->name, (unsigned long long)entries);
            continue;
        }
        rt_log("boot: ENTER %s DT_INIT (%llu init_array entries)", m->name, (unsigned long long)entries);
        rt_call(c, m->init, 0);
        uint32_t state = ctor_state(m);
        rt_logf("boot: DT_INIT %s state=%u (%llu)\n", m->name, state, (unsigned long long)entries);
        if (state != CTOR_DONE)
            rt_log("[HLE_WARN] boot: %s DT_INIT left its constructor flag at %u, not 2; boot continues",
                   m->name, state);
        if (ref && entries != ref->entries)
            rt_log("[HLE_WARN] boot: %s has %llu init_array entries; XC3 reference %llu; boot continues "
                   "(record this as the Ring Fit baseline)",
                   m->name, (unsigned long long)entries, (unsigned long long)ref->entries);
        else if (!ref)
            rt_log("boot: %s init_array entries %llu (no XC3 reference; record this as the Ring Fit baseline)",
                   m->name, (unsigned long long)entries);
    }
    plat_xchg32(&inits_done, 1);
}

static void cb_module_finis(Cpu *c) {
    char lr[128];
    rt_fatal("boot: the game asked for module finalizers (from %s): the guest exited", caller(c, lr, sizeof lr));
}

// ---- checkpoints (host.h)
static void stats_line(void) {
    RtStats s = rt_stats();
    rt_logf("boot: passed (%llu SVCs, %llu threads, %llu host calls)\n", (unsigned long long)s.svcs,
           (unsigned long long)s.threads, (unsigned long long)s.host_calls);
}

void rt_boot_event(const char *what, Cpu *c, const char *detail) {
    char at[128];
    const RtLoaded *main_mod = module_named("main");
    uint64_t ret = c->x[30];
    caller(c, at, sizeof at);
    if (!strcmp(what, "checkpoint")) {
        // 《健身环大冒险》适配：--boot 的检查点不再按 XC3 的返回地址/构造标志硬性拦截，
        // 读到什么就打印什么，然后继续启动，避免 Ring Fit 在 SetFocusHandlingMode 处被误杀。
        if (CHECKPOINT_RET && ret != main_mod->base + CHECKPOINT_RET)
            rt_log("[HLE_WARN] boot: checkpoint %s from %s, XC3 reference main+%#llx; continuing", detail, at,
                   (unsigned long long)CHECKPOINT_RET);
        if (!plat_cas32(&inits_done, 0, 0))
            rt_log("[HLE_WARN] boot: checkpoint %s before all DT_INITs finished; continuing", detail);
        for (int i = 0; i < ldr_count(); i++)
            if (ctor_state(ldr_module(i)) != CTOR_DONE)
                rt_log("[HLE_WARN] boot: checkpoint %s: %s constructor flag reads %u; continuing", detail,
                       ldr_module(i)->name, ctor_state(ldr_module(i)));
        plat_xchg32(&checkpoint_seen, 1);
        rt_log("boot: checkpoint %s from %s", detail, at);
        return;
    }
    if (!strcmp(what, "nvn")) {
        // 《健身环大冒险》适配：NVN_RET 为 0 表示“不校验返回地址”（原 XC3 值是 main+0xe9906c）。
        // 打印实际调用点后继续走 --boot 的收尾逻辑，不再 rt_fatal。
        if (NVN_RET && ret != main_mod->base + NVN_RET)
            rt_log("[HLE_WARN] boot: first NVN call %s(\"%s\") from %s, XC3 reference main+%#llx; continuing",
                   "nvnBootstrapLoader", detail, at, (unsigned long long)NVN_RET);
        if (CHECKPOINT_RET && !plat_cas32(&checkpoint_seen, 0, 0))
            rt_log("[HLE_WARN] boot: first NVN call before the SetFocusHandlingMode checkpoint; continuing");
        rt_log("boot: first NVN call nvnBootstrapLoader(\"%s\") from %s", detail, at);
        if (rt_config()->seconds) return;   // --seconds: the run goes on into the world
        if (rt_trace & RT_TRACE_HOSTCALL) hostfn_report();
        stats_line();
        fflush(stdout);
        fflush(stderr);
        plat_exit(0);   // other guest threads are still running; nothing of theirs needs an orderly end
    }
    rt_fatal("boot: unknown boot event %s (%s) from %s", what, detail ? detail : "", at);
}

// ---- --seconds S
// A PNG with stored (uncompressed) deflate blocks: no compression library, and the shot is only read by tools.
// rt_write_png (declared in vk.h) is shared with the XC3_DUMP frame dump (vk_dump.c).
static uint32_t crc32_update(uint32_t crc, const uint8_t *p, size_t n) {
    static uint32_t table[256];
    if (!table[1])
        for (uint32_t i = 0; i < 256; i++) {
            uint32_t c = i;
            for (int k = 0; k < 8; k++) c = c & 1 ? 0xEDB88320u ^ (c >> 1) : c >> 1;
            table[i] = c;
        }
    for (size_t i = 0; i < n; i++) crc = table[(crc ^ p[i]) & 0xFF] ^ (crc >> 8);
    return crc;
}

static void png_chunk(FILE *f, const char *type, const uint8_t *data, uint32_t n) {
    uint8_t hdr[8] = {(uint8_t)(n >> 24), (uint8_t)(n >> 16), (uint8_t)(n >> 8), (uint8_t)n};
    memcpy(hdr + 4, type, 4);
    uint32_t crc = crc32_update(crc32_update(~0u, hdr + 4, 4), data, n) ^ ~0u;
    uint8_t tail[4] = {(uint8_t)(crc >> 24), (uint8_t)(crc >> 16), (uint8_t)(crc >> 8), (uint8_t)crc};
    fwrite(hdr, 1, 8, f);
    if (n) fwrite(data, 1, n, f);
    fwrite(tail, 1, 4, f);
}

void rt_write_png(const char *path, const uint8_t *rgba, uint32_t w, uint32_t h) {
    uint64_t row = 1 + 4ull * w, raw_n = row * h;
    uint8_t *raw = malloc(raw_n);
    if (!raw) rt_fatal("boot: out of memory for the shot");
    for (uint32_t y = 0; y < h; y++) {
        raw[y * row] = 0;   // filter: none
        memcpy(raw + y * row + 1, rgba + 4ull * w * y, 4ull * w);
    }
    uint64_t blocks = (raw_n + 65534) / 65535;
    uint8_t *z = malloc(2 + raw_n + 5 * blocks + 4);
    if (!z) rt_fatal("boot: out of memory for the shot");
    uint64_t zn = 0;
    z[zn++] = 0x78, z[zn++] = 0x01;
    uint32_t a = 1, b = 0;
    for (uint64_t off = 0; off < raw_n; off += 65535) {
        uint32_t k = raw_n - off > 65535 ? 65535 : (uint32_t)(raw_n - off);
        z[zn++] = off + k >= raw_n;
        z[zn++] = (uint8_t)k, z[zn++] = (uint8_t)(k >> 8), z[zn++] = (uint8_t)~k, z[zn++] = (uint8_t)(~k >> 8);
        memcpy(z + zn, raw + off, k);
        zn += k;
        for (uint32_t i = 0; i < k; i++) a = (a + raw[off + i]) % 65521, b = (b + a) % 65521;
    }
    uint32_t ad = b << 16 | a;
    z[zn++] = (uint8_t)(ad >> 24), z[zn++] = (uint8_t)(ad >> 16), z[zn++] = (uint8_t)(ad >> 8), z[zn++] = (uint8_t)ad;
    FILE *f = fopen(path, "wb");
    if (!f) rt_fatal("boot: cannot write %s", path);
    static const uint8_t sig[8] = {0x89, 'P', 'N', 'G', 13, 10, 26, 10};
    uint8_t ihdr[13] = {(uint8_t)(w >> 24), (uint8_t)(w >> 16), (uint8_t)(w >> 8), (uint8_t)w,
                        (uint8_t)(h >> 24), (uint8_t)(h >> 16), (uint8_t)(h >> 8), (uint8_t)h, 8, 6, 0, 0, 0};
    fwrite(sig, 1, 8, f);
    png_chunk(f, "IHDR", ihdr, 13);
    png_chunk(f, "IDAT", z, (uint32_t)zn);
    png_chunk(f, "IEND", NULL, 0);
    if (fclose(f)) rt_fatal("boot: cannot write %s", path);
    free(z);
    free(raw);
}

static void save_shot(const tex_t *t, const char *path) {
    int fmt = t->d.format;
    int bgra = fmt == NVN_FORMAT_BGRA8 || fmt == NVN_FORMAT_BGRA8_SRGB;
    if (!bgra && fmt != NVN_FORMAT_RGBA8 && fmt != NVN_FORMAT_RGBA8_SRGB)
        rt_fatal("boot: --shot supports 8-bit RGBA and BGRA targets, the presented texture has NVN format %#x", fmt);
    uint32_t w = t->d.width, h = t->d.height;
    uint8_t *px = malloc(4ull * w * h);
    if (!px) rt_fatal("boot: out of memory for the shot");
    view_t view;
    memset(&view, 0, sizeof view);
    NVNcopyRegion r = {.width = (int)w, .height = (int)h, .depth = 1};
    if (gfx_replay_async()) gfx_backend()->finish();   // the presented frame may still be queued for the replay
    gfx_backend()->read_texels(t, &view, &r, px, 4ull * w, 4ull * w * h);
    if (bgra)
        for (uint64_t i = 0; i < 4ull * w * h; i += 4) {
            uint8_t x = px[i];
            px[i] = px[i + 2];
            px[i + 2] = x;
        }
    rt_write_png(path, px, w, h);
    free(px);
    rt_logf("boot: shot %s (%ux%u)\n", path, w, h);
}

// XC3_SHOTS=lo-hi:step [XC3_SHOTS_DIR=dir]: every step-th present in [lo, hi] saved as <dir>/f<n>.png (n the
// present), box-filtered to 480x270; XC3_SHOTS=w<lo>-<hi>:<step> takes them by world-clock seconds instead, the first
// present at or after each step (full size with XC3_SHOTS_FULL=1), for finding short glitches. Pipeline builds stay asynchronous, so the
// pictures show what a player sees.
static void series_shot(const tex_t *t, uint64_t n) {
    static int parsed;
    static unsigned long long lo, hi, step, next;
    static const char *dir;
    static int full, world;
    if (!parsed) {
        full = cfg_get("XC3_SHOTS_FULL") != NULL;
        const char *e = cfg_get("XC3_SHOTS");
        double wl, wh, ws;
        if (e && e[0] == 'w' && sscanf(e + 1, "%lf-%lf:%lf", &wl, &wh, &ws) == 3 && ws > 0)   // world-clock seconds
            world = 1, lo = (unsigned long long)(wl * 1e6), hi = (unsigned long long)(wh * 1e6),
            step = (unsigned long long)(ws * 1e6), next = lo;
        else if (!e || sscanf(e, "%llu-%llu:%llu", &lo, &hi, &step) != 3 || !step) hi = 0;
        dir = cfg_get("XC3_SHOTS_DIR") ? cfg_get("XC3_SHOTS_DIR") : ".";
        if (hi) plat_file_mkdir_p(dir);
        parsed = 1;
    }
    if (world) {   // the first present at or after each step of the world clock
        int64_t w = frame_step_world_us();
        if (w < 0 || (unsigned long long)w < next || next > hi) return;
        while (next <= (unsigned long long)w) next += step;
    } else if (n < lo || n > hi || (n - lo) % step) {
        return;
    }
    int fmt = t->d.format;
    int bgra = fmt == NVN_FORMAT_BGRA8 || fmt == NVN_FORMAT_BGRA8_SRGB;
    if (!bgra && fmt != NVN_FORMAT_RGBA8 && fmt != NVN_FORMAT_RGBA8_SRGB) return;
    uint32_t w = t->d.width, h = t->d.height, ow = full ? w : 480, oh = full ? h : 270;
    uint8_t *px = malloc(4ull * w * h), *out = malloc(4ull * ow * oh);
    if (!px || !out) rt_fatal("boot: out of memory for a XC3_SHOTS frame");
    view_t view;
    memset(&view, 0, sizeof view);
    NVNcopyRegion r = {.width = (int)w, .height = (int)h, .depth = 1};
    if (gfx_replay_async()) gfx_backend()->finish();   // the presented frame may still be queued for the replay
    gfx_backend()->read_texels(t, &view, &r, px, 4ull * w, 4ull * w * h);
    for (uint32_t y = 0; y < oh; y++)
        for (uint32_t x = 0; x < ow; x++) {
            uint32_t x0 = x * w / ow, x1 = (x + 1) * w / ow, y0 = y * h / oh, y1 = (y + 1) * h / oh;
            if (x1 <= x0) x1 = x0 + 1;
            if (y1 <= y0) y1 = y0 + 1;
            uint32_t sum[4] = {0}, k = 0;
            for (uint32_t sy = y0; sy < y1; sy++)
                for (uint32_t sx = x0; sx < x1; sx++, k++)
                    for (int c = 0; c < 4; c++) sum[c] += px[4ull * (sy * (uint64_t)w + sx) + (uint32_t)c];
            uint8_t *o = out + 4ull * (y * ow + x);
            for (int c = 0; c < 4; c++) o[c] = (uint8_t)(sum[bgra && c != 3 ? 2 - c : c] / k);
            o[3] = 255;
        }
    char path[PLAT_PATH_MAX];
    snprintf(path, sizeof path, "%s/f%05llu.png", dir, (unsigned long long)n);
    rt_write_png(path, out, ow, oh);
    free(out);
    free(px);
}

// XC3_HANG_DUMP=<seconds>: when no frame was presented for that long, kern_hang_dump logs every guest thread's wait
// and call chain, once per stall. Started by the first present, so loading before it does not count.
// XC3_STATE_DUMP=<seconds>: the same dump three times, that long after the first present and 0.3 s apart, stall or
// not (what the threads wait for in a frame that runs slow).
static volatile int64_t g_last_present_ms;

static void state_watch(void *arg) {
    plat_sleep_ms((uint32_t)(uintptr_t)arg * 1000);
    for (int i = 0; i < 3; i++) {
        rt_log("state dump %d", i);
        kern_hang_dump();
        plat_sleep_ms(300);
    }
}

// 《健身环大冒险》适配：默认启用的主线程/Job 看门狗（不需要设置 XC3_HANG_DUMP）。
// 两层节奏：
//   1) 每 2 ms 调用一次 kernel.c 的 kern_job_poll()。它只做几次无锁原子读和
//      plat_mem_readable/dbg_u32 检查（主线程等待类型与地址、事件字、slot+0xf8、
//      slot+0x118），只有在确认“worker 已经空闲但完成事件仍为 1”时才短暂拿内核
//      全局锁补发一次 LightEvent signal。上一版只有固定 1 秒的节拍：主线程若比
//      worker 早几微秒到达 WaitForAddress（这时 slot+0xf8 还是 9，SVC 入口快路径
//      不命中），worker 随后收尾把 f8 写 0 却不发信号，主线程就必须白等到下一次
//      看门狗，最多 1000 ms。2 ms 轮询把这个最坏等待压到 2 ms；正常帧里绝大多数
//      轮询在“主线程不在地址等待”或“事件字不是 1”的第一条分支就返回，CPU 开销
//      可以忽略。
//   2) 每 500 次（约 1 秒）仍然调用 kern_main_idle_note(NULL, 0, 0)：保留原来的
//      停帧诊断、虚拟核心账本核对和 4 秒多等待者死锁看门狗，日志节奏不变。
static void idle_watch(void *arg) {
    (void)arg;
    int ticks = 0;
    for (;;) {
        // 用高分辨率计时器等待 2 ms（Windows 上是 CREATE_WAITABLE_TIMER_HIGH_RESOLUTION，
        // 最多晚 0.5 ms；不依赖 XC3_TIMER_1MS / timeBeginPeriod(1)）。普通的 Sleep(2)
        // 在默认 15.6 ms 定时器粒度下可能睡 15 ms 以上，达不到“最坏 2 ms 唤醒”。
        plat_wait_ns(2ull * 1000000ull);
        kern_job_poll();
        if (++ticks >= 500) {   // 约 1 秒：完整诊断仍按原节拍执行
            ticks = 0;
            kern_main_idle_note(NULL, 0, 0);
        }
    }
}

static void hang_watch(void *arg) {
    int64_t limit = (int64_t)(uintptr_t)arg * 1000, dumped = 0;
    for (;;) {
        plat_sleep_ms(1000);
        int64_t last = plat_cas64(&g_last_present_ms, 0, 0), now = (int64_t)plat_now_ms();
        if (now - last < limit || last == dumped) continue;
        dumped = last;
        rt_log("hang: no frame presented for %lld s", (long long)((now - last) / 1000));
        kern_hang_dump();
    }
}

static void hang_note_present(void) {
    static volatile int32_t started;
    plat_xchg64(&g_last_present_ms, (int64_t)plat_now_ms());
    if (started || plat_xchg32(&started, 1)) return;
    // 默认看门狗：停在 frame 13 这类“不再 submit、但宿主仍活着”的情况无需额外配置就能看到诊断。
    plat_thread_detach(plat_thread_new(idle_watch, NULL, "idle_watch"));
    const char *e = cfg_get("XC3_HANG_DUMP");
    long s = e ? strtol(e, NULL, 10) : 0;
    if (s > 0) plat_thread_detach(plat_thread_new(hang_watch, (void *)(uintptr_t)s, "hang_watch"));
    e = cfg_get("XC3_STATE_DUMP");
    s = e ? strtol(e, NULL, 10) : 0;
    if (s > 0) plat_thread_detach(plat_thread_new(state_watch, (void *)(uintptr_t)s, "state_watch"));
}

// A --seconds run ends at the first present after the world clock (game time since the save's first frame,
// frame_step_world_us) passed S seconds, so a run covers the same game time at any frame rate; any other frame is
// counted by the back end only.
void rt_frame_presented(const tex_t *t, uint64_t n) {
    const RtConfig *cfg = rt_config();
    hang_note_present();
    series_shot(t, n);
    int64_t w = cfg->seconds ? frame_step_world_us() : -1;
    if (w < 0 || (double)w < cfg->seconds * 1e6) return;
    if (cfg->shot) save_shot(t, cfg->shot);
    GfxStats g = gfx_stats();
    rt_logf("boot: frames %llu presented (nvn calls %llu, distinct %llu, unimplemented %llu, validation errors %llu, "
           "shader failures %llu, draws skipped %llu)\n", (unsigned long long)g.frames,
           (unsigned long long)g.nvn_calls, (unsigned long long)g.nvn_distinct, (unsigned long long)g.unimplemented,
           (unsigned long long)g.validation_errors, (unsigned long long)g.shader_failures,
           (unsigned long long)g.draws_skipped);
    stats_line();
    fflush(stdout);
    fflush(stderr);
    fs_save_flush();
    vk_pipeline_save();   // no-op without the Vulkan back end
    prof_write();
    fflush(stderr);
    plat_exit(0);
}

// ---- steps 9-14
static uint64_t cb_addr[3];

// 《健身环大冒险》适配：不同 SDK 版本的 nn::init::Start mangled 名可能不同，且部分 SDK 的
// DT_GNU_HASH 会让 ldr_symbol 漏掉末尾导出符号。先精确匹配；失败时按 "nn4init5Start" /
// "nninitStartup" 子串在所有模块的已定义动态符号里兜底扫描，并把实际命中的名字、地址和
// 所属模块写进日志，方便在安装器日志里直接确认。
static uint64_t resolve_init_start(void) {
    char name[256] = SYM_INIT_START;
    char d[128];
    uint64_t a = ldr_symbol(SYM_INIT_START);
    if (!a) {
        rt_log("[HLE_WARN] boot: exact %s not found; scanning symbol variants", SYM_INIT_START);
        a = ldr_symbol_contains("nn4init5Start", name, sizeof name, NULL);
        if (!a) a = ldr_symbol_contains("nninitStartup", name, sizeof name, NULL);
    }
    if (!a) {
        rt_log("[HLE_WARN] boot: nn::init::Start not found; candidate symbols:");
        ldr_dump_symbols("nn4init", 32);
        ldr_dump_symbols("init5Start", 32);
        ldr_dump_symbols("nninitStartup", 16);
        return 0;
    }
    rt_log("[HLE_INFO] Resolved nn::init::Start -> %s at %#llx (%s)", name, (unsigned long long)a,
           ldr_describe(a, d, sizeof d));
    if (!strstr(name, "nn4init5Start"))
        rt_log("[HLE_WARN] boot: %s is not the usual 5-argument nn::init::Start; calling it with the callbacks anyway",
               name);
    return a;
}

static void guest_main(Cpu *c) {
    uint32_t handle = kern_main_thread(&c);
    uint64_t start = resolve_init_start();
    if (!start) {
        // 《健身环大冒险》适配：若 SDK 没有导出任何 nn::init::Start 变体，退回到 nnMain。
        // loader 的 verify_identity() 已经确认 nnMain 必定存在，所以这里按名字直接取地址。
        // 按 nn::init::Start 的语义先执行 rtld 的两个回调（模块已链接、各模块 DT_INIT），
        // 再以 argc=0、argv=NULL 调用 nnMain；nnMain 返回后再 fatal（与 Start 返回同样的处理）。
        uint64_t nnmain = ldr_symbol("nnMain");
        if (nnmain) {
            char nd[128];
            rt_log("[HLE_WARN] boot: nn::init::Start missing; falling back to nnMain at %s",
                   ldr_describe(nnmain, nd, sizeof nd));
            cb_loader_ready(c);
            cb_module_inits(c);
            // nnMain 在 Switch 上通常无参数；若它取 argc/argv，这里给 0 / NULL，
            // 避免 rt_call(n=0) 把上一次查找留下的寄存器值当成参数。
            rt_call(c, nnmain, 2, (uint64_t)0, (uint64_t)0);
            rt_fatal("boot: nnMain returned");
        }
        rt_fatal("boot: %s is not exported and nnMain was not found", SYM_INIT_START);
    }
    char d[128];
    rt_log("boot: ENTER nn::init::Start at %s, main thread %#x", ldr_describe(start, d, sizeof d), handle);
    // nn::init::Start(main thread handle, arguments region, loader_ready, module_inits, module_finis)
    rt_call(c, start, 5, (uint64_t)handle, (uint64_t)0, cb_addr[0], cb_addr[1], cb_addr[2]);
    rt_fatal("boot: nn::init::Start returned");
}

static void prewarm_main(void *arg) {
    (void)arg;
    vk_pipeline_prewarm();
    const char *prep = cfg_get("XC3_TEST_PREPARE_SHADERS");   // Task 2.3 test hook; Task 2.6 builds the preparation
    if (prep && !strcmp(prep, "1")) {
        int cpus = (int)plat_cpu_count();
        gfx_shader_prepare_recorded(cpus, cpus / 2 > 16 ? 16 : cpus / 2 < 1 ? 1 : cpus / 2);
    }
    return;
}

void rt_boot(void) {
    check_npdm();
    if (!rt_config()->shot) vk_pipeline_async_enable();   // a --shot image must not depend on build timing
    // Shaders and pipelines recorded in earlier runs are made ready while the modules load; the guest waits for them.
    PlatThread *warm = plat_thread_new(prewarm_main, NULL, "prewarm");
    ldr_load(rt_config()->exefs);
    // 《健身环大冒险》适配：sdk 的 HID 低层 getter（sdk+0x357290 GetNpadJoyAssignment、
    // sdk+0x355e60 GetNpadControllerColor、sdk+0x355f20 左右双色变体）会通过 GOT
    // （0x7003DE4468 / 0x7003DE4348 / 0x7003DE4350）调用读共享内存的实现，后者在 SDK
    // 自己清零共享内存后返回 ResultNpadNotConnected(0x58CCA)，包装层随即 NN_ABORT。
    // 在 hostfn_seal 之前把这些 GOT 槽换成 host 函数（分配模式与 Joy-Con 颜色）。
    // 必须在 ldr_load 之后（GOT 已重定位）、hostfn_seal 之前（hostfn_register 仍可用）。
    hid_patch_sdk_style_get();
    rt_patches_init();
    // 《健身环大冒险》适配：以下三个初始化都是 XC3 专属逻辑，暂时禁用（函数体保留，后续按 Ring Fit 重写）：
    //   frame_step_init()  —— 按 XC3 的 main+0x1b42db0 vsync 计数做 60FPS/实时帧步进；
    //   tour_init()        —— XC3 地图巡回测试工具（依赖 patches-upd.txt 的 tour 补丁点）；
    //   ether_orbs_init()  —— XC3 以太球第 9 个溢出修复（依赖补丁页 +0xf10）。
    // 备注：frame_rate.c 的 XC3 过场/剧情地址读取已在上一轮隔离（cutscene 直接返回 0）。
    // frame_step_init();
    // tour_init();
    // ether_orbs_init();
    // 《健身环大冒险》适配：mod_archive_boot() 注册的是 XC3 的 arh1 归档查询 hook，依赖补丁表
    // "modfiles"；Ring Fit 的归档格式不同，暂时停用。将来为 Ring Fit 实现 mod 加载时再恢复。
    // mod_archive_boot();
    res_init();
    cb_addr[0] = hostfn_register("<rtld loader_ready>", cb_loader_ready);
    cb_addr[1] = hostfn_register("<rtld module_inits>", cb_module_inits);
    cb_addr[2] = hostfn_register("<rtld module_finis>", cb_module_finis);
    hostfn_seal();
    // 《健身环大冒险》适配：扁平派发表已经建立、guest 线程还没启动，此时安装
    // f_700010d1c0（控制器状态分发）入口观察者最安全（见 ipc.h / ipc_hid.c）。
    // 只读 this+0x10 / this+0x184 / C+0xa34，前 8 次间接进入打印，不改变行为。
    hid_observe_controller_dispatch();
    // 《健身环大冒险》适配：安装指南“固定腿部固定带”页面推进状态观察器。
    // 同上，必须在 hostfn_seal() 之后安装；只读序列对象与两个 UI 消息窗单例的
    // 状态字段，不改变游戏行为。Explain 页的硬条件是 ui1+448 < 2 且 ui29+448 == 3，
    // 日志可直接区分“页面条件未满足”与“状态机没有运行（Job/核心调度停帧）”。
    hid_observe_install_guide();
    // 《健身环大冒险》适配：心率管理器观察器（ipc_irs.c）。同样必须在 hostfn_seal()
    // 之后、guest 线程启动之前安装；它只在红外会话期间打印游戏侧的
    // state/BPM/progress/quality，用于确认原生 IR 相机插件包已被 jaimev2 解码。
    irs_observe_heart_rate();
    uint64_t held = plat_now_ms();
    if (warm) plat_thread_join(warm);
    else vk_pipeline_prewarm();
    held = plat_now_ms() - held;
    rt_log("boot: guest starts %llu ms after process start (%llu ms of it waiting for the prewarm)",
           (unsigned long long)(plat_process_uptime_ns() / 1000000), (unsigned long long)held);
    rt_guest_start_ns = kern_now_ns();
    kern_run_on_guest_main(guest_main);
    rt_fatal("boot: the guest main thread ended");
}
