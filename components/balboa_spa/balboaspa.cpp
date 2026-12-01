#include "balboaspa.h"

#include <algorithm>

namespace esphome
{
    namespace balboa_spa
    {

        static const char *TAG = "BalboaSpa.component";
        static const char *CRC_TAG = "BalboaSpa.CRC";

        // Protocol byte indices for status update (0x13) message
        static const uint8_t STATUS_UPDATE_REMINDER_BYTE = 6;
        static const uint8_t CLEANUP_CYCLE_ACTIVE_VALUE = 0x0C;

        void BalboaSpa::setup()
        {
            input_queue.clear();
            output_queue.clear();
        }

        void BalboaSpa::update()
        {
            uint32_t now = millis();
            if (last_received_time + 10000 < now)
            {
                ESP_LOGW(TAG, "No new message since %u Seconds! Mark as dead!", (unsigned int)((now - last_received_time) / 1000));
                status_set_error(LOG_STR("No Communication with Balboa Mainboard!"));
                client_id = 0;
                register_wait = ESPHOME_BALBOASPA_REGISTER_DELAY_MS;
                register_delay_started = false; // the spa may have been off; let others register first again
                // Take the first reading after reconnecting as-is
                current_temp_baseline_c = NAN;
                pending_current_temp_c = NAN;
            }
            else if (status_has_error())
            {
                status_clear_error();
            }

            // Config request timeout guard.
            //
            // The spa does not always answer the first request, and without a
            // retry the status sits at 1 forever, so the hardware configuration
            // is never reported.
            if (config_request_status == 1 &&
                now - config_request_time >= ESPHOME_BALBOASPA_RESPONSE_TIMEOUT_MS)
            {
                if (config_retries < 3)
                {
                    config_retries++;
                    config_request_status = 0; // ask again
                    ESP_LOGW(TAG, "Spa/config/status: no response, retry %d/3", config_retries);
                }
                else
                {
                    config_request_status = 3; // give up, unblock the chain
                    ESP_LOGW(TAG, "Spa/config/status: %s", "no response after 3 retries, giving up");
                }
            }

            // Fault log timeout guard.
            //
            // The request chain only asks for the filter settings once the fault
            // log has come back. If the spa never answers, the status stays at 1
            // forever and the filter schedule is never refreshed again. Retry a
            // few times, then mark it abandoned so the chain can move on.
            if (faultlog_request_status == 1 &&
                now - faultlog_request_time >= ESPHOME_BALBOASPA_RESPONSE_TIMEOUT_MS)
            {
                if (faultlog_retries < 3)
                {
                    faultlog_retries++;
                    faultlog_request_status = 0; // ask again
                    ESP_LOGW(TAG, "Spa/debug/faultlog_request_status: no response, retry %d/3", faultlog_retries);
                }
                else
                {
                    faultlog_request_status = 3; // give up, unblock the chain
                    ESP_LOGW(TAG, "Spa/debug/faultlog_request_status: %s", "no response after 3 retries, giving up");
                }
            }

            // Filter settings periodic update timer (every 5 minutes)
            if (filtersettings_request_status == 2 &&
                now - filtersettings_received_time >= ESPHOME_BALBOASPA_FILTERSETTINGS_REFRESH_MS)
            {
                filtersettings_request_status = 0; // Reset to request again
                ESP_LOGD(TAG, "Spa/debug/filtersettings_request_status: %s", "resetting for periodic update");
            }

            while (available())
            {
                read_serial();
            }

            // Run through listeners
            for (const auto &listener : this->listeners_)
            {
                listener(&spaState);
            }
        }

        float BalboaSpa::get_setup_priority() const { return esphome::setup_priority::LATE; }

        SpaConfig BalboaSpa::get_current_config() { return spaConfig; }
        SpaState *BalboaSpa::get_current_state() { return &spaState; }
        SpaFilterSettings *BalboaSpa::get_current_filter_settings() { return &spaFilterSettings; }
        SpaFaultLog *BalboaSpa::get_current_fault_log() { return &spaFaultLog; }

        void BalboaSpa::set_temp(float temp)
        {
            float target_temp = 0.0;

            if (esphome_temp_scale == TEMP_SCALE::C &&
                temp >= ESPHOME_BALBOASPA_MIN_TEMPERATURE_C &&
                temp <= ESPHOME_BALBOASPA_MAX_TEMPERATURE_C)
            {
                target_temp = temp;
            }
            else if (esphome_temp_scale == TEMP_SCALE::F &&
                     temp >= ESPHOME_BALBOASPA_MIN_TEMPERATURE_F &&
                     temp <= ESPHOME_BALBOASPA_MAX_TEMPERATURE_F)
            {
                target_temp = convert_f_to_c(temp);
            }
            else
            {
                ESP_LOGW(TAG, "set_temp(%f): is INVALID! %d", temp, esphome_temp_scale);
                return;
            }

            if (spa_temp_scale == TEMP_SCALE::C)
            {
                target_temperature = target_temp * 2.0f;
            }
            else if (spa_temp_scale == TEMP_SCALE::F)
            {
                target_temperature = convert_c_to_f(target_temp);
            }
            else
            {
                ESP_LOGW(TAG, "set_temp(%f): spa_temp_scale not set. Ignoring %d", temp, spa_temp_scale);
                return;
            }

            send_command = 0xff;
        }

        void BalboaSpa::set_highrange(bool high)
        {
            ESP_LOGD(TAG, "highrange=%d to %d requested", spaState.highrange, high);
            if (high != spaState.highrange)
            {
                send_command = 0x50;
            }
        }

        bool BalboaSpa::get_restmode()
        {
            return spaState.rest_mode == 1;
        }

        void BalboaSpa::toggle_heat()
        {
            ESP_LOGD("balboa_spa", "Send 0x51 to toggle heat/rest");
            send_command = 0x51;
        }

        void BalboaSpa::request_config_update()
        {
            ESP_LOGD(TAG, "Requesting spa config update");
            config_request_status = 0; // Reset to request config again
        }

        void BalboaSpa::request_filter_settings_update()
        {
            ESP_LOGD(TAG, "Requesting spa filter settings update");
            filtersettings_request_status = 0; // Reset to request filter settings again
        }

        void BalboaSpa::request_fault_log_update()
        {
            ESP_LOGD(TAG, "Requesting spa fault log update");
            faultlog_request_status = 0; // Reset to request fault log again
        }

        void BalboaSpa::set_hour(int hour)
        {
            if (hour >= 0 && hour <= 23)
            {
                target_hour = hour;
                send_command = 0x21;
            }
        }

        void BalboaSpa::set_minute(int minute)
        {
            if (minute >= 0 && minute <= 59)
            {
                target_minute = minute;
                send_command = 0x21;
            }
        }

        void BalboaSpa::set_timescale(bool is_24h)
        {
            send_preference_data = is_24h ? 0x01 : 0x00;
            send_command = 0x27;
            send_preference_code = 0x02;
        }

        void BalboaSpa::set_filter1_config(uint8_t start_hour, uint8_t start_minute, uint8_t duration_hour, uint8_t duration_minute)
        {
            if (start_hour < 24 && start_minute < 60 && duration_hour < 24 && duration_minute < 60)
            {
                target_filter1_start_hour = start_hour;
                target_filter1_start_minute = start_minute;
                target_filter1_duration_hour = duration_hour;
                target_filter1_duration_minute = duration_minute;
                send_command = 0x25; // Filter configuration command
            }
        }

        void BalboaSpa::set_filter2_config(uint8_t start_hour, uint8_t start_minute, uint8_t duration_hour, uint8_t duration_minute)
        {
            if (start_hour < 24 && start_minute < 60 && duration_hour < 24 && duration_minute < 60)
            {
                target_filter2_start_hour = start_hour;
                target_filter2_start_minute = start_minute;
                target_filter2_duration_hour = duration_hour;
                target_filter2_duration_minute = duration_minute;
                target_filter2_enable = true;
                send_command = 0x25; // Filter configuration command
            }
        }

        void BalboaSpa::disable_filter2()
        {
            target_filter2_enable = false;
            send_command = 0x25; // Filter configuration command
        }

        void BalboaSpa::set_filter1_start_time(uint8_t hour, uint8_t minute)
        {
            if (hour < 24 && minute < 60)
            {
                target_filter1_start_hour = hour;
                target_filter1_start_minute = minute;
                send_command = 0x25; // Filter configuration command
                ESP_LOGI(TAG, "Filter 1 start time set to %02d:%02d", hour, minute);
            }
        }

        void BalboaSpa::set_filter1_duration(uint8_t hour, uint8_t minute)
        {
            if (hour < 24 && minute < 60)
            {
                target_filter1_duration_hour = hour;
                target_filter1_duration_minute = minute;
                send_command = 0x25; // Filter configuration command
                ESP_LOGI(TAG, "Filter 1 duration set to %02d:%02d", hour, minute);
            }
        }

        void BalboaSpa::set_filter2_start_time(uint8_t hour, uint8_t minute)
        {
            if (hour < 24 && minute < 60)
            {
                target_filter2_start_hour = hour;
                target_filter2_start_minute = minute;
                target_filter2_enable = true;
                send_command = 0x25; // Filter configuration command
                ESP_LOGI(TAG, "Filter 2 start time set to %02d:%02d", hour, minute);
            }
        }

        void BalboaSpa::set_filter2_duration(uint8_t hour, uint8_t minute)
        {
            if (hour < 24 && minute < 60)
            {
                target_filter2_duration_hour = hour;
                target_filter2_duration_minute = minute;
                target_filter2_enable = true;
                send_command = 0x25; // Filter configuration command
                ESP_LOGI(TAG, "Filter 2 duration set to %02d:%02d", hour, minute);
            }
        }

        void BalboaSpa::toggle_light()
        {
            send_command = 0x11;
        }

        void BalboaSpa::toggle_light2()
        {
            send_command = 0x12;
        }

        void BalboaSpa::toggle_jet1()
        {
            send_command = 0x04;
        }

        void BalboaSpa::toggle_jet2()
        {
            send_command = 0x05;
        }

        void BalboaSpa::toggle_jet3()
        {
            send_command = 0x06;
        }

        void BalboaSpa::toggle_jet4()
        {
            send_command = 0x07;
        }

        void BalboaSpa::toggle_blower()
        {
            send_command = 0x0C;
        }

        void BalboaSpa::clear_reminder()
        {
            send_command = 0x03;
            ESP_LOGI(TAG, "Clearing spa reminder");
        }

        void BalboaSpa::read_serial()
        {
            if (!read_byte(&received_byte))
            {
                return;
            }

            // Drop until SOF is seen.
            //
            // An empty buffer is the normal state between frames, so check for it
            // explicitly rather than reading first() off an empty deque.
            if (input_queue.size() == 0)
            {
                if (received_byte != 0x7E)
                {
                    return;
                }
            }
            else if (input_queue.first() != 0x7E && received_byte != 0x7E)
            {
                input_queue.clear();
                return;
            }

            // Double SOF-marker, drop the second SOF byte
            //
            // Checking input_queue[1] after the fact dropped the length byte that
            // followed a duplicate SOF instead of the duplicate itself.
            if (input_queue.size() == 1 && input_queue.first() == 0x7E && received_byte == 0x7E)
            {
                return;
            }

            input_queue.push(received_byte);

            // Reject impossible lengths as soon as the length byte arrives.
            //
            // Otherwise a corrupted length swallows real packets until the CRC
            // check fails, or overflows the buffer if it is 99 or more. 5 is the
            // shortest frame (a clear-to-send poll). The upper bound is kept loose
            // because packet lengths vary by model.
            if (input_queue.size() == 2 && (received_byte < 5 || received_byte > 64))
            {
                ESP_LOGD(TAG, "Invalid packet length %u, dropping", received_byte);
                input_queue.clear();
                return;
            }

            // Complete package
            // if (received_byte == 0x7E && input_queue[0] == 0x7E && input_queue[1] != 0x7E) {
            if (received_byte == 0x7E && input_queue.size() > 2 && input_queue.size() >= input_queue[1] + 2)
            {
                auto calculated_crc = this->crc8(input_queue, true);
                auto packet_crc = input_queue[input_queue[1]];
                if (calculated_crc != packet_crc)
                {
                    ESP_LOGD(CRC_TAG, "CRC %d != Packet crc %d end=0x%X", calculated_crc, packet_crc, input_queue[input_queue[1] + 1]);
                    // If this frame was cut short, the 0x7E that closed it is
                    // really the next frame's SOF, so keep it. If it was a genuine
                    // end marker, the next frame's SOF follows and the double-SOF
                    // check drops it.
                    input_queue.clear();
                    input_queue.push(0x7E);
                    return;
                }

                detect_shared_channel();

                // Unregistered or yet in progress
                if (client_id == 0)
                {
                    ESP_LOGD(TAG, "Spa/node/id: %s", "Unregistered");
                    // if (input_queue[2] == 0xFE) print_msg(input_queue);
                    print_msg(input_queue);
                    handle_registration();
                }
                else if (input_queue[2] == client_id && input_queue[4] == 0x06)
                { // we have an ID, do clever stuff
                    // client_id BF 06:Ready to Send
                    if (send_command == 0x21)
                    {
                        output_queue.push(client_id);
                        output_queue.push(0xBF);
                        output_queue.push(0x21);
                        // Bit 7 of the hour byte selects 24h display; preserve the panel's current mode
                        output_queue.push(spaConfig.clock_mode ? (target_hour | 0x80) : target_hour);
                        output_queue.push(target_minute);
                    }
                    else if (send_command == 0xff)
                    {
                        // 0xff marks dirty temperature for now
                        output_queue.push(client_id);
                        output_queue.push(0xBF);
                        output_queue.push(0x20);
                        output_queue.push(target_temperature);
                    }
                    else if (send_command == 0x00)
                    {
                        if (config_request_status == 0)
                        { // Get configuration of the hot tub
                            output_queue.push(client_id);
                            output_queue.push(0xBF);
                            output_queue.push(0x22);
                            output_queue.push(0x00);
                            output_queue.push(0x00);
                            output_queue.push(0x01);
                            ESP_LOGD(TAG, "Spa/config/status: %s", "Getting config");
                            config_request_status = 1;
                            config_request_time = millis();
                        }
                        else if (faultlog_request_status == 0)
                        { // Get the fault log
                            output_queue.push(client_id);
                            output_queue.push(0xBF);
                            output_queue.push(0x22);
                            output_queue.push(0x20);
                            output_queue.push(0xFF);
                            output_queue.push(0x00);
                            faultlog_request_status = 1;
                            faultlog_request_time = millis();
                            ESP_LOGD(TAG, "Spa/debug/faultlog_request_status: %s", "requesting fault log, #1");
                        }
                        else if (filtersettings_request_status == 0 &&
                                 faultlog_request_status != 1)
                        { // Get the filter cycles log once the fault log request has
                          // finished, whether it succeeded (2), was already processed
                          // (3) or was abandoned. Waiting only for status 2 meant an
                          // unanswered fault log blocked this branch permanently.
                            output_queue.push(client_id);
                            output_queue.push(0xBF);
                            output_queue.push(0x22);
                            output_queue.push(0x01);
                            output_queue.push(0x00);
                            output_queue.push(0x00);
                            ESP_LOGD(TAG, "Spa/debug/filtersettings_request_status: %s", "requesting filter settings");
                            filtersettings_request_status = 1;
                        }
                        else
                        {
                            // A Nothing to Send message is sent by a client immediately after a Clear to Send message if the client has no messages to send.
                            output_queue.push(client_id);
                            output_queue.push(0xBF);
                            output_queue.push(0x07);
                        }
                    }
                    else if (send_command == 0x27)
                    {
                        output_queue.push(client_id);
                        output_queue.push(0xBF);
                        output_queue.push(0x27);
                        output_queue.push(send_preference_code);
                        output_queue.push(send_preference_data);
                    }
                    else if (send_command == 0x25)
                    {
                        // Filter configuration command
                        output_queue.push(client_id);
                        output_queue.push(0xBF);
                        output_queue.push(0x23);
                        output_queue.push(target_filter1_start_hour);
                        output_queue.push(target_filter1_start_minute);
                        output_queue.push(target_filter1_duration_hour);
                        output_queue.push(target_filter1_duration_minute);
                        output_queue.push(target_filter2_enable ? (target_filter2_start_hour | 0x80) : 0x00);
                        output_queue.push(target_filter2_start_minute);
                        output_queue.push(target_filter2_duration_hour);
                        output_queue.push(target_filter2_duration_minute);
                    }
                    else
                    {
                        output_queue.push(client_id);
                        output_queue.push(0xBF);
                        output_queue.push(0x11);
                        output_queue.push(send_command);
                        output_queue.push(0x00);
                    }

                    rs485_send();
                    send_command = 0x00;
                }
                else if (input_queue[2] == client_id && input_queue[4] == 0x2E)
                {
                    if (last_state_crc != input_queue[input_queue[1]])
                    {
                        decodeSettings();
                    }
                }
                else if (input_queue[2] == client_id && input_queue[4] == 0x28)
                {
                    if (last_state_crc != input_queue[input_queue[1]])
                    {
                        decodeFault();
                    }
                }
                else if (input_queue[2] == 0xFF && input_queue[4] == 0x13)
                { // FF AF 13:Status Update - Packet index offset 5
                    if (last_state_crc != input_queue[input_queue[1]])
                    {
                        decodeState();
                    }
                }
                else if (input_queue[2] == client_id && input_queue[4] == 0x23)
                { // FF AF 23:Filter Cycle Message - Packet index offset 5
                    if (last_state_crc != input_queue[input_queue[1]])
                    {
                        ESP_LOGD(TAG, "Spa/debug/faultlog_request_status: %s", "decoding filter settings");
                        decodeFilterSettings();
                    }
                }
                else
                {
                    // DEBUG for finding meaning
                    // if (input_queue[2] & 0xFE || input_queue[2] == id)
                    // print_msg(input_queue);
                }

                // Clean up queue
                input_queue.clear();
            }
            last_received_time = millis();
        }

        uint8_t BalboaSpa::crc8(CircularBuffer<uint8_t, 100> &data, bool ignore_delimiter)
        {
            unsigned long crc_value;
            int bit_index;
            uint8_t data_length = ignore_delimiter ? data.size() - 2 : data.size();

            crc_value = 0x02;
            for (size_t byte_index = ignore_delimiter; byte_index < data_length; byte_index++)
            {
                crc_value ^= data[byte_index];
                for (bit_index = 0; bit_index < 8; bit_index++)
                {
                    if ((crc_value & 0x80) != 0)
                    {
                        crc_value <<= 1;
                        crc_value ^= 0x7;
                    }
                    else
                    {
                        crc_value <<= 1;
                    }
                }
            }
            return crc_value ^ 0x02;
        }

        // Starts the time to wait before asking for a channel.
        void BalboaSpa::start_register_wait(uint32_t wait)
        {
            register_after_time = millis() + wait;
            register_postpone_limit = register_after_time + ESPHOME_BALBOASPA_REGISTER_POSTPONE_MAX_MS;
        }

        // Waits a bit longer because another client registers. Never shortens the
        // wait, and stops postponing at the limit so a chatty client cannot lock us out.
        void BalboaSpa::postpone_registration()
        {
            uint32_t postponed = millis() + ESPHOME_BALBOASPA_REGISTER_DELAY_MS;
            bool is_later = static_cast<int32_t>(postponed - register_after_time) > 0;
            bool is_allowed = static_cast<int32_t>(register_postpone_limit - postponed) >= 0;
            if (is_later && is_allowed)
            {
                register_after_time = postponed;
            }
        }

        // Handles the channel messages while this client has no channel.
        void BalboaSpa::handle_registration()
        {
            if (input_queue[2] != 0xFE)
            {
                return;
            }

            // Wait a moment after the first channel message: after a power cut the panel
            // registers at the same time, and the spa then hands the same channel to both.
            if (!register_delay_started)
            {
                register_delay_started = true;
                start_register_wait(ESPHOME_BALBOASPA_REGISTER_DELAY_MS);
            }

            switch (input_queue[4])
            {
            case 0x00: // Any new clients?
                if (static_cast<int32_t>(millis() - register_after_time) >= 0)
                {
                    ESP_LOGD(TAG, "Spa/node/id: %s", "Requesting ID");
                    ID_request();
                }
                break;
            case 0x01: // a client asks for a channel
                if (input_queue[6] == CLIENT_CODE_1 && input_queue[7] == CLIENT_CODE_2)
                {
                    // This is our own request: the RS485 hardware echoes what it sends
                    has_tx_echo = true;
                    break;
                }
                postpone_registration(); // stay out of the way of the other client
                break;
            case 0x02: // a channel is assigned
                accept_channel();
                break;
            }
        }

        // Takes the assigned channel when it answers our own request.
        void BalboaSpa::accept_channel()
        {
            uint8_t channel = std::min<uint8_t>(input_queue[5], 0x2F);
            bool is_ours = input_queue[6] == CLIENT_CODE_1 && input_queue[7] == CLIENT_CODE_2;
            if (!is_ours)
            {
                foreign_channel = channel;
                foreign_channel_time = millis();
                postpone_registration();
                ESP_LOGD(TAG, "Spa/node/id: channel %d is for another client", channel);
                return;
            }
            if (channel == foreign_channel && foreign_channel != 0 && millis() - foreign_channel_time < ESPHOME_BALBOASPA_REGISTER_DELAY_MS)
            {
                postpone_registration();
                ESP_LOGW(TAG, "Channel %d was just given to another client, asking again", channel);
                return;
            }

            client_id = use_client_id_override ? client_id_override : channel;
            foreign_answers = 0;
            ID_ack();
            channel_accepted_time = millis();
            ESP_LOGD(TAG, "Spa/node/id: %d", client_id);
        }

        // Gives up the channel when another client answers on it. Our own messages are
        // not received, so every client answer on our channel is somebody
        // else's. Hardware that echoes them is left alone.
        void BalboaSpa::detect_shared_channel()
        {
            bool is_client_answer = input_queue[4] == 0x07 || input_queue[4] == 0x11;
            if (client_id == 0 || use_client_id_override || has_tx_echo || input_queue[2] != client_id || !is_client_answer)
            {
                return;
            }
            // A real collision gives many answers per minute, so forget a few stray ones
            if (millis() - foreign_answers_time >= ESPHOME_BALBOASPA_FOREIGN_ANSWERS_WINDOW_MS)
            {
                foreign_answers = 0;
                foreign_answers_time = millis();
            }
            foreign_answers++;
            if (foreign_answers < ESPHOME_BALBOASPA_MAX_FOREIGN_ANSWERS)
            {
                return;
            }
            ESP_LOGW(TAG, "Another client uses channel %d, registering again", client_id);
            foreign_answers = 0;
            client_id = 0;
            // Every registration takes another channel, so wait longer while collisions repeat
            if (millis() - channel_accepted_time >= ESPHOME_BALBOASPA_CHANNEL_STABLE_MS)
            {
                register_wait = ESPHOME_BALBOASPA_REGISTER_DELAY_MS;
            }
            start_register_wait(register_wait);
            register_wait = std::min<uint32_t>(register_wait * 2, ESPHOME_BALBOASPA_REGISTER_WAIT_MAX_MS);
            send_command = 0x00; // an old toggle must not fire on the new channel
            if (filtersettings_request_status == 1)
            {
                filtersettings_request_status = 0; // the answer was lost with the channel, and this request has no timeout
            }
        }

        void BalboaSpa::ID_request()
        {
            output_queue.push(0xFE);
            output_queue.push(0xBF);
            output_queue.push(0x01);
            output_queue.push(0x02);
            output_queue.push(CLIENT_CODE_1);
            output_queue.push(CLIENT_CODE_2);

            rs485_send();
        }

        void BalboaSpa::ID_ack()
        {
            output_queue.push(client_id);
            output_queue.push(0xBF);
            output_queue.push(0x03);

            rs485_send();
        }

        void BalboaSpa::rs485_send()
        {
            // Add telegram length
            output_queue.unshift(output_queue.size() + 2);

            // Add CRC
            output_queue.push(crc8(output_queue, false));

            // Wrap telegram in SOF/EOF
            output_queue.unshift(0x7E);
            output_queue.push(0x7E);

            for (loop_index = 0; loop_index < output_queue.size(); loop_index++)
            {
                write(output_queue[loop_index]);
            }

            // print_msg(output_queue);

            flush();

            // DEBUG: print_msg(output_queue);
            output_queue.clear();
        }

        void BalboaSpa::print_msg(CircularBuffer<uint8_t, 100> &data)
        {
            std::stringstream debug_stream;
            // for (loop_index = 0; loop_index < (input_queue[1] + 2); loop_index++) {
            for (loop_index = 0; loop_index < data.size(); loop_index++)
            {
                received_byte = data[loop_index];
                if (received_byte < 0x0A)
                    debug_stream << "0";
                debug_stream << std::hex << received_byte;
                debug_stream << " ";
            }
            yield();
        }

        void BalboaSpa::decodeSettings()
        {
            ESP_LOGD(TAG, "Spa/config/status: Got config");
            spaConfig.pump1 = input_queue[5] & 0x03;
            spaConfig.pump2 = (input_queue[5] & 0x0C) >> 2;
            spaConfig.pump3 = (input_queue[5] & 0x30) >> 4;
            spaConfig.pump4 = (input_queue[5] & 0xC0) >> 6;
            spaConfig.pump5 = (input_queue[6] & 0x03);
            spaConfig.pump6 = (input_queue[6] & 0xC0) >> 6;
            spaConfig.light1 = (input_queue[7] & 0x03);
            spaConfig.light2 = (input_queue[7] >> 2) & 0x03;
            spaConfig.circ = ((input_queue[8] & 0x80) != 0);
            spaConfig.blower = ((input_queue[8] & 0x03) != 0);
            spaConfig.mister = ((input_queue[9] & 0x30) != 0);
            spaConfig.aux1 = ((input_queue[9] & 0x01) != 0);
            spaConfig.aux2 = ((input_queue[9] & 0x02) != 0);
            spaConfig.temperature_scale = input_queue[3] & 0x01; // Read temperature scale - 0 -> Farenheit, 1-> Celcius
            spaConfig.clock_mode = (input_queue[3] >> 1) & 0x1;  // Read clock mode - 0 -> 12h, 1-> 24h
            ESP_LOGD(TAG, "Spa/config/pumps1: %d", spaConfig.pump1);
            ESP_LOGD(TAG, "Spa/config/pumps2: %d", spaConfig.pump2);
            ESP_LOGD(TAG, "Spa/config/pumps3: %d", spaConfig.pump3);
            ESP_LOGD(TAG, "Spa/config/pumps4: %d", spaConfig.pump4);
            ESP_LOGD(TAG, "Spa/config/pumps5: %d", spaConfig.pump5);
            ESP_LOGD(TAG, "Spa/config/pumps6: %d", spaConfig.pump6);
            ESP_LOGD(TAG, "Spa/config/light1: %d", spaConfig.light1);
            ESP_LOGD(TAG, "Spa/config/light2: %d", spaConfig.light2);
            ESP_LOGD(TAG, "Spa/config/circ: %d", spaConfig.circ);
            ESP_LOGD(TAG, "Spa/config/blower: %d", spaConfig.blower);
            ESP_LOGD(TAG, "Spa/config/mister: %d", spaConfig.mister);
            ESP_LOGD(TAG, "Spa/config/aux1: %d", spaConfig.aux1);
            ESP_LOGD(TAG, "Spa/config/aux2: %d", spaConfig.aux2);
            ESP_LOGD(TAG, "Spa/config/temperature_scale: %d", spaConfig.temperature_scale);
            ESP_LOGD(TAG, "Spa/config/clock_mode: %d", spaConfig.clock_mode);
            spaConfig.valid = 1;
            config_request_status = 2;
            config_retries = 0;

            if (spa_temp_scale == TEMP_SCALE::UNDEFINED)
            {
                spa_temp_scale = static_cast<TEMP_SCALE>(spaConfig.temperature_scale);
            }
        }

        bool BalboaSpa::accept_current_temp(float temp_c)
        {
            // Spike filter for the current temperature, in Celsius so it does
            // not depend on the ESPHome display scale.
            //
            // Some spas report single out-of-line readings (heater or pump
            // start-up noise). A jump of more than 5 C from the last accepted
            // reading is only accepted once it has held within 0.5 C for 60
            // seconds, e.g. after refilling with cold water. Status packets are
            // only decoded when they change, so in practice that can take until
            // the next clock minute after the 60 seconds are up.
            static const float JUMP_THRESHOLD_C = 5.0f;
            static const float SETTLE_TOLERANCE_C = 0.5f;
            static const uint32_t SETTLE_TIME_MS = 60000;

            if (std::isnan(current_temp_baseline_c) ||
                std::fabs(temp_c - current_temp_baseline_c) <= JUMP_THRESHOLD_C)
            {
                current_temp_baseline_c = temp_c;
                pending_current_temp_c = NAN;
                return true;
            }

            uint32_t now = millis();
            if (std::isnan(pending_current_temp_c) ||
                std::fabs(temp_c - pending_current_temp_c) > SETTLE_TOLERANCE_C)
            {
                ESP_LOGD(TAG, "Spa/temperature/current: jump to %.2f C from %.2f C, waiting for it to settle",
                         temp_c, current_temp_baseline_c);
                pending_current_temp_c = temp_c;
                pending_current_temp_start = now;
                return false;
            }

            if (now - pending_current_temp_start < SETTLE_TIME_MS)
            {
                return false;
            }

            ESP_LOGD(TAG, "Spa/temperature/current: %.2f C held for %u s, accepting as new baseline",
                     temp_c, (unsigned int)(SETTLE_TIME_MS / 1000));
            current_temp_baseline_c = temp_c;
            pending_current_temp_c = NAN;
            return true;
        }

        void BalboaSpa::decodeState()
        {
            // 25:Flag Byte 20 - Set Temperature
            float temp_read = 0.0f;

            if (spa_temp_scale == TEMP_SCALE::C)
            {
                temp_read = input_queue[25] / 2.0f;
            }
            else if (spa_temp_scale == TEMP_SCALE::F)
            {
                temp_read = convert_f_to_c(input_queue[25]);
            }

            if (esphome_temp_scale == TEMP_SCALE::C &&
                temp_read >= ESPHOME_BALBOASPA_MIN_TEMPERATURE_C &&
                temp_read <= ESPHOME_BALBOASPA_MAX_TEMPERATURE_C)
            {
                spaState.target_temp = temp_read;
                ESP_LOGD(TAG, "Spa/temperature/target: %.2f C", temp_read);
            }
            else if (esphome_temp_scale == TEMP_SCALE::F &&
                     temp_read >= ESPHOME_BALBOASPA_MIN_TEMPERATURE_F &&
                     temp_read <= ESPHOME_BALBOASPA_MAX_TEMPERATURE_F)
            {
                spaState.target_temp = convert_c_to_f(temp_read);
                ESP_LOGD(TAG, "Spa/temperature/target: %.2f F", temp_read);
            }
            else
            {
                ESP_LOGW(TAG, "Spa/temperature/target INVALID %u %.2f %d %d",
                         input_queue[25], temp_read, spaConfig.temperature_scale, esphome_temp_scale);
            }

            // 7:Flag Byte 2 - Actual temperature
            if (input_queue[7] != 0xFF)
            {
                if (spa_temp_scale == TEMP_SCALE::C)
                {
                    temp_read = input_queue[7] / 2.0f;
                }
                else if (spa_temp_scale == TEMP_SCALE::F)
                {
                    temp_read = convert_f_to_c(input_queue[7]);
                }

                if (temp_read < 1.0f || temp_read > 80.0f)
                {
                    // Below freezing, near boiling, or the spa scale is still
                    // unknown (temp_read stays 0). Definitely invalid.
                    ESP_LOGW(TAG, "Spa/temperature/current INVALID %u %.2f %d",
                             input_queue[7], temp_read, spaConfig.temperature_scale);
                }
                else if (!accept_current_temp(temp_read))
                {
                    // Sudden jump, held back until it settles
                }
                else if (esphome_temp_scale == TEMP_SCALE::C)
                {
                    spaState.current_temp = temp_read;
                    ESP_LOGD(TAG, "Spa/temperature/current: %.2f C", temp_read);
                }
                else if (esphome_temp_scale == TEMP_SCALE::F)
                {
                    spaState.current_temp = convert_c_to_f(temp_read);
                    ESP_LOGD(TAG, "Spa/temperature/current: %.2f F", temp_read);
                }
                else
                {
                    ESP_LOGW(TAG, "Spa/temperature/current INVALID %u %.2f %d %d",
                             input_queue[7], temp_read, spaConfig.temperature_scale, esphome_temp_scale);
                }
            }

            // 8:Flag Byte 3 Hour & 9:Flag Byte 4 Minute => Time

            target_hour = input_queue[8];
            target_minute = input_queue[9];

            if (target_hour != spaState.hour || target_minute != spaState.minutes)
            {
                // Do not trigger a new state for clock
                // newState = true;
                // ESP_LOGD(TAG, "Spa/time/state %s", s.c_str());
                spaState.hour = target_hour;
                spaState.minutes = target_minute;
            }

            spaState.rest_mode = input_queue[10];

            // 15:Flags Byte 10 / Heat status, Temp Range
            spaState.heat_state = bitRead(input_queue[15], 4);

            double spa_component_state = bitRead(input_queue[15], 2);
            if (spa_component_state != spaState.highrange)
            {
                ESP_LOGD(TAG, "Spa/highrange/state: %.0f", spa_component_state); // LOW
                spaState.highrange = spa_component_state;
            }

            // 16:Flags Byte 11 - Multi-speed jet pumps (2 bits each: 0=OFF, 1=LOW, 2=HIGH)
            spa_component_state = (input_queue[16] & 0x03); // Bits 0-1 for jet1
            if (spa_component_state != spaState.jet1)
            {
                ESP_LOGD(TAG, "Spa/jet_1/state: %.0f", spa_component_state);
                spaState.jet1 = spa_component_state;
            }

            spa_component_state = (input_queue[16] & 0x0C) >> 2; // Bits 2-3 for jet2
            if (spa_component_state != spaState.jet2)
            {
                ESP_LOGD(TAG, "Spa/jet_2/state: %.0f", spa_component_state);
                spaState.jet2 = spa_component_state;
            }

            spa_component_state = (input_queue[16] & 0x30) >> 4; // Bits 4-5 for jet3
            if (spa_component_state != spaState.jet3)
            {
                ESP_LOGD(TAG, "Spa/jet_3/state: %.0f", spa_component_state);
                spaState.jet3 = spa_component_state;
            }

            spa_component_state = (input_queue[16] & 0xC0) >> 6; // Bits 6-7 for jet4
            if (spa_component_state != spaState.jet4)
            {
                ESP_LOGD(TAG, "Spa/jet_4/state: %.0f", spa_component_state);
                spaState.jet4 = spa_component_state;
            }

            // 18:Flags Byte 13
            spa_component_state = bitRead(input_queue[18], 1);
            if (spa_component_state != spaState.circulation)
            {
                ESP_LOGD(TAG, "Spa/circ/state: %.0f", spa_component_state);
                spaState.circulation = spa_component_state;
            }

            spa_component_state = bitRead(input_queue[18], 2);
            if (spa_component_state != spaState.blower)
            {
                ESP_LOGD(TAG, "Spa/blower/state: %.0f", spa_component_state);
                spaState.blower = spa_component_state;
            }

            spa_component_state = input_queue[19] == 0x03;
            // 19:Flags Byte 14
            if (spa_component_state != spaState.light)
            {
                ESP_LOGD(TAG, "Spa/light/state: %.0f", spa_component_state);
                spaState.light = spa_component_state;
            }

            spa_component_state = (input_queue[19] & 0x0C) >> 2; // Check bits 2-3 for light2;
            if (spa_component_state != spaState.light2)
            {
                ESP_LOGD(TAG, "Spa/light2/state: %.0f", spa_component_state);
                spaState.light2 = spa_component_state;
            }

            // 24:Flags Byte 19 - Cleanup Cycle (bits 0-3: 0x0C=ON, 0x04=OFF, 0x00=N/A)
            spa_component_state = ((input_queue[24] & 0x0F) == CLEANUP_CYCLE_ACTIVE_VALUE) ? 1 : 0;
            if (spa_component_state != spaState.cleanup_cycle)
            {
                ESP_LOGD(TAG, "Spa/cleanup_cycle/state: %.0f", spa_component_state);
                spaState.cleanup_cycle = spa_component_state;
            }

            // Parse reminder type from byte 6 of the status update (0x13 message)
            // 0x00=None, 0x04=Clean filter, 0x0A=Check pH, 0x09=Check sanitizer, 0x1E=Fault
            uint8_t reminder_value = input_queue[STATUS_UPDATE_REMINDER_BYTE];
            if (reminder_value != spaState.reminder)
            {
                ESP_LOGD(TAG, "Spa/reminder/state: 0x%02X", reminder_value);
                spaState.reminder = reminder_value;
            }

            // TODO: callback on newState

            last_state_crc = input_queue[input_queue[1]];
        }

        void BalboaSpa::decodeFilterSettings()
        {
            spaFilterSettings.filter1_hour = input_queue[5];
            spaFilterSettings.filter1_minute = input_queue[6];
            spaFilterSettings.filter1_duration_hour = input_queue[7];
            spaFilterSettings.filter1_duration_minute = input_queue[8];
            spaFilterSettings.filter2_enable = bitRead(input_queue[9], 7);                             // check
            spaFilterSettings.filter2_hour = input_queue[9] ^ (spaFilterSettings.filter2_enable << 7); // check
            spaFilterSettings.filter2_minute = input_queue[10];
            spaFilterSettings.filter2_duration_hour = input_queue[11];
            spaFilterSettings.filter2_duration_minute = input_queue[12];

            // Filter 1 time conversion
            static PROGMEM const char *format_string = R"({"start":"%.2i:%.2i","duration":"%.2i:%.2i"} )";
            const auto payload_length = std::snprintf(nullptr, 0, format_string, spaFilterSettings.filter1_hour, spaFilterSettings.filter1_minute, spaFilterSettings.filter1_duration_hour, spaFilterSettings.filter1_duration_minute);

            char filter_payload[payload_length + 1];
            std::memset(filter_payload, 0, payload_length + 1);
            std::snprintf(filter_payload, payload_length + 1, format_string, spaFilterSettings.filter1_hour, spaFilterSettings.filter1_minute, spaFilterSettings.filter1_duration_hour, spaFilterSettings.filter1_duration_minute);
            ESP_LOGD(TAG, "Spa/filter1/state: %s", filter_payload);

            // Filter 2 time conversion
            ESP_LOGD(TAG, "Spa/filter2_enabled/state: %s", spaFilterSettings.filter2_enable == 1 ? STRON : STROFF);
            std::snprintf(filter_payload, payload_length + 1, format_string, spaFilterSettings.filter2_hour, spaFilterSettings.filter2_minute, spaFilterSettings.filter2_duration_hour, spaFilterSettings.filter2_duration_minute);
            ESP_LOGD(TAG, "Spa/filter2/state: %s", filter_payload);

            filtersettings_request_status = 2;
            filtersettings_received_time = millis(); // Restart the periodic refresh window

            // Notify listeners about filter settings update
            for (const auto &listener : this->listeners_)
            {
                listener(&spaState);
            }

            // Notify filter listeners about filter settings update
            for (const auto &filter_listener : this->filter_listeners_)
            {
                filter_listener(&spaFilterSettings);
            }

            // Update CRC state to prevent reprocessing the same message
            last_state_crc = input_queue[input_queue[1]];
        }

        void BalboaSpa::decodeFault()
        {
            spaFaultLog.total_entries = input_queue[5];
            spaFaultLog.current_entry = input_queue[6];
            spaFaultLog.fault_code = input_queue[7];
            switch (spaFaultLog.fault_code)
            { // this is a inelegant way to do it, a lookup table would be better
            case 15:
                spaFaultLog.fault_message = "Sensors are out of sync";
                break;
            case 16:
                spaFaultLog.fault_message = "The water flow is low";
                break;
            case 17:
                spaFaultLog.fault_message = "The water flow has failed";
                break;
            case 18:
                spaFaultLog.fault_message = "The settings have been reset";
                break;
            case 19:
                spaFaultLog.fault_message = "Priming Mode";
                break;
            case 20:
                spaFaultLog.fault_message = "The clock has failed";
                break;
            case 21:
                spaFaultLog.fault_message = "The settings have been reset";
                break;
            case 22:
                spaFaultLog.fault_message = "Program memory failure";
                break;
            case 26:
                spaFaultLog.fault_message = "Sensors are out of sync -- Call for service";
                break;
            case 27:
                spaFaultLog.fault_message = "The heater is dry";
                break;
            case 28:
                spaFaultLog.fault_message = "The heater may be dry";
                break;
            case 29:
                spaFaultLog.fault_message = "The water is too hot";
                break;
            case 30:
                spaFaultLog.fault_message = "The heater is too hot";
                break;
            case 31:
                spaFaultLog.fault_message = "Sensor A Fault";
                break;
            case 32:
                spaFaultLog.fault_message = "Sensor B Fault";
                break;
            case 34:
                spaFaultLog.fault_message = "A pump may be stuck on";
                break;
            case 35:
                spaFaultLog.fault_message = "Hot fault";
                break;
            case 36:
                spaFaultLog.fault_message = "The GFCI test failed";
                break;
            case 37:
                spaFaultLog.fault_message = "Standby Mode (Hold Mode)";
                break;
            default:
                spaFaultLog.fault_message = "Unknown error";
                break;
            }
            spaFaultLog.days_ago = input_queue[8];
            spaFaultLog.hour = input_queue[9];
            spaFaultLog.minutes = input_queue[10];
            ESP_LOGD(TAG, "Spa/fault/Entries: %d", spaFaultLog.total_entries);
            ESP_LOGD(TAG, "Spa/fault/Entry: %d", spaFaultLog.current_entry);
            ESP_LOGD(TAG, "Spa/fault/Code: %d", spaFaultLog.fault_code);
            ESP_LOGD(TAG, "Spa/fault/Message: %s", spaFaultLog.fault_message.c_str());
            ESP_LOGD(TAG, "Spa/fault/DaysAgo: %d", spaFaultLog.days_ago);
            ESP_LOGD(TAG, "Spa/fault/Hours: %d", spaFaultLog.hour);
            ESP_LOGD(TAG, "Spa/fault/Minutes: %d", spaFaultLog.minutes);
            faultlog_request_status = 2;
            faultlog_retries = 0;
            // ESP_LOGD(TAG, "Spa/debug/faultlog_request_status: have the faultlog, #2");

            // Notify fault log listeners
            for (const auto &listener : this->fault_log_listeners_)
            {
                listener(&spaFaultLog);
            }

            // Update CRC state to prevent reprocessing the same message
            last_state_crc = input_queue[input_queue[1]];
        }

        bool BalboaSpa::is_communicating()
        {
            return client_id != 0;
        }

        void BalboaSpa::set_spa_temp_scale(TEMP_SCALE scale)
        {
            spa_temp_scale = scale;
        }

        void BalboaSpa::set_esphome_temp_scale(TEMP_SCALE scale)
        {
            esphome_temp_scale = scale;
        }

        void BalboaSpa::set_client_id(uint8_t id)
        {
            if (id >= 1 && id <= 0x2F)
            {
                client_id_override = id;
                use_client_id_override = true;
                ESP_LOGD(TAG, "Client ID override set to %d", id);
            }
            else
            {
                ESP_LOGW(TAG, "Invalid client ID override %d, must be between 1 and 47", id);
            }
        }

        float BalboaSpa::convert_c_to_f(float c)
        {
            return (c * 9.0 / 5.0) + 32.0;
        }

        float BalboaSpa::convert_f_to_c(float f)
        {
            return (f - 32.0) * 5.0 / 9.0;
        }
    } // namespace balboa_spa
} // namespace esphome
