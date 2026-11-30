#ifndef F101_STUB_FF_H
#define F101_STUB_FF_H
#include <stdint.h>
#define FF_MIN_SS 512
#define FF_MAX_SS 512
#define FF_USE_FASTSEEK 1
typedef uint32_t DWORD;
typedef uint64_t FSIZE_t;
typedef uint64_t LBA_t;
typedef struct { uint16_t csize; DWORD n_fatent; LBA_t database; } FATFS;
typedef struct { FATFS *fs; FSIZE_t objsize; } FFOBJID;
typedef struct { FFOBJID obj; DWORD *cltbl; } FIL;
typedef enum { FR_OK = 0 } FRESULT;
#define CREATE_LINKMAP ((FSIZE_t)0 - 1)
FRESULT f_lseek(FIL *, FSIZE_t);
#endif
