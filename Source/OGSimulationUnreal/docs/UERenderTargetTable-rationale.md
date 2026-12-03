<!-- SPDX-License-Identifier: MPL-2.0 -->
# `UERenderTargetTable.h` and `.cpp` — rationale

The table is the Unreal render sink of og-simulation's `TickDriverPresenter`: it maps a simulation id to the actor
the presenter moves, applies a root pose to that actor, and reads back where the actor's root is. The source holds
the licence, a docs pointer, code, one guard tag and its `checkf` messages; this file carries the why. The one
prohibition lives in `UERenderTargetTable-guards.md`.

**If this file and the source disagree, the source is authoritative and this file is stale.**

---

## 1. Placement and callers

The table is host code: it reads Unreal types and lives in the MPL-2.0 OGSimulationUnreal module. It names no game
type and no physics backend. It models og-simulation's `TickDriverRenderSink` concept (`TickDriverConcepts.h`):
`applyRootPose`, `readAnchor` and `name`. The presenter calls those three from `present_GameThread`, on the game
thread; the game calls `registerTarget` and `unregisterTarget`, also on the game thread. `UESessionPresentation::present`
calls `finishPresent` after each present (§4), also on the game thread. Nothing else touches it, so
it holds no lock and no atomic, and it reads none of og-simulation's tick-driver thread masks.

**Callers today:** the tick-driver host `TickDriverBackendUImpl` (this module's header template since og-tickdriver
task 15e; the brawler's Jolt host, instantiated in OGBrawlerUnreal) owns one table as
`m_renderTargets`. It registers each character on its Ready path, next to the presenter's own `onRegistered`, and
unregisters it next to the presenter's `onUnregistered` (`TickDriverBackendUImpl-rationale.md` §5).

## 2. What it holds

One entry per registered id: a weak pointer to the actor and the actor's name in UTF-8, taken at registration. An
entry whose actor is gone, or was never there, is a target the presenter skips: `applyRootPose` writes nothing and
returns empty, and `readAnchor` returns empty. That is the contract the presenter relies on (its rationale §5): a
target whose engine object is gone is the one whose anchor read is empty. The engine's weak pointer reads a
destroyed actor as gone, as the engine-hosted render path's weak pointer did.

The presenter keeps its own id-to-slot table, and it iterates that one; the table here is looked up by id only, so
its container order never reaches a line.

## 3. Registration

`registerTarget` takes the id, the actor, the expected root component and the role, and:
1. stores the entry (an empty actor stores an entry too, so the presenter's target count and this table agree);
2. in a non-shipping build, `checkf`s that the actor's root component is `expectedRoot`, the component the game
   names as its render root. The apply moves the actor, so the root is what moves, and the checks read the root's
   translation; the engine-hosted render path read the brawler's capsule instead. The brawler's capsule is its root
   by construction (`OGBrawlerUECharacter.cpp`, `RootComponent = GetCapsuleComponent();`), and this check turns a
   later change of the root into a failure at the first registration, not a silent change of what the checks read.
   The brawler passes `GetCapsuleComponent()`;
3. switches the root's physics simulation off (`SetSimulatePhysics(false)`), so the engine's own physics never
   moves the actor between two applies (`OGBrawlerUECharacter-rationale.md` §1.2 for the brawler's capsule);
4. logs one `[SimHost.RenderTarget]` line: the role, the id, whether the root still simulates physics, and the
   names of every primitive component of the actor that still does (for the brawler, the cosmetic camera-axis
   sphere).

**The line's text is frozen.** Its field names (`capsuleSimulatesPhysics`, `simulatingComponents`) are the ones the
brawler's host printed before the table existed, kept byte for byte so a session before the move and one after it
print the same line; for another game the first field is its root's state.

**The log category is `LogOGSimHost`.** The line goes to it at `Log`, through the engine's UE_LOG. The category is
declared, exported, in this module's `OGSimulationUnreal.h` and defined in `OGSimulationUnreal.cpp`, under the name
the brawler's host lines have always used, so `Config/DefaultEngine.ini`'s `LogOGSimHost=Warning` still governs it.
The line appears exactly when the old UE_LOG line on LogOGSimHost at Log did, under the same category name and with
the same text.

*History.* Between og-tickdriver tasks 9 and 11 the category was declared in the game module, which this module
cannot name, so the owner passed it to the constructor as an engine log-category reference and the table logged
through the engine's category-reference macro (UE_LOG_REF), which applies the same verbosity test as UE_LOG: the
category's runtime suppression, against its compile-time verbosity. Task 11 moved the category into this module, and
the table took the plain UE_LOG and lost its constructor parameter.

## 4. The doors

* **`applyRootPose(id, position, rotation)`** converts the position out of the anchored sim frame to Unreal's
  centimetres and axes (`ueFrame::positionToUe` with `ueWorldAnchor::anchor()`) and the given rotation to an Unreal quaternion (`ueFrame::rotationToUe`), or, when there is
  none, keeps the actor's own quaternion, and moves the actor with no sweep and the engine's teleport
  (`⛔G-01`). It returns the actor's location after the move, read back from the engine, in og-simulation lengths:
  where the engine actually put it, which the presenter records as the applied position. The engine does not move a
  component whose new location equals the old one within its no-move threshold, so this is not always the pose
  passed in (`TickDriverPresenter-rationale.md` §8).
* **`readAnchor(id)`** is the root component's world translation, in og-simulation lengths, in the anchored sim frame.
  It is the position the presenter's held and applied checks compare, and the `from=` of its first-apply line. For an
  actor it equals the actor's location (the engine defines the actor's location as its root component's).
  **The name is the render read-back's, not og-sim's `WorldAnchor`** (og-brawler-bevy's design review, N-7): it is the
  point the presenter anchors its checks on, and it predates the world anchor. The world anchor is the sim frame's
  origin; `readAnchor` converts through it like every other position.
* **`name(id)`** is the actor's name at registration, or an empty string. No moved line prints it.
* **`finishPresent()`** is the world anchor's running range check (og-brawler-bevy task 31). `applyRootPose` records each
  target's sim position as it applies it; `finishPresent` passes that frame's list to a `worldAnchorRange::Crossings`
  (`WorldAnchorRange-rationale.md` §3), built on first use with `[OGWorld] AnchorRange` (`UEWorldAnchorConfig-rationale.md`
  §2), and logs each new crossing as one Warning on `LogOGSimHost`:
  `[Anchor.Range] simId=<id> distance=<m> limit=<m> frame=<GFrameCounter>`. A body that stays out logs once; it logs again
  only after it comes back in range. A frame that applied nothing (the presenter built no render poses) is skipped, so it
  does not reset the memory. The line reads as og-brawler-bevy task 13's, with `frame=` in place of its `tick=`: the table
  sees presented frames, not simulation ticks. It checks the presented position, interpolated between steps, where task 13
  checks the step's bodies.
  At the zero anchor and the default 4 000 m range nothing logs on ThirdPersonMap, whose spawn points are within 30 m of
  the origin.

**Both reads return `std::optional<glm::dvec3>`:** the actor's double-precision location, never rounded to float.
The engine stores positions in double. A float would round the anchor to steps of 9.5e-7 m at 10 m (2⁻²⁰ m; it
was about 6e-5 cm at 1,000 cm while the simulation ran in centimetres), far above the held check's 1e-8 m (1e-6 cm)
tolerance, so the MOVED count and the applied check's `exact` count would change.

## 5. Units and axes

Every pose crossing the table goes through `UEFrameConversion.h` (its rationale §3 has the rules): the position in
by `ueFrame::positionToUe` and the rotation by `ueFrame::rotationToUe`; the two reads out by `ueFrame::positionToSimD`,
which keeps the engine's double. Both positions go through the world anchor (`WorldAnchor::toWorld` in, `toSimD` out); the
rotation does not. So the table follows og-simulation's units and axes (`simFrame`) and its anchor with no edit of its
own. At the zero anchor the two position conversions are `vectorToUe` and `vectorToSimD` bit for bit, ±0 included
(`UEFrameConversion-rationale.md` §6).

`kCentimetresPerLength` is the number of engine centimetres in one og-simulation length,
`simFrame::kUeCentimetresPerUnit`: 100.0, because the simulation runs in metres. `lengthFromCentimetres`
divides a centimetre value by it, for centimetre console variables (`og.Render.ErrorCorrectionMaxCm`, which this
module's `UEPresentControls.cpp` converts since og-tickdriver task 15c).

In metres and the Y-up frame the in-conversion maps an og position p to Unreal's `100·(−p.z, p.x, p.y)`, exact in
double, and the reads map Unreal's `(x, y, z)` to og's `0.01·(y, z, −x)`, divided in double (`UEFrameConversion-rationale.md`
§3). Until og-sim-metres-yup's flips U and X (tasks 17 and 19), in centimetres and Unreal's axes, every conversion
returned its input exactly: the in-conversion was the float-to-double copy the table made before (the deleted `uglm`
vector copy times 1.0, and its quaternion copy), and the reads were the double copy of the location (divided by 1.0
before).

## 6. Provenance

The table is the engine half of the brawler Jolt host's render apply and render-target registration, moved out of
the Jolt host (JoltBackendUImpl, its historical name; `TickDriverBackendUImpl` since og-tickdriver task 15b) by og-tickdriver task 9; the engine-free half went to og-simulation's `TickDriverPresenter`. What
moved here:
- the registration's `SetSimulatePhysics(false)` and its `[SimHost.RenderTarget]` line, with the same format;
- the apply's teleport and its rotation rule, with `TickDriverBackendUImpl-guards.md` G-04, retired there in favour of this
  file's G-01;
- the reads of the actor's location before and after the move, and of the capsule's translation, now one root read.

og-brawler-bevy task 31 (2026-12-03) routed both positions through the world anchor and added `finishPresent`, the
running range check.

What changed, and why each change keeps the behaviour:
- the weak pointer is to an `AActor`, not to the brawler's character class: the table needs only the actor;
- the physics switch and the log read the actor's root instead of the brawler's capsule: the registration's
  non-shipping `checkf` asserts they are the same component;
- the host's category was passed in rather than named until og-tickdriver task 11, which moved it into this module (§3);
- the length conversions were identities (§5); og-sim-metres-yup task 7 routed them through `UEFrameConversion.h`,
  and its flips U and X made them the metre, Y-up map.
