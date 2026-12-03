// 《健身环大冒险》独立账号管理面板。
//
// 这是 F1 设置菜单之外的独立窗口：设置菜单 Menu 页的“账号管理”按钮打开它；
// 首次启动没有任何用户时，HLE 的 load_uid() 也会强制打开创建视图并阻塞游戏。
// 面板只通过 account.h 的存储接口读写 users.json / avatars/<uid>.png，不直接接触
// 存档目录；存档目录由 fs_host.c 按 Uid 动态挂载。
//
// 线程：所有 ImGui 绘制与头像纹理上传都在 Present 线程；g_active / g_blocking
// 是 atomic，供 Guest 线程的 account_ui_require_creation() 设置。
#include <atomic>
#include <float.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "imgui.h"
#include "backends/imgui_impl_vulkan.h"

#include "account.h"
#include "ui/account_ui.h"
#include "ui/menu.h"

extern "C" {
// platform.h 是纯 C 头文件；从 C++ 包含时必须放在 extern "C" 里，否则
// plat_* 会被当成 C++ 函数声明，和 platform/win32.c 的定义对不上（链接错误）。
#include "platform/platform.h"
void rt_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void vk_queue_lock(void);
void vk_queue_unlock(void);
}

// ---- 面板状态 --------------------------------------------------------------
enum { MODE_LIST, MODE_FORM };

static std::atomic<int> g_active{0};        // 面板处于显示状态
static std::atomic<int> g_blocking{0};      // 首次启动：不能关闭，创建用户后放行游戏
static std::atomic<int> g_force_create{0};  // 下一帧进入创建视图
static std::atomic<int> g_draft_font_rev{0};

static int g_mode = MODE_LIST;
static int g_edit;                          // 表单正在编辑已有用户（否则是新建）
static uint64_t g_edit_uid[2];
static char g_name[128];
static int g_preset;
static int g_custom;                        // 表单当前头像是否为导入图片
static int g_avatar_touched;                // 用户改过头像（决定保存时 PRESET/IMAGE/KEEP）
static uint8_t *g_draft_rgba;
static int g_draft_w, g_draft_h;
static unsigned g_draft_ver;                // 表单头像纹理版本
static int g_form_ready;
static int g_focus_panel;   // 下一次绘制时把键盘/手柄导航焦点交给账号窗口
static char g_error[256];

static int g_del_open;
static int g_del_request;   // 本帧请求在账号窗口层打开删除确认（不能在卡片子窗口里 OpenPopup）
static uint64_t g_del_uid[2];
static char g_del_name[ACCOUNT_NAME_CAP];
static bool g_del_save;

// 游戏内“新建用户”：ShowUserCreator 在 Guest 线程阻塞，Present 线程画创建面板。
static std::atomic<int> g_game_create{0};
static PlatMutex g_creator_lock = PLAT_MUTEX_INIT;
static PlatCond g_creator_cv = PLAT_COND_INIT;
static int g_creator_done, g_creator_result;
static void creator_finish(int created);

// 导入图片：文件选择框与 WIC 解码放到独立线程，Present 线程继续绘制。
// 直接在 Present 线程弹模态框会让游戏停帧数秒，并触发 vk timeline 校验崩溃。
enum { IMPORT_IDLE, IMPORT_RUNNING, IMPORT_READY, IMPORT_FAILED, IMPORT_CANCELLED };
static PlatMutex g_import_lock = PLAT_MUTEX_INIT;
static int g_import_state;
static uint8_t *g_import_rgba;
static int g_import_w, g_import_h;

static char g_last_font_name[ACCOUNT_NAME_CAP];

// ---- Vulkan 纹理缓存 -------------------------------------------------------
// kind 1 = 用户头像（按 Uid 区分），kind 2 = 表单里的草稿头像。
struct AvatarTex {
    int used, kind;
    int stale;   // 本帧已经提交过引用：下一帧、队列空闲后再销毁
    uint64_t lo, hi;
    unsigned ver;
    VkImage image;
    VkDeviceMemory mem;
    VkImageView view;
    VkSampler sampler;
    VkDescriptorSet ds;
};

static AvatarTex g_tex[ACCOUNT_MAX_USERS + 1];
static VkDevice g_tex_dev;
static unsigned g_tex_ver;    // 用户头像纹理对应的 account_store_avatar_version
static const MenuTarget *g_target;

static void tex_destroy(AvatarTex *x) {
    if (!x->used) return;
    if (x->ds) ImGui_ImplVulkan_RemoveTexture(x->ds);
    if (g_tex_dev) {
        if (x->sampler) vkDestroySampler(g_tex_dev, x->sampler, NULL);
        if (x->view) vkDestroyImageView(g_tex_dev, x->view, NULL);
        if (x->image) vkDestroyImage(g_tex_dev, x->image, NULL);
        if (x->mem) vkFreeMemory(g_tex_dev, x->mem, NULL);
    }
    memset(x, 0, sizeof *x);
}

// 标记为“下一帧销毁”。不能在当前帧直接销毁：ImGui 的 draw data 里可能还有
// 引用这张纹理的命令，重建草稿头像/删除用户时尤其明显。
static void tex_clear(int kind) {
    for (auto &x : g_tex)
        if (x.used && !x.stale && (kind < 0 || x.kind == kind)) x.stale = 1;
}

// 在 Present 线程布局开头调用：上一帧的绘制已经提交，queue idle 后销毁陈旧纹理。
static void tex_flush_stale(void) {
    int any = 0;
    for (const auto &x : g_tex) any |= x.used && x.stale;
    if (!any) return;
    if (g_target && g_target->queue) {
        vk_queue_lock();
        vkQueueWaitIdle(g_target->queue);
        vk_queue_unlock();
    }
    for (auto &x : g_tex)
        if (x.used && x.stale) tex_destroy(&x);
}

extern "C" void account_ui_vk_release(void) {
    // vk_down 在设备空闲后才调用这里（Format 变化前 vkQueueWaitIdle，退出前 vkDeviceWaitIdle）。
    for (auto &x : g_tex) tex_destroy(&x);
    g_tex_dev = VK_NULL_HANDLE;
    g_tex_ver = 0;
    g_draft_ver = 0;
}

static uint32_t mem_type_index(const MenuTarget *t, uint32_t bits, VkMemoryPropertyFlags want) {
    VkPhysicalDeviceMemoryProperties mp;
    vkGetPhysicalDeviceMemoryProperties(t->phys, &mp);
    for (uint32_t i = 0; i < mp.memoryTypeCount; i++)
        if ((bits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & want) == want) return i;
    return UINT32_MAX;
}

// 把 RGBA 像素上传成一张可采样的纹理，并注册给 ImGui。失败返回 VK_NULL_HANDLE；
// 成功时把 Vulkan 资源句柄交给调用方保存，供 account_ui_vk_release 销毁。
static VkDescriptorSet tex_upload(const uint8_t *px, int w, int h, VkImage *out_image, VkDeviceMemory *out_mem,
                                  VkImageView *out_view, VkSampler *out_sampler) {
    const MenuTarget *t = g_target;
    *out_image = VK_NULL_HANDLE;
    *out_mem = VK_NULL_HANDLE;
    *out_view = VK_NULL_HANDLE;
    *out_sampler = VK_NULL_HANDLE;
    if (!t || !t->device || !px || w <= 0 || h <= 0) return VK_NULL_HANDLE;
    VkDevice dev = t->device;
    VkImage image = VK_NULL_HANDLE;
    VkDeviceMemory mem = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
    VkSampler sampler = VK_NULL_HANDLE;
    VkBuffer staging = VK_NULL_HANDLE;
    VkDeviceMemory staging_mem = VK_NULL_HANDLE;
    VkCommandPool pool = VK_NULL_HANDLE;
    VkCommandBuffer cb = VK_NULL_HANDLE;
    VkDescriptorSet ds = VK_NULL_HANDLE;
    VkDeviceSize bytes = (VkDeviceSize)w * (VkDeviceSize)h * 4;

    do {
        VkImageCreateInfo ici = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        ici.imageType = VK_IMAGE_TYPE_2D;
        ici.format = VK_FORMAT_R8G8B8A8_UNORM;
        ici.extent = {(uint32_t)w, (uint32_t)h, 1};
        ici.mipLevels = 1;
        ici.arrayLayers = 1;
        ici.samples = VK_SAMPLE_COUNT_1_BIT;
        ici.tiling = VK_IMAGE_TILING_OPTIMAL;
        ici.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        ici.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        if (vkCreateImage(dev, &ici, NULL, &image) != VK_SUCCESS) break;
        VkMemoryRequirements req;
        vkGetImageMemoryRequirements(dev, image, &req);
        VkMemoryAllocateInfo mai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        mai.allocationSize = req.size;
        mai.memoryTypeIndex = mem_type_index(t, req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        if (mai.memoryTypeIndex == UINT32_MAX || vkAllocateMemory(dev, &mai, NULL, &mem) != VK_SUCCESS) break;
        if (vkBindImageMemory(dev, image, mem, 0) != VK_SUCCESS) break;

        VkBufferCreateInfo bci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        bci.size = bytes;
        bci.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
        bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        if (vkCreateBuffer(dev, &bci, NULL, &staging) != VK_SUCCESS) break;
        vkGetBufferMemoryRequirements(dev, staging, &req);
        mai.allocationSize = req.size;
        mai.memoryTypeIndex = mem_type_index(t, req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                                                     VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        if (mai.memoryTypeIndex == UINT32_MAX || vkAllocateMemory(dev, &mai, NULL, &staging_mem) != VK_SUCCESS) break;
        if (vkBindBufferMemory(dev, staging, staging_mem, 0) != VK_SUCCESS) break;
        void *map = NULL;
        if (vkMapMemory(dev, staging_mem, 0, bytes, 0, &map) != VK_SUCCESS) break;
        memcpy(map, px, (size_t)bytes);
        vkUnmapMemory(dev, staging_mem);

        VkCommandPoolCreateInfo pci = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
        pci.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
        pci.queueFamilyIndex = t->queue_family;
        if (vkCreateCommandPool(dev, &pci, NULL, &pool) != VK_SUCCESS) break;
        VkCommandBufferAllocateInfo cbi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        cbi.commandPool = pool;
        cbi.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        cbi.commandBufferCount = 1;
        if (vkAllocateCommandBuffers(dev, &cbi, &cb) != VK_SUCCESS) break;
        VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        if (vkBeginCommandBuffer(cb, &bi) != VK_SUCCESS) break;

        VkImageMemoryBarrier barrier = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        barrier.srcAccessMask = 0;
        barrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        barrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.image = image;
        barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0,
                             0, NULL, 0, NULL, 1, &barrier);
        VkBufferImageCopy region = {0};
        region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        region.imageExtent = {(uint32_t)w, (uint32_t)h, 1};
        vkCmdCopyBufferToImage(cb, staging, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
        barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        barrier.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0,
                             0, NULL, 0, NULL, 1, &barrier);
        if (vkEndCommandBuffer(cb) != VK_SUCCESS) break;

        vk_queue_lock();
        VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO};
        si.commandBufferCount = 1;
        si.pCommandBuffers = &cb;
        VkResult sr = vkQueueSubmit(t->queue, 1, &si, VK_NULL_HANDLE);
        if (sr == VK_SUCCESS) sr = vkQueueWaitIdle(t->queue);
        vk_queue_unlock();
        if (sr != VK_SUCCESS) break;

        VkImageViewCreateInfo vci = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        vci.image = image;
        vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
        vci.format = VK_FORMAT_R8G8B8A8_UNORM;
        vci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        if (vkCreateImageView(dev, &vci, NULL, &view) != VK_SUCCESS) break;

        VkSamplerCreateInfo sci = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
        sci.magFilter = VK_FILTER_LINEAR;
        sci.minFilter = VK_FILTER_LINEAR;
        sci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
        sci.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        sci.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        sci.maxLod = 0;
        if (vkCreateSampler(dev, &sci, NULL, &sampler) != VK_SUCCESS) break;
        ds = ImGui_ImplVulkan_AddTexture(sampler, view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    } while (0);

    if (pool) vkDestroyCommandPool(dev, pool, NULL);
    if (staging) vkDestroyBuffer(dev, staging, NULL);
    if (staging_mem) vkFreeMemory(dev, staging_mem, NULL);
    if (!ds) {
        if (sampler) vkDestroySampler(dev, sampler, NULL);
        if (view) vkDestroyImageView(dev, view, NULL);
        if (image) vkDestroyImage(dev, image, NULL);
        if (mem) vkFreeMemory(dev, mem, NULL);
        return VK_NULL_HANDLE;
    }
    *out_image = image;
    *out_mem = mem;
    *out_view = view;
    *out_sampler = sampler;
    return ds;
}

static AvatarTex *tex_slot(int kind, const uint64_t uid[2]) {
    for (auto &x : g_tex)
        if (x.used && !x.stale && x.kind == kind && x.lo == (uid ? uid[0] : 0) && x.hi == (uid ? uid[1] : 0)) return &x;
    for (auto &x : g_tex)
        if (!x.used) return &x;
    return nullptr;
}

static void tex_store(AvatarTex *x, int kind, const uint64_t uid[2], unsigned ver) {
    memset(x, 0, sizeof *x);
    x->used = 1;
    x->kind = kind;
    x->lo = uid ? uid[0] : 0;
    x->hi = uid ? uid[1] : 0;
    x->ver = ver;
}

static VkDescriptorSet user_texture(const AccountUser &u, unsigned ver) {
    if (!g_tex_dev) return VK_NULL_HANDLE;
    for (auto &x : g_tex)
        if (x.used && x.kind == 1 && x.lo == u.lo && x.hi == u.hi && x.ver == ver) return x.ds;
    uint64_t uid[2] = {u.lo, u.hi};
    uint8_t *px = NULL;
    int w = 0, h = 0;
    if (!account_store_avatar_rgba(uid, &px, &w, &h) || !px) return VK_NULL_HANDLE;
    VkImage image = VK_NULL_HANDLE;
    VkDeviceMemory mem = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
    VkSampler sampler = VK_NULL_HANDLE;
    VkDescriptorSet ds = tex_upload(px, w, h, &image, &mem, &view, &sampler);
    free(px);
    if (!ds) return VK_NULL_HANDLE;
    AvatarTex *x = tex_slot(1, uid);
    if (!x) {
        ImGui_ImplVulkan_RemoveTexture(ds);
        vkDestroySampler(g_tex_dev, sampler, NULL);
        vkDestroyImageView(g_tex_dev, view, NULL);
        vkDestroyImage(g_tex_dev, image, NULL);
        vkFreeMemory(g_tex_dev, mem, NULL);
        return VK_NULL_HANDLE;
    }
    tex_store(x, 1, uid, ver);
    x->ds = ds;
    x->image = image;
    x->mem = mem;
    x->view = view;
    x->sampler = sampler;
    return ds;
}

static void draw_placeholder(float size, int preset) {
    ImVec2 p = ImGui::GetCursorScreenPos();
    ImGui::Dummy(ImVec2(size, size));
    float c[4];
    account_store_preset_color(preset, c);
    ImU32 bg = ImGui::ColorConvertFloat4ToU32(ImVec4(c[0], c[1], c[2], 1));
    ImDrawList *dl = ImGui::GetWindowDrawList();
    dl->AddRectFilled(p, ImVec2(p.x + size, p.y + size), bg, size * 0.12f);
    dl->AddCircle(ImVec2(p.x + size * 0.5f, p.y + size * 0.5f), size * 0.34f, IM_COL32(255, 255, 255, 235), 40,
                  size * 0.075f);
}

static void draw_avatar(const AccountUser *u, float size, int kind, int preset, unsigned ver) {
    VkDescriptorSet ds = VK_NULL_HANDLE;
    if (kind == 1 && u) ds = user_texture(*u, ver);
    else if (kind == 2 && g_draft_rgba) {
        AvatarTex *x = tex_slot(2, NULL);
        if (x && x->used && x->ver != g_draft_ver) {
            x->stale = 1;   // 旧的草稿纹理不再使用，下一帧统一销毁
            x = tex_slot(2, NULL);
        }
        if (x && x->used && x->ver == g_draft_ver) ds = x->ds;
        if (!ds && x) {
            VkImage image = VK_NULL_HANDLE;
            VkDeviceMemory mem = VK_NULL_HANDLE;
            VkImageView view = VK_NULL_HANDLE;
            VkSampler sampler = VK_NULL_HANDLE;
            ds = tex_upload(g_draft_rgba, g_draft_w, g_draft_h, &image, &mem, &view, &sampler);
            if (ds) {
                tex_store(x, 2, NULL, g_draft_ver);
                x->ds = ds;
                x->image = image;
                x->mem = mem;
                x->view = view;
                x->sampler = sampler;
            }
        }
    }
    if (ds) ImGui::Image((ImTextureID)(uintptr_t)ds, ImVec2(size, size));
    else draw_placeholder(size, preset);
}

// ---- 字体用的用户名文本 ----------------------------------------------------
static int has_non_ascii(const char *s) {
    for (const unsigned char *p = (const unsigned char *)s; *p; p++)
        if (*p >= 0x80) return 1;
    return 0;
}

static void note_font_name(const char *name) {
    if (!name) name = "";
    if (!strcmp(g_last_font_name, name)) return;
    snprintf(g_last_font_name, sizeof g_last_font_name, "%s", name);
    if (has_non_ascii(name)) g_draft_font_rev.fetch_add(1, std::memory_order_relaxed);
}

extern "C" int account_ui_font_revision(void) {
    return (int)(account_store_font_version() + (unsigned)g_draft_font_rev.load(std::memory_order_relaxed));
}

extern "C" const char *account_ui_font_names(void) {
    static char buf[2048];
    account_store_font_text(buf, sizeof buf);
    if (g_active.load(std::memory_order_relaxed) && g_name[0] && has_non_ascii(g_name)) {
        size_t used = strlen(buf);
        if (used + strlen(g_name) + 2 < sizeof buf) {
            if (used) buf[used++] = ' ';
            snprintf(buf + used, sizeof buf - used, "%s", g_name);
        }
    }
    return buf;
}

// ---- 打开/关闭 -------------------------------------------------------------
extern "C" int account_ui_active(void) { return g_active.load(std::memory_order_acquire); }
extern "C" int account_ui_blocking(void) { return g_blocking.load(std::memory_order_acquire); }

extern "C" void account_ui_require_creation(void) {
    g_game_create.store(0, std::memory_order_release);
    g_active.store(1, std::memory_order_release);
    g_blocking.store(1, std::memory_order_release);
    g_force_create.store(1, std::memory_order_release);
    g_focus_panel = 1;
    g_mode = MODE_LIST;
    g_form_ready = 0;
    menu_account_open();
}

extern "C" void account_ui_open(void) {
    g_game_create.store(0, std::memory_order_release);
    g_active.store(1, std::memory_order_release);
    g_blocking.store(0, std::memory_order_release);
    g_force_create.store(0, std::memory_order_release);
    g_focus_panel = 1;
    g_mode = MODE_LIST;
    g_form_ready = 0;
    g_error[0] = 0;
}

extern "C" void account_ui_close(void) {
    if (g_blocking.load(std::memory_order_acquire)) return;   // 首次启动必须建完用户
    if (g_game_create.load(std::memory_order_acquire)) {
        // 游戏内“新建用户”：关闭等同于取消，必须唤醒阻塞的 Guest 线程。
        creator_finish(0);
        return;
    }
    g_active.store(0, std::memory_order_release);
    g_mode = MODE_LIST;
    g_form_ready = 0;
    free(g_draft_rgba);
    g_draft_rgba = NULL;
    g_draft_w = g_draft_h = 0;
    g_draft_ver++;
    tex_clear(2);
    g_error[0] = 0;
}

// ---- 表单 ------------------------------------------------------------------
static void draft_clear(void) {
    free(g_draft_rgba);
    g_draft_rgba = NULL;
    g_draft_w = g_draft_h = 0;
    g_draft_ver++;
    tex_clear(2);
}

// ---- 异步导入图片 ----------------------------------------------------------
// 文件选择框是模态 Win32 对话框。若在 Present 线程调用，整个呈现会停住数秒，
// 游戏侧的 nvn present 与菜单补帧会争用同一个 timeline，最终触发
// “present of frame N signalled X, queued as Y”。所以对话框与 WIC 解码都在
// 独立线程完成，Present 线程只在下一次布局时取结果。
static void import_thread(void *arg) {
    (void)arg;
    char path[1024];
    int picked = plat_open_image_dialog(path, sizeof path);
    uint8_t *src = NULL;
    int sw = 0, sh = 0;
    uint8_t *sq = NULL;
    int w = 0, h = 0;
    int ok = 0;
    if (picked && plat_image_load_rgba(path, &src, &sw, &sh))
        ok = account_image_square_rgba(src, sw, sh, &sq, &w, &h);
    free(src);
    plat_mutex_lock(&g_import_lock);
    if (!picked) {
        free(sq);
        g_import_state = IMPORT_CANCELLED;
    } else if (!ok) {
        free(sq);
        g_import_state = IMPORT_FAILED;
    } else {
        g_import_rgba = sq;
        g_import_w = w;
        g_import_h = h;
        g_import_state = IMPORT_READY;
    }
    plat_mutex_unlock(&g_import_lock);
    if (ok) rt_log("[Account] avatar imported from %s", path);
    // 对话框关闭时可能没有任何游戏帧或菜单输入；主动请求一帧来消费结果。
    gfx_present_menu_refresh();
}

static void import_start(void) {
    plat_mutex_lock(&g_import_lock);
    if (g_import_state == IMPORT_RUNNING) {
        plat_mutex_unlock(&g_import_lock);
        return;
    }
    free(g_import_rgba);
    g_import_rgba = NULL;
    g_import_state = IMPORT_RUNNING;
    plat_mutex_unlock(&g_import_lock);
    if (!plat_thread_spawn(import_thread, NULL, "account image", 0)) {
        plat_mutex_lock(&g_import_lock);
        g_import_state = IMPORT_FAILED;
        plat_mutex_unlock(&g_import_lock);
    }
    gfx_present_menu_refresh();
}

// Present 线程：取走 worker 的结果。
static void import_poll(void) {
    int state;
    uint8_t *px = NULL;
    int w = 0, h = 0;
    plat_mutex_lock(&g_import_lock);
    state = g_import_state;
    if (state == IMPORT_READY || state == IMPORT_FAILED || state == IMPORT_CANCELLED) {
        px = g_import_rgba;
        w = g_import_w;
        h = g_import_h;
        g_import_rgba = NULL;
        g_import_state = IMPORT_IDLE;
    }
    plat_mutex_unlock(&g_import_lock);
    if (state == IMPORT_READY && px) {
        free(g_draft_rgba);
        g_draft_rgba = px;
        g_draft_w = w;
        g_draft_h = h;
        g_draft_ver++;
        tex_clear(2);
        g_custom = 1;
        g_avatar_touched = 1;
        g_error[0] = 0;
    } else if (state == IMPORT_FAILED) {
        snprintf(g_error, sizeof g_error, "The image could not be read. Use a PNG or JPEG.");
    }
}

static void form_begin_create(void) {
    g_mode = MODE_FORM;
    g_edit = 0;
    memset(g_edit_uid, 0, sizeof g_edit_uid);
    g_name[0] = 0;
    plat_system_user_name(g_name, sizeof g_name);
    if (!g_name[0]) snprintf(g_name, sizeof g_name, "%s", "Player");
    note_font_name(g_name);
    g_preset = 0;
    g_custom = 0;
    g_avatar_touched = 0;
    g_error[0] = 0;
    draft_clear();

    // 系统头像作为初始预填；读取失败时保持预设纯色头像。
    char path[1024];
    if (plat_system_user_avatar_path(path, sizeof path)) {
        uint8_t *src = NULL;
        int sw = 0, sh = 0;
        if (plat_image_load_rgba(path, &src, &sw, &sh)) {
            uint8_t *sq = NULL;
            int w = 0, h = 0;
            if (account_image_square_rgba(src, sw, sh, &sq, &w, &h)) {
                g_draft_rgba = sq;
                g_draft_w = w;
                g_draft_h = h;
                g_custom = 1;
            }
            free(src);
        }
    }
    g_form_ready = 1;
    rt_log("[Account] create form: name prefill \"%s\", avatar %s", g_name, g_custom ? "from system" : "preset");
}

static void form_begin_edit(const AccountUser &u) {
    g_mode = MODE_FORM;
    g_edit = 1;
    g_edit_uid[0] = u.lo;
    g_edit_uid[1] = u.hi;
    snprintf(g_name, sizeof g_name, "%s", u.name);
    note_font_name(g_name);
    g_preset = u.preset;
    g_custom = u.custom;
    g_avatar_touched = 0;
    g_error[0] = 0;
    draft_clear();
    if (u.custom) {
        uint64_t uid[2] = {u.lo, u.hi};
        uint8_t *px = NULL;
        int w = 0, h = 0;
        if (account_store_avatar_rgba(uid, &px, &w, &h)) {
            g_draft_rgba = px;
            g_draft_w = w;
            g_draft_h = h;
        }
    }
    g_form_ready = 1;
}

static void form_leave(void) {
    g_mode = MODE_LIST;
    g_form_ready = 0;
    g_edit = 0;
    draft_clear();
    g_error[0] = 0;
}

static void blocking_finish(void) {
    g_blocking.store(0, std::memory_order_release);
    g_active.store(0, std::memory_order_release);
    g_force_create.store(0, std::memory_order_release);
    form_leave();
    menu_account_close();
}

// 游戏内 ShowUserCreator：关闭面板（释放输入），再唤醒阻塞的 Guest 线程。
static void creator_finish(int created) {
    g_game_create.store(0, std::memory_order_release);
    g_active.store(0, std::memory_order_release);
    g_blocking.store(0, std::memory_order_release);
    g_force_create.store(0, std::memory_order_release);
    form_leave();
    menu_account_close();
    plat_mutex_lock(&g_creator_lock);
    g_creator_result = created ? 1 : 0;
    g_creator_done = 1;
    plat_cond_broadcast(&g_creator_cv);
    plat_mutex_unlock(&g_creator_lock);
}

static void form_cancel(void) {
    if (g_game_create.load(std::memory_order_acquire)) creator_finish(0);
    else form_leave();
}

extern "C" int account_ui_show_creator(void) {
    plat_mutex_lock(&g_creator_lock);
    g_creator_done = 0;
    g_creator_result = 0;
    plat_mutex_unlock(&g_creator_lock);

    g_game_create.store(1, std::memory_order_release);
    g_active.store(1, std::memory_order_release);
    g_blocking.store(0, std::memory_order_release);   // 允许取消
    g_force_create.store(1, std::memory_order_release);
    g_focus_panel = 1;
    g_mode = MODE_LIST;
    g_form_ready = 0;
    g_error[0] = 0;
    menu_account_open();

    plat_mutex_lock(&g_creator_lock);
    while (!g_creator_done) plat_cond_wait(&g_creator_cv, &g_creator_lock);
    int created = g_creator_result;
    plat_mutex_unlock(&g_creator_lock);
    return created;
}

static int utf8_cut(const char *s, int max_bytes) {
    int used = 0;
    while (s[used] && used < max_bytes) {
        unsigned char c = (unsigned char)s[used];
        int n = c < 0x80 ? 1 : (c & 0xE0) == 0xC0 ? 2 : (c & 0xF0) == 0xE0 ? 3 : (c & 0xF8) == 0xF0 ? 4 : 1;
        if (used + n > max_bytes) break;
        used += n;
    }
    return used;
}

static int name_cb(ImGuiInputTextCallbackData *d) {
    if (d->BufTextLen > ACCOUNT_NAME_BYTES) {
        int cut = utf8_cut(d->Buf, ACCOUNT_NAME_BYTES);
        d->DeleteChars(cut, d->BufTextLen - cut);
    }
    return 0;
}

static void form_save(void) {
    if (g_edit) {
        int mode = ACCOUNT_AVATAR_KEEP;
        if (g_avatar_touched) mode = g_custom ? ACCOUNT_AVATAR_IMAGE : ACCOUNT_AVATAR_PRESET;
        if (!account_store_update(g_edit_uid, g_name, g_preset, mode, g_custom ? g_draft_rgba : NULL,
                                  g_draft_w, g_draft_h)) {
            snprintf(g_error, sizeof g_error, "The user could not be updated.");
            return;
        }
        form_leave();
    } else {
        uint64_t uid[2];
        if (!account_store_create(g_name, g_preset, g_custom ? g_draft_rgba : NULL, g_draft_w, g_draft_h, uid)) {
            snprintf(g_error, sizeof g_error, "The user could not be created (8 users maximum).");
            return;
        }
        if (g_game_create.load(std::memory_order_acquire)) creator_finish(1);
        else if (g_blocking.load(std::memory_order_acquire)) blocking_finish();
        else form_leave();
    }
}

// ---- 绘制 ------------------------------------------------------------------
static void draw_form(float scale, float footer) {
    if (!g_form_ready) {
        if (g_edit) {
            // 表单状态应在进入时初始化；这里兜底，避免编辑目标在外部被删除后崩溃。
            form_leave();
            return;
        }
        form_begin_create();
    }

    ImGui::TextColored(ImVec4(0.35f, 0.86f, 0.96f, 1), "%s",
                       g_blocking.load() ? "Welcome to Ring Fit Adventure" : g_edit ? "Edit user" : "Create user");
    ImGui::TextDisabled("%s", g_blocking.load()
                                ? "No local user exists yet. Create one to start the game."
                                : "Type the name with the keyboard. The game lists this user in its own selection.");
    ImGui::Separator();

    float avail = ImGui::GetContentRegionAvail().y - footer;
    if (avail < 120 * scale) avail = 120 * scale;
    ImGui::BeginChild("##account_form", ImVec2(0, avail), ImGuiChildFlags_NavFlattened,
                      ImGuiWindowFlags_AlwaysVerticalScrollbar);

    float av = 128 * scale;
    draw_avatar(NULL, av, 2, g_preset, 0);
    ImGui::SameLine();
    ImGui::BeginGroup();
    ImGui::TextDisabled("User name");
    ImGui::SetNextItemWidth(360 * scale);
    if (ImGui::InputText("##account_name", g_name, sizeof g_name, ImGuiInputTextFlags_CallbackAlways, name_cb)) {
        note_font_name(g_name);
        g_error[0] = 0;
    }
    ImGui::TextDisabled("Up to 32 bytes of UTF-8 (about 10 Chinese characters).");
    ImGui::Spacing();
    ImGui::TextDisabled("Avatar");
    ImGui::Spacing();
    for (int i = 0; i < ACCOUNT_PRESET_COUNT; i++) {
        float c[4];
        account_store_preset_color(i, c);
        ImGui::PushID(i);
        ImVec4 col(c[0], c[1], c[2], 1);
        if (ImGui::ColorButton("##preset", col, ImGuiColorEditFlags_NoTooltip | ImGuiColorEditFlags_NoDragDrop,
                               ImVec2(38 * scale, 38 * scale))) {
            g_preset = i;
            g_custom = 0;
            g_avatar_touched = 1;
            draft_clear();
            g_error[0] = 0;
        }
        bool selected = !g_custom && g_preset == i;
        if (selected) {
            ImDrawList *dl = ImGui::GetWindowDrawList();
            ImVec2 a = ImGui::GetItemRectMin(), b = ImGui::GetItemRectMax();
            dl->AddRect(ImVec2(a.x - 2, a.y - 2), ImVec2(b.x + 2, b.y + 2), IM_COL32(235, 245, 255, 255), 4, 0,
                        2.5f);
        }
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("Preset %d", i + 1);
        ImGui::PopID();
        if (i % 4 != 3) ImGui::SameLine();
    }
    {
        int state;
        plat_mutex_lock(&g_import_lock);
        state = g_import_state;
        plat_mutex_unlock(&g_import_lock);
        if (state == IMPORT_RUNNING) {
            ImGui::BeginDisabled();
            ImGui::Button("Choosing an image...", ImVec2(0, 0));
            ImGui::EndDisabled();
        } else if (ImGui::Button("Import PNG or JPEG...", ImVec2(0, 0))) {
            import_start();
        }
    }
    if (g_custom) {
        ImGui::SameLine();
        if (ImGui::Button("Use preset color")) {
            g_custom = 0;
            g_avatar_touched = 1;
            draft_clear();
        }
        ImGui::TextDisabled("A custom square image is shown on the user card.");
    }
    ImGui::EndGroup();

    if (g_error[0]) {
        ImGui::Spacing();
        ImGui::TextColored(ImVec4(0.95f, 0.45f, 0.35f, 1), "%s", g_error);
    }
    ImGui::EndChild();

    ImGui::Separator();
    if (ImGui::Button(g_edit ? "Save" : "Create user", ImVec2(170 * scale, 0))) form_save();
    if (!g_blocking.load()) {
        ImGui::SameLine();
        if (ImGui::Button("Cancel", ImVec2(120 * scale, 0))) form_cancel();
    }
    if (!g_blocking.load() && !ImGui::GetIO().WantTextInput &&
        (ImGui::IsKeyPressed(ImGuiKey_Escape, false) || ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false)))
        form_cancel();
    ImGui::SameLine();
    ImGui::TextDisabled("D-pad + A selects; the keyboard types the name.");
}

static void draw_delete_popup(void) {
    if (!g_del_open) return;
    ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    if (!ImGui::BeginPopupModal("##account_delete", nullptr,
                                ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize))
        return;
    int idx = -1;
    uint64_t uid[2] = {g_del_uid[0], g_del_uid[1]};
    AccountUser list[ACCOUNT_MAX_USERS];
    int n = account_store_list(list, ACCOUNT_MAX_USERS);
    for (int i = 0; i < n; i++)
        if (list[i].lo == uid[0] && list[i].hi == uid[1]) idx = i;
    bool active = false;
    uint64_t act[2];
    if (account_store_active(act)) active = act[0] == uid[0] && act[1] == uid[1];
    bool open = idx >= 0 && list[idx].open_count > 0;
    bool last = n <= 1;

    ImGui::Text("Delete user \"%s\"?", g_del_name);
    ImGui::Spacing();
    if (open || active || last) {
        ImGui::TextColored(ImVec4(0.95f, 0.65f, 0.35f, 1), "%s",
                           open || active ? "This user is open in the game. Select another user first."
                                          : "The last user cannot be deleted.");
    }
    if (account_store_save_exists(uid)) {
        ImGui::Checkbox("Also delete this user's save data (profile/save/<uid>)", &g_del_save);
    } else {
        ImGui::TextDisabled("This user has no save data yet.");
        g_del_save = false;
    }
    ImGui::Spacing();
    bool can = !open && !active && !last;
    ImGui::BeginDisabled(!can);
    if (ImGui::Button("Delete", ImVec2(140 * 1.0f, 0))) {
        if (account_store_delete(uid, g_del_save)) {
            g_del_open = 0;
            ImGui::CloseCurrentPopup();
        } else {
            snprintf(g_error, sizeof g_error, "The user could not be deleted.");
            g_del_open = 0;
            ImGui::CloseCurrentPopup();
        }
    }
    ImGui::EndDisabled();
    ImGui::SameLine();
    if (ImGui::Button("Cancel", ImVec2(140, 0)) || ImGui::IsKeyPressed(ImGuiKey_Escape, false) ||
        ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false)) {
        g_del_open = 0;
        ImGui::CloseCurrentPopup();
    }
    ImGui::EndPopup();
}

static void draw_list(float scale, float footer) {
    int n = account_store_count();
    ImGui::TextColored(ImVec4(0.35f, 0.86f, 0.96f, 1), "Local users");
    ImGui::SameLine();
    ImGui::TextDisabled("%d / %d", n, ACCOUNT_MAX_USERS);
    ImGui::TextDisabled("Each user has its own save data under profile/save/<uid>. "
                        "The game's own user selection lists these users.");
    ImGui::Separator();

    unsigned avver = account_store_avatar_version();
    float avail = ImGui::GetContentRegionAvail().y - footer;
    if (avail < 120 * scale) avail = 120 * scale;
    ImGui::BeginChild("##account_users", ImVec2(0, avail), ImGuiChildFlags_NavFlattened,
                      ImGuiWindowFlags_AlwaysVerticalScrollbar);

    AccountUser list[ACCOUNT_MAX_USERS];
    int got = account_store_list(list, ACCOUNT_MAX_USERS);
    uint64_t act[2];
    bool have_active = account_store_active(act);
    for (int i = 0; i < got; i++) {
        const AccountUser &u = list[i];
        ImGui::PushID(i);
        ImGui::BeginChild("##card", ImVec2(0, 90 * scale), ImGuiChildFlags_Borders);
        draw_avatar(&u, 64 * scale, 1, u.preset, avver);
        ImGui::SameLine();
        ImGui::BeginGroup();
        ImGui::TextUnformatted(u.name[0] ? u.name : "Player");
        char hex[33];
        uint64_t uid[2] = {u.lo, u.hi};
        account_store_uid_text(uid, hex, sizeof hex);
        ImGui::TextDisabled("UID %s", hex);
        if (have_active && act[0] == u.lo && act[1] == u.hi) {
            ImGui::SameLine();
            ImGui::TextColored(ImVec4(0.35f, 0.86f, 0.96f, 1), "DEFAULT");
        }
        if (u.open_count > 0) {
            ImGui::SameLine();
            ImGui::TextColored(ImVec4(0.55f, 0.90f, 0.50f, 1), "OPEN");
        }
        ImGui::TextDisabled("%s", u.custom ? "Custom avatar" : "Preset avatar");
        ImGui::EndGroup();

        float bw = 118 * scale, sp = ImGui::GetStyle().ItemSpacing.x;
        float x = ImGui::GetWindowWidth() - ImGui::GetStyle().WindowPadding.x - bw * 2 - sp;
        ImGui::SameLine(x);
        ImGui::BeginGroup();
        bool is_active = have_active && act[0] == u.lo && act[1] == u.hi;
        ImGui::BeginDisabled(is_active);
        if (ImGui::Button(is_active ? "Default" : "Set default", ImVec2(bw, 0))) {
            if (!account_store_set_active(uid)) snprintf(g_error, sizeof g_error, "Could not set the default user.");
        }
        ImGui::EndDisabled();
        if (ImGui::Button("Edit", ImVec2(bw, 0))) form_begin_edit(u);
        if (ImGui::Button("Delete", ImVec2(bw, 0))) {
            g_del_uid[0] = u.lo;
            g_del_uid[1] = u.hi;
            snprintf(g_del_name, sizeof g_del_name, "%s", u.name);
            g_del_save = account_store_save_exists(uid) != 0;
            g_del_open = 1;
            g_del_request = 1;
        }
        ImGui::EndGroup();
        ImGui::EndChild();
        ImGui::PopID();
    }
    if (!got)
        ImGui::TextDisabled("No local users. Create one to give the game a profile.");
    ImGui::EndChild();

    if (g_error[0]) {
        ImGui::TextColored(ImVec4(0.95f, 0.45f, 0.35f, 1), "%s", g_error);
        g_error[0] = 0;
    }
    ImGui::Separator();
    ImGui::BeginDisabled(n >= ACCOUNT_MAX_USERS);
    if (ImGui::Button("Create new user", ImVec2(220 * scale, 0))) form_begin_create();
    ImGui::EndDisabled();
    ImGui::SameLine();
    ImGui::TextDisabled("Changes are saved to profile/users.json immediately.");
    if (g_del_request) {
        g_del_request = 0;
        ImGui::OpenPopup("##account_delete");
    }
    draw_delete_popup();
}

extern "C" void account_ui_layout(uint32_t w, uint32_t h, float scale, const MenuTarget *t) {
    if (!g_active.load(std::memory_order_acquire) || !t) return;
    g_target = t;
    if (g_tex_dev != t->device) {
        // Vulkan 设备换了（正常路径会先调用 account_ui_vk_release，这里只是兜底）。
        for (auto &x : g_tex) memset(&x, 0, sizeof x);
        g_tex_dev = t->device;
        g_tex_ver = 0;
        g_draft_ver = 0;
    }
    // 头像/用户名变化：旧纹理上一帧还可能被 draw data 引用，先标记陈旧，
    // 等 tex_flush_stale 在队列空闲后统一销毁，再加载新纹理。
    unsigned avver = account_store_avatar_version();
    if (g_tex_ver != avver) {
        tex_clear(1);
        g_tex_ver = avver;
    }
    tex_flush_stale();
    if (g_force_create.exchange(0, std::memory_order_acq_rel) && g_mode != MODE_FORM) form_begin_create();
    if (g_mode == MODE_FORM) import_poll();

    ImGui::GetBackgroundDrawList()->AddRectFilled(ImVec2(0, 0), ImVec2((float)w, (float)h),
                                                  IM_COL32(0, 0, 0, 150));
    float ww = fminf((float)w * 0.90f, 1020.0f * scale);
    float wh = fminf((float)h * 0.90f, 800.0f * scale);
    ImGui::SetNextWindowPos(ImVec2(w * 0.5f, h * 0.5f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(ww, wh), ImGuiCond_Always);
    if (g_focus_panel) {
        ImGui::SetNextWindowFocus();
        g_focus_panel = 0;
    }
    ImGui::Begin("##account_panel", nullptr,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
                     ImGuiWindowFlags_NoCollapse);

    bool blocking = g_blocking.load(std::memory_order_acquire);
    ImGui::TextColored(ImVec4(0.35f, 0.86f, 0.96f, 1), "%s",
                       blocking ? "Ring Fit Adventure - First start" : "Ring Fit Adventure - Account management");
    if (!blocking) {
        float bw = 110 * scale;
        ImGui::SameLine(ImGui::GetWindowWidth() - ImGui::GetStyle().WindowPadding.x - bw);
        if (ImGui::Button("Close", ImVec2(bw, 0))) account_ui_close();
    }
    ImGui::Separator();

    float footer = ImGui::GetFrameHeight() + ImGui::GetStyle().ItemSpacing.y * 2;
    if (g_mode == MODE_FORM) draw_form(scale, footer);
    else draw_list(scale, footer);
    ImGui::End();
}
