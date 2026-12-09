# SPDX-License-Identifier: Apache-2.0
"""Connect the pinned UART and I2C GPS providers to the trusted clock."""
from pathlib import Path
import shutil


def _replace_once(text, old, new, message):
    if text.count(old) != 1:
        raise ValueError(message)
    return text.replace(old, new, 1)


def stage_gps_time(target):
    sensors = Path(target) / "src/helpers/sensors"
    path = sensors / "MicroNMEALocationProvider.h"
    text = path.read_text()
    update_old = (
        "        if (_time_sync_needed && time_valid > 2 && _clock != nullptr && currentEpoch() != 0 && timeSyncAllowed()) {\n"
        "            _clock->setCurrentTime(getTimestamp());"
    )
    update_new = (
        "        if (_time_sync_needed && time_valid > 2 && _clock != nullptr && currentEpoch() != 0 && timeSyncAllowed()) {\n"
        "            if (!meshcore::publishGpsTime(getTimestamp())) return;"
    )
    apply_old = (
        "    bool applyTimeNow() override {\n"
        "        if (_clock == nullptr || !isValid() || time_valid < 3 || currentEpoch() == 0) return false;\n"
        "        _clock->setCurrentTime(getTimestamp());"
    )
    apply_new = (
        "    bool applyTimeNow() override {\n"
        "        if (_clock == nullptr || !isValid() || !hasFreshUtc() || time_valid < 3 || currentEpoch() == 0) return false;\n"
        "        if (!meshcore::publishGpsTime(getTimestamp())) return false;"
    )
    if update_old in text:
        text = _replace_once(text, update_old, update_new, "Pinned NMEA clock update changed")
        if '#include "GpsTime.h"' not in text:
            text = _replace_once(text, '#include "LocationProvider.h"',
                                 '#include "LocationProvider.h"\n#include "GpsTime.h"',
                                 "Pinned NMEA LocationProvider include changed")
        path.write_text(text)
    elif update_new not in text:
        raise ValueError("Pinned NMEA clock update changed")
    if apply_old in text:
        text = _replace_once(text, apply_old, apply_new, "Pinned NMEA applyTimeNow changed")
        path.write_text(text)
    elif apply_new not in text:
        raise ValueError("Pinned NMEA applyTimeNow changed")
    if "meshcore::gpsRtcClock() = _clock;" not in text:
        constructor = ": nmea(_nmeaBuffer, NMEA_BUFFER_LEN), _clock(clock), _driver(&driver) {}"
        text = _replace_once(
            text, constructor,
            ": nmea(_nmeaBuffer, NMEA_BUFFER_LEN), _clock(clock), _driver(&driver) {\n"
            "        meshcore::gpsRtcClock() = _clock;\n"
            "    }",
            "Pinned NMEA clock constructor changed",
        )
        path.write_text(text)
    if "last_utc_sentence" not in text:
        replacements = (
            ("    long time_valid = 0;",
             "    long time_valid = 0;\n"
             "    unsigned long last_utc_sentence = 0;\n"
             "    bool utc_sentence_seen = false;\n"
             "    bool hasFreshUtc() const {\n"
             "        return utc_sentence_seen && uint32_t(millis() - last_utc_sentence) <= 3000u;\n"
             "    }"),
            ("                    const char* messageId = nmea.getMessageID();",
             "                    const char* messageId = nmea.getMessageID();\n"
             "                    if (parsed && strcmp(messageId, \"RMC\") == 0 && nmea.isValid()) {\n"
             "                        last_utc_sentence = millis();\n"
             "                        utc_sentence_seen = true;\n"
             "                    }"),
            ("        if (!isValid() || (millis() - _last_nmea_ms) > 2000) time_valid = 0;   // no stale time",
             "        if (!isValid() || !hasFreshUtc() || (millis() - _last_nmea_ms) > 2000) time_valid = 0;   // no stale time"),
            ("        if (isValid()) time_valid++;",
             "        if (isValid() && hasFreshUtc()) time_valid++;"),
        )
        for old, _ in replacements:
            if text.count(old) != 1:
                raise ValueError("Pinned NMEA UTC freshness anchor changed: " + old.strip())
        for old, new in replacements:
            text = text.replace(old, new, 1)
        path.write_text(text)

    rak_driver = sensors / "RakI2cGpsDriver.h"
    text = rak_driver.read_text()
    fix_old = (
        "        if (!_pvtSeen) {\n"
        "            if (!_gnss.getPVT(8)) return false;\n"
        "            _pvtSeen = true;\n"
        "        }\n"
        "        return _gnss.getGnssFixOk(8);"
    )
    fix_new = (
        "        if (!_gnss.getPVT(8)) return false;\n"
        "        _pvtSeen = true;\n"
        "        return _gnss.getGnssFixOk(2);"
    )
    ts_old = (
        "    long getTimestamp() {\n"
        "        return GpsGuard::epochFromFields(_gnss.getYear(2), _gnss.getMonth(2), _gnss.getDay(2),\n"
        "                                         _gnss.getHour(2), _gnss.getMinute(2), _gnss.getSecond(2));\n"
        "    }"
    )
    ts_new = (
        "    long getTimestamp() {\n"
        "        if (!_gnss.getDateValid(2) || !_gnss.getTimeValid(2) || !_gnss.getTimeFullyResolved(2)) return 0;\n"
        "        return GpsGuard::epochFromFields(_gnss.getYear(2), _gnss.getMonth(2), _gnss.getDay(2),\n"
        "                                         _gnss.getHour(2), _gnss.getMinute(2), _gnss.getSecond(2));\n"
        "    }"
    )
    if fix_old in text:
        text = _replace_once(text, fix_old, fix_new, "Pinned RAK12500 PVT freshness hook changed")
        rak_driver.write_text(text)
    elif fix_new not in text:
        raise ValueError("Pinned RAK12500 PVT freshness hook changed")
    if ts_old in text:
        text = _replace_once(text, ts_old, ts_new, "Pinned RAK12500 UTC validity hook changed")
        rak_driver.write_text(text)
    elif ts_new not in text:
        raise ValueError("Pinned RAK12500 UTC validity hook changed")

    rak_provider = sensors / "RakLocationProvider.h"
    text = rak_provider.read_text()
    sync_old = (
        "                    if (_time_sync_needed && _clock != nullptr && _lastFix.timestamp > 0) {\n"
        "                        _clock->setCurrentTime(_lastFix.timestamp);\n"
        "                        _time_sync_needed = false;\n"
        "                    }"
    )
    sync_new = (
        "                    if (_lastFix.timestamp > 0 && meshcore::publishGpsTime(uint32_t(_lastFix.timestamp))) {\n"
        "                        _time_sync_needed = false;\n"
        "                    }"
    )
    if sync_old in text:
        text = _replace_once(text, sync_old, sync_new, "Pinned RAK12500 UTC publish hook changed")
        if '#include "GpsTime.h"' not in text:
            text = _replace_once(text, '#include "RakI2cGpsDriver.h"',
                                 '#include "RakI2cGpsDriver.h"\n#include "GpsTime.h"',
                                 "Pinned RAK12500 include anchor changed")
        rak_provider.write_text(text)
    elif sync_new not in text:
        raise ValueError("Pinned RAK12500 UTC publish hook changed")

    shutil.copyfile(Path(__file__).with_name("GpsTime.h"), sensors / "GpsTime.h")
