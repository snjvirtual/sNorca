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
- For now Sanji compiles macOS only, on their own Mac, with build_release_macos.sh. Threads do not need to compile. Windows and Linux come with the final version.
- App identity: "Snapmaker Orca Mod", bundle file Snapmaker_Orca_Mod.app, so it installs beside the official app on macOS. Windows and Linux side-by-side naming is not checked yet.

## Features
- Update check points at this repo's releases. No releases are published yet.
- Seam paint: brush and fill tools. Sanji's rule: no seams outside the paint on any layer with painted area. On such layers, in every seam mode, loops crossing the paint take a random point on it, walls behind them follow that seam, and loops that cannot reach the paint (inner surfaces, holes) take their point nearest to it. Other layers follow the configured mode (SeamPlacer.cpp: pick_painted_seam_point, painted_layer_seam).
- Fuzzy skin speed: setting fuzzy_skin_speed (0 = off). It applies to the whole wall loop that has fuzzy skin, including an unpainted part of a partly painted loop.
- Painted ironing: ironing_facets on ModelVolume, gizmo GLGizmoIroning, 3MF attribute paint_ironing, slicing in PrintObject::ironing() and Layer::make_ironing(). Painted areas use the ironing settings even when ironing type is none, and need at least one top shell layer. Paint is dropped by mesh repair and similar operations.

## Verification
- Fuzzy skin speed and painted ironing have not been compiled or tested yet.
