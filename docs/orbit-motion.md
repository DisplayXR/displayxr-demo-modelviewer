# Orbit motion: fling inertia and the smooth reset

How the model keeps turning after a "throw", and how a reset glides back
instead of jumping. The code is `model_common/orbit_motion.{h,cpp}` (pure C++,
no OpenXR or Vulkan; unit-tested in `tests/orbit_motion_tests.cpp`). Every leg
feeds it the same way.

## 1. What counts as a throw

Inertia must come only from a deliberate throw. A drag that ends where the user
wanted the model must stop dead. The user's intent shows in **how the drag
ends**, not how fast it went:

| the drag ends... | intent | result |
|---|---|---|
| still fast, speed at or near its peak (an accelerating flick, or a fast steady swipe released mid-motion) | throw | inertia |
| slowing down before the release (homing in on a pose) | place | stop |
| stopped, then released (a held mouse button, a resting finger, a hand held still before un-pinching) | place | stop |
| tiny or short (a click, a tap, the first half of a double pinch) | not a drag | stop |
| hand tracking lost mid-drag | unknown | stop (never fling on lost data) |
| a two-hand gesture ends | zoom/roll, not a throw | stop |

A release is a **fling** when all of these hold:

1. **Release speed** `|v_rel|` >= `minFlingSpeed` for the input source (table
   below). `v_rel` is the least-squares slope of (yaw, pitch) over time across
   the last `windowS` of samples. A least-squares fit, rather than the last
   delta, so one noisy sample or one late event cannot make or cancel a
   fling.
2. **Still moving at release:** `|v_rel|` >= `keepRatio` (0.5) x the peak speed
   over the last `peakWindowS` (0.3 s). A placing drag slows below half its
   peak before the release. A flick does not.
3. **It was a drag:** total travel >= `minTravelRad` (0.06 rad, about 3.5°) and
   the window holds at least 3 samples spanning >= 30 ms.
4. **No stale tail:** the release itself counts as a sample at the current
   angle. If the user stopped and then released, the window ends in a flat run
   and the slope collapses. Event-driven sources (the mouse sends nothing while
   still) get this for free, with no per-frame polling.

Per-source tuning (all overridable, §5):

| source | samples from | windowS | trailing skip | minFlingSpeed |
|---|---|---|---|---|
| mouse | `WM_MOUSEMOVE` / `mouseDragged` event times | 0.08 s | 0 | 3.0 rad/s (≈600 px/s at 0.005 rad/px) |
| touch | `MotionEvent` times (touch thread, not the frame loop: Android renders at 10-20 fps, #168) | 0.08 s | 0 | 2.0 rad/s (≈200 px/s at 0.01 rad/px) |
| hand | frame times (the joints are located per frame) | 0.10 s | **0.05 s** | 2.0 rad/s (≈20 cm/s at 10 rad/m) |

**The hand's trailing skip.** Releasing a pinch means opening the fingers.
That moves the thumb-index midpoint, and the exit hysteresis
(`pinchExitM` 33 mm vs `pinchEnterM` 23.5 mm) only reports the release after the
fingers have opened. The last ~50 ms before the reported release are therefore
the opening, not the user's arm. The fit window ends 50 ms before the release,
so it measures the arm. The pinch point is already EMA-smoothed (50 ms), so the
estimate is steady.

**Mouse is included, with a higher bar.** Desktop orbit viewers (Sketchfab,
three.js OrbitControls with damping) have mild inertia and it feels right. The
real danger with a mouse is a fling on an ordinary drag. A 3 rad/s release
speed with the still-moving test (rule 2) means normal positioning drags stop
dead and only a deliberate flick spins. To turn it off:
`DXR_MODELVIEWER_FLING_MOUSE=0`.

## 2. Coasting physics

After a fling the angular velocity `v` (a 2-vector: yaw rate, pitch rate)
coasts down under **viscous drag plus a small constant friction**:

    dv/dt = -v / tau  -  a_c * v_hat

- Viscous drag alone (`tau` = 0.7 s) gives the "heavy turntable" exponential
  glide. It is frame-rate independent integrated exactly per step:
  `v <- v * e^(-dt/tau)`, `angle += v * tau * (1 - e^(-dt/tau))`.
- Constant friction alone `a_c` (0.4 rad/s²) would stop the platter at a fixed
  deceleration. Added to the drag, it removes the exponential's endless crawl,
  so the spin stops in finite time instead of creeping for seconds. Coasting
  ends when `|v|` < 0.03 rad/s.
- **Continuity:** the coast starts at exactly `v_rel`, so there is no velocity
  jump at the release. This is the single biggest factor in whether a fling
  "feels" right.
- **Speed cap** `maxSpeed` = 2π rad/s (one turn per second). A wild hand flick
  can reach 20 rad/s. On a light-field panel that strobes and smears
  (cross-talk), so the cap scales the vector, keeping its direction.
- Total coast angle ≈ `v0 * tau` minus the friction share: a 3 rad/s flick
  coasts ~100°, a capped one ~230°.

**Axis lock.** Hands and fingers never move in a straight line. If one
component of `v_rel` is below `tan(20°)` of the other, it is zeroed: a mostly
horizontal throw spins the turntable level, without a slow pitch drift.

**No pitch limit.** Pitch is free on every leg: a vertical fling tumbles the
model over continuously (`setPitchLimit(0)`). Windows and Android get there with the trackball (§7), which has no
poles at all. macOS and Linux keep the turntable (yaw, then pitch), which
still has the §7 pole (tilted 90°, a horizontal drag is a roll), with two details:

- While the model is upside down, a horizontal drag would turn it backwards on
  screen, so the yaw sign follows the pose at the start of each drag (latched,
  so it never flips mid-drag). The fling inherits the sign from the samples.
- A reset takes the short way back in pitch too, and pitch is folded into
  (-π, π] while nothing is sampling it.

`OrbitMotion` still supports a limit for a leg that wants one: within 0.25 rad
of it, moving toward it, pitch decelerates at `v²/2d` and stops exactly on the
limit instead of hitting a wall.

**Catching.** Any new grab (mouse down, finger down, pinch onset) kills the
coast at once, like a hand on a spinning globe. So does an MCP `set_orbit`, a
reset, or a model load.

**Auto-orbit.** A coast is user motion. Each coasting frame re-stamps the idle
clock, so the 10 s auto-orbit countdown starts when the spin settles, not
when the finger lifted. Android's turntable is "user rotated" from the first
fling on, as with a drag.

## 3. The smooth reset

Space (Windows/macOS/Linux), MCP `reset_view`, Android double tap, and the new
**hand double pinch** no longer jump. Each orbit channel springs to its target
with a **critically damped spring**:

    x'' = -2 w x' - w^2 (x - target),   w = 8 rad/s

- It starts with velocity continuity. If the model is coasting (or mid-drag
  inertia) when reset is pressed, the spring inherits that velocity and curves
  smoothly into the return. A fixed-duration tween would start from rest and
  lurch.
- From rest it is an ease-in-out shape: zero velocity at t=0, peak speed at
  t = 1/w (125 ms), no overshoot (critical damping). It covers 90% of the way in
  ~0.49 s and is within 1% at ~0.83 s. When both the error and the
  velocity are negligible it snaps exactly onto the target, so the framing is
  pixel-exact afterwards.
- Exact closed-form step per frame, so it is frame-rate independent (Android
  at 15 fps glides the same arc).
- **Channels:** yaw, pitch, roll (the two-hand twist), zoom (in **log** space,
  so 4x→1x reads as even as 1x→4x), and the orbit pivot (camera position x/y/z).
  vHeight is not sprung: the reset target is the fit's own vHeight, which a
  plain reset leaves unchanged (and `RefitForViewport` owns its own animation).
- **Shortest way home:** yaw and roll targets are unwrapped to the nearest
  equivalent angle (`target = yaw + wrap(target - yaw)`). After five turns of
  flinging, the model takes the short arc back, not five turns backward.
- **Interruptible:** grabbing during the glide cancels it (the user took over).
  Auto-orbit stays parked until the glide ends.

## 4. Hand double pinch = reset

Detected in `HandGestureController`, per hand. It fires on the onset of the
second pinch, so the response is immediate.

- pinch #1: onset → release within `doublePinchMaxHoldS` (0.3 s), the pinch
  point travelling < `doublePinchMaxTravelM` (3 cm, palm-scaled like the pinch
  thresholds)
- pinch #2: onset within `doublePinchMaxGapS` (0.3 s) of pinch #1's release, on
  the **same** hand, within 4 cm of pinch #1, with the **other hand not
  pinched** (two simultaneous pinches are zoom/roll, never a reset)
- pinch #2 is then **swallowed**: no orbit deltas and no fling until it is
  released, so holding the second pinch does not grab the model out of the
  reset glide.
- pinch #1's own tiny drag is under the travel and speed bars, so it never
  flings. Whatever it rotated, the reset overrides.

Caveat: the release of pinch #1 needs the fingers to open past the exit
threshold (33 mm at a reference palm). A very lazy double pinch that never
opens that far reads as one long pinch. `DXR_MODELVIEWER_PINCH_M` tunes both
thresholds.

**Where the numbers come from.** A 60 s Ultraleap trace of one user (palm
86 mm, so every distance below is x0.91 of the reference-palm setting):

- Touching tips read 17-23 mm between the tip joints (the joints sit inside
  the fingers), a firm press 11-15 mm. The tracker snaps the last ~10 mm shut
  in one frame when the tips meet.
- Tips held close but apart read 23-26 mm. The old 25 mm enter threshold
  (22.7 mm for this hand) sat inside that band, so a hover pinched. The enter
  threshold is now 23.5 mm (21.4 mm for this hand): under the hover band, and
  every real pinch in the trace crosses it within two frames.
- A held pinch never read above 24 mm, so the exit threshold dropped from 40
  to 33 mm (30 mm for this hand). The fingers need to open less, which is what
  lets a quick double pinch register as two.
- Deliberate double pinches: each pinch held 0.10-0.17 s, 0.07-0.20 s apart.
  Separate slow pinches (held 0.3 s, 0.4 s apart) were firing a reset with
  0.5 s windows, hence 0.3 s for both.

**Stacked tips.** With the index tip above the thumb tip (the thumb-index axis
0.7-0.8 along the display's vertical) one tip hides the other from the
Ultraleap, which then guesses it: touching tips read 25-38 mm and open ones 41
mm and up. In that pose the enter distance grows by up to 75% (to about 39 mm
for the traced hand), ramping in from 0.5 to 0.72 of vertical; a sideways pinch
(axis under 0.45 of vertical in the trace) keeps the tight threshold. The cost:
in the stacked pose a near-touch counts as a pinch, because the tracker cannot
tell them apart. `DXR_MODELVIEWER_PINCH_STACKED=0` turns it off.

## 5. Live-tuning knobs

Read once at startup, logged when set:

| env | default | |
|---|---|---|
| `DXR_MODELVIEWER_FLING` | 1 | 0 = no inertia from any source |
| `DXR_MODELVIEWER_FLING_MOUSE` | 1 | 0 = no inertia from the mouse only |
| `DXR_MODELVIEWER_FLING_TAU` | 0.7 | coast drag time constant, s |
| `DXR_MODELVIEWER_FLING_FRICTION` | 0.4 | constant friction, rad/s² |
| `DXR_MODELVIEWER_FLING_MAX` | 6.283 | speed cap, rad/s |
| `DXR_MODELVIEWER_FLING_MIN_SCALE` | 1.0 | multiplies every source's minFlingSpeed |
| `DXR_MODELVIEWER_RESET_OMEGA` | 8 | reset spring stiffness, rad/s (higher = snappier) |
| `DXR_MODELVIEWER_IDLE_RESET_S` | 20 | idle reset delay, s (0 = off, §6; Android: `debug.dxr.mv.idle_reset_s`) |
| `debug.dxr.mv.spin_hold_s` (Android) | 2 | after a reset glide lands, the turntable holds the home pose this long, s, before easing in (0 = ease in at once) |
| `DXR_MODELVIEWER_HAND_TRACE` | unset | CSV path: per-frame tip distance, palm, pinch state (Windows) |

Android reads the same names from `debug.dxr.mv.*` system properties
(`debug.dxr.mv.fling`, `debug.dxr.mv.fling_tau`, …: the env name lower-cased after `DXR_MODELVIEWER_`) since a launched APK has no environment.

## 6. Idle reset (kiosk)

After `DXR_MODELVIEWER_IDLE_RESET_S` (20 s) without user input the view glides
home by itself, with the same spring as §3, once per idle period. On every
leg.

- **User input** is a key, a mouse or touch drag, a pinch, an MCP call, a model
  load, or a coast or reset glide still in flight. A tracked hand that is not
  pinching, and a viewer in front of the display, are not input.
- **The turntable keeps turning.** Auto-orbit starts after 10 s idle, so it is
  usually running when the idle reset fires. Then yaw is left to it and only
  pitch, roll, zoom and the pivot go home; the turntable does not pause. With
  auto-orbit off (an animated model opens with it off, `common/model_auto_rotate.h`)
  or held (transparent mode), yaw goes home too.
- It shows no toast and does not touch the auto-orbit setting or idle clock.
- Off under `DXR_MODELVIEWER_DETERMINISTIC`.
- **Android** has no idle auto-orbit: the turntable runs until the user touches
  the model and stays off afterwards. There the idle reset is the double tap
  done for the user, 20 s after the last touch: glide home, then the turntable
  eases back in.

## 7. Trackball orbit (Windows, Android)

A turntable (yaw about the model's up axis, then pitch) keeps the model level
but constrains the spin: near a pole a horizontal drag reads as a roll, and
upside down it turns backwards. The Windows and Android legs therefore apply the user's
rotation in **screen space**:

    orientation = turntable(yaw, pitch, roll) * trackball

- `trackball` is a quaternion. A drag, a pinch or a coast turns it about the
  screen's up and right axes (and the two-hand twist about the view axis), so
  the model always turns the way the hand moves, about any axis.
- `yaw` / `pitch` stay what the fit, the auto-orbit, a reset and the MCP tools
  set. Auto-orbit therefore still spins the model about its own up axis,
  whatever tilt the trackball holds.
- The fling machinery (§1, §2) is unchanged: it samples and coasts in the plane
  of summed drag angles (about screen-up, about screen-right), and each step's
  increment turns the trackball.
- **Reset:** the turntable pose jumps to its target and the trackball takes up
  the difference in the same frame, so the picture does not move. The
  trackball's rotation vector then glides to zero on the §3 spring: one
  rotation about one axis, the short way. An idle reset under a running
  auto-orbit keeps the current yaw as the target.
- **MCP:** `get_orbit` reports the azimuth / elevation of the pose on screen
  (trackball folded in, roll dropped). `set_orbit` with an azimuth or an
  elevation folds the trackball into the turntable pose and clears it.
- What is given up: the model no longer levels itself. Only a reset (Space,
  double pinch, idle) straightens it.
- **Android** has no pitch, roll or MCP: the model rotation is
  `R(trackball) · RotY(spin)`, where `spin` is the turntable angle, frozen from
  the first swipe. A reset (double tap, idle) sets `spin` to 0, hands the
  difference to the trackball in the same frame and glides it home; the
  turntable then eases back in from yaw 0. The model transform goes to the
  renderer as the scene transform (`setSceneTransform`), not folded into the
  view matrix, so the sky, the IBL and the lights stay put while the model
  turns, as on the desktop legs.
- The no-rig camera fallback (a runtime without `XR_DXR_view_rig`) ignores the
  trackball.
