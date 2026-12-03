// -----------------------------------------------------------------------------
// V9261F based power monitor
// Copyright (C) 2017-2019 by Xose Pérez <xose dot perez at gmail dot com>
// -----------------------------------------------------------------------------

#if SENSOR_SUPPORT && V9261F_SUPPORT

#pragma once

#include "BaseEmonSensor.h"
#include "../libs/fs_math.h"
#include "../system_time.h"

#include <cmath>

class V9261FSensor : public BaseEmonSensor {
    private:
        static constexpr uint8_t HeadByte = 0xfe;
        static constexpr uint8_t ReadResponse = 0x11; // Read reply from register bank 1
        static constexpr uint8_t StatusWords = 1;
        static constexpr uint8_t MeasurementWords = 4;
        static constexpr size_t HeaderSize = 3;
        static constexpr size_t WordSize = 4;

        using Data = std::array<uint8_t, MeasurementWords * WordSize>;
        using Buffer = std::array<uint8_t, HeaderSize + MeasurementWords * WordSize + 1>;

    protected:
        using TimeSource = espurna::time::CoreClock;
        static constexpr auto SyncInterval = TimeSource::duration { V9261F_SYNC_INTERVAL };
        // Longest gap between valid frames that still counts as continuous data.
        static constexpr auto FreshInterval = TimeSource::duration { 12000 };

    public:

        // ---------------------------------------------------------------------
        // Public
        // ---------------------------------------------------------------------

        static constexpr Magnitude Magnitudes[] {
            MAGNITUDE_CURRENT,
            MAGNITUDE_VOLTAGE,
            MAGNITUDE_POWER_ACTIVE,
            MAGNITUDE_POWER_REACTIVE,
            MAGNITUDE_POWER_APPARENT,
            MAGNITUDE_POWER_FACTOR,
            MAGNITUDE_ENERGY
        };

        V9261FSensor() :
            BaseEmonSensor(Magnitudes)
        {}

        void setPort(Stream* port) {
            _serial = port;
            _dirty = true;
        }

        // ---------------------------------------------------------------------
        // Sensor API
        // ---------------------------------------------------------------------

        unsigned char id() const override {
            return SENSOR_V9261F_ID;
        }

        unsigned char count() const override {
            return std::size(Magnitudes);
        }

        // Initialization method, must be idempotent
        void begin() override {
            if (!_dirty) return;
            _size = 0;
            _reading = false;
            _energy_remainder = 0.0;
            _ready = true;
            _dirty = false;
        }

        // Descriptive name of the sensor
        String description() const override {
            STRING_VIEW_INLINE(Name, "V9261F");
            return Name.toString();
        }

        // Loop-like method, call it in your main loop
        void tick() override {
            _read_some();
        }

        // Report a timeout instead of repeating the last values once the meter goes quiet.
        void pre() override {
            _error = _fresh(TimeSource::now())
                ? SENSOR_ERROR_OK
                : SENSOR_ERROR_TIMEOUT;
        }

        // Type for slot # index
        unsigned char type(unsigned char index) const override {
            if (index < std::size(Magnitudes)) {
                return Magnitudes[index].type;
            }

            return MAGNITUDE_NONE;
        }

        // Current value for slot # index
        double value(unsigned char index) override {
            if (index == 0) return _current;
            if (index == 1) return _voltage;
            if (index == 2) return _active;
            if (index == 3) return _reactive;
            if (index == 4) return _apparent;
            if (index == 5) return _factor;
            if (index == 6) return _energy[0].asDouble();
            return 0;
        }

        double defaultRatio(unsigned char index) const override {
            switch (index) {
            case 0:
                return V9261F_CURRENT_FACTOR;
            case 1:
                return V9261F_VOLTAGE_FACTOR;
            case 2:
                return V9261F_POWER_ACTIVE_FACTOR;
            }

            return BaseEmonSensor::DefaultRatio;
        }

        void setRatio(unsigned char index, double value) override {
            if (value > 0.0) {
                switch (index) {
                case 0:
                    _current_ratio = value;
                    break;
                case 1:
                    _voltage_ratio = value;
                    break;
                case 2:
                    _power_active_ratio = value;
                    break;
                }
            }
        }

        double getRatio(unsigned char index) const override {
            switch (index) {
            case 0:
                return _current_ratio;
            case 1:
                return _voltage_ratio;
            case 2:
                return _power_active_ratio;
            }

            return BaseEmonSensor::getRatio(index);
        }

        // Readings are raw counts divided by the ratio, so a higher expected value needs a lower ratio.
        double ratioFromValue(unsigned char index, double value, double expected) const override {
            if ((value > 0.0) && (expected > 0.0)) {
                return getRatio(index) * (value / expected);
            }

            return getRatio(index);
        }

    protected:

        // ---------------------------------------------------------------------
        // Protected
        // ---------------------------------------------------------------------

        // Listen to the display controller's exchange without transmitting.
        void _read_some() {
            if (!_serial) {
                return;
            }

            const auto now = TimeSource::now();
            if (_size && ((now - _last_byte) > SyncInterval)) {
                _size = 0;
            }

            // Limit this tick to the queued bytes and count only successful reads.
            for (auto remaining = _serial->available(); remaining > 0; --remaining) {
                const auto byte = _serial->read();
                if (byte < 0) {
                    break;
                }

                _last_byte = now;
                // _process() always leaves room for the next byte.
                _buffer[_size++] = static_cast<uint8_t>(byte);
                _process();
            }
        }

        void _process() {
            while (_size) {
                const auto begin = _buffer.data();
                const auto end = begin + _size;
                const bool header_matches = (_buffer[0] == HeadByte)
                    && (_size < 2 || _buffer[1] == ReadResponse)
                    && (_size < HeaderSize || _buffer[2] == StatusWords || _buffer[2] == MeasurementWords);

                if (header_matches) {
                    if (_size < HeaderSize) {
                        return;
                    }

                    const auto words = _buffer[2];
                    const auto checksum = begin + HeaderSize + words * WordSize;
                    if (end <= checksum) {
                        return;
                    }

                    if (*checksum == _checksum(begin, checksum)) {
                        if (words == MeasurementWords) {
                            // The display requests four registers starting at 0x0119.
                            Data data;
                            std::copy(begin + HeaderSize, checksum, data.begin());
                            _decode(data);
                        }

                        _discard_prefix(checksum + 1);
                        continue;
                    }
                }

                // Only look inside a candidate after its header or checksum fails.
                _discard_prefix(std::find(begin + 1, end, HeadByte));
            }
        }

        void _discard_prefix(const uint8_t* first) {
            const uint8_t* end = _buffer.data() + _size;
            std::copy(first, end, _buffer.data());
            _size = end - first;
        }

        static int32_t _read_word(const uint8_t* data) {
            const uint32_t word = uint32_t{data[0]}
                | (uint32_t{data[1]} << 8)
                | (uint32_t{data[2]} << 16)
                | (uint32_t{data[3]} << 24);

            // Convert the meter's two's-complement word without signed shifts.
            if (word & 0x80000000u) {
                return -1 - static_cast<int32_t>(~word);
            }

            return static_cast<int32_t>(word);
        }

        void _decode(const Data& data) {
            const auto now = TimeSource::now();
            const auto previous_active = _active;
            const bool integrate = _fresh(now);

            _active = _read_word(data.data()) / _power_active_ratio;    // 0x0119
            // 0x011a is reactive power; its calibration is unknown.
            _voltage = _read_word(data.data() + 8) / _voltage_ratio;      // 0x011b
            _current = _read_word(data.data() + 12) / _current_ratio;     // 0x011c

            // note: discard negative values
            _active = std::max(_active, 0.0);
            _voltage = std::max(_voltage, 0.0);
            _current = std::max(_current, 0.0);

            _apparent = _voltage * _current;
            _factor = ((_voltage > 0) && (_current > 0))
                ? (100 * _active / _voltage / _current)
                : 100;
            if (_factor > 100) {
                _factor = 100;
            }

            if (_apparent > _active) {
                _reactive = fs_sqrt(_apparent * _apparent - _active * _active);
            } else {
                _reactive = 0;
            }

            // The previous power held until this frame. Keep sub-second and sub-watt
            // contributions in the remainder; skip intervals after the meter went quiet.
            if (integrate) {
                const auto elapsed = (now - _last_reading).count();
                _energy_remainder += previous_active * static_cast<double>(elapsed) / 1000.0;

                const auto whole = std::floor(_energy_remainder);
                if (whole >= 1.0) {
                    using namespace espurna::sensor;
                    _energy[0] += WattSeconds(static_cast<WattSeconds::Type>(whole));
                    _energy_remainder -= whole;
                }
            } else {
                _energy_remainder = 0.0;
            }

            _reading = true;
            _last_reading = now;
        }

        bool _fresh(TimeSource::time_point now) const {
            return _reading && ((now - _last_reading) <= FreshInterval);
        }

        static uint8_t _checksum(const uint8_t* begin, const uint8_t* end) {
            uint8_t out = 0;
            for (auto it = begin; it != end; ++it) {
                out += (*it);
            }
            out = ~out + 0x33;
            return out;
        }

        // ---------------------------------------------------------------------


        double _active { 0 };
        double _reactive { 0 };
        double _apparent { 0 };

        double _voltage { 0 };
        double _current { 0 };

        double _factor { 0 };
        double _energy_remainder { 0 };    // Watt-seconds not yet added to _energy

        bool _reading { false };
        TimeSource::time_point _last_reading;
        TimeSource::time_point _last_byte;
        Buffer _buffer;
        size_t _size { 0 };

        Stream* _serial { nullptr };
};

#ifndef __cpp_inline_variables
constexpr BaseSensor::Magnitude V9261FSensor::Magnitudes[];
#endif

#endif // SENSOR_SUPPORT && V9261F_SUPPORT
