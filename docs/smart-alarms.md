# Smart alarms (v0.71)

Jay's brief, 2026-12-23 (Jayoverse project 519): alarms that know the kid's school days. A SCHOOL alarm stays
quiet on days off, still rings on a ped day with daycare, and rings earlier when the calendar has a timed event
before school. The device works offline for the whole school year: it holds every day the calendar covers.

## What the kid sees

- **ALARM:** the MON-FRI switch has a third state. Enter steps it off, MON-FRI (green), SCHOOL (cyan), off.
  On the switch, the line above the keys says `ENTER AGAIN: SCHOOL DAYS ONLY` / `ENTER ENCORE: JOURS D'ECOLE`,
  then `SCHOOL DAYS, FROM THE CALENDAR` / `JOURS D'ECOLE, SELON LE CALENDRIER` (or `... NO CALENDAR, MON-FRI`
  when the device has no table). The weekend switch is unchanged: on, it rings at the set time on Saturday and
  Sunday whatever the table says. The next ring past two days reads `NEXT RINGS IN 4 DAYS`.
- **Big clock:** the alarm shows the time it will ring (06:15 for a 7:00 alarm moved 45 minutes), the day, or the
  date when a break puts it a week or more away. One cyan line under it, in the parent's words: before noon about
  today, after noon about tomorrow: `TOMORROW, NO SCHOOL: Congé des Fêtes`, or `TOMORROW: Journée pédagogique,
  service de garde` (it rings). Cut with `~` past 39 characters.
- **Ringing:** the time it rang. **AGENDA:** today's rings as they will happen, and `No school: <reason>`.

## Where each part runs

| Part | Runs on | Reaches |
|---|---|---|
| Calendar | Ben hub (Radicale, the Ben app's Kids tab), clawlmond | tailnet |
| Generator (`tools/morning/morning-brief.py`) | paqman, nightly with the morning briefs | the hub over the tailnet, supachat.net over HTTPS |
| Table store (`server/src/school-days.mjs`) | supachat.net | public HTTPS |
| Device | the Cardputer, at home or away | supachat.net when on Wi-Fi; the card always |

## Days

One letter a day from `from`, for 366 days:

| Letter | Meaning | SCHOOL alarm |
|---|---|---|
| `S` | school (a weekday with no day-off entry) | rings, earlier by `shift` if any |
| `G` | no class but the day starts on time (ped day with service de garde) | rings |
| `N` | no school | quiet |
| `W` | weekend | quiet (the weekend switch still rings) |

Past the table's end, or with no table, a SCHOOL alarm rings Monday to Friday.

**Classifying** (generator, `school_days`), on the kid's own entries in the hub's `kids` layer, accents ignored:

- An entry *about* a day (`inscri`, `deadline`, `date limite`, `dernier jour`, `registration`, `survey`,
  `sondage`, `rappel`, `reminder`) counts for nothing: "Dernier jour: inscription à la journée pédagogique du
  9 mars", dated weeks before, is not a ped day on its own date.
- A day off (`journée pédagogique`, `pédago`, `congé`, `école fermée`, `pas d'école`, `pas de classe`,
  `no school`, `relâche`, `vacances`, `férié`, `tempête`, `fermeture`) makes each weekday of the entry `N`, or `G`
  when it also says `service de garde`, `garde` or `daycare`. `N` wins over `G` on the same day.
- A timed entry before the kid's `school_start` (`~/.config/kidputer/morning.json`, `"08:00"`) on an `S` or `G` day
  moves the ring earlier by `school_start - start`, at most 180 minutes, the earliest entry of the day. No
  `school_start`, no shifts.
- Summer is school unless the calendar says otherwise: a `Vacances d'été` entry is what makes it quiet.

## Table JSON

`PUT /api/hub/school-days/<user>` (admin key, the generator) stores it; `GET /api/device/school-days` (the device's
own token) returns it, or 404 when there is none.

```json
{"version":"1f0c9a2e","from":"2026-12-23","days":"NNNWWNNNNNWWNNGSS…",
 "shift":{"2027-01-12":45},
 "why":[{"from":"2026-12-23","to":"2027-01-05","fr":"Congé des Fêtes","en":""}]}
```

- `from` within 7 days of today (Eastern). `days` 1 to 400 letters of `SGNW`.
- `shift`: date inside the table → 1 to 180 minutes.
- `why`: up to 80 runs `{from, to, fr, en}` inside the table, each text at most 60 characters, not both empty. The
  parent wrote the title once, so it is in `fr` and `en` is empty; the device shows the other language's text when
  one is empty.
- `version`: the first 8 hex digits of the SHA-256 of the rest, stamped by the server. At most 12 KB stored.

## Device

- Every 30 minutes with the morning briefs (network task), the device downloads the table to
  `/supachat-days.json.new`, checks it is whole and valid, and replaces `/supachat-days.json` only when its version
  changed. A 404, a cut download or a bad table leaves the card's table in place.
- The loop reads the letters and shifts into RAM (about 400 bytes, `schooldays::Table`); the reasons stay on the
  card and are read once a day for the big clock and AGENDA.
- NVS `alarms`: bit 2 of an alarm's switches is SCHOOL, kept only with bit 0 (weekdays).
- Sleep and the pre-alarm time check (v0.67) use the same next-ring arithmetic, so a sleeping device wakes for
  the moved time and sleeps through a day off. The search looks 80 days ahead, so a summer break still finds the
  next ring.

## Tests

- Host: `firmware/tools/school-days-test.cpp`, `firmware/tools/clock-apps-test.cpp`.
- Generator: `tools/morning/test_morning_brief.py` (`SchoolDays`).
- Server: `server/test/school-days.test.mjs`.
- Runtime emulator: `school-days` (table from the server stand-in, ped day rings, break quiet, Monday 45 minutes
  early, the big clock's notes) and `school-days-fr` (French, table already on the card).
