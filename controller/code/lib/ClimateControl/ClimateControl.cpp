#include "ClimateControl.h"

#define REASON_SHORT_RISE "Temp rise exceeds short threshold"
#define REASON_LONG_RISE "Temp rise exceeds long threshold"
#define REASON_OVER_MAX_TEMP "Temp exceeds max threshold"

#define REASON_SHORT_FALL "Temp fall exceeds short threshold"
#define REASON_LONG_FALL "Temp fall exceeds long threshold"
#define REASON_UNDER_MIN_TEMP "Temp below min threshold"

#define REASON_WINDOW_CLOSED "Window closed"

#define REASON_HUMIDITY_LOW "Humidity below target threshold"
#define REASON_HUMITIDY_OFF_PERIOD "Pausing after misting period"

#define REASON_HUMIDITY_HIGH "Humidity above vent threshold"
#define REASON_HUMIDITY_VENT_DONE "Humidity vent period ended"
#define REASON_HUMIDITY_VENT_COLD "Humidity vent stopped, temp below min threshold"

extern Logger *LOGGER;

// TemperatureWindow class implementation

TemperatureWindow::TemperatureWindow(size_t maxSize) : _max_size(maxSize) {}

void TemperatureWindow::addIfReady(float temp) {
	long currentTime = millis();
	if (currentTime - _last_collection_t >= TEMPERATURE_COLLECTION_PERIOD_S * 1000) {
		addValue(temp);
		_last_collection_t = currentTime;
	}
}

void TemperatureWindow::addValue(float temp) {
	if (_data.size() >= _max_size) {
		_data.pop_front(); // remove oldest
	}
	_data.push_back(temp); // add newest
}

const std::deque<float>& TemperatureWindow::getValues() const {
	return _data;
}

float TemperatureWindow::getDeltaOver(uint16_t seconds) const {
	int minutes = seconds / 60;
	if (minutes >= _max_size) {
		//LOGGER->log_error("Requested a temp delta over a period longer than the history depth: " + String(minutes));
		return 0;
	}

	if (minutes > _data.size()) {
		//LOGGER->log_error("Not enough data to calculate delta over " + String(minutes) + " minutes");
		return 0;
	}

	float start_temp = _data[_data.size() - minutes];
	float current_temp = _data.back();
	return current_temp - start_temp;
}

// ClimateControl class implementation

ClimateControl::ClimateControl(ExternalSettings *settings, SensorObjects *sensors, ControlObjects *controls) : _settings(settings), _sensors(sensors), _controls(controls) {
  	LOGGER->log("Initializing ClimateControl");

	// Initialize the temp window object with the longest time period we need to capture.
	_temp_window = new TemperatureWindow(_settings->get_temp_long_delta_s());

  	// Set the initial temperature history
  	monitor();

	// Initialize us in the closed state
	stop_misting_period();
}

void ClimateControl::enable_influx_collection(InfluxDBHandler *influx) {
	_influx = influx;
}

void ClimateControl::disable_influx_collection() {
	_influx = nullptr;
}

void ClimateControl::report_metrics() {
	if (!_influx) {
		return;
	}	

	_influx->write_sensor_metric("DHT22", "temperature", _sensors->temphumid->current_temperature());
	_influx->write_sensor_metric("DHT22", "humidity", _sensors->temphumid->current_humidity());
	
	_sensors->temp->load_readings();
	for (auto &sensor : _sensors->temp->sensors) {
		_influx->write_sensor_metric(sensor.get_address_string().c_str(), "temperature", sensor.temp);
	}

	_sensors->light->read();
	_influx->write_sensor_metric("light", "full_luminosity", _sensors->light->getFullLuminosity());
	_influx->write_sensor_metric("light", "ir", _sensors->light->getIR());
	_influx->write_sensor_metric("light", "visible", _sensors->light->getVisible());
	_influx->write_sensor_metric("light", "lux", _sensors->light->getLux());

	_influx->write_sensor_metric("long_delta", "temperature", get_long_temp_delta());
	_influx->write_sensor_metric("short_delta", "temperature", get_short_temp_delta());
}

void ClimateControl::monitor() {
	// Add a new temperature reading, if its time
	_temp_window->addIfReady(_sensors->temphumid->current_temperature());

	// See if we need to toggle any of the controls.  A humidity vent takes priority over the temperature
	// rules for the fan and window while it runs.
	if (!_monitor_humidity_vent()) {
		_monitor_fan_control();
		_monitor_window_control();
	}
	_stop_fan_if_window_closed();
	_monitor_mist_control();

	// Periodically check on the window.  It takes some time to move and we don't get any feedback
	// on whether the window is open or closed.  After a set amount of time we assume its done and
	// clear the control pins.
	_controls->window->monitor();
}

void ClimateControl::_monitor_mist_control() {
	if (_is_mist_off_timer_active() || _is_mist_on_timer_active()) {
		// One of either the "on" or "off" timer is active, so we don't need to do anything
		return;
	}

	// If we're here, no timers are active.  See if the "on" timer has just ended
	if (_mist_on_timer_just_ended()) {
		LOGGER->log_info("Misting period ended, watiing " + String(_settings->get_mist_off_ms() / 1000) + " seconds before checking humidity again");
		_influx && _influx->event_mist_off(REASON_HUMITIDY_OFF_PERIOD);

		// It has, so turn off the misting
		stop_misting_period();
		return;
	}

	if (_need_mist_on()) {
		// Turn the misting on, clear the "off" timer, and start the "on" timer
		start_misting_period();
	}
}

void ClimateControl::start_misting_period() {
	// Turn the misting on, clear the "off" timer, and start the "on" timer
	_controls->mist->turn_on();
	_mist_activate_on_timer();
}

void ClimateControl::stop_misting_period() {
	// Turn the misting off, clear the "on" timer, and start the "off" timer
	_controls->mist->turn_off();
	_mist_activate_off_timer();
}

bool ClimateControl::_mist_on_timer_just_ended() {
	// If the mist "on" timer is not active, and the _mist_end_ms has not been set, we know
	// that the "on" timer has just ended and we need to start the "off" timer.
	return !_is_mist_on_timer_active() && _mist_end_ms == 0;
}

void ClimateControl::_mist_activate_on_timer() {
	_mist_end_ms = 0;
	_mist_start_ms = millis();
}
void ClimateControl::_mist_activate_off_timer() {
	_mist_end_ms = millis();
	_mist_start_ms = 0;
}

bool ClimateControl::_is_mist_on_timer_active() {
	// If mist is off, there's no active "on" timer
	if (_controls->mist->is_off()) {
		return false;
	}

	// The timer is active if the current time is still less than the start time plus our "on" duration
	return  millis() < _mist_start_ms + _settings->get_mist_on_ms();
}


bool ClimateControl::_is_mist_off_timer_active() {
	// If mist is omn, there's no active "off" timer
	if (_controls->mist->is_on()) {
		return false;
	}

	// The timer is active if the current time is still less than the start time plus our "on" duration
	return  millis() < _mist_end_ms + _settings->get_mist_off_ms();
}

bool ClimateControl::_monitor_humidity_vent() {
	unsigned long now = millis();

	if (_venting) {
		// Stop early if venting is letting the greenhouse get too cold
		if (under_min_temp()) {
			_end_humidity_vent(REASON_HUMIDITY_VENT_COLD);
			return false;
		}

		if (now - _vent_start_ms < _settings->get_humidity_vent_on_ms()) {
			return true;
		}

		_end_humidity_vent(REASON_HUMIDITY_VENT_DONE);
		return false;
	}

	// Track how long the humidity has been continuously above the vent threshold
	float humidity = current_humidity();
	if (isnan(humidity) || humidity <= _settings->get_humidity_vent_max()) {
		_humidity_high = false;
		_vent_skip_reason = "";
		return false;
	}

	if (!_humidity_high) {
		_humidity_high = true;
		_humidity_high_since_ms = now;
		return false;
	}

	if (now - _humidity_high_since_ms < _settings->get_humidity_vent_trigger_ms()) {
		return false;
	}

	// Give the last vent time to have an effect before trying again
	if (_has_vented && now - _vent_end_ms < _settings->get_humidity_vent_off_ms()) {
		return false;
	}

	// Don't let cold air in to fix humidity.  Require some headroom above the minimum to start, otherwise the
	// vent's own cooling trips the cold limit within seconds
	float start_min_f = _settings->get_min_temp_f() + _settings->get_humidity_vent_start_margin_f();
	String skip_reason = "";
	if (current_temperature() < start_min_f) {
		skip_reason = "temp " + String(current_temperature(), 1) + "F below vent start " + String(start_min_f, 1) + "F";
	} else {
		skip_reason = _outside_too_humid_to_vent();
	}

	if (skip_reason.length() > 0) {
		if (skip_reason != _vent_skip_reason) {
			LOGGER->log_info("Holding humidity vent at " + String(humidity) + "%: " + skip_reason);
			_vent_skip_reason = skip_reason;
		}
		return false;
	}

	_vent_skip_reason = "";
	_start_humidity_vent();
	return true;
}

// Grams of water per cubic metre of air, from temperature and relative humidity (Magnus formula)
static float absolute_humidity_g_m3(float temp_f, float rh) {
	float t = (temp_f - 32.0) * 5.0 / 9.0;
	return 6.112 * exp(17.67 * t / (t + 243.5)) * rh * 2.1674 / (273.15 + t);
}

String ClimateControl::_outside_too_humid_to_vent() {
	if (_sensors->remote == nullptr) {
		return "";
	}

	const auto &readings = _sensors->remote->readings();
	auto it = readings.find(_settings->get_outside_sensor_id().c_str());
	if (it == readings.end() || !_sensors->remote->is_fresh(it->second)) {
		return "";
	}

	const RemoteReading &outside = it->second;
	if (isnan(outside.humidity) || isnan(outside.temperature)) {
		return "";
	}

	// Rain or fog: outside air is saturated, so venting only lets heat out
	float outside_max = _settings->get_humidity_vent_outside_max();
	if (outside.humidity >= outside_max) {
		return "outside RH " + String(outside.humidity, 1) + "% >= " + String(outside_max, 1) + "%";
	}

	// Compare the water the air actually holds.  RH alone misleads: cold outside air at 90% RH warms up inside and
	// dries the greenhouse, while warm outside air at 80% can be wetter than the inside air
	float inside_ah = absolute_humidity_g_m3(current_temperature(), current_humidity());
	float outside_ah = absolute_humidity_g_m3(outside.temperature, outside.humidity);
	float min_drying = _settings->get_humidity_vent_min_drying_pct();
	if (outside_ah > inside_ah * (1.0 - min_drying / 100.0)) {
		return "outside air " + String(outside_ah, 1) + " g/m3 vs inside " + String(inside_ah, 1) +
		       " g/m3, less than " + String(min_drying, 0) + "% drier";
	}

	return "";
}

void ClimateControl::_start_humidity_vent() {
	LOGGER->log_info("Starting humidity vent: " + String(current_humidity()) + "% > " + String(_settings->get_humidity_vent_max()) + "% for " + String(_settings->get_humidity_vent_trigger_ms() / 1000) + "s");

	_venting = true;
	_vent_start_ms = millis();

	// Only remember what we changed, so that ending the vent doesn't undo a temperature rule's decision
	_vent_opened_window = _controls->window->is_closed();
	if (_vent_opened_window) {
		_influx && _influx->event_window_open(REASON_HUMIDITY_HIGH);
		_controls->window->open();
	}

	_vent_turned_on_fan = _controls->fan->is_off();
	if (_vent_turned_on_fan) {
		_influx && _influx->event_fan_on(REASON_HUMIDITY_HIGH);
		_controls->fan->turn_on();
	}
}

void ClimateControl::_end_humidity_vent(const char *reason) {
	LOGGER->log_info(String("Ending humidity vent: ") + reason + ", humidity now " + String(current_humidity()) + "%");

	_venting = false;
	_has_vented = true;
	_vent_end_ms = millis();
	_humidity_high = false;

	if (_vent_turned_on_fan && _controls->fan->is_on()) {
		_influx && _influx->event_fan_off(reason);
		_controls->fan->turn_off();
	}

	if (_vent_opened_window && _controls->window->is_open()) {
		_influx && _influx->event_window_closed(reason);
		_controls->window->close();
	}

	_vent_opened_window = false;
	_vent_turned_on_fan = false;
}

void ClimateControl::_monitor_fan_control() {
	// Don't reverse the fan until it has been in its current state for a while, otherwise the
	// short and long delta rules can disagree and toggle it every monitor cycle
	if (_controls->fan->millis_since_change() < _settings->get_min_dwell_ms()) {
		return;
	}

    if (_need_fan_on()) {
        _controls->fan->turn_on();
    } else if (_need_fan_off()) {
        _controls->fan->turn_off();
    }
}

void ClimateControl::_stop_fan_if_window_closed() {
	bool window_open = _controls->window->is_open();
	bool just_closed = _window_was_open && !window_open;
	_window_was_open = window_open;

	// Only act as the window closes, whatever closed it, so the fan can still be run by hand with the window shut.
	// This skips the fan's minimum dwell, since the fan has nothing to vent through once the window is closed.
	if (!just_closed || _controls->fan->is_off()) {
		return;
	}

	LOGGER->log_info("Turning fan off (window closed)");
	_influx && _influx->event_fan_off(REASON_WINDOW_CLOSED);
	_controls->fan->turn_off();
}

void ClimateControl::_monitor_window_control() {
	// Don't reverse the window until it has been in its current position for a while.  The open rule
	// uses the long delta and the close rule uses the short delta, so when the temp is near the target
	// with a long-term rise but a short-term dip, both are true and the window would flip every cycle.
	if (_controls->window->millis_since_move() < _settings->get_min_dwell_ms()) {
		return;
	}

    if (_need_window_opened()) {
        _controls->window->open();
    } else if (_need_window_closed()) {
        _controls->window->close();
    }
}

bool ClimateControl::_need_mist_on() {
	// If the mist is already on, don't do anything
	if (_controls->mist->is_on()) {
		return false;
	}

	// If the humidity is low, turn on the mist
	if (_sensors->temphumid->current_humidity() < _settings->get_target_humidity()) {
		LOGGER->log_info("Turning mist on (humidity): " + String(_sensors->temphumid->current_humidity()) + "% < " + String(_settings->get_target_humidity()) + "%");
		_influx && _influx->event_mist_on(REASON_HUMIDITY_LOW);
		return true;
	}

	if (over_max_temp()) {
		LOGGER->log_info("Turning mist on (absolute): " + String(_sensors->temphumid->current_temperature()) + "F >= " + String(_settings->get_max_temp_f()) + "F");
		_influx && _influx->event_mist_on(REASON_OVER_MAX_TEMP);
		return true;
	}

	return false;
}

bool ClimateControl::_need_fan_on() {
    // If the fan is already on, don't do anything
    if (_controls->fan->is_on()) {
        return false;
    }

    // If the window is not open, don't turn the fan on
    if (_controls->window->is_closed()) {
        return false;
    }

	// If the temp is rising rapidly, or we're over our max temp, turn the fan on
    if (at_short_temp_rise_limit()) {
		LOGGER->log_info("Turning fan on (short rise limit): rise of " + String(get_short_temp_delta()) + "F will exceed target in " + String(_settings->get_temp_short_delta_s()) + "s");
		_influx && _influx->event_fan_on(REASON_SHORT_RISE);
		return true;
	}

	if (over_max_temp() && is_temp_rising()) {
		LOGGER->log_info("Turning fan on (absolute): " + String(_sensors->temphumid->current_temperature()) + "F >= " + String(_settings->get_max_temp_f()) + "F");
		_influx && _influx->event_fan_on(REASON_OVER_MAX_TEMP);
        return true;
    }

    return false;
}

bool ClimateControl::_need_fan_off() {
    // If the fan is already off, don't do anything
    if (_controls->fan->is_off()) {
        return false;
    }
    
	// If the temp is falling and will get to target in the "long" period, turn off the fan
    if (at_long_temp_fall_limit()) {
		LOGGER->log_info("Turning fan off (long fall limit): fall of " + String(get_long_temp_delta()) + "F will fall below target in " + String(_settings->get_temp_long_delta_s()) + "s");
		_influx && _influx->event_fan_off(REASON_LONG_FALL);
		return true;
	}

	if (under_min_temp() && is_temp_falling()) {
		LOGGER->log_info("Turning fan off (absolute): " + String(_sensors->temphumid->current_temperature()) + "F <= " + String(_settings->get_min_temp_f()) + "F");
		_influx && _influx->event_fan_off(REASON_UNDER_MIN_TEMP);
        return true;
    }

    return false;
}

bool ClimateControl::_need_window_opened() {
    // Don't continue if window is already open
    if (_controls->window->is_open()) {
      return false;
    }

    // Open the windows if we're at a long rise limit or over the max temp
    if (at_long_temp_rise_limit()) {
		LOGGER->log_info("Opening window (long rise limit): " + String(get_long_temp_delta()) + "F will exceed target in " + String(_settings->get_temp_long_delta_s()) + "s");
		_influx && _influx->event_window_open(REASON_LONG_RISE);
		return true;
	}

	if (over_max_temp() && is_temp_rising()) {
        LOGGER->log_info("Opening window (absolute): " + String(_sensors->temphumid->current_temperature()) + "F >= " + String(_settings->get_max_temp_f()) + "F");
		_influx && _influx->event_window_open(REASON_OVER_MAX_TEMP);
        return true;
    }

    return false;
}

bool ClimateControl::_need_window_closed() {
    // Don't continue if window is already closed
    if (_controls->window->is_closed()) {
        return false;
    }

    // If we're going to fall below the limit "soon", close the windows
    if (at_short_temp_fall_limit()) {
		LOGGER->log_info("Closing window (short fall limit): " + String(get_short_temp_delta()) + "F will fall below target in " + String(_settings->get_temp_short_delta_s()) + "s");
		_influx && _influx->event_window_closed(REASON_SHORT_FALL);
        return true;
    }

    // After dropping below a threshold temp, check to see if we've been consistently falling before closing
    if (under_min_temp() && is_temp_falling()) {
		LOGGER->log_info("Closing window (absolute): " + String(_sensors->temphumid->current_temperature()) + "F <= " + String(_settings->get_min_temp_f()) + "F");
		_influx && _influx->event_window_closed(REASON_UNDER_MIN_TEMP);
        return true;
    }

    return false;
}

float ClimateControl::current_temperature() {
	return _sensors->temphumid->current_temperature();
}

float ClimateControl::current_humidity() {
	return _sensors->temphumid->current_humidity();
}

float ClimateControl::get_short_temp_delta() {
	return _temp_window->getDeltaOver(_settings->get_temp_short_delta_s());
}

float ClimateControl::get_long_temp_delta() {
	return _temp_window->getDeltaOver(_settings->get_temp_long_delta_s());
}

bool ClimateControl::at_short_temp_rise_limit() {
	return _at_temp_rise_limit(get_short_temp_delta());
}

bool ClimateControl::at_long_temp_rise_limit() {
	return _at_temp_rise_limit(get_long_temp_delta());
}

bool ClimateControl::is_temp_rising() {
	return get_short_temp_delta() > 0;
}

bool ClimateControl::is_temp_falling() {
	return get_short_temp_delta() < 0;
}

bool ClimateControl::_at_temp_rise_limit(float delta) {
	// If the temperature is falling, then we don't need to check the rise limit
	if (delta <= 0) {
		return false;
	}

	// Check to see if the temperature will rise above the target temp in the next collection period at the current rate of rise.
	if (_sensors->temphumid->current_temperature() + delta < _settings->get_target_temp_f()) {
		// It won't hit our target temp, so we don't need to take action
		return false;
	}

	return true;
}

bool ClimateControl::at_short_temp_fall_limit() {
	return _at_temp_fall_limit(get_short_temp_delta());
}

bool ClimateControl::at_long_temp_fall_limit() {
	return _at_temp_fall_limit(get_long_temp_delta());
}

bool ClimateControl::_at_temp_fall_limit(float delta) {
	// If the temperature is rising, then we don't need to check the fall limit
	if (delta >= 0) {
		return false;
	}

	// Check to see if the temperature will drop below the target temp in the next collection period at the current rate of fall.
	if (_sensors->temphumid->current_temperature() + delta > _settings->get_target_temp_f()) {
		return false;
	}

	return true;
}

bool ClimateControl::over_max_temp() {
	return _sensors->temphumid->current_temperature() > _settings->get_max_temp_f();
}

bool ClimateControl::under_min_temp() {
	return _sensors->temphumid->current_temperature() < _settings->get_min_temp_f();
}
