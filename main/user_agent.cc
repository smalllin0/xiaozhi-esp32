#include "user_agent.h"
#include "esp_app_desc.h"

std::string GetUserAgent()
{
    auto app_desc = esp_app_get_description();
    if (app_desc == nullptr || app_desc->version[0] == '\0') {
        return std::string(BOARD_NAME);
    }
    // reserve 避免多次扩容（"BOARD/version" 通常 < 64 字节）
    std::string ua;
    ua.reserve(64);
    ua += BOARD_NAME;
    ua += '/';
    ua += app_desc->version;
    return ua;
}