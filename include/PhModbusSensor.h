#ifndef PH_MODBUS_SENSOR_H
#define PH_MODBUS_SENSOR_H

#include <Arduino.h>
#include "Rs485Bus.h"

class PhModbusSensor {
public:
    PhModbusSensor(Rs485Bus& bus,
                   uint8_t slaveAddr,
                   uint16_t holdingReg,
                   float scale);

    void begin();
    float readPH();
    void runDiscoveryScan();
    float lastValidPH() const { return lastValidPh_; }
    uint16_t lastRawPh() const { return lastRawPh_; }
    uint16_t lastReg0Raw() const { return lastReg0Raw_; }
    uint16_t lastReg1Raw() const { return lastReg1Raw_; }
    float lastTempC() const { return lastTempC_; }
    uint8_t lastError() const { return lastError_; }

private:
    Rs485Bus& bus_;
    uint8_t slaveAddr_;
    uint16_t holdingReg_;
    float scale_;

    float lastValidPh_;
    float lastTempC_;
    uint16_t lastRawPh_;
    uint16_t lastReg0Raw_;
    uint16_t lastReg1Raw_;
    uint8_t lastError_;
};

#endif
