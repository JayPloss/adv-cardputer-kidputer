#pragma once

#include <stdint.h>
#include <stdio.h>
#include <string>
#include <utility>
#include <vector>

// Smart alarms (docs/smart-alarms.md): the kid's school days, from the Ben hub's calendar through the nightly
// generator. One letter a day from `from`: S school, G no class but the day still starts on time (a ped day
// with daycare), N no school, W weekend. A SCHOOL alarm rings on S and G, moved earlier on days with a shift
// (a timed event before school), and stays quiet on N and W. Past the table's end, or with no table, it
// rings Monday to Friday. No hardware, so a host test runs it (firmware/tools/school-days-test.cpp).
namespace schooldays {

constexpr uint8_t kMaxShiftMinutes = 180;
constexpr int kMaxDays = 400;

// Days from a fixed point in the civil calendar, so two dates subtract. Same formula as morning::expired.
inline long civilDay(int year, int month, int day) {
  year -= month <= 2;
  const long era = (year >= 0 ? year : year - 399) / 400;
  const long yoe = year - era * 400;
  const long doy = (153 * (month + (month > 2 ? -3 : 9)) + 2) / 5 + day - 1;
  const long doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
  return era * 146097 + doe;
}
// YYYY-MM-DD, or -1 when it isn't one.
inline long parseDate(const char *text) {
  int year = 0, month = 0, day = 0;
  if (!text || sscanf(text, "%4d-%2d-%2d", &year, &month, &day) != 3 || month < 1 || month > 12 || day < 1 || day > 31) return -1;
  return civilDay(year, month, day);
}

struct Table {
  long from = -1;
  std::string days;                                // one letter a day
  std::vector<std::pair<uint16_t, uint8_t>> shifts;  // day index, minutes earlier

  bool empty() const { return from < 0 || days.empty(); }
  void clear() { from = -1; days.clear(); shifts.clear(); }
  // The day's letter, or 0 past the table (or before it).
  char kind(long day) const {
    if (empty() || day < from || day - from >= static_cast<long>(days.size())) return 0;
    return days[static_cast<size_t>(day - from)];
  }
  uint8_t shift(long day) const {
    if (empty() || day < from) return 0;
    for (const auto &entry : shifts) if (entry.first == day - from) return entry.second;
    return 0;
  }
  // Does a SCHOOL alarm ring on this day (weekday as in struct tm, 0 Sunday)? *earlier: minutes to move it.
  bool rings(long day, int weekday, uint8_t *earlier = nullptr) const {
    if (earlier) *earlier = 0;
    const char letter = kind(day);
    if (!letter) return weekday >= 1 && weekday <= 5;
    if (letter != 'S' && letter != 'G') return false;
    if (earlier) *earlier = shift(day);
    return true;
  }
  // The last day the table covers, or -1.
  long last() const { return empty() ? -1 : from + static_cast<long>(days.size()) - 1; }
};

// Checks the parts as the device reads them from the JSON; false leaves the table empty.
inline bool build(Table &table, const char *from, const char *days, const std::vector<std::pair<std::string, int>> &shifts) {
  table.clear();
  const long start = parseDate(from);
  if (start < 0 || !days) return false;
  std::string letters(days);
  if (letters.empty() || static_cast<int>(letters.size()) > kMaxDays) return false;
  for (char letter : letters) if (letter != 'S' && letter != 'G' && letter != 'N' && letter != 'W') return false;
  for (const auto &entry : shifts) {
    const long day = parseDate(entry.first.c_str());
    if (day < start || day - start >= static_cast<long>(letters.size()) || entry.second < 1 || entry.second > kMaxShiftMinutes) return false;
    table.shifts.push_back({static_cast<uint16_t>(day - start), static_cast<uint8_t>(entry.second)});
  }
  table.from = start; table.days = letters;
  return true;
}

}  // namespace schooldays
