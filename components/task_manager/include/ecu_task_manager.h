/**
 * @file ecu_task_manager.h
 * @brief Static periodic and event-driven application callbacks on one thread.
 */
#ifndef ZEPHYRECU_TASK_MANAGER_H_
#define ZEPHYRECU_TASK_MANAGER_H_

#include <stdint.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/iterable_sections.h>

/**
 * @defgroup ecu_task_manager Application task manager (ecu_task_manager)
 * @brief Short application callbacks run sequentially on the `ecu_task_thread`.
 *
 * Tasks are defined at build time with ECU_TASK_DEFINE(). Each task has an
 * optional period and a 32-bit event mask that ISRs and threads can post with
 * ecu_task_notify(). One worker thread (`CONFIG_ECU_TASK_MANAGER_PRIORITY`,
 * default 7) scans the tasks in lexical order of their names and calls every
 * task that is due or has pending events. There is no dynamic registration,
 * per-task priority, stop API or shutdown.
 *
 * @see @ref md_docs_2components_2task-manager "Application task manager"
 * @{
 */

struct ecu_task_descriptor;

/** @brief Opaque task handle, the constant named by ECU_TASK_DEFINE(). */
typedef const struct ecu_task_descriptor *ecu_task_id_t;

/**
 * @brief Task callback.
 *
 * Runs on the task manager thread. Must not be NULL, must be short, and must
 * not block on flash or other slow operations.
 *
 * @param events Event bits posted since the previous invocation; 0 when the
 *               invocation is only due to the period.
 */
typedef void (*ecu_task_callback_t)(uint32_t events);

/** @brief Per-task statistics; counters saturate at UINT64_MAX. */
typedef struct {
	uint64_t invocations;      /**< Callback invocations (periodic or event). */
	uint64_t missed_periods;   /**< Period releases skipped because the task ran late or long. */
	uint64_t late_invocations; /**< Periodic invocations that started after their release tick. */
} ecu_task_stats_t;

/** @cond INTERNAL */
/* Macro implementation storage; applications must not access these fields. */
struct ecu_task_state {
	atomic_t pending;
	int64_t next;
	ecu_task_stats_t stats;
};
struct ecu_task_descriptor {
	ecu_task_callback_t callback;
	uint32_t period_ms;
	struct ecu_task_state *state;
};
/** @endcond */

/**
 * @brief Define a task at file scope.
 *
 * Defines the descriptor, its runtime state and the public handle `name`.
 * Names must be globally unique; the dispatch order is the lexical order of
 * the names. The first periodic release is at start + period.
 *
 * @param name Handle name (an ::ecu_task_id_t constant).
 * @param cb   ::ecu_task_callback_t, must not be NULL.
 * @param ms   Period in milliseconds, 0 for an event-only task.
 */
#define ECU_TASK_DEFINE(name, cb, ms) \
	BUILD_ASSERT((uint64_t)(ms) < (UINT64_C(1) << 32), "Invalid task period"); \
	static struct ecu_task_state name##_state; \
	const STRUCT_SECTION_ITERABLE(ecu_task_descriptor, name##_descriptor) = { \
		.callback = (cb), .period_ms = (ms), .state = &name##_state, \
	}; \
	const ecu_task_id_t name = &name##_descriptor

/**
 * @brief Declare a task handle defined in another file.
 * @param name Handle name used in ECU_TASK_DEFINE().
 */
#define ECU_TASK_DECLARE(name) extern const ecu_task_id_t name

/**
 * @brief Start the task manager thread (one-time, explicit).
 *
 * No callback runs before start. Events posted earlier stay pending and are
 * delivered on the first scan.
 *
 * @retval 0            Started.
 * @retval -EALREADY    Already started.
 * @retval -EWOULDBLOCK Called from an ISR.
 */
int ecu_task_manager_start(void);

/**
 * @brief Post event bits to a task and wake the worker.
 *
 * ISR and thread safe, non-blocking, never runs the callback. Bits coalesce
 * until the next invocation and stay pending before start.
 *
 * @param task       Task handle.
 * @param event_mask Non-zero event bits.
 *
 * @retval 0       Posted.
 * @retval -EINVAL Unknown or NULL @p task, or zero @p event_mask.
 */
int ecu_task_notify(ecu_task_id_t task, uint32_t event_mask);

/**
 * @brief Read a coherent snapshot of a task's statistics. ISR and thread safe.
 *
 * @param task       Task handle.
 * @param[out] stats Destination.
 *
 * @retval 0       Success.
 * @retval -EINVAL Unknown or NULL @p task, or NULL @p stats.
 */
int ecu_task_get_stats(ecu_task_id_t task, ecu_task_stats_t *stats);

/** @} */

#endif
