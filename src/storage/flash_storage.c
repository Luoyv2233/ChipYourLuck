#include "storage/flash_storage.h"

#include "drivers/nvmctrl.h"

#include "crc32.h"

#define FLASH_VALID_RECORD 0x46535652    // FSVR
#define FLASH_VALID_BLOCK 0x46535642     // FSVB
#define FLASH_VALID_GC_BLOCK 0x46534743U // FSGC

typedef struct {
  FlashBlockMetaData base;
  uint32_t victimBlockIndex;
  uint32_t victimGeneration;
  uint32_t copiedPages;
  uint32_t copiedCRC;
} FlashMigrationMetaData;

_Static_assert(sizeof(FlashBlockMetaData) == 12U, "Unexpected metadata layout");
_Static_assert(sizeof(FlashMigrationMetaData) == 28U,
               "Unexpected GC metadata layout");
_Static_assert(sizeof(FlashMigrationMetaData) <= FLASH_PAGE_SIZE,
               "GC metadata must fit in one page");
_Static_assert(FLASH_METADATA_PAGES_PER_BLOCK == 1U,
               "Expected one metadata page");
_Static_assert(NUM_FLASH_BLOCKS >= 2U, "GC needs an erased reserve");

static FlashBlock flashBlocks[NUM_FLASH_BLOCKS];
static bool storageInitialized = false;

#define CRC_VALID_NUMBER 0xFFFFFFFFU

// Macro for finding storage type settings
#define FLASH_REQUIRE_NEWEST_LIST(X, val)                                      \
  X(FLASH_STORAGE_TYPE_SETTINGS, val)                                          \
  X(FLASH_STORAGE_TYPE_IMAGE, val)

#define GENERATE_OR_CHAIN(item, val) (val) == (item) ||

#define IS_IN_FLASH_REQUIRE_NEWEST(val, list_macro)                            \
  (list_macro(GENERATE_OR_CHAIN,                                               \
              val) 0) // initalize flash storage version settings

FlashVersionSetting flashVersionSettings = {
    .Flash_Storage_Settings_Versions = FLASH_STORAGE_SETTINGS_VERSION,
    .Flash_Storage_Game_History_Versions = FLASH_STORAGE_GAME_HISTORY_VERSION,
    .Flash_Storage_Image_Versions = FLASH_STORAGE_IMAGE_VERSION};

// track the newest records across all committed blocks
FlashRecordIndex currentFlashRecordLocation;

static bool flash_is_valid_record_address(uintptr_t address) {
  if (address < NVM_STORAGE_START || address >= NVM_STORAGE_END) {
    return false;
  }

  if (address % FLASH_PAGE_SIZE != 0) {
    return false;
  }

  uint32_t blockOffset = (address - NVM_STORAGE_START) % NVM_BLOCK_SIZE;

  if (blockOffset < FLASH_METADATA_PAGES_PER_BLOCK * FLASH_PAGE_SIZE) {
    return false;
  }

  return true;
}

static uint32_t flash_crc32_update(uint32_t crc, const uint8_t *data,
                                   uint32_t length) {
  for (uint32_t i = 0; i < length; i++) {
    crc ^= data[i];
    for (uint32_t bit = 0; bit < 8; bit++) {
      crc = (crc >> 1) ^ ((crc & 1U) ? 0xEDB88320U : 0U);
    }
  }
  return crc;
}

static bool flash_calculate_record_crc(const FlashRecordHeader *record,
                                       const uint8_t *payload, uint32_t length,
                                       uint32_t *checksum) {
  if (record == NULL || payload == NULL || checksum == NULL ||
      record->payloadLength == 0 || length != record->payloadLength) {
    return false;
  }

  FlashRecordHeader header = *record;
  header.checksum = 0;

  uint32_t crc = flash_crc32_update(CRC_VALID_NUMBER, (const uint8_t *)&header,
                                    sizeof(header));
  crc = flash_crc32_update(crc, payload, length);
  *checksum = crc ^ CRC_VALID_NUMBER;
  return true;
}

bool flash_check_check_sum(const FlashRecordHeader *record, const uint8_t *data,
                           uint32_t length) {

  if (record == NULL || data == NULL || record->payloadLength == 0) {
    return false;
  }

  uint32_t headerSize = sizeof(FlashRecordHeader);
  uint32_t totalSize = headerSize + record->payloadLength;

  const uint8_t *payloadPtr = data;

  if (length == totalSize) {
    payloadPtr += headerSize;
  } else if (length != record->payloadLength) {
    return false;
  }

  uint32_t checksum = 0;
  return flash_calculate_record_crc(record, payloadPtr, record->payloadLength,
                                    &checksum) &&
         checksum == record->checksum;
}

uintptr_t flash_find_free_pages(uint32_t numPages, uint32_t blockIndex) {
  // make sure there is space in the defined region
  if (numPages > FLASH_DATA_PAGES_PER_BLOCK || numPages == 0) {
    return 0;
  }

  uintptr_t blockAddress = flash_get_block_address(blockIndex);

  if (blockAddress == UINT32_MAX) {
    return 0;
  }

  // analyze the block so erased continuation pages are not reused
  FlashRecord flashRecords[FLASH_PAGES_PER_BLOCK];
  uint32_t len = 0;

  if (!flash_storage_analyze_block(flashRecords, FLASH_PAGES_PER_BLOCK, &len,
                                   blockAddress)) {
    return 0;
  }

  // track the first address and the number of consecutive free pages
  uintptr_t startingAddress = 0;
  uint32_t consecutivePages = 0;

  // loop through each data page
  for (uint32_t pageIndex = FLASH_METADATA_PAGES_PER_BLOCK; pageIndex < len;
       pageIndex++) {
    // if page is not empty restart count
    if (flashRecords[pageIndex].flashRecordState != FLASH_STATE_ERASED) {
      consecutivePages = 0;
      startingAddress = 0;
      continue;
    }

    // if first free page store the starting address
    if (consecutivePages == 0) {
      startingAddress = flashRecords[pageIndex].flashRecordAddress;
    }

    consecutivePages++;

    // check if num of pages met
    if (consecutivePages == numPages) {
      return startingAddress;
    }
  }

  return 0;
}

uint32_t flash_find_required_num_pages(FlashRecordHeader *record) {
  // make sure the record exists
  if (record == NULL)
    return 0;

  // make sure it's a valid record
  if (record->magic != FLASH_VALID_RECORD || record->version == 0 ||
      record->sequenceNumber == 0) {
    return 0;
  }

  // get the payload size
  uint32_t payloadlength = record->payloadLength;

  // check if zero
  if (payloadlength == 0) {
    return 0;
  }

  // calculate the total size of the record
  uint32_t totalsize = sizeof(FlashRecordHeader) + payloadlength;

  if (totalsize > FLASH_BLOCK_DATA_SIZE) {
    return 0;
  }

  // return number of pages required forcing round up
  return ((totalsize + FLASH_PAGE_SIZE - 1) / FLASH_PAGE_SIZE);
}

static bool flash_block_is_committed(uint32_t blockIndex) {
  FlashBlockMetaData metaData;
  FlashBlockState blockState;

  // only allow normal record writes to committed blocks
  return flash_read_block_metadata(blockIndex, &metaData, &blockState) &&
         blockState == FLASH_BLOCK_STATE_VALID_DATA;
}

bool flash_write_record(const uint8_t *payloadAddress,
                        const uint32_t payloadLength,
                        const RecordType recordType,
                        const uint32_t blockIndex) {
  // make sure inputs are valid
  if (payloadAddress == NULL || payloadLength == 0 ||
      payloadLength > FLASH_MAX_PAYLOAD_SIZE ||
      !flash_check_valid_version_num(recordType,
                                     flash_get_version_num(recordType))) {
    return false;
  }

  // make sure the destination block has valid metadata
  if (!flash_block_is_committed(blockIndex)) {
    return false;
  }

  // calculate total size
  uint32_t totalSize = payloadLength + sizeof(FlashRecordHeader);

  // find the number of pages required rounding up
  uint32_t numPages = (totalSize + FLASH_PAGE_SIZE - 1) / FLASH_PAGE_SIZE;

  uint32_t startingAddress = flash_find_free_pages(numPages, blockIndex);

  if (startingAddress == 0) {
    // no valid starting address found at this block
    return false;
  }

  // find the sequence number
  uint32_t sequenceNumber = 0;

  // find the newest sequence number across all committed blocks
  flash_find_record(recordType, &sequenceNumber);

  if (sequenceNumber == UINT32_MAX)
    return false;

  sequenceNumber++;

  // get version number
  uint32_t versionNum = flash_get_version_num(recordType);

  // create header
  FlashRecordHeader record = {.magic = FLASH_VALID_RECORD,
                              .payloadLength = payloadLength,
                              .storageType = recordType,
                              .version = versionNum,
                              .sequenceNumber = sequenceNumber,
                              .checksum = 0};

  // calculate checksum before populating the buffer
  if (!flash_calculate_record_crc(&record, payloadAddress, payloadLength,
                                  &record.checksum)) {
    return false;
  }

  // calculate the required buffSize
  uint32_t buffSize = sizeof(FlashRecordHeader) + payloadLength;

  // create buffer aligned to flash page size
  uint8_t buff[FLASH_PAGE_SIZE * numPages];

  // cast flash header to 1 byte pointer for easier manipulation

  const uint8_t *headerPtr = (const uint8_t *)&record;

  // populate the buffer with 0xFF or Data
  for (uint32_t bufferIndex = 0; bufferIndex < FLASH_PAGE_SIZE * numPages;
       bufferIndex++) {
    // if in the header range put the header data
    if (bufferIndex < sizeof(FlashRecordHeader)) {
      buff[bufferIndex] = headerPtr[bufferIndex];
      // if in the payload range headerindex < index < payloadlength
    } else if (bufferIndex >= sizeof(FlashRecordHeader) &&
               bufferIndex < buffSize) {
      buff[bufferIndex] =
          payloadAddress[bufferIndex - sizeof(FlashRecordHeader)];
    } else // if payloadlength < index < bufferSize (adding padding)
    {
      buff[bufferIndex] = 0xFF;
    }
  }

  // write the buffer to flash making sure to respect page boundaries
  // Program continuation pages first
  for (uint32_t pageIndex = 1; pageIndex < numPages; pageIndex++) {

    uint32_t offset = FLASH_PAGE_SIZE * pageIndex;
    uint32_t pageAddress = startingAddress + offset;

    if (!nvmctrl_write_page(pageAddress, &buff[offset], FLASH_PAGE_SIZE)) {
      return false;
    }
  }

  // Program the header-bearing page last
  if (!nvmctrl_write_page(startingAddress, buff, FLASH_PAGE_SIZE)) {
    return false;
  }

  // update the index now that the new record has been committed
  currentFlashRecordLocation.newestSequenceNum[recordType] = sequenceNumber;
  currentFlashRecordLocation.newestAddress[recordType][0] = startingAddress;
  for (uint32_t i = 1; i < NUM_SUPPORTED_REPEAT_SEQUENCE_NUMS; i++) {
    currentFlashRecordLocation.newestAddress[recordType][i] = 0;
  }

  return true;
}

bool test_flash_write_record(const uint8_t *payloadAddress,
                             const uint32_t payloadLength,
                             const RecordType recordType,
                             const uint32_t blockIndex) {
  // make sure inputs are valid
  if (payloadAddress == NULL || payloadLength == 0 ||
      payloadLength > FLASH_MAX_PAYLOAD_SIZE ||
      !flash_check_valid_version_num(recordType,
                                     flash_get_version_num(recordType))) {
    return false;
  }

  // make sure the destination block has valid metadata
  if (!flash_block_is_committed(blockIndex)) {
    return false;
  }

  // calculate total size
  uint32_t totalSize = payloadLength + sizeof(FlashRecordHeader);

  // find the number of pages required rounding up
  uint32_t numPages = (totalSize + FLASH_PAGE_SIZE - 1) / FLASH_PAGE_SIZE;

  // find the starting address of the free pages
  uint32_t startingAddress = flash_find_free_pages(numPages, blockIndex);

  if (startingAddress == 0) {
    // no valid starting address found
    return false;
  }

  // find the sequence number
  uint32_t sequenceNumber = 0;

  // find the newest sequence number across all committed blocks
  flash_find_record(recordType, &sequenceNumber);

  if (sequenceNumber == UINT32_MAX)
    return false;

  sequenceNumber++;

  // get version number
  uint32_t versionNum = flash_get_version_num(recordType);

  // create header
  FlashRecordHeader record = {.magic = FLASH_VALID_RECORD,
                              .payloadLength = payloadLength,
                              .storageType = recordType,
                              .version = versionNum,
                              .sequenceNumber = sequenceNumber,
                              .checksum = 0};

  // calculate checksum
  if (!flash_calculate_record_crc(&record, payloadAddress, payloadLength,
                                  &record.checksum)) {
    return false;
  }

  // calculate the required buffSize
  uint32_t buffSize = sizeof(FlashRecordHeader) + payloadLength;

  // create buffer aligned to flash page size
  uint8_t buff[FLASH_PAGE_SIZE * numPages];

  // cast flash header to 1 byte pointer for easier manipulation

  const uint8_t *headerPtr = (const uint8_t *)&record;

  // populate the buffer with 0xFF or Data
  for (uint32_t bufferIndex = 0; bufferIndex < FLASH_PAGE_SIZE * numPages;
       bufferIndex++) {
    // if in the header range put the header data
    if (bufferIndex < sizeof(FlashRecordHeader)) {
      buff[bufferIndex] = headerPtr[bufferIndex];
      // if in the payload range headerindex < index < payloadlength
    } else if (bufferIndex >= sizeof(FlashRecordHeader) &&
               bufferIndex < buffSize) {
      buff[bufferIndex] =
          payloadAddress[bufferIndex - sizeof(FlashRecordHeader)];
    } else // if payloadlength < index < bufferSize (adding padding)
    {
      buff[bufferIndex] = 0xFF;
    }
  }

  // write the buffer to flash making sure to respect page boundaries
  // Program continuation pages first
  for (uint32_t pageIndex = 1; pageIndex < numPages; pageIndex++) {

    uint32_t offset = FLASH_PAGE_SIZE * pageIndex;
    uint32_t pageAddress = startingAddress + offset;

    if (!nvmctrl_write_page(pageAddress, &buff[offset], FLASH_PAGE_SIZE)) {
      return false;
    }
  }

  // // Program the header-bearing page last
  // if (!nvmctrl_write_page(startingAddress, buff, FLASH_PAGE_SIZE)) {
  //   return false;
  // }

  return true;
}

bool flash_read_record(const uint32_t recordAddress, uint8_t *buffer,
                       uint32_t buffCap, uint32_t *bytesRead) {

  // validate the user provided buffer
  if (buffer == NULL || buffCap == 0 || bytesRead == NULL) {
    return false;
  }
  *bytesRead = 0;

  // validate the flash address
  if (!flash_is_valid_record_address(recordAddress)) {
    return false;
  }

  // read the header information
  FlashRecordHeader header;

  uint8_t *headerPtr = (uint8_t *)&header;

  if (!nvmctrl_read_flash(recordAddress, headerPtr, sizeof(header))) {
    return false;
  }

  // check if valid record
  if (header.magic != FLASH_VALID_RECORD ||
      !flash_check_valid_version_num(header.storageType, header.version) ||
      header.payloadLength == 0) {
    return false;
  }

  // find the number of pages to read
  uint32_t numPages = flash_find_required_num_pages(&header);

  uint32_t blockEnd =
      NVM_STORAGE_START +
      (((recordAddress - NVM_STORAGE_START) / NVM_BLOCK_SIZE) + 1) *
          NVM_BLOCK_SIZE;
  uint32_t availablePages = (blockEnd - recordAddress) / FLASH_PAGE_SIZE;

  if (numPages == 0 || numPages > availablePages) {
    return false;
  }

  // calculate total size of the record
  uint32_t totalsize = (sizeof(header) + header.payloadLength);

  // boundary check
  if (totalsize > blockEnd - recordAddress) {
    return false;
  }

  // ensure the user's buffer has enough capacity
  if (totalsize > buffCap) {
    return false;
  }

  // read the flash memory directly into the users buffer
  if (!nvmctrl_read_flash(recordAddress, buffer, totalsize)) {
    return false;
  };

  *bytesRead = totalsize;

  // return the checksum check
  return flash_check_check_sum(&header, buffer, totalsize);
}

bool flash_read_record_header(const uint32_t recordAddress,
                              FlashRecordHeader *header) {
  // validate the flash address
  if (!flash_is_valid_record_address(recordAddress)) {
    return false;
  }

  if (header == NULL) {
    return false;
  }

  uint8_t *headerPtr = (uint8_t *)header;

  if (!nvmctrl_read_flash(recordAddress, headerPtr, sizeof(*header))) {
    return false;
  }

  return true;
}

bool flash_read_latest_record(RecordType recordType, uint8_t *buffer,
                              uint32_t buffCap, uint32_t *bytesRead) {
  // check inputs
  if (buffer == NULL || bytesRead == NULL || buffCap == 0) {
    return false;
  }

  // reset bytes read for error checking
  *bytesRead = 0;

  uint32_t sequenceNum = 0;

  // find the newest record
  const uintptr_t recordAddress = flash_find_record(recordType, &sequenceNum);

  // check if an address exists
  if (recordAddress == 0) {
    return false;
  }

  // attempt to read the record also validates checksum too in the function
  return flash_read_record(recordAddress, buffer, buffCap, bytesRead);
}

uint32_t flash_get_version_num(RecordType recordType) {
  switch (recordType) {
  case FLASH_STORAGE_TYPE_SETTINGS: {
    return flashVersionSettings.Flash_Storage_Settings_Versions;
  }
  case FLASH_STORAGE_TYPE_GAME_HISTORY: {
    return flashVersionSettings.Flash_Storage_Game_History_Versions;
  }
  case FLASH_STORAGE_TYPE_IMAGE: {
    return flashVersionSettings.Flash_Storage_Image_Versions;
  }
  default: {
    return 0;
  }
  }
}

bool flash_check_valid_version_num(RecordType recordType, uint32_t versionNum) {
  if (versionNum == 0 || versionNum > UINT8_MAX) {
    return false;
  }

  switch (recordType) {
  case FLASH_STORAGE_TYPE_SETTINGS: {
    return (versionNum <= flashVersionSettings.Flash_Storage_Settings_Versions);
  }
  case FLASH_STORAGE_TYPE_GAME_HISTORY: {
    return (versionNum <=
            flashVersionSettings.Flash_Storage_Game_History_Versions);
  }
  case FLASH_STORAGE_TYPE_IMAGE: {
    return (versionNum <= flashVersionSettings.Flash_Storage_Image_Versions);
  }
  default: {
    return false;
  }
  }
}

bool flash_storage_analyze_block(FlashRecord *flashRecordPtr, uint32_t capacity,
                                 uint32_t *len, uint32_t blockAddress) {

  if (flashRecordPtr == NULL || len == NULL) {
    return false;
  }
  *len = 0;
  if (blockAddress < NVM_STORAGE_START || blockAddress >= NVM_STORAGE_END ||
      (blockAddress - NVM_STORAGE_START) % NVM_BLOCK_SIZE != 0 ||
      NVM_STORAGE_END - blockAddress < NVM_BLOCK_SIZE) {
    return false;
  }
  // create base address
  uint32_t base = blockAddress;

  // calculate the total number of user pages
  uint32_t totalPages = FLASH_PAGES_PER_BLOCK;

  if (capacity < totalPages) {
    return false;
  }

  // reset length
  *len = 0;

  // track record information
  uint32_t recordIndex = 0;
  FlashState recordState;
  uint32_t recordAddress;

  // track the highest sequence number for each storage type
  uint32_t sequenceNums[NUM_FLASH_STORAGE_TYPES] = {0};

  // populate the reserved metadata pages
  for (; recordIndex < FLASH_METADATA_PAGES_PER_BLOCK; recordIndex++) {
    FlashRecord record = {.flashRecordAddress =
                              base + (recordIndex * FLASH_PAGE_SIZE),
                          .flashRecordSize = FLASH_PAGE_SIZE,
                          .flashRecordState = FLASH_STATE_RESERVED};

    flashRecordPtr[recordIndex] = record;
  }

  // loop through each data page looking for headers
  for (uint32_t pageIndex = FLASH_METADATA_PAGES_PER_BLOCK;
       pageIndex < totalPages; pageIndex++) {
    // calculate the current address
    uint32_t currentPageAddress = base + (FLASH_PAGE_SIZE * pageIndex);

    // create header object
    FlashRecordHeader pageHeader;

    // populate the header object
    if (!flash_read_record_header(currentPageAddress, &pageHeader)) {
      // ERROR
      return false;
    }

    // validate the header
    if (pageHeader.magic != FLASH_VALID_RECORD ||
        !flash_check_valid_version_num(pageHeader.storageType,
                                       pageHeader.version) ||
        pageHeader.sequenceNumber == 0) {
      // set the record address
      recordAddress = currentPageAddress;

      // check for erased data
      recordState = FLASH_STATE_ERASED;

      // create a pointer for easy searching
      const uint8_t *flashPtr = (const uint8_t *)(uintptr_t)recordAddress;

      for (uint32_t i = 0; i < FLASH_PAGE_SIZE; i++) {
        if (flashPtr[i] != 0xFF) {
          recordState = FLASH_STATE_INVALID;
          break;
        }
      }

      // create record
      FlashRecord record = {.flashRecordAddress = recordAddress,
                            .flashRecordSize = FLASH_PAGE_SIZE,
                            .flashRecordState = recordState};

      // store the record information
      flashRecordPtr[recordIndex] = record;

      // increment the record index
      recordIndex++;
      // continue searching for more records
      continue;
    }

    // set recordAddress to this page address
    recordAddress = currentPageAddress;

    uint32_t totalRecordSize =
        pageHeader.payloadLength + sizeof(FlashRecordHeader);

    // check record does not span multiple blocks
    if (pageHeader.payloadLength == 0 ||
        totalRecordSize > FLASH_BLOCK_DATA_SIZE ||
        totalRecordSize > ((base + NVM_BLOCK_SIZE) - currentPageAddress)) {
      // create record
      FlashRecord record = {.flashRecordAddress = recordAddress,
                            .flashRecordSize = FLASH_PAGE_SIZE,
                            .flashRecordState = FLASH_STATE_INVALID};

      // store the record information
      flashRecordPtr[recordIndex] = record;

      // increment the record index
      recordIndex++;
      // continue searching for more records
      continue;
    }

    // checksum check
    if (!flash_check_check_sum(
            &pageHeader,
            (const uint8_t *)(uintptr_t)(recordAddress +
                                         sizeof(FlashRecordHeader)),
            pageHeader.payloadLength)) {
      // create record
      FlashRecord record = {.flashRecordAddress = recordAddress,
                            .flashRecordSize = FLASH_PAGE_SIZE,
                            .flashRecordState = FLASH_STATE_INVALID};
      // store record
      flashRecordPtr[recordIndex] = record;

      // increment the counter
      recordIndex++;

      continue;
    }

    // define default state
    recordState = FLASH_STATE_LIVE;

    // define how many pages to skip
    uint32_t numPagesSkip =
        (totalRecordSize + FLASH_PAGE_SIZE - 1) / FLASH_PAGE_SIZE;

    // track the newest sequence number for all record types
    if (sequenceNums[pageHeader.storageType] < pageHeader.sequenceNumber) {
      sequenceNums[pageHeader.storageType] = pageHeader.sequenceNumber;
    }

    // define the record
    FlashRecord record = {.flashRecordAddress = recordAddress,
                          .flashRecordSize = FLASH_PAGE_SIZE,
                          .flashRecordState = recordState};

    // set each page to the record
    for (uint32_t i = 0; i < numPagesSkip; i++) {
      flashRecordPtr[recordIndex++] = record;
    }

    // increment the page index while compensating for the loop adding one too
    pageIndex += (numPagesSkip - 1);
  }

  // loop through valid records again to mark older records stale
  // keep all records with the highest sequence number
  for (uint32_t pageIndex = FLASH_METADATA_PAGES_PER_BLOCK;
       pageIndex < recordIndex;) {
    FlashRecord *record = &flashRecordPtr[pageIndex];

    if (record->flashRecordState != FLASH_STATE_LIVE) {
      pageIndex++;
      continue;
    }

    // read the header once for each record
    FlashRecordHeader pageHeader;
    if (!flash_read_record_header(record->flashRecordAddress, &pageHeader)) {
      return false;
    }

    // find the number of pages belonging to the record
    uint32_t numPages = flash_find_required_num_pages(&pageHeader);
    if (numPages == 0 || numPages > recordIndex - pageIndex ||
        !flash_check_valid_version_num(pageHeader.storageType,
                                       pageHeader.version)) {
      return false;
    }

    // only mark older records stale if the type requires the newest record
    if (IS_IN_FLASH_REQUIRE_NEWEST(pageHeader.storageType,
                                   FLASH_REQUIRE_NEWEST_LIST) &&
        pageHeader.sequenceNumber < sequenceNums[pageHeader.storageType]) {
      for (uint32_t i = 0; i < numPages; i++) {
        flashRecordPtr[pageIndex + i].flashRecordState = FLASH_STATE_STALE;
      }
    }

    pageIndex += numPages;
  }

  // return the number of physical pages analyzed
  *len = recordIndex;

  return true;
}

uintptr_t flash_get_block_address(uint32_t blockIndex) {
  uint32_t numBlocks = NUM_FLASH_BLOCKS;

  if (blockIndex >= numBlocks) {
    return UINT32_MAX;
  }

  return NVM_STORAGE_START + (blockIndex * NVM_BLOCK_SIZE);
}

static bool flash_rebuild_record_index(void) {
  // build a new index before updating the current index
  FlashRecordIndex newIndex = {0};
  uint32_t numSequenceNums[NUM_FLASH_STORAGE_TYPES] = {0};
  bool indexOverflow[NUM_FLASH_STORAGE_TYPES] = {false};

  // loop through each block
  for (uint32_t blockIndex = 0; blockIndex < NUM_FLASH_BLOCKS; blockIndex++) {
    FlashBlockMetaData metaData;
    FlashBlockState blockState;

    if (!flash_read_block_metadata(blockIndex, &metaData, &blockState)) {
      return false;
    }

    // skip erased blocks and blocks that have not been committed
    if (blockState != FLASH_BLOCK_STATE_VALID_DATA) {
      continue;
    }

    // analyze the committed block
    FlashRecord flashRecords[FLASH_PAGES_PER_BLOCK];
    uint32_t len = 0;
    if (!flash_storage_analyze_block(flashRecords, FLASH_PAGES_PER_BLOCK, &len,
                                     flash_get_block_address(blockIndex))) {
      return false;
    }

    // loop through each live record only once
    for (uint32_t pageIndex = FLASH_METADATA_PAGES_PER_BLOCK; pageIndex < len;
         pageIndex++) {
      FlashRecord *record = &flashRecords[pageIndex];
      uintptr_t pageAddress =
          flash_get_block_address(blockIndex) + (pageIndex * FLASH_PAGE_SIZE);

      if (record->flashRecordState != FLASH_STATE_LIVE ||
          record->flashRecordAddress != pageAddress) {
        continue;
      }

      FlashRecordHeader header;
      if (!flash_read_record_header(pageAddress, &header) ||
          !flash_check_valid_version_num(header.storageType, header.version)) {
        return false;
      }

      // track the highest sequence number for every storage type
      uint32_t flashType = header.storageType;
      if (header.sequenceNumber > newIndex.newestSequenceNum[flashType]) {
        newIndex.newestSequenceNum[flashType] = header.sequenceNumber;
        numSequenceNums[flashType] = 0;
        indexOverflow[flashType] = false;

        // clear the previous newest addresses
        for (uint32_t i = 0; i < NUM_SUPPORTED_REPEAT_SEQUENCE_NUMS; i++) {
          newIndex.newestAddress[flashType][i] = 0;
        }
      }

      // skip records older than the highest sequence number
      if (header.sequenceNumber != newIndex.newestSequenceNum[flashType]) {
        continue;
      }

      // track repeated sequence numbers without writing past the array
      uint32_t index = numSequenceNums[flashType];
      if (index >= NUM_SUPPORTED_REPEAT_SEQUENCE_NUMS) {
        indexOverflow[flashType] = true;
        continue;
      }

      newIndex.newestAddress[flashType][index] = pageAddress;
      numSequenceNums[flashType]++;
    }
  }

  // only fail if the final highest sequence number exceeds capacity
  for (uint32_t i = 0; i < NUM_FLASH_STORAGE_TYPES; i++) {
    if (indexOverflow[i]) {
      return false;
    }
  }

  // update the current index once every committed block has been checked
  currentFlashRecordLocation = newIndex;
  return true;
}

uintptr_t flash_find_record(RecordType recordType, uint32_t *sequenceNumber) {
  if (sequenceNumber == NULL) {
    return 0;
  }

  // use zero to indicate no record and UINT32_MAX to indicate lookup failure
  *sequenceNumber = UINT32_MAX;
  if (!flash_check_valid_version_num(recordType,
                                     flash_get_version_num(recordType)) ||
      !flash_rebuild_record_index()) {
    return 0;
  }

  *sequenceNumber = currentFlashRecordLocation.newestSequenceNum[recordType];
  return currentFlashRecordLocation.newestAddress[recordType][0];
}

static bool blockHasData(uint32_t blockAddress) {
  const uint8_t *blockPtr = (const uint8_t *)(uintptr_t)blockAddress;
  for (uint32_t byteIndex = 0; byteIndex < NVM_BLOCK_SIZE; byteIndex++) {
    if (blockPtr[byteIndex] != 0xFF) {
      return true;
    }
  }
  return false;
}

static bool zero_metadata(FlashBlockMetaData *flashBlockMetaData) {
  if (flashBlockMetaData == NULL) {
    return false;
  }
  flashBlockMetaData->checkSum = 0;
  flashBlockMetaData->generationNumber = 0;
  flashBlockMetaData->magicNumber = 0;

  return true;
}

static bool flash_migration_metadata_valid(uint32_t blockIndex,
                                           FlashMigrationMetaData *migration) {
  uint32_t address = flash_get_block_address(blockIndex);
  if (address == UINT32_MAX || migration == NULL ||
      !nvmctrl_read_flash(address, (uint8_t *)migration, sizeof(*migration))) {
    return false;
  }
  uint32_t checksum = migration->base.checkSum;
  migration->base.checkSum = 0;
  uint32_t calculated =
      crc32_calculate((const uint8_t *)migration, sizeof(*migration));
  migration->base.checkSum = checksum;
  return migration->base.magicNumber == FLASH_VALID_GC_BLOCK &&
         checksum == calculated && migration->base.generationNumber != 0U &&
         migration->victimBlockIndex < NUM_FLASH_BLOCKS &&
         migration->victimBlockIndex != blockIndex &&
         migration->victimGeneration != 0U &&
         migration->victimGeneration < migration->base.generationNumber &&
         migration->copiedPages <= FLASH_DATA_PAGES_PER_BLOCK;
}

bool flash_read_block_metadata(uint32_t blockIndex,
                               FlashBlockMetaData *flashBlockMetaData,
                               FlashBlockState *flashBlockState) {
  if (flashBlockMetaData == NULL || flashBlockState == NULL) {
    return false;
  }

  uintptr_t blockAddress = flash_get_block_address(blockIndex);

  if (blockAddress == UINT32_MAX) {
    return false;
  }

  const uint8_t *blockMetaDataPtr = (const uint8_t *)blockAddress;

  bool hasData = false;

  // check for erased
  for (uint32_t byteIndex = 0; byteIndex < FLASH_PAGE_SIZE; byteIndex++) {
    if (blockMetaDataPtr[byteIndex] != 0xFF) {
      hasData = true;
      break;
    }
  }

  // check if whole block is empty
  if (!hasData) {
    if (!blockHasData(blockAddress)) {
      // assign empty if empty
      *flashBlockState = FLASH_BLOCK_STATE_EMPTY;
      zero_metadata(flashBlockMetaData);
      return true;
    } else {
      // assign corrupted for now
      *flashBlockState = FLASH_BLOCK_STATE_CORRUPTED;
      zero_metadata(flashBlockMetaData);
      return true;
    }
  }

  // find length of meta data
  uint32_t metaDataLength = sizeof(FlashBlockMetaData);

  // read meta data
  if (!nvmctrl_read_flash(blockAddress, (uint8_t *)flashBlockMetaData,
                          metaDataLength)) {
    return false;
  }

  // GC metadata must pass its own full-structure CRC.
  if (flashBlockMetaData->magicNumber == FLASH_VALID_GC_BLOCK) {
    FlashMigrationMetaData migration;
    // Read errors must not be confused with an invalid commit.
    if (!nvmctrl_read_flash(blockAddress, (uint8_t *)&migration,
                            sizeof(migration))) {
      return false;
    }
    uint32_t checksum = migration.base.checkSum;
    migration.base.checkSum = 0;
    uint32_t calculated =
        crc32_calculate((const uint8_t *)&migration, sizeof(migration));
    if (checksum != calculated ||
        migration.base.magicNumber != FLASH_VALID_GC_BLOCK ||
        migration.base.generationNumber == 0U ||
        migration.victimBlockIndex >= NUM_FLASH_BLOCKS ||
        migration.victimBlockIndex == blockIndex ||
        migration.victimGeneration == 0U ||
        migration.victimGeneration >= migration.base.generationNumber ||
        migration.copiedPages > FLASH_DATA_PAGES_PER_BLOCK) {
      *flashBlockState = FLASH_BLOCK_STATE_CORRUPTED;
      zero_metadata(flashBlockMetaData);
      return true;
    }
    *flashBlockState = FLASH_BLOCK_STATE_VALID_DATA;
    return true;
  }

  // validate legacy metadata

  // create a copy of the meta data and zero checksum
  FlashBlockMetaData metaDataCopy = {
      .checkSum = 0,
      .generationNumber = flashBlockMetaData->generationNumber,
      .magicNumber = flashBlockMetaData->magicNumber};

  // calc check sum
  uint32_t calcCheckSum =
      crc32_calculate((const uint8_t *)&metaDataCopy, metaDataLength);

  // check check sum & Magic Num
  if (calcCheckSum != flashBlockMetaData->checkSum ||
      flashBlockMetaData->magicNumber != FLASH_VALID_BLOCK ||
      flashBlockMetaData->generationNumber == 0) {
    *flashBlockState = FLASH_BLOCK_STATE_CORRUPTED;
    zero_metadata(flashBlockMetaData);
    return true;
  }

  // set valid data handle later state assignment down the line
  *flashBlockState = FLASH_BLOCK_STATE_VALID_DATA;
  return true;
}

bool flash_write_block_metadata(uint32_t blockIndex,
                                uint32_t generationNumber) {
  uintptr_t blockAddress = flash_get_block_address(blockIndex);

  if (blockAddress == UINT32_MAX || generationNumber == 0) {
    return false;
  }

  uint8_t metaDataPageBuff[FLASH_PAGE_SIZE];

  if (!nvmctrl_read_flash(blockAddress, metaDataPageBuff, FLASH_PAGE_SIZE)) {
    return false;
  }

  for (uint32_t i = 0; i < FLASH_PAGE_SIZE; i++) {
    if (metaDataPageBuff[i] != 0xFF) {
      return false;
    }
  }

  FlashBlockMetaData metaData;

  metaData.checkSum = 0;
  metaData.generationNumber = generationNumber;
  metaData.magicNumber = FLASH_VALID_BLOCK;

  uint32_t checksum =
      crc32_calculate((const uint8_t *)&metaData, sizeof(FlashBlockMetaData));

  metaData.checkSum = checksum;

  if (!nvmctrl_write_page(blockAddress, (const uint8_t *)&metaData,
                          sizeof(FlashBlockMetaData))) {
    return false;
  }

  FlashBlockMetaData metaDataCheck;
  FlashBlockState metaDataStateCheck;

  if (!flash_read_block_metadata(blockIndex, &metaDataCheck,
                                 &metaDataStateCheck)) {
    return false;
  }

  if (metaDataStateCheck != FLASH_BLOCK_STATE_VALID_DATA ||
      metaDataCheck.generationNumber != generationNumber) {
    return false;
  }

  return true;
}

static bool flash_metadata_erased(uint32_t blockIndex) {
  uintptr_t address = flash_get_block_address(blockIndex);
  if (address == UINT32_MAX)
    return false;
  const uint8_t *ptr = (const uint8_t *)address;
  for (uint32_t i = 0; i < FLASH_PAGE_SIZE; i++) {
    if (ptr[i] != 0xFFU)
      return false;
  }
  return true;
}

static bool flash_analyze_global(uint32_t blockIndex, FlashRecord *records) {
  uintptr_t address = flash_get_block_address(blockIndex);
  uint32_t len = 0;
  if (address == UINT32_MAX ||
      !flash_storage_analyze_block(records, FLASH_PAGES_PER_BLOCK, &len,
                                   address) ||
      len != FLASH_PAGES_PER_BLOCK) {
    return false;
  }
  for (uint32_t i = FLASH_METADATA_PAGES_PER_BLOCK; i < len; i++) {
    if (records[i].flashRecordState != FLASH_STATE_LIVE)
      continue;
    FlashRecordHeader header;
    if (!flash_read_record_header(records[i].flashRecordAddress, &header) ||
        !flash_check_valid_version_num(header.storageType, header.version)) {
      return false;
    }
    if (IS_IN_FLASH_REQUIRE_NEWEST(header.storageType,
                                   FLASH_REQUIRE_NEWEST_LIST) &&
        header.sequenceNumber <
            currentFlashRecordLocation.newestSequenceNum[header.storageType]) {
      records[i].flashRecordState = FLASH_STATE_STALE;
    }
  }
  return true;
}

bool flash_update_block_info(uint32_t blockIndex, FlashBlock *flashBlock) {
  if (blockIndex >= NUM_FLASH_BLOCKS || flashBlock == NULL)
    return false;
  FlashBlock result = {0};
  result.blockAddress = flash_get_block_address(blockIndex);
  FlashBlockMetaData metadata;
  if (!flash_read_block_metadata(blockIndex, &metadata, &result.blockState)) {
    return false;
  }
  if (result.blockState == FLASH_BLOCK_STATE_EMPTY) {
    result.numFreePages = FLASH_DATA_PAGES_PER_BLOCK;
  } else if (result.blockState == FLASH_BLOCK_STATE_VALID_DATA) {
    result.generationNumber = metadata.generationNumber;
    FlashRecord records[FLASH_PAGES_PER_BLOCK];
    if (!flash_analyze_global(blockIndex, records))
      return false;
    for (uint32_t i = FLASH_METADATA_PAGES_PER_BLOCK; i < FLASH_PAGES_PER_BLOCK;
         i++) {
      switch (records[i].flashRecordState) {
      case FLASH_STATE_ERASED:
        result.numFreePages++;
        break;
      case FLASH_STATE_LIVE:
        result.numLivePages++;
        break;
      case FLASH_STATE_STALE:
        result.numStalePages++;
        break;
      case FLASH_STATE_INVALID:
        result.numInvalidPages++;
        break;
      default:
        return false;
      }
    }
    if (result.numLivePages == 0U &&
        (result.numStalePages != 0U || result.numInvalidPages != 0U)) {
      result.blockState = FLASH_BLOCK_STATE_RECLAIMABLE;
    } else if (result.numFreePages == 0U) {
      result.blockState = FLASH_BLOCK_STATE_FULL;
    } else {
      result.blockState = FLASH_BLOCK_STATE_WRITEABLE;
    }
  } else if (result.blockState != FLASH_BLOCK_STATE_CORRUPTED) {
    return false;
  }
  *flashBlock = result;
  return true;
}

bool flash_storage_init(FlashBlock *flashBlockPtr, uint32_t capacity) {
  if (flashBlockPtr == NULL || capacity < NUM_FLASH_BLOCKS)
    return false;
  storageInitialized = false;
  if (!flash_rebuild_record_index())
    return false;
  for (uint32_t i = 0; i < NUM_FLASH_BLOCKS; i++) {
    if (!flash_update_block_info(i, &flashBlockPtr[i]))
      return false;
  }
  if (flashBlockPtr == flashBlocks) {
    uint32_t empty = 0;
    for (uint32_t i = 0; i < NUM_FLASH_BLOCKS; i++) {
      if (flashBlocks[i].blockState == FLASH_BLOCK_STATE_CORRUPTED)
        return false;
      if (flashBlocks[i].blockState == FLASH_BLOCK_STATE_EMPTY)
        empty++;
    }
    if (empty == 0U)
      return false;
    storageInitialized = true;
  }
  return true;
}

static uint32_t flash_next_generation(void) {
  uint32_t highest = 0;
  for (uint32_t i = 0; i < NUM_FLASH_BLOCKS; i++) {
    if (flashBlocks[i].generationNumber > highest)
      highest = flashBlocks[i].generationNumber;
  }
  return highest == UINT32_MAX ? 0U : highest + 1U;
}

uint32_t flash_select_block(uint32_t numPages) {
  if (!storageInitialized || numPages == 0U ||
      numPages > FLASH_DATA_PAGES_PER_BLOCK) {
    return UINT32_MAX;
  }
  for (uint32_t i = 0; i < NUM_FLASH_BLOCKS; i++) {
    if (flashBlocks[i].blockState == FLASH_BLOCK_STATE_WRITEABLE &&
        flashBlocks[i].numFreePages >= numPages &&
        flash_find_free_pages(numPages, i) != 0U) {
      return i;
    }
  }
  return UINT32_MAX;
}

bool flash_activate_block(uint32_t blockIndex) {
  if (!storageInitialized || blockIndex >= NUM_FLASH_BLOCKS ||
      flashBlocks[blockIndex].blockState != FLASH_BLOCK_STATE_EMPTY)
    return false;
  uint32_t empty = 0;
  for (uint32_t i = 0; i < NUM_FLASH_BLOCKS; i++) {
    if (flashBlocks[i].blockState == FLASH_BLOCK_STATE_EMPTY)
      empty++;
  }
  uint32_t generation = flash_next_generation();
  if (empty <= 1U || generation == 0U)
    return false;
  FlashBlockMetaData metadata;
  FlashBlockState state;
  if (!flash_read_block_metadata(blockIndex, &metadata, &state) ||
      state != FLASH_BLOCK_STATE_EMPTY) {
    storageInitialized = false;
    return false;
  }
  storageInitialized = false;
  if (!flash_write_block_metadata(blockIndex, generation))
    return false;
  return flash_storage_init(flashBlocks, NUM_FLASH_BLOCKS);
}

uint32_t flash_select_gc_victim(uint32_t numPages) {
  if (!storageInitialized || numPages == 0U ||
      numPages > FLASH_DATA_PAGES_PER_BLOCK) {
    return UINT32_MAX;
  }
  uint32_t selectedVictim = UINT32_MAX;
  uint32_t bestRecoverablePages = 0;
  uint32_t bestAvailablePages = 0;
  for (uint32_t i = 0; i < NUM_FLASH_BLOCKS; i++) {
    FlashBlock *block = &flashBlocks[i];
    if (block->blockState != FLASH_BLOCK_STATE_WRITEABLE &&
        block->blockState != FLASH_BLOCK_STATE_FULL &&
        block->blockState != FLASH_BLOCK_STATE_RECLAIMABLE)
      continue;
    uint32_t recoverable = block->numInvalidPages + block->numStalePages;
    if (recoverable == 0U || block->numLivePages > FLASH_DATA_PAGES_PER_BLOCK)
      continue;
    uint32_t available = FLASH_DATA_PAGES_PER_BLOCK - block->numLivePages;
    if (available < numPages)
      continue;
    if (recoverable > bestRecoverablePages ||
        (recoverable == bestRecoverablePages &&
         available > bestAvailablePages)) {
      selectedVictim = i;
      bestRecoverablePages = recoverable;
      bestAvailablePages = available;
    }
  }
  return selectedVictim;
}

uint32_t flash_select_gc_destination(void) {
  if (!storageInitialized)
    return UINT32_MAX;
  for (uint32_t i = 0; i < NUM_FLASH_BLOCKS; i++) {
    if (flashBlocks[i].blockState == FLASH_BLOCK_STATE_EMPTY)
      return i;
  }
  return UINT32_MAX;
}

static bool flash_relocate_record(uintptr_t recordAddress,
                                  uint32_t destinationBlockIndex) {
  if (!flash_is_valid_record_address(recordAddress) ||
      destinationBlockIndex >= NUM_FLASH_BLOCKS)
    return false;
  uint32_t sourceBlockIndex =
      (recordAddress - NVM_STORAGE_START) / NVM_BLOCK_SIZE;
  if (sourceBlockIndex == destinationBlockIndex ||
      !flash_block_is_committed(sourceBlockIndex) ||
      !flash_metadata_erased(destinationBlockIndex))
    return false;
  FlashRecordHeader header;
  if (!flash_read_record_header(recordAddress, &header) ||
      !flash_check_valid_version_num(header.storageType, header.version))
    return false;
  uint32_t numPages = flash_find_required_num_pages(&header);
  uintptr_t sourceEnd =
      flash_get_block_address(sourceBlockIndex) + NVM_BLOCK_SIZE;
  if (numPages == 0U || numPages > FLASH_DATA_PAGES_PER_BLOCK ||
      numPages * FLASH_PAGE_SIZE > sourceEnd - recordAddress)
    return false;
  uint32_t dataSize = sizeof(header) + header.payloadLength;
  const uint8_t *source = (const uint8_t *)recordAddress;
  if (!flash_check_check_sum(&header, source, dataSize))
    return false;
  uintptr_t destination =
      flash_find_free_pages(numPages, destinationBlockIndex);
  if (destination == 0U)
    return false;
  uint8_t pageBuffer[FLASH_PAGE_SIZE];
  // Continuation pages first, header last; never pass a flash pointer to the
  // writer.
  for (uint32_t i = 0; i < numPages; i++) {
    uint32_t offset = ((i + 1U) % numPages) * FLASH_PAGE_SIZE;
    uint32_t count = dataSize - offset;
    if (count > FLASH_PAGE_SIZE)
      count = FLASH_PAGE_SIZE;
    for (uint32_t j = 0; j < FLASH_PAGE_SIZE; j++)
      pageBuffer[j] = 0xFFU;
    if (!nvmctrl_read_flash(recordAddress + offset, pageBuffer, count) ||
        !nvmctrl_write_page(destination + offset, pageBuffer, FLASH_PAGE_SIZE))
      return false;
  }
  const uint8_t *copy = (const uint8_t *)destination;
  for (uint32_t i = 0; i < dataSize; i++) {
    if (copy[i] != source[i])
      return false;
  }
  return flash_check_check_sum(&header, copy, dataSize);
}

static bool flash_gc_copy_live_records(uint32_t victim, uint32_t destination) {
  if (victim >= NUM_FLASH_BLOCKS || destination >= NUM_FLASH_BLOCKS ||
      victim == destination || !flash_block_is_committed(victim))
    return false;
  FlashBlockMetaData metadata;
  FlashBlockState state;
  if (!flash_read_block_metadata(destination, &metadata, &state) ||
      state != FLASH_BLOCK_STATE_EMPTY)
    return false;
  FlashRecord records[FLASH_PAGES_PER_BLOCK];
  if (!flash_analyze_global(victim, records))
    return false;
  uint32_t copied = 0;
  uintptr_t base = flash_get_block_address(victim);
  for (uint32_t i = FLASH_METADATA_PAGES_PER_BLOCK; i < FLASH_PAGES_PER_BLOCK;
       i++) {
    if (records[i].flashRecordState != FLASH_STATE_LIVE ||
        records[i].flashRecordAddress != base + i * FLASH_PAGE_SIZE)
      continue;
    FlashRecordHeader header;
    if (!flash_read_record_header(records[i].flashRecordAddress, &header))
      return false;
    uint32_t pages = flash_find_required_num_pages(&header);
    if (pages == 0U || pages > FLASH_PAGES_PER_BLOCK - i ||
        pages > FLASH_DATA_PAGES_PER_BLOCK - copied ||
        !flash_relocate_record(records[i].flashRecordAddress, destination))
      return false;
    copied += pages;
  }
  return copied == flashBlocks[victim].numLivePages;
}

static bool flash_gc_verify_migration(uint32_t victim, uint32_t destination) {
  if (victim >= NUM_FLASH_BLOCKS || destination >= NUM_FLASH_BLOCKS ||
      victim == destination || !flash_metadata_erased(destination))
    return false;
  FlashRecord records[FLASH_PAGES_PER_BLOCK];
  uint32_t len = 0;
  if (!flash_storage_analyze_block(records, FLASH_PAGES_PER_BLOCK, &len,
                                   flash_get_block_address(destination)) ||
      len != FLASH_PAGES_PER_BLOCK)
    return false;
  uint32_t copied = flashBlocks[victim].numLivePages;
  if (copied > FLASH_DATA_PAGES_PER_BLOCK)
    return false;
  for (uint32_t i = 0; i < FLASH_DATA_PAGES_PER_BLOCK; i++) {
    FlashState expected = i < copied ? FLASH_STATE_LIVE : FLASH_STATE_ERASED;
    if (records[i + FLASH_METADATA_PAGES_PER_BLOCK].flashRecordState !=
        expected)
      return false;
  }
  return true;
}

static FlashMigrationMetaData flash_make_gc_metadata(uint32_t victim,
                                                     uint32_t victimGeneration,
                                                     uint32_t generation,
                                                     uint32_t copiedPages,
                                                     uint32_t copiedCRC) {
  FlashMigrationMetaData migration = {
      .base = {.magicNumber = FLASH_VALID_GC_BLOCK,
               .generationNumber = generation,
               .checkSum = 0U},
      .victimBlockIndex = victim,
      .victimGeneration = victimGeneration,
      .copiedPages = copiedPages,
      .copiedCRC = copiedCRC};
  migration.base.checkSum =
      crc32_calculate((const uint8_t *)&migration, sizeof(migration));
  return migration;
}

// The prefix is immutable until this block is erased. Later appends do not
// invalidate the migration evidence. CRC includes page padding.
static uint32_t flash_gc_prefix_crc(uint32_t blockIndex, uint32_t pages) {
  const uint8_t *data =
      (const uint8_t *)(flash_get_block_address(blockIndex) +
                        FLASH_METADATA_PAGES_PER_BLOCK * FLASH_PAGE_SIZE);
  return flash_crc32_update(CRC_VALID_NUMBER, data, pages * FLASH_PAGE_SIZE) ^
         CRC_VALID_NUMBER;
}

static bool flash_gc_prefix_valid(uint32_t destination,
                                  const FlashMigrationMetaData *migration) {
  return migration->copiedPages <= FLASH_DATA_PAGES_PER_BLOCK &&
         flash_gc_prefix_crc(destination, migration->copiedPages) ==
             migration->copiedCRC;
}

static bool flash_gc_commit(uint32_t victim, uint32_t destination,
                            uint32_t generation) {
  if (!flash_metadata_erased(destination))
    return false;
  uint32_t pages = flashBlocks[victim].numLivePages;
  FlashMigrationMetaData migration = flash_make_gc_metadata(
      victim, flashBlocks[victim].generationNumber, generation, pages,
      flash_gc_prefix_crc(destination, pages));
  if (!nvmctrl_write_page(flash_get_block_address(destination),
                          (const uint8_t *)&migration, sizeof(migration)))
    return false;
  FlashMigrationMetaData check;
  if (!flash_migration_metadata_valid(destination, &check))
    return false;
  const uint8_t *expected = (const uint8_t *)&migration;
  const uint8_t *actual = (const uint8_t *)&check;
  for (uint32_t i = 0; i < sizeof(migration); i++) {
    if (expected[i] != actual[i])
      return false;
  }
  return flash_gc_prefix_valid(destination, &check);
}

static bool flash_erase_reserved_block(uint32_t blockIndex) {
  uintptr_t address = flash_get_block_address(blockIndex);
  if (address == UINT32_MAX || !nvmctrl_erase_block(address))
    return false;
  FlashBlockMetaData metadata;
  FlashBlockState state;
  return flash_read_block_metadata(blockIndex, &metadata, &state) &&
         state == FLASH_BLOCK_STATE_EMPTY;
}

bool flash_garbage_collect(uint32_t numPages) {
  if (!storageInitialized || numPages == 0U ||
      numPages > FLASH_DATA_PAGES_PER_BLOCK)
    return false;
  uint32_t victim = flash_select_gc_victim(numPages);
  uint32_t destination = flash_select_gc_destination();
  uint32_t generation = flash_next_generation();
  if (victim == UINT32_MAX || destination == UINT32_MAX ||
      victim == destination || generation == 0U)
    return false;
  // Do not rebuild the index while both copies are committed.
  storageInitialized = false;
  if (!flash_gc_copy_live_records(victim, destination) ||
      !flash_gc_verify_migration(victim, destination) ||
      !flash_gc_commit(victim, destination, generation) ||
      !flash_erase_reserved_block(victim))
    return false;
  if (!flash_storage_init(flashBlocks, NUM_FLASH_BLOCKS))
    return false;
  if (flashBlocks[destination].blockState != FLASH_BLOCK_STATE_WRITEABLE ||
      flashBlocks[destination].numFreePages < numPages ||
      flash_find_free_pages(numPages, destination) == 0U) {
    storageInitialized = false;
    return false;
  }
  return true;
}

// ============================================================
// INTERRUPTED MIGRATION RECOVERY
// ============================================================

// Programming can only clear bits; a torn program or interrupted cleanup
// erase may leave some of the intended zero bits at one. Do not erase an
// unexplained corrupted block just because its metadata CRC failed.
static bool flash_matches_partial_program(const uint8_t *actual,
                                          const uint8_t *expected,
                                          uint32_t length) {
  for (uint32_t i = 0; i < length; i++) {
    if ((actual[i] & expected[i]) != expected[i])
      return false;
  }
  return true;
}

static bool flash_matches_erased(const uint8_t *actual, uint32_t length) {
  for (uint32_t i = 0; i < length; i++) {
    if (actual[i] != 0xFFU)
      return false;
  }
  return true;
}

static bool flash_matches_partial_metadata(uint32_t blockIndex,
                                           const uint8_t *expected,
                                           uint32_t length) {
  const uint8_t *actual = (const uint8_t *)flash_get_block_address(blockIndex);
  return length <= FLASH_PAGE_SIZE &&
         flash_matches_partial_program(actual, expected, length) &&
         flash_matches_erased(actual + length, FLASH_PAGE_SIZE - length);
}

// A normal activation commits metadata before writing any records. Its torn
// metadata can be discarded only if all data pages are still erased and the
// programmed bits match the expected activation generation.
static bool flash_matches_torn_activation(uint32_t blockIndex,
                                          uint32_t generation) {
  const uint8_t *data =
      (const uint8_t *)(flash_get_block_address(blockIndex) + FLASH_PAGE_SIZE);
  if (!flash_matches_erased(data, FLASH_BLOCK_DATA_SIZE))
    return false;
  FlashBlockMetaData expected = {.magicNumber = FLASH_VALID_BLOCK,
                                 .generationNumber = generation,
                                 .checkSum = 0U};
  expected.checkSum =
      crc32_calculate((const uint8_t *)&expected, sizeof(expected));
  return flash_matches_partial_metadata(blockIndex, (const uint8_t *)&expected,
                                        sizeof(expected));
}

// Reconstruct the exact packed image that GC would have copied from a still
// committed victim. Match programmed bits, including metadata if commitment
// was interrupted. Also works after a reset during scratch cleanup erase.
static bool flash_matches_torn_migration(uint32_t victim, uint32_t scratch,
                                         uint32_t victimGeneration,
                                         uint32_t generation) {
  FlashRecord records[FLASH_PAGES_PER_BLOCK];
  if (!flash_analyze_global(victim, records))
    return false;
  uintptr_t sourceBase = flash_get_block_address(victim);
  const uint8_t *actual =
      (const uint8_t *)(flash_get_block_address(scratch) + FLASH_PAGE_SIZE);
  uint32_t copied = 0;
  uint32_t crc = CRC_VALID_NUMBER;
  uint8_t expected[FLASH_PAGE_SIZE];
  for (uint32_t i = FLASH_METADATA_PAGES_PER_BLOCK; i < FLASH_PAGES_PER_BLOCK;
       i++) {
    if (records[i].flashRecordState != FLASH_STATE_LIVE ||
        records[i].flashRecordAddress != sourceBase + i * FLASH_PAGE_SIZE)
      continue;
    FlashRecordHeader header;
    uintptr_t address = records[i].flashRecordAddress;
    if (!flash_read_record_header(address, &header))
      return false;
    uint32_t pages = flash_find_required_num_pages(&header);
    if (pages == 0U || pages > FLASH_PAGES_PER_BLOCK - i ||
        pages > FLASH_DATA_PAGES_PER_BLOCK - copied)
      return false;
    uint32_t size = sizeof(header) + header.payloadLength;
    for (uint32_t page = 0; page < pages; page++) {
      uint32_t offset = page * FLASH_PAGE_SIZE;
      uint32_t count = size - offset;
      if (count > FLASH_PAGE_SIZE)
        count = FLASH_PAGE_SIZE;
      for (uint32_t j = 0; j < FLASH_PAGE_SIZE; j++)
        expected[j] = 0xFFU;
      if (!nvmctrl_read_flash(address + offset, expected, count) ||
          !flash_matches_partial_program(actual + copied * FLASH_PAGE_SIZE,
                                         expected, FLASH_PAGE_SIZE))
        return false;
      crc = flash_crc32_update(crc, expected, FLASH_PAGE_SIZE);
      copied++;
    }
  }
  if (!flash_matches_erased(actual + copied * FLASH_PAGE_SIZE,
                            (FLASH_DATA_PAGES_PER_BLOCK - copied) *
                                FLASH_PAGE_SIZE))
    return false;
  FlashMigrationMetaData expectedMeta = flash_make_gc_metadata(
      victim, victimGeneration, generation, copied, crc ^ CRC_VALID_NUMBER);
  return flash_matches_partial_metadata(scratch, (const uint8_t *)&expectedMeta,
                                        sizeof(expectedMeta));
}

// For a damaged old victim named by the latest commit, reject any surviving
// valid record that is neither superseded nor represented in a committed block.
// This is a conservative extra guard, not a general media-corruption repair.
static bool flash_recovery_source_accounted_for(uint32_t victim) {
  FlashRecord sourceRecords[FLASH_PAGES_PER_BLOCK];
  uint32_t len = 0;
  uintptr_t sourceBase = flash_get_block_address(victim);
  if (!flash_storage_analyze_block(sourceRecords, FLASH_PAGES_PER_BLOCK, &len,
                                   sourceBase) ||
      len != FLASH_PAGES_PER_BLOCK)
    return false;
  for (uint32_t i = FLASH_METADATA_PAGES_PER_BLOCK; i < len; i++) {
    FlashRecord *record = &sourceRecords[i];
    if ((record->flashRecordState != FLASH_STATE_LIVE &&
         record->flashRecordState != FLASH_STATE_STALE) ||
        record->flashRecordAddress != sourceBase + i * FLASH_PAGE_SIZE)
      continue;
    FlashRecordHeader header;
    if (!flash_read_record_header(record->flashRecordAddress, &header))
      return false;
    // The local analyzer has already validated type, bounds and CRC.
    if (IS_IN_FLASH_REQUIRE_NEWEST(header.storageType,
                                   FLASH_REQUIRE_NEWEST_LIST) &&
        header.sequenceNumber <
            currentFlashRecordLocation.newestSequenceNum[header.storageType])
      continue;
    bool matched = false;
    uint32_t size = sizeof(header) + header.payloadLength;
    const uint8_t *source = (const uint8_t *)record->flashRecordAddress;
    for (uint32_t b = 0; b < NUM_FLASH_BLOCKS && !matched; b++) {
      if (b == victim)
        continue;
      FlashBlockMetaData metadata;
      FlashBlockState state;
      if (!flash_read_block_metadata(b, &metadata, &state))
        return false;
      if (state != FLASH_BLOCK_STATE_VALID_DATA)
        continue;
      FlashRecord records[FLASH_PAGES_PER_BLOCK];
      uint32_t n = 0;
      uintptr_t base = flash_get_block_address(b);
      if (!flash_storage_analyze_block(records, FLASH_PAGES_PER_BLOCK, &n,
                                       base) ||
          n != FLASH_PAGES_PER_BLOCK)
        return false;
      for (uint32_t j = FLASH_METADATA_PAGES_PER_BLOCK; j < n; j++) {
        if ((records[j].flashRecordState != FLASH_STATE_LIVE &&
             records[j].flashRecordState != FLASH_STATE_STALE) ||
            records[j].flashRecordAddress != base + j * FLASH_PAGE_SIZE)
          continue;
        FlashRecordHeader other;
        if (!flash_read_record_header(records[j].flashRecordAddress, &other))
          return false;
        if (other.payloadLength != header.payloadLength ||
            other.checksum != header.checksum)
          continue;
        const uint8_t *copy = (const uint8_t *)records[j].flashRecordAddress;
        uint32_t k = 0;
        for (; k < size; k++)
          if (source[k] != copy[k])
            break;
        if (k == size) {
          matched = true;
          break;
        }
      }
    }
    if (!matched)
      return false;
  }
  return true;
}

// Run only at startup or explicit recovery, with exclusive flash access.
// Assumes interruption affects only the addressed program/erase operation;
// arbitrary corruption is outside this transaction protocol's guarantees.
static bool flash_recover_migration(void) {
  FlashBlockMetaData metadata[NUM_FLASH_BLOCKS];
  FlashBlockState states[NUM_FLASH_BLOCKS];
  uint32_t newest = UINT32_MAX;
  uint32_t generation = 0;
  bool generationTie = false;
  for (uint32_t i = 0; i < NUM_FLASH_BLOCKS; i++) {
    if (!flash_read_block_metadata(i, &metadata[i], &states[i]))
      return false;
    if (states[i] != FLASH_BLOCK_STATE_VALID_DATA)
      continue;
    if (metadata[i].generationNumber > generation) {
      generation = metadata[i].generationNumber;
      newest = i;
      generationTie = false;
    } else if (metadata[i].generationNumber == generation) {
      generationTie = true;
    }
  }
  if (generationTie)
    return false;

  // Resolve the latest committed migration BEFORE rebuilding the record index.
  // The source may still have all its records, including repeated sequences.
  if (newest != UINT32_MAX &&
      metadata[newest].magicNumber == FLASH_VALID_GC_BLOCK) {
    FlashMigrationMetaData migration;
    if (!flash_migration_metadata_valid(newest, &migration))
      return false;
    uint32_t victim = migration.victimBlockIndex;
    if (states[victim] != FLASH_BLOCK_STATE_EMPTY) {
      if (!flash_gc_prefix_valid(newest, &migration))
        return false;
      if (states[victim] == FLASH_BLOCK_STATE_VALID_DATA) {
        // Never erase a reused block with a different generation.
        if (metadata[victim].generationNumber != migration.victimGeneration)
          return false;
      } else if (states[victim] == FLASH_BLOCK_STATE_CORRUPTED) {
        // The incomplete old erase (or a later torn reuse of its reserve)
        // may have damaged metadata. Check remaining valid records first.
        if (!flash_rebuild_record_index() ||
            !flash_recovery_source_accounted_for(victim))
          return false;
      } else {
        return false;
      }
      if (!flash_erase_reserved_block(victim))
        return false;
      states[victim] = FLASH_BLOCK_STATE_EMPTY;
    }
  }

  // Any uncommitted candidate must be consistent with an interrupted copy or
  // activation. At most one in-progress operation is possible in this design.
  uint32_t scratch = UINT32_MAX;
  for (uint32_t i = 0; i < NUM_FLASH_BLOCKS; i++) {
    if (states[i] != FLASH_BLOCK_STATE_CORRUPTED)
      continue;
    if (scratch != UINT32_MAX)
      return false;
    scratch = i;
  }
  if (scratch != UINT32_MAX) {
    if (generation == UINT32_MAX || !flash_rebuild_record_index())
      return false;
    uint32_t next = generation + 1U;
    bool matched = flash_matches_torn_activation(scratch, next);
    for (uint32_t i = 0; i < NUM_FLASH_BLOCKS && !matched; i++) {
      if (states[i] != FLASH_BLOCK_STATE_VALID_DATA)
        continue;
      matched = flash_matches_torn_migration(
          i, scratch, metadata[i].generationNumber, next);
    }
    if (!matched || !flash_erase_reserved_block(scratch))
      return false;
    states[scratch] = FLASH_BLOCK_STATE_EMPTY;
  }

  // No reserve means no safe managed write path. Do not guess which committed
  // block to erase (e.g. data left by the older GC format).
  for (uint32_t i = 0; i < NUM_FLASH_BLOCKS; i++) {
    if (states[i] == FLASH_BLOCK_STATE_EMPTY)
      return true;
  }
  return false;
}

// Public managed-storage startup. Call before managed reads/writes and after
// a failed GC if recovery is desired. The old init API remains read-only.
bool flash_storage_initialize(void) {
  storageInitialized = false;
  if (!flash_recover_migration())
    return false;
  return flash_storage_init(flashBlocks, NUM_FLASH_BLOCKS);
}

bool flash_storage_write(const uint8_t *payloadAddress, uint32_t payloadLength,
                         RecordType recordType) {
  if (!storageInitialized || payloadAddress == NULL || payloadLength == 0U ||
      payloadLength > FLASH_MAX_PAYLOAD_SIZE ||
      !flash_check_valid_version_num(recordType,
                                     flash_get_version_num(recordType)))
    return false;
  // GC may erase a block that owns the caller's data. Reject overlapping
  // payload ranges; the caller can copy those bytes into SRAM first.
  uintptr_t payloadStart = (uintptr_t)payloadAddress;
  if (payloadStart < NVM_STORAGE_END &&
      (payloadStart >= NVM_STORAGE_START ||
       payloadLength > NVM_STORAGE_START - payloadStart))
    return false;
  uint32_t size = sizeof(FlashRecordHeader) + payloadLength;
  uint32_t pages = (size + FLASH_PAGE_SIZE - 1U) / FLASH_PAGE_SIZE;
  uint32_t block = flash_select_block(pages);
  if (block == UINT32_MAX) {
    uint32_t empty = 0;
    uint32_t candidate = UINT32_MAX;
    for (uint32_t i = 0; i < NUM_FLASH_BLOCKS; i++) {
      if (flashBlocks[i].blockState == FLASH_BLOCK_STATE_EMPTY) {
        empty++;
        if (candidate == UINT32_MAX)
          candidate = i;
      }
    }
    if (empty > 1U) {
      if (!flash_activate_block(candidate))
        return false;
      block = flash_select_block(pages);
    }
  }
  if (block == UINT32_MAX) {
    // GC keeps one erased reserve, then normal block selection is repeated.
    if (!flash_garbage_collect(pages))
      return false;
    block = flash_select_block(pages);
    if (block == UINT32_MAX)
      return false;
  }
  // The caller's payload must be stable SRAM (or other non-erased memory)
  // across GC; never pass a pointer into the managed flash region.
  bool success =
      flash_write_record(payloadAddress, payloadLength, recordType, block);
  // Refresh even when programming failed; failed writes can consume pages.
  if (!flash_storage_init(flashBlocks, NUM_FLASH_BLOCKS))
    return false;
  return success;
}
