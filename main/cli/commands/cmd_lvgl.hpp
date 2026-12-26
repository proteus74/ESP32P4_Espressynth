#pragma once

// LVGL refresh control, for measuring how much the display rendering disturbs the audio render
// task (compare p50/p99/peak in the WebSocket "cpuLoad" status with and without it), plus two
// helpers for taking pictures of the display without anyone standing in front of it.
//
//   lvgl pause               stop the LVGL timer: no more redraws/flushes (the panel keeps showing the last frame)
//   lvgl resume              restart it
//   lvgl tap <x> <y>         send a click to the widget at that position, like a finger tap
//   lvgl doubletap <x> <y>   press and release twice, for what reacts to the finger and not to a click
//   lvgl drag <x> <y> <x2> <y2> [ms]   press at the first point, move to the second, hold, release
//   lvgl screenshot <file>   write the frame on the panel to a file: raw RGB565 (little endian),
//                            native width x height, e.g. /littlefs/screen.raw (fetch it with the
//                            web file explorer)

#include "esp_console.h"
#include "esp_err.h"
#include "esp_heap_caps.h"
#include "esp_lvgl_port.h"
#include "lvgl.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace Feature::CLI::Commands {

namespace {

// Virtual finger for "lvgl drag": unlike the click event of "tap" it presses and moves, which is
// what bars and momentary buttons react to.
inline lv_indev_data_t s_finger = {};

inline bool set_finger(int x, int y, lv_indev_state_t state, int wait_ms = 120) {
    static lv_indev_t* indev = nullptr;
    if (!lvgl_port_lock(1000)) return false;
    s_finger.point = {x, y};
    s_finger.state = state;
    if (indev == nullptr) {
        indev = lv_indev_create();
        lv_indev_set_type(indev, LV_INDEV_TYPE_POINTER);
        lv_indev_set_read_cb(indev, [](lv_indev_t*, lv_indev_data_t* data) {
            data->point = s_finger.point;
            data->state = s_finger.state;
        });
    }
    lvgl_port_unlock();
    vTaskDelay(pdMS_TO_TICKS(wait_ms));
    return true;
}

inline int cli_cmd_lvgl(int argc, char** argv) {
    if ((argc == 6 || argc == 7) && std::strcmp(argv[1], "drag") == 0) {
        const int x1 = std::atoi(argv[2]), y1 = std::atoi(argv[3]);
        const int x2 = std::atoi(argv[4]), y2 = std::atoi(argv[5]);
        bool ok = set_finger(x1, y1, LV_INDEV_STATE_PRESSED);
        // One position per 120 ms (see set_finger()).
        const int steps = argc == 7 ? std::clamp(std::atoi(argv[6]), 0, 5000) / 120 + 1 : 1;
        for (int i = 1; ok && i <= steps; ++i)
            ok = set_finger(x1 + (x2 - x1) * i / steps, y1 + (y2 - y1) * i / steps, LV_INDEV_STATE_PRESSED);
        set_finger(x2, y2, LV_INDEV_STATE_RELEASED);
        printf(ok ? "Dragged to %d,%d\n" : "LVGL is busy (%d,%d)\n", x2, y2);
        return ok ? 0 : 1;
    }
    if (argc == 4 && std::strcmp(argv[1], "doubletap") == 0) {
        const int x = std::atoi(argv[2]), y = std::atoi(argv[3]);
        bool ok = true;
        for (int i = 0; ok && i < 2; ++i)
            ok = set_finger(x, y, LV_INDEV_STATE_PRESSED, 70) && set_finger(x, y, LV_INDEV_STATE_RELEASED, 70); // well inside the double tap time
        printf(ok ? "Tapped twice at %d,%d\n" : "LVGL is busy (%d,%d)\n", x, y);
        return ok ? 0 : 1;
    }
    if (argc == 2 && std::strcmp(argv[1], "pause") == 0) {
        const esp_err_t err = lvgl_port_stop();
        printf("LVGL refresh paused: %s\n", esp_err_to_name(err));
        return err == ESP_OK ? 0 : 1;
    }
    if (argc == 2 && std::strcmp(argv[1], "resume") == 0) {
        const esp_err_t err = lvgl_port_resume();
        printf("LVGL refresh resumed: %s\n", esp_err_to_name(err));
        return err == ESP_OK ? 0 : 1;
    }
    if (argc == 4 && std::strcmp(argv[1], "tap") == 0) {
        lv_point_t point = {std::atoi(argv[2]), std::atoi(argv[3])};
        if (!lvgl_port_lock(1000)) {
            printf("LVGL is busy\n");
            return 1;
        }
        // Same order as a real touch: popups on the top layers win over the screen below.
        lv_obj_t* target = nullptr;
        for (lv_obj_t* layer : {lv_layer_sys(), lv_layer_top(), lv_screen_active()}) {
            target = lv_indev_search_obj(layer, &point);
            if (target != nullptr) break;
        }
        lvgl_port_unlock();
        // A real press and release: handlers may ask where the finger was.
        if (target != nullptr && !(set_finger(point.x, point.y, LV_INDEV_STATE_PRESSED) &&
                                   set_finger(point.x, point.y, LV_INDEV_STATE_RELEASED)))
            target = nullptr;
        printf(target != nullptr ? "Tapped the widget at %d,%d\n" : "Nothing clickable at %d,%d\n",
               static_cast<int>(point.x), static_cast<int>(point.y));
        return target != nullptr ? 0 : 1;
    }
    if (argc == 3 && std::strcmp(argv[1], "screenshot") == 0) {
        const uint8_t* pixels = Feature::LVGL::frame_buffer();
        if (pixels == nullptr) {
            printf("This display output keeps no frame buffer to read\n");
            return 1;
        }
        // Copied first: writing the file takes seconds, and the status bar would show the load
        // of that write in the lower rows of the picture.
        const size_t bytes = static_cast<size_t>(CurrentBoard::DISPLAY_NATIVE_WIDTH) *
                             CurrentBoard::DISPLAY_NATIVE_HEIGHT * sizeof(uint16_t);
        auto* frame = static_cast<uint8_t*>(heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        if (frame == nullptr) {
            printf("No memory for a copy of the frame\n");
            return 1;
        }
        std::memcpy(frame, pixels, bytes);
        FILE* file = std::fopen(argv[2], "wb");
        if (file == nullptr) {
            heap_caps_free(frame);
            printf("Cannot write %s\n", argv[2]);
            return 1;
        }
        const size_t written = std::fwrite(frame, 1, bytes, file);
        std::fclose(file);
        heap_caps_free(frame);
        printf("%dx%d RGB565, %u of %u bytes -> %s\n", CurrentBoard::DISPLAY_NATIVE_WIDTH,
               CurrentBoard::DISPLAY_NATIVE_HEIGHT, static_cast<unsigned>(written),
               static_cast<unsigned>(bytes), argv[2]);
        return written == bytes ? 0 : 1;
    }
    printf("Usage: lvgl pause | resume | tap <x> <y> | doubletap <x> <y> | drag <x> <y> <x2> <y2> [ms] | screenshot <file>\n");
    return 1;
}

} // namespace

inline void register_lvgl() {
    const esp_console_cmd_t cmd = {
        .command = "lvgl",
        .help = "LVGL display: pause|resume the refresh, tap|doubletap <x> <y>, drag <x> <y> <x2> <y2> [ms], screenshot <file>",
        .hint = "pause|resume|tap|doubletap <x> <y>|drag <x> <y> <x2> <y2> [ms]|screenshot <file>",
        .func = &cli_cmd_lvgl,
        .argtable = nullptr,
        .func_w_context = nullptr,
        .context = nullptr,
    };
    register_command(cmd);
}

} // namespace Feature::CLI::Commands
