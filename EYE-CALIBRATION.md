# Automatic eye calibration

**Eye identity method** (at the top of Eye calibration in the companion, the F8
menu and ReShade; the same settings in UEVR) chooses how Cheeky tells the eyes
apart:

- **Consensus** (default): the eye identity checks described under **Eye
  identity** below vote; no markers are drawn.
- **Marker (Legacy)** (`EyeMarkerCalibration=1`): the marker calibration this
  section describes. Markers also measure where each eye's image lands, so try
  it if the focus area sits wrong in a game. Only here are **Marker method**
  (Automatic, Standard corners, Timing tolerant corners, Full crop search),
  **Keep checking**, the learned method and the recalibrate buttons shown.
- **Manual** (`ManualStereoMapping=1`, which wins over the marker key): the
  first evaluated view is the left eye, or the right with **The right eye comes
  first** (`ManualStereoRightFirst=1`); markers do not run and the checks only
  report. The right-first order applies everywhere an eye is used: gaze, the
  stereo offset, the packed side-by-side mapping and the frame generation
  guides. Consensus and Marker ignore it.

Older settings files may hold `InvertStereoXOffset=1`, a separate switch that
swapped the eyes for every method. It is read once as `ManualStereoRightFirst=1`
and no longer written.

With markers selected, Cheeky follows marked DLSS outputs to the physical eyes submitted to OpenVR,
OpenXR or LibOVR. The sharp region can then follow the correct eye when videos, menus or
scenes change the order of the game's stereo views. Calibration starts enabled
when a host attaches, independently of DLSS-SR's foveation switch. By default it
calibrates once, confirms the result, then stops stamping and capturing until a
monitored change occurs. Pending readbacks drain asynchronously between samples.
It does not rewrite saved stereo or gaze offsets.

## Supported paths and installation

### Calibration controls

In the standalone and OptiScaler overlay, **Stereo / Gaze > Eye calibration**
contains, with Marker (Legacy) chosen, **Marker method**, **Recalibration** and
**Recalibrate now**. Detailed counters remain in Diagnostics. Auto acquisition
and **Only on view or dimension changes** are the defaults. Previously saved
continuous-validation preferences are preserved.

**Auto** starts with small corner markers and captures every tenth VR frame.
After 20 usable failures it tries every-frame corner captures, allowing at least
one second and 20 failures before using distributed stamps and full-image crop
search. A five-second budget bounds the cheap discovery stages when usable
failures keep arriving; pending readbacks, missing submissions and motion judged
inconclusive do not themselves trigger escalation. This is an escalation budget,
not a guarantee that calibration will finish within five seconds. Known invalid
geometry can go directly to crop acquisition. Losing an established mapping or
changing views restarts corner discovery with a fresh budget; neither alone
proves full crop search is needed.

The other method choices force **Standard corners**, **Timing tolerant corners**,
or **Full crop search**, without automatically escalating to a different method.
After acquisition, all methods use sparse small-marker confirmation. Full search
does not mean continuously searching full images.

After acquisition and three follow-up confirmations, Auto saves the successful
starting method per game, matched against executable identity, graphics/VR
backend, source dimensions and submitted geometry. Timing tolerance must succeed
on two launches before becoming the preferred starting method. On later launches,
one small probe establishes the current signature; matching learned evidence then
selects the starting route. A successful corner probe overrides a saved full-search
preference. A different signature starts normal discovery. Eye
identity and crop coordinates are always calibrated afresh. The UI stays on
**Auto**, displaying the learned and active methods separately. **Reset learned
calibration method** clears the preference and restarts discovery.

**Only on view or dimension changes** applies only to **Full crop search**, including
when Auto selects that route. The control is hidden for corner methods, which
always validate continuously regardless of the saved setting. It performs initial acquisition, then stops
both verification readbacks and all calibration marker stamping once a fresh
mapping has passed the follow-up confirmations. The learned eye identity and crop remain valid without the
2.5-second verification timeout. Source view identity/generation or dimensions,
submission texture dimensions/bounds/array slice, and VR session/backend changes
restart acquisition. These checks inspect metadata without reading image pixels.
Eye swaps and image-content crop changes within unchanged views/submissions are
deliberately not detected; use **Recalibrate now** if alignment is wrong.

The mode is saved per game as `EyeCalibrationContinuous=0`; `1` restores continuous
validation. Resetting gaze defaults restores `0`. The automatic calibration
enable switch remains session-only. Resetting diagnostic counters does not
recalibrate. UEVR and ReShade expose the same policy as **Continuously validate
eye calibration** in their Stereo / Gaze controls. A support ZIP requested while
calibration is retained may have no new calibration images until acquisition is
requested or a monitored change occurs.

| Graphics API | OpenVR | Native OpenXR | LibOVR |
| --- | --- | --- | --- |
| D3D11 | Separate, packed/flipped bounds, array slices | Separate, packed projection rectangles, array slices | Separate or shared swap chains, EyeFov viewports |
| D3D12 | Separate, packed/flipped bounds, array slices | Separate, packed projection rectangles, array slices | Not supported |

LibOVR (Oculus PC SDK, including Pimax's compatibility runtime) follows the
native OpenXR D3D11 policy, including alternating-eye hosts: a swap-chain commit
is the image release where patches are captured, and `ovr_EndFrame` (or
`ovr_SubmitFrame`) closes the interval with the first stereo EyeFov-family
layer. When a frame commits only one eye and resubmits the other eye's previous
image (R.E.A.L. VR's legacy AER), the interval stays open for one more frame so
the other eye's commit completes the pair. It is built into the add-on, plugin
and standalone runtime; no layer is installed. Layers with a bottom-left
texture origin are not used.

The LibOVR column describes the submitted swap-chain API. D3D12-rendered
sources transferred into D3D11 LibOVR swap chains use the existing mixed-API
calibration path; this is distinct from native D3D12 LibOVR submissions.
Vulkan-to-LibOVR and native Vulkan LibOVR submissions have not been validated;
Vulkan support work is deferred.

The same calibration core is shared by ReShade, UEVR, standalone and OptiScaler. Native OpenXR needs the
**matching updated Cheeky OpenXR layer** installed using
`CheekyOpenXRSetup.exe`, in addition to the new add-on or plugin/runtime.
Close the game before installing and restart it afterward. Copying the layer DLL
beside the game does not register an OpenXR API layer.

OpenComposite can expose both APIs. When OpenVR submissions are being observed,
calibration uses OpenVR and suppresses the inner OpenXR capture to avoid mixing
two frame timelines. An OpenXR gaze runtime can therefore appear alongside an
OpenVR calibration backend in diagnostics.

Vulkan DLSS sources also support calibration when the VR host transfers them
into D3D11 OpenXR submissions, as in RDR2 with R.E.A.L. VR. The Vulkan path
stamps the actual DLSS output after SR/NR (also when foveation is disabled),
checks GPU pixels before and after stamping, and joins that source proof to
D3D11 submission readbacks. Separate eyes and shared mono sources use the same
corner, crop-search, retention and recalibration policy as D3D sources.
RGBA8 UNORM, RGBA16 float and RGBA32 float outputs are supported.

Vulkan proof resources belong to command recordings. The application must
reset or free each recording before its proof is consumed: GPU completion alone
does not prevent another submission of the same command buffer from rewriting
its readback. Reset/free snapshots completed proof without waiting; unsubmitted
recordings are rejected. Up to 128 recordings are retained, with no overwriting
of executable commands. Full Vulkan source screenshots are currently unavailable
in support ZIPs; D3D11 submitted-eye images remain available.

Native Vulkan OpenXR/OpenVR submissions and OpenGL remain unsupported. Unsupported
formats, multisampled images, non-stereo/ambiguous game projection layers, missing
markers, or unrecognized submission flags do not force an eye assignment.
D3D11 source stamping and readback stay on the original render thread.
For native OpenXR D3D11 pipelines that submit on another thread, calibration
enables the immediate context's `ID3D11Multithread` protection on the render
thread. Pre-release patch copies then run under that D3D lock on the submission
thread. Devices created with `D3D11_CREATE_DEVICE_SINGLETHREADED` still reject
cross-thread capture. Protection remains enabled for the device lifetime; it
adds D3D context locking overhead. Contention on calibration state skips the
submission capture instead of waiting with the D3D lock held.
When XR textures belong to a different D3D11 device, that submission context is
protected separately. Its patch textures and per-eye completion queries are
allocated on the submission device and polled on the submission thread. Source
and submitted scores join only after both devices' readbacks complete; no texture
or query is used through another device's context. The host's existing image
transfer supplies the submitted markers; calibration adds no inter-device copy.
If an XR frame ends on a different thread, query closure is deferred until the
original render thread next stamps an output or ticks calibration. Unfinished
slots remain owned until GPU readback completes.

Native OpenXR D3D11 source captures may span up to four XR intervals / 250 ms,
so alternating eye rendering can supply distinct DLSS views on adjacent frames.
On the native OpenXR D3D11 submission path, source renders retain the acquisition
grid between readbacks until locked, then retain selected tracking markers. This supports hosts that submit images rendered earlier.
Codes and candidate slots stay bound to view identities for the calibration
epoch, so a delayed submitted frame can still match. Toggling calibration,
changing the backend/session or replacing a source view invalidates those codes.
A sample retains the first source before/after proof for each candidate.
Submissions before both candidates exist are skipped. Once submission copying
starts, source evidence is frozen; both eyes must belong to that one submission
interval and pass the normal release, rectangle, image-index and marker checks.
Mono, third candidates, changed source dimensions/generations and expired
windows cannot force a mapping. OpenVR and D3D12 retain their same-frame policy.

OpenXR calibration records span one `xrEndFrame` to the next. `xrBeginFrame`
does not reset the source markers: hosts may render DLSS before calling it.
The first submitted frame supplies the eye rectangles and arms calibration;
subsequent samples retain the existing ten-frame cadence. Failed submissions
reject their pair and clear the learned rectangles before the next interval.

## Diagnostics

Support snapshots include D3D11 context/thread ownership, deferred query closes,
readback rejection reasons, and separate-device submissions. Calibration support
reports contain metadata only, without captured images.

OpenXR gaze projection uses the application's submitted FOV and eye orientation
relative to the corresponding located views, transformed between reference
spaces when needed. The last submitted projection is applied to fresh tracked
poses for up to 250 ms. Runtime-provided optics remain the fallback before a
valid submitted projection is available. Support snapshots identify the selected
projection and its FOV tangents.

Calibration starts with a 4x4 grid of distinct 40px light/dark codes across each
DLSS output. Acquisition codes have an 8px black ring and 8px white outer ring,
for a 72x72 footprint. Their outer edges start 20 source pixels inside the image.
Corner verification codes remain 40x40 without rings. Full submitted images are acquired asynchronously. Each eye must
contain at least three separated, noncollinear codes from one source with a
consistent orientation. Their centers fit an axis-aligned source crop and scale;
fits with more than six submitted pixels of residual error are rejected. One
valid stereo pair establishes both eye identity and crop geometry. Sources below
328 pixels in either dimension cannot supply the full grid and remain uncalibrated.

The learned normalized source rectangle maps submitted-eye gaze back into the
original DLSS output: source U = crop X + eye U * crop width, with the analogous
V transform and any detected vertical flip. This applies to current, forward and
predicted gaze positions. A shared source maps both eyes before averaging.

After acquisition, each source stamps a small marker near its learned crop corner
(a shared source may need one per eye), inset 20 submitted-image pixels from the
crop boundary. Verification runs every ten VR frames,
using bounded patches with 64 submitted pixels of movement allowance, capped at
256x256. It checks the cached geometry without letting single-marker noise move
the learned crop. Decoded marker endpoint errors exceeding 32 submitted pixels count toward
reacquisition after twenty consecutive settled failed samples. Ambiguous identity invalidates
immediately. The endpoint check uses the marker footprint, not
a single-marker scale estimate extrapolated to distant crop edges. Small global
scale changes around that marker can remain undetected by this local check. Twenty consecutive ordinary missing-marker
samples also trigger reacquisition.

The updated native OpenXR layer queries views in its own LOCAL reference space
for motion, independently of the application's potentially head-relative space.
The extra downstream query leaves application view results unchanged.
Head rotation above 90 degrees/second marks verification as motion-sensitive for
350 ms; a fresh invalid orientation also makes it inconclusive. Missing or shifted
markers during that interval reset the twenty-miss streak and do not refresh crop
validity. Once settled, twenty consecutive failed samples trigger reacquisition. Ambiguous
identity still invalidates immediately. This is a confidence heuristic,
not detection of compositor reprojection. OpenVR uses the ordinary miss policy.
A crop expires after 2.5 seconds without accepted verification even during motion;
gaze falls back to the existing camera/fixed-center behavior until verified again.
Expiry retains corner probes instead of restarting the grid during motion.
Diagnostics include motion callback count, session, age, orientation validity,
angular speed, peak speed, fast-sample count and settling state.
Eye identity can survive crop expiry. Diagnostics distinguish those states.

Wide acquisitions are limited to one stereo pair in flight, with at least 
200 ms between attempts. Submitted pixels are retained at full resolution. Each CPU worker first averages
them into a 4x smaller image in both dimensions and detects dark connected rings
with a contrasting light surround. Candidate boxes map back to original pixels;
only those neighborhoods undergo code matching and geometric refinement. If the
4x pass cannot establish a crop, the worker retries at 2x. Up to two CPU workers
search owned pixels without graphics-context access. This uses more CPU image
storage for large submissions than the previous 2048px conversion cap. On the native OpenXR D3D11 submission path (including D3D12 sources),
intervening source renders also receive the grid until a crop is locked. This
keeps markers present when the host submits a delayed image. After lock, those
renders receive corner markers. Stamps are not erased and can be visible in the
headset.

The mapping supports axis-aligned crop/resize and vertical flips, not arbitrary
reprojection. Severe clipping, distortion, or too few surviving grid points can
prevent acquisition. No hidden-area mask or REALVR-specific integration is used.

Open **Stereo and gaze > Eye calibration** in UEVR for the runtime, status and
session enable switch. Detailed calibration data is included in support ZIPs.
ReShade's **Diagnostics > Eye calibration** panel shows:

- Detected VR backend, graphics API, status and session enable switch.
- **Corrections applied:** changes to an existing eye assignment. Swapping the
  pair counts once; subsequent confirmations do not increment this counter.
- **Confirmed mapping updates:** all accepted results, including refreshes.
- Valid/completed samples, skipped/in-flight captures, CPU/GPU work and latency.
- Full-image search: last left/right worker elapsed milliseconds and peak per eye,
  including unsuccessful searches. The two eye searches run concurrently; their
  times should not be added. These timings exclude readback, image conversion and
  final verification, and reset with the calibration counters. They are also
  shown in the standalone UI and included in support JSON.
- Last recognized left/right DLSS views, retained as history when inactive.

Resetting counters preserves the mapping. CPU work measures the core capture and
polling calls, including warm-up allocation but excluding lock waiting and
surrounding hook dispatch/post-submit fence bookkeeping. GPU time covers the
instrumented source proof and submission copies, not the whole frame or repeated
D3D11 marker refreshes while awaiting both sources. GPU/latency averages use the latest
256 samples; CPU is cumulative since reset. Missing timestamps show unavailable.
Separate-device D3D11 samples do not publish a combined GPU timing measurement.

ReShade's support ZIP includes calibration in `diagnostics.txt`; UEVR includes
`eye_calibration` in `diagnostics.json`. Both report marker-based crop routing.
Additional allocation, mismatch and maximum-cost counters remain in reports.
Reports also include rejected-capture counts by check: capture/readback errors,
evaluation count, eye submissions, submission results, incomplete patches,
source marker verification, dimensions, and submitted marker recognition.
Checks can overlap on one capture. `last_rejection` contains the newest rejected
sequence, reasons, evaluation/submission counts and eight scores (source A
before/after, source B before/after, then A/B in each submitted eye).
`publication_rejected` counts valid captures that could not be applied, such as
stale/out-of-order results, changed handle lifetimes or disabled capture epochs.
Calibration does not automatically write images, ZIPs or logs.

## Eye identity

Cheeky checks every DLSS evaluation against independent eye identity signals
that do not use markers, and records whether each agrees with the active eye
assignment. Without marker calibration, their combined vote (below) decides
the eye mapping; with markers it only reports what it would do.

Each signal counts agreements, disagreements, abstentions and evaluations
without an eye assignment (`unassigned`: the signal decided, but the view has
no eye yet), with calibrated agreements and disagreements kept separately. The
counts appear as `[Eye identity shadow]` in the ReShade support report and as
`eye_identity_shadow` in UEVR `diagnostics.json`. The first eight
disagreements, then every thousandth, are logged as `EYEID shadow
disagreement` with the signal's name.

CPU signals, on every graphics API:

- **camera_position.** Streamline constants give each viewport's camera
  position and right vector. When two viewports share a frame token, the one
  further along the right vector is the right eye. A near-zero or mostly
  non-lateral offset abstains. Direct NGX evaluations carry no camera and are
  not observed.
- **projection.** The Streamline frustum's horizontal optical centre is
  compared with the two submitted XR eyes' FOV centres. Symmetric headsets or
  symmetric game projections abstain.
- **resource_identity.** The evaluation's output rectangle is exactly one
  submitted XR eye rectangle, or is copied into exactly one of them. No match,
  or one output that reaches both eyes, abstains. The AFW path does not
  observe this signal.
- **atlas_subrect.** NGX colour, depth or motion vector subrects starting in
  the right half of the render size, or an output subrect in the right half of
  the output, are the right eye. A view at X = 0 alone abstains. Two
  same-sized views evaluated within 100 ms with different X offsets are also
  ordered left to right, once per pair. Streamline passes no depth or motion
  vector offsets, so only its colour and output offsets count.
- **ngx_projection.** The NGX `ViewToClipMatrix` (row- or column-vector
  layout) gives a frustum that is compared with the XR eyes like
  `projection`. A missing, sheared or symmetric matrix abstains. Vulkan
  evaluations do not pass the matrix.
- **host_declared.** On the AFW path the host's current source eye, or the one
  AFW stereo projection that uniquely matches the game projection. Elsewhere,
  or with no unique match, it abstains.
- **release_order.** The host's eye image releases: `xrReleaseSwapchainImage`
  in the OpenXR layer (the eyes the swapchain carried in the last
  `xrEndFrame`), OpenVR `Submit` and LibOVR `ovr_CommitTextureSwapChain`.
  Each release closes the segment since the previous release; a segment with
  exactly one evaluation belongs to the released eye. Two or more evaluations
  in a segment, a release that carries both eyes (one side-by-side swapchain)
  or a gap over one second abstain. PVR submissions are not observed.
- **single_handle_alternation.** Once release order has seen one view handle
  on both eyes, each later evaluation of that handle is predicted as the
  opposite of the last released eye.

GPU signals, on unless `EyeIdentityGpu=0` (default `1`; a debug setting in
UEVR). They record a few small compute passes into the game's own command
list at most once every 750 ms (back to back during a burst, below), only
while the previous sample's private resources are idle, and read results back
later without ever waiting for the GPU: a sample that is not ready, or that
stalls for three seconds, abstains. A cycle samples the first evaluation of a
view A and the next same-sized view B within 100 ms (frame 1), then the next
A and B (frame 2). A cycle ends as soon as frame 2 and the submitted eye
images are in or can no longer arrive. When A comes back before any B, the
cycle is dropped and the next may start as soon as A's work has finished,
without waiting a period. Results are compared with the assignment at the
time they are read back. The D3D12 pipelines are created once, on a thread of
their own, so the game's thread never waits for them.

- **depth_disparity** (D3D12 and D3D11). Both views' depth subrects become
  256-pixel-wide nearness thumbnails. On D3D12, when the view has a foveated
  crop, only the crop's part of the depth is used: each eye's crop sits on the
  same view direction, so far content lines up within the search range even
  on headsets whose eyes are off-centre in opposite directions. Without a
  crop, and on D3D11, the whole depth subrect is used. For each 16x8 tile with texture, a
  horizontal search of -32..+32 pixels finds where A best matches B. The
  nearest and farthest quarter of the tiles give median shifts: a nearer
  surface moves further left in the right image, so a near shift left of the
  far shift makes A the left eye. Fewer than eight informative tiles, an
  unclear best match, no depth range or a shift difference under two pixels
  abstains; equal depth with no shift counts as `shared_camera`, an
  abstention printed after the depth line. Typed depth formats without a
  shader-readable view (D32/D24 created as depth formats rather than
  typeless) abstain. D3D11 runs only on the immediate context. Vulkan is not
  sampled yet (TODO).
- **thumbnail_match** (D3D12). Gradient thumbnails of A's and B's final
  outputs are compared, by normalised cross-correlation with a small offset
  search, with the submitted eye images captured on the host's own queue
  within 100 ms after frame 1: OpenVR D3D12 `Submit` and D3D12 OpenXR
  swapchain releases through the layer. When the second eye image's capture
  runs on the same queue as both outputs' passes, one more pass on that
  capture list sums all four pairings at 25 offsets on the GPU and the CPU
  only turns the sums into scores; otherwise the CPU correlates the read-back
  thumbnails. The pairing that wins by a clear
  margin decides; low contrast, missing eye images or a close score abstain.
  D3D11, Vulkan and Streamline evaluations do not sample it.
- **motion_vector_vote** (D3D12). Frame 1 keeps each output's luminance at a
  quarter of its size per axis (read back bilinearly); frame 2 samples a 64x36 grid of output luminance and motion
  vectors. Where the two views' vectors differ by more than a pixel, each
  view's previous luminance is read at the end of its own vector and of the
  other view's. A view whose own vectors explain its image clearly better
  agrees with its current pairing; the other view's vectors explaining it
  better disagree. Fewer than 32 votes or no clear majority abstains. This
  checks that each view's vectors belong to its own image, not left from
  right directly.

GPU signals are sampled for direct NGX D3D12 and D3D11 evaluations;
Streamline and Vulkan evaluations are not sampled. When Cheeky's DLSS-SR does
not reconstruct an evaluation (it is off, or falls back to the game's DLSS),
the checks run after the game's call, where frame generation takes its guides:
the evaluation-order roles and the CPU signals are kept up, and depth is
sampled in a window of half the image per axis around the view's forward
point (from the game's projection matrix, or the headset's for its assigned
eye), or the whole image when neither is known. D3D11 uses the foveated crop
like D3D12 when Cheeky's SR runs. Quad views are not checked.

### Combined vote

Each verdict is a vote on the current assignment: a disagreement to swap the
two eyes, an agreement to keep them. A check's vote has weight
log((1 - e) / e), where e is its error rate. e starts at 0.02 for thumbnail
match; 0.05 for resource identity, camera position and the projections and
host declarations; 0.1 for depth disparity; 0.15 for atlas position and 0.25
for release order and single-handle alternation. It is learned from how often
the check disagreed with the other groups when they were clear (a prior worth
20 comparisons, kept between 0.01 and 0.45). The motion vector vote takes no
part: it holds for either eye assignment. Only each check's last 16 verdicts
within 2 s count, so a per-frame check cannot outvote a slow one. Checks are
grouped by the kind of evidence (image: thumbnail match and resource identity;
scene: depth disparity; camera: camera position, the projections and host
declarations; layout: atlas position; order: release order and alternation)
and each group's score is capped at 4. The eyes are swapped when two groups
score at least 1 for it, the total is at least 3 and the image group is not at
-1.5 or below; they are kept when two groups score -1 or below and the total
is -3 or below. Swaps are at least 500 ms apart. Verdicts from before a
mapping change no longer count. Until the vote decides, the first evaluated
view is the left eye; roles the vote decided are known eyes for frame
generation too. Atlas position, release order and alternation are not counted
for 250 ms after a mapping change (`settle_skipped`): they compare each
evaluation with the mapping of that moment.

### Bursts

A disagreement from any check outside the order group, a DLSS feature created
or released, an output size change or a mapping change starts a burst: GPU
cycles run back to back, and marker calibration, when in use, checks at its
next frame. A burst ends after five GPU cycles in a row with a depth or image
match verdict and no disagreement, or after 2 s. A burst that ran out does not
restart on disagreements for another 2 s.

The summary adds a `weight` to each signal, then a `vote` line (mode, decision,
group scores, swaps, confirmations, swaps it would have made with markers, and
`settle_skipped`) and a `burst` line (bursts, cycles, settled and timed-out
bursts, time from start to settled and to a swap, and what started them). The
first swaps and confirmations are logged as `EYEID vote swapped the eyes` and
`EYEID vote kept the eyes`; with markers, `EYEID vote would swap the eyes`.

Their cost is reported after the signal counts, one `gpu_cost` line per API
that has run: cycles started, cycles with results, cycles that timed out, GPU
time per cycle (all of its passes, from timestamp queries; average and
maximum), CPU time per recording call on the game's thread and per result
decode (average and maximum), and the private memory the passes keep. The
first recording also creates the pipelines, so the recording maximum includes
that one-time setup. On D3D12, one `gpu_cost` line per signal follows: GPU time
per cycle (average and maximum) and CPU recording time per cycle for depth
disparity, thumbnail match and the motion vector vote, counted over cycles
whose passes were all timed, then `thumbnail_compare` with how many
comparisons ran on the GPU and on the CPU. The Eye calibration section of the
detailed diagnostics (companion, F8 menu and ReShade) shows the same counts and
costs as a table.

The GPU signals never stop the game. The first error, a removed device or an
exception turns them off for the rest of the process and logs one line,
`EYEID GPU D3D12 disabled` or `EYEID GPU D3D11 disabled`, with the reason and
HRESULT. The D3D12 module submits its own capture lists while holding its lock.
The observer's Reset and ExecuteCommandLists hooks see those lists, so they are
marked as internal work and a call back into the module from inside it returns
at once. Re-entering the lock used to end the game through std::terminate.

## Markers and asynchronous readback

After a successful outer DLSS evaluation and final composition, candidates A/B
get distinct 40x40 light/dark patterns at grid locations during acquisition and
learned crop corners during verification. Each pattern has 5x5 cells of 8x8 pixels.
Native OpenXR D3D11 patterns vary per calibration epoch to reject old-session images.
The other paths use fixed A/B patterns.
Source before/after readbacks cover the full 40x40 stamp. Submitted readbacks
cover 60x60 source pixels, including a 10-pixel border around the expected stamp;
these bounds scale with the submitted image and its vertical-flip alternatives.

Recognition searches offsets of +/-8 source pixels in 2-pixel steps. It samples
four points near each cell center and uses brightness-normalized correlation,
requiring a score of 0.90, separation of 0.15 from the other candidate, at least
24 of 25 correctly ordered cells, and light/dark mean contrast of at least 0.04.
Mirrored templates handle reversed bounds; top/bottom marker locations still
resolve image orientation. Both eyes must identify different candidates.
Uniform, clipped and ambiguous patches remain rejected. Grading that destroys
the light/dark structure can still prevent recognition. Scores in diagnostic
exports now measure pattern correlation, not the previous color contrast.

Wide acquisition uses the same 0.90 correlation, 0.15 separation, 24/25 cell and
0.04 contrast requirements. It searches small neighborhoods around locator borders, then refines each
axis separately at full resolution. Conflicting source identities or orientations are rejected.
The existing source before/after proof, physical-eye pair checks, epoch,
generation and submission-result checks still apply. An acquisition older than
the one-second publication limit may seed tracking for up to ten seconds, but
must pass a fresh small-patch capture before it can publish an eye mapping.
This seeding allowance also applies when a small patch already matched in a
wide-search frame: waiting for the worker must not discard the successful seed.
Failed wide searches retry grid acquisition without publishing eye identity.
Old epochs and out-of-order completions remain rejected.
The support JSON's `placement_search` includes `wide_searches`,
`wide_search_pending`, `last_wide_results`, and per-eye learned placements.

`src/eye_calibration.cpp` owns an eight-slot reusable readback ring. Busy slots
are skipped, never waited on or overwritten. The D3D11 implementation uses
non-flushing queries and nonblocking maps. `src/eye_calibration_d3d12.cpp` uses
readback buffers, timestamp queries and independent fence timelines for the
queues that actually execute the recorded commands. Resource states are restored
after marker/copy work. Buffers and GPU objects are reused after warm-up; format,
device or layout changes can require new allocations.

D3D12 game command lists can be resubmitted. A slot is neither mapped nor reused
until the game resets/destroys the recording and every observed execution has
completed. Recordings discarded without execution are rejected. Live recordings
retain their resources through host detach, and the shared native Execute/Reset
observer stays resident to retire them safely. Long-lived, unreset recordings or
failed fence signals can exhaust the ring; captures are skipped rather than
blocking rendering or freeing resources still referenced by GPU commands.

## OpenXR ownership and eye labels

OpenVR copies patches immediately before forwarding `Submit`. OpenXR needs two
steps because applications must not access a swapchain image after release:

1. After successful acquire/wait, copy small patches **before**
   `xrReleaseSwapchainImage`, using the previous projection rectangles as hints.
2. At `xrEndFrame`, match those captures to the actual projection subimages and
   last released image indices. These supply the physical left/right labels.

The first frame learns the rectangles. An eye-label permutation can use that
frame's captured patches immediately; a new rectangle/layout is learned and
sampled on a later frame. Failed releases/end calls, stale image indices and
ambiguous projections reject the entire pair. Swapchain/session destruction
invalidates the associated calibration. OpenXR session generations travel with
the mapping so crop routing cannot use a result from another session.

Gaze mapping and calibration share the same projection selection. UEVR's
Virtual Desktop workaround may add an alpha-blended 4x4 dummy swapchain with
two side-by-side 2x4 eye regions. That specific placeholder is excluded,
regardless of layer order. Exactly one remaining stereo projection is required;
multiple game projections and dummy-only frames do not establish a mapping.

OpenXR D3D12 copies transition from and restore `RENDER_TARGET`; OpenVR D3D12
copies restore `PIXEL_SHADER_RESOURCE`, following their respective contracts:
[OpenXR release ownership](https://registry.khronos.org/OpenXR/specs/1.0/man/html/xrReleaseSwapchainImage.html),
[OpenXR D3D12 state](https://registry.khronos.org/OpenXR/specs/1.1/man/html/XR_KHR_D3D12_enable-swapchain-image-state.html),
[OpenVR D3D12 submission](https://github.com/ValveSoftware/openvr/wiki/DirectX12).

The settings layer accepts only newer results for two still-live DLSS handle
generations. Incoming results older than one second are rejected, but an accepted
mapping remains authoritative through missing or invalid marker captures. It is
replaced by fresh valid evidence or cleared by view/session destruction, backend
or session changes, or disabling calibration. Disabling calibration invalidates
pending results. Eye or learned-crop changes reset the crop's temporal filter. Crop geometry has
the separate 2.5-second verification lifetime described above. Asynchronous
readback adds several frames of latency; same-frame correction is not promised.

## Validation

The coded-grid and motion-aware verification changes have been compiled in Release.
Tests were intentionally left unchanged and not run for this revision; the coverage
below describes the earlier implementation. In particular, existing two-marker
acquisition assertions need revision before they can validate the new grid. Actual
headset behavior and performance still require manual testing.

`scripts/build.ps1 -Configuration Release` exercises WARP and hardware GPU
readbacks, changing destinations, supported formats, packed/array submissions,
occluded/duplicate-eye rejection, stable allocations and correction counters.
The D3D12 lifetime tests cover resubmission on a second queue with an independently
blocked fence, and Reset without execution. A simulated loader/runtime drives the
actual OpenXR layer DLL through its instance/session/swapchain/frame entry points
on D3D11 and D3D12. D3D11 also overwrites released textures before EndFrame to
verify that calibration uses pre-release captures. Coordinator tests reject
failed calls, changed rectangles and stale indices, and verify eye relabeling.
D3D11 WARP and hardware tests reproduce split render/submit threads, submissions
between the A/B renders, alternating single-eye renders, old-epoch image replay,
mono, failed releases, allocation reuse and draining after disable.
The AER fixtures also use two D3D11 devices with a persistent submission thread,
including immediate image reuse after release and old-epoch submitted-image rejection.

Gaze tests cover calibrated crop routing and foreign-session rejection. UEVR
tests cover host ABI, diagnostics, reports, interception and lifecycle. The Lua
menu tests preserve slider apply-on-release behavior in LuaJIT and Lua 5.4.

Automated tests do not establish compatibility or performance in every game. Validate each integration and graphics/runtime combination in actual game/headset sessions.

`CheekyTests --crop-calibration` also covers arbitrary asymmetric crops outside
the hypothesis bank on D3D11, D3D12 and mixed D3D12-to-D3D11 paths, tracking after
acquisition, three-miss loss/reacquisition, corner preference, and conflicting codes. The
Cyberpunk support-capture regression reconstructs sequence 42182's 6288x3568
source markers and 4693x3498 submissions with the crop inferred from the previews:
source B at (0,70), source A at (1595,70). It selects B's (4268,924) marker for
submitted eye 0 and A's (1980,924) marker for eye 1. These are reconstructed
full-resolution codes, not a lossless replay of the downsampled support images.

The Hogwarts 13844 regression reconstructs the 3440x1440 source / 1493x1440
submitted dimensions and location codes. It checks an intact outer corner,
a clipped outer corner with a nearby surviving inset marker, and a decodable
top-center distractor. Acquisition must select the corner, then stamp only one
tracking marker. Padding is checked against the learned crop boundary and must
not drift inward after repeated reacquisition. All GPU crop captures assert
that acquisition never stamps more than two markers per source.
