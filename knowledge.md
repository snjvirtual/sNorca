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
- Surface textures: paint a relief on any surface, up to 8 textures per object (gizmo GLGizmoSurfaceTexture, after the ironing paint in the toolbar). 23 patterns plus imported images.
  - Engine: src/libslic3r/Feature/SurfaceTexture, the same files in both mods. SurfaceTexture.cpp has the patterns, the mapping and the preview mesh; SurfaceTextureSlicing.cpp applies the relief.
  - Data: paint in texture_facets on ModelVolume (state = texture slot, 3MF attribute paint_texture). Settings in the object option surface_textures, one text with all slots; images are packed into it, reduced to 256 px.
  - Seamless: a wall that goes all the way around is unrolled by arc length, and size and rotation are nudged so that a whole number of repeats fits.
  - Slicing: the relief changes the slices at the end of PrintObject::slice(), so all walls and infill follow it. Walls move along their normal. Flat tops are cut in layer steps. Faces that look down stay smooth. The first layer stays smooth unless asked.
  - Supports: overhangs that exist only because of the relief are added to the support blockers (append_texture_overhangs).
  - Speed: a texture can have its own speed for the outer wall and top surface (ExtrusionPath::texture_speed). Overhang slowdown still applies.

## Printer control for AI models (tools/slicer-mcp)

A Python MCP server, not part of the slicer build. It slices through either mod's
command line, talks to the Snapmaker U1 (Moonraker) and Bambu printers (LAN mode),
reads their cameras, and includes a chat loop for local models. Print start,
resume and cancel need a person's approval. Setup: tools/slicer-mcp/README.md.

## AI connector

The app can serve MCP on 127.0.0.1 (Help > AI Connector), off by default.
`src/slic3r/Utils/McpServer.*` is the protocol server (same file in both mods),
`src/slic3r/GUI/McpConnector.*` holds the tools. See docs/ai-connector.md.

## Verification
- Fuzzy skin speed and painted ironing have not been compiled or tested yet.
- Surface textures (2027-01-01): built and tried on Linux, tests in tests/fff_print/test_surface_texture.cpp pass (run fff_print_tests "[SurfaceTexture]"). Not built on the Mac yet, nothing printed yet.
