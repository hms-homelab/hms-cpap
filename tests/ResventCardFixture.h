#pragma once
// A Resvent iBreeze card built in code (SDD-095), for the tests that need one
// on disk. The layout is the parser's docs/RESVENT_FORMAT.md; the dates,
// values and serial are invented. No byte of a real card is here.

#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <string>
#include <utility>
#include <vector>

namespace resvent_fixture {

inline uint32_t checkOf(const std::string& body) {
    const size_t total = ((body.size() + 4 + 255) / 256) * 256;
    uint32_t c = 0xFFFFFFFFu;
    for (size_t at = 0; at < total; at += 4) {
        uint32_t word = 0;
        for (size_t k = 0; k < 4; ++k)
            if (at + k < body.size())
                word |= static_cast<uint32_t>(static_cast<uint8_t>(body[at + k])) << (8 * k);
        c ^= word;
        for (int bit = 0; bit < 32; ++bit) c = (c & 0x80000000u) ? (c << 1) ^ 0x04C11DB7u : c << 1;
    }
    return c;
}

inline void put16(std::string& s, int v) {
    s.push_back(static_cast<char>(v & 0xFF));
    s.push_back(static_cast<char>((v >> 8) & 0xFF));
}
inline void putFloat(std::string& s, float f) {
    uint32_t raw;
    std::memcpy(&raw, &f, sizeof raw);
    put16(s, static_cast<int>(raw & 0xFFFF));
    put16(s, static_cast<int>(raw >> 16));
}
inline void putText(std::string& s, std::string text, size_t width) {
    text.resize(width, '\0');
    s += text;
}

inline std::string sealed(const std::string& body) {
    std::string out;
    const uint32_t c = checkOf(body);
    put16(out, static_cast<int>(c & 0xFFFF));
    put16(out, static_cast<int>(c >> 16));
    return out + body;
}

struct Clock {
    int y, mo, d, h, mi, s;
};

/// Seconds since 1970-01-01 of a clock reading, counted with no zone.
inline long long civilSeconds(Clock c) {
    long long y = c.y - (c.mo <= 2 ? 1 : 0);
    const long long era = (y >= 0 ? y : y - 399) / 400;
    const auto yoe = static_cast<unsigned>(y - era * 400);
    const unsigned doy = (153u * static_cast<unsigned>(c.mo + (c.mo > 2 ? -3 : 9)) + 2) / 5 +
                         static_cast<unsigned>(c.d) - 1;
    const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    const long long days = era * 146097 + static_cast<long long>(doe) - 719468;
    return days * 86400 + c.h * 3600 + c.mi * 60 + c.s;
}

/// A clock reading as the machine stamps it: its clock read as if UTC+8.
inline long long stampOf(Clock c) { return civilSeconds(c) - 8 * 3600; }

struct Channel {
    std::string name, unit;
    float pmin, pmax;
    int dmin, dmax, per_record;
    std::function<int(size_t)> digital;
};

inline std::string signalFile(Clock start, int seconds_per_record, int records,
                              const std::vector<Channel>& channels) {
    std::string b;
    put16(b, 0);
    for (int v : {start.y - 2000, start.mo, start.d, start.h, start.mi, start.s})
        b.push_back(static_cast<char>(v));
    put16(b, static_cast<int>(0x20 + 32 * channels.size()));
    put16(b, records);
    put16(b, seconds_per_record);
    put16(b, static_cast<int>(channels.size()));
    b.resize(0x20, '\0');
    for (const auto& c : channels) {
        putText(b, c.name, 9);
        putText(b, c.unit, 9);
        putFloat(b, c.pmin);
        putFloat(b, c.pmax);
        put16(b, c.dmin);
        put16(b, c.dmax);
        put16(b, c.per_record);
    }
    for (int r = 0; r < records; ++r)
        for (const auto& c : channels)
            for (int k = 0; k < c.per_record; ++k)
                put16(b, c.digital(static_cast<size_t>(r) * c.per_record + k));
    return sealed(b);
}

inline std::string keyValueFile(const std::vector<std::pair<std::string, std::string>>& items) {
    std::string b;
    for (const auto& [k, v] : items) {
        std::string line = k + "=" + v;
        if (line.size() < 23) line.resize(23, ' ');
        b += line + "\n";
    }
    return sealed(b);
}

/// 15 breaths a minute of 30 L/min at 6.0 cmH2O.
inline std::string waveform(Clock start, int minutes) {
    return signalFile(start, 10, minutes * 6,
                      {{"Pressure", "cmH2O", 0, 100, 0, 10000, 250, [](size_t) { return 600; }},
                       {"Flow", "L/min", -200, 200, -20000, 20000, 250, [](size_t i) {
                            return static_cast<int>(std::lround(
                                3000.0 * std::sin(2.0 * 3.14159265358979 * (i / 25.0) / 4.0)));
                        }}});
}

inline std::string trends(Clock start, int minutes) {
    const auto constant = [](int v) { return [v](size_t) { return v; }; };
    return signalFile(start, 30, minutes * 2,
                      {{"Press", "cmH2O", 0, 40, 0, 4000, 15, constant(600)},
                       {"IPAP", "cmH2O", 0, 40, 0, 4000, 15, constant(700)},
                       {"EPAP", "cmH2O", 0, 40, 0, 4000, 15, constant(500)},
                       {"Leak", "L/min", 0, 120, 0, 1200, 15, constant(20)},
                       {"Vt", "ml", 0, 3000, 0, 3000, 15, constant(500)},
                       {"MV", "L/min", 0, 40, 0, 4000, 15, constant(750)},
                       {"RR", "Bpm", 0, 60, 0, 600, 15, constant(150)},
                       {"Ti", "s", 0, 4, 0, 4000, 15, constant(1500)},
                       {"I:E", "", 0, 3, 0, 3000, 15, constant(600)},
                       {"SpO2", "", 0, 100, 0, 1000, 15, constant(0)},
                       {"PR", "", 0, 200, 0, 1000, 15, constant(0)}});
}

inline void write(const std::filesystem::path& path, const std::string& data) {
    std::filesystem::create_directories(path.parent_path());
    std::ofstream(path, std::ios::binary)
        .write(data.data(), static_cast<std::streamsize>(data.size()));
}

/// The day folder of a card root, by the machine's rule: the date of the
/// start's stamp.
inline std::filesystem::path dayFolder(const std::filesystem::path& root, Clock start) {
    const long long stamp = stampOf(start);
    long long z = stamp / 86400 + 719468;
    const long long era = z / 146097;
    const auto doe = static_cast<unsigned>(z - era * 146097);
    const unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    const unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    const unsigned mp = (5 * doy + 2) / 153;
    const unsigned d = doy - (153 * mp + 2) / 5 + 1;
    const unsigned m = mp < 10 ? mp + 3 : mp - 9;
    const long long y = static_cast<long long>(yoe) + era * 400 + (m <= 2 ? 1 : 0);
    char month[8], day[4];
    std::snprintf(month, sizeof month, "%04lld%02u", y, m);
    std::snprintf(day, sizeof day, "%02u", d);
    return root / "THERAPY" / "RECORD" / month / day;
}

/// One session of [minutes] starting at [start], as session [number] of its
/// day folder, with [apneas] obstructive apneas of 20 s a minute apart.
inline void addSession(const std::filesystem::path& root, int number, Clock start, int minutes,
                       int apneas = 0, int vent_mode = 3) {
    const auto day = dayFolder(root, start);
    char n[8];
    std::snprintf(n, sizeof n, "%02d", number);
    const std::string ss = n;
    write(day / ("W" + ss + "_01"), waveform(start, minutes));
    write(day / ("P" + ss + "_01"), trends(start, minutes));
    write(day / ("STAT" + ss),
          keyValueFile({{"VentId", "1"},
                        {"secStart", std::to_string(stampOf(start))},
                        {"secUsed", std::to_string(minutes * 60)},
                        {"secHumid", "0"},
                        {"cntAHI", std::to_string(apneas)},
                        {"cntOAI", std::to_string(apneas)},
                        {"cntCAI", "0"},
                        {"cntAI", std::to_string(apneas)},
                        {"cntHI", "0"},
                        {"cntRERA", "0"},
                        {"VentMode", std::to_string(vent_mode)}}));
    std::string events;
    for (int i = 0; i < apneas; ++i)
        events += "ID=17,DT=" + std::to_string(stampOf(start) + 60 * (i + 1)) + ",DR=20,GD=0,\n";
    write(day / ("EV" + ss), sealed(events));
    write(day / ("ALM" + ss), sealed(""));
    write(day / "STAT", keyValueFile({{"Clearup", "255"}, {"VentId", ss}}));
}

/// The card's settings and identity: APAP 4 to 12, an invented serial.
inline void addConfig(const std::filesystem::path& root, int vent_mode = 3) {
    const auto cfg = root / "THERAPY" / "CONFIG";
    write(cfg / "TCTRL", keyValueFile({{"VentMode", std::to_string(vent_mode)}, {"FastParam", "0"}}));
    write(cfg / "COMFORT", keyValueFile({{"Humidity", "4"}, {"RampTime", "10"}, {"RampPress", "400"},
                                         {"iPR", "3"}, {"HeatTube", "2"}}));
    write(cfg / "N_CPAP", keyValueFile({{"Press", "800"}}));
    write(cfg / "N_APAP", keyValueFile({{"Press", "600"}, {"PMax", "1200"}, {"PMin", "400"}}));
    write(cfg / "SYSCFG",
          keyValueFile({{"models", "iBreeze 20A"}, {"sn", "ZZ-00000000"}, {"hw", "V00.00.00"}}));
}

}  // namespace resvent_fixture
