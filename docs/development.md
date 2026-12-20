# How Koi renders the pond

[Back to setup](../README.md) · [Build rules](../Makefile) · [Simulation tests](../tests/test_swim.c)

## From a tail stroke to a reflection

1. [Swimming](../src/swim.h) advances in 1/120-second steps. Each fish
   chooses a target, avoids neighbours, changes speed and flexes a spine of
   14 segments. Pond coordinates run from 0 to 1 with the origin at top left.
2. [Excursions](../src/excursion.h) use independent timers. A fish needs
   enough space past the bank to turn. A tail flick inside the pond sends a
   small impulse, while an arriving fish sends a stronger one from the point
   where its nose crosses the edge.
3. [Water](../src/water.h) propagates those impulses at 60 Hz on an 80 × 80
   grid. Mirrored borders reflect waves back into the pond. Damping lets
   overlapping ripples fade.
4. [The pond shader](../shaders/pond.frag) uses the slope of that surface to
   shift reflections and refract the fish. It writes colour and stroke shape
   to separate textures. The pond uses up to 112 × 112 cells. `KOI_CELLS` raises that cap and
   `KOI_PITCH` sets how many physical pixels a cell is drawn across, so
   `make CPPFLAGS="-DKOI_CELLS=1024 -DKOI_PITCH=2"` gives a finer pond.
   `KOI_FISH` scales the fish as a percentage of their stock length.
5. [The final pass](../shaders/dots.frag) resolves each stroke at the output
   resolution. Increasing the window scale keeps the same composition and
   adds pixels to the strokes.

[Flight](../src/flight.h) supplies the lily pad positions to both the renderer
and the dragonfly. Its path straightens as it lands, so the body stays aligned
with the final approach.

## Where to make changes

| Goal | Start here |
| --- | --- |
| Adjust the times of day or colour transitions | `update_lighting` in [src/koi.c](../src/koi.c) and the light calculations in [pond.frag](../shaders/pond.frag) |
| Change trip frequency or return speed | `reset_events`, `begin_trip` and `travel` in [src/excursion.h](../src/excursion.h) |
| Adjust wave decay | `propagate` in [src/water.h](../src/water.h) |
| Trace desktop layout and performance | `open_desktop`, `configure_grid`, `draw_areas` and `present` in [src/koi.c](../src/koi.c) |

Keep the GLSL uniform array sizes in sync with the C constants for fish,
joints and pads. Run `make` after a shader edit. The build embeds both
shaders and generates the Wayland bindings under `build/`.

Koi keeps one surface in place. It shades the pond and small rectangles
around animals crossing the banks, and submits changed regions to EGL when
supported. Frame callbacks pace the renderer. The simulation pauses when
the compositor withholds callbacks. Use `./koi --stats` to inspect the
renderer, canvas dimensions, frame rate and client CPU time.

## Test a change

Run from the repository root.

```sh
make test         # simulation only
make snapshots    # four PNG renders under build/
make check        # both suites
```

The simulation covers 20 seeds across five layouts, each for ten simulated
minutes. It checks coverage, joint lengths, reproducibility, overlapping
trips, simultaneous returns, ripple timing, reflection, decay and dragonfly
landings. PNG checks exercise both shaders at multiple sizes. They need a
surfaceless EGL driver. For software rendering on Mesa, use
`LIBGL_ALWAYS_SOFTWARE=1 make check`.

For a live integration test, install Sway and Mesa's software renderer and
run the following as a regular user.

```sh
make
sh tests/wayland.sh
```

The script starts a private headless Sway server, checks the advertised
protocols and verifies that both full desktop and square-only modes present
multiple frames. It uses a temporary runtime directory and shuts down the
test display on exit. It does not read your Sway configuration.

[GitHub Actions](../.github/workflows/check.yml) runs these checks with GCC
and Clang and exercises installation and removal under a temporary prefix.
To change compilers locally, run `make clean` before `make CC=clang check`.

## Packaging

```sh
make
make install PREFIX=/usr DESTDIR="$PWD/build/package"
```

This stages `build/package/usr/bin/koi`. The binary links to the system
Wayland, EGL, OpenGL ES, PNG and math libraries. It does not need any files
from the source directory at runtime. Keep generated bindings, executables,
recordings and test renders out of commits.
