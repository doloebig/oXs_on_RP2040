// Doro: driver for TI INA226 / INA260 / INA228 / INA238 current monitors (see ina2xx.h)
#include "ina2xx.h"
#include "pico/stdlib.h"
#include "hardware/i2c.h"
#include "stdio.h"
#include <math.h>
#include "tools.h"
#include "param.h"

extern CONFIG config;

#define INA_I2C_TIMEOUT_US 1500
#define TI_MANUFACTURER_ID 0x5449   // "TI"

// family 1 (INA226, INA260)
#define F1_CONFIG     0x00
#define F1_SHUNT      0x01   // INA226: shunt voltage 2.5 uV/LSB ; INA260: current 1.25 mA/LSB
#define F1_BUS        0x02   // 1.25 mV/LSB
#define F1_MANUF_ID   0xFE
#define F1_DIE_ID     0xFF   // INA226 = 0x2260 , INA260 = 0x2270
// family 2 (INA228, INA238)
#define F2_CONFIG     0x00
#define F2_ADC_CONFIG 0x01
#define F2_VSHUNT     0x04   // INA228: 24 bit reg, 20 bit value, 312.5 nV/LSB ; INA238: 16 bit, 5 uV/LSB (ADCRANGE = 0)
#define F2_VBUS       0x05   // INA228: 24 bit reg, 20 bit value, 195.3125 uV/LSB ; INA238: 16 bit, 3.125 mV/LSB
#define F2_MANUF_ID   0x3E
#define F2_DEVICE_ID  0x3F   // bits 15-4 = 0x228 or 0x238

static bool inaRead(uint8_t addr, uint8_t reg, uint8_t *buf, uint8_t len){
    if (i2c_write_timeout_us(i2c1, addr, &reg, 1, true, INA_I2C_TIMEOUT_US) != 1) return false;
    return i2c_read_timeout_us(i2c1, addr, buf, len, false, INA_I2C_TIMEOUT_US) == len;
}
static bool inaRead16(uint8_t addr, uint8_t reg, uint16_t &value){
    uint8_t b[2];
    if (!inaRead(addr, reg, b, 2)) return false;
    value = ((uint16_t) b[0] << 8) | b[1];
    return true;
}
static bool inaRead24(uint8_t addr, uint8_t reg, uint32_t &value){
    uint8_t b[3];
    if (!inaRead(addr, reg, b, 3)) return false;
    value = ((uint32_t) b[0] << 16) | ((uint32_t) b[1] << 8) | b[2];
    return true;
}
static bool inaWrite16(uint8_t addr, uint8_t reg, uint16_t value){
    uint8_t b[3] = { reg, (uint8_t) (value >> 8), (uint8_t) (value & 0xFF) };
    return i2c_write_timeout_us(i2c1, addr, b, 3, false, INA_I2C_TIMEOUT_US) == 3;
}

INA2XX::INA2XX() {}

uint8_t INA2XX::identify(uint8_t addr){
    uint16_t manuf, id;
    if (inaRead16(addr, F1_MANUF_ID, manuf) && manuf == TI_MANUFACTURER_ID && inaRead16(addr, F1_DIE_ID, id)) {
        if (id == 0x2260) return INA226_ID;
        if (id == 0x2270) return INA260_ID;
    }
    if (inaRead16(addr, F2_MANUF_ID, manuf) && manuf == TI_MANUFACTURER_ID && inaRead16(addr, F2_DEVICE_ID, id)) {
        if ((id >> 4) == 0x228) return INA228_ID;
        if ((id >> 4) == 0x238) return INA238_ID;
    }
    return INA_NONE;
}

const char * INA2XX::name(){ return typeName(type); }

const char * INA2XX::typeName(uint8_t t){
    switch (t) {
        case INA226_ID: return "INA226";
        case INA260_ID: return "INA260";
        case INA228_ID: return "INA228";
        case INA238_ID: return "INA238";
    }
    return "none";
}

bool INA2XX::readBusMilliVolt(uint8_t addr, uint8_t t, float &mVolt){
    if (t == INA226_ID || t == INA260_ID) { uint16_t r; if (!inaRead16(addr, F1_BUS, r)) return false; mVolt = r * 1.25f; return true; }
    if (t == INA228_ID) { uint32_t r; if (!inaRead24(addr, F2_VBUS, r)) return false; mVolt = (r >> 4) * 0.1953125f; return true; }
    if (t == INA238_ID) { uint16_t r; if (!inaRead16(addr, F2_VBUS, r)) return false; mVolt = ((int16_t) r) * 3.125f; return true; }
    return false;
}

bool INA2XX::readShuntMicroVolt(uint8_t addr, uint8_t t, float &uVolt){
    if (t == INA226_ID) { uint16_t r; if (!inaRead16(addr, F1_SHUNT, r)) return false; uVolt = ((int16_t) r) * 2.5f; return true; }
    if (t == INA228_ID) { uint32_t r; if (!inaRead24(addr, F2_VSHUNT, r)) return false; uVolt = (((int32_t) (r << 8)) >> 12) * 0.3125f; return true; }
    if (t == INA238_ID) { uint16_t r; if (!inaRead16(addr, F2_VSHUNT, r)) return false; uVolt = ((int16_t) r) * 5.0f; return true; }
    return false;
}

bool INA2XX::readCurrentMilliAmp260(uint8_t addr, float &mAmp){
    uint16_t r; if (!inaRead16(addr, F1_SHUNT, r)) return false; mAmp = ((int16_t) r) * 1.25f; return true;
}

void INA2XX::begin(){
    installed = false;
    if (config.pinScl == 255 || config.pinSda == 255) return;
    for (uint8_t addr = 0x40; addr <= 0x4F; addr++) {
        uint8_t dummy;
        if (i2c_read_timeout_us(i2c1, addr, &dummy, 1, false, INA_I2C_TIMEOUT_US) < 0) continue;  // nothing at this address
        uint8_t t = identify(addr);
        if (t == INA_NONE) continue;    // e.g. an ADS1115 at 0x48...0x4B
        type = t;
        address = addr;
        break;
    }
    if (type == INA_NONE) return;
    bool ok;
    if (type == INA226_ID || type == INA260_ID) {
        // keep the reserved bits 15-12, average 16 samples, 1.1 ms per conversion, continuous shunt + bus
        uint16_t cfg = 0;
        ok = inaRead16(address, F1_CONFIG, cfg) && inaWrite16(address, F1_CONFIG, (cfg & 0xF000) | 0x0527);
    } else {
        // continuous bus + shunt + temp, 1052 us per conversion, average 16 samples ; ADCRANGE = 0 (+-163.84 mV)
        ok = inaWrite16(address, F2_CONFIG, 0x0000) && inaWrite16(address, F2_ADC_CONFIG, 0xFB6A);
    }
    if (!ok) {
        printf("error: %s at 0x%02X could not be configured\n", name(), address);
        return;
    }
    if (type != INA260_ID && config.inaShunt == 0) {
        printf("Warning: %s detected, but INASHUNT is not set: only the voltage is measured\n", name());
    }
    installed = true;
    prevReadUs = microsRp();
    prevCapacityMs = millisRp();
}

void INA2XX::readSensor(){
    if (!installed) return;
    uint32_t now = microsRp();
    if ((now - prevReadUs) < INA_READ_INTERVAL_US) return;
    prevReadUs = now;
    float mVolt = 0, mAmp = 0;
    bool currentOk = true;
    if (type == INA226_ID || type == INA260_ID) {
        uint16_t rawBus, rawShunt;
        if (!inaRead16(address, F1_BUS, rawBus) || !inaRead16(address, F1_SHUNT, rawShunt)) return;
        mVolt = rawBus * 1.25f;
        if (type == INA260_ID) {
            mAmp = ((int16_t) rawShunt) * 1.25f;
        } else if (config.inaShunt != 0) {
            mAmp = ((int16_t) rawShunt) * 2500.0f / (float) config.inaShunt;      // 2.5 uV/LSB , shunt in uOhm
        } else currentOk = false;
    } else if (type == INA228_ID) {
        uint32_t rawBus, rawShunt;
        if (!inaRead24(address, F2_VBUS, rawBus) || !inaRead24(address, F2_VSHUNT, rawShunt)) return;
        mVolt = (rawBus >> 4) * 0.1953125f;
        int32_t shunt = ((int32_t) (rawShunt << 8)) >> 12;                       // sign extend the 20 bit value
        if (config.inaShunt != 0) mAmp = shunt * 312.5f / (float) config.inaShunt; // 312.5 nV/LSB
        else currentOk = false;
    } else {   // INA238
        uint16_t rawBus, rawShunt;
        if (!inaRead16(address, F2_VBUS, rawBus) || !inaRead16(address, F2_VSHUNT, rawShunt)) return;
        mVolt = ((int16_t) rawBus) * 3.125f;
        if (config.inaShunt != 0) mAmp = ((int16_t) rawShunt) * 5000.0f / (float) config.inaShunt; // 5 uV/LSB
        else currentOk = false;
    }
    if (config.pinVolt[0] == 255) sent2Core0(MVOLT, (int32_t) mVolt);
    if (currentOk && config.pinVolt[1] == 255) {
        mAmp = fabsf(mAmp);                       // the sign depends only on the direction of the wiring
        uint32_t nowMs = millisRp();
        consumedMah += mAmp * (nowMs - prevCapacityMs) / 3600000.0f;
        prevCapacityMs = nowMs;
        sent2Core0(CURRENT, (int32_t) mAmp);
        sent2Core0(CAPACITY, (int32_t) consumedMah);
    }
}
