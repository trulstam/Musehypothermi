#pragma once
#include <stdint.h>
class EEPROMStub {
 public:
    uint8_t read(int) { return 0; }
    void write(int, uint8_t) {}
};
extern EEPROMStub EEPROM;
