/**
 * @file app_tasks.h
 * @brief Demo application tasks: LED control and status publication.
 */
#ifndef ZEPHYRECU_APP_TASKS_H_
#define ZEPHYRECU_APP_TASKS_H_

/**
 * @addtogroup app
 * @{
 */

/**
 * @brief Load the LED configuration and register the CAN signal callbacks.
 *
 * Call after app_led_init() and can_comm_init(), before can_comm_start() and
 * ecu_task_manager_start().
 *
 * @return 0 or the first error from app_led_config_init() or
 *         can_comm_register_signal_callback().
 */
int app_tasks_init(void);

/**
 * @brief Post a configuration change event to the LED task.
 * @return 0 or the error from ecu_task_notify().
 */
int app_tasks_config_changed(void);

/** @} */

#endif
