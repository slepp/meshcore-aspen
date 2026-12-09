#pragma once
#include <Arduino.h>
#include <cassert>
#include <cstdint>

enum {
  COM_TYPE_UBX = 1,
  SFE_UBLOX_GNSS_ID_GPS = 0,
  SFE_UBLOX_GNSS_ID_SBAS = 1,
  SFE_UBLOX_GNSS_ID_GALILEO = 2,
  SFE_UBLOX_GNSS_ID_BEIDOU = 3,
  SFE_UBLOX_GNSS_ID_IMES = 4,
  SFE_UBLOX_GNSS_ID_QZSS = 5,
  SFE_UBLOX_GNSS_ID_GLONASS = 6,
  VAL_CFG_SUBSEC_IOPORT = 1,
};

struct TestUbloxState {
  bool beginOk = true;
  bool fresh = true, fix = true, dateValid = true, timeValid = true, resolved = true;
  uint16_t year = 2026;
  uint8_t month = 10, day = 3, hour = 12, minute = 0, second = 0;
  unsigned pvtReads = 0;
};
extern TestUbloxState ublox_GNSS;

class SFE_UBLOX_GNSS {
public:
  bool begin(TwoWire&) { return ublox_GNSS.beginOk; }
  void setI2COutput(int) {}
  void enableGNSS(bool, int) {}
  void setMeasurementRate(int) {}
  void saveConfigSelective(int) {}
  bool getPVT(unsigned wait) { assert(wait == 8); ++ublox_GNSS.pvtReads; return ublox_GNSS.fresh; }
  bool getGnssFixOk(unsigned) { return ublox_GNSS.fix; }
  long getLatitude(unsigned) { return 530000000; }
  long getLongitude(unsigned) { return -1130000000; }
  long getAltitude(unsigned) { return 650000; }
  int getSIV(unsigned) { return 10; }
  bool getDateValid(unsigned) { return ublox_GNSS.dateValid; }
  bool getTimeValid(unsigned) { return ublox_GNSS.timeValid; }
  bool getTimeFullyResolved(unsigned) { return ublox_GNSS.resolved; }
  uint16_t getYear(unsigned) { return ublox_GNSS.year; }
  uint8_t getMonth(unsigned) { return ublox_GNSS.month; }
  uint8_t getDay(unsigned) { return ublox_GNSS.day; }
  uint8_t getHour(unsigned) { return ublox_GNSS.hour; }
  uint8_t getMinute(unsigned) { return ublox_GNSS.minute; }
  uint8_t getSecond(unsigned) { return ublox_GNSS.second; }
};
