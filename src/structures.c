#include "globals.h"
#include "tools.h"
#include "registries.h"
#include "worldgen.h"
#include "procedures.h"
#include "structures.h"

void placeSaplingStructure (short x, uint8_t y, short z, uint16_t sapling_block) {
  placeSaplingTreeBlocks(x, y, z, sapling_block);
}

void placeTreeStructure (short x, uint8_t y, short z) {
  placeSaplingStructure(x, y, z, B_oak_sapling);
}
