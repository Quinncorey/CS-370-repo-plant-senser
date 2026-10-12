/* test_crc32.c: CRC32 known-answer tests */
#include <string.h>

#include "check.h"
#include "crc32.h"

int main(void)
{
	static const struct { const char *in; uint32_t want; } v[] = {
		{ "", 0x00000000u },
		{ "a", 0xE8B7BE43u },
		{ "123456789", 0xCBF43926u },
		{ "The quick brown fox jumps over the lazy dog", 0x414FA339u },
	};

	for (size_t i = 0; i < sizeof(v) / sizeof(v[0]); i++)
		CHECK(crc32_ieee(v[i].in, strlen(v[i].in)) == v[i].want);
	CHECK_DONE("test_crc32");
}
