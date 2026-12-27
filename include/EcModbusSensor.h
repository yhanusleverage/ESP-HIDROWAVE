#ifndef EC_MODBUS_SENSOR_H
#define EC_MODBUS_SENSOR_H

#include <Arduino.h>
#include "Rs485Bus.h"

class EcModbusSensor {
public:
    EcModbusSensor(Rs485Bus& bus,
                   uint8_t slaveAddr,
                   uint16_t holdingReg,
                   float scale);

    void begin();
    void tick();
    bool consumeWindowReady();
    void updateLiquidTemperatureC(float tempC);
    float readEC();
    float ecMeanMicrosiemensPerCm() const { return lastValidEc_; }
    float lastPinVolts() const { return 0.0f; }
    float lastValidEC() const { return lastValidEc_; }
    uint16_t lastRawEc() const { return lastRawEc_; }
    uint16_t lastReg0Raw() const { return lastReg0Raw_; }
    uint16_t lastReg1Raw() const { return lastReg1Raw_; }
    float lastCalEc() const {
        return static_cast<float>(lastReg0Raw_) / scale_;
    }
    float lastTempC() const { return lastTempC_; }
    uint8_t lastError() const { return lastError_; }

    bool calibrate(float standardEc_uScm, float measuredEc_uScm);
    bool calibrateWithSolution1413();
    void setCalibrationFactor(float factor);
    void setFullScaleVolts(float volts);
    float calibrationFactor() const { return 1.0f; }
    float fullScaleVolts() const { return 0.0f; }

private:
    Rs485Bus& bus_;
    uint8_t slaveAddr_;
    uint16_t holdingReg_;
    float scale_;

    unsigned long nextWindowMs_;
    bool pendingWindow_;

    float lastValidEc_;
    float lastTempC_;
    uint16_t lastRawEc_;
    uint16_t lastReg0Raw_;
    uint16_t lastReg1Raw_;
    uint8_t lastError_;
};

#endif
