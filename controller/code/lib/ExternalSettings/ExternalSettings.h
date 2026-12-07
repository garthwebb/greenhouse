#ifndef EXTERNALSETTINGS_H
#define EXTERNALSETTINGS_H

#include <Arduino.h>

#include "Logger.h"
#include "ArduinoJson.h"

// Temp we want the greenhouse
#define DEFAULT_TARGET_TEMP_F 70.0

// Max and min define when windows & fan should always be open/on or always be closed/off
#define DEFAULT_MAX_TEMP_F 80.0
#define DEFAULT_MIN_TEMP_F 60.0

#define DEFAULT_TEMP_SHORT_DETLA_S 5*60
#define DEFAULT_TEMP_LONG_DETLA_S 60*60

// Humidity we want the greenhouse
#define DEFAULT_TARGET_HUMIDITY 60.0
#define DEFAULT_MIST_ON_S 30
#define DEFAULT_MIST_OFF_S 2*60

// Minimum time the window or fan must stay in a state before temperature rules may reverse it
#define DEFAULT_MIN_DWELL_S 10*60

// Vent (open window + fan) when humidity stays above the max for the trigger period
#define DEFAULT_HUMIDITY_VENT_MAX 80.0
#define DEFAULT_HUMIDITY_VENT_TRIGGER_S 20*60
#define DEFAULT_HUMIDITY_VENT_ON_S 10*60
#define DEFAULT_HUMIDITY_VENT_OFF_S 30*60

// Only start a humidity vent when the greenhouse is this far above min_temp_f, so the vent isn't cut off by the
// cold limit seconds after it starts
#define DEFAULT_HUMIDITY_VENT_START_MARGIN_F 2.0

// Skip a humidity vent when the outside air is too wet to dry the greenhouse: outside RH at or above this...
#define DEFAULT_HUMIDITY_VENT_OUTSIDE_MAX 95.0
// ...or outside air holding less than this % less water (absolute humidity) than the inside air
#define DEFAULT_HUMIDITY_VENT_MIN_DRYING_PCT 10.0

// Remote sensor (its MAC, as it reports in "id") that measures the outside air
#define DEFAULT_OUTSIDE_SENSOR_ID "588c819d2388"

class ExternalSettings {
    private:
	String _last_modified = "";
	JsonDocument _doc;
	String _host;
	uint16_t _port;
	String _path;

	void _reset_connection();

    public:

    ExternalSettings(String host, uint16_t port, String path);


	void monitor();

	template <typename T>
	T get(const String &key, T defaultValue) {
		if (_doc.isNull()) {
			Serial.println("Error: JSON document is not initialized.");
			return defaultValue;
		}

		if (_doc[key].isNull()) {
			Serial.printf("Warning: Key '%s' not found in JSON document, returning default value\n", key.c_str());
			return defaultValue;
		} else {
			return _doc[key].as<T>();
		}
	}

	// Explicitly provide methods for all expected values
	float get_target_temp_f() {
		return get<float>("target_temp_f", DEFAULT_TARGET_TEMP_F);
	}

	float get_max_temp_f() {
		return get<float>("max_temp_f", DEFAULT_MAX_TEMP_F);
	}

	float get_min_temp_f() {
		return get<float>("min_temp_f", DEFAULT_MIN_TEMP_F);
	}

	int get_temp_long_delta_s() {
		return get<int>("temp_long_detla_s", DEFAULT_TEMP_LONG_DETLA_S);
	}

	int get_temp_short_delta_s() {
		return get<int>("temp_short_detla_s", DEFAULT_TEMP_SHORT_DETLA_S);
	}

	float get_target_humidity() {
		return get<float>("target_humidity", DEFAULT_TARGET_HUMIDITY);
	}

	int get_mist_on_s() {
		return get<int>("mist_on_s", DEFAULT_MIST_ON_S);
	}

	int get_mist_on_ms() {
		return get_mist_on_s() * 1000;
	}

	int get_mist_off_s() {
		return get<int>("mist_off_s", DEFAULT_MIST_OFF_S);
	}

	int get_mist_off_ms() {
		return get_mist_off_s() * 1000;
	}

	unsigned long get_min_dwell_ms() {
		return get<int>("min_dwell_s", DEFAULT_MIN_DWELL_S) * 1000UL;
	}

	float get_humidity_vent_max() {
		return get<float>("humidity_vent_max", DEFAULT_HUMIDITY_VENT_MAX);
	}

	unsigned long get_humidity_vent_trigger_ms() {
		return get<int>("humidity_vent_trigger_s", DEFAULT_HUMIDITY_VENT_TRIGGER_S) * 1000UL;
	}

	unsigned long get_humidity_vent_on_ms() {
		return get<int>("humidity_vent_on_s", DEFAULT_HUMIDITY_VENT_ON_S) * 1000UL;
	}

	unsigned long get_humidity_vent_off_ms() {
		return get<int>("humidity_vent_off_s", DEFAULT_HUMIDITY_VENT_OFF_S) * 1000UL;
	}

	float get_humidity_vent_start_margin_f() {
		return get<float>("humidity_vent_start_margin_f", DEFAULT_HUMIDITY_VENT_START_MARGIN_F);
	}

	float get_humidity_vent_outside_max() {
		return get<float>("humidity_vent_outside_max", DEFAULT_HUMIDITY_VENT_OUTSIDE_MAX);
	}

	float get_humidity_vent_min_drying_pct() {
		return get<float>("humidity_vent_min_drying_pct", DEFAULT_HUMIDITY_VENT_MIN_DRYING_PCT);
	}

	String get_outside_sensor_id() {
		return get<String>("outside_sensor_id", DEFAULT_OUTSIDE_SENSOR_ID);
	}
};

#endif