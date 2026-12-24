#include "esphome/core/log.h"
#include "wii_balance_board.h"
#include <driver/gpio.h>
#include <cmath>
#include <esp_system.h>

#include "esphome/core/application.h"
#include <esp_timer.h>

static inline uint64_t now_ms() { return esp_timer_get_time() / 1000ULL; }

#include <numeric>
#include "utils.h"

namespace esphome {
namespace wii_balance_board {

static const char *TAG = "wii_balance_board.component";

uint8_t interpret_battery_level(uint8_t batteryLevel) {
  if (batteryLevel >= 0x8d) {
    return 100;
  } else if (batteryLevel >= 0x7d) {
    return 75;
  } else if (batteryLevel >= 0x78) {
    return 50;
  } else if (batteryLevel >= 0x6A) {
    return 25;
  } else {
    return 0;
  }
}

WiiBalanceBoard::WiiBalanceBoard() : wii(&bluetooth) {}

void WiiBalanceBoard::schedule_restart_(uint32_t delay_ms) {
  if (!restart_after_measurement_) {
    return;
  }
  // Restart via loop() - not from inside the BT callback.
  restart_pending_ = true;
  restart_time_ = now_ms() + delay_ms;
}

void WiiBalanceBoard::save_last_values_() {
  if (!restore_last_values_) {
    return;
  }
  pref_.save(&last_);
  // esp_restart() / reboot do not flush preferences on their own, so do it explicitly.
  global_preferences->sync();
}

void WiiBalanceBoard::restore_last_values_from_flash_() {
  LastValues loaded{};
  if (!pref_.load(&loaded)) {
    ESP_LOGD(TAG, "No stored values yet");
    return;
  }
  auto valid = [](float v, float lo, float hi) { return std::isfinite(v) && v >= lo && v <= hi; };
  if (valid(loaded.weight, 10.0f, 500.0f)) {
    last_.weight = loaded.weight;
    weight_->publish_state(loaded.weight);
  }
  if (valid(loaded.temperature, 0.0f, 255.0f)) {
    last_.temperature = loaded.temperature;
    temperature_sensor_->publish_state(loaded.temperature);
  }
  if (valid(loaded.reference_temperature, 0.0f, 255.0f)) {
    last_.reference_temperature = loaded.reference_temperature;
    reference_temperature_sensor_->publish_state(loaded.reference_temperature);
  }
  if (valid(loaded.battery, 0.0f, 100.0f)) {
    last_.battery = loaded.battery;
    battery_level_->publish_state(loaded.battery);
  }
  ESP_LOGI(TAG, "Restored last values: weight=%.1f kg, battery=%.0f %%", last_.weight, last_.battery);
}

void WiiBalanceBoard::publish_status_(const Sample &sample) {
  if (sample.referenceTemperature == 0) {
    return;
  }
  last_.reference_temperature = sample.referenceTemperature;
  last_.temperature = sample.temperature;
  last_.battery = sample.battery;
  reference_temperature_sensor_->publish_state(sample.referenceTemperature);
  temperature_sensor_->publish_state(sample.temperature);
  battery_level_->publish_state(sample.battery);
}

void WiiBalanceBoard::publish_weight_(float weight) {
  last_.weight = weight;
  // Publish "unknown" first, then the value. Because the last value is kept now, a new measurement with exactly the
  // same weight would otherwise be no state change in Home Assistant, and automations (unknown -> value) would
  // miss it. The two updates are sent back to back.
  weight_->publish_state(NAN);
  weight_->publish_state(weight);
}

void WiiBalanceBoard::board_connected(uint16_t handle) {
  ESP_LOGI(TAG, "Connected board, scheduling disconnect in max 60 seconds");

  if (sampleMap.count(handle) > 0) {
    // Stale state from an earlier session with the same handle: start fresh.
    ESP_LOGW(TAG, "Same handle connected twice, resetting old session.");
    sampleMap.erase(handle);
    queue.cancel(handle);
  }

  sampleMap.emplace(handle, Sample());

  // Schedule timeout disconnect
  queue.add(handle, now_ms() + 60000, [this](int handle) {
    ESP_LOGI(TAG, "Scheduled disconnect.");
    wii.disconnect(handle, 0x0011);
    wii.disconnect(handle, 0x0013);
  });
}

void WiiBalanceBoard::board_disconnected(uint16_t handle) {
  ESP_LOGI(TAG, "Board disconnected.");
  queue.cancel(handle);
  auto it = sampleMap.find(handle);
  if (it != sampleMap.end()) {
    Sample &sample = it->second;
    // Only publish what was not already published when the measurement was complete.
    if (!sample.status_published) {
      publish_status_(sample);
    }
    if (!sample.weight_published && !std::isnan(sample.measurement)) {
      publish_weight_(sample.measurement);
    }
    save_last_values_();
    sampleMap.erase(it);
  }
  ESP_LOGI(TAG, restart_after_measurement_ ? "Scheduling restart in 2s." : "Restart after measurement is disabled.");
  schedule_restart_(2000);
}

void WiiBalanceBoard::board_sample(uint16_t handle, uint8_t battery, uint8_t reference_temp, uint8_t temperature,
                                   float topRightLoad, float bottomRightLoad, float topLeftLoad, float bottomLeftLoad) {
  auto it = sampleMap.find(handle);
  if (it == sampleMap.end()) {
    return;  // late packet of a session that is already closed
  }
  Sample &sample = it->second;

  // Ignore zero data
  if (reference_temp == 0 || !std::isnan(sample.measurement)) {
    return;
  }

  sample.referenceTemperature = reference_temp;
  sample.battery = battery;
  sample.temperature = temperature;

  float totalWeight = (topRightLoad + bottomRightLoad + topLeftLoad + bottomLeftLoad) / 1000;
  float adjusted = (.999 * totalWeight * (1.0 - .0007 * (sample.temperature - sample.referenceTemperature)));

  // Ignore small samples (noise), in std dev calculation.
  if (adjusted < 10) {
    return;
  }

  const size_t size = SAMPLE_WINDOW;
  sample.samples[sample.sample_count] = adjusted;
  sample.sample_count = (sample.sample_count + 1) % size;

  // Not enough samples yet (the window starts filled with NaN)
  if (std::isnan(sample.samples[size - 1])) {
    return;
  }

  // For every 16th data point, sample standard deviation.
  if (sample.sample_count % 16 == 0) {
    float mean = 0;
    for (size_t i = 0; i < size; ++i) {
      mean += sample.samples[i];
    }
    mean /= size;

    float variance = std::accumulate(sample.samples, sample.samples + size, 0.0,
                                     [&mean, &size](float accumulator, const float &val) {
                                       return accumulator + ((val - mean) * (val - mean) / (size - 1));
                                     });

    float deviation = std::sqrt(variance);

    if (mean > 10 && deviation < std_dev_) {  // Ignore all means below 10kg.
      sample.measurement = mean;

      // Publish right away, do not wait for the disconnect.
      ESP_LOGD(TAG, "Sample valid: %.1f kg, disconnecting", mean);
      publish_status_(sample);
      publish_weight_(mean);
      sample.status_published = true;
      sample.weight_published = true;
      save_last_values_();

      schedule_restart_(1500);

      // Disconnect shortly (replaces the 60 s timeout).
      queue.add(handle, now_ms() + 100, [this](int handle) {
        ESP_LOGI(TAG, "Measurement done, disconnecting.");
        wii.disconnect(handle, 0x0011);
        wii.disconnect(handle, 0x0013);
      });
    }
  }
}

void WiiBalanceBoard::setup() {
  pref_ = global_preferences->make_preference<LastValues>(0x57494942UL);
  if (restore_last_values_) {
    restore_last_values_from_flash_();
  }
  if (led_pin_ >= 0) {
    gpio_set_direction((gpio_num_t)led_pin_, GPIO_MODE_OUTPUT);
    gpio_set_level((gpio_num_t)led_pin_, 1);
  }
  bluetooth.onReady([](auto) { ESP_LOGI(TAG, "Bluetooth initialized"); });

  wii.onEvent([this](const detail::WiiEvent &event) {
    std::visit(overloaded{
                   [this](const detail::ScanStarted &) {
                     syncing_->publish_state(true);
                     if (led_pin_ >= 0) {
                       gpio_set_level((gpio_num_t)led_pin_, 0);
                     }
                   },
                   [this](const detail::ScanStopped &) {
                     syncing_->publish_state(false);
                     if (led_pin_ >= 0) {
                       gpio_set_level((gpio_num_t)led_pin_, 1);
                     }
                   },
                   [this](const detail::BalanceBoardConnected &board) {
                     syncing_->publish_state(false);
                     if (led_pin_ >= 0) {
                       gpio_set_level((gpio_num_t)led_pin_, 1);
                     }
                     sync(false);
                     this->board_connected(board.handle);
                   },
                   [this](const detail::BalanceBoardDisconnected &board) { this->board_disconnected(board.handle); },
                   [this](const detail::BalanceBoardData &data) {
                     this->board_sample(data.handle, interpret_battery_level(data.batteryLevel),
                                        data.referenceTemperature, data.temperature, data.tr, data.br, data.tl,
                                        data.bl);
                   },
               },
               event);
  });
}

void WiiBalanceBoard::loop() {
  wii.step();
  queue.process(now_ms());
  // Clean restart from loop() - not from BT callbacks.
  if (restart_pending_ && now_ms() >= restart_time_) {
    ESP_LOGI(TAG, "Restarting now...");
    restart_pending_ = false;
    App.safe_reboot();  // flushes preferences and closes the API connection cleanly
  }
}

void WiiBalanceBoard::sync(bool enable) {
  ESP_LOGI(TAG, enable ? "Starting scan" : "Stopping scan");
  wii.sync(enable);
}

void WiiBalanceBoard::dump_config() {
  ESP_LOGCONFIG(TAG, "Wii Balance Board");
  ESP_LOGCONFIG(TAG, "  Standard deviation limit: %.2f", this->std_dev_);
  ESP_LOGCONFIG(TAG, "  Restart after measurement: %s", YESNO(this->restart_after_measurement_));
  ESP_LOGCONFIG(TAG, "  Restore last values: %s", YESNO(this->restore_last_values_));
}

void WiiBalanceBoard::set_temperature_sensor(sensor::Sensor *temperature_sensor) {
  temperature_sensor_ = temperature_sensor;
}
void WiiBalanceBoard::set_reference_temperature_sensor(sensor::Sensor *reference_temperature_sensor) {
  reference_temperature_sensor_ = reference_temperature_sensor;
}
void WiiBalanceBoard::set_battery_level(sensor::Sensor *battery_level) { battery_level_ = battery_level; }
void WiiBalanceBoard::set_weight(sensor::Sensor *weight) { weight_ = weight; }
void WiiBalanceBoard::set_stddev(float stddev) { this->std_dev_ = stddev; }
void WiiBalanceBoard::set_led_pin(int led_pin) { this->led_pin_ = led_pin; }
void WiiBalanceBoard::set_syncing(binary_sensor::BinarySensor *syncing) { this->syncing_ = syncing; }

}  // namespace wii_balance_board
}  // namespace esphome