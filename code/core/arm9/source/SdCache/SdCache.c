#include "common.h"
#include <string.h>
#include "Fat/ff.h"
#include "Fat/diskio.h"
#include "Fat/FsIpc.h"
#include "VirtualMachine/VMNestedIrq.h"
#include "cp15.h"
#include "Cpsr.h"
#include "SdCache.h"

typedef struct
{
    vu16 cacheBlock;
    vu32 romBlock;
} SdcFetch;

static SdcFetch sCurrentFetch;

[[gnu::section(".vramhi.bss")]]
void* sdc_romBlockToCacheBlock[SDC_ROM_BLOCK_COUNT];

/// @brief Random generator state for random cache replacement.
static u32 sRandomState;

/// @brief The number of usable blocks in the regular cache. This can be less than the
///        total number of cache blocks when some blocks are permanently loaded.
static u32 sBlockCount;

/// @brief Maps sd cache blocks to rom blocks.
///        Indices below SDC_BLOCK_COUNT are regular cache blocks,
///        indices from SDC_BLOCK_COUNT on are extended (DSi) cache blocks.
[[gnu::section(".ewram.bss")]]
static u16 sCacheBlockToRomBlock[SDC_BLOCK_COUNT + SDC_EXT_MAX_BLOCK_COUNT];

/// @brief The number of extended cache blocks in use. Zero when the extended cache is disabled.
static u32 sExtBlockCount;

// Fill unused slots before replacing any resident asset. Separate cursors
// keep the extended pool independent of the permanent patch area.
static u32 sNextRegularBlock;
static u32 sNextExtendedBlock;

/// @brief Returns a pointer to the data of the given cache block.
static inline u8* getCacheBlockData(u32 cacheBlock)
{
    if (cacheBlock < SDC_BLOCK_COUNT)
    {
        return &sdc_cache[cacheBlock][0];
    }

    return (u8*)(SDC_EXT_BASE_ADDRESS + (cacheBlock - SDC_BLOCK_COUNT) * SDC_BLOCK_SIZE);
}

/// @brief Checks whether the given pointer lies in the regular (non-extended) cache.
static inline bool isRegularCachePointer(const void* data)
{
    return (u32)data >= (u32)&sdc_cache[0][0] && (u32)data < (u32)&sdc_cache[SDC_BLOCK_COUNT][0];
}

/// @brief Returns the index of the cache block the given pointer lies in.
static inline u32 getCacheBlockIndex(const void* data)
{
    if (isRegularCachePointer(data))
    {
        return ((u32)data - (u32)&sdc_cache[0][0]) / SDC_BLOCK_SIZE;
    }

    return SDC_BLOCK_COUNT + ((u32)data - SDC_EXT_BASE_ADDRESS) / SDC_BLOCK_SIZE;
}

/// @brief Converts an ordinal in the range of replaceable blocks to a cache block index.
static inline u32 replaceableOrdinalToCacheBlock(u32 ordinal)
{
    if (ordinal < sBlockCount)
    {
        return ordinal;
    }

    return ordinal - sBlockCount + SDC_BLOCK_COUNT;
}


static u32 sTabuLevel;
static u32 sTabuBlocks[2];
vu32 gSdCacheIrqForbiddenRomBlockReplacementRange;

static DWORD sClusterTable[512];

// temporarily
extern FIL gFile;

/// @brief Returns a cache block to replace.
/// @return The index of the cache block to replace.
static u32 getBlockToReplace(void)
{
    if (sNextRegularBlock < sBlockCount)
    {
        return sNextRegularBlock++;
    }
    if (sNextExtendedBlock < sExtBlockCount)
    {
        return SDC_BLOCK_COUNT + sNextExtendedBlock++;
    }

    // Once full, retain random replacement, but never remap a collision
    // onto another block still in use by an interrupted read.
    u32 capacity = sBlockCount + sExtBlockCount;
    u32 block;
    do
    {
        sRandomState = sRandomState * 1566083941u + 2531011u;
        u32 ordinal = ((sRandomState >> 16) * capacity) >> 16;
        block = replaceableOrdinalToCacheBlock(ordinal);
    } while ((sTabuLevel >= 1 && block == sTabuBlocks[0]) ||
             (sTabuLevel >= 2 && block == sTabuBlocks[1]));
    return block;
}

static bool isCurrentlyFetching(void)
{
    return sCurrentFetch.cacheBlock != SDC_BLOCK_INVALID;
}

static void finishFetch()
{
    sCacheBlockToRomBlock[sCurrentFetch.cacheBlock] = sCurrentFetch.romBlock;
    sdc_romBlockToCacheBlock[sCurrentFetch.romBlock] = getCacheBlockData(sCurrentFetch.cacheBlock);
    sCurrentFetch.romBlock = SDC_ROM_BLOCK_INVALID;
    sCurrentFetch.cacheBlock = SDC_BLOCK_INVALID;
    dc_drainWriteBuffer();
}

static u32 getSdSectorOfRomBlock(u32 romBlock)
{
    u32 romOffset = romBlock * SDC_BLOCK_SIZE;
    if (romOffset >= f_size(&gFile))
    {
        return 0;
    }

    FATFS* fs = gFile.obj.fs;
    u32* tbl = gFile.cltbl + 1;
    if (tbl[2] == 0)
    {
        return fs->database + (tbl[1] - 2) * fs->csize + (romOffset >> 9);
    }
    u32 csect = (UINT)(romOffset / 512 & (fs->csize - 1));
    u32 cshift = __builtin_ctz(fs->csize) + 9;
    u32 cl = (DWORD)(romOffset >> cshift);
    while (true)
    {
        u32 ncl = *tbl++;
        if (cl < ncl)
        {
            break;
        }
        cl -= ncl;
        tbl++;
    }
    u32 cluster = cl + *tbl - 2;
    u32 sector = fs->database + fs->csize * cluster;
    sector += csect;
    return sector;
}

static void fillOutOfBoundsCacheBlock(u32 romBlock, u32 cacheBlock)
{
    u32 romSize = f_size(&gFile);
    u32 powerOf2RomSize = romSize < 0x100000 ? 0x100000 : (1 << (32 - __builtin_clz(romSize - 1)));
    if (romBlock * SDC_BLOCK_SIZE < powerOf2RomSize)
    {
        memset(getCacheBlockData(cacheBlock), 0xFF, SDC_BLOCK_SIZE);
    }
    else
    {
        for (u32 i = 0; i < SDC_BLOCK_SIZE; i += 4)
        {
            u32 address = romBlock * SDC_BLOCK_SIZE + i;
            u32 oobValue = (address >> 1) & 0xFFFF;
            *(u32 *)(getCacheBlockData(cacheBlock) + i) = oobValue | ((oobValue + 1) << 16);
        }
    }

    sCacheBlockToRomBlock[cacheBlock] = romBlock;
    sdc_romBlockToCacheBlock[romBlock] = getCacheBlockData(cacheBlock);
    dc_drainWriteBuffer();
}

/// @brief Loads a rom block to the given buffer.
/// @param romBlock Rom block index to load.
/// @param dst The destination buffer.
static void* loadRomBlock(u32 romBlock, u32 cacheBlock)
{
    u32 sector = getSdSectorOfRomBlock(romBlock);

    u32 irqs = fs_waitForCompletionOfCurrentTransaction(true);
    if (isCurrentlyFetching())
    {
        finishFetch();
    }

    void* currentCacheBlock = sdc_romBlockToCacheBlock[romBlock];
    if (currentCacheBlock)
    {
        arm_restoreIrqs(irqs);
        return currentCacheBlock;
    }

    if (cacheBlock == SDC_BLOCK_INVALID)
    {
        cacheBlock = getBlockToReplace();
        if ((arm_getCpsr() & 0x1F) == 0x12)
        {
            u32 forbiddenReplacementRange = gSdCacheIrqForbiddenRomBlockReplacementRange;
            if (forbiddenReplacementRange != 0)
            {
                u32 forbiddenReplacementRangeStart = forbiddenReplacementRange & 0xFFFF;
                u32 forbiddenReplacementRangeEnd = forbiddenReplacementRange >> 16;
                while (true)
                {
                    u32 oldRomBlock = sCacheBlockToRomBlock[cacheBlock];
                    if (oldRomBlock == SDC_ROM_BLOCK_INVALID ||
                        !(forbiddenReplacementRangeStart <= oldRomBlock && oldRomBlock < forbiddenReplacementRangeEnd))
                    {
                        break;
                    }
                    cacheBlock = getBlockToReplace();
                }
            }
        }
    }
    u32 oldRomBlock = sCacheBlockToRomBlock[cacheBlock];
    if (oldRomBlock != SDC_ROM_BLOCK_INVALID)
    {
        sdc_romBlockToCacheBlock[oldRomBlock] = NULL;
        sCacheBlockToRomBlock[cacheBlock] = SDC_ROM_BLOCK_INVALID;
    }

    FsWaitToken waitToken;
    if (sector != 0)
    {
        fs_readCacheAlignedSectorsAsync(
            gFile.obj.fs->pdrv == DEV_FAT ? FS_DEVICE_DLDI : FS_DEVICE_DSI_SD,
            getCacheBlockData(cacheBlock), sector,
            SDC_BLOCK_SIZE / 512, &waitToken);
        sCurrentFetch.romBlock = romBlock;
        sCurrentFetch.cacheBlock = cacheBlock;
    }

    bool decreaseTabuLevel = false;
    if ((arm_getCpsr() & 0x1F) != 0x12 && sTabuLevel < 2)
    {
        sTabuBlocks[sTabuLevel++] = cacheBlock;
        decreaseTabuLevel = true;
    }

    arm_restoreIrqs(irqs);
    if (sector != 0)
    {
        irqs = fs_waitForCompletion(&waitToken, true);
        if (sCurrentFetch.romBlock == romBlock)
        {
            finishFetch();
        }
        arm_restoreIrqs(irqs);
    }
    else
    {
        fillOutOfBoundsCacheBlock(romBlock, cacheBlock);
    }

    if (decreaseTabuLevel)
    {
        sTabuLevel--;
    }

    return getCacheBlockData(cacheBlock);
}

extern void logAddress(u32 address);

const void* sdc_loadRomBlockDirect(u32 romAddress)
{
    vm_enableNestedIrqs();
    // logAddress(romAddress);
    u32 romBlock = ((romAddress << 7) >> 7) / SDC_BLOCK_SIZE;
    void* cacheBlock = loadRomBlock(romBlock, SDC_BLOCK_INVALID);
    vm_disableNestedIrqs();
    return cacheBlock;
}

void* sdc_loadRomBlockForPatching(u32 romAddress)
{
    u32 romBlock = ((romAddress << 7) >> 7) / SDC_BLOCK_SIZE;
    void* data = sdc_romBlockToCacheBlock[romBlock];
    // if not loaded at all yet, or not permanent
    if (!data || !isRegularCachePointer(data) || (u32)data < (u32)&sdc_cache[sBlockCount][0])
    {
        if (data)
        {
            // if already loaded, but not permanent, invalidate block
            sdc_romBlockToCacheBlock[romBlock] = NULL;
            sCacheBlockToRomBlock[getCacheBlockIndex(data)] = SDC_ROM_BLOCK_INVALID;
        }

        data = loadRomBlock(romBlock, --sBlockCount);
    }
    return (void*)((u32)data + (romAddress & SDC_BLOCK_MASK));
}

void sdc_init(void)
{
    sRandomState = 0xA512ED48; // initial random seed
    sBlockCount = SDC_BLOCK_COUNT;
    sExtBlockCount = 0;
    sNextRegularBlock = 0;
    sNextExtendedBlock = 0;
    for (u32 i = 0; i < SDC_ROM_BLOCK_COUNT; i++)
    {
        sdc_romBlockToCacheBlock[i] = NULL;
    }
    for (u32 i = 0; i < SDC_BLOCK_COUNT + SDC_EXT_MAX_BLOCK_COUNT; i++)
    {
        sCacheBlockToRomBlock[i] = SDC_ROM_BLOCK_INVALID;
    }

    sCurrentFetch.cacheBlock = SDC_BLOCK_INVALID;
    sCurrentFetch.romBlock = SDC_ROM_BLOCK_INVALID;
    gSdCacheIrqForbiddenRomBlockReplacementRange = 0;
    sTabuLevel = 0;
    sTabuBlocks[0] = SDC_BLOCK_INVALID;
    sTabuBlocks[1] = SDC_BLOCK_INVALID;
    gIrqYieldingEnabled = true;

    sClusterTable[0] = sizeof(sClusterTable) / sizeof(DWORD);
    gFile.cltbl = sClusterTable;
    u32 result = f_lseek(&gFile, CREATE_LINKMAP);
    if (result != FR_OK)
    {
        logAddress(0xDEADBEEF);
        logAddress(result);
    }
}

void sdc_enableExtendedCache(u32 blockCount)
{
    if (blockCount > SDC_EXT_MAX_BLOCK_COUNT)
    {
        blockCount = SDC_EXT_MAX_BLOCK_COUNT;
    }

    sExtBlockCount = blockCount;
}

bool sdc_prefetchRange(u32 firstBlock, u32 blockCount)
{
    if (firstBlock >= SDC_ROM_BLOCK_COUNT || blockCount > SDC_ROM_BLOCK_COUNT - firstBlock ||
        firstBlock + blockCount > f_size(&gFile) / SDC_BLOCK_SIZE)
    {
        return false;
    }

    u32 end = firstBlock + blockCount;
    while (firstBlock < end)
    {
        if (sdc_romBlockToCacheBlock[firstBlock])
        {
            firstBlock++;
            continue;
        }
        if (sNextExtendedBlock >= sExtBlockCount)
            return false;

        u32 count = 1;
        while (firstBlock + count < end && count < sExtBlockCount - sNextExtendedBlock &&
               !sdc_romBlockToCacheBlock[firstBlock + count])
        {
            count++;
        }

        // Let FatFs handle fragmented files. Publish pages only after a full read.
        u32 slot = SDC_BLOCK_COUNT + sNextExtendedBlock;
        UINT bytes = count * SDC_BLOCK_SIZE;
        UINT bytesRead;
        if (f_lseek(&gFile, firstBlock * SDC_BLOCK_SIZE) != FR_OK ||
            f_read(&gFile, getCacheBlockData(slot), bytes, &bytesRead) != FR_OK ||
            bytesRead != bytes)
        {
            return false;
        }
        for (u32 i = 0; i < count; i++)
        {
            sCacheBlockToRomBlock[slot + i] = firstBlock + i;
            sdc_romBlockToCacheBlock[firstBlock + i] = getCacheBlockData(slot + i);
        }
        sNextExtendedBlock += count;
        firstBlock += count;
    }
    return true;
}
