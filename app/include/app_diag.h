/**
 * @file app_diag.h
 * @brief Demo UDS handlers: DIDs 0xF190 and 0xF186, routines 0xF001 and 0xF002.
 */
#ifndef ZEPHYRECU_APP_DIAG_H_
#define ZEPHYRECU_APP_DIAG_H_

/**
 * @addtogroup app
 * @{
 */

/**
 * @brief Register the demo DIDs and routines with diag_uds.
 *
 * Call after diag_uds_init() and before diag_uds_start(). Routine 0xF002 is
 * registered only when `CONFIG_ECU_NVM` is enabled.
 *
 * @return 0 or the first error from diag_uds_register_did() or diag_uds_register_routine().
 */
int app_diag_register(void);

/** @} */

#endif
