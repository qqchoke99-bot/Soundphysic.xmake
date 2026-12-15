# RT Audio items 2–5: work in progress

Item 1 (real Bedrock collision shapes/openings) is paused at the user's request.
All results below still depend on the existing full-cube world adapter and its
unverified unloaded-chunk semantics. Synthetic tests do not validate doors or
in-game acoustics.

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
no cached path is reused when ray budget is exhausted. This trades some
continuity for wall safety and does not yet establish smooth live door changes.

## 5. Ray budget

The corner and source-reflection probes share **48 auxiliary casts per update**
across sources, separate from the existing 400-cast room ceiling. Up to 32 of
the remaining casts may be used on one corner search, reserving six for
reflection candidates when possible. Source order and search axes rotate to
reduce starvation and systematic directional bias. Existing per-source direct
occlusion and legacy direction-evaluation casts are separate from these 48;
this is not yet a unified ceiling on every source-related ray. Audibility- or
opening-prioritized scheduling is not finished.
