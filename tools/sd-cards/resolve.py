"""resolve.py: Spotify playlist embed pages (DATA/spotify/*.html) -> DATA/playlists.json, plus one YouTube Music match per song (DATA/matches.json).

Songs added by hand (keys not starting spotify:, such as Jay's Suno songs) stay at the end of their
list. Only songs without a match yet are looked up, so a rerun after a playlist change is quick.
"""
import os, sys, re, json, unicodedata, difflib
from pathlib import Path
from ytmusicapi import YTMusic

DATA = Path(os.environ.get("CARDPUTER_MUSIC_DATA", Path.home() / ".local/share/cardputer-music"))
sp = DATA
def norm(s):
    s = unicodedata.normalize("NFKD", s.lower()); s = "".join(c for c in s if not unicodedata.combining(c))
    return re.sub(r"[^a-z0-9а-я ]+", " ", s).split()
old = json.loads((sp / "playlists.json").read_text()) if (sp / "playlists.json").exists() else {"lists": {}, "songs": {}}
lists, songs = {}, {}
# names.json (optional): {"<playlist id>": "<Kid>"} when the Spotify name is not the kid's Navidrome login
# (the Cardputer mirrors the playlist named after its login).
names = json.loads((sp / "names.json").read_text()) if (sp / "names.json").exists() else {}
for f in sorted((sp / "spotify").glob("*.html")):
    d = json.loads(re.search(r'<script id="__NEXT_DATA__"[^>]*>(.*?)</script>', f.read_text(), re.S).group(1))
    e = d["props"]["pageProps"]["state"]["data"]["entity"]
    keys = []
    for t in e["trackList"]:
        k = t["uri"]; keys.append(k)
        songs[k] = {"artists": t["subtitle"], "title": t["title"], "ms": t["duration"], "explicit": t["isExplicit"]}
    name = names.get(f.stem, e["name"])
    extra = [k for k in old["lists"].get(name, []) if not k.startswith("spotify:")]
    for k in extra: songs[k] = old["songs"][k]
    lists[name] = keys + extra
(sp / "playlists.json").write_text(json.dumps({"lists": lists, "songs": songs}, ensure_ascii=False, indent=1))
yt = YTMusic()
out = json.loads((sp / "matches.json").read_text()) if (sp / "matches.json").exists() else {}
for k, s in songs.items():
    if k in out or not k.startswith("spotify:"): continue
    want = s["ms"] / 1000; tw = set(norm(s["title"])); aw = set(norm(s["artists"]))
    best = None
    for r in yt.search(f'{s["artists"].split(",")[0]} {s["title"]}', filter="songs", limit=10)[:8]:
        if not r.get("videoId"): continue
        ra = " ".join(a["name"] for a in r.get("artists") or [])
        ts = difflib.SequenceMatcher(None, " ".join(norm(s["title"])), " ".join(norm(r["title"]))).ratio()
        as_ = len(aw & set(norm(ra))) / max(1, len(set(norm(s["artists"].split(",")[0]))))
        dd = abs((r.get("duration_seconds") or 0) - want)
        score = ts * 2 + min(as_, 1) * 1.5 - min(dd, 60) / 15 - (0.5 if bool(r.get("isExplicit")) != s["explicit"] else 0)
        cand = {"videoId": r["videoId"], "yt_title": r["title"], "yt_artists": ra, "yt_s": r.get("duration_seconds"), "dd": round(dd), "ts": round(ts, 2), "score": round(score, 2), "yt_explicit": r.get("isExplicit")}
        if not best or score > best["score"]: best = cand
    out[k] = {**s, "match": best}
    m = best or {}
    print(f'{m.get("score","--"):>5} dd={m.get("dd","-"):>3}  {s["artists"][:30]} - {s["title"][:40]}  =>  {m.get("yt_artists","")[:30]} - {m.get("yt_title","")[:40]}', flush=True)
(sp / "matches.json").write_text(json.dumps(out, ensure_ascii=False, indent=1))
