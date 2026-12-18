# irongingot — LLM context. READ FIRST. UPDATE ON MAJOR CHANGES.

MC 1.21.8 (proto 772) server in C. Fork of bareiron. Under 10MB RAM with musl static (~1.3MB idle RSS). Linux/Windows. No ESP32.

## Files

| File | Role |
|------|------|
| `src/main.c` | Entry, nonblocking socket loop, packet dispatch switch, server tick, chunk streamer, signals |
| `src/packets.c` | All MC protocol handlers (~170+ funcs) |
| `src/procedures.c` | Game logic: block changes, mob AI, combat, fluids, crafting, tick |
| `src/worldgen.c` | Terrain gen: Overworld/Nether/End, ores, caves, biomes, structures |
| `src/chunk_generator.c` | Chunk cache (LRU, 20 sections×4096 `uint16_t`), parallel gen via thread pool |
| `src/structures.c` | Tree/sapling placement |
| `src/config.c` | `server.conf` parser → `ServerConfig config` global |
| `src/serialize.c` | `world.json` save/load |
| `src/tools.c` | Network I/O (`send_all`/`recv_all`), packet framing, async packet senders, `fast_rand()`, favicon loader |
| `src/varnum.c` | VarInt/VarLong read/write |
| `src/crafting.c` | Crafting + furnace recipe lookup |
| `src/creative_mode.c` | Creative inventory UI (scroll list, item pick) |
| `src/special_block.c` | State hash table for doors/trapdoors/stairs/chests/fences/beds/furnaces/barrels/ender_chests/ladders |
| `src/mojang.c` | Skin fetch via Mojang API (libcurl, optional `MOJANG_SKIN_LOOKUP_AVAILABLE`) |
| `src/thread_utils.c` | pthread create with controlled stack sizes (128K default, 512K chunk, 256K pool) |
| `src/async.c` | Generic `ThreadPool` implementation |
| `src/registries.c` | **Generated** — block palette, state tables, registry binary blobs |
| `src/generated_village_templates.c` | **Generated** — village building NBT compiled to C |
| `src/globals.c` | Global state init |
| `src/terminal_ui.c` | **Removed v1.6.4** — terminal_ui.h now inline stdout-logging stubs |
| `src/noise/perlin.c` | Java-compatible Perlin noise (JavaRandom, OctavePerlinNoiseSampler) |
| `src/cubiomes/` | Git submodule — biome generation, structure finders |
| `third_party/cjson/` | Vendored cJSON (world.json) |
| `third_party/zlib/` | Vendored zlib (packet compression, bundled for musl/Windows) |
| `include/*.h` | Headers mirror src files |
| `server.conf` | Runtime config (INI-style) |
| `world.json` | Auto-saved world state |
| `build.sh` | Single binary build (gcc or musl-gcc) |
| `build_all.sh` | Full release packaging (glibc + musl + ARM64 + Windows .zips) |
| `rebuild.sh` | **One-command rebuild:** downloads server.jar, dumps registries, generates code, compiles |
| `build_registries.js` | Generate `registries.h` + `registries.c` from vanilla data |
| `build_village_templates.js` | Generate village templates from vanilla NBT |
| `extract_registries.sh` | Automates dumping from vanilla server.jar |
| `images/` | Screenshot, logo, background, title banner |
| `index.html` | Landing page |
| `MISSING_FEATURES.md` | Priority-ordered unimplemented features |
| `DEVELOPER.md` | Developer docs: full arch, code layout, thread model, packet flow, chunk pipeline, how-to guides |

## Architecture

### Threads
| Thread | Work |
|--------|------|
| **Main** | nonblocking accept/read, packet dispatch, tick orchestration |
| **Global thread pool** | Parallel per-player tick state tasks; main thread sends packets afterward |
| **Async senders** (lazy per occupied client slot) | Drain send queue per client slot (mutex + condvar) |
| **Chunk gen workers** (1-6 scaled to CPU count) | Background pre-generation from request queue |
| **Chunk streamer** | Dedicated thread, 20ms cycle, sync chunk gen |

### Packet flow
```
recv → readVarInt(pid) → handlePacket() switch
  → cs_*() (modify state) → sc_*() (queue response) → async sender (enqueue order across hi/lo queues) → send_all()
```

## Chunk Pipeline

Chunks are generated **synchronously on demand** by the chunk streamer thread (~1.7ms/chunk, 7× faster than original). A tiny LRU cache (configurable via `chunk_cache_size`, code default 8 or 24 in server.conf, dynamic allocation, ~1-2MB) serves as scratch buffer between generation and network serialization. Background chunk gen workers consume a request queue and opportunistically pre-generate chunks when idle.

Chunk flow: `streamChunksForPlayer()` → cache miss → `generate_chunk_data()` (sync, ~1.7ms) → serialize → `sc_chunkDataAndUpdateLight()` → send queue. View distance from `config.view_distance` (server.conf, clamped 2-32). Streamer sends up to 10 chunks per 20ms cycle (4 under backlog). `sc_chunkDataAndUpdateLight` now sends packed heightmaps (WORLD_SURFACE=1, MOTION_BLOCKING=4, MOTION_BLOCKING_NO_LEAVES=5; 9 bits/entry, 7 entries/long, 37 longs) so rain/snow stop on blocks.

## Key Datatypes

- **`PlayerData`** (globals.h): pos, yaw/pitch, health/hunger/sat, `inventory_*[41]` + `craft_*[9]`, ender chest, flags (sprint/sneak/fly/etc), dimension, spawn, open merchant, XP, portal coords, short post-dimension position lock
- **`CachedChunkData`** (chunk_generator.h): 20 section pointers (NULL if uniform/all-air), uniform_blocks[20], biomes[20], LRU, lock-free `generating` flag
- **`MobData`** (globals.h): type, pos, move_delta, timers, profession, dimension, random look-around (look_timer/yaw/pitch), `air` (drowning). Max `MAX_MOBS`. Supported mobs: zombie/skeleton/spider/creeper/enderman/piglin/zombified piglin/villager/fish/passive animals + Blaze/Ghast/Magma Cube/Shulker/Wither Skeleton/Drowned/Husk/Zombie Villager/Bogged/Breeze/Warden/Rabbit/Fox/Wolf. Projectiles: arrows, ender pearls, fireballs, small fireballs, shulker bullets, wind charges. Spawn eggs implemented for all supported mobs.
- **`SpecialBlockEntry`** (special_block.h): dynamically growing hash table, keyed by pos, value = `uint16_t` state bitfield
- **`BlockChange`** (globals.h): player edits {x,y,z,block,dimension}; empty/removed marker is `BLOCK_CHANGE_EMPTY` (0xFFFF, was 0xFF which collided with `B_magenta_wool`=255 → placed magenta wool read back as terrain). Multi-slot blocks (chest 16, barrel 15, door 3, state blocks 2) must stay contiguous: `blockChangeSlotCount()`/`blockChangeExtraSlots()` + defensive scans skip only validated extras; replacements on already-edited positions go through gap allocation for the full layout (legacy single-slot doors/stairs no longer swallow following edits).
- **`ProjectileData`** (globals.h): arrows, ender pearls, snowballs, eggs, fireballs, small fireballs, shulker bullets, wind charges, primed TNT {pos, vel, owner, damage, stuck, fuse}
- **`FluidUpdateEntry`** (globals.h): ring buffer for deferred water/lava flow (includes dimension)

## Protocol

State machine: `Handshake → Status|Login → Configuration → Play`. On play entry sends Login Play 0x2B + Declare Commands 0x10 (root with literal+executable greedy-arg nodes for all 22 chat commands incl. list/seed) after config ack. Slash commands: serverbound Chat Command **0x06** (command string without leading `/`, prepends `!`), Tab Complete 0x0E -> empty 0x0F response, old 0x09 Chat Session Update ignored. `sc_declareCommands` list must be updated when adding commands. `handlePlayerJoin` refuses to run until the joining client is in Play (3s fallback pins its timer and retries) — Play packets (e.g. Declare Recipes 0x7E) sent during Configuration disconnect vanilla with "unknown packet id".

Compression enabled after login (threshold from config). Uncompressed framing: VarInt(packet_length)+VarInt(packet_id)+payload. Compressed framing: VarInt(packet_length)+VarInt(data_length)+compressed or passthrough packet bytes (`data_length == 0`). Outbound packet buffer starts at 128KiB and grows for large chunk-with-light packets.

## Block System

493 block types as `uint16_t` IDs (`B_*` defines in registries.h; appended at end to keep prior IDs stable: `emerald_block`=337, `tnt`=338, then 339–492 for all creative/craftable block items — colored wool/carpets/terracotta, signs, buttons, pressure plates, fence gates, walls, bamboo/crimson/warped variants, anvil/enchanting_table/observer/redstone_lamp/etc.; `redstone_wire`=467 maps to item `redstone`; max safe palette index 511 for 9-bit raw blocks). Interactive blocks (door/trapdoor/stair/fence/chest/furnace/barrel/bed/ender_chest) store state in `special_block.c` hash table as packed `uint16_t` bitfields; generated state tables cover added stairs/slabs/doors/fences automatically, while `is_stair_block`/`is_slab_block`/`is_door_block`/`is_fence_block` lists in `special_block.c` must list new entries. Creative menu now includes 16 crafting-only blocks (bamboo door/fence/slab/stairs, candle, crimson/warped slab/stairs, deepslate copper ore, dripstone, kelp, melon, polished blackstone, smooth stone, tripwire hook).

`getRawBlockAt2` (v1.6.4): returns raw chunk block value with packed state bits (unlike `getBlockAt2` which masks to block ID). Used by `ensureGeneratedSpecialBlockState` for on-demand generated-block state registration.

## World Gen

Perlin noise (Java-compatible) for terrain height, detail, mountains. Cubiomes for biome assignment. Ores by Y-level + biome (grid-based: 4×4×4 precomputed density grid replaces per-block noise + 6-neighbor spread; includes redstone/lapis). Caves: 4×4×4 grid replaces per-block noise. Combined ~7× chunk gen speedup vs original. Structures: villages (5 styles×13 professions from NBT templates; terrain/vegetation cleared above house/farm footprints), dungeons (mossy+cobble, chests, spawners), mineshafts (global 64-cell corridors + perpendicular cross passages spanning chunks), strongholds (silverfish, portal), nether fortresses, bastions. Global deterministic feature overlay: 4×4 tree/feature cells queried over 3×3 neighbors so trunks/canopies/cacti/dead bushes/ice spikes/nether crimson+warped fungi span chunk borders seamlessly; species/height from rooted biome & cell hash, Minecraft-style shapes (oak/birch/spruce/mega spruce/dark oak 2x2/jungle 1x1+2x2/acacia angled trunk/mangrove/cherry/pale oak); 4-way TLS cell cache + 6×6 chunk grid fast path during section builds; saplings share `placeSaplingTreeBlocks()` shapes without dirt replacement. Surface decor uses spatial `feature_coord_hash` (no per-anchor shifts). Biome coords standardized: `getChunkBiome()` takes 16-block chunk coords, height 32-grid samples 2×, build anchors use block/16; ice_spikes and peak biomes remapped properly. Terrain set-pieces: badlands terracotta strata, cold-biome snow/ice patches, 64-cell surface boulders, 128-cell ravines, 96-cell underground water/lava pocket spheres (global/cell-bounded; structures run first). Bamboo stalks skipped (no `B_bamboo` palette block); `B_tall_grass`/`B_large_fern` not passable in procedures.c so generation uses `B_short_grass`/`B_fern`/`B_bush`/flowers.

Worldgen benchmark (bench_worldgen):

=== Before ===
y=[0,64):  ~2800-3000 us/section  (caves + ores + structures)
y=[64,80):  ~1059 us/section
y=80+:     ~310 us/section
Full chunk: 11.93 ms, 596 us/section

=== After (all optimizations) ===
y=[0,64):  ~900-980 us/section  (3.1× faster)
y=[64,80):  ~365 us/section  (2.9× faster)
y=80+:     ~280 us/section  (1.1× faster)
Full chunk: 1.80 ms, 90 us/section  (6.6× faster)

Current (global cross-chunk features, height biome-coordinate fix):
Full chunk ~2.5-3.4 ms (~125-170 us/section depending host load); 4×4 feature overlay costs ~0.3-0.4 ms/chunk.

### Perf optimizations
- **Cave/ore density grids**: 4×4×4 precomputed in `buildChunkSection` (and lazily for direct `getTerrainAt`/`getBlockAt2` y<72) → 128 `octave_sample()` calls/section; trilerp removes square artifacts and keeps drops/chunk terrain consistent.
- **Structure cell caches**: Per-section TLS caches for dungeon/stronghold cells → 1 `splitmix64` instead of 4096
- **y-range guards**: Skip function calls in `getTerrainAtFromCache` when y outside structure range
- **Lookup tables**: Biome height/scale via `biome_base[]`/`biome_scale[]` arrays replacing if-else chain
- **Minimal ore noise**: Single `octave_sample()` per block + switch-based neighbor check instead of 7 calls
- **Micro-optimizations**: Shift/mask ops in hot loop, trilerp grid lookup with bit ops, redundant dz check removed
- **Village footprint gate**: `getVillageBlockAt` skips template binary-search + terrain-fill for houses whose xz footprint the query block misses (~80% of village lookups).
- **Cross-chunk feature overlay**: root cells cached 4-way TLS (256 entries each for trees/fungi); chunk build preloads a 6×6 cell grid and skips out-of-bounds shapes via root bbox + vertical range before shape lookup; runtime `getRawBlockAt2` shares tree/fungus cell caches and its 1024-entry block cache.

## Game Tick (procedures.c:handleServerTick)
Order: world time + parallel per-player state (timers/eating/air only) → weather → portal/bow → fluid queue → inventory sync + disk-save check → wheat growth → mob AI (move/anger/sounds/look-around; drowning/water buoyancy; flying mobs skip fall; villagers >256 blocks skip AI; fish move+water clamp) → projectiles → XP orbs + item entities → mob spawning. Per-second environmental damage (lava/fire/cactus/drown/starve) + natural regen run on the main thread in `sendPlayerUpdatePackets()` via `hurtEntity()` so armor durability/drops/packets work.

Mob spawn caps: separate passive and hostile counts within despawn range (passive cap=max_mobs/2, hostile cap=max_mobs); villagers/fish excluded. Passive spawn only during day; hostile only at night. Effective spawn range is capped to `view_distance*16`; fish and villager spawn scans are throttled to every 100 ticks (5s), fish cap counts within spawn_range+16 Euclidean. Villagers dedupe houses and populate up to all found houses; villager despawn/respawn via `spawnVillageVillagers`. Dungeon spawners (`spawnDungeonMobs`) run before general cap check, independent per-type cap (max 4 within 9 blocks) and only decrement `spawned` on success. Fish cap: half of `mob_spawn_max_per_player`, separately counted in `spawnFishInWater`. Mobs farther than `max(view_distance*16,32)` from nearest player skip AI (vanilla unloaded-chunk behavior).

Network optimizations: clientbound entity updates use relative `move_entity_pos` 0x2E / `move_entity_pos_rot` 0x2F / `move_entity_rot` 0x31 with absolute `entity_position_sync` 0x1F fallback (>7.999 blocks) and full resync on tracking-range entry (`broadcastMobMovement`/`mobSendFullSync`/`updateMobTracking`, `broadcastPlayerMovement`/`playerNetFullSync`/`updatePlayerTracking`; tracking range=`view_distance*16` clamped 32–256). Rotation-only player broadcasts substitute the stored position for the (absent/uninitialized) packet coords so the fallback never sends garbage; absolute player teleports (`!tp`/`!spawn`/`!findbiome`/`!findstructure`, ender pearl) resync per-observer baselines via `notePlayerNetTeleport`. Movement relays are tick-capped (~20 Hz, flag `0x40`); `SCALE_MOVEMENT_UPDATES_TO_PLAYER_COUNT` now defaults off — it divided the relay rate by player count (~5 Hz at 4 players = laggy movement). Death/bed respawns resync observers via `broadcastPlayerRespawned` (teleport, or `syncDimensionEntities` when the respawn dimension differs), fixing ghost players at the death position; `sc_respawn` is sent after `resetPlayerData` so it carries the real respawn dimension. Head rotation only sent when changed; TNT/projectiles/XP orbs use relative packets and skip zero deltas; `broadcastMobSound` is distance-culled by volume*16 (min 24).

CPU/idle: main loop uses `poll()` on listener+client sockets with timeout until next tick (100ms when no clients) instead of 1ms sleep polls; chunk streamer returns `needed` and sleeps 60ms when idle; TLS terrain block cache (512 entries) + shared 4-way height cache remove repeated analytic terrain/perlin work in mob/player ticks; 1024-entry TLS block-change lookup cache.

Mob facing: base move speed 0.06/tick (clears the vanilla client body-yaw motion threshold); after collision resolution final yaw is derived from actual horizontal displacement and saved to `yaw_store`; stationary yaw changes, rotation-only updates, and look-timer expiry still broadcast (`entity_look`/head reset). Fish, Ghast drift, Breeze, retreating mobs, and blocked/sliding movement all face their travel direction.

Fish surface clamp (`fish_surface + 0.7`): allows swimming in 1-block-deep water (prev `fish_surface - 0.3` pushed fish into ground).

Cactus damage: applies to players (main-thread env damage via hurtEntity, armor durability degrades), mobs (tick loop), and item entities (destroyed on contact). Shield blocking (`flags & 0x0100`) is implemented in hurtEntity (blocks listed damage types + S_ITEM_SHIELD_BLOCK). Cactus placement restricted to sand or cactus blocks. Armor durability degrades on cactus damage.

Chest/inventory durability: per-slot chest storage is 5 bytes (`[item(2)][count(1)][damage(2)]`); a placed chest occupies 16 `block_changes` entries (base + 15 extra including direction entry at +15; barrel 15 total). Mode-0 clicks are now server-authoritative for windows 0/2/12 via `ClickSlotState` (resolve/apply helpers), preserving item damage+UID across pickup/place/merge/swap and chest slots; slot syncs use `sc_setContainerSlotWithDamage` (also fixes window-2 chest slot damage). `isDamageableItem`/`getItemMaxDamage` covers all armor. `broadcastChestUpdate` reads/stores damage.

Biome fix: `getBiomeAtBlockCoords` and `getChunkBiomeRaw` use `mapApproxHeight` result (on success) instead of overwriting with `getBiomeAt(Y=64)`. Snowball recipe: 4 snowballs → 1 snow block (was 3). **Perf:** hostile biome-variant spawning uses `getCachedChunkBiome(div_floor(x, CHUNK_SIZE), div_floor(z, CHUNK_SIZE))` (returns 0 if unfilled; never triggers cubiomes from gameplay). `worldgen.c` keeps TLS biome + height caches for lock-free hits backed by shared cross-thread `shared_biome_cache` (4096 entries) and `shared_height_cache` (512 entries, 4-way set-associative, 32×32 usable superchunk heights) consulted only on TLS miss; `getRawBlockAt2` also has a TLS 512-entry terrain block cache after the block-change check; chunk workers populate them so main-thread spawning reuses them (night latency dropped from ~100–240ms spikes to ~2.3ms).

Item entity spawn/teleport/despawn/pickup broadcasts are distance-culled to `config.view_distance * 16` blocks (min 64) to avoid flooding send queues when many items exist in entity-dense areas.

Item physics: items send initial velocity to client for smooth interpolation. No air drag (vanilla: gravity only). Ground contact syncs zero position+velocity. Airborne items don't get periodic teleports — client predicts from spawn velocity. In water: damped spring buoyancy toward `water_surface_y + 0.85`, horizontal drag, no ground settle, teleport+velocity sync every 4 ticks and on water transition; `ItemEntityData.in_water` tracks state. Fall restart teleports + sets downward velocity.

`world_day_time` (uint64_t, serialized in globals.c) tracks absolute tick count; `world_time` is `world_day_time % 24000`. `sc_updateTime` sends `world_day_time` so client day counter actually increments. `/time set` command updates both `world_time` and `world_day_time` (preserves day counter, changes time-of-day). `world_day_time` is persisted in world.json across restarts (format_version=2).

Nether portal transfer clears old send queue, picks safe floor near scaled X/Z in Y72-118 (fallback preserved/floor≈80), builds 5×5 obsidian platform + air room, then teleports and locks movement briefly until chunks become collidable. Portal axis stored in special-block state bit0 (0=x,1=z); `makeBlockChange` and chunk resend send `get_nether_portal_state_id` (6043=x,6044=z), inferring axis from portal/obsidian neighbors for old saves; `/portal` builds axis=x.

Wheat growth uses a dedicated tracking list (`wheat_coords[]`/`wheat_count` in `special_block.c`) to avoid scanning the hash table. Both the hash table and the wheat tracking list grow dynamically — no fixed limits. All special blocks clean up their hash entries when broken to prevent table leaks.

## Inventory

Inventory is `inventory_*[41]` (hotbar 0-8, main 9-35, armor 36-39, offhand 40) plus `craft_*[9]` scratch grid for player/crafting/furnace/merchant/container overflow. Windows: player inventory(0), chest(2), crafting table(12), furnace(14), merchant(19). Slot mapping in `procedures.c`.

PlayerData gets `cursor_damage`/`cursor_uid` fields so tool durability/identity survives cursor moves. Server-authoritative mode-0 clicks for windows 0/2/12 bypass fragile client-delta damage heuristics; remaining modes still reconcile via before-snapshots. Serialized in world.json.

Armor damage: `hurtEntity` damages armor 1 durability/hit for damage types other than fall/drown/starve/out-of-world (cactus/mob/explosion included), then syncs armor slots to the client; `getItemMaxDamage` includes all armor tiers (leather/gold/chainmail/iron/diamond/netherite/turtle).

### Combat
- Armor formula: `effective = round(damage * (25 - min(defense, 20)) / 25)`, min 1 — always deals at least 1 damage even at full defense (so armor durability is consumed).
- Mob melee damage: zombie/piglin=4, spider=3, skeleton melee=2, enderman=7. Skeleton arrow damage=4.
- Endermen teleport away when hit by incoming projectiles (arrows). Skeleton arrows (owner_index=-1) are not pickupable.

ItemEntityData has `damage` field; `spawnItemEntity`/`givePlayerItem` accept a `uint16_t damage` parameter (0 for non-damageable items). This lets dropped/picked-up items retain durability.

Every item instance gets a unique `uint64_t uid` (item_uid[41], craft_uid[9], cursor_uid) so identical tool types can be distinguished. UIDs are preserved on move/swap/pickup/drop and serialized in world.json. This prevents durability from being incorrectly transferred between identical items.

Chest item persistence: chest contents (27 slots) live in adjacent `block_changes` entries (16-entry chest layout, 15-entry barrel); breaking a chest drops its contents as item entities before the block change clears the slots. Closing inventory with items in cursor/craft grid first attempts `givePlayerItem`, and drops items on the ground if the inventory is full (no item loss).

## Village House Rotation (worldgen.c)

Houses are placed at fixed offsets from the village center. They rotate so each front door faces the village center; all houses use the center biome style (prevents mixed taiga/birch edge houses). Helpers: `houseRotation()`, `rotLocal()`, type-aware `rotBlockDir()` (doors/stairs/trapdoors/beds/chests/horiz/fences only). Generated templates preserve stair shape + slab type.

## State Encoding (special_block.h)

Generated special-block states (v1.6.4): no longer registered during chunk streaming. `ensureGeneratedSpecialBlockState()` in procedures.c lazily creates entries on player interaction, decoding raw chunk bits. Serialization filtered to only persist states backed by a block_change (generated chunk states excluded from world.json).

Single `uint16_t` bits per block type:
- **Doors:** bit0=open, bit1=hinge, bits2-3=direction
- **Trapdoors:** bit0=open, bit1=half, bits2-3=direction
- **Stairs:** bits0-1=half, bits2-3=direction, bits4-6=shape
- **Slabs:** bits0-1=type (0=bottom,1=top, set on placement via underside-face click; broadcast to chunk)
- **Furnaces:** bits0-1=direction, bit2=lit
- **Chests/ender_chests:** bits0-1=direction
- **Barrels:** bits0-2=direction, bit3=open
- **Fences/glass panes:** bits0-3=N/E/S/W connections
- **Beds:** bits0-1=direction, bit2=head, bit3=occupied
- **Horizontal-facing (wall_torch/lectern/ladder):** bits0-1=direction (north/south/west/east)

## Config (server.conf → `ServerConfig config`)

Network: port, max_players, compression_threshold, network_timeout, mojang_api_timeout_ms
Game: gamemode(0-3), difficulty(0-3), view_distance, world_seed, rng_seed, mob_* params
Worldgen: chunk_size, terrain_base_height, cave_base_depth, biome_size
Perf: chunk_cache_size, max_block_changes, infinite_block_changes, tick_interval (default 50000=20 TPS in v1.6.4; tick loop uses `TIME_BETWEEN_TICKS`), disk_sync_interval. `DISK_SYNC_BLOCKS_ON_INTERVAL` enabled — block changes save only during periodic interval (~15s), not on every change.
Features: sync_world_to_disk, do_fluid_flow, allow_chests, allow_doors, enable_flight, enable_commands, fetch_skins_from_mojang, safe_area_radius, whitelist_enabled, whitelist_file (names file loaded at startup; rejected logins get LOGIN Disconnect 0x00 JSON reason)
Debug: log_unknown_packets, log_length_discrepancy, log_chunk_generation

Note: `/gamerule keepInventory` calls `save_config("server.conf")` so the change persists across restarts. Lava bucket can be used as furnace fuel (value 100). Hoe recipes added for all material tiers (wood→netherite). Stairs (v1.6.4): stone, stone_brick, brick, nether_brick, sandstone stairs added to registry + crafting + recipe book.

## world.json format

`format_version`, `block_changes[]` (player edits), `players[]` (full state), `special_blocks[]` (only states backed by `block_changes`; generated chunk states are not persisted), `mobs[]`. Auto-saves on `disk_sync_interval`.

## Build

| Target | Compiler | Libs |
|--------|----------|------|
| Linux glibc | gcc | system zlib + libcurl (opt) |
| Linux musl | musl-gcc | bundled zlib |
| Linux ARM64 musl | zig cc | bundled zlib |
| Windows | mingw-w64-gcc | bundled zlib + ws2_32 |

`./build.sh` (single), `./build_all.sh` (all targets + .zips).
**`./rebuild.sh`** — all-in-one: downloads server.jar → dumps registries → generates code → compiles.
Prereq: `include/registries.h` generated from vanilla server.jar via `extract_registries.sh` or `rebuild.sh` (needs Java 21+ and Node/Bun/Deno).

## Thread Safety

- **Main thread:** packet dispatch, most world mutations, mob/projectile/item ticks, packet emission after parallel player updates.
- **Global thread pool:** per-player tick state only; no direct packet sends and no `hurtEntity()` calls (env damage moved to main thread).
- **Chunk cache:** mutex lock. `generating` flag is lock-free.
- **Fluid queue:** lock-free ring buffer with `volatile` head/tail.
- **Send queue:** per-client mutex + condvar.
- **Special blocks / block changes:** mutex-protected APIs/snapshots.
- **Packet buffers:** TLS per thread.
- **Memory:** packet sender workers start lazily on socket-slot assignment; TLS caches are small; glibc calls `malloc_trim(0)` after `world.json` saves.

## Build RAM targets
- glibc measured: idle ~2.7MB PSS, full chunk drain ~5.9MB PSS (~13MB RSS incl. shared libs)
- musl static measured: idle ~1.1MB RSS, full chunk drain ~4.2MB RSS (~7MB text on disk)
- ARM64 musl: under 10MB
- Windows: ~30MB

## More fixes/features
- **Fluids**: rewritten `handleFluidMovement` tracks dimension in queue; water/lava don't become sources when falling; infinite water source needs 2 adjacent sources + solid below; reactions: water+lava source→obsidian, flowing lava side/up water→cobblestone, lava down onto water→stone; bucket water into flowing lava→cobblestone. `isFluidReplaceableBlock` lets bucket/flow replace flowers/ferns/bush/dead bush/moss carpet/lily pad/seagrass/snow; same-fluid below no longer skips the sideways spread — previously any water with water beneath it (all of a generated lake) never flowed into blocks broken next to it, only single-layer placed fluids did; stable falling columns aren't re-enqueued each tick (prevents fluid queue saturation).
- **Mobs**: enderman stare uses enderman eye height (2.55) + correct pitch scale; collision height 2.9 for enderman (ghast 4.0, wither skeleton 2.4, shulker 1.0); land mobs float/swim + drown (air field, eye-level water check); step sounds volume 0.15 + pitch jitter; spawn eggs (`getSpawnEggMobType`); creative list expanded with armor/spawn eggs/new drops/ores/emerald block.
- **Blocks/items**: ore mining XP + proper drops (redstone 4-5, lapis 4-9, copper 2-4, nether gold 2-6, spawner XP); emerald block + TNT placeable; `!tp`/`!findbiome`/`!spawn` reset visited history + send center chunk. Throwable snowballs/eggs (`throwPlayerItemProjectile`); TNT primed via flint&steel (`spawnPrimedTnt`, fuse 80, `tntExplosion` chain + `fireballExplosion` power4); explosions skip bedrock/obsidian/crying obsidian/ancient debris and fluids (`isExplosionProofBlock` — the old `block != 7` guard let TNT break bedrock/obsidian, id 7 is B_water_6); `/list`, `/seed`.
- **Edit integrity**: block edits no longer revert to generated terrain (grass/stone/decorations). Root causes: multi-slot blocks (doors/stairs/etc.) written over an existing edit stored only the base slot, desynchronizing every index-skip scan so following edits were skipped and regenerated; and the `0xFF` empty marker collided with `B_magenta_wool` (255), dropping those edits on lookup/save. Both fixed (`BLOCK_CHANGE_EMPTY`=0xFFFF, full contiguous slot groups, validated skips; legacy edits become visible again without migration). Door toggle now updates both halves (incl. upper at y=256, 16-bit packet Y; special-state table stays 8-bit) and placement around doors works again.
- **Key missing features**: brewing/potions, enchanting/anvil, passive mob breeding/taming, redstone, online mode, advanced Warden sonic boom/Breeze jumping, natural Drowned water spawning. Implemented: Nether/End + hostile/passive mob roster (Blaze/Ghast/Magma Cube/Shulker/Wither Skeleton/Drowned/Husk/Zombie Villager/Bogged/Breeze/Warden/Rabbit/Fox/Wolf; simplified AI; husk desert/bogged swamp spawns), spawn eggs, whitelist, item entities (with water buoyancy), slash+chat commands with command tree/tab-complete, shield blocking.
