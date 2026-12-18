/**
 * @file diag_uds.h
 * @brief ISO 14229 (UDS) diagnostic server over ISO-TP on can_if.
 */
#ifndef ZEPHYRECU_DIAG_UDS_H_
#define ZEPHYRECU_DIAG_UDS_H_

#include <stddef.h>
#include <stdint.h>

/**
 * @defgroup diag_uds UDS diagnostics (diag_uds)
 * @brief UDS server based on iso14229 with its bundled isotp-c transport.
 *
 * Supported services: DiagnosticSessionControl (0x10, default and extended
 * sessions), TesterPresent (0x3E), ReadDataByIdentifier (0x22) and
 * RoutineControl (0x31, physical addressing only). Applications register
 * synchronous DID and routine handlers; one worker thread owns all protocol
 * state and calls them.
 *
 * Lifecycle (thread context, one-shot): can_if_init() -> diag_uds_init() ->
 * register handlers -> can_if_start() -> diag_uds_start(). Registration is
 * frozen on start; handler contexts must live for the application lifetime.
 *
 * @see @ref md_docs_2components_2diag-uds "UDS diagnostics"
 * @{
 */

/**
 * @brief Handler result: OK or the negative response code (NRC) to send.
 *
 * Only these NRCs are accepted from handlers; any other value is answered with
 * GeneralReject (0x10) and counted in diag_uds_stats_t::handler_errors.
 */
typedef enum {
	DIAG_UDS_OK = 0,                           /**< Positive response with the handler output. */
	DIAG_UDS_GENERAL_REJECT = 0x10,            /**< NRC 0x10 generalReject. */
	DIAG_UDS_SUBFUNCTION_NOT_SUPPORTED = 0x12, /**< NRC 0x12 subFunctionNotSupported. */
	DIAG_UDS_INVALID_LENGTH = 0x13,            /**< NRC 0x13 incorrectMessageLengthOrInvalidFormat. */
	DIAG_UDS_RESPONSE_TOO_LONG = 0x14,         /**< NRC 0x14 responseTooLong. */
	DIAG_UDS_CONDITIONS_NOT_CORRECT = 0x22,    /**< NRC 0x22 conditionsNotCorrect. */
	DIAG_UDS_REQUEST_OUT_OF_RANGE = 0x31,      /**< NRC 0x31 requestOutOfRange. */
} diag_uds_result_t;

/**
 * @brief ReadDataByIdentifier handler.
 *
 * Called synchronously on the UDS worker thread. Must be brief and bounded and
 * must not call diag_uds or CAN APIs. Slow or asynchronous operations and
 * ResponsePending (NRC 0x78) are not supported. Returning ::DIAG_UDS_OK with
 * `*length == 0` yields GeneralReject; `*length` above `capacity` (128) yields
 * ResponseTooLong.
 *
 * @param[out] output   Response data buffer, borrowed for the call.
 * @param capacity      Size of @p output (128 bytes).
 * @param[out] length   Bytes written to @p output.
 * @param context       Pointer given to diag_uds_register_did().
 * @return ::DIAG_UDS_OK or an NRC from ::diag_uds_result_t.
 */
typedef diag_uds_result_t (*diag_uds_did_handler_t)(uint8_t *output, size_t capacity,
						 size_t *length, void *context);

/**
 * @brief RoutineControl handler.
 *
 * Same execution rules as ::diag_uds_did_handler_t. Routines are only
 * reachable through physical addressing.
 *
 * @param control       RoutineControl subfunction (1 start, 2 stop, 3 request results).
 * @param input         Routine option record, borrowed for the call.
 * @param input_length  Bytes in @p input (at most 64).
 * @param[out] output   Routine status record buffer, borrowed for the call.
 * @param capacity      Size of @p output (128 bytes).
 * @param[out] length   Bytes written to @p output (0 is allowed).
 * @param context       Pointer given to diag_uds_register_routine().
 * @return ::DIAG_UDS_OK or an NRC from ::diag_uds_result_t.
 */
typedef diag_uds_result_t (*diag_uds_routine_handler_t)(uint8_t control,
	const uint8_t *input, size_t input_length, uint8_t *output, size_t capacity,
	size_t *length, void *context);

/**
 * @brief Server counters.
 *
 * Each field is read atomically but the structure is not a transactional
 * snapshot. Counters wrap at 32 bits.
 */
typedef struct {
	uint32_t rx_queued;            /**< Frames copied into the diagnostic RX queue. */
	uint32_t rx_dropped;           /**< Frames dropped because the queue was full. */
	uint32_t rx_invalid;           /**< Frames with invalid ISO-TP PCI, DLC or addressing. */
	uint32_t rx_busy;              /**< Frames refused while a complete request awaits processing. */
	uint32_t requests;             /**< Complete requests received. */
	uint32_t rejected;             /**< Requests refused by admission (unsupported service, length). */
	uint32_t responses_started;    /**< Responses handed to ISO-TP. */
	uint32_t suppressed;           /**< Functional NRCs suppressed per ISO 14229. */
	uint32_t transport_errors;     /**< ISO-TP, deadline and TX completion errors. */
	uint32_t handler_errors;       /**< Handler returned an unsupported result or too much data. */
	uint32_t session_timeouts;     /**< S3 expirations back to the default session. */
	uint32_t poll_count;           /**< Worker loop iterations. */
	uint32_t max_poll_gap_us;      /**< Largest interval between two worker iterations. */
	uint32_t poll_deadline_misses; /**< Worker iterations at least 5 ms apart. */
	uint32_t tx_submit_errors;     /**< can_if_send() errors other than -EAGAIN. */
	uint32_t tx_busy;              /**< can_if_send() returned -EAGAIN. */
	uint32_t tx_completed;         /**< Successful TX completions. */
	uint32_t tx_completion_errors; /**< TX completions with a non-zero status. */
	int last_tx_error;             /**< Most recent TX error. */
	uint8_t session;               /**< Current session: 0x01 default, 0x03 extended. */
} diag_uds_stats_t;

/**
 * @brief Install the physical and functional RX routes in can_if.
 *
 * Must run after can_if_init() and before can_if_start(); it does not start
 * CAN. The CAN IDs come from `CONFIG_DIAG_UDS_PHYSICAL_RX_ID`,
 * `CONFIG_DIAG_UDS_PHYSICAL_TX_ID` and `CONFIG_DIAG_UDS_FUNCTIONAL_RX_ID`.
 *
 * @retval 0            Success.
 * @retval -EALREADY    Already initialized.
 * @retval -EBUSY       Another lifecycle operation is in progress.
 * @retval -EINVAL      Two of the configured CAN IDs are equal.
 * @retval -EWOULDBLOCK Called from an ISR.
 * @retval other        Negative error from can_if_register_rx().
 */
int diag_uds_init(void);

/**
 * @brief Register a ReadDataByIdentifier handler.
 *
 * @param did     Data identifier.
 * @param handler Handler, called on the UDS worker thread.
 * @param context Opaque pointer passed to @p handler.
 *
 * @retval 0            Success.
 * @retval -EINVAL      NULL @p handler.
 * @retval -EACCES      diag_uds_init() has not succeeded.
 * @retval -EBUSY       diag_uds_start() already succeeded, or another lifecycle operation is in progress.
 * @retval -EALREADY    @p did is already registered.
 * @retval -ENOSPC      `CONFIG_DIAG_UDS_MAX_HANDLERS` DIDs already registered.
 * @retval -EWOULDBLOCK Called from an ISR.
 */
int diag_uds_register_did(uint16_t did, diag_uds_did_handler_t handler, void *context);

/**
 * @brief Register a RoutineControl handler.
 *
 * @param rid     Routine identifier.
 * @param handler Handler, called on the UDS worker thread.
 * @param context Opaque pointer passed to @p handler.
 *
 * @retval 0            Success.
 * @retval -EINVAL      NULL @p handler.
 * @retval -EACCES      diag_uds_init() has not succeeded.
 * @retval -EBUSY       diag_uds_start() already succeeded, or another lifecycle operation is in progress.
 * @retval -EALREADY    @p rid is already registered.
 * @retval -ENOSPC      `CONFIG_DIAG_UDS_MAX_HANDLERS` routines already registered.
 * @retval -EWOULDBLOCK Called from an ISR.
 */
int diag_uds_register_routine(uint16_t rid, diag_uds_routine_handler_t handler, void *context);

/**
 * @brief Start the UDS worker and wait (up to 100 ms) for it to initialize the stack.
 *
 * Must run after can_if_start(). Freezes registration.
 *
 * @retval 0            Worker running.
 * @retval -EACCES      diag_uds_init() has not succeeded or can_if is still stopped.
 * @retval -EALREADY    Already started.
 * @retval -EBUSY       Another lifecycle operation is in progress.
 * @retval -ETIMEDOUT   The worker did not report readiness within 100 ms.
 * @retval -EIO         iso14229 or ISO-TP initialization failed in the worker.
 * @retval -EWOULDBLOCK Called from an ISR.
 */
int diag_uds_start(void);

/**
 * @brief Read counters and current session. Thread and ISR safe.
 *
 * @param[out] stats Destination.
 *
 * @retval 0       Success.
 * @retval -EINVAL NULL @p stats.
 */
int diag_uds_get_stats(diag_uds_stats_t *stats);

/** @} */

#endif
