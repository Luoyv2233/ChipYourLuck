#ifndef INC_STORAGE_FLASH_STORAGE
#define INC_STORAGE_FLASH_STORAGE
#include "board.h"
#include "drivers/nvmctrl.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>


// storage types will continue to add more over time
#define NUM_FLASH_STORAGE_TYPES 3U
#define NUM_SUPPORTED_REPEAT_SEQUENCE_NUMS 4U

#define NUM_FLASH_BLOCKS (NVM_STORAGE_SIZE / NVM_BLOCK_SIZE)

#define FLASH_PAGES_PER_BLOCK (NVM_BLOCK_SIZE / FLASH_PAGE_SIZE)

#define FLASH_METADATA_PAGES_PER_BLOCK 1U

#define FLASH_DATA_PAGES_PER_BLOCK                                             \
  (FLASH_PAGES_PER_BLOCK - FLASH_METADATA_PAGES_PER_BLOCK)

#define FLASH_BLOCK_DATA_SIZE (FLASH_DATA_PAGES_PER_BLOCK * FLASH_PAGE_SIZE)

#define FLASH_MAX_PAYLOAD_SIZE                                                 \
  (FLASH_BLOCK_DATA_SIZE - sizeof(FlashRecordHeader))

typedef struct {
  uint32_t newestSequenceNum[NUM_FLASH_STORAGE_TYPES];
  uintptr_t newestAddress[NUM_FLASH_STORAGE_TYPES]
                         [NUM_SUPPORTED_REPEAT_SEQUENCE_NUMS];
} FlashRecordIndex;

extern FlashRecordIndex currentFlashRecordLocation;

typedef enum : uint8_t {
  FLASH_STORAGE_TYPE_SETTINGS,
  FLASH_STORAGE_TYPE_GAME_HISTORY,
  FLASH_STORAGE_TYPE_IMAGE
} RecordType;

typedef enum : uint8_t {
  FLASH_BLOCK_STATE_WRITEABLE,
  FLASH_BLOCK_STATE_FULL,
  FLASH_BLOCK_STATE_EMPTY,
  FLASH_BLOCK_STATE_RECLAIMABLE,
  FLASH_BLOCK_STATE_CORRUPTED,
  FLASH_BLOCK_STATE_VALID_DATA
} FlashBlockState;

// flash block meta data
typedef struct {
  uint32_t magicNumber;
  uint32_t generationNumber;
  uint32_t checkSum;
} FlashBlockMetaData;

// flash block struct
typedef struct {
  uint32_t blockAddress;
  uint32_t generationNumber;
  uint32_t numFreePages;
  uint32_t numLivePages;
  uint32_t numStalePages;
  uint32_t numInvalidPages;
  FlashBlockState blockState;
} FlashBlock;

// flash page state struct
typedef enum : uint8_t {
  FLASH_STATE_ERASED,
  FLASH_STATE_LIVE,
  FLASH_STATE_STALE,
  FLASH_STATE_INVALID,
  FLASH_STATE_RESERVED
} FlashState;

// flash record
typedef struct {
  uintptr_t flashRecordAddress;
  uint32_t flashRecordSize;
  FlashState flashRecordState;
} FlashRecord;

// header struct for flash storage
typedef struct {
  uint32_t magic;
  uint32_t sequenceNumber;
  uint32_t checksum;
  uint16_t payloadLength;
  uint8_t version;
  RecordType storageType;
} FlashRecordHeader;

_Static_assert(NVM_STORAGE_START % NVM_BLOCK_SIZE == 0,
               "Storage start must be block aligned");

_Static_assert(NVM_STORAGE_END - NVM_STORAGE_START == NVM_STORAGE_SIZE,
               "Storage boundaries must match storage size");

_Static_assert(NVM_STORAGE_SIZE % NVM_BLOCK_SIZE == 0,
               "Storage size must be a multiple of block size");

_Static_assert(NVM_BLOCK_SIZE % FLASH_PAGE_SIZE == 0,
               "Block size must be a multiple of page size");

_Static_assert(NUM_FLASH_BLOCKS >= 2,
               "Garbage collection requires at least two blocks");

_Static_assert(sizeof(FlashBlockMetaData) <=
                   FLASH_METADATA_PAGES_PER_BLOCK * FLASH_PAGE_SIZE,
               "Block metadata exceeds reserved page space");

_Static_assert(FLASH_METADATA_PAGES_PER_BLOCK < FLASH_PAGES_PER_BLOCK,
               "Block must contain at least one data page");

_Static_assert(sizeof(FlashBlockMetaData) == 12,
               "Flash block metadata must be 12 bytes");

_Static_assert(FLASH_MAX_PAYLOAD_SIZE <= UINT16_MAX,
               "Maximum payload exceeds header length field");

_Static_assert(sizeof(FlashRecordHeader) == 16,
               "Flash record header must be 16 bytes");

typedef struct {
  uint8_t Flash_Storage_Settings_Versions;
  uint8_t Flash_Storage_Game_History_Versions;
  uint8_t Flash_Storage_Image_Versions;
} FlashVersionSetting;

extern FlashVersionSetting flashVersionSettings;

bool flash_check_check_sum(const FlashRecordHeader *record, const uint8_t *data,
                           uint32_t length);

uint32_t flash_find_required_num_pages(FlashRecordHeader *record);

uintptr_t flash_find_free_pages(uint32_t numPages, uint32_t blockIndex);

bool flash_write_record(const uint8_t *payloadAddress,
                        const uint32_t payloadLength,
                        const RecordType recordType, const uint32_t blockIndex);

bool test_flash_write_record(const uint8_t *payloadAddress,
                             const uint32_t payloadLength,
                             const RecordType recordType,
                             const uint32_t blockIndex);

bool flash_read_record(const uint32_t recordAddress, uint8_t *buffer,
                       uint32_t buffCap, uint32_t *bytesRead);

bool flash_read_record_header(const uint32_t recordAddress,
                              FlashRecordHeader *header);

bool flash_read_latest_record(RecordType recordType, uint8_t *buffer,
                              uint32_t buffCap, uint32_t *bytesRead);

bool flash_storage_analyze_block(FlashRecord *flashRecordPtr, uint32_t capacity,
                                 uint32_t *len, uint32_t blockAddress);

uintptr_t flash_find_record(RecordType recordType, uint32_t *sequenceNum);

uint32_t flash_get_version_num(RecordType recordType);

bool flash_check_valid_version_num(RecordType recordType, uint32_t versionNum);

uintptr_t flash_get_block_address(uint32_t blockIndex);

bool flash_read_block_metadata(uint32_t blockIndex,
                               FlashBlockMetaData *flashBlockMetaData,
                               FlashBlockState *flashBlockState);

bool flash_write_block_metadata(uint32_t blockIndex, uint32_t generationNumber);

bool flash_update_block_info(uint32_t blockIndex, FlashBlock *flashBlock);

bool flash_storage_init(FlashBlock *flashBlockPtr, uint32_t capacity);

bool flash_storage_initialize(void);

bool flash_storage_write(const uint8_t *payloadAddress, uint32_t payloadLength,
                         RecordType recordType);

uint32_t flash_select_block(uint32_t numPages);

bool flash_activate_block(uint32_t blockIndex);

uint32_t flash_select_gc_victim(uint32_t numPages);

uint32_t flash_select_gc_destination(void);

bool flash_garbage_collect(uint32_t numPages);

#endif /* INC_STORAGE_FLASH_STORAGE */
