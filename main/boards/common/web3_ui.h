#ifndef WEB3_UI_H
#define WEB3_UI_H

class Display;

// 星智 1.54 寸屏幕上的 Web3 覆盖层：开机信息页 → 地址页 → 待机资产页。
namespace web3_ui {

// 必须在显示初始化之后调用（板级构造函数末尾）
void Start(Display* display);

// 长按 BOOT：重新展示管理页信息（只置标志，由屏幕任务绘制）
void RequestInfo();

// 持仓页活动时：切换钱包（供板级音量长按调用）
void NextWallet();
void PrevWallet();
bool IsHoldingsActive();

}  // namespace web3_ui

#endif  // WEB3_UI_H
