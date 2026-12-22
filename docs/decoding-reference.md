# Decoding reference: original Just Cause PC assets

Scope: every established format and reverse-engineering result needed to load and run the original PC installation in a native runner, emphasizing **models, physics and textures**.

Provenance:

- `jcause` (original tree) holds the baseline decoders and the broadest corpus validation.
- `jcause-rework` holds the latest M-series evidence (M1–M79), including corrections that supersede earlier labels.
- Where they disagree, the rework M-series result is used and the old claim is recorded in [§11](#11-corrections-to-earlier-labels).

Labels used below: **established** (shipped bytes and/or guest execution), **inferred** (a labelled interpretation with evidence but no guest proof), **native** (a deliberate remaster approximation), **unknown** (not established; raw data must be preserved).

This is a reference for implementation, not a parity claim. A field being documented does not imply the original visual or gameplay behavior is fully reproduced.

---

## 1. Installation, archives and the property-tree foundation

### 1.1 `pc.tab` and `pc*.arc`

- Header: `u32 version=3`, `u32 page_size=0x800`, `u32 archive_count=5`.
- Records: `u32 id`, `u32 page`, `u32 size`; 7,000 shipped records, 84,012-byte file.
- `virtual_offset = uint64(page) * page_size`.
- The five ARC files form **one concatenated stream**. Do not use `archive = offset >> 30`.
- For archive *i*: `file_offset = virtual_offset - sum(previous actual file sizes)`.
- Reject records outside the stream or crossing an ARC boundary.
- `pc0.arc` is `0x3FFF9000` bytes, not 1 GiB. Four records start at offset zero in `pc1..pc4`.
- ID lookup is binary search over records sorted by the opaque `u32 id`. Duplicate IDs and zero sizes are rejected.
- No general top-level record name table or ID-to-filename hash is established. The engine asks the archive layer by ID/path; names come from SARC entry tables inside the payloads.

### 1.2 SARC v4 containers

```text
+0x00 u32 version_prefix = 4
+0x04 char magic[4] = "SARC"
+0x08 u32 variant = 1 or 2
+0x0c u32 entry_table_size
+0x10 entries...
```

Entry:

```text
u32 name_length
char name[name_length]   // printable ASCII, no NUL
u32 offset               // absolute from SARC start
u32 size
```

- Payload starts at `16 + entry_table_size`.
- Offsets are monotonic; ranges stay inside the container.
- The last entry may be a build path with real payload; treat it normally.
- Shipped: **3,309 SARCs, 199,902 validated entries**.
- Lookup is case-insensitive; `\` and `/` compare equal; a bare basename matches full build paths.
- Duplicate results retain record order, then entry order.
- `variant` is preserved but not interpreted.
- Typical payload names inside the stream: `.rbm` 6,171, `.lod` 2,763, `.pfx` 1,432, `.blo` 1,232, `.cgd` 881, `.pfs` 773, `.spg` 765, `.epe` 641, `.bfsm` 400, `.anim` 300, `.bl` 201, `.csv` 185, `.rds` 92, `.dmf` 92, `.fsm` 65, `.seq` 20, `.xml` 12, `.abc` 3, plus `.sab`/`.sob` audio banks.

### 1.3 Raw Property tree (`.bl`, `.epe`, binary `.dmf`, `.blo` chunks, `.pfx` payload sections)

```text
node     := u8 section_count, section[section_count]
section  := u16 type, u16 element_count, payload
type 1   := named child nodes:   u32 name_len, ASCII name, node
type 2   := named variants:      u32 name_len, ASCII name, variant
type 3   := ASCII tag: element_count bytes
type 4   := hashed child nodes:  u32 id, node
type 5   := hashed variants:     u32 id, variant
```

Variants:

| ID | Payload |
|---:|---|
| 0 | Null, no payload |
| 1 | `i32` |
| 2 | `f32` |
| 3 | `u16 length`, bytes |
| 4 | 2 × `f32` |
| 5 | 3 × `f32` |
| 6 | 4 × `f32` |
| 7 | 9 × `f32` |
| 8 | 12 × `f32` |
| 9 | count + count × `i32` |
| 10 | count + count × `f32` |

- Root list is consumed until EOF.
- Recursion limit 64; strings cap `0x7fff`; arrays cap one million elements.
- Hash IDs stay numeric unless separate evidence links them to names.
- Recursive lookup checks the current node, named children, then hashed children.
- Command strings split on space, tab, CR and LF.
- Type 0 represents authored no-value entries.
- Failed one-root parsing leaves output untouched, which is why `.blo` walkers can scan forward safely.

**Matrix warning.** Never assign one universal matrix convention. `.blo` world transforms use row-major basis rows; mission vehicle/agent spawns read values `0..2` as forward; vehicle seat/mount matrices use basis columns plus translation; trigger volume rows are diameters. Preserve all 12 floats and apply class-specific interpretation.

---

## 2. Models, world instances and prototypes

### 2.1 RBMDL (`.rbm`) geometry

Header:

```text
+0x00 u32 format_version = 5
+0x04 char magic[5] = "RBMDL"
+0x09 u32 lod = 1
+0x0d u32 flags = 3
+0x11 u32 unknown_11 = 1
+0x15 f32 bounds_min[3], bounds_max[3]
+0x2d u32 material_count
```

Per material:

```text
u32 name_len, char name[name_len]
four times: u32 texture_len, char texture[texture_len]
f32 constants[16]       // shipped: twelve 1.0, then four 0.0
f32 opacity             // shipped census: 1.0
u32 primitive = 3       // triangle list
u32 vertex_count
vertex/attribute streams
material-specific tail
u32 index_count         // multiple of 3
u16 indices[index_count]
u32 sentinel = 0x89abcdef
```

- Positions must be finite and within declared bounds within `0.01`.
- Structural stream detection uses count words, valid indices, the sentinel and next-material boundaries.
- SoA layout: `f32 positions[3N]`, repeated `u32 N`, then 12/16-byte attributes.
- Skinned layout adds a repeated count and bone stream before indices.
- `unknown_11`, several material tails and some texture/shader bindings remain unknown.
- Corpus: 92,761/93,292 `.rbm` entries (6,104/6,171 names) parse at the N0.2 baseline; 531 entries/67 names were `*Skinned*` and initially rejected.

**Material layouts** (exact-name branches; other casing can intentionally keep legacy decoding):

| Material/family | Layout |
|---|---|
| Generic `Diffuse`, `Window`, `Specular`, `Facade`, `DiffuseAlpha`, `DecalPoster` | 24 B interleaved: position@0, encoded normal@12, UV@16 |
| `CarPaint`, `Chrome`, `Road`, `DecalAlpha`, `DecalOverlay`, `DecalFaction`, `FactionDecal` | SoA12: UV@0, encoded normal@8 |
| Exact `DiffuseVertexColors`, `WaterSurface` | SoA16: UV@0, raw colour@8, encoded normal@12 |
| Other-cased those names | Legacy SoA16: UV@0, i8 normal@8, raw colour@12 |
| `FacadeBump`, `DiffuseBump`, `VegetationBump` | 32 B: position@0, basis COLOR0/1/2@12/16/20, UV@24 |
| `FacadeVertexColorsBump`, `DiffuseVertexColorsBump` | 36 B: basis@12/16/20, raw COLOR3@24, UV@28 |
| `FacadeVertexColors` | 28 B: raw COLOR0@12, encoded COLOR1 normal@16, UV@20 |
| `VegetationTex1` | 32 B: position@0, FLOAT3 normal@12, UV@24 |
| `VegetationTex1A`, legacy `VegetationTex1`, legacy `VegetationBump` | 32 B: legacy packed normal@12, UV@24 |
| `VegetationDetailVertexColors` | 44 B: FLOAT3 normal@12, raw colour@24, UV@28, second UV@36 deferred |
| `VegetationFoliageBillboard` | 40 B: position@0, packed words@12/16/20, UV@24, card data@32/36 |
| `EmissiveAlpha`, `AdditiveAlpha`, `Movie` | 20 B: position@0, float UV@12; no normal |
| `Halo` | 20 B: position@0, COLOR0 corner@12, COLOR1 tint@16; no normal |
| `*Skinned*` | SoA positions; attributes 12/16/20/28/32/36 B |

Colour and normal rules:

- D3DCOLOR memory order is `B,G,R,A`.
- Encoded vector: `(2R/255-1, 2G/255-1, 2B/255-1)`.
- Legacy packed normal: signed `i8 / 127`.
- Raw vertex colour: `(R,G,B)/255`, no `2c-1`.
- Basis COLOR0 is world normal/Z, COLOR1 X, COLOR2 Y.
- Halo UV is `{byte14,byte13}/255`; tint is raw COLOR1.
- Skinned attribute word zero uses the encoded normal (alpha byte usually 128).
- Skinned attributes below 20 B use UV@4; 20 B and larger use UV@12.
- The Road guest VS never consumes attr+8; the native generic decode is beneficial but not guest-exact.
- Extra tangent/detail words and second-UV semantics are not all decoded.
- Foliage-card CPU expansion is a native reconstruction, not the original billboard shader.

### 2.2 Skin stream and vertex skinning

```text
u32 vertex_count
N × {
    u8 weight[4]
    u8 palette_index[4]
}
21 × u32 palette_block:
    word 0 = 1
    word 1 = vertex_count
    word 2 = 0
    words 3..20 = up to 18 global bone indices, then 0xffffffff filler
```

- Newest code allows 18 real palette entries; older comments saying 17 are stale.
- Weighted palette indices resolve to global skeleton indices.
- Zero-weight slots are ignored; shipped weight sums are 252–255, so normalize.
- `kc_003_lod1` has palettes 5/8/17/11/1/1 and max global bone 20.
- Skinned parsing is opt-in through `allow_skinned_bind_pose`; `--no-animation` keeps the authored bind pose.

### 2.3 `.lod` and LOD selection

- Text lines are `.rbm` paths or `-` placeholders; LF, CRLF and trailing NUL padding are accepted.
- An optional final float (`1.0`, `0.2`) is preserved.
- The viewer resolves each listed mesh by basename through SARC; the first parseable level is the synchronous base mesh.
- Runtime screen-pixel thresholds are computed, not read from that float. Its semantics are unknown.

### 2.4 Winding, coordinates and units

- RBMDL positions are source-local, Y-up, metres. No global axis conversion or unit rescale in the parser.
- Shipped meshes have mixed winding; no universal index swap is valid.
- Positive signed volume means outward CCW in right-handed object space.
- The Vulkan Y-flipped projection makes those triangles appear clockwise.
- The world loader normalizes closed meshes by majority signed-volume sign and skips open sheets, terrain and degenerate cards.
- Skinned character RBMDLs need the opposite convention from ordinary world meshes.
- Negative instance determinants reverse apparent winding.
- A1M1 example: `fishing_net_pole_lod1pc.rbm` flipped (volume -0.121595); `fish_stand_crate_empty2pc.rbm` was open and skipped.
- Correct culling vs no-cull differs ~2.5%; reversed culling ~58.8%.
- Character height fitting is a separate native concern, not an RBMDL scale field.

### 2.5 `.blo` scene records and `.cgd` placements

File/top-level record:

```text
file +0x00: 01 04 00 01 00
file +0x05: u32 header_hash

record +0x00: 01 04 00 01 00
record +0x05: u32 instance_id
record +0x09: 01 05 00
record +0x0c: u16 flags
record +0x0e: b1 ef ca 0a 08      // Matrix4x3 id + variant type
record +0x13: f32 basis[9]        // row-major rotation * scale
record +0x37: f32 translation[3]
record +0x43: property data
```

- `world = basis * local + translation`; transpose the 3×3 into column-major host matrices.
- Nested records omit the instance-ID header; they share the parent coordinate space and composition is not applied.
- Common nested prefix `01 05 00`, flags, child tag, `01 01 00 00 00`; provinces use `01 00 00 00 00` before the marker.
- Property-first children can place `.lod` strings before transforms; scan the whole span.
- String forms: `03,u16len,text` and `01 03 00,u16len,text`.
- Instance trees terminate with `01 03 00 04 00 "inst"`.
- Record discovery uses the transform marker plus recognized headers; unclassified markers stay excluded.
- `.blo` references `.lod`, not `.rbm`; `.pfx` strings are separate attachments.
- Flags, the full tagged-tree grammar and parent/child composition remain undecoded.

Damageable retention (only when class `0xef911d14` = `CDamageableObject`):

| ID | Meaning |
|---|---|
| `0xb8fbd88e` | display name |
| `0xea402acf` | intact `.lod` |
| `0xd221db60` | destroyed `.lod` |
| `0x0de66400` | death tokens |
| `0xb701bfea` | enable tokens |
| `0x8c15bd26` | health |
| `0xfdd85bfa` | mirrored-health fallback |

The scan walks flat `<u32 id><u8 variant type><payload>` records; a malformed sequence abandons optional retention without failing scene parsing.

`.cgd` placement:

```text
+0x00 u32 0x83030314
+0x04 u32 variant = 1 or 2
+0x08 u32 transform_count
+0x0c u32 lod_count
+0x10..0x40 remaining header fields
+0x44 f32[16] transforms[transform_count]
then   u16 lod_indices[transform_count]
tail   graph data and NUL-terminated .lod strings
```

Transform basis uses row vectors; translation is floats `12..14`. `.cgd` is placement/procedural data, not terrain or the primary instance container.

### 2.6 Entity prototypes: `.ee`/`.epe`, agent and vehicle fields

Mission `.ee` references resolve by basename with extension swap to `.epe`. `.ee` is a reference spelling, not a separate observed magic container.

Vehicle roots accepted: `CCar*`, `CAirPlane*`, `CBoat*`, `CSubmarine*`. Helicopter, motorbike and tank roots remain outside the decoder. Composite stubs are followed to the accepted root while preserving occupants.

Vehicle string fields:

| ID | Meaning |
|---|---|
| `0xb8fbd88e` | object name |
| `0xef911d14` | class |
| `0xc16ed911` | display name |
| `0x3e730608` | modifier |
| `0xdfe26313` | body `.lod` |
| `0xe2cfbec7` | tire `.lod` |
| `0x4a1c81fc` | damaged tire `.lod` |
| `0x62b03494`, `0xe82d4eb5` | physics/effect `.pfx` |
| `0xfbb640e5` | `.dmf` |
| `0xb0ecdc44` | paint `.bmp` |
| `0x274e57fb` | mounted weapon name |

Mount/occupancy:

| ID | Meaning |
|---|---|
| `0xa4ab5487` | mount `.lod` |
| `0x316ec15e` | mount Matrix4x3 |
| `0x2f61d80e` | actual `has_mg` gate |
| `0x5796b6e7` | driver-seat Matrix4x3 |
| `0x0a7f8a7d` | composite passenger |
| `0x260d2d2b` | composite gunner |
| `0xb8ea267e` | composite driver |
| `0x8a27fd04` | composite vehicle |

Gun limits in field order: `0x9b92cd11` min pitch, `0x29ae9b9d` max pitch, `0x71b9da94` min yaw, `0x9fcd3bc1` max yaw.

- Mount/seat translation uses values `9..11`; mount/seat yaw is `atan2(values[2], values[8])`.
- Limits apply only when a translated or rotated mount exists.
- Unarmed prototypes can name a weapon while `has_mg=0`.
- Named exports also provide `drivers_seat_symetric`, `has_sp`, `has_back_seats`, `sp_offset`, `back_seat`.
- Named `pitch_speed`/`yaw_speed` have no evidenced hashed IDs; radians/second is a labelled assumption.

Agent prototype IDs:

| ID | Meaning |
|---|---|
| `0xef911d14` | `CAgentType`/`CPDAgentType` |
| `0xb8fbd88e` | display name |
| `0x206d0589` | key-character `.lod` |
| `0xdfe26313` | soldier paperdoll body `.lod` |
| `0xdbb70e08` | `.skl` |
| `0x4ee10b6d` | upper-body animation set |
| `0x97fbdb91` | full-body animation set |
| `0x00289e92` | base behaviour |
| `0x721305f0` | max health |
| `0xe901211e` | shooting skill |
| `0xca3d2419` | weapon ID |
| `0xe2704360` | faction |
| `0xa0cc3516` | death-token list |

Character `.lod` falls back to the body `.lod`; missing numeric defaults return `-1`.

### 2.7 `.dmf` vehicle damage descriptors

- 121 binary Raw Property files and four text exports shipped.
- 1,371 binary parts share 13 hashed fields:

| ID | Named field |
|---|---|
| `0x64830352` | Initial Model |
| `0x983a38a9` | Damaged Model |
| `0x84094c5a` | PFX File |
| `0x8b738ef2` | Shape Reference |
| `0x2c414061` | Child Shape |
| `0x3d61ca08` | IsWindow |
| `0x12bd001a` | ShouldBreak |
| `0x9e2eafa7` | ConstraintIndex |
| `0xefd4166e` | Center |
| `0xa2ec1439` | Mass |
| `0x16633668` | BreakAt |
| `0x7523f53f` | Health |
| `0xfbbe8c5d` | DmgHealth |

- Root `0x0db3a5aa` carries attachment names under opaque slot IDs.
- Body part prefers the `_body_s` Shape Reference suffix, else the largest Health.
- DMF mass belongs to a damage part, not whole-vehicle handling.
- Attachment slot IDs have no shipped names.

Example: `lave_006_sheldon.dmf` has 20 parts, 8 slots, `LAVE_006_body_s`, body health 3000, damage health 2800, break at 500000, mass 1.000, total part mass 106, 10 windows.

### 2.8 Mission spawn fields (agents and vehicles)

| ID | Meaning |
|---|---|
| `0x0acaefb1` | Matrix4x3 transform |
| `0x6b7d9fdd` | level |
| `0xb8fbd88e` | display name |
| `0xef911d14` | class |
| `0x8eb5aff2` | `.ee` template |
| `0x6d9a2c64` | spawn/deferred event |
| `0x656f71ec` | road |
| `0x21e6cced` | patrol road |
| `0xdc916390` | matrix/spline name |
| `0x53d9223d` | spawned events |
| `0x3e760696` | destroy/explode events |
| `0x606ad651` | killed/done events |

Seat lists: enter `0x080a47a4`, `0x2a748f45`, `0x5408f582`; exit `0xe6420790`, `0xe86cc05c`.

Transform decode: position = values `9..11`; forward = normalize(values `0..2`); yaw = `atan2(forward.x, forward.z)`.

- Empty spawn trigger = present from level load; nonempty = deferred until that event.
- `CObjectSpawnPoint` additionally uses action list `0x78ae93e7`.
- Trigger matrix row lengths are diameters; half-extent = length(row) × 0.5. A1M1 50/200/1000 m triggers have X/Z lengths 100/400/2000.

Agent-specific IDs: `0x4d7531ac` character name, `0xdfe49873` behaviour XML, `0x29125a4a`/`0x4cea2345` patrol speed strings, `0xaf326f1e` death event, `0x64c4d98b`/`0x1fe353df` gun show/hide, `0xe1f06be0` max health, `0xc37438ce` shooting skill, `0xe2704360` faction, `0xb77db56b` weapon ID, `0xbd37d749` weapon name, `0xd2f9579a` disable distance, `0x1d8cb183` send-on-hit, `0x31386da9` report-health.

`CGroupSpawner` roots/groups carry no transforms or factions; template slots contain `.ee` references; count semantics and placement are unproven. Do not expand groups at invented positions.

### 2.9 RDS roads

```text
file     := magic[4] ("ROAD" | "ROA2"), u16 declared_splines, spline[...]
spline   := u16 name_len, char name[name_len],
            u32 width, u32 flags, u32 texture, u32 kind,
            u16 point_count, point[point_count],
            if ROA2: u16 branch_count, branch[branch_count]
point    := f32 x,y,z,scale
branch   := u8 key[8], u8 link_index, u8 lane, u8 point_index, u8 flags
footer   := u16 junction_count, junction[junction_count]
junction := f32 x,y,z, u32 link_count,
            (u32 spline_index,u32 point_index)[link_count]
```

- 599 shipped payloads parse: 563 `ROAD`, 36 `ROA2`; 3,273 splines, 46,012 points, 13,592 branches, 2,511 junctions, 5,286 links.
- Point records are 16 bytes; ROA2 branches 12 bytes; trailing zero padding 0–5 bytes.
- `width` is integer metres (1–25 shipped). `texture=-1` is default (`-2` also occurs); no texture-name table ships.
- `kind` ranges 0–7; A1M1 examples jeep 3, boat 1, jet 4, but these are examples, not a global enum.
- Flags are usually zero; `-1`, `-2`, `-8` occur. Point scale is 0.5 on 97.4% of points.
- 5,285/5,286 footer links resolve; 5,113 valid links lie within 1 m of their control point.
- Scale and the eight-byte branch-key semantics are unknown.
- `jun<island>.rds` supplies island road networks for minimap strokes; `<mission>_mission.rds` is AI paths, not minimap art.
- Straight control-point polylines beat Chaikin smoothing for minimap reproduction.
- Guest runtime road-point Y vs byte collision terrain remains unresolved.

---

## 3. Skeletons and animation

### 3.1 Shipped SKL v1

```text
+0x00 "SKL"                 // 3 bytes
+0x03 u32le version = 1
+0x07 u32le bone_count
+0x0b per bone:
      u32le name_len
      char name[name_len]
      u8 payload[140]
```

Payload: `+60` bind translation XYZ (`f32le`), `+72` parent `i32le` (root `-1`), `+76..139` 16-float inverse-bind matrix.

- Known: `rico_pc.skl` (ID `0x1a769b65`, 22 bones), `KC_001.skl` (`0x35e3e18b`, 33 bones).
- Parent indices must reference earlier bones; big-endian duplicates fail version validation.
- Current native parser adopts parents/translations but discards inverse-bind matrices.
- Shipped-rig skin remapping is by bone name, never slot position; missing names redistribute weight to the nearest shipped ancestor.

### 3.2 ANIM v2

```text
+0x00 "ANIM"
+0x04 u32 version = 2
+0x08 f32 unknown_08
+0x0c f32 duration_seconds
+0x10 u32 track_count
```

Track:

```text
u32 name_len, name
u32 name_len, same name
u32 rotation_count
rotation_count × { f16 time, f16 qx, f16 qy, f16 qz, f16 qw }   // 10 B
u32 translation_count
u16 zero
translation_count × { f16 x, f16 y, f16 z, f16 time }          // 8 B
u16 zero
```

- Character clips commonly have 33 sorted tracks including attachment bones.
- Time-zero translation keys are the local bind translations; wrapped bind keys can occur last, so both channels are stable-sorted.
- Quaternions are normalized and sampled with shortest-sign normalized lerp; last key time is the loop duration.
- Root-motion fitting drops wrapped time-zero keys when animated keys exist.
- `travel` is root displacement rotated by the time-zero root rotation. Walk example ≈1.56 m / 1.2333 s; sprint ≈3.84 m / 0.6667 s (raw root ramp `-Z`, travel `+Z`).
- `unknown_08` is unused; two clips contain ≈±0.033333.
- Distance phase lock is native controller behavior, not the original animation graph.

### 3.3 Reconstructed humanoid rig (native default)

21-slot order:

```text
0 root(-1)
1 pelvis(0)
2 left_hip(1), 3 left_knee(2), 4 left_ankle(3)
5 right_hip(1), 6 right_knee(5), 7 right_ankle(6)
8 spine_1(1), 9 spine_2(8), 10 neck(9), 11 head(10)
12 left_clavicle(9), 13 left_upperarm(12)
14 left_elbow(13), 15 left_wrist(14)
16 helper_16(9)
17 right_clavicle(9), 18 right_upperarm(17)
19 right_elbow(18), 20 right_wrist(19)
```

Rico adds `21 attach_right(20)`, `22 chain_1(9)`, `23 chain_2(22)`, `24 crusifix(23)`, and four `kavaj_*` pairs parented to spine_2. Slot 16 is `attach_left` in the full Rico rig.

Slot order comes from palettes, animation names and weighted centroids; parent links are inferred anatomical hierarchy. Bind translations come from a bind ANIM clip; bind rotations are identity and ANIM rotations are relative to the authored T-pose.

Skinning:

```text
local(bone,t) = T(bind_translation) * R(sampled_rotation)
global(bone)  = global(parent) * local(bone)
bind_global   = parent_bind_global * T(bind_translation)
skin(bone)    = global(bone) * inverse(bind_global)
vertex        = Σ normalized_weight_i * skin(bone_i) * bind_vertex
```

- Bone matrices are column-major; bind globals are translation-only.
- Uniform player scale applies after skinning.
- Seated poses need authored-translation mode; locomotion normally binds translations and suppresses pelvis motion.
- `TravelFrame` preserves root translation for stride but suppresses visual root rotation.

### 3.4 `.as` animation sets and attachments

- Text `AnimFile N` rows expose animation ID, file, play and transition fields.
- Only `play_mode=1` loops; modes 0, 2 and unknown are one-shot.
- `early_finish_time` is authored (including 0.1 s jump transitions).
- Mounted gun binds `ANIM_MOUNTED_GUN` to `Special\using_mtd_gun.anim` and `S_MOUNTED_GUN`; mode 0, transition mode 1, transition time 0.4.
- Driver seat `0x5796b6e7`: basis `diag(-1,1,-1)`, translation `(-0.4,0.63,-0.44)`; seat world = `vehicle_transform * authored_seat`; actor = `seat_world * translate(-posed_pelvis_local)`.
- Original blend graph, IK, vehicle socket solve and lower-body guard remain unreproduced.

---

## 4. Textures and image decoding

### 4.1 Decoder contract

- Output is top-down, tightly packed RGBA8; no BGRA leakage.
- `Texture::levels[face * mip_count + mip]`.
- Cube face order `+X,-X,+Y,-Y,+Z,-Z`.
- Mips clamp to the extent chain and 15 levels.
- DXT1 uses 8-byte blocks; DXT3/5 use 16-byte blocks.
- FourCC overrides stray bit counts/masks (eight shipped files depend on it).
- 5:6:5 expansion: `(v<<3)|(v>>2)`, `(v<<2)|(v>>4)`.
- DXT1 `c0>c1`: four colours, nearest `(2a+b+1)/3` and `(a+2b+1)/3`.
- DXT1 `c0<=c1`: three colours, nearest `(a+b+1)/2`, selector 3 transparent black.
- DXT3 block is 8 bytes of explicit alpha (nibble ×17, low nibble = even pixel) followed by the DXT1 colour block; the palette is always four-colour.
- DXT5 alpha nearest `/7` with +3 or `/5` with +2; selectors 6/7 become 0/255 in the short palette.
- Uncompressed: A8R8G8B8, X8R8G8B8, L8, A8L8, R5G6B5, A/X1R5G5B5, A4R4G4B4, BGR24, BGRA32, palette8 BGRA.
- Legacy uncompressed rows are tight; `dwPitchOrLinearSize` padding is absent.
- A short final mip of the final face is zero-filled; any earlier truncation is an error.
- Volume textures, DXT2/4, DX10 and unknown FourCC are rejected.
- BMP: 24-bit `BI_RGB`, 4-byte row padding, bottom-up or negative-height top-down.
- TGA: uncompressed type-2 24/32-bit; descriptor `0x20` top-down; alpha only when the alpha-bit count is nonzero.
- Compressed mip generation is not implemented; sRGB/linear policy is open.

### 4.2 Shipped corpus

- 20,647 DDS + 63 BMP + 9 TGA = **20,719 images, zero failures**.
- DDS formats: DXT1 11,102 (4 cube maps), DXT5 7,536, DXT3 1,934, A8R8G8B8 37, R5G6B5 17, BGR24 16, palette8 4, A4R4G4B4 1.
- Mip counts 1–12 (peak: 7,139 at 10 mips, 6,017 at 9).
- Full decode output 14,636,185,620 bytes.
- Sample mip-0 hashes: id 9760 `0x625d2f96b43b1893`, `forest_bushleaf_03.dds` `0xc06c3ed2dce4b40d`.

### 4.3 Material/texture lookup

- Each material has four texture slots, 16 invariant floats, opacity and `primitive=3`.
- The first nonempty slot is the diffuse authority; later slots are consumed only with name/role evidence.
- Missing images get an 8×8 magenta checker plus a warning in diagnostics.
- No per-instance material override was found in `.blo`; materials come from RBMDL.
- Cube textures keep every face/mip; the native renderer uploads per face.

---

## 5. Rendering: terrain, materials, water, effects

### 5.1 Global heightfield and terrain textures

- `GlobalHeights.raw` = record `672811098`, 512×512 LE `u16`, 524,288 B, origin `(-16384,-16384)`, 64 m cells, row-major `samples[z*512+x]`.
- Drawn mesh uses full u16, not the guest byte truncation.
- Latest original-tree scale: `sample * 1785/65535` (field `kTerrainHeightScale` ≈6.9728 after the ×256 form); legacy terrain-cache scale `1785/65535`. Rework production still uses `sample/256 * 7.0`. Keep them as separate configurations; do not merge constants.
- Guest loader `0x523200` executes `u16 >> 8` per sample into the 512×512 byte cache (262144/262144 exact); getter `0x5235d0` returns `byte * 7.0000005` with index `(ix&511)+((iz&511)<<9)`; bilinear `0x5236d0` samples the byte grid.
- Node delta drawn−guest = `(u16 & 0xff)/256 * 7` (0–6.9727 m, mean 3.2576).
- Runtime collision/cache is byte; the drawn/streamed overlay is u16 (M71 captured overlay evidence).
- Latest original W1 evidence: guest streamed terrain vertex Y equals cache Y at `u16×1785/65535` (median +0.026 m, med abs 0.057 m); remaining oracle−guest residual is a depth-inversion datum (median −0.362 m at the same XZ), documented open.
- 4 m cache block: 8-byte header + 32×32 `u16` = `0x808` bytes, covering 128 m; key `(block_x&31)+(block_z&31)*32`; cell `((world+16384)&127)>>2`, index `cell_x + cell_z*32`; height `value*7/256` in the byte model (`*1785/65535` in the original-tree model).
- Guest fallback quantization is `world*65535/1785` with truncation; block-fill rounding (`0x521c00`) remains unexecuted, bounded by 0.027237 m.
- Bilinear uses four nodes; triangle split is `a-b-c` when `fx+fz <= 1`, else `b-d-c`; mesh indices per cell `a,b,c` and `b,d,c`.
- Runtime shape is 144×144 at 4 m, extent 572×1785×572, one wrapper child, no vertex/index buffer.
- Rework M72 landed source slots `drawn`, `ground`, `physics`, `planner`, `cache` all defaulting to `kDrawnU16` after failed migrations; `kGuestByte` is unwired.
- Authored vehicle spawns/objectives/proxies `.blo` positions fit u16 better than byte (authored-u16 median −0.452 m vs authored-byte +2.477 m, n=17), so shipped authored Y is u16-fitted.

Global landscape atlas: record `3944103529`, 33,554,432-byte raw DXT1 8192²; viewer wraps it in a synthetic DDS and crops blocks; global UV `(world+16384)/32768`.

`GlobalTerrainData_PC.dat`: record `1335310099`, 186,218,496 B; 64×64 chunks of 512 m, `u32[4096]` page-aligned table, data at `0x8000`. Each chunk starts with a 1,284-byte material descriptor, geometry, a base 128² DXT1 (8,192 B) immediately followed by a 128² DXT5 normal (16,384 B), then height data. Tile is 8×8 cells of 16×16 texels, one per 64 m terrain cell; per-chunk UV `(world-chunk_origin)/512`. Frame-4230 chunk 316 = col 60,row 4; base record offset `0x00D10869` (pc0 `0x00D24869`), base raw FNV `0x9fbcec45c84ba0ee`, SHA `b05f5958…e215`, decoded mean `(89.7615,86.8045,68.7975)`; normal record offset `0x00D12869`, FNV `0x1603097f4903c424`. Packed 8×8 atlas is 1024² with UV `(world-atlas_origin)/(512*tiles)`. `modern_ground_tiles_a.dds` is only a fallback. Terrain base mip is one level.

### 5.2 Terrain pixel-shader composition and sun

Visible frame-4230 terrain: VS `0x20995740`, PS `0x209952e0`, source `Landscape/TerrainShader.vsh`.

```text
r3 = v0.xz * c73.xy + c70.xy          // c73.xy = 1.9921875 = 1020/512
u = (x - 14336)/512 ; v = (z + 14336)/512
oT0 = oT3 = r3 ; oT1 = r3*8 ; oT2 = dp4(r0, c26..c29)
```

Stages: `t0` chunk DXT1 base; `t1` record `3939513569` 512² A4R4G4B4 (10 mips, only such DDS; raw FNV `0xde5513d6f2189bff`, decoded FNV `0x6ec62c38a672901f`); `t2` 1024² DXT1 sampled but never read (unidentified); `t3` chunk DXT5 weights. `t0/t3` clamp; `t1` wraps eight times per 512 m chunk.

```text
dp3 r1.rgb, t1, t3
sub_x2_sat r0.a, t3.a, c6.a
mul_x2 t0.rgb, t0, r1
mul_sat r0.a, r0.a, c7.a
mul_x2 r1, c4, t1.a
lrp t0.rgb, r0.a, r1, t0
mul_x2 r0.rgb, t0, c3
```

Constants: `c4=(0.3,0.26,0.22,1)`, `c6=(0.5,0.5,0.5,0.25)`, `c7=(1,0,0,1.666666)`, `c3=(0.663019,0.65625,0.622719)`. Per-instruction clamp `[-1,1]`, final `[0,1]`; `lrp = s2+s0*(s1-s2)`. Frame-4230 reduced form (weight alpha selects zero): `out.rgb = clamp01(2 * clamp11(2*t0*clamp11(dp3(t1,t3))) * c3)`.

Decoded sun: travel `(-0.293697,-0.813998,-0.501149)`, to-sun `(0.293697,0.813998,0.501149)`, diffuse `(0.386907,0.360614,0.350512)`, ambient `(0.276105,0.295636,0.272198)` (sum = `c3`). Attenuation `(ambient + diffuse*max(N·L,0)) / (ambient+diffuse)` per channel. Separate point light `(1,0.4,0.1)` at `(14586,76.8727,-14051)`, attenuation `0.8/0.008/0.04`, no terrain role.

Rework M11 made composition + sun the default after a frame-4230 re-measure: world PSNR/SSIM/mean 16.3449/0.555720/22.4097 (stand-in) vs 16.3561/0.604380/19.6193 (composition+sun); beach 12.3843/0.146530 vs 12.4807/0.156330; interior 25.4990/0.563009 vs 25.5315/0.572220. The native close-detail branch (four-tap unsharp fade 32–256 m, second octave, strength 0.65) is separate and remains available with `--terrain-composition off`.

### 5.3 Material descriptor and layer mapping

Per `GlobalTerrainData` chunk:

```text
u16 rows[128]
u16 pairs[256]     // {material_id, run_length}
u32 rle_length
u8  rle[rle_length]
u8  colour[256]    // 16x16 base colour, 32 m cells
u8  lut_index[256]
```

RLE covers 128×128 cells of 4 m; raw ID mask `0x1f`. Layer lookup table:

```text
0,1,2,7,4,5,6,7,4,1,2,2,1,1,3,7,
1,0,0,0,3,1,2,1,1,1,3,3,3,3,6,3
```

Runtime layer clamps 0..7. `LightCodebook.dat` is absent, so the LUT is zero and colour is the base grid. Captured COLOR3 matched 1,734/1,734 vertices. `COLOR3.x = clamp(colour_byte+64,128,255)/255`; `COLOR4 = 63*count` of four ±2 m neighbours sharing a layer. Layer→BGRA channel: `0→+2, 1→+1, 2→+0, 3→+3, 4→+6, 5→+5, 6→+4, 7→+7`.

### 5.4 `Terrain_PC.dat`, MOPP and unresolved geometry

- Record `1023752644`, 227,520,512 B; same 64×64/512 m grid, data at `0x4000`.
- 256 rows per chunk (32 m blocks); 930,992 present rows, 117,584 empty.
- Row: 9-byte header, optional 20-byte prefix, MOPP bytecode.
- Prefix is block-local `f32 offset[3] + u32 float_scale`; `world = offset + q/scale`, extent `2^24/scale`.
- Every present row validates (68,102,040 instructions, 15,813,057 terminal executions); terminal keys are contiguous `0..N-1`, 1–48 leaves (max 47).
- The record contains no vertices/triangles/normals/UVs; terminals index external primitives. Fixed 4/8/16/32 m heightfield grids are ruled out. External/runtime primitive set remains unresolved.

MOPP code:

```text
01..04 rescale+3 frame bytes       4 B
05/06 rel jump 1/2-byte arg        2/3 B
09/0A/0B terminal-offset +1/2/4 B  2/3/5 B
10..1C split lmax,rmin,jump8       4 B
20..22 single split value,jump8    3 B
23..25 16-bit split operands       7 B
26..28 axis min,max                3 B
30..4F terminal key=offset+op-30   1 B
50..53 terminal +1..4 B argument   2..5 B
70 absolute u32 jump               5 B
```

`moppcode` fixed part: offset `@0x00`, scale `@0x0c`, `0xff @0x10`, payload byte count `@0x20`, build type 1 `@0x24`, bytecode `@0x30`. Multi-byte operands are big-endian. Mapping `world = int/scale + offset`; inverse `int = floor((p-offset)*scale)`. The decoder implements every opcode (shipped set does not use `0B/70/52/53`) and rejects unknown opcodes. All 3,629 shipped code objects decode into contiguous terminal sets.

### 5.5 Water

Original frame-4230 water: VS object `0x20901700` (bytecode `0x209013e0`), PS `0x20901260` (`0x20901190`), grid `c6=(tile_x,70,tile_z,32)`.

```text
world = (v0.x*32+c6.x, 70, v0.y*32+c6.z)
oT0 = world.xz*0.1
oT1 = 0.5*clip.xy/clip.z + 0.5
oT2 = v0.xy/16 + c70
h = normalize(normalize(eye-world)+c8)
oD0.rgb = max(h.y²-0.1,0)*1.1*c9
oD0.a = clipz*0.0015+0.95
oFog = clipz*(-5e-5)+1-0.455*min(clipz*0.0005,1)
```

`c8=(0.293598,0.814033,0.501149)`, `c9=(0.154765,0.144245,0.140208)`.

```text
out.rgb = t1*t3 + 2*v0
out.a   = nz^3 * v0.a
```

Stages: `t0` 1×1 white; `t1` 128² R5G6B5 render target with screen UV; `t2` two 64² DXT5 normal maps (`0x9c8cac220c283d45`, `0xd528b5f1ee757f6d`); `t3` record `2815089603` 128² A8R8G8B8 one mip (RGBA FNV `0xa5e49e8e7d31d5d4`), sampled `world.xz*0.1`, mirror-U/clamp-V, perturbed via `texbem` (native normal perturbation is approximate).

Runtime `t1` verdict: object `0x20902a20` is 128² R5G6B5, usage 1, 4,198 target binds/clears; eight frame-4230 writers (five gradient quads, two terrain/vegetation draws, final full-target quad); mirror eye y=-10549.6; level0 entirely zero at draw; final writer paints black before the water pass. Therefore frame-4230 water is exactly `2*v0`, not `t1*t3+2*v0`. Planar reflection exists but is default off and measured worse (keeps projection, reflects eye/centre/basis, determinant −1, flips front face, discards `world.y<water_level`, excludes water/additive effects, 128 target).

Captured grid: 28 strips (13×572 + 15×44 primitives), 7,136 real triangles / 8,096 with degenerates, 4,132 vertices, 21,408 indices; `primitive_count = 2N²−6` for N=17 or 5. General clipmap: levels 5..12 (32..4096 m), 8×8 cells per level, window `floor(eye/size)-4 .. +3`, origin `grid_index*size`; high table selects N=17 within 112 m else N=5; fully owned coarse cells drop; sea mask keeps cells with centre or any corner below 70 m. Default is the clipmap; the captured patch is an A/B; a synthetic plane is fallback. Frame-4230 camera builds 406 tiles/26,432 real triangles; default start 375 tiles/31,200. Reserve 512 tiles × 289 vertices; indices 786,432. Recentre on 32 m eye crossing with a fixed block.

Native `auto` composition keeps decoded `2*v0`, uses shipped `t3` at `world.xz*0.1`, substitutes native sky for the unavailable/black `t1`, and blends sky*t3 with t3 by native foam. Depth map 512²: `R=clamp(depth/24 m)`, `G=clamp(1-depth/7 m)`; outside heightfield is open sea. `decoded` mode stays exact `2*v0`. Horizon haze `smoothstep(2500,9000,dist)*0.7` applies to every mode. The sky reflection/foam blend is native, not the original composite. Water writes no oracle depth (the oracle depth is the seabed).

Water level: sea `c6.y = 70` world; A1M1 scene −4.217 because source origin Y is 74.217. The main collision world **keeps** the water proxy (player capsule support, native vehicle support, causeway, planner OBB set); the Jolt copy **removes** it (otherwise a ship hull rests on a solid plane at sea level). Both behaviors are preserved deliberately.

### 5.6 Shadow mask and terrain-detail overlay

Captured projected mask: target `0x202623d0`, 1024² X8R8G8B8 cleared white; final 99.57% white, 1,312 black pixels, bbox x15..836,y104..900, RGBA FNV `0xa4d676b231cf48f2`. Writers: 41 black + 41 white point-instanced, 23 skinned player, 6 vegetation = 111. Matrix row lengths `0.00836900752/0.00697594802/0.00252994946`; orthographic half extents 119.48848×143.34969 m; depth 395.26481 m; centre `(14729.7539,66.9762,-13768.7523)`; to-sun `c13=(0.293697,0.813998,0.501149)`. White clear/black coverage; no receiver-depth compare. Runtime stage is projected, linear/clamp.

Exact receiver UV:

```text
u =  0.00361076*x - 0.00211607*z - 81.819
v =  0.00148176*x - 0.00189144*y + 0.0025284*z + 13.6147
d = -0.000693778*x - 0.002126*y - 0.00118383*z - 5.28847
```

Row lengths correspond to full extents 238.941, 286.699, 395.203; the depth axis differs from `c13` by 2.67°. Use the exact matrix, not the earlier 2.5° roll fit.

Native mask use: covered fragments write depth 0, clear stays 1, one bilinear clamp-to-edge tap, no receiver compare. Casters: player, canopy, native vegetation scatter, agents, vehicles. Native caster positions are not the original tree table; base mesh (not async LOD) is used for deterministic silhouettes; light-frustum cull uses transformed AABB with 1 m slack. Native depth compare against terrain self-shadow is a measured regression. Square mask and 17×17 overlay remain A/B/opt-in.

Follow rule: X/Z translate by whole 64 m cells from the frame-4230 eye `(14803.628,123.680,-13790.794)`; Y uses ground under the shifted centre plus the captured centre-ground offset (camera-height delta fallback); captured extents/depth/receiver rows are retained while the sun matches; the captured cell reproduces the matrix exactly.

`TerrainDetailHighEnd` overlay is a material-detail grid: 2×3 tiles = 128×192 m, each 17×17 vertices at 4 m (289 vertices, 1,536 indices/512 triangles); captured multiplicities `4,3,4,3,2,3 = 19` draws; origins `(14720,-13888)`, `(14720,-13824)`, `(14720,-13760)`, `(14784,-13888)`, `(14784,-13824)`, `(14784,-13760)`. General rule `cell=floor(eye/64)`, x=`{cell_x-1,cell_x}`, z=`{cell_z-1,cell_z,cell_z+1}`. Per-tile layer flags select `Landscape_Material1..8.dds`.

```text
stream0 FLOAT2 grid
stream1 stride20: height, COLOR0..3
stream2 stride8:  COLOR4/5
t0 UV = v0*4
RGB   = clamp(4*t0.rgb*(c20*COLOR3.x)*(0.6+0.4*mask))   // c20=(0.207081,0.22173,0.204151)
alpha = COLOR4.x*(1-clamp(dist/32-1,0,1))
blend SRCALPHA/INVSRCALPHA/ADD ; height = 4 m cache + 0.05
reverse-Z bias +0.001*w   // runtime original c17.x=-0.001
```

Stage0 record `1263544629`, 2048² DXT1, 12 mips; runtime uses mip2 (7,968/8,192 blocks match; 224 differ by runtime mip regeneration, max 10 LSB). At the frame-4230 eye the 32–64 m fade leaves the overlay transparent, so it stays opt-in.

### 5.7 Material/shader families

Generic decode rules and alpha are covered in §2.1/§4.3. Per-family guest programs and formulas (native translations exist for many):

| Material | Program/slots | Formula / status |
|---|---|---|
| Diffuse, DiffuseAlpha | VS18/PS19 inferred; s0 diffuse, s1 shadow | `2*d*irr*InstanceColor`; alpha `LightColor.w`; DiffuseAlpha keeps cutoff |
| DiffuseVertexColors | VS31/PS32 | texel×COLOR0 before lighting; guest alpha multiply dropped |
| DiffuseVertexColorsBump | VS33/PS34 | `2*d*irr*COLOR3`; alpha `clamp(2*d.a*LightColor.w)`; confirmed capture |
| DiffuseBump | VS24/PS25; slot1 inferred | `2*d*(Ambient+Diffuse*ndl+LightColor)`; same alpha clamp |
| VegetationBump | VS24/PS47; slot1 inferred | `2*(Ambient+Diffuse*ndl*(rev1w-rev2w*shadow))*(d*InstanceColor)`; alpha `clamp(2*InstanceColor.a)`; `t2.w` unknown |
| Facade | VS0/PS1; env cube | `body=2*d*irr`; `mix(body,cube,d.a)`; unnormalized-V reflect quirk |
| FacadeBump | VS10/PS11; s2 cube, s3 normal | `S=d*irr`; `2*(1-d.a)*S+d.a*cube`; alpha `LightColor.w`; native PCF shadow approximate |
| FacadeVertexColors | VS6/PS7 | `body=2*d*irr*COLOR0`; `mix(body,cube,d.a)` |
| FacadeVertexColorsBump | VS14/PS15 | FacadeBump + COLOR3; oT4 is an unencoded dot, unlike FacadeBump |
| Specular | VS35/PS36 inferred | `body=2*d*irr`; `spec=2*diffuseScalar²*ndh^16*shadowF*LightColor`; out `body+spec*d.a` |
| Window | VS58/PS59; env cube | `f*body+(1-f)*(cube*DiffuseLight)+2*spec*d.a`; `spec=2*diffuseScalar*ndh^20*LightColor`; alpha `clamp(cube_a*LightColor.w)` |
| Chrome | VS48/PS49; env cube | `sphereUV=(.5nx+.5,-.5ny+.5,1)`; `mix(body,sphere*DiffuseLight,d.a)`; world-space normal approx |
| CarPaint | VS50/PS55 | `f*body+(1-f)*DiffuseLight+0.08*spec*shadowF`; c4 native white approximation; PS51 sphere variant unimplemented |
| Road | VS21/PS23 | Not implemented: four-tap terrain-like composition needs engine normal/noise sources; generic path only |
| DecalPoster/Alpha/Overlay/Faction/FactionDecal | VS60/PS62 | single diffuse × VS light; no spec/shadow/vertex colour; poster blend-vs-test and polygon offset open |
| VegetationTex1 | VS94/PS95 | PS95 deferred pending COLOR0 capture; true float normals |
| VegetationTex1A | VS100/PS101 | `2*d*LightColor`; alpha `clamp(2*d.a*LightColor.a)` |
| VegetationDetailVertexColors | VS97 family | reuses diffuse-VC plain; second UV deferred |
| VegetationFoliageBillboard | billboard VS unknown | CPU card expansion from two longest axes; up normal |
| WaterSurface | VS63 | raw colour pass-through; normal guest-unused but native-correct |
| EmissiveAlpha, AdditiveAlpha | VS56/PS57 | unlit `texel*const` |
| Halo | VS61 | positions pre-expanded; tint loc6 unconsumed/deferred |
| Movie | — | unlit corner quad |
| 13 `*Skinned*` names | 2,678 blocks; VS39/41/42/43/45/46/54 | native CPU skinning; 28 B bump tangents open |

Window fresnel: `g=(1+d)^2` with `d=dot(normalize(world-eye),n)`; `f=1-(g^2+(1-g^2)*0.05)`; `body=2*d*(oD0+Ambient)`; `cube_a=(1-clamp01(f))*d.a+d.a`.

CarPaint: `g=ndh+1`; `w=min(g*g^2+(1-g^2)*0.1,0.7)`; `f=1-w`.

Environment cube: record `4021725589` in `pc3.arc`, 128² DXT1 six-face cube; guest object `0x2018daf0`; face0 MD5 begins `e9d64222`; Window PS59 s1, Chrome PS49 s2 and FacadeBump s2 share it. FacadeBump slot3 normal is 512² DXT1 byte-identical to `urban_town_facades_bump.dds` level0 (`urban_arch_house_detail_new_bump` ruled out).

Alpha/blend policy: opaque and alpha-test write depth, texture-sorted; blend keeps depth test without write, back-to-front `SRC_ALPHA/INVSRC_ALPHA`; additive uses `SRC_ALPHA/ONE`. Native cutoff 0.5; blend/additive discard below 0.004. DecalFaction/FactionDecal were changed Opaque→AlphaBlend to avoid black `nulldecal.dds` quads.

### 5.8 Vegetation

Records: `Settings/VegetationTypes.bin` `2682598212` (30 tree types), `VegetationSet.bin` `3536833988` (7 sets), `GrassTypes.bin` `464922934` (10 grass types), land-cover `3239023034` 1024² DXT1 (RGBA FNV `0x103b2bfeb685082f`), `TreePoint.dds` `1557427879` 1024² DXT5 11 mips (level0 FNV `0xf66b5b29996230c7`), `grass.dds` 256² DXT5 (FNV `0xc28e93ed473ae9cc`; engine name `Landscape\grasses.dds`).

Native placement: 6,000 trees/bushes at 7 m within 1,000 m, nearest-first; cyan→set_1 jungle, yellow→set_3 mixed, 0..5 m→set_0 palms; scale `0.78+0.44*hash01`; yaw `2π*hash01`; ground is mesh minimum Y after scale. 1,310 fallbacks: `palm_rock_1→palm_bush_1` 21, `jungle_tree_3→jungle_tree_5` 493, `jungle_tree_4→jungle_tree_5` 341, `jungle_tree_6→jungle_tree_5` 122, `forest_bush_3→forest_bush_1` 320, `palm_rock_1→forest_rock_1` 13. Five source types are hard negatives (zero original-type instances). TreePoint rectangles are shared category icons, not missing silhouettes; the point-sprite shader is unknown, so no fabricated sprites. Grass: 1,485 instances in 6 of 10 types, 120 m radius, 4 m spacing. These are labelled approximations.

### 5.9 Particles and effects

`particles.bl`: 269 resources, 807 nodes, 1,076 variants. Join is by loose top-level display name `-1191454578`; class `-275702508 = 0xef911d14`; 254/269 matched; 15 resources lack documents; 25 named documents are sub-effects. Record-ID/hash/order joins are negative.

Field IDs: `CParticleVisualSize.size` is a base size, not a rate; `CParticleVisualOpacity.opacity` `-910399534`; `CParticlePhysicalForce` vertical `1592028711` (casing gravity −9.8125), lateral `-101868080`/`1877064190` (X/Z order unproven); damping `-1990883246`; colour deltas `-911595513`/`1407148706`/`2122708086`; animation end/begin/loop/fps `-451132238`/`1640499731`/`1279534791`/`240765954`; module start/end `1465916588`/`-1446761661`; blend `264868527`; lifetime `885763919`; radius `904936557`.

Atlas identities (runtime/content join, not name table):

| Atlas | Record | Size/grid | Blend |
|---|---:|---|---|
| `360_exp_1_fire.dds` | 2316394093 | 2048², 8×8/64 | additive |
| `360_exp_1_smoke.dds` | 2367320012 | 2048², 8×8/64 | alpha |
| `muzzleflash.dds` | 800229024 | 128², 1 | additive |
| `bullethits.dds` | 3916760559 | 512×128, 4×1/4 | alpha |
| `fire_smoke.dds` | 77218057 | 512×128, 4×1/4 | alpha |
| `metalflake.dds` | 4285126006 | 256², 4×4/16 | alpha |
| `water_ring.dds` | 2679611970 | 512×128, 4×1/4 | alpha |
| `particle_water.dds` | 662255893 | 128², 1 | alpha |
| `bubble.dds` | 4190819503 | 256², 1 | alpha |
| `particles.dds` | 3219316633 | 512×128, 4×1/4 | alpha |
| `bulletsshells.dds` | 1315712553 | 128², 4×4/16 | alpha |
| `explosion.dds` | 739804280 | 1024×512, 4×2/8 | additive |
| `360_fire_1.dds` | 4271741128 | 1024×512, 8×2/16 | additive |

Authored begin/end/fps/loop drives frames (negative fps reverses); opacity delta `1+delta*age` clamped 0..1; colour gains `1+delta*age` clamped 0..2. Generic explosions use `air_exp_fire`/`air_exp_smoke` because all 44 `ammo_explosion_effect` cells are empty.

Material hit mapping is a native policy: exact material/texture tokens; rock→`bullit_rock`, sand→`bullit_sand`, water→`water_bullet`, unknown→`bullet_hit`. No shipped material→effect table exists. Water contact rejects steps >5 m, interpolates the crossing point at the water plane; ring `water_rings` (record `2679611970`, lifetime 2.22656 s), bubble `360_water_6_1` (record `4190819503`, lifetime 1.5 s, upward force 1.398). One projectile entry produces 5 particles with effects on, 0 without detection.

Procedural fallback: four layers (flash, smoke, spark, dust), splitmix64, max 96 per burst; integrator `age`, gravity, `velocity *= 1/(1+drag*dt)`, expiry at lifetime; `size = start+(end-start)*age/lifetime`; `fade=1-age/lifetime`; camera-facing basis from eye-centre normal and right/up crosses.

### 5.10 Sky and atmosphere

No shipped day/weather/time-of-day table exists. Procedural constants: sun `normalize(-0.45,0.85,0.55)` intensity 0.85; zenith `(0.16,0.34,0.64)`; horizon/fog `(0.64,0.71,0.77)`; ground ambient `(0.20,0.19,0.17)`; sky ambient `(0.38,0.44,0.52)`; mesh sun colour `(1.00,0.96,0.88)`. `ambient=mix(ground,sky,0.5+0.5*n.y)`; `fog_end=min(0.9*far,1.25*terrain_horizontal_radius)` clamped `[8,far]`; `fog_start=0.45*fog_end`; sky `mix(horizon,zenith,pow(max(dir.y,0),0.55))`; below horizon blend toward `fog*0.72` max 0.65; sun disc `pow(cos_sun,900)*4`, glow `pow(cos_sun,12)*0.16`. Sky writes no depth and draws first. These are native, not decoded original atmosphere.

### 5.11 Effective camera

`D3DTS_VIEW` is not necessarily the visible world camera; use effective per-draw shader constants. Frame 4230 visible pass `0x20995740` (18 blocks, full frame), water `0x20901700` after terrain. Eye `(14803.628,123.680,-13790.794)`, target `(14607.6937,-103.3252,-13799.6454)`, FOV 65°, forward `(-0.6531,-0.7567,-0.0295)`, pitch −49.17°, roll −0.71°. `V = inverse(P)*C*inverse(S)` with terrain Y scale 0.0544754; `c24` matches the eye and water `c7`. Native Vulkan uses right-handed `[0,1]` clip depth and a Y flip.

### 5.12 FMV and Bink

- 46 `.bik`, 2,452,861,864 B under `game/PC/FMV`.
- Bink 1 header is 44 bytes: revision, file size, frame count, largest frame, width/height, fps numerator/denominator, flags, audio tracks.
- Host decode uses FFmpeg: first video stream and selected audio tracks, BGRA video, S16 stereo at sink rate.
- `M01Intro.bik` 2,470 frames at 29.97 fps = 82.416 s; `M01Outro.bik` 1,563 frames = 52.152 s. Frame N is due at `wall_start + N/29.97`; mission steps are `round(duration/(1/120))`; decode never advances mission state.
- Full intro window: 2,470 frames in 82.383–82.384 s, 1,817,786 audio frames, zero drops/underruns.
- The original engine FMV is a fixed-function fullscreen quad, two triangles, no movie shader. Native default letterboxes; `stretch` matches the original shape. No colour/gain transform is fitted.
- Multi-track Bink audio is supported; standalone `--video` is not PTS-mastered and uses only the first of five intro tracks.
- A headless skip detaches the PCM sink before tail decode, preventing artificial drops.
- The old shared shim bug that repeated the pre-roll last frame was fixed (N3.22).

---

## 6. HUD and minimap

### 6.1 Decoded GUI data and art

- `CGuiMiniMap` rect `x=0.874, y=0.00995, w=0.112, h=0.16, padding=0.035` → `(559,5,72,77)` at 640×480.
- 25 `CGuiMapIconType`s, indices 160..179; `icon_objective` half extents `0.02429,0.01862`; small interest icons `0.011745,0.00875`.
- A1M1 has one briefing icon at `(14683.808,72.330,-13809.629)`.
- Art: `pda_v2_map_full.dds` 512² DXT1 (FNV `0xa31c16a4503d81b3`), `hud_minimap_frame.dds` 16² DXT3, `hud_minimap_mask.dds` 128² DXT3, `hud_minimap_raster.dds` 8×64 DXT1, `hud_compass_n.dds`/`hud_compass_arrow.dds` 32², `pda_icon_player.dds`/`pda_icon_objective.dds` 32², `hud_altitude_bg/white.dds`.
- The frame is a 47% black tint drawn behind the map, not a border.
- Map raster and heightfield share origin/span `(-16384,32768 m)`, one texel per 64 m cell. `map_ocean.dds` is single-colour `(107,130,99)`, only a fallback outside the island.

### 6.2 Guest base: runtime render-target tiles (M79)

`CGuiMiniMap` vtable `0xa67468` (43 slots); ctor `0x7545d0`; Load `0x754ba0`; Update wrapper `0x756d70`; WorldToMap `0x753470`; PlaceIcon `0x752d90`; CreateChildren `0x755ee0`; DrawMap `0x751c30`; player icon `0x753ba0`; compass `0x753e90`; objective icons `0x753600`; world-object icons `0x755970`; begin-draw `0x755950`.

- CreateChildren lazily loads `GUI\HUD\hud_minimap_mask.dds` into `this+0x180` and grows the vector at `this+0x170` to 64 entries (`8*8`), each a `0x10c`-byte `CGuiImageObject`.
- The base-class load `0x750eb0` loads `GUI\PDA\map_ocean.dds` into `this+0x190`.
- DrawMap in minimap mode sets spans to `4096.0`, derives centre/heading from the player/camera, then per tile computes the rotated quad, culls, assigns the tile texture from the renderer manager `[0xd4d3d8]` inside island bounds (`[0xd9ab58]`/`[0xd9ab5c]`) else ocean/mask, sizes/positions/draws.
- The PDA branch sets span `32768.0` and walks the same 8×8 grid in 4096 m steps (`i*512*8 - 16384`).
- Therefore the base is **64 runtime render-target tiles (8×8 of 512², one per 4096 m cell)**, not a shipped texture or ramp shader. Roads are baked into tiles; there is no separate road draw. The tile bake internals (top-down world render vs CPU splat, resolution, refresh) remain unknown.
- Reflection re-verify: Load reads only layout/child floats, font string (shipped `GUI\Font\font_pda_small`), and four icon ids; the shipped `gui_pc.bl` node has 61 hashed variants and no texture/colour/ramp/zoom field.

### 6.3 Zoom and projection (decoded)

```text
z in [0.3, 1.3], ctor default 0.5
target = clamp(1.3 - (horizontal_speed - 3)/20, 0.3, 1.3)
z += (target - z) * dt * (target > z ? 1.2 : 0.1)
radius = (rect_width/2) * 4096 / z
```

At `rect_w 0.112`: z=1.3 → 176.4 m; z=0.5 → 458.8 m; z=0.3 → 764.6 m. No separate ground clamp.

Guest world transform: `px=(world_x-centre_x)*z/4096`; `py=aspect*(world_z-centre_z)*z/4096`; PlaceIcon mirrors `py` about `0.175*parent_height`; WorldToMap uses `0.2`. Native heading-up:

```text
rel_x = (-dx*cos(h) + dz*sin(h)) / radius
rel_y = ( dx*sin(h) + dz*cos(h)) / radius
```

Raster inverse `dx=-sx*c+sy*s`, `dz=sx*s+sy*c`.

Recovered states: frame 4230 z=0.3000006, player `(14804.621,121.016,-13790.724)`, camera `(14805.256,124.640,-13790.731)`; walk-4600 z=0.8052009 (R 284.9 m, player `(14702.370,70.745,-13797.414)`); npc-3000 z=1.1857022 (R 193.5 m, player `(12158.885,144.170,-13625.396)`). NPC heading residual ≈9° unresolved.

### 6.4 Native equivalent until the tile bake is implemented

Height ramp (10 stops, coastal proxy) + `hud_minimap_raster` additive 1.0 + jun road polylines + markers:

```text
35 (102,122,96)   52.5 (102,122,96)  62.5 (107,128,99)  67.5 (110,128,98)
72.5 (79,80,50)   77.5 (68,70,32)    82.5 (62,65,28)    100 (56,60,25)
150 (54,59,26)    250 (62,67,31)
```

Linear interpolation, rounded channels, clamped below 35 and above 250. `<25 m` unmeasured; `>290 m` only 11 inland pixels. Road colour `(168,165,163)`, alpha 191/255≈0.75, 0.5 px stepping, one stamp per pixel, masked by `hud_minimap_mask`. 19 island networks, 1,881 deduped splines; any point within `1.6*radius` keeps the spline (labelled approximation; guest island switch unknown). The inland oracle rect draws both Isabella networks.

### 6.5 Markers, compass and altitude

- Objective/briefing glyph `0.208*rect_w` (~15 px); player chevron `0.20*rect_w` (~14 px); compass disc `0.222*rect_w` (~16 px) bottom-right; arrow `0.14*rect_w`.
- Player stays centred (up in heading-up; yaw-rotated in north-up). Vehicles are not plotted (no decoded vehicle icon type; oracle shows none).
- Objective markers clamp to the edge; others outside the radius are skipped. Briefing disc covers a coincident objective star. North arrow `north_sx=-sin(h)`, `north_sy=cos(h)`.
- Altitude meter `CGuiAltitudeMeter` rect `(0.83297,0.015,0.014218,0.116666)`; authored ints 200/70/1000 (1000 inferred full scale); `AGL=max(0,player.y-ground_height)`; white fill rises `clamp(AGL/full_scale,0,1)`; hidden without an active player. Relations/wanted strip grid remains undecoded (`hud_province_map.dds` absent).

### 6.6 Other HUD composition

HUD is a transparent RGBA overlay after the world with source-alpha blending. Original-art path uses `font_hud_medium`; minimap markers use `font_pda_small`; built-in 5×7 is fallback. Objective panel wraps to the decoded minimap edge; dynamic objective auto-hide uses authored 3.0 s duration IDs `0x2e718dbe`/`0x3ec76c8f`. Deploy prompt dedup keeps the action panel and reserves telemetry width; mission-complete dedup removes only the runtime notice, not radio/dialog subtitles. Action panel moves right on combat overlap with `2*scale` gap; subtitle `4*scale`. Rects at 640×360: action `(360,292,272,52)`, subtitle `(368,192,240,92)`, combat `(16,232,336,112)`, objective `(16,16,404,92)`; at 1280×720: `(700,618,408,78)`, `(552,498,678,108)`, `(24,528,504,168)`, `(24,24,606,138)`.

Mounted-gun crosshair/limit display is native, not the original sight. Sequence fades are full-screen black overlays, not the original post shader. `CActionFadeScreen` IDs: flag `1804328205`, duration `-1832714532`, enable `-1103010829`; fade-in flag 1, fade-out 0, linear over authored duration.

---

## 7. Physics: PFX, collision and Havok data

### 7.1 Tagged PFX graph

- Havok is statically linked (probably 2.3.x); no usable public Havok 2.x loader exists.
- `PFX\0` header 68 bytes: magic, version, count, 56 zero bytes (header word 3 unknown).
- NAME: `F00D5A33`, `len=4+name_len`, index, name, `DEAD5A33`.
- DATA-A: `F00D0BEC`, `len=payload`, object, parent, class, payload, `DEAD0BEC`.
- DATA-B: `F00DC0C3`, `len=8+payload`, object, class, payload, `DEADC0C3`.
- Class indexes the NAME table; object references are indices, not live pointers.
- Arrays are `[stale_host_pointer,count,capacity]` with inline elements in member order. Ignore stale pointers; bounds-check counts.
- Records are 4-byte padded. `.pfs` adds a 64-byte wrapper before the embedded PFX in all probes (universality unproven).
- Baseline: 12,746 `.pfx` + 774 `.pfs`, 1,432 unique `.pfx` names; deep inventory 13,217 files and 385,526 objects with zero malformed.
- Layout comes from executable reflection, not alignment.

Member record is 16 bytes: name pointer, class/enum pointer, type, `(offset<<16)|flags`.

### 7.2 `hkRigidBody` and `pfxFloatingRigidBody`

`hkRigidBody` is `0xC0`; `pfxFloatingRigidBody` is `0xD0` and adds `BoyancyComponent@0xC0`.

| Offset | Member |
|---:|---|
| 0x20 | position vector4 |
| 0x30 | rotation quaternion |
| 0x40 | linear velocity vector4 |
| 0x50 | angular velocity vector4 |
| 0x60 | inertia tensor matrix3 |
| 0x90 | centre of mass vector4 |
| 0xA0 | mass |
| 0xA4 | linear damping |
| 0xA8 | angular damping |
| 0xAC | friction |
| 0xB0 | restitution |
| 0xB4 | motion type byte |
| 0xB5 | rigid-body deactivator type byte |

The factory copies the tensor diagonal only into inverse inertia; off-diagonals are dropped by design. No `setShape`/mass-property recompute occurs on the creation path (M61 Unicorn trace: scalar tensor bytes reach motion verbatim).

`.blo`/`.epe` `PhysicsParams` use Raw Property names and `hkType*` tags; `.blo` chunks are `01 01 00 01 00 <u32 guid_len> <guid>` plus Raw Property roots; named members override per instance.

### 7.3 Shape layouts

| Class | Fixed size / offsets |
|---|---|
| `hkBoxShape` | `0x20`; half extents @0x10; inherited radius/margin @0x04 (0.05 universally in the loaded corpus) |
| `hkSphereShape` | `0x08`; radius @0x04 |
| `hkCapsuleShape` | `0x30`; radius @0x04, A @0x10, B @0x20 |
| `hkConvexVerticesShape` | `0x20`; radius @0x04, vertices @0x08, planes @0x14, inline @0x20 |
| `hkListShape` | `0x1C`; children @0x04, per-child filter @0x10, inline @0x1C |
| `hkTransformShape` | `0x50`; child @0x04, row-major 4×4 @0x10 |
| `hkExtendedBvShape` | `0x10`; bounding @0x04, child @0x08, extended convex hull @0x0C |
| `hkBvShape` | `0x0C`; bounding @0x04, child @0x08 |
| `hkMoppBvTreeShape` | `0x0C`; collection @0x04, code @0x08 |
| `hkMultiSphereShape` | `0x10`; vector4 spheres @0x04, inline @0x10 |
| `hkStorageMeshShape` | `0x2C`; indices @0x08, vector4 vertices @0x14, byte materials @0x20, inline @0x2C |
| `hkMeshShape` | `0xC0`; scaling @0x10, 12 subpart headers @0x24..0xB4, `numBitsForSubpartIndex` @0xB4 |
| `hkLimitedHingeConstraint` | `0x90`; pivots 0x10/0x20, axles 0x30/0x40, perpendiculars 0x50/0x60/0x70, min/max 0x80/0x84, friction 0x88 |

`hkMeshShape` has zero shipped instances and its host buffers are not serialized. `hkStorageMeshShape` has 56 shipped instances with material indices. Shipped assets contain zero `hkRagdollConstraint`, `hkPoweredRagdollConstraint`, `hkBallAndSocketConstraint`, `hkBreakableConstraint`, `hkCharacterProxy`, `hkHeightFieldShape` and `hkSpringAction`.

Collision coordinates are body-local and match RBMDL local space. Storage mesh indices are triangle triples with validated vertex indices. Transform warning: `PfxTransform` is labelled row-major, but consumer math uses column-vector multiplication and translation `m12..14`; preserve raw values and verify conversion per consumer.

### 7.4 Vehicle framework layouts

- `hkRaycastVehicle` `0x60`: Havok base `0x00..0x27`, world @0x28, torque factors @0x2C..0x50, external controllers @0x54.
- Chassis `0x08`: coordinate system @0x00, mass @0x04.
- Wheels `0x64`: filter @0x00, axle @0x04, radius @0x10, width @0x1C, friction @0x28, viscosity @0x34, max friction @0x40, feedback @0x4C, mass @0x58.
- Suspension `0x48`: hardpoint @0x00, direction @0x0C, length @0x18, strength @0x24, compression @0x30, relaxation @0x3C.
- Engine `0x28`: min/opt/max RPM @0x00/04/08, peak torque @0x0C, torque at min/max @0x10/14, resistance min/opt/max @0x18/1C/20, clutch slip @0x24. No lock-up threshold field.
- Transmission `0x30`: down/up shift @0x04/08, primary ratio @0x0C, clutch delay @0x10, reverse @0x14, gears @0x18, wheel torque ratios @0x24.
- Steering `0x18`: max angle @0x04, max-speed angle @0x08, does-steer @0x0C.
- Brake `0x2C`: wheel torque @0x04, min pedal @0x10, min time @0x1C, handbrake @0x20.
- Aerodynamics `0x20`: density @0x00, frontal area @0x04, drag @0x08, lift @0x0C, extra gravity @0x10.
- `hkMyWheels`/`hkMySuspension` use the same array layout with member-major inline data.

### 7.5 Buoyancy and sea layouts (current, corrected)

`pfxBoyancy` fixed part `0x34`:

| Offset | Field |
|---:|---|
| 0x00 | `SphereRad` |
| 0x04 | `Boyancy` |
| 0x08 | `Drag` |
| 0x0C | `SideArea` |
| 0x10 | Spheres array header |
| 0x1C | WaveRadius |
| 0x20 | WaveOmega |
| 0x24 | WaveFreqX |
| 0x28 | WaveFreqZ |
| 0x2C | WaveAmpX |
| 0x30 | WaveAmpZ |
| 0x34 | inline `vec4` sphere centres[count] |

Sphere `w` is padding, not radius; radius is `SphereRad`. Wave fields are not read by the force path (wave flag dead, see §7.9). The original older decoder had rotated scalar meanings and started spheres at `0x30`; both were wrong.

Derived `pfxBoatBoyancyModel` `0x54`: Width `0x34`, Length `0x38`, Height `0x3C`, Offset_y `0x40`, Offset_z `0x44`, Padding `0x48`, FrontLeaning `0x4C`, SideNarrowing `0x50`. The derived conversion zeroes the authored count and regenerates centres. 27 derived ship prototypes have count zero and 84-byte payloads.

`pfxSeaVehicle` `0x24`: buoyancy ref @0x00, engine ref @0x04, chassis motion ref @0x08, unit inertia pitch/yaw/roll @0x0C/10/14, mass @0x18, FrontArea @0x1C, Drag @0x20.

`pfxBoatEngine` `0x70`: EnginePos @0x00, GraphicalOffset @0x10, PropOffset @0x20, EngineAxis @0x30, MaxAcceleration @0x40, MaxPropAngle @0x44, displacement limit @0x48, RudderPositionCS @0x50, TurnForce @0x60, MaxTurnForce @0x64.

Air/AI: `pfxAirVehicle` `0x38` (eight component refs @0x00..1C, inertia factors @0x20/24/28, mass @0x2C, unreflected tail @0x30/34); `pfxRotor` 7 members/76 B; `pfxWheel` 10/112 B; `pfxAerodynamic` 8/88 B; `pfxRudderComponent` aero plus `RotationAxisCS@88` (100 B); `pfxAiData` 32 B/eight floats (Turning@0, Acceleration@12, Speed@24; other five unnamed). Inline arrays are member-major: Vector3 16 B with pad, float 4, bool 1, integer 4.

### 7.6 Collision filters

Raw `collisionFilterInfo` is preserved. Layer = low five bits; system group = bits 16..31 (e.g. `0x00FB0007`, `0x00CE0007` → layer 7, groups FB/CE); zero = default collide-all. Jolt maps the layer bit to a subgroup mask and the group id to a group; collision occurs when the layer masks overlap or the group ids match; unfiltered bodies collide with everything. Per-child filters are decoded but Jolt compound children inherit the parent group. This interpretation is a labelled inference.

### 7.7 Jolt mapping

Jolt v5.7.0, commit `cf16769bb0ede9c45d57d06068ff0689e9702f5c`.

- Box/sphere/capsule/convex hull/static compound map directly. Capsule uses endpoints A/B (midpoint, half length, rotation from +Y).
- Dynamic storage mesh becomes a convex hull (Jolt `MeshShape` has no mass properties); static storage mesh becomes `MeshShape`.
- MOPP one-leaf wrappers flatten; multi-leaf lists/meshes filter by terminal mask; invalid masks retain authored child fallback.
- `hkBvShape` detailed collision uses child @0x08; bounding @0x04 is broad phase/water-plane gate only.
- Body position stays at COM; shape offset is `-c` where `c = decoded_com - mesh_local_centre`; the rendered mesh shifts by `+c`.
- Limited hinges instantiate only when both sides resolve to rigid bodies; shape-only sides are skipped, not world anchors.
- Terrain Jolt offset is `terrain.origin - scene_origin` including `-scene_origin.y`; Jolt quads split the main diagonal while the analytic surface splits the anti-diagonal, so the analytic surface is resampled 2× to 32 m nodes (4× harmed ragdoll settling and was rejected).

### 7.8 Native solver baseline (the separate native approximation)

- Gravity −22 m/s².
- Box inertia `m/3(...)`, sphere `2/5 mr²`, capsule cylinder approximation.
- 8 m static grid, 15-axis box SAT, capsule/sphere pairs.
- 24 sequential impulse iterations with accumulated normal/tangent impulses, Coulomb friction `sqrt(fa*fb)`, restitution only above 1 m/s, two position-correction passes at 45% with 4 mm slop.
- Sleep at 0.08 m/s and 0.12 rad/s for 0.45 s; union-find islands.
- CCD max 6 substeps plus a static ray sweep; distance/ball/hinge constraints.
- Vehicle default 1,200 kg box with four raycast spring/damper wheels.

This is a native solver, not Havok.

### 7.9 Stable solver ordering and warm state

Effective ordinal:

```text
stamped ? mStableOrdinal : 0x80000000 | BodyID.GetIndexAndSequenceNumber()
```

Stable ranges:

| Item | Ordinal |
|---|---:|
| Terrain | `0x100000` |
| Statics | `0x110000 + static index` |
| Player | `0x120000` |
| Agent capsule | `0x130000 + agent index` |
| Vehicle chassis | `0x140000` |
| Dynamic props | `0x150000 + authored prop instance index` |
| Ragdoll part | `0x200000 + logical*64 + part` |
| Vehicle constraint | `0x300000` |
| Hinge | `0x310000 + hinge index` |
| Ragdoll joint | `0x400000 + logical*64 + joint` |

The patch changes only ordering: contact key `HashBytes({ordLo,subLo,ordHi,subHi})` in canonical order; constraint priority ties use the stable ordinal; pair orientation uses `(effective ordinal, BodyID)`; CCD cast ties use the effective ordinal; captured contact/CCD pairs sort by unordered stable pair and sub-shape ids. Dynamic slots must be `<0xB0000`; ragdoll logical index `<0x8000`. Legacy fallback swaps bodies/subshapes, negates the world normal and relative rotation xyz, re-expresses deltas, and negates only `friction_lambda[1]`.

Results: recreated and permuted ragdolls are bit-exact over 85 steps including inter-ragdoll contacts; a 198-item island is exact at threads 0 and 2; live CCD entries are keys only and solver-inert on the next step (stripping them is bit-identical); `LargeIslandSplitter` needs no patch beyond stable input order. Statics/hinges created after restore still need logical slots.

Sleep state: three sleep-test spheres (48 B total), `mSleepTestTimer`, `mAllowSleeping`, reset when sphere movement exceeds `0.03*0.5 = 0.015 m`; sleep allowed at ≥0.5 s; an island sleeps only when all bodies can. Pose+velocity cannot reconstruct this history, so it is serialized for dynamic/vehicle bodies (schema 11+, 114-byte records, cap 8192) and applied only on bit-exact pose match.

### 7.10 Capsule controller

- Defaults radius 0.35 m, total height 1.8 m; Jolt cylindrical half-height `max(0.01, height/2 - radius) = 0.55 m`.
- Player/agents are kinematic capsules updated with `MoveKinematic`.
- Fixed 1/120 s: speed 6.5 m/s, run ×1.75, gravity −22, jump +7.5, step-up 0.6, snap-down 2.0.
- Static proxy from RBMDL local AABB × basis: orthogonal basis gives an OBB, shear gives a world AABB.
- Capsule/OBB distance uses deterministic 48-iteration ternary search in box-local space.
- Horizontal motion substeps at half radius, up to four iterations; into-normal velocity is removed (stop-and-slide); a flat top within 0.6 m is a step/support, tilted boxes block but are not walkable.
- Ground = max terrain and flat static top under the footprint. Camera segment uses a 0.25 m margin and minimum 0.6 m distance.

### 7.11 Ragdolls

Shipped assets contain no ragdoll constraint set, so construction is runtime policy. Two native approximations: N7.1 native solver (21 skeleton capsules + 20 ball joints from the 21-slot rig, optional) and N10.8 Jolt death ragdoll (11 parts, 10 joints: pelvis/torso boxes, head sphere, upper/lower arm and leg capsules, swing-twist per non-root part, per-ragdoll `GroupFilterTable` disabling only self-collision). Masses/damping/friction/restitution are labelled defaults, not decoded rig values. The static agent mesh is hidden; parts are unlit procedural boxes. Measured 6 deaths: 66 parts, 60 joints, settle average 1.402 s (max 1.508), max drift 2.592 m.

Warm-start coverage: joint point/motor lambdas, contact manifolds and friction lambdas, sleep spheres/timers, previous dt, kinematic capsule previous transforms, CCD keys (solver-inert), dynamic/vehicle sleep state, vehicle controller history, canonical stable-ordinal recreation including reversed creation order and dummy statics.

### 7.12 Land vehicle dynamics

Authored examples (from `.pfx`):

| Vehicle | Mass | Peak Nm | Torque min/max | Resistance min/opt/max | Slip | RPM min/opt/max | Primary | Gears | Down/up | Wheel r |
|---|---:|---:|---|---|---:|---|---:|---|---|---:|
| Sheldon `lave_006_sheldon` | 2500 | 700 | 0.5/0.5 | **0.25/0.35/1.0** | 2000 | 1000/4800/9000 | 8.236 | 3.375/2.25/1.5/1.3 | 3200/7000 | 0.51 |
| `lave_028` | 1200 | 300 | 0.5/0.5 | 0.2/0.3/0.5 | 2500 | 1000/4500/9000 | 11.53 | 3.375/2.25/1.5/1.0 | 2750/6500 | 0.51 |
| `lave_100` | 2000 | 325 | 0.6/0.6 | 0.1/0.2/0.4 | 1500 | 1000/4250/9000 | 6.406 | 3.375/2.25/1.5/1.0 | 3400/6000 | 0.425 |
| `lave_004` | — | 400 | — | — | 2000 | 1000/4200/8000 | 7.27 | 3.375/2.25/1.5/1.0 | 3000/6200 | — |
| `lave_005` | — | 1300 | — | — | 2000 | 1000/7000/12000 | 9.269 | 2.25/1.5/1.0 | 4500/11000 | — |

`lave_028` additionally decodes friction 0.55, COM `(0,0.65,-0.15)`, wheel r 0.51 width 0.40, hardpoints `(±0.8,0.6,∓1.17)`, suspension `0.25/30/3/9`, steering 0.6, brakes `1200/1200/1500/1500`; 26 boxes, 4 capsules, 4 convex hulls, 32 compounds, 1 body, 1 vehicle, 2 constraints.

Native RPM/clutch model:

```text
rpm' = clamp(rpm, rpm_min, rpm_max)
f_t = piecewise((min,torque_at_min),(opt,1.0),(max,torque_at_max))
f_r = piecewise((min,resistance_min),(opt,resistance_opt),(max,resistance_max), clamped <= 0.95)
T_net = peak_torque * f_t * (1 - f_r)

ratio = primary_ratio * gear_ratio
wheel_rpm = forward_speed / wheel_radius * ratio * 9.5492966
slip = engine_rpm - wheel_rpm
engagement = clamp(slip / clutch_slip_rpm, 0, 1)
transmitted = sign(ratio) * abs(throttle) * T_net(engine_rpm) * engagement
axle_force = sign(ratio) * transmitted * abs(ratio) / wheel_radius
omega = engine_rpm * 0.104719755
engine_rpm += ((engine_torque - transmitted - 0.2*omega)/0.5) * dt / 0.104719755
engine_rpm = clamp(engine_rpm, rpm_min, rpm_max)
```

Each rear wheel receives half the axle force. Negative throttle selects gear −1; positive after reverse returns to 0. One shift per step: upshift at `>=upshift`, else downshift at `<=downshift` when gear > 0. Zero thresholds fall back to opt/min. Engine inertia 0.5 and damping 0.2 are Jolt defaults, not authored. Authored clutch delay is mapped by Jolt but unused by native shift logic.

Sheldon launch: `T_net(min)=700*0.5*(1-0.25)=262.5 Nm`, engagement `1000/2000=0.5`, force `262.5*8.236*3.375/0.51*0.5 = 7153.3 N`; Jolt derived strength `262.5/(2000*2π/60)=1.253`.

Shift reachability: route max 6,277.8 RPM < 7,000; equilibrium at 10.2 m/s = 6,275 RPM; upshift needs sustained ≥12.85 m/s; free-rev ceiling 7,224 RPM with the stand-in damping. Shift events and gear>0 restore are unit-proven only.

Jolt clutch final policy: `strength = max(derived, 100)`, cap disabled, lock slip 0. Derived Sheldon values: slip-point 1.253 native / 4.229 Jolt after `conv=3.375`; idle-gradient 2.507 / 8.462; derived cap `700*3.375 = 2362.5 Nm`, curve `0.375/0.650/0.025`; lock threshold `2000*2π/60 = 209.44 rad/s` (inferred). Five derived forms failed: viscous stall, explicit cap overshoot by 32–36 s, saturated explicit grade stall, implicit `tc_next` wedge stall, locked `Δω_next=0` wedge stall. Cause: Jolt computes post-step slip, partitions torque through inertia plus the previous-step ground impulse `TW`, and clamps RPM after solve. Reopen only with Havok lock evidence or a torque trace.

Other mapping: negate steering only at the Jolt call site (`SetDriverInput(forward,-right,brake,handbrake)`); any nonzero input wakes a sleeping chassis; springs are read as kN/m and kN·s/m scaled by `max(1,|g|/9.81)` to compensate scene gravity 22 (Jeep: 2.38 Hz, ζ 0.75, 67,278 N/m, labelled); land chassis uses `VehicleConstraint` with a 70° pitch/roll limiter and a four-wheel spawn ground probe.

Outcomes: native full leg 2 completes 5/5 at t=583.700 after planner/recovery fixes; Jolt leg 2 remains pinned at a facet riser (four wheels grounded, full throttle, speed 0, idle RPM, one wheel 16.1 kN). Native leg-1 exit combat t=182.692; Jolt 174.742.

### 7.13 Route planner and handling profile

- 10 m A* over the scene heightfield and inflated OBBs; 400k cells, 6 km max range, 36 m start/goal margin.
- Default max climb/descent tan 1.35; footprint half width 1.15, half length 2.0, obstacle margin 0.55; slope cost weight 2.
- Direct clear segment wins; greedy smoothing rechecks every segment; ties choose the lower grid index; FNV plan hash covers status and exact point bits; safehouse uses the decoded near face.
- Road graph: 599 `.rds` (3,273 splines, 46,012 points, 13,592 branches, 2,511 junctions, 5,286 links; A1M1 18 splines/1,047 points/32 junctions/36 links). Snap radius 180 m, vertical 60 m, connector weight 1.5, junction penalty 2 m; blocked direct connector ≤260 m and total ≤2×direct+400 m; clear direct both connectors ≤40 m and total ≤1.15×direct+30 m; every road segment passes terrain/OBB checks; fallback A* gets ≤35% discount within 24 m of road points.
- Fixes: planner ground and hostile centres must be scene frame (the world-Y bug made static avoidance vacuous); bot margin 3.0 m, hostile keep-out 15 m, seek densification ≤15 m; stuck reverse extends while heading error >0.35.
- Mission-play goal exemption retry tiers: goal disc → zero-inflation half-cell → nearest reachable closed cell plus exact goal. Bot gets only the disc tier with an uninflated-OBB requirement. Physics-backed drives get a low-ground retry only when the goal is outside the start flood component.
- Primary climb 0.9, after four stucks 0.6, fallback 1.35; slope caps 0.60→5 m/s and 0.38→7 m/s; roughness caps latch after two stucks; deep alternating reverse only with ≥2 grounded wheels; native extreme-upright assist at `body_up.y<0.55` adds `12*dt` and wakes the body.
- Mesh facet policy: sample Jolt facet gradients every ≤2 m; hard limit follows the climb ladder; soft crawl slope `sinθ = F_crawl/(m·g)` (Sheldon estimate `F=7631 N`, weight 55,000 N, soft tan ≈0.140); penalty `step_cost *= 1 + 500*excess`. It still does not complete Jolt leg 2; tractive mapping remains binding.
- Named handling profile: only LAVE_006 MG and MG Front (80/25 km/h inferred, turn 0.2, accel 0.5) and LAVE_007 factiontest (90/30, 0.25, 0.5) carry all four named values. Treat speeds as km/h→m/s and smoothing as first-order lag seconds: `next = current + (target-current)*(1-exp(-dt/tau))`; brakes stay immediate. The forward cap replaces only the hardcoded 17 m/s base; the hashed Sheldon MV has none and keeps 17/9/4. Named A/B: 22.4 vs 17.04 m/s; roadblock dismount 150.092 vs 160.667.

### 7.14 Mounted guns and driver seats

- Unarmed mount: identity transform, empty mount LOD. MGF mount `(0.300,2.300,1.050)` plus `weap_011_lave_037_mount.lod`; Sheldon MV mount `(0.000,2.450,2.443164)` plus a 180° basis.
- M60 row: id 5, `vehicle-gun`, `weap_011_lod4.rbm`, damage 100, range 75, 0.075 s, infinite ammo, `WP_MG_F_T`.
- Limits (pitch/yaw): Unarmed -0.75/+0.75, -0.75/+0.75; MGF -0.37/+0.65, -1.0/+1.0; Sheldon MV -0.37/+0.90, -0.95/+0.95; named LAVE_006 -0.30/+1.00, -1.10/+1.10. Sheldon: ±54.4° traverse, -21.2/+51.6° elevation.
- Rates: named LAVE_006 pitch 1.2/yaw 1.9 rad/s (Front 1.9/1.9); hashed MV keeps native 1.6/2.2.
- Gunner clip `using_mtd_gun.anim`: 0.400 s, 33 tracks; authored end pose pelvis 0.490 m, wrists 0.609 m high, 0.414 m forward. Wrist midpoint anchors the gun pivot; gunner yaw follows clamped aim. Optional two-bone arm IK: authored lengths/pole, 0.01 m reserve, ±1.20 rad residual clamp, torso pitch share 0.35.
- Camera: native third-person default (1.8 m up, 3.8 m back, 0.9 m side); first person 0.62 up/0.48 back; camera-only vegetation AABBs (6,000 trees, 1,485 grass skipped), eye pull margin 0.12 m, bounded push 3.5 m; these never enter vehicle/player collision.
- Driver seat `0x5796b6e7`: basis `diag(-1,1,-1)`, translation `(-0.4,0.63,-0.44)`, symmetric 0, `has_sp=1`, `sp_offset=(-0.5,2.09,-0.5)`, no back seats. Driving clips `mhdrive.anim`/`mhdrive_reverse.anim` 0.400 s/33 tracks at 1/120 s. The lower-body clamp (`local_bounds.min.y+0.04`, 2,366 vertices) is native rendering only; the seat is not moved.
- Composite slots: passenger `0x0a7f8a7d`, gunner `0x260d2d2b`, driver `0xb8ea267e`, vehicle `0x8a27fd04`. A1M1 leaves passenger empty. Franco is a limousine passenger (`CPDAgentType`), not a `CGroupSpawner`; his killed tokens `0xa0cc3516` = `franco_killed a1m03_obj1_complete hide_bomb_icon`.
- Mounted-weapon aim must re-solve socket and yaw four times; solving at yaw zero then rotating misses by 2.7 m.

### 7.15 Generic buoyancy: exact guest formula

Addresses: update `0x8AF720`, per-sphere apply `0x8AF280`, conversion `0x8AFE60`, impulse sink `0x8F2DD0` (motion vtable slot +0x60), density `0xA73FB0 = 1000`, gravity `0xA569B4 = 9.82`, drag epsilon² `0xA569A8 = 1e-4`.

For sphere radius `r`, centre `c`, water level `w`:

```text
depth = c.y - w
if depth > r: V = A = 0
if depth <= -r:
    V = (4/3)πr³
    A = πr²
else:
    h = r - |depth|
    C = π*h²*(3r-h)/3
    V = depth >= 0 ? C : (4/3)πr³ - C
    d = r - h = |depth|
    A = r²*acos(d/r) - d*sqrt(2rh-h²)
```

```text
F_lift = 1000 * Boyancy * V * 9.82
```

Drag with body-local Z axis `a` and point velocity `v = v_com + ω×r`:

```text
vn = dot(v,a)
vt = v - vn*a
drag_n = -0.5*A*Drag*|vn|*vn
drag_t = -0.5*A*Drag*SideArea*|vt|
F_drag = a*drag_n + vt*drag_t
```

Skip drag when `|v|² <= 1e-4`. Force is applied at the sphere centre; the partial-path Y offset is parallel to lift and does not change lift torque.

Additional semantics: `arg3 = 1.0 + runtime+0x74 = 1.0` in shipped play (only the constructor stores 0.85 at runtime+0x74; no other writer found); `*arg4` is `hkStepInfo` delta time; the sink applies impulse `F*dt`, so the helper returns steady newtons; the accumulator is `ΣV` in m³; the wave flag `[0xD37340+0x54]` is constructor-zero with no writer; the plane gate is strict `water_level > transformed_AABB.min.y` with expansion `0.1 + box.margin(0.05) = 0.15`; guest dispatch order is Boyancy then boat engine with same-step volume; the boat displacement gate is strict `ΣV > PropulsionDisplacementLimit`.

Damping tail: seed = attach-time body mass; `state38` starts at the seed.

```text
dampVal = 1000 * volume_sum * 1.1 + seed
factor = min(1, prevDampVal / dampVal)
vy *= factor
next inverse mass = 1/dampVal
next inverse inertia = original inverse inertia * seed/dampVal
```

No X/Z permutation; the tail applies no impulse. Remaster force scaling for the current step is `seed / prevDampVal`. Havok integrateDynamics:

```text
v += inverse_mass * dt * appliedForce
v += dt * gravity            // unscaled by rewritten inverse mass
v *= max(0, 1 - linear_rate*dt)
ω *= max(0, 1 - angular_rate*dt)
```

SeaVehicle whole-body tail: `J_tail = -dt * FrontArea * Drag * |v| * v`, point-less, post-boat, pre-integrate. SEVE_008 has exact `+0.0/+0.0` (inert); 10 non-gated prototypes are nonzero, largest product 64.

Sphere lattice regeneration (full dims `W,L,H`, radius `r`, offsets `OY,OZ`, padding `Pad`, FrontLeaning `FL`, SideNarrowing `SN`):

```text
D = 2r
n = truncI(truncD(L/D) * Pad - 1)
stepT = D/Pad

for t = 0, stepT, 2*stepT, ... while t < 1:
    factor = 1 - (1-sqrt(t))*SN
    nA = truncI(truncD((W*factor)/D * Pad - 1)
    e = truncI((1-t²)*FL*n)

    for j = 0..nA:
        x = -nA*r + j*(2r if nA>0 else -nA*r)
        for k = 0..n-e:
            y = t*(H/2) + OY
            z = (L/2 + OZ) - k*(L/n)
            append(x,y,z)
```

Truncation is toward zero; centre accumulation is float32. Guest `w` holds Inf/NaN junk and is unused; native writes `w=0`. Generated centres are bit-exact with guest execution on all 383 centres across seven cases (SEVE_008 57, SEVE_011 21, SEVE_014 20, SEVE_001 201, generic/cube 20/14/50).

SEVE_008 lattice: `W8 L40 H1 OY2.5 OZ-2.55 Pad1 FL0.3 SN0.3 r0.75`; one y slice at 2.5; z `-11.35..17.45`; centroid z +3.05 (native mirror: z `-17.45..11.35`, centroid −3.05).

Native slab model (land-only fallback):

```text
support = Σ half_i * |axis_i.y|
box_height = 2*support
sub_height = clamp(water_level - lowest, 0, box_height)
submerged_volume = box_volume * sub_height/box_height + tyre_segments
lift = scale * density * gravity * submerged_volume
drag = -0.5 * density * Cd * submerged_area * |v| * v
```

`scale` comes from the plain+0 slot, intentionally preserving old slab behavior. Density 1000 and Cd 1.0 are inferences. Force applies at COM with no torque; tyres use exact circular segment volume and width. It must not be used for ships (it launches them). The M45 survey found no genuine shallow ford among 21 story missions (0.25–2 m band: 2,392 cells, max component 21 cells, all shoreline).

### 7.16 Boat engine and sea bodies

Setters: `runtime+0x6C = throttle_arg * MaxAcceleration`; `runtime+0x70 = steer_arg * MaxPropAngle`; no clamp or absolute value, so negative throttle is symmetric reverse (input domain `[-1,1]` is a caller assumption; the feeder was not isolated).

Prop point: `prop_local = EnginePos + PropOffset.y * EngineAxis` (only `PropOffset.y` is used; native mirrors Z).

Thrust: `direction = normalize(cross(body_right, EngineAxisWorld))`; `force = direction * throttle * MaxAcceleration * force_scale`; displacement gate is strict `ΣV > limit` (not mean immersion); zero throttle skips; negative throttle runs.

SEVE_008: mass 80,000; EnginePos `(0,0.3,17)`; GraphicalOffset `(0,-0.2,0)`; PropOffset `(0,0,-0.2)`; EngineAxis `(0,1,0)`; MaxAcceleration 1,950,000 N; MaxPropAngle 1.0 rad; displacement limit 0.1 m³; RudderPositionCS `(0,-0.3,30)`; TurnForce 1000; MaxTurnForce 400000.

Rudder (only when `|v| > 0.5`):

```text
v = v_com + ω×r
u = -normalize(v)
rot = Ry(-prop_angle) * (-right_native)
dot = clamp(rot·u, -1, 1)
dir_pre = rot - dot*u
dir = |dir_pre|² > 0.1 ? normalize(dir_pre) : dir_pre
curve_arg = degrees(asin(dot))
magnitude = min(|TurnForce| * |v|², MaxTurnForce)
force = curve(curve_arg) * magnitude * dir * force_scale
```

No `|steer|` factor, no steer gate, no displacement gate. Zero deflection still gives `curve(0)=0.16`. Curve `0x8dadc0`: breakpoints 0,4,8,12,16,20,24,180 → 0.16,0.456,0.746,0.968,1.144,1.12,0.8,0.8, piecewise-linear over `|x|`, sign restored. Entry upright gate requires `up.y > 0.85` (runtime +0x74 = 0.85, constructor, no other writer).

Sea chassis: plain dynamic Jolt bodies (no VehicleConstraint, fake wheels, 70° limiter or wheel-clearance spawn lift), `mGravityFactor = 9.82/22 = 0.4464`; decoded sea damping 0.6/2.0 applies only on the decoded branch (slab/land keep 0.005/0.18). Collision hull: convex hull of the visual RBMDL (`seve_008_body_lod1.rbm`: 3,765 vertices → 44 extremes via 6 axes + 186 Fibonacci directions, golden angle `2.39996323`, argmax per direction, first index wins ties, dedupe; under Jolt's 256 cap; volume 975.339 m³). Body pivot uses the decoded COM `(0.001177,0.200,0,0.000012)`, with `OffsetCenterOfMassShape(-shapeCOM)` so the provided tensor references the COM. Payload tensor is exactly diag `(3.2e6)` (unit inertias 40/40/40 × mass 80,000); creator, factory setter and spawn copy-out preserve it; child-compound and bounding-box tensors are diagnostic only.

Guest/remaster agreement: current decoded model max prop speed 17.457 m/s; guest full wrapper replay peak 17.439 (Δ0.10%); min up_y 0.9993 vs 0.9971; first immersion/thrust both step 121; heave decays to 0.007 MJ; whole-route origin divergence ≤1.16 m; divergence begins at step 151 from Jolt bed contact absent in the guest harness. The guest gate band 20.980 m/s = bounded guest peak 17.483×1.2 is internal validation, not an original handling claim.

---

## 8. Mission data and the mission VM

### 8.1 Mission definitions

`a1m1_mission.bl` (SARC `998045223`, 191,940 B): 956 roots / 1,438 nodes / 8,229 variants; classes include 117 `CTrigger`, 5 `CObjective`, 40 `CDialog`, 49 `CTimerObject`, 13 `CRelay`, 19 `CCyclical`, 31 `CAgentSpawnPoint`, 27 `CVehicleSpawnPoint`, 9 `CMusicObject`, 2 `CGuiFMVObject`, 10 `CForcePulse`, 3 `CTeleport`, 12 `CParticleObject`, 35 `CDamageableObject`, 2 `CDayCycle`, 1 `CGroupSpawner`, 1 `CGrenadeManager`, 1 `CObjectSpawnPoint`, 2 `CActionIcon`, 1 `CItemDropHandler`, 1 `CDistanceTrigger`, 56 `CSimpleRigidObject`, 20 `CNamedPoint`, 2 `CRelationControl`, 3 `CFactionRelationSetter`, 13 `CRelay`, 1 `CGuiMapIcon`, 6 `CGuiCounterObject`, 7 `CSoundGameObject`, 1 `CSequencerObject`, 1 `CCreationMsg`.

Core IDs: transform `181071793`, level `1803395037`, display `3103512718`, class `4019264788`, action `4131874686`, event `3444491002`, objective key `2804470155`, add `3089924544`, complete `1590075717`, marker `3475199520`, icon `2995049322`, link `3282405820`.

Objective text comes from the mission CSV (`#D#key#D#,#D#English#D#`); the first A1M1 objective is `OBJECTIVE_M01_1_a` = "Meet with Sheldon in El Rosario" at marker `(14694.705, 71.658, -13808.998)`.

### 8.2 Dialog, timer and music objects

`CDialog` (`N3.4`): sound `0xa2731689` (40/40), start tokens `0xb22eaffd` (39/40), finish `0x33d2c5f5` (17), stop `0xe6d85c43` (39), abort `0x60470680` (32), action `0xe9b2e8b7` (6). The runtime acts on start and finish (verified trigger path); stop/abort/action are decoded and kept for the report.

`CTimerObject`: listened event `0xdb362651` (27), fired `0x2b42cee8` (48), start-by-name `0xff09af02` (49), delay `0xeb84c689`, repeat `0xefcecee4` (17 set, treated one-shot). Verified radio path: `50m (Trigger)` action `a1m1_sheldon_game_m01_39_a_show` → sound `mission_sheldon_m01_39` (bank 240 sample 22, 92,991 frames) → timer waits 1.0 s → `a1m1_sheldon_game_m01_38_a_show` starts the line.

`CMusicObject`: asset `0xa2731689`, start `0xb22eaffd`, stop/switch `0x60470680`, display `0xb8fbd88e`. A1M1 has 9 objects naming real Sfx assets (`MUSIC_ACTION_HIGH_01`, `MUSIC_ACTION_LOW_01`, `MUSIC_SKYDIVE_01`, `MUSIC_MENU_01`, `MUSIC_SEXY_02`, `MUSIC_MISSION_COMPLETE_01`, `MUSIC_MISSION_FAILED_01`); start selects the asset, stop clears it when it names the active one. Fade/volume/priority fields are not applied (not decoded).

### 8.2.1 Trigger/relay/counter/cyclical/sequencer/teleport fields

`CTrigger`: enable `0xc9094354`, start-enabled `0xee2cc81d`, action/events `0xcd4ec2fa`-family. `CRelay`: in `0x285a76d3`, out `0x5a648587`, extra enable `0x39e82511`, extra disable `0x884ed8bb`. `CGuiCounterObject`: target `0x0ba4c1ac`, events `0xad012e9f`/`0x5ea4ab77`, complete `0x36dc4813`/`0xcd4ec2fa`, reset `0x6f33b1d4`, enable union `0xc9094354`/`0x5a71c04d`. `CObjective` extra lists: force `0x20200f3e`, next `0x43677192`. `CActionIcon` show token `0x39e82511` alt `0x46c35d75`.

### 8.3 Mission VM behavior (native reimplementation)

The native VM decodes objectives (add/complete/force/next), triggers (enable/disable/fire, volume test), timers (delay/fire/repeat as one-shot), relays (in/out/extra enable/disable), counters (count/complete/reset/enable), cyclicals (stop/advance, opt-in), dialogs (start/finish), music, movies (end tokens), teleports (event/position), sequencers (actions/camera/fade), checkpoint requests, spawn cues (agents/vehicles/objects/group spawners), and HUD/player/AI state tokens.

Additional decoded runtime rules:

- `CSequencerObject` `.seq` files (A1M1 `InGame1-Roadblock_01.seq` 9 actions, 2 cameras, 4 fades) decode into sequence actions; live sync applies camera/fade per fixed step.
- `CObjective` force/next lists are opt-in (`--mission-objective-extras`); only an active objective can be force-completed.
- HUD `hide_hud`/`show_hud`, `invulnerable_rico`/`vulnerable_rico` and `ai_blind_all`/`ai_unblind_all` are transient runtime flags (not saved; a restore starts visible/vulnerable/sighted).
- Idempotence: a token naming an already-satisfied objective/relay/teleport list is *handled*, not unknown; side effects are not re-applied.
- Exit_MG relay lists: in `a1m1_player_exit_mg`, out `a1m01_rico_out_mg`, disable `a1m01_rico_mg`, enable list empty (no decoded producer edge; engine-produced).
- Unhandled tokens are reported in full (never truncated) and counted; the A1M1 ceiling is currently 45 (M0 identity gate), with later music coverage at 44 on the full route.

Mission state is part of saves: objectives status/time, triggers inside, current/last-completed, time, subtitle, dialog/timer/sequencer cursors and transitions. `JC26SAVE` is a native remaster format, separate from the original game's `JCSaves.sav`.

---

## 9. Audio banks and sequences

- 416 `.sab` (2,308,183,936 B) and 219 `.sob` (299,653 B) under `game/PC/Sfx`.
- `CSW2` header 24 B: `{"CSW2"; version; sample_count; align=32; block_count; bank_slot}`; descriptors 28 B `{is_file, channels, rate, data_bytes, loop_start, loop_end, data_offset}` at +0x18; payload at `file_size - block_count*32`.
- 8,658 descriptors are S16LE PCM: 8,475 mono / 183 stereo; 22,050 Hz (8,612), then 11,025/16,000/32,000/44,100/8,000. Stereo is sample-interleaved. No stored loop point is non-zero.
- `CTF2` header 16 B `{"CTF2"; version; object_count; group}`; objects 44 B + 64-byte 3D block when `type&1` + `item_count×28`; items of types 0/1/5 carry `{unused, bank_slot, sample_index, level, cents, random_cents, random_level}`; trailing `{u32 index; u32 length; bytes}` names. 2,440 named objects (2,424 playable; 16 sequence/matrix).
- Resolve by bank slot, not filename (`DLG_M25.sob` → English `DLG_ENG_M25.sab`, slot 266).
- Sequence item is `{u32 flags; u32 sound_id; u32 object_index; f32 delay_seconds}` (15 type-8 + 1 type-9 sequences, absolute delays; `WP_R_R` = 0.000/0.412/0.744 → `RA/RB/RC`); simple-item +0x00 is a loop flag; 3D block min/max/rolloff is 10/100/1 (vehicle doors 10/50/1). Types 32/65 are absent and unverified.
- The original runtime path is CODA (guest thread) decode → winmm `waveOut` → audio sink; the native remaster has its own mixer and sequence scheduler. Game music is streamed from the same banks.

---

## 10. Format census (useful for corpus validation)

- pc.tab: 7,000 records; five ARC files totaling ~4.1 GiB.
- SARCs: 3,309; entries 199,902.
- Images: 20,719 (20,647 DDS, 63 BMP, 9 TGA), all decode.
- Bink: 46 files, 2,452,861,864 B.
- Audio: 416 `.sab` + 219 `.sob`.
- Names inside SARCs: `.rbm` 6,171, `.lod` 2,763, `.pfx` 1,432, `.blo` 1,232, `.cgd` 881, `.pfs` 773, `.spg` 765, `.epe` 641, `.bfsm` 400, `.anim` 300, `.bl` 201, `.csv` 185, `.rds` 92, `.dmf` 92, `.fsm` 65, `.seq` 20, `.xml` 12, `.abc` 3.
- Deep PFX inventory: 13,217 `.pfx/.pfs`, 385,526 objects, zero malformed.
- MOPP: 3,629 code objects, 2,635,695 bytes, 923,275 commands, 212,019 unique leaves.
- Terrain MOPP: 930,992 present rows, 68,102,040 instructions, 15,813,057 terminal executions.

---

## 11. Corrections to earlier labels

Use these in place of older statements found in the original documentation:

| Earlier claim | Current result |
|---|---|
| `pfxBoyancy` order Boyancy/Drag/SideArea/SphereRad; spheres at 0x30 | `SphereRad@0x00, Boyancy@0x04, Drag@0x08, SideArea@0x0C`; centres at 0x34 |
| Buoyancy accumulator = summed immersion fractions | Volume sum in m³ (apply returns volume) |
| Drag decomposition axis = body Y | Body-local Z (transform column 2) |
| Damping exponential/pow | `max(0, 1-rate*dt)`, linear and angular; gravity unscaled by the rewritten inverse mass |
| `hkBvShape` box = collision shape | bounding child @0x04 broad phase; detailed collision child @0x08 |
| Sea inertia = bounding-box tensor | payload tensor reaches motion verbatim: SEVE_008 diag 3.2e6 = 40×mass |
| Remove the water collision proxy everywhere | Keep it in the main collision world; filter only the Jolt copy |
| Terrain should migrate wholly to the guest byte cache | Rolled back: drawn/authored data is u16-fitted; byte migration changed planner/buoyancy outcomes |
| Jolt clutch can derive from Havok slip RPM | Five derived forms fail; final Jolt stand-in is strength 100 |
| Minimap base = height ramp over PDA raster | Guest base is 64 runtime render-target tiles; the ramp+raster+roads is a labelled native equivalent |
| Sheldon resistance 0.2/0.3/1.0 (M42 text) | Current pinned values 0.25/0.35/1.0 (262.5 Nm) |
| `runtime+0x74` gate could be another value | Only constructor 0.85; no other writer |
| Damping seed unknown | Attach-time body mass via `1/inverseMass` |

---

## 12. Consolidated unresolved items

1. **Terrain placement Y:** guest `.blo` static-placement and RDS road-Y paths unexecuted; no single-subsystem byte switch.
2. **Drawn scale:** original `1785/65535` vs rework `7.0`; runtime getter `7.0000005`.
3. **SARC variant meaning** and top-level record naming.
4. **RBMDL:** unknown header fields, several material tails, secondary streams, some declaration joins.
5. **LOD float:** optional final value has no proven threshold meaning.
6. **BLO:** flags, unclassified records, real parent/child composition.
7. **SKL inverse binds** are discarded by the current native skeleton.
8. **Animation:** `unknown_08`, original blend graph, IK, true attachment sockets.
9. **Prototype hashes:** no general numeric-hash-to-name table for vehicle/agent tuning.
10. **RDS:** texture table, flags, point scale, branch keys, global kind enum.
11. **PFX:** `hkMeshShape` host buffers and terrain external primitive sets absent.
12. **Winding:** never one global flip; preserve source indices and normalize per geometry family/transform determinant.
13. **Minimap:** tile bake mechanism, true base identity, clamps <25 m and >290 m, island-switch trigger, ground zoom curve minimum.
14. **Vehicle:** Jolt clutch architecture; no route reaches an upshift; cross-backend restore poses only its own backend.
15. **Physics:** no original Havok parity claim; the native solver and Jolt mapping are labelled layers.
16. **Missions:** original AI/Havok behavior, checkpoint timing/ring semantics and human playability are not claimed.
17. **Audio:** CODA borrowed-source lifetime; original music fade/volume semantics; types 32/65 sequences unverified.
18. **Saves:** original `JCSaves.sav` format is not a native save format.

---

## 13. Source map

| Topic | Primary evidence |
|---|---|
| Archive, SARC, Raw Property | `jcause/remaster/assets/archive.*`, `.../gameplay/binary_object.*`, `docs/native-runner-inventory.md` §4 |
| Models, materials, skinning | `jcause/remaster/assets/model.*`, `docs/remaster-worklog.md`, `docs/current-status.md` |
| World/scene/`.cgd` | `jcause/remaster/assets/scene.*`, `jcause/remaster/src/viewer/scene.cpp` |
| Skeleton/animation | `jcause/remaster/assets/{skeleton,animation,animation_set}.*` |
| Textures | `jcause/remaster/assets/texture.*`, `jcause-rework/remaster/assets/texture.*`, `docs/d3d9-work-inventory.md` |
| Terrain/heights | `jcause/remaster/assets/terrain.*`, `jcause-rework/docs/m70..m72`, `docs/remaster-worklog.md` |
| Terrain/materials shaders | `jcause-rework/remaster/shaders/*`, `jcause-rework/docs/m1-*`, `m2-*`, `m11-*` |
| Water | `jcause-rework/remaster/shaders/mesh_water.frag`, `docs/m75-gate-triage.md`, rework `remaster/README.md` |
| Shadow mask/overlay | `jcause-rework/remaster/src/viewer/shadows.hpp`, `docs/jc2026-remaster.md` |
| HUD/minimap | `jcause-rework/docs/m74-*`, `m76-*`, `m77-*`, `m78-*`, `m79-minimap-draw-path.md` |
| PFX/Havok layouts | `jcause/docs/havok-recon.md`, `jcause-rework/remaster/physics/pfx_graph.*`, `docs/m44..m66` |
| Buoyancy/boat | `jcause-rework/docs/m43..m68`, `remaster/physics/buoyancy.*` |
| Jolt mapping/ordering/sleep | `jcause-rework/docs/m15..m38`, `remaster/src/viewer/physics_jolt.*`, `remaster/cmake/jolt-v5.7.0-stable-ordering.patch` |
| Vehicle dynamics | `jcause-rework/docs/m33..m41`, `m73-named-handling-profile.md` |
| Route planner | `jcause-rework/remaster/src/viewer/route_planner.*`, `docs/m33-*`, `m34-*`, `m40-*`, `m42-*` |
| Mission VM | `jcause/remaster/gameplay/mission.*`, `jcause-rework/docs/m9-*` through `m13-*`, `m28-*` |
| Audio banks | `jcause/remaster/audio/*`, `docs/native-runner-inventory.md` §4.2 |
| FMV/Bink | `jcause-rework/remaster/media/bink_player.*`, `docs/m5-presentation-audio.md` |
| Original full-game paths | `jcause/docs/native-image-n3.md`, `docs/native-runner.md`, `docs/native-runner-inventory.md`, `HANDOFF.md` |
