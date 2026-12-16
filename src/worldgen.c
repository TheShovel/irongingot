#include <stdio.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <pthread.h>

#include "globals.h"
#include "tools.h"
#include "registries.h"
#include "procedures.h"
#include "worldgen.h"
#include "perlin.h"
#include "generator.h"
#include "special_block.h"
#include "generated_village_templates.h"

// build_registries.js now emits these stronghold-specific palette entries.
// If a developer has older generated registries locally, fall back to existing
// blocks so the source still compiles until the registries are regenerated.
#ifndef B_bookshelf
#define B_bookshelf B_oak_planks
#endif
#ifndef B_end_portal_frame_eye_north
#define B_end_portal_frame_eye_north B_end_portal_frame
#endif
#ifndef B_end_portal_frame_eye_south
#define B_end_portal_frame_eye_south B_end_portal_frame
#endif
#ifndef B_end_portal_frame_eye_west
#define B_end_portal_frame_eye_west B_end_portal_frame
#endif
#ifndef B_end_portal_frame_eye_east
#define B_end_portal_frame_eye_east B_end_portal_frame
#endif
#ifndef B_end_portal
#define B_end_portal B_air
#endif
#ifndef B_end_stone
#define B_end_stone B_stone
#endif
#ifndef B_mossy_cobblestone
#define B_mossy_cobblestone B_cobblestone
#endif
#ifndef B_spawner
#define B_spawner B_cobweb
#endif
#ifndef B_dirt_path
#define B_dirt_path B_coarse_dirt
#endif
#ifndef B_sandstone_slab
#define B_sandstone_slab B_cut_sandstone
#endif
#ifndef B_farmland
#define B_farmland B_dirt
#endif
#ifndef B_wheat
#define B_wheat B_short_grass
#endif
#ifndef B_wheat_7
#define B_wheat_7 B_wheat
#endif
#ifndef B_lectern
#define B_lectern B_bookshelf
#endif
#ifndef B_fletching_table
#define B_fletching_table B_crafting_table
#endif
#ifndef B_smithing_table
#define B_smithing_table B_crafting_table
#endif
#ifndef B_blast_furnace
#define B_blast_furnace B_furnace
#endif
#ifndef B_smoker
#define B_smoker B_furnace
#endif
#ifndef B_brewing_stand
#define B_brewing_stand B_crafting_table
#endif
#ifndef B_cartography_table
#define B_cartography_table B_crafting_table
#endif
#ifndef B_grindstone
#define B_grindstone B_stone
#endif
#ifndef B_loom
#define B_loom B_crafting_table
#endif
#ifndef B_stonecutter
#define B_stonecutter B_stone
#endif
#ifndef B_cauldron
#define B_cauldron B_iron_block
#endif
#ifndef B_hay_block
#define B_hay_block B_bamboo_block
#endif
#ifndef B_white_wool
#define B_white_wool B_snow_block
#endif
#ifndef W_the_end
#define W_the_end W_plains
#endif
#ifndef W_end_highlands
#define W_end_highlands W_the_end
#endif
#ifndef W_small_end_islands
#define W_small_end_islands W_the_end
#endif

static Generator g;
static SurfaceNoise surface_noise_biome;
OctavePerlinNoiseSampler surface_noise;
OctavePerlinNoiseSampler detail_noise;
static OctavePerlinNoiseSampler cave_noise;
OctavePerlinNoiseSampler mountain_noise;
// Ore clump noise for clustered ore generation
static OctavePerlinNoiseSampler ore_clump_noise;
static NetherNoise nether_noise;
static int nether_noise_init = 0;
static int gen_initialized = 0;
static pthread_mutex_t worldgen_init_mutex = PTHREAD_MUTEX_INITIALIZER;

// Thread-local storage for height cache state.
// getHeightAt() is used by both gameplay and async chunk generation threads.
#if defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
  #define TLS_STORAGE _Thread_local
#elif defined(__GNUC__)
  #define TLS_STORAGE __thread
#else
  #define TLS_STORAGE
#endif

// Height cache for smooth chunk generation (covers 32x32 area for seamless borders)
static TLS_STORAGE int cache_cx = 0x7FFFFFFF, cache_cz = 0x7FFFFFFF;
static TLS_STORAGE uint8_t height_cache[36][36];  // 32x32 + 2 block border on each side

// Thread-local biome cache to avoid redundant expensive cubiomes lookups
#define BIOME_CACHE_SIZE 512
#define BIOME_CACHE_MASK (BIOME_CACHE_SIZE - 1)
typedef struct {
    int x, z;
    uint8_t biome;
    uint8_t valid;
} BiomeCacheEntry;
static TLS_STORAGE BiomeCacheEntry biome_cache[BIOME_CACHE_SIZE];

#define TERRAIN_BLOCK_CACHE_SIZE 512
#define TERRAIN_BLOCK_CACHE_MASK (TERRAIN_BLOCK_CACHE_SIZE - 1)
typedef struct {
  int x;
  int16_t y;
  short z;
  uint16_t block;
  uint8_t dimension;
  uint8_t valid;
} TerrainBlockCacheEntry;
static TLS_STORAGE TerrainBlockCacheEntry terrain_block_cache[TERRAIN_BLOCK_CACHE_SIZE];

// Shared biome cache shared across the main thread and chunk-generation
// workers. The per-thread cache above handles hot lookups without locking;
// this one is only consulted on a per-thread miss so spawn/chunk work does
// not re-run cubiomes mapApproxHeight on the main thread.
#define SHARED_BIOME_CACHE_SIZE 4096
#define SHARED_BIOME_CACHE_MASK (SHARED_BIOME_CACHE_SIZE - 1)
static BiomeCacheEntry shared_biome_cache[SHARED_BIOME_CACHE_SIZE];
static pthread_mutex_t shared_biome_cache_mutex = PTHREAD_MUTEX_INITIALIZER;

static inline uint32_t shared_biome_hash(int x, int z) {
    uint32_t h = (uint32_t)x * 374761393u + (uint32_t)z * 668265263u;
    return (h ^ (h >> 16)) & SHARED_BIOME_CACHE_MASK;
}

static uint8_t shared_biome_lookup(short x, short z, uint8_t *out) {
    uint32_t idx = shared_biome_hash(x, z);
    pthread_mutex_lock(&shared_biome_cache_mutex);
    BiomeCacheEntry e = shared_biome_cache[idx];
    pthread_mutex_unlock(&shared_biome_cache_mutex);
    if (e.valid && e.x == x && e.z == z) {
        *out = e.biome;
        return 1;
    }
    return 0;
}

static void shared_biome_store(short x, short z, uint8_t biome) {
    uint32_t idx = shared_biome_hash(x, z);
    pthread_mutex_lock(&shared_biome_cache_mutex);
    shared_biome_cache[idx].x = x;
    shared_biome_cache[idx].z = z;
    shared_biome_cache[idx].biome = biome;
    shared_biome_cache[idx].valid = 1;
    pthread_mutex_unlock(&shared_biome_cache_mutex);
}

// Precomputed per-section grids to avoid per-block octave_sample calls.
// Set by buildChunkSection, consumed by isCaveSimple / getOreAt.
// Each grid cell covers 4x4x4 blocks (4 cells per 16-block dimension).
#define GRID_CELLS 4
static TLS_STORAGE int g_cx = 0x7FFFFFFF, g_cy = 0x7FFFFFFF, g_cz = 0x7FFFFFFF;
static TLS_STORAGE double g_cave_density[GRID_CELLS][GRID_CELLS][GRID_CELLS];
static TLS_STORAGE double g_ore_density[GRID_CELLS][GRID_CELLS][GRID_CELLS];

// Trilinear interpolation into a 4×4×4 density grid. Replaces nearest-neighbor
// to avoid perfectly square cave/ore blobs.
static inline double grid_lookup(double grid[GRID_CELLS][GRID_CELLS][GRID_CELLS],
                                  int wx, int wy, int wz,
                                  int ox, int oy, int oz) {
    int rx = wx - ox, gx = rx >> 2;
    int ry = wy - oy, gy = ry >> 2;
    int rz = wz - oz, gz = rz >> 2;
    double fx = (rx & 3) * 0.25;
    double fy = (ry & 3) * 0.25;
    double fz = (rz & 3) * 0.25;
    int gx1 = gx + 1; if (gx1 > 3) gx1 = 3;
    int gy1 = gy + 1; if (gy1 > 3) gy1 = 3;
    int gz1 = gz + 1; if (gz1 > 3) gz1 = 3;
    // lerp along x for 4 edges
    double c00 = grid[gx][gy][gz]   + fx * (grid[gx1][gy][gz]   - grid[gx][gy][gz]);
    double c10 = grid[gx][gy1][gz]  + fx * (grid[gx1][gy1][gz]  - grid[gx][gy1][gz]);
    double c01 = grid[gx][gy][gz1]  + fx * (grid[gx1][gy][gz1]  - grid[gx][gy][gz1]);
    double c11 = grid[gx][gy1][gz1] + fx * (grid[gx1][gy1][gz1] - grid[gx][gy1][gz1]);
    // lerp along y
    double c0 = c00 + fy * (c10 - c00);
    double c1 = c01 + fy * (c11 - c01);
    // lerp along z
    return c0 + fz * (c1 - c0);
}

static inline uint8_t density_grid_contains(int x, int y, int z) {
    return g_cy != 0x7FFFFFFF &&
        x >= g_cx && x < g_cx + 16 &&
        y >= g_cy && y < g_cy + 16 &&
        z >= g_cz && z < g_cz + 16;
}

static void fill_density_grid(int cx, int cy, int cz) {
    for (int gz = 0; gz < GRID_CELLS; gz++) {
        for (int gy = 0; gy < GRID_CELLS; gy++) {
            for (int gx = 0; gx < GRID_CELLS; gx++) {
                double wx = (double)(cx + gx * 4 + 2);
                double wy = (double)(cy + gy * 4 + 2);
                double wz = (double)(cz + gz * 4 + 2);
                double cn = octave_sample(&cave_noise, wx * 0.04, wy * 0.04 * 0.5, wz * 0.04);
                g_cave_density[gx][gy][gz] = (cn + 1.0) / 2.0;
                double on = octave_sample(&ore_clump_noise, wx * 0.12, wy * 0.12, wz * 0.12);
                g_ore_density[gx][gy][gz] = (on + 1.0) / 2.0;
            }
        }
    }
    g_cx = cx;
    g_cy = cy;
    g_cz = cz;
}

static inline uint8_t ensure_density_grid_for(int x, int y, int z) {
    int cy = div_floor(y, 16) * 16;
    if (cy >= 72) return false;
    if (density_grid_contains(x, y, z)) return true;
    fill_density_grid(div_floor(x, 16) * 16, cy, div_floor(z, 16) * 16);
    return true;
}

// Per-section structure cell caches. A 16x16 section falls into exactly
// one cell for each structure, so we cache after the first lookup.
static TLS_STORAGE uint64_t d_cell_key_cache;
static TLS_STORAGE int d_cell_x_cache = 0x7FFFFFFF;
static TLS_STORAGE int d_cell_z_cache = 0x7FFFFFFF;
static TLS_STORAGE int d_has_cell_cache;
static TLS_STORAGE int d_cx_cache, d_cz_cache, d_floor_y_cache;

static TLS_STORAGE int sh_cell_x_cache = 0x7FFFFFFF;
static TLS_STORAGE int sh_cell_z_cache = 0x7FFFFFFF;
static TLS_STORAGE uint64_t sh_key_cache;
static TLS_STORAGE int sh_has_cell_cache;
static TLS_STORAGE int sh_cx_cache, sh_cz_cache, sh_base_y_cache;

uint8_t getChunkBiomeRaw(short x, short z);
void init_worldgen(void);

uint8_t getChunkBiome(short x, short z) {
    uint32_t h = (uint32_t)x * 374761393u + (uint32_t)z * 668265263u;
    uint32_t idx = h & BIOME_CACHE_MASK;
    if (biome_cache[idx].valid && biome_cache[idx].x == x && biome_cache[idx].z == z) {
        return biome_cache[idx].biome;
    }
    uint8_t b;
    if (shared_biome_lookup(x, z, &b)) {
        biome_cache[idx].x = x;
        biome_cache[idx].z = z;
        biome_cache[idx].biome = b;
        biome_cache[idx].valid = 1;
        return b;
    }
    b = getChunkBiomeRaw(x, z);
    biome_cache[idx].x = x;
    biome_cache[idx].z = z;
    biome_cache[idx].biome = b;
    biome_cache[idx].valid = 1;
    shared_biome_store(x, z, b);
    return b;
}

// Non-blocking cached biome lookup for gameplay hot paths. Returns 0 when the
// biome has not been computed yet instead of running expensive generation.
uint8_t getCachedChunkBiome(short x, short z) {
    uint32_t h = (uint32_t)x * 374761393u + (uint32_t)z * 668265263u;
    uint32_t idx = h & BIOME_CACHE_MASK;
    if (biome_cache[idx].valid && biome_cache[idx].x == x && biome_cache[idx].z == z) {
        return biome_cache[idx].biome;
    }
    uint8_t b;
    if (shared_biome_lookup(x, z, &b)) {
        biome_cache[idx].x = x;
        biome_cache[idx].z = z;
        biome_cache[idx].biome = b;
        biome_cache[idx].valid = 1;
        return b;
    }
    return 0;
}

uint8_t getChunkBiomeRaw (short x, short z) {
  init_worldgen();
  
  // Sample biome at an estimated surface height instead of fixed Y=64
  // This prevents ocean biomes from being detected where terrain should be above sea level
  int surface_x = x * 16 + 8;
  int surface_z = z * 16 + 8;
  
  // Get approximate height at this location to sample biome at surface level
  float height;
  int biomeID;
  if (mapApproxHeight(&height, &biomeID, &g, &surface_noise_biome, surface_x >> 2, surface_z >> 2, 1, 1) != 0) {
      // Fallback: sample at Y=64 if mapApproxHeight fails
      biomeID = getBiomeAt(&g, 1, surface_x, 64, surface_z);
  }
  
  // Map cubiomes IDs to our registry IDs (W_ constants generated from build_registries.js)
  // Ocean biomes are remapped to land biomes for a fully terrestrial world
  switch (biomeID) {
    case ocean: return W_plains;  // Ocean → Plains
    case plains: return W_plains;
    case sunflower_plains: return W_sunflower_plains;
    case desert: return W_desert;
    case desert_lakes: return W_desert;
    case windswept_hills: return W_windswept_hills;
    case forest: return W_forest;
    case flower_forest: return W_flower_forest;
    case taiga: return W_taiga;
    case taiga_mountains: return W_windswept_hills;
    case swamp: return W_swamp;
    case swamp_hills: return W_swamp;
    case river: return W_plains;  // River → Plains
    case frozen_ocean: return W_snowy_plains;  // Frozen Ocean → Snowy Plains
    case frozen_river: return W_snowy_plains;  // Frozen River → Snowy Plains
    case ice_spikes: return W_ice_spikes;
    case beach: return W_plains;  // Beach → Plains
    case desertHills: return W_desert;
    case forestHills: return W_forest;
    case taigaHills: return W_taiga;
    case jungle: return W_jungle;

    case modified_jungle: return W_jungle;
    case bamboo_jungle: return W_bamboo_jungle;
    case bamboo_jungle_hills: return W_bamboo_jungle;
    case deep_ocean: return W_plains;  // Deep Ocean → Plains
    case birch_forest: return W_birch_forest;
    case tall_birch_forest: return W_birch_forest;
    case dark_forest: return W_dark_forest;
    case snowy_taiga: return W_snowy_taiga;
    case snowy_taiga_mountains: return W_snowy_taiga;
    case old_growth_pine_taiga: return W_old_growth_pine_taiga;
    case old_growth_spruce_taiga: return W_old_growth_pine_taiga;
    case grove: return W_grove;
    case snowy_slopes: return W_snowy_slopes;
    case cherry_grove: return W_cherry_grove;
    case stony_peaks: return W_stony_peaks;
    case jagged_peaks: return W_jagged_peaks;
    case frozen_peaks: return W_frozen_peaks;
    case savanna: return W_savanna;
    case shattered_savanna: return W_savanna;
    case badlands: return W_badlands;
    case eroded_badlands: return W_eroded_badlands;
    case mangrove_swamp: return W_mangrove_swamp;
    case meadow: return W_meadow;

    default:
        // Use isSnowy helper from cubiomes
        if (isSnowy(biomeID)) return W_snowy_plains;
        if (isDeepOcean(biomeID)) return W_plains;  // Deep Ocean → Plains
        if (isOceanic(biomeID)) return W_plains;  // Ocean → Plains
        if (isMesa(biomeID)) return W_badlands;
        return W_plains;
  }
}

// Returns a human-readable biome name from server biome ID (W_* constants)
const char* getBiomeName(uint8_t biome_id) {
  switch (biome_id) {
    case W_plains: return "Plains";
    case W_desert: return "Desert";
    case W_windswept_hills: return "Windswept Hills";
    case W_forest: return "Forest";
    case W_taiga: return "Taiga";
    case W_swamp: return "Swamp";
    case W_snowy_plains: return "Snowy Plains";
    case W_jungle: return "Jungle";
    case W_birch_forest: return "Birch Forest";
    case W_dark_forest: return "Dark Forest";
    case W_snowy_taiga: return "Snowy Taiga";
    case W_savanna: return "Savanna";
    case W_badlands: return "Badlands";
    case W_meadow: return "Meadow";
    case W_windswept_forest: return "Windswept Forest";
    case W_windswept_savanna: return "Windswept Savanna";
    case W_snowy_slopes: return "Snowy Slopes";
    case W_sunflower_plains: return "Sunflower Plains";
    case W_flower_forest: return "Flower Forest";
    case W_eroded_badlands: return "Eroded Badlands";
    case W_mangrove_swamp: return "Mangrove Swamp";
    case W_old_growth_pine_taiga: return "Old Growth Pine Taiga";
    case W_bamboo_jungle: return "Bamboo Jungle";
    case W_cherry_grove: return "Cherry Grove";
    case W_grove: return "Grove";
    case W_ice_spikes: return "Ice Spikes";
    case W_stony_peaks: return "Stony Peaks";
    case W_jagged_peaks: return "Jagged Peaks";
    case W_frozen_peaks: return "Frozen Peaks";
    default: return "Unknown";
  }
}

// Returns true if the biome ID matches the given name (case-insensitive substring match)
// Handles underscores and spaces interchangeably (e.g. "dark_forest" matches "Dark Forest")
uint8_t biomeNameMatches(uint8_t biome_id, const char* name, uint8_t name_len) {
  const char* biome_name = getBiomeName(biome_id);
  // Normalize: convert biome_name to lowercase, replacing spaces with underscores
  char normalized[32];
  uint8_t j = 0;
  for (uint8_t i = 0; biome_name[i] != '\0' && j < 31; i++) {
    char c = biome_name[i];
    if (c == ' ') c = '_';
    if (c >= 'A' && c <= 'Z') c += 32;
    normalized[j++] = c;
  }
  normalized[j] = '\0';
  // Normalize the search query too
  char query[32];
  if (name_len > 31) name_len = 31;
  for (uint8_t i = 0; i < name_len; i++) {
    char c = name[i];
    if (c == ' ') c = '_';
    if (c >= 'A' && c <= 'Z') c += 32;
    query[i] = c;
  }
  query[name_len] = '\0';
  // Substring search: check if query appears anywhere in normalized biome name
  for (uint8_t i = 0; normalized[i] != '\0'; i++) {
    uint8_t k;
    for (k = 0; query[k] != '\0' && normalized[i + k] == query[k]; k++);
    if (query[k] == '\0') return 1; // Found match
  }
  return 0;
}

// Returns a bitmask of which biome name components match the given query
// This allows fast pre-filtering before doing expensive biome lookups
// Each bit corresponds to a biome keyword: plains, desert, forest, taiga, swamp,
// jungle, snowy, birch, dark, savanna, badlands, meadow, windswept, flower, eroded, sunflower, slopes
uint32_t getBiomeKeywordMask(uint8_t biome_id) {
  switch (biome_id) {
    case W_plains:            return 1u << 0;  // plains
    case W_desert:            return 1u << 1;  // desert
    case W_windswept_hills:   return 1u << 12; // windswept
    case W_forest:            return 1u << 2;  // forest
    case W_taiga:             return 1u << 3;  // taiga
    case W_swamp:             return 1u << 4;  // swamp
    case W_snowy_plains:      return (1u << 5) | (1u << 0);  // snowy, plains
    case W_jungle:            return 1u << 6;  // jungle
    case W_birch_forest:      return (1u << 7) | (1u << 2);  // birch, forest
    case W_dark_forest:       return (1u << 8) | (1u << 2);  // dark, forest
    case W_snowy_taiga:       return (1u << 5) | (1u << 3);  // snowy, taiga
    case W_savanna:           return 1u << 9;  // savanna
    case W_badlands:          return 1u << 10; // badlands
    case W_meadow:            return 1u << 11; // meadow
    case W_windswept_forest:  return (1u << 12) | (1u << 2); // windswept, forest
    case W_windswept_savanna: return (1u << 12) | (1u << 9); // windswept, savanna
    case W_snowy_slopes:      return (1u << 5) | (1u << 14); // snowy, slopes
    case W_sunflower_plains:  return (1u << 13) | (1u << 0); // sunflower, plains
    case W_flower_forest:     return (1u << 15) | (1u << 2); // flower, forest
    case W_eroded_badlands:   return (1u << 16) | (1u << 10); // eroded, badlands
    case W_mangrove_swamp:    return 1u << 4; // swamp
    case W_cherry_grove:      return (1u << 15) | (1u << 2); // flower, forest
    case W_old_growth_pine_taiga: return 1u << 3; // taiga
    case W_bamboo_jungle:     return 1u << 6; // jungle
    case W_grove:             return (1u << 5) | (1u << 2); // snowy, forest
    default: return 0;
  }
}

// Returns a keyword mask for a search query string
uint32_t getQueryKeywordMask(const char* name, uint8_t name_len) {
  char query[32];
  if (name_len > 31) name_len = 31;
  for (uint8_t i = 0; i < name_len; i++) {
    char c = name[i];
    if (c == ' ') c = '_';
    if (c >= 'A' && c <= 'Z') c += 32;
    query[i] = c;
  }
  query[name_len] = '\0';

  uint32_t mask = 0;
  // Check for each keyword in the query
  if (strstr(query, "plains"))    mask |= 1u << 0;
  if (strstr(query, "desert"))    mask |= 1u << 1;
  if (strstr(query, "forest"))    mask |= 1u << 2;
  if (strstr(query, "taiga"))     mask |= 1u << 3;
  if (strstr(query, "swamp"))     mask |= 1u << 4;
  if (strstr(query, "snowy"))     mask |= 1u << 5;
  if (strstr(query, "jungle"))    mask |= 1u << 6;
  if (strstr(query, "birch"))     mask |= 1u << 7;
  if (strstr(query, "dark"))      mask |= 1u << 8;
  if (strstr(query, "savanna"))   mask |= 1u << 9;
  if (strstr(query, "badlands"))  mask |= 1u << 10;
  if (strstr(query, "meadow"))    mask |= 1u << 11;
  if (strstr(query, "windswept")) mask |= 1u << 12;
  if (strstr(query, "sunflower")) mask |= 1u << 13;
  if (strstr(query, "slopes"))    mask |= 1u << 14;
  if (strstr(query, "flower"))    mask |= 1u << 15;
  if (strstr(query, "eroded"))    mask |= 1u << 16;
  if (strstr(query, "hills"))     mask |= 1u << 17;
  return mask;
}

// Gets biome at arbitrary block coordinates (not chunk coordinates)
// Returns the server biome ID (W_* constant)
uint8_t getBiomeAtBlockCoords(int x, int z) {
  init_worldgen();

  int biomeID;
  float height;
  if (mapApproxHeight(&height, &biomeID, &g, &surface_noise_biome, x >> 2, z >> 2, 1, 1) != 0) {
    biomeID = getBiomeAt(&g, 1, x, 64, z);
  }

  // Same remapping as getChunkBiomeRaw
  switch (biomeID) {
    case ocean: return W_plains;
    case plains: return W_plains;
    case sunflower_plains: return W_sunflower_plains;
    case desert: return W_desert;
    case desert_lakes: return W_desert;
    case windswept_hills: return W_windswept_hills;
    case forest: return W_forest;
    case flower_forest: return W_flower_forest;
    case taiga: return W_taiga;
    case taiga_mountains: return W_windswept_hills;
    case swamp: return W_swamp;
    case swamp_hills: return W_swamp;
    case river: return W_plains;
    case frozen_ocean: return W_snowy_plains;
    case frozen_river: return W_snowy_plains;
    case ice_spikes: return W_ice_spikes;
    case beach: return W_plains;
    case desertHills: return W_desert;
    case forestHills: return W_forest;
    case taigaHills: return W_taiga;
    case jungle: return W_jungle;
    case modified_jungle: return W_jungle;
    case bamboo_jungle: return W_bamboo_jungle;
    case bamboo_jungle_hills: return W_bamboo_jungle;
    case deep_ocean: return W_plains;
    case birch_forest: return W_birch_forest;
    case tall_birch_forest: return W_birch_forest;
    case dark_forest: return W_dark_forest;
    case snowy_taiga: return W_snowy_taiga;
    case snowy_taiga_mountains: return W_snowy_taiga;
    case old_growth_pine_taiga: return W_old_growth_pine_taiga;
    case old_growth_spruce_taiga: return W_old_growth_pine_taiga;
    case grove: return W_grove;
    case snowy_slopes: return W_snowy_slopes;
    case cherry_grove: return W_cherry_grove;
    case stony_peaks: return W_stony_peaks;
    case jagged_peaks: return W_jagged_peaks;
    case frozen_peaks: return W_frozen_peaks;
    case savanna: return W_savanna;
    case shattered_savanna: return W_savanna;
    case badlands: return W_badlands;
    case eroded_badlands: return W_eroded_badlands;
    case mangrove_swamp: return W_mangrove_swamp;
    case meadow: return W_meadow;
    default:
      if (isSnowy(biomeID)) return W_snowy_plains;
      if (isDeepOcean(biomeID)) return W_plains;
      if (isOceanic(biomeID)) return W_plains;
      if (isMesa(biomeID)) return W_badlands;
      return W_plains;
  }
}

void init_worldgen() {
    if (gen_initialized) return;
    pthread_mutex_lock(&worldgen_init_mutex);
    if (gen_initialized) {
        pthread_mutex_unlock(&worldgen_init_mutex);
        return;
    }
    setupGenerator(&g, MC_1_21_3, 0);
    applySeed(&g, DIMENSION_OVERWORLD, (uint64_t)world_seed);
    initSurfaceNoise(&surface_noise_biome, DIMENSION_OVERWORLD, (uint64_t)world_seed);

    // Surface noise: increased octaves for more dramatic terrain
    octave_init(&surface_noise, (uint64_t)world_seed, 6);
    // Detail noise: more octaves for rugged surface detail
    octave_init(&detail_noise, (uint64_t)world_seed + 1, 4);
    // Cave noise uses same settings as surface noise but different seed and scale
    octave_init(&cave_noise, (uint64_t)world_seed + 0x5DEECE66D, 4);
    // Mountain noise for large mountain peaks (low frequency, very high amplitude)
    // Lower frequency (larger features) and more octaves for dramatic peaks
    octave_init(&mountain_noise, (uint64_t)world_seed + 0x12345678, 5);
    // Ore clump noise for small scattered ore veins (2 octaves for localized blobs)
    octave_init(&ore_clump_noise, (uint64_t)world_seed + 0xABCDEF12, 2);
    if (!nether_noise_init) {
        setNetherSeed(&nether_noise, (uint64_t)world_seed);
        nether_noise_init = 1;
    }
    gen_initialized = 1;
    pthread_mutex_unlock(&worldgen_init_mutex);
}

uint32_t getChunkHash (short x, short z) {

  uint8_t buf[8];
  memcpy(buf, &x, 2);
  memcpy(buf + 2, &z, 2);
  memcpy(buf + 4, &world_seed, 4);

  return splitmix64(*((uint64_t *)buf));

}

uint8_t getCornerHeight (uint32_t hash, uint8_t biome) {
  // This function is kept for legacy support if needed, but we'll use noise instead
  return TERRAIN_BASE_HEIGHT;
}

// Raw height calculation with smooth biome blending across chunk boundaries
static uint8_t getHeightAtRaw (int x, int z) {
  double noise = octave_sample(&surface_noise, x * 0.0125, 0, z * 0.0125);
  double detail = octave_sample(&detail_noise, x * 0.05, 0, z * 0.05);

  // Sample biomes on a 32-block grid for smoother blending
  // This aligns better with chunk boundaries and reduces visible seams
  int gx = div_floor(x, 32);  // Grid cell X (32-block spacing)
  int gz = div_floor(z, 32);  // Grid cell Z
  int lx = mod_abs(x, 32);    // Local position in cell (0-31)
  int lz = mod_abs(z, 32);

  float wx = lx / 32.0f;
  float wz = lz / 32.0f;

  // Sample biomes at 4 grid corners (32 blocks apart)
  uint8_t b00 = getChunkBiome((short)(gx * 2), (short)(gz * 2));
  uint8_t b10 = getChunkBiome((short)(gx * 2 + 2), (short)(gz * 2));
  uint8_t b01 = getChunkBiome((short)(gx * 2), (short)(gz * 2 + 2));
  uint8_t b11 = getChunkBiome((short)(gx * 2 + 2), (short)(gz * 2 + 2));

  // Get base height and scale for each biome via lookup table.
  static const double biome_base[64] = {
    64.0,68.0,64.0,95.0,70.0,72.0,61.0,64.0,64.0,64.0,
    70.0,65.0,64.0,75.0,70.0,70.0,70.0,80.0,80.0,64.0,
    64.0,115.0,120.0,110.0,90.0,85.0,72.0,75.0,95.0,85.0,
    105.0,90.0,68.0,75.0,65.0,80.0,64.0,64.0,64.0,64.0,64.0
  };
  static const double biome_scale[64] = {
    12.0,12.0,4.0,70.0,25.0,22.0,4.0,12.0,12.0,12.0,
    20.0,10.0,12.0,20.0,25.0,25.0,20.0,40.0,40.0,12.0,
    12.0,100.0,110.0,95.0,45.0,35.0,22.0,20.0,70.0,50.0,
    90.0,60.0,12.0,30.0,15.0,40.0,12.0,12.0,12.0,12.0,12.0
  };

  double base00 = biome_base[b00], scale00 = biome_scale[b00];
  double base10 = biome_base[b10], scale10 = biome_scale[b10];
  double base01 = biome_base[b01], scale01 = biome_scale[b01];
  double base11 = biome_base[b11], scale11 = biome_scale[b11];

  // Bilinear interpolation of base height and scale
  double base_height = base00 * (1-wx) * (1-wz) + base10 * wx * (1-wz) +
                       base01 * (1-wx) * wz + base11 * wx * wz;
  double scale = scale00 * (1-wx) * (1-wz) + scale10 * wx * (1-wz) +
                 scale01 * (1-wx) * wz + scale11 * wx * wz;

  // Check if this is a mountain biome
  uint8_t is_mountain = (b00 == W_windswept_hills || b00 == W_jagged_peaks ||
                         b00 == W_frozen_peaks || b00 == W_stony_peaks ||
                         b00 == W_snowy_slopes || b00 == W_grove ||
                         b00 == W_windswept_forest || b00 == W_windswept_savanna ||
                         b10 == W_windswept_hills || b10 == W_jagged_peaks ||
                         b10 == W_frozen_peaks || b10 == W_stony_peaks ||
                         b10 == W_snowy_slopes || b10 == W_grove ||
                         b10 == W_windswept_forest || b10 == W_windswept_savanna ||
                         b01 == W_windswept_hills || b01 == W_jagged_peaks ||
                         b01 == W_frozen_peaks || b01 == W_stony_peaks ||
                         b01 == W_snowy_slopes || b01 == W_grove ||
                         b01 == W_windswept_forest || b01 == W_windswept_savanna ||
                         b11 == W_windswept_hills || b11 == W_jagged_peaks ||
                         b11 == W_frozen_peaks || b11 == W_stony_peaks ||
                         b11 == W_snowy_slopes || b11 == W_grove ||
                         b11 == W_windswept_forest || b11 == W_windswept_savanna);

  // Check if this is a forest biome (for forest mountains)
  uint8_t is_forest = (b00 == W_forest || b00 == W_birch_forest || b00 == W_dark_forest || b00 == W_flower_forest ||
                       b10 == W_forest || b10 == W_birch_forest || b10 == W_dark_forest || b10 == W_flower_forest ||
                       b01 == W_forest || b01 == W_birch_forest || b01 == W_dark_forest || b01 == W_flower_forest ||
                       b11 == W_forest || b11 == W_birch_forest || b11 == W_dark_forest || b11 == W_flower_forest);

  if (is_mountain) {
    // Sample mountain noise for large peak shapes (low frequency)
    double mountain = octave_sample(&mountain_noise, x * 0.005, 0, z * 0.005);

    // Normalize mountain noise to [0, 1]
    double mountain_factor = (mountain + 1.0) / 2.0;

    // Mountain peaks: reduced from 180 to 100 for less extreme terrain
    // Quadratic scaling instead of cubic for smoother peaks
    double peak_bonus = mountain_factor * mountain_factor * 100.0;

    // Add detail variation scaled by mountain factor
    base_height += peak_bonus;
    scale += mountain_factor * 25.0;

    // Extra detail for rugged mountain surfaces (reduced)
    base_height += detail * (5.0 + mountain_factor * 10.0);
  }

  // Forest biomes: add mountains and hills for more dramatic terrain
  if (is_forest && !is_mountain) {
    // Sample forest mountain noise
    double forest_mountain = octave_sample(&mountain_noise, x * 0.006, 0, z * 0.006);

    // Normalize to [0, 1]
    double forest_mountain_factor = (forest_mountain + 1.0) / 2.0;

    // Forest mountains are smaller than proper mountain biomes but still significant
    // Only the highest areas (top 40%) get mountains
    if (forest_mountain_factor > 0.6) {
      double mountain_bonus = (forest_mountain_factor - 0.6) * 60.0;
      base_height += mountain_bonus;
      scale += forest_mountain_factor * 15.0;
    }

    // Extra detail for forest terrain
    base_height += detail * 4.0;
  }

  // Desert biomes: flatter terrain with small rolling hills
  uint8_t is_desert = (b00 == W_desert || b10 == W_desert || b01 == W_desert || b11 == W_desert);
  if (is_desert && !is_mountain) {
    // Reduce scale for flatter terrain
    scale *= 0.6;

    // Add very small dune-like hills using detail noise
    double dune_noise = octave_sample(&detail_noise, x * 0.02, 0, z * 0.02);
    base_height += dune_noise * 2.0;
  }

  return (uint8_t)(base_height + noise * scale + detail * 2.0);
}

// Build height cache for a 32x32 superchunk (including 2-block border)
// This ensures seamless transitions between adjacent 16x16 chunk sections
// Shared height cache so superchunk height grids computed by chunk workers
// can be reused by the main thread during spawning/pathfinding without
// rebuilding 37x37 raw heights.
#define SHARED_HEIGHT_CACHE_SIZE 512
#define SHARED_HEIGHT_CACHE_WAYS 4
#define SHARED_HEIGHT_CACHE_SETS (SHARED_HEIGHT_CACHE_SIZE / SHARED_HEIGHT_CACHE_WAYS)
typedef struct {
  int scx, scz;
  uint8_t valid;
  uint32_t last_used;
  uint8_t heights[32][32];
} SharedHeightEntry;
static SharedHeightEntry shared_height_cache[SHARED_HEIGHT_CACHE_SIZE];
static pthread_mutex_t shared_height_cache_mutex = PTHREAD_MUTEX_INITIALIZER;
static uint32_t shared_height_clock = 0;

static inline uint32_t shared_height_set(int x, int z) {
  uint32_t h = (uint32_t)x * 73856093u ^ (uint32_t)z * 19349663u;
  return (h ^ (h >> 16)) & (SHARED_HEIGHT_CACHE_SETS - 1);
}

static uint8_t shared_height_lookup(int scx, int scz) {
  uint32_t set = shared_height_set(scx, scz);
  pthread_mutex_lock(&shared_height_cache_mutex);
  int base = (int)set * SHARED_HEIGHT_CACHE_WAYS;
  SharedHeightEntry *e = NULL;
  for (int w = 0; w < SHARED_HEIGHT_CACHE_WAYS; w++) {
    SharedHeightEntry *cand = &shared_height_cache[base + w];
    if (cand->valid && cand->scx == scx && cand->scz == scz) { e = cand; break; }
  }
  if (e) {
    e->last_used = ++shared_height_clock;
    for (int dz = 0; dz < 32; dz++)
      for (int dx = 0; dx < 32; dx++)
        height_cache[2 + dx][2 + dz] = e->heights[dx][dz];
    pthread_mutex_unlock(&shared_height_cache_mutex);
    return 1;
  }
  pthread_mutex_unlock(&shared_height_cache_mutex);
  return 0;
}

static void shared_height_store(int scx, int scz) {
  uint32_t set = shared_height_set(scx, scz);
  pthread_mutex_lock(&shared_height_cache_mutex);
  int base = (int)set * SHARED_HEIGHT_CACHE_WAYS;
  SharedHeightEntry *target = NULL;
  for (int w = 0; w < SHARED_HEIGHT_CACHE_WAYS; w++) {
    SharedHeightEntry *cand = &shared_height_cache[base + w];
    if (cand->valid && cand->scx == scx && cand->scz == scz) { target = cand; break; }
    if (!cand->valid && target == NULL) target = cand;
  }
  if (target == NULL) {
    uint32_t oldest = UINT32_MAX;
    for (int w = 0; w < SHARED_HEIGHT_CACHE_WAYS; w++) {
      SharedHeightEntry *cand = &shared_height_cache[base + w];
      if (cand->last_used < oldest) { oldest = cand->last_used; target = cand; }
    }
  }
  target->scx = scx;
  target->scz = scz;
  for (int dz = 0; dz < 32; dz++)
    for (int dx = 0; dx < 32; dx++)
      target->heights[dx][dz] = height_cache[2 + dx][2 + dz];
  target->last_used = ++shared_height_clock;
  target->valid = 1;
  pthread_mutex_unlock(&shared_height_cache_mutex);
}

static void buildHeightCache (int cx, int cz) {
  // Use 32x32 superchunks to ensure adjacent 16x16 sections share cache
  int scx = cx >> 1;  // Superchunk X
  int scz = cz >> 1;

  if (cache_cx == scx && cache_cz == scz) return;  // Already cached

  if (shared_height_lookup(scx, scz)) {
    cache_cx = scx;
    cache_cz = scz;
    return;
  }

  cache_cx = scx;
  cache_cz = scz;

  int base_x = scx * 32;
  int base_z = scz * 32;

  // Generate raw heights for 37x37 area to allow averaging for 36x36 blocks
  // Sampling each point once is much faster than sampling 4 points per block.
  static TLS_STORAGE uint8_t raw_heights[37][37];
  for (int dz = 0; dz < 37; dz++) {
    for (int dx = 0; dx < 37; dx++) {
      raw_heights[dx][dz] = getHeightAtRaw(base_x + dx - 2, base_z + dz - 2);
    }
  }

  // Apply smoothing filter to reduce visible seams
  for (int dz = 0; dz < 36; dz++) {
    for (int dx = 0; dx < 36; dx++) {
      // Average the samples for smoother transitions
      height_cache[dx][dz] = (raw_heights[dx][dz] + raw_heights[dx+1][dz] +
                              raw_heights[dx][dz+1] + raw_heights[dx+1][dz+1]) / 4;
    }
  }
  shared_height_store(scx, scz);
}

// Get terrain height at the given coordinates with caching
// Does *not* account for block changes
uint8_t getHeightAt (int x, int z) {
  init_worldgen();

  // Calculate which 16x16 section this coordinate belongs to
  int cx = div_floor(x, 16);
  int cz = div_floor(z, 16);
  int lx = mod_abs(x, 16);
  int lz = mod_abs(z, 16);

  // Build cache for the superchunk containing this section
  buildHeightCache(cx, cz);

  // Calculate position in the 36x36 cache
  // cx & 1 gives us which 16x16 section within the 32x32 superchunk
  int cache_x = 2 + (cx & 1) * 16 + lx;
  int cache_z = 2 + (cz & 1) * 16 + lz;

  return height_cache[cache_x][cache_z];
}

uint8_t getHeightAtFromAnchors (int rx, int rz, ChunkAnchor *anchor_ptr) {
  return getHeightAt(anchor_ptr[0].x * CHUNK_SIZE + rx, anchor_ptr[0].z * CHUNK_SIZE + rz);
}

uint8_t getHeightAtFromHash (int rx, int rz, int _x, int _z, uint32_t chunk_hash, uint8_t biome) {
  return getHeightAt(_x * CHUNK_SIZE + rx, _z * CHUNK_SIZE + rz);
}

// Check if this position is an ore "seed" (starting point of a vein)
// Returns the ore type or 0 if not a seed
static inline uint8_t ore_hash(int x, int y, int z) { return (uint8_t)(x * 31 + y * 37 + z * 41); }

static uint16_t getOreSeedAt(int x, int y, int z, uint8_t biome, double ore_density) {
  uint8_t h = ore_hash(x, y, z);

  if (y < 16) {
    if (ore_density > 0.75 && (h & 0x1F) == 0) return B_diamond_ore;
    if (ore_density > 0.70 && (h & 0x3F) == 0) return B_gold_ore;
    if (ore_density > 0.55 && (h & 0x0F) == 0) return B_redstone_ore;
  }

  if (y >= 5 && y < 32) {
    if (ore_density > 0.60 && (h & 0x1F) == 0) return B_lapis_ore;
  }

  if (y >= 8 && y < 48) {
    // Emerald: rare cave-level ore, more common in mountain-like biomes.
    uint8_t mountain_biome = (
      biome == W_windswept_hills || biome == W_windswept_forest ||
      biome == W_stony_peaks || biome == W_jagged_peaks ||
      biome == W_frozen_peaks || biome == W_snowy_slopes || biome == W_grove
    );
    if (mountain_biome) {
      if (ore_density > 0.60 && (h & 0x0F) == 0) return B_emerald_ore;
    } else if (ore_density > 0.74 && (h & 0x3F) == 0) return B_emerald_ore;
  }

  if (y >= 16 && y < 48) {
    if (ore_density > 0.55 && (h & 0x07) == 0) return B_iron_ore;
    if (ore_density > 0.50 && (h & 0x0F) == 0) return B_copper_ore;
  }

  if (y < 64) {
    if (ore_density > 0.55 && (h & 0x07) == 0) return B_coal_ore;
  }

  return 0;
}

// Return the same ore density that buildChunkSection uses for generated chunks.
static inline double getOreDensity(int x, int y, int z) {
    if (ensure_density_grid_for(x, y, z)) {
        return grid_lookup(g_ore_density, x, y, z, g_cx, g_cy, g_cz);
    }
    double on = octave_sample(&ore_clump_noise, x * 0.12, y * 0.12, z * 0.12);
    return (on + 1.0) / 2.0;
}

// Single-ore-seed check that includes spread from all 6 neighbours.
// Returns ore type or 0 if no ore at the center position.
static uint16_t getOreAt(int x, int y, int z, uint8_t biome) {
  double ore_density = getOreDensity(x, y, z);

  uint16_t ore = getOreSeedAt(x, y, z, biome, ore_density);
  if (ore != 0) return ore;

  // Try to spread from adjacent blocks.  One octave_sample call to
  // match the seed check, then a cheap hash test for each direction.
  int dir = ((x * 13) ^ (y * 37) ^ (z * 53)) & 7;
  switch (dir) {
    case 0:
      ore = getOreSeedAt(x + 1, y, z, biome, ore_density);
      if (ore != 0 && ((x * 13 + y * 37 + z * 53) & 0x03) == 0) return ore;
      break;
    case 1:
      ore = getOreSeedAt(x - 1, y, z, biome, ore_density);
      if (ore != 0 && ((x * 17 + y * 41 + z * 59) & 0x03) == 0) return ore;
      break;
    case 2:
      ore = getOreSeedAt(x, y + 1, z, biome, ore_density);
      if (ore != 0 && ((x * 19 + y * 43 + z * 61) & 0x03) == 0) return ore;
      break;
    case 3:
      ore = getOreSeedAt(x, y - 1, z, biome, ore_density);
      if (ore != 0 && ((x * 23 + y * 47 + z * 67) & 0x03) == 0) return ore;
      break;
    case 4:
      ore = getOreSeedAt(x, y, z + 1, biome, ore_density);
      if (ore != 0 && ((x * 29 + y * 51 + z * 71) & 0x03) == 0) return ore;
      break;
    case 5:
      ore = getOreSeedAt(x, y, z - 1, biome, ore_density);
      if (ore != 0 && ((x * 31 + y * 53 + z * 73) & 0x03) == 0) return ore;
      break;
    default:
      break;
  }
  return 0;
}

// Generate ore at position, including spreading from nearby seeds
// Returns the ore block type or 0 if no ore
static inline uint16_t getOreClumpAt(int x, int y, int z, uint8_t biome) {
  return getOreAt(x, y, z, biome);
}

// Simple cave check using surface-like noise
// Reuses the same noise type as terrain but with different scaling
// Uses precomputed grid (set by buildChunkSection) when available.
static inline uint8_t isCaveSimple(int x, int y, int z, uint8_t height, uint8_t biome) {
  // Don't generate caves too close to the surface
  if (y > height - 4) return 0;

  // Don't generate caves below bedrock level
  if (y < 5) return 0;

  // Match buildChunkSection: y sections below 72 use the 4×4×4 density grid;
  // higher terrain still uses exact cave noise.
  double cave_density;
  if (ensure_density_grid_for(x, y, z)) {
    cave_density = grid_lookup(g_cave_density, x, y, z, g_cx, g_cy, g_cz);
  } else {
    double noise = octave_sample(&cave_noise, x * 0.04, y * 0.04 * 0.5, z * 0.04);
    cave_density = (noise + 1.0) / 2.0;
  }

  // Cave threshold - higher = fewer caves
  double threshold = 0.65;

  // Mountain biomes have more caves
  if (biome == W_windswept_hills || biome == W_jagged_peaks ||
      biome == W_frozen_peaks || biome == W_stony_peaks) {
    threshold = 0.58;
  }

  return cave_density > threshold ? 1 : 0;
}

#define MINESHAFT_CELL 64
#define MINESHAFT_MARGIN 18

typedef struct {
  uint64_t seed;
  int cx, cz;
  int base_y;
  int axis;
  int half_len;
  int cross_half;
  uint8_t valid;
} MineshaftCell;

static TLS_STORAGE int ms_cached_cell_x = 0x7FFFFFFF;
static TLS_STORAGE int ms_cached_cell_z = 0x7FFFFFFF;
static TLS_STORAGE MineshaftCell ms_cached;

static void load_mineshaft_cell(int cell_x, int cell_z, MineshaftCell *ms) {
  ms->valid = 0;
  uint64_t key = splitmix64(
    ((uint64_t)(uint32_t)cell_x * 0x9E3779B97F4A7C15ULL) ^
    ((uint64_t)(uint32_t)cell_z * 0xBF58476D1CE4E5B9ULL) ^
    ((uint64_t)(uint32_t)world_seed * 0x94D049BB133111EBULL) ^
    0x4D53484146543101ULL);
  if (key & 1ULL) return;
  int range = MINESHAFT_CELL - MINESHAFT_MARGIN * 2;
  ms->cx = cell_x * MINESHAFT_CELL + MINESHAFT_MARGIN + (int)((key >> 8) % (uint64_t)range);
  ms->cz = cell_z * MINESHAFT_CELL + MINESHAFT_MARGIN + (int)((key >> 24) % (uint64_t)range);
  ms->axis = (int)((key >> 40) & 1ULL);
  ms->half_len = 5 + (int)((key >> 44) % 5ULL);
  ms->cross_half = 4 + (int)((key >> 50) % 5ULL);
  ms->base_y = 16 + (int)((key >> 56) % 3ULL) * 16 + 1 + (int)((key >> 60) % 11ULL);
  if (ms->base_y > 58) ms->base_y = 58;
  ms->seed = splitmix64(key ^ 0xA5A5A5A5ULL);
  ms->valid = 1;
}

static uint16_t getMineshaftBlockAt(int x, int y, int z) {
  if (y < 16 || y >= 64) return 0xFFFF;
  int cell_x = div_floor(x, MINESHAFT_CELL);
  int cell_z = div_floor(z, MINESHAFT_CELL);
  if (cell_x != ms_cached_cell_x || cell_z != ms_cached_cell_z) {
    ms_cached_cell_x = cell_x;
    ms_cached_cell_z = cell_z;
    load_mineshaft_cell(cell_x, cell_z, &ms_cached);
  }
  const MineshaftCell *ms = &ms_cached;
  if (!ms->valid) return 0xFFFF;
  int dx = x - ms->cx;
  int dz = z - ms->cz;
  int along = (ms->axis == 0) ? dx : dz;
  int across = (ms->axis == 0) ? dz : dx;
  int in_main = (along >= -ms->half_len && along <= ms->half_len && across >= -2 && across <= 2);
  int in_cross = (across >= -ms->cross_half && across <= ms->cross_half && along >= -2 && along <= 2);
  if (!in_main && !in_cross) return 0xFFFF;
  int dy = y - ms->base_y;
  if (dy < 0 || dy > 4) return 0xFFFF;
  int cur_across = across;
  int step;
  int seg_half;
  if (in_main) {
    step = along + ms->half_len;
    seg_half = ms->half_len;
  } else {
    cur_across = along;
    step = across + ms->cross_half;
    seg_half = ms->cross_half;
  }
  (void)seg_half;
  if (cur_across < -2 || cur_across > 2) return 0xFFFF;
  int support = (step % 5) == 2;
  uint64_t dec = ms->seed;
  int has_torch = !support && ((dec >> ((step * 3 + 1) & 63)) & 1ULL);
  int has_cobweb = !support && (((dec >> ((step * 5 + 11) & 63)) & 3ULL) == 0);
  if (support && (cur_across == -2 || cur_across == 2)) return B_oak_fence;
  if (dy == 0) return B_oak_planks;
  if (dy == 1 && cur_across >= -1 && cur_across <= 1) {
    if (cur_across == 0) {
      if (has_torch) return B_torch;
      if (has_cobweb) return B_cobweb;
    }
    return B_air;
  }
  if (cur_across == -2 || cur_across == 2) return B_oak_planks;
  if (support && dy >= 4) return B_oak_planks;
  return B_air;
}

// ============================================================
// Dungeons
// ============================================================
// Small underground cobblestone rooms with a central spawner and loot chests.
// Cells are spaced widely enough that each dungeon fits entirely within its own
// cell, so lookup only needs to inspect the cell containing a queried block.
#define DUNGEON_SPACING 96
#define DUNGEON_MARGIN 24
#define DUNGEON_NONE 0xFFFF

static uint8_t getDungeonCell(int cell_x, int cell_z, int *center_x, int *center_z, int *floor_y, uint64_t *out_key) {
  uint64_t key = splitmix64(
    ((uint64_t)(uint32_t)cell_x * 0xD1B54A32D192ED03ULL) ^
    ((uint64_t)(uint32_t)cell_z * 0x94D049BB133111EBULL) ^
    ((uint64_t)(uint32_t)world_seed * 0x9E3779B97F4A7C15ULL) ^
    0xA0D6E0B51E5A7C3FULL
  );

  // Roughly one dungeon every ~135 blocks on average.
  if (key & 1ULL) return 0;

  int range = DUNGEON_SPACING - DUNGEON_MARGIN * 2;
  *center_x = cell_x * DUNGEON_SPACING + DUNGEON_MARGIN + (int)((key >> 8) % (uint64_t)range);
  *center_z = cell_z * DUNGEON_SPACING + DUNGEON_MARGIN + (int)((key >> 24) % (uint64_t)range);

  int surface = getHeightAt(*center_x, *center_z);
  int max_floor_y = surface - 12;
  if (max_floor_y < 8) return 0;

  int candidate_y = 10 + (int)((key >> 40) % 36); // Y 10..45 before surface clamping.
  if (candidate_y > max_floor_y) candidate_y = max_floor_y;
  if (candidate_y > 50) candidate_y = 50;
  if (candidate_y < 8) candidate_y = 8;

  *floor_y = candidate_y;
  if (out_key != NULL) *out_key = key;
  return 1;
}

static uint16_t getDungeonWallBlockAt(int x, int y, int z, uint64_t key) {
  uint64_t h = splitmix64(
    ((uint64_t)(uint32_t)x * 0x632BE59BD9B4E019ULL) ^
    ((uint64_t)(uint32_t)y * 0x85157AF5ULL) ^
    ((uint64_t)(uint32_t)z * 0x9E3779B1ULL) ^
    key
  );

  if ((h & 7ULL) == 0) return B_mossy_cobblestone;
  if ((h & 31ULL) == 1) return B_stone;
  return B_cobblestone;
}

static uint8_t getDungeonChestAtRelative(int rx, int ry, int rz, int half_x, int half_z, uint64_t key, uint8_t *direction, uint8_t *variant) {
  if (ry != 1) return 0;

  if (rx == -half_x + 1 && rz == -half_z + 1) {
    if (direction != NULL) *direction = 1; // south-facing in the chest state order used by chunk packing.
    if (variant != NULL) *variant = 0;
    return 1;
  }

  // Most dungeons get a second chest in the opposite corner.
  if (((key >> 50) & 3ULL) != 0 && rx == half_x - 1 && rz == half_z - 1) {
    if (direction != NULL) *direction = 0; // north-facing.
    if (variant != NULL) *variant = 1;
    return 1;
  }

  return 0;
}

static uint16_t getDungeonBlockAt(int x, int y, int z) {
  if (y < 8 || y > 58) return DUNGEON_NONE;

  int cell_x = div_floor(x, DUNGEON_SPACING);
  int cell_z = div_floor(z, DUNGEON_SPACING);

  // Use cached cell lookup — all blocks in a 16x16 section share the same cell.
  int cx, cz, floor_y;
  uint64_t key;
  if (cell_x == d_cell_x_cache && cell_z == d_cell_z_cache) {
    if (!d_has_cell_cache) return DUNGEON_NONE;
    cx = d_cx_cache; cz = d_cz_cache; floor_y = d_floor_y_cache; key = d_cell_key_cache;
  } else {
    d_cell_x_cache = cell_x; d_cell_z_cache = cell_z;
    if (!getDungeonCell(cell_x, cell_z, &cx, &cz, &floor_y, &key)) {
      d_has_cell_cache = 0;
      return DUNGEON_NONE;
    }
    d_has_cell_cache = 1;
    d_cx_cache = cx; d_cz_cache = cz; d_floor_y_cache = floor_y; d_cell_key_cache = key;
  }

  int half_x = 4 + (int)((key >> 3) & 1ULL);
  int half_z = 4 + (int)((key >> 4) & 1ULL);
  int rx = x - cx;
  int ry = y - floor_y;
  int rz = z - cz;

  if (rx < -half_x || rx > half_x || rz < -half_z || rz > half_z || ry < 0 || ry > 5) return DUNGEON_NONE;

  uint8_t chest_dir = 0;
  uint8_t chest_variant = 0;
  if (getDungeonChestAtRelative(rx, ry, rz, half_x, half_z, key, &chest_dir, &chest_variant)) {
    (void)chest_variant;
    return 0x8000 | B_chest | ((uint16_t)chest_dir << 9);
  }

  if (ry == 1 && rx == 0 && rz == 0) return B_spawner;

  uint8_t wall = (ry == 0 || ry == 5 || rx == -half_x || rx == half_x || rz == -half_z || rz == half_z);
  if (wall) {
    // A couple of arched openings let caves/mineshafts naturally connect.
    if (ry >= 1 && ry <= 3) {
      if (rx == 0 && rz == -half_z && ((key >> 52) & 1ULL)) return B_air;
      if (rx == 0 && rz ==  half_z && ((key >> 53) & 1ULL)) return B_air;
      if (rz == 0 && rx == -half_x && ((key >> 54) & 1ULL)) return B_air;
      if (rz == 0 && rx ==  half_x && ((key >> 55) & 1ULL)) return B_air;
    }
    return getDungeonWallBlockAt(x, y, z, key);
  }

  if (ry >= 2 && ry <= 4) {
    uint64_t h = splitmix64(
      ((uint64_t)(uint32_t)x * 0x45D9F3BULL) ^
      ((uint64_t)(uint32_t)y * 0x27D4EB2DULL) ^
      ((uint64_t)(uint32_t)z * 0x119DE1F3ULL) ^
      key
    );
    if ((h & 0x7F) == 0x2A) return B_cobweb;
  }

  return B_air;
}

uint8_t getDungeonChestInfo(short x, uint8_t y, short z, uint8_t *direction, uint8_t *variant) {
  int cell_x = div_floor(x, DUNGEON_SPACING);
  int cell_z = div_floor(z, DUNGEON_SPACING);
  int cx, cz, floor_y;
  uint64_t key;
  if (!getDungeonCell(cell_x, cell_z, &cx, &cz, &floor_y, &key)) return 0;

  int half_x = 4 + (int)((key >> 3) & 1ULL);
  int half_z = 4 + (int)((key >> 4) & 1ULL);
  int rx = (int)x - cx;
  int ry = (int)y - floor_y;
  int rz = (int)z - cz;

  if (rx < -half_x || rx > half_x || rz < -half_z || rz > half_z || ry < 0 || ry > 5) return 0;
  return getDungeonChestAtRelative(rx, ry, rz, half_x, half_z, key, direction, variant);
}

uint8_t getNearbyDungeonSpawners(int px, int py, int pz, int radius, DungeonSpawnerInfo *out, uint8_t max_spawners) {
  if (out == NULL || max_spawners == 0 || radius <= 0) return 0;

  int min_cell_x = div_floor(px - radius - DUNGEON_MARGIN, DUNGEON_SPACING);
  int max_cell_x = div_floor(px + radius + DUNGEON_MARGIN, DUNGEON_SPACING);
  int min_cell_z = div_floor(pz - radius - DUNGEON_MARGIN, DUNGEON_SPACING);
  int max_cell_z = div_floor(pz + radius + DUNGEON_MARGIN, DUNGEON_SPACING);

  uint8_t count = 0;
  for (int cz_cell = min_cell_z; cz_cell <= max_cell_z && count < max_spawners; cz_cell++) {
    for (int cx_cell = min_cell_x; cx_cell <= max_cell_x && count < max_spawners; cx_cell++) {
      int cx, cz, floor_y;
      uint64_t key;
      if (!getDungeonCell(cx_cell, cz_cell, &cx, &cz, &floor_y, &key)) continue;
      (void)key;

      int sy = floor_y + 1;
      if (abs(cx - px) > radius || abs(cz - pz) > radius) continue;
      if (abs(sy - py) > 12) continue;

      out[count].x = (short)cx;
      out[count].y = (uint8_t)sy;
      out[count].z = (short)cz;
      out[count].mob_type = E_ZOMBIE;
      count++;
    }
  }

  return count;
}

// ============================================================
// Strongholds
// ============================================================
// Deterministic underground strongholds. Each stronghold fits fully inside its
// spawn cell, so a block only needs to inspect the cell containing its x/z.
#define STRONGHOLD_SPACING 256
#define STRONGHOLD_MARGIN 64
#define STRONGHOLD_NONE 0xFFFF

static uint8_t getStrongholdCell(int cell_x, int cell_z, int *center_x, int *center_z, int *base_y, uint64_t *out_key) {
  uint64_t key = splitmix64(
    ((uint64_t)(uint32_t)cell_x * 0x9E3779B97F4A7C15ULL) ^
    ((uint64_t)(uint32_t)cell_z * 0xBF58476D1CE4E5B9ULL) ^
    ((uint64_t)(uint32_t)world_seed * 0x94D049BB133111EBULL) ^
    0x51A7E5B91D3C4F2AULL
  );

  // Roughly one stronghold every ~440 blocks on average. This is frequent
  // enough to find by exploring, but sparse enough that they feel special.
  if ((uint32_t)(key % 3) != 0) return 0;

  int range = STRONGHOLD_SPACING - STRONGHOLD_MARGIN * 2;
  *center_x = cell_x * STRONGHOLD_SPACING + STRONGHOLD_MARGIN + (int)((key >> 8) % (uint64_t)range);
  *center_z = cell_z * STRONGHOLD_SPACING + STRONGHOLD_MARGIN + (int)((key >> 24) % (uint64_t)range);
  *base_y = 20 + (int)((key >> 40) % 18); // Y 20..37, safely underground in normal terrain.
  if (out_key != NULL) *out_key = key;
  return 1;
}

static uint16_t getStrongholdBrickAt(int x, int y, int z, uint64_t key) {
  uint64_t h = splitmix64(
    ((uint64_t)(uint32_t)x * 0x632BE59BD9B4E019ULL) ^
    ((uint64_t)(uint32_t)y * 0x85157AF5ULL) ^
    ((uint64_t)(uint32_t)z * 0x9E3779B1ULL) ^
    key
  );

  if ((h & 0x3F) == 0) return B_chiseled_stone_bricks;
  if ((h & 0x0F) == 0) return B_mossy_stone_bricks;
  if ((h & 0x1F) == 1) return B_cracked_stone_bricks;
  return B_stone_bricks;
}

static void strongholdMarkRoom(int rx, int ry, int rz,
                               int min_x, int max_x, int min_y, int max_y, int min_z, int max_z,
                               uint8_t *matched, uint8_t *carve_air, uint16_t *solid, uint64_t key) {
  if (rx < min_x || rx > max_x || ry < min_y || ry > max_y || rz < min_z || rz > max_z) return;
  *matched = 1;

  uint8_t wall = (
    rx == min_x || rx == max_x ||
    ry == min_y || ry == max_y ||
    rz == min_z || rz == max_z
  );

  if (wall) {
    if (!*carve_air) *solid = getStrongholdBrickAt(rx, ry, rz, key);
  } else {
    *carve_air = 1;
  }
}

static void strongholdMarkCorridorX(int rx, int ry, int rz,
                                    int min_x, int max_x, int min_y, int max_y, int min_z, int max_z,
                                    uint8_t *matched, uint8_t *carve_air, uint16_t *solid, uint64_t key) {
  if (rx < min_x || rx > max_x || ry < min_y || ry > max_y || rz < min_z || rz > max_z) return;
  *matched = 1;

  // X corridors have open ends; only their floors, ceilings, and side walls are solid.
  uint8_t wall = (ry == min_y || ry == max_y || rz == min_z || rz == max_z);
  if (wall) {
    if (!*carve_air) *solid = getStrongholdBrickAt(rx, ry, rz, key);
  } else {
    *carve_air = 1;
  }
}

static void strongholdMarkCorridorZ(int rx, int ry, int rz,
                                    int min_x, int max_x, int min_y, int max_y, int min_z, int max_z,
                                    uint8_t *matched, uint8_t *carve_air, uint16_t *solid, uint64_t key) {
  if (rx < min_x || rx > max_x || ry < min_y || ry > max_y || rz < min_z || rz > max_z) return;
  *matched = 1;

  // Z corridors have open ends; only their floors, ceilings, and side walls are solid.
  uint8_t wall = (ry == min_y || ry == max_y || rx == min_x || rx == max_x);
  if (wall) {
    if (!*carve_air) *solid = getStrongholdBrickAt(rx, ry, rz, key);
  } else {
    *carve_air = 1;
  }
}

static uint16_t getStrongholdPortalFrameBlock(int rx, int rz) {
  if (rz == -2 && rx >= -1 && rx <= 1) return B_end_portal_frame_eye_south;
  if (rz ==  2 && rx >= -1 && rx <= 1) return B_end_portal_frame_eye_north;
  if (rx == -2 && rz >= -1 && rz <= 1) return B_end_portal_frame_eye_east;
  if (rx ==  2 && rz >= -1 && rz <= 1) return B_end_portal_frame_eye_west;
  return STRONGHOLD_NONE;
}

static uint16_t getStrongholdDecorationAt(int rx, int ry, int rz, uint64_t key) {
  // Portal room: a complete visual-only 3x3 End portal with all 12 frame eyes filled.
  if (ry == 1) {
    if (rx >= -1 && rx <= 1 && rz >= -1 && rz <= 1) return B_end_portal;

    uint16_t frame = getStrongholdPortalFrameBlock(rx, rz);
    if (frame != STRONGHOLD_NONE) return frame;

    if ((rx == -6 || rx == 6) && (rz == -4 || rz == 4)) return B_torch;
  }

  if (ry == 0 && rx >= -1 && rx <= 1 && rz >= -1 && rz <= 1) return B_lava;

  // Portal-room barred alcoves.
  if (ry >= 2 && ry <= 4) {
    if ((rx == -7 || rx == 7) && (rz == -4 || rz == 4)) return B_iron_bars;
    if ((rz == -5 || rz == 5) && (rx == -5 || rx == 5)) return B_iron_bars;
  }

  // Library north of the main crossing: shelves along walls and two shelf rows.
  if (rx >= -46 && rx <= -22 && rz >= -42 && rz <= -25 && ry >= 1 && ry <= 5) {
    if (rx == -45 || rx == -23 || rz == -41 || rz == -26) return B_bookshelf;
    if ((rz == -34 || rz == -33) && rx >= -42 && rx <= -26 && (ry == 1 || ry == 2 || ry == 4)) return B_bookshelf;
    if (ry == 1 && (rx == -34 || rx == -33) && rz > -40 && rz < -27) return B_oak_planks;
  }

  // Small lava fountain room south of the crossing.
  if (rx >= -42 && rx <= -22 && rz >= 25 && rz <= 42) {
    if (ry == 1 && rx >= -34 && rx <= -30 && rz >= 32 && rz <= 36) return B_lava;
    if (ry == 1 && ((rx == -36 && rz == 34) || (rx == -28 && rz == 34) || (rx == -32 && rz == 30) || (rx == -32 && rz == 38))) return B_torch;
  }

  // Occasional cobwebs in hallways and rooms.
  if (ry >= 2 && ry <= 3) {
    uint64_t h = splitmix64(((uint64_t)(uint32_t)rx * 0x45D9F3BULL) ^ ((uint64_t)(uint32_t)rz * 0x119DE1F3ULL) ^ key);
    if ((h & 0xFF) == 0x3A) return B_cobweb;
  }

  return STRONGHOLD_NONE;
}

static uint16_t getStrongholdBlockAt(int x, int y, int z) {
  if (y < 16 || y > 48) return STRONGHOLD_NONE;

  int cell_x = div_floor(x, STRONGHOLD_SPACING);
  int cell_z = div_floor(z, STRONGHOLD_SPACING);

  // Use cached cell lookup.
  int cx, cz, base_y;
  uint64_t key;
  if (cell_x == sh_cell_x_cache && cell_z == sh_cell_z_cache) {
    if (!sh_has_cell_cache) return STRONGHOLD_NONE;
    cx = sh_cx_cache; cz = sh_cz_cache; base_y = sh_base_y_cache; key = sh_key_cache;
  } else {
    sh_cell_x_cache = cell_x; sh_cell_z_cache = cell_z;
    if (!getStrongholdCell(cell_x, cell_z, &cx, &cz, &base_y, &key)) {
      sh_has_cell_cache = 0;
      return STRONGHOLD_NONE;
    }
    sh_has_cell_cache = 1;
    sh_cx_cache = cx; sh_cz_cache = cz; sh_base_y_cache = base_y; sh_key_cache = key;
  }

  int rx = x - cx;
  int ry = y - base_y;
  int rz = z - cz;
  if (rx < -48 || rx > 16 || rz < -44 || rz > 44 || ry < 0 || ry > 8) return STRONGHOLD_NONE;

  uint8_t matched = 0;
  uint8_t carve_air = 0;
  uint16_t solid = B_stone_bricks;

  // Central portal room.
  strongholdMarkRoom(rx, ry, rz, -8, 8, 0, 6, -6, 6, &matched, &carve_air, &solid, key);

  // Main hall and four-way crossing.
  strongholdMarkCorridorX(rx, ry, rz, -32, -8, 0, 4, -2, 2, &matched, &carve_air, &solid, key);
  strongholdMarkRoom(rx, ry, rz, -38, -24, 0, 5, -6, 6, &matched, &carve_air, &solid, key);
  strongholdMarkCorridorZ(rx, ry, rz, -34, -30, 0, 4, -28, 28, &matched, &carve_air, &solid, key);

  // Side rooms branching from the crossing.
  strongholdMarkRoom(rx, ry, rz, -46, -22, 0, 7, -42, -25, &matched, &carve_air, &solid, key);
  strongholdMarkRoom(rx, ry, rz, -42, -22, 0, 5, 25, 42, &matched, &carve_air, &solid, key);

  if (!matched) return STRONGHOLD_NONE;

  uint16_t decoration = getStrongholdDecorationAt(rx, ry, rz, key);
  if (decoration != STRONGHOLD_NONE) return decoration;

  return carve_air ? B_air : solid;
}

static uint8_t isVillageHouseBiome(uint8_t biome) {
  switch (biome) {
    case W_plains: case W_forest: case W_sunflower_plains:
    case W_desert: case W_savanna:
    case W_taiga: case W_snowy_taiga: case W_old_growth_pine_taiga:
    case W_birch_forest: case W_flower_forest:
      return 1;
    default:
      return 0;
  }
}

#define VILLAGE_SPACING 128
#define VILLAGE_PROFESSION_COUNT 13

#define VILLAGE_PROF_FARMER 0
#define VILLAGE_PROF_LIBRARIAN 1
#define VILLAGE_PROF_CLERIC 2
#define VILLAGE_PROF_ARMORER 3
#define VILLAGE_PROF_BUTCHER 4
#define VILLAGE_PROF_CARTOGRAPHER 5
#define VILLAGE_PROF_FISHERMAN 6
#define VILLAGE_PROF_FLETCHER 7
#define VILLAGE_PROF_LEATHERWORKER 8
#define VILLAGE_PROF_MASON 9
#define VILLAGE_PROF_SHEPHERD 10
#define VILLAGE_PROF_TOOLSMITH 11
#define VILLAGE_PROF_WEAPONSMITH 12

#define VILLAGE_STYLE_PLAINS 0
#define VILLAGE_STYLE_DESERT 1
#define VILLAGE_STYLE_SAVANNA 2
#define VILLAGE_STYLE_TAIGA 3
#define VILLAGE_STYLE_SNOWY 4


typedef struct {
  int cx;
  int cz;
  uint64_t key;
  uint8_t biome;
  uint8_t houses;
  int center_y;
  int hx[16];
  int hz[16];
  int hy[16];
  uint8_t variant[16];
  uint8_t profession[16];
} VillageLayout;

static uint8_t buildVillageLayoutForCell(int vx, int vz, VillageLayout *layout) {
  uint64_t key = splitmix64(((uint64_t)(uint32_t)vx * 1234567 ^ (uint64_t)(uint32_t)vz * 7654321) ^ world_seed);
  if ((uint32_t)(key % 4) != 0) return 0;

  int cx = vx * VILLAGE_SPACING + 56 + (int)((key >> 8) % 17);
  int cz = vz * VILLAGE_SPACING + 56 + (int)((key >> 16) % 17);
  uint8_t biome = getChunkBiome((short)div_floor(cx, 16), (short)div_floor(cz, 16));
  if (!isVillageHouseBiome(biome)) return 0;

  layout->cx = cx;
  layout->cz = cz;
  layout->key = key;
  layout->biome = biome;
  layout->houses = 0;
  layout->center_y = getHeightAt(cx, cz);
  if (layout->center_y < 63) return 0;

  static const int8_t off_x[VILLAGE_PROFESSION_COUNT] = { 18, -18,   0,  34, -34,  34, -34,  18, -18,  42, -42,  18, -18 };
  static const int8_t off_z[VILLAGE_PROFESSION_COUNT] = { -8,  -8, -30,  -8,  -8,  16,  16,  36,  36, -32, -32, -42, -42 };

  for (int i = 0; i < VILLAGE_PROFESSION_COUNT && layout->houses < 16; i++) {
    int hx = cx + off_x[i];
    int hz = cz + off_z[i];
    int hy = getHeightAt(hx, hz);
    if (hy < 63) continue;

    uint8_t idx = layout->houses++;
    layout->hx[idx] = hx;
    layout->hz[idx] = hz;
    layout->hy[idx] = hy;
    layout->variant[idx] = (uint8_t)((key >> (i + 28)) & 1ULL);
    layout->profession[idx] = (uint8_t)i;
  }

  return layout->houses > 0;
}

static uint8_t getVillageLayout(int x, int z, VillageLayout *layout) {
  int vx = div_floor(x, VILLAGE_SPACING);
  int vz = div_floor(z, VILLAGE_SPACING);

  static TLS_STORAGE int cached_vx = 0x7FFFFFFF;
  static TLS_STORAGE int cached_vz = 0x7FFFFFFF;
  static TLS_STORAGE uint8_t cached_exists = 0;
  static TLS_STORAGE VillageLayout cached_layout;

  if (cached_vx != vx || cached_vz != vz) {
    cached_vx = vx;
    cached_vz = vz;
    cached_exists = buildVillageLayoutForCell(vx, vz, &cached_layout);
  }

  if (!cached_exists) return 0;
  if (layout != NULL) memcpy(layout, &cached_layout, sizeof(VillageLayout));
  return 1;
}

static void getVillagePalette(uint8_t biome, uint8_t variant, uint16_t *wall, uint16_t *roof, uint16_t *pillar, uint16_t *roof_slab, uint16_t *door, uint16_t *fence) {
  *wall = (variant == 1) ? B_cobblestone : B_oak_planks;
  *roof = B_oak_planks;
  *pillar = B_oak_log;
  *roof_slab = B_oak_slab;
  *door = B_oak_door;
  *fence = B_oak_fence;

  switch (biome) {
    case W_desert:
      *wall = (variant == 1) ? B_cut_sandstone : B_sandstone;
      *roof = B_sandstone;
      *pillar = B_sandstone;
      *roof_slab = B_sandstone_slab;
      *fence = B_cobblestone;
      break;
    case W_savanna:
      *wall = (variant == 1) ? B_cobblestone : B_acacia_planks;
      *roof = B_acacia_planks;
      *pillar = B_acacia_log;
      *roof_slab = B_acacia_slab;
      *door = B_acacia_door;
      *fence = B_acacia_fence;
      break;
    case W_taiga: case W_old_growth_pine_taiga: case W_snowy_taiga:
      *wall = (variant == 1) ? B_cobblestone : B_spruce_planks;
      *roof = (biome == W_snowy_taiga) ? B_snow_block : B_spruce_planks;
      *pillar = B_spruce_log;
      *roof_slab = B_spruce_slab;
      *door = B_spruce_door;
      *fence = B_spruce_fence;
      break;
    case W_birch_forest:
      *wall = (variant == 1) ? B_cobblestone : B_birch_planks;
      *roof = B_birch_planks;
      *pillar = B_birch_log;
      *roof_slab = B_birch_slab;
      *door = B_birch_door;
      *fence = B_birch_fence;
      break;
  }
}

static uint16_t getVillagePathBlockAt(int x, int y, int z, uint8_t surface, VillageLayout *v) {
  int dx = x - v->cx;
  int dz = z - v->cz;
  int adx = dx < 0 ? -dx : dx;
  int adz = dz < 0 ? -dz : dz;

  if (adx <= 5 && adz <= 5) {
    int rel_y = y - v->center_y;

    // Meeting point: well at center, path-covered plaza.
    if (rel_y == 0) {
      if (adx == 0 && adz == 0) return B_water;
      if (adx <= 1 && adz <= 1) return B_cobblestone;
      return B_dirt_path;
    }
  }

  uint8_t on_road = (adx <= 2 && adz <= 50) || (adz <= 2 && adx <= 50);
  for (int i = 0; i < v->houses && !on_road; i++) {
    int hx = v->hx[i];
    int hz = v->hz[i];
    if (((x >= hx - 2 && x <= hx + 2) && ((z >= hz && z <= v->cz) || (z <= hz && z >= v->cz))) ||
        ((z >= hz - 2 && z <= hz + 2) && ((x >= hx && x <= v->cx) || (x <= hx && x >= v->cx)))) {
      on_road = 1;
    }
  }

  if (on_road) {
    if (y == surface) return (v->biome == W_desert) ? B_sandstone : B_dirt_path;
  }

  return 0xFFFF;
}

static uint8_t getVillageTemplateStyleForBiome(uint8_t biome) {
  switch (biome) {
    case W_desert:
      return VILLAGE_STYLE_DESERT;
    case W_savanna:
    case W_windswept_savanna:
      return VILLAGE_STYLE_SAVANNA;
    case W_taiga:
    case W_old_growth_pine_taiga:
      return VILLAGE_STYLE_TAIGA;
    case W_snowy_taiga:
    case W_snowy_plains:
      return VILLAGE_STYLE_SNOWY;
    default:
      return VILLAGE_STYLE_PLAINS;
  }
}

static uint16_t getVillageProfessionJobBlock(uint8_t profession) {
  switch (profession) {
    case VILLAGE_PROF_FARMER: return B_composter;
    case VILLAGE_PROF_LIBRARIAN: return B_lectern;
    case VILLAGE_PROF_CLERIC: return B_brewing_stand;
    case VILLAGE_PROF_ARMORER: return B_blast_furnace;
    case VILLAGE_PROF_BUTCHER: return B_smoker;
    case VILLAGE_PROF_CARTOGRAPHER: return B_cartography_table;
    case VILLAGE_PROF_FISHERMAN: return B_barrel;
    case VILLAGE_PROF_FLETCHER: return B_fletching_table;
    case VILLAGE_PROF_LEATHERWORKER: return B_cauldron;
    case VILLAGE_PROF_MASON: return B_stonecutter;
    case VILLAGE_PROF_SHEPHERD: return B_loom;
    case VILLAGE_PROF_TOOLSMITH: return B_smithing_table;
    case VILLAGE_PROF_WEAPONSMITH: return B_air;
    default: return B_crafting_table;
  }
}

static uint8_t villageProfessionUsesStone(uint8_t profession) {
  return profession == VILLAGE_PROF_CLERIC ||
         profession == VILLAGE_PROF_ARMORER ||
         profession == VILLAGE_PROF_MASON ||
         profession == VILLAGE_PROF_TOOLSMITH ||
         profession == VILLAGE_PROF_WEAPONSMITH;
}

static uint16_t getVillageProfessionStructureBlockAt(int dx, int dz, int rel_y, uint8_t profession, uint8_t biome, uint8_t variant) {
  int adx = dx < 0 ? -dx : dx;
  int adz = dz < 0 ? -dz : dz;

  if (profession == VILLAGE_PROF_FARMER) {
    if (adx > 5 || adz > 5 || rel_y < 0 || rel_y > 2) return 0xFFFF;
    if (rel_y == 0) {
      if (adx == 5 || adz == 5) return (biome == W_desert) ? B_sandstone : B_oak_log;
      if (dx == 0) return B_water;
      return B_farmland;
    }
    if (rel_y == 1) {
      if (dx == 5 && dz == 0) return B_composter;
      if ((dx == -5 && dz == -5) || (dx == -5 && dz == 5)) return B_hay_block;
      if (adx < 5 && adz < 5 && dx != 0) return B_wheat_7;
      return B_air;
    }
    return B_air;
  }

  uint16_t wall, roof, pillar, roof_slab, door, fence;
  getVillagePalette(biome, variant, &wall, &roof, &pillar, &roof_slab, &door, &fence);
  (void)fence;

  if (villageProfessionUsesStone(profession)) {
    wall = (biome == W_desert) ? B_sandstone : B_cobblestone;
    roof = (biome == W_desert) ? B_cut_sandstone : B_cobblestone;
    roof_slab = (biome == W_desert) ? B_sandstone_slab : B_cobblestone_slab;
    pillar = (biome == W_desert) ? B_sandstone : B_oak_log;
  }

  int half_x = (profession == VILLAGE_PROF_LIBRARIAN || profession == VILLAGE_PROF_CLERIC) ? 4 : 3;
  int half_z = (profession == VILLAGE_PROF_LIBRARIAN || profession == VILLAGE_PROF_CLERIC) ? 4 : 3;
  if (adx > half_x + 1 || adz > half_z + 1 || rel_y < 0 || rel_y > 5) return 0xFFFF;

  if (rel_y == 5) {
    if ((profession == VILLAGE_PROF_CLERIC || profession == VILLAGE_PROF_LIBRARIAN) && adx <= half_x - 1 && adz <= half_z - 1) return roof_slab;
    return 0xFFFF;
  }

  if (rel_y == 4) {
    if (adx == half_x + 1 || adz == half_z + 1) return roof_slab;
    if (adx <= half_x && adz <= half_z) return roof;
    return 0xFFFF;
  }

  if (adx > half_x || adz > half_z) return 0xFFFF;
  if (rel_y == 0) return (biome == W_desert) ? B_sandstone : B_cobblestone;

  if (dx == half_x && dz == 0 && rel_y >= 1 && rel_y <= 2) {
    uint16_t pd = 0x8000 | door;
    pd |= (1 << 9);
    if (rel_y == 2) pd |= (1 << 14);
    return pd;
  }

  if (rel_y == 1) {
    uint16_t job = getVillageProfessionJobBlock(profession);
    if (dx == -half_x + 1 && dz == 0) return job;
    if (profession == VILLAGE_PROF_LIBRARIAN && dx == -half_x + 1 && (dz == -1 || dz == 1)) return B_bookshelf;
    if (profession == VILLAGE_PROF_SHEPHERD && dx == -half_x + 1 && (dz == -1 || dz == 1)) return B_white_wool;
    if ((profession == VILLAGE_PROF_ARMORER || profession == VILLAGE_PROF_TOOLSMITH || profession == VILLAGE_PROF_WEAPONSMITH) && dx == -half_x + 1 && dz == 1) return B_iron_block;
    if (profession == VILLAGE_PROF_BUTCHER && dx == -half_x + 1 && dz == 1) return B_hay_block;
    if (profession == VILLAGE_PROF_FISHERMAN && dx == -half_x + 1 && dz == 1) return B_water;
  }

  if (rel_y == 2) {
    if (profession == VILLAGE_PROF_LIBRARIAN && dx == -half_x + 1 && (dz == -1 || dz == 1)) return B_bookshelf;
    if (dx == -half_x && dz == 0) return B_glass;
    if (dx == 0 && (dz == -half_z || dz == half_z)) return B_glass;
    if (dx == half_x && (dz == -1 || dz == 1)) return B_glass;
  }

  if ((adx == half_x && adz == half_z) && rel_y >= 1 && rel_y <= 3) return pillar;
  if (dx == -half_x || dx == half_x || dz == -half_z || dz == half_z) return wall;

  return B_air;
}

/* ── Village house rotation helpers ────────────────────────────────── */

// Returns rotation (0-3) for a house at (hx,hz) relative to village center (cx,cz)
// so the front door faces toward the village center.
// Template default: door at +x, direction=east(1).
static uint8_t houseRotation(int hx, int hz, int cx, int cz) {
    int dx = hx - cx;
    int dz = hz - cz;
    int adx = dx < 0 ? -dx : dx;
    int adz = dz < 0 ? -dz : dz;
    // The road radiates from the center; the house door faces the road.
    // Houses offset more east/west face the center horizontally;
    // houses offset more north/south face the center vertically.
    if (adx > adz) {
        return (dx > 0) ? 2 : 0;  // E of center: face W (180), W of center: face E (0)
    } else {
        return (dz > 0) ? 3 : 1;  // S of center: face N (270), N of center: face S (90)
    }
}

// Rotate (dx,dz) by the inverse of `rot` to get template-local coords.
// The template always has its layout in a fixed orientation (door at +x).
// This maps a world-space offset into the template's local space.
// rot: 0=default (door E), 1=90° CW (door S), 2=180° (door W), 3=270° CW (door N)
// Forward (tpl→world) for rot=1: (dx,dz) = (-rdz, rdx)
// Inverse (world→tpl) for rot=1: (rdx,rdz) = (dz, -dx)
static void rotLocal(int dx, int dz, uint8_t rot, int *rx, int *rz) {
    switch (rot & 3) {
        case 0: *rx = dx; *rz = dz; break;
        case 1: *rx = dz; *rz = -dx; break;
        case 2: *rx = -dx; *rz = -dz; break;
        case 3: *rx = -dz; *rz = dx; break;
    }
}

// Rotate a direction value in north/east/south/west order.
static uint8_t rotDir(uint8_t dir, uint8_t rot) {
    return (dir + rot) & 3;
}

// Rotate a direction value in generated table order: north/south/west/east.
static uint8_t rotTableDir(uint8_t dir, uint8_t rot) {
    static const uint8_t table_to_dir[4] = {0, 2, 3, 1};
    static const uint8_t dir_to_table[4] = {0, 3, 1, 2};
    return dir_to_table[rotDir(table_to_dir[dir & 3], rot)];
}

static uint16_t rotFenceConnections(uint16_t block, uint8_t rot) {
    uint8_t old_conn[4] = {
        (uint8_t)((block >> 9) & 1),
        (uint8_t)((block >> 10) & 1),
        (uint8_t)((block >> 11) & 1),
        (uint8_t)((block >> 12) & 1)
    };
    uint8_t new_conn[4] = {0, 0, 0, 0};
    for (uint8_t i = 0; i < 4; i++) new_conn[(i + rot) & 3] = old_conn[i];
    return (block & ~(0xF << 9)) |
           ((uint16_t)new_conn[0] << 9) |
           ((uint16_t)new_conn[1] << 10) |
           ((uint16_t)new_conn[2] << 11) |
           ((uint16_t)new_conn[3] << 12);
}

// Rotate packed generated-template state bits by `rot` without corrupting
// non-directional packed state (slab type, lantern hanging, etc.).
static uint16_t rotBlockDir(uint16_t block, uint8_t rot) {
    if (!(block & 0x8000) || rot == 0) return block;
    uint16_t base = block & 0x1FF;

    if (is_door_block(base) || is_stair_block(base) || is_trapdoor_block(base) || is_bed_block(base)) {
        uint8_t dir = (block >> 9) & 3;
        return (block & ~(3 << 9)) | ((uint16_t)rotDir(dir, rot) << 9);
    }
    if (base == B_chest || is_horizontal_facing_block(base)) {
        uint8_t dir = (block >> 9) & 3;
        return (block & ~(3 << 9)) | ((uint16_t)rotTableDir(dir, rot) << 9);
    }
    if (base == B_barrel) {
        uint8_t dir = (block >> 9) & 7;
        if (dir >= 4) return block;
        return (block & ~(7 << 9)) | ((uint16_t)rotDir(dir, rot) << 9);
    }
    if (is_fence_block(base)) return rotFenceConnections(block, rot);

    return block;
}

static uint16_t getVillageBlockAt(int x, int y, int z, uint8_t height) {
  VillageLayout v;
  if (!getVillageLayout(x, z, &v)) return 0xFFFF;

  int dx_center = x - v.cx;
  int dz_center = z - v.cz;
  int adx_center = dx_center < 0 ? -dx_center : dx_center;
  int adz_center = dz_center < 0 ? -dz_center : dz_center;
  uint8_t near_village_part = (adx_center <= 50 && adz_center <= 4) || (adz_center <= 50 && adx_center <= 4) || (adx_center <= 5 && adz_center <= 5);

  for (int i = 0; i < v.houses && !near_village_part; i++) {
    int hdx = x - v.hx[i]; if (hdx < 0) hdx = -hdx;
    int hdz = z - v.hz[i]; if (hdz < 0) hdz = -hdz;
    if (hdx <= 10 && hdz <= 10) near_village_part = 1;
    if (!near_village_part && ((x >= v.hx[i] - 2 && x <= v.hx[i] + 2) || (z >= v.hz[i] - 2 && z <= v.hz[i] + 2))) {
      if ((x >= v.hx[i] && x <= v.cx) || (x <= v.hx[i] && x >= v.cx) ||
          (z >= v.hz[i] && z <= v.cz) || (z <= v.hz[i] && z >= v.cz)) near_village_part = 1;
    }
  }
  if (!near_village_part) return 0xFFFF;

  for (int i = 0; i < v.houses; i++) {
    int hx = v.hx[i];
    int hz = v.hz[i];
    int dx = x - hx;
    int dz = z - hz;
    int rel_y = y - v.hy[i];
    uint8_t house_biome = v.biome;
    if (!isVillageHouseBiome(house_biome)) continue;

    uint8_t rot = houseRotation(hx, hz, v.cx, v.cz);
    uint8_t style = getVillageTemplateStyleForBiome(house_biome);

    const VillageTemplate *vt = &village_templates[style][v.profession[i]];

    // Transform world-space (dx,dz) to template-local (rdx,rdz) by inverse rotation.
    int rdx, rdz;
    rotLocal(dx, dz, rot, &rdx, &rdz);

    // Check xz footprint before calling getVillageTemplateBlockAt.
    // Most blocks in the village area are outside any given house,
    // so this spares the binary-search + terrain-fill overhead.
    int in_footprint = 0;
    if (vt->block_count > 0) {
      int lx = rdx + (int)vt->origin_x;
      int lz = rdz + (int)vt->origin_z;
      if (lx >= 0 && lx < (int)vt->size_x && lz >= 0 && lz < (int)vt->size_z) {
        in_footprint = 1;
      }
    }

    if (in_footprint) {
      uint16_t template_block = getVillageTemplateBlockAt(style, v.profession[i], rdx, rel_y, rdz);
      if (template_block != VILLAGE_TEMPLATE_NONE) {
        // Skip grindstone blocks baked into templates — they should not
        // appear in village buildings.
        if ((template_block & 0x1FF) != B_grindstone) {
          // Rotate the block's direction to match the house rotation
          return rotBlockDir(template_block, rot);
        }
      }

      // Terrain integration: fill gaps below building floors and clear terrain
      // that would protrude into the structure.
      if (rel_y < 0) {
        // Below the floor — fill with natural terrain blocks so the
        // ground under buildings blends with the surrounding terrain.
        // Use grass at the surface level, dirt below, sand for desert.
        uint16_t fill_block;
        if (house_biome == W_desert) {
          fill_block = (rel_y >= -2) ? B_sand : B_sandstone;
        } else {
          fill_block = (rel_y == -1) ? B_grass_block : B_dirt;
        }
        // Only fill if this column has template blocks above that need support.
        int has_block_above = 0;
        for (int check_y = 0; check_y < (int)vt->size_y && !has_block_above; check_y++) {
          if (getVillageTemplateBlockAt(style, v.profession[i], rdx, check_y, rdz) != VILLAGE_TEMPLATE_NONE) {
            has_block_above = 1;
          }
        }
        if (has_block_above) {
          return fill_block;
        }
      } else {
        // Within or above the building footprint: clear terrain/vegetation
        // so grass, flowers, and trees cannot generate on top of structures.
        return B_air;
      }
    }

    if (villageTemplateExists(style, v.profession[i])) continue;

    uint16_t block = getVillageProfessionStructureBlockAt(rdx, rdz, rel_y, v.profession[i], house_biome, v.variant[i]);
    if (block != 0xFFFF) {
      // Rotate the block's direction for special blocks (e.g. doors)
      return rotBlockDir(block, rot);
    }
    // Procedural structures: keep the volume above the roof clear too.
    {
      int half_x = (v.profession[i] == VILLAGE_PROF_LIBRARIAN || v.profession[i] == VILLAGE_PROF_CLERIC) ? 4 : 3;
      int half_z = (v.profession[i] == VILLAGE_PROF_LIBRARIAN || v.profession[i] == VILLAGE_PROF_CLERIC) ? 4 : 3;
      int adx = rdx < 0 ? -rdx : rdx;
      int adz = rdz < 0 ? -rdz : rdz;
      if (v.profession[i] == VILLAGE_PROF_FARMER) {
        if (adx <= 5 && adz <= 5 && rel_y >= 2) return B_air;
      } else if (adx <= half_x + 1 && adz <= half_z + 1 && rel_y >= 5) {
        return B_air;
      }
    }
  }

  uint16_t path = getVillagePathBlockAt(x, y, z, height, &v);
  if (path != 0xFFFF) return path;

  return 0xFFFF;
}

uint8_t getVillageHousePositions(int x, int z, short *house_x, short *house_z, uint8_t max_houses) {

  if (house_x == NULL || house_z == NULL || max_houses == 0) return 0;

  VillageLayout v;
  if (!getVillageLayout(x, z, &v)) return 0;

  uint8_t count = 0;
  for (int i = 0; i < v.houses && count < max_houses; i++) {
    int hx = v.hx[i];
    int hz = v.hz[i];
    uint8_t house_biome = v.biome;
    if (!isVillageHouseBiome(house_biome)) continue;

    house_x[count] = (short)hx;
    house_z[count] = (short)hz;
    count++;
  }

  return count;
}

uint8_t getVillageProfession(int x, int z) {
  VillageLayout v;
  if (!getVillageLayout(x, z, &v)) return 0;
  for (int i = 0; i < v.houses; i++) {
    if (v.hx[i] == x && v.hz[i] == z) {
      return v.profession[i];
    }
  }
  return 0;
}

// Returns the profession (0-12) at a position inside a village building,
// or 0xFF if no building contains this position.
uint8_t getVillageProfessionAt(int x, int z) {
  VillageLayout v;
  if (!getVillageLayout(x, z, &v)) return 0xFF;

  for (int i = 0; i < v.houses; i++) {
    int hx = v.hx[i];
    int hz = v.hz[i];
    int dx = x - hx;
    int dz = z - hz;
    int adx = dx < 0 ? -dx : dx;
    int adz = dz < 0 ? -dz : dz;
    uint8_t prof = v.profession[i];
    uint8_t house_biome = v.biome;
    if (!isVillageHouseBiome(house_biome)) continue;

    uint8_t style = getVillageTemplateStyleForBiome(house_biome);
    const VillageTemplate *vt = &village_templates[style][prof];

    if (vt->block_count > 0) {
      // Template-based building: check rotated template footprint
      uint8_t rot = houseRotation(hx, hz, v.cx, v.cz);
      int rdx, rdz;
      rotLocal(dx, dz, rot, &rdx, &rdz);
      int lx = rdx + (int)vt->origin_x;
      int lz = rdz + (int)vt->origin_z;
      if (lx >= 0 && lx < (int)vt->size_x && lz >= 0 && lz < (int)vt->size_z) {
        return prof;
      }
    } else if (prof == VILLAGE_PROF_FARMER) {
      // Farmer is a special open structure (5x5)
      if (adx <= 5 && adz <= 5) return prof;
    } else {
      // Procedural building: use half_x/half_z + 1 for overhang
      int half_x = (prof == VILLAGE_PROF_LIBRARIAN || prof == VILLAGE_PROF_CLERIC) ? 5 : 4;
      int half_z = (prof == VILLAGE_PROF_LIBRARIAN || prof == VILLAGE_PROF_CLERIC) ? 5 : 4;
      if (adx <= half_x && adz <= half_z) return prof;
    }
  }
  return 0xFF;
}


static uint16_t getBadlandsStrataBlock (int x, int y, int z) {
  static const uint16_t strata[8] = {
    B_terracotta, B_white_terracotta, B_orange_terracotta, B_yellow_terracotta,
    B_brown_terracotta, B_red_terracotta, B_light_gray_terracotta, B_terracotta
  };
  uint32_t h = (uint32_t)div_floor(x, 8) * 374761393u +
               (uint32_t)div_floor(z, 8) * 668265263u + world_seed;
  h ^= h >> 13;
  int band = (y + (int)(h & 3u)) / 3;
  if (band < 0) band = 0;
  return strata[band & 7];
}

static TLS_STORAGE int boulder_min_x = 0, boulder_max_x = -1, boulder_min_z = 0, boulder_max_z = -1;
static TLS_STORAGE uint8_t boulder_valid = 0;
static TLS_STORAGE int boulder_cx = 0, boulder_cz = 0, boulder_radius = 0;
static TLS_STORAGE uint64_t boulder_key = 0;

static void loadBoulderCell (int cell_x, int cell_z) {
  boulder_min_x = cell_x * 64;
  boulder_max_x = boulder_min_x + 63;
  boulder_min_z = cell_z * 64;
  boulder_max_z = boulder_min_z + 63;
  uint64_t key = splitmix64(
    ((uint64_t)(uint32_t)cell_x * 0xD1B54A32D192ED03ULL) ^
    ((uint64_t)(uint32_t)cell_z * 0x94D049BB133111EBULL) ^
    ((uint64_t)(uint32_t)world_seed * 0x9E3779B97F4A7C15ULL) ^
    0x6B8C3A1D4E5F7091ULL
  );
  boulder_key = key;
  if ((key & 3ULL) != 0) {
    boulder_valid = 0;
    return;
  }
  boulder_valid = 1;
  int margin = 12;
  int range = 64 - margin * 2;
  boulder_cx = cell_x * 64 + margin + (int)((key >> 8) % (uint64_t)range);
  boulder_cz = cell_z * 64 + margin + (int)((key >> 24) % (uint64_t)range);
  boulder_radius = 2 + (int)((key >> 40) % 3ULL);
}

static uint16_t getSurfaceBoulderBlockAt (int x, int y, int z, uint8_t height) {
  if (height < 64) return 0xFFFF;
  if (x < boulder_min_x || x > boulder_max_x || z < boulder_min_z || z > boulder_max_z) {
    loadBoulderCell(div_floor(x, 64), div_floor(z, 64));
  }
  if (!boulder_valid) return 0xFFFF;
  int dx = x - boulder_cx;
  int dz = z - boulder_cz;
  int radius = boulder_radius;
  if (dx < -radius || dx > radius || dz < -radius || dz > radius) return 0xFFFF;
  int dy = y - (height + 1);
  if (dy < -2 || dy > 2) return 0xFFFF;
  if (dx * dx + dz * dz + dy * dy * 2 > radius * radius) return 0xFFFF;
  uint32_t bh = (uint32_t)(x * 73856093) ^ (uint32_t)(y * 19349663) ^
                (uint32_t)(z * 83492791) ^ (uint32_t)boulder_key;
  if ((bh & 7u) == 0) return B_mossy_cobblestone;
  if ((bh & 3u) == 0) return B_cobblestone;
  return B_stone;
}

static inline int isColdSurfaceBiome (uint8_t biome) {
  return biome == W_snowy_plains || biome == W_snowy_taiga ||
         biome == W_snowy_slopes || biome == W_grove ||
         biome == W_ice_spikes || biome == W_frozen_peaks ||
         biome == W_jagged_peaks;
}

static TLS_STORAGE int cold_min_x = 0, cold_max_x = -1, cold_min_z = 0, cold_max_z = -1;
static TLS_STORAGE uint8_t cold_valid = 0, cold_snow_top = 0;
static TLS_STORAGE int cold_cx = 0, cold_cz = 0, cold_radius = 0;
static TLS_STORAGE uint16_t cold_surface_block = B_snow_block;

static void loadColdPatchCell (int cell_x, int cell_z) {
  cold_min_x = cell_x * 48;
  cold_max_x = cold_min_x + 47;
  cold_min_z = cell_z * 48;
  cold_max_z = cold_min_z + 47;
  uint64_t key = splitmix64(
    ((uint64_t)(uint32_t)cell_x * 0x9E3779B97F4A7C15ULL) ^
    ((uint64_t)(uint32_t)cell_z * 0xBF58476D1CE4E5B9ULL) ^
    ((uint64_t)(uint32_t)world_seed * 0x94D049BB133111EBULL) ^
    0xC0FFEE5A7B1D2E3FULL
  );
  if ((key & 3ULL) != 0) {
    cold_valid = 0;
    return;
  }
  cold_valid = 1;
  int margin = 10;
  int range = 48 - margin * 2;
  cold_cx = cell_x * 48 + margin + (int)((key >> 8) % (uint64_t)range);
  cold_cz = cell_z * 48 + margin + (int)((key >> 24) % (uint64_t)range);
  cold_radius = 3 + (int)((key >> 40) % 4ULL);
  cold_snow_top = (uint8_t)((key >> 56) & 1ULL);
  int kind = (int)((key >> 48) & 3ULL);
  if (kind == 0) cold_surface_block = B_ice;
  else if (kind == 1) cold_surface_block = B_packed_ice;
  else if (kind == 2) cold_surface_block = B_blue_ice;
  else cold_surface_block = B_snow_block;
}

static uint16_t getColdPatchBlockAt (int x, int y, int z, uint8_t height) {
  if (height < 64) return 0xFFFF;
  if (x < cold_min_x || x > cold_max_x || z < cold_min_z || z > cold_max_z) {
    loadColdPatchCell(div_floor(x, 48), div_floor(z, 48));
  }
  if (!cold_valid) return 0xFFFF;
  int dx = x - cold_cx;
  int dz = z - cold_cz;
  int radius = cold_radius;
  if (dx < -radius || dx > radius || dz < -radius || dz > radius) return 0xFFFF;
  uint32_t edge = (uint32_t)(x * 374761393u + z * 668265263u) ^ world_seed;
  edge ^= edge >> 15;
  int r2 = radius * radius + (int)(edge & 7u) - 3;
  if (dx * dx + dz * dz > r2) return 0xFFFF;
  if (y == height) return cold_surface_block;
  if (y == height + 1 && cold_snow_top) return B_snow;
  return 0xFFFF;
}

static TLS_STORAGE int swamp_hole_min_x = 0, swamp_hole_max_x = -1, swamp_hole_min_z = 0, swamp_hole_max_z = -1;
static TLS_STORAGE uint8_t swamp_hole_valid = 0;
static TLS_STORAGE int swamp_hole_cx = 0, swamp_hole_cz = 0, swamp_hole_radius = 0;

static void loadSwampHoleCell (int cell_x, int cell_z) {
  swamp_hole_min_x = cell_x * 16;
  swamp_hole_max_x = swamp_hole_min_x + 15;
  swamp_hole_min_z = cell_z * 16;
  swamp_hole_max_z = swamp_hole_min_z + 15;
  uint64_t key = splitmix64(
    ((uint64_t)(uint32_t)cell_x * 0x9E3779B97F4A7C15ULL) ^
    ((uint64_t)(uint32_t)cell_z * 0xBF58476D1CE4E5B9ULL) ^
    ((uint64_t)(uint32_t)world_seed * 0x94D049BB133111EBULL) ^
    0x5A7B9C0D1E2F3A4BULL
  );
  if ((key & 1ULL) != 0) {
    swamp_hole_valid = 0;
    return;
  }
  swamp_hole_valid = 1;
  int radius = 2 + (int)((key >> 8) & 1ULL);
  int margin = radius + 1;
  int range = 16 - margin * 2;
  swamp_hole_radius = radius;
  swamp_hole_cx = cell_x * 16 + margin + (int)((key >> 16) % (uint64_t)range);
  swamp_hole_cz = cell_z * 16 + margin + (int)((key >> 32) % (uint64_t)range);
}

static int isSwampWaterHole (int x, int z) {
  if (x < swamp_hole_min_x || x > swamp_hole_max_x || z < swamp_hole_min_z || z > swamp_hole_max_z) {
    loadSwampHoleCell(div_floor(x, 16), div_floor(z, 16));
  }
  if (!swamp_hole_valid) return 0;
  int dx = x - swamp_hole_cx;
  int dz = z - swamp_hole_cz;
  return dx * dx + dz * dz <= swamp_hole_radius * swamp_hole_radius;
}

#define RAVINE_CELL 128
static TLS_STORAGE int ravine_min_x = 0, ravine_max_x = -1, ravine_min_z = 0, ravine_max_z = -1;
static TLS_STORAGE uint8_t ravine_valid = 0;
static TLS_STORAGE uint8_t ravine_dir = 0;
static TLS_STORAGE int ravine_start_x = 0, ravine_start_z = 0;
static TLS_STORAGE int ravine_length = 0, ravine_radius = 0, ravine_depth = 0;

static void loadRavineCell (int cell_x, int cell_z) {
  ravine_min_x = cell_x * RAVINE_CELL;
  ravine_max_x = ravine_min_x + RAVINE_CELL - 1;
  ravine_min_z = cell_z * RAVINE_CELL;
  ravine_max_z = ravine_min_z + RAVINE_CELL - 1;
  uint64_t key = splitmix64(
    ((uint64_t)(uint32_t)cell_x * 0x9E3779B97F4A7C15ULL) ^
    ((uint64_t)(uint32_t)cell_z * 0xBF58476D1CE4E5B9ULL) ^
    ((uint64_t)(uint32_t)world_seed * 0xD1B54A32D192ED03ULL) ^
    0x7A1B2C3D4E5F6071ULL
  );
  if ((uint32_t)(key % 6u) != 0) {
    ravine_valid = 0;
    return;
  }
  ravine_valid = 1;
  ravine_dir = (uint8_t)((key >> 8) & 1ULL);
  ravine_length = 18 + (int)((key >> 16) % 15ULL);
  ravine_radius = 1 + (int)((key >> 24) & 1ULL);
  ravine_depth = 10 + (int)((key >> 32) % 11ULL);
  int margin = 24;
  int span = RAVINE_CELL - margin * 2;
  int along_range = span - ravine_length;
  if (along_range < 1) along_range = 1;
  if (ravine_dir == 0) {
    ravine_start_x = cell_x * RAVINE_CELL + margin + (int)((key >> 40) % (uint64_t)along_range);
    ravine_start_z = cell_z * RAVINE_CELL + margin + (int)((key >> 52) % (uint64_t)span);
  } else {
    ravine_start_x = cell_x * RAVINE_CELL + margin + (int)((key >> 40) % (uint64_t)span);
    ravine_start_z = cell_z * RAVINE_CELL + margin + (int)((key >> 52) % (uint64_t)along_range);
  }
}

static inline int isInRavine (int x, int y, int z, uint8_t height) {
  if (x < ravine_min_x || x > ravine_max_x || z < ravine_min_z || z > ravine_max_z) {
    loadRavineCell(div_floor(x, RAVINE_CELL), div_floor(z, RAVINE_CELL));
  }
  if (!ravine_valid) return 0;
  int along, across;
  if (ravine_dir == 0) {
    along = x - ravine_start_x;
    across = z - ravine_start_z;
  } else {
    along = z - ravine_start_z;
    across = x - ravine_start_x;
  }
  if (across < 0) across = -across;
  if (along < 0 || along >= ravine_length) return 0;
  int end_dist = along < (ravine_length - 1 - along) ? along : (ravine_length - 1 - along);
  int radius = ravine_radius;
  if (end_dist == 0) radius = 0;
  else if (end_dist == 1 && radius > 1) radius = 1;
  if (across > radius) return 0;
  int depth = ravine_depth;
  if (end_dist < 4) depth -= (4 - end_dist) * 2;
  if (depth < 5) depth = 5;
  int bottom = height - depth;
  if (bottom < 8) bottom = 8;
  int top = height - 4;
  return y >= bottom && y <= top;
}

#define POCKET_CELL 96
static TLS_STORAGE int pocket_min_x = 0, pocket_max_x = -1, pocket_min_z = 0, pocket_max_z = -1;
static TLS_STORAGE uint8_t pocket_valid = 0;
static TLS_STORAGE int pocket_cx = 0, pocket_cy = 0, pocket_cz = 0, pocket_radius = 0;
static TLS_STORAGE uint16_t pocket_block = B_water;

static void loadPocketCell (int cell_x, int cell_z) {
  pocket_min_x = cell_x * POCKET_CELL;
  pocket_max_x = pocket_min_x + POCKET_CELL - 1;
  pocket_min_z = cell_z * POCKET_CELL;
  pocket_max_z = pocket_min_z + POCKET_CELL - 1;
  uint64_t key = splitmix64(
    ((uint64_t)(uint32_t)cell_x * 0xD1B54A32D192ED03ULL) ^
    ((uint64_t)(uint32_t)cell_z * 0x94D049BB133111EBULL) ^
    ((uint64_t)(uint32_t)world_seed * 0x9E3779B97F4A7C15ULL) ^
    0x4F3A2B1C0D9E8F7AULL
  );
  if ((key & 3ULL) != 0) {
    pocket_valid = 0;
    return;
  }
  pocket_valid = 1;
  int margin = 12;
  int range = POCKET_CELL - margin * 2;
  pocket_cx = cell_x * POCKET_CELL + margin + (int)((key >> 8) % (uint64_t)range);
  pocket_cz = cell_z * POCKET_CELL + margin + (int)((key >> 24) % (uint64_t)range);
  pocket_cy = 14 + (int)((key >> 40) % 32ULL);
  pocket_radius = 2 + (int)((key >> 48) & 3ULL);
  pocket_block = (pocket_cy <= 22 && ((key >> 56) & 1ULL)) ? B_lava : B_water;
}

static inline uint16_t getUndergroundPocketBlockAt (int x, int y, int z) {
  if (x < pocket_min_x || x > pocket_max_x || z < pocket_min_z || z > pocket_max_z) {
    loadPocketCell(div_floor(x, POCKET_CELL), div_floor(z, POCKET_CELL));
  }
  if (!pocket_valid) return 0xFFFF;
  int dx = x - pocket_cx;
  int dy = y - pocket_cy;
  int dz = z - pocket_cz;
  if (dx * dx + dy * dy + dz * dz > pocket_radius * pocket_radius) return 0xFFFF;
  return pocket_block;
}

#define TREE_CELL 4
#define TREE_CELL_CACHE_SIZE 256
#define TREE_CELL_CACHE_MASK (TREE_CELL_CACHE_SIZE - 1)

enum {
  TF_NONE = 0,
  TF_OAK,
  TF_BIRCH,
  TF_SPRUCE,
  TF_MEGA_SPRUCE,
  TF_DARK_OAK,
  TF_JUNGLE,
  TF_JUNGLE_BIG,
  TF_ACACIA,
  TF_CHERRY,
  TF_MANGROVE,
  TF_DEAD_BUSH,
  TF_CACTUS,
  TF_ICE_SPIKE,
  TF_CRIMSON_FUNGUS,
  TF_WARPED_FUNGUS,
  TF_PALE_OAK,
};

typedef struct {
  int cell_x, cell_z;
  int root_x, root_z;
  int base_y;
  uint32_t hash;
  uint8_t loaded;
  uint8_t valid;
  uint8_t kind;
  uint8_t variant;
  uint8_t trunk_h;
} FeatureCellEntry;

static TLS_STORAGE FeatureCellEntry tree_cell_cache[TREE_CELL_CACHE_SIZE];
static TLS_STORAGE FeatureCellEntry nether_fungus_cache[TREE_CELL_CACHE_SIZE];
static TLS_STORAGE FeatureCellEntry tree_grid[6][6];
static TLS_STORAGE int tree_grid_cx = 0x7FFFFFFF;
static TLS_STORAGE int tree_grid_cz = 0x7FFFFFFF;
static TLS_STORAGE int tree_grid_active = 0;

static inline uint32_t feature_coord_hash(int x, int z, uint32_t salt) {
  uint32_t h = (uint32_t)x * 374761393u + (uint32_t)z * 668265263u + (uint32_t)world_seed * 1442695041u + salt;
  h = (h ^ (h >> 13)) * 1274126177u;
  return h ^ (h >> 16);
}

static inline uint32_t feature_coord_hash3(int x, int y, int z, uint32_t salt) {
  uint32_t h = (uint32_t)x * 374761393u + (uint32_t)y * 2246822519u +
               (uint32_t)z * 668265263u + (uint32_t)world_seed * 1442695041u + salt;
  h ^= h >> 15;
  h *= 2246822519u;
  h ^= h >> 13;
  return h;
}

static uint8_t tree_biome_species(uint8_t biome, uint32_t rnd, uint8_t *kind_out) {
  uint8_t chance = 0;
  uint8_t kind = TF_NONE;
  switch (biome) {
    case W_plains:
    case W_sunflower_plains:
      chance = 16; kind = TF_OAK; break;
    case W_forest:
      chance = 140; kind = (rnd & 1) ? TF_BIRCH : TF_OAK; break;
    case W_flower_forest:
      chance = 120; kind = ((rnd & 3) == 0) ? TF_BIRCH : TF_OAK; break;
    case W_birch_forest:
      chance = 150; kind = TF_BIRCH; break;
    case W_taiga:
      chance = 130; kind = TF_SPRUCE; break;
    case W_old_growth_pine_taiga:
      chance = 112; kind = ((rnd & 3) == 0) ? TF_MEGA_SPRUCE : TF_SPRUCE; break;
    case W_snowy_taiga:
    case W_grove:
      chance = 112; kind = TF_SPRUCE; break;
    case W_snowy_slopes:
      chance = 42; kind = TF_SPRUCE; break;
    case W_windswept_forest:
      chance = 80; kind = TF_SPRUCE; break;
    case W_windswept_hills:
      chance = 10; kind = TF_SPRUCE; break;
    case W_dark_forest:
      chance = 112; kind = ((rnd & 7) == 0) ? TF_OAK : TF_DARK_OAK; break;
    case W_jungle:
      chance = 136; kind = ((rnd % 3) == 0) ? TF_JUNGLE_BIG : TF_JUNGLE; break;
    case W_bamboo_jungle:
      chance = 64; kind = ((rnd & 3) == 0) ? TF_JUNGLE_BIG : TF_JUNGLE; break;
    case W_savanna:
    case W_windswept_savanna:
      chance = 30; kind = TF_ACACIA; break;
    case W_cherry_grove:
      chance = 64; kind = TF_CHERRY; break;
    case W_swamp:
      chance = 54; kind = TF_OAK; break;
    case W_mangrove_swamp:
      chance = 70; kind = TF_MANGROVE; break;
    case W_meadow:
      chance = 8; kind = (rnd & 1) ? TF_BIRCH : TF_OAK; break;
    case W_desert:
      chance = 24; kind = ((rnd % 3) == 0) ? TF_DEAD_BUSH : TF_CACTUS; break;
    case W_badlands:
    case W_eroded_badlands:
      chance = 32; kind = ((rnd & 1) == 0) ? TF_DEAD_BUSH : TF_CACTUS; break;
    case W_ice_spikes:
      chance = 110; kind = TF_ICE_SPIKE; break;
    default:
      chance = 0; kind = TF_NONE; break;
  }
  *kind_out = kind;
  return chance;
}

static void load_tree_cell(FeatureCellEntry *e, int cell_x, int cell_z) {
  e->valid = 0;
  uint64_t hh = splitmix64(
    ((uint64_t)(uint32_t)cell_x * 0x9E3779B97F4A7C15ULL) ^
    ((uint64_t)(uint32_t)cell_z * 0xBF58476D1CE4E5B9ULL) ^
    ((uint64_t)(uint32_t)world_seed * 0x94D049BB133111EBULL) ^
    0x51A7F3C9D2B4E681ULL);
  int ox = (int)(hh & 3ULL);
  int oz = (int)((hh >> 2) & 3ULL);
  uint32_t rnd = (uint32_t)(hh >> 32);
  e->root_x = cell_x * TREE_CELL + ox;
  e->root_z = cell_z * TREE_CELL + oz;
  e->hash = rnd;
  uint8_t biome = getChunkBiome((short)div_floor(e->root_x, 16), (short)div_floor(e->root_z, 16));
  uint8_t kind = TF_NONE;
  uint8_t chance = tree_biome_species(biome, rnd, &kind);
  if (chance == 0 || kind == TF_NONE) return;
  if (((rnd >> 8) & 0xFF) >= chance) return;
  int multi = (kind == TF_DARK_OAK || kind == TF_JUNGLE_BIG || kind == TF_MEGA_SPRUCE);
  int h00 = getHeightAt(e->root_x, e->root_z);
  int h10 = h00, h01 = h00, h11 = h00;
  if (multi) {
    h10 = getHeightAt(e->root_x + 1, e->root_z);
    h01 = getHeightAt(e->root_x, e->root_z + 1);
    h11 = getHeightAt(e->root_x + 1, e->root_z + 1);
  }
  int min_h = h00;
  if (h10 < min_h) min_h = h10;
  if (h01 < min_h) min_h = h01;
  if (h11 < min_h) min_h = h11;
  int max_h = h00;
  if (h10 > max_h) max_h = h10;
  if (h01 > max_h) max_h = h01;
  if (h11 > max_h) max_h = h11;
  if (min_h < 63) return;
  if ((biome == W_swamp || biome == W_mangrove_swamp) && max_h == 64 && isSwampWaterHole(e->root_x, e->root_z)) return;
  if (getSurfaceBoulderBlockAt(e->root_x, max_h + 1, e->root_z, (uint8_t)max_h) != 0xFFFF) return;
  if (isColdSurfaceBiome(biome) && getColdPatchBlockAt(e->root_x, max_h, e->root_z, (uint8_t)max_h) != 0xFFFF) return;
  int max_allowed = 140;
  if (kind == TF_CACTUS || kind == TF_DEAD_BUSH || kind == TF_ICE_SPIKE) max_allowed = 200;
  if (max_h > max_allowed) return;
  if (multi && (max_h - min_h) > 2) return;
  e->base_y = max_h + 1;
  e->kind = kind;
  e->variant = (uint8_t)((rnd >> 16) & 0xFF);
  e->valid = 1;
  uint8_t v = e->variant;
  switch (kind) {
    case TF_OAK: e->trunk_h = 4 + (v % 3); break;
    case TF_BIRCH: e->trunk_h = 5 + (v % 3); break;
    case TF_SPRUCE: e->trunk_h = 6 + (v % 5); break;
    case TF_MEGA_SPRUCE: e->trunk_h = 9 + (v % 5); break;
    case TF_DARK_OAK: e->trunk_h = 6 + (v % 3); break;
    case TF_JUNGLE: e->trunk_h = 7 + (v % 4); break;
    case TF_JUNGLE_BIG: e->trunk_h = 10 + (v % 5); break;
    case TF_CHERRY: e->trunk_h = 4 + (v % 3); break;
    case TF_MANGROVE: e->trunk_h = 5 + (v % 4); break;
    case TF_CACTUS: e->trunk_h = 1 + (v % 3); break;
    case TF_ICE_SPIKE: e->trunk_h = 8 + (v % 6); break;
    case TF_DEAD_BUSH: e->trunk_h = 1; break;
    default: e->trunk_h = 4; break;
  }
}

#define TREE_CACHE_WAYS 4
#define TREE_CACHE_SETS (TREE_CELL_CACHE_SIZE / TREE_CACHE_WAYS)
static TLS_STORAGE uint8_t tree_cache_rr = 0;

static FeatureCellEntry *get_tree_cell(int cell_x, int cell_z) {
  uint32_t h = (uint32_t)cell_x * 73856093u ^ (uint32_t)cell_z * 19349663u;
  uint32_t set = (h ^ (h >> 16)) & (TREE_CACHE_SETS - 1);
  int base = (int)set * TREE_CACHE_WAYS;
  FeatureCellEntry *e = NULL;
  for (int w = 0; w < TREE_CACHE_WAYS; w++) {
    FeatureCellEntry *cand = &tree_cell_cache[base + w];
    if (cand->loaded && cand->cell_x == cell_x && cand->cell_z == cell_z) return cand;
    if (!cand->loaded && e == NULL) e = cand;
  }
  if (e == NULL) e = &tree_cell_cache[base + (tree_cache_rr++ & (TREE_CACHE_WAYS - 1))];
  e->cell_x = cell_x;
  e->cell_z = cell_z;
  e->loaded = 1;
  load_tree_cell(e, cell_x, cell_z);
  return e;
}

static inline int feature_abs(int v) { return v < 0 ? -v : v; }

static inline int box_trimmed(int dx, int dz, int mn, int mx) {
  if (dx < mn || dx > mx || dz < mn || dz > mx) return 0;
  if ((dx == mn || dx == mx) && (dz == mn || dz == mx)) return 0;
  return 1;
}

static inline int foot_dist(int d) {
  if (d < 0) return -d;
  if (d > 1) return d - 1;
  return 0;
}

static uint16_t tree_cell_block_at(const FeatureCellEntry *e, int x, int y, int z, uint8_t *is_log) {
  int dx = x - e->root_x;
  int dz = z - e->root_z;
  int dy = y - e->base_y;
  *is_log = 0;
  if (dx < -4 || dx > 4 || dz < -4 || dz > 4 || dy < 0) return 0xFFFF;
  int adx = feature_abs(dx);
  int adz = feature_abs(dz);
  int T = (int)e->trunk_h - 1;
  switch (e->kind) {
    case TF_OAK:
    case TF_BIRCH:
    case TF_PALE_OAK: {
      uint16_t log = (e->kind == TF_OAK) ? B_oak_log : (e->kind == TF_BIRCH ? B_birch_log : B_pale_oak_log);
      uint16_t leaves = (e->kind == TF_OAK) ? B_oak_leaves : (e->kind == TF_BIRCH ? B_birch_leaves : B_pale_oak_leaves);
      if (dx == 0 && dz == 0 && dy <= T) { *is_log = 1; return log; }
      if ((dy == T - 2 || dy == T - 1) && box_trimmed(dx, dz, -2, 2)) return leaves;
      if (dy == T && adx <= 1 && adz <= 1) return leaves;
      if (dy == T + 1 && adx + adz <= 1) return leaves;
      return 0xFFFF;
    }
    case TF_MANGROVE: {
      if (dx == 0 && dz == 0 && dy <= T) { *is_log = 1; return B_mangrove_log; }
      if (dy == T - 2 && box_trimmed(dx, dz, -2, 2)) return B_mangrove_leaves;
      if ((dy == T - 1 || dy == T) && adx <= 3 && adz <= 3 && adx + adz <= 4) return B_mangrove_leaves;
      if (dy == T + 1 && box_trimmed(dx, dz, -2, 2)) return B_mangrove_leaves;
      if (dy == T + 2 && adx + adz <= 1) return B_mangrove_leaves;
      return 0xFFFF;
    }
    case TF_SPRUCE: {
      if (dx == 0 && dz == 0 && dy <= T) { *is_log = 1; return B_spruce_log; }
      if (dy >= 2 && dy <= T + 1) {
        int r = ((T + 1) - dy) / 2 + 1;
        if (r > 3) r = 3;
        if (adx + adz <= r) return B_spruce_leaves;
      }
      return 0xFFFF;
    }
    case TF_MEGA_SPRUCE: {
      if (dx >= 0 && dx <= 1 && dz >= 0 && dz <= 1 && dy <= T) { *is_log = 1; return B_spruce_log; }
      if (dy >= 2 && dy <= T + 1) {
        int r = ((T + 1) - dy) / 2 + 1;
        if (r > 3) r = 3;
        if (foot_dist(dx) + foot_dist(dz) <= r) return B_spruce_leaves;
      }
      return 0xFFFF;
    }
    case TF_DARK_OAK: {
      if (dx >= 0 && dx <= 1 && dz >= 0 && dz <= 1 && dy <= T) { *is_log = 1; return B_dark_oak_log; }
      if (dy == T - 2 && box_trimmed(dx, dz, -1, 2)) return B_dark_oak_leaves;
      if ((dy == T - 1 || dy == T) && box_trimmed(dx, dz, -2, 3)) return B_dark_oak_leaves;
      if (dy == T + 1 && box_trimmed(dx, dz, -1, 2)) return B_dark_oak_leaves;
      if (dy == T + 2 && dx >= 0 && dx <= 1 && dz >= 0 && dz <= 1) return B_dark_oak_leaves;
      return 0xFFFF;
    }
    case TF_JUNGLE: {
      if (dx == 0 && dz == 0 && dy <= T) { *is_log = 1; return B_jungle_log; }
      if (dy == T - 3 && box_trimmed(dx, dz, -2, 2)) return B_jungle_leaves;
      if ((dy == T - 2 || dy == T - 1) && adx <= 3 && adz <= 3 && adx + adz <= 5) return B_jungle_leaves;
      if (dy == T && box_trimmed(dx, dz, -2, 2)) return B_jungle_leaves;
      if (dy == T + 1 && adx + adz <= 1) return B_jungle_leaves;
      if (dy == T + 2 && adx + adz <= 1) return B_jungle_leaves;
      return 0xFFFF;
    }
    case TF_JUNGLE_BIG: {
      if (dx >= 0 && dx <= 1 && dz >= 0 && dz <= 1 && dy <= T) { *is_log = 1; return B_jungle_log; }
      if (dy == T - 4 && box_trimmed(dx, dz, -1, 2)) return B_jungle_leaves;
      if (dy == T - 3 && box_trimmed(dx, dz, -2, 3)) return B_jungle_leaves;
      if ((dy == T - 2 || dy == T - 1) && dx >= -3 && dx <= 4 && dz >= -3 && dz <= 4 && foot_dist(dx) + foot_dist(dz) <= 4) return B_jungle_leaves;
      if (dy == T && box_trimmed(dx, dz, -2, 3)) return B_jungle_leaves;
      if (dy == T + 1 && box_trimmed(dx, dz, -1, 2)) return B_jungle_leaves;
      if (dy == T + 2 && dx >= 0 && dx <= 1 && dz >= 0 && dz <= 1) return B_jungle_leaves;
      return 0xFFFF;
    }
    case TF_ACACIA: {
      int axis = e->variant & 1;
      int sign = (e->variant & 2) ? -1 : 1;
      int ex = (axis == 0) ? sign * 2 : 0;
      int ez = (axis == 1) ? sign * 2 : 0;
      if (dx == 0 && dz == 0 && dy <= 2) { *is_log = 1; return B_acacia_log; }
      if (axis == 0 && dz == 0 && ((dx == sign && dy == 3) || (dx == sign * 2 && dy == 4))) {
        *is_log = 1; return B_acacia_log;
      }
      if (axis == 1 && dx == 0 && ((dz == sign && dy == 3) || (dz == sign * 2 && dy == 4))) {
        *is_log = 1; return B_acacia_log;
      }
      int rx = dx - ex;
      int rz = dz - ez;
      int arx = feature_abs(rx);
      int arz = feature_abs(rz);
      if (dy == 3 && arx + arz <= 1) return B_acacia_leaves;
      if ((dy == 4 || dy == 5) && box_trimmed(rx, rz, -2, 2)) return B_acacia_leaves;
      if (dy == 6 && arx + arz <= 1) return B_acacia_leaves;
      return 0xFFFF;
    }
    case TF_CHERRY: {
      if (dx == 0 && dz == 0 && dy <= T) { *is_log = 1; return B_cherry_log; }
      if (dy == T - 2 && box_trimmed(dx, dz, -2, 2)) return B_cherry_leaves;
      if ((dy == T - 1 || dy == T) && adx <= 3 && adz <= 3 && adx + adz <= 5) return B_cherry_leaves;
      if (dy == T + 1 && box_trimmed(dx, dz, -2, 2)) return B_cherry_leaves;
      if (dy == T + 2 && adx + adz <= 1) return B_cherry_leaves;
      return 0xFFFF;
    }
    case TF_DEAD_BUSH: {
      if (dx == 0 && dz == 0 && dy == 0) return B_dead_bush;
      return 0xFFFF;
    }
    case TF_CACTUS: {
      if (dx == 0 && dz == 0 && dy < (int)e->trunk_h) return B_cactus;
      return 0xFFFF;
    }
    case TF_ICE_SPIKE: {
      int h = (int)e->trunk_h;
      if (dy >= h) return 0xFFFF;
      int8_t r = 1 + (h - 1 - dy) / 4;
      if (r > 3) r = 3;
      if (adx + adz <= r) return (dy < h / 2) ? B_packed_ice : B_ice;
      return 0xFFFF;
    }
    case TF_CRIMSON_FUNGUS:
    case TF_WARPED_FUNGUS: {
      uint16_t stem = (e->kind == TF_CRIMSON_FUNGUS) ? B_crimson_stem : B_warped_stem;
      uint16_t wart = (e->kind == TF_CRIMSON_FUNGUS) ? B_nether_wart_block : B_warped_wart_block;
      if (dx == 0 && dz == 0 && dy <= T) { *is_log = 1; return stem; }
      int cap = 0;
      if (dy == T - 2 && box_trimmed(dx, dz, -2, 2)) cap = 1;
      else if ((dy == T - 1 || dy == T) && adx <= 3 && adz <= 3 && adx + adz <= 5) cap = 1;
      else if (dy == T + 1 && box_trimmed(dx, dz, -2, 2)) cap = 1;
      else if (dy == T + 2 && adx + adz <= 1) cap = 1;
      if (cap) {
        uint32_t ch = feature_coord_hash3(x, y, z, 0x5A17u);
        return ((ch & 31u) == 0) ? B_shroomlight : wart;
      }
      return 0xFFFF;
    }
    default: return 0xFFFF;
  }
}

static int sapling_can_replace(uint16_t target) {
  if (target == B_air || isReplaceableBlock(target) || isLeafBlock(target) || isSaplingBlock(target)) return 1;
  if (!isPassableBlock(target)) return 0;
  if (target >= B_water && target < B_water + 8) return 0;
  if (target >= B_lava && target < B_lava + 4) return 0;
  if (target == B_ladder || target == B_campfire || target == B_seagrass ||
      target == B_torch || target == B_wall_torch) return 0;
  return 1;
}

void placeSaplingTreeBlocks(short x, uint8_t y, short z, uint16_t sapling_block) {
  FeatureCellEntry e;
  memset(&e, 0, sizeof(e));
  uint8_t kind = TF_OAK;
  switch (sapling_block) {
    case B_spruce_sapling: kind = TF_SPRUCE; break;
    case B_birch_sapling: kind = TF_BIRCH; break;
    case B_jungle_sapling: kind = TF_JUNGLE; break;
    case B_acacia_sapling: kind = TF_ACACIA; break;
    case B_cherry_sapling: kind = TF_CHERRY; break;
    case B_dark_oak_sapling: kind = TF_DARK_OAK; break;
    case B_pale_oak_sapling: kind = TF_PALE_OAK; break;
    case B_mangrove_propagule: kind = TF_MANGROVE; break;
    default: kind = TF_OAK; break;
  }
  static TLS_STORAGE uint32_t sapling_rng = 0x12345678u;
  sapling_rng = (sapling_rng ^ ((uint32_t)(uint16_t)x * 0x9E3779B9u) ^
                 ((uint32_t)(uint16_t)z * 0x85EBCA6Bu) ^
                 ((uint32_t)y << 8) ^ (uint32_t)world_seed) * 1664525u + 1013904223u;
  uint8_t v = (uint8_t)(sapling_rng >> 16);
  e.root_x = x;
  e.root_z = z;
  e.base_y = y;
  e.kind = kind;
  e.variant = v;
  e.valid = 1;
  switch (kind) {
    case TF_OAK: case TF_PALE_OAK: e.trunk_h = 4 + (v % 3); break;
    case TF_BIRCH: e.trunk_h = 5 + (v % 3); break;
    case TF_SPRUCE: e.trunk_h = 6 + (v % 5); break;
    case TF_DARK_OAK: e.trunk_h = 6 + (v % 3); break;
    case TF_JUNGLE: e.trunk_h = 7 + (v % 4); break;
    case TF_CHERRY: e.trunk_h = 4 + (v % 3); break;
    case TF_MANGROVE: e.trunk_h = 5 + (v % 4); break;
    default: e.trunk_h = 4; break;
  }
  int foot = (kind == TF_DARK_OAK) ? 2 : 1;
  for (int fx = 0; fx < foot; fx++) {
    for (int fz = 0; fz < foot; fz++) {
      for (int i = 0; i < (int)e.trunk_h; i++) {
        if (!sapling_can_replace(getBlockAt(x + fx, (int)y + i, z + fz))) return;
      }
    }
  }
  for (int dy = 0; dy <= 18; dy++) {
    for (int dz = -4; dz <= 4; dz++) {
      for (int dx = -4; dx <= 4; dx++) {
        uint8_t is_log = 0;
        uint16_t b = tree_cell_block_at(&e, (int)x + dx, (int)y + dy, (int)z + dz, &is_log);
        if (b == 0xFFFF) continue;
        short nx = (short)((int)x + dx);
        int ny = (int)y + dy;
        short nz = (short)((int)z + dz);
        if (ny < 0 || ny > 319) continue;
        if (sapling_can_replace(getBlockAt(nx, (int16_t)ny, nz))) {
          makeBlockChange(nx, (int16_t)ny, nz, b, DIMENSION_OVERWORLD);
        }
      }
    }
  }
}

static void ensure_tree_grid_for_chunk(int chunk_cx, int chunk_cz) {
  if (tree_grid_cx == chunk_cx && tree_grid_cz == chunk_cz) return;
  int base_cell_x = chunk_cx * (16 / TREE_CELL);
  int base_cell_z = chunk_cz * (16 / TREE_CELL);
  for (int gz = 0; gz < 6; gz++) {
    for (int gx = 0; gx < 6; gx++) {
      FeatureCellEntry *src = get_tree_cell(base_cell_x - 1 + gx, base_cell_z - 1 + gz);
      tree_grid[gz][gx] = *src;
    }
  }
  tree_grid_cx = chunk_cx;
  tree_grid_cz = chunk_cz;
}

static uint16_t get_tree_feature_block_at(int x, int y, int z) {
  int cell_x = div_floor(x, TREE_CELL);
  int cell_z = div_floor(z, TREE_CELL);
  uint16_t leaf_block = 0xFFFF;
  if (tree_grid_active) {
    int base_cell_x = tree_grid_cx * (16 / TREE_CELL);
    int base_cell_z = tree_grid_cz * (16 / TREE_CELL);
    int gx0 = cell_x - base_cell_x + 1;
    int gz0 = cell_z - base_cell_z + 1;
    for (int dz = -1; dz <= 1; dz++) {
      int gz = gz0 + dz;
      if (gz < 0 || gz >= 6) continue;
      for (int dx = -1; dx <= 1; dx++) {
        int gx = gx0 + dx;
        if (gx < 0 || gx >= 6) continue;
        const FeatureCellEntry *e = &tree_grid[gz][gx];
        if (!e->valid) continue;
        if (x < e->root_x - 4 || x > e->root_x + 4 || z < e->root_z - 4 || z > e->root_z + 4) continue;
        if (y < e->base_y || y > e->base_y + (int)e->trunk_h + 2) continue;
        uint8_t is_log = 0;
        uint16_t b = tree_cell_block_at(e, x, y, z, &is_log);
        if (b == 0xFFFF) continue;
        if (is_log) return b;
        if (leaf_block == 0xFFFF) leaf_block = b;
      }
    }
    return leaf_block;
  }
  for (int dz = -1; dz <= 1; dz++) {
    for (int dx = -1; dx <= 1; dx++) {
      FeatureCellEntry *e = get_tree_cell(cell_x + dx, cell_z + dz);
      if (!e->valid) continue;
      if (x < e->root_x - 4 || x > e->root_x + 4 || z < e->root_z - 4 || z > e->root_z + 4) continue;
      if (y < e->base_y || y > e->base_y + (int)e->trunk_h + 2) continue;
      uint8_t is_log = 0;
      uint16_t b = tree_cell_block_at(e, x, y, z, &is_log);
      if (b == 0xFFFF) continue;
      if (is_log) return b;
      if (leaf_block == 0xFFFF) leaf_block = b;
    }
  }
  return leaf_block;
}

static void load_nether_fungus_cell(FeatureCellEntry *e, int cell_x, int cell_z) {
  e->valid = 0;
  uint64_t hh = splitmix64(
    ((uint64_t)(uint32_t)cell_x * 0x9E3779B97F4A7C15ULL) ^
    ((uint64_t)(uint32_t)cell_z * 0xBF58476D1CE4E5B9ULL) ^
    ((uint64_t)(uint32_t)world_seed * 0x94D049BB133111EBULL) ^
    0x71C3E5A9B2D4F607ULL);
  int ox = (int)(hh & 3ULL);
  int oz = (int)((hh >> 2) & 3ULL);
  uint32_t rnd = (uint32_t)(hh >> 32);
  e->root_x = cell_x * TREE_CELL + ox;
  e->root_z = cell_z * TREE_CELL + oz;
  e->hash = rnd;
  uint8_t biome = getChunkNetherBiome((short)div_floor(e->root_x, 16), (short)div_floor(e->root_z, 16));
  if (biome != W_crimson_forest && biome != W_warped_forest) return;
  if (((rnd >> 8) & 0xFF) >= 72) return;
  double fn = octave_sample(&surface_noise, (double)e->root_x * 0.015, 0, (double)e->root_z * 0.015);
  int floor_h = 60 + (int)(fn * 35.0);
  if (floor_h < 15) floor_h = 15;
  if (floor_h < 32 || floor_h > 120) return;
  double pool_n = octave_sample(&detail_noise, (double)e->root_x * 0.01, 0, (double)e->root_z * 0.01);
  if (pool_n > 0.5 && floor_h > 90) return;
  e->base_y = floor_h + 1;
  e->kind = (biome == W_crimson_forest) ? TF_CRIMSON_FUNGUS : TF_WARPED_FUNGUS;
  e->variant = (uint8_t)((rnd >> 16) & 0xFF);
  e->trunk_h = 5 + (e->variant % 4);
  e->valid = 1;
}

static TLS_STORAGE uint8_t fungus_cache_rr = 0;

static FeatureCellEntry *get_nether_fungus_cell(int cell_x, int cell_z) {
  uint32_t h = (uint32_t)cell_x * 73856093u ^ (uint32_t)cell_z * 19349663u;
  uint32_t set = (h ^ (h >> 16)) & (TREE_CACHE_SETS - 1);
  int base = (int)set * TREE_CACHE_WAYS;
  FeatureCellEntry *e = NULL;
  for (int w = 0; w < TREE_CACHE_WAYS; w++) {
    FeatureCellEntry *cand = &nether_fungus_cache[base + w];
    if (cand->loaded && cand->cell_x == cell_x && cand->cell_z == cell_z) return cand;
    if (!cand->loaded && e == NULL) e = cand;
  }
  if (e == NULL) e = &nether_fungus_cache[base + (fungus_cache_rr++ & (TREE_CACHE_WAYS - 1))];
  e->cell_x = cell_x;
  e->cell_z = cell_z;
  e->loaded = 1;
  load_nether_fungus_cell(e, cell_x, cell_z);
  return e;
}

static uint16_t get_nether_fungus_block_at(int x, int y, int z, int floor_h) {
  if (y < floor_h - 16 || y > floor_h + 26) return 0xFFFF;
  int cell_x = div_floor(x, TREE_CELL);
  int cell_z = div_floor(z, TREE_CELL);
  uint16_t cap_block = 0xFFFF;
  for (int dz = -1; dz <= 1; dz++) {
    for (int dx = -1; dx <= 1; dx++) {
      FeatureCellEntry *e = get_nether_fungus_cell(cell_x + dx, cell_z + dz);
      if (!e->valid) continue;
      if (x < e->root_x - 4 || x > e->root_x + 4 || z < e->root_z - 4 || z > e->root_z + 4) continue;
      if (y < e->base_y || y > e->base_y + (int)e->trunk_h + 2) continue;
      uint8_t is_log = 0;
      uint16_t b = tree_cell_block_at(e, x, y, z, &is_log);
      if (b == 0xFFFF) continue;
      if (is_log) return b;
      if (cap_block == 0xFFFF) cap_block = b;
    }
  }
  return cap_block;
}

static uint16_t pick_flower(uint32_t idx, uint8_t count) {
  static const uint16_t flowers[13] = {
    B_dandelion, B_poppy, B_blue_orchid, B_allium, B_azure_bluet,
    B_red_tulip, B_orange_tulip, B_white_tulip, B_pink_tulip, B_oxeye_daisy,
    B_cornflower, B_lily_of_the_valley, B_torchflower
  };
  if (count == 0 || count > 13) count = 13;
  return flowers[idx % count];
}

static uint16_t get_surface_block_for_biome(int x, int z, uint8_t height, uint8_t biome) {
  switch (biome) {
    case W_desert:
      return B_sand;
    case W_badlands:
    case W_eroded_badlands:
      return B_red_sand;
    case W_swamp:
    case W_mangrove_swamp:
      if (height == 64 && isSwampWaterHole(x, z)) return B_water;
      return B_mud;
    case W_ice_spikes:
      return B_snow_block;
    case W_snowy_slopes:
      return B_snow_block;
    case W_frozen_peaks:
    case W_jagged_peaks:
      return B_snow_block;
    case W_stony_peaks:
      return B_stone;
    default:
      return B_grass_block;
  }
}

static uint16_t get_underwater_floor_block(int x, int y, int z, int height, uint8_t biome) {
  if (biome == W_desert) return B_sand;
  if (biome == W_badlands || biome == W_eroded_badlands) {
    if (y == height) return B_red_sand;
    return getBadlandsStrataBlock(x, y, z);
  }
  if (biome == W_swamp || biome == W_mangrove_swamp) {
    return (y == height) ? B_mud : B_dirt;
  }
  uint32_t h = feature_coord_hash3(x, y, z, 0x51F3u);
  int r = (int)(h & 0xFFu);
  if (y == height) {
    return (r < 200) ? B_sand : B_gravel;
  }
  if (y == height - 1) {
    if (r < 100) return B_sand;
    if (r < 180) return B_gravel;
    return B_dirt;
  }
  if (r < 50) return B_sand;
  if (r < 150) return B_gravel;
  return B_dirt;
}
static uint16_t get_ground_cover_block_at(int x, int z, uint8_t height, uint8_t biome) {
  uint32_t h = feature_coord_hash(x, z, 0x2C9E7u);
  uint8_t r = (uint8_t)(h & 0xFFu);
  uint32_t fl = h >> 8;
  if (isColdSurfaceBiome(biome)) {
    if (biome == W_snowy_taiga) {
      if (r < 38) return B_fern;
      if (r < 58) return B_short_grass;
      return B_snow;
    }
    if (biome == W_grove) {
      if (r < 20) return B_fern;
      if (r < 32) return B_short_grass;
      return B_snow;
    }
    if (biome == W_snowy_plains) {
      if (r < 18) return B_short_grass;
      if (r < 26) return B_fern;
      return B_snow;
    }
    if (biome == W_snowy_slopes || biome == W_ice_spikes) return B_snow;
    return B_snow;
  }
  switch (biome) {
    case W_plains:
      if (r < 38) return B_short_grass;
      if (r >= 230 && r < 238) return pick_flower(fl, 8);
      return 0xFFFF;
    case W_sunflower_plains:
      if (r < 70) return B_short_grass;
      if (r >= 200 && r < 220) return B_dandelion;
      if (r >= 220 && r < 230) return B_oxeye_daisy;
      return 0xFFFF;
    case W_forest:
      if (r < 51) return B_short_grass;
      if (r < 64) return B_fern;
      if (r >= 220 && r < 230) return pick_flower(fl, 10);
      return 0xFFFF;
    case W_flower_forest:
      if (r < 45) return B_short_grass;
      if (r < 200) return pick_flower(fl, 13);
      return 0xFFFF;
    case W_birch_forest:
      if (r < 38) return B_short_grass;
      if (r < 52) return B_fern;
      if (r >= 224 && r < 234) return pick_flower(fl, 5);
      return 0xFFFF;
    case W_dark_forest:
      if (r < 38) return B_short_grass;
      if (r < 52) return B_fern;
      if (r >= 224 && r < 234) return pick_flower(fl, 8);
      return 0xFFFF;
    case W_taiga:
    case W_old_growth_pine_taiga:
      if (r < 64) return B_fern;
      if (r < 90) return B_short_grass;
      if (r >= 240 && r < 245) return B_bush;
      if (r >= 230 && r < 236) return pick_flower(fl, 4);
      return 0xFFFF;
    case W_jungle:
    case W_bamboo_jungle:
      if (r < 77) return B_fern;
      if (r < 102) return B_short_grass;
      if (r >= 102 && r < 114) return pick_flower(fl, 4);
      if (r >= 240 && r < 245) return B_bush;
      return 0xFFFF;
    case W_savanna:
    case W_windswept_savanna:
      if (r < 51) return B_tall_dry_grass;
      if (r < 71) return B_short_dry_grass;
      if (r >= 250 && r < 253) return B_dandelion;
      return 0xFFFF;
    case W_swamp:
    case W_mangrove_swamp:
      if (height == 64 && isSwampWaterHole(x, z)) return 0xFFFF;
      if (r < 30) return B_short_grass;
      if (r < 55) return B_fern;
      if (r >= 230 && r < 236) return B_blue_orchid;
      if (r >= 236 && r < 242) return B_bush;
      return 0xFFFF;
    case W_meadow:
      if (r < 77) return B_short_grass;
      if (r < 115) return B_dandelion;
      if (r < 141) return pick_flower(fl, 13);
      if (r < 154) return B_cornflower;
      if (r < 190) return pick_flower(fl, 13);
      return 0xFFFF;
    case W_cherry_grove:
      if (r < 38) return B_short_grass;
      if (r < 49) return B_fern;
      if (r >= 230 && r < 240) return pick_flower(fl, 5);
      return 0xFFFF;
    case W_windswept_forest:
      if (r < 30) return B_short_grass;
      if (r < 45) return B_fern;
      return 0xFFFF;
    case W_windswept_hills:
      if (r < 25) return B_short_grass;
      if (r < 40) return B_fern;
      return 0xFFFF;
    default:
      return 0xFFFF;
  }
}

uint16_t getTerrainAtFromCache (int x, int y, int z, ChunkAnchor anchor, uint8_t height) {
  if (y >= 55 && y <= 140) {
    uint16_t vb = getVillageBlockAt(x, y, z, height);
    if (vb != 0xFFFF) return vb;
  }

  if (y >= 16 && y <= 48) {
    uint16_t stronghold_block = getStrongholdBlockAt(x, y, z);
    if (stronghold_block != STRONGHOLD_NONE) return stronghold_block;
  }

  if (y >= 8 && y <= 58) {
    uint16_t dungeon_block = getDungeonBlockAt(x, y, z);
    if (dungeon_block != DUNGEON_NONE) return dungeon_block;
  }

  if (y >= 64 && y > (int)height && y <= (int)height + 32) {
    uint16_t feat = get_tree_feature_block_at(x, y, z);
    if (feat != 0xFFFF) return feat;
  }

  if (height >= 64 && y >= (int)height - 1 && y <= (int)height + 3) {
    uint16_t boulder = getSurfaceBoulderBlockAt(x, y, z, height);
    if (boulder != 0xFFFF) return boulder;
    if (isColdSurfaceBiome(anchor.biome)) {
      uint16_t patch = getColdPatchBlockAt(x, y, z, height);
      if (patch != 0xFFFF) return patch;
    }
  }

  if (height >= 63) {
    if (y == (int)height) {
      return get_surface_block_for_biome(x, z, height, anchor.biome);
    }
    if (y == (int)height + 1) {
      uint16_t cover = get_ground_cover_block_at(x, z, height, anchor.biome);
      if (cover != 0xFFFF) return cover;
      return B_air;
    }
    if (y > (int)height) return B_air;
  } else {
    if (y > 63) {
      if (y == 64 && (anchor.biome == W_swamp || anchor.biome == W_mangrove_swamp)) {
        uint32_t lh = feature_coord_hash(x, z, 0x7A1Du);
        if ((lh & 1023u) < 14u) return B_lily_pad;
      }
      return B_air;
    }
    if (y > (int)height) {
      if (y == 63 && anchor.biome == W_snowy_plains) return B_ice;
      if (y == (int)height + 1 && ((feature_coord_hash(x, z, 0x3B7Cu) & 255u) < 40u)) return B_seagrass;
      return B_water;
    }
    if (y > (int)height - 3) {
      return get_underwater_floor_block(x, y, z, height, anchor.biome);
    }
  }

  // Starting at 4 blocks below terrain level, generate minerals and caves
  if (y <= height - 4) {
    // Deep bedrock layer - now a 5-block thick floor at the bottom of the world
    if (y >= 0 && y < 5) return B_bedrock;

    // Check for caves using surface-like noise for natural shapes
    if (isCaveSimple(x, y, z, height, anchor.biome)) {
      // Fill caves with lava below the lava level (Y=7)
      if (y <= 7) return B_lava;
      return B_air;
    }

    // Lightweight ravine carving aligned to 128-block cells
    if (y >= 8 && isInRavine(x, y, z, height)) {
      return B_air;
    }

    // Generate ore clumps using 3D noise for clustered veins
    uint16_t ore = getOreAt(x, y, z, anchor.biome);
    if (ore != 0) return ore;

    // Check for mineshaft blocks (y range: 16-63)
    if (y >= 16 && y < 64) {
      uint16_t ms_block = getMineshaftBlockAt(x, y, z);
      if (ms_block != 0xFFFF) return ms_block;
    }

    // Small underground water/lava pockets
    if (y >= 8 && y <= 52) {
      uint16_t pocket = getUndergroundPocketBlockAt(x, y, z);
      if (pocket != 0xFFFF) return pocket;
    }

    if ((anchor.biome == W_badlands || anchor.biome == W_eroded_badlands) && y >= height - 32) {
      return getBadlandsStrataBlock(x, y, z);
    }

    // For everything else, fall back to stone
    return B_stone;
  }
  // Handle the space between stone and surface
  if (y <= height) {
    if (anchor.biome == W_desert) return B_sandstone;
    if (anchor.biome == W_swamp || anchor.biome == W_mangrove_swamp) return B_mud;
    if (anchor.biome == W_badlands || anchor.biome == W_eroded_badlands) {
      return y == height ? B_red_sand : getBadlandsStrataBlock(x, y, z);
    }
    return B_dirt;
  }
  // Global lava level (like sea level) - fills caves and deep air pockets
  if (y <= 7) {
    // Occasional magma blocks at the bedrock floor
    if (y == 5 && ((x ^ z) & 3) == 0) return B_magma_block;
    return B_lava;
  }

  // For everything else, fall back to air
  return B_air;
}

uint16_t getTerrainAt (int x, int y, int z, ChunkAnchor anchor) {
  if (y > 320) return B_air;
  uint8_t height = getHeightAt(x, z);
  return getTerrainAtFromCache(x, y, z, anchor, height);
}

// ============================================================
// Ruined Portal
// ============================================================
// Broken obsidian portal frame on the ground with blackstone rubble.
static uint16_t getRuinedPortalBlockAt(int x, int y, int z) {
    double fn = octave_sample(&surface_noise, (double)x * 0.015, 0, (double)z * 0.015);
    int floor_h = 60 + (int)(fn * 35.0);
    if (floor_h < 15) floor_h = 15;
    int dy = y - floor_h;
    if (dy < 0 || dy > 4) return 0xFFFF;
    if (y <= 63) return 0xFFFF; // don't place in lava sea

    int px = div_floor(x, 40);
    int pz = div_floor(z, 40);
    uint64_t key = splitmix64(((uint64_t)(uint32_t)px * 12345987 ^ (uint64_t)(uint32_t)pz * 76543921) ^ world_seed);
    if ((uint32_t)(key % 3) != 0) return 0xFFFF;

    int cx = px * 40 + 10 + (int)((key >> 8) % 10);
    int cz = pz * 40 + 10 + (int)((key >> 16) % 10);

    int dx = x - cx;
    int dz = z - cz;
    if (dz < -2 || dz > 2) return 0xFFFF;
    if (dx < -3 || dx > 4) return 0xFFFF;

    uint32_t ph = (uint32_t)(x * 1013 ^ z * 7027);
    int missing = (ph >> 4) & 3;

    // Rubble on the ground around the frame
    if (dy == 0) {
        if (dz == -2 || dz == 2 || dx == -3 || dx == 4) {
            if ((ph & 7) != 0) return B_blackstone;
            return B_air;
        }
    }

    // Portal frame at dz == 0
    if (dz != 0) return 0xFFFF;

    // Bottom rail (dy == 0)
    if (dy == 0 && dx >= -1 && dx <= 2) {
        if ((dx == -1 && missing > 2) || (dx == 2 && missing > 1)) return B_air;
        return (ph & 0x80) ? B_gold_block : B_obsidian;
    }
    // Left column (dx == -1)
    if (dx == -1 && dy >= 1 && dy <= 2) {
        if ((dy == 1 && missing > 0) || (dy == 2 && missing > 2)) return B_air;
        return B_obsidian;
    }
    // Right column (dx == 2)
    if (dx == 2 && dy >= 1 && dy <= 2) {
        if ((dy == 1 && missing > 1) || (dy == 2 && missing > 0)) return B_air;
        return B_obsidian;
    }
    // Top rail (dy == 3)
    if (dy == 3 && dx >= -1 && dx <= 2) {
        if (dx == 0 && missing > 0) return B_air;
        return B_obsidian;
    }

    return 0xFFFF;
}

// ============================================================
// Glowstone Stalactite
// ============================================================
// Tapering cone of glowstone and netherrack hanging from the ceiling.
static uint16_t getGlowstoneStalactiteBlockAt(int x, int y, int z) {
    double cn = octave_sample(&surface_noise, (double)x * 0.015 + 100.0, 0, (double)z * 0.015 + 100.0);
    int ceil_h = 130 + (int)(cn * 35.0);
    int dy = y - ceil_h; // negative = below ceiling
    if (dy >= 0 || dy < -12) return 0xFFFF;

    int sx = div_floor(x, 32);
    int sz = div_floor(z, 32);
    uint64_t key = splitmix64(((uint64_t)(uint32_t)sx * 87654321 ^ (uint64_t)(uint32_t)sz * 23456789) ^ world_seed);
    if ((uint32_t)(key % 3) != 0) return 0xFFFF;

    int cx = sx * 32 + 8 + (int)((key >> 8) % 8);
    int cz = sz * 32 + 8 + (int)((key >> 16) % 8);

    int dx = x - cx;
    int dz = z - cz;
    int adx = (dx < 0) ? -dx : dx;
    int adz = (dz < 0) ? -dz : dz;
    int dist = (adx > adz) ? adx : adz;

    // Cone: radius shrinks as we go down
    int idy = -dy; // 1 = just below ceiling, 12 = furthest down
    int radius;
    if (idy <= 2) radius = 2;
    else if (idy <= 4) radius = 1;
    else if (idy <= 7) radius = 1;
    else radius = 0;
    // Taper more: at idy=3-4 radius=1, at idy=5-7 radius=0 (point)
    if (idy >= 5 && idy <= 7) radius = (dist == 0) ? 0 : -1;
    if (idy >= 8) radius = (dist == 0 && idy <= 10) ? 0 : -1;

    if (dist > radius) return 0xFFFF;

    // Random chance for shape variation
    uint32_t sh = (uint32_t)(x * 57431 ^ y * 23417 ^ z * 92831);
    // Make some blocks air to create branching look
    if (radius > 0 && (sh & 0x1F) == 0 && dist == radius) return B_air;

    // Core: glowstone, edges: netherrack
    if (dist <= radius - 1 || (sh & 3) == 0) return B_glowstone;
    return B_netherrack;
}

// ============================================================
// Nether Fortress
// ============================================================
// Grid-based nether brick fortress — a solid rectangular keep
// with pillar-supported interior, upper gallery, and treasure vault.
static uint16_t getNetherFortressBlockAt(int x, int y, int z) {
    if (y < 5 || y > 130) return 0xFFFF;

    int fx = div_floor(x, 64);
    int fz = div_floor(z, 64);

    uint64_t key = splitmix64(((uint64_t)(uint32_t)fx * 3456789 ^ (uint64_t)(uint32_t)fz * 9876543) ^ world_seed);
    if ((uint32_t)(key % 5) != 0) return 0xFFFF;

    int cx = fx * 64 + 16 + (int)((key >> 8) % 16);
    int cz = fz * 64 + 16 + (int)((key >> 16) % 16);
    int fortress_y = 75 + (int)((key >> 24) % 25);

    int len = 15 + ((key >> 30) & 3) * 4;  // 15, 19, 23, 27
    int half = len / 2;

    int dx = x - cx;
    int dz = z - cz;
    int dy = y - fortress_y;
    int adx = (dx < 0) ? -dx : dx;
    int adz = (dz < 0) ? -dz : dz;

    // Outer bounding box
    if (adx > half || adz > half) return 0xFFFF;

    // ===== Support pillars below the structure =====
    if (dy < 0) {
        // Only place pillars at wall and interior grid positions
        int is_pillar = (adx == half - 1 || adz == half - 1)
                     || ((adx & 3) == 0 && (adz & 3) == 0 && adx < half - 1 && adz < half - 1);
        if (!is_pillar) return 0xFFFF;
        double fn = octave_sample(&surface_noise, (double)x * 0.015, 0, (double)z * 0.015);
        int floor_h = 60 + (int)(fn * 35.0);
        if (floor_h < 15) floor_h = 15;
        if (y > floor_h) return B_nether_bricks;
        return 0xFFFF;
    }

    if (dy >= 6) return 0xFFFF;

    // Balcony overhang at outer edge
    if (adx == half || adz == half) {
        if (dy == 2 || dy == 3) {
            if ((adx + adz) & 1) return B_nether_bricks;
        }
        return B_air;
    }

    uint16_t block = B_air;

    // Outer walls
    if (adx == half - 1 || adz == half - 1) {
        if (dy == 0 || dy == 5) block = B_nether_bricks;
        else if (dy >= 1 && dy <= 4) {
            block = B_nether_bricks;
        }
    }
    // Interior floor and ceiling
    else if (dy == 0 || dy == 5) {
        block = B_nether_bricks;
    }
    // Interior pillars and features (every 4 blocks in both directions)
    else if (dy >= 1 && dy <= 4) {
        int px = adx;
        int pz = adz;
        if (px % 4 == 0 && pz % 4 == 0) {
            block = B_nether_bricks;
        }
        // Upper gallery: partial floor at dy=3
        if (dy == 3 && (px <= 2 || pz <= 2)) {
            block = B_nether_bricks;
        }
        // Treasure vault at center base
        if (dy == 1 && adx <= 2 && adz <= 2) {
            uint32_t thr = (uint32_t)(x * 31337 + y * 13337 + z * 74747);
            if ((thr & 7) == 0) block = B_gold_block;
            else if ((thr & 3) == 0) block = B_cracked_nether_bricks;
            else block = B_nether_bricks;
        }
        // Windows / arrow slits in outer walls
        if ((adx == half - 1 || adz == half - 1) && dy >= 1 && dy <= 3) {
            uint32_t wh = (uint32_t)(x * 1013 ^ z * 7027);
            if ((wh & 7) == 0) block = B_air;
        }
    }

    return block;
}

// ============================================================
// Bastion Remnant
// ============================================================
// Grid-based blackstone/basalt bastion with gilded treasure.
// Square keep with corner towers, inner courtyard, and treasure vault.
static uint16_t getBastionBlockAt(int x, int y, int z) {
    if (y < 5 || y > 130) return 0xFFFF;

    int bx = div_floor(x, 56);
    int bz = div_floor(z, 56);

    uint64_t key = splitmix64(((uint64_t)(uint32_t)bx * 56789123 ^ (uint64_t)(uint32_t)bz * 32948137) ^ world_seed);
    if ((uint32_t)(key % 6) != 0) return 0xFFFF;

    int cx = bx * 56 + 14 + (int)((key >> 8) % 14);
    int cz = bz * 56 + 14 + (int)((key >> 16) % 14);
    int bastion_y = 70 + (int)((key >> 24) % 25);

    int dx = x - cx;
    int dz = z - cz;
    int dy = y - bastion_y;
    int adx = (dx < 0) ? -dx : dx;
    int adz = (dz < 0) ? -dz : dz;

    if (adx > 8 || adz > 8) return 0xFFFF;

    // ===== Support pillars below the structure =====
    if (dy < 0) {
        int is_pillar = (adx >= 5 && adz >= 5)  // under outer wall
                     || (adx >= 7 && adz >= 7)   // under corner towers
                     || (adx <= 4 && adz <= 4 && (adx & 3) == 0 && (adz & 3) == 0); // courtyard grid
        if (!is_pillar) return 0xFFFF;
        double fn = octave_sample(&surface_noise, (double)x * 0.015, 0, (double)z * 0.015);
        int floor_h = 60 + (int)(fn * 35.0);
        if (floor_h < 15) floor_h = 15;
        if (y > floor_h) return B_blackstone;
        return 0xFFFF;
    }

    if (dy >= 6) return 0xFFFF;

    uint16_t block = B_air;

    // Corner towers: 5x5 pillars at each corner (radius 7-8)
    if (adx >= 7 && adz >= 7) {
        if (adx <= 8 && adz <= 8) {
            if (dy < 5) block = B_polished_andesite;
        }
        return block;
    }

    // Outer walls: radius 6-7 (3 blocks thick ring)
    int in_outer = (adx >= 5 && adz >= 5);

    if (in_outer) {
        if (dy == 0) block = B_blackstone;
        else if (dy >= 1 && dy <= 3) block = B_blackstone;
        else if (dy == 4) block = B_basalt; // wall cap
        else if (dy == 5) block = B_air;
        // Battlements: every other block on top
        if (dy == 4 && ((adx + adz) & 1)) block = B_blackstone;
        return block;
    }

    // Inner courtyard (radius <= 4)
    if (adx <= 4 && adz <= 4) {
        // Floor: basalt
        if (dy == 0) block = B_basalt;
        // Center treasure platform
        if (dy == 1 && adx <= 1 && adz <= 1) {
            block = B_gilded_blackstone;
        }
        if (dy == 2 && adx <= 1 && adz <= 1) {
            uint32_t th = (uint32_t)(x * 31337 + y * 13337 + z * 74747);
            block = ((th & 3) == 0) ? B_gold_block : B_gilded_blackstone;
        }
        // Low walls forming inner enclosure
        if (dy == 1 && (adx == 4 || adz == 4)) {
            if (adx < 3 || adz < 3) block = B_basalt;
        }
        // Pillars at inner wall corners
        if (dy >= 1 && dy <= 3 && adx == 4 && adz == 4) {
            block = B_blackstone;
        }
    }

    // Entrance bridge from outer wall to courtyard
    if (!in_outer && (adx > 4 || adz > 4)) {
        if (dy == 0) block = B_blackstone;
        if (dy == 1 && ((adx + adz) & 1)) block = B_blackstone;
    }

    return block;
}

// Searches for nearest nether structure (fortress or bastion) from (px, pz).
// Returns 1 if found and fills out_x/out_y/out_z/out_name.
uint8_t findNearestNetherStructure(int px, int pz, int radius, int *out_x, int *out_y, int *out_z, const char **out_name) {
    int best_dist = radius + 1;
    int best_x = 0, best_y = 0, best_z = 0;
    const char *best_name = NULL;

    // Nether Fortress: 64-block grid, 1 in 5 cells
    #define FORTRESS_SPACING 64
    int f_ax = div_floor(px, FORTRESS_SPACING);
    int f_az = div_floor(pz, FORTRESS_SPACING);
    int f_rad = radius / FORTRESS_SPACING + 1;

    for (int ring = 0; ring <= f_rad; ring++) {
        int start_fx, start_fz, end_fx, end_fz;
        if (ring == 0) {
            start_fx = f_ax; end_fx = f_ax;
            start_fz = f_az; end_fz = f_az;
        } else {
            start_fx = f_ax - ring; end_fx = f_ax + ring;
            start_fz = f_az - ring; end_fz = f_az + ring;
        }
        for (int fx = start_fx; fx <= end_fx; fx++) {
            for (int fz = start_fz; fz <= end_fz; fz++) {
                if (ring > 0 && fx > f_ax - ring && fx < f_ax + ring && fz > f_az - ring && fz < f_az + ring) continue;
                uint64_t key = splitmix64(((uint64_t)(uint32_t)fx * 3456789 ^ (uint64_t)(uint32_t)fz * 9876543) ^ world_seed);
                if ((uint32_t)(key % 5) != 0) continue;
                int cx = fx * FORTRESS_SPACING + 16 + (int)((key >> 8) % 16);
                int cz = fz * FORTRESS_SPACING + 16 + (int)((key >> 16) % 16);
                int cy = 75 + (int)((key >> 24) % 25);
                int dx = cx - px;
                int dz = cz - pz;
                int dist = (dx < 0 ? -dx : dx) + (dz < 0 ? -dz : dz);
                if (dist < best_dist) {
                    best_dist = dist;
                    best_x = cx; best_y = cy; best_z = cz;
                    best_name = "Fortress";
                }
            }
        }
    }

    // Bastion Remnant: 56-block grid, 1 in 6 cells
    #define BASTION_SPACING 56
    int b_ax = div_floor(px, BASTION_SPACING);
    int b_az = div_floor(pz, BASTION_SPACING);
    int b_rad = radius / BASTION_SPACING + 1;

    for (int ring = 0; ring <= b_rad; ring++) {
        int start_bx, start_bz, end_bx, end_bz;
        if (ring == 0) {
            start_bx = b_ax; end_bx = b_ax;
            start_bz = b_az; end_bz = b_az;
        } else {
            start_bx = b_ax - ring; end_bx = b_ax + ring;
            start_bz = b_az - ring; end_bz = b_az + ring;
        }
        for (int bx = start_bx; bx <= end_bx; bx++) {
            for (int bz = start_bz; bz <= end_bz; bz++) {
                if (ring > 0 && bx > b_ax - ring && bx < b_ax + ring && bz > b_az - ring && bz < b_az + ring) continue;
                uint64_t key = splitmix64(((uint64_t)(uint32_t)bx * 56789123 ^ (uint64_t)(uint32_t)bz * 32948137) ^ world_seed);
                if ((uint32_t)(key % 6) != 0) continue;
                int cx = bx * BASTION_SPACING + 14 + (int)((key >> 8) % 14);
                int cz = bz * BASTION_SPACING + 14 + (int)((key >> 16) % 14);
                int cy = 70 + (int)((key >> 24) % 25);
                int dx = cx - px;
                int dz = cz - pz;
                int dist = (dx < 0 ? -dx : dx) + (dz < 0 ? -dz : dz);
                if (dist < best_dist) {
                    best_dist = dist;
                    best_x = cx; best_y = cy; best_z = cz;
                    best_name = "Bastion";
                }
            }
        }
    }

    if (best_name != NULL) {
        *out_x = best_x;
        *out_y = best_y;
        *out_z = best_z;
        *out_name = best_name;
        return 1;
    }
    return 0;
}

// Nether block lookup used by gameplay systems. Keep this in sync with
// buildNetherChunkSection() for blocks players can interact with.
uint16_t getNetherBlockAt (int x, int y, int z) {
  if (y < 0) return B_bedrock;
  if (y > 319) return B_air;

  uint8_t biome = getChunkNetherBiome(div_floor(x, 16), div_floor(z, 16));

  double fn = octave_sample(&surface_noise, (double)x * 0.015, 0, (double)z * 0.015);
  int floor_h = 60 + (int)(fn * 35.0);
  if (floor_h < 15) floor_h = 15;

  double cn = octave_sample(&surface_noise, (double)x * 0.015 + 100.0, 0, (double)z * 0.015 + 100.0);
  int ceil_h = 130 + (int)(cn * 35.0);

  // Flat lake logic
  double pool_n = octave_sample(&detail_noise, (double)x * 0.01, 0, (double)z * 0.01);
  double pool_threshold = 0.5;
  int lake_y = 90;
  int is_lake = (pool_n > pool_threshold && floor_h > lake_y);
  uint32_t lh = (uint32_t)(x * 31 + z * 37 + y);

  uint16_t block = B_air;

  // === Bedrock Bottom (Y 0-4) ===
  if (y < 5) {
    block = B_bedrock;
  }
  // === Lava Sea (Y 5-63) ===
  else if (y <= 63) {
    if (y <= floor_h) {
      if (biome == W_basalt_deltas) block = (lh & 1) ? B_basalt : B_blackstone;
      else block = B_netherrack;
    } else {
      block = B_lava;
    }
  }
  // === Main Terrain Body ===
  else if (y <= floor_h) {
    if (is_lake && y >= lake_y - 4) {
      if (y > lake_y) block = B_air;
      else if (y == lake_y - 4) block = (lh & 1) ? B_magma_block : B_gravel;
      else block = B_lava;
    } else if (biome == W_basalt_deltas) {
      uint32_t bh = (uint32_t)(x * 27281 ^ y * 47297 ^ z * 32423);
      block = (bh & 1) ? B_basalt : B_blackstone;
    } else {
      block = B_netherrack;
      double cave = octave_sample(&cave_noise, x * 0.04, y * 0.04, z * 0.04);
      if (cave > 0.6) block = B_air;

      if (block == B_netherrack && y < 28) {
        uint32_t bh = (uint32_t)(x * 27281 ^ y * 47297 ^ z * 32423);
        if ((bh & 0x1F) == 0) block = B_blackstone;
        else if ((bh & 0xFF) == 0xDE) block = B_gilded_blackstone;
      }
    }
  }
  // === Ceiling Terrain ===
  else if (y >= ceil_h) {
    block = B_netherrack;
    if (biome == W_basalt_deltas) {
      uint32_t bh = (uint32_t)(x * 31337 ^ y * 13337 ^ z * 74747);
      if ((bh & 3) == 0) block = B_basalt;
    }

    // Keep this in sync with buildNetherChunkSection(): ceiling caves are
    // carved after the base ceiling material is selected.
    double cave = octave_sample(&cave_noise, x * 0.04 + 500.0, y * 0.04, z * 0.04 + 500.0);
    if (cave > 0.6) block = B_air;
  }
  // === Open Void with Bridges ===
  else if (y > floor_h && y < ceil_h) {
    double bridge_freq = 0.025;
    double bridge_threshold = 0.75;
    if (biome == W_crimson_forest || biome == W_warped_forest) bridge_threshold = 0.65;
    else if (biome == W_basalt_deltas) bridge_threshold = 0.60;
    double bridge = octave_sample(&surface_noise, x * bridge_freq, y * 0.02, z * bridge_freq);
    if (bridge > bridge_threshold) {
      double cave = octave_sample(&cave_noise, x * 0.04, y * 0.04, z * 0.04);
      if (cave < 0.5) {
        if (biome == W_basalt_deltas) {
          uint32_t bh = (uint32_t)(x * 27281 ^ y * 47297 ^ z * 32423);
          block = (bh & 1) ? B_basalt : B_blackstone;
        } else {
          block = B_netherrack;
        }
      }
    }
  }

  // Nether fungi (global cross-chunk feature)
  if (block == B_air && (biome == W_crimson_forest || biome == W_warped_forest)) {
    uint16_t nf = get_nether_fungus_block_at(x, y, z, floor_h);
    if (nf != 0xFFFF) block = nf;
  }
  // General Decorations
  if (block == B_netherrack || block == B_basalt || block == B_blackstone) {
    uint32_t h = (uint32_t)(x * 31337 + y * 13337 + z * 74747);
    if (block == B_netherrack) {
      if ((h & 0x3F) == 0) block = B_nether_quartz_ore;
      else if ((h & 0x7F) == 0x20 && y < 80) block = B_nether_gold_ore;
      else if ((h & 0xFFF) == 0xDEB && y < 40) block = B_ancient_debris;
    }
    if (y >= ceil_h && y < ceil_h + 6) {
      double glow = octave_sample(&detail_noise, x * 0.08 + 2000.0, y * 0.1, z * 0.08 + 2000.0);
      if (glow > 0.65) block = B_glowstone;
    }
    if (y == floor_h || y == ceil_h) {
      if (biome == W_crimson_forest) block = B_crimson_nylium;
      else if (biome == W_warped_forest) block = B_warped_nylium;
    }
  }

  // Ruined Portals at ground level
  if (block == B_air && y == floor_h + 1 && !is_lake) {
    uint16_t rp = getRuinedPortalBlockAt(x, y, z);
    if (rp != 0xFFFF) block = rp;
  }

  // Surface Decorations
  if (block == B_air && y == floor_h + 1 && !is_lake) {
    double soul_threshold = 0.5;
    if (biome == W_soul_sand_valley) soul_threshold = 0.2;
    double soul = octave_sample(&detail_noise, x * 0.02 + 3000.0, 0, z * 0.02 + 3000.0);
    if (soul > soul_threshold) {
      uint32_t sh = (uint32_t)(x * 31337 + z * 74747);
      block = (sh & 1) ? B_soul_sand : B_soul_soil;
    }
    if (biome == W_soul_sand_valley || biome == W_basalt_deltas) {
      double magma = octave_sample(&detail_noise, x * 0.04 + 7000.0, 0, z * 0.04 + 7000.0);
      if (magma > 0.65) block = B_magma_block;
    }
    if (biome == W_nether_wastes) {
      double gravel = octave_sample(&detail_noise, x * 0.03 + 11000.0, 0, z * 0.03 + 11000.0);
      if (gravel > 0.75) block = B_gravel;
    }
  }

  // Basalt columns
  if (block == B_air && y > floor_h + 1 && y < floor_h + 40 && !is_lake) {
    double col_threshold = 0.75;
    if (biome == W_basalt_deltas) col_threshold = 0.55;
    else if (biome == W_soul_sand_valley) col_threshold = 0.65;
    double col = octave_sample(&detail_noise, x * 0.05 + 5000.0, 0, z * 0.05 + 5000.0);
    if (col > col_threshold) {
      double col_h_n = octave_sample(&surface_noise, x * 0.015 + 6000.0, 0, z * 0.015 + 6000.0);
      int col_h = 5 + (int)((col_h_n + 1.0) * 15.0);
      if (y - floor_h <= col_h) block = B_basalt;
    }
  }

  // Glowstone stalactites hanging from ceiling
  if (block == B_air && y < ceil_h && y >= ceil_h - 12 && !is_lake) {
    uint16_t gs = getGlowstoneStalactiteBlockAt(x, y, z);
    if (gs != 0xFFFF) block = gs;
  }

  // Nether structures (including support pillars below them)
  if (block == B_air && y >= 5 && y <= 130) {
    uint16_t fb = getNetherFortressBlockAt(x, y, z);
    if (fb != 0xFFFF) block = fb;
    if (block == B_air) {
      uint16_t bb = getBastionBlockAt(x, y, z);
      if (bb != 0xFFFF) block = bb;
    }
  }

  return block;
}

static int getEndIslandBoundsAt(int x, int z, int *bottom, int *top, uint8_t *biome) {
  double dx = (double)x;
  double dz = (double)z;
  double r2 = dx * dx + dz * dz;
  double main_radius = 104.0;

  if (r2 <= main_radius * main_radius) {
    double r = sqrt(r2);
    double noise = octave_sample(&surface_noise, x * 0.025, 0, z * 0.025);
    int t = 64 - (int)((r * r) / 190.0) + (int)(noise * 5.0);
    int thickness = 10 + (int)((main_radius - r) / 5.0);
    if (thickness < 6) thickness = 6;
    *top = t;
    *bottom = t - thickness;
    *biome = W_the_end;
    return 1;
  }

  // Sparse outer End islands. This is intentionally simple: deterministic island
  // centers per 256×256 region, skipped near the main island to preserve the void.
  int region_x = div_floor(x, 256);
  int region_z = div_floor(z, 256);
  uint64_t key = splitmix64(((uint64_t)(uint32_t)region_x << 32) ^ (uint32_t)region_z ^ world_seed ^ 0x454e44ULL);
  int center_x = region_x * 256 + 64 + (int)((key >> 8) & 127);
  int center_z = region_z * 256 + 64 + (int)((key >> 16) & 127);
  int cdx = x - center_x;
  int cdz = z - center_z;
  double cr2 = (double)cdx * cdx + (double)cdz * cdz;
  int far_x = center_x < 0 ? -center_x : center_x;
  int far_z = center_z < 0 ? -center_z : center_z;
  if (far_x < 640 && far_z < 640) return 0;

  double radius = 22.0 + (double)((key >> 24) & 31);
  if (cr2 > radius * radius) return 0;

  double cr = sqrt(cr2);
  double noise = octave_sample(&detail_noise, x * 0.035 + 9000.0, 0, z * 0.035 + 9000.0);
  int t = 70 + (int)(noise * 7.0) - (int)((cr * cr) / (radius * 2.2));
  int thickness = 5 + (int)((radius - cr) / 3.0);
  if (thickness < 3) thickness = 3;
  *top = t;
  *bottom = t - thickness;
  *biome = (radius > 40.0) ? W_end_highlands : W_small_end_islands;
  return 1;
}

uint8_t getChunkEndBiome(short x, short z) {
  int bottom, top;
  uint8_t biome = W_the_end;
  return getEndIslandBoundsAt(x * 16 + 8, z * 16 + 8, &bottom, &top, &biome) ? biome : W_the_end;
}

uint16_t getEndBlockAt(int x, int y, int z) {
  if (y < 0 || y > 319) return B_air;

  int bottom, top;
  uint8_t biome;
  if (getEndIslandBoundsAt(x, z, &bottom, &top, &biome) && y >= bottom && y <= top) {
    // Place exit portal on the surface of the main End island center
    // Check if we're within the center platform area (a 5x5 square from -2 to 2)
    if (x >= -2 && x <= 2 && z >= -2 && z <= 2) {
      // Create a flat exit portal platform at Y=64
      // The natural surface may have noise, but we override for the portal platform
      int portal_top = 64;  // Fixed height for the exit portal platform
      int platform_bottom = 54;  // 10 blocks down from portal top
      
      // Portal blocks at surface level
      if (y == portal_top) {
        return B_end_portal;
      }
      // Fill the platform area from portal top down to platform_bottom
      if (y >= platform_bottom && y < portal_top) {
        return B_end_stone;
      }
      // Fall through to natural island generation for deeper parts
    }
    return B_end_stone;
  }
  return B_air;
}

uint16_t buildEndChunkSection(int cx, int cy, int cz) {
  uint8_t biome = getChunkEndBiome(div_floor(cx, 16), div_floor(cz, 16));

  for (int dy = 0; dy < 16; dy++) {
    int y = cy + dy;
    for (int dz = 0; dz < 16; dz++) {
      int z = cz + dz;
      for (int dx = 0; dx < 16; dx++) {
        int x = cx + dx;
        unsigned address = (unsigned)(dx + (dz << 4) + (dy << 8));
        unsigned index = (address & ~7u) | (7u - (address & 7u));
        chunk_section[index] = getEndBlockAt(x, y, z);
      }
    }
  }

  if (!isChunkModified(div_floor(cx, 16), div_floor(cz, 16))) return biome;

  int block_changes_snapshot_count = 0;
  BlockChange *block_changes_snapshot = copyBlockChangesSnapshot(&block_changes_snapshot_count);
  if (block_changes_snapshot_count > 0 && block_changes_snapshot != NULL) {
    for (int i = 0; i < block_changes_snapshot_count; i++) {
      if (block_changes_snapshot[i].block == 0xFF) continue;
      if (is_stair_block(block_changes_snapshot[i].block) || is_oriented_block(block_changes_snapshot[i].block)) {
        if (block_changes_snapshot[i].block == B_chest) i += 15;
        else if (block_changes_snapshot[i].block == B_barrel) i += 14;
        else if (is_stair_block(block_changes_snapshot[i].block) || block_changes_snapshot[i].block == B_furnace || block_changes_snapshot[i].block == B_ender_chest) i += 1;
        continue;
      }
      if (block_changes_snapshot[i].dimension != DIMENSION_END ||
          block_changes_snapshot[i].x < cx || block_changes_snapshot[i].x >= cx + 16 ||
          block_changes_snapshot[i].y < cy || block_changes_snapshot[i].y >= cy + 16 ||
          block_changes_snapshot[i].z < cz || block_changes_snapshot[i].z >= cz + 16) continue;
      int dx = block_changes_snapshot[i].x - cx;
      int dy = block_changes_snapshot[i].y - cy;
      int dz = block_changes_snapshot[i].z - cz;
      unsigned address = (unsigned)(dx + (dz << 4) + (dy << 8));
      unsigned index = (address & ~7u) | (7u - (address & 7u));
      chunk_section[index] = block_changes_snapshot[i].block;
    }
    freeBlockChangesSnapshot(block_changes_snapshot);
  }

  return biome;
}

uint16_t getRawBlockAt2 (int x, int y, int z, uint8_t dimension) {
  uint16_t block_change = getBlockChange(x, y, z, dimension);
  if (block_change != 0xFF) return block_change;

  uint32_t bh = (uint32_t)x * 73856093u ^ (uint32_t)(uint16_t)y * 19349663u ^
                (uint32_t)z * 83492791u ^ (uint32_t)dimension * 2654435761u;
  uint32_t cache_idx = (bh ^ (bh >> 16)) & TERRAIN_BLOCK_CACHE_MASK;
  TerrainBlockCacheEntry *cached = &terrain_block_cache[cache_idx];
  if (cached->valid && cached->x == x && cached->y == y &&
      cached->z == z && cached->dimension == dimension) {
    return cached->block;
  }

  uint16_t block;
  if (dimension == DIMENSION_NETHER) {
    block = getNetherBlockAt(x, y, z);
  } else if (dimension == DIMENSION_END) {
    block = getEndBlockAt(x, y, z);
  } else {
    short anchor_x = div_floor(x, CHUNK_SIZE);
    short anchor_z = div_floor(z, CHUNK_SIZE);
    ChunkAnchor anchor = {
      .x = anchor_x,
      .z = anchor_z,
      .hash = getChunkHash(anchor_x, anchor_z),
      .biome = getChunkBiome((short)div_floor(x, 16), (short)div_floor(z, 16))
    };
    block = getTerrainAt(x, y, z, anchor);
  }
  cached->x = x;
  cached->y = (int16_t)y;
  cached->z = (short)z;
  cached->block = block;
  cached->dimension = dimension;
  cached->valid = 1;
  return block;
}

uint16_t getBlockAt2 (int x, int y, int z, uint8_t dimension) {
  uint16_t block = getRawBlockAt2(x, y, z, dimension);
  if (block & 0x8000) return block & 0x1FF;
  return block;
}

uint16_t getBlockAt (int x, int y, int z) {
  return getBlockAt2(x, y, z, DIMENSION_OVERWORLD);
}

WORLDGEN_THREAD_LOCAL uint16_t chunk_section[4096];
static WORLDGEN_THREAD_LOCAL ChunkAnchor chunk_anchors[(16 / CHUNK_SIZE + 1) * (16 / CHUNK_SIZE + 1)];
static WORLDGEN_THREAD_LOCAL uint8_t chunk_section_height[16][16];

uint8_t getChunkNetherBiome(short x, short z) {
    init_worldgen();
    int bx = (int)x * 16 + 8;
    int bz = (int)z * 16 + 8;
    
    // Sample floor height at chunk center to check if submerged
    double floor_n = octave_sample(&surface_noise, bx * 0.015, 0, bz * 0.015);
    int floor_h = 60 + (int)(floor_n * 35.0);
    if (floor_h < 15) floor_h = 15;

    float ndel;
    // Sample biome at sea level (Y=16 * 4 = 64)
    int cid = getNetherBiome(&nether_noise, bx >> 2, 16, bz >> 2, &ndel);
    uint8_t b;
    switch (cid) {
        case nether_wastes:      b = W_nether_wastes; break;
        case soul_sand_valley:   b = W_soul_sand_valley; break;
        case crimson_forest:     b = W_crimson_forest; break;
        case warped_forest:      b = W_warped_forest; break;
        case basalt_deltas:      b = W_basalt_deltas; break;
        default:                 b = W_nether_wastes; break;
    }
    
    // If the floor is submerged under the lava sea (Y=63), 
    // force it to Nether Wastes to avoid forests under lava.
    if (floor_h <= 63 && (b == W_warped_forest || b == W_crimson_forest)) {
        return W_nether_wastes;
    }
    return b;
}

// Builds a 16x16x16 nether chunk section
// Fills chunk_section with nether terrain blocks
// Returns the biome for this chunk column
uint16_t buildNetherChunkSection(int cx, int cy, int cz) {
    init_worldgen();

    short anchor_x = (short)div_floor(cx, 16);
    short anchor_z = (short)div_floor(cz, 16);
    uint8_t biome = getChunkNetherBiome(anchor_x, anchor_z);

    for (int dz = 0; dz < 16; dz++) {
        int z = cz + dz;
        for (int dx = 0; dx < 16; dx++) {
            int x = cx + dx;

            // Sample column-based noise
            double floor_n = octave_sample(&surface_noise, x * 0.015, 0, z * 0.015);
            int floor_h = 60 + (int)(floor_n * 35.0); // Range ~25 to 95
            if (floor_h < 15) floor_h = 15;

            double ceil_n = octave_sample(&surface_noise, x * 0.015 + 100.0, 0, z * 0.015 + 100.0);
            int ceil_h = 130 + (int)(ceil_n * 35.0); // Range ~95 to 165
            
            // Flat lake logic (like Overworld Y=64)
            double pool_n = octave_sample(&detail_noise, x * 0.01, 0, z * 0.01);
            double pool_threshold = 0.5;
            int lake_y = 90;
            // Only form a lake if the ground is high enough to contain it
            int is_lake = (pool_n > pool_threshold && floor_h > lake_y);

            for (int dy = 0; dy < 16; dy++) {
                int y = cy + dy;
                int address = dx + (dz << 4) + (dy << 8);
                int index = (address & ~7) | (7 - (address & 7));
                uint32_t lh = (uint32_t)(x * 31 + z * 37 + y);

                uint16_t block = B_air;

                // === Bedrock Bottom (Y 0-4) ===
                if (y < 5) {
                    block = B_bedrock;
                }
                // === Lava Sea (Y 5-31) ===
                else if (y <= 63) {
                    if (y <= floor_h) {
                        // Terrain below sea level
                        if (biome == W_basalt_deltas) block = (lh & 1) ? B_basalt : B_blackstone;
                        else block = B_netherrack;
                    } else {
                        // Open lava sea
                        block = B_lava;
                    }
                }
                // === Main Terrain Body (Y 32 to floor_h) ===
                else if (y <= floor_h) {
                    // Carve Flat Lakes into the terrain
                    if (is_lake && y >= lake_y - 4) {
                        if (y > lake_y) block = B_air;
                        else if (y == lake_y - 4) block = (lh & 1) ? B_magma_block : B_gravel;
                        else block = B_lava;
                    } else {
                        // Regular Netherrack/Basalt body with caves
                        if (biome == W_basalt_deltas) {
                            uint32_t bh = (uint32_t)(x * 27281 ^ y * 47297 ^ z * 32423);
                            block = (bh & 1) ? B_basalt : B_blackstone;
                        } else {
                            block = B_netherrack;
                            // Add 3D caves to Zone 2
                            double cave = octave_sample(&cave_noise, x * 0.04, y * 0.04, z * 0.04);
                            if (cave > 0.6) block = B_air;
                            
                            // Rare blackstone/gilded blackstone patches
                            if (block == B_netherrack && y < 28) {
                                uint32_t bh = (uint32_t)(x * 27281 ^ y * 47297 ^ z * 32423);
                                if ((bh & 0x1F) == 0) block = B_blackstone;
                                else if ((bh & 0xFF) == 0xDE) block = B_gilded_blackstone;
                            }
                        }
                    }
                }
                // === Ceiling Terrain (ceil_h to 255) ===
                else if (y >= ceil_h) {
                    block = B_netherrack;
                    if (biome == W_basalt_deltas) {
                         uint32_t bh = (uint32_t)(x * 31337 ^ y * 13337 ^ z * 74747);
                         if ((bh & 3) == 0) block = B_basalt;
                    }
                    // Caves in ceiling
                    double cave = octave_sample(&cave_noise, x * 0.04 + 500.0, y * 0.04, z * 0.04 + 500.0);
                    if (cave > 0.6) block = B_air;
                }
                // === Open Void with Bridges ===
                else if (y > floor_h && y < ceil_h) {
                    double bridge_freq = 0.025;
                    double bridge_threshold = 0.75;
                    if (biome == W_crimson_forest || biome == W_warped_forest) bridge_threshold = 0.65;
                    else if (biome == W_basalt_deltas) bridge_threshold = 0.60;
                    double bridge = octave_sample(&surface_noise, x * bridge_freq, y * 0.02, z * bridge_freq);
                    if (bridge > bridge_threshold) {
                        double cave = octave_sample(&cave_noise, x * 0.04, y * 0.04, z * 0.04);
                        if (cave < 0.5) {
                            if (biome == W_basalt_deltas) {
                                uint32_t bh = (uint32_t)(x * 27281 ^ y * 47297 ^ z * 32423);
                                block = (bh & 1) ? B_basalt : B_blackstone;
                            } else block = B_netherrack;
                        }
                    }
                }

                // Nether fungi (global cross-chunk feature)
                if (block == B_air && (biome == W_crimson_forest || biome == W_warped_forest)) {
                  uint16_t nf = get_nether_fungus_block_at(x, y, z, floor_h);
                  if (nf != 0xFFFF) block = nf;
                }
                // General Decorations
                if (block == B_netherrack || block == B_basalt || block == B_blackstone) {
                    uint32_t h = (uint32_t)(x * 31337 + y * 13337 + z * 74747);
                    if (block == B_netherrack) {
                        if ((h & 0x3F) == 0) block = B_nether_quartz_ore;
                        else if ((h & 0x7F) == 0x20 && y < 80) block = B_nether_gold_ore;
                        else if ((h & 0xFFF) == 0xDEB && y < 40) block = B_ancient_debris;
                    }
                    if (y >= ceil_h && y < ceil_h + 6) {
                        double glow = octave_sample(&detail_noise, x * 0.08 + 2000.0, y * 0.1, z * 0.08 + 2000.0);
                        if (glow > 0.65) block = B_glowstone;
                    }
                    if (y == floor_h || y == ceil_h) {
                        if (biome == W_crimson_forest) block = B_crimson_nylium;
                        else if (biome == W_warped_forest) block = B_warped_nylium;
                    }
                }

                // Ruined Portals at ground level
                if (block == B_air && y == floor_h + 1 && !is_lake) {
                    uint16_t rp = getRuinedPortalBlockAt(x, y, z);
                    if (rp != 0xFFFF) block = rp;
                }

                // Surface Decorations
                if (block == B_air && y == floor_h + 1 && !is_lake) {
                    double soul_threshold = 0.5;
                    if (biome == W_soul_sand_valley) soul_threshold = 0.2;
                    double soul = octave_sample(&detail_noise, x * 0.02 + 3000.0, 0, z * 0.02 + 3000.0);
                    if (soul > soul_threshold) {
                        uint32_t sh = (uint32_t)(x * 31337 + z * 74747);
                        block = (sh & 1) ? B_soul_sand : B_soul_soil;
                    }
                    if (biome == W_soul_sand_valley || biome == W_basalt_deltas) {
                        double magma = octave_sample(&detail_noise, x * 0.04 + 7000.0, 0, z * 0.04 + 7000.0);
                        if (magma > 0.65) block = B_magma_block;
                    }
                    if (biome == W_nether_wastes) {
                        double gravel = octave_sample(&detail_noise, x * 0.03 + 11000.0, 0, z * 0.03 + 11000.0);
                        if (gravel > 0.75) block = B_gravel;
                    }
                }

                // Basalt columns
                if (block == B_air && y > floor_h + 1 && y < floor_h + 40 && !is_lake) {
                    double col_threshold = 0.75;
                    if (biome == W_basalt_deltas) col_threshold = 0.55;
                    else if (biome == W_soul_sand_valley) col_threshold = 0.65;
                    double col = octave_sample(&detail_noise, x * 0.05 + 5000.0, 0, z * 0.05 + 5000.0);
                    if (col > col_threshold) {
                        double col_h_n = octave_sample(&surface_noise, x * 0.015 + 6000.0, 0, z * 0.015 + 6000.0);
                        int col_h = 5 + (int)((col_h_n + 1.0) * 15.0);
                        if (y - floor_h <= col_h) block = B_basalt;
                    }
                }

                // Glowstone stalactites hanging from ceiling
                if (block == B_air && y < ceil_h && y >= ceil_h - 12 && !is_lake) {
                    uint16_t gs = getGlowstoneStalactiteBlockAt(x, y, z);
                    if (gs != 0xFFFF) block = gs;
                }

                // Nether structures (including support pillars below them)
                if (block == B_air && y >= 5 && y <= 130) {
                    uint16_t fb = getNetherFortressBlockAt(x, y, z);
                    if (fb != 0xFFFF) block = fb;
                    if (block == B_air) {
                        uint16_t bb = getBastionBlockAt(x, y, z);
                        if (bb != 0xFFFF) block = bb;
                    }
                }

                chunk_section[index] = block;
            }
        }
    }

    if (!isChunkModified(div_floor(cx, 16), div_floor(cz, 16))) return biome;

    int block_changes_snapshot_count = 0;
    BlockChange *block_changes_snapshot = copyBlockChangesSnapshot(&block_changes_snapshot_count);
    if (block_changes_snapshot_count > 0 && block_changes_snapshot != NULL) {
        for (int i = 0; i < block_changes_snapshot_count; i ++) {
            if (block_changes_snapshot[i].block == 0xFF) continue;
            if (is_stair_block(block_changes_snapshot[i].block) || is_oriented_block(block_changes_snapshot[i].block)) {
                if (block_changes_snapshot[i].block == B_chest) i += 15;
                else if (is_stair_block(block_changes_snapshot[i].block) || block_changes_snapshot[i].block == B_furnace) i += 1;
                continue;
            }
            if (block_changes_snapshot[i].dimension != DIMENSION_NETHER ||
                block_changes_snapshot[i].x < cx || block_changes_snapshot[i].x >= cx + 16 ||
                block_changes_snapshot[i].y < cy || block_changes_snapshot[i].y >= cy + 16 ||
                block_changes_snapshot[i].z < cz || block_changes_snapshot[i].z >= cz + 16) continue;
            int dx = block_changes_snapshot[i].x - cx;
            int dy = block_changes_snapshot[i].y - cy;
            int dz = block_changes_snapshot[i].z - cz;
            unsigned address = (unsigned)(dx + (dz << 4) + (dy << 8));
            unsigned index = (address & ~7u) | (7u - (address & 7u));
            chunk_section[index] = block_changes_snapshot[i].block;
        }
        freeBlockChangesSnapshot(block_changes_snapshot);
    }

    return biome;
}

// Builds a 16x16x16 chunk of blocks and writes it to `chunk_section`
// Returns the biome at the origin corner of the chunk
uint16_t buildChunkSection (int cx, int cy, int cz, uint8_t dimension) {
  if (dimension == DIMENSION_NETHER) {
    return buildNetherChunkSection(cx, cy, cz);
  }
  if (dimension == DIMENSION_END) {
    return buildEndChunkSection(cx, cy, cz);
  }
  ensure_tree_grid_for_chunk(div_floor(cx, 16), div_floor(cz, 16));
  tree_grid_active = 1;
  // Precompute hashes and anchors for each relevant minichunk
  int anchor_index = 0;
  for (int i = cz; i < cz + 16 + CHUNK_SIZE; i += CHUNK_SIZE) {
    for (int j = cx; j < cx + 16 + CHUNK_SIZE; j += CHUNK_SIZE) {

      ChunkAnchor *anchor = chunk_anchors + anchor_index;

      anchor->x = div_floor(j, CHUNK_SIZE);
      anchor->z = div_floor(i, CHUNK_SIZE);
      anchor->hash = getChunkHash(anchor->x, anchor->z);
      anchor->biome = getChunkBiome((short)div_floor(j, 16), (short)div_floor(i, 16));

      anchor_index ++;
    }
  }

  // Precompute terrain height for entire chunk section
  for (int i = 0; i < 16; i ++) {
    for (int j = 0; j < 16; j ++) {
      anchor_index = (j / CHUNK_SIZE) + (i / CHUNK_SIZE) * (16 / CHUNK_SIZE + 1);
      ChunkAnchor *anchor_ptr = chunk_anchors + anchor_index;
      chunk_section_height[j][i] = getHeightAtFromAnchors(j % CHUNK_SIZE, i % CHUNK_SIZE, anchor_ptr);
    }
  }

  // Precompute cave and ore density grids for the per-block loop below.
  // Each grid cell covers 4x4x4 blocks, replacing 4096 octave_sample calls
  // with 128. Only relevant for underground sections (y < 72).
  if (cy < 72) {
    fill_density_grid(cx, cy, cz);
  } else {
    g_cy = 0x7FFFFFFF; // invalidate grid for surface-only sections
  }

  // Generate 4096 blocks using tri-nested loop for better performance
  for (int dy = 0; dy < 16; dy++) {
    int y = cy + dy;
    int dy_shift = dy << 8;
    for (int dz = 0; dz < 16; dz++) {
      int z = cz + dz;
      int dz_shift = dz << 4;
      // CHUNK_SIZE=8: /8 = >>3, %8 = &7
      int anchor_base = (dz >> 3) * 3;

      for (int dx = 0; dx < 16; dx++) {
        // The protocol expects 8-block sequence reversal for big-endian longs
        int address = dx + dz_shift + dy_shift;
        int index = (address & ~7) | (7 - (address & 7));

        int anchor_idx = (dx >> 3) + anchor_base;

        chunk_section[index] = getTerrainAtFromCache(
          cx + dx, y, z,
          chunk_anchors[anchor_idx],
          chunk_section_height[dx][dz]
        );
      }
    }
  }

  tree_grid_active = 0;
  // Skip the expensive block-change overlay scan when this chunk has no
  // player-made edits recorded.
  if (!isChunkModified(div_floor(cx, 16), div_floor(cz, 16))) {
    return chunk_anchors[0].biome;
  }

  int block_changes_snapshot_count = 0;
  BlockChange *block_changes_snapshot = copyBlockChangesSnapshot(&block_changes_snapshot_count);
  if (block_changes_snapshot_count <= 0 || block_changes_snapshot == NULL) {
    return chunk_anchors[0].biome;
  }

  // Apply block changes on top of terrain
  // Special blocks (stairs, doors, chests, furnaces) are SKIPPED here because
  // their state IDs don't fit in the uint16_t chunk_section[] / fixed 256-entry
  // global palette. They are sent via individual block update packets after the
  // chunk bulk (see sc_chunkDataAndUpdateLight).
  for (int i = 0; i < block_changes_snapshot_count; i ++) {
    if (block_changes_snapshot[i].block == 0xFF) continue;
    // Skip special blocks — they use block updates, not chunk data
    if (is_stair_block(block_changes_snapshot[i].block) || is_oriented_block(block_changes_snapshot[i].block) || is_fence_block(block_changes_snapshot[i].block) || is_horizontal_facing_block(block_changes_snapshot[i].block) || is_bed_block(block_changes_snapshot[i].block) || block_changes_snapshot[i].block == B_lantern) {
      if (block_changes_snapshot[i].block == B_chest) i += 15;
      else if (block_changes_snapshot[i].block == B_barrel) i += 14;
      else if (is_stair_block(block_changes_snapshot[i].block) || block_changes_snapshot[i].block == B_furnace || block_changes_snapshot[i].block == B_ender_chest || is_fence_block(block_changes_snapshot[i].block) || is_horizontal_facing_block(block_changes_snapshot[i].block) || block_changes_snapshot[i].block == B_lantern) i += 1;
      continue;
    }
    #ifdef ALLOW_DOORS
    if (is_door_block(block_changes_snapshot[i].block)) {
      // Still write the raw door block ID into chunk_section so the client
      // sees *something*. The correct state comes via block update packets.
    } else
    #endif
    // Check if block is within this chunk section and matches dimension
    if (
      block_changes_snapshot[i].x >= cx && block_changes_snapshot[i].x < cx + 16 &&
      block_changes_snapshot[i].y >= cy && block_changes_snapshot[i].y < cy + 16 &&
      block_changes_snapshot[i].z >= cz && block_changes_snapshot[i].z < cz + 16 &&
      block_changes_snapshot[i].dimension == dimension
    ) {
      int dx = block_changes_snapshot[i].x - cx;
      int dy = block_changes_snapshot[i].y - cy;
      int dz = block_changes_snapshot[i].z - cz;
      unsigned address = (unsigned)(dx + (dz << 4) + (dy << 8));
      unsigned index = (address & ~7u) | (7u - (address & 7u));
      chunk_section[index] = block_changes_snapshot[i].block;
    }
  }

  freeBlockChangesSnapshot(block_changes_snapshot);
  return chunk_anchors[0].biome;

}
