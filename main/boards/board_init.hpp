#pragma once
#include "sdkconfig.h"
#include "esp_err.h"
#include "driver/i2c_master.h"
#include <cstdint>

namespace Board {

/** @brief Bus speed: I2C0 from Kconfig, I2C1 as passed to init_i2c1(). */
uint32_t i2c_bus_frequency_hz(int port);

/** @brief Initialize NVS, erasing it if its layout is unusable. Safe to call repeatedly. */
esp_err_t init_nvs();

/**
 * @brief Bring up the optional second I2C bus (add-on hardware, features/io/hardware_settings.hpp).
 *        A failure leaves the port disabled and must not stop the boot: the pins are user input.
 */
esp_err_t init_i2c1(int sda, int scl, uint32_t hz);

/**
 * @brief Initialize all hardware peripherals for the selected board
 *        (I2C master bus(es), power rails, codec enable pins, etc.)
 */
esp_err_t init();

/**
 * @brief Get the I2C master bus handle for the given port: 0 is set up in Board::init(), 1 in
 *        init_i2c1(). Returns nullptr for a disabled or
 *        out-of-range port.
 */
i2c_master_bus_handle_t get_i2c_bus_handle(int port = 0);

#if defined(CONFIG_BOARD_CROWPANEL_5INCH)
/** @brief Write one byte to an STC8H1K co-MCU register (see crowpanel_5inch.hpp for the map). */
esp_err_t stc8_write_reg(uint8_t reg, uint8_t value);
/** @brief Read len bytes starting at an STC8H1K co-MCU register. */
esp_err_t stc8_read_reg(uint8_t reg, uint8_t* data, size_t len);
/** @brief Set one STC8 GPIO output (STC8_GPIO_OUT_*). */
esp_err_t stc8_set_gpio(uint8_t gpio, bool level);
/** @brief LCD backlight 0-100 %: switches the STC8 backlight rail and sets its PWM duty. */
esp_err_t set_backlight_percent(int percent);

/** Battery state as reported by the STC8 co-MCU (Elecrow Battery_info_t). */
struct BatteryStatus {
    uint32_t millivolts;  // battery voltage after the divider
    uint8_t percent;      // charge level 0-100
    uint8_t state;        // 0 idle, 1 charging, 2 full, 3 not charging, 4 error
};
esp_err_t read_battery(BatteryStatus& out);
#endif

} // namespace Board
