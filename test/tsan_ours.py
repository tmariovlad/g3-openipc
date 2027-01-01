#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later
"""Of a log of the thread sanitizer: the races between two places of our own programs (service/), not those of a test's fake.

usage: tsan_ours.py LOG
"""
import re
import sys

with open(sys.argv[1], encoding="utf-8", errors="replace") as f:
    text = f.read()
assert "refreshes: " in text, text[-3000:]  # it ran to its end
if "panel: locked to the camera" not in text:
    print("tsan_ours: the panel was never locked, a part of the program did not run: is the computer so busy?")
reports = [r.split("==================")[0] for r in text.split("WARNING: ThreadSanitizer: data race")[1:]]
ours = []
for r in reports:
    where = re.findall(r"^ +#0 (.*)", r, re.M)[:2]  # the innermost function of each of the two accesses, which come first
    if len(where) == 2 and all("service/" in w for w in where):
        ours.append(r)
print(f"tsan_ours: {len(reports)} reports, {len(ours)} of them about our own programs")
if ours:
    print("\n".join(ours[:5]))
    sys.exit(1)
