#pragma once

#include "esphome/core/component.h"
#include "esphome/core/preferences.h"
#include "esphome/components/sensor/sensor.h"
#include "wii.h"
#include "esphome/components/binary_sensor/binary_sensor.h"

#include "task_queue.h"
#include <algorithm>
#include <cmath>
#include <iterator>
#include <unordered_map>

namespace esphome {
namespace wii_balance_board {

constexpr size_t SAMPLE_WINDOW = 64;

struct Sample {
  Sample() { std::fill(std::begin(samples), std::end(samples), NAN); }

  float samples[SAMPLE_WINDOW];
  size_t sample_count{0};
  uint8_t battery{0};
  uint8_t temperature{0};
  uint8_t referenceTemperature{0};
  float measurement{NAN};
  bool weight_published{false};
  bool status_published{false};
};

// Last published values, kept in flash so they survive the restart after a measurement.
struct LastValues {
  float weight;
  float temperature;
  float reference_temperature;
  float battery;
};

class WiiBalanceBoard : public Component {
 public:
  WiiBalanceBoard();

  void setup() override;
  void loop() override;
  void dump_config() override;
  void sync(bool enable);

  void set_temperature_sensor(sensor::Sensor *temperature_sensor);
  void set_reference_temperature_sensor(sensor::Sensor *reference_temperature_sensor);
  void set_battery_level(sensor::Sensor *battery_level);
  void set_weight(sensor::Sensor *weight);
  void set_syncing(binary_sensor::BinarySensor *syncing);
  void set_stddev(float stddev);
  void set_led_pin(int led_pin);
  void set_restart_after_measurement(bool restart) { this->restart_after_measurement_ = restart; }
  void set_restore_last_values(bool restore) { this->restore_last_values_ = restore; }

 protected:
  void board_connected(uint16_t handle);
  void board_disconnected(uint16_t handle);
  void publish_status_(const Sample &sample);
  void publish_weight_(float weight);
  void save_last_values_();
  void restore_last_values_from_flash_();
  void schedule_restart_(uint32_t delay_ms);
  void board_sample(uint16_t handle, uint8_t battery, uint8_t reference_temp, uint8_t temperature, float topRightLoad,
                    float bottomRightLoad, float topLeftLoad, float bottomLeftLoad);

  detail::Bluetooth bluetooth;
  detail::Wii wii;
  std::unordered_map<uint16_t, Sample> sampleMap;
  detail::TaskQueue queue;

  float std_dev_{0.4f};
  int led_pin_{-1};
  bool restart_after_measurement_{true};
  bool restore_last_values_{true};
  bool restart_pending_{false};
  uint64_t restart_time_{0};
  LastValues last_{NAN, NAN, NAN, NAN};
  ESPPreferenceObject pref_;

  sensor::Sensor *temperature_sensor_{nullptr};
  sensor::Sensor *reference_temperature_sensor_{nullptr};
  sensor::Sensor *battery_level_{nullptr};
  sensor::Sensor *weight_{nullptr};
  binary_sensor::BinarySensor *syncing_{nullptr};
};

}  // namespace wii_balance_board
}  // namespace esphome