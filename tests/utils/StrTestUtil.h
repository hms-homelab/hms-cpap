#pragma once
// A small ResMed-shaped STR.edf and BRP for the SDD-093 tests: one record per
// day from the day's noon, identity scaling, MaskOn/MaskOff with the given
// slots per day (10 on an AirSense 10, 20 on an AirSense 11).

#include <filesystem>
#include <fstream>
#include <string>
#include <utility>
#include <vector>

namespace strtest {

struct Day {
    std::vector<std::pair<int, int>> pairs;   // {on, off} in minutes from noon
    int duration_min{0};
};

inline std::string field(const std::string& s, size_t w) {
    std::string f = s.substr(0, w);
    f.resize(w, ' ');
    return f;
}

/// start_date "dd.mm.yy": the first day's noon.
inline std::string str(const std::string& start_date, const std::vector<Day>& days, int slots = 10) {
    const std::vector<std::string> labels = {"Date", "MaskOn", "MaskOff", "MaskEvents", "Duration", "Mode"};
    const std::vector<int> spr = {1, slots, slots, 1, 1, 1};
    const size_t ns = labels.size();
    std::string h;
    h += field("0", 8) + field("X X X X", 80) + field("", 80) + field(start_date, 8) + field("12.00.00", 8);
    h += field(std::to_string(256 + 256 * ns), 8) + field("", 44) + field(std::to_string(days.size()), 8);
    h += field("86400", 8) + field(std::to_string(ns), 4);
    for (const auto& l : labels) h += field(l, 16);
    for (size_t i = 0; i < ns; ++i) h += field("", 80);
    for (size_t i = 0; i < ns; ++i) h += field("", 8);
    for (size_t i = 0; i < ns; ++i) h += field("-32768", 8);
    for (size_t i = 0; i < ns; ++i) h += field("32767", 8);
    for (size_t i = 0; i < ns; ++i) h += field("-32768", 8);
    for (size_t i = 0; i < ns; ++i) h += field("32767", 8);
    for (size_t i = 0; i < ns; ++i) h += field("", 80);
    for (size_t i = 0; i < ns; ++i) h += field(std::to_string(spr[i]), 8);
    for (size_t i = 0; i < ns; ++i) h += field("", 32);
    auto put16 = [&](int v) {
        h += static_cast<char>(v & 255);
        h += static_cast<char>((v >> 8) & 255);
    };
    int day_no = 0;
    for (const auto& d : days) {
        put16(20000 + day_no++);
        for (int s = 0; s < slots; ++s) put16(s < static_cast<int>(d.pairs.size()) ? d.pairs[s].first : -1);
        for (int s = 0; s < slots; ++s) put16(s < static_cast<int>(d.pairs.size()) ? d.pairs[s].second : -1);
        put16(static_cast<int>(d.pairs.size()));
        put16(d.duration_min);
        put16(1);
    }
    return h;
}

/// A BRP header with `records` of `duration` seconds, start "dd.mm.yy" "hh.mm.ss".
inline std::string brp(const std::string& date, const std::string& time, int records, int duration = 60) {
    std::string h;
    h += field("0", 8) + field("", 80) + field("", 80) + field(date, 8) + field(time, 8);
    h += field("512", 8) + field("", 44) + field(std::to_string(records), 8);
    h += field(std::to_string(duration), 8) + field("1", 4);
    h += field("Flow.40ms", 16) + field("", 80) + field("L/s", 8) + field("-100", 8) + field("100", 8);
    h += field("-32768", 8) + field("32767", 8) + field("", 80) + field("2", 8) + field("", 32);
    h += std::string(static_cast<size_t>(records) * 4, '\0');
    return h;
}

inline void write(const std::filesystem::path& p, const std::string& bytes) {
    std::filesystem::create_directories(p.parent_path());
    std::ofstream f(p, std::ios::binary | std::ios::trunc);
    f.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
}

}  // namespace strtest
