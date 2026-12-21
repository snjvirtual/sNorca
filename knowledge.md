# knowledge.md — sNorca

Persistent project knowledge. Keep this updated with every change that matters.

## Origin
- Upstream: https://github.com/Snapmaker/OrcaSlicer
- Baseline commit imported: 4e2cec3ab81a332c18b27d05e69ddbc63438189a (HEAD of default branch at import time)
- Our repo: snjvirtual/sNorca

## Goal
Add extra functionality to this slicer (see the list in the project thread):
1. Seam painting: brush and fill modes; "random" seam placement on a painted surface. (Check whether upstream already supports seam painting.)
2. Ironing on painted top surfaces: any top surface, not just the topmost, and not all top-facing surfaces.
3. Fuzzy skin print speed settable independently of perimeter and small-perimeter speeds.
Also: point update checks at this repo's releases, and make installs coexist with the official app on Windows, macOS and Linux.

## Build
- See the upstream CLAUDE.md / build scripts in this repo.
- Every commit must produce compiled builds for macOS, Windows and Linux.

## Status
- Baseline imported. Update check (VERSION_CHECK_URL in AppConfig.cpp) now points at snjvirtual/sNorca. Not compile-tested yet. Our repo has no releases yet, so the check finds nothing until one is published.
- No features implemented yet.
