#pragma once

#define SDC_SIZE                (1 * 1024 * 1024)
#define SDC_BLOCK_SHIFT         12
#define SDC_BLOCK_SIZE          (1 << SDC_BLOCK_SHIFT)
#define SDC_BLOCK_MASK          (SDC_BLOCK_SIZE - 1)
#define SDC_BLOCK_COUNT         (SDC_SIZE / SDC_BLOCK_SIZE)
#define SDC_BLOCK_INVALID       0xFFFF
#define SDC_ROM_BLOCK_INVALID   0xFFFF

#define SDC_ROM_BLOCK_COUNT     (32 * 1024 * 1024 / SDC_BLOCK_SIZE)

// Extended sd cache in the additional main memory of the DSi (0x02400000-0x02BFFFFF).
// Blocks in this area are only used for data, never for executing code.
#define SDC_EXT_BASE_ADDRESS    0x02400000
#define SDC_EXT_SIZE            (8 * 1024 * 1024)
#define SDC_EXT_MAX_BLOCK_COUNT (SDC_EXT_SIZE / SDC_BLOCK_SIZE)
