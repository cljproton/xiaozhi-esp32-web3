idf_component_register(
    SRCS "web3_http.cc" "web3_http_pool.cc" "web3_wallet.cc" "web3_news.cc" "web3_evm.cc" "web3_price.cc" "web3_sync.cc" "web3_web.cc" "web3_tts.cc" "web3_logo_fs.cc" "fs_icons.cc" "edge_token.c" "web3_utils.cc"
    INCLUDE_DIRS "include"
    PRIV_INCLUDE_DIRS "${CMAKE_CURRENT_LIST_DIR}/../../managed_components/lvgl__lvgl/src/libs/lodepng"
    REQUIRES esp_http_client joltwallet__littlefs esp_http_server esp_websocket_client cjson nvs_flash mbedtls esp_timer esp_hw_support freertos esp_netif lwip lvgl
    # 全球可达的公开图标库里没有的代币，直接内置（48x48 PNG）
    EMBED_FILES "icons/steth.png" "icons/wsteth.png"
)
