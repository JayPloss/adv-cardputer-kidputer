"""Checks for morning-brief.py that need no network, Piper or ffmpeg.

  python3 -I tools/morning/test_morning_brief.py
"""
import sys
sys.dont_write_bytecode = True
import datetime as dt
import importlib.util
import itertools
import json
import tempfile
import unittest
from pathlib import Path

spec = importlib.util.spec_from_file_location("morning_brief", Path(__file__).with_name("morning-brief.py"))
mb = importlib.util.module_from_spec(spec)
spec.loader.exec_module(mb)

KID = {"user": "albie", "name": "Albert", "lat": 45.50, "lon": -73.57}
DATE = dt.date(2026, 11, 25)


def weather(**over):
    w = {"temp": -8, "feels": -15, "wind": 30, "gusts": 55, "now": "snow", "rain_mm": 0, "snow_cm": 3,
         "high": -2, "afternoon": "overcast", "evening_temp": -6, "evening": "clear", "sunrise": "07:01",
         "sunset": "16:11", "low": -9, "next_temp": -12, "next": "clear", "yesterday_high": 1}
    w.update(over)
    return w


class Numbers(unittest.TestCase):
    def test_french(self):
        cases = {-8: "moins huit", 0: "zéro", 1: "un", 21: "vingt et un", 71: "soixante et onze", 80: "quatre-vingts",
                 81: "quatre-vingt-un", 91: "quatre-vingt-onze", 100: "cent", 200: "deux cents", 201: "deux cent un",
                 -17: "moins dix-sept"}
        for n, words in cases.items():
            self.assertEqual(mb.fr_number(n), words)
        self.assertEqual(mb.fr_time_spoken(7, 1), "sept heures une")
        self.assertEqual(mb.fr_time_spoken(1, 0), "une heure")
        self.assertEqual(mb.fr_time_spoken(21, 0), "vingt et une heures")
        self.assertEqual(mb.fr_time_spoken(12, 0), "midi")

    def test_english(self):
        self.assertEqual(mb.en_number(-8), "minus eight")
        self.assertEqual(mb.en_number(45), "forty-five")
        self.assertEqual(mb.en_ordinal(25), "twenty-fifth")
        self.assertEqual(mb.en_ordinal(1), "first")
        self.assertEqual(mb.en_ordinal(20), "twentieth")
        self.assertEqual(mb.en_ordinal(12), "twelfth")
        self.assertEqual(mb.en_time_spoken(16, 11), "four eleven in the afternoon")
        self.assertEqual(mb.en_time_spoken(8, 5), "eight oh five")

    def test_render(self):
        text = mb.compose(KID, DATE, weather(), [], "fr", [])
        self.assertIn("il fait -8 degrés, ressenti -15", mb.render(text, "fr", False))
        self.assertIn("il fait moins huit degrés, ressenti moins quinze", mb.render(text, "fr", True))
        self.assertNotIn("\x01", mb.render(text, "fr", True))
        self.assertEqual(mb.rnd(-0.4), 0)
        self.assertEqual(str(mb.rnd(-0.4)), "0")


class Descriptive(unittest.TestCase):
    def test_detector_catches_prescriptions(self):
        self.assertTrue(mb.prescriptive_words("Il fait froid, mets ta tuque.", "fr"))
        self.assertTrue(mb.prescriptive_words("N'oublie pas ton parapluie.", "fr"))
        self.assertTrue(mb.prescriptive_words("It's cold, wear your hat.", "en"))
        self.assertTrue(mb.prescriptive_words("Don't forget your boots!", "en"))
        with self.assertRaises(ValueError):
            mb.check_descriptive("Put on your coat.", "en")

    def test_generated_text_never_prescribes(self):
        """Every condition, wind strength, precipitation and tier, in both languages, shown and spoken."""
        events = [{"time": "08:15", "fr": "Natation", "en": "Swimming"}, {"time": "", "fr": "Pyjama", "en": "Pyjama day"}]
        checked = 0
        for now, wind, (rain, snow), temp in itertools.product(
                mb.SEVERITY, (0, 15, 30, 50), ((0, 0), (0.4, 0), (6, 0), (0, 0.5), (0, 12), (3, 2)), (-25, -1, 0, 1, 18, 31)):
            w = weather(now=now, afternoon=now, evening=now, next=now, wind=wind, gusts=wind + 20, rain_mm=rain,
                        snow_cm=snow, temp=temp, feels=temp - 6, high=temp + 4)
            for lang in ("fr", "en"):
                for text in (mb.compose(KID, DATE, w, events, lang, mb.TIERS), mb.compose(KID, DATE, w, [], lang, [])):
                    for spoken in (False, True):
                        rendered = mb.render(text, lang, spoken)
                        self.assertEqual(mb.prescriptive_words(rendered, lang), [], rendered)
                        checked += 1
                self.assertEqual(mb.prescriptive_words(mb.weather_line(w, lang), lang), [])
        self.assertGreater(checked, 4000)

    def test_moon_and_seasons_over_a_year(self):
        for offset in range(366):
            day = DATE + dt.timedelta(days=offset)
            for lang in ("fr", "en"):
                for sentence in (mb.moon_sentence(day, lang), mb.render(mb.season_sentence(day, lang), lang, False)):
                    self.assertEqual(mb.prescriptive_words(sentence, lang), [])
        self.assertEqual(mb.render(mb.season_sentence(DATE, "fr"), "fr", False), "L'hiver commence dans 26 jours.")
        self.assertEqual(mb.season_sentence(dt.date(2026, 12, 21), "fr"), "C'est le premier jour de l'hiver!")


class Agenda(unittest.TestCase):
    def test_weekday_and_date_entries(self):
        agenda = {"albie": [
            {"weekday": "mercredi", "time": "08:15", "fr": "Natation", "en": "Swimming"},
            {"weekday": "thursday", "time": "09:00", "fr": "Piano", "en": "Piano"},
            {"date": "2026-11-25", "time": "", "fr": "Journée pyjama", "en": "Pyjama day"},
            {"date": "2026-11-25", "time": "07:30", "fr": "Autobus tôt", "en": "Early bus"}]}
        events = mb.events_for(agenda, "albie", DATE)
        self.assertEqual([e["en"] for e in events], ["Early bus", "Swimming", "Pyjama day"])
        self.assertEqual(mb.events_for(agenda, "juju", DATE), [])
        with self.assertRaises(ValueError):
            mb.events_for({"albie": [{"date": "2026-11-25", "time": "8:15", "fr": "x", "en": "x"}]}, "albie", DATE)


def entry(owner, title, start_date, end_date=None, start=None, end=None, layer="kids"):
    """An entry shaped like the Ben hub's /api/calendar/view (planner.mjs buildView). Test titles only."""
    end_date = end_date or start_date
    dates, day = [], dt.date.fromisoformat(start_date)
    while day <= dt.date.fromisoformat(end_date):
        dates.append(day.isoformat())
        day += dt.timedelta(days=1)
    return {"layer": layer, "owner": owner, "title": title, "allDay": start is None, "start": start, "end": end,
            "startDate": start_date, "endDate": end_date, "dates": dates}


class Calendar(unittest.TestCase):
    VIEW = {"entries": [
        entry("Kid", "Kid: test de maths", "2026-11-25"),
        entry("Kid", "Kid - Spectacle", "2026-11-25", start="2026-11-25T18:30", end="2026-11-25T20:00"),
        entry("Kid", "kiddo — journée pédagogique", "2026-11-25"),
        entry("Kid", "Congé des Fêtes", "2026-11-20", "2026-11-30"),
        entry("Kid", "Camp", "2026-11-24", "2026-11-26", start="2026-11-24T09:00", end="2026-11-26T16:00"),
        entry("Kid", "Kid: test de maths", "2026-11-25"),          # the same twice: said once
        entry("Kid", "Kid: demain", "2026-11-26"),
        entry("Other", "Other: piano", "2026-11-25"),
        entry("Kid", "Jay's shift", "2026-11-25", layer="shifts"),
    ]}

    def test_one_kid_one_day(self):
        events = mb.calendar_events(self.VIEW, "Kid", DATE, ["kiddo"])
        self.assertEqual(events, [
            {"time": "18:30", "fr": "Spectacle", "en": "Spectacle"},
            {"time": "", "fr": "Test de maths", "en": "Test de maths"},
            {"time": "", "fr": "Journée pédagogique", "en": "Journée pédagogique"},
            {"time": "", "fr": "Congé des Fêtes", "en": "Congé des Fêtes"},
            {"time": "", "fr": "Camp", "en": "Camp"},       # day two of a timed run: no start time
        ])
        self.assertEqual(mb.calendar_events(self.VIEW, "Nobody", DATE), [])

    def test_titles(self):
        self.assertEqual(mb.kid_title("Kid:", ["Kid"]), "Kid:")              # nothing left: the title as written
        self.assertEqual(mb.kid_title("kid: x\n", ["Kid"]), "X")
        self.assertEqual(len(mb.kid_title("x" * 300, [])), mb.MAX_TITLE)

    def test_spoken_and_size(self):
        events = mb.calendar_events(self.VIEW, "Kid", DATE, ["kiddo"])
        fr = mb.render(mb.compose(KID, DATE, weather(), events, "fr", []), "fr", True)
        self.assertIn("à dix-huit heures trente, Spectacle; Test de maths", fr)
        en = mb.render(mb.compose(KID, DATE, weather(), events, "en", []), "en", False)
        self.assertIn("On the agenda today: at 6:30 pm, Spectacle; Test de maths", en)
        # The most a brief can carry: MAX_EVENTS titles at full length, all in the speech with every tier, under 4 KB.
        big = [{"time": "08:15", "fr": "é" * mb.MAX_TITLE, "en": "é" * mb.MAX_TITLE}] * mb.MAX_EVENTS
        with tempfile.TemporaryDirectory() as out:
            real_synthesize = mb.synthesize
            mb.synthesize = lambda spoken, lang, mp3, work: len(spoken) / 15.0  # Piper speaks about 15 characters a second
            try:
                brief, _ = mb.build_brief(KID, DATE, weather(), big, out, Path(out))
            finally:
                mb.synthesize = real_synthesize
        self.assertEqual(brief["events"][0]["en"], "")   # the same title in both: stored once
        size = len(json.dumps({**brief, "version": "00000000"}, ensure_ascii=False, separators=(",", ":")).encode())
        self.assertLess(size, mb.MAX_BRIEF_BYTES)

    def test_saved_view_file(self):
        with tempfile.NamedTemporaryFile("w", suffix=".json", delete=False) as f:
            json.dump(self.VIEW, f)
        self.assertEqual(mb.fetch_calendar(f.name, DATE), self.VIEW)
        Path(f.name).unlink()



class SchoolDays(unittest.TestCase):
    """Smart alarms' table from the calendar view (docs/smart-alarms.md)."""
    MON = dt.date(2026, 12, 21)

    def view(self, *entries):
        return {"entries": [{"layer": "kids", "owner": "Albert", "allDay": True, **e} for e in entries]}

    def test_week(self):
        v = self.view(
            {"title": "Albert - journee pedagogique - service de garde", "dates": ["2026-12-23"]},
            {"title": "Congé des Fêtes — école fermée", "dates": ["2026-12-24", "2026-12-25", "2026-12-26", "2026-12-27", "2026-12-28"]},
            {"title": "Dernier jour: inscription a la journee pedagogique du 9 mars", "dates": ["2026-12-22"]},
            {"title": "Albert: sortie (autobus 7h15)", "allDay": False, "start": "2026-12-22T07:15:00", "dates": ["2026-12-22"]},
            {"title": "Albert: piano", "allDay": False, "start": "2026-12-21T16:00:00", "dates": ["2026-12-21"]},
            {"title": "Journée pédagogique", "owner": "Julien", "dates": ["2026-12-21"]},
        )
        t = mb.school_days(v, "Albert", self.MON, "08:00", days=10, names=["Albert"])
        self.assertEqual(t["from"], "2026-12-21")
        self.assertEqual(t["days"], "SSGNNWWNSS", "a deadline about a ped day is not one; Julien's entries aren't Albert's")
        self.assertEqual(t["shift"], {"2026-12-22": 45}, "a 7:15 trip, school at 8:00; 16:00 piano moves nothing")
        self.assertEqual(t["why"], [
            {"from": "2026-12-23", "to": "2026-12-23", "fr": "Journee pedagogique - service de garde", "en": ""},
            {"from": "2026-12-24", "to": "2026-12-28", "fr": "Congé des Fêtes — école fermée", "en": ""},
        ], "one line for the break, across its weekend")

    def test_no_school_start_no_shift_and_caps(self):
        v = self.view({"title": "Tournoi", "allDay": False, "start": "2026-12-21T04:00:00", "dates": ["2026-12-21"]})
        self.assertEqual(mb.school_days(v, "Albert", self.MON, None, days=3)["shift"], {})
        self.assertEqual(mb.school_days(v, "Albert", self.MON, "08:00", days=3)["shift"], {"2026-12-21": 180})

    def test_congé_beats_daycare_and_reason_is_cut(self):
        v = self.view({"title": "Conge " + "x" * 80, "dates": ["2026-12-21"]},
                      {"title": "Journée pédagogique, service de garde", "dates": ["2026-12-21", "2026-12-22"]})
        t = mb.school_days(v, "Albert", self.MON, None, days=3)
        self.assertEqual(t["days"], "NGS")
        self.assertLessEqual(len(t["why"][0]["fr"]), 60)

    def test_full_year_fits_the_server_limit(self):
        t = mb.school_days({"entries": []}, "Albert", self.MON, None)
        self.assertEqual(len(t["days"]), 366)
        self.assertLess(len(json.dumps({"version": "00000000", **t}).encode()), 12 * 1024)

if __name__ == "__main__":
    unittest.main()
