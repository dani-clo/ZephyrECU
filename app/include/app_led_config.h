/**
 * @file app_led_config.h
 * @brief Demo LED enable setting, persisted asynchronously through ecu_nvm.
 */
#ifndef ZEPHYRECU_APP_LED_CONFIG_H_
#define ZEPHYRECU_APP_LED_CONFIG_H_

#include <stdbool.h>

/**
 * @addtogroup app
 * @{
 */

/** @brief NVM record ID owned by the LED SWC (first SWC ID). */
#define APP_LED_CONFIG_NVM_ID 0x1000U
/** @brief Payload version of the record: one byte, 0 (disabled) or 1 (enabled). */
#define APP_LED_CONFIG_VERSION 1U

/**
 * @brief Load the setting and start the persistence thread.
 *
 * Call after ecu_nvm_init() (when `CONFIG_ECU_NVM` is enabled) and before
 * ecu_task_manager_start(). A missing record selects the default (enabled).
 * With NVM enabled it starts `app_led_persistence_thread`
 * (`CONFIG_APP_LED_PERSIST_PRIORITY`, `CONFIG_APP_LED_PERSIST_STACK_SIZE`).
 *
 * @retval 0            Success.
 * @retval -EALREADY    Already initialized.
 * @retval -EBADMSG     Stored payload is not 0 or 1.
 * @retval -EWOULDBLOCK Called from an ISR.
 * @retval other        Any ecu_nvm_read() error except -ENOENT.
 */
int app_led_config_init(void);

/** @brief Current LED enable setting.
 * @return true when the LED may follow CAN requests. */
bool app_led_config_enabled(void);

/**
 * @brief Accept a new setting without flash I/O and notify the LED task.
 *
 * Thread context only. Persistence happens later on the persistence thread;
 * observe it with app_led_config_status(). Repeating the same value retries a
 * failed save.
 *
 * @param enabled New setting.
 * @retval 0            Accepted.
 * @retval -EACCES      app_led_config_init() has not succeeded.
 * @retval -EWOULDBLOCK Called from an ISR.
 * @retval other        Error from ecu_task_notify().
 */
int app_led_config_set_enabled(bool enabled);

/** @brief Wake the persistence thread without waiting (called by the LED task). */
void app_led_config_request_persistence(void);

/**
 * @brief Snapshot of the persistence status.
 * @param[out] pending    true while a change is not yet saved (may be NULL).
 * @param[out] last_error Result of the last completed write, or -ENOTSUP without NVM (may be NULL).
 */
void app_led_config_status(bool *pending, int *last_error);

/** @} */

#endif
