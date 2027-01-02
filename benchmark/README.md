# Metal RT orbit benchmark

This is the reproducible workload behind the table in the repository README.
It renders a deterministic procedural scene at 1920×1080 while the camera
orbits, which exercises the path tracer's scene updates instead of measuring a
static image alone.

Run it from the repository root after building the Apple Silicon editor:

```bash
./benchmark/RUN\ BENCHMARK.command
```

The runner prefers a release-package `Godot Metal RT.app`; otherwise it uses
`bin/godot.macos.editor.arm64`. Set `GODOT_METAL_RT_BIN` to test another binary.
All generated CSVs, system reports, and raw logs go under `benchmark-results/`
and are ignored by Git.

For a short validation pass rather than the full 18-run matrix:

```bash
GODOT_BENCHMARK_QUICK=1 ./benchmark/RUN\ BENCHMARK.command
```

Please include machine model, chip, macOS, source commit, exact configuration,
and a concise result table when submitting a benchmark PR. Do not add binaries,
`.godot/`, or raw logs.

### Check timing before comparing GPU changes

The orbit uses simulation delta for camera motion. Wall-time samples and
throughput use the same monotonic clock boundaries after warm-up. For a
sanity check run with `--fixed-fps 10` and `GODOT_PERF_NO_ORBIT=1`. A fixed
simulation step used to force the reported percentiles to 100 ms even when
the renderer was much faster. The mean wall time in ms multiplied by the
reported average FPS should be about 1000 within printing precision.

Record the viewport and scale alongside the display size. These timings
represent process intervals. Use a presentation trace to count displayed
frames. Keep captures and GPU validation separate from timed trials.

### Separate the Metal trace and denoiser guide encoders

On debug-enabled builds with stage-boundary counter sampling, use the
following command from the repository root. Leave counters disabled in
timing comparisons. Repeat without the alpha cards, then without the
denoiser. Compare each change against the unchanged scene.

```sh
GODOT_MTL_RT_COUNTERS=1 GODOT_MTL_SYNC_MODE=none GODOT_PERF_NO_ORBIT=1 \
GODOT_PERF_MIXED_ALPHA=1 GODOT_PERF_DENOISER=2 GODOT_PERF_SPP=1 \
GODOT_PERF_BOUNCES=2 GODOT_PERF_MEASURE_FRAMES=48 \
bin/godot.macos.editor.arm64 --path benchmark --resolution 1280x720 \
    --rendering-driver metal --rendering-method forward_plus --disable-vsync
```

The diagnostic attaches Metal counter samples to compute encoders before
the pipeline is known. It prints one `METAL_RT_ENCODER` record per completed
encoder that dispatched rays. Width and height identify its first dispatch.
Start and duration are GPU timestamp values in nanoseconds on the tested
M2 Pro. Check the time base against wall time when porting this probe.
Slots are local to a command buffer and can change after warm-up. Sort by
start time. In this one-view scene the renderer submits the path tracer,
then a separate guide encoder when MetalFX is enabled. With the denoiser
disabled there should be one tracing encoder per frame. An encoder can
contain multiple dispatches. A missing sample has unknown cost.

Reads happen after completion without a synchronous GPU wait. Sampling
can change scheduling. Encoder spans may overlap and exclude presentation.
Use Instruments for queue behavior and verify display cadence independently.

Redirect both output streams to a fresh log file. Analyze a single
constant-size view with the expected draw count, including warm-up.

```sh
python3 benchmark/trace_counters.py run.log --frames 138 --warmup 90 --guides
```

Omit `--guides` for the raw tracer. The reader checks for adjacent slot
pairs, complete coverage and one size. Do not feed it a multi-view run or
a log spanning configuration switches.

### Time the split compute path

The wavefront path has a trace and shade dispatch for each bounce.
When guides are enabled they run immediately after primary traversal.
The sequence repeats for every horizontal strip. Slot numbers restart at
command buffer boundaries. Use the same counter setup as above with
`GODOT_MTL_RT_WAVEFRONT=1`, one sample and verbose logging.

For a single 1080-line view with two continuation bounces and guides,
the following example expects 19 complete draws and skips the first 9.
Check that shader compilation has finished before the measured range.

```sh
python3 benchmark/trace_counters.py run.log --frames 19 --warmup 9 \
    --wavefront-bounces 2 --height 1080 --guides
```

Use the internal image height. The reader checks for active wavefront
dispatch, distinct GPU starts, consistent strip dimensions and a full
sequence of encoders. It adds durations across strips within each draw
before computing the median and p95. These times describe GPU work.
Measure elapsed frame intervals and presentation in a separate run with
counters disabled. The stage names assume the dispatch order in
`render_forward_clustered_pt.cpp` and one encoder per dispatch.

### Verify opaque traversal before timing it

Run the controlled comparison from the repository root on an arm64 Mac.

```sh
python3 tests/metal_rt/run_mac_rt_tests.py --stage caps --stage intersector-parity \
    --binary "$PWD/bin/godot.macos.editor.arm64" --artifact-dir "$PWD/bin/rt-parity"
```

Use a new artifact directory for each run. The two forced editor invocations
per fixture each use a temporary project without an editor cache. Their
logs must show native injection in one and eligibility only in the other.
Both can print "applied" during shader analysis. That word alone cannot
distinguish the two compiled paths. The comparison samples the fixture at
64 × 64 in a fixed viewport with bilinear scaling. This isolates the probes
from editor layout, overlays and temporal reconstruction. Keep the original
pixel tolerances and inspect the difference images and hashes.

The fixtures check geometry and material mutations. They cannot prove which
rays enter the opaque branch in a mixed production scene. Use a separate
run without validation to measure that scene. Record all overrides, chip,
build, internal resolution and presentation state with the result.

The two lanes may include identical contamination. Inspect the raw ID
images themselves as well as their difference. A grid, axis or gizmo can
introduce hundreds of colors into an otherwise flat ID image. The geometry
test uses layers 1 and 2 for the main objects and the negative-scale
visibility probe. The material scene uses only layer 1. Keep both capture
masks in sync with those fixture definitions.

### Isolate native shadow traversal on Metal

Run from the repository root with a Metal editor built with tests enabled.
Keep the executable under `bin/` so it can find the checked-in MSL fixtures.

```sh
bin/godot.macos.editor.arm64 --test --test-case='*[MetalRT]*' --test-case-exclude='*[GPU]*'
python3 tests/metal_rt/run_mac_rt_tests.py --stage caps --stage intersector-parity --parity-lane shadow
```

The default parity test still compares both native operations against queries.
The shadow test verifies injection of `opaque_shadows` and compares against the
same forced-query control with the original pixel limits. Both runs need
identical camera layers and a dedicated viewport. Keep the raw ID images.
A resampled editor view can blend IDs even when the geometry is unchanged.
The runner disables asynchronous shader compilation only in its disposable
parity projects. Otherwise a late shader swap can leave a white fallback in
one image at the fixed reload frame. The verifier checks the expected cyan
box in both images in addition to comparing the pixels. Keep asynchronous
reload coverage in the ordinary material test and check gameplay separately.

For a benchmark, start fresh processes with the variable below. Leave shader
validation and counters off for wall-time repeats. Use a separate counter run
to distinguish guide work from main tracing. Keep the same camera, sample
sequence, bounce limit, light settings and output resolution across runs.

| GODOT_MTL_RT_INTERSECTOR | Closest hit | Opaque shadow |
|---|---|---|
| unset | Device policy | Device policy |
| 0 | Query | Query |
| shadow | Query | Native where eligible |
| 1 | Native where eligible | Native where eligible |

The shadow option leaves the closest-hit query in place for camera and
secondary rays. It retains the mixed-scene fallback for alpha-tested hits.
The forced compute variant has a separate shader key. Cache validation
distinguishes partial and full native lowering even for material variants.

This is a profiling option. An M2 Pro test of a 175-instance cabin at
1280 × 720, one sample and two bounces measured 317.15 ms for the main
query encoder and 269.50 ms with the initial shadow-only prototype. The
guide medians were 23.21 and 22.93 ms. Each used 32 samples after 24
warmups. These scene-specific measurements do not predict mixed-scene
performance. Keep device defaults until mixed geometry, motion and a range
of GPUs have comparable coverage.

### Share the direct lighting query across emitter types

Hold traversal fixed while comparing the lighting shader. Directional,
omni and spot light samples retain their own proposal and distance rules.
Once the winning direction is known they rejoin before tracing visibility
and evaluating the diffuse and specular terms. This removes two divergent
call sites for expensive work. There is still one visibility test per
eligible lighting sample. Zero indirect gain can skip visibility at secondary
hits after the random pair has been consumed. Keep signed emitters, finite
lights, cutouts and smooth shadow origins in the test.

On an M2 Pro with a local development renderer and the same 175-instance
cabin, a fixed sample, no BLAS compaction and no counters, median draw
interval fell from 346.66 to 261.22 ms with queries forced in both runs.
The displayed readback differed by 0.060 mean absolute RGB code values on
a 0 to 255 scale. The raw readback after disabling denoising and history
differed at one pixel by at most eight channel levels. Enabling the separate
shadow option reduced the median interval to 223.83 ms with the same raw
pixels as the new query path. Filtered images showed greater variation.
Do not infer a general speedup or exact image equality from one scene.

The isolated build of the two patches passed the six geometry and four
material comparisons under Metal validation, including exact material IDs.
Those checks compare traversal modes with the same lighting shader. Repeat
the old versus new shader comparison separately on each target backend.

### Check the lifetime of denoiser guide bindings

Render a fixed camera with a lit box on the compute path. Use one sample,
two bounces and Metal API validation. Hold MetalFX denoising for 18 draws,
disable it for 18 and re-enable it for 18. Read back the viewport at each
transition and check the TLAS contains the box. Also close the viewport
while denoising is active. Run the Metal CPU tests separately.

During development, count the valid guide uniform sets immediately before
replacement and check that each released RID fails the device validity
query. A 512 × 288 M2 Pro run observed 34 live guide sets at retirement,
including the transition to disabled guides. The previous implementation
discarded those handles. Linear driver allocation alone does not retire
the owner's RID. Release the scene and guide sets together and tolerate
resources invalidated earlier through dependency teardown. The isolated
change passed 40 Metal CPU tests and the three validation readbacks.
This test measures resource lifetime. It establishes no speedup.

### Split Metal compute queries by bounce

The Metal compute route defaults to split traversal for one-sample
triangle scenes. Set `GODOT_MTL_RT_WAVEFRONT=0` for the original schedule.
Procedural geometry and multisampling retain that
schedule. Use `--verbose` to confirm `METAL_RT_WAVEFRONT=active`.

Trace and shade have separate dispatches and share a shader generation.
The guide pass reads the primary intersection before shading replaces it.
Full-precision path state uses 80 bytes per pixel in a per-viewport buffer
bounded at 80 MiB. At 1920 × 1080 the strips are 544 and 536 rows. Each
strip uses absolute image coordinates for sampling and local buffer indices.

From the engine root run the fixed-sample comparison with a fresh output directory.

```sh
python3 tests/metal_rt/run_mac_rt_tests.py --stage caps --stage intersector-parity \
  --parity-lane wavefront --binary "$PWD/bin/godot.macos.editor.arm64" \
  --artifact-dir "$PWD/bin/wavefront-validation"
```

On M2 Pro the integrated build matched all ten geometry and material
images exactly, including reload, with synchronous compilation in the
temporary project. The CPU suite passed 42 cases. For a separate Metal
validation check, fill the view with an emissive panel, resize the viewport
from 513 × 289 to 1441 × 733 and back, disable and re-enable guides, and
switch to two samples and back. Read back both sides of the strip boundary
and the last row. The 13-row final dispatch and four readbacks passed.
These checks establish scheduling and image parity on the tested device.
Check asynchronous material warmup, history rejection, motion and display
presentation independently before making frame rate or quality claims.

### Trace dispatch experiments

Leave `GODOT_MTL_RT_TG` unset for comparable runs. An experiment can set
it to a shape such as `16x8` before pipeline creation. The compute tracer
uses grid coordinates and tests image bounds. The Metal pipeline accepts
the override only for 2D kernels when the device supports both dimensions
and the compiled pipeline supports the total thread count. Invalid values
retain the reflected shape. Different pipelines can have different limits.

The MetalRT pipeline tests exercise the shape selection with synthetic
device and pipeline limits, including the exact upper bound, malformed
input and oversized values. This check makes experimental runs safer.
It does not change the default launch shape or establish a speedup.

### Metal 3 submission order

Both synchronization modes preserve queue order and attach the frame
fence and presentation to the last buffer. Only explicit barriers use
semaphore events. Native hazard tracking uses a placeholder semaphore ID.
Never dereference it as an event.

For a separate screen pass the drawable is acquired during recording.
With native tracking and more than one submission window of trace
segments, submit all but the last segment before that acquisition.
Only the first graph buffer can do this. Flush pending internal copies on
the separate upload queue first. Wait for trace completions with the
ordinary fence poll, then leave the last segment and trailing work
in the frame chain.
This bounds the work ahead of the drawable, at the cost of blocking the
recording thread. It does not make a long trace compute any faster.

To exercise both paths on a Mac, set BINARY to an absolute editor path and
use distinct artifact directories for each run.

```sh
for mode in none barriers; do
    GODOT_MTL_SYNC_MODE="$mode" GODOT_MTL_RT_SEGMENTS=force \
        python3 tests/metal_rt/run_mac_rt_tests.py --stage intersector-parity \
        --parity-lane wavefront --binary "$BINARY" --artifact-dir "/tmp/metal-$mode"
done
```

On M2 Pro both modes passed the six geometry and four material captures.
The debug editor reported `METAL_RT_SEGMENTS=active` only with `none`
(native hazard tracking), as expected. The fixtures compare image data.
In verbose debug logs, check for `METAL_RT_PREPRESENT=active` on a
segmented trace with a separate screen pass. It must be absent under
explicit barriers. Check actual presentation separately in a busy scene.
Compare layer presentation and skip counts over the same measured
window as the draw intervals. Check for fence timeouts, command buffer
failures and a return to raster. A readable viewport can still be skipped.

### Compute timestamp validity

In a debug build set `GODOT_MTL_PASS_COUNTERS=1` before launch and
`GODOT_MTL_PASS_ACTIVE=1` during the measurement interval. The profiler
assigns a start/end pair to each instrumented compute encoder. It advances
the cursor and records the label only after Metal returns an encoder.
The ordinary fallback writes no timestamps. Leave a missing interval
unmeasured and check coverage before comparing pass totals. Vertex,
fragment and compute stages can overlap.

### Traversal comparison fixtures

Run `python3 -m unittest discover -s tests/metal_rt` from the repository
root before a device comparison. Synthetic captures must follow the same
manifest and shader reload contract as the editor. Both images use four
samples per pixel for the default comparison, or one for the wavefront
comparison. The mutated beauty view must contain the cyan reload even
when the two paths produce identical pixels. These checks keep fixture
errors separate from numerical differences in rendering.

### Isolate traversal on the split schedule

The original `--parity-lane wavefront` compares split and single-dispatch
queries. To isolate traversal instead, choose `wavefront-full` for the
partitioned intersection and shadow searches or `wavefront-shadow` for
shadows alone. These comparisons keep both sides on the split schedule,
with one sample, a fixed seed and compaction disabled. The control uses
queries throughout. Require the split marker on both runs and the requested
traversal marker on the candidate. Check the recorded settings in each
metrics file before comparing images.

From the engine root, with a Metal editor build at `$BINARY`, run

```sh
for lane in wavefront-full wavefront-shadow; do
    for sync in none barriers; do
        GODOT_MTL_SYNC_MODE="$sync" GODOT_MTL_RT_SEGMENTS=force \
            python3 tests/metal_rt/run_mac_rt_tests.py --stage intersector-parity \
            --parity-lane "$lane" --binary "$BINARY" \
            --artifact-dir "$(mktemp -d)/$lane-$sync"
    done
done
```

The M2 Pro check of `wavefront-full` passed all ten comparisons with both
synchronization modes. One pixel of the initial material colour differed by
one channel level. The geometry and material IDs matched exactly. Also test
the unvalidated kernel before adopting any new compiler settings.

### Profile the Metal compute compiler separately from dispatch size

`GODOT_MTL_RT_MAX_THREADS` opts into a Metal compute pipeline descriptor
for the ray tracer. It sets the maximum number of threads per group that
the compiler should accommodate. The descriptor also promises whole SIMD
groups. Check the reflected group against the compiled width and capacity
before use. An incompatible result or a failed compilation falls back to
the ordinary pipeline. A `GODOT_MTL_RT_TG` dispatch override bypasses this
experiment. On macOS the default ceiling is 1024 for Apple GPUs that
support Apple7 but lack Apple9. Other devices retain the driver limit.

For each restart, record the requested and compiled limits, actual dispatch
size and traversal strategy. Check the verbose log for
`Metal RT: compiled thread limit`. Compare against a `0` control using
the same occupied view. Follow the split timestamp procedure above and
then repeat without profiling. Run the image tests with Metal validation,
then check raw colours again without validation.

On the M2 Pro at 1920 × 1080, one sample and two continuations, the
unpartitioned query control spanned 2,661 and 2,699 ms in two editor
runs. A 512 limit with the original 8 × 8 groups measured 2,468 ms.
A separate interleaved sweep with partitioned traversal favoured 1024.
The setting applies to pipeline compilation. The same number can help
one shader and slow another. Those timings do not predict the result
on hardware traversal devices. The Metal CPU suite passed 44 cases.

### Smaller search for masked triangles in split traversal

On macOS the compute lane defaults to native opaque intersection. Mixed
split scenes use a second top-level acceleration structure (TLAS) for
cutouts. Set `GODOT_MTL_RT_QUERY_TLAS=0` for the single-tree control or
`GODOT_MTL_RT_INTERSECTOR=0` for ordinary queries on the full scene.
Hold the thread limit and actual group size fixed.

The complete scene stays at binding 1. The first search finds the closest
opaque hit. The second tests candidate triangles up to that distance.
For shadows it only runs if no opaque blocker was found. Masking the
opaque entries still left their bounds in the search tree on the software
path. Binding 35 lets just the query-only searches traverse a smaller
tree. Both searches retain their masks. The ordinary query, including
shader fallback, still sees the complete scene. No ray length, material
test, sample count or bounce count changes.

The subset copies the original descriptors including their custom IDs.
It shares the bottom-level geometry and is rebuilt lazily after the full
tree changes, including a refit that changes bounds. Both trees belong
to the viewport. Allocation or build failure binds the full tree again.
The extra build, descriptor upload and memory cost can outweigh savings
on other devices or content.

Check the verbose marker `METAL_RT_QUERY_TLAS=active` on mixed
content alongside the native lane injection and split schedule markers.
The first marker confirms subset construction. Injection is necessary
for the shader to issue query-only rays. Repeat the `wavefront-full`
comparison above with the subset enabled under both synchronization
modes. Check exact geometry and material IDs, colour error and cutout
shadows, then compare the first and second continuation timestamps and
the whole frame on occupied scenes with the option off and on.

The M2 Pro comparison at one sample with the 1024 compiler limit and
8 × 8 dispatch passed all six geometry and four material image checks
under each synchronization mode. All ten comparisons were pixel-exact
in both runs. The CPU suite passed 45 cases and 512 assertions. These
fixture results do not measure presentation or moving-scene convergence.

### Hardware traversal for mixed wavefront scenes

On macOS, the alternate kernels require support for Apple GPU family 9,
ray tracing, function pointers and the opaque triangle intersector. Only
the mixed triangle wavefront layout uses these variants. Procedural
scenes, other GPU families and unrecognized layouts retain the existing
path. Keep the standard compute pipeline available on a failed link.

The dedicated secondary kernel fetches the original full-precision ray
from the path buffer when a cutout needs it. The opaque hit bounds the
second search. The original query still resolves ties. Secondary shading
orders 16 × 16 tiles by material and preserves the original pixel, path
and sample. A shadow ray can stop at the first accepted blocker, so both
shading passes can use a single search of the complete tree. Opaque
instances use hardware acceptance and other triangles run the scene's
own alpha test. Primary shading keeps its original 8 × 8 dispatch.

When multiple compute material variants need rebuilding, the worker
selects the one requested most recently by the renderer. Requests from
the same frame retain their previous order. The debounce, one-worker
limit and frame-boundary installation still apply. Check the generation
and flags on the material compile messages alongside the first captured
view. A variant can finish several frames after the view changes.

Set `GODOT_MTL_RT_SHORT_PAYLOAD=0` to carry the full secondary ray,
`GODOT_MTL_RT_NATIVE_SHADOWS=0` to restore the split visibility search,
or `GODOT_MTL_RT_GROUP_SHADE=0` to restore ordinary shading including
the original shadow test. Set `GODOT_MTL_RT_NATIVE_SECONDARY=0` for the
query control. The verbose link messages alone cannot prove dispatch.
In a debug build, check `METAL_RT_SECONDARY`, `METAL_RT_PRIMARY_SHADOW`
and `METAL_RT_GROUPED` with `GODOT_MTL_RT_COUNTERS=1`.

Run this padded, two-viewport comparison from the engine root using a
signed debug editor. It needs the Metal fixture project to be imported.
It alternates the new path with the combined native control, changes
texture bindings and requires matching RGB data on both viewports.

```sh
MTL_DEBUG_LAYER=1 GODOT_MTL_RT_VIEW_TEXTURES=1 GODOT_MTL_RT_COMPARE_SECONDARY=1 \
GODOT_MTL_RT_COUNTERS=1 GODOT_MRT_FIXED_SAMPLE=1 GODOT_RT_BLAS_COMPACTION=0 \
GODOT_MTL_RT_SHORT_PAYLOAD=1 GODOT_MTL_RT_GROUP_SHADE=1 GODOT_MTL_SYNC_MODE=none \
"$BINARY" --fixed-fps 30 --verbose --path tests/metal_rt/editor \
    --rendering-driver metal --rendering-method forward_plus --resolution 259x251 \
    --quit-after 180 -s res://scripts/check_view_textures.gd -- --coincident
```

The optional `--coincident` case puts an opaque plate and a masked plate
at the same distance behind the camera. Their emission differs. This
catches changes to reflected hits even when closest-hit distances match.
Repeat without the switch for the original two-instance fixture.

### Counting builds during material compilation

The Metal editor counts a bottom-level acceleration structure (BLAS)
build or refit when the renderer queues it. A surface whose hit group
is still compiling can join the top-level structure several frames
later. Visible instance counts reflect that delay. A later cache hit
must not count the build again.

Run the instance check on the same imported fixture project. The editor
adds a fresh box with a custom material. Expect one build, twelve
triangles and two visible entries once the shader is ready. The release
template checks instance counts only.

```sh
"$BINARY" --path tests/metal_rt/editor --rendering-driver metal \
    --rendering-method forward_plus --resolution 256x192 --disable-vsync \
    -s res://scripts/check_tlas_instances.gd
```
