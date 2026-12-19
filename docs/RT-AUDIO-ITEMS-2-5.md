# RT Audio items 2–5: work in progress

Item 1 (real Bedrock collision shapes/openings) is paused at the user's request.
All results below still depend on the existing full-cube world adapter and its
unverified unloaded-chunk semantics. Synthetic tests do not validate doors or
in-game acoustics.

**Checkout status:** the unified source-ray budget
(`include/spr/SourceRayBudget.hpp`), the audibility-prioritized scheduling
(`include/spr/SourceScheduling.hpp`), the movement snap-on-revoke, and the
`ReflectionMotionGuard` connection are implemented in code with new host tests
(`source_ray_budget_test`, `source_scheduling_test`). Those tests were written
in this session but the suite was not executed here, and nothing has been
validated on a device. Treat every claim below as static evidence only.

## 2. Paths around obstacles

The experimental corner solver now tries at most two bends. It first checks the
source-to-first-bend leg, then checks the next leg and, if obstructed, generates
candidates near that second obstacle. It accepts a two-bend candidate only if
both remaining legs are clear; the published spatial position is the last bend
(nearest the listener). It stays below a caller-supplied cast limit and applies
a lower maximum gain to two-bend paths. This is a bounded geometric
approximation, not wave diffraction. A synthetic staggered-two-wall test
checks all three legs, sealed walls, and exhausted budgets.

Previously a short-lived cached corner path could be reused without rechecking
geometry when the shared budget was exhausted. That reuse is disabled: stale
cached paths must not authorize an opening after the world changes. Position and
DSP gain/filter smoothing still handle transitions, but budget starvation can
cause a valid path to disappear until it can be measured again.

## 3. Source reflections

The existing experimental mirror-plane solver checks the source/surface and
surface/listener legs, measures excess distance, and uses the hit material's
reflectivity. Its early-only EFX send is bounded by existing wet authorization;
room/late effects remain shared. Material identity and device output are not
fully verified, and sampling is still sparse.

## 4. Movement

Existing position interpolation and audio-thread gain/filter slewing remain in
place. A corner path is freshly checked before it can raise its direct gain;
no cached path is reused when ray budget is exhausted. When a fresh check does
not re-establish a previously active path (revoked by geometry, or starved by
the budget), the redirected position now **snaps back to the true source**
instead of gliding — the glide itself could otherwise pass through geometry
that closed since the path was verified. Gliding toward a newly verified bend
stays, because every leg of that path was checked in the same update. This
trades some continuity for wall safety and does not yet establish smooth live
door changes.

## 5. Ray budget and scheduling

All source-related casts in one `FmodSourceOcclusion::update` pass now draw
from one explicit ceiling, `SourceRayBudget` (`kLimit = 448`):

* **Primary partition, 400 casts:** direct occlusion plus legacy
  direction-evaluation rays.
* **Auxiliary reserve, 48 casts:** corner paths plus source reflections, with
  up to 32 on one corner search and a six-cast reservation for reflection
  candidates when enough budget remains. Room casts retain their independent
  400-cast `RoomRayBudget` ceiling.

The `SourceRayBudgetWorld` wrapper denies a cast at zero allowance and flips
`queriesAvailable()` to false, so bounded searches abort fail-closed instead of
reading a denial as a clear path. A denied source is **deferred whole**: its
existing gain/cutoff/redirect targets stay untouched, and a bounded deferral
counter (`Slot::budgetDeferrals`, capped at 8) promotes it in the next update
so far sources cannot be starved forever.

Sources are ordered each update by `SourceScheduling`: never-evaluated first,
then budget-deferred sources, then sources with a known useful opening, then
nearest (loudest) first, with a deterministic index tie-break. Sampling axes
still rotate to reduce directional bias. Direct occlusion and legacy
direction-evaluation casts are no longer outside the ceiling; they are the
primary partition. Audibility- and opening-prioritized scheduling is
implemented in code but, like everything above, is untested on a device.
