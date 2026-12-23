// Host test of smart alarms: the school-day table and SCHOOL alarms (docs/smart-alarms.md).
//   g++ -std=c++11 -I firmware/include -I firmware/src firmware/tools/school-days-test.cpp -o /tmp/school-days-test && /tmp/school-days-test
#include <cassert>
#include <cstdio>
#include "apps/time/clock_apps.h"

using namespace clockapps;
using schooldays::Table;
using schooldays::civilDay;

int main() {
  // 2026-12-21 is a Monday. The table: Mon Tue school, Wed a ped day with daycare, Thu Fri no school,
  // the weekend, then Mon school with a 7:15 trip: 45 minutes earlier for school at 8:00.
  Table table;
  assert(schooldays::build(table, "2026-12-21", "SSGNNWWS", {{"2026-12-28", 45}}));
  const long mon = civilDay(2026, 12, 21);
  assert(table.kind(mon) == 'S' && table.kind(mon + 3) == 'N' && table.kind(mon + 8) == 0 && table.kind(mon - 1) == 0);
  assert(table.last() == mon + 7 && table.shift(mon + 7) == 45 && table.shift(mon) == 0);
  uint8_t earlier = 9;
  assert(table.rings(mon, 1, &earlier) && earlier == 0);
  assert(table.rings(mon + 2, 3));                    // ped day with daycare: rings
  assert(!table.rings(mon + 3, 4) && !table.rings(mon + 5, 6));
  assert(table.rings(mon + 7, 1, &earlier) && earlier == 45);
  // Past the table: Monday to Friday, as before.
  assert(table.rings(mon + 8, 2) && !table.rings(mon + 12, 6));

  // Bad tables leave it empty: a wrong letter, a shift outside the table or past 180 minutes, a bad date.
  Table bad;
  assert(!schooldays::build(bad, "2026-12-21", "SSX", {}) && bad.empty());
  assert(!schooldays::build(bad, "2026-12-21", "SS", {{"2026-12-25", 30}}) && bad.empty());
  assert(!schooldays::build(bad, "2026-12-21", "SS", {{"2026-12-21", 181}}) && bad.empty());
  assert(!schooldays::build(bad, "2026-13-01", "SS", {}) && bad.empty());
  assert(!schooldays::build(bad, "2026-12-21", "", {}) && bad.empty());
  // An empty table: weekdays.
  assert(bad.rings(mon, 1) && !bad.rings(mon, 0));

  // A SCHOOL alarm at 7:00 follows the table; a MON-FRI one beside it doesn't.
  Alarms alarms; alarms.add(); alarms.add();
  AlarmEntry &school = alarms.entries[0]; school.school = true;
  AlarmEntry &plain = alarms.entries[1]; plain.hour = 6; plain.minute = 30;
  assert(school.ringMinute(mon, 1, &table) == 7 * 60);
  assert(school.ringMinute(mon + 3, 4, &table) == -1 && plain.ringMinute(mon + 3, 4, &table) == 6 * 60 + 30);
  assert(school.ringMinute(mon + 7, 1, &table) == 6 * 60 + 15);
  // Without a table a SCHOOL alarm is a MON-FRI one.
  assert(school.ringMinute(mon + 3, 4, nullptr) == 7 * 60);
  // Weekend switch on: Saturday at the normal time, whatever the table says.
  school.weekends = true; assert(school.ringMinute(mon + 5, 6, &table) == 7 * 60); school.weekends = false;
  // A shift never goes past midnight.
  AlarmEntry early; early.hour = 0; early.minute = 30; early.school = true;
  assert(early.ringMinute(mon + 7, 1, &table) == 0);

  // due() rings on the shifted minute only.
  assert(!alarms.due(1, 361, 7, 0, mon + 7, &table));
  assert(alarms.due(1, 361, 6, 15, mon + 7, &table) && alarms.ringing == 0);
  // Thursday, no school: only the plain alarm rings.
  assert(alarms.due(4, 357, 6, 30, mon + 3, &table) && alarms.ringing == 1);
  assert(!alarms.due(4, 357, 7, 0, mon + 3, &table));

  // Next ring from Wednesday 8:00, the school one alone: Thu Fri off, weekend, Monday 6:15.
  plain.weekdays = false;
  int next = -1;
  assert(alarms.minutesUntil(3, 8, 0, &next, mon + 2, &table) == 5 * 1440 + (6 * 60 + 15) - 8 * 60 && next == 0);
  // A long break: 39 days of N (to a Friday) still finds the next ring.
  Table holiday; std::string days(39, 'N'); days += "S";
  assert(schooldays::build(holiday, "2026-12-21", days.c_str(), {}));
  assert(school.minutesUntil(1, 8, 0, mon, &holiday) == 39 * 1440 + 7 * 60 - 8 * 60);

  // NVS keeps the school state in bit 2; a school bit without weekdays is dropped.
  uint8_t packed[Alarms::kPackedBytes];
  alarms.entries[0].weekdays = true;
  const int length = alarms.pack(packed);
  assert(packed[3] == (1 | 4));
  Alarms back; assert(back.unpack(packed, length) && back.entries[0].school && !back.entries[1].school);
  packed[3] = 4; assert(back.unpack(packed, length) && !back.entries[0].school && !back.entries[0].on());
  packed[3] = 8; assert(!back.unpack(packed, length));

  printf("school days: all checks pass\n");
  return 0;
}
