#pragma once

#include <lvgl.h>

// 币种图标：从 LittleFS 读取 PNG，LVGL 原生解码
// 首次访问时后台下载并缓存到 LittleFS
// 失败返回 nullptr（屏幕回退到字母徽标）
namespace web3_logo {

// 返回可用于 lv_image_set_src 的文件路径（如 "L:icon/btc.png"）
// 自定义代币按 symbol 走 jsdelivr 图标库，命中后会缓存到 LittleFS
// 返回 nullptr 时屏幕回退到字母徽标
const char* GetIconPath(const char* symbol, const char* coin_id);

// 内部用：返回占位 descriptor，data 指向路径字符串
const lv_img_dsc_t* GetIcon(const char* symbol);

// 后台批量预取常见币种图标（非阻塞，失败静默）
void Prefetch();

}  // namespace web3_logo
