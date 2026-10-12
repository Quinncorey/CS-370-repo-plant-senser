/* crc32.h: CRC32 for the log records */
#ifndef PLANTMON_CRC32_H
#define PLANTMON_CRC32_H

#include <stddef.h>
#include <stdint.h>

/* IEEE 802.3 CRC32 (reflected, poly 0xEDB88320). crc32_ieee("123456789") == 0xCBF43926. */
uint32_t crc32_ieee(const void *buf, size_t len);

#endif /* PLANTMON_CRC32_H */
