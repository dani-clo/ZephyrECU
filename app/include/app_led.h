/**
 * @file app_led.h
 * @brief Demo LED SWC: application LED (`led0`) and diagnostic LED (`led1`).
 */
#ifndef ZEPHYRECU_APP_LED_H_
#define ZEPHYRECU_APP_LED_H_

#include <stdbool.h>

/**
 * @defgroup app Demo application
 * @brief Example SWCs built on the components (see @ref md_docs_2architecture "Architecture").
 *
 * On hardware the LEDs use the `led0` and `led1` GPIO aliases; on native_sim
 * a memory backend replaces the GPIOs.
 * @{
 */

/**
 * @brief Configure both LEDs and set them off.
 * @retval 0       Success.
 * @retval -ENODEV A GPIO controller is not ready.
 * @retval other   Negative error from gpio_pin_configure_dt().
 */
int app_led_init(void);

/**
 * @brief Drive the application LED.
 * @param on true to switch it on.
 * @retval 0       Success.
 * @retval -EACCES app_led_init() has not succeeded.
 * @retval other   Negative error from gpio_pin_set_dt().
 */
int app_led_set(bool on);

/** @brief Last state set with app_led_set().
 * @return true if the application LED is on. */
bool app_led_get(void);

/**
 * @brief Drive the diagnostic LED, reserved for UDS routine 0xF001.
 * @param on true to switch it on.
 * @retval 0       Success.
 * @retval -EACCES app_led_init() has not succeeded.
 * @retval other   Negative error from gpio_pin_set_dt().
 */
int app_led_diag_set(bool on);

/** @brief Last state set with app_led_diag_set().
 * @return true if the diagnostic LED is on. */
bool app_led_diag_get(void);

/** @} */

#endif
