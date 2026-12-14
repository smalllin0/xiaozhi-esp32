#ifndef _JIUCHUAN_BOARD_MCP_TOOL_H_
#define _JIUCHUAN_BOARD_MCP_TOOL_H_

#include "mcp_server.h"
#include "esp_lcd_types.h"


class SdCard;
class SdAudioPlayer;
class Backlight;


class BoardMcpTool {
public:
    BoardMcpTool(SdCard& sd_card, SdAudioPlayer& sd_audio, esp_lcd_panel_handle_t& panel, Backlight* backlight);

    void Initialize();

private:
    ToolResult HandleSdCardList(const PropertyList& properties);
    ToolResult HandleSdCardPlay(const PropertyList& properties);
    ToolResult HandleSdCardControl(const PropertyList& properties);
    ToolResult HandleScreenControl(const PropertyList& properties);
    esp_err_t ApplyScreenState(bool on);

    SdCard&                 sd_card_;
    SdAudioPlayer&          sd_audio_;
    esp_lcd_panel_handle_t& panel_;
    Backlight*              backlight_{nullptr};
};

#endif  // _JIUCHUAN_BOARD_MCP_TOOL_H_
