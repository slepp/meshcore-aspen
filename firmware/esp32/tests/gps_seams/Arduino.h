#pragma once
#include <Stream.h>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <cctype>
#define HIGH 1
#define LOW 0
#define INPUT 0
#define OUTPUT 1
#define WB_IO2 2
#define WB_IO4 4
#define WB_IO5 5
unsigned long millis();
void delay(unsigned long);
void pinMode(int, int);
void digitalWrite(int, int);
int digitalRead(int);

inline void yield() {}

class HardwareSerial : public Stream {
public:
  virtual void begin(unsigned long) {}
  virtual void end() {}
  virtual void setPins(int, int) {}
  int available() override { return 0; }
  int read() override { return -1; }
  size_t write(const uint8_t*, size_t count) override { return count; }
};

struct TwoWire {};
inline TwoWire Wire;
inline HardwareSerial Serial1;
