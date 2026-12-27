#ifndef RS485_BUS_H
#define RS485_BUS_H

#include <Arduino.h>
#include <ModbusMaster.h>

/** Un solo MAX485 / Serial2 para varios esclavos Modbus (pH y EC). */
class Rs485Bus {
public:
    Rs485Bus(uint8_t rxPin, uint8_t txPin, uint8_t deRePin, uint32_t baud);

    void begin();
    uint8_t readHoldingRegisters(uint8_t slaveAddr, uint16_t startReg, uint16_t count);
    uint8_t readInputRegisters(uint8_t slaveAddr, uint16_t startReg, uint16_t count);
    uint16_t getResponseBuffer(uint8_t index) const;
    uint8_t lastError() const { return lastError_; }
    void scanHoldingRegisters(uint8_t firstAddr, uint8_t lastAddr, uint16_t startReg, uint16_t count);

private:
    static void preTransmissionStatic();
    static void postTransmissionStatic();
    void selectSlave(uint8_t slaveAddr);

    uint8_t rxPin_;
    uint8_t txPin_;
    uint8_t deRePin_;
    uint32_t baud_;
    uint8_t lastError_;
    ModbusMaster modbus_;

    static Rs485Bus* activeInstance_;
};

#endif
