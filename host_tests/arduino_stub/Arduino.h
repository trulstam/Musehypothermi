#pragma once
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <stdio.h>
#define A1 15
#define A2 16
#define A3 17
#define A4 18
#define A5 19
#define D6 6
#define OUTPUT 1
#define LOW 0
#define HIGH 1
#define AR_EXTERNAL 3
#define AR_DEFAULT 0
void pinMode(uint8_t, uint8_t);
void digitalWrite(uint8_t, uint8_t);
int analogRead(uint8_t);
void analogReadResolution(int);
void analogReference(int);
uint32_t millis();
struct SerialStub {
    void begin(unsigned long);
    int available();
    int read();
    size_t write(const char *, size_t);
    size_t write(char);
};
extern SerialStub Serial;
