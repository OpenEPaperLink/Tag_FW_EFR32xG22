#!/usr/bin/env python3
"""Write the OEPL2 release manifest (OEPL2_Protocol spec/10 "Release manifest") for OEPL2 update files.

Usage: make_manifest.py oepl2-<chip>-<build>-<VERSION>.bin ... > manifest.json

Chip, build and version come from the file name (spec/10 "File names"); the build and version are checked
against the OEPL2 marker inside the file (OEPL2-FW/<build>/<version>, the GBL metadata). The URLs are
relative: the manifest sits next to the files in the release.
"""
import hashlib
import json
import os
import re
import sys

files = []
for path in sys.argv[1:]:
    name = os.path.basename(path)
    m = re.fullmatch(r"oepl2-([a-z0-9]+)-(.+)-([0-9A-F]{4})\.bin", name)
    if not m:
        sys.exit(f"{name}: not named oepl2-<chip>-<build>-<VERSION>.bin")
    chip, build, version = m.groups()
    data = open(path, "rb").read()
    if f"OEPL2-FW/{build}/{version}\0".encode() not in data:
        sys.exit(f"{name}: no marker OEPL2-FW/{build}/{version} in the file")
    files.append({
        "url": name,
        "sha256": hashlib.sha256(data).hexdigest(),
        "size": len(data),
        "kind": "tag",
        "chip": chip,
        "build": build,
        "ota_type": f"oepl2-{chip}-{build}",
        "version": version,
        "requires": {"protocol": 2},
    })
json.dump({"schema": 1, "files": files}, sys.stdout, indent=2)
print()
