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
- Seam paint: brush and fill tools. All our seam placement changes live in the seam position mode "Smart Random" (spSmartRandom, config value smart_random). Every other mode, including Random, treats seam paint as upstream does. Smart Random is Random, except on layers with painted area, per loop: (1) random inside the paint, walls behind follow, (2) fuzzy skin, (3) sharp corner (90 degrees or more), (4) nearest to the paint (SeamPlacer.cpp: pick_painted_seam_point, painted_layer_seam).
- Fuzzy skin speed: setting fuzzy_skin_speed (0 = off). It applies to the whole wall loop that has fuzzy skin, including an unpainted part of a partly painted loop.
- Painted ironing: ironing_facets on ModelVolume, gizmo GLGizmoIroning, 3MF attribute paint_ironing, slicing in PrintObject::ironing() and Layer::make_ironing(). Painted areas use the ironing settings even when ironing type is none, and need at least one top shell layer. Paint is dropped by mesh repair and similar operations.
- (Branch continuous-outer-wall, experimental) Setting continuous_outer_wall, off by default. Even layers print walls outer to inner then infill, odd layers infill then inner to outer (LayerRegion::make_perimeters and GCode.cpp). Where the outer wall ending an odd layer starts the next layer, there is no retraction or travel and the wall ramps up over 10 mm like a scarf (GCode::extrude_loop, change_layer). Disabled with more than one filament, a wipe tower, spiral vase, or custom layer G-code that moves the head. Not compiled or tested yet.

## Verification
- Fuzzy skin speed and painted ironing have not been compiled or tested yet.
