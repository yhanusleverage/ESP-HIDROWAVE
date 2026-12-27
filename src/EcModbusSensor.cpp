#include "EcModbusSensor.h"
#include "Config.h"

EcModbusSensor::EcModbusSensor(Rs485Bus& bus,
                               uint8_t slaveAddr,
                               uint16_t holdingReg,
                               float scale)
    : bus_(bus),
      slaveAddr_(slaveAddr),
      holdingReg_(holdingReg),
      scale_(scale),
      nextWindowMs_(0),
      pendingWindow_(false),
      lastValidEc_(NAN),
      lastTempC_(NAN),
      lastRawEc_(0),
      lastReg0Raw_(0),
      lastReg1Raw_(0),
      lastError_(0) {}

void EcModbusSensor::begin() {
    lastError_ = 0;
    pendingWindow_ = false;
    nextWindowMs_ = millis() + EC_BATCH_PERIOD_MS;
}

void EcModbusSensor::tick() {
    const unsigned long now = millis();
    if (now >= nextWindowMs_) {
        pendingWindow_ = true;
        nextWindowMs_ = now + EC_BATCH_PERIOD_MS;
    }
}

bool EcModbusSensor::consumeWindowReady() {
    if (!pendingWindow_) {
        return false;
    }
    pendingWindow_ = false;
    return true;
}

void EcModbusSensor::updateLiquidTemperatureC(float tempC) {
    (void)tempC;
}

float EcModbusSensor::readEC() {
    const uint8_t result = bus_.readHoldingRegisters(slaveAddr_, EC_MODBUS_CAL_REG, 2);
    lastError_ = result;

    if (result != 0) {
        Serial.printf("[EC Modbus] err=0x%02X addr=%u\n",
                      result,
                      static_cast<unsigned>(slaveAddr_));
        return NAN;
    }

    lastReg0Raw_ = bus_.getResponseBuffer(0);
    lastReg1Raw_ = bus_.getResponseBuffer(1);
    lastRawEc_ = lastReg1Raw_;
    lastTempC_ = NAN;
    const float ec = static_cast<float>(lastRawEc_) / scale_;

    Serial.printf("[EC Modbus] reg0=%u cal=%.1f reg1=%u ec_raw=%u /10=%.1f err=0x00\n",
                  lastReg0Raw_,
                  lastCalEc(),
                  lastReg1Raw_,
                  lastRawEc_,
                  ec);

    if (ec < MIN_EC || ec > MAX_EC) {
        Serial.printf("[EC Modbus] fuera de rango: ec=%.1f\n", ec);
        return NAN;
    }

    lastValidEc_ = ec;
    return ec;
}

bool EcModbusSensor::calibrate(float standardEc_uScm, float measuredEc_uScm) {
    (void)standardEc_uScm;
    (void)measuredEc_uScm;
    Serial.println("[EC] Modbus: calibrar en el transmisor, no en el ESP32.");
    return false;
}

bool EcModbusSensor::calibrateWithSolution1413() {
    Serial.println("[EC] Modbus: calibrar 1413 uS/cm en el transmisor.");
    return false;
}

void EcModbusSensor::setCalibrationFactor(float factor) {
    (void)factor;
    Serial.println("[EC] Modbus: no usa factor K analogico.");
}

void EcModbusSensor::setFullScaleVolts(float volts) {
    (void)volts;
}
