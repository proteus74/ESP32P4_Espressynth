#pragma once

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include "app_core.hpp"
#include "esp_err.h"
#include "esp_vfs.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "tusb.h"

/// Console and log over the serial port of the USB device (CDC-ACM), as /dev/usbcdc.
namespace Feature::USBDevice::Console {

namespace detail {
inline SemaphoreHandle_t s_received = nullptr;
inline int s_read_flags = O_RDONLY; // the command line tests the terminal without blocking

inline ssize_t write(int, const void *data, size_t size) {
    // Only the command line waits for the terminal. The log loses text rather than hold up the task that writes it,
    // which may be the audio.
    const bool may_wait = !xPortInIsrContext() && strcmp(pcTaskGetName(nullptr), "console_repl") == 0;
    const auto *bytes = static_cast<const char *>(data);
    for (size_t i = 0; i < size; ++i) {
        for (int wait = 0; tud_cdc_connected() && tud_cdc_write_available() < 2; ++wait) {
            tud_cdc_write_flush();
            if (!may_wait || wait == 100) return static_cast<ssize_t>(size);
            vTaskDelay(1);
        }
        if (!tud_cdc_connected()) return static_cast<ssize_t>(size);
        if (bytes[i] == '\n') tud_cdc_write_char('\r');
        tud_cdc_write_char(bytes[i]);
    }
    tud_cdc_write_flush();
    return static_cast<ssize_t>(size);
}

inline ssize_t read(int, void *data, size_t size) {
    if (size == 0) return 0;
    while (tud_cdc_available() == 0) {
        if ((s_read_flags & O_NONBLOCK) != 0) {
            errno = EWOULDBLOCK;
            return -1;
        }
        xSemaphoreTake(s_received, portMAX_DELAY);
    }
    auto *bytes = static_cast<char *>(data);
    const uint32_t count = tud_cdc_read(bytes, size);
    for (uint32_t i = 0; i < count; ++i)
        if (bytes[i] == '\r') bytes[i] = '\n';
    return static_cast<ssize_t>(count);
}

inline int open(const char *, int, int) { return 0; }
inline int close(int) { return 0; }
inline int fsync(int) { tud_cdc_write_flush(); return 0; }
inline int fcntl(int, int command, int flags) {
    if (command == F_GETFL) return s_read_flags;
    if (command == F_SETFL) s_read_flags = flags;
    return 0;
}
inline int fstat(int, struct stat *st) {
    *st = {};
    st->st_mode = S_IFCHR;
    return 0;
}
} // namespace detail

/**
 * @brief Calls `start` once, as soon as a terminal opens the port. The command line asks the terminal for the cursor
 *        position when it starts and would wait for the answer for ever.
 */
inline void on_first_terminal(void (*start)()) {
    const auto wait = [](void *function) {
        while (!tud_cdc_connected()) vTaskDelay(pdMS_TO_TICKS(100));
        reinterpret_cast<void (*)()>(function)();
        vTaskDelete(nullptr);
    };
    xTaskCreatePinnedToCore(wait, "usb_terminal", 4096, reinterpret_cast<void *>(start), 2, nullptr, App::MAIN_CORE);
}

/** @brief Makes the serial port the standard input and output of every task. Call before the CLI starts. */
inline esp_err_t init() {
    detail::s_received = xSemaphoreCreateBinary();
    if (detail::s_received == nullptr) return ESP_ERR_NO_MEM;
    static esp_vfs_t vfs = {};
    vfs.flags = ESP_VFS_FLAG_DEFAULT;
    vfs.write = &detail::write;
    vfs.read = &detail::read;
    vfs.open = &detail::open;
    vfs.close = &detail::close;
    vfs.fsync = &detail::fsync;
    vfs.fcntl = &detail::fcntl;
    vfs.fstat = &detail::fstat;
    const esp_err_t err = esp_vfs_register("/dev/usbcdc", &vfs, nullptr);
    if (err != ESP_OK) return err;
    // stdin, stdout and stderr are pointers of each task, but all of them use the descriptors 0 to 2. An open()
    // takes the lowest free one.
    fflush(stdout);
    for (int fd = 0; fd <= 2; ++fd) {
        ::close(fd);
        if (::open("/dev/usbcdc", fd == 0 ? O_RDONLY : O_WRONLY) != fd) return ESP_FAIL;
    }
    return ESP_OK;
}

} // namespace Feature::USBDevice::Console

extern "C" __attribute__((used)) void tud_cdc_rx_cb(uint8_t) {
    if (Feature::USBDevice::Console::detail::s_received != nullptr)
        xSemaphoreGive(Feature::USBDevice::Console::detail::s_received);
}
