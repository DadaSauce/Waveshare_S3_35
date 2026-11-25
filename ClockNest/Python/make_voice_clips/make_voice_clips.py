#!/usr/bin/env python3
"""
make_voice_clips.py - ClockNest's spoken answers, recorded with macOS `say`.

ClockNest (Waveshare ESP32-S3 3.5") answers "What time is it?" and
"Is the Nest on?" out loud by joining short clips (voice/*.wav, ~116 files,
~3 MB):  "It's" + "fourteen" + "twenty-three",
         "The Nest is on," + "heating to" + "sixty-eight" + "degrees."
Optional (--sentences): whole sentences that ClockNest plays instead when
they're on the card - smoother, but ~1,800 more files (~150 MB):
    voice/time/t1423.wav          "It's fourteen twenty-three."   (all 1440 minutes)
    voice/nest/heating_to_68.wav  "The Nest is on, heating to sixty-eight degrees."
The ESP32's own speech engine only speaks Chinese, so the English clips are
made here once, on a Mac, and copied to the SD card's /voice folder.
For a natural sound use an Enhanced / Premium voice (see below).

Run (on the Mac):
    python3 make_voice_clips.py                  # voice Daniel (British male), into ./voice
    python3 make_voice_clips.py -v "Jamie (Premium)"   # a better voice (download it first:
                                                 #  System Settings > Accessibility > Spoken
                                                 #  Content > System voice > Manage Voices)
    python3 make_voice_clips.py --sentences      # also the whole sentences (~150 MB)
    python3 make_voice_clips.py -o /Volumes/SD   # straight onto the card (makes /voice there)
    say -v '?' | grep en_GB                      # British voices on this Mac

Output: WAV, 16-bit mono, 24 kHz (ClockNest doubles it to 48 kHz).
Then copy the voice folder to the root of the SD card (Settings > SD Card >
USB DRIVE puts the card on the Mac as a disk).
Needs only macOS (say) and Python 3 - nothing to install.
"""
import argparse
import os
import subprocess
import sys

ONES = ["zero", "one", "two", "three", "four", "five", "six", "seven", "eight", "nine",
        "ten", "eleven", "twelve", "thirteen", "fourteen", "fifteen", "sixteen",
        "seventeen", "eighteen", "nineteen"]
TENS = ["", "", "twenty", "thirty", "forty", "fifty", "sixty", "seventy", "eighty", "ninety"]


def words(n):
    """0-99 in words: 7 -> seven, 42 -> forty-two."""
    if n < 20:
        return ONES[n]
    t, o = divmod(n, 10)
    return TENS[t] + ("-" + ONES[o] if o else "")


# file name (no .wav) -> what is said. ClockNest builds the answers from these:
#   time:  its + hour + minute        hour 0 = n00, 1-9 = oh + nNN, 10-23 = nNN
#                                     minute 0 = hundred, 1-9 = oh + nNN, else nNN
#   Nest:  nest_on + heating_to / cooling_to / heat_set / cool_set + temp + degrees
#          nest_on + auto_between + temp + and + temp + degrees
#          nest_off (+ eco)   |   nest_unknown   |   nest_not_set
#   temp:  nNN, or nNN + point + n05 for half degrees (Celsius)
PHRASES = {
    "its": "It's",
    "oh": "oh",
    "hundred": "hundred",
    "point": "point",
    "and": "and",
    "degrees": "degrees.",
    "nest_on": "The Nest is on,",
    "nest_off": "The Nest is off.",
    "eco": "It's in eco mode.",
    "heating_to": "heating to",
    "cooling_to": "cooling to",
    "heat_set": "heat mode, set to",
    "cool_set": "cool mode, set to",
    "auto_between": "auto mode, between",
    "nest_unknown": "I don't have a reading from the Nest yet.",
    "nest_not_set": "The Nest isn't set up.",
    # voice commands (ClockNest 1.7)
    "alarm_on": "Alarm on, set for",
    "alarm_off": "Alarm off.",
    "chime_on": "Chime on.",
    "chime_off": "Chime off.",
    "heat_on": "Heat on, set to",
    "ac_on": "A C on, set to",
    "heat_set_to": "Heat set to",
    "ac_set_to": "A C set to",
    "heat_already_off": "The heat is already off.",
    "ac_already_off": "The A C is already off.",
    "nest_turned_off": "Nest off.",
    "eco_on": "Eco on.",
    "inside": "Inside it's",
    "outside": "outside",
    "degrees_c": "degrees,",
    "minus": "minus",
    "today": "Today,",
    "tomorrow": "Tomorrow,",
    "high": "high",
    "low": "low",
    "no_weather": "I don't have the weather yet.",
    "sorry": "Sorry, I don't have the answer to your question.",
}

DAYS = ["Sunday", "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday"]
MONTHS = ["January", "February", "March", "April", "May", "June", "July", "August",
          "September", "October", "November", "December"]
ORD = ["", "first", "second", "third", "fourth", "fifth", "sixth", "seventh", "eighth", "ninth",
       "tenth", "eleventh", "twelfth", "thirteenth", "fourteenth", "fifteenth", "sixteenth",
       "seventeenth", "eighteenth", "nineteenth", "twentieth"]
# weather conditions as ClockNest shows them (wxText); file name = c_ + lower case, spaces and
# commas -> _ (e.g. "Storm, hail" -> c_storm_hail)
CONDITIONS = ["Clear", "Mostly clear", "Partly cloudy", "Overcast", "Fog", "Drizzle",
              "Freezing drizzle", "Light rain", "Rain", "Heavy rain", "Freezing rain",
              "Light snow", "Snow", "Heavy snow", "Snow grains", "Showers", "Snow showers",
              "Thunderstorm", "Storm, hail"]


def ordinal(n):
    """1-31: first ... thirty-first."""
    if n <= 20:
        return ORD[n]
    t, o = divmod(n, 10)
    if o == 0:
        return {2: "twentieth", 3: "thirtieth"}[t]
    return TENS[t] + "-" + ORD[o]


def cond_name(c):
    return "c_" + c.lower().replace(", ", "_").replace(" ", "_")


def calendar_clips():
    out = {}
    for i, d in enumerate(DAYS):
        out["d_" + d.lower()] = d + "."
    for i, m in enumerate(MONTHS):
        out["m_" + m.lower()] = m
    for n in range(1, 32):
        out["o%02d" % n] = ordinal(n) + ","
    for y in range(2025, 2041):
        out["y%d" % y] = "twenty " + words(y - 2000) + "."
    for c in CONDITIONS:
        out[cond_name(c)] = c + ","
    return out


def time_text(h, m):
    """24-hour, British style: oh nine oh five / fourteen hundred / zero twenty."""
    hs = ("oh " + ONES[h]) if 1 <= h <= 9 else words(h)
    ms = "hundred" if m == 0 else (("oh " + ONES[m]) if m <= 9 else words(m))
    return "It's %s %s." % (hs, ms)


def temp_text(v):
    """68 -> sixty-eight; 21.5 -> twenty-one point five."""
    w, half = int(v), (v - int(v)) >= 0.5
    return words(w) + (" point five" if half else "")


def temp_name(v):
    w, half = int(v), (v - int(v)) >= 0.5
    return "%d_5" % w if half else "%d" % w


def sentences():
    """name (with subfolder) -> sentence."""
    out = {}
    for h in range(24):
        for m in range(60):
            out["time/t%02d%02d" % (h, m)] = time_text(h, m)
    temps = list(range(45, 91))                               # Fahrenheit: whole degrees
    temps += [x / 2 for x in range(14, 65)]                   # Celsius 7-32, halves
    kinds = {"heating_to": "heating to", "cooling_to": "cooling to",
             "heat_set": "heat mode, set to", "cool_set": "cool mode, set to"}
    for k, say in kinds.items():
        for t in temps:
            out["nest/%s_%s" % (k, temp_name(t))] = "The Nest is on, %s %s degrees." % (say, temp_text(t))
    out["nest/off"] = "The Nest is off."
    out["nest/off_eco"] = "The Nest is off. It's in eco mode."
    return out


def main():
    ap = argparse.ArgumentParser(description="Record ClockNest's voice clips with macOS say.")
    ap.add_argument("-v", "--voice", default="Daniel", help="macOS voice (default Daniel, British male)")
    ap.add_argument("-o", "--out", default=".", help="folder to put the 'voice' folder in (default: here)")
    ap.add_argument("-r", "--rate", type=int, default=0, help="speaking rate, words per minute (default: the voice's own)")
    ap.add_argument("--sentences", action="store_true", help="also record whole sentences (~1,800 files, ~150 MB)")
    a = ap.parse_args()

    if sys.platform != "darwin":
        sys.exit("This needs a Mac (it uses the 'say' command).")
    out = os.path.join(a.out, "voice")
    for sub in ("", "time", "nest") if a.sentences else ("",):
        os.makedirs(os.path.join(out, sub), exist_ok=True)

    clips = dict(PHRASES)
    for n in range(100):
        clips["n%02d" % n] = words(n)
    clips.update(calendar_clips())
    if a.sentences:
        clips.update(sentences())

    for i, (name, text) in enumerate(sorted(clips.items()), 1):
        path = os.path.join(out, name + ".wav")
        cmd = ["say", "-v", a.voice, "-o", path, "--file-format=WAVE", "--data-format=LEI16@24000"]
        if a.rate:
            cmd += ["-r", str(a.rate)]
        cmd.append(text)
        subprocess.run(cmd, check=True)
        print("\r%4d / %d  %-22s %s" % (i, len(clips), name, text) + " " * 20, end="", flush=True)
    print("\nDone: %d clips in %s - copy the 'voice' folder to the SD card's root." % (len(clips), out))


if __name__ == "__main__":
    main()
