/* check.h: minimal test assertions shared by tests/ */
#ifndef PLANTMON_CHECK_H
#define PLANTMON_CHECK_H

#include <stdio.h>

static int check_failures;

#define CHECK(cond) do { \
	if (!(cond)) { \
		fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
		check_failures++; \
	} \
} while (0)

/* Like CHECK, but returns from the current test (int function) on failure. */
#define REQUIRE(cond) do { \
	if (!(cond)) { \
		fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
		check_failures++; \
		return -1; \
	} \
} while (0)

#define CHECK_DONE(name) do { \
	if (check_failures) { \
		fprintf(stderr, "%s: %d failure(s)\n", name, check_failures); \
		return 1; \
	} \
	printf("%s: all checks passed\n", name); \
	return 0; \
} while (0)

#endif /* PLANTMON_CHECK_H */
