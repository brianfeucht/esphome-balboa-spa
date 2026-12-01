#pragma once

#include "esphome/core/component.h"
#include "esphome/components/uart/uart.h"
#include "esphome/core/log.h"

#include "spa_types.h"
#include "spa_config.h"
#include "spa_state.h"
#include "CircularBuffer.h"
#include <cmath>
#include <string>
#include <iostream>
#include <sstream>

namespace esphome
{
  namespace balboa_spa
  {

// Not defined in recent framework libs so stealing from
// https://github.com/espressif/arduino-esp32/blob/496b8411773243e1ad88a68652d6982ba2366d6b/cores/esp32/Arduino.h#L99
#define bitRead(value, bit) (((value) >> (bit)) & 0x01)

    static const uint8_t ESPHOME_BALBOASPA_MIN_TEMPERATURE_C = 7;
    static const uint8_t ESPHOME_BALBOASPA_MAX_TEMPERATURE_C = 40;
    static const uint8_t ESPHOME_BALBOASPA_MIN_TEMPERATURE_F = 60;
    static const uint8_t ESPHOME_BALBOASPA_MAX_TEMPERATURE_F = 104;

    static const uint32_t ESPHOME_BALBOASPA_POLLING_INTERVAL = 10; // default ms between uart drains, overridable via update_interval
    static const uint32_t ESPHOME_BALBOASPA_RESPONSE_TIMEOUT_MS = 10000;      // wait for a config / fault log response
    static const uint32_t ESPHOME_BALBOASPA_FILTERSETTINGS_REFRESH_MS = 300000; // re-request filter settings every 5 minutes

    static const uint32_t ESPHOME_BALBOASPA_REGISTER_DELAY_MS = 5000; // lets other clients register first
    static const uint32_t ESPHOME_BALBOASPA_REGISTER_WAIT_MAX_MS = 320000;      // longest wait while collisions repeat
    static const uint32_t ESPHOME_BALBOASPA_REGISTER_POSTPONE_MAX_MS = 60000;   // longest delay for other clients
    static const uint32_t ESPHOME_BALBOASPA_CHANNEL_STABLE_MS = 600000;         // a channel kept this long was fine
    static const uint32_t ESPHOME_BALBOASPA_FOREIGN_ANSWERS_WINDOW_MS = 60000;
    static const uint8_t ESPHOME_BALBOASPA_MAX_FOREIGN_ANSWERS = 5;   // answers by another client before the channel is given up

    // Code in our channel request; the spa repeats it in the assignment
    static const uint8_t CLIENT_CODE_1 = 0xF1;
    static const uint8_t CLIENT_CODE_2 = 0x73;

#define STRON "ON"
#define STROFF "OFF"

    enum TEMP_SCALE : uint8_t
    {
      UNDEFINED = 254,
      F = 0,
      C = 1
    };

    class BalboaSpa : public uart::UARTDevice, public PollingComponent
    {
    public:
      BalboaSpa() : PollingComponent(ESPHOME_BALBOASPA_POLLING_INTERVAL) {}
      void setup() override;
      void update() override;
      float get_setup_priority() const override;

      SpaConfig get_current_config();
      SpaState *get_current_state();
      SpaFilterSettings *get_current_filter_settings();
      SpaFaultLog *get_current_fault_log();

      void set_temp(float temp);
      void set_hour(int hour);
      void set_minute(int minute);
      void set_timescale(bool is_24h);
      void set_filter1_config(uint8_t start_hour, uint8_t start_minute, uint8_t duration_hour, uint8_t duration_minute);
      void set_filter2_config(uint8_t start_hour, uint8_t start_minute, uint8_t duration_hour, uint8_t duration_minute);
      void set_filter1_start_time(uint8_t hour, uint8_t minute);
      void set_filter1_duration(uint8_t hour, uint8_t minute);
      void set_filter2_start_time(uint8_t hour, uint8_t minute);
      void set_filter2_duration(uint8_t hour, uint8_t minute);
      void disable_filter2();
      void toggle_light();
      void toggle_light2();
      void toggle_jet1();
      void toggle_jet2();
      void toggle_jet3();
      void toggle_jet4();
      void toggle_blower();
      void set_highrange(bool high);
      void clear_reminder();

      void set_spa_temp_scale(TEMP_SCALE scale);
      void set_esphome_temp_scale(TEMP_SCALE scale);
      void set_client_id(uint8_t id);

      bool is_communicating();

      void register_listener(const std::function<void(SpaState *)> &func) { this->listeners_.push_back(func); }
      void register_filter_listener(const std::function<void(SpaFilterSettings *)> &func) { this->filter_listeners_.push_back(func); }
      void register_fault_log_listener(const std::function<void(SpaFaultLog *)> &func) { this->fault_log_listeners_.push_back(func); }

      bool get_restmode();
      void toggle_heat();
      void request_config_update();
      void request_filter_settings_update();
      void request_fault_log_update();

    private:
      CircularBuffer<uint8_t, 100> input_queue;
      CircularBuffer<uint8_t, 100> output_queue;
      uint8_t received_byte, loop_index, temp_index;
      uint8_t last_state_crc = 0x00;
      uint8_t send_command = 0x00;
      uint8_t target_temperature = 0x00;
      uint8_t target_hour = 0x00;
      uint8_t target_minute = 0x00;
      uint8_t target_filter1_start_hour = 0x00;
      uint8_t target_filter1_start_minute = 0x00;
      uint8_t target_filter1_duration_hour = 0x00;
      uint8_t target_filter1_duration_minute = 0x00;
      uint8_t target_filter2_start_hour = 0x00;
      uint8_t target_filter2_start_minute = 0x00;
      uint8_t target_filter2_duration_hour = 0x00;
      uint8_t target_filter2_duration_minute = 0x00;
      bool target_filter2_enable = false;
      uint8_t client_id = 0x00;
      uint8_t client_id_override = 0x00;
      bool use_client_id_override = false;
      uint32_t last_received_time = 0;
      uint32_t register_after_time = 0;          // millis() from which a channel may be requested
      uint32_t register_postpone_limit = 0;      // millis() up to which other clients may postpone that
      uint32_t register_wait = ESPHOME_BALBOASPA_REGISTER_DELAY_MS; // next wait after a collision
      uint32_t channel_accepted_time = 0;        // millis() of the last registration
      bool register_delay_started = false;
      bool has_tx_echo = false;                  // the hardware receives its own messages
      uint8_t foreign_channel = 0;               // channel last assigned to another client
      uint32_t foreign_channel_time = 0;
      uint8_t foreign_answers = 0;               // answers on our channel that we did not send
      uint32_t foreign_answers_time = 0;         // millis() from which those are counted
      float current_temp_baseline_c = NAN;  // last accepted current temperature
      float pending_current_temp_c = NAN;   // sudden jump waiting to settle
      uint32_t pending_current_temp_start = 0;
      uint8_t send_preference_code = 0;
      uint8_t send_preference_data = 0;

      TEMP_SCALE spa_temp_scale = TEMP_SCALE::UNDEFINED;
      TEMP_SCALE esphome_temp_scale = TEMP_SCALE::C;
      float convert_c_to_f(float c);
      float convert_f_to_c(float f);

      std::vector<std::function<void(SpaState *)>> listeners_;
      std::vector<std::function<void(SpaFilterSettings *)>> filter_listeners_;
      std::vector<std::function<void(SpaFaultLog *)>> fault_log_listeners_;

      char config_request_status = 0;         // stages: 0-> want it; 1-> requested it; 2-> got it; 3-> further processed it
      char faultlog_request_status = 0;       // stages: 0-> want it; 1-> requested it; 2-> got it; 3-> further processed it
      char filtersettings_request_status = 0; // stages: 0-> want it; 1-> requested it; 2-> got it; 3-> further processed it
      char faultlog_update_timer = 0;         // temp logic so we only get the fault log once per 5 minutes
      uint32_t faultlog_request_time = 0;     // millis() when the fault log was last requested
      uint8_t faultlog_retries = 0;           // consecutive unanswered fault log requests
      uint32_t config_request_time = 0;       // millis() when the config was last requested
      uint8_t config_retries = 0;             // consecutive unanswered config requests
      uint32_t filtersettings_received_time = 0; // millis() when the filter settings were last received

      SpaConfig spaConfig;
      SpaState spaState;
      SpaFaultLog spaFaultLog;
      SpaFilterSettings spaFilterSettings;

      void read_serial();
      void update_sensors();

      uint8_t crc8(CircularBuffer<uint8_t, 100> &data, bool ignore_delimiter);
      void handle_registration();
      void start_register_wait(uint32_t wait);
      void postpone_registration();
      void accept_channel();
      void detect_shared_channel();
      void ID_request();
      void ID_ack();
      void rs485_send();
      void print_msg(CircularBuffer<uint8_t, 100> &data);
      void decodeSettings();
      void decodeState();
      bool accept_current_temp(float temp_c);
      void decodeFilterSettings();
      void decodeFault();
    };

  } // namespace empty_uart_component
} // namespace esphome
