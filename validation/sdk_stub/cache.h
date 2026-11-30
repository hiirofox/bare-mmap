#ifndef F101_STUB_CACHE_H
#define F101_STUB_CACHE_H
#include <stdint.h>
void flush_dcache_range(uint64_t start, uint64_t end);
void invalidate_dcache_range(uint64_t start, uint64_t end);
#endif
