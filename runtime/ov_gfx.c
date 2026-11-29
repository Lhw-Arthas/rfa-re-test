// Adapted from MacNativeGames games/totk/runtime/frontend.m (nn::vi, lines 345-359) and gfx_bridge.c (nv, lines
// 74-86) @ b75be8cf (MIT, Copyright (c) 2026 MacNativeGames contributors). The nvnBootstrapLoader stop takes the place
// of MacNativeGames' NVN entry (third_party/d2r_gfx/gfx/nvn/hle_nvn.c:115-118); no code of it is copied.
// Graphics bring-up:
//   nv::*        record the game's allocator callbacks and graphics work memory (guest addresses) for the NVN layer
//   nn::vi::*    display, layer and native window identities; the vsync event is bound here
//   nvnBootstrapLoader   the end of --boot (rt_boot_event "nvn"); otherwise the synthetic address of an NVN proc (nvn_procs.c)
#include <stdint.h>
#include <string.h>

#include "gfx.h"
#include "host.h"
#include "ov.h"
#include "platform/platform.h"

#define VI_R_INVALID 0xf601u   // MacNativeGames' result for a call on an unknown display or layer

static OvNvState nv;
static PlatMutex lock = PLAT_MUTEX_INIT;

const OvNvState *ov_nv_state(void) { return &nv; }

static void set_allocator(Cpu *c, OvNvAllocator *a) {
    OvNvAllocator v = {arg_x(c, 0), arg_x(c, 1), arg_x(c, 2), arg_x(c, 3)};
    plat_mutex_lock(&lock);
    *a = v;
    plat_mutex_unlock(&lock);
    // 《健身环大冒险》适配：把游戏注册的分配器回调也打印出来，便于确认 nv 初始化是否完整。
    rt_log("[HLE_INFO] nv allocator callbacks: alloc=%#llx free=%#llx realloc=%#llx user=%#llx",
           (unsigned long long)v.alloc, (unsigned long long)v.free, (unsigned long long)v.realloc,
           (unsigned long long)v.user);
}

// void nv::SetGraphicsAllocator(AllocateFunction, FreeFunction, ReallocateFunction, void *user)
static void ov_graphics_allocator(Cpu *c) { set_allocator(c, &nv.graphics); }
// void nv::SetGraphicsDevtoolsAllocator(AllocateFunction, FreeFunction, ReallocateFunction, void *user)
static void ov_devtools_allocator(Cpu *c) { set_allocator(c, &nv.devtools); }

// void nv::InitializeGraphics(void *memory, size_t size)
static void ov_initialize_graphics(Cpu *c) {
    uint64_t mem = arg_x(c, 0), size = arg_x(c, 1);
    if (!mem || !size) rt_fatal("nv::InitializeGraphics: no graphics work memory (%#llx, %#llx)", (unsigned long long)mem,
                                (unsigned long long)size);
    plat_mutex_lock(&lock);
    nv.memory = mem;
    nv.memory_size = size;
    nv.initialized = 1;
    plat_mutex_unlock(&lock);
    rt_log("nv: graphics work memory %#llx+%#llx recorded", (unsigned long long)mem,
           (unsigned long long)size);
}

// ---- nn::vi: the identities are small zeroed blocks in the guest-visible kernel region, in case SDK code reads them
static int vi_ready;
static void *display, *layer, *window;

// void nn::vi::Initialize()
static void ov_vi_initialize(Cpu *c) {
    (void)c;
    plat_mutex_lock(&lock);
    if (!display) {
        display = mem_kernel_alloc(64, 16);
        layer = mem_kernel_alloc(64, 16);
        window = mem_kernel_alloc(64, 16);
    }
    vi_ready = 1;
    plat_mutex_unlock(&lock);
    // 《健身环大冒险》适配：打印一次占位对象地址，确认 SDK 确实调用了 Initialize。
    static int logged;
    if (!__atomic_exchange_n(&logged, 1, __ATOMIC_RELAXED))
        rt_log("[HLE_INFO] nn::vi::Initialize: display=%p layer=%p window=%p", display, layer, window);
}

static int vi_up(void) {
    plat_mutex_lock_shared(&lock);
    int r = vi_ready;
    plat_mutex_unlock_shared(&lock);
    return r;
}

// 《健身环大冒险》适配：如果 SDK 没有调用 nn::vi::Initialize（或调用的符号名与我们的 override 不同），
// 原来的 OpenDefaultDisplay/CreateLayer/GetNativeWindow 会返回 VI_R_INVALID 且不写 out，游戏随后拿到
// 0 并在 [0+0x20] 崩溃。这里在第一次使用 vi 时惰性创建占位对象，保证输出指针非空。
static void vi_ensure(void) {
    if (vi_up()) return;
    rt_log("[HLE_WARN] nn::vi used before Initialize; creating placeholder display/layer/window");
    ov_vi_initialize(NULL);
}

// Result nn::vi::OpenDefaultDisplay(Display **out)
static void ov_open_display(Cpu *c) {
    void **out = arg_p(c, 0);
    if (!out) {
        rt_log("[HLE_WARN] nn::vi::OpenDefaultDisplay: NULL out pointer");
        ret_x(c, VI_R_INVALID);
        return;
    }
    vi_ensure();
    *out = display;
    static int logged;
    if (!__atomic_exchange_n(&logged, 1, __ATOMIC_RELAXED))
        rt_log("[HLE_INFO] nn::vi::OpenDefaultDisplay -> display %p", display);
    ret_x(c, 0);
}

// Result nn::vi::CreateLayer(Layer **out, Display *display)
static void ov_create_layer(Cpu *c) {
    void **out = arg_p(c, 0);
    if (!out) {
        rt_log("[HLE_WARN] nn::vi::CreateLayer: NULL out pointer");
        ret_x(c, VI_R_INVALID);
        return;
    }
    vi_ensure();
    if (arg_p(c, 1) != display)
        rt_log("[HLE_WARN] nn::vi::CreateLayer: display %p is not the host display %p; returning the placeholder layer",
               arg_p(c, 1), display);
    *out = layer;
    static int logged;
    if (!__atomic_exchange_n(&logged, 1, __ATOMIC_RELAXED))
        rt_log("[HLE_INFO] nn::vi::CreateLayer -> layer %p", layer);
    ret_x(c, 0);
}

// Result nn::vi::GetNativeWindow(void **out, Layer *layer): a placeholder the NVN layer recognises
static void ov_native_window(Cpu *c) {
    void **out = arg_p(c, 0);
    if (!out) {
        rt_log("[HLE_WARN] nn::vi::GetNativeWindow: NULL out pointer");
        ret_x(c, VI_R_INVALID);
        return;
    }
    vi_ensure();
    if (arg_p(c, 1) != layer)
        rt_log("[HLE_WARN] nn::vi::GetNativeWindow: layer %p is not the host layer %p; returning the placeholder window",
               arg_p(c, 1), layer);
    *out = window;
    static int logged;
    if (!__atomic_exchange_n(&logged, 1, __ATOMIC_RELAXED))
        rt_log("[HLE_INFO] nn::vi::GetNativeWindow -> native window %p", window);
    ret_x(c, 0);
}

// Result nn::vi::GetDisplayVsyncEvent(os::SystemEventType *event, Display *display): auto-clear system event
static void ov_vsync_event(Cpu *c) {
    uint64_t ev = arg_x(c, 0);
    if (!ev) {
        rt_log("[HLE_WARN] nn::vi::GetDisplayVsyncEvent: NULL event pointer");
        ret_x(c, VI_R_INVALID);
        return;
    }
    vi_ensure();
    if (arg_p(c, 1) != display)
        rt_log("[HLE_WARN] nn::vi::GetDisplayVsyncEvent: display %p is not the host display %p; binding anyway",
               arg_p(c, 1), display);
    kern_bind_system_event(c, ev, 1);
    gfx_vsync_bind(ev);
    ret_x(c, 0);
}

// 《健身环大冒险》适配：SetLayer*/SetDisplay*/Close*/Destroy*/Finalize 等只要求 Result 0 的接口，
// 统一做安全 no-op，避免落到依赖 vi:u 服务的真实 SDK 代码。
static void ov_vi_noop(Cpu *c) {
    static int logged;
    if (!__atomic_exchange_n(&logged, 1, __ATOMIC_RELAXED))
        rt_log("[HLE_INFO] nn::vi setter/lifecycle no-op stub called (XC3_TRACE=hle names it)");
    ret_x(c, 0);
}

// 未知 vi 接口：打印实际 mangled 名并返回 0。这样即使某个旧版变体没有专门的实现，
// 也不会进入真实 SDK 的空服务对象导致 [NULL+0x20] 崩溃；日志会直接给出还需要补的名字。
static void ov_vi_generic(Cpu *c) {
    rt_log("[HLE_WARN] nn::vi generic stub: %s -> 0", hostfn_name(c->pc));
    ret_x(c, 0);
}

// Result nn::vi::GetDisplayResolution(int *w, int *h, Display *d) 及其 Logical 变体
static void ov_display_resolution(Cpu *c) {
    int *w = arg_p(c, 0), *h = arg_p(c, 1);
    if (w) *w = 1280;
    if (h) *h = 720;
    static int logged;
    if (!__atomic_exchange_n(&logged, 1, __ATOMIC_RELAXED))
        rt_log("[HLE_INFO] nn::vi::GetDisplayResolution -> 1280x720");
    ret_x(c, 0);
}

// loader resolve() 的精确 HOST_OVERRIDE 未命中时调用。用 mangled 名子串匹配自由函数，
// 覆盖 Ring Fit 旧/新 SDK 的参数类型差异；不会误匹配 nn::vi::Layer 的成员函数。
GuestFn ov_gfx_alias(const char *name) {
    if (!strstr(name, "2nn2vi")) return NULL;
    if (strstr(name, "2nn2vi15GetNativeWindow")) return ov_native_window;
    if (strstr(name, "2nn2vi11CreateLayer")) return ov_create_layer;
    if (strstr(name, "2nn2vi18OpenDefaultDisplay")) return ov_open_display;
    if (strstr(name, "2nn2vi20GetDisplayVsyncEvent")) return ov_vsync_event;
    if (strstr(name, "2nn2vi10Initialize")) return ov_vi_initialize;
    if (strstr(name, "2nn2vi20GetDisplayResolution") || strstr(name, "2nn2vi27GetDisplayLogicalResolution"))
        return ov_display_resolution;
    if (strstr(name, "SetLayer") || strstr(name, "SetDisplay") || strstr(name, "Close") ||
        strstr(name, "Destroy") || strstr(name, "Finalize") || strstr(name, "Initialize"))
        return ov_vi_noop;
    return ov_vi_generic;
}

// void *nvnBootstrapLoader(const char *name): the first NVN call
static void ov_nvn_bootstrap(Cpu *c) {
    const char *name = arg_p(c, 0);
    if (!name) name = "(null)";
    static int32_t first = 1;
    if (rt_config()->boot && plat_xchg32(&first, 0)) rt_boot_event("nvn", c, name);   // ends --boot; returns
                                                                                                // when --seconds goes on
    ret_x(c, nvn_proc_address(name));
}

// The NVN procs need their synthetic addresses before hostfn_seal; the loader seals at the end of rt_boot, so the
// registration runs at start-up instead of through boot.c.
__attribute__((constructor)) static void ov_nvn_procs_register(void) { nvn_procs_register(); }

HOST_OVERRIDE("_ZN2nv20SetGraphicsAllocatorEPFPvmmS0_EPFvS0_S0_EPFS0_S0_mS0_ES0_", ov_graphics_allocator);
HOST_OVERRIDE("_ZN2nv18InitializeGraphicsEPvm", ov_initialize_graphics);
HOST_OVERRIDE("_ZN2nv28SetGraphicsDevtoolsAllocatorEPFPvmmS0_EPFvS0_S0_EPFS0_S0_mS0_ES0_", ov_devtools_allocator);
HOST_OVERRIDE("_ZN2nn2vi10InitializeEv", ov_vi_initialize);
HOST_OVERRIDE("_ZN2nn2vi18OpenDefaultDisplayEPPNS0_7DisplayE", ov_open_display);
HOST_OVERRIDE("_ZN2nn2vi11CreateLayerEPPNS0_5LayerEPNS0_7DisplayE", ov_create_layer);
HOST_OVERRIDE("_ZN2nn2vi15GetNativeWindowEPPvPNS0_5LayerE", ov_native_window);
HOST_OVERRIDE("_ZN2nn2vi20GetDisplayVsyncEventEPNS_2os15SystemEventTypeEPNS0_7DisplayE", ov_vsync_event);
HOST_OVERRIDE("nvnBootstrapLoader", ov_nvn_bootstrap);
