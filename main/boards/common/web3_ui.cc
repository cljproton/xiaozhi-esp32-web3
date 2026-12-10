#include "web3_ui.h"

#include "application.h"
#include "display/display.h"
#include "web3.h"
#include "web3_internal.h"
#include "web3_logo.h"

#include <esp_log.h>
#include <esp_netif.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <lvgl.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdio>
#include <string>
#include <vector>

LV_FONT_DECLARE(BUILTIN_TEXT_FONT);
LV_FONT_DECLARE(font_noto_sans_basic_14_1);

namespace {

constexpr const char* kTag = "web3_screen";

// 语言相关翻译
inline const char* Tr(const char* zh, const char* en) {
    return (strcmp(web3::LangCode(), "en") == 0) ? en : zh;
}

constexpr int64_t kInfoMs = 30 * 1000;
constexpr int64_t kAddressMs = 20 * 1000;
constexpr int64_t kIdleDelayMs = 8 * 1000;
constexpr int kAddressRows = 2;

int64_t PageMs() {
    int sec = web3::ScreenPageSec();
    if (sec < 2) sec = 2;
    if (sec > 30) sec = 30;
    return static_cast<int64_t>(sec) * 1000;
}

enum Mode {
    kModeNone,
    kModeInfo,
    kModeAddress,
    kModeAssets,
};

// One holding = one full screen page.
struct CoinEntry {
    std::string coin_id;
    std::string symbol;
    std::string chain;
    std::string amount;      // "0.000002 ETH"
    std::string price;       // "≈ $1426.10"
    std::string change;      // "+2.35%" or "--%"
    uint32_t change_color = 0x8D9893;
    bool has_price = false;
};

struct WalletCard {
    std::string alias;
    std::string address;
    std::vector<CoinEntry> coins;
};

struct Ui {
    bool created = false;
    lv_obj_t* root = nullptr;
    lv_obj_t* top = nullptr;
    lv_obj_t* badge = nullptr;
    lv_obj_t* badge_label = nullptr;
    lv_obj_t* title = nullptr;
    lv_obj_t* page = nullptr;
    lv_obj_t* card = nullptr;
    lv_obj_t* head_left = nullptr;
    lv_obj_t* head_right = nullptr;
    lv_obj_t* body = nullptr;

    // 单币种持仓页（大图标布局）
    lv_obj_t* coin_icon = nullptr;
    lv_obj_t* coin_icon_label = nullptr;
    lv_obj_t* coin_icon_img = nullptr;
    lv_obj_t* coin_symbol = nullptr;
    lv_obj_t* coin_chain = nullptr;
    lv_obj_t* coin_amount = nullptr;
    lv_obj_t* coin_price = nullptr;
    lv_obj_t* coin_change = nullptr;
    lv_obj_t* coin_chart = nullptr;
    lv_point_precise_t coin_chart_pts[32] = {};

    // 地址/信息页用的简单行
    lv_obj_t* info_card[2] = {};
    lv_obj_t* info_l1[2] = {};
    lv_obj_t* info_r1[2] = {};
    lv_obj_t* info_l2[2] = {};
    lv_obj_t* info_l3[2] = {};

    // 持仓内容行（预创建，按需显示）
    static constexpr int kMaxLines = 8;
    lv_obj_t* row[kMaxLines] = {};
    lv_obj_t* row_left[kMaxLines] = {};
    lv_obj_t* row_right[kMaxLines] = {};
    lv_obj_t* row_div[kMaxLines] = {};
    lv_obj_t* row_chart[kMaxLines] = {};
    lv_point_precise_t chart_pts[kMaxLines][16];
    lv_obj_t* row_icon[kMaxLines] = {};
    lv_obj_t* row_icon_label[kMaxLines] = {};
    lv_obj_t* row_icon_img[kMaxLines] = {};
};

Ui g_ui;
Display* g_display = nullptr;
std::atomic<bool> g_info_request{false};
std::atomic<int> g_wallet_delta{0};
std::atomic<bool> g_holdings_active{false};

static lv_color_t C(uint32_t hex) { return lv_color_hex(hex); }

bool GetIp(char* out, size_t size) {
    auto state = Application::GetInstance().GetDeviceState();
    if (state == kDeviceStateUnknown || state == kDeviceStateStarting) {
        return false;
    }
    esp_netif_t* netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    if (netif == nullptr) {
        return false;
    }
    esp_netif_ip_info_t info = {};
    if (esp_netif_get_ip_info(netif, &info) != ESP_OK || info.ip.addr == 0) {
        return false;
    }
    snprintf(out, size, IPSTR, IP2STR(&info.ip));
    return true;
}

void SetText(lv_obj_t* label, const std::string& text) {
    lv_label_set_text(label, text.c_str());
    if (text.empty()) {
        lv_obj_add_flag(label, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_clear_flag(label, LV_OBJ_FLAG_HIDDEN);
    }
}

void StyleCard(lv_obj_t* obj) {
    lv_obj_set_style_bg_color(obj, C(0x141A1F), 0);
    lv_obj_set_style_bg_opa(obj, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(obj, 1, 0);
    lv_obj_set_style_border_color(obj, C(0x26313A), 0);
    lv_obj_set_style_radius(obj, 12, 0);
    lv_obj_set_style_pad_all(obj, 0, 0);
    lv_obj_set_style_shadow_width(obj, 0, 0);
}

lv_obj_t* MakeLabel(lv_obj_t* parent, const lv_font_t* font, lv_color_t color) {
    lv_obj_t* label = lv_label_create(parent);
    lv_obj_set_style_text_font(label, font, 0);
    lv_obj_set_style_text_color(label, color, 0);
    lv_obj_set_style_text_opa(label, LV_OPA_COVER, 0);
    lv_label_set_long_mode(label, LV_LABEL_LONG_CLIP);
    return label;
}

std::string ShortAddr(const std::string& addr) {
    if (addr.size() <= 12) return addr;
    return addr.substr(0, 6) + "..." + addr.substr(addr.size() - 4);
}

std::string FormatFiat(double value) {
    char buf[24];
    long cents = static_cast<long>(value * 100.0 + (value >= 0 ? 0.5 : -0.5));
    long sign_cents = cents < 0 ? -cents : cents;
    snprintf(buf, sizeof(buf), "%s%ld.%02ld", web3::FiatSymbol(), sign_cents / 100, sign_cents % 100);
    return buf;
}

std::string FormatPct(double change) {
    char buf[16];
    long bp = static_cast<long>(change * 100.0 + (change >= 0 ? 0.5 : -0.5));
    long sign_bp = bp < 0 ? -bp : bp;
    snprintf(buf, sizeof(buf), "%s%ld.%02ld%%", bp < 0 ? "-" : "+", sign_bp / 100, sign_bp % 100);
    return buf;
}

void HideObj(lv_obj_t* obj) { lv_obj_add_flag(obj, LV_OBJ_FLAG_HIDDEN); }
void ShowObj(lv_obj_t* obj) { lv_obj_clear_flag(obj, LV_OBJ_FLAG_HIDDEN); }

void CreateUi() {
    if (g_ui.created) return;
    g_ui.root = lv_obj_create(lv_layer_top());
    lv_obj_remove_style_all(g_ui.root);
    lv_obj_set_size(g_ui.root, LV_PCT(100), LV_PCT(100));
    lv_obj_set_pos(g_ui.root, 0, 0);
    lv_obj_set_style_bg_color(g_ui.root, C(0x0A0F13), 0);
    lv_obj_set_style_bg_opa(g_ui.root, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(g_ui.root, 0, 0);
    lv_obj_set_style_radius(g_ui.root, 0, 0);
    lv_obj_set_style_pad_left(g_ui.root, 8, 0);
    lv_obj_set_style_pad_right(g_ui.root, 8, 0);
    lv_obj_set_style_pad_top(g_ui.root, 6, 0);
    lv_obj_set_style_pad_bottom(g_ui.root, 6, 0);
    lv_obj_clear_flag(g_ui.root, LV_OBJ_FLAG_SCROLLABLE);

    g_ui.top = lv_obj_create(g_ui.root);
    lv_obj_remove_style_all(g_ui.top);
    lv_obj_set_size(g_ui.top, LV_PCT(100), 28);
    lv_obj_set_pos(g_ui.top, 0, 0);
    lv_obj_set_style_bg_opa(g_ui.top, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(g_ui.top, 0, 0);
    lv_obj_set_style_pad_all(g_ui.top, 0, 0);
    lv_obj_clear_flag(g_ui.top, LV_OBJ_FLAG_SCROLLABLE);

    g_ui.badge = lv_obj_create(g_ui.top);
    lv_obj_remove_style_all(g_ui.badge);
    lv_obj_set_size(g_ui.badge, 44, 22);
    lv_obj_set_pos(g_ui.badge, 0, 3);
    lv_obj_set_style_bg_color(g_ui.badge, C(0x142318), 0);
    lv_obj_set_style_bg_opa(g_ui.badge, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(g_ui.badge, 1, 0);
    lv_obj_set_style_border_color(g_ui.badge, C(0x355A35), 0);
    lv_obj_set_style_radius(g_ui.badge, 11, 0);
    lv_obj_set_style_pad_all(g_ui.badge, 0, 0);
    lv_obj_clear_flag(g_ui.badge, LV_OBJ_FLAG_SCROLLABLE);
    g_ui.badge_label = MakeLabel(g_ui.badge, &font_noto_sans_basic_14_1, C(0x8CFF6B));
    lv_obj_align(g_ui.badge_label, LV_ALIGN_CENTER, 0, 0);
    lv_label_set_text(g_ui.badge_label, "WEB3");

    g_ui.title = MakeLabel(g_ui.top, &font_noto_sans_basic_14_1, C(0xD8E2DB));
    lv_obj_set_pos(g_ui.title, 52, 5);
    lv_obj_set_width(g_ui.title, 110);

    g_ui.page = MakeLabel(g_ui.top, &font_noto_sans_basic_14_1, C(0x8A9690));
    lv_obj_align(g_ui.page, LV_ALIGN_RIGHT_MID, 0, 0);
    lv_obj_set_style_text_align(g_ui.page, LV_TEXT_ALIGN_RIGHT, 0);

    // 信息/地址页两张卡
    for (int i = 0; i < kAddressRows; i++) {
        g_ui.info_card[i] = lv_obj_create(g_ui.root);
        lv_obj_remove_style_all(g_ui.info_card[i]);
        lv_obj_set_size(g_ui.info_card[i], LV_PCT(100), 94);
        lv_obj_set_pos(g_ui.info_card[i], 0, 34 + i * 98);
        StyleCard(g_ui.info_card[i]);
        lv_obj_clear_flag(g_ui.info_card[i], LV_OBJ_FLAG_SCROLLABLE);

        g_ui.info_l1[i] = MakeLabel(g_ui.info_card[i], &font_noto_sans_basic_14_1, C(0x8D9893));
        lv_obj_set_pos(g_ui.info_l1[i], 10, 8);
        lv_obj_set_width(g_ui.info_l1[i], 140);

        g_ui.info_r1[i] = MakeLabel(g_ui.info_card[i], &font_noto_sans_basic_14_1, C(0x49DCB1));
        lv_obj_set_width(g_ui.info_r1[i], 60);
        lv_obj_align(g_ui.info_r1[i], LV_ALIGN_TOP_RIGHT, -10, 8);
        lv_obj_set_style_text_align(g_ui.info_r1[i], LV_TEXT_ALIGN_RIGHT, 0);

        g_ui.info_l2[i] = MakeLabel(g_ui.info_card[i], &BUILTIN_TEXT_FONT, C(0xF3F7F4));
        lv_obj_set_pos(g_ui.info_l2[i], 10, 30);
        lv_obj_set_width(g_ui.info_l2[i], 204);
        lv_label_set_long_mode(g_ui.info_l2[i], LV_LABEL_LONG_DOT);

        g_ui.info_l3[i] = MakeLabel(g_ui.info_card[i], &font_noto_sans_basic_14_1, C(0x8D9893));
        lv_obj_set_pos(g_ui.info_l3[i], 10, 58);
        lv_obj_set_width(g_ui.info_l3[i], 204);
        lv_label_set_long_mode(g_ui.info_l3[i], LV_LABEL_LONG_DOT);
    }

    // 持仓大卡
    g_ui.card = lv_obj_create(g_ui.root);
    lv_obj_remove_style_all(g_ui.card);
    lv_obj_set_size(g_ui.card, LV_PCT(100), 206);  // 240 - 34 = 206
    lv_obj_set_pos(g_ui.card, 0, 34);
    StyleCard(g_ui.card);
    lv_obj_clear_flag(g_ui.card, LV_OBJ_FLAG_SCROLLABLE);

    g_ui.head_left = MakeLabel(g_ui.card, &font_noto_sans_basic_14_1, C(0xF3F7F4));
    lv_obj_set_pos(g_ui.head_left, 10, 8);
    lv_obj_set_width(g_ui.head_left, 120);

    g_ui.head_right = MakeLabel(g_ui.card, &font_noto_sans_basic_14_1, C(0x8D9893));
    lv_obj_set_width(g_ui.head_right, 92);
    lv_obj_align(g_ui.head_right, LV_ALIGN_TOP_RIGHT, -10, 8);
    lv_obj_set_style_text_align(g_ui.head_right, LV_TEXT_ALIGN_RIGHT, 0);

    g_ui.body = lv_obj_create(g_ui.card);
    lv_obj_remove_style_all(g_ui.body);
    lv_obj_set_size(g_ui.body, 208, 176);  // fit within card (30+176=206)
    lv_obj_set_pos(g_ui.body, 8, 30);
    lv_obj_set_style_bg_opa(g_ui.body, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(g_ui.body, 0, 0);
    lv_obj_set_style_pad_all(g_ui.body, 0, 0);
    lv_obj_clear_flag(g_ui.body, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_clip_corner(g_ui.body, false, 0);

    // 单币种大图：64px 圆形图标 + 大号余额 + 单价/涨跌 + 放大走势图
    g_ui.coin_icon = lv_obj_create(g_ui.body);
    lv_obj_remove_style_all(g_ui.coin_icon);
    lv_obj_set_size(g_ui.coin_icon, 48, 48);
    lv_obj_set_pos(g_ui.coin_icon, 0, 2);
    lv_obj_set_style_radius(g_ui.coin_icon, 24, 0);
    lv_obj_set_style_bg_color(g_ui.coin_icon, C(0x888888), 0);
    lv_obj_set_style_bg_opa(g_ui.coin_icon, LV_OPA_COVER, 0);
    lv_obj_set_style_pad_all(g_ui.coin_icon, 0, 0);
    lv_obj_clear_flag(g_ui.coin_icon, LV_OBJ_FLAG_SCROLLABLE);

    g_ui.coin_icon_label = MakeLabel(g_ui.coin_icon, &BUILTIN_TEXT_FONT, C(0x0A0F13));
    lv_obj_center(g_ui.coin_icon_label);

    g_ui.coin_icon_img = lv_image_create(g_ui.coin_icon);
    lv_obj_set_size(g_ui.coin_icon_img, 32, 32);
    lv_obj_center(g_ui.coin_icon_img);
    lv_obj_add_flag(g_ui.coin_icon_img, LV_OBJ_FLAG_HIDDEN);

    // Line 1: Symbol (left, large) + Chain name (right, small) at y=8
    g_ui.coin_symbol = MakeLabel(g_ui.body, &BUILTIN_TEXT_FONT, C(0xF3F7F4));
    lv_obj_set_pos(g_ui.coin_symbol, 56, 8);
    lv_obj_set_width(g_ui.coin_symbol, 80);

    g_ui.coin_chain = MakeLabel(g_ui.body, &font_noto_sans_basic_14_1, C(0x49DCB1));
    lv_obj_align(g_ui.coin_chain, LV_ALIGN_TOP_RIGHT, -4, 8);
    lv_obj_set_width(g_ui.coin_chain, 110);
    lv_obj_set_style_text_align(g_ui.coin_chain, LV_TEXT_ALIGN_RIGHT, 0);

    // Line 2: Price + Change (right) at y=40
    g_ui.coin_price = MakeLabel(g_ui.body, &font_noto_sans_basic_14_1, C(0x8D9893));
    lv_obj_align(g_ui.coin_price, LV_ALIGN_TOP_RIGHT, -52, 40);
    lv_obj_set_width(g_ui.coin_price, 96);
    lv_obj_set_style_text_align(g_ui.coin_price, LV_TEXT_ALIGN_RIGHT, 0);

    g_ui.coin_change = MakeLabel(g_ui.body, &font_noto_sans_basic_14_1, C(0x7CFF8A));
    lv_obj_align(g_ui.coin_change, LV_ALIGN_TOP_RIGHT, -4, 40);
    lv_obj_set_width(g_ui.coin_change, 48);
    lv_obj_set_style_text_align(g_ui.coin_change, LV_TEXT_ALIGN_RIGHT, 0);

    g_ui.coin_amount = MakeLabel(g_ui.body, &BUILTIN_TEXT_FONT, C(0x0096FF));
    lv_obj_set_pos(g_ui.coin_amount, 0, 72);
    lv_obj_set_width(g_ui.coin_amount, 208);  // full width
    lv_label_set_long_mode(g_ui.coin_amount, LV_LABEL_LONG_SCROLL_CIRCULAR);

    g_ui.coin_chart = lv_line_create(g_ui.body);
    lv_obj_set_pos(g_ui.coin_chart, 0, 105);  // move up: was 140 (cut off), now 105  // was 170, now fits in 176px body
    lv_obj_set_size(g_ui.coin_chart, 208, 28);
    lv_obj_set_style_line_width(g_ui.coin_chart, 3, 0);
    lv_obj_set_style_line_rounded(g_ui.coin_chart, true, 0);
    lv_obj_set_style_line_color(g_ui.coin_chart, C(0x7CFF8A), 0);
    lv_obj_clear_flag(g_ui.coin_chart, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(g_ui.coin_chart, LV_OBJ_FLAG_HIDDEN);

    for (int i = 0; i < Ui::kMaxLines; i++) {
        g_ui.row[i] = lv_obj_create(g_ui.body);
        lv_obj_remove_style_all(g_ui.row[i]);
        lv_obj_set_size(g_ui.row[i], 208, 20);
        lv_obj_set_pos(g_ui.row[i], 0, i * 20);
        lv_obj_set_style_bg_opa(g_ui.row[i], LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(g_ui.row[i], 0, 0);
        lv_obj_set_style_pad_all(g_ui.row[i], 0, 0);
        lv_obj_clear_flag(g_ui.row[i], LV_OBJ_FLAG_SCROLLABLE);

        g_ui.row_div[i] = lv_obj_create(g_ui.row[i]);
        lv_obj_remove_style_all(g_ui.row_div[i]);
        lv_obj_set_size(g_ui.row_div[i], 200, 1);
        lv_obj_set_pos(g_ui.row_div[i], 2, 9);
        lv_obj_set_style_bg_color(g_ui.row_div[i], C(0x2B3640), 0);
        lv_obj_set_style_bg_opa(g_ui.row_div[i], LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(g_ui.row_div[i], 0, 0);
        lv_obj_set_style_radius(g_ui.row_div[i], 0, 0);

        g_ui.row_left[i] = MakeLabel(g_ui.row[i], &font_noto_sans_basic_14_1, C(0xD8E2DB));
        lv_obj_set_pos(g_ui.row_left[i], 2, 2);
        lv_obj_set_width(g_ui.row_left[i], 126);

        g_ui.row_right[i] = MakeLabel(g_ui.row[i], &font_noto_sans_basic_14_1, C(0x8D9893));
        lv_obj_set_width(g_ui.row_right[i], 74);
        lv_obj_align(g_ui.row_right[i], LV_ALIGN_TOP_RIGHT, -2, 2);
        lv_obj_set_style_text_align(g_ui.row_right[i], LV_TEXT_ALIGN_RIGHT, 0);

        g_ui.row_icon[i] = lv_obj_create(g_ui.row[i]);
        lv_obj_remove_style_all(g_ui.row_icon[i]);
        lv_obj_set_size(g_ui.row_icon[i], 20, 20);
        lv_obj_set_pos(g_ui.row_icon[i], 2, 0);
        lv_obj_set_style_radius(g_ui.row_icon[i], 10, 0);
        lv_obj_set_style_bg_color(g_ui.row_icon[i], C(0xF7931A), 0);
        lv_obj_set_style_bg_opa(g_ui.row_icon[i], LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(g_ui.row_icon[i], 0, 0);
        lv_obj_set_style_pad_all(g_ui.row_icon[i], 0, 0);
        lv_obj_clear_flag(g_ui.row_icon[i], LV_OBJ_FLAG_SCROLLABLE);
        g_ui.row_icon_label[i] = MakeLabel(g_ui.row_icon[i], &font_noto_sans_basic_14_1, C(0x0A0F13));
        lv_obj_set_style_text_font(g_ui.row_icon_label[i], &font_noto_sans_basic_14_1, 0);
        lv_obj_align(g_ui.row_icon_label[i], LV_ALIGN_CENTER, 0, 0);

        g_ui.row_icon_img[i] = lv_image_create(g_ui.row_icon[i]);
        lv_obj_set_size(g_ui.row_icon_img[i], 20, 20);
        lv_obj_center(g_ui.row_icon_img[i]);
        lv_obj_add_flag(g_ui.row_icon_img[i], LV_OBJ_FLAG_HIDDEN);

        lv_obj_add_flag(g_ui.row_icon[i], LV_OBJ_FLAG_HIDDEN);

        g_ui.row_chart[i] = lv_line_create(g_ui.row[i]);
        lv_obj_set_pos(g_ui.row_chart[i], 150, 2);
        lv_obj_set_size(g_ui.row_chart[i], 50, 16);
        lv_obj_set_style_line_width(g_ui.row_chart[i], 2, 0);
        lv_obj_set_style_line_rounded(g_ui.row_chart[i], true, 0);
        lv_obj_set_style_line_color(g_ui.row_chart[i], C(0x7CFF8A), 0);
        lv_obj_set_style_line_opa(g_ui.row_chart[i], LV_OPA_COVER, 0);
        lv_obj_clear_flag(g_ui.row_chart[i], LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_flag(g_ui.row_chart[i], LV_OBJ_FLAG_HIDDEN);
    }

    g_ui.created = true;
}

void ShowPanel(bool visible) {
    if (!g_ui.created) return;
    if (visible) lv_obj_clear_flag(g_ui.root, LV_OBJ_FLAG_HIDDEN);
    else lv_obj_add_flag(g_ui.root, LV_OBJ_FLAG_HIDDEN);
}

void ShowInfoMode(bool on) {
    for (int i = 0; i < kAddressRows; i++) {
        if (on) ShowObj(g_ui.info_card[i]); else HideObj(g_ui.info_card[i]);
    }
    if (on) { HideObj(g_ui.card); } else { ShowObj(g_ui.card); }
}

}

void RenderInfo(const char* ip) {
    ShowInfoMode(true);
    lv_label_set_text(g_ui.badge_label, "WEB3");
    lv_obj_set_style_text_color(g_ui.badge_label, C(0x8CFF6B), 0);
    SetText(g_ui.title, Tr("管理入口", "Web3 Vault"));
    SetText(g_ui.page, Tr("本机", "Local"));

    char url[48];
    snprintf(url, sizeof(url), "%s:8080", ip);

    SetText(g_ui.info_l1[0], Tr("浏览器打开", "Open in Browser"));
    SetText(g_ui.info_r1[0], "LAN");
    lv_obj_set_style_text_color(g_ui.info_r1[0], C(0x49DCB1), 0);
    lv_obj_set_style_text_font(g_ui.info_l2[0], &BUILTIN_TEXT_FONT, 0);
    lv_obj_set_style_text_color(g_ui.info_l2[0], C(0xF3F7F4), 0);
    SetText(g_ui.info_l2[0], url);
    std::string pin = web3::ScreenPin();
    SetText(g_ui.info_l3[0], pin.empty() ? Tr("配对码已自定义（串口可查）", "Custom PIN (see serial)") : (Tr("配对码  ", "PIN  ") + pin));
    lv_obj_set_style_text_color(g_ui.info_l3[0], pin.empty() ? C(0x8D9893) : C(0xFFBF5F), 0);

    SetText(g_ui.info_l1[1], Tr("安全模式", "Safe Mode"));
    SetText(g_ui.info_r1[1], "SAFE");
    lv_obj_set_style_text_color(g_ui.info_r1[1], C(0x8CFF6B), 0);
    lv_obj_set_style_text_font(g_ui.info_l2[1], &font_noto_sans_basic_14_1, 0);
    lv_obj_set_style_text_color(g_ui.info_l2[1], C(0xD8E2DB), 0);
    SetText(g_ui.info_l2[1], Tr("只读钱包 · 私钥不入设备", "Watch-only · No private keys"));
    SetText(g_ui.info_l3[1], Tr("长按 BOOT 重看 / 持仓页长按音量键切钱包", "Long press BOOT / Hold volume to switch wallet"));
    lv_obj_set_style_text_color(g_ui.info_l3[1], C(0x8D9893), 0);
}

void RenderAddressPage(int page) {
    ShowInfoMode(true);
    auto wallets = web3::GetWallets();
    int pages = (static_cast<int>(wallets.size()) + kAddressRows - 1) / kAddressRows;
    if (pages < 1) pages = 1;
    if (page >= pages) page = 0;

    lv_label_set_text(g_ui.badge_label, "ADDR");
    lv_obj_set_style_text_color(g_ui.badge_label, C(0x49DCB1), 0);
    SetText(g_ui.title, Tr("钱包地址", "Wallet Address"));
    char pbuf[24];
    snprintf(pbuf, sizeof(pbuf), "%d/%d", page + 1, pages);
    SetText(g_ui.page, pbuf);

    for (int i = 0; i < kAddressRows; i++) {
        int index = page * kAddressRows + i;
        if (index >= static_cast<int>(wallets.size())) {
            ShowObj(g_ui.info_card[i]);
            SetText(g_ui.info_l1[i], Tr("空位", "Empty"));
            SetText(g_ui.info_r1[i], "");
            lv_obj_set_style_text_font(g_ui.info_l2[i], &font_noto_sans_basic_14_1, 0);
            lv_obj_set_style_text_color(g_ui.info_l2[i], C(0x66726C), 0);
            SetText(g_ui.info_l2[i], Tr("可在管理页继续添加地址", "Add more in settings"));
            SetText(g_ui.info_l3[i], "");
            continue;
        }
        const auto& w = wallets[index];
        ShowObj(g_ui.info_card[i]);
        SetText(g_ui.info_l1[i], w.alias);
        std::string chain = (w.chain == "BTC") ? "Bitcoin" : "EVM";
        SetText(g_ui.info_r1[i], chain);
        lv_obj_set_style_text_color(g_ui.info_r1[i], w.chain == "BTC" ? C(0xFFBF5F) : C(0x49DCB1), 0);
        lv_obj_set_style_text_font(g_ui.info_l2[i], &font_noto_sans_basic_14_1, 0);
        lv_obj_set_style_text_color(g_ui.info_l2[i], C(0xF3F7F4), 0);
        SetText(g_ui.info_l2[i], ShortAddr(w.addr));
        lv_obj_set_style_text_color(g_ui.info_l3[i], C(0x8D9893), 0);
        SetText(g_ui.info_l3[i], w.addr);
    }
}

void SetBigCoinIcon(const std::string& symbol, const std::string& coin_id, bool visible) {
    if (!visible || symbol.empty()) {
        HideObj(g_ui.coin_icon);
        return;
    }
    std::string sym = symbol;
    for (auto& c : sym) c = static_cast<char>(toupper(static_cast<unsigned char>(c)));
    // 自定义代币符号可能带前缀（如 "TOEN STETH"），徽标取最后一个词
    size_t sp = sym.find_last_of(' ');
    if (sp != std::string::npos && sp + 1 < sym.size()) sym = sym.substr(sp + 1);
    uint32_t bg = 0x8A9690;
    const char* letter = sym.c_str();
    if (sym == "BTC") { bg = 0xF7931A; letter = "B"; }
    else if (sym == "ETH") { bg = 0x627EEA; letter = "E"; }
    else if (sym == "BNB") { bg = 0xF3BA2F; letter = "B"; }
    else if (sym == "SOL") { bg = 0x14F195; letter = "S"; }
    else if (sym == "USDT") { bg = 0x26A17B; letter = "T"; }
    else if (sym == "USDC") { bg = 0x2775CA; letter = "U"; }
    static std::string s_letter;
    if (!(sym=="BTC"||sym=="ETH"||sym=="BNB"||sym=="SOL"||sym=="USDT"||sym=="USDC")) {
        s_letter = sym.empty() ? "?" : sym.substr(0,1);
        letter = s_letter.c_str();
    }
    lv_obj_set_style_bg_color(g_ui.coin_icon, lv_color_hex(bg), 0);
    lv_label_set_text(g_ui.coin_icon_label, letter);

    const char* icon_path = web3_logo::GetIconPath(sym.c_str(), coin_id.c_str());
    if (icon_path != nullptr) {
        lv_image_header_t hdr;
        if (lv_image_decoder_get_info(icon_path, &hdr) != LV_RESULT_OK) {
            ESP_LOGW(kTag, "icon decode info failed: %s", icon_path);
            icon_path = nullptr;
        }
    }
    if (icon_path != nullptr) {
        lv_image_set_src(g_ui.coin_icon_img, icon_path);
        ShowObj(g_ui.coin_icon_img);
        HideObj(g_ui.coin_icon_label);
    } else {
        HideObj(g_ui.coin_icon_img);
        ShowObj(g_ui.coin_icon_label);
    }
    ShowObj(g_ui.coin_icon);
}

void SetBigSparkline(const std::string& coin_id, bool visible) {
    if (!visible || coin_id.empty()) { HideObj(g_ui.coin_chart); return; }
    auto hist = web3::PriceHistory7d(coin_id);
    if (hist.size() < 3) { HideObj(g_ui.coin_chart); return; }
    size_t n = hist.size();
    size_t start = n > 32 ? n - 32 : 0;
    size_t count = n - start;
    double lo = hist[start], hi = hist[start];
    for (size_t i = start; i < n; i++) { if (hist[i] < lo) lo = hist[i]; if (hist[i] > hi) hi = hist[i]; }
    double range = hi - lo;
    if (range <= 0) range = 1.0;

    const int w = 200;
    const int h = 28;
    for (size_t i = 0; i < count; i++) {
        double v = hist[start + i];
        int x = (count == 1) ? 0 : static_cast<int>(i * (w - 1) / (count - 1));
        int y = h - 1 - static_cast<int>((v - lo) / range * (h - 1) + 0.5);
        if (y < 0) y = 0;
        if (y > h - 1) y = h - 1;
        g_ui.coin_chart_pts[i].x = x;
        g_ui.coin_chart_pts[i].y = y;
    }
    lv_line_set_points(g_ui.coin_chart, g_ui.coin_chart_pts, static_cast<uint32_t>(count));
    bool up = hist[n - 1] >= hist[start];
    lv_obj_set_style_line_color(g_ui.coin_chart, C(up ? web3::UpColor() : web3::DownColor()), 0);
    ShowObj(g_ui.coin_chart);
}

void RenderAssetsCard(const WalletCard& card, int wallet_index, int wallet_count, int page, int page_count) {
    (void)wallet_index; (void)wallet_count;
    ShowInfoMode(false);
    lv_label_set_text(g_ui.badge_label, "HOLD");
    lv_obj_set_style_text_color(g_ui.badge_label, C(0x8CFF6B), 0);
    SetText(g_ui.title, Tr("待机持仓", "Holdings"));
    char pbuf[48];
    std::string fiat = web3::FiatCode();
    for (auto& c : fiat) c = static_cast<char>(toupper(static_cast<unsigned char>(c)));
    snprintf(pbuf, sizeof(pbuf), "%s %d/%d", fiat.c_str(), page + 1, page_count);
    SetText(g_ui.page, pbuf);

    SetText(g_ui.head_left, card.alias.empty() ? Tr("钱包", "Wallet") : card.alias);
    SetText(g_ui.head_right, ShortAddr(card.address));

    // Old row list is only used by the empty-state page.
    for (int i = 0; i < Ui::kMaxLines; i++) HideObj(g_ui.row[i]);

    int idx = page;
    if (idx < 0 || idx >= static_cast<int>(card.coins.size())) idx = 0;
    if (card.coins.empty()) {
        HideObj(g_ui.coin_icon);
        SetText(g_ui.coin_symbol, "");
        SetText(g_ui.coin_chain, "");
        SetText(g_ui.coin_amount, Tr("暂无持仓", "No holdings"));
        SetText(g_ui.coin_price, "");
        SetText(g_ui.coin_change, "");
        HideObj(g_ui.coin_chart);
        return;
    }
    const auto& coin = card.coins[idx];

    SetBigCoinIcon(coin.symbol, coin.coin_id, true);
    SetText(g_ui.coin_symbol, coin.symbol.empty() ? Tr("未知币种", "Unknown") : coin.symbol);
    SetText(g_ui.coin_chain, coin.chain);
    SetText(g_ui.coin_amount, coin.amount);
    SetText(g_ui.coin_price, coin.price.empty() ? Tr("暂无价格", "No price") : coin.price);
    SetText(g_ui.coin_change, coin.change);
    lv_obj_set_style_text_color(g_ui.coin_change, lv_color_hex(coin.change_color), 0);
    SetBigSparkline(coin.coin_id, coin.has_price);
}

void RenderEmptyAssets() {
    ShowInfoMode(false);
    lv_label_set_text(g_ui.badge_label, "HOLD");
    lv_obj_set_style_text_color(g_ui.badge_label, C(0x8CFF6B), 0);
    SetText(g_ui.title, Tr("待机持仓", "Holdings"));
    std::string fiat = web3::FiatCode();
    for (auto& c : fiat) c = static_cast<char>(toupper(static_cast<unsigned char>(c)));
    SetText(g_ui.page, fiat);
    SetText(g_ui.head_left, Tr("暂无持仓", "No holdings"));
    SetText(g_ui.head_right, "");

    for (int i = 0; i < Ui::kMaxLines; i++) {
        HideObj(g_ui.row_div[i]);
        HideObj(g_ui.row_right[i]);
        if (i == 0) {
            ShowObj(g_ui.row[i]); ShowObj(g_ui.row_left[i]);
            lv_obj_set_width(g_ui.row_left[i], 200);
            lv_obj_set_style_text_color(g_ui.row_left[i], C(0xD8E2DB), 0);
            SetText(g_ui.row_left[i], Tr("去管理页登记地址后自动刷新", "Add addresses in settings to refresh"));
        } else if (i == 1) {
            ShowObj(g_ui.row[i]); ShowObj(g_ui.row_left[i]);
            lv_obj_set_width(g_ui.row_left[i], 200);
            lv_obj_set_style_text_color(g_ui.row_left[i], C(0x8D9893), 0);
            SetText(g_ui.row_left[i], Tr("支持 Bitcoin / Ethereum / BSC 等", "Supports Bitcoin / Ethereum / BSC"));
        } else {
            HideObj(g_ui.row[i]);
        }
    }
}

std::vector<WalletCard> BuildWalletCards() {
    auto holdings = web3::Holdings();
    std::vector<WalletCard> cards;
    for (const auto& h : holdings) {
        WalletCard* card = nullptr;
        for (auto& c : cards) {
            if (c.address == h.address) { card = &c; break; }
        }
        if (card == nullptr) {
            cards.push_back({});
            card = &cards.back();
            card->alias = h.alias;
            card->address = h.address;
        }
        CoinEntry entry;
        entry.coin_id = h.coin_id;
        entry.symbol = h.symbol;
        entry.chain = h.chain;
        entry.amount = h.amount + " " + h.symbol;
        if (h.has_price) {
            double unit_price = 0, unit_change = 0;
            web3::PriceOf(h.coin_id, unit_price, unit_change);
            entry.price = "≈ " + FormatFiat(unit_price);
            if (web3::Has24hHistory(h.coin_id)) {
                entry.change = FormatPct(h.change);
                entry.change_color = h.change < 0 ? web3::DownColor() : web3::UpColor();
            } else {
                entry.change = "--%";
            }
            entry.has_price = true;
        }
        card->coins.push_back(std::move(entry));
    }
    return cards;
}

void ScreenTask(void*) {
    Mode mode = kModeNone;
    Mode rendered = kModeNone;
    int addr_page = 0;
    int rendered_addr_page = -1;
    int wallet_index = 0;
    int rendered_wallet = -1;
    int content_page = 0;
    int rendered_content_page = -1;
    int64_t mode_at = 0;
    int64_t idle_at = -1;
    int64_t last_assets_render = 0;
    int64_t next_page_at = 0;
    bool boot_done = false;
    bool boot_started = false;
    char ip[24] = {0};
    std::string last_lang;

    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(500));
        int64_t now = esp_timer_get_time() / 1000;
        int64_t page_ms = PageMs();

        // 语言切换后强制重渲染屏幕
        std::string cur_lang = web3::LangCode() ? web3::LangCode() : "";
        if (cur_lang != last_lang) {
            last_lang = cur_lang;
            rendered = kModeNone;  // 触发下一帧重新渲染
        }

        bool have_ip = GetIp(ip, sizeof(ip));
        DeviceState state = Application::GetInstance().GetDeviceState();

        if (state == kDeviceStateIdle) {
            if (idle_at < 0) idle_at = now;
        } else {
            idle_at = -1;
        }

        // 开机只显示信息页，然后直接进入持仓页（不显示地址页）
        if (!boot_started && mode == kModeNone && have_ip) {
            boot_started = true;
            mode = kModeInfo;
            mode_at = now;
        }
        if (mode == kModeInfo && now - mode_at >= kInfoMs) {
            boot_done = true;
            mode = kModeAssets;
            wallet_index = 0;
            content_page = 0;
            next_page_at = now + page_ms;
            mode_at = now;
        }

        if (g_info_request.exchange(false)) {
            boot_done = true;
            mode = kModeInfo;
            mode_at = now;
        }

        if (boot_done && mode == kModeNone && idle_at >= 0 && now - idle_at >= kIdleDelayMs) {
            mode = kModeAssets;
            wallet_index = 0;
            content_page = 0;
            next_page_at = now + page_ms;
            mode_at = now;
        }
        if (mode == kModeAssets && state != kDeviceStateIdle) {
            mode = kModeNone;
        }

        g_holdings_active.store(mode == kModeAssets);

        // 钱包切换（仅持仓页）
        int delta = g_wallet_delta.exchange(0);
        if (mode == kModeAssets && delta != 0) {
            auto cards = BuildWalletCards();
            int count = static_cast<int>(cards.size());
            if (count < 1) count = 1;
            wallet_index = (wallet_index + delta) % count;
            if (wallet_index < 0) wallet_index += count;
            content_page = 0;
            next_page_at = now + page_ms;
        }

        // 地址页自动翻页（循环）
        if (mode == kModeAddress && now - mode_at >= page_ms) {
            auto wallets = web3::GetWallets();
            int pages = (static_cast<int>(wallets.size()) + kAddressRows - 1) / kAddressRows;
            if (pages < 1) pages = 1;
            addr_page = (addr_page + 1) % pages;
            mode_at = now;
        }

        std::vector<WalletCard> cards;
        int page_count = 1;
        bool no_coins = true;
        bool need_render = (mode != rendered);
        if (mode == kModeAssets) {
            cards = BuildWalletCards();
            if (wallet_index >= static_cast<int>(cards.size()) && !cards.empty()) wallet_index = 0;
            no_coins = cards.empty() ||
                       (wallet_index < static_cast<int>(cards.size()) && cards[wallet_index].coins.empty());
            if (no_coins) {
                if (rendered != kModeAssets || rendered_wallet != -999) need_render = true;
            } else {
                page_count = static_cast<int>(cards[wallet_index].coins.size());
                if (page_count < 1) page_count = 1;
                if (content_page >= page_count) content_page = 0;

                if (page_count > 1 && now >= next_page_at) {
                    content_page = (content_page + 1) % page_count; // 最后一页回到第一页
                    next_page_at = now + page_ms;
                }

                if (wallet_index != rendered_wallet || content_page != rendered_content_page ||
                    rendered != kModeAssets || now - last_assets_render >= page_ms) {
                    need_render = true;
                }
            }
        } else if (mode == kModeAddress) {
            if (addr_page != rendered_addr_page) need_render = true;
        }

        if (!need_render) continue;

        if (mode == kModeNone) {
            if (g_ui.created) {
                DisplayLockGuard lock(g_display);
                ShowPanel(false);
            }
            rendered = mode;
            rendered_addr_page = addr_page;
            rendered_wallet = wallet_index;
            rendered_content_page = content_page;
            continue;
        }
        if (mode == kModeInfo && !have_ip) continue;

        {
            DisplayLockGuard lock(g_display);
            CreateUi();
            ShowPanel(true);
            if (mode == kModeInfo) {
                RenderInfo(ip);
            } else if (mode == kModeAddress) {
                RenderAddressPage(addr_page);
            } else {
                if (no_coins) {
                    RenderEmptyAssets();
                    rendered_wallet = -999;
                    rendered_content_page = 0;
                } else {
                    RenderAssetsCard(cards[wallet_index], wallet_index,
                                     static_cast<int>(cards.size()), content_page, page_count);
                    rendered_wallet = wallet_index;
                    rendered_content_page = content_page;
                }
                last_assets_render = now;
            }
        }
        rendered = mode;
        rendered_addr_page = addr_page;
        ESP_LOGD(kTag, "screen mode=%d wallet=%d page=%d/%d", (int)mode, wallet_index, content_page, page_count);
    }
}  // namespace

namespace web3_ui {

void Start(Display* display) {
    if (g_display != nullptr) {
        return;
    }
    g_display = display;
    web3_logo::Prefetch();
    xTaskCreate(ScreenTask, "web3_screen", 8192, nullptr, 2, nullptr);
}

void RequestInfo() {
    g_info_request.store(true);
}

void NextWallet() {
    g_wallet_delta.store(1);
}

void PrevWallet() {
    g_wallet_delta.store(-1);
}

bool IsHoldingsActive() {
    return g_holdings_active.load();
}

}  // namespace web3_ui
