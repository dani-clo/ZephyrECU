/**
 * @file can_if.h
 * @brief Raw Classical CAN interface: controller ownership, RX routing and TX.
 */
#ifndef ZEPHYRECU_CAN_IF_H_
#define ZEPHYRECU_CAN_IF_H_

#include <stdbool.h>
#include <stdint.h>

/**
 * @defgroup can_if CAN interface (can_if)
 * @brief Single owner of the `zephyr,canbus` controller.
 *
 * `can_if` configures the controller in normal mode, installs one exact-ID
 * hardware filter per route, dispatches received frames to registered
 * consumers on one dispatcher thread and submits raw frames with at most one
 * TX outstanding. No other component calls Zephyr CAN APIs directly.
 *
 * Lifecycle (thread context, one-shot): can_if_init() -> can_if_register_rx()
 * for every route -> can_if_start(). Registration is frozen on start; there is
 * no stop, restart or unregister API.
 *
 * @see @ref md_docs_2components_2can-if "CAN interface contract"
 * @{
 */

/**
 * @brief Classical CAN data frame. RTR, CAN FD and error frames are not supported.
 */
typedef struct {
	uint32_t id;      /**< 11-bit or 29-bit identifier, depending on `extended`. */
	uint8_t dlc;      /**< Data length code, 0..8. */
	bool extended;    /**< true for a 29-bit identifier, false for 11-bit. */
	uint8_t data[8];  /**< Payload; bytes beyond `dlc` are zero on RX. */
} can_if_frame_t;

/** @brief Controller state as last reported by the driver. */
typedef enum {
	CAN_IF_STOPPED,        /**< Controller not started (value before can_if_start()). */
	CAN_IF_ERROR_ACTIVE,   /**< Normal operation. */
	CAN_IF_ERROR_WARNING,  /**< An error counter reached the warning limit. */
	CAN_IF_ERROR_PASSIVE,  /**< An error counter reached the passive limit. */
	CAN_IF_BUS_OFF,        /**< Controller is bus-off. */
	CAN_IF_STATE_UNKNOWN,  /**< Driver reported a state this API does not map. */
} can_if_state_t;

/**
 * @brief RX consumer callback.
 *
 * Runs on the can_if dispatcher thread, never in ISR context. All consumers of
 * a route are called in registration order. Keep it brief and offload slow work:
 * a slow callback fills the RX queue and causes drops.
 *
 * @param frame   Received frame, borrowed until the callback returns.
 * @param context Pointer given to can_if_register_rx().
 */
typedef void (*can_if_rx_callback_t)(const can_if_frame_t *frame, void *context);

/**
 * @brief TX completion callback.
 *
 * Runs in driver completion context, possibly an ISR, and possibly before
 * can_if_send() returns. It must not block and must not call can_if_send().
 * The TX slot stays occupied until the callback returns.
 *
 * @param status  Driver completion status, 0 on success (passed unchanged).
 * @param context Pointer given to can_if_send().
 */
typedef void (*can_if_tx_callback_t)(int status, void *context);

/**
 * @brief Interface counters and state.
 *
 * Each field is read atomically but the structure is not a transactional
 * snapshot. Counters wrap at 32 bits.
 */
typedef struct {
	uint32_t rx_queued;            /**< Frames copied into the RX queue by the driver callback. */
	uint32_t rx_dispatched;        /**< Valid routed frames, counted after all consumers returned. */
	uint32_t rx_callbacks;         /**< Individual consumer callback invocations. */
	uint32_t rx_dropped;           /**< Frames dropped because the RX queue was full (newest dropped). */
	uint32_t rx_invalid;           /**< Frames rejected by validation (flags, DLC, ID). */
	uint32_t rx_unmatched;         /**< Valid frames with no route (defensive, normally 0). */
	uint32_t tx_submitted;         /**< Frames accepted by the driver. */
	uint32_t tx_completed;         /**< Successful driver completions. */
	uint32_t tx_submit_errors;     /**< Driver rejections in can_send(). */
	uint32_t tx_completion_errors; /**< Driver completions with a non-zero status. */
	uint32_t tx_busy;              /**< can_if_send() calls rejected with -EAGAIN. */
	uint32_t state_changes;        /**< Driver state-change notifications. */
	uint32_t bus_off;              /**< Transitions to bus-off. */
	bool tx_pending;               /**< true while a submitted frame awaits completion. */
	int last_tx_error;             /**< Most recent submission or completion error; not cleared by success. */
	can_if_state_t state;          /**< Last controller state. */
	uint8_t tx_error_count;        /**< Driver TX error counter. */
	uint8_t rx_error_count;        /**< Driver RX error counter. */
} can_if_stats_t;

/**
 * @brief Check the controller, set normal mode and register the state callback.
 *
 * Thread context only. Bitrate and controller selection come from Devicetree.
 * A failed init can be retried.
 *
 * @retval 0            Success.
 * @retval -EALREADY    Already initialized.
 * @retval -EBUSY       Another lifecycle operation is in progress.
 * @retval -ENODEV      The `zephyr,canbus` device is not ready.
 * @retval -EWOULDBLOCK Called from an ISR.
 * @retval other        Negative error from can_set_mode() or the state-callback registration.
 */
int can_if_init(void);

/**
 * @brief Register an RX consumer for one exact identifier.
 *
 * The first consumer of an ID/type pair installs a full-mask hardware filter;
 * further consumers share it and are called in registration order. Standard
 * and extended frames with the same numeric ID are different routes. A failed
 * filter installation consumes no registry entry.
 *
 * @param id       Exact 11-bit or 29-bit identifier.
 * @param extended true for a 29-bit identifier.
 * @param callback Consumer, called on the dispatcher thread. Must stay valid for the application lifetime.
 * @param context  Opaque pointer passed to @p callback. Must stay valid for the application lifetime.
 *
 * @retval 0            Success.
 * @retval -EINVAL      NULL @p callback or identifier out of range.
 * @retval -EACCES      can_if_init() has not succeeded.
 * @retval -EBUSY       can_if_start() already succeeded, or another lifecycle operation is in progress.
 * @retval -EALREADY    The same callback/context pair is already registered on this route.
 * @retval -ENOSPC      No free route (`CONFIG_CAN_IF_MAX_ROUTES`) or consumer slot (`CONFIG_CAN_IF_MAX_CONSUMERS`).
 * @retval -EWOULDBLOCK Called from an ISR.
 * @retval other        Negative error from can_add_rx_filter().
 */
int can_if_register_rx(uint32_t id, bool extended,
		       can_if_rx_callback_t callback, void *context);

/**
 * @brief Start the controller and the dispatcher thread; freezes registration.
 *
 * Thread context only. The initial controller state and error counters are
 * sampled after a successful start.
 *
 * @retval 0            Success.
 * @retval -EACCES      can_if_init() has not succeeded.
 * @retval -EALREADY    Already started.
 * @retval -EBUSY       Another lifecycle operation is in progress.
 * @retval -EWOULDBLOCK Called from an ISR.
 * @retval other        Negative error from can_start().
 */
int can_if_start(void);

/**
 * @brief Submit one frame without blocking.
 *
 * Thread context only. The frame is copied into one internal TX slot, so the
 * caller may reuse it immediately. Success means the driver accepted the
 * frame, not that it was transmitted. There is no internal queue and no retry:
 * only one frame can be outstanding, and retry policy belongs to the caller.
 * On a submission error no callback follows.
 *
 * @param frame    Frame to send.
 * @param callback Optional completion callback (may be NULL).
 * @param context  Passed to @p callback; must survive completion, which can
 *                 happen before this function returns or never (driver failure).
 *
 * @retval 0            Submitted to the driver.
 * @retval -EINVAL      NULL @p frame, DLC > 8 or identifier out of range.
 * @retval -ENETDOWN    can_if_start() has not succeeded.
 * @retval -EAGAIN      A frame is outstanding or another submission is in progress.
 * @retval -EWOULDBLOCK Called from an ISR.
 * @retval other        Negative error from can_send(), returned unchanged; the slot is released.
 */
int can_if_send(const can_if_frame_t *frame, can_if_tx_callback_t callback, void *context);

/**
 * @brief Read counters and state. Thread and ISR safe.
 *
 * @param[out] stats Destination.
 *
 * @retval 0       Success.
 * @retval -EINVAL NULL @p stats.
 */
int can_if_get_stats(can_if_stats_t *stats);

/** @} */

#endif
