<!-- SPDX-License-Identifier: MPL-2.0 -->
<!-- lint-external-ref: canonicalZero -- og-brawler-bevy's C API (cpp/capi/OgbWorldStream.h), another repository, outside every scan root -->
# `UEWorldAnchorConfig.h` / `UEWorldAnchorConfig.cpp` — rationale

Unreal's world anchor: where the anchor comes from (the ini), how it is checked, and the session-start refusal. The files
hold the licence, a docs pointer and the code; this file carries the why. They have no guards file.

**If this file and the code disagree, the code is authoritative and this file is stale.** Fix this file.

---

## 1. What it is for

og-sim's `WorldAnchor` (`WorldAnchor-rationale.md` in og-simulation) moves the simulation's frame to an anchor so that
positions far from the world origin stay precise. Unreal's position crossings take the anchor from `ueWorldAnchor::anchor()`
(the list is `UEFrameConversion-rationale.md` §3). This file decides what that anchor is, and refuses a session whose anchor
is bad or whose spawn points are out of its range.

**Equivalent by default.** With no ini value the anchor is (0, 0, 0). At the zero anchor every crossing is bit for bit what
it was before the anchor existed, ±0 included (`WorldAnchor-rationale.md` §3; `UEFrameConversion-rationale.md` §6). Nothing is
logged.

## 2. The ini

| key | in | meaning | default |
|---|---|---|---|
| `[OGWorld] Anchor=x,y,z` | the Game ini, else the Engine ini | the anchor in world metres, **og axes** (x = UE Y, y = UE Z, up, z = −UE X; not UE's axes or centimetres) | absent: (0, 0, 0) |
| `[OGWorld] AnchorRange=m` | the same | the range for the start and running checks, in metres; 0 means the default | absent or 0: 4 000 m (`worldAnchorRange::kDefaultRangeMetres`) |

The components may be separated by `,` or `;`. A `-ini:Game:[OGWorld]:Anchor=…` override on the command line is split on
`,` by Unreal's parser, so a command line writes `Anchor=29952;0;29952`. Spaces and tabs around a number are ignored.

**The same value on every peer.** The server and every client must use the same anchor, since presented positions convert
back through it. The key is not replicated; it is the deployment's config, like the rest of the ini.

**Read once.** `configured()` reads both keys the first time it is called and keeps the result for the process. The anchor
is fixed for the process's life. A change takes a restart.

## 3. Validation

`settingsOf(anchorText, rangeText)` is engine-free and inline, so the tests call it directly. It returns:

- **unreadable** (`readable == false`): the anchor is not three finite numbers; or the range is not one finite number, or is
  negative. An `Anchor=` key with an empty value is unreadable too, not absent.
- **a fault**: `worldAnchorRange::checkAnchor` (`WorldAnchorRange-rationale.md` §2) on a readable anchor: not integer metres,
  or X/Z not chunk-aligned.
- **valid** otherwise.

**A −0 component is read as +0.** `strtod` gives −0 for `-0`. With a −0 anchor component, `toSim` would turn a −0 position
into +0 (`WorldAnchor-rationale.md` §3), so `Anchor=-0,0,-0` would not be the identity. `settingsOf` maps a zero component to +0
(`value == 0.0 ? 0.0 : value`) and leaves every other value alone, as og-brawler-bevy's C API's `canonicalZero` does to a
manifest's anchor.

**The lattice is 64 m from the origin (assumed).** Unreal has no terrain chunks yet, so `kChunkMetres` (64) and
`kLatticeOriginX/Z` (0) are this file's constants. They match og-brawler-bevy's default world. When Unreal has a chunked
landscape, its lattice replaces them.

`anchor()` returns the configured anchor only when it is valid, and the zero anchor otherwise. A process whose anchor is bad
refuses its session (§4) and never converts a position with it. The `og.sim.ImportStaticGeometry` console command runs
without a session, so without the refusal: it converts with the configured anchor when that is valid, and with the zero
anchor when it is not.

## 4. The start refusal

`refuseAtStart(world, isAuthority, reason)` is the last test of the session's start rule (`UESimulationSession-rationale.md`
§23). It runs on a dedicated server and on a client, and it refuses with `ueSessionRefusal::refuse`
(`UESessionRefusal-rationale.md`), so a dedicated server exits with code 3:

| case | line |
|---|---|
| unreadable | `[SimHost.Refused] ini=[OGWorld] value=Anchor=<text>;AnchorRange=<text> reason=bad-anchor-unreadable` |
| a fault | `[SimHost.Refused] ini=[OGWorld]Anchor value=(<x>,<y>,<z>) reason=bad-anchor-not-integer-metres` or `…-not-chunk-aligned` |
| a spawn point out of range | `[SimHost.Refused] spawn=<PlayerStart name> value=distance=<m>,limit=<m> reason=beyond-anchor-range` |

**The spawn points are the world's `APlayerStart` actors.** `worldAnchorRange::firstBeyond` takes their locations in world
metres, og axes (`ueFrame::vectorToSimD`, unanchored), and converts them through the anchor itself. The first one beyond the
range refuses the session. This is og-brawler-bevy task 13's start-time check: there the spawn points come from the peer
config.

**The `[Anchor]` line.** A session that starts with a non-zero anchor logs
`[Anchor] world=(<x>,<y>,<z>) role=authority|client range=<m>` once, at `Warning` on `LogOGSimHost`. The project's
`DefaultEngine.ini` sets that category to `Warning`, so the line shows by default: the ini is per process and not
replicated, and nothing else compares the server's anchor with a client's, so a peer started with a different anchor
(a `-ini:` override on one peer only) is visible in both logs. At the zero anchor nothing is logged: the default stays
silent. og-brawler-bevy's C API logs its `[Anchor]` line at
every peer start.

The running check, while the session presents, is `UERenderTargetTable-rationale.md`'s.

## 5. Tests

`UEFrameConversion.Anchor.TheIniValueIsParsedAndValidatedAsTheCApiValidatesTheManifest` (in `UEFrameConversionTest.cpp`):

- no value gives the zero anchor and the default range;
- both separators and surrounding spaces are accepted, and a range of 0 means the default;
- an off-lattice anchor is `NotChunkAligned`, and a fractional datum or component is `NotIntegerMetres`;
- two or four numbers, letters, an empty field, NaN and an overflowing number are unreadable;
- a negative, non-finite or suffixed range is unreadable;
- a −0 component is read as +0.

The refusals are seen in headless dedicated-server runs on ThirdPersonMap (og-brawler-bevy task 31's notes).

## 6. Provenance

og-brawler-bevy task 31 (2026-12-03): Unreal's anchor, under the lead's ruling that the ini and where it is read are part
of the task.
