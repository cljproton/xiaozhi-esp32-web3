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

enum LineKind {
    kLineChain,
    kLineToken,
    kLineDivider,
};

struct RenderLine {
    LineKind kind = kLineToken;
    std::string left;
    std::string right;
    std::string coin_id;
    std::string symbol;
    uint32_t right_color = 0x8D9893;
};

struct WalletCard {
    std::string alias;
    std::string address;
    std::vector<RenderLine> lines;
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
    lv_obj_set_size(g_ui.card, LV_PCT(100), 198);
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
    lv_obj_set_size(g_ui.body, 208, 160);
    lv_obj_set_pos(g_ui.body, 8, 30);
    lv_obj_set_style_bg_opa(g_ui.body, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(g_ui.body, 0, 0);
    lv_obj_set_style_pad_all(g_ui.body, 0, 0);
    lv_obj_clear_flag(g_ui.body, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_clip_corner(g_ui.body, false, 0);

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

std::string Sparkline(const std::string& coin_id) {
    auto hist = web3::PriceHistory7d(coin_id);
    if (hist.size() < 2) return "";
    // 取最近 12 个点
    size_t n = hist.size();
    size_t start = n > 12 ? n - 12 : 0;
    double lo = hist[start], hi = hist[start];
    for (size_t i = start; i < n; i++) { if (hist[i] < lo) lo = hist[i]; if (hist[i] > hi) hi = hist[i]; }
    double range = hi - lo;
    static const char* bars[] = {"_", ".", "-", "=", "~", "^"};
    std::string out;
    for (size_t i = start; i < n; i++) {
        int level = 0;
        if (range > 0) level = static_cast<int>((hist[i] - lo) / range * 5.0 + 0.5);
        if (level < 0) level = 0;
        if (level > 5) level = 5;
        out += bars[level];
    }
    return out;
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
        if (card->lines.empty() || card->lines.back().left != h.chain) {
            // 避免同链重复标题（理论上不会，但防御）
            bool has_chain = false;
            for (const auto& l : card->lines) {
                if (l.kind == kLineChain && l.left == h.chain) { has_chain = true; break; }
            }
            if (!has_chain) {
                if (!card->lines.empty()) {
                    RenderLine div; div.kind = kLineDivider; div.right_color = 0x2B3640; card->lines.push_back(div);
                }
                RenderLine ch; ch.kind = kLineChain; ch.left = h.chain; ch.right_color = 0x49DCB1; card->lines.push_back(ch);
            }
        }
        RenderLine token;
        token.kind = kLineToken;
        token.coin_id = h.coin_id;
        token.symbol = h.symbol;
        token.left = h.amount + " " + h.symbol;
        if (h.has_price) {
            token.right = "";
            token.right_color = 0x8D9893;
        } else {
            token.right = "暂无价格";
            token.right_color = 0x8D9893;
        }
        card->lines.push_back(token);

        if (h.has_price) {
            double unit_price = 0, unit_change = 0;
            web3::PriceOf(h.coin_id, unit_price, unit_change);
            RenderLine fiat;
            fiat.kind = kLineToken;
            fiat.coin_id = h.coin_id;
            fiat.symbol = h.symbol;
            fiat.left = "≈ " + FormatFiat(unit_price);  // 当前单价，不是持仓估值
            if (web3::Has24hHistory(h.coin_id)) {
                fiat.right = FormatPct(h.change);
                fiat.right_color = h.change < 0 ? web3::DownColor() : web3::UpColor();
            } else {
                fiat.right = "--%";
                fiat.right_color = 0x8D9893;
            }
            card->lines.push_back(fiat);
        }
    }
    return cards;
}

void RenderInfo(const char* ip) {
    ShowInfoMode(true);
    lv_label_set_text(g_ui.badge_label, "WEB3");
    lv_obj_set_style_text_color(g_ui.badge_label, C(0x8CFF6B), 0);
    SetText(g_ui.title, "管理入口");
    SetText(g_ui.page, "本机");

    char url[48];
    snprintf(url, sizeof(url), "%s:8080", ip);

    SetText(g_ui.info_l1[0], "浏览器打开");
    SetText(g_ui.info_r1[0], "LAN");
    lv_obj_set_style_text_color(g_ui.info_r1[0], C(0x49DCB1), 0);
    lv_obj_set_style_text_font(g_ui.info_l2[0], &BUILTIN_TEXT_FONT, 0);
    lv_obj_set_style_text_color(g_ui.info_l2[0], C(0xF3F7F4), 0);
    SetText(g_ui.info_l2[0], url);
    std::string pin = web3::ScreenPin();
    SetText(g_ui.info_l3[0], pin.empty() ? "配对码已自定义（串口可查）" : ("配对码  " + pin));
    lv_obj_set_style_text_color(g_ui.info_l3[0], pin.empty() ? C(0x8D9893) : C(0xFFBF5F), 0);

    SetText(g_ui.info_l1[1], "安全模式");
    SetText(g_ui.info_r1[1], "SAFE");
    lv_obj_set_style_text_color(g_ui.info_r1[1], C(0x8CFF6B), 0);
    lv_obj_set_style_text_font(g_ui.info_l2[1], &font_noto_sans_basic_14_1, 0);
    lv_obj_set_style_text_color(g_ui.info_l2[1], C(0xD8E2DB), 0);
    SetText(g_ui.info_l2[1], "只读钱包 · 私钥不入设备");
    SetText(g_ui.info_l3[1], "长按 BOOT 重看 / 持仓页长按音量键切钱包");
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
    SetText(g_ui.title, "钱包地址");
    char pbuf[24];
    snprintf(pbuf, sizeof(pbuf), "%d/%d", page + 1, pages);
    SetText(g_ui.page, pbuf);

    for (int i = 0; i < kAddressRows; i++) {
        int index = page * kAddressRows + i;
        if (index >= static_cast<int>(wallets.size())) {
            ShowObj(g_ui.info_card[i]);
            SetText(g_ui.info_l1[i], "空位");
            SetText(g_ui.info_r1[i], "");
            lv_obj_set_style_text_font(g_ui.info_l2[i], &font_noto_sans_basic_14_1, 0);
            lv_obj_set_style_text_color(g_ui.info_l2[i], C(0x66726C), 0);
            SetText(g_ui.info_l2[i], "可在管理页继续添加地址");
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

void SetCoinIcon(int idx, const std::string& symbol, bool visible) {
    if (idx < 0 || idx >= Ui::kMaxLines) return;
    if (!visible || symbol.empty()) {
        lv_obj_add_flag(g_ui.row_icon[idx], LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_pos(g_ui.row_left[idx], 2, 2);
        return;
    }
    std::string sym = symbol;
    for (auto& c : sym) c = static_cast<char>(toupper(static_cast<unsigned char>(c)));
    uint32_t bg = 0x888888;
    const char* letter = sym.c_str();
    if (sym == "BTC") { bg = 0xF7931A; letter = "B"; }
    else if (sym == "ETH") { bg = 0x627EEA; letter = "E"; }
    else if (sym == "BNB") { bg = 0xF3BA2F; letter = "B"; }
    else if (sym == "SOL") { bg = 0x14F195; letter = "S"; }
    else if (sym == "USDT") { bg = 0x26A17B; letter = "T"; }
    else if (sym == "USDC") { bg = 0x2775CA; letter = "U"; }
    static std::string s_letter;
    if (!(sym=="BTC"||sym=="ETH"||sym=="BNB"||sym=="SOL"||sym=="USDT"||sym=="USDC")) { bg = 0x8A9690; s_letter = sym.empty() ? "?" : sym.substr(0,1); letter = s_letter.c_str(); }
    lv_obj_set_style_bg_color(g_ui.row_icon[idx], lv_color_hex(bg), 0);
    lv_label_set_text(g_ui.row_icon_label[idx], letter);
    const lv_img_dsc_t* img = web3_logo::GetIcon(sym.c_str());
    if (img != nullptr) {
        lv_image_set_src(g_ui.row_icon_img[idx], img);
        lv_obj_clear_flag(g_ui.row_icon_img[idx], LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(g_ui.row_icon_label[idx], LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(g_ui.row_icon_img[idx], LV_OBJ_FLAG_HIDDEN);
        lv_obj_clear_flag(g_ui.row_icon_label[idx], LV_OBJ_FLAG_HIDDEN);
    }
    lv_obj_clear_flag(g_ui.row_icon[idx], LV_OBJ_FLAG_HIDDEN);
    lv_obj_set_pos(g_ui.row_left[idx], 26, 2);
}

void SetSparkline(int idx, const std::string& coin_id, bool visible) {
    if (idx < 0 || idx >= Ui::kMaxLines) return;
    if (!visible || coin_id.empty()) {
        lv_obj_add_flag(g_ui.row_chart[idx], LV_OBJ_FLAG_HIDDEN);
        return;
    }
    auto hist = web3::PriceHistory7d(coin_id);
    if (hist.size() < 3) {
        lv_obj_add_flag(g_ui.row_chart[idx], LV_OBJ_FLAG_HIDDEN);
        return;
    }
    size_t n = hist.size();
    size_t start = n > 16 ? n - 16 : 0;
    size_t count = n - start;
    double lo = hist[start], hi = hist[start];
    for (size_t i = start; i < n; i++) { if (hist[i] < lo) lo = hist[i]; if (hist[i] > hi) hi = hist[i]; }
    double range = hi - lo;
    if (range <= 0) range = 1.0;

    const int w = 48;
    const int h = 14;
    for (size_t i = 0; i < count; i++) {
        double v = hist[start + i];
        int x = (count == 1) ? 0 : static_cast<int>(i * (w - 1) / (count - 1));
        int y = h - 1 - static_cast<int>((v - lo) / range * (h - 1) + 0.5);
        if (y < 0) y = 0;
        if (y > h - 1) y = h - 1;
        g_ui.chart_pts[idx][i].x = x;
        g_ui.chart_pts[idx][i].y = y;
    }
    lv_line_set_points(g_ui.row_chart[idx], g_ui.chart_pts[idx], static_cast<uint32_t>(count));
    bool up = hist[n - 1] >= hist[start];
    lv_obj_set_style_line_color(g_ui.row_chart[idx], C(up ? web3::UpColor() : web3::DownColor()), 0);
    lv_obj_clear_flag(g_ui.row_chart[idx], LV_OBJ_FLAG_HIDDEN);
}

void RenderAssetsCard(const WalletCard& card, int wallet_index, int wallet_count, int page, int page_count) {
    ShowInfoMode(false);
    lv_label_set_text(g_ui.badge_label, "HOLD");
    lv_obj_set_style_text_color(g_ui.badge_label, C(0x8CFF6B), 0);
    SetText(g_ui.title, "待机持仓");
    char pbuf[48];
    std::string fiat = web3::FiatCode();
    for (auto& c : fiat) c = static_cast<char>(toupper(static_cast<unsigned char>(c)));
    snprintf(pbuf, sizeof(pbuf), "%s %d/%d", fiat.c_str(), wallet_index + 1, wallet_count);
    SetText(g_ui.page, pbuf);

    SetText(g_ui.head_left, card.alias.empty() ? "钱包" : card.alias);
    SetText(g_ui.head_right, ShortAddr(card.address));

    int total = static_cast<int>(card.lines.size());
    int start = page * Ui::kMaxLines;
    if (start < 0) start = 0;
    if (start > total) start = 0;

    for (int i = 0; i < Ui::kMaxLines; i++) {
        int idx = start + i;
        if (idx >= total) {
            HideObj(g_ui.row[i]);
            continue;
        }
        const auto& line = card.lines[idx];
        ShowObj(g_ui.row[i]);
        if (line.kind == kLineDivider) {
            ShowObj(g_ui.row_div[i]);
            HideObj(g_ui.row_left[i]);
            HideObj(g_ui.row_right[i]);
            SetCoinIcon(i, "", false);
            lv_obj_add_flag(g_ui.row_chart[i], LV_OBJ_FLAG_HIDDEN);
            continue;
        }
        HideObj(g_ui.row_div[i]);
        ShowObj(g_ui.row_left[i]);

        if (line.kind == kLineChain) {
            SetCoinIcon(i, "", false);
            lv_obj_add_flag(g_ui.row_chart[i], LV_OBJ_FLAG_HIDDEN);
            lv_obj_set_style_text_color(g_ui.row_left[i], C(0x49DCB1), 0);
            lv_obj_set_style_text_font(g_ui.row_left[i], &font_noto_sans_basic_14_1, 0);
            lv_obj_set_width(g_ui.row_left[i], 200);
            SetText(g_ui.row_left[i], line.left);
            HideObj(g_ui.row_right[i]);
            continue;
        }

        // token / fiat line
        bool fiat_line = (line.left.rfind("≈ ", 0) == 0);
        bool show_icon = (!fiat_line && !line.coin_id.empty());
        SetCoinIcon(i, line.symbol, show_icon);
        if (!fiat_line && !line.coin_id.empty()) {
            SetSparkline(i, line.coin_id, true);  // 走势图放代币行，与涨跌%分行
        } else {
            lv_obj_add_flag(g_ui.row_chart[i], LV_OBJ_FLAG_HIDDEN);
        }
        lv_obj_set_style_text_font(g_ui.row_left[i], &font_noto_sans_basic_14_1, 0);
        lv_obj_set_style_text_color(g_ui.row_left[i], fiat_line ? C(0x8D9893) : C(0xF3F7F4), 0);
        int left_w = line.right.empty() ? 200 : 126;
        if (show_icon) left_w -= 24;
        if (!fiat_line && !line.coin_id.empty()) left_w -= 56; // 代币行给走势图留空间
        if (left_w < 60) left_w = 60;
        lv_obj_set_width(g_ui.row_left[i], left_w);
        SetText(g_ui.row_left[i], line.left);

        if (!line.right.empty()) {
            ShowObj(g_ui.row_right[i]);
            lv_obj_set_style_text_color(g_ui.row_right[i], lv_color_hex(line.right_color), 0);
            SetText(g_ui.row_right[i], line.right);
        } else {
            HideObj(g_ui.row_right[i]);
        }
    }
}

void RenderEmptyAssets() {
    ShowInfoMode(false);
    lv_label_set_text(g_ui.badge_label, "HOLD");
    lv_obj_set_style_text_color(g_ui.badge_label, C(0x8CFF6B), 0);
    SetText(g_ui.title, "待机持仓");
    std::string fiat = web3::FiatCode();
    for (auto& c : fiat) c = static_cast<char>(toupper(static_cast<unsigned char>(c)));
    SetText(g_ui.page, fiat);
    SetText(g_ui.head_left, "暂无持仓");
    SetText(g_ui.head_right, "");

    for (int i = 0; i < Ui::kMaxLines; i++) {
        HideObj(g_ui.row_div[i]);
        HideObj(g_ui.row_right[i]);
        if (i == 0) {
            ShowObj(g_ui.row[i]); ShowObj(g_ui.row_left[i]);
            lv_obj_set_width(g_ui.row_left[i], 200);
            lv_obj_set_style_text_color(g_ui.row_left[i], C(0xD8E2DB), 0);
            SetText(g_ui.row_left[i], "去管理页登记地址后自动刷新");
        } else if (i == 1) {
            ShowObj(g_ui.row[i]); ShowObj(g_ui.row_left[i]);
            lv_obj_set_width(g_ui.row_left[i], 200);
            lv_obj_set_style_text_color(g_ui.row_left[i], C(0x8D9893), 0);
            SetText(g_ui.row_left[i], "支持 Bitcoin / Ethereum / BSC 等");
        } else {
            HideObj(g_ui.row[i]);
        }
    }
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

    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(500));
        int64_t now = esp_timer_get_time() / 1000;
        int64_t page_ms = PageMs();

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
        bool need_render = (mode != rendered);
        if (mode == kModeAssets) {
            cards = BuildWalletCards();
            if (cards.empty()) {
                if (rendered != kModeAssets || rendered_wallet != -999) need_render = true;
            } else {
                if (wallet_index >= static_cast<int>(cards.size())) wallet_index = 0;
                int total = static_cast<int>(cards[wallet_index].lines.size());
                page_count = (total + Ui::kMaxLines - 1) / Ui::kMaxLines;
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
                if (cards.empty()) {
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
