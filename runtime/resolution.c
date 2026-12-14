// Ring Fit 的 guest 分辨率表补丁保持关闭，避免写入 XC3 专用地址。宿主输出目标通过 XC3_OUTPUT_RES
// 选择 1920x1080、2560x1440 或 3840x2160；非法值回落到 1080p，画面比例固定为 16:9。
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cfg.h"
#include "host.h"
#include "layout.h"
#include "platform/platform.h"

#define BASE_W 1920
#define BASE_H 1080
// Ring Fit v1.2.0：sub_7100112E10 返回的 1280x720 尺寸对象（IDA main+0x1bbc278）。
static const uint64_t RFA_FRAME_SIZE = 0x1bbc278;
// Where each version keeps the table; res_init takes the one that holds the shipped sizes.
static const uint64_t TABLES[] = {0x14dfd8c /* 2.2.1 */, 0x119ec0c /* 1.0.0 */};

static struct {
    int decided;
    unsigned ow, oh;   // output (docked)
    int on;            // res_init wrote the table
    int scale;         // XC3_RENDER_SCALE in percent, 0 for the game's own
} R;

// 只接受菜单提供的三种 16:9 输出分辨率，非法配置回落到 1080p。
static int parse(const char *s, unsigned *w, unsigned *h) {
    char tail;
    if (!s || sscanf(s, "%ux%u%c", w, h, &tail) != 2) return 0;
    return (*w == 1920 && *h == 1080) || (*w == 2560 && *h == 1440) || (*w == 3840 && *h == 2160);
}

static void decide(void) {
    if (R.decided) return;
    R.decided = 1;
    R.ow = BASE_W;
    R.oh = BASE_H;
    const char *o = cfg_value("XC3_OUTPUT_RES");
    unsigned w, h;
    if (parse(o, &w, &h)) {
        R.ow = w & ~1u;
        R.oh = h & ~1u;
    } else {
        rt_log("resolution: XC3_OUTPUT_RES=%s is not a supported 16:9 size; 1920x1080", o);
    }
    const char *s = cfg_value("XC3_RENDER_SCALE");
    int pct = s ? atoi(s) : 0;
    if (pct >= 25) {
        R.scale = pct > 100 ? 100 : pct;
    } else if (s && strcmp(s, "game")) {
        rt_log("resolution: XC3_RENDER_SCALE=%s is not game or a percentage from 25; the game's own", s);
    }
}

// Switches the scaled scene on for an XC3_RENDER_SCALE below 100; otherwise the game draws it whole.
static void scene_scale(void) {
    int set = rt_patch_set("scene");
    uint8_t *page = rt_patch_page();
    if (set < 0 || !page) {
        if (R.scale) rt_log("resolution: this build has no 3D render scale; the whole scene");
        R.scale = 0;
        return;
    }
    // DLAA (vk_tup.c) wants the scene at the full game resolution, which only the scaled path gives: the game's own
    // path draws it at half the size and reconstructs it 2x2. So upscaler = dlaa switches the set on at factor 1.
    const char *up = cfg_value("XC3_UPSCALER");
    if (up && !strcmp(up, "dlaa")) {
        if (R.scale && R.scale < 100) rt_log("resolution: upscaler = dlaa draws the scene whole; render_scale %d %% left out", R.scale);
        R.scale = 100;
    } else if (R.scale >= 100) {
        R.scale = 0;
    }
    float f[2] = {R.scale / 100.0f, R.scale / 100.0f};
    memcpy(page + 0x58, f, sizeof f);
    rt_patch_switch(set, R.scale > 0);
    if (R.scale) rt_log("resolution: 3D render scale %d %%", R.scale);
}

int res_scene_on(void) { return R.scale > 0; }

// The scene draws at the full game resolution: upscaler = dlaa when the game started. A switch to dlaa while the game
// runs cannot give it: the factors scale the scene from its current size (the game's own half), not the frame's.
int res_scene_whole(void) { return R.scale >= 100; }


// World positions projected for the narrowed interface (patches-upd.txt, uifit) spread by the inverse of res_ui_fit, so
// talk bubbles and markers stay on what they mark in the wider 3D view.
static void ui_fit_init(void) {
    int set = rt_patch_set("uifit");
    uint8_t *page = rt_patch_page();
    float k = res_ui_fit(), f = 1 / k;
    if (k < 1) rt_log("resolution: interface fit %.3f (ui_fit = 0 stretches it)", k);
    if (set < 0 || !page) return;
    memcpy(page + 0x68, &f, sizeof f);
    rt_patch_switch(set, k < 1);
}

// The layout manager's canvas (patches-upd.txt, canvas): the shipped 1280x720 of the table's second size, which every
// layout is made for, whatever size res_init writes there. Without it a speech bubble placed at a world position lands
// off the screen above 1280x720.
static void ui_canvas_init(void) {
    int set = rt_patch_set("canvas");
    uint8_t *page = rt_patch_page();
    if (set < 0 || !page) return;
    uint32_t canvas[2] = {1280, 720};
    memcpy(page + 0x60, canvas, sizeof canvas);
}

// TotK Recomp grows the texture heap through its HeapDef table; XC3 has no such table, and the 1.0.1 mods run at
// 3840x2160 without a bigger heap.
uint64_t res_heap_extra_kib(void) { return 0; }
uint64_t res_heap_extra_bytes(void) { return 0; }
int res_heapdef_build(const void *in, size_t n, void **out, size_t *out_n) {
    (void)in, (void)n, (void)out_n;
    *out = NULL;
    return 0;
}
void res_heapdef_served(void) {}

// 在游戏启动前改写 Ring Fit 图形初始化读取的尺寸源，并校验模块版本对应的原始值。
static int rfa_frame_size_init(void) {
    uint64_t at = MOD_MAIN_BASE + RFA_FRAME_SIZE;
    uint32_t got[2], want[2] = {R.ow, R.oh};
    if (!plat_mem_read(at, got, sizeof got)) {
        rt_log("[HLE_WARN] resolution: cannot read Ring Fit frame-size data at main+%#llx",
               (unsigned long long)RFA_FRAME_SIZE);
        return 0;
    }
    if (got[0] == want[0] && got[1] == want[1]) return 1;
    if (got[0] != 1280 || got[1] != 720) {
        rt_log("[HLE_WARN] resolution: unexpected Ring Fit frame-size data %ux%u; expected 1280x720",
               got[0], got[1]);
        return 0;
    }
    uint64_t page = at & ~0xfffull;
    if (!plat_mem_protect(page, 0x1000, PLAT_PROT_RW)) {
        rt_log("[HLE_WARN] resolution: cannot make Ring Fit frame-size data writable");
        return 0;
    }
    memcpy((void *)(uintptr_t)at, want, sizeof want);
    if (!plat_mem_protect(page, 0x1000, PLAT_PROT_READ)) {
        rt_log("[HLE_WARN] resolution: could not restore read-only protection for frame-size data");
        return 0;
    }
    rt_log("[HLE_INFO] resolution: Ring Fit render dimensions %ux%u", R.ow, R.oh);
    return 1;
}

void res_init(void) {
    decide();
    R.scale = 0;
    R.on = 0;
    rt_patch_switch(rt_patch_set("scene"), 0);
    rt_patch_switch(rt_patch_set("uifit"), 0);
    rt_patch_switch(rt_patch_set("resbuf"), 0);
    // XC3 的分辨率表补丁继续关闭；只改写已由 Ring Fit 图形初始化路径确认的尺寸对象。
    R.on = rfa_frame_size_init();
    rt_log("[HLE_INFO] resolution: host output %ux%u, Ring Fit size patch %s",
           R.ow, R.oh, R.on ? "active" : "inactive");
    return;
    // ---- 以下为 XC3 原实现，保留作参考；为 Ring Fit 重新定位分辨率结构后再恢复 ----
    scene_scale();
    ui_canvas_init();   // the shipped canvas is right whatever the table holds
    rt_patch_switch(rt_patch_set("uifit"), 0);   // ui_fit_init turns it on once the resolution is in place
    uint64_t table_at = 0;
    for (size_t i = 0; i < sizeof TABLES / sizeof *TABLES && !table_at; i++) {
        uint32_t table[4];
        if (plat_mem_read(MOD_MAIN_BASE + TABLES[i], table, sizeof table) && table[0] == BASE_W && table[1] == BASE_H &&
            table[2] == 1280 && table[3] == 720)
            table_at = MOD_MAIN_BASE + TABLES[i];
    }
    if (!table_at) {
        rt_log("resolution: no {1920, 1080, 1280, 720} at a known place in main; the game keeps its own resolution");
        return;
    }
    unsigned bw, bh;
    int resbuf = rt_patch_set("resbuf");
    uint8_t *page = rt_patch_page();
    // patches.c switched the set on for any value but 0; only a size keeps it on.
    if (resbuf >= 0 && page && parse(cfg_get("XC3_RES_BUFFER"), &bw, &bh)) {
        uint32_t v[2] = {bw, bh};
        memcpy(page + 0x50, v, sizeof v);
        rt_patch_switch(resbuf, 1);
        rt_log("resolution: the buffers of main+0x9ccce0 at %ux%u", bw, bh);
    } else if (resbuf >= 0) {
        rt_patch_switch(resbuf, 0);
    }
    uint32_t want[4] = {R.ow, R.oh, R.ow, R.oh};
    uint64_t page_at = table_at & ~0xfffull;
    if (!plat_mem_protect(page_at, 0x1000, PLAT_PROT_RW)) {
        rt_log("resolution: main+%#llx cannot be made writable; the game keeps its own resolution",
               (unsigned long long)(table_at - MOD_MAIN_BASE));
        return;
    }
    memcpy((void *)(uintptr_t)table_at, want, sizeof want);
    plat_mem_protect(page_at, 0x1000, PLAT_PROT_READ);
    R.on = 1;
    rt_log("resolution: %ux%u", R.ow, R.oh);
    ui_fit_init();
}

// The scene's size at the fixed scale, as the game's view loop (main+0xed5b60) cuts it: the frame size times the factor,
// truncated.
void res_sizes(unsigned out[2], unsigned scene[2]) {
    decide();
    // 《健身环大冒险》适配：R.on=0 只表示未改写 guest 分辨率表，并不意味着输出尺寸为 0。
    // 始终返回已校验的宿主输出尺寸，保证上屏矩形、UI 目标尺寸和菜单叠加都不会拿到 0x0。
    out[0] = R.ow ? R.ow : BASE_W;
    out[1] = R.oh ? R.oh : BASE_H;
    float f = R.scale ? R.scale / 100.0f : 1.0f;
    scene[0] = (unsigned)(out[0] * f), scene[1] = (unsigned)(out[1] * f);
}

// The interface's horizontal scale on a frame wider than the game's 16:9 canvas (nvn_api_cmd.c ui_fit), 1 otherwise:
// 16:9 divided by the frame's aspect, 0.744 at 3440x1440 and 0.5 at 5120x1440. ui_fit = 0 (XC3_UI_FIT) keeps the
// stretched interface. At 16:9 and narrower nothing changes: the fit and the uifit patch set stay off.
float res_ui_fit(void) {
    static float k = -1;
    if (k < 0) {
        float wide = 16.0f / 9 * R.oh / R.ow;
        k = (!R.on || !cfg_bool("XC3_UI_FIT") || wide >= 1) ? 1 : wide;
    }
    return k;
}
