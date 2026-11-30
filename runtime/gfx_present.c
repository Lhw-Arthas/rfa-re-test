// Vulkan surface and swapchain, present blit, 60 Hz vsync thread, focus: the window-system-free half of the window
// (the other half: gfx_window_win.c with Win32, gfx_window_sdl.c with SDL, through gfx_wsys.h).
// Swapchain set-up ported from LAS Recomp, runtime/nvn/vulkan/device.c:254-330 (https://github.com/peiikai/LASRecomp @
// da35b83a9611d046a9a681aae668d7085954d37f, MIT, Copyright (c) 2026 Peiikai). Focus and vsync behaviour from
// MacNativeGames, games/totk/runtime/frontend.m:88-97, 175-176, 350-352 (https://github.com/ly05010419/MacNativeGames @
// b75be8cfa704df3701e86130c8ced268e79d6b11, MIT, Copyright (c) 2026 MacNativeGames contributors).
//
// Threads: the window thread (the back end's) owns the window and never runs guest code. The vsync thread signals the
// bound system events. Presents come from any host thread (the back end's present worker) and take g_pl; every queue
// submission takes the recursive queue lock (vk_queue_lock). The swapchain is rebuilt lazily: a resize only marks it
// dirty (gfx_window_mark_dirty), the next present (or gfx_window_resize) rebuilds it.
//
// The in-game menu (ui/menu.h) draws over the game image in the present's command buffer, after the blit. The window's
// size and fullscreen state are the settings XC3_WINDOW_SIZE and XC3_FULLSCREEN, which the back end applies at start
// and whenever a cfg_set changes them (window_settings_live -> gfx_window_apply_settings).
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cfg.h"
#include "flight.h"
#include "fs.h"
#include "gfx.h"
#include "gfx_wsys.h"
#include "nvn_api.h"
#include "ui/menu.h"
#include "vk.h"
#include "vk_fg.h"
#include "vk_sl.h"
#include "platform/platform.h"

#define FRAMES 2
#define MAX_IMAGES 16
#define VSYNC_NS 1000000000ull
#define VSYNC_HZ 60

// ---- queue lock
static PlatRMutex g_ql;
void vk_queue_lock(void) { plat_rmutex_lock(&g_ql); }
void vk_queue_unlock(void) { plat_rmutex_unlock(&g_ql); }

// ---- window state shared with the back end
static VkSurfaceKHR g_surface;
static volatile int32_t g_dirty;               // the window was resized; swapchain stale
static volatile int32_t g_focused = 1;
static volatile int32_t g_focus_msgs;
static PlatRMutex g_start_lock;       // gfx_window_start / vsync start
static int g_started;

void gfx_window_mark_dirty(void) { plat_xchg32(&g_dirty, 1); }

// The window gained or lost the focus: the game hears it as nn::oe's focus state and a notification message.
void gfx_window_focus_changed(int in) {
    plat_xchg32(&g_focused, in);
    oe_set_focus(in);                          // pinned to 1 by XC3_ASSUME_FOCUS inside
    oe_push_message(OE_MSG_FOCUS_STATE_CHANGED);
    plat_inc32(&g_focus_msgs);
}

// The window was closed: the process ends with it, as in MNG, once a save Commit still running in the background is
// done.
void gfx_window_closed(void) {
    rt_log("gfx: window closed; exiting");
    fs_save_flush();
    vk_pipeline_save();
    prof_write();   // plat_exit runs no atexit handlers
    plat_exit(0);
}

// XC3_FULLSCREEN=1: borderless window over the monitor. XC3_WINDOW_SIZE=<w>x<h>: client area of the window (the
// swapchain follows the window; the game image is scaled to it).
int gfx_cfg_fullscreen(void) { return cfg_bool("XC3_FULLSCREEN"); }

void gfx_cfg_window_size(int *w, int *h) {
    int x = 0, y = 0;
    if (sscanf(cfg_value("XC3_WINDOW_SIZE"), "%dx%d", &x, &y) != 2 || x < 640 || y < 360 || x > 7680 || y > 4320)
        sscanf(cfg_meta("WINDOW_SIZE")->def, "%dx%d", &x, &y);   // unparsable or out of range: the default
    *w = x;
    *h = y;
}

// The refresh rate of the window's monitor (XC3_FPS_LIMIT=display), measured by the back end's window thread when the
// window opens, lands on another monitor or the display mode changes; readers take the stored value.
static volatile int32_t g_rate_mhz;   // millihertz, 0 unknown

void gfx_window_set_refresh(double hz) {
    int32_t mhz = (int32_t)(hz * 1000 + 0.5);
    if (plat_xchg32(&g_rate_mhz, mhz) != mhz) rt_log("gfx: monitor refresh rate %.3f Hz", hz);
}

double gfx_window_refresh_hz(void) { return plat_cas32(&g_rate_mhz, 0, 0) / 1000.0; }

// ---- swapchain and present state (g_pl)
static PlatRMutex g_pl;
static VkSwapchainKHR g_sc;
static VkFormat g_sc_fmt;
static VkExtent2D g_sc_ext;
static int g_scaler;                        // the last present: 0 the game image 1:1, 1 scaled by the blit, 2 by FSR
static uint32_t g_sc_n;
static VkImage g_sc_img[MAX_IMAGES];
static VkImageView g_sc_view[MAX_IMAGES];   // colour attachment views for the menu overlay
static VkSemaphore g_render_done[MAX_IMAGES];
static VkCommandPool g_pool;
static VkCommandBuffer g_cb[FRAMES];
static VkFence g_fence[FRAMES];
static VkSemaphore g_acquire[FRAMES];
static unsigned g_frame;
// With DLSS on, the swapchain and the present go through Streamline's proxies (vk_sl.cpp): its common plugin counts
// frames at the present. Otherwise these are vulkan-1's.
static struct {
    int done;
    PFN_vkQueuePresentKHR present;
    PFN_vkCreateSwapchainKHR create;
    PFN_vkDestroySwapchainKHR destroy;
    PFN_vkGetSwapchainImagesKHR images;
    PFN_vkAcquireNextImageKHR acquire;
} SC;

static void sc_fns(VkDevice d) {
    if (SC.done) return;
    SC.done = 1;
#define SC_FN(field, name) if (!(SC.field = (PFN_vk##name)vk_sl_proc(d, "vk" #name))) SC.field = vk##name
    SC_FN(present, QueuePresentKHR);
    SC_FN(create, CreateSwapchainKHR);
    SC_FN(destroy, DestroySwapchainKHR);
    SC_FN(images, GetSwapchainImagesKHR);
    SC_FN(acquire, AcquireNextImageKHR);
#undef SC_FN
}

static int g_capture;
static VkBuffer g_cap_buf;
static VmaAllocation g_cap_alloc;
static uint8_t *g_cap_ptr;
static VkDeviceSize g_cap_size;
static int g_cap_w, g_cap_h, g_cap_valid;
static int g_flip_on;            // vk_present_blit submitted the blit of swapchain image g_flip_idx; vk_present_flip presents it
static uint32_t g_flip_idx;
// 《健身环大冒险》适配：Present 诊断。前 5 次成功/跳过打印一行，便于确认
// nvnQueuePresentTexture 是否真的走到宿主 Swapchain 以及 F1 菜单是否参与绘制。
static volatile int32_t g_present_ok_logs, g_present_skip_logs;
// 《健身环大冒险》适配：全黑上屏诊断——前 3 帧把 Present 源图像中心的一小块回读到宿主内存，
// 统计“RGB 非零”的 texel 数。这样下一次日志可以直接区分：
//   - gpu_owned=0 且回读全零：没有任何 GPU 写入（Present 读错了 VkImage，见 vk_texture.c 的
//     vk_texture_present_get）；
//   - gpu_owned=1 但回读全零：GPU 确实写了，但写的是黑色（游戏侧淡入/绘制问题）；
//   - 回读有颜色但屏幕仍黑：问题在 blit/格式/交换链这一层。
static VkBuffer g_srcbuf;
static VmaAllocation g_srcalloc;
static uint8_t *g_srcptr;
static VkDeviceSize g_src_cap;                  // 回读缓冲当前容量：前 3 帧只要 16 KiB，整屏帧会扩到 ~8 MiB
static int g_src_w, g_src_h, g_src_x, g_src_y;
// 《健身环大冒险》整屏采样帧：第 300 帧（约 5 秒，已经进入标题/过场画面）、600、900 帧。
// 目的：排除“前 3 帧本来就是启动黑屏”的误判——如果这些帧仍然是 0 个非零 RGB texel，
// 才是真的“渲染出来的画面全黑”。
static int readback_plan(uint32_t frame, int *full) {
    *full = frame == 300 || frame == 600 || frame == 900;
    return frame < 3 || *full;
}
// Frame generation (vk_fg.c): the frame id the next blit presents (vk_present_frame_id), the one waiting to flip, and
// what the flip tells the generator: the picture's rectangle and whether a menu covers it.
static uint64_t g_fg_next, g_flip_fg;
static int g_flip_rect[4], g_flip_allow;
// Frame generation's picture without the interface at the swapchain's size and format (hudless_record).
static VkImage g_hl;
static VmaAllocation g_hl_mem;
static VkImageView g_hl_view;
static uint32_t g_hl_w, g_hl_h;
static VkFormat g_hl_fmt;
static int g_flip_hl;   // the flip's present has g_hl for its frame
static int g_sc_fsr;   // g_sc is FSR 3 frame generation's swapchain

// ---- XC3_FLIGHT thumbnails (flight.c; g_pl): each present also blits the swapchain image down into slot frame % g_th_n
// of a host-visible ring. A slot's tag names the frame it holds complete; recording a new frame clears the tag first,
// and the tag is set once the fence of that present has signalled.
#define TH_BYTES ((VkDeviceSize)FLIGHT_THUMB_W * FLIGHT_THUMB_H * 4)
static int g_th_n, g_th_failed;
static uint64_t g_th_frame;                // frame of the next vk_present_image call (vk_thumbs_frame)
static uint64_t *g_th_tag;                 // per ring slot
static uint64_t g_th_pending[FRAMES];      // per fence slot: the frame whose thumbnail its submission writes
static VkImage g_th_img;
static VmaAllocation g_th_img_alloc;
static VkFormat g_th_fmt;
static VkBuffer g_th_buf;
static VmaAllocation g_th_alloc;
static uint8_t *g_th_ptr;

// ---- vsync
static PlatMutex g_vs_lock = PLAT_MUTEX_INIT;
static uint64_t g_vs_ev[16];
static int g_vs_nev;
static volatile int32_t *g_vs_ctr[4];
static int g_vs_nctr;
static volatile int64_t g_ticks;
static volatile int64_t g_vs_start_ns;
static int g_vs_started;

static void vsync_main(void *arg) {
    (void)arg;
    plat_thread_priority(PLAT_PRIO_HIGHEST);
    uint64_t n = 0;
    for (;;) {
        uint64_t start = (uint64_t)g_vs_start_ns;
        uint64_t due = start + (n + 1) * VSYNC_NS / VSYNC_HZ;
        uint64_t now = kern_now_ns();
        if (now > due + 100000000ull) {                  // the process stalled: restart the schedule, no catch-up burst
            g_vs_start_ns = (int64_t)(now - (n + 1) * VSYNC_NS / VSYNC_HZ);
        } else if (due > now) {
            plat_wait_ns(due - now);
        }
        n++;
        plat_xchg64(&g_ticks, (int64_t)n);
        uint64_t ev[16];
        volatile int32_t *ctr[4];
        int ne, nc;
        plat_mutex_lock_shared(&g_vs_lock);
        ne = g_vs_nev;
        nc = g_vs_nctr;
        memcpy(ev, g_vs_ev, sizeof ev);
        memcpy(ctr, g_vs_ctr, sizeof ctr);
        plat_mutex_unlock_shared(&g_vs_lock);
        for (int i = 0; i < nc; i++) plat_inc32(ctr[i]);
        for (int i = 0; i < ne; i++) kern_signal_system_event(ev[i]);
        // 《健身环大冒险》适配：前 3 个 tick 证明 vsync 线程真的在跑。
        // 如果游戏停在 nn::vi::GetDisplayVsyncEvent 的等待上，日志里应该能同时看到
        // “event bound”和这些 tick；两者都没有则说明游戏走的是 guest 的 vi 实现。
        if (n <= 3 && (ne || nc))
            rt_log("[HLE_INFO] gfx: vsync tick %llu signalled %d system event(s) (+%d counters)",
                   (unsigned long long)n, ne, nc);
    }
    return;
}

static void vsync_ensure(void) {
    plat_rmutex_lock(&g_start_lock);
    if (!g_vs_started) {
        g_vs_started = 1;
        g_vs_start_ns = (int64_t)kern_now_ns();
        if (!plat_thread_spawn(vsync_main, NULL, "vsync", 0)) rt_fatal("gfx: cannot start the vsync thread");
    }
    plat_rmutex_unlock(&g_start_lock);
}

void gfx_vsync_bind(uint64_t system_event) {
    plat_mutex_lock(&g_vs_lock);
    int have = 0;
    for (int i = 0; i < g_vs_nev; i++) have |= g_vs_ev[i] == system_event;
    if (!have) {
        if (g_vs_nev == 16) rt_fatal("gfx: more than 16 vsync events");
        g_vs_ev[g_vs_nev++] = system_event;
        // 《健身环大冒险》适配：确认 nn::vi::GetDisplayVsyncEvent 拿到了宿主事件并绑定成功。
        rt_log("[HLE_INFO] gfx: vsync system event %#llx bound (%d total)", (unsigned long long)system_event, g_vs_nev);
    }
    plat_mutex_unlock(&g_vs_lock);
    vsync_ensure();
}

void gfx_vsync_bind_counter(volatile int32_t *counter) {
    plat_mutex_lock(&g_vs_lock);
    if (g_vs_nctr == 4) rt_fatal("gfx: more than 4 vsync counters");
    g_vs_ctr[g_vs_nctr++] = counter;
    plat_mutex_unlock(&g_vs_lock);
    vsync_ensure();
}

uint64_t gfx_vsync_ticks(void) { return (uint64_t)plat_cas64(&g_ticks, 0, 0); }
uint64_t gfx_vsync_time_ns(uint64_t tick) { return (uint64_t)g_vs_start_ns + tick * VSYNC_NS / VSYNC_HZ; }

// ---- focus
int gfx_window_focused(void) { return g_focused; }
unsigned gfx_window_focus_messages(void) { return (unsigned)g_focus_msgs; }

// Present path (g_pl held): a settings change (cfg_version) reaches the window thread, which applies a changed size or
// fullscreen; a changed XC3_VK_PRESENT or XC3_VRR rebuilds the swapchain at this present.
static void window_settings_live(void) {
    static unsigned seen;
    static int started;
    static char present[24];   // the XC3_VK_PRESENT and XC3_VRR the swapchain was made with
    unsigned v = cfg_version();
    if (started && v == seen) return;
    seen = v;
    char e[24];
    snprintf(e, sizeof e, "%s/%s", cfg_value("XC3_VK_PRESENT"), cfg_value("XC3_VRR"));
    if (!started || strcmp(e, present)) {
        snprintf(present, sizeof present, "%s", e);
        if (started) plat_xchg32(&g_dirty, 1);
    }
    if (started) gfx_window_apply_settings();
    started = 1;
}

// ---- swapchain
static const char *g_present_got = "";   // the XC3_VK_PRESENT value of the mode the swapchain got; "" before one

// XC3_VRR=1 replaces the setting: a variable refresh rate monitor shows each frame when it arrives under fifo (vsync
// only above its range, which the frame limit keeps frames out of: frame_rate.c frame_step_cap_ns); mailbox would
// drop frames and run the display at its full rate. DLSS Frame Generation paces its own frames and takes no vsync
// (Streamline: "VSync with FG: not supported" on Vulkan), so it gets immediate.
static VkPresentModeKHR pick_present_mode(VkPhysicalDevice pd) {
    const char *e = cfg_value("XC3_VK_PRESENT");
    if (!strcmp(cfg_value("XC3_VRR"), "1")) e = vk_fg_mode() == VK_FG_DLSS ? "immediate" : "fifo";
    VkPresentModeKHR want = !strcmp(e, "mailbox") ? VK_PRESENT_MODE_MAILBOX_KHR
                          : !strcmp(e, "immediate") ? VK_PRESENT_MODE_IMMEDIATE_KHR : VK_PRESENT_MODE_FIFO_KHR;
    uint32_t n = 0;
    vkGetPhysicalDeviceSurfacePresentModesKHR(pd, g_surface, &n, NULL);
    VkPresentModeKHR m[16];
    if (n > 16) n = 16;
    vkGetPhysicalDeviceSurfacePresentModesKHR(pd, g_surface, &n, m);
    VkPresentModeKHR got = VK_PRESENT_MODE_FIFO_KHR;
    for (uint32_t i = 0; i < n; i++) if (m[i] == want) got = want;
    const char *name = got == VK_PRESENT_MODE_MAILBOX_KHR ? "mailbox" : got == VK_PRESENT_MODE_IMMEDIATE_KHR ? "immediate" : "fifo";
    __atomic_store_n(&g_present_got, name, __ATOMIC_RELEASE);
    static int logged = -1;   // the mode last logged: a change from the menu shows in the log
    if ((int)got != logged) {
        logged = (int)got;
        rt_log("gfx: present mode %s (XC3_VK_PRESENT=%s)", name, e);
    }
    return got;
}

const char *gfx_window_present_mode(void) { return __atomic_load_n(&g_present_got, __ATOMIC_ACQUIRE); }

// Queues the present of a blit vk_present_blit left waiting (g_pl held). A swapchain rebuild and the next blit flush it
// first; the device release drops it.
static void flip_locked(void) {
    if (!g_flip_on) return;
    g_flip_on = 0;
    if (!g_sc) return;
    VkPresentInfoKHR pi = {.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR, .waitSemaphoreCount = 1,
                           .pWaitSemaphores = &g_render_done[g_flip_idx], .swapchainCount = 1, .pSwapchains = &g_sc,
                           .pImageIndices = &g_flip_idx};
    vk_queue_lock();
    sc_fns(vk_ctx()->device);
    VkSlImage hl = {g_hl, g_hl_view, g_hl_fmt, g_hl_w, g_hl_h,
                    VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, 0, 0};
    vk_fg_present(g_flip_fg, g_sc, g_sc_ext.width, g_sc_ext.height, g_sc_fmt, g_sc_n, g_flip_rect, g_flip_allow,
                  g_flip_hl && g_hl ? &hl : NULL);
    VkResult r = SC.present(vk_ctx()->gfx_queue, &pi);
    vk_fg_present_end(g_flip_fg);
    vk_queue_unlock();
    vk_device_fault_report(r);
    if (r == VK_ERROR_OUT_OF_DATE_KHR || r == VK_SUBOPTIMAL_KHR) plat_xchg32(&g_dirty, 1);
}

static void free_capture(void) {
    VkCtx *c = vk_ctx();
    if (g_cap_buf && c) vmaDestroyBuffer(c->vma, g_cap_buf, g_cap_alloc);
    g_cap_buf = VK_NULL_HANDLE;
    g_cap_ptr = NULL;
    g_cap_size = 0;
    g_cap_valid = 0;
}

// Returns 1 with a usable swapchain, 0 when the window has no area (minimised). Called with g_pl held.
static int create_swapchain(void) {
    flip_locked();   // the acquired image goes out before its swapchain is replaced
    VkCtx *c = vk_ctx();
    VkSurfaceCapabilitiesKHR caps;
    if (vkGetPhysicalDeviceSurfaceCapabilitiesKHR(c->phys, g_surface, &caps) != VK_SUCCESS) return 0;
    int cw = 0, ch = 0;
    wsys_client_size(&cw, &ch);
    VkExtent2D ext = caps.currentExtent.width != UINT32_MAX ? caps.currentExtent
                                                            : (VkExtent2D){(uint32_t)cw, (uint32_t)ch};
    if (!ext.width || !ext.height) return 0;
    uint32_t nf = 0;
    vkGetPhysicalDeviceSurfaceFormatsKHR(c->phys, g_surface, &nf, NULL);
    VkSurfaceFormatKHR fmts[64];
    if (nf > 64) nf = 64;
    vkGetPhysicalDeviceSurfaceFormatsKHR(c->phys, g_surface, &nf, fmts);
    if (!nf) return 0;
    // UNORM: the blit writes the bytes the game wrote (no sRGB encode).
    VkSurfaceFormatKHR sf = fmts[0];
    int found = 0;
    // HDR (vk_hdr.c): 10-bit HDR10, which Windows offers while its HDR is on
    for (uint32_t i = 0; i < nf && !found && vk_hdr_wanted(); i++)
        if ((fmts[i].format == VK_FORMAT_A2B10G10R10_UNORM_PACK32 || fmts[i].format == VK_FORMAT_A2R10G10B10_UNORM_PACK32) &&
            fmts[i].colorSpace == VK_COLOR_SPACE_HDR10_ST2084_EXT) { sf = fmts[i]; found = 1; }
    if (vk_hdr_wanted()) vk_hdr_set_active(found);
    for (uint32_t i = 0; i < nf && !found; i++)
        if (fmts[i].format == VK_FORMAT_B8G8R8A8_UNORM && fmts[i].colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR) { sf = fmts[i]; found = 1; }
    for (uint32_t i = 0; i < nf && !found; i++)
        if (fmts[i].format == VK_FORMAT_R8G8B8A8_UNORM && fmts[i].colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR) { sf = fmts[i]; found = 1; }
    // 《健身环大冒险》适配：上屏 blit 还要目标格式支持 BLIT_DST；不支持时 blit 会被驱动丢弃，
    // 窗口只剩 Clear 的黑色。Surface 给出的格式一般都有这一位，这里只在缺失时明确记录。
    {
        VkFormatProperties fp;
        vkGetPhysicalDeviceFormatProperties(c->phys, sf.format, &fp);
        if (!(fp.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_DST_BIT))
            rt_log("[HLE_WARN] gfx: swapchain format %d lacks VK_FORMAT_FEATURE_BLIT_DST_BIT; present blits are invalid",
                   (int)sf.format);
    }
    uint32_t count = caps.minImageCount + 1;
    if (caps.maxImageCount && count > caps.maxImageCount) count = caps.maxImageCount;
    if (count > 8) count = 8;

    vk_queue_lock();
    vkDeviceWaitIdle(c->device);
    VkSwapchainKHR old = g_sc;
    VkSwapchainCreateInfoKHR ci = {
        .sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR, .surface = g_surface, .minImageCount = count,
        .imageFormat = sf.format, .imageColorSpace = sf.colorSpace, .imageExtent = ext, .imageArrayLayers = 1,
        .imageUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                      VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT,   // every surface supports it (the menu overlay draws into it)
        .imageSharingMode = VK_SHARING_MODE_EXCLUSIVE, .preTransform = caps.currentTransform,
        .compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR, .presentMode = pick_present_mode(c->phys), .clipped = VK_TRUE,
        .oldSwapchain = old};
    sc_fns(c->device);
    VkResult r = VK_ERROR_FEATURE_NOT_PRESENT;
    int fsr_fg = vk_fg_mode() == VK_FG_FSR;
    if (fsr_fg) {
        // FSR 3 frame generation's swapchain (vk_fg.c), which also takes over the images, the acquire and the present.
        // It destroys the old swapchain first, whatever the outcome.
        r = vk_fg_fsr_swapchain(&ci, old, &g_sc, &SC.images, &SC.acquire, &SC.present);
        if (r != VK_SUCCESS) {   // generation stays off for the session: a plain swapchain with the usual functions
            old = g_sc = VK_NULL_HANDLE;
            ci.oldSwapchain = VK_NULL_HANDLE;
            fsr_fg = 0;
            SC.done = 0;
            sc_fns(c->device);
        }
    }
    if (!fsr_fg) r = SC.create(c->device, &ci, NULL, &g_sc);
    if (r != VK_SUCCESS) {
        rt_log("gfx: vkCreateSwapchainKHR failed (%d)", (int)r);
        g_sc = old;
        vk_queue_unlock();
        return 0;
    }
    for (uint32_t i = 0; i < g_sc_n; i++) {
        vkDestroySemaphore(c->device, g_render_done[i], NULL);
        if (g_sc_view[i]) vkDestroyImageView(c->device, g_sc_view[i], NULL);
        g_sc_view[i] = VK_NULL_HANDLE;
    }
    if (old && !fsr_fg) SC.destroy(c->device, old, NULL);
    if (!fsr_fg) vk_sl_swapchain_made();   // Reflex's mode goes with the swapchain (vk_sl.cpp reflex_apply)
    g_sc_fsr = fsr_fg;
    g_sc_fmt = sf.format;
    g_sc_ext = ext;
    // The count first, then the images: DLSS Frame Generation's hook makes its own images in the first call and hands
    // them out in the second.
    g_sc_n = 0;
    SC.images(c->device, g_sc, &g_sc_n, NULL);
    if (g_sc_n > MAX_IMAGES) g_sc_n = MAX_IMAGES;
    VkResult ri = SC.images(c->device, g_sc, &g_sc_n, g_sc_img);
    if (cfg_get("XC3_TUP_DEBUG"))
        for (uint32_t i = 0; i < g_sc_n; i++)
            rt_log("gfx: swapchain image %u of %u: %p (%d)", i, g_sc_n, (void *)g_sc_img[i], (int)ri);
    VkSemaphoreCreateInfo semi = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    for (uint32_t i = 0; i < g_sc_n; i++) {
        vkCreateSemaphore(c->device, &semi, NULL, &g_render_done[i]);
        VkImageViewCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = g_sc_img[i],
                                    .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = sf.format,
                                    .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
        if (vkCreateImageView(c->device, &vi, NULL, &g_sc_view[i]) != VK_SUCCESS) g_sc_view[i] = VK_NULL_HANDLE;
    }
    free_capture();
    vk_queue_unlock();
    plat_xchg32(&g_dirty, 0);
    return 1;
}

static void sync_barrier(VkCommandBuffer cb, VkImage img, VkImageLayout from, VkImageLayout to, VkPipelineStageFlags2 s0,
                         VkAccessFlags2 a0, VkPipelineStageFlags2 s1, VkAccessFlags2 a1) {
    VkImageMemoryBarrier2 b = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2, .srcStageMask = s0, .srcAccessMask = a0,
                               .dstStageMask = s1, .dstAccessMask = a1, .oldLayout = from, .newLayout = to,
                               .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                               .image = img, .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    VkDependencyInfo d = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &b};
    vkCmdPipelineBarrier2(cb, &d);
}

static int ensure_capture_buffer(void) {
    VkCtx *c = vk_ctx();
    VkDeviceSize need = (VkDeviceSize)g_sc_ext.width * g_sc_ext.height * 4;
    if (g_cap_buf && g_cap_size == need) return 1;
    free_capture();
    VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = need, .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT};
    VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST,
                                  .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT};
    VmaAllocationInfo info;
    if (vmaCreateBuffer(c->vma, &bi, &ai, &g_cap_buf, &g_cap_alloc, &info) != VK_SUCCESS) { g_cap_buf = VK_NULL_HANDLE; return 0; }
    g_cap_ptr = info.pMappedData;
    g_cap_size = need;
    return g_cap_ptr != NULL;
}

void vk_thumbs_enable(int n) {
    plat_rmutex_lock(&g_pl);
    if (!g_th_n && n > 0 && (g_th_tag = calloc((size_t)n, sizeof *g_th_tag))) g_th_n = n;
    plat_rmutex_unlock(&g_pl);
}

void vk_thumbs_frame(uint64_t frame) {
    plat_rmutex_lock(&g_pl);
    g_th_frame = frame;
    plat_rmutex_unlock(&g_pl);
}

static void free_thumbs(void) {
    VkCtx *c = vk_ctx();
    if (g_th_img && c) vmaDestroyImage(c->vma, g_th_img, g_th_img_alloc);
    if (g_th_buf && c) vmaDestroyBuffer(c->vma, g_th_buf, g_th_alloc);
    g_th_img = VK_NULL_HANDLE, g_th_buf = VK_NULL_HANDLE, g_th_ptr = NULL;
    if (g_th_tag) memset(g_th_tag, 0, sizeof *g_th_tag * (size_t)g_th_n);
    memset(g_th_pending, 0, sizeof g_th_pending);
}

// The ring and the blit target in the swapchain's format; allocated on the first present, the image again when the
// swapchain format changes. A failure turns the thumbnails off for the session.
static int ensure_thumbs(void) {
    if (!g_th_n || g_th_failed || !g_th_frame) return 0;
    VkCtx *c = vk_ctx();
    if (!g_th_buf) {
        VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = TH_BYTES * (VkDeviceSize)g_th_n,
                                 .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST,
                                      .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT};
        VmaAllocationInfo info;
        if (vmaCreateBuffer(c->vma, &bi, &ai, &g_th_buf, &g_th_alloc, &info) != VK_SUCCESS || !info.pMappedData) {
            if (g_th_buf) vmaDestroyBuffer(c->vma, g_th_buf, g_th_alloc);
            g_th_buf = VK_NULL_HANDLE;
            g_th_failed = 1;
            rt_log("gfx: flight thumbnails off: no host-visible ring of %llu MB", (unsigned long long)(bi.size >> 20));
            return 0;
        }
        g_th_ptr = info.pMappedData;
    }
    if (g_th_img && g_th_fmt != g_sc_fmt) {
        vmaDestroyImage(c->vma, g_th_img, g_th_img_alloc);   // the previous present's fence was waited for: idle
        g_th_img = VK_NULL_HANDLE;
    }
    if (!g_th_img) {
        VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = g_sc_fmt,
                                .extent = {FLIGHT_THUMB_W, FLIGHT_THUMB_H, 1}, .mipLevels = 1, .arrayLayers = 1,
                                .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
                                .usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                                .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
        if (vmaCreateImage(c->vma, &ci, &ai, &g_th_img, &g_th_img_alloc, NULL) != VK_SUCCESS) {
            g_th_img = VK_NULL_HANDLE;
            g_th_failed = 1;
            rt_log("gfx: flight thumbnails off: no %ux%u image", FLIGHT_THUMB_W, FLIGHT_THUMB_H);
            return 0;
        }
        g_th_fmt = g_sc_fmt;
    }
    return 1;
}

// dst (TRANSFER_SRC, the swapchain image just written) -> thumbnail image -> ring slot of g_th_frame.
static void record_thumb(VkCommandBuffer cb, VkImage dst, unsigned fence_slot) {
    uint64_t f = g_th_frame;
    unsigned ring = (unsigned)(f % (uint64_t)g_th_n);
    g_th_tag[ring] = 0;   // under g_pl: vk_thumbs_read no longer hands this slot out
    sync_barrier(cb, g_th_img, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                 0, VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
    VkImageBlit region = {
        .srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .srcOffsets = {{0, 0, 0}, {(int)g_sc_ext.width, (int)g_sc_ext.height, 1}},
        .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .dstOffsets = {{0, 0, 0}, {FLIGHT_THUMB_W, FLIGHT_THUMB_H, 1}}};
    vkCmdBlitImage(cb, dst, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, g_th_img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region,
                   VK_FILTER_LINEAR);
    sync_barrier(cb, g_th_img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                 VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                 VK_ACCESS_2_TRANSFER_READ_BIT);
    VkBufferImageCopy bc = {.bufferOffset = TH_BYTES * ring, .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                            .imageExtent = {FLIGHT_THUMB_W, FLIGHT_THUMB_H, 1}};
    vkCmdCopyImageToBuffer(cb, g_th_img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, g_th_buf, 1, &bc);
    VkMemoryBarrier2 mb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, .srcStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                           .srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT, .dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT,
                           .dstAccessMask = VK_ACCESS_2_HOST_READ_BIT};
    VkDependencyInfo d = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &mb};
    vkCmdPipelineBarrier2(cb, &d);
    g_th_pending[fence_slot] = f;
    g_th_frame = 0;
}

int vk_thumbs_read(uint64_t frame, uint8_t *rgba) {
    int ok = 0;
    plat_rmutex_lock(&g_pl);
    if (g_th_n && g_th_ptr && frame) {
        unsigned ring = (unsigned)(frame % (uint64_t)g_th_n);
        if (g_th_tag[ring] == frame) {
            VkCtx *c = vk_ctx();
            vmaInvalidateAllocation(c->vma, g_th_alloc, TH_BYTES * ring, TH_BYTES);
            memcpy(rgba, g_th_ptr + TH_BYTES * ring, TH_BYTES);
            ok = g_th_fmt == VK_FORMAT_B8G8R8A8_UNORM || g_th_fmt == VK_FORMAT_B8G8R8A8_SRGB ? 2 : 1;
        }
    }
    plat_rmutex_unlock(&g_pl);
    if (ok == 2)
        for (size_t i = 0; i < TH_BYTES; i += 4) {
            uint8_t t = rgba[i];
            rgba[i] = rgba[i + 2], rgba[i + 2] = t;
        }
    return ok != 0;
}

void vk_present_capture(int on) {
    plat_rmutex_lock(&g_pl);
    g_capture = on;
    if (!on) g_cap_valid = 0;
    plat_rmutex_unlock(&g_pl);
}

int vk_present_captured(const uint8_t **px, int *w, int *h, VkFormat *fmt) {
    plat_rmutex_lock(&g_pl);
    int ok = g_cap_valid;
    if (ok) { *px = g_cap_ptr; *w = g_cap_w; *h = g_cap_h; *fmt = g_sc_fmt; }
    plat_rmutex_unlock(&g_pl);
    return ok;
}

// A capture of the next presented frame asked by gfx_shot_request (the map-jump tour). One at a time: a request while
// one is pending replaces it.
static char shot_path[600];
static int shot_pending;

void gfx_shot_request(const char *path) {
    plat_rmutex_lock(&g_pl);
    snprintf(shot_path, sizeof shot_path, "%s", path);
    shot_pending = 1;
    plat_rmutex_unlock(&g_pl);
}

// The captured swapchain image as a PNG (the menu's test hook), RGBA with opaque alpha.
static void save_capture(const char *path) {
    size_t n = (size_t)g_cap_w * (size_t)g_cap_h * 4;
    uint8_t *px = malloc(n);
    if (!px) return;
    int bgra = g_sc_fmt == VK_FORMAT_B8G8R8A8_UNORM || g_sc_fmt == VK_FORMAT_B8G8R8A8_SRGB;
    for (size_t i = 0; i < n; i += 4) {
        px[i] = g_cap_ptr[i + (bgra ? 2 : 0)];
        px[i + 1] = g_cap_ptr[i + 1];
        px[i + 2] = g_cap_ptr[i + (bgra ? 0 : 2)];
        px[i + 3] = 255;
    }
    rt_write_png(path, px, (uint32_t)g_cap_w, (uint32_t)g_cap_h);
    free(px);
    rt_log("gfx: menu test shot %s (%dx%d)", path, g_cap_w, g_cap_h);
}

// The rectangle {x, y, w, h} of a dw x dh swapchain image the cw x ch picture goes into: the whole image with
// XC3_PICTURE_FIT=stretch, else the largest one of the picture's own aspect ratio, centred (a 16:9 picture on the Steam
// Deck's 1280x800 screen gets bars of 40 rows above and below; a wider window, bars at the sides).
void gfx_fit_rect(int cw, int ch, int dw, int dh, int out[4]) {
    out[0] = out[1] = 0, out[2] = dw, out[3] = dh;
    if (cw <= 0 || ch <= 0 || !strcmp(cfg_value("XC3_PICTURE_FIT"), "stretch")) return;
    if ((int64_t)dw * ch > (int64_t)dh * cw) out[2] = (int)(((int64_t)dh * cw + ch / 2) / ch);   // window wider: pillarbox
    else out[3] = (int)(((int64_t)dw * ch + cw / 2) / cw);                                        // taller: letterbox
    out[2] += out[2] & 1, out[3] += out[3] & 1;   // even sizes keep the bars equal
    if (out[2] > dw) out[2] = dw;
    if (out[3] > dh) out[3] = dh;
    out[0] = (dw - out[2]) / 2, out[1] = (dh - out[3]) / 2;
}

static void hudless_free(void) {
    VkCtx *c = vk_ctx();
    if (g_hl_view) vkDestroyImageView(c->device, g_hl_view, NULL);
    if (g_hl) vmaDestroyImage(c->vma, g_hl, g_hl_mem);
    g_hl = VK_NULL_HANDLE, g_hl_view = VK_NULL_HANDLE, g_hl_w = g_hl_h = 0;
}

// Frame generation's HUD-less picture of the frame being presented (vk_tup.c vk_tup_hudless: the upscaler's output, a
// w x h image like the presented one) brought to the swapchain's size the way the picture is: the same crop, the same
// place between black bars and the same scaler (fsr: FSR 1 with its sharpening, else the bilinear blit), so that it
// differs from the back buffer only where the interface is. Left in GENERAL; 0 when there is none for this frame.
static int hudless_record(VkCommandBuffer cb, unsigned slot, int w, int h, const int rect[4], const int to[4], int fsr) {
    VkImage pic;
    uint32_t pw = 0, ph = 0;
    if (vk_fg_mode() == VK_FG_OFF) return 0;
    int have = vk_tup_hudless(g_fg_next, &pic, &pw, &ph);
    // the upscaler's target can be taller than the presented image (1920x1088 against 1080): the picture is at the
    // same place in both, from the top left
    if (!have || (int)pw < w || (int)ph < h) {
        static int n;
        if (cfg_get("XC3_TUP_DEBUG") && n++ < 20)
            rt_log("gfx: no HUD-less picture for frame %llu (%s, %ux%u against %dx%d)", (unsigned long long)g_fg_next,
                   have ? "a smaller one" : "none kept", pw, ph, w, h);
        return 0;
    }
    VkCtx *c = vk_ctx();
    if (g_hl && (g_hl_w != g_sc_ext.width || g_hl_h != g_sc_ext.height || g_hl_fmt != g_sc_fmt)) {
        vk_queue_lock(), vkDeviceWaitIdle(c->device), vk_queue_unlock();
        hudless_free();
        vk_hdr_release();
    }
    if (!g_hl) {
        VkImageCreateInfo ii = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = g_sc_fmt,
                                .extent = {g_sc_ext.width, g_sc_ext.height, 1}, .mipLevels = 1, .arrayLayers = 1,
                                .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
                                .usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                                         VK_IMAGE_USAGE_SAMPLED_BIT};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
        if (vmaCreateImage(c->vma, &ii, &ai, &g_hl, &g_hl_mem, NULL) != VK_SUCCESS) return g_hl = VK_NULL_HANDLE, 0;
        VkImageViewCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = g_hl,
                                    .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = g_sc_fmt,
                                    .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
        if (vkCreateImageView(c->device, &vi, NULL, &g_hl_view) != VK_SUCCESS) g_hl_view = VK_NULL_HANDLE;
        g_hl_w = g_sc_ext.width, g_hl_h = g_sc_ext.height, g_hl_fmt = g_sc_fmt;
        rt_log("gfx: frame generation's HUD-less picture at %ux%u", g_hl_w, g_hl_h);
    }
    // the previous present's read of it is over: the generators read it within their present
    sync_barrier(cb, g_hl, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                 VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT, VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                 VK_ACCESS_2_TRANSFER_WRITE_BIT);
    if (to[2] != (int)g_sc_ext.width || to[3] != (int)g_sc_ext.height) {
        VkClearColorValue black = {.float32 = {0, 0, 0, 1}};
        VkImageSubresourceRange all = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vkCmdClearColorImage(cb, g_hl, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &black, 1, &all);
        sync_barrier(cb, g_hl, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                     VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                     VK_ACCESS_2_TRANSFER_WRITE_BIT);
    }
    // With HDR the picture went through the encode first (present_hdr): this one does as well, as all scene (compared
    // with itself, nothing in it is the interface); it is then the encode's image of the crop's size.
    VkFormat pf = VK_FORMAT_R8G8B8A8_UNORM;
    int sr[4] = {rect[0], rect[1], rect[2], rect[3]};
    if (vk_hdr_active()) {
        VkImage e = vk_hdr_encode(cb, slot, 1, pic, pf, pic, rect, &pf);
        if (!e) return 0;
        pic = e, pw = (uint32_t)rect[2], ph = (uint32_t)rect[3];
        sr[0] = sr[1] = 0;
    }
    // FSR 1's per-slot source view: a slot of its own, after the picture's (FRAMES of them)
    int done = fsr && vk_fsr_record(cb, slot + FRAMES, pic, pf, (int)pw, (int)ph, sr, g_hl, to[0], to[1],
                                    (uint32_t)to[2], (uint32_t)to[3]);
    if (!done) {
        VkImageBlit region = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                              .srcOffsets = {{sr[0], sr[1], 0}, {sr[0] + sr[2], sr[1] + sr[3], 1}},
                              .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                              .dstOffsets = {{to[0], to[1], 0}, {to[0] + to[2], to[1] + to[3], 1}}};
        vkCmdBlitImage(cb, pic, VK_IMAGE_LAYOUT_GENERAL, g_hl, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region,
                       VK_FILTER_LINEAR);
    }
    sync_barrier(cb, g_hl, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                 VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                 VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT);
    return 1;
}

// The HDR present (vk_hdr.c): the crop rect of src encoded to PQ, scaled (FSR 1 or the blit) into the window-size
// RGBA16F picture, the overlay drawn into an RGBA8 image and blended onto it at the interface's white, and the result
// converted into dst (the HDR10 swapchain image, TRANSFER_DST). *fsr, *hl: as the SDR path sets them. 0: nothing
// recorded (the SDR path runs instead).
static int present_hdr(VkCommandBuffer cb, unsigned slot, VkImage src, VkFormat fmt, int w, int h, const int rect[4],
                       const int to[4], int overlay, VkImage dst, int *fsr, int *hl) {
    VkImage bare = VK_NULL_HANDLE;
    uint32_t bw = 0, bh = 0;
    if (!vk_tup_hudless(g_fg_next, &bare, &bw, &bh) || (int)bw < w || (int)bh < h) bare = VK_NULL_HANDLE;
    VkFormat ef;
    VkImage enc = vk_hdr_encode(cb, slot, 0, src, fmt, bare, rect, &ef);
    VkImage full = enc ? vk_hdr_full(g_sc_ext.width, g_sc_ext.height) : VK_NULL_HANDLE;
    if (!full) return 0;
    const VkPipelineStageFlags2 ALL = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, XF = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
    const VkAccessFlags2 RW = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
    sync_barrier(cb, full, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, ALL, RW, XF,
                 VK_ACCESS_2_TRANSFER_WRITE_BIT);
    VkClearColorValue black = {.float32 = {0, 0, 0, 1}};   // PQ 0: no light
    VkImageSubresourceRange all = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdClearColorImage(cb, full, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &black, 1, &all);
    sync_barrier(cb, full, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, XF,
                 VK_ACCESS_2_TRANSFER_WRITE_BIT, XF, VK_ACCESS_2_TRANSFER_WRITE_BIT);
    const int er[4] = {0, 0, rect[2], rect[3]};
    *fsr = vk_fsr_record(cb, slot, enc, ef, rect[2], rect[3], er, full, to[0], to[1], (uint32_t)to[2], (uint32_t)to[3]);
    if (!*fsr) {
        VkImageBlit region = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .srcOffsets = {{0, 0, 0}, {rect[2], rect[3], 1}},
                              .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                              .dstOffsets = {{to[0], to[1], 0}, {to[0] + to[2], to[1] + to[3], 1}}};
        vkCmdBlitImage(cb, enc, VK_IMAGE_LAYOUT_GENERAL, full, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region, VK_FILTER_LINEAR);
    }
    g_scaler = *fsr ? 2 : rect[2] != to[2] || rect[3] != to[3];
    *hl = hudless_record(cb, slot, w, h, rect, to, *fsr);
    sync_barrier(cb, full, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL, XF, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                 ALL, RW);
    VkImage oi;
    VkImageView ov;
    if (overlay && vk_hdr_overlay_target(g_sc_ext.width, g_sc_ext.height, &oi, &ov)) {
        sync_barrier(cb, oi, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, ALL, RW,
                     VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                     VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
        VkRenderingAttachmentInfo ca = {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = ov,
                                        .imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                                        .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR, .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
                                        .clearValue = {.color = {.float32 = {0, 0, 0, 0}}}};
        VkRenderingInfo ri = {.sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = {{0, 0}, g_sc_ext}, .layerCount = 1,
                              .colorAttachmentCount = 1, .pColorAttachments = &ca};
        vkCmdBeginRendering(cb, &ri);
        menu_overlay_draw(cb);
        vkCmdEndRendering(cb);
        vk_hdr_overlay(cb);
    }
    sync_barrier(cb, full, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, ALL, RW, XF,
                 VK_ACCESS_2_TRANSFER_READ_BIT);
    VkImageBlit one = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                       .srcOffsets = {{0, 0, 0}, {(int)g_sc_ext.width, (int)g_sc_ext.height, 1}},
                       .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                       .dstOffsets = {{0, 0, 0}, {(int)g_sc_ext.width, (int)g_sc_ext.height, 1}}};
    vkCmdBlitImage(cb, full, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &one,
                   VK_FILTER_NEAREST);
    return 1;
}

// 《健身环大冒险》适配：上屏 blit 的过滤方式按源格式能力选择。
// Vulkan 规定 VK_FILTER_LINEAR 要求源格式的 optimalTilingFeatures 含
// VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT（VUID-vkCmdBlitImage-filter-02001）。
// 10-bit / 浮点格式在老驱动上缺这一位时，整条 vkCmdBlitImage 都是无效命令（无验证层时被
// 驱动丢弃），Swapchain 会保持 Clear 后的黑色。这里按格式缓存查询结果，不支持线性过滤就
// 退回 NEAREST；BLIT_SRC 缺失时直接打印警告（那种情况 blit 同样不会执行）。
static VkFilter present_blit_filter(VkFormat fmt) {
    static VkFormat cached_fmt;
    static VkFilter cached = VK_FILTER_LINEAR;
    if (fmt == cached_fmt) return cached;
    VkFormatProperties fp;
    vkGetPhysicalDeviceFormatProperties(vk_ctx()->phys, fmt, &fp);
    VkFormatFeatureFlags ff = fp.optimalTilingFeatures;
    VkFilter f = (ff & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT) ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    if (!(ff & VK_FORMAT_FEATURE_BLIT_SRC_BIT))
        rt_log("[HLE_WARN] present: VkFormat %d lacks VK_FORMAT_FEATURE_BLIT_SRC_BIT; the present blit is invalid on "
               "this driver", (int)fmt);
    else if (f != VK_FILTER_LINEAR)
        rt_log("[HLE_WARN] present: VkFormat %d has no linear filter feature; the present blit uses NEAREST", (int)fmt);
    cached_fmt = fmt, cached = f;
    return f;
}

// 《健身环大冒险》适配：源纹理回读只支持常见的 4 字节/texel 颜色格式（窗口纹理是 RGBA8/BGRA8/
// RGB10A2 之一，正好覆盖）。其他格式只跳过回读，不影响上屏。
static int src_texel4(VkFormat f) {
    switch (f) {
    case VK_FORMAT_R8G8B8A8_UNORM: case VK_FORMAT_R8G8B8A8_SRGB:
    case VK_FORMAT_B8G8R8A8_UNORM: case VK_FORMAT_B8G8R8A8_SRGB:
    case VK_FORMAT_A2B10G10R10_UNORM_PACK32: case VK_FORMAT_A2R10G10B10_UNORM_PACK32:
    case VK_FORMAT_B10G11R11_UFLOAT_PACK32: case VK_FORMAT_E5B9G9R9_UFLOAT_PACK32:
        return 1;
    default: return 0;
    }
}

// 宿主可见回读缓冲；容量按需增长（前 3 帧 64x64，整屏帧 1920x1080x4）。扩容时销毁旧缓冲。
// 一旦为整屏采样分配过，就保留到进程结束：只多占 ~8 MiB，省得在第 600/900 帧重复分配。
static int ensure_srcbuf(VkDeviceSize need) {
    VkCtx *c = vk_ctx();
    if (g_srcbuf && g_src_cap >= need) return g_srcptr != NULL;
    if (g_srcbuf) {
        vmaDestroyBuffer(c->vma, g_srcbuf, g_srcalloc);
        g_srcbuf = VK_NULL_HANDLE, g_srcalloc = NULL, g_srcptr = NULL, g_src_cap = 0;
    }
    VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = need,
                             .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT};
    VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST,
                                  .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT |
                                           VMA_ALLOCATION_CREATE_MAPPED_BIT};
    VmaAllocationInfo info;
    if (vmaCreateBuffer(c->vma, &bi, &ai, &g_srcbuf, &g_srcalloc, &info) != VK_SUCCESS) {
        g_srcbuf = VK_NULL_HANDLE;
        return 0;
    }
    g_srcptr = info.pMappedData;
    g_src_cap = need;
    return g_srcptr != NULL;
}

// 判断一个 4 字节 texel 里“非零 RGB”要看哪些位：RGBA8/BGRA8 在低 24 位；
// 10-10-10 和 11-11-10 打包格式的 RGB 在低 30 位（alpha 位不算，避免 A=1 被当成有画面）。
static uint32_t src_rgb_mask(VkFormat fmt) {
    return (fmt == VK_FORMAT_A2B10G10R10_UNORM_PACK32 || fmt == VK_FORMAT_A2R10G10B10_UNORM_PACK32 ||
            fmt == VK_FORMAT_B10G11R11_UFLOAT_PACK32 || fmt == VK_FORMAT_E5B9G9R9_UFLOAT_PACK32)
               ? 0x3FFFFFFFu
               : 0x00FFFFFFu;
}

// 统计回读区域里“RGB 非零”的 texel（前 3 帧的 64x64 中心小块）。
static void src_readback_note(VkFormat fmt) {
    const uint32_t *px = (const uint32_t *)g_srcptr;
    uint32_t mask = src_rgb_mask(fmt);
    uint32_t n = (uint32_t)(g_src_w * g_src_h), col = 0, first = 0, max_rgb = 0;
    for (uint32_t i = 0; i < n; i++) {
        uint32_t v = px[i] & mask;
        if (!v) continue;
        col++;
        if (!first) first = px[i];
        if (v > max_rgb) max_rgb = v;
    }
    rt_log("[HLE_INFO] present: src readback %dx%d at %d,%d vk_fmt=%d: %u/%u texels have non-zero RGB "
           "(first=0x%08x max_rgb=0x%08x)%s",
           g_src_w, g_src_h, g_src_x, g_src_y, (int)fmt, col, n, first, max_rgb,
           col ? "" : " -- the source image is black before the present blit");
}

// 《健身环大冒险》整屏回读：扫描整张 1920x1080 源纹理，统计非零 RGB 的 texel 数、最大值、
// 第一个非零像素的位置，以及 4x4 网格里每一格的非零计数。网格让“只在角落有文字/动画”的画面
// 也能一眼看出来（中心全黑、某角有值）。
static void src_fullframe_note(VkFormat fmt, uint32_t frame) {
    const uint32_t *px = (const uint32_t *)g_srcptr;
    uint32_t mask = src_rgb_mask(fmt);
    uint32_t w = (uint32_t)g_src_w, h = (uint32_t)g_src_h;
    uint64_t n = (uint64_t)w * h, col = 0;
    uint32_t max_rgb = 0, first = 0, fx = 0, fy = 0;
    uint32_t cell[4][4] = {{0}};
    for (uint32_t y = 0; y < h; y++) {
        uint32_t cy = h > 3 ? y * 4 / h : 0;   // 4x4 网格行（有内容就算一格）
        const uint32_t *row = px + (uint64_t)y * w;
        for (uint32_t x = 0; x < w; x++) {
            uint32_t v = row[x] & mask;
            if (!v) continue;
            if (!col) first = row[x], fx = x, fy = y;
            col++;
            if (v > max_rgb) max_rgb = v;
            cell[cy][w > 3 ? x * 4 / w : 0]++;
        }
    }
    rt_log("[HLE_INFO] present: frame=%u full-frame non-zero RGB=%llu/%llu max_rgb=%#08x first=(%u,%u) "
           "grid(4x4, top-left first)=%u %u %u %u | %u %u %u %u | %u %u %u %u | %u %u %u %u%s",
           frame, (unsigned long long)col, (unsigned long long)n, max_rgb, fx, fy,
           cell[0][0], cell[0][1], cell[0][2], cell[0][3], cell[1][0], cell[1][1], cell[1][2], cell[1][3],
           cell[2][0], cell[2][1], cell[2][2], cell[2][3], cell[3][0], cell[3][1], cell[3][2], cell[3][3],
           col ? "" : " -- the whole source image is black before the present blit");
}

static void present_image(VkImage src, VkImageLayout layout, VkFormat fmt, int w, int h, const int crop[4], int defer) {
    // 《健身环大冒险》适配：src == NULL 表示“没有新的游戏帧，只画宿主 UI（ImGui 菜单）”。
    // 这条路径不采样任何游戏纹理，避免游戏停帧后纹理已被释放导致悬空 VkImage；
    // 背景用黑色 Clear，随后仍然正常走 overlay + vkQueuePresentKHR，F1 菜单因此能立即上屏。
    int have_src = src != VK_NULL_HANDLE && w > 0 && h > 0;
    int general = have_src && layout == VK_IMAGE_LAYOUT_GENERAL;
    gfx_window_start();
    VkCtx *c = vk_ctx();
    plat_rmutex_lock(&g_pl);
    flip_locked();
    if (!g_sc || plat_cas32(&g_dirty, 0, 0)) {
        if (!wsys_minimized() && !create_swapchain() && !g_sc) {
            if (plat_xadd32(&g_present_skip_logs, 1) < 5)
                rt_log("[HLE_WARN] present: skipped frame=%u (swapchain creation failed, dirty=%d)", g_frame,
                       plat_cas32(&g_dirty, 0, 0));
            goto out;
        }
    }
    if (wsys_minimized() || !g_sc) {
        if (plat_xadd32(&g_present_skip_logs, 1) < 5)
            rt_log("[HLE_WARN] present: skipped frame=%u (minimized=%d swapchain=%p)", g_frame,
                   wsys_minimized(), (void *)g_sc);
        goto out;
    }

    unsigned slot = g_frame % FRAMES;
    if (vkWaitForFences(c->device, 1, &g_fence[slot], VK_TRUE, 5000000000ull) != VK_SUCCESS) {
        rt_log("gfx: present fence wait timed out");
        goto out;
    }
    uint32_t idx = 0;
    sc_fns(c->device);
    VkResult r = SC.acquire(c->device, g_sc, 1000000000ull, g_acquire[slot], VK_NULL_HANDLE, &idx);
    if (r == VK_ERROR_OUT_OF_DATE_KHR) {
        plat_xchg32(&g_dirty, 1);
        if (!create_swapchain()) goto out;
        r = SC.acquire(c->device, g_sc, 1000000000ull, g_acquire[slot], VK_NULL_HANDLE, &idx);
    }
    vk_device_fault_report(r);
    if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR) goto out;     // lost, not ready: skip the frame
    if (r == VK_SUBOPTIMAL_KHR) plat_xchg32(&g_dirty, 1);
    vkResetFences(c->device, 1, &g_fence[slot]);
    if (g_th_pending[slot]) {   // that fence has signalled: the thumbnail its submission wrote is complete
        g_th_tag[g_th_pending[slot] % (uint64_t)g_th_n] = g_th_pending[slot];
        g_th_pending[slot] = 0;
    }

    int cx = 0, cy = 0, cw = w, ch = h;
    if (!have_src) {
        // menu-only：没有游戏纹理，画面区域就是整个 swapchain（黑底由下面无条件 Clear）。
        cw = (int)g_sc_ext.width;
        ch = (int)g_sc_ext.height;
    } else {
        if (crop && crop[2] > 0 && crop[3] > 0) { cx = crop[0]; cy = crop[1]; cw = crop[2]; ch = crop[3]; }
        if (cx < 0) cx = 0;
        if (cy < 0) cy = 0;
        if (cx + cw > w) cw = w - cx;
        if (cy + ch > h) ch = h - cy;
    }
    window_settings_live();
    // The menu overlay: laid out before recording (its first frame starts the ImGui back end and uploads the font)
    const char *menu_shot = NULL;
    // HDR: the overlay draws into an RGBA8 image of ours (present_hdr), not into the HDR10 swapchain image
    int hdr = general && vk_hdr_active();
    MenuTarget mt = {c->instance, c->phys, c->device, c->gfx_family, c->gfx_queue,
                     hdr ? VK_FORMAT_R8G8B8A8_UNORM : g_sc_fmt, g_sc_ext.width, g_sc_ext.height, cw, ch, g_scaler};
    int overlay = g_sc_view[idx] &&
                  menu_overlay_frame(__atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED), &mt, &menu_shot);
    // 《健身环大冒险》适配：确认游戏帧真的到达宿主 Present，并记录菜单是否进入叠加绘制。
    // 如果日志里一直没有任何 present 行，说明游戏还没走到 nvnQueuePresentTexture（例如卡在存档初始化），
    // F1 菜单当然也没有 present 可以叠加；这不是 Swapchain 本身的问题。
    // 前 5 帧必打；之后每 5 秒至少打一行，这样“游戏很慢”和“游戏完全停住”在日志里能区分开。
    if (!have_src) {
        static volatile int32_t menu_present_logs;
        if (plat_xadd32(&menu_present_logs, 1) < 3)
            rt_log("[HLE_INFO] present: menu-only frame=%u swapchain=%ux%u menu_open=%d overlay=%d (game idle; F1 refresh)",
                   g_frame, g_sc_ext.width, g_sc_ext.height, menu_is_open(), overlay);
    } else {
        static uint64_t last_log_ns;
        uint64_t now = kern_now_ns();
        int32_t n = plat_xadd32(&g_present_ok_logs, 1);
        if (n < 5 || now - last_log_ns > 5000000000ull) {
            last_log_ns = now;
            rt_log("[HLE_INFO] present: frame=%u swapchain=%ux%u src_tex=%p src=%dx%d menu_open=%d overlay=%d",
                   g_frame, g_sc_ext.width, g_sc_ext.height, (void *)src, w, h, menu_is_open(), overlay);
        }
    }
    static char shot_now[600];
    if (!menu_shot && shot_pending) {
        memcpy(shot_now, shot_path, sizeof shot_now);
        shot_pending = 0;
        menu_shot = shot_now;
    }
    int cap = (g_capture || menu_shot) && ensure_capture_buffer();
    int thumb = g_th_n && ensure_thumbs();

    VkCommandBuffer cb = g_cb[slot];
    vkResetCommandBuffer(cb, 0);
    VkCommandBufferBeginInfo bi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                   .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    vkBeginCommandBuffer(cb, &bi);
    uint64_t crumb = __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED);
    vk_crumb(cb, VK_CRUMB_PRESENT, crumb);
    VkImage dst = g_sc_img[idx];
    sync_barrier(cb, dst, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_2_TRANSFER_BIT, 0,
                 VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
    const int rect[4] = {cx, cy, cw, ch};
    int to[4];   // where the picture goes in the swapchain image: {x, y, w, h}
    gfx_fit_rect(cw, ch, (int)g_sc_ext.width, (int)g_sc_ext.height, to);
    int fsr = 0, hl = 0, used_hdr = 0;
    if (hdr && (used_hdr = present_hdr(cb, slot, src, fmt, w, h, rect, to, overlay, dst, &fsr, &hl))) {
        overlay = 0;   // drawn into the HDR picture already
    } else {
    // 黑边 Clear；menu-only 没有游戏画面，也必须 Clear 成全黑再叠加菜单。
    if (!have_src || to[2] != (int)g_sc_ext.width || to[3] != (int)g_sc_ext.height) {
        VkClearColorValue black = {.float32 = {0, 0, 0, 1}};
        VkImageSubresourceRange all = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vkCmdClearColorImage(cb, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &black, 1, &all);
        sync_barrier(cb, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                     VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                     VK_ACCESS_2_TRANSFER_WRITE_BIT);
    }
    // FSR (XC3_UPSCALER) when the picture's rectangle is larger than the crop; else the bilinear blit
    fsr = general && vk_fsr_record(cb, slot, src, fmt, w, h, rect, dst, to[0], to[1], (uint32_t)to[2], (uint32_t)to[3]);
    if (have_src) g_scaler = fsr ? 2 : cw != to[2] || ch != to[3];
    hl = have_src && hudless_record(cb, slot, w, h, rect, to, fsr);
    if (!fsr && have_src) {
        if (general)   // a GENERAL source (vk_texture.c images): earlier submissions' writes become visible to the blit here
            sync_barrier(cb, src, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                         VK_ACCESS_2_MEMORY_WRITE_BIT, VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
        VkImageBlit region = {
            .srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .srcOffsets = {{cx, cy, 0}, {cx + cw, cy + ch, 1}},
            .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .dstOffsets = {{to[0], to[1], 0}, {to[0] + to[2], to[1] + to[3], 1}}};
        vkCmdBlitImage(cb, src, general ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst,
                       VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region, present_blit_filter(fmt));
        if (general)   // later submissions that write the source wait for the blit's read
            sync_barrier(cb, src, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_2_TRANSFER_BIT, 0,
                         VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, 0);
    }
    }
    // 《健身环大冒险》适配：全黑上屏诊断——前 3 帧把源图像中心 64x64 回读到宿主内存（只接受
    // 4 字节/texel 的常见颜色格式）。源图是 GENERAL 布局；这里再插一次 ALL_COMMANDS→TRANSFER
    // 的可见性/读权限屏障，HDR 的 compute 读之后也成立。
    int src_dbg = 0, full_dbg = 0;
    uint32_t frame_no = g_frame;   // 本次 Present 的帧号（与上面的 present: frame=... 日志一致）
    if (have_src && general && src_texel4(fmt) && readback_plan(frame_no, &full_dbg)) {
        int rw = full_dbg ? w : (w < 64 ? w : 64), rh = full_dbg ? h : (h < 64 ? h : 64);
        int rx = full_dbg ? 0 : (cx + cw / 2) - rw / 2, ry = full_dbg ? 0 : (cy + ch / 2) - rh / 2;
        if (!full_dbg) {
            if (rx < 0) rx = 0;
            if (ry < 0) ry = 0;
            if (rx + rw > w) rx = w - rw;
            if (ry + rh > h) ry = h - rh;
        }
        if (ensure_srcbuf((VkDeviceSize)rw * (VkDeviceSize)rh * 4)) {
            sync_barrier(cb, src, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                         VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT, VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                         VK_ACCESS_2_TRANSFER_READ_BIT);
            VkBufferImageCopy bc = {.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                                    .imageOffset = {rx, ry, 0}, .imageExtent = {(uint32_t)rw, (uint32_t)rh, 1}};
            vkCmdCopyImageToBuffer(cb, src, VK_IMAGE_LAYOUT_GENERAL, g_srcbuf, 1, &bc);
            // 和 blit 之后同样的屏障：后续提交对源纹理的写入必须等待这次诊断读完成。
            sync_barrier(cb, src, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_2_TRANSFER_BIT, 0,
                         VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, 0);
            g_src_w = rw, g_src_h = rh, g_src_x = rx, g_src_y = ry;
            src_dbg = full_dbg ? 2 : 1;
        }
    }
    // 《健身环大冒险》适配：前 5 次 Present 打印实际上屏路径：
    //   path=vkCmdBlitImage  直接用 vkCmdBlitImage 做传输/格式转换（默认 SDR 路径，没有 shader）；
    //   path=fsr / hdr       走了对应 compute 上屏路径；
    //   path=menu-only       这次没有游戏帧（F1 停帧刷新）。
    // 与 vk_backend.c 的 "present: src nvn_fmt=..." 行配合，可以区分：
    //   - 源纹理本身就是黑的（nvn_fmt/vk_fmt 与 gpu_owned 已给出）；
    //   - blit/格式/布局有问题（这里给出 path、源/目标 VkFormat 与源布局）。
    static volatile int32_t g_present_path_logs;
    if (plat_xadd32(&g_present_path_logs, 1) < 5)
        rt_log("[HLE_INFO] present: blit path=%s src=%p src_vk_fmt=%d dst_vk_fmt=%d layout=%s to=%d,%d %dx%d "
               "fsr=%d hdr=%d overlay=%d",
               !have_src ? "menu-only (no game image)" : used_hdr ? "hdr" : fsr ? "fsr" : "vkCmdBlitImage",
               (void *)src, (int)fmt, (int)g_sc_fmt, general ? "GENERAL" : "TRANSFER_SRC_OPTIMAL", to[0], to[1], to[2],
               to[3], fsr, used_hdr, overlay);
    // DLSS Frame Generation, once it had a HUD-less picture, gets one with every frame: a frame without (a loading
    // screen, a frame the upscaler did not draw) hands it the back buffer itself, which differs from itself nowhere. A
    // frame left untagged made DLSS-G read the last one's freed tag and crash (nvngx_dlssg.dll, an access at 0x48).
    if (have_src && !hl && g_hl && vk_fg_mode() == VK_FG_DLSS && g_hl_w == g_sc_ext.width && g_hl_h == g_sc_ext.height &&
        g_hl_fmt == g_sc_fmt) {
        const VkPipelineStageFlags2 XF = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
        sync_barrier(cb, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, XF,
                     VK_ACCESS_2_TRANSFER_WRITE_BIT, XF, VK_ACCESS_2_TRANSFER_READ_BIT);
        sync_barrier(cb, g_hl, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                     VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT, XF, VK_ACCESS_2_TRANSFER_WRITE_BIT);
        VkImageCopy cp = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                          .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                          .extent = {g_sc_ext.width, g_sc_ext.height, 1}};
        vkCmdCopyImage(cb, dst, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, g_hl, VK_IMAGE_LAYOUT_GENERAL, 1, &cp);
        sync_barrier(cb, g_hl, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL, XF, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                     VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_READ_BIT);
        sync_barrier(cb, dst, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, XF,
                     VK_ACCESS_2_TRANSFER_READ_BIT, XF, VK_ACCESS_2_TRANSFER_WRITE_BIT);
        hl = 1;
    }
    // last: the image's layout, and the stage and access of its last write, as each step leaves it
    VkImageLayout last = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    VkPipelineStageFlags2 last_stage = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
    VkAccessFlags2 last_write = VK_ACCESS_2_TRANSFER_WRITE_BIT;
    if (overlay) {
        sync_barrier(cb, dst, last, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, last_stage, last_write,
                     VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                     VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
        VkRenderingAttachmentInfo ca = {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = g_sc_view[idx],
                                        .imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                                        .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD, .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
        VkRenderingInfo ri = {.sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = {{0, 0}, g_sc_ext}, .layerCount = 1,
                              .colorAttachmentCount = 1, .pColorAttachments = &ca};
        vkCmdBeginRendering(cb, &ri);
        menu_overlay_draw(cb);
        vkCmdEndRendering(cb);
        last = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        last_stage = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
        last_write = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
    }
    if (cap) {
        sync_barrier(cb, dst, last, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, last_stage, last_write,
                     VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
        VkBufferImageCopy bc = {.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                                .imageExtent = {g_sc_ext.width, g_sc_ext.height, 1}};
        vkCmdCopyImageToBuffer(cb, dst, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, g_cap_buf, 1, &bc);
        last = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        last_stage = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
        last_write = 0;
    }
    if (thumb) {
        if (last != VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL)
            sync_barrier(cb, dst, last, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, last_stage, last_write,
                         VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
        last = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        last_stage = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
        last_write = 0;
        record_thumb(cb, dst, slot);
    }
    sync_barrier(cb, dst, last, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, last_stage, last_write, VK_PIPELINE_STAGE_2_NONE, 0);
    vk_crumb(cb, VK_CRUMB_PRESENT_END, crumb);
    vkEndCommandBuffer(cb);

    VkSemaphoreSubmitInfo wait = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, .semaphore = g_acquire[slot],
                                  .stageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT};
    VkSemaphoreSubmitInfo sig = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, .semaphore = g_render_done[idx],
                                 .stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT};
    VkCommandBufferSubmitInfo cbi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, .commandBuffer = cb};
    VkSubmitInfo2 si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2, .waitSemaphoreInfoCount = 1, .pWaitSemaphoreInfos = &wait,
                        .commandBufferInfoCount = 1, .pCommandBufferInfos = &cbi, .signalSemaphoreInfoCount = 1,
                        .pSignalSemaphoreInfos = &sig};
    vk_queue_lock();
    r = vkQueueSubmit2(c->gfx_queue, 1, &si, g_fence[slot]);
    vk_queue_unlock();
    if (r == VK_SUCCESS) {
        g_flip_on = 1;
        g_flip_idx = idx;
        g_flip_fg = g_fg_next;
        memcpy(g_flip_rect, to, sizeof to);
        // menu-only（黑底 + 菜单）帧不参与 DLSS Frame Generation：没有游戏画面可插帧。
        g_flip_allow = have_src && !menu_is_open();
        g_flip_hl = hl && !cfg_get("XC3_FG_NO_HUDLESS");   // (a test switch)
        if (!defer) flip_locked();
    } else {
        vk_device_fault_report(r);
        rt_log("gfx: present submit failed (%d)", (int)r);
    }
    g_frame++;
    if (src_dbg && r == VK_SUCCESS) {
        // 等这次提交完成再读回（命令缓冲引用着 g_srcbuf）。缓冲保留到进程结束：整屏采样一共只有
        // 第 300/600/900 三次，重复创建/销毁 8 MiB 缓冲没有意义。
        vkWaitForFences(c->device, 1, &g_fence[slot], VK_TRUE, 5000000000ull);
        vmaInvalidateAllocation(c->vma, g_srcalloc, 0, VK_WHOLE_SIZE);
        if (src_dbg == 2) src_fullframe_note(fmt, frame_no);
        else src_readback_note(fmt);
    }
    if (cap) {
        vkWaitForFences(c->device, 1, &g_fence[slot], VK_TRUE, 5000000000ull);
        vmaInvalidateAllocation(c->vma, g_cap_alloc, 0, VK_WHOLE_SIZE);
        g_cap_w = (int)g_sc_ext.width;
        g_cap_h = (int)g_sc_ext.height;
        g_cap_valid = 1;
        if (menu_shot) save_capture(menu_shot);
    }
out:
    plat_rmutex_unlock(&g_pl);
}

void vk_present_image(VkImage src, VkImageLayout layout, VkFormat fmt, int w, int h, const int crop[4]) {
    present_image(src, layout, fmt, w, h, crop, 0);
}

void vk_present_blit(VkImage src, VkImageLayout layout, VkFormat fmt, int w, int h, const int crop[4]) {
    present_image(src, layout, fmt, w, h, crop, 1);
}

// 《健身环大冒险》适配：游戏停帧时 F1 菜单的宿主 Present。
// 用 src == NULL 走 present_image 的 menu-only 分支：整屏 Clear 成黑色，再叠加 ImGui，
// 最后和正常帧一样由 present_main 调用 vk_sync_submit + vk_present_flip（内部 vkQueuePresentKHR）。
// 不读取游戏纹理，游戏停住/纹理释放时也能安全刷新。
void vk_present_menu_blit(void) {
    present_image(VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED, VK_FORMAT_UNDEFINED, 0, 0, NULL, 1);
}

void vk_present_frame_id(uint64_t id) {
    plat_rmutex_lock(&g_pl);
    g_fg_next = id;
    plat_rmutex_unlock(&g_pl);
}

void vk_present_flip(void) {
    plat_rmutex_lock(&g_pl);
    flip_locked();
    plat_rmutex_unlock(&g_pl);
}

void gfx_window_resize(int cw, int chh) {
    gfx_window_start();
    wsys_resize(cw, chh);
    plat_rmutex_lock(&g_pl);
    create_swapchain();
    plat_rmutex_unlock(&g_pl);
}

// Called by vk_shutdown before the device goes away; the window and its thread stay.
void gfx_window_release_vk(void) {
    VkCtx *c = vk_ctx();
    plat_rmutex_lock(&g_pl);
    if (c && g_started) {
        vk_queue_lock();
        if (vk_fg_mode() == VK_FG_DLSS) vk_sl_fg_release(c->device);
        else vkDeviceWaitIdle(c->device);
        vk_queue_unlock();
        g_flip_on = 0;   // its blit is done (device idle); the swapchain goes away unpresented
        menu_vk_release();
        vk_fsr_release();
        hudless_free();
        vk_tup_release();
        vk_fg_release();
        free_capture();
        free_thumbs();
        for (int i = 0; i < FRAMES; i++) {
            vkDestroySemaphore(c->device, g_acquire[i], NULL);
            vkDestroyFence(c->device, g_fence[i], NULL);
        }
        for (uint32_t i = 0; i < g_sc_n; i++) {
            vkDestroySemaphore(c->device, g_render_done[i], NULL);
            if (g_sc_view[i]) vkDestroyImageView(c->device, g_sc_view[i], NULL);
            g_sc_view[i] = VK_NULL_HANDLE;
        }
        if (g_pool) vkDestroyCommandPool(c->device, g_pool, NULL);
        if (g_sc && g_sc_fsr) vk_fg_fsr_swapchain_destroy(g_sc);
        else if (g_sc) sc_fns(c->device), SC.destroy(c->device, g_sc, NULL);
        if (g_surface) {   // through Streamline's proxy when the surface was made through it (gfx_window_win.c)
            PFN_vkDestroySurfaceKHR destroy = (PFN_vkDestroySurfaceKHR)vk_sl_instance_proc(c->instance, "vkDestroySurfaceKHR");
            (destroy ? destroy : vkDestroySurfaceKHR)(c->instance, g_surface, NULL);
        }
        g_sc = VK_NULL_HANDLE; g_surface = VK_NULL_HANDLE; g_pool = VK_NULL_HANDLE; g_sc_n = 0;
        SC.done = 0;       // a new device has its own proxies
        g_started = 0;     // the window and its thread stay; the next gfx_window_start makes a new surface
    }
    plat_rmutex_unlock(&g_pl);
}

void gfx_window_start(void) {
    plat_rmutex_lock(&g_start_lock);
    if (!g_started) {
        if (!vk_init()) rt_fatal("gfx: no usable Vulkan device (see the vk: lines above)");
        VkCtx *c = vk_ctx();
        static int opened;
        if (!opened && !(opened = wsys_open())) rt_fatal("gfx: window creation failed");
        g_surface = wsys_surface(c->instance);
        if (!g_surface) rt_fatal("gfx: no Vulkan surface for the window");

        VkCommandPoolCreateInfo pci = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
                                       .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, .queueFamilyIndex = c->gfx_family};
        vkCreateCommandPool(c->device, &pci, NULL, &g_pool);
        VkCommandBufferAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = g_pool,
                                          .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = FRAMES};
        vkAllocateCommandBuffers(c->device, &ai, g_cb);
        VkFenceCreateInfo fi = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, .flags = VK_FENCE_CREATE_SIGNALED_BIT};
        VkSemaphoreCreateInfo semi = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
        for (int i = 0; i < FRAMES; i++) {
            vkCreateFence(c->device, &fi, NULL, &g_fence[i]);
            vkCreateSemaphore(c->device, &semi, NULL, &g_acquire[i]);
        }
        g_frame = 0;
        g_started = 1;
        plat_rmutex_lock(&g_pl);
        create_swapchain();
        plat_rmutex_unlock(&g_pl);
        int cw = 0, ch = 0;
        wsys_client_size(&cw, &ch);
        rt_log("gfx: window %dx%d, swapchain %ux%u format %d", cw, ch, g_sc_ext.width, g_sc_ext.height, (int)g_sc_fmt);
    }
    plat_rmutex_unlock(&g_start_lock);
    vsync_ensure();
}
