#include "Arduino.h"
#include "EEPROM.h"
SerialStub Serial;
EEPROMStub EEPROM;
void pinMode(uint8_t, uint8_t) {}
void digitalWrite(uint8_t, uint8_t) {}
int analogRead(uint8_t) { return 8192; }
void analogReadResolution(int) {}
void analogReference(int) {}
uint32_t millis() { return 0; }
void SerialStub::begin(unsigned long) {}
int SerialStub::available() { return 0; }
int SerialStub::read() { return -1; }
size_t SerialStub::write(const char *, size_t n) { return n; }
size_t SerialStub::write(char) { return 1; }
void setup();
void loop();
int main() { setup(); return 0; }
