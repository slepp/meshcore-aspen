// SPDX-License-Identifier: Apache-2.0
#include <helpers/sensors/RakLocationProvider.h>
#include "../../nrf52840/PineTrustedTime.h"
#include <cassert>
#include <cstdio>

static uint32_t now;
static unsigned updates;
static nrfmast::TrustedTimeSample trusted;
unsigned long millis() { return now; }
void delay(unsigned long value) { now += value; }
void pinMode(int, int) {}
void digitalWrite(int, int) {}
int digitalRead(int) { return HIGH; }
void LocationProvider::sendSentence(const char*) {}

TestUbloxState ublox_GNSS;

struct RTC : mesh::RTCClock {
  uint32_t utc = 0;
  uint32_t getCurrentTime() override { return utc; }
  void setCurrentTime(uint32_t value) override { utc = value; }
};

int main() {
  RTC clock;
  RakI2cGpsDriver driver(Wire);
  RakLocationProvider gps(driver, &clock);
  assert(gps.detect(10));
  gps.setGpsOn(true);
  meshcore::gpsTimeHandler() = [](uint32_t utc) {
    ++updates; assert(trusted.refresh(utc, now));
  };
  gps.loop();
  const uint32_t firstUtc = 1791028800u; // 2026-10-03 12:00:00 UTC
  assert(updates == 1 && clock.utc == firstUtc && trusted.fresh(now));
  assert(gps.isValid() && gps.getLatitude() == 53000000 &&
         gps.getLongitude() == -113000000 && gps.getAltitude() == 650000 &&
         gps.satellitesCount() == 10 && gps.getTimestamp() == long(firstUtc));

  ublox_GNSS.fresh = false;
  now += 3600001;
  gps.loop();
  trusted.poll(now);
  assert(updates == 1 && !gps.isValid() && !trusted.fresh(now));
  ublox_GNSS.fresh = true;
  for (bool* flag : {&ublox_GNSS.dateValid, &ublox_GNSS.timeValid, &ublox_GNSS.resolved}) {
    *flag = false; gps.loop();
    assert(updates == 1 && gps.isValid() && gps.getTimestamp() == 0);
    *flag = true;
  }
  for (uint16_t year : {uint16_t(2019), uint16_t(2100)}) {
    ublox_GNSS.year = year; gps.loop();
    assert(updates == 1 && gps.getTimestamp() == 0);
  }
  ublox_GNSS.year = 2026;
  for (uint8_t month : {uint8_t(0), uint8_t(13)}) {
    ublox_GNSS.month = month; gps.loop();
    assert(updates == 1 && gps.getTimestamp() == 0);
  }
  ublox_GNSS.month = 10;
  ublox_GNSS.fix = false; gps.loop();
  assert(updates == 1 && !gps.isValid());
  ublox_GNSS.fix = true;
  ublox_GNSS.hour = 13; ublox_GNSS.minute = 1; ublox_GNSS.second = 0;
  gps.loop();
  assert(updates == 2 && trusted.fresh(now) && clock.utc == 1791032460u);
  meshcore::gpsTimeHandler() = nullptr;
  ublox_GNSS.second = 1;
  gps.loop();
  assert(clock.utc == 1791032461u);
  puts("PASS pinned RAK12500 provider: fresh valid UTC, board RTC, location, expiry, invalid UTC and reacquisition");
}
