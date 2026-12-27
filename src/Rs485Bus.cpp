#include "Rs485Bus.h"

Rs485Bus* Rs485Bus::activeInstance_ = nullptr;

Rs485Bus::Rs485Bus(uint8_t rxPin, uint8_t txPin, uint8_t deRePin, uint32_t baud)
    : rxPin_(rxPin),
      txPin_(txPin),
      deRePin_(deRePin),
      baud_(baud),
      lastError_(0) {}

void Rs485Bus::preTransmissionStatic() {
    if (activeInstance_ != nullptr) {
        digitalWrite(activeInstance_->deRePin_, HIGH);
        delayMicroseconds(50);
    }
}

void Rs485Bus::postTransmissionStatic() {
    if (activeInstance_ != nullptr) {
        Serial2.flush();
        delayMicroseconds(50);
        digitalWrite(activeInstance_->deRePin_, LOW);
    }
}

void Rs485Bus::selectSlave(uint8_t slaveAddr) {
    modbus_.begin(slaveAddr, Serial2);
    modbus_.preTransmission(preTransmissionStatic);
    modbus_.postTransmission(postTransmissionStatic);
}

void Rs485Bus::begin() {
    activeInstance_ = this;

    pinMode(deRePin_, OUTPUT);
    digitalWrite(deRePin_, LOW);

    Serial2.begin(baud_, SERIAL_8N1, rxPin_, txPin_);
    delay(50);
    selectSlave(1);
}

uint8_t Rs485Bus::readHoldingRegisters(uint8_t slaveAddr, uint16_t startReg, uint16_t count) {
    selectSlave(slaveAddr);
    lastError_ = modbus_.readHoldingRegisters(startReg, count);
    return lastError_;
}

uint8_t Rs485Bus::readInputRegisters(uint8_t slaveAddr, uint16_t startReg, uint16_t count) {
    selectSlave(slaveAddr);
    lastError_ = modbus_.readInputRegisters(startReg, count);
    return lastError_;
}

uint16_t Rs485Bus::getResponseBuffer(uint8_t index) const {
    return const_cast<ModbusMaster&>(modbus_).getResponseBuffer(index);
}

void Rs485Bus::scanHoldingRegisters(uint8_t firstAddr, uint8_t lastAddr, uint16_t startReg, uint16_t count) {
    Serial.println("[MODBUS SCAN] inicio");
    Serial.printf("[MODBUS SCAN] holding 0x%04X x%u addrs %u..%u\n",
                  startReg,
                  static_cast<unsigned>(count),
                  static_cast<unsigned>(firstAddr),
                  static_cast<unsigned>(lastAddr));

    uint8_t found = 0;
    for (uint8_t addr = firstAddr; addr <= lastAddr; ++addr) {
        const uint8_t result = readHoldingRegisters(addr, startReg, count);
        if (result == 0) {
            ++found;
            Serial.printf("[MODBUS SCAN] addr=%u OK", static_cast<unsigned>(addr));
            for (uint16_t i = 0; i < count; ++i) {
                Serial.printf(" reg%u=%u",
                              static_cast<unsigned>(i),
                              static_cast<unsigned>(getResponseBuffer(static_cast<uint8_t>(i))));
            }
            Serial.println();
        } else {
            Serial.printf("[MODBUS SCAN] addr=%u err=0x%02X\n",
                          static_cast<unsigned>(addr),
                          result);
        }
        delay(80);
    }

    Serial.printf("[MODBUS SCAN] esclavos OK: %u\n", static_cast<unsigned>(found));
}
