#pragma once
// Doro: driver for TI current/power monitors on the I2C bus
//   family 1 (16 bit, bus up to 36 V): INA226 (external shunt), INA260 (internal 2 mOhm shunt)
//   family 2 (bus up to 85 V)        : INA228 (20 bit), INA238 (16 bit), both with external shunt
// The chip is detected automatically at startup (address 0x40...0x4F).
// It provides MVOLT (bus voltage), CURRENT and CAPACITY (consumed mAh), like the analog inputs V1/V2.
// MVOLT is only sent when V1 is not used, CURRENT/CAPACITY only when V2 is not used.
// The shunt value of INA226/228/238 is set with the command INASHUNT (in mOhm).

#include "stdint.h"

#define INA_NONE   0
#define INA226_ID  1
#define INA260_ID  2
#define INA228_ID  3
#define INA238_ID  4

#define INA_READ_INTERVAL_US 50000   // read every 50 ms (the chip averages internally)

class INA2XX {
public:
    INA2XX();
    void begin();
    void readSensor();
    bool installed = false;
    uint8_t type = INA_NONE;
    uint8_t address = 0;
    const char * name();
    static uint8_t identify(uint8_t addr);   // returns INA_NONE or the chip type (used by I2CSCAN too)
    static const char * typeName(uint8_t t);
    static bool readBusMilliVolt(uint8_t addr, uint8_t t, float &mVolt);          // for I2CSCAN
    static bool readShuntMicroVolt(uint8_t addr, uint8_t t, float &uVolt);         // INA226/228/238, for I2CSCAN
    static bool readCurrentMilliAmp260(uint8_t addr, float &mAmp);                 // INA260 only, for I2CSCAN
private:
    uint32_t prevReadUs = 0;
    uint32_t prevCapacityMs = 0;
    float consumedMah = 0;
};
