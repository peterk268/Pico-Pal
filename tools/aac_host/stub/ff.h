// Host stand-in for FatFs, enough for inc/m4a.h.
#pragma once
#include <stdio.h>
#include <stdint.h>
typedef unsigned int UINT;
typedef uint64_t FSIZE_t;
typedef enum { FR_OK = 0, FR_DISK_ERR = 1 } FRESULT;
typedef struct { FILE *fp; FSIZE_t size; } FIL;
static inline FRESULT f_read(FIL *f, void *b, UINT n, UINT *br) { *br = (UINT)fread(b, 1, n, f->fp); return ferror(f->fp) ? FR_DISK_ERR : FR_OK; }
static inline FRESULT f_lseek(FIL *f, FSIZE_t o) { return fseeko(f->fp, (off_t)o, SEEK_SET) ? FR_DISK_ERR : FR_OK; }
static inline FSIZE_t f_tell(FIL *f) { return (FSIZE_t)ftello(f->fp); }
static inline FSIZE_t f_size(FIL *f) { return f->size; }
static inline UINT fatfs_read_retry(FIL *f, void *b, UINT n) { UINT br = 0; f_read(f, b, n, &br); return br; }
