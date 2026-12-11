# An MCP-based Chatbot

（中文 | [English](README.md) | [日本語](README_ja.md)）

## 介绍

📖 [小智 AI 教程与帮助](https://docs.xiaozhi.me/zh/)

👉 [人类：给 AI 装摄像头 vs AI：当场发现主人三天没洗头【bilibili】](https://www.bilibili.com/video/BV1bpjgzKEhd/)

👉 [手工打造你的 AI 女友，新手入门教程【bilibili】](https://www.bilibili.com/video/BV1XnmFYLEJN/)

小智 AI 聊天机器人作为一个语音交互入口，利用 Qwen / DeepSeek 等大模型的 AI 能力，通过 MCP 协议实现多端控制。

<img src="docs/mcp-based-graph.jpg" alt="通过MCP控制万物" width="320">

## 近期更新

- 项目现在要求 ESP-IDF v6.0.1 或以上版本，推荐使用 [ESP-IDF `release/v6.1`](https://github.com/espressif/esp-idf/tree/release/v6.1) 分支。不再支持 ESP-IDF 5.x。当前矩阵包含 171 个变体，其中 ESP32-S31 变体需要 IDF 6.1 或以上版本。
- MQTT 和 BluFi 加密已迁移到 PSA Crypto，同时完成了 IDF 6 组件拆分及第三方依赖兼容处理。
- 加固了音频流水线并发、MQTT/UDP 数据包校验和发布矩阵选择逻辑。
- 使用 ESP-SR 2.4.7 时，ESP32-P4 Rev1 和 Rev3 均支持 IDF 6。

### 已实现功能

- 支持 Wi-Fi、有线以太网、USB RNDIS，以及 ML307/EC801E 或 NT26 Cat.1 4G 网络；部分硬件支持 Wi-Fi 与 4G 切换
- 基于 [ESP-SR](https://github.com/espressif/esp-sr) 的离线语音唤醒，支持自定义唤醒词
- 支持两种通信传输方式：[WebSocket](docs/websocket_zh.md) 和 [MQTT + UDP](docs/mqtt-udp_zh.md)
- 采用 Opus 音频流，既支持传统的流式 ASR + LLM + TTS 方案，也支持 Realtime 端到端语音模型；具备 AEC 的硬件可实现实时全双工交互
- 声纹识别，识别当前说话人的身份 [3D Speaker](https://github.com/modelscope/3D-Speaker)
- OLED / LCD 显示屏，支持表情和丰富的情绪呈现；部分硬件支持摄像头视觉输入
- 电量显示与电源管理
- 提供 38 种界面语言；语音提示优先使用本地化资源，缺失时自动回退到英文
- 支持 ESP32、ESP32-C3、ESP32-C5、ESP32-C6、ESP32-S3、ESP32-P4 芯片平台
- 支持热点和 BluFi 两种 Wi-Fi 配网方式
- 通过设备端 MCP 实现设备控制（音量、灯光、电机、GPIO 等）
- 通过云端 MCP 扩展大模型能力（智能家居控制、PC桌面操作、知识搜索、邮件收发等）
- 自定义唤醒词、字体、表情与聊天背景，支持网页端在线修改 ([自定义Assets生成器](https://github.com/78/xiaozhi-assets-generator))

## 硬件

### 面包板手工制作实践

按步骤搭建请参考：

👉 [ESP32-S3 面包板教程](https://docs.xiaozhi.me/zh/hardware/breadboard-esp32-s3.html)

面包板效果图如下：

![面包板效果图](docs/v1/wiring2.jpg)

### 支持 138 个板卡目录、171 个固件发布变体（仅展示部分）

- <a href="https://oshwhub.com/li-chuang-kai-fa-ban/li-chuang-shi-zhan-pai-esp32-s3-kai-fa-ban" target="_blank" title="立创·实战派 ESP32-S3 开发板">立创·实战派 ESP32-S3 开发板</a>
- <a href="https://github.com/espressif/esp-box" target="_blank" title="乐鑫 ESP32-S3-BOX-3">乐鑫 ESP32-S3-BOX-3</a>
- <a href="https://docs.m5stack.com/zh_CN/core/CoreS3" target="_blank" title="M5Stack CoreS3">M5Stack CoreS3</a>
- <a href="https://docs.m5stack.com/en/atom/Atomic%20Echo%20Base" target="_blank" title="AtomS3R + Echo Base">M5Stack AtomS3R + Echo Base</a>
- <a href="https://gf.bilibili.com/item/detail/1108782064" target="_blank" title="神奇按钮 2.4">神奇按钮 2.4</a>
- <a href="https://www.waveshare.net/shop/ESP32-S3-Touch-AMOLED-1.8.htm" target="_blank" title="微雪电子 ESP32-S3-Touch-AMOLED-1.8">微雪电子 ESP32-S3-Touch-AMOLED-1.8</a>
- <a href="https://github.com/Xinyuan-LilyGO/T-Circle-S3" target="_blank" title="LILYGO T-Circle-S3">LILYGO T-Circle-S3</a>
- <a href="https://oshwhub.com/tenclass01/xmini_c3" target="_blank" title="虾哥 Mini C3">虾哥 Mini C3</a>
- <a href="https://oshwhub.com/movecall/cuican-ai-pendant-lights-up-y" target="_blank" title="Movecall CuiCan ESP32S3">璀璨·AI 吊坠</a>
- <a href="https://github.com/WMnologo/xingzhi-ai" target="_blank" title="无名科技Nologo-星智-1.54">无名科技 Nologo-星智-1.54TFT</a>
- <a href="https://www.seeedstudio.com/SenseCAP-Watcher-W1-A-p-5979.html" target="_blank" title="SenseCAP Watcher">SenseCAP Watcher</a>
- <a href="https://www.bilibili.com/video/BV1BHJtz6E2S/" target="_blank" title="ESP-HI 超低成本机器狗">ESP-HI 超低成本机器狗</a>

<div style="display: flex; justify-content: space-between;">
  <a href="docs/v1/lichuang-s3.jpg" target="_blank" title="立创·实战派 ESP32-S3 开发板">
    <img src="docs/v1/lichuang-s3.jpg" width="240" />
  </a>
  <a href="docs/v1/espbox3.jpg" target="_blank" title="乐鑫 ESP32-S3-BOX3">
    <img src="docs/v1/espbox3.jpg" width="240" />
  </a>
  <a href="docs/v1/m5cores3.jpg" target="_blank" title="M5Stack CoreS3">
    <img src="docs/v1/m5cores3.jpg" width="240" />
  </a>
  <a href="docs/v1/atoms3r.jpg" target="_blank" title="AtomS3R + Echo Base">
    <img src="docs/v1/atoms3r.jpg" width="240" />
  </a>
  <a href="docs/v1/magiclick.jpg" target="_blank" title="神奇按钮 2.4">
    <img src="docs/v1/magiclick.jpg" width="240" />
  </a>
  <a href="docs/v1/waveshare.jpg" target="_blank" title="微雪电子 ESP32-S3-Touch-AMOLED-1.8">
    <img src="docs/v1/waveshare.jpg" width="240" />
  </a>
  <a href="docs/v1/lilygo-t-circle-s3.jpg" target="_blank" title="LILYGO T-Circle-S3">
    <img src="docs/v1/lilygo-t-circle-s3.jpg" width="240" />
  </a>
  <a href="docs/v1/xmini-c3.jpg" target="_blank" title="虾哥 Mini C3">
    <img src="docs/v1/xmini-c3.jpg" width="240" />
  </a>
  <a href="docs/v1/movecall-cuican-esp32s3.jpg" target="_blank" title="CuiCan">
    <img src="docs/v1/movecall-cuican-esp32s3.jpg" width="240" />
  </a>
  <a href="docs/v1/wmnologo_xingzhi_1.54.jpg" target="_blank" title="无名科技Nologo-星智-1.54">
    <img src="docs/v1/wmnologo_xingzhi_1.54.jpg" width="240" />
  </a>
  <a href="docs/v1/sensecap_watcher.jpg" target="_blank" title="SenseCAP Watcher">
    <img src="docs/v1/sensecap_watcher.jpg" width="240" />
  </a>
  <a href="docs/v1/esp-hi.jpg" target="_blank" title="ESP-HI 超低成本机器狗">
    <img src="docs/v1/esp-hi.jpg" width="240" />
  </a>
</div>


## Web3 Vault 功能（新增）

小智 AI 现在内置了 **Web3 Vault** 功能，让你的 AI 设备变身为区块链资产查看器：

### 核心特性

- **只读钱包**：设备上无私钥/助记词/API Key，AI 不可见地址与密钥
- **多链支持**：Ethereum、BSC、Polygon、Base、Arbitrum、Optimism 六大主流公链
- **35 种预置代币**：USDT、USDC、DAI、WETH、WBTC、LINK、UNI、AAVE、STETH 等主流资产一键添加
- **自定义代币**：支持任意 ERC-20 合约地址，自动链上获取 symbol/decimals
- **链上预言机定价**：完全走 Chainlink Feed，全球网络可用，无需 CoinGecko/DexScreener
- **7 天走势图**：首启自动回填历史数据，屏幕完整显示价格曲线
- **代币图标**：jsdelivr CDN 兜底 + 内置 stETH/wstETH 图标，无图标自动回退字母徽标
- **中英双语**：Web 管理页与屏幕同步切换中英文

### Web 管理界面

| 登录页 | 主控制台 | 钱包管理 | 链与代币 | 图标上传 |
|--------|----------|----------|----------|----------|
| ![登录页](docs/v1/web3-login.png) | ![主控制台](docs/v1/web3-dashboard.png) | ![钱包管理](docs/v1/web3-wallets.png) | ![链与代币](docs/v1/web3-chains.png) | ![图标上传](docs/v1/web3-icon-upload.png) |

### 新手入门教程

#### 1. 硬件准备
- ESP32-S3 开发板（推荐 1.54寸 TFT 屏幕版本）
- USB 数据线
- WiFi 网络（支持 2.4GHz）

#### 2. 固件烧录
```bash
# 方式一：使用官方在线烧录工具（推荐新手）
# 访问 https://xiaozhi.me/flash 进行在线烧录

# 方式二：本地编译烧录
git clone --recursive https://github.com/78/xiaozhi-esp32-web3.git
cd xiaozhi-esp32-web3
. /path/to/esp-idf/export.sh
idf.py set-target esp32s3
idf.py build flash monitor
```

#### 3. 设备配网
1. 设备上电后自动进入配网模式（屏幕显示二维码/热点信息）
2. 手机连接设备热点 `XiaoZhi-xxxx`
3. 浏览器访问 `http://192.168.4.1` 配置 WiFi
4. 设备连网后自动启动，屏幕显示配对码

#### 4. Web 管理页访问
1. 浏览器打开 `http://<设备IP>:8080`
2. 用户名：`web3`，密码：屏幕显示的 6 位配对码
3. 进入主控制台，开始添加钱包和代币

#### 5. 添加钱包地址
1. 点击「钱包」面板 → 「添加钱包」
2. 填写别名（如「主钱包」）和钱包地址
3. 选择链类型：Bitcoin 或 EVM
3. 点击添加，设备自动开始同步余额

#### 6. 添加代币
1. 点击「链与代币」面板 → 「添加 RPC」
2. 启用需要的链（Ethereum、BSC、Polygon 等）
3. 点击「自定义代币」或选择预置代币
4. 自定义代币：填入合约地址，符号/精度留空自动链上获取

#### 7. 上传代币图标（可选）
1. 在代币设置中点击「上传图标」
2. 填入图标 Key（小写符号，如 `pepe`）
2. 选择 PNG 文件（≤50KB），自动裁剪预览
3. 点击上传，覆盖默认字母徽标

### Web3 Vault 使用指南

#### 屏幕页面说明
- **信息页**：显示设备 IP、配对码、安全模式说明
- **地址页**：轮播显示所有钱包地址（别名、链、完整地址）
- **持仓页**：单币种大卡显示（图标、符号、链名、余额、价格、涨跌幅、7天走势图）

#### 操作交互
| 动作 | 触发方式 |
|------|----------|
| 切换钱包 | 长按音量键 / 屏幕长按 |
| 切换语言 | Web端切换 → 屏幕自动同步 |
| 刷新数据 | Web端点击「刷新数据」/ 长按 BOOT 键 |
| 查看配对码 | 长按 BOOT 键 |

#### 常见问题
| 问题 | 解决方案 |
|------|----------|
| 价格显示「暂无价格」 | 检查网络连接，等待下次自动刷新（每 10 分钟） |
| 代币图标不显示 | 检查网络是否能访问 cdn.jsdelivr.net，或手动上传图标 |
| 余额显示「待刷新」 | 等待下次同步周期，或 Web 端点击「刷新数据」 |
| 屏幕显示乱码 | 切换语言后重启设备，或检查字体文件是否完整 |

---

## 软件

### 固件烧录

新手第一次操作建议先不要搭建开发环境，直接使用免开发环境烧录的固件。

固件默认接入 [xiaozhi.me](https://xiaozhi.me) 官方服务器，个人用户注册账号可以免费使用 Qwen 实时模型。

👉 [新手烧录固件教程](https://docs.xiaozhi.me/zh/firmware/flashing.html)

### 开发环境

- Cursor 或 VSCode
- 安装 ESP-IDF 插件。最低要求为 [ESP-IDF v6.0.1](https://github.com/espressif/esp-idf/releases/tag/v6.0.1)，推荐 [ESP-IDF `release/v6.1`](https://github.com/espressif/esp-idf/tree/release/v6.1) 分支。不再支持 ESP-IDF 5.x
- Linux 比 Windows 更好，编译速度快，也免去驱动问题的困扰
- 本项目使用 Google C++ 代码风格，提交代码时请确保符合规范

请使用 `release/v6.1` 分支，避免使用 `v6.1` 发布标签；该标签在 ESP32-C3 上存在 Wi-Fi 初始化失败的报告，详见 [#2344](https://github.com/78/xiaozhi-esp32/issues/2344)。切换 SDK 版本后，请在 ESP-IDF 目录执行 `git submodule update --init --recursive`，重新加载其 `export.sh`，并在本项目中执行 `idf.py fullclean` 后重新编译。

### 开发者文档

- [自定义开发板指南](docs/custom-board_zh.md) - 学习如何为小智 AI 创建自定义开发板
- [OTA 配置、激活与固件升级接口](docs/ota_zh.md) - 设备引导 HTTP 接口及协议能力上报
- [MCP 协议物联网控制用法说明](docs/mcp-usage_zh.md) - 了解如何通过 MCP 协议控制物联网设备
- [MCP 协议交互流程](docs/mcp-protocol_zh.md) - 设备端 MCP 协议的实现方式
- [MQTT + UDP 混合通信协议文档](docs/mqtt-udp_zh.md)
- [一份详细的 WebSocket 通信协议文档](docs/websocket_zh.md)

## 大模型配置

如果你已经拥有一个小智 AI 聊天机器人设备，并且已接入官方服务器，可以登录 [xiaozhi.me](https://xiaozhi.me) 控制台进行配置。

👉 [后台操作视频教程（旧版界面）](https://www.bilibili.com/video/BV1jUCUY2EKM/)

## 相关开源项目

在个人电脑上部署服务器，可以参考以下第三方开源的项目：

- [xinnan-tech/xiaozhi-esp32-server](https://github.com/xinnan-tech/xiaozhi-esp32-server) Python 服务器
- [joey-zhou/xiaozhi-esp32-server-java](https://github.com/joey-zhou/xiaozhi-esp32-server-java) Java 服务器
- [AnimeAIChat/xiaozhi-server-go](https://github.com/AnimeAIChat/xiaozhi-server-go) Golang 服务器
- [hackers365/xiaozhi-esp32-server-golang](https://github.com/hackers365/xiaozhi-esp32-server-golang) Golang 服务器

使用小智通信协议的第三方客户端项目：

- [huangjunsen0406/py-xiaozhi](https://github.com/huangjunsen0406/py-xiaozhi) Python 客户端
- [TOM88812/xiaozhi-android-client](https://github.com/TOM88812/xiaozhi-android-client) Android 客户端
- [100askTeam/xiaozhi-linux](http://github.com/100askTeam/xiaozhi-linux) 百问科技提供的 Linux 客户端
- [78/xiaozhi-sf32](https://github.com/78/xiaozhi-sf32) 思澈科技的蓝牙芯片固件
- [QuecPython/solution-xiaozhiAI](https://github.com/QuecPython/solution-xiaozhiAI) 移远提供的 QuecPython 固件

## 关于项目

这是一个由虾哥开源的 ESP32 项目，以 MIT 许可证发布，允许任何人免费使用，修改或用于商业用途。

我们希望通过这个项目，能够帮助大家了解 AI 硬件开发，将当下飞速发展的大语言模型应用到实际的硬件设备中。

如果你有任何想法或建议，请随时提出 Issues 或加入 [Discord](https://discord.gg/C759fGMBcZ) 或 QQ 群：1034828326

## Star History

<a href="https://star-history.com/#78/xiaozhi-esp32&Date">
 <picture>
   <source media="(prefers-color-scheme: dark)" srcset="https://api.star-history.com/svg?repos=78/xiaozhi-esp32&type=Date&theme=dark" />
   <source media="(prefers-color-scheme: light)" srcset="https://api.star-history.com/svg?repos=78/xiaozhi-esp32&type=Date" />
   <img alt="Star History Chart" src="https://api.star-history.com/svg?repos=78/xiaozhi-esp32&type=Date" />
 </picture>
</a>
