#pragma once

// What tools/deploy.py and the update code need to know about a firmware image. The linker puts
// kAppInfo (defined in main.cpp) right behind esp_app_desc_t, so it can be read from the .bin file
// and from a partition at a fixed offset. Keep the layout: other versions read it too.
struct AppInfo {
    char magic[8];
    char version[16]; // FIRMWARE_VERSION
    char board[32];   // CONFIG_APP_BOARD_ID, the name deploy.py uses for the board
    char chip[8];     // "v1" (ESP32-P4 before v3.0) or "v3"
    char hosted[16];  // ESP-Hosted version the C6 needs
};

extern const AppInfo kAppInfo;
