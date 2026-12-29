#ifndef CLIMATECONTROL_H
#define CLIMATECONTROL_H

#include <Arduino.h>
#include <deque>

#include "Logger.h"
#include "TempHumiditySensor.h"
#include "ExternalSettings.h"
#include "monitor.h"
#include "InfluxDBHandler.h"

// How often to collect temperature data, e.g. once every TEMPERATURE_COLLECTION_PERIOD_S
#define TEMPERATURE_COLLECTION_PERIOD_S 60

class TemperatureWindow {
public:
    TemperatureWindow(size_t maxSize);

	void addIfReady(float temp);

    void addValue(float temp);

    const std::deque<float>& getValues() const;

	float getDeltaOver(uint16_t seconds) const;

private:
    std::deque<float> _data;
    size_t _max_size;
	long _last_collection_t = 0;
};


class ClimateControl {
    private:
	bool _at_temp_rise_limit(float delta);
	bool _at_temp_fall_limit(float delta);

	TemperatureWindow *_temp_window;

	// Keep track of how long the mist has been on and off
	long _mist_start_ms = 0;
	long _mist_end_ms = 0;

	ExternalSettings *_settings;
	SensorObjects *_sensors;
	ControlObjects *_controls;

	InfluxDBHandler *_influx = nullptr;

	// Humidity venting state
	bool _humidity_high = false;
	unsigned long _humidity_high_since_ms = 0;
	bool _venting = false;
	unsigned long _vent_start_ms = 0;
	bool _has_vented = false;
	unsigned long _vent_end_ms = 0;
	bool _vent_opened_window = false;
	bool _vent_turned_on_fan = false;
	// Log why a vent was held back once per high-humidity spell, not every loop
	String _vent_skip_reason = "";

	// Returns a reason to skip a vent when the outside air is too wet to help, or "" if venting should help (or
	// the outside sensor has no fresh reading, in which case we vent as before)
	String _outside_too_humid_to_vent();

	// Returns true while a humidity vent is in progress, i.e. temperature rules for the fan & window should be skipped
	bool _monitor_humidity_vent();
	void _start_humidity_vent();
	void _end_humidity_vent(const char *reason);

	// Used to spot the window closing, whether by a temperature rule, the end of a humidity vent or an admin command
	bool _window_was_open = false;
	void _stop_fan_if_window_closed();

	void _monitor_fan_control();
	void _monitor_window_control();
	void _monitor_mist_control();

	// Return the detla between the temp "minutes" minutes ago and now
	float _temp_delta_over(uint16_t minutes);

	bool _need_fan_on();
	bool _need_fan_off();
	bool _need_window_opened();
	bool _need_window_closed();
	bool _need_mist_on();
	bool _need_mist_off();

	bool _is_mist_on_timer_active();
	bool _is_mist_off_timer_active();
	void _mist_activate_on_timer();
	void _mist_activate_off_timer();
	bool _mist_off_timer_is_clear();
	bool _mist_on_timer_just_ended();

    public:

    ClimateControl(ExternalSettings *settings, SensorObjects *sensors, ControlObjects *controls);
	void enable_influx_collection(InfluxDBHandler *influx);
	void disable_influx_collection();

	// Monitor the current temperature and humidity, and make decisions about fan and window control
	// based on the current temperature and humidity

	void report_metrics();
	void monitor();

    float current_temperature();
    float current_humidity();

	float get_short_temp_delta();
	float get_long_temp_delta();

	bool at_short_temp_rise_limit();
	bool at_short_temp_fall_limit();
	bool at_long_temp_rise_limit();
	bool at_long_temp_fall_limit();

	bool is_temp_rising();
	bool is_temp_falling();

	bool over_max_temp();
	bool under_min_temp();

	void start_misting_period();
	void stop_misting_period();
};


#endif