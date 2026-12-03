// 《健身环大冒险》独立账号管理面板的 C++ 接口（绘制部分）。
//
// 生命周期与 menu.cpp 的 ImGui 后端绑定：
//   - account_ui_layout 与其它 ImGui 绘制一样，只在 Present 线程、ImGui::NewFrame 之后调用；
//   - 纹理通过 ImGui_ImplVulkan_AddTexture 注册，menu.cpp 在销毁 Vulkan 后端前调用
//     account_ui_vk_release 释放它们。
#pragma once
#include <stdint.h>

#include "ui/menu.h"

#ifdef __cplusplus
extern "C" {
#endif

void account_ui_layout(uint32_t w, uint32_t h, float scale, const MenuTarget *t);
void account_ui_vk_release(void);

#ifdef __cplusplus
}
#endif
