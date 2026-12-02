#include "test/test_storage_flash.h"
#include "test/test.h"

#include "drivers/nvmctrl.h"
#include "storage/flash_storage.h"
#include "uart.h"
#include "utils/crc32.h"

#include <string.h>

#define TEST_FLASH_MAGIC 0x46535652U
#define TEST_BLOCK_MAGIC 0x46535642U

// mixed page fixtures use the current physical page and block geometry
_Static_assert(FLASH_PAGE_SIZE == 512U && FLASH_PAGES_PER_BLOCK == 16U &&
                   FLASH_METADATA_PAGES_PER_BLOCK == 1U,
               "Update flash test fixtures when geometry changes");
_Static_assert(NUM_SUPPORTED_REPEAT_SEQUENCE_NUMS > 0U &&
                   NUM_SUPPORTED_REPEAT_SEQUENCE_NUMS + 1U <
                       FLASH_PAGES_PER_BLOCK,
               "Update duplicate sequence test fixture");

// These tests erase ALL blocks in the reserved flash storage region.
// Only run on a test board with no data that needs to be preserved.
#define FLASH_TEST_REQUIRE(condition, ...)                                     \
  do {                                                                         \
    bool passed = (condition);                                                 \
    test_report(passed, __VA_ARGS__);                                          \
    if (!passed) {                                                             \
      uart_puts("[FLASH TEST] Aborted\r\n");                                   \
      return false;                                                            \
    }                                                                          \
  } while (0)

// Keep the large test buffers out of the stack
static uint8_t maxPayload[FLASH_MAX_PAYLOAD_SIZE];
static uint8_t readBuffer[FLASH_BLOCK_DATA_SIZE];
static uint8_t fixtureBuffer[FLASH_BLOCK_DATA_SIZE];

// erase all reserved blocks so records from previous tests do not affect lookup
static bool test_erase_storage(void) {
  for (uint32_t blockIndex = 0; blockIndex < NUM_FLASH_BLOCKS; blockIndex++) {
    if (!nvmctrl_erase_block(flash_get_block_address(blockIndex))) {
      return false;
    }
  }

  // clear the RAM index to simulate losing the cached record locations
  memset(&currentFlashRecordLocation, 0, sizeof(currentFlashRecordLocation));
  return true;
}

static bool test_metadata_is_zero(const FlashBlockMetaData *metaData) {
  return metaData->magicNumber == 0 && metaData->generationNumber == 0 &&
         metaData->checkSum == 0;
}

// create a record with an explicitly selected sequence number for scanner tests
// calculate the CRC independently using the complete header and payload in RAM
static bool test_write_flash_record(uint32_t address, RecordType type,
                                    uint32_t sequence, const uint8_t *payload,
                                    uint16_t payloadLength, bool corruptCRC) {
  if (payload == NULL || payloadLength == 0 ||
      payloadLength > FLASH_MAX_PAYLOAD_SIZE || address < NVM_STORAGE_START ||
      address >= NVM_STORAGE_END || address % FLASH_PAGE_SIZE != 0) {
    return false;
  }

  uint32_t blockOffset = (address - NVM_STORAGE_START) % NVM_BLOCK_SIZE;
  uint32_t totalSize = sizeof(FlashRecordHeader) + payloadLength;
  uint32_t numPages = (totalSize + FLASH_PAGE_SIZE - 1U) / FLASH_PAGE_SIZE;

  if (blockOffset < FLASH_METADATA_PAGES_PER_BLOCK * FLASH_PAGE_SIZE ||
      numPages > (NVM_BLOCK_SIZE - blockOffset) / FLASH_PAGE_SIZE) {
    return false;
  }

  uint32_t version = flash_get_version_num(type);
  if (version == 0 || version > UINT8_MAX) {
    return false;
  }

  FlashRecordHeader header = {.magic = TEST_FLASH_MAGIC,
                              .sequenceNumber = sequence,
                              .checksum = 0,
                              .payloadLength = payloadLength,
                              .version = (uint8_t)version,
                              .storageType = type};

  // fill the complete record and calculate the checksum with a zeroed field
  memset(fixtureBuffer, 0xFF, numPages * FLASH_PAGE_SIZE);
  memcpy(fixtureBuffer, &header, sizeof(header));
  memcpy(fixtureBuffer + sizeof(header), payload, payloadLength);
  header.checksum = crc32_calculate(fixtureBuffer, totalSize);

  if (corruptCRC) {
    header.checksum ^= 1U;
  }
  memcpy(fixtureBuffer, &header, sizeof(header));

  // program continuation pages first and the header bearing page last
  for (uint32_t pageIndex = 1; pageIndex < numPages; pageIndex++) {
    uint32_t offset = pageIndex * FLASH_PAGE_SIZE;
    if (!nvmctrl_write_page(address + offset, fixtureBuffer + offset,
                            FLASH_PAGE_SIZE)) {
      return false;
    }
  }

  return nvmctrl_write_page(address, fixtureBuffer, FLASH_PAGE_SIZE);
}

// ============================================================
// TEST 1: CRC, VERSION, GEOMETRY, AND ARGUMENT VALIDATION
// ============================================================

static bool test_flash_arguments(void) {
  uart_puts("\r\n--- CRC, VERSION, AND ARGUMENT TESTS ---\r\n");

  const uint32_t base = NVM_STORAGE_START;
  const uint32_t first =
      base + FLASH_METADATA_PAGES_PER_BLOCK * FLASH_PAGE_SIZE;
  const uint8_t payload[] = {0x10, 0x20, 0x30};
  const uint8_t crcTest[] = "123456789";
  uint32_t bytesRead = 0;
  uint32_t sequenceNum = 0;
  uint32_t len = 0;
  FlashBlockMetaData metaData;
  FlashBlockState blockState;
  FlashRecord records[FLASH_PAGES_PER_BLOCK];
  FlashRecordHeader header = {
      .magic = TEST_FLASH_MAGIC,
      .sequenceNumber = 1,
      .checksum = 0,
      .payloadLength = sizeof(payload),
      .version = flash_get_version_num(FLASH_STORAGE_TYPE_SETTINGS),
      .storageType = FLASH_STORAGE_TYPE_SETTINGS};

  FLASH_TEST_REQUIRE(crc32_calculate(crcTest, 9) == 0xCBF43926U,
                     "CRC32 standard vector");
  FLASH_TEST_REQUIRE(crc32_calculate(crcTest, 0) == 0U, "CRC32 empty input");

  // check each configured record type and its version boundaries
  for (uint32_t i = 0; i < NUM_FLASH_STORAGE_TYPES; i++) {
    RecordType type = (RecordType)i;
    uint32_t version = flash_get_version_num(type);
    FLASH_TEST_REQUIRE(version > 0 && version <= UINT8_MAX,
                       "Type %u has a configured version", (unsigned int)i);
    FLASH_TEST_REQUIRE(flash_check_valid_version_num(type, version) &&
                           flash_check_valid_version_num(type, 1) &&
                           !flash_check_valid_version_num(type, 0) &&
                           !flash_check_valid_version_num(type, version + 1U),
                       "Type %u version boundaries", (unsigned int)i);
  }
  FLASH_TEST_REQUIRE(flash_get_version_num((RecordType)255) == 0 &&
                         !flash_check_valid_version_num((RecordType)255, 1),
                     "Reject unknown record type");

  for (uint32_t i = 0; i < NUM_FLASH_BLOCKS; i++) {
    FLASH_TEST_REQUIRE(flash_get_block_address(i) == base + i * NVM_BLOCK_SIZE,
                       "Block %u address", (unsigned int)i);
  }
  FLASH_TEST_REQUIRE(flash_get_block_address(NUM_FLASH_BLOCKS) == UINT32_MAX &&
                         flash_get_block_address(UINT32_MAX) == UINT32_MAX,
                     "Reject out of range block indexes");

  FLASH_TEST_REQUIRE(flash_find_required_num_pages(NULL) == 0,
                     "Reject NULL page count header");
  header.payloadLength = FLASH_PAGE_SIZE - sizeof(header);
  FLASH_TEST_REQUIRE(flash_find_required_num_pages(&header) == 1,
                     "Exact single page payload");
  header.payloadLength++;
  FLASH_TEST_REQUIRE(flash_find_required_num_pages(&header) == 2,
                     "Single page payload plus one byte");
  header.payloadLength = FLASH_MAX_PAYLOAD_SIZE;
  FLASH_TEST_REQUIRE(flash_find_required_num_pages(&header) ==
                         FLASH_DATA_PAGES_PER_BLOCK,
                     "Maximum payload requires all data pages");
  if (FLASH_MAX_PAYLOAD_SIZE < UINT16_MAX) {
    header.payloadLength++;
    FLASH_TEST_REQUIRE(flash_find_required_num_pages(&header) == 0,
                       "Reject oversized header payload");
  }
  header.payloadLength = 0;
  FLASH_TEST_REQUIRE(flash_find_required_num_pages(&header) == 0,
                     "Reject empty header payload");
  header.payloadLength = sizeof(payload);
  header.magic = 0;
  FLASH_TEST_REQUIRE(flash_find_required_num_pages(&header) == 0,
                     "Reject bad magic");
  header.magic = TEST_FLASH_MAGIC;
  header.sequenceNumber = 0;
  FLASH_TEST_REQUIRE(flash_find_required_num_pages(&header) == 0,
                     "Reject sequence zero");
  header.sequenceNumber = 1;
  header.version = 0;
  FLASH_TEST_REQUIRE(flash_find_required_num_pages(&header) == 0,
                     "Reject version zero");
  header.version = flash_get_version_num(header.storageType);

  FLASH_TEST_REQUIRE(
      !flash_check_check_sum(NULL, payload, sizeof(payload)) &&
          !flash_check_check_sum(&header, NULL, sizeof(payload)) &&
          !flash_check_check_sum(&header, payload, sizeof(payload) - 1U),
      "Reject invalid CRC arguments");
  header.payloadLength = 0;
  FLASH_TEST_REQUIRE(!flash_check_check_sum(&header, payload, 0),
                     "Reject empty CRC payload");

  FLASH_TEST_REQUIRE(flash_find_free_pages(0, 0) == 0 &&
                         flash_find_free_pages(FLASH_PAGES_PER_BLOCK, 0) == 0 &&
                         flash_find_free_pages(1, NUM_FLASH_BLOCKS) == 0,
                     "Reject invalid page allocation requests");

  FLASH_TEST_REQUIRE(
      !flash_read_block_metadata(0, NULL, &blockState) &&
          !flash_read_block_metadata(0, &metaData, NULL) &&
          !flash_read_block_metadata(NUM_FLASH_BLOCKS, &metaData, &blockState),
      "Reject invalid metadata read arguments");
  FLASH_TEST_REQUIRE(!flash_write_block_metadata(0, 0) &&
                         !flash_write_block_metadata(NUM_FLASH_BLOCKS, 1),
                     "Reject invalid metadata write arguments");

  FLASH_TEST_REQUIRE(
      !flash_storage_analyze_block(NULL, FLASH_PAGES_PER_BLOCK, &len, base) &&
          !flash_storage_analyze_block(records, FLASH_PAGES_PER_BLOCK, NULL,
                                       base) &&
          !flash_storage_analyze_block(records, FLASH_PAGES_PER_BLOCK - 1U,
                                       &len, base) &&
          !flash_storage_analyze_block(records, FLASH_PAGES_PER_BLOCK, &len,
                                       first) &&
          !flash_storage_analyze_block(records, FLASH_PAGES_PER_BLOCK, &len,
                                       NVM_STORAGE_END),
      "Reject invalid analyzer arguments");

  const uint32_t invalidAddresses[] = {base - 1U, base, first + 1U,
                                       base + NVM_BLOCK_SIZE, NVM_STORAGE_END};
  for (uint32_t i = 0;
       i < sizeof(invalidAddresses) / sizeof(invalidAddresses[0]); i++) {
    FLASH_TEST_REQUIRE(
        !flash_read_record_header(invalidAddresses[i], &header) &&
            !flash_read_record(invalidAddresses[i], readBuffer,
                               sizeof(readBuffer), &bytesRead),
        "Reject invalid address 0x%x", (unsigned int)invalidAddresses[i]);
  }
  FLASH_TEST_REQUIRE(
      !flash_read_record_header(first, NULL) &&
          !flash_read_record(first, NULL, sizeof(readBuffer), &bytesRead) &&
          !flash_read_record(first, readBuffer, 0, &bytesRead) &&
          !flash_read_record(first, readBuffer, sizeof(readBuffer), NULL),
      "Reject invalid read destinations");
  FLASH_TEST_REQUIRE(
      !flash_read_latest_record(FLASH_STORAGE_TYPE_SETTINGS, NULL,
                                sizeof(readBuffer), &bytesRead) &&
          !flash_read_latest_record(FLASH_STORAGE_TYPE_SETTINGS, readBuffer, 0,
                                    &bytesRead) &&
          !flash_read_latest_record(FLASH_STORAGE_TYPE_SETTINGS, readBuffer,
                                    sizeof(readBuffer), NULL),
      "Reject invalid latest read arguments");
  FLASH_TEST_REQUIRE(
      flash_find_record(FLASH_STORAGE_TYPE_SETTINGS, NULL) == 0 &&
          flash_find_record((RecordType)255, &sequenceNum) == 0 &&
          sequenceNum == UINT32_MAX,
      "Reject invalid record lookup arguments");

  FLASH_TEST_REQUIRE(
      !flash_write_record(NULL, sizeof(payload), FLASH_STORAGE_TYPE_SETTINGS,
                          0) &&
          !flash_write_record(payload, 0, FLASH_STORAGE_TYPE_SETTINGS, 0) &&
          !flash_write_record(payload, FLASH_MAX_PAYLOAD_SIZE + 1U,
                              FLASH_STORAGE_TYPE_SETTINGS, 0) &&
          !flash_write_record(payload, sizeof(payload), (RecordType)255, 0) &&
          !flash_write_record(payload, sizeof(payload),
                              FLASH_STORAGE_TYPE_SETTINGS, NUM_FLASH_BLOCKS),
      "Reject invalid write arguments");
  FLASH_TEST_REQUIRE(
      !test_flash_write_record(NULL, sizeof(payload),
                               FLASH_STORAGE_TYPE_SETTINGS, 0) &&
          !test_flash_write_record(payload, 0, FLASH_STORAGE_TYPE_SETTINGS,
                                   0) &&
          !test_flash_write_record(payload, FLASH_MAX_PAYLOAD_SIZE + 1U,
                                   FLASH_STORAGE_TYPE_SETTINGS, 0) &&
          !test_flash_write_record(payload, sizeof(payload), (RecordType)255,
                                   0) &&
          !test_flash_write_record(payload, sizeof(payload),
                                   FLASH_STORAGE_TYPE_SETTINGS,
                                   NUM_FLASH_BLOCKS),
      "Reject invalid fault writer arguments");
  return true;
}

// ============================================================
// TEST 2: BLOCK METADATA AND COMMIT BEHAVIOR
// ============================================================

static bool test_flash_metadata(void) {
  uart_puts("\r\n--- BLOCK METADATA TESTS ---\r\n");
  FLASH_TEST_REQUIRE(test_erase_storage(), "Erase reserved storage");

  const uint32_t base = flash_get_block_address(0);
  const uint32_t first = base + FLASH_PAGE_SIZE;
  const uint8_t payload[] = {0x12, 0x34, 0x56};
  FlashBlockMetaData metaData;
  FlashBlockState blockState;
  uint32_t sequenceNum = 0;
  uint32_t bytesRead = 123;

  // verify an empty metadata page and empty data pages
  for (uint32_t i = 0; i < NUM_FLASH_BLOCKS; i++) {
    memset(&metaData, 0xA5, sizeof(metaData));
    FLASH_TEST_REQUIRE(flash_read_block_metadata(i, &metaData, &blockState) &&
                           blockState == FLASH_BLOCK_STATE_EMPTY &&
                           test_metadata_is_zero(&metaData),
                       "Block %u is EMPTY", (unsigned int)i);
    FLASH_TEST_REQUIRE(flash_find_free_pages(FLASH_DATA_PAGES_PER_BLOCK, i) ==
                           flash_get_block_address(i) + FLASH_PAGE_SIZE,
                       "Block %u reserves metadata page", (unsigned int)i);
  }
  FLASH_TEST_REQUIRE(
      flash_find_record(FLASH_STORAGE_TYPE_SETTINGS, &sequenceNum) == 0 &&
          sequenceNum == 0,
      "No records in erased storage");
  FLASH_TEST_REQUIRE(!flash_read_latest_record(FLASH_STORAGE_TYPE_SETTINGS,
                                               readBuffer, sizeof(readBuffer),
                                               &bytesRead) &&
                         bytesRead == 0,
                     "Latest read fails on empty storage");
  FLASH_TEST_REQUIRE(!flash_write_record(payload, sizeof(payload),
                                         FLASH_STORAGE_TYPE_SETTINGS, 0) &&
                         !test_flash_write_record(payload, sizeof(payload),
                                                  FLASH_STORAGE_TYPE_SETTINGS,
                                                  0),
                     "Normal and fault writes reject uncommitted blocks");

  // simulate data copied to a new block before its metadata is committed
  FLASH_TEST_REQUIRE(test_write_flash_record(first, FLASH_STORAGE_TYPE_SETTINGS,
                                             9, payload, sizeof(payload),
                                             false),
                     "Stage valid record without committing metadata");
  FLASH_TEST_REQUIRE(flash_read_block_metadata(0, &metaData, &blockState) &&
                         blockState == FLASH_BLOCK_STATE_CORRUPTED &&
                         test_metadata_is_zero(&metaData),
                     "Dirty block without metadata is CORRUPTED");
  FLASH_TEST_REQUIRE(
      flash_find_record(FLASH_STORAGE_TYPE_SETTINGS, &sequenceNum) == 0 &&
          sequenceNum == 0,
      "Lookup ignores uncommitted record");
  FLASH_TEST_REQUIRE(flash_write_block_metadata(0, 7),
                     "Commit metadata after staging data");
  FLASH_TEST_REQUIRE(flash_read_block_metadata(0, &metaData, &blockState) &&
                         blockState == FLASH_BLOCK_STATE_VALID_DATA &&
                         metaData.magicNumber == TEST_BLOCK_MAGIC &&
                         metaData.generationNumber == 7,
                     "Read valid metadata and generation");
  uint32_t checksum = metaData.checkSum;
  metaData.checkSum = 0;
  FLASH_TEST_REQUIRE(
      crc32_calculate((const uint8_t *)&metaData, sizeof(metaData)) == checksum,
      "Metadata CRC matches complete structure");
  FLASH_TEST_REQUIRE(!flash_write_block_metadata(0, 8),
                     "Reject metadata overwrite");
  FLASH_TEST_REQUIRE(flash_read_block_metadata(0, &metaData, &blockState) &&
                         blockState == FLASH_BLOCK_STATE_VALID_DATA &&
                         metaData.generationNumber == 7 &&
                         metaData.checkSum == checksum,
                     "Original metadata survives rejected overwrite");
  FLASH_TEST_REQUIRE(
      flash_find_record(FLASH_STORAGE_TYPE_SETTINGS, &sequenceNum) == first &&
          sequenceNum == 9,
      "Staged record visible after commit");

  // test each corrupt metadata field using a fresh erased block
  const uint32_t other = flash_get_block_address(1);
  for (uint32_t i = 0; i < 3; i++) {
    FLASH_TEST_REQUIRE(nvmctrl_erase_block(other),
                       "Erase block for metadata corruption test");
    FlashBlockMetaData bad = {
        .magicNumber = TEST_BLOCK_MAGIC, .generationNumber = 2, .checkSum = 0};
    if (i == 0)
      bad.magicNumber = 0;
    if (i == 1)
      bad.generationNumber = 0;
    bad.checkSum = crc32_calculate((const uint8_t *)&bad, sizeof(bad));
    if (i == 2)
      bad.checkSum ^= 1U;
    FLASH_TEST_REQUIRE(
        nvmctrl_write_page(other, (const uint8_t *)&bad, sizeof(bad)),
        "Program invalid metadata case %u", (unsigned int)i);
    FLASH_TEST_REQUIRE(flash_read_block_metadata(1, &metaData, &blockState) &&
                           blockState == FLASH_BLOCK_STATE_CORRUPTED &&
                           test_metadata_is_zero(&metaData),
                       "Reject invalid metadata case %u", (unsigned int)i);
    FLASH_TEST_REQUIRE(!flash_write_block_metadata(1, 3),
                       "Reject programming dirty metadata page");
  }

  // an erased header alone does not mean the entire metadata page is erased
  FLASH_TEST_REQUIRE(nvmctrl_erase_block(other),
                     "Erase block for dirty metadata padding test");
  uint8_t pageBuffer[FLASH_PAGE_SIZE];
  memset(pageBuffer, 0xFF, sizeof(pageBuffer));
  pageBuffer[FLASH_PAGE_SIZE - 1U] = 0;
  FLASH_TEST_REQUIRE(
      nvmctrl_write_page(other, pageBuffer, sizeof(pageBuffer)) &&
          !flash_write_block_metadata(1, 3) &&
          flash_read_block_metadata(1, &metaData, &blockState) &&
          blockState == FLASH_BLOCK_STATE_CORRUPTED,
      "Reject metadata page with only padding programmed");
  return true;
}

// ============================================================
// TEST 3: RECORD WRITES, READS, CRC, AND CROSS BLOCK LOOKUP
// ============================================================

static bool test_flash_records(void) {
  uart_puts("\r\n--- RECORD READ AND WRITE TESTS ---\r\n");
  FLASH_TEST_REQUIRE(test_erase_storage(), "Erase reserved storage");
  // generations intentionally do not follow the sequence number order
  FLASH_TEST_REQUIRE(flash_write_block_metadata(0, 10) &&
                         flash_write_block_metadata(1, 2),
                     "Commit two blocks");

  const uint32_t base = flash_get_block_address(0);
  const uint32_t other = flash_get_block_address(1);
  const uint32_t pageSize = FLASH_PAGE_SIZE;
  const uint32_t first = base + pageSize;
  const uint32_t headerSize = sizeof(FlashRecordHeader);
  uint8_t settingsA[20];
  uint8_t settingsB[17];
  uint8_t history[31];
  uint8_t image[700];
  uint8_t pageBuffer[FLASH_PAGE_SIZE];
  uint32_t bytesRead = 0;
  uint32_t sequenceNum = 0;
  FlashRecordHeader header;
  FlashRecord records[FLASH_PAGES_PER_BLOCK];
  uint32_t len = 0;

  memset(settingsA, 0x12, sizeof(settingsA));
  memset(settingsB, 0x34, sizeof(settingsB));
  memset(history, 0x56, sizeof(history));
  // make the continuation page entirely 0xFF to test logical allocation
  memset(image, 0xFF, sizeof(image));
  image[0] = 0x78;

  FLASH_TEST_REQUIRE(flash_write_record(settingsA, sizeof(settingsA),
                                        FLASH_STORAGE_TYPE_SETTINGS, 0),
                     "Write first settings record");
  FLASH_TEST_REQUIRE(
      flash_read_record_header(first, &header) &&
          header.magic == TEST_FLASH_MAGIC && header.sequenceNumber == 1 &&
          header.storageType == FLASH_STORAGE_TYPE_SETTINGS &&
          header.version ==
              flash_get_version_num(FLASH_STORAGE_TYPE_SETTINGS) &&
          header.payloadLength == sizeof(settingsA),
      "Read and verify settings header");
  FLASH_TEST_REQUIRE(
      flash_read_record(first, readBuffer, sizeof(readBuffer), &bytesRead) &&
          bytesRead == headerSize + sizeof(settingsA) &&
          memcmp(readBuffer + headerSize, settingsA, sizeof(settingsA)) == 0 &&
          memcmp(readBuffer, &header, headerSize) == 0,
      "Read complete settings record");
  FLASH_TEST_REQUIRE(
      flash_check_check_sum(&header, settingsA, sizeof(settingsA)) &&
          flash_check_check_sum(&header, readBuffer, bytesRead),
      "CRC accepts payload-only and complete record inputs");
  FlashRecordHeader tempHeader = header;
  tempHeader.checksum = 0;
  memcpy(fixtureBuffer, &tempHeader, headerSize);
  memcpy(fixtureBuffer + headerSize, settingsA, sizeof(settingsA));
  FLASH_TEST_REQUIRE(
      crc32_calculate(fixtureBuffer, bytesRead) == header.checksum,
      "Record checksum matches independent header and payload CRC");
  tempHeader = header;
  tempHeader.sequenceNumber++;
  FLASH_TEST_REQUIRE(
      !flash_check_check_sum(&tempHeader, settingsA, sizeof(settingsA)),
      "CRC detects modified sequence number");
  tempHeader = header;
  tempHeader.storageType = FLASH_STORAGE_TYPE_IMAGE;
  FLASH_TEST_REQUIRE(
      !flash_check_check_sum(&tempHeader, settingsA, sizeof(settingsA)),
      "CRC detects modified storage type");
  readBuffer[headerSize] ^= 1U;
  FLASH_TEST_REQUIRE(!flash_check_check_sum(&header, readBuffer, bytesRead),
                     "CRC detects modified payload");
  readBuffer[headerSize] ^= 1U;
  FLASH_TEST_REQUIRE(flash_check_check_sum(&header, readBuffer, bytesRead),
                     "CRC passes after restoring payload");
  FLASH_TEST_REQUIRE(!flash_read_record(first, readBuffer,
                                        headerSize + sizeof(settingsA) - 1U,
                                        &bytesRead) &&
                         bytesRead == 0,
                     "Reject insufficient read buffer");
  FLASH_TEST_REQUIRE(nvmctrl_read_flash(first, pageBuffer, sizeof(pageBuffer)),
                     "Read physical page padding");
  bool paddingValid = true;
  for (uint32_t i = headerSize + sizeof(settingsA); i < pageSize; i++) {
    if (pageBuffer[i] != 0xFF) {
      paddingValid = false;
      break;
    }
  }
  FLASH_TEST_REQUIRE(paddingValid, "Unused page bytes remain erased");

  FLASH_TEST_REQUIRE(flash_write_record(history, sizeof(history),
                                        FLASH_STORAGE_TYPE_GAME_HISTORY, 0) &&
                         flash_write_record(history, sizeof(history),
                                            FLASH_STORAGE_TYPE_GAME_HISTORY, 1),
                     "Write history across blocks");
  FLASH_TEST_REQUIRE(flash_write_record(settingsB, sizeof(settingsB),
                                        FLASH_STORAGE_TYPE_SETTINGS, 1),
                     "Write newer settings into lower generation block");
  FLASH_TEST_REQUIRE(flash_find_record(FLASH_STORAGE_TYPE_SETTINGS,
                                       &sequenceNum) == other + 2U * pageSize &&
                         sequenceNum == 2,
                     "Newest settings selected by sequence, not generation");
  FLASH_TEST_REQUIRE(flash_find_record(FLASH_STORAGE_TYPE_GAME_HISTORY,
                                       &sequenceNum) == other + pageSize &&
                         sequenceNum == 2,
                     "History sequence tracked across blocks");
  FLASH_TEST_REQUIRE(
      flash_read_latest_record(FLASH_STORAGE_TYPE_SETTINGS, readBuffer,
                               sizeof(readBuffer), &bytesRead) &&
          bytesRead == headerSize + sizeof(settingsB) &&
          memcmp(readBuffer + headerSize, settingsB, sizeof(settingsB)) == 0,
      "Read newest settings across blocks");
  FLASH_TEST_REQUIRE(
      flash_read_latest_record(FLASH_STORAGE_TYPE_GAME_HISTORY, readBuffer,
                               sizeof(readBuffer), &bytesRead) &&
          bytesRead == headerSize + sizeof(history) &&
          memcmp(readBuffer + headerSize, history, sizeof(history)) == 0,
      "Read newest history across blocks");

  // the analyzer reports liveness locally, while lookup uses all blocks
  FLASH_TEST_REQUIRE(
      flash_storage_analyze_block(records, FLASH_PAGES_PER_BLOCK, &len, base) &&
          records[1].flashRecordState == FLASH_STATE_LIVE &&
          records[2].flashRecordState == FLASH_STATE_LIVE,
      "Analyzer retains local settings and history");
  FLASH_TEST_REQUIRE(
      flash_write_record(image, sizeof(image), FLASH_STORAGE_TYPE_IMAGE, 0),
      "Write image with erased-looking continuation");
  FLASH_TEST_REQUIRE(flash_read_record_header(base + 3U * pageSize, &header) &&
                         flash_find_required_num_pages(&header) == 2,
                     "Image occupies two physical pages");
  FLASH_TEST_REQUIRE(
      flash_read_latest_record(FLASH_STORAGE_TYPE_IMAGE, readBuffer,
                               sizeof(readBuffer), &bytesRead) &&
          bytesRead == headerSize + sizeof(image) &&
          memcmp(readBuffer + headerSize, image, sizeof(image)) == 0,
      "Read image including 0xFF continuation");
  FLASH_TEST_REQUIRE(
      nvmctrl_read_flash(base + 4U * pageSize, pageBuffer, sizeof(pageBuffer)),
      "Read continuation physical page");
  bool allErased = true;
  for (uint32_t i = 0; i < pageSize; i++) {
    if (pageBuffer[i] != 0xFF)
      allErased = false;
  }
  FLASH_TEST_REQUIRE(allErased, "Continuation is physically all 0xFF");
  FLASH_TEST_REQUIRE(
      flash_find_free_pages(1, 0) == base + 5U * pageSize,
      "Allocator skips logically occupied all-0xFF continuation");
  FLASH_TEST_REQUIRE(
      flash_storage_analyze_block(records, FLASH_PAGES_PER_BLOCK, &len, base) &&
          records[4].flashRecordState == FLASH_STATE_LIVE &&
          records[4].flashRecordAddress == base + 3U * pageSize,
      "Analyzer associates erased-looking continuation with parent");

  // leave a one page gap before a corrupted record to test fragmentation
  FLASH_TEST_REQUIRE(
      test_write_flash_record(base + 6U * pageSize, FLASH_STORAGE_TYPE_SETTINGS,
                              100, settingsA, sizeof(settingsA), true),
      "Program newer record with invalid CRC");
  FLASH_TEST_REQUIRE(!flash_read_record(base + 6U * pageSize, readBuffer,
                                        sizeof(readBuffer), &bytesRead),
                     "Reject corrupted flash record");
  FLASH_TEST_REQUIRE(flash_find_record(FLASH_STORAGE_TYPE_SETTINGS,
                                       &sequenceNum) == other + 2U * pageSize &&
                         sequenceNum == 2,
                     "Lookup ignores corrupted sequence 100");
  FLASH_TEST_REQUIRE(flash_find_free_pages(1, 0) == base + 5U * pageSize &&
                         flash_find_free_pages(2, 0) == base + 7U * pageSize,
                     "Allocator skips gaps that are too small");
  FLASH_TEST_REQUIRE(flash_write_record(settingsA, sizeof(settingsA),
                                        FLASH_STORAGE_TYPE_SETTINGS, 0),
                     "Write into one page gap");
  FLASH_TEST_REQUIRE(
      currentFlashRecordLocation
                  .newestSequenceNum[FLASH_STORAGE_TYPE_SETTINGS] == 3 &&
          currentFlashRecordLocation.newestAddress[FLASH_STORAGE_TYPE_SETTINGS]
                                                  [0] == base + 5U * pageSize,
      "Successful write updates RAM index");
  memset(&currentFlashRecordLocation, 0, sizeof(currentFlashRecordLocation));
  FLASH_TEST_REQUIRE(flash_find_record(FLASH_STORAGE_TYPE_SETTINGS,
                                       &sequenceNum) == base + 5U * pageSize &&
                         sequenceNum == 3,
                     "Rebuild RAM index from committed flash");
  FLASH_TEST_REQUIRE(
      currentFlashRecordLocation
              .newestSequenceNum[FLASH_STORAGE_TYPE_GAME_HISTORY] == 2,
      "Index rebuild includes game history");
  return true;
}

// ============================================================
// TEST 4: MIXED PAGE CLASSIFICATIONS AND RECORD BOUNDARIES
// ============================================================

static bool test_flash_analyzer(void) {
  uart_puts("\r\n--- BLOCK ANALYZER TESTS ---\r\n");
  FLASH_TEST_REQUIRE(test_erase_storage(), "Erase reserved storage");
  const uint32_t base = flash_get_block_address(0);
  const uint32_t pageSize = FLASH_PAGE_SIZE;
  FlashRecord records[FLASH_PAGES_PER_BLOCK];
  uint32_t len = 0;
  uint8_t settings[20];
  uint8_t history[32];
  uint8_t imageOld[700];
  uint8_t imageNew[1100];
  memset(settings, 0x10, sizeof(settings));
  memset(history, 0x40, sizeof(history));
  memset(imageOld, 0x55, sizeof(imageOld));
  memset(imageNew, 0x77, sizeof(imageNew));

  FLASH_TEST_REQUIRE(
      flash_storage_analyze_block(records, FLASH_PAGES_PER_BLOCK, &len, base) &&
          len == FLASH_PAGES_PER_BLOCK,
      "Analyze erased block and return one entry per physical page");
  for (uint32_t i = 0; i < len; i++) {
    FlashState expected = i < FLASH_METADATA_PAGES_PER_BLOCK
                              ? FLASH_STATE_RESERVED
                              : FLASH_STATE_ERASED;
    FLASH_TEST_REQUIRE(records[i].flashRecordState == expected &&
                           records[i].flashRecordAddress ==
                               base + i * pageSize &&
                           records[i].flashRecordSize == pageSize,
                       "Erased block page %u classification", (unsigned int)i);
  }
  FLASH_TEST_REQUIRE(flash_write_block_metadata(0, 1),
                     "Commit analyzer test block");
  FLASH_TEST_REQUIRE(
      test_write_flash_record(base + pageSize, FLASH_STORAGE_TYPE_SETTINGS, 5,
                              settings, sizeof(settings), false) &&
          test_write_flash_record(base + 2U * pageSize,
                                  FLASH_STORAGE_TYPE_SETTINGS, 5, settings,
                                  sizeof(settings), false),
      "Write two equal highest settings records");
  FLASH_TEST_REQUIRE(
      flash_storage_analyze_block(records, FLASH_PAGES_PER_BLOCK, &len, base) &&
          records[1].flashRecordState == FLASH_STATE_LIVE &&
          records[2].flashRecordState == FLASH_STATE_LIVE,
      "Both highest sequence records remain LIVE");

  // construct mixed records including older sequences and invalid pages
  FLASH_TEST_REQUIRE(test_write_flash_record(base + 3U * pageSize,
                                             FLASH_STORAGE_TYPE_GAME_HISTORY, 1,
                                             history, sizeof(history), false),
                     "Write history sequence 1");
  FLASH_TEST_REQUIRE(test_write_flash_record(base + 4U * pageSize,
                                             FLASH_STORAGE_TYPE_SETTINGS, 3,
                                             settings, sizeof(settings), false),
                     "Write out of order settings sequence 3");
  FLASH_TEST_REQUIRE(test_write_flash_record(base + 5U * pageSize,
                                             FLASH_STORAGE_TYPE_IMAGE, 2,
                                             imageOld, sizeof(imageOld), false),
                     "Write old two page image");
  FLASH_TEST_REQUIRE(test_write_flash_record(base + 7U * pageSize,
                                             FLASH_STORAGE_TYPE_IMAGE, 4,
                                             imageNew, sizeof(imageNew), false),
                     "Write new three page image");
  FLASH_TEST_REQUIRE(test_write_flash_record(base + 10U * pageSize,
                                             FLASH_STORAGE_TYPE_SETTINGS, 6,
                                             settings, sizeof(settings), false),
                     "Write newer settings to make both duplicates stale");
  FLASH_TEST_REQUIRE(test_write_flash_record(base + 11U * pageSize,
                                             FLASH_STORAGE_TYPE_SETTINGS, 100,
                                             settings, sizeof(settings), true),
                     "Write invalid CRC record");
  const uint8_t marker = 0x12;
  FLASH_TEST_REQUIRE(nvmctrl_write_page(base + 12U * pageSize, &marker, 1),
                     "Program orphaned page");
  FLASH_TEST_REQUIRE(test_write_flash_record(base + 13U * pageSize,
                                             FLASH_STORAGE_TYPE_SETTINGS, 0,
                                             settings, sizeof(settings), false),
                     "Write invalid sequence zero record");
  FLASH_TEST_REQUIRE(test_write_flash_record(base + 14U * pageSize,
                                             FLASH_STORAGE_TYPE_GAME_HISTORY, 2,
                                             history, sizeof(history), false),
                     "Write newer history while retaining old history");

  // verify every physical page against the known fixture layout
  FLASH_TEST_REQUIRE(
      flash_storage_analyze_block(records, FLASH_PAGES_PER_BLOCK, &len, base) &&
          len == FLASH_PAGES_PER_BLOCK,
      "Analyze mixed storage");
  const FlashState expectedStates[16] = {
      FLASH_STATE_RESERVED, // 0 metadata
      FLASH_STATE_STALE,    // 1 settings seq 5
      FLASH_STATE_STALE,    // 2 settings seq 5
      FLASH_STATE_LIVE,     // 3 history seq 1
      FLASH_STATE_STALE,    // 4 settings seq 3
      FLASH_STATE_STALE,    // 5 old image header
      FLASH_STATE_STALE,    // 6 old image continuation
      FLASH_STATE_LIVE,     // 7 new image header
      FLASH_STATE_LIVE,     // 8 new image continuation
      FLASH_STATE_LIVE,     // 9 new image continuation
      FLASH_STATE_LIVE,     // 10 settings seq 6
      FLASH_STATE_INVALID,  // 11 bad CRC
      FLASH_STATE_INVALID,  // 12 orphan
      FLASH_STATE_INVALID,  // 13 zero sequence
      FLASH_STATE_LIVE,     // 14 history seq 2
      FLASH_STATE_ERASED    // 15
  };
  const uint32_t parentPages[16] = {0, 1, 2,  3,  4,  5,  5,  7,
                                    7, 7, 10, 11, 12, 13, 14, 15};
  for (uint32_t i = 0; i < 16; i++) {
    FLASH_TEST_REQUIRE(records[i].flashRecordState == expectedStates[i] &&
                           records[i].flashRecordAddress ==
                               base + parentPages[i] * pageSize &&
                           records[i].flashRecordSize == pageSize,
                       "Page %u: expected state %u, received %u",
                       (unsigned int)i, (unsigned int)expectedStates[i],
                       (unsigned int)records[i].flashRecordState);
  }
  FLASH_TEST_REQUIRE(flash_find_free_pages(1, 0) == base + 15U * pageSize &&
                         flash_find_free_pages(2, 0) == 0,
                     "Only last physical page is available");

  // put a header on the last page claiming a record spans into the next block
  FlashRecordHeader badHeader = {
      .magic = TEST_FLASH_MAGIC,
      .sequenceNumber = 999,
      .checksum = 0,
      .payloadLength = FLASH_PAGE_SIZE,
      .version = flash_get_version_num(FLASH_STORAGE_TYPE_SETTINGS),
      .storageType = FLASH_STORAGE_TYPE_SETTINGS};
  FLASH_TEST_REQUIRE(nvmctrl_write_page(base + 15U * pageSize,
                                        (const uint8_t *)&badHeader,
                                        sizeof(badHeader)),
                     "Program cross block header");
  uint32_t bytesRead = 0;
  FLASH_TEST_REQUIRE(!flash_read_record(base + 15U * pageSize, readBuffer,
                                        sizeof(readBuffer), &bytesRead),
                     "Reject record crossing block boundary");
  FLASH_TEST_REQUIRE(
      flash_storage_analyze_block(records, FLASH_PAGES_PER_BLOCK, &len, base) &&
          records[15].flashRecordState == FLASH_STATE_INVALID,
      "Analyzer rejects cross block record");
  FLASH_TEST_REQUIRE(flash_find_free_pages(1, 0) == 0 &&
                         !flash_write_record(settings, sizeof(settings),
                                             FLASH_STORAGE_TYPE_SETTINGS, 0),
                     "Full block rejects allocation and writes");
  uint32_t sequenceNum = 0;
  FLASH_TEST_REQUIRE(
      flash_find_record(FLASH_STORAGE_TYPE_SETTINGS, &sequenceNum) ==
              base + 10U * pageSize &&
          sequenceNum == 6,
      "Existing settings survive full block and invalid records");
  return true;
}

// ============================================================
// TEST 5: GLOBAL INDEX DUPLICATES AND OVERFLOW
// ============================================================

static bool test_flash_index(void) {
  uart_puts("\r\n--- GLOBAL INDEX TESTS ---\r\n");
  FLASH_TEST_REQUIRE(test_erase_storage(), "Erase reserved storage");
  FLASH_TEST_REQUIRE(flash_write_block_metadata(0, 1) &&
                         flash_write_block_metadata(1, 2),
                     "Commit index test blocks");
  const uint32_t base = flash_get_block_address(0);
  const uint32_t other = flash_get_block_address(1);
  const uint8_t payload[] = {0xAB, 0xCD};
  uint32_t sequenceNum = 0;
  RecordType type = FLASH_STORAGE_TYPE_SETTINGS;

  // distribute the maximum number of repeated sequences across two blocks
  for (uint32_t i = 0; i < NUM_SUPPORTED_REPEAT_SEQUENCE_NUMS; i++) {
    uint32_t address =
        i == 0 ? base + FLASH_PAGE_SIZE : other + i * FLASH_PAGE_SIZE;
    FLASH_TEST_REQUIRE(test_write_flash_record(address, type, 5, payload,
                                               sizeof(payload), false),
                       "Write repeated sequence %u", (unsigned int)i);
  }
  FLASH_TEST_REQUIRE(flash_find_record(type, &sequenceNum) ==
                             base + FLASH_PAGE_SIZE &&
                         sequenceNum == 5,
                     "Lookup accepts maximum number of ties");
  for (uint32_t i = 0; i < NUM_SUPPORTED_REPEAT_SEQUENCE_NUMS; i++) {
    uintptr_t address =
        i == 0 ? base + FLASH_PAGE_SIZE : other + i * FLASH_PAGE_SIZE;
    FLASH_TEST_REQUIRE(currentFlashRecordLocation.newestAddress[type][i] ==
                           address,
                       "Index contains repeated address %u", (unsigned int)i);
  }
  FlashRecordIndex previousIndex = currentFlashRecordLocation;
  FLASH_TEST_REQUIRE(
      test_write_flash_record(other + NUM_SUPPORTED_REPEAT_SEQUENCE_NUMS *
                                          FLASH_PAGE_SIZE,
                              type, 5, payload, sizeof(payload), false),
      "Write one more tie than index capacity");
  FLASH_TEST_REQUIRE(flash_find_record(type, &sequenceNum) == 0 &&
                         sequenceNum == UINT32_MAX,
                     "Index reports overflow without writing past array");
  FLASH_TEST_REQUIRE(memcmp(&previousIndex, &currentFlashRecordLocation,
                            sizeof(previousIndex)) == 0,
                     "Failed rebuild leaves previous RAM index unchanged");
  FLASH_TEST_REQUIRE(!flash_write_record(payload, sizeof(payload), type, 0),
                     "Write rejects lookup failure");

  // the overflow no longer matters when an even newer record exists
  FLASH_TEST_REQUIRE(
      test_write_flash_record(
          other + (NUM_SUPPORTED_REPEAT_SEQUENCE_NUMS + 1U) * FLASH_PAGE_SIZE,
          type, 6, payload, sizeof(payload), false),
      "Program newer record after duplicate overflow");
  FLASH_TEST_REQUIRE(flash_find_record(type, &sequenceNum) ==
                             other + (NUM_SUPPORTED_REPEAT_SEQUENCE_NUMS + 1U) *
                                         FLASH_PAGE_SIZE &&
                         sequenceNum == 6,
                     "Newer sequence clears duplicate overflow");
  for (uint32_t i = 1; i < NUM_SUPPORTED_REPEAT_SEQUENCE_NUMS; i++) {
    FLASH_TEST_REQUIRE(currentFlashRecordLocation.newestAddress[type][i] == 0,
                       "Old repeated index slot %u cleared", (unsigned int)i);
  }
  FLASH_TEST_REQUIRE(test_write_flash_record(base + 2U * FLASH_PAGE_SIZE, type,
                                             UINT32_MAX, payload,
                                             sizeof(payload), false),
                     "Program maximum sequence number");
  FLASH_TEST_REQUIRE(flash_find_record(type, &sequenceNum) ==
                             base + 2U * FLASH_PAGE_SIZE &&
                         sequenceNum == UINT32_MAX,
                     "Maximum sequence remains readable");
  FLASH_TEST_REQUIRE(
      !flash_write_record(payload, sizeof(payload), type, 0) &&
          !test_flash_write_record(payload, sizeof(payload), type, 0),
      "Reject sequence wraparound");
  return true;
}

// ============================================================
// TEST 6: MAXIMUM SIZE AND BLOCK FULL
// ============================================================

static bool test_flash_max_payload(void) {
  uart_puts("\r\n--- MAXIMUM PAYLOAD TEST ---\r\n");
  FLASH_TEST_REQUIRE(test_erase_storage(), "Erase reserved storage");
  FLASH_TEST_REQUIRE(flash_write_block_metadata(0, 1),
                     "Commit maximum payload block");
  for (uint32_t i = 0; i < sizeof(maxPayload); i++) {
    maxPayload[i] = (uint8_t)(i & 0xFFU);
  }
  FLASH_TEST_REQUIRE(flash_write_record(maxPayload, sizeof(maxPayload),
                                        FLASH_STORAGE_TYPE_IMAGE, 0),
                     "Write maximum payload across all data pages");
  uint32_t bytesRead = 0;
  FLASH_TEST_REQUIRE(flash_read_latest_record(FLASH_STORAGE_TYPE_IMAGE,
                                              readBuffer, sizeof(readBuffer),
                                              &bytesRead) &&
                         bytesRead == FLASH_BLOCK_DATA_SIZE &&
                         memcmp(readBuffer + sizeof(FlashRecordHeader),
                                maxPayload, sizeof(maxPayload)) == 0,
                     "Read and verify maximum payload");
  FLASH_TEST_REQUIRE(
      flash_find_free_pages(1, 0) == 0 &&
          !flash_write_record(maxPayload, 1, FLASH_STORAGE_TYPE_SETTINGS, 0) &&
          !test_flash_write_record(maxPayload, FLASH_PAGE_SIZE,
                                   FLASH_STORAGE_TYPE_SETTINGS, 0),
      "Reject writes to completely full data region");
  FLASH_TEST_REQUIRE(flash_find_free_pages(FLASH_DATA_PAGES_PER_BLOCK, 1) ==
                         flash_get_block_address(1) + FLASH_PAGE_SIZE,
                     "Maximum record does not occupy next block");
  FlashBlockMetaData metaData;
  FlashBlockState blockState;
  FLASH_TEST_REQUIRE(flash_read_block_metadata(1, &metaData, &blockState) &&
                         blockState == FLASH_BLOCK_STATE_EMPTY,
                     "Next block remains completely erased");
  return true;
}

// ============================================================
// TEST 7: INTERRUPTED RECORD WRITE
// ============================================================

static bool test_flash_interrupted_write(void) {
  uart_puts("\r\n--- INTERRUPTED WRITE TESTS ---\r\n");
  FLASH_TEST_REQUIRE(test_erase_storage(), "Erase reserved storage");
  FLASH_TEST_REQUIRE(flash_write_block_metadata(0, 1),
                     "Commit fault test block");
  const uint32_t base = flash_get_block_address(0);
  const uint32_t pageSize = FLASH_PAGE_SIZE;
  uint8_t payload[FLASH_PAGE_SIZE];
  uint8_t newPayload[2U * FLASH_PAGE_SIZE];
  memset(payload, 0xAA, sizeof(payload));
  memset(newPayload, 0xBB, sizeof(newPayload));
  FLASH_TEST_REQUIRE(flash_write_record(payload, sizeof(payload),
                                        FLASH_STORAGE_TYPE_SETTINGS, 0),
                     "Write valid two page record");
  FLASH_TEST_REQUIRE(test_flash_write_record(newPayload, sizeof(newPayload),
                                             FLASH_STORAGE_TYPE_SETTINGS, 0),
                     "Simulate interruption before programming header page");

  // discard the RAM index and verify only the committed record can be found
  memset(&currentFlashRecordLocation, 0, sizeof(currentFlashRecordLocation));
  uint32_t bytesRead = 0;
  uint32_t sequenceNum = 0;
  FLASH_TEST_REQUIRE(flash_find_record(FLASH_STORAGE_TYPE_SETTINGS,
                                       &sequenceNum) == base + pageSize &&
                         sequenceNum == 1,
                     "Incomplete write does not replace valid sequence");
  FLASH_TEST_REQUIRE(
      flash_read_latest_record(FLASH_STORAGE_TYPE_SETTINGS, readBuffer,
                               sizeof(readBuffer), &bytesRead) &&
          bytesRead == sizeof(FlashRecordHeader) + sizeof(payload) &&
          memcmp(readBuffer + sizeof(FlashRecordHeader), payload,
                 sizeof(payload)) == 0,
      "Original payload survives incomplete write");
  FlashRecord records[FLASH_PAGES_PER_BLOCK];
  uint32_t len = 0;
  FLASH_TEST_REQUIRE(
      flash_storage_analyze_block(records, FLASH_PAGES_PER_BLOCK, &len, base) &&
          records[3].flashRecordState == FLASH_STATE_ERASED &&
          records[4].flashRecordState == FLASH_STATE_INVALID &&
          records[5].flashRecordState == FLASH_STATE_INVALID,
      "Unwritten header is erased and orphaned pages are invalid");
  FLASH_TEST_REQUIRE(flash_find_free_pages(1, 0) == base + 3U * pageSize &&
                         flash_find_free_pages(2, 0) == base + 6U * pageSize,
                     "Allocator avoids orphaned continuation pages");
  FLASH_TEST_REQUIRE(flash_write_record(newPayload, sizeof(newPayload),
                                        FLASH_STORAGE_TYPE_SETTINGS, 0),
                     "Retry interrupted write in available space");
  FLASH_TEST_REQUIRE(flash_find_record(FLASH_STORAGE_TYPE_SETTINGS,
                                       &sequenceNum) == base + 6U * pageSize &&
                         sequenceNum == 2,
                     "Retry uses next committed sequence");
  FLASH_TEST_REQUIRE(
      flash_read_latest_record(FLASH_STORAGE_TYPE_SETTINGS, readBuffer,
                               sizeof(readBuffer), &bytesRead) &&
          bytesRead == sizeof(FlashRecordHeader) + sizeof(newPayload) &&
          memcmp(readBuffer + sizeof(FlashRecordHeader), newPayload,
                 sizeof(newPayload)) == 0,
      "Verify retried payload");
  return true;
}

// ============================================================
// TEST 8: STORAGE INITIALIZATION AND GLOBAL BLOCK STATISTICS
// ============================================================

// check every field without comparing structure padding
static bool test_block_info_matches(const FlashBlock *block,
                                    uint32_t blockIndex, uint32_t generation,
                                    FlashBlockState state, uint32_t freePages,
                                    uint32_t livePages, uint32_t stalePages,
                                    uint32_t invalidPages) {
  return block->blockAddress == flash_get_block_address(blockIndex) &&
         block->generationNumber == generation && block->blockState == state &&
         block->numFreePages == freePages && block->numLivePages == livePages &&
         block->numStalePages == stalePages &&
         block->numInvalidPages == invalidPages;
}

// capture the flash contents one physical page at a time
static bool test_capture_flash_crc(
    uint32_t checksums[NUM_FLASH_BLOCKS][FLASH_PAGES_PER_BLOCK]) {
  uint8_t pageBuffer[FLASH_PAGE_SIZE];
  for (uint32_t blockIndex = 0; blockIndex < NUM_FLASH_BLOCKS; blockIndex++) {
    uint32_t base = flash_get_block_address(blockIndex);
    for (uint32_t pageIndex = 0; pageIndex < FLASH_PAGES_PER_BLOCK;
         pageIndex++) {
      if (!nvmctrl_read_flash(base + pageIndex * FLASH_PAGE_SIZE, pageBuffer,
                              sizeof(pageBuffer))) {
        return false;
      }
      checksums[blockIndex][pageIndex] =
          crc32_calculate(pageBuffer, sizeof(pageBuffer));
    }
  }
  return true;
}

static bool test_flash_initialization(void) {
  uart_puts("\r\n--- STORAGE INITIALIZATION TESTS ---\r\n");
  const uint32_t base = flash_get_block_address(0);
  const uint32_t other = flash_get_block_address(1);
  const uint32_t pageSize = FLASH_PAGE_SIZE;
  const uint8_t payload[] = {0x10, 0x20, 0x30};
  const uint8_t marker = 0x00U;
  FlashBlock blocks[NUM_FLASH_BLOCKS + 1U];
  FlashBlock directBlock;
  uint32_t before[NUM_FLASH_BLOCKS][FLASH_PAGES_PER_BLOCK];
  uint32_t after[NUM_FLASH_BLOCKS][FLASH_PAGES_PER_BLOCK];
  uint8_t image[FLASH_PAGE_SIZE];
  memset(image, 0xFF, sizeof(image));
  image[0] = 0x12U;

  // erase storage and fill RAM with a known pattern to detect incomplete
  // initialization
  FLASH_TEST_REQUIRE(test_erase_storage(),
                     "Erase storage for initialization tests");
  memset(blocks, 0xA5, sizeof(blocks));
  memset(&directBlock, 0xA5, sizeof(directBlock));
  unsigned char untouched[sizeof(FlashBlock)];
  memset(untouched, 0xA5, sizeof(untouched));

  FLASH_TEST_REQUIRE(!flash_storage_init(NULL, NUM_FLASH_BLOCKS),
                     "Init rejects NULL block array");
  FLASH_TEST_REQUIRE(!flash_storage_init(blocks, 0) &&
                         !flash_storage_init(blocks, NUM_FLASH_BLOCKS - 1U),
                     "Init rejects insufficient capacity in entries");
  FLASH_TEST_REQUIRE(!flash_update_block_info(NUM_FLASH_BLOCKS, &directBlock) &&
                         !flash_update_block_info(UINT32_MAX, &directBlock) &&
                         !flash_update_block_info(0, NULL),
                     "Block update rejects invalid inputs");
  FLASH_TEST_REQUIRE(memcmp(&directBlock, untouched, sizeof(directBlock)) == 0,
                     "Invalid block update leaves output unchanged");
  bool unchanged = true;
  for (uint32_t i = 0; i <= NUM_FLASH_BLOCKS; i++) {
    if (memcmp(&blocks[i], untouched, sizeof(FlashBlock)) != 0) {
      unchanged = false;
    }
  }
  FLASH_TEST_REQUIRE(unchanged, "Invalid init leaves output unchanged");

  // initialize completely erased storage with exactly the required capacity
  memset(&currentFlashRecordLocation, 0xA5, sizeof(currentFlashRecordLocation));
  FLASH_TEST_REQUIRE(flash_storage_init(blocks, NUM_FLASH_BLOCKS),
                     "Initialize erased storage with exact capacity");
  for (uint32_t i = 0; i < NUM_FLASH_BLOCKS; i++) {
    FLASH_TEST_REQUIRE(
        test_block_info_matches(&blocks[i], i, 0, FLASH_BLOCK_STATE_EMPTY,
                                FLASH_DATA_PAGES_PER_BLOCK, 0, 0, 0),
        "Block %u is EMPTY with all data pages free", (unsigned int)i);
  }
  FLASH_TEST_REQUIRE(
      memcmp(&blocks[NUM_FLASH_BLOCKS], untouched, sizeof(FlashBlock)) == 0,
      "Init does not write past supplied capacity");
  FlashRecordIndex emptyIndex = {0};
  FLASH_TEST_REQUIRE(
      memcmp(&currentFlashRecordLocation, &emptyIndex, sizeof(emptyIndex)) == 0,
      "Empty init clears previous RAM record index");
  FLASH_TEST_REQUIRE(
      flash_update_block_info(0, &directBlock) &&
          test_block_info_matches(&directBlock, 0, 0, FLASH_BLOCK_STATE_EMPTY,
                                  FLASH_DATA_PAGES_PER_BLOCK, 0, 0, 0),
      "Direct update initializes empty block");

  // commit block 0 but leave block 1 with an uncommitted record
  FLASH_TEST_REQUIRE(flash_write_block_metadata(0, 10), "Commit empty block 0");
  FLASH_TEST_REQUIRE(test_write_flash_record(other + pageSize,
                                             FLASH_STORAGE_TYPE_SETTINGS, 100,
                                             payload, sizeof(payload), false),
                     "Stage record in uncommitted block 1");
  FLASH_TEST_REQUIRE(flash_storage_init(blocks, NUM_FLASH_BLOCKS + 1U),
                     "Initialize committed and uncommitted blocks");
  FLASH_TEST_REQUIRE(
      test_block_info_matches(&blocks[0], 0, 10, FLASH_BLOCK_STATE_WRITEABLE,
                              FLASH_DATA_PAGES_PER_BLOCK, 0, 0, 0),
      "Committed empty block is WRITEABLE");
  FLASH_TEST_REQUIRE(test_block_info_matches(&blocks[1], 1, 0,
                                             FLASH_BLOCK_STATE_CORRUPTED, 0, 0,
                                             0, 0),
                     "Uncommitted block is quarantined");
  FLASH_TEST_REQUIRE(
      memcmp(&currentFlashRecordLocation, &emptyIndex, sizeof(emptyIndex)) == 0,
      "Init excludes uncommitted records from index");
  FLASH_TEST_REQUIRE(
      memcmp(&blocks[NUM_FLASH_BLOCKS], untouched, sizeof(FlashBlock)) == 0,
      "Extra capacity is not modified");
  FLASH_TEST_REQUIRE(flash_update_block_info(1, &directBlock) &&
                         test_block_info_matches(&directBlock, 1, 0,
                                                 FLASH_BLOCK_STATE_CORRUPTED, 0,
                                                 0, 0, 0),
                     "Direct update quarantines dirty block");
  // verify block information after a normal record write and a fresh init
  FLASH_TEST_REQUIRE(flash_write_record(payload, sizeof(payload),
                                        FLASH_STORAGE_TYPE_SETTINGS, 0),
                     "Write first settings record to committed block");
  FLASH_TEST_REQUIRE(
      flash_storage_init(blocks, NUM_FLASH_BLOCKS) &&
          test_block_info_matches(&blocks[0], 0, 10,
                                  FLASH_BLOCK_STATE_WRITEABLE,
                                  FLASH_DATA_PAGES_PER_BLOCK - 1U, 1, 0, 0) &&
          currentFlashRecordLocation
                  .newestSequenceNum[FLASH_STORAGE_TYPE_SETTINGS] == 1,
      "Init refreshes statistics after normal record write");
  FLASH_TEST_REQUIRE(nvmctrl_erase_block(other),
                     "Erase staged block for mixed fixture");
  FLASH_TEST_REQUIRE(flash_write_block_metadata(1, 2),
                     "Commit block 1 with older generation");

  // block 0: local stale settings, globally stale settings, two history
  // records, a two page image with an erased continuation, and a record on the
  // last page
  FLASH_TEST_REQUIRE(
      test_write_flash_record(base + 2U * pageSize, FLASH_STORAGE_TYPE_SETTINGS,
                              2, payload, sizeof(payload), false) &&
          test_write_flash_record(base + 3U * pageSize,
                                  FLASH_STORAGE_TYPE_GAME_HISTORY, 1, payload,
                                  sizeof(payload), false) &&
          test_write_flash_record(base + 4U * pageSize,
                                  FLASH_STORAGE_TYPE_IMAGE, 5, image,
                                  sizeof(image), false) &&
          test_write_flash_record(base + 6U * pageSize,
                                  FLASH_STORAGE_TYPE_GAME_HISTORY, 2, payload,
                                  sizeof(payload), false) &&
          test_write_flash_record(base + 15U * pageSize,
                                  FLASH_STORAGE_TYPE_GAME_HISTORY, 3, payload,
                                  sizeof(payload), false),
      "Program mixed block 0 including last physical page");

  // block 1: newer settings, tied image, newer history, and invalid high
  // sequence
  FLASH_TEST_REQUIRE(
      test_write_flash_record(other + pageSize, FLASH_STORAGE_TYPE_SETTINGS, 3,
                              payload, sizeof(payload), false) &&
          test_write_flash_record(other + 2U * pageSize,
                                  FLASH_STORAGE_TYPE_IMAGE, 5, image,
                                  sizeof(image), false) &&
          test_write_flash_record(other + 4U * pageSize,
                                  FLASH_STORAGE_TYPE_GAME_HISTORY, 4, payload,
                                  sizeof(payload), false) &&
          test_write_flash_record(other + 5U * pageSize,
                                  FLASH_STORAGE_TYPE_SETTINGS, 99, payload,
                                  sizeof(payload), true),
      "Program mixed block 1 including tie and bad CRC");
  FLASH_TEST_REQUIRE(test_capture_flash_crc(before),
                     "Capture flash contents before init");
  memset(blocks, 0xA5, sizeof(blocks));
  memset(&currentFlashRecordLocation, 0xA5, sizeof(currentFlashRecordLocation));
  FLASH_TEST_REQUIRE(flash_storage_init(blocks, NUM_FLASH_BLOCKS),
                     "Rebuild mixed storage from flash");
  FLASH_TEST_REQUIRE(
      test_block_info_matches(&blocks[0], 0, 10, FLASH_BLOCK_STATE_WRITEABLE, 8,
                              5, 2, 0),
      "Block 0 counts local/global stale, old history and both image pages");
  FLASH_TEST_REQUIRE(test_block_info_matches(&blocks[1], 1, 2,
                                             FLASH_BLOCK_STATE_WRITEABLE, 10, 4,
                                             0, 1),
                     "Block 1 counts live tie and invalid CRC");
  FLASH_TEST_REQUIRE(
      currentFlashRecordLocation
                  .newestSequenceNum[FLASH_STORAGE_TYPE_SETTINGS] == 3 &&
          currentFlashRecordLocation.newestAddress[FLASH_STORAGE_TYPE_SETTINGS]
                                                  [0] == other + pageSize,
      "Newest settings ignores block generation and bad CRC");
  FLASH_TEST_REQUIRE(
      currentFlashRecordLocation
                  .newestSequenceNum[FLASH_STORAGE_TYPE_GAME_HISTORY] == 4 &&
          currentFlashRecordLocation
                  .newestAddress[FLASH_STORAGE_TYPE_GAME_HISTORY][0] ==
              other + 4U * pageSize,
      "Init tracks newest history without discarding older history");
  FLASH_TEST_REQUIRE(
      currentFlashRecordLocation.newestSequenceNum[FLASH_STORAGE_TYPE_IMAGE] ==
              5 &&
          currentFlashRecordLocation.newestAddress[FLASH_STORAGE_TYPE_IMAGE]
                                                  [0] == base + 4U * pageSize &&
          currentFlashRecordLocation.newestAddress[FLASH_STORAGE_TYPE_IMAGE]
                                                  [1] == other + 2U * pageSize,
      "Init retains both highest image records across blocks");
  FlashRecordIndex previousIndex = currentFlashRecordLocation;
  FLASH_TEST_REQUIRE(flash_update_block_info(0, &directBlock) &&
                         test_block_info_matches(&directBlock, 0, 10,
                                                 FLASH_BLOCK_STATE_WRITEABLE, 8,
                                                 5, 2, 0),
                     "Direct block update agrees with initialized statistics");
  FLASH_TEST_REQUIRE(memcmp(&currentFlashRecordLocation, &previousIndex,
                            sizeof(previousIndex)) == 0,
                     "Block update does not modify global index");

  // clear RAM again to simulate startup and verify reproducible statistics
  memset(blocks, 0x5A, sizeof(blocks));
  memset(&currentFlashRecordLocation, 0, sizeof(currentFlashRecordLocation));
  FLASH_TEST_REQUIRE(flash_storage_init(blocks, NUM_FLASH_BLOCKS),
                     "Repeat initialization after clearing RAM");
  FLASH_TEST_REQUIRE(
      test_block_info_matches(&blocks[0], 0, 10, FLASH_BLOCK_STATE_WRITEABLE, 8,
                              5, 2, 0) &&
          test_block_info_matches(&blocks[1], 1, 2, FLASH_BLOCK_STATE_WRITEABLE,
                                  10, 4, 0, 1) &&
          memcmp(&currentFlashRecordLocation, &previousIndex,
                 sizeof(previousIndex)) == 0,
      "Repeated init reconstructs identical block information and index");
  for (uint32_t i = 2; i < NUM_FLASH_BLOCKS; i++) {
    FLASH_TEST_REQUIRE(
        test_block_info_matches(&blocks[i], i, 0, FLASH_BLOCK_STATE_EMPTY,
                                FLASH_DATA_PAGES_PER_BLOCK, 0, 0, 0),
        "Unused block %u remains EMPTY", (unsigned int)i);
  }
  FLASH_TEST_REQUIRE(
      test_capture_flash_crc(after) &&
          memcmp(before, after, sizeof(before)) == 0,
      "Initialization and block update preserve flash page contents");

  // create a stale-only block and a block with all data pages live
  FLASH_TEST_REQUIRE(test_erase_storage(),
                     "Erase storage for reclaimable and full fixtures");
  FLASH_TEST_REQUIRE(flash_write_block_metadata(0, 1) &&
                         flash_write_block_metadata(1, 2),
                     "Commit both classification blocks");
  memset(maxPayload, 0xAA, sizeof(maxPayload));
  FLASH_TEST_REQUIRE(
      test_write_flash_record(base + pageSize, FLASH_STORAGE_TYPE_SETTINGS, 1,
                              image, sizeof(image), false) &&
          test_write_flash_record(other + pageSize, FLASH_STORAGE_TYPE_SETTINGS,
                                  2, maxPayload, sizeof(maxPayload), false),
      "Program stale two page record and full newer record");
  FLASH_TEST_REQUIRE(flash_storage_init(blocks, NUM_FLASH_BLOCKS),
                     "Initialize stale-only and full blocks");
  FLASH_TEST_REQUIRE(test_block_info_matches(&blocks[0], 0, 1,
                                             FLASH_BLOCK_STATE_RECLAIMABLE, 13,
                                             0, 2, 0),
                     "Stale-only block is RECLAIMABLE with free pages");
  FLASH_TEST_REQUIRE(test_block_info_matches(&blocks[1], 1, 2,
                                             FLASH_BLOCK_STATE_FULL, 0,
                                             FLASH_DATA_PAGES_PER_BLOCK, 0, 0),
                     "Full block with live records is FULL");

  // a completely occupied invalid-only block must be reclaimable rather than
  // full
  FLASH_TEST_REQUIRE(nvmctrl_erase_block(base) &&
                         flash_write_block_metadata(0, 3),
                     "Prepare invalid-only block");
  for (uint32_t pageIndex = FLASH_METADATA_PAGES_PER_BLOCK;
       pageIndex < FLASH_PAGES_PER_BLOCK; pageIndex++) {
    FLASH_TEST_REQUIRE(
        nvmctrl_write_page(base + pageIndex * pageSize, &marker, 1),
        "Program invalid page %u", (unsigned int)pageIndex);
  }
  FLASH_TEST_REQUIRE(flash_storage_init(blocks, NUM_FLASH_BLOCKS) &&
                         test_block_info_matches(
                             &blocks[0], 0, 3, FLASH_BLOCK_STATE_RECLAIMABLE, 0,
                             0, 0, FLASH_DATA_PAGES_PER_BLOCK),
                     "Full invalid-only block is RECLAIMABLE, not FULL");

  // corrupted metadata with programmed data must not contribute records to the
  // index
  FLASH_TEST_REQUIRE(nvmctrl_erase_block(base),
                     "Erase block for invalid metadata fixture");
  FlashBlockMetaData bad = {
      .magicNumber = TEST_BLOCK_MAGIC, .generationNumber = 9, .checkSum = 0};
  bad.checkSum = crc32_calculate((const uint8_t *)&bad, sizeof(bad)) ^ 1U;
  FLASH_TEST_REQUIRE(
      nvmctrl_write_page(base, (const uint8_t *)&bad, sizeof(bad)) &&
          test_write_flash_record(base + pageSize, FLASH_STORAGE_TYPE_SETTINGS,
                                  99, payload, sizeof(payload), false),
      "Program bad metadata and otherwise valid record");
  FLASH_TEST_REQUIRE(
      flash_storage_init(blocks, NUM_FLASH_BLOCKS) &&
          test_block_info_matches(&blocks[0], 0, 0, FLASH_BLOCK_STATE_CORRUPTED,
                                  0, 0, 0, 0) &&
          currentFlashRecordLocation
                  .newestSequenceNum[FLASH_STORAGE_TYPE_SETTINGS] == 2,
      "Init quarantines invalid metadata and ignores its records");

  // force global index rebuild failure using too many records with the same
  // sequence
  FLASH_TEST_REQUIRE(test_erase_storage() && flash_write_block_metadata(0, 1),
                     "Prepare index overflow fixture");
  for (uint32_t i = 0; i <= NUM_SUPPORTED_REPEAT_SEQUENCE_NUMS; i++) {
    FLASH_TEST_REQUIRE(test_write_flash_record(base + (i + 1U) * pageSize,
                                               FLASH_STORAGE_TYPE_SETTINGS, 5,
                                               payload, sizeof(payload), false),
                       "Program tied record %u", (unsigned int)i);
  }
  memset(blocks, 0xA5, sizeof(blocks));
  previousIndex = currentFlashRecordLocation;
  FLASH_TEST_REQUIRE(!flash_storage_init(blocks, NUM_FLASH_BLOCKS),
                     "Init propagates global record index rebuild failure");
  unchanged = true;
  for (uint32_t i = 0; i <= NUM_FLASH_BLOCKS; i++) {
    if (memcmp(&blocks[i], untouched, sizeof(FlashBlock)) != 0) {
      unchanged = false;
    }
  }
  FLASH_TEST_REQUIRE(
      unchanged && memcmp(&currentFlashRecordLocation, &previousIndex,
                          sizeof(previousIndex)) == 0,
      "Failed index rebuild leaves block array and previous index unchanged");
  return true;
}

// ============================================================
// TEST 9: MANAGED STORAGE AND GARBAGE COLLECTION
// ============================================================

#define TEST_GC_MAGIC 0x46534743U
#define TEST_GC_LIVE_PAGES 4U
#define TEST_GC_SETTINGS_SEQUENCE 11U

// Deliberately mirror the private on-flash GC commit layout for recovery
// fixtures. Do not expose or modify the production storage API for tests.
typedef struct {
  FlashBlockMetaData base;
  uint32_t victimBlockIndex;
  uint32_t victimGeneration;
  uint32_t copiedPages;
  uint32_t copiedCRC;
} TestMigrationMetadata;

_Static_assert(sizeof(TestMigrationMetadata) == 28U,
               "Update GC recovery fixture if metadata format changes");

static uint8_t gcHistory[700];
static const uint8_t gcHistory2[] = {0x12, 0x34, 0x56, 0x78};
static uint8_t gcSettings[20];
static uint8_t gcPacked[TEST_GC_LIVE_PAGES * FLASH_PAGE_SIZE];

static bool test_gc_latest(RecordType type, uint32_t sequence,
                           const uint8_t *payload, uint32_t size) {
  uint32_t bytes = 0;
  FlashRecordHeader header;
  if (!flash_read_latest_record(type, readBuffer, sizeof(readBuffer), &bytes) ||
      bytes != sizeof(header) + size)
    return false;
  memcpy(&header, readBuffer, sizeof(header));
  return header.storageType == type && header.sequenceNumber == sequence &&
         header.payloadLength == size &&
         memcmp(readBuffer + sizeof(header), payload, size) == 0;
}

static bool test_gc_reserve(void) {
  uint32_t empty = 0;
  for (uint32_t i = 0; i < NUM_FLASH_BLOCKS; i++) {
    FlashBlockMetaData metadata;
    FlashBlockState state;
    if (!flash_read_block_metadata(i, &metadata, &state) ||
        (state != FLASH_BLOCK_STATE_EMPTY &&
         state != FLASH_BLOCK_STATE_VALID_DATA))
      return false;
    if (state == FLASH_BLOCK_STATE_EMPTY)
      empty++;
  }
  return empty > 0U;
}

static bool test_gc_block_state(uint32_t block, FlashBlockState expected) {
  FlashBlockMetaData metadata;
  FlashBlockState state;
  return flash_read_block_metadata(block, &metadata, &state) &&
         state == expected;
}

// Full victim: 2-page history, 1-page history, 11 settings versions,
// and one orphan page. Retention leaves exactly four live data pages.
// Retain a byte-exact packed image (including erased padding) independently.
static bool test_gc_fixture(void) {
  uint32_t base = flash_get_block_address(0);
  memset(gcHistory, 0xD3, sizeof(gcHistory));
  memset(gcSettings, 0x37, sizeof(gcSettings));
  if (!test_erase_storage() || !flash_write_block_metadata(0, 1U) ||
      !test_write_flash_record(base + FLASH_PAGE_SIZE,
                               FLASH_STORAGE_TYPE_GAME_HISTORY, 1U, gcHistory,
                               sizeof(gcHistory), false) ||
      !test_write_flash_record(base + 3U * FLASH_PAGE_SIZE,
                               FLASH_STORAGE_TYPE_GAME_HISTORY, 2U, gcHistory2,
                               sizeof(gcHistory2), false))
    return false;
  for (uint32_t seq = 1; seq <= TEST_GC_SETTINGS_SEQUENCE; seq++) {
    gcSettings[0] = (uint8_t)seq;
    if (!test_write_flash_record(base + (seq + 3U) * FLASH_PAGE_SIZE,
                                 FLASH_STORAGE_TYPE_SETTINGS, seq, gcSettings,
                                 sizeof(gcSettings), false))
      return false;
  }
  const uint8_t orphan = 0U;
  if (!nvmctrl_write_page(base + 15U * FLASH_PAGE_SIZE, &orphan, 1U) ||
      !nvmctrl_read_flash(base + FLASH_PAGE_SIZE, gcPacked,
                          3U * FLASH_PAGE_SIZE) ||
      !nvmctrl_read_flash(base + 14U * FLASH_PAGE_SIZE,
                          gcPacked + 3U * FLASH_PAGE_SIZE, FLASH_PAGE_SIZE))
    return false;
  return true;
}

// Check all four retained physical pages, not just the latest history record.
static bool test_gc_packed_matches(uint32_t block) {
  return nvmctrl_read_flash(flash_get_block_address(block) + FLASH_PAGE_SIZE,
                            readBuffer, sizeof(gcPacked)) &&
         memcmp(readBuffer, gcPacked, sizeof(gcPacked)) == 0;
}

static bool test_gc_retained(void) {
  return test_gc_latest(FLASH_STORAGE_TYPE_SETTINGS, TEST_GC_SETTINGS_SEQUENCE,
                        gcSettings, sizeof(gcSettings)) &&
         test_gc_latest(FLASH_STORAGE_TYPE_GAME_HISTORY, 2U, gcHistory2,
                        sizeof(gcHistory2));
}

static bool test_flash_managed_gc(void) {
  uart_puts("\r\n--- MANAGED STORAGE AND GC TESTS ---\r\n");
  FlashBlock blocks[NUM_FLASH_BLOCKS];
  uint32_t before[NUM_FLASH_BLOCKS][FLASH_PAGES_PER_BLOCK];
  uint32_t after[NUM_FLASH_BLOCKS][FLASH_PAGES_PER_BLOCK];
  uint8_t settings[20];
  memset(settings, 0x7BU, sizeof(settings));

  FLASH_TEST_REQUIRE(test_erase_storage() && flash_storage_initialize(),
                     "Initialize empty managed storage");
  FLASH_TEST_REQUIRE(
      !flash_storage_write(NULL, sizeof(settings),
                           FLASH_STORAGE_TYPE_SETTINGS) &&
          !flash_storage_write(settings, 0, FLASH_STORAGE_TYPE_SETTINGS) &&
          !flash_storage_write(settings, FLASH_MAX_PAYLOAD_SIZE + 1U,
                               FLASH_STORAGE_TYPE_SETTINGS) &&
          !flash_storage_write(settings, sizeof(settings), (RecordType)255),
      "Managed write rejects invalid arguments");
  FLASH_TEST_REQUIRE(
      flash_storage_write(settings, sizeof(settings),
                          FLASH_STORAGE_TYPE_SETTINGS) &&
          test_gc_latest(FLASH_STORAGE_TYPE_SETTINGS, 1U, settings,
                         sizeof(settings)) &&
          test_gc_reserve(),
      "First managed write activates a block and preserves reserve");
  FLASH_TEST_REQUIRE(flash_storage_initialize() &&
                         test_gc_latest(FLASH_STORAGE_TYPE_SETTINGS, 1U,
                                        settings, sizeof(settings)),
                     "Managed startup retains committed record");

  FLASH_TEST_REQUIRE(
      test_gc_fixture() && flash_storage_initialize(),
      "Prepare full victim with stale, invalid and live records");
  FLASH_TEST_REQUIRE(flash_storage_init(blocks, NUM_FLASH_BLOCKS) &&
                         test_block_info_matches(&blocks[0], 0, 1,
                                                 FLASH_BLOCK_STATE_FULL, 0, 4,
                                                 10, 1) &&
                         flash_storage_initialize(),
                     "Victim statistics match retention policy");
  FLASH_TEST_REQUIRE(
      test_capture_flash_crc(before) && !flash_garbage_collect(0) &&
          !flash_garbage_collect(FLASH_DATA_PAGES_PER_BLOCK + 1U) &&
          !flash_garbage_collect(FLASH_DATA_PAGES_PER_BLOCK) &&
          test_capture_flash_crc(after) &&
          memcmp(before, after, sizeof(before)) == 0,
      "GC rejects impossible requests without changing flash");
  FLASH_TEST_REQUIRE(flash_garbage_collect(11U),
                     "Explicit GC reclaims full victim");
  FLASH_TEST_REQUIRE(test_gc_block_state(0, FLASH_BLOCK_STATE_EMPTY) &&
                         test_gc_packed_matches(1) && test_gc_retained(),
                     "GC erases source and preserves exact record bytes and "
                     "both history records");
  FLASH_TEST_REQUIRE(
      flash_storage_init(blocks, NUM_FLASH_BLOCKS) &&
          test_block_info_matches(&blocks[1], 1, 2, FLASH_BLOCK_STATE_WRITEABLE,
                                  11, 4, 0, 0) &&
          flash_storage_initialize(),
      "GC increments generation and removes stale and invalid pages");
  FLASH_TEST_REQUIRE(flash_storage_initialize() && test_gc_packed_matches(1) &&
                         test_gc_reserve(),
                     "Completed migration is safe to initialize again");

  // Repeated managed writes force GC even if more than two blocks are
  // configured.
  FLASH_TEST_REQUIRE(test_gc_fixture() && flash_storage_initialize(),
                     "Prepare managed write automatic GC fixture");
  uint32_t writes = 45U + NUM_FLASH_BLOCKS * FLASH_DATA_PAGES_PER_BLOCK;
  bool allWrites = true;
  for (uint32_t i = 0; i < writes; i++) {
    settings[0] = (uint8_t)i;
    if (!flash_storage_write(settings, sizeof(settings),
                             FLASH_STORAGE_TYPE_SETTINGS) ||
        !test_gc_latest(FLASH_STORAGE_TYPE_SETTINGS,
                        TEST_GC_SETTINGS_SEQUENCE + i + 1U, settings,
                        sizeof(settings)) ||
        !test_gc_reserve()) {
      allWrites = false;
      break;
    }
  }
  FLASH_TEST_REQUIRE(
      allWrites,
      "Repeated managed writes trigger automatic GC and retain reserve");
  FLASH_TEST_REQUIRE(
      flash_storage_initialize() &&
          test_gc_latest(FLASH_STORAGE_TYPE_SETTINGS,
                         TEST_GC_SETTINGS_SEQUENCE + writes, settings,
                         sizeof(settings)) &&
          test_gc_latest(FLASH_STORAGE_TYPE_GAME_HISTORY, 2U, gcHistory2,
                         sizeof(gcHistory2)),
      "Latest settings and history survive consecutive GC cycles and startup");
  // Find the older history by scanning valid record headers in committed
  // blocks.
  uint32_t olderHistory = 0;
  for (uint32_t b = 0; b < NUM_FLASH_BLOCKS; b++) {
    if (!test_gc_block_state(b, FLASH_BLOCK_STATE_VALID_DATA))
      continue;
    FlashRecord records[FLASH_PAGES_PER_BLOCK];
    uint32_t len = 0;
    uintptr_t base = flash_get_block_address(b);
    FLASH_TEST_REQUIRE(flash_storage_analyze_block(
                           records, FLASH_PAGES_PER_BLOCK, &len, base) &&
                           len == FLASH_PAGES_PER_BLOCK,
                       "Analyze committed block after automatic GC");
    for (uint32_t p = FLASH_METADATA_PAGES_PER_BLOCK; p < len; p++) {
      if (records[p].flashRecordState != FLASH_STATE_LIVE ||
          records[p].flashRecordAddress != base + p * FLASH_PAGE_SIZE)
        continue;
      FlashRecordHeader header;
      FLASH_TEST_REQUIRE(
          flash_read_record_header(records[p].flashRecordAddress, &header),
          "Read live record header after automatic GC");
      if (header.storageType != FLASH_STORAGE_TYPE_GAME_HISTORY ||
          header.sequenceNumber != 1U)
        continue;
      uint32_t bytes = 0;
      FLASH_TEST_REQUIRE(
          flash_read_record(records[p].flashRecordAddress, readBuffer,
                            sizeof(readBuffer), &bytes) &&
              bytes == sizeof(header) + sizeof(gcHistory) &&
              memcmp(readBuffer + sizeof(header), gcHistory,
                     sizeof(gcHistory)) == 0 &&
              memcmp(readBuffer, gcPacked, bytes) == 0,
          "Older multi-page history retains header, CRC and payload");
      olderHistory++;
    }
  }
  FLASH_TEST_REQUIRE(olderHistory == 1U,
                     "Exactly one older history record remains after GC");

  // All data pages live: no stale record may be discarded just to make room.
  FLASH_TEST_REQUIRE(test_erase_storage() && flash_storage_initialize(),
                     "Prepare all-live capacity test");
  memset(maxPayload, 0x5AU, sizeof(maxPayload));
  for (uint32_t i = 0; i < NUM_FLASH_BLOCKS - 1U; i++) {
    FLASH_TEST_REQUIRE(flash_storage_write(maxPayload, sizeof(maxPayload),
                                           FLASH_STORAGE_TYPE_GAME_HISTORY),
                       "Fill committed block with live maximum-size history");
  }
  FLASH_TEST_REQUIRE(
      test_capture_flash_crc(before) && !flash_garbage_collect(1U) &&
          !flash_storage_write(settings, sizeof(settings),
                               FLASH_STORAGE_TYPE_GAME_HISTORY) &&
          test_capture_flash_crc(after) &&
          memcmp(before, after, sizeof(before)) == 0 && test_gc_reserve(),
      "All-live capacity exhaustion preserves data and reserve");

  // Zero-live victim can be migrated without copying a data record.
  const uint8_t orphan = 0U;
  FLASH_TEST_REQUIRE(
      test_erase_storage() && flash_write_block_metadata(0, 1U) &&
          nvmctrl_write_page(flash_get_block_address(0) + FLASH_PAGE_SIZE,
                             &orphan, 1U) &&
          flash_storage_initialize() &&
          flash_garbage_collect(FLASH_DATA_PAGES_PER_BLOCK),
      "GC handles invalid-only victim with zero live pages");
  FLASH_TEST_REQUIRE(
      test_gc_block_state(0, FLASH_BLOCK_STATE_EMPTY) &&
          flash_storage_init(blocks, NUM_FLASH_BLOCKS) &&
          test_block_info_matches(&blocks[1], 1, 2, FLASH_BLOCK_STATE_WRITEABLE,
                                  FLASH_DATA_PAGES_PER_BLOCK, 0, 0, 0) &&
          flash_storage_initialize(),
      "Zero-live GC provides full writable capacity");
  return true;
}

// ============================================================
// TEST 10: PERSISTENT MIGRATION RECOVERY FIXTURES
// ============================================================

static TestMigrationMetadata test_gc_metadata(void) {
  TestMigrationMetadata m = {.base = {.magicNumber = TEST_GC_MAGIC,
                                      .generationNumber = 2U,
                                      .checkSum = 0U},
                             .victimBlockIndex = 0U,
                             .victimGeneration = 1U,
                             .copiedPages = TEST_GC_LIVE_PAGES,
                             .copiedCRC =
                                 crc32_calculate(gcPacked, sizeof(gcPacked))};
  m.base.checkSum = crc32_calculate((const uint8_t *)&m, sizeof(m));
  return m;
}

// Construct the packed destination using the same physical ordering as GC.
// These are persisted interruption fixtures, NOT actual interrupted NVM
// commands.
static bool test_gc_stage_destination(bool commit, bool tornMetadata,
                                      bool damage) {
  uint32_t dest = flash_get_block_address(1);
  uint8_t page[FLASH_PAGE_SIZE];
  const uint32_t order[] = {1U, 0U, 2U, 3U};
  for (uint32_t i = 0; i < TEST_GC_LIVE_PAGES; i++) {
    uint32_t p = order[i];
    memcpy(page, gcPacked + p * FLASH_PAGE_SIZE, sizeof(page));
    if (damage && p == 0U)
      page[0] &= 0xFDU; // clear one set magic bit
    if (!nvmctrl_write_page(dest + (p + 1U) * FLASH_PAGE_SIZE, page,
                            sizeof(page)))
      return false;
  }
  if (!commit && !tornMetadata)
    return true;
  TestMigrationMetadata m = test_gc_metadata();
  // Only a prefix of the metadata was programmed, leaving remaining bytes FF.
  uint32_t bytes = tornMetadata ? 8U : sizeof(m);
  return nvmctrl_write_page(dest, (const uint8_t *)&m, bytes);
}

static bool test_gc_recover_to(uint32_t retained, uint32_t erased) {
  memset(&currentFlashRecordLocation, 0, sizeof(currentFlashRecordLocation));
  if (!flash_storage_initialize() ||
      !test_gc_block_state(erased, FLASH_BLOCK_STATE_EMPTY) ||
      !test_gc_block_state(retained, FLASH_BLOCK_STATE_VALID_DATA) ||
      !test_gc_retained() || !test_gc_reserve())
    return false;

  // For a rolled-back migration, verify the original, non-compacted layout.
  // For a committed migration, verify all packed pages, including old history.
  if (retained == 0U) {
    uintptr_t base = flash_get_block_address(0);
    if (!nvmctrl_read_flash(base + FLASH_PAGE_SIZE, readBuffer,
                            3U * FLASH_PAGE_SIZE) ||
        memcmp(readBuffer, gcPacked, 3U * FLASH_PAGE_SIZE) != 0 ||
        !nvmctrl_read_flash(base + 14U * FLASH_PAGE_SIZE, readBuffer,
                            FLASH_PAGE_SIZE) ||
        memcmp(readBuffer, gcPacked + 3U * FLASH_PAGE_SIZE, FLASH_PAGE_SIZE) !=
            0)
      return false;
  } else if (!test_gc_packed_matches(retained)) {
    return false;
  }

  // Reinitialization must be idempotent and leave every physical page
  // unchanged.
  uint32_t before[NUM_FLASH_BLOCKS][FLASH_PAGES_PER_BLOCK];
  uint32_t after[NUM_FLASH_BLOCKS][FLASH_PAGES_PER_BLOCK];
  return test_capture_flash_crc(before) && flash_storage_initialize() &&
         test_gc_retained() && test_capture_flash_crc(after) &&
         memcmp(before, after, sizeof(before)) == 0;
}

static bool test_flash_gc_recovery(void) {
  uart_puts("\r\n--- GC MIGRATION RECOVERY FIXTURE TESTS ---\r\n");
  uint32_t source = flash_get_block_address(0);
  uint32_t dest = flash_get_block_address(1);
  uint32_t before[NUM_FLASH_BLOCKS][FLASH_PAGES_PER_BLOCK];
  uint32_t after[NUM_FLASH_BLOCKS][FLASH_PAGES_PER_BLOCK];

  // Continuation data written before the first record header; metadata absent.
  FLASH_TEST_REQUIRE(test_gc_fixture() &&
                         nvmctrl_write_page(dest + 2U * FLASH_PAGE_SIZE,
                                            gcPacked + FLASH_PAGE_SIZE, 64U),
                     "Stage interrupted continuation-page copy");
  FLASH_TEST_REQUIRE(test_gc_recover_to(0, 1),
                     "Recovery discards partial copy and preserves source");

  FLASH_TEST_REQUIRE(test_gc_fixture() &&
                         test_gc_stage_destination(false, false, false),
                     "Stage completed copy before destination metadata commit");
  FLASH_TEST_REQUIRE(test_gc_recover_to(0, 1),
                     "Recovery discards uncommitted complete copy");

  FLASH_TEST_REQUIRE(test_gc_fixture() &&
                         test_gc_stage_destination(false, true, false),
                     "Stage torn migration metadata");
  FLASH_TEST_REQUIRE(test_gc_recover_to(0, 1),
                     "Recovery discards torn commit with intact source");

  FLASH_TEST_REQUIRE(test_gc_fixture() &&
                         test_gc_stage_destination(true, false, false),
                     "Stage committed destination before source erase");
  FLASH_TEST_REQUIRE(
      test_gc_recover_to(1, 0),
      "Recovery finishes source erase and retains committed copy");

  // Recreate one possible partly-erased source image using actual erase/program
  // calls: metadata is gone, but one original valid history record survived.
  FLASH_TEST_REQUIRE(
      test_gc_fixture() && test_gc_stage_destination(true, false, false) &&
          nvmctrl_erase_block(source) &&
          nvmctrl_write_page(source + 3U * FLASH_PAGE_SIZE,
                             gcPacked + 2U * FLASH_PAGE_SIZE, FLASH_PAGE_SIZE),
      "Stage partially erased source with a surviving valid record");
  FLASH_TEST_REQUIRE(
      test_gc_recover_to(1, 0),
      "Recovery accounts for surviving record and completes erase");

  FLASH_TEST_REQUIRE(test_gc_fixture() &&
                         test_gc_stage_destination(true, false, false) &&
                         nvmctrl_erase_block(source),
                     "Stage interruption after source erase");
  FLASH_TEST_REQUIRE(test_gc_recover_to(1, 0),
                     "Recovery is idempotent after source already erased");

  // Commit metadata containing the expected CRC, but damage the actual copied
  // bytes.
  FLASH_TEST_REQUIRE(test_gc_fixture() &&
                         test_gc_stage_destination(true, false, true) &&
                         test_capture_flash_crc(before),
                     "Stage committed destination with damaged copied prefix");
  FLASH_TEST_REQUIRE(!flash_storage_initialize() &&
                         !flash_storage_write(gcSettings, sizeof(gcSettings),
                                              FLASH_STORAGE_TYPE_SETTINGS) &&
                         test_capture_flash_crc(after) &&
                         memcmp(before, after, sizeof(before)) == 0,
                     "Bad migration prefix blocks startup and preserves source "
                     "and destination");

  // Unknown scratch data must not be erased as though it were an interrupted
  // GC.
  const uint8_t orphan = 0U;
  FLASH_TEST_REQUIRE(
      test_gc_fixture() &&
          nvmctrl_write_page(dest + 15U * FLASH_PAGE_SIZE, &orphan, 1U) &&
          test_capture_flash_crc(before),
      "Stage unexplained reserve corruption");
  FLASH_TEST_REQUIRE(!flash_storage_initialize() &&
                         test_capture_flash_crc(after) &&
                         memcmp(before, after, sizeof(before)) == 0,
                     "Unknown corrupted block is quarantined without erasure");

  // Activation metadata was only partly programmed before any data was written.
  FlashBlockMetaData activation = {
      .magicNumber = TEST_BLOCK_MAGIC, .generationNumber = 1U, .checkSum = 0U};
  activation.checkSum =
      crc32_calculate((const uint8_t *)&activation, sizeof(activation));
  FLASH_TEST_REQUIRE(
      test_erase_storage() &&
          nvmctrl_write_page(source, (const uint8_t *)&activation, 4U),
      "Stage torn initial block activation");
  FLASH_TEST_REQUIRE(
      flash_storage_initialize() &&
          test_gc_block_state(0, FLASH_BLOCK_STATE_EMPTY) &&
          flash_storage_write(gcSettings, sizeof(gcSettings),
                              FLASH_STORAGE_TYPE_SETTINGS) &&
          test_gc_latest(FLASH_STORAGE_TYPE_SETTINGS, 1U, gcSettings,
                         sizeof(gcSettings)),
      "Recovery clears torn activation and enables managed write");

  // The destination commit temporarily duplicates every highest-sequence
  // record. Recovery must resolve the migration before rebuilding the bounded
  // RAM index.
  FLASH_TEST_REQUIRE(
      test_erase_storage() && flash_write_block_metadata(0, 1U) &&
          test_write_flash_record(source + FLASH_PAGE_SIZE,
                                  FLASH_STORAGE_TYPE_SETTINGS, 1U, gcSettings,
                                  sizeof(gcSettings), false),
      "Prepare repeated-sequence migration fixture");
  for (uint32_t i = 0; i < NUM_SUPPORTED_REPEAT_SEQUENCE_NUMS; i++) {
    uint8_t payload = (uint8_t)(i + 1U);
    FLASH_TEST_REQUIRE(
        test_write_flash_record(source + (i + 2U) * FLASH_PAGE_SIZE,
                                FLASH_STORAGE_TYPE_SETTINGS, 2U, &payload, 1U,
                                false) &&
            test_write_flash_record(dest + (i + 1U) * FLASH_PAGE_SIZE,
                                    FLASH_STORAGE_TYPE_SETTINGS, 2U, &payload,
                                    1U, false),
        "Stage distinct tied record in source and destination");
  }
  uint32_t tieBytes = NUM_SUPPORTED_REPEAT_SEQUENCE_NUMS * FLASH_PAGE_SIZE;
  FLASH_TEST_REQUIRE(nvmctrl_read_flash(source + 2U * FLASH_PAGE_SIZE,
                                        fixtureBuffer, tieBytes),
                     "Capture expected packed repeated-sequence records");
  TestMigrationMetadata tied = {
      .base = {.magicNumber = TEST_GC_MAGIC,
               .generationNumber = 2U,
               .checkSum = 0U},
      .victimBlockIndex = 0U,
      .victimGeneration = 1U,
      .copiedPages = NUM_SUPPORTED_REPEAT_SEQUENCE_NUMS,
      .copiedCRC = crc32_calculate(fixtureBuffer, tieBytes)};
  tied.base.checkSum = crc32_calculate((const uint8_t *)&tied, sizeof(tied));
  FLASH_TEST_REQUIRE(
      nvmctrl_write_page(dest, (const uint8_t *)&tied, sizeof(tied)) &&
          flash_storage_initialize() &&
          test_gc_block_state(0, FLASH_BLOCK_STATE_EMPTY) &&
          currentFlashRecordLocation
                  .newestSequenceNum[FLASH_STORAGE_TYPE_SETTINGS] == 2U,
      "Recovery resolves duplicate migration before rebuilding index");
  bool tiesMatch = true;
  for (uint32_t i = 0; i < NUM_SUPPORTED_REPEAT_SEQUENCE_NUMS; i++) {
    uintptr_t expected = dest + (i + 1U) * FLASH_PAGE_SIZE;
    bool found = false;
    for (uint32_t j = 0; j < NUM_SUPPORTED_REPEAT_SEQUENCE_NUMS; j++) {
      if (currentFlashRecordLocation
              .newestAddress[FLASH_STORAGE_TYPE_SETTINGS][j] == expected)
        found = true;
    }
    if (!found)
      tiesMatch = false;
  }
  FLASH_TEST_REQUIRE(
      tiesMatch &&
          nvmctrl_read_flash(dest + FLASH_PAGE_SIZE, readBuffer, tieBytes) &&
          memcmp(readBuffer, fixtureBuffer, tieBytes) == 0,
      "All distinct tied records survive recovery with exact bytes");

  FLASH_TEST_REQUIRE(test_erase_storage(), "Prepare missing reserve fixture");
  for (uint32_t b = 0; b < NUM_FLASH_BLOCKS; b++) {
    FLASH_TEST_REQUIRE(flash_write_block_metadata(b, b + 1U),
                       "Commit block without migration marker");
  }
  FLASH_TEST_REQUIRE(
      test_capture_flash_crc(before) && !flash_storage_initialize() &&
          test_capture_flash_crc(after) &&
          memcmp(before, after, sizeof(before)) == 0,
      "Missing reserve without migration evidence does not trigger erasure");
  return true;
}

// ============================================================
// PUBLIC TEST ENTRY POINTS
// ============================================================

// Run the complete suite. Stop on the first failed assertion.
void test_flash_storage(void) {
  uart_puts("\r\n========== FLASH STORAGE TEST ==========\r\n");
  uart_puts("WARNING: erasing all reserved flash blocks\r\n");

  if (!test_flash_arguments() || !test_flash_metadata() ||
      !test_flash_records() || !test_flash_analyzer() || !test_flash_index() ||
      !test_flash_max_payload() || !test_flash_interrupted_write() ||
      !test_flash_initialization() || !test_flash_managed_gc() ||
      !test_flash_gc_recovery()) {
    return;
  }

  // leave storage erased so test records are not used by the game
  if (!test_erase_storage()) {
    test_report(false, "Final reserved storage erase");
    return;
  }
  test_report(true, "Final reserved storage erase");
  uart_puts("\r\n========================================\r\n");
  uart_puts("ALL FLASH STORAGE TESTS PASSED\r\n");
  uart_puts("========================================\r\n");
}

// retain the original entry points for running individual test groups
void test_flash_fault(void) {
  uart_puts("\r\n========= FLASH FAULT TEST =========\r\n");
  if (test_flash_interrupted_write()) {
    uart_puts("ALL FLASH FAULT TESTS PASSED\r\n");
  }
}

void test_flash_storage_analyze(void) {
  uart_puts("\r\n========= FLASH ANALYZER TEST =========\r\n");
  if (test_flash_analyzer()) {
    uart_puts("ALL FLASH ANALYZER TESTS PASSED\r\n");
  }
}

// run the initialization tests without running the complete regression suite
void test_flash_storage_init(void) {
  uart_puts("\r\n========= FLASH INITIALIZATION TEST =========\r\n");
  uart_puts("WARNING: erasing all reserved flash blocks\r\n");
  if (test_flash_initialization()) {
    if (!test_erase_storage()) {
      test_report(false, "Final reserved storage erase");
      return;
    }
    test_report(true, "Final reserved storage erase");
    uart_puts("ALL FLASH INITIALIZATION TESTS PASSED\r\n");
  }
}

#undef FLASH_TEST_REQUIRE
