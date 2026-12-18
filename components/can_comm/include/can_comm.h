/**
 * @file can_comm.h
 * @brief DBC-generated signal cache, RX callbacks and TX scheduling on top of can_if.
 */
#ifndef ZEPHYRECU_CAN_COMM_H_
#define ZEPHYRECU_CAN_COMM_H_

#include "can_cfg.h"

/**
 * @defgroup can_comm CAN communication (can_comm)
 * @brief Signal-level access to the PDUs generated from the DBC.
 *
 * `can_comm` registers one can_if route per RX PDU, decodes and range-checks
 * received signals into a cache, notifies PDU and signal callbacks, and sends
 * TX PDUs from one scheduler thread (periodic, event-triggered or both).
 * PDU and signal identifiers come from the generated `can_cfg.h`.
 *
 * Lifecycle (thread context, one-shot): can_if_init() -> can_comm_init() ->
 * register callbacks -> can_if_start() -> can_comm_start(). No allocation and
 * no stop or reinitialization API. Registration is frozen on start, and
 * callback contexts must live for the application lifetime.
 *
 * Every function in this group returns `-EWOULDBLOCK` when called from an ISR.
 *
 * @see @ref md_docs_2components_2can-comm "CAN communication", @ref md_docs_2components_2dbc-codegen "DBC code generation"
 * @{
 */

/** @brief Current cached value of one signal. */
typedef struct {
	int64_t raw;      /**< Unscaled integer value. */
	double physical;  /**< raw * DBC scale + DBC offset. */
	int64_t age_ms;   /**< RX: milliseconds since the last valid PDU; 0 if never received. */
	bool received;    /**< RX: at least one valid PDU was received. */
	bool valid;       /**< RX: received and younger than the PDU timeout. TX: always true. */
} can_comm_sample_t;

/**
 * @brief Immutable snapshot of one received PDU, passed to PDU callbacks.
 *
 * Only `signal_count` entries of `raw` and `dlc` bytes of `data` are meaningful.
 */
typedef struct {
	can_pdu_id_t pdu;                         /**< Received PDU. */
	int64_t timestamp_ms;                     /**< k_uptime_get() at reception. */
	int64_t raw[CAN_COMM_MAX_PDU_SIGNALS];    /**< Raw signal values in generated signal order. */
	uint8_t data[8];                          /**< Received payload. */
} can_comm_pdu_sample_t;

/**
 * @brief Callback for a received, valid PDU.
 *
 * Runs on the can_if dispatcher thread, never in ISR context, after the cache
 * has been fully updated. It may call can_comm getters, setters and
 * can_comm_trigger_tx(). Keep it brief.
 *
 * @param sample  Snapshot, borrowed until the callback returns.
 * @param context Pointer given at registration.
 */
typedef void (*can_comm_pdu_rx_cb_t)(const can_comm_pdu_sample_t *sample, void *context);

/**
 * @brief Callback for a signal whose raw value changed (first reception counts as a change).
 *
 * Same execution context and rules as ::can_comm_pdu_rx_cb_t. Signal callbacks
 * run after all PDU callbacks of the same frame.
 *
 * @param signal  Changed signal.
 * @param sample  New value, borrowed until the callback returns.
 * @param context Pointer given at registration.
 */
typedef void (*can_comm_signal_cb_t)(can_signal_id_t signal,
				    const can_comm_sample_t *sample, void *context);

/** @brief can_comm counters; 32-bit, wrapping. */
typedef struct {
	uint32_t rx_pdus;              /**< Valid RX PDUs stored in the cache. */
	uint32_t rx_invalid;           /**< RX frames rejected (DLC, ID/type, signal out of range). */
	uint32_t rx_timeouts;          /**< RX PDUs that became invalid by timeout. */
	uint32_t tx_submitted;         /**< Frames accepted by can_if_send(). */
	uint32_t tx_completed;         /**< Successful TX completions. */
	uint32_t tx_submit_errors;     /**< can_if_send() errors other than -EAGAIN. */
	uint32_t tx_completion_errors; /**< TX completions with a non-zero status. */
	uint32_t tx_busy;              /**< can_if_send() returned -EAGAIN; the request stays pending. */
} can_comm_stats_t;

/**
 * @brief Register the RX routes with can_if and load initial signal values.
 *
 * Must run after can_if_init() and before can_if_start(). If a route
 * registration fails, init can be retried; routes already registered are kept.
 *
 * @retval 0            Success.
 * @retval -EALREADY    Already initialized.
 * @retval -EWOULDBLOCK Called from an ISR.
 * @retval other        Negative error from can_if_register_rx().
 */
int can_comm_init(void);

/**
 * @brief Freeze registration and start the TX scheduler thread.
 *
 * Must run after can_if_start(). Frames received between can_if_start() and
 * this call are dropped without being counted. The first periodic transmission
 * of each PDU is at start + period; trigger or on-change requests made before
 * start are sent once the scheduler runs.
 *
 * @retval 0            Success.
 * @retval -EACCES      can_comm_init() has not succeeded or can_if is still stopped.
 * @retval -EALREADY    Already started.
 * @retval -EWOULDBLOCK Called from an ISR.
 */
int can_comm_start(void);

/**
 * @brief Register a callback for every valid reception of an RX PDU.
 *
 * @param pdu     RX PDU.
 * @param cb      Callback.
 * @param context Opaque pointer passed to @p cb.
 *
 * @retval 0            Success.
 * @retval -EINVAL      Unknown @p pdu or NULL @p cb.
 * @retval -EACCES      @p pdu is not an RX PDU, or can_comm_init() has not succeeded.
 * @retval -EBUSY       can_comm_start() already succeeded.
 * @retval -EALREADY    Same callback/context already registered for @p pdu.
 * @retval -ENOSPC      `CONFIG_CAN_COMM_MAX_CALLBACKS` reached for @p pdu.
 * @retval -EWOULDBLOCK Called from an ISR.
 */
int can_comm_register_pdu_rx_callback(can_pdu_id_t pdu, can_comm_pdu_rx_cb_t cb, void *context);

/**
 * @brief Register a callback for value changes of an RX signal.
 *
 * @param signal  Signal of an RX PDU.
 * @param cb      Callback.
 * @param context Opaque pointer passed to @p cb.
 *
 * @retval 0            Success.
 * @retval -EINVAL      Unknown @p signal or NULL @p cb.
 * @retval -EACCES      @p signal belongs to a TX PDU, or can_comm_init() has not succeeded.
 * @retval -EBUSY       can_comm_start() already succeeded.
 * @retval -EALREADY    Same callback/context already registered for @p signal.
 * @retval -ENOSPC      `CONFIG_CAN_COMM_MAX_CALLBACKS` reached for @p signal.
 * @retval -EWOULDBLOCK Called from an ISR.
 */
int can_comm_register_signal_callback(can_signal_id_t signal, can_comm_signal_cb_t cb, void *context);

/**
 * @brief Read the cached value of a signal.
 *
 * Succeeds even before the first reception or after a timeout: inspect
 * `received` and `valid`. For TX signals the sample is the current cache value
 * (initial or last written), not evidence of a successful transmission.
 *
 * @param signal      Any signal.
 * @param[out] sample Destination.
 *
 * @retval 0            Success.
 * @retval -EINVAL      Unknown @p signal or NULL @p sample.
 * @retval -EACCES      can_comm_init() has not succeeded.
 * @retval -EWOULDBLOCK Called from an ISR.
 */
int can_comm_get_signal(can_signal_id_t signal, can_comm_sample_t *sample);

/**
 * @brief Write the raw value of a TX signal and re-encode its PDU buffer.
 *
 * If the value changed and the signal is `TRIGGERED_ON_CHANGE` in a non-PERIODIC
 * PDU, a transmission of the whole PDU is requested.
 *
 * @param signal Signal of a TX PDU.
 * @param raw    Raw value within the DBC raw/physical bounds.
 *
 * @retval 0            Success (also when the value is unchanged).
 * @retval -EINVAL      Unknown @p signal.
 * @retval -EACCES      @p signal belongs to an RX PDU, or can_comm_init() has not succeeded.
 * @retval -ERANGE      @p raw outside the generated bounds (checked before the init state).
 * @retval -EWOULDBLOCK Called from an ISR.
 */
int can_comm_set_signal_raw(can_signal_id_t signal, int64_t raw);

/**
 * @brief Request one transmission of an EVENT or MIXED PDU.
 *
 * Requests coalesce: several triggers before the scheduler sends the PDU
 * produce one frame. `min_delay_ms` is respected.
 *
 * @param pdu EVENT or MIXED PDU.
 *
 * @retval 0            Request recorded.
 * @retval -EINVAL      Unknown @p pdu.
 * @retval -EACCES      @p pdu is RX or PERIODIC, or can_comm_init() has not succeeded.
 * @retval -EWOULDBLOCK Called from an ISR.
 */
int can_comm_trigger_tx(can_pdu_id_t pdu);

/**
 * @brief Copy the counters, consistently under the cache lock.
 *
 * @param[out] stats Destination.
 *
 * @retval 0            Success.
 * @retval -EINVAL      NULL @p stats.
 * @retval -EWOULDBLOCK Called from an ISR.
 */
int can_comm_get_stats(can_comm_stats_t *stats);

/** @} */

#endif
