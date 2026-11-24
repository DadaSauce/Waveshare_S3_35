#!/usr/bin/env python3
"""
make_voice_clips.py - ClockNest's spoken answers, recorded with macOS `say`.

ClockNest (Waveshare ESP32-S3 3.5") answers "What time is it?" and
"Is the Nest on?" by stringing short clips together:
    "It's" + "fourteen" + "twenty-three"
    "The Nest is on" + "heating to" + "sixty-eight" + "degrees"
The ESP32's own speech engine only speaks Chinese, so the English clips are
made here once, on a Mac, and copied to the SD card's /voice folder.

Run (on the Mac):
    python3 make_voice_clips.py                  # voice Daniel (British male), into ./voice
    python3 make_voice_clips.py -v Samantha      # another voice
    python3 make_voice_clips.py -o /Volumes/SD   # straight onto the card (makes /voice there)
    say -v '?'                                   # list the voices on this Mac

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
}


def main():
    ap = argparse.ArgumentParser(description="Record ClockNest's voice clips with macOS say.")
    ap.add_argument("-v", "--voice", default="Daniel", help="macOS voice (default Daniel, British male)")
    ap.add_argument("-o", "--out", default=".", help="folder to put the 'voice' folder in (default: here)")
    ap.add_argument("-r", "--rate", type=int, default=0, help="speaking rate, words per minute (default: the voice's own)")
    a = ap.parse_args()

    if sys.platform != "darwin":
        sys.exit("This needs a Mac (it uses the 'say' command).")
    out = os.path.join(a.out, "voice")
    os.makedirs(out, exist_ok=True)

    clips = dict(PHRASES)
    for n in range(100):
        clips["n%02d" % n] = words(n)

    for i, (name, text) in enumerate(sorted(clips.items()), 1):
        path = os.path.join(out, name + ".wav")
        cmd = ["say", "-v", a.voice, "-o", path, "--file-format=WAVE", "--data-format=LEI16@24000"]
        if a.rate:
            cmd += ["-r", str(a.rate)]
        cmd.append(text)
        subprocess.run(cmd, check=True)
        print("\r%3d / %d  %-14s %s" % (i, len(clips), name, text) + " " * 20, end="", flush=True)
    print("\nDone: %d clips in %s - copy the 'voice' folder to the SD card's root." % (len(clips), out))


if __name__ == "__main__":
    main()
