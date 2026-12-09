#ifndef WEB3_LOGO_H
#define WEB3_LOGO_H

#include <lvgl.h>

// 币种图标：首次访问时从网络下载 PNG 并解码为 RGB565，缓存在 PSRAM。
// 未下载/下载失败返回 nullptr（屏幕回退到字母徽标）。
namespace web3_logo {

// 返回可用于 lv_image_set_src 的描述符（静态生命周期，不要释放）
// bg_color: 图标容器底色 0xRRGGBB，图标会合成到该底色上（不透明 RGB565）
// 返回 nullptr 时屏幕回退到字母徽标
const lv_img_dsc_t* GetIcon(const char* symbol, uint32_t bg_color);

// 后台批量预取常见币种图标（非阻塞，失败静默）
void Prefetch();

}  // namespace web3_logo

#endif  // WEB3_LOGO_H
