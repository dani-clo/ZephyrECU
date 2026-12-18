#include "app_tasks.h"
#include "app_led.h"
#include "app_led_config.h"
#include "can_comm.h"
#include "can_signals.h"
#include "ecu_task_manager.h"

#include <zephyr/logging/log.h>

LOG_MODULE_REGISTER(app_tasks);
#define ECU_EVENT_CAN_RX BIT(0)
#define ECU_EVENT_CONFIG_CHANGED BIT(1)

static void led_main(uint32_t events);
ECU_TASK_DEFINE(app_led_task, led_main, 100);

/* Dispatcher owns the borrowed sample; flags carry no signal payload. */
static void on_led_command(can_signal_id_t signal,
			   const can_comm_sample_t *sample, void *context)
{
	ARG_UNUSED(signal);
	ARG_UNUSED(sample);
	ARG_UNUSED(context);
	(void)ecu_task_notify(app_led_task, ECU_EVENT_CAN_RX);
}

/* Demand raw r is r * 0.1; EventValue raw e is e * 0.25 - 10, so
 * e = (2r + 200) / 5, rounded to nearest (ties away from zero). The DBC bounds
 * Demand to [-1000, 1000], giving e in [-360, 440]: always representable.
 */
static int16_t demand_to_event_value(int64_t demand_raw)
{
	int64_t num = 2 * demand_raw + 200;

	return (int16_t)(num >= 0 ? (num + 2) / 5 : -((-num + 2) / 5));
}

/* Runs on the can_if dispatcher thread only when Demand changes. EventValue is
 * TRIGGERED_ON_CHANGE, so its setter alone schedules StatusEvent (0x221).
 * EventCount (PENDING, wraps at 255) counts EventValue changes; it is written
 * first so the triggered frame carries it. Changes coalesced by the 15 ms
 * min-delay still count, so a receiver can see how many it did not observe.
 * Only this callback writes these signals, so get-then-set does not race.
 */
static void on_demand(can_signal_id_t signal, const can_comm_sample_t *sample, void *context)
{
	ARG_UNUSED(signal);
	ARG_UNUSED(context);
	int16_t value = demand_to_event_value(sample->raw);
	int16_t current;
	uint8_t count;
	bool valid;
	int ret = can_signal_status_event_event_value_get_raw(&current, &valid);

	if (ret == 0 && current == value) { return; }
	if (ret == 0) { ret = can_signal_status_event_event_count_get_raw(&count, &valid); }
	if (ret == 0) { ret = can_signal_status_event_event_count_set_raw((uint8_t)(count + 1U)); }
	if (ret == 0) { ret = can_signal_status_event_event_value_set_raw(value); }
	if (ret != 0) { LOG_ERR("StatusEvent update failed: %d", ret); }
}

static void led_main(uint32_t events)
{
	if (events & ECU_EVENT_CONFIG_CHANGED) { app_led_config_request_persistence(); }
	can_comm_sample_t sample;

	/* Getter copies the latest sample under can_comm's cache mutex. Events
	 * coalesce: process current state, not an assumed history of CAN values.
	 * Periodic refresh also handles RX expiry, setting the LED safely off.
	 */
	int ret = can_comm_get_signal(CAN_SIGNAL_LED_COMMAND_LED_REQUEST, &sample);

	if (ret == 0) {
		bool on = app_led_config_enabled() && sample.valid && sample.raw != 0;

		if (on != app_led_get()) { ret = app_led_set(on); }
	}
	if (ret != 0) { LOG_ERR("LED task update failed: %d", ret); }
}

static void monitor_main(uint32_t events)
{
	ARG_UNUSED(events);
	static uint8_t counter;

	/* Update cached status only; can_comm's independent scheduler sends it. */
	(void)can_signal_status_periodic_counter_set_raw(++counter);
	(void)can_signal_status_periodic_led_status_set_raw(app_led_get());
}
ECU_TASK_DEFINE(app_monitor_task, monitor_main, 10);

int app_tasks_init(void)
{
	int ret = app_led_config_init();

	if (ret == 0) {
		ret = can_comm_register_signal_callback(CAN_SIGNAL_LED_COMMAND_LED_REQUEST,
						on_led_command, NULL);
	}
	if (ret == 0) {
		ret = can_comm_register_signal_callback(CAN_SIGNAL_LED_COMMAND_DEMAND,
						on_demand, NULL);
	}
	return ret;
}

int app_tasks_config_changed(void)
{
	return ecu_task_notify(app_led_task, ECU_EVENT_CONFIG_CHANGED);
}
